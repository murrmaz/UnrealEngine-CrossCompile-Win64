# UnrealInsightsMCP tests

Scripts that test the UnrealInsightsMCP executable from the outside, the way MCP clients and the CLI use it: the
single-process stdio server, the stdio proxy and per-user daemon (`-mcp-proxy`), and the command line. Any developer
or AI agent should be able to run all of them, or a subset, from this file.

Keep this folder up to date: when a change to UnrealInsightsMCP adds or changes behaviour, add or update the test
that covers it, register it in `run_tests.py`, and update this file in the same change.

## Quick start

```
cd Engine/Source/Programs/UnrealInsightsMCP/Tests
python run_tests.py                      # tier "quick": no trace files needed, about 2 minutes
python run_tests.py --tier standard      # quick + standard: needs UIMCP_TEST_TRACE; UIMCP_TEST_GPU_TRACE is optional
python run_tests.py --tier full          # everything: also needs UIMCP_TEST_MEMORY_TRACE
python run_tests.py test_auth.py         # one script of this folder (or several); ./x.py or a path: as given
python run_tests.py --list               # the tests, their tier and what they need; pass a test with arguments
                                         # in quotes, as listed: python run_tests.py "test_cancel.py --single-process"
python run_tests.py --timeout 300        # stop and fail a script that runs longer (default 1800 s)
```

A script can also run on its own: `python -B test_auth.py` (`-B` keeps `__pycache__` out of the source tree;
`run_tests.py` does that itself). It prints `PASS` / `FAIL` lines per check and ends with `ALL PASSED` or `FAILURES:`.

## Requirements

- **The executable**, built from the same source:
  - Windows: `Engine\Build\BatchFiles\Build.bat UnrealInsightsMCP Win64 Development`
  - Linux (cross-compiled from Windows, or natively): `... Build.bat UnrealInsightsMCP Linux Development`
  - The tests use `Engine/Binaries/<Win64|Linux|Mac>/UnrealInsightsMCP[.exe]`, found from
    this folder. `UIMCP_TEST_EXE` overrides it.
- **Python 3.9 or later**, standard library only. On Windows the scripts also call `tasklist` and `powershell`.
- **Trace files** (optional; the tests or sections that need them are skipped without them):
  - `UIMCP_TEST_TRACE`: a small trace (tens of MB) with CPU and region events, for example a Lyra automation trace.
    Loaded, it must add at least 200 MB to the server's resident memory, which the memory-cap section of
    `test_session_registry.py` checks (a 65 MB file adds about 1 GB). It must have no GPU events for the no-GPU-data
    section, so it must be captured without the gpu channel: a `-nullrhi` run with `-trace=default`, as automation runs
    often are, still has a GPU queue, the null RHI's.
  - `UIMCP_TEST_MEMORY_TRACE`: a large trace (about 1 GB) with memory events (`-trace=memory,...`), so that memory
    queries and `trace_open` run for seconds and can be cancelled or interrupted.
  - `UIMCP_TEST_GPU_TRACE`: a trace with GPU events (`-trace=gpu,frame,cpu`), tens of MB, for example a few seconds
    of a client capture, from a real RHI: a `-nullrhi` run has a GPU queue but no GPU work, and `test_gpu_data.py`
    fails on it. Optional in the standard tier: without it, gpu analysis tests are skipped. A trace with gaps in its
    GPU data (the gpu channel turned off and on again during the capture) also runs the checks for more than one
    region. A client capture has GPU breadcrumbs; without them, the sections of `test_gpu_passes.py` on the passes of
    this trace are skipped.
  - `UIMCP_TEST_LOADTIME_TRACE`: a trace captured with the loadtime channel (asset-loading requests), for
    `test_asset_load_requests.py`; ideally one in which some requests never finished (a tail capture, or a trace that
    ended while loading), since the check of their order is skipped without them.
  - `UIMCP_TEST_ASSET_MEMORY_TRACE`: a trace with memory events and Asset metadata
    (`-trace=default,memory,assetmetadata,metadata`), for `test_memory_by_package.py`.
  - `UIMCP_TEST_OBJECTS_TRACE`: a UEFN memory snapshot, a trace with a UObject snapshot, for
    `test_object_metrics.py`; ideally one taken with its metrics collection, since the checks of the traced metrics
    are skipped without one, and with several snapshots, so that `snapshot_id` picks one of them.
  - `UIMCP_TEST_VERSE_TRACE`: a server trace captured with the verse channel (Verse sampling), for
    `test_verse_tools.py`, for example a Timing Profiler capture of a UEFN session's server (a few minutes is
    enough: the script analyses the whole capture three times, in two `trace_open` calls, and each call tree reads all
    of its Verse samples); ideally from a runtime
    that traces the file and line of Verse functions, with functions that share a name (closures, same-named
    methods), since the checks that tell them apart are skipped without them.
  - `UIMCP_TEST_LIVE_TARGET`: not a trace but the command line of an engine process to trace live, for
    `test_live_target.py`, for example:
    ```
    "<root>\Samples\Games\Lyra\Binaries\Win64\LyraEditor.exe" "<root>\Samples\Games\Lyra\Lyra.uproject" -game -nullrhi
    ```
    The script adds `-messaging`, a new `-InstanceId`, `-trace=default` and `-tracetailmb=64`, and kills the process at
    the end.
- **Memory:** `test_unread_cap.py` makes the daemon hold about 1.2 GB.

The variables (only `UIMCP_TEST_EXE` and `UIMCP_TEST_STATE_ROOT` have a default):

