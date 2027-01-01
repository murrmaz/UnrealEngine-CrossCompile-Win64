// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/Count.h"
#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingPackedSpan.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingReplay.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingSchema.h"
#include "LogTestUtils.h"
#include "Misc/Fork.h"
#include "Misc/StringOutputDevice.h"
#include "Online/Trace/TracingStats.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "CountingMalloc.h"
#include "Misc/ScopeExit.h"
#include "TraceTestValues.h"
#include "TracingInstallTestUtils.h"

// Failure replay's ring: its size, what it protects, its depth per scope, its eviction, and what it never holds.

UE_ONLINE_TRACE_DEFINE_SCOPE(OnlineTracingRingTestScope, "OnlineTracing.RingTest");

namespace UE::Online::Trace
{

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RingNote, "ring.note", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RingPii, "ring.pii", Pii, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RingFreeText, "ring.freetext", None, FreeText, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RingSecret, "ring.secret", Sensitive, Identifier, 32);

	const TCHAR* const NoteNeedle = TEXT("NeedleNote1");
	const TCHAR* const PiiNeedle = TEXT("NeedlePii2");
	const TCHAR* const FreeTextNeedle = TEXT("NeedleFree3");
	const TCHAR* const SecretNeedle = TEXT("NeedleSecret4");

	/** The three scopes the ring tests use, the first on the failure watch. */
	FTracingProviderConfig& WithRingScopes(FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest"), TEXT("OnlineTracing.RingTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		return Config;
	}

	/** A rounding allocator can make more entries fit, so the ring holds at least NumEntries: derive counts from it. */
	void WithRingEntries(FTracingProviderConfig& Config, const int32 NumEntries)
	{
		Config.Boot.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(Config.Boot, NumEntries));
	}

	/** The provider's ring, which the test requires. */
	FTracingReplayRing& RequireRing(TestUtils::FScopedPoolProvider& Provider)
	{
		FTracingReplayRing* const Ring = FTracingProviderTestAccess::GetRing(Provider.Get());
		REQUIRE(Ring != nullptr);
		return *Ring;
	}

	/** A copy of every entry the ring holds. */
	TArray<TArray<uint8>> CopyEntries(const FTracingReplayRing& Ring, const ERingSelection Selection = ERingSelection::All)
	{
		TArray<FRingEntryRef> Refs;
		Ring.CollectEntries(Selection, {}, Refs);
		TArray<TArray<uint8>> Copies;
		for (const FRingEntryRef& Ref : Refs)
		{
			TArray<uint8>& Copy = Copies.AddDefaulted_GetRef();
			Copy.SetNumZeroed(Ring.GetLayout().GetEntryBytes());
			REQUIRE(Ring.CopyEntry(Ref, Copy.GetData()));
		}
		return Copies;
	}

	/** How many entries the ring holds of the trace TraceId. */
	int32 CountTrace(const FTracingReplayRing& Ring, const FTraceId& TraceId, const ERingSelection Selection = ERingSelection::All)
	{
		TArray<FRingEntryRef> Refs;
		Ring.CollectEntries(Selection, { TraceId }, Refs);
		return Refs.Num();
	}

	/** How many replay record lines name TraceId as their trace. */
	int32 CountRecordLines(const TArray<FString>& Lines, const FTraceId& TraceId)
	{
		const FString Prefix = FString::Printf(TEXT("[Replay][span_record] trace_id=%s "), *BytesToHexLower(TraceId.GetBytes().GetData(), TraceId.GetBytes().Num()));
		return Algo::CountIf(Lines, [&Prefix](const FString& Line) { return Line.Contains(Prefix, ESearchCase::CaseSensitive); });
	}

	/** Whether the ring holds SpanId among the entries Selection asks for. */
	bool HoldsSpan(const FTracingReplayRing& Ring, const FSpanId& SpanId, const ERingSelection Selection)
	{
		for (const TArray<uint8>& Entry : CopyEntries(Ring, Selection))
		{
			if (FPackedSpanLayout::GetHeader(Entry.GetData()).SpanId == SpanId)
			{
				return true;
			}
		}
		return false;
	}

	/** Whether Bytes holds Needle's UTF-8 bytes anywhere, scanned byte by byte. */
	bool HoldsBytes(const TArray<uint8>& Bytes, const TCHAR* const Needle)
	{
		const FTCHARToUTF8 Utf8(Needle);
		const int32 Len = Utf8.Length();
		for (int32 Start = 0; Start + Len <= Bytes.Num(); ++Start)
		{
			if (FMemory::Memcmp(Bytes.GetData() + Start, Utf8.Get(), Len) == 0)
			{
				return true;
			}
		}
		return false;
	}

	/** Starts and ends a root in Scope with Status, and returns its trace id. */
	FTraceId EndRoot(const FTraceScope& Scope, const ESpanStatus Status)
	{
		FOwnedSpan Root = StartSpan(Scope, "Ring.Root", { .Parent = FSpanParent::Root() });
		const FTraceId TraceId = Root.GetContext().GetTraceId();
		if (Status == ESpanStatus::Error)
		{
			UE_ONLINE_TRACE_SET_ERROR(Root, "ring_failed");
		}
		else if (Status == ESpanStatus::Ok)
		{
			UE_ONLINE_TRACE_SET_OK(Root);
		}
		Root.End();
		return TraceId;
	}

	/** Across the three ring scopes, its root in the failure-watch scope, ending with Status; drained as it goes. */
	FTraceId RunLogin(TestUtils::FScopedPoolProvider& Provider, const int32 NumSpans, const ESpanStatus Status, TArray<FSpanId>* const OutChildren = nullptr)
	{
		const FTraceScope* const Scopes[] = { &OnlineTracingTestScope, &OnlineTracingOtherTestScope, &OnlineTracingRingTestScope };
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.Login", { .Parent = FSpanParent::Root() });
		REQUIRE(Root.IsRecording());
		for (int32 Index = 1; Index < NumSpans; ++Index)
		{
			FOwnedSpan Step = StartSpan(*Scopes[Index % 3], "Ring.LoginStep", { .Parent = Root });
			REQUIRE(Step.IsRecording());
			if (OutChildren)
			{
				OutChildren->Add(Step.GetContext().GetSpanId());
			}
			Step.End();
			if (Index % 8 == 0)
			{
				Provider.Pump();
			}
		}
		if (Status == ESpanStatus::Error)
		{
			UE_ONLINE_TRACE_SET_ERROR(Root, "login_failed");
		}
		else
		{
			UE_ONLINE_TRACE_SET_OK(Root);
		}
		const FTraceId TraceId = Root.GetContext().GetTraceId();
		Root.End();
		Provider.Pump();
		return TraceId;
	}

	/** NumSpans unrelated roots that succeed, round robin over the three ring scopes, drained as they go. */
	void RunUnrelated(TestUtils::FScopedPoolProvider& Provider, const int32 NumSpans)
	{
		const FTraceScope* const Scopes[] = { &OnlineTracingTestScope, &OnlineTracingOtherTestScope, &OnlineTracingRingTestScope };
		for (int32 Index = 0; Index < NumSpans; ++Index)
		{
			EndRoot(*Scopes[Index % 3], ESpanStatus::Ok);
			if (Index % 8 == 7)
			{
				Provider.Pump();
			}
		}
		Provider.Pump();
	}
}

/** Reads the ring's bookkeeping. */
struct FTracingReplayRingTestAccess
{
	static int32 GetScopeCount(const FTracingReplayRing& Ring, const FScopeNameId Scope)
	{
		return Ring.ScopeLists[Ring.GetScopeIndex(Scope)].Num;
	}

	static int32 GetNumProtectedTraces(const FTracingReplayRing& Ring)
	{
		return Ring.NumProtectedTraces;
	}

	/** Every byte of every entry, held or free. */
	static TArray<uint8> GetAllEntryBytes(const FTracingReplayRing& Ring)
	{
		return Ring.Entries;
	}

	/** Whether the released list itself holds the trace, whatever the ring holds of it. */
	static bool IsListed(const FTracingReplayRing& Ring, const FTraceId& TraceId)
	{
		UE::TUniqueLock Lock(Ring.Mutex);
		return Ring.IsReleasedLocked(TraceId);
	}

	/** The scope lists the ring holds, and how many a ring sized with Boot's registry caps holds. */
	static int32 GetNumScopeLists(const FTracingReplayRing& Ring)
	{
		return Ring.ScopeLists.Num();
	}

	static int32 GetNumScopeLists(const FTracingBootConfig& Boot)
	{
		return FTracingReplayRing::GetNumScopeLists(Boot);
	}
};

