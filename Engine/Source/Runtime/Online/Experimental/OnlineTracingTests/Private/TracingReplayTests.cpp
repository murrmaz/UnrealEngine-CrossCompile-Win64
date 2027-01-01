// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Misc/ScopeExit.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceIds.h"
#include "HAL/PlatformTLS.h"
#include "Misc/DateTime.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingIntegration.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingReplay.h"
#include "Online/Trace/TracingSchema.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "CountingMalloc.h"
#include "LogTestUtils.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TraceTestValues.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// Failure replay: the drain first, open failure-watch spans marked unfinished, the byte budget with whole traces newest
// first, no values before schema-ready, one replay at a time, and the call with nothing installed.

namespace UE::Online::Trace
{

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ReplayNote, "replay.note", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ReplaySecret, "replay.secret", Sensitive, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ReplayFreeText, "replay.freetext", None, FreeText, 64);

	const TCHAR* const RecordPrefix = TEXT("[Replay][span_record] ");
	const TCHAR* const SecretNeedle = TEXT("NeedleSecret8");

	/** A provider with the ring, Test on the failure watch and OtherTest enabled, and every trace sampled. */
	void WithReplay(FTracingProviderConfig& Config, TestUtils::FFixedSampler& Sampler)
	{
		Config.Boot.ReplayBufferBytes = 64 * 1024;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Sampler = &Sampler;
	}

	/** A failed trace of NumSpans spans ended in the failure-watch scope, not drained; its trace id. */
	FTraceId EndFailedTrace(const int32 NumSpans, const TCHAR* const Note = nullptr)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.Login", { .Parent = FSpanParent::Root() });
		for (int32 Index = 1; Index < NumSpans; ++Index)
		{
			StartSpan(OnlineTracingOtherTestScope, "Replay.Step", { .Parent = Root }).End();
		}
		if (Note)
		{
			UE_ONLINE_TRACE_SET_ATTR(Root, ReplayNote, Note);
			// A needle of its own, so a test can say the Sensitive value never appears.
			UE_ONLINE_TRACE_SET_ATTR(Root, ReplaySecret, SecretNeedle);
		}
		UE_ONLINE_TRACE_SET_ERROR(Root, "login_failed");
		const FTraceId TraceId = Root.GetContext().GetTraceId();
		Root.End();
		return TraceId;
	}

	/** The record a replay line holds, parsed; null when it is not valid JSON. */
	TSharedPtr<FJsonObject> ParseRecord(const FString& Line)
	{
		const int32 Start = Line.Find(RecordPrefix, ESearchCase::CaseSensitive);
		if (Start == INDEX_NONE)
		{
			return nullptr;
		}
		// The ids come first, then the record.
		const int32 Brace = Line.Find(TEXT("{"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
		if (Brace == INDEX_NONE)
		{
			return nullptr;
		}
		const FString Record = Line.Mid(Brace);
		TSharedPtr<FJsonObject> Object;
		const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(Record);
		return FJsonSerializer::Deserialize(Reader, Object) ? Object : nullptr;
	}

	/** The replay's record lines, which the test requires to be valid JSON. */
	TArray<TSharedPtr<FJsonObject>> ParseRecords(const TArray<FString>& Lines)
	{
		TArray<TSharedPtr<FJsonObject>> Records;
		for (const FString& Line : Lines)
		{
			if (Line.Contains(RecordPrefix, ESearchCase::CaseSensitive))
			{
				CAPTURE(Line);
				const TSharedPtr<FJsonObject> Record = ParseRecord(Line);
				REQUIRE(Record.IsValid());
				Records.Add(Record);
			}
		}
		return Records;
	}

	FString TraceHex(const FTraceId& TraceId)
	{
		return BytesToHexLower(TraceId.GetBytes().GetData(), TraceId.GetBytes().Num());
	}

	/** Counts the log flushes that reach it after replay's closing line. */
	class FFlushAfterEnded final : public FOutputDevice
	{
	public:
		FFlushAfterEnded()
		{
			GLog->AddOutputDevice(this);
			// Armed after what the add and this flush deliver from before it: a log backlog, and lines still queued.
			GLog->Flush();
			bArmed.store(true);
		}

		virtual ~FFlushAfterEnded() override
		{
			GLog->RemoveOutputDevice(this);
		}

		FFlushAfterEnded(const FFlushAfterEnded&) = delete;
		FFlushAfterEnded& operator=(const FFlushAfterEnded&) = delete;

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (bArmed.load() && FStringView(Text).Contains(TEXT("[Replay][ended] "), ESearchCase::CaseSensitive))
			{
				bSawEnded.store(true);
			}
		}

		virtual void Flush() override
		{
			if (bSawEnded.load())
			{
				NumFlushesAfterEnded.fetch_add(1);
			}
		}

		std::atomic<bool> bSawEnded = false;
		std::atomic<int32> NumFlushesAfterEnded = 0;

	private:
		std::atomic<bool> bArmed = false;
	};

	/** Lowers LogOnlineTracing to Warning when replay's opening line reaches it, as a change mid-replay would. */
	class FLowerOnStarted final : public FOutputDevice
	{
	public:
		FLowerOnStarted()
		{
			GLog->AddOutputDevice(this);
			// Armed after the add, which replays any log backlog into it.
			bArmed.store(true);
		}

		virtual ~FLowerOnStarted() override
		{
			GLog->RemoveOutputDevice(this);
		}

		FLowerOnStarted(const FLowerOnStarted&) = delete;
		FLowerOnStarted& operator=(const FLowerOnStarted&) = delete;

		/** So it sees each line on the logging thread, at once. */
		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (bArmed.load() && FStringView(Text).Contains(TEXT("[Replay][started] "), ESearchCase::CaseSensitive))
			{
				LogOnlineTracing.SetVerbosity(ELogVerbosity::Warning);
			}
		}

	private:
		std::atomic<bool> bArmed = false;
	};

	/** Records the replay wrote of the trace TraceId. */
	int32 CountTrace(const TArray<TSharedPtr<FJsonObject>>& Records, const FTraceId& TraceId)
	{
		const FString Hex = TraceHex(TraceId);
		return Algo::CountIf(Records, [&Hex](const TSharedPtr<FJsonObject>& Record) { return Record->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(Hex, ESearchCase::CaseSensitive); });
	}
}