- `UIMCP_TEST_EXE`: the executable under test; by default the build output (above).
- `UIMCP_TEST_TRACE`: small trace with CPU and region events, adding at least 200 MB to the server when loaded (with no
  GPU events for the no-GPU-data tests, skipped otherwise: captured without the gpu channel, since a `-nullrhi` run has
  the null RHI's GPU queue).
- `UIMCP_TEST_MEMORY_TRACE`: about 1 GB trace with memory events.
- `UIMCP_TEST_GPU_TRACE`: trace with GPU events from a real RHI (not `-nullrhi`, which sends no GPU work).
- `UIMCP_TEST_LOADTIME_TRACE`: trace with asset-loading requests (the loadtime channel), ideally some that never
  finished.
- `UIMCP_TEST_ASSET_MEMORY_TRACE`: trace with memory events and Asset metadata (the assetmetadata and metadata
  channels).
- `UIMCP_TEST_OBJECTS_TRACE`: UEFN memory snapshot (a trace with a UObject snapshot), ideally with its metrics
  collection.
- `UIMCP_TEST_VERSE_TRACE`: server trace captured with the verse channel (Verse sampling).
- `UIMCP_TEST_LIVE_TARGET`: command line of an engine process (an editor in `-game` mode, or a game) that the
  live-target script launches and traces.
- `UIMCP_TEST_STATE_ROOT`: root of the tests' state directories, and of the logs of `run_tests.py`; by default
  `<temp>/uimcp_tests` on Windows, `<temp>/uimcp_tests-<uid>` on Linux and Mac. On Linux and Mac it must belong to the
  user, and the tests make it private (0700).

A relative path in these variables is taken from the directory that `run_tests.py`, or a script run on its own, is
started in.

## Isolation

The tests never touch the server of a real MCP client:

- Each test points `UNREAL_INSIGHTS_MCP_STATE_DIR` at a state directory of its own under `UIMCP_TEST_STATE_ROOT`,
  with a short idle grace (usually 3 s), so it starts its own daemons, which exit soon after the test.
- The server processes get no inherited `UNREAL_INSIGHTS_MCP_*`, `CLAUDE_CODE_SESSION_ID` or `CLAUDE_PROJECT_DIR`.
  Shells started from Claude Code inherit `CLAUDE_CODE_SESSION_ID`; a server started with it would share the calling
  conversation's trace session. `run_tests.py` removes both, and every script sets the conversation key itself.
- The tests only stop processes they started. `run_tests.py` runs each script on Windows in a job object of its
  own, and elsewhere in a session of its own, and cleanup identifies a server by its pid and its start time. A script
  that cannot be put in a job object runs without one, and a note under its result says so: the processes it starts
  are then not stopped with it.

On Windows the build cannot replace an executable that a running MCP client uses (link error 9001). Rename the
running executable aside (`UnrealInsightsMCP.exe` to `UnrealInsightsMCP.exe.old`), build, and delete the old file
once the clients reconnect with `/mcp`.

## Tiers

| Tier | Needs | Time (Windows) |
|---|---|---|
| quick | the executable | about 2 min |
| standard | `UIMCP_TEST_TRACE`; other traces for some sections | about 3.5 min more |
| full | `UIMCP_TEST_MEMORY_TRACE`, about 1.5 GB free memory; a trace or a target for two scripts | about 9 min more |

A tier also runs the tiers before it. `run_tests.py --list` lists the scripts of each tier, and each script's section
under "The tests" gives its tier and needs. The full tier's time includes about 2.5 min for `test_memory_by_package`,
and the target's start-up for `test_live_target`.

Run at least the quick tier before shelving a change to UnrealInsightsMCP, and the full tier before submitting a
change to the server, the proxy, the daemon or the protocol code.

## The tests

Many checks reproduce a bug that was fixed, and fail on a build without the fix; the script docstrings and section
titles name the behaviour. Each script's section gives its tier, its platforms and what it needs besides the executable
(as `run_tests.py --list` prints them), then what it checks.

### `test_cli_usage.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

- Mode selection by the first argument
- `-help` and the usage of every mode
- Exit codes of wrong mode arguments and of `-help` or `-version` with other arguments (1), and of the CLI (2 for a
  missing trace)
- `-abslog=<file>`: the single-process server writes the engine log to the file, and `-abslog` before `-mcp-daemon` is
  removed before the mode is chosen, and the daemon writes and closes the file too

### `test_proxy_daemon.py`

**Tier:** standard<br>
**Platforms:** all (section H as a launcher per platform)<br>
**Needs:** `UIMCP_TEST_TRACE`, `UIMCP_TEST_MEMORY_TRACE` for some sections

Proxy and daemon end to end:

- Piped batch order and exit code, `initialize` answered by the proxy (also with no daemon reachable), conversation and
  workspace keys
- Daemon lifecycle, its grace bounded on both sides, the 10 s startup grace of a daemon no proxy connects to
- Cold and warm start, one daemon for several proxies, memory
- Per-conversation trace sessions, two clients of one conversation at once, reconnect within the grace, expiry after it
- Eager and tool-search proxies on one daemon, and what each may call
- Hello rejections
- A daemon killed during `trace_open`
- An orphaned proxy with stdin still open, and why it exits
- The single-process server
- Grace 0, oversized hello, a stale state file whose port the proxy never tries, one whose pid lives and whose port
  never answers (one hello timeout, then the new daemon), a daemon that cannot write its state file (exit 1)
- The CLI next to the server modes

### `test_session_tools.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_TRACE` for the sections with a trace

The trace-session toolset (`trace_close`, `server_info`):

- The tool inventory in both tool modes (the eager list is `trace_open` and the tools of every toolset, not a fixed
  count)
- Every `server_info` field, against `initialize`, the executable and the daemon's state file
- `-version` prints the same, and is an error with other arguments
- `trace_close` with and without a trace, in the single-process server and in the daemon, where it closes only the
  caller's trace
- The memory of a closed trace, or of a conversation's trace freed after its grace, goes back to the OS

### `test_session_registry.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_TRACE`

The session registry:

- `trace_open` returns a `session_id` and leaves the earlier traces loaded
- `trace_sessions` lists them, with the current one
- A `session_id` names the trace a tool works on, also for a tool with a closed parameter set, and an unknown one is an
  error
- `trace_close` frees one trace by id
- `trace_compare_frames` compares two traces by timer name
- Two conversations of one workspace share the loaded traces, each with its own current trace, and another workspace
  sees them only with `all_workspaces`
- The only loaded trace serves a conversation without a current one and becomes its current trace once a tool has worked
  on it (not after `server_info`, the meta tools or a call rejected as invalid params), and several make it an error
  that names them
- The session caps, by count and by resident memory (absolute, or a percentage of the physical memory), free the least
  recently used trace that no connected conversation has as its current one, before a trace loads and again once its
  memory counts, and never for a file that does not exist, is not a trace, or ends inside or with its trace header (an
  error too)
- A trace with a header and no complete event (cut inside its first packet's header or inside its first event) is an
  error that leaves no session, as is one with an unknown transport version, which names the analysis engine's error
- A trace with an event of an unknown uid between two scopes loads the first, with the engine's warning, at which it
  stops, and one with bytes after its events loads them, with the engine's warning that data was left
- The first 4 MB of `UIMCP_TEST_TRACE` load
- A trace nobody holds goes after the grace, unless calls keep naming it, with `session_id` or as the trace range B of a
  compare comes from

### `test_gpu_data.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_GPU_TRACE` for the sections with GPU data

The GPU data of `trace_open` with `include_gpu`:

- `trace_gpu_queues` lists the queues, with some work or wait
- The analyzer's per-queue `NumDraws` counters reach `trace_counter_values`, with samples for each queue with work
- No `warnings` key in the `trace_open` answer for good GPU data, and with gaps in the GPU data (more than one region in
  `trace_gpu_overview`) the region warning first, with the region count
- No warning for breadcrumb metadata that cannot be decoded
- `include_gpu` and `has_gpu_data` true in the `trace_open` answer

Values are compared within one run, not with fixed counts. Skipped without `UIMCP_TEST_GPU_TRACE`; fails on a `-nullrhi`
trace, which has no GPU work, and says so.

### `test_gpu_tools.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_GPU_TRACE` for the sections with GPU data, `UIMCP_TEST_TRACE` (no GPU events) for one section

The trace-gpu toolset (`trace_gpu_queues`, `trace_gpu_frame_summary`, `trace_gpu_overview`):

- The registry (the three tools, and `trace_gpu_pass_summary` and `trace_gpu_pass_breakdown`, which
  `test_gpu_passes.py` checks), the toolset text and the parameters
- The answer keys and distributions
- The per-queue values of the tools against each other
- Adjacent windows add up, and windows outside the GPU data are clamped to it
- No queue busy more than 100% of the time, and each Graphics queue at most the GPU time
- The budget counts and the worst frames
- The overview's keys and capabilities, its queues and frame values equal to the other two tools, its warnings, its
  regions (each one against the frames, the first one from the first frame's start, and no work between two), and its
  GPU counter names, which `trace_counter_values` finds
- -32602 for bad or unknown arguments, and argument names in any case
- The errors with no trace, without `include_gpu` and with no GPU data, where the overview answers `gpu_data` `"none"`
  instead

Values are compared within one run, not with fixed counts. Without `UIMCP_TEST_GPU_TRACE`, only the registry, no-trace
and no-GPU-data (`UIMCP_TEST_TRACE`) sections run.

### `test_gpu_passes.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_GPU_TRACE` (with GPU breadcrumbs) for the sections with GPU data, `UIMCP_TEST_TRACE` (no GPU
events) for one section

`trace_gpu_pass_summary` and `trace_gpu_pass_breakdown` of the trace-gpu toolset: the top GPU passes of each queue over
a time range, and the time and the draw events inside GPU scopes given by name, grouped by material, mesh or both.

With no trace file: the parameters of both tools (`pass` is an array of strings, and required), and the
error with no trace.

On a captured trace (`UIMCP_TEST_GPU_TRACE`), with values compared within one run, not with fixed counts:

- The keys of the answers, of a queue, a pass, an entry and a draw group, with the range and the queues of
  `trace_gpu_queues` and the frame count of `trace_gpu_frame_summary`
- `top_n` and the order of the passes
- The scopes outside the scene scope of a queue (`outside_scopes`, `outside_scope_count`): the keys of a pass, the
  order, `top_n` and `filter` as for the passes, each list on its own; their busy and wait time add up, with the
  passes, to at most the queue's
- The values of a pass, an outside scope or an entry against each other: its frames, its time per frame (min, avg,
  max), `ms_per_frame`, and its busy and wait time, which add up to at most the queue's in `trace_gpu_queues`
- One entry per name and queue, in the order of the names, then of the queues; each pass of `trace_gpu_pass_summary`
  has an entry with at least its frames, time and draws
- Adjacent windows add up (a pass counts in the GPU frame it begins in), and a window with no frame is empty
- `filter`, and `queue`: a queue type, a queue name or `all`
- A name that is not in the trace (`queue` null and `frame_count` 0)
- -32602 for a missing or bad `pass`, a bad `group_by` and unknown arguments, and argument names in any case; an
  unknown queue is a tool error that lists the queues (`test_argument_types.py` has the wrong types)
- The errors without `include_gpu` and with no GPU data

On traces the script writes with `trace_writer.py`, with exact names and values:

- GPU breadcrumbs whose metadata cannot be decoded (an array value, a `{"Frame": N}` map, a string that goes past the
  end of the metadata, bytes that are not CBOR): `trace_open` warns, with the count per queue
- `trace_gpu_pass_summary` names a pass by its timer name, then its values, then its format in square brackets, for
  each type of value, with the special cases
- On a queue with no scene scope, the passes are the children of its Frame breadcrumbs, with a warning; `ParallelDraw`
  and an `RDGEvent` with a pass inside are looked through, an `RDGEvent` whose draws are in a `ParallelDraw` is a
  pass, a draw is no pass, and `draw_count`, `busy_ms`
  and `wait_ms` have exact values
- The scopes outside the scene scope: a child of a Frame breadcrumb or of a scope that holds the scene scope, at
  one or two levels, and a scope under no other one; never a Frame breadcrumb, a draw, or a scope inside an outside
  scope; an `RDGEvent` and a `ParallelDraw` are not looked through; a name that is also a pass has a row in each
  list; `filter`, `top_n` and a window; on a queue with no scene scope, a scope under no Frame breadcrumb; a window
  that starts inside a scope of an earlier frame that holds two scene scopes
- A pass counts whole in the GPU frame it begins in, in both pass tools: also when its scene scope began in the frame
  before, and when it ends in the next frame, with the draws under it that begin there; a child scope is found by its
  name in the frame the child begins in
- A range whose first breadcrumb is inside a pass of the frame before: a pass that begins in the range still has its
  draws of the next frame
- A scope inside a scope of the same name that began in the frame before is no instance in `trace_gpu_pass_breakdown`,
  so two ranges add up to the whole
- `time_ms` of a pass with another time in each frame; passes with equal times are in the order of their names, and
  draw groups with equal times in the order of their material, then of their mesh
- A draw with a LOD in its format (`%s %s LOD%d (%u instances)`), also the LOD -1, has its material, mesh and instances;
  a draw with more values than its format is `(unknown)`
- Scopes with no end are ended when the next Frame breadcrumb begins: the pass with no end has a row, up to that
  time, and the passes after it count
- In a trace with a gap in the GPU data, the pass tools use only the first region: a range past it is cut, with a
  warning, and a range after it gives an empty answer
- The breadcrumbs after the first region are not used: a scene scope after the gap is not the pass parent of a queue,
  and a draw after the gap does not count in a pass of the first region that has no end; that pass ends at the end of
  the first region
- `trace_gpu_pass_breakdown`: nested scopes with one name, and a name or a draw in two places; the draw groups by
  material, mesh and both, and `top_n`; the busy and wait time; a range and a trace with no draws; a name in another
  case is not found, an `RDGEvent` pass, `Frame`
- Breadcrumbs with no GpuWork give the error of `trace_gpu_frame_summary`, and GPU work with no breadcrumbs gives the
  no-breadcrumbs error, in both tools

Without `UIMCP_TEST_GPU_TRACE`, the registry, no-trace, no-GPU-data (`UIMCP_TEST_TRACE`) and written-trace sections run.
When `UIMCP_TEST_GPU_TRACE` has no GPU breadcrumbs, only the no-breadcrumbs error of both tools is checked on it, and
the other sections on its passes are skipped.
On a trace with gaps in its GPU data, the pass tools use only the first region, so `trace_gpu_queues` and
`trace_gpu_frame_summary` are asked for that region, and a range past it has one more warning.

### `test_object_metrics.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_OBJECTS_TRACE` for the sections with a snapshot, `UIMCP_TEST_TRACE` (no UObject snapshot) for one
section

`trace_object_metrics` (trace-objects), a snapshot's metrics as the Snapshot Metrics window shows them:

- The tool, its parameters and the texts that name the metrics
- `snapshot_id` must be a whole JSON number (not infinity) and `filter` a string, both checked before the trace (-32602
  also with no trace loaded)
- The no-trace, no-object-analysis and no-snapshot errors
- The answer, snapshot and metric keys, the collection status with `metrics_collection_id` and `collection_reason`, each
  unit's value type
- The five computed `Snapshot.*` values once each, their total, and their sums against `trace_object_overview`
- The order by name prefix, then name, without case
- The note
- `display_info` once per metric, consistent with `enum_name`, and equal to the engine's `BaseUnrealInsightsMetrics.ini`
  for an executable in an engine tree
- `filter` in any case
- `snapshot_id` for one snapshot or all, an unknown id (also 2^32, which must not wrap to snapshot 0) an error that
  lists the ids
- `session_id`

Without `UIMCP_TEST_OBJECTS_TRACE`, only the registry, no-trace and no-snapshot (`UIMCP_TEST_TRACE`) sections run.

### `test_verse_tools.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_VERSE_TRACE` for the sections with a capture

The trace-verse toolset:

- `list_toolsets` and `describe_toolset` (the four tools, each with its parameters, their types and the required ones,
  `trace_verse_calltree`'s `function_name`; `trace_verse_summary`'s four `sort_by` values)
- `trace_open`'s boolean `include_verse`
- Each tool's error with no trace loaded

On a real server capture (`UIMCP_TEST_VERSE_TRACE`), what holds for any capture:

- `trace_open` counts the Verse samples with and without `include_verse`, and the tools ask for it without
- `trace_verse_summary`'s rows come by time, its sample counts add up, and each row has a file, a definition line,
  exclusive within inclusive time, the maximum within the total and the average times the count within its rounding
- `trace_verse_timeline` counts the same samples
- The call tree of the function with the most time, picked by its file and line, has its summary row's times and sample
  counts, only candidates with that file and line, and callers and callees with file and line
- Of a name with more than one row, the call tree shows its row with the most time and lists its rows as candidates by
  time, and `file` and `definition_line` pick each row (5 names and 5 rows at most, the ones with the most time, of the
  rows with a file and line of their own; a name with more functions than a call tree compares is skipped, and a capture
  without such names or rows says so with `skipped:` lines)
- `trace_verse_lines` comes by time and has a line for every bytecode sample, each of a summary row, within the trace's
  native samples and time
- The call tree's errors for an unknown name and file

Without `UIMCP_TEST_VERSE_TRACE`, only the registry and no-trace sections run. Exact values are checked on the synthetic
traces of `test_synthetic_traces.py`.

### `test_tool_fixes.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_TRACE`

Fixes to the existing tools found by the full-tool sweep:

- A malformed argument is a protocol error with no trace loaded
- `trace_open` counts frames per type
- `trace_frame_details` and `trace_compare_frames` reject negative, inverted and out-of-range frames instead of clamping
  them, take integers only, and echo the frames they used
- `frame_type` must be `game` or `render` in the four frame tools
- `trace_regions` caps and sorts its list (`top_n`, `sort_by`) and summarizes per name (`group_by_name`), and checks its
  arguments by type, whatever the case of their names, with finite window times only
- `hitch_threshold_ms` must be a finite number above 0
- `avg_fps` has two decimals, like `trace_overview`
- The log tools take `veryverbose`, reject an unknown verbosity, label a message without a category alike, filter by a
  category label and report the microsecond times of the CLI's log records
- The eight net tools give one no-net-data message

### `test_asset_load_requests.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_LOADTIME_TRACE`

`trace_asset_load_requests` on a trace with the loadtime channel:

- Strict JSON
- A request that never finished has `duration_ms` -1 and `unterminated` true and sorts last by duration (a trace without
  such requests skips that check)
- A finished request ends within the trace
- The window selects the requests in flight within it
- `packages[]` only with `max_packages_per_request`

### `test_export_stream.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_TRACE`

- `trace_export_stream` writes the CLI's output unchanged: the same bytes as the CLI for the same arguments (the CPU
  scopes of the timers named *Tick*), with the file's byte and record counts, in at most twice the CLI's time plus 3 s,
  so a drain of the child's pipe that throttles the export fails
- It does not overwrite a trace file: an `output_path` naming the loaded trace (by its path, through `sub/..`, or in
  upper case where the file system ignores case), another trace, or a trace the server cannot read is invalid params and
  leaves the file unchanged
- A file that is no trace is overwritten, and where the file system tells case apart the loaded trace's name in upper
  case is a new file

### `test_cancel.py`

**Tier:** full, run twice: as is, and with `--single-process`<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_MEMORY_TRACE`

`notifications/cancelled` for:

- Running and queued requests
- String ids (case and type)
- The `trace_export_stream` child and its partial file
- The export child of a killed daemon, which exits so that a new daemon starts (proxy run)
- A hello welcomed while a long request runs
- Cancels of another client that never reach this one's requests
- Idle CPU
- Exit at EOF
- A server that works through the uncancelled memory queries (CPU time at least 0.8 of their run time) instead of
  waiting between their results

Run once through the proxy and once with `--single-process`, which checks how a cancel arrives there and leaves the
growth, export and other-client cancels to the proxy run (once a cancel has arrived, the server code is the same).
Skipped if the trace's queries end too soon to cancel.

### `test_progress.py`

**Tier:** full<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_MEMORY_TRACE`

MCP progress:

- A `tools/call` with `_meta.progressToken` gets `notifications/progress` with that token, of the same JSON type, while
  it runs: none in its first second and at most one a second, the progress growing with each, and none after the
  response
- `trace_open` reports the bytes read of the trace file, with `include_memory` its two analysis passes making one total,
  twice the file's size; a memory query (through `call_tool`, with a number token) the allocations scanned, and
  `trace_export_stream` the bytes written, with no total
- A call without a token, or with an object as its token, gets none, and a cancelled call none later than 0.5 s after
  the cancel

Through the proxy, and `trace_open` once with the server started with no arguments. The query and export sections are
skipped if they end within 1.5 s.

### `test_memory_growth_group_by.py`

**Tier:** full<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_MEMORY_TRACE` for the sections with a trace

`trace_memory_growth`'s `group_by`, `sort_by`, `top_groups_n`, `max_frames`, `include_lifetime` and
`wait_for_symbols_ms`:

- A malformed value of any of them, or a wait over 60000 ms, is a -32602 error with no trace loaded, and a
  well-formed call then reports that no trace is loaded
- The defaults keep the answer: the same keys and values, also with the defaults spelled out; `wait_for_symbols_ms`
  adds only `symbols_pending`, with a warning while frames are still pending
- `group_by` `root_heap`: named groups in place of the tags, adding up to the tags' totals, largest first;
  `top_groups_n` keeps the largest and `group_count` counts them all
- `group_by` `callstack`: all the callstacks add up to the same totals; the top groups come by bytes or, with `sort_by`
  `count`, by allocation count (which orders the tags too), each with its `callstack_id`, its `top_tag` and at most
  `max_frames` frames of module, function, file and line; `tag_filter` applies as it does to the tags; no tag holds
  more of a group than its `top_tag`
- The top allocations' callstacks (`group_by` `tag`): no frame is named `Unknown`, the symbol resolvers' name for a
  failed lookup; each frame is the same function or `0x<address>` as in its callstack group (those of the 50 largest
  groups, with all their frames), and the warnings count the frames left as addresses
- `include_lifetime` with rule `AafB`: every allocation is freed, the game-frame and the time buckets each add up to
  the freed allocations, `window_frames` and `window_seconds` give the window's length, and each tag's buckets add up
  to its own freed allocations
- `include_lifetime`'s buckets: windows of rule `AafB` 1% under each time bucket's lower bound (1 ms, 10 ms, 100 ms,
  1 s) put every lifetime under it, and windows of rule `aABf` 1% over it put every freed lifetime over it; the
  game-frame buckets agree with the game frames that start in the window
- `include_lifetime` on growth by callstack: freed and never-freed allocations add up to the growth, and each group
  carries its lifetime summary

The two default answers are compared with their callstacks, and the top allocations' callstacks with the callstack
groups' frames, only if no frame is still pending symbol resolution after a wait of up to a minute; the warnings are
checked against the top allocations' frames only if none of those is pending. A top allocation whose callstack is not
one of the 50 largest groups is not compared. With a trace that has no game frames (captured without the frame
channel, as with `-trace=memory` alone), `window_frames` is checked to be 0 and every freed allocation to be in
`same_frame`. With a trace that has no callstacks (captured without the callstack channel, as with
`-trace=memory_light`), the callstack groups are checked to be one group, named `(no callstack)`, with no frames, and
the top allocations' callstacks are not checked, nor are they when none of the top allocations has a callstack.
`tag_filter` matches part of a tag path, so the `top_tag` check takes a tag's own bytes as its `tag_filter` answer less
those of the longer tag paths that contain it. It queries the tags that could hold more of a group, largest first,
until the bytes left are no more than the top tag's: at most one query per tag path. Allocations take the time of the
trace's last memory marker (one per 4096 memory events), so a window of the bucket checks that holds no freed
allocation moves on by its own length, up to 32 times and not past the trace's end.

### `test_memory_by_package.py`

**Tier:** full<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_ASSET_MEMORY_TRACE`

`trace_memory_by_package` on a trace with Asset metadata:

- At one time every package, with its bytes and allocation count, is the CLI's (`-logger=MemoryPackages -rule=aAf`),
  less its N/A group of allocations without Asset metadata
- `top_n` keeps the largest packages, in order
- `package_filter` is a case-sensitive substring
- The lifetime and sampled range passes give the same series and peaks, each sample is the single-time result at its
  time, and `group_by` `mount` adds up each mount's packages

### `test_live_tools.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** the executable only

The `trace-live` toolset without a target:

- The daemon hosts MessageBus (messaging starts on the first live call and logs to the daemon log) and leaves on its
  grace afterwards
- `describe_toolset` lists the ten live tools
- They wait as long as asked (`trace_stop` with `auto_open` and a `store_port` too, and `trace_snapshot` with mode
  `store` and a `store_port` before it asks that store, a listener of the script on that port getting no connection, on
  the default store port without starting a trace server (skipped when a store answers on 127.0.0.1:1989), and with mode
  `target_file`, a `path`, `auto_open` and `open_options`, creating nothing)
- Their arguments are checked by JSON type in both server modes (`inf` and `nan` too):
  - `trace_start` needs a `destination` (`file`, `host` or `recorder`) and takes only that destination's arguments, a
    relative recorder path cannot lead out of the `Recordings` folder, a path cannot hold a NUL or a DEL, and on Windows
    a recorder path cannot be drive-relative
  - A control tool's `wait_s` must be above 0
  - `open_options` must name `trace_open`'s options, with their types
  - `store_port` must be a port number, and goes with `auto_open`, which its errors say
  - `trace_snapshot`'s `mode` is `auto`, `target_file` or `store`, its `path` goes with `target_file` or `auto` and
    follows the recorder's rules, its `store_port` goes with `store` or `auto`, `path` and `store_port` do not go
    together, and it takes no `max_tail_bytes` yet
- `trace_start` to the recorder for an instance that does not answer creates no file
- The single-process server and a daemon with `UNREAL_INSIGHTS_MCP_ENABLE_MESSAGING=0` refuse them
- The daemon log says recording a target on another computer is off, and on with
  `UNREAL_INSIGHTS_MCP_ALLOW_REMOTE_RECORDING=1`
- The idle daemon holds under 150 MB

### `test_live_target.py`

**Tier:** full<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_LIVE_TARGET`

The `trace-live` tools against the process `UIMCP_TEST_LIVE_TARGET` starts, launched as an agent would launch it
(`-messaging`, a pinned `-InstanceId`, `-trace=default`, a 64 MB tail):

- `trace_targets` finds it by instance id and by process id, with its session details
- `trace_target_status` reports its tail, channels and presets
- `trace_start` traces it to a file, with the channels it turned on, and refuses a second start
- `trace_channels`, `trace_pause` (a second pause sends nothing, and without a trace it is refused), `trace_resume` and
  `trace_bookmark` act on that trace
- `trace_stop` ends it, turns channels off and loads the file (`auto_open`)
- `trace_start` to a trace server (a TCP listener of the script) sends the trace there, and `trace_stop` ends the
  connection, its `auto_open` saying that no trace store has the trace, and with `store_port` that no store answers on
  that port
- `trace_stop`'s `auto_open` finds a trace sent to the UnrealTraceServer on this computer (the one the target's engine
  starts as it starts; skipped when no store answers on 127.0.0.1:1989) in its store, waits for the server to close the
  file and loads it, and the script then deletes that trace from the store
- `trace_start` to the MCP recorder has the target send its trace to the daemon, which listens on 127.0.0.1 only for a
  target on this computer and writes the trace to the path given, `trace_targets` shows the recorder receiving,
  `trace_stop` waits for the recorder to close the file (complete: every byte received in it) and loads it, a start to
  an existing file without `truncate` is refused before the target is told anything, and with `truncate` the file, first
  made far larger, is overwritten and holds that trace only
- `trace_snapshot` writes the target's tail to a new file in the `Recordings` folder (by default, its name ending in
  `_snapshot`, or at a relative path; either with the time `-tracefiletimestamps` adds), complete, and loads it
  (`auto_open`)
- A snapshot starts no trace, one of a target that traces leaves its trace going (the target keeps the trace's
  destination, or the snapshot warns that it forgot it), and one to an existing file, or to a path that a file has with
  the time `-tracefiletimestamps` adds, is refused, as are a path that is not ASCII or too long for the runtime, and
  `store_port` when mode `auto` picks a file (all skipped when the state directory's path is not ASCII)
- With mode `store` it goes to 127.0.0.1:1981, the UnrealTraceServer on this computer (which the daemon starts when no
  store answers; skipped when the running server reports another recorder port than 1981, when `UIMCP_TEST_LIVE_TARGET`
  gives the target a `-tracesessionguid`, and, when no store answers on 127.0.0.1:1989, when an UnrealTraceServer runs
  (it serves another store port), when the processes cannot be listed, or when UnrealTraceServer's settings on this
  computer, as it reads them, give another store port than 1989 or another recorder port than 1981), whose store gives
  its file once closed, which loads, and the script then deletes it from the store
- A relative path goes under the target's Profiling folder, and stopping a paused trace warns that its paused channels
  stay off
- Without a path, the recorder writes to the `Recordings` folder of the state directory, and the daemon's shutdown sends
  the target a stop first, so the recorder's file is complete and opens
- Once it is gone it drops out of the list, and the daemon forgets it once the controller drops it

Needs UDP multicast between the processes.

### `test_requests.py`

**Tier:** standard<br>
**Platforms:** all<br>
**Needs:** `UIMCP_TEST_TRACE` for one section

- A response to a closed stdout is reported (single process)
- Conversation keys match exactly, case included
- A request id that is neither a string nor a number gets one response, the daemon's

### `test_auth.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

- Exact token match
- The welcome carries the daemon token, matched exactly, and the proxy rejects a listener without it
- Hellos over 64 KB
- A hello that never ends is closed after the daemon's 10 s limit
- A welcome that never ends, fast (64 KB limit) or slowly (the proxy's 10 s limit)

### `test_connection_limits.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

- Connections without a valid hello (made during the grace) don't keep the daemon alive
- At most 16 wait for their hello (the oldest is closed), and a proxy still gets in
- A client's requests queued behind a long one (`trace_targets` for 5 s) are bounded: past 256, or past 16 MB of lines
  counted in UTF-8 bytes, a request gets a -32000 error at once and a line that is not JSON the parse error, and
  requests are queued again once the queue drains
- A request line over 4 MB ends that client's connection, with the proxy's error for its request, and the daemon still
  answers another proxy
- The single-process server queues all 300 pings sent behind `trace_open` (with `UIMCP_TEST_TRACE`)

### `test_daemon_handover.py`

**Tier:** quick<br>
**Platforms:** all (matters on Windows)<br>
**Needs:** the executable only

- A new daemon waits for the lock of a daemon that is shutting down
- The state file is replaced while a proxy holds the old one open

### `test_stalled_client.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

- A client that stops reading, with its socket full, doesn't delay the other clients of the same daemon

### `test_unread_cap.py`

**Tier:** full<br>
**Platforms:** all<br>
**Needs:** about 1.5 GB of free memory

- A client that never reads is dropped once its unread responses pass 1 GB (the daemon holds 900 to 1600 MB, where
  measurable), the daemon survives that, and still exits on its grace

### `test_log_rotation.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

- A daemon that lost the start race leaves the log alone
- A daemon of another build that rotates it keeps the running daemon writing to `daemon.log`

### `test_performance.py`

**Tier:** quick<br>
**Platforms:** all (CPU times on Windows, Linux)<br>
**Needs:** the executable only

- Round trips through the proxy (median under 5 ms) and idle CPU of the proxy and the daemon (under 0.2 s in 10 s)

### `test_synthetic_traces.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

The analysis of data no capture has, from traces the script writes with `trace_writer.py`:

#### Regions

- A region keeps the name and times of its events, also in a build without checks (Test, Shipping)

#### Counters and Stats

- `trace_counter_values` finds the first counter of a trace (id 0) when it has no samples
- Past 10,000 Counters counters, Stats counters still have ids of their own
- A trace with more than 65,536 counters keeps them all
- A Stats batch ends at a varint longer than 10 bytes or at an op the decoder does not know, without a sample
- Increment, Decrement and Add change a Stats counter's value and Set replaces it, for integer and float ops, in time
  order whatever order their batches come in, and an integer value stays exact past 2^53
- A counter the runtime clears every frame starts each game frame at 0, not each rendering frame, also when a batch
  comes after later game frames and when the stat's Stats.Spec comes after its first batch

#### Object snapshots

- `trace_object_metrics` answers for a snapshot without objects
- A snapshot's objects have inclusive sizes, their own plus their inners', in `trace_object_instances`, an object whose
  outer is missing is counted in `trace_object_overview`'s `outer_missing_*` with its inners, and the traced totals of a
  snapshot traced with totals are compared with the inclusive sizes in `totals_check`, the difference on the object and
  class that hold it, and with no `totals_check` for a snapshot without them

#### CSV frames

- CSV frames, in `trace_csv_frames` and in the CLI's `-logger=CsvFrames` records, in time order: one per engine frame,
  at the earliest start of its breadcrumbs (not again for another thread's copy, nor for a nested one), a new capture's
  frames numbered from the start again, a Frame scope that ends before its metadata event keeps its CSV frame, and one
  still open at the end of the trace keeps its start
- From a start time, the frames that start from there (`start_time`, `-timeA`), not a frame at a later copy
- The CLI ignores `-timers` in this mode

#### Frame tools and the timing call tree

- The frame tools (`trace_frame_details`, `trace_hitch_analysis`, `trace_compare_frames`) rank the timers of the frame
  type's own thread by default (GameThread for game frames, the render thread for render frames), a `thread` named in
  any case, `Thread_<id>` for a thread the trace does not name, or `all`, where a worker's idle wait comes first, with
  every thread's timers, and an unknown thread is an error that lists the trace's threads, the most scopes first (one
  without a name as `Thread_<id>`)
- An empty `thread` is invalid params
- Their timer rows have a `timer_id`, the same for a timer in each tool, and for a name two timers share (two Frame
  timers, of the game and the render thread) `trace_timing_calltree` lists both as candidates and picks the one with the
  most time, or the one of its `timer_id`
- `trace_timing_calltree` tells a root scope from one under the first timer (id 0)
- A timer that a coroutine has open when it suspends is begun again under its name when the coroutine resumes on
  another thread (numbered resumes, in `CpuProfiler.EventBatchV5`), also a timer with metadata, and a resume analyzed
  before its suspension

#### Net

- `trace_net_huge_object_breakdown` reports the depth asked for, and nothing for a depth past the deepest level (255)
  instead of a shallower one
- `trace_net_replication_breakdown` gives the bytes of each replicated property under the object type that owns it and
  of each RPC under the object type it targets, with the totals (`property_bytes`, `rpc_bytes`), and a `filter` that
  matches no type lists no object type but keeps `rpc_bytes`
- `trace_net_waste` gives the Iris type stats of each category (poll and write counts, bytes, and the poll, send and
  bandwidth waste percentages) and their totals, over all connections, with the connection and packet counts, and with
  `type`, in any case, that type's property polls, or none and a note for an unknown type

#### GPU

- A GPU queue without GPU scopes, as a `-nullrhi` run traces it, also with a work end without its begin: `trace_open`
  warns, `trace_gpu_overview` answers `gpu_data` `"empty"`, and `trace_gpu_queues` and `trace_gpu_frame_summary` give
  the same warning, which names `-nullrhi` only for a `-nullrhi` run
- GPU work only in GPU frame 0 (which the GPU tools leave out), before the queue's first frame boundary and after one
  that ends the engine's frame 0: the same answers say the trace has no GPU times because of it, not that it has no GPU
  scopes, and `gpu_data` is `"available"`
- GPU scopes before their queue's QueueSpec, on a queue without one (also next to work only in GPU frame 0) and in a
  trace without any: `trace_open` and `trace_gpu_overview` warn that they were dropped and that no interval was kept,
  not that all are in frame 0, and `gpu_data` is `"available"`, or `"none"` in a trace without any QueueSpec, where the
  overview gives the warnings after the no-GPU-data one
- `trace_gpu_queues` gives the same warnings, and `trace_gpu_frame_summary` gives them, joined, as its error
- GPU frames with exact times on several queues and two GPUs: the frame start on GPU0-Graphics0 and its fallbacks, the
  GPU time cut at each GPU's first Graphics work, the spans and regions, and the frames left out (a lost scope, the last
  frame)

#### Verse

- The trace-verse tools on Verse sampling as the current runtime traces it: `trace_open` without `include_verse` counts
  the samples and the tools ask for it, and a trace without samples has none
- `trace_verse_summary` has a row per name, file and definition line (a function, its closure and a function of another
  file that share a name), with each row's count, inclusive, exclusive, maximum and average times and sample counts from
  the samples' spans, a native with no file and line 0, a function declared after its samples by its name, each
  `sort_by`, `top_n`, `filter` and a time window that cuts spans (whose sample counts are of the samples taken in it,
  while the rows' are of the samples whose spans reach into it)
- `trace_verse_calltree` narrows functions that share a name by `file` (an exact file before files that contain it, in
  any case) and `definition_line`, shows the one with the most time (the lowest line on a tie: in a time window, and
  among functions without samples), lists `candidates` up to `top_n` of `candidate_count`, gives callers and callees
  with their file and line, also cut at `top_n`, prefers an exact name to names that contain it (in any case), compares
  as many as 256 functions, and gives its errors (no match, no match with the filters, more than 256 matches, an empty
  name as a protocol error)
- `trace_verse_lines` gives lines by time and cuts them at `top_n`, reads lines and offsets of more than one byte, puts
  a native sample's line on the function that made the call, leaves out one without a line, and cuts lines at a time
  window
- `trace_verse_timeline` counts per window from the first sample or from `start_time`, widens windows that would number
  more than 2000 (to the span over 2000, which makes 2001), and a window without samples is an error
- On samples from an older runtime (no definition file or line, no `RunningSince`), no file, line 0, spans of 1 ms
  either side split at the midpoint, the lines' times split the same way, and the time between two samples of a function
  that no sample covers is its own

### `test_object_references.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

The trace-objects reference tools on a snapshot traced with references, from a trace the script writes with
`trace_writer.py`, shaped like a small UEFN island (a level with placed and spawned actors, project and Fortnite assets,
a Verse object, an FGCObject):

- Without references, `trace_object_liveness`, `trace_object_references` and `trace_object_whatif` say how to take a
  snapshot with them
- `trace_object_liveness` without `owner_prefix` reports reachability only: the permanent pool, the garbage pending GC,
  and the reachable objects
- With the island's mount: content (owner chains add the spawned guard by default), held only by content and held
  anyway, with their object counts and bytes; `include_owned` false leaves the guard out; an unknown mount reports
  `content_rule_resolved` false and stays reachability only
- `top_retaining_all` includes the FGCObject, and `include_external` false leaves it out
- `trace_object_references`: the device references the mesh through its labelled member, the chain from the root set
  goes world, level, device, mesh, and the mesh retains its own bytes; a cluster member names its root in
  `cluster_root` and retains 0, and the root retains the whole cluster
- `trace_object_whatif`: removing the device frees what only it holds and the guard it spawned; without
  `include_owned`, the guard stays; `still_loaded` names the mesh the player pawn shares; `include_inners` false
  leaves the guard's component out; the result reports the summary's skipped referencers and untraced references
- `trace_object_export`: one row per object, with the spawned guard as a content actor, the Fortnite mesh held only by
  content and the garbage unreachable; a name with a quote and a comma stays one field; it refuses to overwrite a
  trace file, and refuses a path with a NUL without emptying the file before it

### `test_argument_types.py`

**Tier:** quick<br>
**Platforms:** all<br>
**Needs:** the executable only

Every tool reads its arguments by JSON type:

- For each property of each tool's input schema, a value of another type, a null, an integer argument with a fraction or
  past the int32 range and a number that is not finite (`inf`, `nan`, `1e9999`) is a -32602 error that names the
  argument, with no trace loaded, through `call_tool` and through the eager `tools/call` (`trace_object_metrics` takes a
  null `snapshot_id` or `filter` as not given, and any whole `snapshot_id`)
- The meta tools: `call_tool`'s `arguments` must be an object (not JSON text), its `tool_name` and `toolset_name`
  strings, and so must `describe_toolset`'s `toolset_name`

### `test_cli_fatal_error.py`

**Tier:** quick<br>
**Platforms:** all (the SIGTERM section on Linux, Mac)<br>
**Needs:** the executable only

A fatal error in the CLI, which `UNREAL_INSIGHTS_MCP_TEST_FATAL` makes once the export is done (`fatal`: a fatal error,
as a failed check gives; `crash`: a null pointer write on an engine thread, as the analysis runs on one):

- Stdout has every record of the export, stderr the error and its callstack (a crash's from the function that crashed,
  on Windows and Linux; the report names the signal that ended the process), and so does the `-abslog` file
- The exit code of a fatal error (3, 1 on Linux), the exception's code (Windows) or the signal
- `trace_export_stream` reports the child's exit code and stderr
- On Linux and Mac, SIGTERM ends an export blocked on its full stdout pipe (the pipe holds all it can and the export
  writes no more), and on Linux the CLI catches SIGSEGV, not SIGTERM

### `test_orphan.py`

**Tier:** quick<br>
**Platforms:** Windows<br>
**Needs:** the executable only

- A proxy whose parent exited before it started exits

### `test_state_dir_privacy.py`

**Tier:** quick<br>
**Platforms:** Linux, Mac<br>
**Needs:** the executable only

- A state directory that another user owns is refused, by the proxy and by the daemon (skipped as root)
- A state file others could write is ignored

### `test_state_dir_existing.py`

**Tier:** quick<br>
**Platforms:** Linux, Mac<br>
**Needs:** the executable only

- A missing state directory is created private (0700)
- An existing one that others can open is refused, by the proxy and by the daemon, and keeps its mode
- A new one that the umask leaves without the user's own access is refused too

### `test_posix_signals.py`

**Tier:** quick<br>
**Platforms:** Linux, Mac<br>
**Needs:** the executable only

- State file 0600 and state directory 0700
- SIGTERM stops the daemon while a client that never reads is connected, and the daemon removes its state file

## Results

- Exit code of each script: 0 passed, 1 failed (also when there is no executable), 77 skipped (wrong platform, or a
  trace file not configured). Without the executable, `run_tests.py` exits with 1 before it runs any script.
- `run_tests.py` prints one line per script, the failed checks of failed scripts (or how the script ended, if it
  failed before any check), the sections a script skipped (for want of a trace file, say), and a summary. A script
  that runs longer than `--timeout` is stopped with the processes it started, and fails; the last lines of its log
  show where it was. Ctrl+C (and on Linux and Mac also SIGTERM and SIGHUP) stops the running script the same way, and
  ends the run with exit code 130; a signal that `run_tests.py` inherited as ignored stays ignored, so a run started
  with `nohup` outlives its terminal. After every script, also one that crashed or was
  stopped, `run_tests.py` kills what the script registered with `kill_at_exit`, stops the daemons of its `fresh_state`
  directories, and deletes what it registered with `delete_at_exit`. A script whose `run_tests.py` is gone (killed
  outright) cleans up and exits by itself; on Windows its job object ends it with what it started, and the next run of
  that script deletes the files it registered. Run one `run_tests.py` at a time for an executable and a state root:
  two runs clear each other's state directories and logs, and stop each other's daemons. The
  default timeout, 1800 s, is a backstop for a script that hangs: the longest script normally
  takes about 3 minutes, and a script that is slow rather than hung (a slow machine, a larger trace) needs a larger
  `--timeout`. The full output of each script is in `<UIMCP_TEST_STATE_ROOT>/logs/<script>.log` (`<script>_2.log` for
  the second run of a script with the same name). Daemon logs are in each test's state directory
  (`<UIMCP_TEST_STATE_ROOT>/<test>/daemon.log`).
- An unexpected error in a script still ends with a FAIL line and the summary, and the script's proxies are closed.
- Timing checks have margins for slow machines, and measure relative to a cold start where it varies (under WSL a
  daemon's cold start from `/mnt/d` takes about 3 s, against 0.35 s on Windows).

## Linux under WSL

The Linux build can be tested on Windows with WSL (for example the `Ubuntu` distribution), from this same folder:

```
wsl.exe -d Ubuntu -- bash -c 'cd /mnt/<drive>/<workspace>/Engine/Source/Programs/UnrealInsightsMCP/Tests &&
  UIMCP_TEST_TRACE=/mnt/c/path/small.utrace UIMCP_TEST_MEMORY_TRACE=/mnt/e/path/memory.utrace \
  python3 run_tests.py --tier full'
```

- WSL may clear `/tmp` between `wsl.exe` calls; set `UIMCP_TEST_STATE_ROOT=$HOME/uimcp_tests` to keep the logs.
- `wsl.exe -- cmd` runs `cmd` through the login shell, which expands `$?` and other variables before the inner
  `bash -c` sees them. Check exit codes from Python or inside a script, not with `echo $?` in the command line.
- From Git Bash, prefix the command with `MSYS_NO_PATHCONV=1` so the `/mnt/...` paths are passed unchanged.

## Checks outside this folder

- **Builds:** Win64 and Linux Development, also with `-DisableAdaptiveUnity` once, which compiles the module as one
  unity file and catches name collisions between anonymous namespaces of different files.
- **A build without checks:** `test_synthetic_traces.py` with `UIMCP_TEST_EXE` set to a Test build
  (`Engine\Build\BatchFiles\Build.bat UnrealInsightsMCP Win64 Test`,
  `Engine/Binaries/Win64/UnrealInsightsMCP-Win64-Test.exe`), where `check()` does not evaluate its expression. Not the
  other scripts: some read the server log, and a Test build has no logging.
- **ue-utrace-tools plugin tests** (a separate repository, pytest): `test_mcp_integration.py`,
  `test_registration_modes.py` and `test_tracequery_integration.py` start the executable with no arguments and check
  the tool inventory and the CLI. From the plugin folder:

  ```
  UNREAL_INSIGHTS_MCP_EXE=<executable> UNREAL_INSIGHTS_MCP_STATE_DIR=<scratch dir> \
    UNREAL_INSIGHTS_MCP_IDLE_SHUTDOWN_S=5 pytest tests/integration -q
  ```

  Unset `CLAUDE_CODE_SESSION_ID` and `CLAUDE_PROJECT_DIR` first when running from Claude Code. Most tests skip
  because the plugin does not ship its fixture traces.
- **Live under Claude Code** (manual), with `"args": ["-mcp-proxy"]` in the plugin's server configuration:
  1. Open a trace with the MCP tools; run `/mcp` reconnect; `trace_session_info` still shows the trace, and `daemon.log`
     in the per-user state directory (`%LOCALAPPDATA%\UnrealInsightsMCP`, `~/.config/Epic/UnrealInsightsMCP`) shows the
     new proxy connecting to the same daemon.
  2. Two Claude Code sessions share one daemon; each keeps its own trace.
  3. After `/exit` in every session, the daemon exits when its grace (30 s by default) expires.

## Adding or changing a test

- Use `common.py`: `fresh_state(name)` for a state directory of the test's own (a unique name), `env_for(...)` for a
  server's environment, `Proxy` for an MCP client, `check`, `section` and `report` for the output, `skip` and
  `require_platform` / `require_exe` / `have_trace` for what the test needs.
- When later checks depend on something (a daemon started, a ping answered, a state file), get it with `need(...)`,
  `need_daemon_state(state)` or `fatal(...)`: they fail the test with a reason instead of letting it crash or pass
  without testing anything. Give every wait a timeout (`run_exe`, `Proxy.rpc`, `wait_until`, `readline`), and parse a
  server's stdout with `json_lines`, which keeps the lines that are not JSON for a check.
- Leave nothing running: close proxies (also done at exit), stop the daemons a test started with `stop_daemons` (only
  on the test's own state directories; those of `fresh_state` directories are also stopped at exit, and by
  `run_tests.py` after a script that did not get there), register a process that nothing else would end (a suspended
  daemon) with `kill_at_exit`, and a file the test leaves outside its state directory with `delete_at_exit`. Kill a
  server that did not exit with `kill_server(pid, started)`, where `started` is its `process_start_time(pid)` from when
  the test knew it, and send a server a signal (Linux, Mac) with `signal_server(pid, started, sig)`, not `os.kill`.
  Both act only on the UnrealInsightsMCP process that started then, so neither a planted state file nor a pid that
  went to another process (also a server of a real MCP client) makes them hit anything else. For
  a dead pid in a planted state file, use `exited_pid()`, not a fixed number. Find a server's child processes with
  `processes_with(argument, parent)`: a real MCP client's server runs the same command lines.
- Check what a test relies on before the checks that need it: that a daemon answered (a proxy without one answers
  with an error of its own), that a client that never reads has responses waiting (`has_unread`), that a fake
  listener got the proxy's hello. A section that cannot run on this setup prints a line that starts with
  `skipped:` (`info("skipped: ...")`), which `run_tests.py` shows; a script none of whose main checks could run calls
  `skip`. Where a measurement (memory, threads, CPU times) is read only on some platforms, a missing value fails on
  those and prints a `skipped:` line on the others.
- For data no capture has (malformed events, more of something than a capture holds), write a trace with
  `trace_writer.py` into the test's state directory: `TraceWriter` declares events and writes them (`varint` and
  `zigzag` encode Stats batches). It writes what `UE::Trace::FTraceWriter` writes, without compression.
- Measure durations and deadlines with `time.monotonic()`: the wall clock can be stepped (WSL resyncs it after the
  host sleeps).
- A test of a fix should fail on a build without the fix. Say in its docstring or section title what it checks. Check
  the result itself, with bounds on both sides where it matters: "an answer arrived" does not test that it was fast.
- Register the script in `TESTS` in `run_tests.py` with its tier and what it needs, and give it a section under "The
  tests" with the same tier and needs. Describe each check in a bullet of its own, wrapped at 120 columns, and re-wrap
  only the bullets you change, so that changes to different checks touch different lines.
- Measure times relative to something measured in the same run where they depend on the machine.