TEST_CASE("Ring - at the defaults its fixed entries fit the largest span the caps allow, and its bytes count in the fixed bytes; 0 makes none", "[OnlineTracing][Ring][Bytes]")
{
	const FTracingBootConfig Defaults;
	const FPackedSpanLayout Layout(Defaults);
	const int32 NumEntries = FTracingReplayRing::GetNumEntries(Defaults);
	CHECK(Layout.GetEntryBytes() % 8 == 0);
	CHECK(Layout.GetEntryBytes() >= static_cast<int32>(sizeof(FPackedSpanHeader)) + 8 * 16 + 9 * 16 + 128);
	CHECK(FTracingReplayRing::GetBytes(Defaults) <= static_cast<SIZE_T>(Defaults.ReplayBufferBytes));
	CHECK(FTracingReplayRing::GetNumProtectedTraces(NumEntries) == NumEntries / 8);
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.ReplayBufferBytes = FTracingBootConfig().ReplayBufferBytes;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const SIZE_T RingBytes = Ring.GetBytes();
	CHECK(RingBytes == FTracingReplayRing::GetBytes(Defaults));
	CHECK(Provider.Get().GetCappedBytes() == Provider.GetPool().GetFixedBytes() + RingBytes);
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "ring_sizes", "Case=[defaults], EntryBytes=[{entry_bytes}], Entries=[{entries}], ProtectedTraces=[{protected_traces}], RingBytes=[{ring_bytes}]",
		Layout.GetEntryBytes(), NumEntries, FTracingReplayRing::GetNumProtectedTraces(NumEntries), static_cast<uint64>(RingBytes));

	FTracingBootConfig Top;
	Top.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
	Top.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	Top.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
	Top.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "ring_sizes", "Case=[top of every range], EntryBytes=[{entry_bytes}], Entries=[{entries}], RingBytes=[{ring_bytes}]",
		FPackedSpanLayout(Top).GetEntryBytes(), FTracingReplayRing::GetNumEntries(Top), static_cast<uint64>(FTracingReplayRing::GetBytes(Top)));
	CHECK(FTracingReplayRing::GetNumEntries(Top) > 0);

	Provider.Remake([](FTracingProviderConfig& Config) { Config.Boot.ReplayBufferBytes = 0; });
	CHECK(FTracingProviderTestAccess::GetRing(Provider.Get()) == nullptr);
	CHECK(Provider.Get().GetCappedBytes() == Provider.GetPool().GetFixedBytes());
}

TEST_CASE("Ring - every drained span enters it packed as the pool hands it over, with its ids, names, times and status", "[OnlineTracing][Ring]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	FSpanContext Context;
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Ring.Packed", { .Parent = FSpanParent::Root() });
		Context = Span.GetContext();
		UE_ONLINE_TRACE_SET_ATTR(Span, RingNote, TEXT("kept-value"));
		UE_ONLINE_TRACE_ADD_EVENT(Span, "ring.event");
		UE_ONLINE_TRACE_SET_ERROR(Span, "packed_error");
	}
	CHECK(Provider.Pump() == 1);
	CHECK(Ring.GetNumHeld() == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingInserted) == 1);
	const TArray<TArray<uint8>> Copies = CopyEntries(Ring);
	REQUIRE(Copies.Num() == 1);
	const uint8* const Entry = Copies[0].GetData();
	const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Entry);
	CHECK(Header.TraceId == Context.GetTraceId());
	CHECK(Header.SpanId == Context.GetSpanId());
	CHECK(Header.IsLocalRoot());
	CHECK(Header.Status == ESpanStatus::Error);
	CHECK(Provider.GetRegistry().Resolve(Header.Name) == ANSITEXTVIEW("Ring.Packed"));
	CHECK(Provider.GetRegistry().Resolve(Header.ErrorCode) == ANSITEXTVIEW("packed_error"));
	CHECK(Header.EndUnixNanoseconds >= Header.StartUnixNanoseconds);
	CHECK(Header.StartUnixNanoseconds > 0);
	REQUIRE(Ring.GetLayout().GetAttributes(Entry).Num() == 1);
	CHECK(Ring.GetLayout().GetString(Entry, Ring.GetLayout().GetAttributes(Entry)[0]) == UTF8TEXTVIEW("kept-value"));
	REQUIRE(Ring.GetLayout().GetEvents(Entry).Num() == 1);
	CHECK(Provider.GetRegistry().Resolve(Ring.GetLayout().GetEvents(Entry)[0].Name) == ANSITEXTVIEW("ring.event"));
}

TEST_CASE("Ring - its entries, scanned byte by byte, never hold a value the Log sink drops, before and after schema-ready", "[OnlineTracing][Ring][Redaction]")
{
	for (const bool bDropPiiFromLog : { false, true })
	{
		CAPTURE(bDropPiiFromLog);
		TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [bDropPiiFromLog](FTracingProviderConfig& Config)
		{
			Config.Boot.ReplayBufferBytes = 64 * 1024;
			Config.Boot.MaxValueBytesPerSpan = 256;
			Config.bDropPiiFromLog = bDropPiiFromLog;
		});
		FTracingReplayRing& Ring = RequireRing(Provider);
		const auto WriteAll = []()
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Ring.Values", { .Parent = FSpanParent::Root() });
			UE_ONLINE_TRACE_SET_ATTR(Span, RingNote, NoteNeedle);
			UE_ONLINE_TRACE_SET_ATTR(Span, RingPii, PiiNeedle);
			UE_ONLINE_TRACE_SET_ATTR(Span, RingFreeText, FreeTextNeedle);
			UE_ONLINE_TRACE_SET_ATTR(Span, RingSecret, SecretNeedle);
			UE_ONLINE_TRACE_ADD_EVENT(Span, "ring.values", RingNote, NoteNeedle, RingSecret, SecretNeedle, RingPii, PiiNeedle);
		};
		WriteAll();
		Provider.Pump();
		// Before the schema: deny-all, so no value at all; and an entry is never decided again.
		for (const TArray<uint8>& Entry : CopyEntries(Ring))
		{
			for (const TCHAR* const Needle : { NoteNeedle, PiiNeedle, FreeTextNeedle, SecretNeedle })
			{
				CHECK_FALSE(HoldsBytes(Entry, Needle));
			}
		}
		REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()));
		for (const TArray<uint8>& Entry : CopyEntries(Ring))
		{
			CHECK_FALSE(HoldsBytes(Entry, NoteNeedle));
		}
		WriteAll();
		Provider.Pump();
		const TArray<TArray<uint8>> After = CopyEntries(Ring);
		REQUIRE(After.Num() == 2);
		int32 NumWithNote = 0;
		for (const TArray<uint8>& Entry : After)
		{
			NumWithNote += HoldsBytes(Entry, NoteNeedle) ? 1 : 0;
			CHECK_FALSE(HoldsBytes(Entry, SecretNeedle));
			CHECK_FALSE(HoldsBytes(Entry, FreeTextNeedle));
			if (bDropPiiFromLog)
			{
				CHECK_FALSE(HoldsBytes(Entry, PiiNeedle));
			}
		}
		CHECK(NumWithNote == 1);
		if (!bDropPiiFromLog)
		{
			CHECK((HoldsBytes(After[0], PiiNeedle) || HoldsBytes(After[1], PiiNeedle)));
		}
	}
}

TEST_CASE("Ring - a 100-span failed login across three scopes survives 1,000 unrelated spans; the same login that succeeds is evicted as they are", "[OnlineTracing][Ring]")
{
	for (const ESpanStatus Status : { ESpanStatus::Error, ESpanStatus::Ok })
	{
		CAPTURE(static_cast<int32>(Status));
		TestUtils::FFixedSampler Always(true);
		TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
		{
			WithRingScopes(Config);
			Config.Sampler = &Always;
			Config.Boot.ReplayBufferBytes = FTracingBootConfig().ReplayBufferBytes;
		});
		FTracingReplayRing& Ring = RequireRing(Provider);
		const FTraceId Login = RunLogin(Provider, 100, Status);
		CHECK(CountTrace(Ring, Login) == 100);
		RunUnrelated(Provider, 1000);
		const int32 Depth = FTracingBootConfig().ReplayDepthPerScope;
		if (Status == ESpanStatus::Error)
		{
			CHECK(CountTrace(Ring, Login) == 100);
			CHECK(CountTrace(Ring, Login, ERingSelection::Protected) == 100);
			CHECK(Ring.GetNumProtected() == 100);
			CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 0);
		}
		else
		{
			CHECK(CountTrace(Ring, Login) == 0);
			CHECK(Ring.GetNumProtected() == 0);
		}
		// Depth per scope counts only what is not protected.
		for (const FTraceScope* const Scope : { &OnlineTracingTestScope, &OnlineTracingOtherTestScope, &OnlineTracingRingTestScope })
		{
			const FScopeNameId Id = Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(Scope->GetName());
			CHECK(FTracingReplayRingTestAccess::GetScopeCount(Ring, Id) == Depth);
		}
		CHECK(Ring.GetNumHeld() == 3 * Depth + (Status == ESpanStatus::Error ? 100 : 0));
		CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingInserted) == 1100);
		CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvicted) == 1100 - static_cast<uint64>(Ring.GetNumHeld()));
	}
}

