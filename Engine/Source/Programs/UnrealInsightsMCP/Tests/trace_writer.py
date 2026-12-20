"""Writes small synthetic traces, for checks that need data no capture has: malformed Stats batches, more counters than
a capture declares, an empty object snapshot. The format is the one UE::Trace::FTraceWriter (TraceAnalysis) writes:
transport TidPacketSync, protocol 7, packets not compressed. Events are declared before their first use; important
events go to the Importants stream, the others to the game thread unless an event names another (thread()), all
without serial numbers (NoSync).

    with TraceWriter(path) as trace:
        trace.declare("Misc", "RegionBegin", [("Cycle", UINT64), ("RegionName", WIDE_STRING)])
        trace.event("Misc", "RegionBegin", Cycle=trace.cycle(1.0), RegionName="Load")
"""
import struct
import uuid

# Field types: the TypeInfo of a declared field (UE::Trace::Protocol0::EFieldType).
UINT8, UINT16, UINT32, UINT64 = 0, 1, 2, 3
INT8, INT16, INT32, INT64 = 16, 17, 18, 19
FLOAT32, FLOAT64 = 66, 67
# An array is its element type with the Array bit (128); event() takes its value as packed bytes.
UINT8_ARRAY, UINT16_ARRAY, UINT32_ARRAY = 128, 129, 130
ANSI_STRING, WIDE_STRING = 136, 137
BOOL = UINT8

_FIXED = {UINT8: "<B", UINT16: "<H", UINT32: "<I", UINT64: "<Q", INT8: "<b", INT16: "<h", INT32: "<i", INT64: "<q",
          FLOAT32: "<f", FLOAT64: "<d"}

# Declaration flags (Protocol6::EEventFlags) and well-known event uids (Protocol7::EKnownEventUids).
_IMPORTANT, _MAYBE_HAS_AUX, _NO_SYNC = 1, 2, 4
_NEW_EVENT, _AUX_DATA, _AUX_DATA_TERMINAL, _FIRST_USER_UID = 0, 1, 3, 16
_AUX_FIELD_SHIFT, _AUX_SIZE_SHIFT = 8, 13

# Packet thread ids: declarations, important events, and the game thread, which gets the other events by default. A
# thread's id is from _FIRST_THREAD_TID (ETransportTid::Bias) up to _END_THREAD_TID (ETransportTid::End), not included:
# the ids from there are the transport's own (the on-connect events, sync packets).
_EVENTS_TID, _IMPORTANTS_TID, THREAD_TID = 0, 1, 3
_FIRST_THREAD_TID, _END_THREAD_TID = 2, 0x3FF0

_TRANSPORT_TID_PACKET_SYNC, _PROTOCOL_7 = 4, 7
_FLUSH_SIZE = 8192
_MAX_PACKET = 0xFFFF


