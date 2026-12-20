// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "EditorSubsystem.h"
#include "Templates/FunctionFwd.h"
#include "ToolsetCore/ToolsetProvider.h"
#include "ToolsetRegistry/ToolsetPermissionProvider.h"

#include "RewindDebuggerToolset.generated.h"

class FSubsystemCollectionBase;

/**
 * Rewind Debugger recording inspection toolset.
 *
 * Exposes recorded session data — objects, events, property snapshots, and decoded trace events
 * from typed trace producers — to MCP clients, plus navigation entry points to drive the editor
 * UI to a specific recorded object and moment in time. Requires an active Rewind Debugger
 * analysis session (either a live PIE recording or a loaded trace file). Call GetSessionInfo
 * first to confirm a session is active before querying object data. StartRecording, StopRecording
 * and OpenTrace create that session. Python calls every tool as a static function, for example
 * unreal.RewindDebuggerToolset.get_session_info().
 *
 * Typical workflow:
 *   0. OpenTraceFile(path) to load a saved recording; poll GetSessionInfo until AnalysisComplete.
 *   1. GetSessionInfo() to confirm a session is active and get the time range.
 *   2. GetSelectedObject() to check whether the user already has an object focused in the
 *      outliner. If not, call ListObjects() to find objects by class name and get their ObjectIds.
 *   3. GetObjectEvents() / ListObjectTraceEvents() to see what events fired on an object
 *      in a time range. GetObjectEvents reads the generic gameplay-event channel;
 *      ListObjectTraceEvents aggregates typed trace producers that register an
 *      IRewindDebuggerToolsetEventDecoder (e.g. ChatCompletion).
 *   4. GetObjectProperties() to inspect property state at a specific moment, or
 *      GetTraceEventDetails() to decode a specific typed event in full.
 *   5. SelectObject() / SetScrubTime() to surface a particular object and moment
 *      in the Rewind Debugger UI when reporting findings back to the user.
 *   RewindDebuggerVLogToolset's ListVisualLogEntries() for Visual Logger text and shapes; pass the pawn with
 *   bFollowPossessingController = true for bots.
 *
 * Note: ObjectId parameters are typed `int64` because UFUNCTION reflection has no `uint64` binding,
 * but the underlying gameplay-provider object-id space is `uint64`. Values are bit-cast across the
 * boundary, so ids above 2^63 will round-trip as negative int64 through the MCP layer. In practice
 * engine-allocated ids stay well below that range.
 */
UCLASS(BlueprintType, MinimalAPI)
class URewindDebuggerToolset : public UEditorSubsystem, public IToolsetProvider
{
	GENERATED_BODY()

public:

	REWINDDEBUGGERTOOLSET_API virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	REWINDDEBUGGERTOOLSET_API virtual void Deinitialize() override;

	/** Register or unregister the toolset at runtime. */
	void SetToolsetEnabled(bool bEnabled);