TEST_CASE("Ring - a watched trace is protected until its local root drains: Ok makes it ordinary, an error keeps it", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.Open", { .Parent = FSpanParent::Root() });
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	StartSpan(OnlineTracingOtherTestScope, "Ring.OpenChild", { .Parent = Root }).End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 1);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 1);
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId) == 2);
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 0);

	// A trace nobody watched is protected once its root fails, with the children it already holds.
	FOwnedSpan Unwatched = StartSpan(OnlineTracingOtherTestScope, "Ring.Unwatched", { .Parent = FSpanParent::Root() });
	const FTraceId UnwatchedId = Unwatched.GetContext().GetTraceId();
	StartSpan(OnlineTracingOtherTestScope, "Ring.UnwatchedChild", { .Parent = Unwatched }).End();
	Provider.Pump();
	CHECK(CountTrace(Ring, UnwatchedId, ERingSelection::Protected) == 0);
	UE_ONLINE_TRACE_SET_ERROR(Unwatched, "unwatched_failed");
	Unwatched.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, UnwatchedId, ERingSelection::Protected) == 2);
}

TEST_CASE("Ring - protected entries hold at most half the ring: past that the oldest protected trace goes whole", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(Ring.GetNumEntries() >= 32);
	// Its table fits all three traces, so only the half cap evicts here.
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) >= 3);
	const int32 MaxProtected = Ring.GetMaxProtectedEntries();
	// The first two traces fill the half cap but for one entry.
	const int32 NumSecond = MaxProtected - 10;
	const FTraceId First = RunLogin(Provider, 9, ESpanStatus::Error);
	const FTraceId Second = RunLogin(Provider, NumSecond, ESpanStatus::Error);
	CHECK(Ring.GetNumProtected() == MaxProtected - 1);
	CHECK(CountTrace(Ring, First, ERingSelection::Protected) == 9);
	const FTraceId Third = RunLogin(Provider, 3, ESpanStatus::Error);
	CHECK(CountTrace(Ring, First) == 0);
	CHECK(CountTrace(Ring, Second, ERingSelection::Protected) == NumSecond);
	CHECK(CountTrace(Ring, Third, ERingSelection::Protected) == 3);
	CHECK(Ring.GetNumProtected() == NumSecond + 3);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 9);
}

TEST_CASE("Ring - a scope holds at most its depth of unprotected entries, and a full ring evicts the oldest unprotected entry first", "[OnlineTracing][Ring]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes.Empty();
		WithRingEntries(Config, 8);
		// The three scopes at this depth want more entries than the ring holds: 9 in 8.
		Config.Boot.ReplayDepthPerScope = FTracingReplayRing::GetNumEntries(Config.Boot) / 3 + 1;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const int32 NumEntries = Ring.GetNumEntries();
	const int32 Depth = Provider.Get().GetBootConfig().ReplayDepthPerScope;
	const int32 NumOver = 3 * Depth - NumEntries;
	REQUIRE(NumOver > 0);
	REQUIRE(NumOver < Depth);
	TArray<FTraceId> Busy;
	for (int32 Index = 0; Index < Depth + 2; ++Index)
	{
		Busy.Add(EndRoot(OnlineTracingOtherTestScope, ESpanStatus::Ok));
	}
	Provider.Pump();
	// The busy scope keeps its newest, as many as its depth.
	CHECK(Ring.GetNumHeld() == Depth);
	CHECK(CountTrace(Ring, Busy[0]) == 0);
	CHECK(CountTrace(Ring, Busy[1]) == 0);
	CHECK(CountTrace(Ring, Busy.Last()) == 1);
	TArray<FTraceId> Others;
	for (int32 Index = 0; Index < Depth; ++Index)
	{
		Others.Add(EndRoot(OnlineTracingTestScope, ESpanStatus::Ok));
		Others.Add(EndRoot(OnlineTracingRingTestScope, ESpanStatus::Ok));
	}
	Provider.Pump();
	// Depth keeps more than the ring holds: the oldest go, from the busy scope's first kept.
	CHECK(Ring.GetNumHeld() == NumEntries);
	CHECK(CountTrace(Ring, Busy[1 + NumOver]) == 0);
	CHECK(CountTrace(Ring, Busy[2 + NumOver]) == 1);
	CHECK(CountTrace(Ring, Others[0]) == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvicted) == static_cast<uint64>(2 + NumOver));
}

TEST_CASE("Ring - Status, the stats payload and the install line carry its bytes and entries, and Status every new counter", "[OnlineTracing][Ring][Stats]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedTracingInstall Install;
	TestUtils::FScopedLogLines InstallLines(TEXT("[Installer][installed]"));
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	const TArray<FString> Installed = InstallLines.CopyLines();
	REQUIRE(Installed.Num() == 1);
	CHECK(Installed[0].Contains(FString::Printf(TEXT("RingBytes=[%llu]"), static_cast<uint64>(Provider.GetRingBytes()))));
	CHECK(Installed[0].Contains(FString::Printf(TEXT("LogExporterBytes=[%llu]"), static_cast<uint64>(Provider.GetLogExporterBytes()))));
	CHECK(Provider.GetRingBytes() > 0);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Ring.Status", { .Parent = FSpanParent::Root() });
	}
	FTracingStats Received;
	int32 NumReceived = 0;
	const FDelegateHandle Handle = Provider.OnStats().AddLambda([&Received, &NumReceived](const FTracingStats& Stats)
	{
		Received.RingBytes = Stats.RingBytes;
		Received.RingEntries = Stats.RingEntries;
		Received.RingHeldEntries = Stats.RingHeldEntries;
		Received.RingProtectedEntries = Stats.RingProtectedEntries;
		++NumReceived;
	});
	FTracingProviderTestAccess::RequestStatsSummary(Provider, ETracingStatsReason::ConfigChange, false);
	FTracingProviderTestAccess::Pump(Provider);
	Provider.OnStats().Remove(Handle);
	REQUIRE(NumReceived == 1);
	CHECK(Received.RingBytes == Provider.GetRingBytes());
	CHECK(Received.RingEntries == static_cast<uint32>(FTracingReplayRing::GetNumEntries(Provider.GetBootConfig())));
	CHECK(Received.RingHeldEntries == 1);
	CHECK(Received.RingProtectedEntries == 0);
	REQUIRE(Install.Host.WriteStatus);
	FStringOutputDevice Out;
	Install.Host.WriteStatus(Out);
	CHECK(Out.Contains(FString::Printf(TEXT("RingBytes=[%llu]"), static_cast<uint64>(Provider.GetRingBytes()))));
	CHECK(Out.Contains(TEXT("OnlineTracing replay ring: Entries=[")));
	CHECK(Out.Contains(TEXT("Held=[1], Protected=[0]")));
	for (const TCHAR* const Counter : { TEXT("RingInserted=[1]"), TEXT("RingEvicted=[0]"), TEXT("RingEvictedProtected=[0]"), TEXT("LogRecords=["), TEXT("LogRecordBytes=["),
		TEXT("LogRecordsCut=["), TEXT("LogResourceRecords=["), TEXT("ReplayCalls=[0]"), TEXT("ReplaySpans=[0]"), TEXT("ReplayOpenSpans=[0]"), TEXT("ReplayBytes=[0]"),
		TEXT("ReplayLeftOut=[0]"), TEXT("ReplayRefusedBusy=[0]"), TEXT("ReplayRecordsCut=[0]"), TEXT("ReplayDrainSkipped=[0]"), TEXT("ReplayBeforeSchema=[0]") })
	{
		CHECK(Out.Contains(Counter));
	}
}

TEST_CASE("Ring - a watched trace that succeeds counts against its scope's depth at once, which evicts its oldest entries", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
		Config.Boot.ReplayDepthPerScope = 4;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.DepthLogin", { .Parent = FSpanParent::Root() });
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	// The children in another scope than the root's, which the root's own insert does not trim.
	for (int32 Index = 0; Index < 9; ++Index)
	{
		StartSpan(OnlineTracingOtherTestScope, "Ring.DepthStep", { .Parent = Root }).End();
	}
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 9);
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	const FScopeNameId Scope = Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(OnlineTracingOtherTestScope.GetName());
	CHECK(FTracingReplayRingTestAccess::GetScopeCount(Ring, Scope) == 4);
	CHECK(CountTrace(Ring, TraceId) == 5);
	CHECK(Ring.GetNumHeld() == 5);
}

