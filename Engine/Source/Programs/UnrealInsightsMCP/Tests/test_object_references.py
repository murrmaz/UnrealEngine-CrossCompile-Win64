"""The trace-objects reference tools (trace_object_liveness, trace_object_references, trace_object_whatif,
trace_object_export) on a snapshot traced with references, from a trace this script writes (trace_writer.py). The
snapshot is shaped like a small UEFN island on the mount /1234-guid/:
- the project's Verse package (80) with the device class (68) and a Verse class (69);
- the island's level package (81): the world (82, in the root set), its level (83), the level's WorldSettings (84) and
  level script actor (85), a placed device (86, a _UAID_ name), a placed HLOD actor (87, no runtime suffix), a guard
  the device spawned (88, its Owner is the device) with its component (91), and a player pawn (89) with its
  component (90);
- a project mesh (93 in 92, a cluster rooted at the package), a Verse object of the project's class (94) outered to a
  Fortnite package (95), a Fortnite mesh only the device uses (97 in 96), one the player pawn uses too (98 in 99), and
  garbage with a quote and a comma in its name (100 in 99);
- an FGCObject, the only holder of the guard's component.
No trace file needed. Any platform."""
import csv
import itertools
import os
import struct

from common import Proxy, check, env_for, fresh_state, need, report, require_exe, section, tool_json
from trace_writer import ANSI_STRING, INT32, UINT16, UINT16_ARRAY, UINT32, UINT32_ARRAY, UINT64, WIDE_STRING, TraceWriter

require_exe()

NO_OUTER = 0xFFFFFFFF
MOUNT = "/1234-guid/"
OWNER, ACTORS, LEVEL, REF = 1, 2, 3, 4
LABELS = {OWNER: "Owner", ACTORS: "Actors", LEVEL: "PersistentLevel", REF: "Ref"}
ROOT_SET = (1 << 0) | (1 << 1)  # EObjectGCInfoFlags::Root | RootSet
CLUSTER_ROOT = 1 << 6  # EObjectGCInfoFlags::ClusterRoot
GARBAGE_NAME = 'Garbage "1", old'
FGCOBJECT = 0x80000000

# (id, class id, outer id, name, system bytes, super id for classes), in walk order (ascending id).
OBJECTS = [(class_id, 0, 5, name, 0, None)
           for class_id, name in enumerate(("Class", "Function", "Struct", "Field", "Package"))]
OBJECTS += [
    (5, 4, NO_OUTER, "/Script/CoreUObject", 0, None),
    (61, 0, 5, "Actor", 0, NO_OUTER),
    (62, 0, 5, "Level", 0, NO_OUTER),
    (63, 0, 5, "World", 0, NO_OUTER),
    (64, 0, 5, "WorldSettings", 0, 61),
    (65, 0, 5, "LevelScriptActor", 0, 61),
    (67, 0, 5, "FortGuard", 0, 61),
    (68, 0, 80, "island_device", 0, 61),
    (69, 0, 80, "pet_system", 0, NO_OUTER),
    (80, 4, NO_OUTER, "/1234-guid/_Verse", 1, None),
    (81, 4, NO_OUTER, "/1234-guid/Maps/Island", 1, None),
    (82, 63, 81, "Island", 2, None),
    (83, 62, 82, "PersistentLevel", 4, None),
    (84, 64, 83, "WorldSettings", 8, None),
    (85, 65, 83, "Island_C", 16, None),
    (86, 68, 83, "Device_UAID_0123456789ABCDEF", 32, None),
    (87, 61, 83, "HLOD0_Instancing", 64, None),
    (88, 67, 83, "FortGuard_2147480000", 128, None),
    (89, 67, 83, "FortPlayerPawn_2147481203", 256, None),
    (90, 3, 89, "PawnComponent", 512, None),
    (91, 3, 88, "GuardComponent", 1024, None),
    (92, 4, NO_OUTER, "/1234-guid/Meshes/SM_Rock", 1, None),
    (93, 3, 92, "SM_Rock", 2048, None),
    (94, 69, 95, "pet_system_0", 4096, None),
    (95, 4, NO_OUTER, "/Game/Transient", 1, None),
    (96, 4, NO_OUTER, "/Game/Shared/SM_Tree", 1, None),
    (97, 3, 96, "SM_Tree", 8192, None),
    (98, 3, 99, "SM_Common", 16384, None),
    (99, 4, NO_OUTER, "/Game/Shared/SM_Common", 1, None),
    (100, 3, 99, GARBAGE_NAME, 32768, None),
]
# (referencer, [(object, label)]); classes keep their super class alive.
REFERENCES = [
    (64, [(61, REF)]),
    (67, [(61, REF)]),
    (82, [(83, LEVEL)]),
    (83, [(84, ACTORS), (85, ACTORS), (86, ACTORS), (87, ACTORS), (88, ACTORS), (89, ACTORS)]),
    (86, [(93, REF), (94, REF), (97, REF), (98, REF)]),
    (88, [(86, OWNER)]),
    (89, [(90, REF), (98, REF)]),
    (FGCOBJECT, [(91, REF)]),
]
CONTENT = {80, 68, 69, 86, 87, 88, 91, 92, 93, 94}
CONTENT_BYTES = 1 + 32 + 64 + 128 + 1024 + 1 + 2048 + 4096
HELD_ONLY_BY_CONTENT_BYTES = 1 + 1 + 8192  # 95, 96, 97
HELD_ANYWAY_BYTES = 1 + 2 + 4 + 8 + 16 + 256 + 512 + 16384 + 1  # 81-85, 89, 90, 98, 99