	/** Returns the current Rewind Debugger session state.
	 * Call this first to confirm a session is active before querying object data.
	 * Always returns all fields; IsActive is false when no session is loaded.
	 * IsAvailable: the Rewind Debugger exists; OpenRewindDebugger creates it.
	 * IsAnalysisComplete: the analysis worker has finished. Poll it after OpenTrace.
	 * RecordingDuration refreshes on request. TraceRangeEnd reflects the latest debugger range update.
	 * Error: "The file contains no readable trace data" means the analysis decoded no usable events. The first parser error is appended when available.
	 * "Trace analysis reported an error; the data may be incomplete." is followed by the first parser error when decoded data is available.
	 * IsStartingRecording: a local recording start is still connecting.
	 * IsRecording, CanStartRecording, CanStopRecording, CanOpenTrace: the current recording state and available actions.
	 * @return JSON object: {"IsActive", "ScrubTime", "RecordingDuration", "TraceRangeStart", "TraceRangeEnd", "AnalysisComplete", "SessionDuration",
	 *         "SessionName", "ScrubTraceTime", "PendingAnalysisMessageCount", "IsAvailable", "IsAnalysisComplete", "IsRecording",
	 *         "IsStartingRecording", "CanStartRecording", "CanStopRecording", "CanOpenTrace"}
	 *         ScrubTime and RecordingDuration are recording time (seconds since the recording started; SetScrubTime / CenterView's axis).
	 *         TraceRangeStart / TraceRangeEnd are trace time (seconds since trace capture start) of the visible view range only, not
	 *         of the recording. ScrubTraceTime is the trace time of the recorded frame the scrub cursor is on. It is 0.0 when no
	 *         session is loaded, and when the Rewind Debugger's trace time is not known to be the cursor's frame in the loaded
	 *         recording: the trace time is not the time of a recorded frame, or ScrubTime is 0.0 and the trace time is not that
	 *         of the frame a cursor at 0.0 rests on (the second recorded frame, or the first when only one is recorded). Both
	 *         are the state right after another recording was opened and before the cursor is placed in it, and the first is
	 *         also the state before the first frame is recorded.
	 *         Pass a window around a non-zero ScrubTraceTime to RewindDebuggerVLogToolset's ListVisualLogEntries to read what
	 *         was logged at the cursor.
	 *         PendingAnalysisMessageCount is the number of messages the trace analysis has reported and nobody has read yet
	 *         (0.0 when no session is loaded). It counts every severity (error, warning and info alike) and the messages' text
	 *         and severity are not read, because reading them would drain them. A file that is not a trace stream reports an
	 *         error message while it is analysed, so a non-zero count on a session that opened is a reason to distrust an
	 *         empty result; a zero count is not proof the trace is sound. The count is read before the Error check drains the messages. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString GetSessionInfo();

	/** Opens the Rewind Debugger and its Details tab, which creates the debugger when it does not exist yet.
	 * @return The GetSessionInfo object on success, or {"Error": "..."} when the debugger could not be created. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString OpenRewindDebugger();

	/** Opens the Rewind Debugger, then starts recording the local editor session.
	 * The local session exists while PIE or Simulate runs. Poll GetSessionInfo while IsStartingRecording is true.
	 * If IsStartingRecording turns false and IsRecording is false, the start failed.
	 * @return The GetSessionInfo object on success, or {"Error": "..."} when CanStartRecording is false or the start was rejected. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString StartRecording();

	/** Stops the recording that the Rewind Debugger started. The recorded session stays open for queries.
	 * @return The GetSessionInfo object on success, or {"Error": "..."} when nothing records. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString StopRecording();

	/** Opens the Rewind Debugger, then opens a trace file as the analysis session, replacing the current one.
	 * Trace Services starts analysis for any readable, nonempty file. Poll GetSessionInfo for completion and errors.
	 * @param FilePath  Full path of the trace file.
	 * @return The session state with AnalysisStarted set when the file opens and analysis starts,
	 *         or {"Error": "..."} when analysis cannot start. Poll GetSessionInfo for the analysis outcome. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString OpenTrace(const FString& FilePath);

	/** Opens a saved Rewind Debugger recording (.utrace) by absolute path as the editor's analysis session,
	 * replacing the current one. Returns as soon as analysis has started; the file keeps loading in the background.
	 * Poll GetSessionInfo until AnalysisComplete is true before trusting counts; earlier queries return the rows
	 * analysed so far. Refused while a local recording is in progress.
	 * Opening the file that is already open re-analyses it from the start.
	 * A file that does not exist, is empty or cannot be opened for reading is refused before the current session is touched.
	 * @return JSON object: {"Opened": true, "SessionName", "FileSizeBytes"} or {"Error": "..."} */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString OpenTraceFile(const FString& FilePath);

	/** Closes the current analysis session and clears the Rewind Debugger's tracks, freeing its memory.
	 * Also clears leftover tracks and recording data when no analysis session is open.
	 * Refused in two cases, each with its own error: the session is being recorded, or there is nothing to close
	 * (no analysis session and no recording data).
	 * @return JSON object: {"Closed": true} or {"Error": "..."} */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString CloseTrace();

	/** Lists all objects recorded in the current session, optionally filtered by class name.
	 * Each entry includes an ObjectId for use with GetObjectEvents and GetObjectProperties.
	 * Returns {"Objects": []} when no session is active or no objects match the filter.
	 * @param ClassName  Case-insensitive substring filter on class name. Empty returns all objects.
	 * @return JSON object: {"Objects": [{"ObjectId", "Name", "ClassName", "LifetimeStart", "LifetimeEnd"}]} */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString ListObjects(const FString& ClassName = TEXT(""));

	/** Returns all events that fired on a recorded object within a time range.
	 * Events represent discrete occurrences such as Linguine prompt executions.
	 * Returns {"Events": []} when no session is active or no events exist in the range.
	 * @param ObjectId   Object identifier returned by ListObjects.
	 * @param StartTime  Start of the time range in seconds (trace time).
	 * @param EndTime    End of the time range in seconds (trace time).
	 * @return JSON object: {"Events": [{"Time", "Name"}]} */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString GetObjectEvents(int64 ObjectId, double StartTime, double EndTime);

	/** Returns the recorded property state of an object at or before a given time.
	 * Uses closest-before semantics: returns the most recent snapshot at or before Time.
	 * Returns {} when no session is active or no snapshot exists before Time.
	 * @param ObjectId  Object identifier returned by ListObjects.
	 * @param Time      Point in time to query in seconds (trace time).
	 * @return JSON object: {"ProfileTime", "ElapsedTime", "Properties": [{"Name", "Value", "ParentId"}]} */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString GetObjectProperties(int64 ObjectId, double Time);