TEST_CASE("Ring - its entries and bookkeeping fit ReplayBufferBytes at the defaults and at the top of every range", "[OnlineTracing][Ring][Bytes]")
{
	FTracingBootConfig Top;
	Top.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
	Top.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	Top.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
	Top.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
	FTracingBootConfig SmallCaps;
	SmallCaps.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
	SmallCaps.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Min;
	SmallCaps.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Min;
	SmallCaps.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Min;
	for (const FTracingBootConfig& Boot : { FTracingBootConfig(), Top, SmallCaps })
	{
		const int32 NumEntries = FTracingReplayRing::GetNumEntries(Boot);
		const SIZE_T Bytes = FTracingReplayRing::GetBytes(Boot);
		CHECK(NumEntries > 0);
		CHECK(Bytes <= static_cast<SIZE_T>(Boot.ReplayBufferBytes));
		CHECK(Bytes == FTracingReplayRing::GetBytesForEntries(Boot, NumEntries));
		// One entry more would not fit.
		CHECK(FTracingReplayRing::GetBytesForEntries(Boot, NumEntries + 1) > static_cast<SIZE_T>(Boot.ReplayBufferBytes));
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "ring_sizes", "ReplayBufferBytes=[{key}], EntryBytes=[{entry_bytes}], Entries=[{entries}], ProtectedTraces=[{protected_traces}], RingBytes=[{ring_bytes}]",
			Boot.ReplayBufferBytes, FPackedSpanLayout(Boot).GetEntryBytes(), NumEntries, FTracingReplayRing::GetNumProtectedTraces(NumEntries), static_cast<uint64>(Bytes));
	}
	FTracingBootConfig ThirtyTwo;
	ThirtyTwo.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(ThirtyTwo, 32));
	CHECK(FTracingReplayRing::GetNumEntries(ThirtyTwo) >= 32);
}

TEST_CASE("Ring - a late watched child of a trace whose local root succeeded opens nothing, so failed traces keep their protection", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(Ring.GetNumEntries() >= 32);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 4);
	const FTraceId Failed = RunLogin(Provider, 3, ESpanStatus::Error);
	REQUIRE(CountTrace(Ring, Failed, ERingSelection::Protected) == 3);
	for (int32 Index = 0; Index < 4; ++Index)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.EarlyRoot", { .Parent = FSpanParent::Root() });
		FOwnedSpan Late = StartSpan(OnlineTracingOtherTestScope, "Ring.LateChild", { .Parent = Root });
		REQUIRE(Late.IsRecording());
		const FTraceId TraceId = Root.GetContext().GetTraceId();
		UE_ONLINE_TRACE_SET_OK(Root);
		Root.End();
		Provider.Pump();
		Late.End();
		Provider.Pump();
		CHECK(CountTrace(Ring, TraceId) == 2);
		CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	}
	CHECK(CountTrace(Ring, Failed, ERingSelection::Protected) == 3);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 0);
}

TEST_CASE("Replay - a default replay leaves out the late child of a trace that succeeded", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.EarlyRoot", { .Parent = FSpanParent::Root() });
	FOwnedSpan Late = StartSpan(OnlineTracingOtherTestScope, "Ring.LateChild", { .Parent = Root });
	REQUIRE(Late.IsRecording());
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	Late.End();
	Provider.Pump();
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 0);
}

TEST_CASE("Ring - a failed root is always kept: its trace keeps its newest entries, the root first, up to half the ring, and its older entries stay ordinary", "[OnlineTracing][Ring]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes.Empty();
		WithRingEntries(Config, 8);
		// As deep as the ring, so only its fullness evicts.
		Config.Boot.ReplayDepthPerScope = FTracingReplayRing::GetNumEntries(Config.Boot);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const int32 NumEntries = Ring.GetNumEntries();
	const int32 MaxProtected = Ring.GetMaxProtectedEntries();
	FOwnedSpan Root = StartSpan(OnlineTracingOtherTestScope, "Ring.Unwatched", { .Parent = FSpanParent::Root() });
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	const FSpanId RootId = Root.GetContext().GetSpanId();
	// With the root, the trace fills the ring.
	TArray<FSpanId> Children;
	for (int32 Index = 0; Index < NumEntries - 1; ++Index)
	{
		FOwnedSpan Child = StartSpan(OnlineTracingOtherTestScope, "Ring.UnwatchedChild", { .Parent = Root });
		Children.Add(Child.GetContext().GetSpanId());
	}
	Provider.Pump();
	UE_ONLINE_TRACE_SET_ERROR(Root, "unwatched_failed");
	Root.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId) == NumEntries);
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == MaxProtected);
	CHECK(Ring.GetNumProtected() == MaxProtected);
	CHECK(HoldsSpan(Ring, RootId, ERingSelection::Protected));
	const int32 OldestProtected = Children.Num() - (MaxProtected - 1);
	CHECK(HoldsSpan(Ring, Children.Last(), ERingSelection::Protected));
	CHECK(HoldsSpan(Ring, Children[OldestProtected], ERingSelection::Protected));
	CHECK_FALSE(HoldsSpan(Ring, Children[OldestProtected - 1], ERingSelection::Protected));
	// An unrelated span takes the oldest ordinary entry, never the root.
	EndRoot(OnlineTracingRingTestScope, ESpanStatus::Ok);
	Provider.Pump();
	CHECK(HoldsSpan(Ring, RootId, ERingSelection::Protected));
	CHECK_FALSE(HoldsSpan(Ring, Children[0], ERingSelection::All));
	CHECK(CountTrace(Ring, TraceId) == NumEntries - 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 0);
}

TEST_CASE("Ring - a failed watched trace longer than half the ring keeps its root and its newest children protected", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(Ring.GetNumEntries() >= 32);
	// Half the ring, 16 entries for 32, may be protected.
	const int32 MaxProtected = Ring.GetNumEntries() / 2;
	REQUIRE(MaxProtected < 20);
	TArray<FSpanId> Children;
	const FTraceId Login = RunLogin(Provider, 20, ESpanStatus::Error, &Children);
	REQUIRE(Children.Num() == 19);
	CHECK(CountTrace(Ring, Login) == 20);
	CHECK(CountTrace(Ring, Login, ERingSelection::Protected) == MaxProtected);
	// The root and the newest children are protected, 15 of them for 32 entries; the oldest stay ordinary.
	for (int32 Index = 0; Index < Children.Num(); ++Index)
	{
		CAPTURE(Index);
		CHECK(HoldsSpan(Ring, Children[Index], ERingSelection::Protected) == (Index >= Children.Num() - (MaxProtected - 1)));
	}
	CHECK(Ring.GetNumProtected() == MaxProtected);
	int32 NumRoots = 0;
	for (const TArray<uint8>& Entry : CopyEntries(Ring, ERingSelection::Protected))
	{
		const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Entry.GetData());
		NumRoots += Header.IsLocalRoot() && Header.Status == ESpanStatus::Error ? 1 : 0;
	}
	CHECK(NumRoots == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 0);
}

TEST_CASE("Ring - a failed trace stays protected when another local root of it ends Ok", "[OnlineTracing][Ring]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const FSpanContext Remote(TestValues::MakeExampleTraceId(), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	{
		FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Ring.RemoteFirst", { .Parent = Remote });
		REQUIRE(First.IsRecording());
		REQUIRE(First.GetContext().GetTraceId() == Remote.GetTraceId());
		StartSpan(OnlineTracingOtherTestScope, "Ring.RemoteChild", { .Parent = First }).End();
		UE_ONLINE_TRACE_SET_ERROR(First, "remote_failed");
	}
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Remote.GetTraceId(), ERingSelection::Protected) == 2);
	{
		FOwnedSpan Sibling = StartSpan(OnlineTracingTestScope, "Ring.RemoteSibling", { .Parent = Remote });
		REQUIRE(Sibling.IsRecording());
		UE_ONLINE_TRACE_SET_OK(Sibling);
	}
	Provider.Pump();
	// The failed trace keeps every entry protected, the sibling root's included.
	CHECK(CountTrace(Ring, Remote.GetTraceId(), ERingSelection::Protected) == 3);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 1);
	// With a root that failed and one that succeeded both held, the failure wins: the trace is not released, so a
	// default replay keeps its open span.
	CHECK_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, Remote.GetTraceId()));
	CHECK_FALSE(Ring.IsReleased(Remote.GetTraceId()));
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Ring.RemoteOpen", { .Parent = Remote });
	REQUIRE(Open.IsRecording());
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumOpenSpans == 1);
	Open.End();
	Provider.Pump();
}