TEST_CASE("Replay - it drains first, writes the failed trace between one opening and one closing line at Log, and returns its counts", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	const FTraceId Failed = EndFailedTrace(4);
	// An ordinary trace that succeeded is not replayed by default.
	StartSpan(OnlineTracingOtherTestScope, "Replay.Ordinary", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Get().GetNumPendingSpans() == 5);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	CHECK(Result.NumSpans == 4);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Result.NumLeftOut == 0);
	CHECK(Result.bSchemaReady);
	CHECK_FALSE(Result.bRefusedBusy);
	CHECK(Result.NumBytes > 0);
	CHECK(Result.NumBytes <= 64 * 1024);
	const TArray<FString> Taken = Lines.CopyLines();
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Taken);
	CHECK(Records.Num() == 4);
	CHECK(CountTrace(Records, Failed) == 4);
	// Every line at Log, and every record strictly between one opening and one closing line.
	const TArray<ELogVerbosity::Type> Levels = Lines.CopyVerbosities();
	REQUIRE(Levels.Num() == Taken.Num());
	CHECK(Algo::CountIf(Levels, [](const ELogVerbosity::Type Verbosity) { return Verbosity != ELogVerbosity::Log; }) == 0);
	CHECK(Algo::CountIf(Taken, [](const FString& Line) { return Line.Contains(TEXT("[Replay][started] ")); }) == 1);
	CHECK(Algo::CountIf(Taken, [](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")); }) == 1);
	const int32 Opening = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][started] ")); });
	const int32 ClosingAt = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")); });
	int32 NumOutsideFrame = 0;
	for (int32 Index = 0; Index < Taken.Num(); ++Index)
	{
		NumOutsideFrame += Taken[Index].Contains(RecordPrefix) && (Index <= Opening || Index >= ClosingAt) ? 1 : 0;
	}
	CHECK(NumOutsideFrame == 0);
	const FString* const Closing = Taken.FindByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")); });
	REQUIRE(Closing != nullptr);
	CHECK(Closing->Contains(TEXT("Spans=[4]")));
	CHECK(Closing->Contains(TEXT("LeftOut=[0]")));
	CHECK(Closing->Contains(TEXT("Cut=[0]")));
	CHECK(Closing->Contains(TEXT("Drain=[Ran]")));
	for (const FString& Line : Taken)
	{
		if (Line.Contains(RecordPrefix))
		{
			CHECK(Line.Contains(FString::Printf(TEXT("trace_id=%s span_id="), *TraceHex(Failed)), ESearchCase::CaseSensitive));
		}
	}
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::ReplayCalls) == 1);
	CHECK(Totals.Get(ETracingDrainCounter::ReplaySpans) == 4);
	CHECK(Totals.Get(ETracingDrainCounter::ReplayOpenSpans) == 0);
	CHECK(Totals.Get(ETracingDrainCounter::ReplayBytes) == static_cast<uint64>(Result.NumBytes));
	CHECK(Totals.Get(ETracingDrainCounter::ReplayLeftOut) == 0);

	// Every trace in the ring, narrowed to given ids.
	FTracingReplayFilter Narrow;
	Narrow.Traces = FTracingReplayFilter::ETraces::All;
	Narrow.TraceIds = { Failed };
	CHECK(Provider.Get().FlushFailureReplay(Narrow, 64 * 1024).NumSpans == 4);
	FTracingReplayFilter All;
	All.Traces = FTracingReplayFilter::ETraces::All;
	CHECK(Provider.Get().FlushFailureReplay(All, 64 * 1024).NumSpans == 5);
}

TEST_CASE("Replay - an open failure-watch span is written marked unfinished with its elapsed time, and is neither ended nor freed", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	// A clock the test moves, so the open spans' times are exact: no preemption between two reads can move them.
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.Open", { .Parent = FSpanParent::Root() });
	FOwnedSpan OpenChild = StartSpan(OnlineTracingOtherTestScope, "Replay.OpenChild", { .Parent = Open });
	StartSpan(OnlineTracingOtherTestScope, "Replay.EndedChild", { .Parent = Open }).End();
	// Open, but in no watched trace.
	FOwnedSpan Unwatched = StartSpan(OnlineTracingOtherTestScope, "Replay.Unwatched", { .Parent = FSpanParent::Root() });
	const uint32 LiveBefore = Provider.Get().GetNumLiveSpans();
	Clock.AdvanceSeconds(0.25);
	const int64 Now = Clock.GetUnixNanoseconds();
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumOpenSpans == 2);
	CHECK(Result.NumSpans == 3);
	CHECK(Provider.Get().GetNumLiveSpans() == LiveBefore);
	CHECK(Open.IsRecording());
	CHECK(OpenChild.IsRecording());
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	REQUIRE(Records.Num() == 3);
	CHECK(CountTrace(Records, Open.GetContext().GetTraceId()) == 3);
	int32 NumUnfinished = 0;
	for (const TSharedPtr<FJsonObject>& Record : Records)
	{
		if (Record->HasField(TEXT("unfinished")))
		{
			++NumUnfinished;
			CHECK(Record->GetBoolField(TEXT("unfinished")));
			// An open span ends now for its copy: its elapsed time is its end less its start, and it ends within the
			// call.
			const TSharedPtr<FJsonObject> Span = Record->GetObjectField(TEXT("span"));
			const int64 Start = FCString::Atoi64(*Span->GetStringField(TEXT("startTimeUnixNano")));
			const int64 End = FCString::Atoi64(*Span->GetStringField(TEXT("endTimeUnixNano")));
			CHECK(FCString::Atoi64(*Record->GetStringField(TEXT("elapsedNanos"))) == End - Start);
			CHECK(End == Now);
		}
	}
	CHECK(NumUnfinished == 2);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayOpenSpans) == 2);
	OpenChild.End();
	Open.End();
	Unwatched.End();
}

TEST_CASE("Replay - within MaxBytes it writes the newest traces first, each whole or left out, and says what it left out", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	const FTraceId Older = EndFailedTrace(3);
	Provider.Pump();
	const FTraceId Newer = EndFailedTrace(3);
	Provider.Pump();
	// Measure the frame alone, then the frame with one trace, with budgets that fit everything.
	FTracingReplayFilter None;
	None.TraceIds = { TestValues::MakeExampleTraceId() };
	const int64 Frame = Provider.Get().FlushFailureReplay(None, 64 * 1024).NumBytes;
	FTracingReplayFilter OnlyNewer;
	OnlyNewer.TraceIds = { Newer };
	int64 OneTrace = 0;
	int64 OneTraceLines = 0;
	{
		TestUtils::FScopedLogLines NewerLines(RecordPrefix);
		OneTrace = Provider.Get().FlushFailureReplay(OnlyNewer, 64 * 1024).NumBytes - Frame;
		const TArray<FString> NewerTaken = NewerLines.CopyLines();
		CHECK(NewerTaken.Num() == 3);
		for (const FString& Line : NewerTaken)
		{
			OneTraceLines += Line.Len() + 64;
		}
	}
	REQUIRE(Frame > 0);
	REQUIRE(OneTrace > 0);
	// Each record line counts as its text, framing and ids included, plus the allowance of 64 a line has.
	CHECK(OneTrace == OneTraceLines);
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	const int32 Budget = static_cast<int32>(Frame + OneTrace + OneTrace / 2);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), Budget);
	CHECK(Result.NumSpans == 3);
	CHECK(Result.NumLeftOut == 3);
	CHECK(Result.NumBytes <= Budget);
	const TArray<FString> Taken = Lines.CopyLines();
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Taken);
	CHECK(CountTrace(Records, Newer) == 3);
	CHECK(CountTrace(Records, Older) == 0);
	const FString* const Closing = Taken.FindByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")); });
	REQUIRE(Closing != nullptr);
	CHECK(Closing->Contains(TEXT("LeftOut=[3]")));
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayLeftOut) == 3);
	// A budget that holds the frame and one trace exactly writes that trace.
	const FTracingReplayResult Exact = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(Frame + OneTrace));
	CHECK(Exact.NumSpans == 3);
	CHECK(Exact.NumLeftOut == 3);
	CHECK(Exact.NumBytes == Frame + OneTrace);
	// One byte less holds the frame and no trace: every span is left out.
	const FTracingReplayResult NoTrace = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(Frame + OneTrace - 1));
	CHECK_FALSE(NoTrace.bMaxBytesTooSmall);
	CHECK(NoTrace.NumSpans == 0);
	CHECK(NoTrace.NumLeftOut == 6);
	CHECK(NoTrace.NumBytes == Frame);
}