	/** Returns the object currently selected in the Rewind Debugger outliner, if any.
	 * @return JSON object: {"ObjectId", "Name", "ClassName"} when an object is selected and
	 *         resolved successfully, or {"Error": "..."} when no session is active or the
	 *         object is not recorded. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString GetSelectedObject();

	/** Selects a recorded object in the Rewind Debugger panel and opens the details panel so
	 * its state and timelines are visible to the user.
	 * Use after ListObjects to surface a particular object when reporting findings.
	 * @param ObjectId  Object identifier returned by ListObjects.
	 * @return JSON object: {"ObjectId", "Name", "ClassName"} on success,
	 *         or {"Error": "..."} when no session is active or the object is not recorded. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString SelectObject(int64 ObjectId);

	/** Moves the Rewind Debugger scrub cursor to a specific recording time. The engine clamps
	 * to the recording's range. Disables auto-scroll-with-recording so the timeline stays put.
	 * Does not re-centre the visible view range; pair with CenterView to do that.
	 * @param Time  Recording time in seconds (seconds since the recording started, 0 .. GetSessionInfo's RecordingDuration), not
	 *              trace time (seconds since trace capture start, the axis of RewindDebuggerVLogToolset's ListVisualLogEntries'
	 *              TraceTime). To move toward a ListVisualLogEntries row, pass its "RecordingTime". Must be finite (NaN/Inf are rejected).
	 * @return JSON object: {"ScrubTime"} on success, or {"Error": "..."} on invalid input or no session. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString SetScrubTime(double Time);

	/** Re-centres the Rewind Debugger visible view range on Time, preserving the current view width.
	 * Independent of the scrub cursor: pair with SetScrubTime when you want to both move the cursor
	 * and bring it into the centre of the visible timeline.
	 * @param Time  Recording time in seconds to centre the view on (SetScrubTime's axis, not trace time). Must be finite.
	 * @return JSON object: {"ViewRangeStart","ViewRangeEnd"} on success, or {"Error": "..."} on invalid input or no session. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Write"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString CenterView(double Time);

	/** Lists trace events attributed to ObjectId within [StartTime, EndTime], aggregated across
	 * every registered IRewindDebuggerToolsetEventDecoder. Returns lightweight rows; call
	 * GetTraceEventDetails to decode a specific event in full.
	 * @param ObjectId            Object identifier returned by ListObjects.
	 * @param StartTime           Inclusive lower bound on recording time (seconds since recording start).
	 * @param EndTime             Inclusive upper bound on recording time.
	 * @param SourceFilter        Only events whose source name (case-insensitive) equals this are
	 *                            returned. Empty includes every registered source.
	 * @param IncludedNameFilter  Case-insensitive substring match on EventName. Empty matches everything.
	 * @param ExcludedNameFilter  Case-insensitive substring exclusion on EventName. Empty excludes nothing.
	 * @param Limit               Maximum number of rows after sorting. <= 0 means no cap. Recommended default: 100.
	 * @param Offset              Number of rows to skip before returning Limit rows. Negative values treated as 0.
	 * @return JSON array sorted by RecordingTime ascending. Each entry has "Source" (string),
	 *         "EventId" (string-encoded uint64), "EventName" (string), "RecordingTime" (double),
	 *         plus any decoder-specific additional fields merged at the top level. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString ListObjectTraceEvents(
		int64 ObjectId,
		double StartTime,
		double EndTime,
		const FString& SourceFilter,
		const FString& IncludedNameFilter,
		const FString& ExcludedNameFilter,
		int32 Limit,
		int32 Offset);

	/** Returns the full decoded JSON for a single trace event from a named source.
	 * @param Source   Source identifier from ListObjectTraceEvents (e.g. "ChatCompletion").
	 * @param EventId  Event identifier from ListObjectTraceEvents (string-encoded uint64).
	 * @return The decoder-defined JSON object verbatim, or {"Error": "..."} on lookup failure. */
	UFUNCTION(meta = (AICallable, PythonCallable, AIAccessMode = "Read"), Category = "RewindDebuggerToolset")
	static REWINDDEBUGGERTOOLSET_API FString GetTraceEventDetails(
		const FString& Source,
		const FString& EventId);

	//~ Begin IToolsetProvider Interface
	virtual bool IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const override;
	//~ End IToolsetProvider Interface

private:
#if WITH_DEV_AUTOMATION_TESTS
	friend class FRewindDebuggerToolsetTransportErrorTest;
#endif
	static REWINDDEBUGGERTOOLSET_API TOptional<FString> ReportUnsupportedTransport(
		const FText& Refusal, TFunctionRef<void()> AttemptStart);

	bool bToolsetRegistered = false;
};