TEST_CASE("Ring - two traces whose ids share their first eight bytes are released apart, so a failing one keeps its open span in a default replay", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const uint8 BytesOk[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 0xA1, 0, 0, 0, 0, 0, 0, 1 };
	const uint8 BytesFail[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 0xB2, 0, 0, 0, 0, 0, 0, 2 };
	const FSpanContext RemoteOk(FTraceId(BytesOk), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FSpanContext RemoteFail(FTraceId(BytesFail), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	FOwnedSpan Child;
	{
		FOwnedSpan Failing = StartSpan(OnlineTracingTestScope, "Ring.SharedFail", { .Parent = RemoteFail });
		REQUIRE(Failing.IsRecording());
		Child = StartSpan(OnlineTracingTestScope, "Ring.SharedOpenChild", { .Parent = Failing });
		REQUIRE(Child.IsRecording());
		UE_ONLINE_TRACE_SET_ERROR(Failing, "shared_failed");
	}
	Provider.Pump();
	{
		FOwnedSpan Succeeding = StartSpan(OnlineTracingTestScope, "Ring.SharedOk", { .Parent = RemoteOk });
		REQUIRE(Succeeding.IsRecording());
		UE_ONLINE_TRACE_SET_OK(Succeeding);
	}
	Provider.Pump();
	CHECK(Ring.IsReleased(RemoteOk.GetTraceId()));
	CHECK_FALSE(Ring.IsReleased(RemoteFail.GetTraceId()));
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumOpenSpans == 1);
	Child.End();
	Provider.Pump();
}

TEST_CASE("Ring - a trace listed as released whose failing root the ring holds unprotected still protects its late watched child", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 16);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) >= 2);
	const FSpanContext Remote(TestValues::MakeExampleTraceId(), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	// One failing root more than the protected share: the last is held unprotected.
	for (int32 Index = 0; Index <= Ring.GetMaxProtectedEntries(); ++Index)
	{
		FOwnedSpan Failing = StartSpan(OnlineTracingRingTestScope, "Ring.HeldFail", { .Parent = Remote });
		REQUIRE(Failing.IsRecording());
		UE_ONLINE_TRACE_SET_ERROR(Failing, "held_failed");
	}
	Provider.Pump();
	// Another failed trace takes the protection, and the unprotected root stays.
	RunLogin(Provider, 1, ESpanStatus::Error);
	REQUIRE(CountTrace(Ring, Remote.GetTraceId(), ERingSelection::Protected) == 0);
	REQUIRE(CountTrace(Ring, Remote.GetTraceId()) == 1);
	FOwnedSpan Child;
	FSpanId ChildId;
	{
		FOwnedSpan Succeeding = StartSpan(OnlineTracingOtherTestScope, "Ring.HeldOk", { .Parent = Remote });
		REQUIRE(Succeeding.IsRecording());
		Child = StartSpan(OnlineTracingTestScope, "Ring.LateWatchedChild", { .Parent = Succeeding });
		REQUIRE(Child.IsRecording());
		ChildId = Child.GetContext().GetSpanId();
		UE_ONLINE_TRACE_SET_OK(Succeeding);
	}
	Provider.Pump();
	REQUIRE(FTracingReplayRingTestAccess::IsListed(Ring, Remote.GetTraceId()));
	CHECK_FALSE(Ring.IsReleased(Remote.GetTraceId()));
	Child.End();
	Provider.Pump();
	CHECK(HoldsSpan(Ring, ChildId, ERingSelection::Protected));
}

TEST_CASE("Ring - a trace whose id starts with eight zero bytes is released like any other, so its late watched child opens no protection", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
		Config.Boot.ReplayDepthPerScope = 2;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const uint8 Bytes[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
	const FSpanContext Remote(FTraceId(Bytes), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	FOwnedSpan Holder = StartSpan(OnlineTracingOtherTestScope, "Ring.ZeroHolder", { .Parent = Remote });
	REQUIRE(Holder.IsRecording());
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.ZeroRoot", { .Parent = Remote });
		REQUIRE(Root.IsRecording());
		UE_ONLINE_TRACE_SET_OK(Root);
	}
	Provider.Pump();
	// Pushes the succeeded root out of its scope, so only the released list remembers it.
	for (int32 Index = 0; Index < 3; ++Index)
	{
		EndRoot(OnlineTracingTestScope, ESpanStatus::Ok);
	}
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Remote.GetTraceId()) == 0);
	StartSpan(OnlineTracingTestScope, "Ring.ZeroLateChild", { .Parent = Holder }).End();
	Provider.Pump();
	CHECK(Ring.GetNumProtected() == 0);
	CHECK(Ring.IsReleased(Remote.GetTraceId()));
	Holder.End();
	Provider.Pump();
}

TEST_CASE("Ring - a failing root the ring holds unprotected outweighs a later release, so a default replay keeps its trace's open span", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 8);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 1);
	const int32 MaxProtected = Ring.GetMaxProtectedEntries();
	const uint8 Bytes[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
	const FSpanContext Remote(FTraceId(Bytes), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const auto EndLocalRoot = [&Provider, &Remote](const bool bFailed)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.HeldLocalRoot", { .Parent = Remote });
		REQUIRE(Root.IsRecording());
		if (bFailed)
		{
			UE_ONLINE_TRACE_SET_ERROR(Root, "held_failed");
		}
		else
		{
			UE_ONLINE_TRACE_SET_OK(Root);
		}
		Root.End();
		Provider.Pump();
	};
	// Failing roots fill the protected half, so one more is held unprotected.
	for (int32 Index = 0; Index <= MaxProtected; ++Index)
	{
		EndLocalRoot(true);
	}
	REQUIRE(CountTrace(Ring, Remote.GetTraceId(), ERingSelection::Protected) == MaxProtected);
	REQUIRE(CountTrace(Ring, Remote.GetTraceId()) == MaxProtected + 1);
	// Another failed trace takes the one protected slot, and the unprotected failing root stays.
	const FTraceId Other = EndRoot(OnlineTracingTestScope, ESpanStatus::Error);
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Other, ERingSelection::Protected) == 1);
	REQUIRE(CountTrace(Ring, Remote.GetTraceId()) == 1);
	// A local root that succeeds lists the trace, but the held failing root outweighs the list.
	EndLocalRoot(false);
	REQUIRE(FTracingReplayRingTestAccess::IsListed(Ring, Remote.GetTraceId()));
	CHECK_FALSE(Ring.IsReleased(Remote.GetTraceId()));
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Ring.HeldOpen", { .Parent = Remote });
	REQUIRE(Open.IsRecording());
	CHECK(Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024).NumOpenSpans == 1);
	Open.End();
	Provider.Pump();
}

TEST_CASE("Ring - with its protected table full, a new protected trace evicts the oldest protected trace whole", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 4);
	TArray<FTraceId> Logins;
	for (int32 Index = 0; Index < 5; ++Index)
	{
		Logins.Add(RunLogin(Provider, 2, ESpanStatus::Error));
	}
	CHECK(CountTrace(Ring, Logins[0]) == 0);
	for (int32 Index = 1; Index < 5; ++Index)
	{
		CHECK(CountTrace(Ring, Logins[Index], ERingSelection::Protected) == 2);
	}
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvictedProtected) == 2);
}

TEST_CASE("Ring - an open protected trace is evicted before a failed one", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 4);
	const FTraceId FailedFirst = RunLogin(Provider, 2, ESpanStatus::Error);
	FOwnedSpan OpenA = StartSpan(OnlineTracingTestScope, "Ring.OpenA", { .Parent = FSpanParent::Root() });
	FOwnedSpan OpenB = StartSpan(OnlineTracingTestScope, "Ring.OpenB", { .Parent = FSpanParent::Root() });
	FOwnedSpan OpenC = StartSpan(OnlineTracingTestScope, "Ring.OpenC", { .Parent = FSpanParent::Root() });
	for (const FOwnedSpan* const Open : { &OpenA, &OpenB, &OpenC })
	{
		StartSpan(OnlineTracingOtherTestScope, "Ring.OpenChild", { .Parent = *Open }).End();
		Provider.Pump();
	}
	REQUIRE(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 4);
	const FTraceId FailedLast = RunLogin(Provider, 2, ESpanStatus::Error);
	CHECK(CountTrace(Ring, FailedFirst, ERingSelection::Protected) == 2);
	CHECK(CountTrace(Ring, FailedLast, ERingSelection::Protected) == 2);
	CHECK(CountTrace(Ring, OpenA.GetContext().GetTraceId()) == 0);
	CHECK(CountTrace(Ring, OpenB.GetContext().GetTraceId(), ERingSelection::Protected) == 1);
	CHECK(CountTrace(Ring, OpenC.GetContext().GetTraceId(), ERingSelection::Protected) == 1);
}

TEST_CASE("Ring - a growing open protected trace makes room from its own oldest entries, never by evicting a failed trace", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 16);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	// Its table fits the failed trace and the open one.
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) >= 2);
	const int32 MaxProtected = Ring.GetMaxProtectedEntries();
	const FTraceId Failed = RunLogin(Provider, 1, ESpanStatus::Error);
	REQUIRE(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	FOwnedSpan Open = StartSpan(OnlineTracingTestScope, "Ring.GrowingOpen", { .Parent = FSpanParent::Root() });
	// All but the last child fill the protected half with the failed root; the last needs room.
	for (int32 Index = 0; Index < MaxProtected; ++Index)
	{
		StartSpan(OnlineTracingOtherTestScope, "Ring.GrowingChild", { .Parent = Open }).End();
		Provider.Pump();
	}
	CHECK(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	CHECK(CountTrace(Ring, Open.GetContext().GetTraceId(), ERingSelection::Protected) == MaxProtected - 1);
	CHECK(Ring.GetNumProtected() == MaxProtected);
	Open.End();
	Provider.Pump();
}

TEST_CASE("Ring - a 100-span watched login that succeeds after its children leaves no protection, and its entries are trimmed to depth", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = FTracingBootConfig().ReplayBufferBytes;
		Config.Boot.ReplayDepthPerScope = 10;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const FTraceId Login = RunLogin(Provider, 100, ESpanStatus::Ok);
	CHECK(Ring.GetNumProtected() == 0);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 0);
	CHECK(CountTrace(Ring, Login) == 30);
	for (const FTraceScope* const Scope : { &OnlineTracingTestScope, &OnlineTracingOtherTestScope, &OnlineTracingRingTestScope })
	{
		const FScopeNameId Id = Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(Scope->GetName());
		CHECK(FTracingReplayRingTestAccess::GetScopeCount(Ring, Id) == 10);
	}
}