def write_references_trace(path, with_references):
    object_spec = [("Id", UINT32), ("ClassId", UINT32), ("OuterId", UINT32), ("Flags", UINT32), ("NameAnsi", ANSI_STRING)]
    with TraceWriter(path) as trace:
        trace.declare("CoreUObject", "BeginSnapshot", [("Cycle", UINT64), ("ObjectArrayNum", UINT32),
                                                        ("ObjectArrayNumPermanent", UINT32)])
        trace.declare("CoreUObject", "EndSnapshot", [("Cycle", UINT64), ("MetricsCollectionId", UINT32)])
        trace.declare("CoreUObject", "ObjectSpec", object_spec)
        trace.declare("CoreUObject", "ResourceSizeExtraSpec", [("Id", UINT32), ("SystemMemoryBytes", UINT64),
                                                                ("VideoMemoryBytes", UINT64)])
        trace.declare("CoreUObject", "FieldExtraSpec", [("Id", UINT32)])
        trace.declare("CoreUObject", "StructExtraSpec", [("Id", UINT32), ("SuperId", UINT32),
                                                          ("InheritanceSuperId", UINT32), ("StructureSize", INT32)])
        trace.declare("CoreUObject", "ClassExtraSpec", [("Id", UINT32)])
        trace.declare("CoreUObject", "PackageExtraSpec", [("Id", UINT32), ("PackageId", UINT64),
                                                           ("LocalFullPath", WIDE_STRING),
                                                           ("SourcePackageName", WIDE_STRING)])
        trace.declare("CoreUObject", "ObjectRefs", [("ReferencerId", UINT32), ("ObjectIds", UINT32_ARRAY),
                                                     ("LabelIds", UINT16_ARRAY)])
        trace.declare("CoreUObject", "ObjectRefLabel", [("LabelId", UINT16), ("Name", ANSI_STRING)])
        trace.declare("CoreUObject", "ObjectRefExternalReferencer", [("Id", UINT32), ("Name", WIDE_STRING)])
        trace.declare("CoreUObject", "ObjectGCInfo", [("Id", UINT32), ("GCFlags", UINT32), ("RefCount", INT32),
                                                       ("ClusterRootId", UINT32)])
        trace.declare("CoreUObject", "ObjectRefsSummary", [("Cycles", UINT64), ("NumReferencers", UINT32),
                                                            ("NumReferences", UINT32),
                                                            ("NumReferencesToPermanentObjects", UINT32),
                                                            ("NumReferencersSkipped", UINT32),
                                                            ("NumExternalReferencers", UINT32), ("NumGCInfos", UINT32),
                                                            ("NumLabels", UINT32)])
        trace.event("CoreUObject", "BeginSnapshot", Cycle=trace.cycle(1.0), ObjectArrayNum=101,
                    ObjectArrayNumPermanent=6)
        for object_id, class_id, outer_id, name, system, super_id in OBJECTS:
            trace.event("CoreUObject", "ObjectSpec", Id=object_id, ClassId=class_id, OuterId=outer_id, NameAnsi=name)
            if system:
                trace.event("CoreUObject", "ResourceSizeExtraSpec", Id=object_id, SystemMemoryBytes=system)
            if class_id == 0:
                trace.event("CoreUObject", "FieldExtraSpec", Id=object_id)
                trace.event("CoreUObject", "StructExtraSpec", Id=object_id,
                            SuperId=NO_OUTER if super_id is None else super_id, InheritanceSuperId=NO_OUTER)
                trace.event("CoreUObject", "ClassExtraSpec", Id=object_id)
            elif class_id == 4:
                trace.event("CoreUObject", "PackageExtraSpec", Id=object_id, LocalFullPath=name)
        if with_references:
            for label_id, name in LABELS.items():
                trace.event("CoreUObject", "ObjectRefLabel", LabelId=label_id, Name=name)
            trace.event("CoreUObject", "ObjectRefExternalReferencer", Id=FGCOBJECT, Name="TestStreamableManager")
            for referencer, targets in REFERENCES:
                trace.event("CoreUObject", "ObjectRefs", ReferencerId=referencer,
                            ObjectIds=b"".join(struct.pack("<I", target) for target, _ in targets),
                            LabelIds=b"".join(struct.pack("<H", label) for _, label in targets))
            trace.event("CoreUObject", "ObjectGCInfo", Id=82, GCFlags=ROOT_SET, RefCount=0,
                        ClusterRootId=NO_OUTER)
            trace.event("CoreUObject", "ObjectGCInfo", Id=92, GCFlags=CLUSTER_ROOT, RefCount=0, ClusterRootId=92)
            trace.event("CoreUObject", "ObjectGCInfo", Id=93, GCFlags=0, RefCount=0, ClusterRootId=92)
            trace.event("CoreUObject", "ObjectRefsSummary", Cycles=1000, NumReferencers=len(REFERENCES),
                        NumReferences=sum(len(targets) for _, targets in REFERENCES), NumReferencersSkipped=2,
                        NumExternalReferencers=1, NumGCInfos=3, NumLabels=len(LABELS))
        trace.event("CoreUObject", "EndSnapshot", Cycle=trace.cycle(1.5))


