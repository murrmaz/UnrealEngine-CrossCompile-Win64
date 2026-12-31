// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "CoreTypes.h"
#include "HAL/PlatformProcess.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceIdGenerator.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

#include <atomic>

// Ids: each thread's generator, seeded from entropy, reseeded in a new process epoch, and never zero.

namespace UE::Online::Trace
{

TEST_CASE("Ids - a million ids drawn on 8 threads hold no duplicate and no zero", "[OnlineTracing][Ids][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 8;
	constexpr int32 NumIdsPerThread = 125000;
	TArray<uint64> Ids[NumThreads];
	TestUtils::FStartBarrier Barrier(NumThreads);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Thread = 0; Thread < NumThreads; ++Thread)
		{
			Threads.Emplace([&Barrier, &Ids, Thread]()
			{
				Ids[Thread].Reserve(NumIdsPerThread);
				Barrier.Arrive();
				FTraceIdGenerator& Generator = GetThreadTraceIdGenerator();
				for (int32 Index = 0; Index < NumIdsPerThread; ++Index)
				{
					Ids[Thread].Add(Generator.Next(/*Epoch*/ 0, /*ChildIndex*/ 0));
				}
			});
		}
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	TSet<uint64> Unique;
	Unique.Reserve(NumThreads * NumIdsPerThread);
	int32 NumZero = 0;
	for (const TArray<uint64>& ThreadIds : Ids)
	{
		for (const uint64 Id : ThreadIds)
		{
			NumZero += Id == 0 ? 1 : 0;
			Unique.Add(Id);
		}
	}
	CHECK(NumZero == 0);
	CHECK(Unique.Num() == NumThreads * NumIdsPerThread);
}

TEST_CASE("Ids - two generators made in turn on one thread give different sequences", "[OnlineTracing][Ids]")
{
	TArray<uint64> First;
	{
		FTraceIdGenerator Generator;
		for (int32 Index = 0; Index < 64; ++Index)
		{
			First.Add(Generator.Next(0, 0));
		}
	}
	TArray<uint64> Second;
	{
		FTraceIdGenerator Generator;
		for (int32 Index = 0; Index < 64; ++Index)
		{
			Second.Add(Generator.Next(0, 0));
		}
	}
	TSet<uint64> Both(First);
	Both.Append(Second);
	CHECK(Both.Num() == 128);
}

TEST_CASE("Ids - a generator copied into a forked child reseeds in the child's epoch, so the child's ids differ from the parent's", "[OnlineTracing][Ids][Fork]")
{
	FTraceIdGenerator Parent;
	Parent.Next(0, 0);
	REQUIRE(Parent.IsSeeded());
	// A fork copies the thread's generator as it is.
	FTraceIdGenerator Child = Parent;
	TArray<uint64> ParentIds;
	TArray<uint64> ChildIds;
	for (int32 Index = 0; Index < 64; ++Index)
	{
		ParentIds.Add(Parent.Next(0, 0));
		ChildIds.Add(Child.Next(/*Epoch*/ 1, /*ChildIndex*/ 2));
	}
	CHECK(Child.GetEpoch() == 1);
	CHECK(Parent.GetEpoch() == 0);
	TSet<uint64> Both(ParentIds);
	Both.Append(ChildIds);
	CHECK(Both.Num() == 128);
}

TEST_CASE("Ids - the rightmost 56 bits of 100,000 trace ids fall evenly into 16 buckets, each within 8% of its share", "[OnlineTracing][Ids]")
{
	// The sampler reads these bits as a number against rate x 2^56, so they must be close to uniform: 16 buckets of
	// 6,250 expected each, where 8% (500) is about 6.5 standard deviations.
	TestUtils::FScopedPoolProvider Provider;
	constexpr int32 NumIds = 100000;
	constexpr int32 NumBuckets = 16;
	int32 Buckets[NumBuckets] = {};
	for (int32 Index = 0; Index < NumIds; ++Index)
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Ids.Root", { .Parent = FSpanParent::Root() });
		const TConstArrayView<uint8> Bytes = Span.GetContext().GetTraceId().GetBytes();
		// Byte 9 holds the top 8 of the rightmost 56 bits, most significant byte first.
		++Buckets[Bytes[9] >> 4];
		Provider.Pump();
	}
	for (const int32 Count : Buckets)
	{
		CHECK(FMath::Abs(Count - NumIds / NumBuckets) <= 500);
	}
}

TEST_CASE("Ids - span and trace ids are never zero, and a span id never repeats its parent's", "[OnlineTracing][Ids]")
{
	TestUtils::FScopedPoolProvider Provider;
	for (int32 Index = 0; Index < 1000; ++Index)
	{
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Ids.Root", { .Parent = FSpanParent::Root() });
		CHECK(Root.GetContext().IsValid());
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Ids.Child", { .Parent = Root });
		CHECK(Child.GetContext().IsValid());
		CHECK_FALSE(Child.GetContext().GetSpanId() == Root.GetContext().GetSpanId());
	}
	Provider.Pump();
}

/** Sets a generator's counter, so a test can reach the one draw that mixes to zero. */
struct FTraceIdGeneratorTestAccess
{
	static void SetCounter(FTraceIdGenerator& Generator, const uint64 Counter)
	{
		Generator.Counter = Counter;
	}
};

TEST_CASE("Ids - the one counter value that mixes to zero is drawn again, so no id is zero", "[OnlineTracing][Ids]")
{
	FTraceIdGenerator Generator;
	(void)Generator.Next(0, 0);
	// The next step lands on a counter of 0, which mixes to 0.
	FTraceIdGeneratorTestAccess::SetCounter(Generator, 0ull - 0x9E3779B97F4A7C15ull);
	CHECK(Generator.Next(0, 0) != 0);
}

} // UE::Online::Trace