TEST_CASE("Replay - past the open spans it can copy, a trace it could not copy whole is left out whole, and counted", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	FOwnedSpan Others[3];
	for (FOwnedSpan& Other : Others)
	{
		Other = StartSpan(OnlineTracingTestScope, "Replay.OpenOther", { .Parent = FSpanParent::Root() });
	}
	// A watched trace with an ended child in the ring and two open spans in the pool.
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.OpenRoot", { .Parent = FSpanParent::Root() });
	StartSpan(OnlineTracingOtherTestScope, "Replay.EndedChild", { .Parent = Root }).End();
	Provider.Pump();
	FOwnedSpan OpenChild = StartSpan(OnlineTracingOtherTestScope, "Replay.OpenChild", { .Parent = Root });
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	// Room for fewer open-span copies than the five open spans, and for the watched trace's first two records.
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 1120);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	const int32 RootRecords = CountTrace(Records, Root.GetContext().GetTraceId());
	CHECK((RootRecords == 0 || RootRecords == 3));
	CHECK(Result.NumSpans + Result.NumLeftOut == 6);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayLeftOut) == static_cast<uint64>(Result.NumLeftOut));
	OpenChild.End();
	Root.End();
	for (FOwnedSpan& Other : Others)
	{
		Other.End();
	}
	Provider.Pump();
}

TEST_CASE("Replay - a trace with more open spans than it can copy is left out whole, and an older one that fits is still written", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	FOwnedSpan Older = StartSpan(OnlineTracingTestScope, "Replay.OpenOlder", { .Parent = FSpanParent::Root() });
	Clock.AdvanceSeconds(1.0);
	FOwnedSpan Newer = StartSpan(OnlineTracingTestScope, "Replay.OpenNewer", { .Parent = FSpanParent::Root() });
	FOwnedSpan NewerChildren[4];
	for (FOwnedSpan& Child : NewerChildren)
	{
		Child = StartSpan(OnlineTracingOtherTestScope, "Replay.OpenNewerChild", { .Parent = Newer });
	}
	// The newer trace's part in the ring, which replay must not write alone.
	StartSpan(OnlineTracingOtherTestScope, "Replay.EndedNewerChild", { .Parent = Newer }).End();
	Provider.Pump();
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	// Room for fewer open-span copies than the newer trace's five, and for the older trace's one record.
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 1120);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	CHECK(CountTrace(Records, Newer.GetContext().GetTraceId()) == 0);
	CHECK(CountTrace(Records, Older.GetContext().GetTraceId()) == 1);
	CHECK(Result.NumSpans == 1);
	CHECK(Result.NumOpenSpans == 1);
	CHECK(Result.NumLeftOut == 6);
	for (FOwnedSpan& Child : NewerChildren)
	{
		Child.End();
	}
	Newer.End();
	Older.End();
	Provider.Pump();
}

TEST_CASE("Replay - a newest trace whose ring entries leave it too big at the least a record takes is left out, and an older one that fits is still written", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	FOwnedSpan Older = StartSpan(OnlineTracingTestScope, "Replay.OpenOlder", { .Parent = FSpanParent::Root() });
	Clock.AdvanceSeconds(1.0);
	FOwnedSpan Newer = StartSpan(OnlineTracingTestScope, "Replay.OpenNewer", { .Parent = FSpanParent::Root() });
	StartSpan(OnlineTracingOtherTestScope, "Replay.EndedNewerChild", { .Parent = Newer }).End();
	Provider.Pump();
	FOwnedSpan NewerChildren[2];
	for (FOwnedSpan& Child : NewerChildren)
	{
		Child = StartSpan(OnlineTracingOtherTestScope, "Replay.OpenNewerChild", { .Parent = Newer });
	}
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	// Room for the newer trace's three open spans as copies, but not for its four records.
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 1120);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	CHECK(CountTrace(Records, Newer.GetContext().GetTraceId()) == 0);
	CHECK(CountTrace(Records, Older.GetContext().GetTraceId()) == 1);
	CHECK(Result.NumSpans == 1);
	CHECK(Result.NumOpenSpans == 1);
	CHECK(Result.NumLeftOut == 4);
	for (FOwnedSpan& Child : NewerChildren)
	{
		Child.End();
	}
	Newer.End();
	Older.End();
	Provider.Pump();
}

TEST_CASE("Replay - an open trace idle longer than a newer failed trace loses to it when MaxBytes holds only one, and one started since wins", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	const auto CountBytes = [&Provider](const FTraceId& TraceId)
	{
		FTracingReplayFilter Only;
		Only.TraceIds = { TraceId };
		return Provider.Get().FlushFailureReplay(Only, 64 * 1024).NumBytes;
	};
	FOwnedSpan Idle = StartSpan(OnlineTracingTestScope, "Replay.Idle", { .Parent = FSpanParent::Root() });
	const FTraceId IdleTrace = Idle.GetContext().GetTraceId();
	Clock.AdvanceSeconds(5.0);
	const FTraceId Failed = EndFailedTrace(1);
	Clock.AdvanceSeconds(1.0);
	int64 OneTrace = FMath::Max(CountBytes(IdleTrace), CountBytes(Failed));
	{
		TestUtils::FScopedLogLines Lines(RecordPrefix);
		const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(OneTrace));
		const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
		CHECK(Result.NumSpans == 1);
		CHECK(Result.NumLeftOut == 1);
		CHECK(CountTrace(Records, Failed) == 1);
		CHECK(CountTrace(Records, IdleTrace) == 0);
	}
	FOwnedSpan Recent = StartSpan(OnlineTracingTestScope, "Replay.Recent", { .Parent = FSpanParent::Root() });
	const FTraceId RecentTrace = Recent.GetContext().GetTraceId();
	OneTrace = FMath::Max<int64>(OneTrace, CountBytes(RecentTrace));
	{
		TestUtils::FScopedLogLines Lines(RecordPrefix);
		const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(OneTrace));
		CHECK(Result.NumSpans == 1);
		CHECK(Result.NumLeftOut == 2);
		CHECK(CountTrace(ParseRecords(Lines.CopyLines()), RecentTrace) == 1);
	}
	Recent.End();
	Idle.End();
	Provider.Pump();
}

TEST_CASE("Replay - with more open traces than it can copy, it writes the newest, whichever slots they hold", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	// A fresh pool hands out its slots in order, so the newest is in the last.
	constexpr int32 NumOpen = 12;
	FOwnedSpan Open[NumOpen];
	for (FOwnedSpan& Span : Open)
	{
		Clock.AdvanceSeconds(1.0);
		Span = StartSpan(OnlineTracingTestScope, "Replay.OpenInOrder", { .Parent = FSpanParent::Root() });
	}
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 1120);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	CHECK(Result.NumSpans >= 2);
	CHECK(Result.NumLeftOut == NumOpen - Result.NumSpans);
	for (int32 Index = 0; Index < NumOpen; ++Index)
	{
		CAPTURE(Index);
		CHECK(CountTrace(Records, Open[Index].GetContext().GetTraceId()) == (Index >= NumOpen - Result.NumSpans ? 1 : 0));
	}
	for (FOwnedSpan& Span : Open)
	{
		Span.End();
	}
	Provider.Pump();
}