def open_trace(proxy, rid, path):
    opened = proxy.tool_result(rid, "trace_open", {"file_path": path, "include_objects": True}, timeout=300)
    return check(isinstance(opened, dict) and opened.get("status") == "ok",
                 f"trace_open {os.path.basename(path)} ({str(opened)[:160]})")


def call(proxy, rid, tool, arguments):
    """A trace-objects tool: its JSON result, or {"error": ...}."""
    result = tool_json(proxy.tool(rid, "call_tool", {"toolset_name": "trace-objects", "tool_name": tool,
                                                      "arguments": arguments}, timeout=120))
    return result if isinstance(result, dict) else {}


def bucket(result, name):
    value = result.get(name)
    return (value.get("count"), value.get("system_bytes")) if isinstance(value, dict) else None


state = fresh_state("object_references")
os.makedirs(state, exist_ok=True)
references_trace = os.path.join(state, "synthetic_object_references.utrace")
plain_trace = os.path.join(state, "synthetic_object_no_references.utrace")
export_path = os.path.join(state, "objects.csv")
write_references_trace(references_trace, with_references=True)
write_references_trace(plain_trace, with_references=False)

rids = itertools.count(1)
p = Proxy(env_for(state, "object-references"), mode_args=())

section("a snapshot without references: each tool says how to get them")
need(open_trace(p, next(rids), plain_trace), "the snapshot without references loads")
for tool, arguments in (("trace_object_liveness", {}), ("trace_object_references", {"object": "SM_Tree"}),
                        ("trace_object_whatif", {"path_filter": "Device"})):
    error = call(p, next(rids), tool, arguments).get("error", "")
    check("has no references" in error and "obj.TraceSnapshot refs" in error and "Development" not in error,
          f"{tool}: the no-references error ({error[:160]})")

need(open_trace(p, next(rids), references_trace), "the snapshot with references loads")