class TraceWriter:
    """A synthetic trace in one file. Times are seconds from the trace start (cycle()), at 10 MHz."""

    FREQUENCY = 10_000_000

    def __init__(self, path):
        self.file = open(path, "wb")
        self.declared = {}  # (logger, name) -> (uid, fields, flags)
        self.next_uid = _FIRST_USER_UID
        self.tid = None
        self.buffer = bytearray()
        session, trace = uuid.uuid4().bytes, uuid.uuid4().bytes
        metadata = struct.pack("<HH", 2, 0) + struct.pack("<H", 16 | (1 << 8)) + session \
            + struct.pack("<H", 16 | (2 << 8)) + trace
        self.file.write(b"2CRT" + struct.pack("<H", len(metadata)) + metadata
                        + bytes([_TRANSPORT_TID_PACKET_SYNC, _PROTOCOL_7]))
        self.declare("$Trace", "NewTrace", [("StartCycle", UINT64), ("CycleFrequency", UINT64), ("Endian", UINT16),
                                            ("PointerSize", UINT8), ("StartDateTime", FLOAT64)], important=True)
        self.declare("$Trace", "ThreadInfo", [("ThreadId", UINT32), ("SystemId", UINT32), ("SortHint", INT32),
                                              ("Name", ANSI_STRING)], important=True)
        self.event("$Trace", "NewTrace", StartCycle=0, CycleFrequency=self.FREQUENCY, Endian=0x524D, PointerSize=8,
                   StartDateTime=0.0)
        self.thread(THREAD_TID, "GameThread")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def cycle(self, seconds):
        """The cycle of a time in seconds from the trace start."""
        return int(round(seconds * self.FREQUENCY))

    def declare(self, logger, name, fields, important=False):
        """Declares an event: fields is a list of (name, type). Its NewEvent goes out at once, before any use."""
        assert (logger, name) not in self.declared, f"{logger}.{name} declared twice"
        uid = self.next_uid
        self.next_uid += 1
        flags = _NO_SYNC | (_IMPORTANT if important else 0)
        if any(kind not in _FIXED for _, kind in fields):
            flags |= _MAYBE_HAS_AUX
        self.declared[(logger, name)] = (uid, fields, flags)

        names = logger.encode("ascii") + name.encode("ascii")
        layout = b""
        offset = 0
        for field_name, kind in fields:
            size = struct.calcsize(_FIXED[kind]) if kind in _FIXED else 0
            layout += struct.pack("<BBHHBB", 0, 0, offset, size, kind, len(field_name))
            names += field_name.encode("ascii")
            offset += size
        body = struct.pack("<HBBBB", uid, len(fields), flags, len(logger), len(name)) + layout + names
        if len(body) % 2:
            body += b"\0"
        self._switch(_EVENTS_TID)
        self._append(struct.pack("<HH", _NEW_EVENT, len(body)) + body)
        self._flush()

    def thread(self, tid, name):
        """Names a thread (its $Trace.ThreadInfo event); tid is what event()'s on_thread takes."""
        assert _FIRST_THREAD_TID <= tid < _END_THREAD_TID, f"thread id {tid}: a thread's is 2 up to 0x3ff0"
        self.event("$Trace", "ThreadInfo", ThreadId=tid, SystemId=tid, Name=name)

    def event(self, logger, name, on_thread=THREAD_TID, **values):
        """Writes one event of a declared kind; a field not given is 0 (or empty). A string is text, an array bytes. A
        non-important event goes to the thread on_thread, the game thread by default."""
        uid, fields, flags = self.declared[(logger, name)]
        unknown = set(values) - {field_name for field_name, _ in fields}
        assert not unknown, f"{logger}.{name} has no field {sorted(unknown)}"
        important = bool(flags & _IMPORTANT)
        assert important or _FIRST_THREAD_TID <= on_thread < _END_THREAD_TID, \
            f"on_thread {on_thread}: a thread's id is 2 up to 0x3ff0"
        fixed = b"".join(struct.pack(_FIXED[kind], values.get(field_name, 0))
                         for field_name, kind in fields if kind in _FIXED)
        aux = b""
        if flags & _MAYBE_HAS_AUX:
            aux_uid = _AUX_DATA if important else _AUX_DATA << 1
            for index, (field_name, kind) in enumerate(fields):
                if kind in _FIXED:
                    continue
                data = values.get(field_name, "" if kind in (ANSI_STRING, WIDE_STRING) else b"")
                if kind == ANSI_STRING:
                    data = data.encode("ascii")
                elif kind == WIDE_STRING:
                    data = data.encode("utf-16-le")
                if data:
                    aux += struct.pack("<I", (len(data) << _AUX_SIZE_SHIFT) | (index << _AUX_FIELD_SHIFT) | aux_uid)
                    aux += data
            aux += bytes([_AUX_DATA_TERMINAL if important else _AUX_DATA_TERMINAL << 1])
        if important:
            header = struct.pack("<HH", uid, len(fixed) + len(aux))
        else:
            header = struct.pack("<H", (uid << 1) | 1)
        self._switch(_IMPORTANTS_TID if important else on_thread)
        self._append(header + fixed + aux)

    def close(self):
        if self.file:
            self._flush()
            self.file.close()
            self.file = None

    def _switch(self, tid):
        # A packet holds the events of one thread.
        if tid != self.tid:
            self._flush()
            self.tid = tid

    def _append(self, data):
        assert 4 + len(data) <= _MAX_PACKET, "event too large for one packet"
        if 4 + len(self.buffer) + len(data) > _MAX_PACKET:
            self._flush()
        self.buffer += data
        if len(self.buffer) >= _FLUSH_SIZE:
            self._flush()

    def _flush(self):
        if self.buffer:
            self.file.write(struct.pack("<HH", 4 + len(self.buffer), self.tid) + self.buffer)
            self.buffer = bytearray()


def varint(value):
    """A 7-bit varint, as Stats batches encode their ids, cycles and integer values."""
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def zigzag(value):
    """A signed value as a zig-zag varint (Stats batch integer values)."""
    return varint(((value << 1) ^ (value >> 63)) & 0xFFFFFFFFFFFFFFFF)