TEST_CASE("Replay - a span that ended in the ring counts toward its open trace's last activity when replay chooses what to copy", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.OldRoot", { .Parent = FSpanParent::Root() });
	const FTraceId RootTrace = Root.GetContext().GetTraceId();
	constexpr int32 NumOthers = 12;
	FOwnedSpan Others[NumOthers];
	for (FOwnedSpan& Other : Others)
	{
		Clock.AdvanceSeconds(1.0);
		Other = StartSpan(OnlineTracingTestScope, "Replay.OpenOther", { .Parent = FSpanParent::Root() });
	}
	Clock.AdvanceSeconds(1.0);
	StartSpan(OnlineTracingOtherTestScope, "Replay.LateChild", { .Parent = Root }).End();
	Provider.Pump();
	FTracingReplayFilter OnlyRoot;
	OnlyRoot.TraceIds = { RootTrace };
	const FTracingReplayResult Alone = Provider.Get().FlushFailureReplay(OnlyRoot, 64 * 1024);
	CHECK(Alone.NumSpans == 2);
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	// Room for the trace's two records, and for fewer open-span copies than there are other traces.
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(Alone.NumBytes));
	CHECK(CountTrace(ParseRecords(Lines.CopyLines()), RootTrace) == 2);
	CHECK(Result.NumSpans == 2);
	CHECK(Result.NumLeftOut == NumOthers);
	for (FOwnedSpan& Other : Others)
	{
		Other.End();
	}
	Root.End();
	Provider.Pump();
}

TEST_CASE("Replay - an open trace ranks by its span started last, so replay copies its oldest span too", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.OldestRoot", { .Parent = FSpanParent::Root() });
	const FTraceId RootTrace = Root.GetContext().GetTraceId();
	constexpr int32 NumOthers = 12;
	FOwnedSpan Others[NumOthers];
	for (FOwnedSpan& Other : Others)
	{
		Clock.AdvanceSeconds(1.0);
		Other = StartSpan(OnlineTracingTestScope, "Replay.OpenBetween", { .Parent = FSpanParent::Root() });
	}
	Clock.AdvanceSeconds(1.0);
	FOwnedSpan Newest = StartSpan(OnlineTracingOtherTestScope, "Replay.NewestChild", { .Parent = Root });
	FTracingReplayFilter OnlyRoot;
	OnlyRoot.TraceIds = { RootTrace };
	const FTracingReplayResult Alone = Provider.Get().FlushFailureReplay(OnlyRoot, 64 * 1024);
	CHECK(Alone.NumOpenSpans == 2);
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), static_cast<int32>(Alone.NumBytes));
	CHECK(CountTrace(ParseRecords(Lines.CopyLines()), RootTrace) == 2);
	CHECK(Result.NumSpans == 2);
	CHECK(Result.NumLeftOut == NumOthers);
	Newest.End();
	for (FOwnedSpan& Other : Others)
	{
		Other.End();
	}
	Root.End();
	Provider.Pump();
}

TEST_CASE("Replay - a span still in its slot was last active when it started, or when it ended if it ended as replay drained", "[OnlineTracing][Replay]")
{
	struct FEndingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Clock->AdvanceSeconds(1.0);
			ToEnd->End();
		}

		TestUtils::FSettableClock* Clock = nullptr;
		FOwnedSpan* ToEnd = nullptr;
	};
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	FEndingSink Sink;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FOwnedSpan Ends = StartSpan(OnlineTracingTestScope, "Replay.EndsInDrain", { .Parent = FSpanParent::Root() });
	Clock.AdvanceSeconds(1.0);
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.StaysOpen", { .Parent = FSpanParent::Root() });
	Clock.AdvanceSeconds(1.0);
	Sink.Clock = &Clock;
	Sink.ToEnd = &Ends;
	EndFailedTrace(1);
	const FTraceId EndsTrace = Ends.GetContext().GetTraceId();
	int64 EndsLastActive = 0;
	int64 OpenLastActive = 0;
	TArray<FSpanPool::FReplaySpan> Spans;
	REQUIRE(Provider.GetPool().ReplayView(1.0, Spans, [&EndsTrace, &EndsLastActive, &OpenLastActive](TArray<FSpanPool::FReplaySpan>& InSlots)
	{
		for (const FSpanPool::FReplaySpan& Span : InSlots)
		{
			(Span.TraceId == EndsTrace ? EndsLastActive : OpenLastActive) = Span.LastActiveUnixNanoseconds;
		}
		InSlots.Reset();
	},
	[](const FSpanSnapshot& Snapshot, const bool bOpen) {}));
	REQUIRE(OpenLastActive != 0);
	CHECK(EndsLastActive - OpenLastActive == 2000000000ll);
	Open.End();
	CHECK(Provider.Pump() == 2);
}

TEST_CASE("Replay - before schema-ready it writes names, ids, times and status and no value, open or drained; after it, what Log keeps", "[OnlineTracing][Replay][Redaction]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	EndFailedTrace(2, TEXT("NeedleBefore1"));
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.OpenBefore", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Open, ReplayNote, TEXT("NeedleOpen2"));
	FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK_FALSE(Result.bSchemaReady);
	CHECK(Result.NumSpans == 3);
	TArray<FString> Taken = Lines.CopyLines();
	for (const FString& Line : Taken)
	{
		CHECK_FALSE(Line.Contains(TEXT("Needle")));
		CHECK_FALSE(Line.Contains(TEXT("login_failed")));
	}
	// Every span it replayed is a record, so the checks below run on each.
	const TArray<TSharedPtr<FJsonObject>> BeforeSchema = ParseRecords(Taken);
	REQUIRE(BeforeSchema.Num() == Result.NumSpans);
	for (const TSharedPtr<FJsonObject>& Record : BeforeSchema)
	{
		CHECK(Record->GetObjectField(TEXT("span"))->GetArrayField(TEXT("attributes")).IsEmpty());
		CHECK_FALSE(Record->GetObjectField(TEXT("span"))->GetStringField(TEXT("name")).IsEmpty());
	}
	REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()));
	// After the schema an open span's copy is redacted for Log too: a FreeText value drops by default.
	UE_ONLINE_TRACE_SET_ATTR(Open, ReplayFreeText, TEXT("NeedleFree4"));
	EndFailedTrace(2, TEXT("NeedleAfter3"));
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayBeforeSchema) == 1);
	Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.bSchemaReady);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayBeforeSchema) == 1);
	Taken = Lines.CopyLines();
	const bool bHasAfter = Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("NeedleAfter3")); });
	CHECK(bHasAfter);
	// The open span is redacted when copied, now with the schema; the Sensitive value never.
	const bool bHasOpen = Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("NeedleOpen2")); });
	CHECK(bHasOpen);
	CHECK_FALSE(Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("NeedleFree4")); }));
	// An entry drained before the schema is not decided again.
	CHECK_FALSE(Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("NeedleBefore1")); }));
	CHECK_FALSE(Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(SecretNeedle) || Line.Contains(TEXT("replay.secret")); }));
	Open.End();
}