section("trace_object_liveness without owner_prefix: reachability only")
liveness = call(p, next(rids), "trace_object_liveness", {})
check(bucket(liveness, "permanent") == (6, 0), f"the 6 objects of the permanent pool ({liveness.get('permanent')})")
check(bucket(liveness, "unreachable_pending_gc") == (1, 32768),
      f"only the garbage is pending GC ({liveness.get('unreachable_pending_gc')})")
check(bucket(liveness, "reachable") is not None and "content" not in liveness,
      f"reachable objects, no content buckets ({sorted(liveness)})")

section("trace_object_liveness with the island's mount: content, held only by content, held anyway")
liveness = call(p, next(rids), "trace_object_liveness", {"owner_prefix": MOUNT})
check(liveness.get("content_rule_resolved") is True and liveness.get("include_owned") is True,
      f"the rule resolves, with owner chains by default ({str(liveness)[:200]})")
check(bucket(liveness, "content") == (len(CONTENT), CONTENT_BYTES),
      f"content: {len(CONTENT)} objects, {CONTENT_BYTES} bytes ({liveness.get('content')})")
check(liveness.get("content_added_by_owner_chains") == 2, "owner chains add the guard and its component")
check(bucket(liveness, "held_only_by_content") == (3, HELD_ONLY_BY_CONTENT_BYTES),
      f"held only by content: 95, 96 and 97 ({liveness.get('held_only_by_content')})")
check(bucket(liveness, "held_anyway") == (15, HELD_ANYWAY_BYTES),
      f"held anyway: the world, level, infrastructure, player pawn and native classes ({liveness.get('held_anyway')})")
top_all = liveness.get("top_retaining_all") or []
check(any(entry.get("class_name") == "FGCObject" for entry in top_all),
      f"top_retaining_all includes the FGCObject by default ({str(top_all)[:300]})")
without_external = call(p, next(rids), "trace_object_liveness", {"owner_prefix": MOUNT, "include_external": False})
check(not any(entry.get("class_name") == "FGCObject" for entry in without_external.get("top_retaining_all") or []),
      "include_external false leaves the FGCObject out of top_retaining_all")
without_owned = call(p, next(rids), "trace_object_liveness", {"owner_prefix": MOUNT, "include_owned": False})
check(bucket(without_owned, "content") == (len(CONTENT) - 2, CONTENT_BYTES - 128 - 1024),
      f"without owner chains, the spawned guard isn't content ({without_owned.get('content')})")
unknown_mount = call(p, next(rids), "trace_object_liveness", {"owner_prefix": "/no-such-mount/"})
check(unknown_mount.get("content_rule_resolved") is False and bucket(unknown_mount, "reachable") is not None,
      f"an unknown mount doesn't resolve, and the result stays reachability only ({str(unknown_mount)[:200]})")

section("trace_object_references: referencers with labels, and a labelled chain from a root")
references = call(p, next(rids), "trace_object_references", {"object": "SM_Tree"})
match = (references.get("matches") or [{}])[0]
referencers = [(entry.get("name"), entry.get("label")) for entry in match.get("referencers") or []]
check(("/1234-guid/Maps/Island.Island:PersistentLevel.Device_UAID_0123456789ABCDEF", "Ref") in referencers,
      f"the device references SM_Tree through Ref ({referencers})")
chain = [(entry.get("name").rsplit(".", 1)[-1].rsplit(":", 1)[-1], entry.get("label_to_next"))
         for entry in match.get("root_chain") or []]
check(chain[:3] == [("Island", "PersistentLevel"), ("PersistentLevel", "Actors"),
                    ("Device_UAID_0123456789ABCDEF", "Ref")] and len(chain) == 4,
      f"chain: world, level, device, mesh ({chain})")
check(match.get("retained_system_bytes") == 8193 and match.get("cluster_root") == "",
      f"SM_Tree retains itself and its package, which only it holds ({match.get('retained_system_bytes')})")
rock = (call(p, next(rids), "trace_object_references", {"object": "SM_Rock"}).get("matches") or [{}])[0]
check(rock.get("cluster_root") == "/1234-guid/Meshes/SM_Rock" and rock.get("retained_system_bytes") == 0,
      f"a cluster member names its root and retains 0 ({str(rock)[:200]})")
rock_package = (call(p, next(rids), "trace_object_references", {"object": "/1234-guid/Meshes/SM_Rock"}).get("matches") or [{}])[0]
check(rock_package.get("cluster_root") == "" and rock_package.get("retained_system_bytes") == 1 + 2048,
      f"the cluster's root retains the whole cluster ({str(rock_package)[:200]})")