TEST_CASE("Ring - a forked child starts with an empty ring, so its default replay writes none of the parent's spans", "[OnlineTracing][Ring][Fork]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingReplayRing* const Ring = FTracingProviderTestAccess::GetRing(Provider);
	REQUIRE(Ring != nullptr);
	EndRoot(OnlineTracingTestScope, ESpanStatus::Error);
	Install.Pump();
	REQUIRE(Ring->GetNumHeld() == 1);
	REQUIRE(Ring->GetNumProtected() == 1);
	FTracingInstallerTestAccess::PreFork(Install.Installer);
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	CHECK(Ring->GetNumHeld() == 0);
	CHECK(Ring->GetNumProtected() == 0);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(*Ring) == 0);
	const FTracingReplayResult Result = Provider.FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 0);
}

TEST_CASE("Ring - an entry replaced after CollectEntries is not copied, and a default ref copies no free entry", "[OnlineTracing][Ring]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes.Empty();
		WithRingEntries(Config, 8);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	TArray<uint8> Copy;
	Copy.SetNumZeroed(Ring.GetLayout().GetEntryBytes());
	// A default ref names entry 0 at sequence 0, as a free entry has.
	REQUIRE(Ring.GetNumHeld() == 0);
	CHECK_FALSE(Ring.CopyEntry(FRingEntryRef(), Copy.GetData()));
	const FTraceId First = EndRoot(OnlineTracingRingTestScope, ESpanStatus::Ok);
	Provider.Pump();
	TArray<FRingEntryRef> Refs;
	Ring.CollectEntries(ERingSelection::All, { First }, Refs);
	REQUIRE(Refs.Num() == 1);
	RunUnrelated(Provider, 30);
	CHECK_FALSE(Ring.CopyEntry(Refs[0], Copy.GetData()));
}

TEST_CASE("Ring - an evicted entry, and one a smaller span reuses, holds no byte of its old values", "[OnlineTracing][Ring][Privacy]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes.Empty();
		WithRingEntries(Config, 4);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	for (int32 Index = 0; Index < 4; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingRingTestScope, "Ring.Needle", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, RingNote, NoteNeedle);
	}
	Provider.Pump();
	REQUIRE(HoldsBytes(FTracingReplayRingTestAccess::GetAllEntryBytes(Ring), NoteNeedle));
	// Spans with no value take every entry: each old one was evicted, then reused by a smaller span.
	RunUnrelated(Provider, 6);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvicted) >= 4);
	CHECK_FALSE(HoldsBytes(FTracingReplayRingTestAccess::GetAllEntryBytes(Ring), NoteNeedle));
}

TEST_CASE("Ring - an entry a scope's depth evicts, with no span to take it, holds no byte of its old values", "[OnlineTracing][Ring][Privacy]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes.Empty();
		WithRingEntries(Config, 16);
		Config.Boot.ReplayDepthPerScope = 2;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	for (int32 Index = 0; Index < 2; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingRingTestScope, "Ring.DepthNeedle", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, RingNote, NoteNeedle);
	}
	Provider.Pump();
	REQUIRE(HoldsBytes(FTracingReplayRingTestAccess::GetAllEntryBytes(Ring), NoteNeedle));
	// The ring has free entries, so the new spans take those; the scope's depth evicts the needles' entries, unused.
	for (int32 Index = 0; Index < 2; ++Index)
	{
		StartSpan(OnlineTracingRingTestScope, "Ring.Plain", { .Parent = FSpanParent::Root() }).End();
	}
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::RingEvicted) == 2);
	CHECK_FALSE(HoldsBytes(FTracingReplayRingTestAccess::GetAllEntryBytes(Ring), NoteNeedle));
}

TEST_CASE("Ring - a late watched child of a trace whose root released its protection opens nothing", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.ReleasingRoot", { .Parent = FSpanParent::Root() });
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	StartSpan(OnlineTracingOtherTestScope, "Ring.EarlyChild", { .Parent = Root }).End();
	FOwnedSpan Late = StartSpan(OnlineTracingOtherTestScope, "Ring.LateChild", { .Parent = Root });
	Provider.Pump();
	REQUIRE(CountTrace(Ring, TraceId, ERingSelection::Protected) == 1);
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	REQUIRE(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	Late.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId) == 3);
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	CHECK(FTracingReplayRingTestAccess::GetNumProtectedTraces(Ring) == 0);
}

TEST_CASE("Ring - a failing root keeps the unwatched spans that drained before its trace's first watched span", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	// The root's scope is not watched; the second child's is, so the trace opens its protection only then.
	FOwnedSpan Root = StartSpan(OnlineTracingOtherTestScope, "Ring.UnwatchedRoot", { .Parent = FSpanParent::Root() });
	REQUIRE(Root.IsRecording());
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	FOwnedSpan Early = StartSpan(OnlineTracingOtherTestScope, "Ring.EarlyUnwatched", { .Parent = Root });
	const FSpanId EarlyId = Early.GetContext().GetSpanId();
	Early.End();
	Provider.Pump();
	REQUIRE(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	StartSpan(OnlineTracingTestScope, "Ring.FirstWatched", { .Parent = Root }).End();
	Provider.Pump();
	REQUIRE(CountTrace(Ring, TraceId, ERingSelection::Protected) == 1);
	UE_ONLINE_TRACE_SET_ERROR(Root, "late_watch_failed");
	Root.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId) == 3);
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 3);
	CHECK(HoldsSpan(Ring, EarlyId, ERingSelection::Protected));
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 3);
}

TEST_CASE("Ring - ReplayBufferBytes that buys fewer than 4 entries makes no ring, with one Warning at boot", "[OnlineTracing][Ring][Bytes]")
{
	FTracingBootConfig Boot;
	for (const int32 NumEntries : { 1, 2, 3 })
	{
		CAPTURE(NumEntries);
		Boot.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(Boot, NumEntries));
		CHECK(FTracingReplayRing::GetNumEntries(Boot) == 0);
		CHECK(FTracingReplayRing::GetBytes(Boot) == 0);
		TestUtils::FScopedWarningCapture Warnings;
		FTracingBootConfig Floored = SanitizeTracingBootConfig(Boot);
		CHECK(ApplyTracingReplayRingFloor(Floored));
		CHECK(Floored.ReplayBufferBytes == 0);
		CHECK(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][replay_ring_too_small] Key=[OnlineTracing.ReplayBufferBytes]")) == 1);
	}
	Boot.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(Boot, 4));
	CHECK(FTracingReplayRing::GetNumEntries(Boot) == 4);
	TestUtils::FScopedWarningCapture Warnings;
	FTracingBootConfig Floored = SanitizeTracingBootConfig(Boot);
	CHECK_FALSE(ApplyTracingReplayRingFloor(Floored));
	CHECK(Floored.ReplayBufferBytes == Boot.ReplayBufferBytes);
	CHECK(Warnings.GetLines().IsEmpty());
}

TEST_CASE("Replay - a default replay leaves out a still-open late child of a trace that succeeded", "[OnlineTracing][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.EarlyRoot", { .Parent = FSpanParent::Root() });
	FOwnedSpan Late = StartSpan(OnlineTracingOtherTestScope, "Ring.OpenLateChild", { .Parent = Root });
	REQUIRE(Late.IsRecording());
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 0);
	CHECK(Result.NumOpenSpans == 0);
	Late.End();
	Provider.Pump();
}

TEST_CASE("Ring - a released trace that fails again is taken out, so the next release still remembers the oldest released trace", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 4);
	const auto RemoteParent = [](const uint8 Seed)
	{
		return TestUtils::MakeContext(Seed, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	};
	const auto EndLocalRoot = [&Provider](const FSpanContext& Parent, const bool bFailed)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.LocalRoot", { .Parent = Parent });
		if (bFailed)
		{
			UE_ONLINE_TRACE_SET_ERROR(Root, "failed_again");
		}
		else
		{
			UE_ONLINE_TRACE_SET_OK(Root);
		}
		Root.End();
		Provider.Pump();
	};
	// The oldest released trace keeps a child open, which drains after the list has turned over.
	FOwnedSpan RootA = StartSpan(OnlineTracingTestScope, "Ring.RootA", { .Parent = RemoteParent(61) });
	FOwnedSpan LateA = StartSpan(OnlineTracingOtherTestScope, "Ring.LateA", { .Parent = RootA });
	REQUIRE(LateA.IsRecording());
	const FTraceId TraceA = RootA.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(RootA);
	RootA.End();
	Provider.Pump();
	EndLocalRoot(RemoteParent(62), false);
	EndLocalRoot(RemoteParent(63), false);
	EndLocalRoot(RemoteParent(64), false);
	// The second trace fails again, which clears its cell; the fifth release takes that cell, not the oldest's.
	EndLocalRoot(RemoteParent(62), true);
	EndLocalRoot(RemoteParent(65), false);
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, TraceA));
	LateA.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceA) == 2);
	CHECK(CountTrace(Ring, TraceA, ERingSelection::Protected) == 0);
}

