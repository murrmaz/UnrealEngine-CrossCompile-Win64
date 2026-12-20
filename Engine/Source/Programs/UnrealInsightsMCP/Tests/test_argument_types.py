"""Every tool reads its arguments by JSON type: for each property in each tool's input schema, a value of another type, a
null, an integer argument with a fraction or past the int32 range, and a number that is not finite (inf, nan and
1e9999, which the engine's reader makes infinity or NaN of) is a -32602 error that names the argument, with no trace
loaded. The engine's accessors read a number out of a string ("ten" as 0), true out of "yes", rounded a fraction and
took a null or an integer past the int32 range as not given, so the tool ran with the default. The call with only the
required arguments (and the ones a rule between two arguments needs), of their types, is no -32602 error, so the check sees the argument's own error. Through call_tool
(the tool-search default) and through tools/call (eager tool list). The meta tools: call_tool's arguments must be an
object (not JSON text), and tool_name and toolset_name strings. No trace file needed. Any platform."""
import itertools
import json

from common import INIT, Proxy, check, env_for, fresh_state, need, report, require_exe, section, tool_json

require_exe()

GUID = '"11111111-2222-3333-4444-555555555555"'
# Values of their types for the required arguments, so that a call fails on the argument under test only.
REQUIRED_VALUES = {
    "file_path": '"no_such_trace.utrace"', "instance_id": GUID, "destination": '"file"', "label": '"x"', "name": '"x"',
    "counter_name": '"x"', "function_name": '"x"', "object": '"x"', "output_path": '"no_such_export.csv"', "time_a": "0", "time_b": "1",
    "range_a_start": "0", "range_a_end": "0", "range_b_start": "0", "range_b_end": "0", "pass": '["x"]',
}
# Arguments a tool needs beyond its schema's required list: one of two names, or one that another value makes required.
CONTROL_EXTRAS = {
    "trace_timing_calltree": {"timer_name": '"x"'},
    "trace_start": {"path": '"x.utrace"'},
    "trace_channels": {"enable": '["Cpu"]'},
}
# The wrong values, as JSON text, by the property's type.
WRONG_VALUES = {
    "string": ["5", "true", "null", "[]", "{}"],
    "integer": ['"5"', "1.5", "true", "null", "2147483648", "-2147483649", "inf", "nan", "[]"],
    "number": ['"5"', "true", "null", "inf", "nan", "1e9999", "[]"],
    "boolean": ['"true"', '"yes"', "1", "null"],
    "object": ['"{}"', "5", "null", "[]"],
}
WRONG_ARRAY_VALUES = {
    "number": ['"1"', '[1, "a"]', "[inf]", "[nan]", "null", "{}"],
    "string": ['"a"', "5", "true", "[1]", "[null]", "null", "{}"],
}
# Documented exceptions: trace_object_metrics takes a null snapshot_id or filter as not given, and snapshot_id as any
# whole number (an id past the uint32 range is an unknown snapshot, not a malformed call).
ACCEPTED = {
    ("trace_object_metrics", "snapshot_id"): {"null", "2147483648", "-2147483649"},
    ("trace_object_metrics", "filter"): {"null"},
}

rids = itertools.count(100)
search_state = fresh_state("argument_types")
search = Proxy(env_for(search_state, "argument-types"), mode_args=())
eager_state = fresh_state("argument_types_eager")
eager = Proxy(env_for(eager_state, "argument-types-eager", UNREAL_INSIGHTS_MCP_EAGER_TOOLS="1"), mode_args=())
for proxy in (search, eager):
    need(proxy.rpc(next(rids), "initialize", INIT, timeout=60), "the server answers initialize")


def send_text(proxy, method, params_text, timeout=60):
    """A request whose params are JSON text, for the tokens json.dumps does not write (inf, nan, 1e9999)."""
    rid = next(rids)
    proxy.proc.stdin.write(('{"jsonrpc": "2.0", "id": %d, "method": "%s", "params": %s}\n' % (rid, method, params_text)).encode())
    proxy.proc.stdin.flush()
    response = proxy.wait_for(rid, timeout)
    return response[1] if response else None


def meta(name, arguments):
    return search.tool(next(rids), name, arguments, timeout=60)


def meta_text(name, arguments):
    msg = meta(name, arguments)
    return (msg or {}).get("result", {}).get("content", [{}])[0].get("text", "")


# Every tool with its toolset (None for trace_open, the top-level tool) and input schema, as a tool-search client sees them.
tools = []
for tool in (search.rpc(next(rids), "tools/list", {}, timeout=60) or {}).get("result", {}).get("tools", []):
    if tool["name"] == "trace_open":
        tools.append((None, tool["name"], tool["inputSchema"]))
toolsets = [line[2:].split(":")[0] for line in meta_text("list_toolsets", {}).splitlines() if line.startswith("- ")]
for toolset in toolsets:
    described = json.loads(meta_text("describe_toolset", {"toolset_name": toolset}) or "{}")
    for name, entry in described.items():
        tools.append((toolset, name, entry["inputSchema"]))