section("trace_object_whatif: removing the device frees what only it holds, and what it spawned by default")
whatif = call(p, next(rids), "trace_object_whatif", {"path_filter": "Device_UAID"})
freed = whatif.get("freed") or {}
check(whatif.get("include_owned") is True and freed.get("count") == 12 and freed.get("system_bytes") == 15524,
      f"12 objects and 15524 bytes freed, the guard included ({str(whatif)[:300]})")
check(whatif.get("referencers_skipped") == 2 and whatif.get("references_to_untraced_objects") == 0,
      f"the references the trace left out are reported with the result ({str(whatif)[-200:]})")
whatif = call(p, next(rids), "trace_object_whatif", {"path_filter": "Device_UAID", "include_owned": False})
freed = whatif.get("freed") or {}
check(freed.get("count") == 10 and freed.get("system_bytes") == 15524 - 128 - 1024,
      f"without owner chains, the guard stays ({str(whatif)[:300]})")
still_loaded = [entry.get("name", "") for entry in call(p, next(rids), "trace_object_whatif", {"path_filter": "Device_UAID"}).get("still_loaded") or []]
check(any(name.endswith("SM_Common") for name in still_loaded), f"still_loaded lists the mesh the player pawn shares ({still_loaded})")
# The class filter keeps the guard's component, whose path also has "FortGuard_", out of the selection.
whatif = call(p, next(rids), "trace_object_whatif", {"path_filter": "FortGuard_", "class_filter": "FortGuard", "include_inners": False})
check((whatif.get("freed") or {}).get("system_bytes") == 128 and whatif.get("selected_objects") == 1 and whatif.get("removed_objects") == 1,
      f"include_inners false: only the guard is removed, not its component ({str(whatif)[:300]})")
whatif = call(p, next(rids), "trace_object_whatif", {"path_filter": "FortGuard_", "class_filter": "FortGuard"})
check((whatif.get("freed") or {}).get("system_bytes") == 128 + 1024 and whatif.get("removed_objects") == 2,
      f"include_inners true: the guard's component goes with it ({str(whatif)[:300]})")

section("trace_object_export: a row per object with its liveness, and never over a trace file")
refused = p.tool(next(rids), "call_tool", {"toolset_name": "trace-objects", "tool_name": "trace_object_export",
                                             "arguments": {"output_path": references_trace}}, timeout=120)
check("trace file" in str(refused) and os.path.getsize(references_trace) > 1000,
      f"the export refuses to overwrite the trace ({str(refused)[:200]})")
exported = call(p, next(rids), "trace_object_export", {"output_path": export_path, "owner_prefix": MOUNT})
check(exported.get("has_references") is True and exported.get("rows") == len(OBJECTS),
      f"one row per object ({str(exported)[:200]})")
rows = {}
if os.path.exists(export_path):
    with open(export_path, newline="", encoding="utf-8") as file:
        rows = {int(row["id"]): row for row in csv.DictReader(file)}
check(rows.get(88, {}).get("liveness") == "content" and rows.get(88, {}).get("actor") == "1",
      f"the spawned guard is a content actor ({rows.get(88)})")
check(rows.get(97, {}).get("liveness") == "held_only_by_content" and rows.get(100, {}).get("liveness") == "unreachable",
      f"SM_Tree held only by content, the garbage unreachable ({rows.get(97)}, {rows.get(100)})")
check(rows.get(100, {}).get("path") == f"/Game/Shared/SM_Common.{GARBAGE_NAME}" and rows.get(88, {}).get("class") == "FortGuard",
      f"a name with a quote and a comma stays one field ({rows.get(100)})")
exported_size = os.path.getsize(export_path) if os.path.exists(export_path) else 0
refused = p.tool(next(rids), "call_tool", {"toolset_name": "trace-objects", "tool_name": "trace_object_export",
                                             "arguments": {"output_path": export_path + "\0suffix.csv"}}, timeout=120)
check("control characters" in str(refused) and exported_size > 0 and os.path.getsize(export_path) == exported_size,
      f"a path with a NUL is refused, and the file it names isn't emptied ({str(refused)[:200]})")

p.close()
report()
