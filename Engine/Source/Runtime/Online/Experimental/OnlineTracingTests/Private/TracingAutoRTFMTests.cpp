// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AutoRTFM.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

// Transactional code: the interface's inline wrappers run the provider's entry points open when called from closed
// code. A build without AutoRTFM compiles only the open path; the closed path needs a toolchain that builds AutoRTFM.

namespace UE::Online::Trace
{

namespace
{
	/** Keeps a copy of every snapshot it receives. */
	struct FKeepingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Received.Append(Snapshots.GetData(), Snapshots.Num());
		}

		TArray<FSpanSnapshot> Received;
	};
}

TEST_CASE("AutoRTFM - outside a transaction the wrappers reach the recorder as they are: writes, status and end", "[OnlineTracing][AutoRTFM]")
{
	CHECK_FALSE(AutoRTFM::IsClosed());
	CHECK_FALSE(AutoRTFM::IsTransactional());
	TestUtils::FScopedPoolProvider Provider;
	FKeepingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "AutoRTFM.Open", { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 7);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "autortfm.event", TestAttributes::Flag, true);
		UE_ONLINE_TRACE_SET_OK(Span);
	}
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	CHECK(Sink.Received[0].Attributes.Num() == 1);
	CHECK(Sink.Received[0].Events.Num() == 1);
	CHECK(Sink.Received[0].Status == ESpanStatus::Ok);
}

TEST_CASE("AutoRTFM - outside a transaction an end that finds the export list empty wakes the drainer at once", "[OnlineTracing][AutoRTFM]")
{
	TestUtils::FScopedPoolProvider Provider;
	int32 NumWakes = 0;
	Provider.GetPool().SetWakeHook([&NumWakes]() { ++NumWakes; });
	StartSpan(OnlineTracingTestScope, "AutoRTFM.Wake", { .Parent = FSpanParent::Root() }).End();
	CHECK(NumWakes == 1);
	CHECK(Provider.Pump() == 1);
	Provider.GetPool().SetWakeHook(nullptr);
}

#if UE_AUTORTFM

TEST_CASE("AutoRTFM - a span started in a transaction that aborts is ended with an aborted event and its status unset", "[OnlineTracing][AutoRTFM]")
{
	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		SKIP("AutoRTFM's runtime is off, so a transaction runs open and can neither abort nor retry.");
	}
	TestUtils::FScopedPoolProvider Provider;
	FKeepingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	AutoRTFM::Transact([]()
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "AutoRTFM.Aborted", { .Parent = FSpanParent::Root() });
		AutoRTFM::AbortTransaction();
	});
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	REQUIRE(Sink.Received[0].Events.Num() == 1);
	CHECK(Provider.GetRegistry().Resolve(Sink.Received[0].Events[0].Name).Equals(ANSITEXTVIEW("aborted"), ESearchCase::CaseSensitive));
	CHECK(Sink.Received[0].Status == ESpanStatus::Unset);
}

TEST_CASE("AutoRTFM - a span ended in a transaction wakes the drainer at once, before the transaction commits", "[OnlineTracing][AutoRTFM]")
{
	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		SKIP("AutoRTFM's runtime is off, so a transaction runs open and can neither abort nor retry.");
	}
	if (AutoRTFM::ForTheRuntime::GetRetryTransaction() != AutoRTFM::ForTheRuntime::NoRetry)
	{
		SKIP("A forced retry aborts the first attempt, whose span holds a slot of its own.");
	}
	TestUtils::FScopedPoolProvider Provider;
	int32 NumWakes = 0;
	int32 WakesBeforeCommit = -1;
	Provider.GetPool().SetWakeHook([&NumWakes]() { ++NumWakes; });
	AutoRTFM::Transact([&NumWakes, &WakesBeforeCommit]()
	{
		StartSpan(OnlineTracingTestScope, "AutoRTFM.Committed", { .Parent = FSpanParent::Root() }).End();
		UE_AUTORTFM_OPEN
		{
			WakesBeforeCommit = NumWakes;
		};
	});
	CHECK(WakesBeforeCommit == 1);
	CHECK(NumWakes == 1);
	CHECK(Provider.Pump() == 1);
	Provider.GetPool().SetWakeHook(nullptr);
}

TEST_CASE("AutoRTFM - a retried transaction yields one span per attempt", "[OnlineTracing][AutoRTFM]")
{
	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		SKIP("AutoRTFM's runtime is off, so a transaction runs open and can neither abort nor retry.");
	}
	TestUtils::FScopedPoolProvider Provider;
	int32 NumAttempts = 0;
	AutoRTFM::Transact([&NumAttempts]()
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "AutoRTFM.Retried", { .Parent = FSpanParent::Root() });
		bool bRetry = false;
		UE_AUTORTFM_OPEN
		{
			bRetry = ++NumAttempts < 2;
		};
		if (bRetry)
		{
			AutoRTFM::CascadingRetryTransaction();
		}
	});
	// A retry mode that forces more retries adds attempts: each still yields its span.
	CHECK(NumAttempts >= 2);
	CHECK(Provider.Pump() == NumAttempts);
}

TEST_CASE("AutoRTFM - ending a stale copy of a handle in a transaction pops nothing: the span now in its slot still ends aborted", "[OnlineTracing][AutoRTFM]")
{
	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		SKIP("AutoRTFM's runtime is off, so a transaction runs open and can neither abort nor retry.");
	}
	if (AutoRTFM::ForTheRuntime::GetRetryTransaction() != AutoRTFM::ForTheRuntime::NoRetry)
	{
		SKIP("A forced retry aborts the first attempt, whose span adds a wake and holds a slot of its own.");
	}
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	FKeepingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FSpanHandle StaleCopy;
	AutoRTFM::Transact([&StaleCopy]()
	{
		FOwnedSpan First = StartSpan(OnlineTracingTestScope, "AutoRTFM.First", { .Parent = FSpanParent::Root() });
		StaleCopy = First.GetHandle();
	});
	CHECK(Provider.Pump() == 1);
	// The copy came from the span that recorded, so ending it later tests the generation, not an unrecorded handle.
	REQUIRE(Sink.Received.Num() == 1);
	REQUIRE(Sink.Received[0].SpanId == StaleCopy.GetContext().GetSpanId());
	// The pool's one slot now holds the second span, under a new generation.
	AutoRTFM::Transact([&StaleCopy]()
	{
		FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "AutoRTFM.Second", { .Parent = FSpanParent::Root() });
		StaleCopy.End();
		AutoRTFM::AbortTransaction();
	});
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 2);
	REQUIRE(Sink.Received[1].Events.Num() == 1);
	CHECK(Provider.GetRegistry().Resolve(Sink.Received[1].Events[0].Name).Equals(ANSITEXTVIEW("aborted"), ESearchCase::CaseSensitive));
}

#endif // UE_AUTORTFM

} // UE::Online::Trace