TEST_CASE("Replay - a schema published once replay has begun cannot put project Resource values in a replay that reports no schema", "[OnlineTracing][Replay][Redaction]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	FTracingProviderTestAccess::PublishFallbackResource(Provider.Get(), TEXT("ReplayService"), TEXT("1.0"));
	FTracingResource Project;
	Project.Set(ReplayNote, TEXT("ProjectValue7"));
	REQUIRE(FTracingProviderTestAccess::SetProjectResource(Provider.Get(), Project, false));
	EndFailedTrace(1);
	FTracingProviderTestAccess::SetReplayHook(Provider.Get(), [&Provider]() { FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()); });
	ON_SCOPE_EXIT
	{
		FTracingProviderTestAccess::SetReplayHook(Provider.Get(), nullptr);
	};
	TestUtils::FScopedLogLines Lines(TEXT("[Replay][resource_record] "));
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	// The Resource is read before the schema state the result reports, so a value it holds implies schema-ready.
	CHECK(Taken[0].Contains(TEXT("ProjectValue7"), ESearchCase::CaseSensitive) == Result.bSchemaReady);
}

TEST_CASE("Replay - a second call while one runs returns at once with nothing written and the busy flag set", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	FTracingReplayResult Inner;
	FTracingProviderTestAccess::SetReplayHook(Provider.Get(), [&Provider, &Inner]()
	{
		Inner = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	});
	TestUtils::FScopedLogLines BusyLines(TEXT("[Replay][refused_busy] Reason=[Busy]"));
	const FTracingReplayResult Outer = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	FTracingProviderTestAccess::SetReplayHook(Provider.Get(), nullptr);
	CHECK(BusyLines.CopyLines().Num() == 1);
	CHECK(Inner.bRefusedBusy);
	CHECK(Inner.NumSpans == 0);
	CHECK(Inner.NumBytes == 0);
	CHECK_FALSE(Outer.bRefusedBusy);
	CHECK(Outer.NumSpans == 2);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayRefusedBusy) == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls) == 1);
}

TEST_CASE("Replay - a call from another thread while one runs is refused, and the first completes", "[OnlineTracing][Replay][Threads]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	FTracingReplayResult Other;
	FTracingProviderTestAccess::SetReplayHook(Provider.Get(), [&Provider, &Other]()
	{
		TestUtils::FJoinedThread Thread([&Provider, &Other]()
		{
			Other = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
		});
		Thread.Join();
	});
	const FTracingReplayResult First = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	FTracingProviderTestAccess::SetReplayHook(Provider.Get(), nullptr);
	CHECK(Other.bRefusedBusy);
	CHECK(Other.NumSpans == 0);
	CHECK(First.NumSpans == 2);
}

TEST_CASE("Replay - from a sink it writes nothing, with one line", "[OnlineTracing][Replay]")
{
	struct FReplayingSink final : ISpanSnapshotSink
	{
		explicit FReplayingSink(FTracingProvider& InProvider)
			: Provider(InProvider)
		{
		}

		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Result = Provider.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
		}

		FTracingProvider& Provider;
		FTracingReplayResult Result;
	};
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Replay][refused_on_draining_thread] Call=[FlushFailureReplay]"));
	FReplayingSink Sink(Provider.Get());
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	EndFailedTrace(1);
	Provider.Pump();
	CHECK(Sink.Result.NumSpans == 0);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls) == 0);
}

TEST_CASE("Replay - with its log category below Log it drains, copies, writes and counts nothing, and logs one Warning; the trace stays to replay", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Restore(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	REQUIRE(Provider.Get().GetNumPendingSpans() == 2);
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Replay]["));
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	FTracingReplayResult Result;
	{
		TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Warning);
		Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	}
	CHECK(Provider.Get().GetNumPendingSpans() == 2);
	CHECK(Result.NumSpans == 0);
	CHECK(Result.NumBytes == 0);
	CHECK(Result.NumLeftOut == 0);
	CHECK(Lines.CopyLines().IsEmpty());
	REQUIRE(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Replay][refused_log_not_active] Call=[FlushFailureReplay], Needs=[Log]")) == 1);
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::ReplayCalls) == 0);
	CHECK(Totals.Get(ETracingDrainCounter::ReplaySpans) == 0);
	CHECK(Totals.Get(ETracingDrainCounter::ReplayBytes) == 0);
	CHECK(Totals.Get(ETracingDrainCounter::ReplayLeftOut) == 0);
	// Back at Log, nothing was taken from it.
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 2);
	CHECK(Lines.CopyLines().Num() == 2);
}

TEST_CASE("Replay - a record line its log category drops mid-replay is left out, not counted as written", "[OnlineTracing][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	Provider.Pump();
	TestUtils::FScopedLogVerbosity Restore(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	FTracingReplayResult Result;
	{
		FLowerOnStarted Lower;
		Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	}
	CHECK(Result.NumSpans == 0);
	CHECK(Result.NumLeftOut == 2);
	CHECK(Result.NumBytes == 2 * 256);
	CHECK(Lines.CopyLines().IsEmpty());
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplaySpans) == 0);
}

#if !PLATFORM_USES_FIXED_GMalloc_CLASS
TEST_CASE("Replay - its copies and record text hold no byte of a value once freed", "[OnlineTracing][Replay][Privacy]")
{
	if (!TestUtils::FCountingMalloc::CanSizeBlocks())
	{
		SKIP("This allocator gives no block's size, so a freed block cannot be scanned.");
	}
	static constexpr ANSICHAR Needle[] = "NeedleFreed9";
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2, TEXT("NeedleFreed9"));
	Provider.Pump();
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.OpenNeedle", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Open, ReplayNote, TEXT("NeedleFreed9"));
	TestUtils::FScopedLogVerbosity Restore(LogOnlineTracing, ELogVerbosity::Log);
	FTracingReplayResult Result;
	{
		// Its lines are dropped once it has begun, so only its own copies and text hold the needle. No assertion runs
		// while the scan is armed.
		FLowerOnStarted Lower;
		TestUtils::FCountingMalloc::Get();
		TestUtils::FCountingMalloc::ArmFreedScan(Needle, UE_ARRAY_COUNT(Needle) - 1);
		Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
		TestUtils::FCountingMalloc::DisarmFreedScan();
	}
	const int32 NumHits = TestUtils::FCountingMalloc::GetNumNeedleHits();
	const int32 NumScanned = TestUtils::FCountingMalloc::GetNumFreedScanned();
	const int32 NumUnscanned = TestUtils::FCountingMalloc::GetNumFreedUnscanned();
	// Before the skip: a hit fails the test whatever went unscanned.
	CHECK(NumHits == 0);
	if (NumUnscanned > 0)
	{
		SKIP("This allocator gave no size for some freed blocks, so they could not be scanned.");
	}
	CHECK(Result.NumLeftOut == 3);
	CHECK(NumScanned > 0);
	Open.End();
	Provider.Pump();
}
#endif