eager_names = {tool["name"] for tool in (eager.rpc(next(rids), "tools/list", {}, timeout=60) or {}).get("result", {}).get("tools", [])}
need(len(tools) > 40 and eager_names == {name for _, name, _ in tools},
     f"the tool-search catalog and the eager tool list have the same tools ({len(tools)} and {len(eager_names)})")


def arguments_text(tool, required, name=None, value=None):
    base = {key: REQUIRED_VALUES.get(key, "null") for key in required} | CONTROL_EXTRAS.get(tool, {})
    fields = [f'"{key}": {text}' for key, text in base.items() if key != name]
    if name is not None:
        fields.append(f'"{name}": {value}')
    return "{" + ", ".join(fields) + "}"


def call_both(toolset, tool, args_text):
    """The responses through call_tool (or tools/call, for the top-level trace_open) and through eager tools/call."""
    if toolset is None:
        first = send_text(search, "tools/call", '{"name": "%s", "arguments": %s}' % (tool, args_text))
    else:
        first = send_text(search, "tools/call", '{"name": "call_tool", "arguments": {"toolset_name": "%s", "tool_name": "%s", '
                                                '"arguments": %s}}' % (toolset, tool, args_text))
    return first, send_text(eager, "tools/call", '{"name": "%s", "arguments": %s}' % (tool, args_text))


def is_invalid_params(response, name=None):
    error = response.get("error") if isinstance(response, dict) else None
    return isinstance(error, dict) and error.get("code") == -32602 and (name is None or name in str(error.get("message", "")))


section("every tool, every property: a value of another type, a null, a fraction, an integer past int32 and a number that "
        "is not finite are -32602 errors that name the argument, with no trace loaded")
controls_failed = []
wrong_accepted = []
checked = 0
for toolset, tool, schema in tools:
    properties = schema.get("properties", {})
    required = schema.get("required", [])
    controls = call_both(toolset, tool, arguments_text(tool, required))
    if any(is_invalid_params(response) for response in controls):
        controls_failed.append(f"{tool}: {json.dumps(controls)[:200]}")
        continue
    for name, prop in properties.items():
        prop_type = prop.get("type")
        values = (WRONG_ARRAY_VALUES.get(prop.get("items", {}).get("type"), []) if prop_type == "array"
                  else WRONG_VALUES.get(prop_type, []))
        for value in values:
            if value in ACCEPTED.get((tool, name), set()):
                continue
            checked += 1
            for route, response in zip(("call_tool", "eager"), call_both(toolset, tool, arguments_text(tool, required, name, value))):
                if not is_invalid_params(response, name):
                    wrong_accepted.append(f"{tool}.{name}={value} ({route}): {json.dumps(response)[:160]}")
check(not controls_failed, f"each tool with only its required arguments (and the ones a rule between arguments needs), of their types, is no -32602 error "
                           f"({len(controls_failed)} were: {controls_failed[:5]})")
check(checked > 500 and not wrong_accepted,
      f"{checked} wrong values over {len(tools)} tools, each a -32602 error that names its argument, through call_tool and "
      f"tools/call ({len(wrong_accepted)} were not: {wrong_accepted[:8]})")

section("the meta tools: call_tool's arguments must be an object, tool_name and toolset_name strings")
for arguments, wanted in [({"toolset_name": "trace-cpu", "tool_name": "trace_overview", "arguments": '{"hitch_threshold_ms": 0}'},
                           "arguments must be an object"),
                          ({"toolset_name": "trace-cpu", "tool_name": "trace_overview", "arguments": None}, "arguments must be an object"),
                          ({"toolset_name": "trace-cpu", "tool_name": "trace_overview", "arguments": [1]}, "arguments must be an object"),
                          ({"toolset_name": "trace-cpu", "tool_name": 5}, "tool_name must be a string"),
                          ({"toolset_name": True, "tool_name": "trace_overview"}, "toolset_name must be a string")]:
    answer = tool_json(meta("call_tool", arguments))
    check(wanted in str(answer.get("error", "")), f"call_tool {json.dumps(arguments)}: {wanted} ({str(answer)[:160]})")
answer = tool_json(meta("describe_toolset", {"toolset_name": 5}))
check("toolset_name must be a string" in str(answer.get("error", "")),
      f"describe_toolset with a number for toolset_name: toolset_name must be a string ({str(answer)[:160]})")
answer = tool_json(meta("call_tool", {"toolset_name": "trace-cpu", "tool_name": "trace_overview", "arguments": {}}))
check("No trace loaded" in str(answer.get("error", "")),
      f"call_tool with an object for arguments runs the tool, which reports that no trace is loaded ({str(answer)[:160]})")

for proxy in (search, eager):
    proxy.close()
report()