TEST_CASE("Ring - the released list stays oldest first with no holes, so a release after a refill forgets the oldest trace, never the newest", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 4);
	const auto RemoteParent = [](const uint8 Seed)
	{
		return TestUtils::MakeContext(Seed, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	};
	const auto EndLocalRoot = [&Provider, &RemoteParent](const uint8 Seed, const bool bFailed)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ring.ReleasedOrder", { .Parent = RemoteParent(Seed) });
		if (bFailed)
		{
			UE_ONLINE_TRACE_SET_ERROR(Root, "failed_again");
		}
		else
		{
			UE_ONLINE_TRACE_SET_OK(Root);
		}
		Root.End();
		Provider.Pump();
		return RemoteParent(Seed).GetTraceId();
	};
	// A to D fill the list; A fails again, which takes it out at the oldest end, where the next release used to write.
	const FTraceId A = EndLocalRoot(71, false);
	const FTraceId B = EndLocalRoot(72, false);
	const FTraceId C = EndLocalRoot(73, false);
	const FTraceId D = EndLocalRoot(74, false);
	EndLocalRoot(71, true);
	CHECK_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, A));
	const FTraceId E = EndLocalRoot(75, false);
	const FTraceId F = EndLocalRoot(76, false);
	// F forgets B, the oldest; E, the newest before F, is still remembered.
	CHECK_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, B));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, C));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, D));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, E));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, F));
	// And the next overwrite forgets C, then the oldest.
	const FTraceId G = EndLocalRoot(77, false);
	CHECK_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, C));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, D));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, E));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, F));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, G));
}

TEST_CASE("Ring - in an eight-entry ring one unwatched root that succeeds does not reopen a watched trace whose root is held, so a failed trace keeps its protection", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 8);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	// Under 16 entries the released list holds one key and the ring protects one trace.
	REQUIRE(Ring.GetNumEntries() >= 8);
	REQUIRE(Ring.GetNumEntries() < 16);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 1);
	const FTraceId Failed = EndRoot(OnlineTracingTestScope, ESpanStatus::Error);
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	FOwnedSpan RootA = StartSpan(OnlineTracingTestScope, "Ring.WatchedRoot", { .Parent = FSpanParent::Root() });
	FOwnedSpan LateA = StartSpan(OnlineTracingTestScope, "Ring.WatchedLateChild", { .Parent = RootA });
	REQUIRE(LateA.IsRecording());
	const FTraceId TraceA = RootA.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(RootA);
	RootA.End();
	Provider.Pump();
	// One unrelated root that succeeds takes the list's one key; A's root that succeeded is still held.
	const FTraceId TraceB = EndRoot(OnlineTracingOtherTestScope, ESpanStatus::Ok);
	Provider.Pump();
	REQUIRE(FTracingReplayRingTestAccess::IsListed(Ring, TraceB));
	REQUIRE_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, TraceA));
	REQUIRE(CountTrace(Ring, TraceA) == 1);
	CHECK(Ring.IsReleased(TraceA));
	// A default replay leaves A's open late child out, and once it drains it opens no protection.
	TestUtils::FScopedLogLines Records(TEXT("[Replay][span_record] "));
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Result.NumSpans == 1);
	CHECK(CountRecordLines(Records.CopyLines(), Failed) == 1);
	LateA.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceA, ERingSelection::Protected) == 0);
	CHECK(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	// A trace whose only held local root failed is not released; the mixed-root case covers a failed trace that also
	// holds a root that succeeded.
	CHECK_FALSE(Ring.IsReleased(Failed));
}

TEST_CASE("Ring - at depth one a watched child that pushes out its trace's held root that succeeded keeps the trace released, so a second child does not displace a failed trace", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 8);
		Config.Boot.ReplayDepthPerScope = 1;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(Ring.GetNumEntries() >= 8);
	REQUIRE(Ring.GetNumEntries() < 16);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 1);
	const FTraceId Failed = EndRoot(OnlineTracingTestScope, ESpanStatus::Error);
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	FOwnedSpan RootA = StartSpan(OnlineTracingTestScope, "Ring.WatchedRoot", { .Parent = FSpanParent::Root() });
	FOwnedSpan FirstA = StartSpan(OnlineTracingTestScope, "Ring.WatchedFirstChild", { .Parent = RootA });
	FOwnedSpan SecondA = StartSpan(OnlineTracingTestScope, "Ring.WatchedSecondChild", { .Parent = RootA });
	REQUIRE(FirstA.IsRecording());
	REQUIRE(SecondA.IsRecording());
	const FTraceId TraceA = RootA.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(RootA);
	RootA.End();
	Provider.Pump();
	// One unrelated root that succeeds, in another scope, takes the list's one key; A's root is still held.
	const FTraceId TraceB = EndRoot(OnlineTracingOtherTestScope, ESpanStatus::Ok);
	Provider.Pump();
	REQUIRE(FTracingReplayRingTestAccess::IsListed(Ring, TraceB));
	REQUIRE_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, TraceA));
	REQUIRE(CountTrace(Ring, TraceA) == 1);
	// A's first child finds the release through the held root, and at depth one its insert pushes that root out: the
	// release goes back on the list first.
	FirstA.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceA, ERingSelection::Protected) == 0);
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, TraceA));
	CHECK(Ring.IsReleased(TraceA));
	// A default replay leaves A's open second child out, and once it drains it does not displace the failed trace.
	TestUtils::FScopedLogLines Records(TEXT("[Replay][span_record] "));
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Result.NumSpans == 1);
	CHECK(CountRecordLines(Records.CopyLines(), Failed) == 1);
	SecondA.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceA, ERingSelection::Protected) == 0);
	CHECK(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
}

TEST_CASE("Ring - at depth one a watched child whose trace's held root survives in another scope leaves the list alone, so another trace keeps its release and a failed trace stays", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.Sampler = &Always;
		WithRingEntries(Config, 8);
		Config.Boot.ReplayDepthPerScope = 1;
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	REQUIRE(Ring.GetNumEntries() >= 8);
	REQUIRE(Ring.GetNumEntries() < 16);
	REQUIRE(FTracingReplayRing::GetNumProtectedTraces(Ring.GetNumEntries()) == 1);
	const FTraceId Failed = EndRoot(OnlineTracingTestScope, ESpanStatus::Error);
	Provider.Pump();
	REQUIRE(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
	// A's root succeeds in scope X with a watched child in scope Y still open: A takes the list's one key.
	FOwnedSpan RootA = StartSpan(OnlineTracingTestScope, "Ring.WatchedRootA", { .Parent = FSpanParent::Root() });
	FOwnedSpan ChildA = StartSpan(OnlineTracingOtherTestScope, "Ring.WatchedChildA", { .Parent = RootA });
	REQUIRE(ChildA.IsRecording());
	const FTraceId TraceA = RootA.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(RootA);
	RootA.End();
	Provider.Pump();
	// B's root succeeds in scope Y with a watched child still open: B now holds the list's one key.
	FOwnedSpan RootB = StartSpan(OnlineTracingOtherTestScope, "Ring.WatchedRootB", { .Parent = FSpanParent::Root() });
	FOwnedSpan ChildB = StartSpan(OnlineTracingOtherTestScope, "Ring.WatchedChildB", { .Parent = RootB });
	REQUIRE(ChildB.IsRecording());
	const FTraceId TraceB = RootB.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(RootB);
	RootB.End();
	Provider.Pump();
	REQUIRE(FTracingReplayRingTestAccess::IsListed(Ring, TraceB));
	REQUIRE_FALSE(FTracingReplayRingTestAccess::IsListed(Ring, TraceA));
	REQUIRE(CountTrace(Ring, TraceA) == 1);
	REQUIRE(CountTrace(Ring, TraceB) == 1);
	// A's child in Y finds A's release through its root in X and pushes B's root out of Y. A's root survives in X, so
	// the insert removes nothing that A's release rests on: B keeps the list's key.
	ChildA.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceA, ERingSelection::Protected) == 0);
	CHECK(Ring.IsReleased(TraceA));
	CHECK(FTracingReplayRingTestAccess::IsListed(Ring, TraceB));
	CHECK(Ring.IsReleased(TraceB));
	// A default replay leaves B's open child out, and once it drains it does not displace the failed trace.
	TestUtils::FScopedLogLines Records(TEXT("[Replay][span_record] "));
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumOpenSpans == 0);
	CHECK(Result.NumSpans == 1);
	CHECK(CountRecordLines(Records.CopyLines(), Failed) == 1);
	ChildB.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceB, ERingSelection::Protected) == 0);
	CHECK(CountTrace(Ring, Failed, ERingSelection::Protected) == 1);
}