TEST_CASE("Replay - FlushTracingFailureReplay with nothing installed returns an empty result with one Log line; the installer forwards it", "[OnlineTracing][Replay][Integration]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedLogLines Lines(TEXT("FlushTracingFailureReplay"));
	const FTracingReplayResult None = FlushTracingFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(None.NumSpans == 0);
	CHECK(None.NumBytes == 0);
	CHECK(Lines.CopyLines().Num() == 1);

	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.Installed", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ERROR(Root, "installed_failed");
	Root.End();
	const FTracingReplayResult Installed = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Installed.NumSpans == 1);
	Install.Installer.Shutdown();
	TestUtils::FScopedLogLines ShutLines(TEXT("FlushTracingFailureReplay"));
	CHECK(Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 0);
	const TArray<FString> Shut = ShutLines.CopyLines();
	REQUIRE(Shut.Num() == 1);
	CHECK(Shut[0].Contains(TEXT("[Integration][provider_shut_down] Call=[FlushTracingFailureReplay]")));
}

namespace
{
	/** An Otlp sink that blocks in its first batch until released, so another thread holds the drain lock. */
	struct FBlockingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			bEntered.store(true);
			if (!TestUtils::WaitUntil([this]() { return bRelease.load(); }))
			{
				bReleaseTimedOut.store(true);
			}
		}

		std::atomic<bool> bEntered = false;
		std::atomic<bool> bRelease = false;
		/** Read once the draining thread is joined; the sink then released itself, so the test failed to. */
		std::atomic<bool> bReleaseTimedOut = false;
	};
}

TEST_CASE("Replay - it drains every span pending at the call, past the drain budget, and writes each once", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.DrainBudget = 2;
	});
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	const FTraceId Failed = EndFailedTrace(10);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 10);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	CHECK(CountTrace(Records, Failed) == 10);
	TSet<FString> SpanIds;
	for (const TSharedPtr<FJsonObject>& Record : Records)
	{
		SpanIds.Add(Record->GetObjectField(TEXT("span"))->GetStringField(TEXT("spanId")));
	}
	CHECK(SpanIds.Num() == 10);
}

TEST_CASE("Replay - a watched span that ends while replay chooses is copied once, as ended", "[OnlineTracing][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.EndsInChoice", { .Parent = FSpanParent::Root() });
	REQUIRE(Open.IsRecording());
	int32 NumOpen = 0;
	int32 NumEnded = 0;
	TArray<FSpanPool::FReplaySpan> Spans;
	const bool bViewed = Provider.GetPool().ReplayView(1.0, Spans, [&Open](TArray<FSpanPool::FReplaySpan>& InSlots)
	{
		CHECK(InSlots.Num() == 1);
		Open.End();
	},
	[&NumOpen, &NumEnded](const FSpanSnapshot& Snapshot, const bool bOpen)
	{
		++(bOpen ? NumOpen : NumEnded);
	});
	CHECK(bViewed);
	CHECK(NumOpen == 0);
	CHECK(NumEnded == 1);
	CHECK(Provider.Pump() == 1);
}

TEST_CASE("Replay - once the provider is shut down it skips the drain and the open spans, writes the ring alone and says why", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	const FTraceId Drained = EndFailedTrace(2);
	Provider.Pump();
	EndFailedTrace(1);
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.OpenAtShutdown", { .Parent = FSpanParent::Root() });
	Provider.Get().LatchShutdown();
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.bDrainSkipped);
	CHECK(Result.NumSpans == 2);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 1);
	const TArray<FString> Taken = Lines.CopyLines();
	CHECK(CountTrace(ParseRecords(Taken), Drained) == 2);
	CHECK(Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")) && Line.Contains(TEXT("Drain=[SkippedShutDown]")); }));
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayDrainSkipped) == 1);
	Open.End();
}

TEST_CASE("Replay - with the drain held past its wait it writes the ring alone, says so and counts it", "[OnlineTracing][Replay][Threads]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	const FTraceId Drained = EndFailedTrace(2);
	Provider.Pump();
	FBlockingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.bRelease.store(true);
	};
	EndFailedTrace(1);
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	FTracingReplayResult Result;
	bool bEntered = false;
	{
		TestUtils::FJoinedThread Draining([&Provider]() { Provider.Pump(); });
		bEntered = TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); });
		if (bEntered)
		{
			Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
		}
		Sink.bRelease.store(true);
		Draining.Join();
	}
	REQUIRE(bEntered);
	CHECK_FALSE(Sink.bReleaseTimedOut.load());
	CHECK(Result.bDrainSkipped);
	const TArray<FString> Taken = Lines.CopyLines();
	CHECK(CountTrace(ParseRecords(Taken), Drained) == 2);
	CHECK(Taken.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")) && Line.Contains(TEXT("Drain=[SkippedBusy]")); }));
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayDrainSkipped) == 1);
}

TEST_CASE("Replay - a replay on another thread while the installer shuts down neither drains nor publishes there, and the shutdown line counts it; one that starts after returns at once", "[OnlineTracing][Replay][Integration][Threads]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.AtShutdown", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Root, "shutdown_failed");
	}
	Install.Pump();
	std::atomic<uint32> PublishThread = 0;
	const FDelegateHandle Handle = Provider.OnStats().AddLambda([&PublishThread](const FTracingStats& Stats)
	{
		PublishThread.store(FPlatformTLS::GetCurrentThreadId());
	});
	TestUtils::FScopedLogLines ShutdownLines(TEXT("[Installer][shut_down]"));
	TestUtils::FScopedWarningCapture Warnings;
	// The replay holds its busy flag in the hook until the game thread has shut the provider down.
	std::atomic<bool> bInReplay = false;
	std::atomic<bool> bShutDown = false;
	std::atomic<bool> bHookTimedOut = false;
	FTracingProviderTestAccess::SetReplayHook(Provider, [&bInReplay, &bShutDown, &bHookTimedOut]()
	{
		bInReplay.store(true);
		if (!TestUtils::WaitUntil([&bShutDown]() { return bShutDown.load(); }))
		{
			bHookTimedOut.store(true);
		}
	});
	FTracingReplayResult Result;
	bool bEntered = false;
	{
		TestUtils::FJoinedThread Replaying([&Install, &Result]()
		{
			Result = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
		});
		bEntered = TestUtils::WaitUntil([&bInReplay]() { return bInReplay.load(); });
		Install.Installer.Shutdown();
		bShutDown.store(true);
		Replaying.Join();
	}
	GLog->Flush();
	FTracingProviderTestAccess::SetReplayHook(Provider, nullptr);
	Provider.OnStats().Remove(Handle);
	REQUIRE(bEntered);
	CHECK_FALSE(bHookTimedOut.load());
	// The replay held its busy flag past shutdown's wait: shutdown says so once and goes on.
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Installer][shutdown_replay_in_flight] ReplayInFlight=[true]")) == 1);
	CHECK(Result.bDrainSkipped);
	CHECK(Result.NumSpans == 1);
	CHECK(PublishThread.load() == FPlatformTLS::GetCurrentThreadId());
	const TArray<FString> Shutdown = ShutdownLines.CopyLines();
	REQUIRE(Shutdown.Num() == 1);
	CHECK(Shutdown[0].Contains(TEXT("ReplayCalls=[1]")));

	// A caller that read the provider before shutdown cleared it, and gets the busy flag once the first replay ends.
	TestUtils::FScopedLogLines LateLines(TEXT("[Replay]["));
	const FTracingReplayResult Late = Provider.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Late.NumSpans == 0);
	CHECK(Late.NumBytes == 0);
	CHECK_FALSE(Late.bRefusedBusy);
	const TArray<FString> LateTaken = LateLines.CopyLines();
	REQUIRE(LateTaken.Num() == 1);
	CHECK(LateTaken[0].Contains(TEXT("[Replay][provider_shut_down] Call=[FlushFailureReplay]")));
	CHECK(Provider.GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls) == 1);
}