TEST_CASE("Ring - a local root outside the failure watch that succeeds releases its trace, so a late watched child opens no protection", "[OnlineTracing][Ring][Replay]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	FOwnedSpan Root = StartSpan(OnlineTracingOtherTestScope, "Ring.UnwatchedRoot", { .Parent = FSpanParent::Root() });
	FOwnedSpan Late = StartSpan(OnlineTracingTestScope, "Ring.WatchedLateChild", { .Parent = Root });
	REQUIRE(Late.IsRecording());
	const FTraceId TraceId = Root.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_OK(Root);
	Root.End();
	Provider.Pump();
	CHECK(Ring.IsReleased(TraceId));
	Late.End();
	Provider.Pump();
	CHECK(CountTrace(Ring, TraceId) == 2);
	CHECK(CountTrace(Ring, TraceId, ERingSelection::Protected) == 0);
	const FTracingReplayResult Result = Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	CHECK(Result.NumSpans == 0);
}

TEST_CASE("Ring - a trace's first failing local root stays protected when a second one fails and the trace must make room", "[OnlineTracing][Ring]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithRingScopes(Config);
		Config.Sampler = &Always;
		WithRingEntries(Config, 32);
	});
	FTracingReplayRing& Ring = RequireRing(Provider);
	const int32 MaxProtected = Ring.GetNumEntries() / 2;
	REQUIRE(MaxProtected >= 4);
	const FSpanContext Remote = TestUtils::MakeContext(81, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	// The first failing local root of the trace.
	FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Ring.FirstFailedRoot", { .Parent = Remote });
	const FSpanId FirstId = First.GetContext().GetSpanId();
	UE_ONLINE_TRACE_SET_ERROR(First, "first_failed");
	First.End();
	Provider.Pump();
	// A second local root fills the trace's protected room with its children, then fails too.
	FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "Ring.SecondFailedRoot", { .Parent = Remote });
	const FSpanId SecondId = Second.GetContext().GetSpanId();
	for (int32 Index = 0; Index < MaxProtected - 1; ++Index)
	{
		StartSpan(OnlineTracingOtherTestScope, "Ring.SecondChild", { .Parent = Second }).End();
	}
	Provider.Pump();
	UE_ONLINE_TRACE_SET_ERROR(Second, "second_failed");
	Second.End();
	Provider.Pump();
	CHECK(HoldsSpan(Ring, FirstId, ERingSelection::Protected));
	CHECK(HoldsSpan(Ring, SecondId, ERingSelection::Protected));
	// One more span of the trace makes room again: an ordinary child goes, neither failing root.
	FOwnedSpan Third = StartSpan(OnlineTracingTestScope, "Ring.ThirdRoot", { .Parent = Remote });
	StartSpan(OnlineTracingOtherTestScope, "Ring.ThirdChild", { .Parent = Third }).End();
	Provider.Pump();
	CHECK(HoldsSpan(Ring, FirstId, ERingSelection::Protected));
	CHECK(HoldsSpan(Ring, SecondId, ERingSelection::Protected));
	CHECK(CountTrace(Ring, Remote.GetTraceId(), ERingSelection::Protected) == MaxProtected);
	UE_ONLINE_TRACE_SET_OK(Third);
	Third.End();
	Provider.Pump();
}

TEST_CASE("Ring - the installer applies the ring's floor with the registry caps in effect: a registry made before it keeps the ring its caps allow", "[OnlineTracing][Ring][Install]")
{
	// Requested caps that leave the default budget no ring, but the registry was made first with the default caps.
	TestUtils::FScopedTracingInstall Install;
	(void)Install.Host.Registry.Get();
	Install.Host.BootConfig.Registry.ScopeNames.MaxEntries = FTracingBootConfig::RegistryEntriesRange.Max;
	TestUtils::FScopedWarningCapture Warnings;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	CHECK(Provider.GetBootConfig().ReplayBufferBytes == FTracingBootConfig().ReplayBufferBytes);
	CHECK(Provider.GetRingBytes() > 0);
	CHECK(Warnings.CountLinesWith(TEXT("MinEntries=[")) == 0);
}

TEST_CASE("Ring - the installer warns once at boot when the registry caps in effect leave the budget fewer than 4 entries, though the requested caps did not", "[OnlineTracing][Ring][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	FTraceNameRegistryConfig Wide;
	Wide.ScopeNames.MaxEntries = FTracingBootConfig::RegistryEntriesRange.Max;
	REQUIRE(Install.Host.Registry.Configure(Wide));
	TestUtils::FScopedWarningCapture Warnings;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	CHECK(Provider.GetRingBytes() == 0);
	CHECK(Provider.GetBootConfig().ReplayBufferBytes == 0);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][replay_ring_too_small] Key=[OnlineTracing.ReplayBufferBytes]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("MinEntries=[4]")) == 1);
}

TEST_CASE("Ring - a provider made directly floors and sizes its ring with the caps of the registry it uses, not the caps its boot config requests", "[OnlineTracing][Ring][Bytes]")
{
	// The scope lists are the cause; how many entries the difference buys depends on the allocator's rounding, which
	// can erase it: both directions checked at no rounding and at 16 KiB and 64 KiB granularity.
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	for (const SIZE_T Quantum : { SIZE_T(0) })
#else
	for (const SIZE_T Quantum : { SIZE_T(0), SIZE_T(16 * 1024), SIZE_T(64 * 1024) })
#endif
	{
		CAPTURE(Quantum);
#if !PLATFORM_USES_FIXED_GMalloc_CLASS
		TestUtils::FCountingMalloc::SetQuantum(Quantum);
		ON_SCOPE_EXIT
		{
			TestUtils::FCountingMalloc::SetQuantum(0);
		};
#endif
		{
			// Requested scope caps wider than the registry's leave the budget no ring. The 64 KiB quantum rounds each
			// of the ring's six arrays to 64 KiB, so that iteration has 512 KiB, which still leaves those caps no ring.
			const int32 Budget = Quantum >= 64 * 1024 ? 512 * 1024 : FTracingBootConfig().ReplayBufferBytes;
			TestUtils::FScopedWarningCapture Warnings;
			TestUtils::FScopedPoolProvider Provider([Budget](FTracingProviderConfig& Config)
			{
				Config.Boot.Registry.ScopeNames.MaxEntries = FTracingBootConfig::RegistryEntriesRange.Max;
				Config.Boot.ReplayBufferBytes = Budget;
			});
			const FTracingBootConfig& Boot = Provider.Get().GetBootConfig();
			CHECK(Boot.Registry.ScopeNames.MaxEntries == Provider.GetRegistry().GetMaxEntries(ETraceNamePartition::ScopeName));
			CHECK(Boot.ReplayBufferBytes == Budget);
			const FTracingReplayRing& Ring = RequireRing(Provider);
			CHECK(Ring.GetNumEntries() == FTracingReplayRing::GetNumEntries(Boot));
			CHECK(FTracingReplayRingTestAccess::GetNumScopeLists(Ring) == FTracingReplayRingTestAccess::GetNumScopeLists(Boot));
			FTracingBootConfig Requested = Boot;
			Requested.Registry.ScopeNames.MaxEntries = FTracingBootConfig::RegistryEntriesRange.Max;
			CHECK(FTracingReplayRingTestAccess::GetNumScopeLists(Ring) < FTracingReplayRingTestAccess::GetNumScopeLists(Requested));
			CHECK(Warnings.CountLinesWith(TEXT("MinEntries=[")) == 0);
		}
		{
			// Requested scope caps narrower than the registry's.
			// Scope ids past the requested cap would share the ring's fallback list.
			FTraceNameRegistryConfig Wide;
			Wide.ScopeNames.MaxEntries = 1024;
			TestUtils::FScopedPoolProvider Provider(Wide, [](FTracingProviderConfig& Config)
			{
				Config.Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
			});
			const FTracingBootConfig& Boot = Provider.Get().GetBootConfig();
			CHECK(Boot.Registry.ScopeNames.MaxEntries == 1024);
			FTracingBootConfig Requested = Boot;
			Requested.Registry.ScopeNames.MaxEntries = FTraceNameRegistryConfig().ScopeNames.MaxEntries;
			CHECK(Boot.Registry.ScopeNames.MaxEntries == Provider.GetRegistry().GetMaxEntries(ETraceNamePartition::ScopeName));
			const FTracingReplayRing& Ring = RequireRing(Provider);
			CHECK(Ring.GetNumEntries() == FTracingReplayRing::GetNumEntries(Boot));
			CHECK(FTracingReplayRingTestAccess::GetNumScopeLists(Ring) == FTracingReplayRingTestAccess::GetNumScopeLists(Boot));
			CHECK(FTracingReplayRingTestAccess::GetNumScopeLists(Ring) > FTracingReplayRingTestAccess::GetNumScopeLists(Requested));
			// The entries the narrower scope lists would free can round away.
			CHECK(Ring.GetNumEntries() <= FTracingReplayRing::GetNumEntries(Requested));
		}
	}
}

} // UE::Online::Trace