TEST_CASE("Replay - shutdown skips each drain a sink holds past its wait, counts them and logs one Warning, and goes on", "[OnlineTracing][Replay][Integration][Threads]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	for (const int32 NumSkipped : { 1, 2 })
	{
		CAPTURE(NumSkipped);
		TestUtils::FScopedTracingInstall Install;
		Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Real;
		Install.StartupWithTestScope();
		FTracingProvider& Provider = Install.GetInstalledProvider();
		// With both drains skipped the sink outlasts the drainer's stop on purpose, so that stop gives up in a moment,
		// not 10 s. With one skipped, the stop waits for the worker to release the sink: the default wait, however late
		// the worker runs.
		if (NumSkipped == 2)
		{
			FTracingDrainerTestAccess::SetStopWaitSeconds(FTracingProviderTestAccess::GetDrainer(Provider), 0.05);
		}
		FBlockingSink Sink;
		TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
		// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
		ON_SCOPE_EXIT
		{
			Sink.bRelease.store(true);
		};
		StartSpan(OnlineTracingTestScope, "Replay.HeldAtShutdown", { .Parent = FSpanParent::Root() }).End();
		const bool bEntered = TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); });
		TestUtils::FScopedLogLines ShutdownLines(TEXT("[Installer][shut_down]"));
		TestUtils::FScopedWarningCapture Warnings;
		bool bSkipped = false;
		{
			// Shutdown runs on this thread, which installed; a worker releases the sink once shutdown has given up its
			// drains, the first or both.
			TestUtils::FJoinedThread Releasing([&Install, &Sink, &bSkipped, NumSkipped]()
			{
				bSkipped = TestUtils::WaitUntil([&Install, NumSkipped]() { return FTracingInstallerTestAccess::GetNumSkippedShutdownDrains(Install.Installer) >= NumSkipped; });
				Sink.bRelease.store(true);
			});
			Install.Installer.Shutdown();
			Releasing.Join();
		}
		GLog->Flush();
		REQUIRE(bEntered);
		REQUIRE(bSkipped);
		CHECK_FALSE(Sink.bReleaseTimedOut.load());
		CHECK(FTracingInstallerTestAccess::GetNumSkippedShutdownDrains(Install.Installer) == NumSkipped);
		// Both skipped: the sink also held the drainer's own drain past its stop, which leaves its loop, with one
		// Error.
		const FString AllWarnings = FString::Join(Warnings.GetLines(), TEXT(" | "));
		CAPTURE(AllWarnings);
		CHECK(Warnings.GetLines().Num() == NumSkipped);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][shutdown_drain_skipped]")) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("[Drainer][stop_timed_out]")) == NumSkipped - 1);
		const TArray<FString> Shutdown = ShutdownLines.CopyLines();
		REQUIRE(Shutdown.Num() == 1);
		CHECK(Shutdown[0].Contains(FString::Printf(TEXT("SkippedShutdownDrains=[%d]"), NumSkipped)));
	}
}

TEST_CASE("Replay - a ticked drainer's stop and the drain before a fork wait a bounded time for a drain lock another thread's sink holds, and go on", "[OnlineTracing][Replay][Fork][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	// The default host ticks the drainer on the caller's thread.
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FBlockingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	ON_SCOPE_EXIT
	{
		Sink.bRelease.store(true);
	};
	StartSpan(OnlineTracingTestScope, "Replay.HeldByWorker", { .Parent = FSpanParent::Root() }).End();
	std::atomic<bool> bPreForkReturned = false;
	bool bReleasedByWatchdog = false;
	bool bEntered = false;
	{
		// A worker drains, and its sink holds the drain lock until the fork's handler has returned, or a watchdog gives
		// up.
		TestUtils::FJoinedThread Draining([&Provider]() { FTracingProviderTestAccess::GetPool(Provider).Pump(); });
		bEntered = TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); });
		StartSpan(OnlineTracingTestScope, "Replay.PendingAtFork", { .Parent = FSpanParent::Root() }).End();
		TestUtils::FJoinedThread Watchdog([&bPreForkReturned, &bReleasedByWatchdog, &Sink]()
		{
			bReleasedByWatchdog = !TestUtils::WaitUntil([&bPreForkReturned]() { return bPreForkReturned.load(); });
			Sink.bRelease.store(true);
		});
		TestUtils::FScopedWarningCapture Warnings;
		FTracingInstallerTestAccess::PreFork(Install.Installer);
		bPreForkReturned.store(true);
		Watchdog.Join();
		Draining.Join();
		GLog->Flush();
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][pre_fork_drain_skipped]")) == 1);
	}
	REQUIRE(bEntered);
	CHECK_FALSE(bReleasedByWatchdog);
	CHECK_FALSE(Sink.bReleaseTimedOut.load());
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Parent);
}

TEST_CASE("Replay - its entry state lives apart from the installer, so a replay after the installer is freed reads only it and says shut down", "[OnlineTracing][Replay][Integration]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	// The module's installer uses the process's entry, which is never freed, and the public call reads it alone.
	CHECK(&GetProcessTracingReplayEntry() == &GetProcessTracingReplayEntry());
	FTracingReplayEntry Entry;
	{
		TestUtils::FScopedTracingInstall Install(Entry);
		Install.StartupWithTestScope();
		CHECK(Entry.GetProvider() == &Install.GetInstalledProvider());
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.EntryInstalled", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Root, "entry_failed");
		Root.End();
		CHECK(Entry.Flush(FTracingReplayFilter(), 64 * 1024).NumSpans == 1);
	}
	CHECK(Entry.GetProvider() == nullptr);
	TestUtils::FScopedLogLines Lines(TEXT("FlushTracingFailureReplay"));
	CHECK(Entry.Flush(FTracingReplayFilter(), 64 * 1024).NumSpans == 0);
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(Taken[0].Contains(TEXT("[Integration][provider_shut_down] Call=[FlushTracingFailureReplay]")));
}

TEST_CASE("Replay - FlushTracingFailureReplay reads the process's entry alone, with no module object, before and after shutdown", "[OnlineTracing][Replay][Integration]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	FTracingReplayEntry& ProcessEntry = GetProcessTracingReplayEntry();
	REQUIRE(ProcessEntry.GetProvider() == nullptr);
	// The process's entry is process-wide: put its shut-down flag back as it was, so the next case finds it as this
	// one did.
	const bool bWasShutDown = FTracingInstallerTestAccess::IsReplayEntryShutDown(ProcessEntry);
	ON_SCOPE_EXIT
	{
		FTracingInstallerTestAccess::SetReplayEntryShutDown(ProcessEntry, bWasShutDown);
	};
	{
		TestUtils::FScopedTracingInstall Install(ProcessEntry);
		Install.StartupWithTestScope();
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.PublicCall", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Root, "public_failed");
		Root.End();
		// No OnlineTracing module object exists in this binary: the public call reaches the provider through the entry.
		CHECK(FlushTracingFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 1);
	}
	CHECK(ProcessEntry.GetProvider() == nullptr);
	TestUtils::FScopedLogLines Lines(TEXT("FlushTracingFailureReplay"));
	CHECK(FlushTracingFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 0);
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(Taken[0].Contains(TEXT("[Integration][provider_shut_down] Call=[FlushTracingFailureReplay]")));
}

TEST_CASE("Replay - copying an open span counts none of its removed values: its drain counts them once", "[OnlineTracing][Replay][Redaction]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Replay.OpenSecret", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Open, ReplaySecret, TEXT("secret"));
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumOpenSpans == 1);
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumOpenSpans == 1);
	Open.End();
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::SensitiveValuesRemoved) == 1);
}

TEST_CASE("Replay - a caller under FTracingSuppressionScope replays as any other", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Replay]["));
	FTracingReplayResult Result;
	{
		FTracingSuppressionScope Suppressed;
		Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	}
	CHECK(Result.NumSpans == 2);
	CHECK(Warnings.GetLines().IsEmpty());
}

TEST_CASE("Replay - its drain publishes no stats on the replaying thread; the next drain does", "[OnlineTracing][Replay][Stats]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(1);
	int32 NumReceived = 0;
	const FDelegateHandle Handle = Provider.Get().OnStats().AddLambda([&NumReceived](const FTracingStats& Stats) { ++NumReceived; });
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, false);
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 1);
	CHECK(NumReceived == 0);
	Provider.Pump();
	CHECK(NumReceived == 1);
	Provider.Get().OnStats().Remove(Handle);
}

TEST_CASE("Replay - each record line begins with the span's own ids, whatever its error code and values hold", "[OnlineTracing][Replay][Privacy]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.Forged", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Root, ReplayNote, TEXT(" trace_id=0123456789abcdef0123456789abcdef"));
	UE_ONLINE_TRACE_SET_ERROR(Root, "x trace_id=0123456789abcdef0123456789abcdef");
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	const FSpanId SpanId = Root.GetContext().GetSpanId();
	Root.End();
	TestUtils::FScopedLogLines Lines(RecordPrefix);
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 1);
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	const int32 At = Taken[0].Find(TEXT("trace_id="), ESearchCase::CaseSensitive);
	REQUIRE(At != INDEX_NONE);
	CHECK(Taken[0].Mid(At, 66).Equals(FString::Printf(TEXT("trace_id=%s span_id=%s"), *TraceHex(TraceId), *BytesToHexLower(SpanId.GetBytes().GetData(), SpanId.GetBytes().Num())), ESearchCase::CaseSensitive));
	CHECK(Taken[0].Contains(TEXT("0123456789abcdef0123456789abcdef")));
}

TEST_CASE("Replay - it writes the chosen traces oldest first, so the newest is nearest the log's tail; MaxBytes below the frame writes nothing", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Always, &Clock](FTracingProviderConfig& Config)
	{
		WithReplay(Config, Always);
		Config.Clock = &Clock;
	});
	const FTraceId Older = EndFailedTrace(2);
	Provider.Pump();
	Clock.AdvanceSeconds(1.0);
	const FTraceId Newer = EndFailedTrace(2);
	Provider.Pump();
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 4);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseRecords(Lines.CopyLines());
	REQUIRE(Records.Num() == 4);
	CHECK(Records[0]->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(TraceHex(Older), ESearchCase::CaseSensitive));
	CHECK(Records[1]->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(TraceHex(Older), ESearchCase::CaseSensitive));
	CHECK(Records[2]->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(TraceHex(Newer), ESearchCase::CaseSensitive));
	CHECK(Records[3]->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(TraceHex(Newer), ESearchCase::CaseSensitive));
	// Refused before any lock or drain: a pending span stays pending, and one Warning says why.
	EndFailedTrace(2);
	REQUIRE(Provider.Get().GetNumPendingSpans() == 2);
	const uint64 CallsBefore = Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls);
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Replay]["));
	const FTracingReplayResult Small = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 100);
	CHECK(Small.bMaxBytesTooSmall);
	CHECK(Small.NumSpans == 0);
	CHECK(Small.NumLeftOut == 0);
	CHECK(Small.NumBytes == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 2);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls) == CallsBefore + 1);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Replay][refused_max_bytes_too_small] MaxBytes=[100], MinBytes=[512]")) == 1);
}

TEST_CASE("Replay - it flushes the log after its closing line, so the lines are in the log when it returns", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { WithReplay(Config, Always); });
	EndFailedTrace(2);
	FFlushAfterEnded Device;
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumSpans == 2);
	CHECK(Device.bSawEnded.load());
	CHECK(Device.NumFlushesAfterEnded.load() > 0);
}

TEST_CASE("Replay - it writes the Log sink's Resource inside the frame, counted in MaxBytes, and counts a cut record", "[OnlineTracing][Replay][Integration]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Replay.WithResource", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Root, "resource_failed");
	}
	TestUtils::FScopedLogLines Lines(TEXT("[Replay]["));
	const FTracingReplayResult Full = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Full.NumSpans == 1);
	CHECK(Full.NumCut == 0);
	const TArray<FString> Taken = Lines.CopyLines();
	const int32 Begins = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][started] ")); });
	const int32 Resource = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][resource_record] {")); });
	const int32 Record = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(RecordPrefix); });
	const int32 Ends = Taken.IndexOfByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")); });
	REQUIRE(Begins != INDEX_NONE);
	REQUIRE(Resource != INDEX_NONE);
	CHECK(Begins < Resource);
	CHECK(Resource < Record);
	CHECK(Record < Ends);
	REQUIRE(Record != INDEX_NONE);
	// The two frame lines at 256 each, and each other line as its text plus the allowance of 64.
	CHECK(Full.NumBytes == 2 * 256 + (Taken[Resource].Len() + 64) + (Taken[Record].Len() + 64));
	TSharedPtr<FJsonObject> Object;
	const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(Taken[Resource].Mid(Taken[Resource].Find(TEXT("{"))));
	REQUIRE(FJsonSerializer::Deserialize(Reader, Object));
	CHECK(Object->HasField(TEXT("resource")));
	// Room for the frame and a short Resource only: the Resource is cut to fit, and no trace fits.
	const FTracingReplayResult Cut = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 26 + 64 + 120);
	CHECK(Cut.NumCut == 1);
	CHECK(Cut.NumSpans == 0);
	CHECK(Cut.NumLeftOut == 1);
	CHECK(Install.GetInstalledProvider().GetCounterTotals().Get(ETracingDrainCounter::ReplayRecordsCut) == 1);
	const TArray<FString> CutLines = Lines.CopyLines();
	CHECK(CutLines.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("[Replay][ended] ")) && Line.Contains(TEXT("Cut=[1]")); }));
	// Room for no Resource entry at all: the Resource is cut to nothing, and counted.
	TestUtils::FScopedLogLines NoRoomLines(TEXT("[Replay][resource_record]"));
	const FTracingReplayResult NoRoom = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 26 + 64 + 10);
	CHECK(NoRoom.NumCut == 1);
	CHECK(NoRoomLines.CopyLines().IsEmpty());
	// Room for not one byte of it: still cut to nothing, and counted.
	const FTracingReplayResult NoByte = Install.Installer.FlushFailureReplay(FTracingReplayFilter(), 2 * 256 + 26 + 64);
	CHECK(NoByte.NumCut == 1);
	CHECK(NoRoomLines.CopyLines().IsEmpty());
}
} // UE::Online::Trace
