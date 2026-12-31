// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ContractFactories.h"
#include "Math/NumericLimits.h"
#include "Misc/Optional.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanActivation.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

// The span behavior every provider, and the path with no provider, must show. Each case is a function template over
// a factory from ContractFactories.h; the registration macros at the end register them for one factory, the cases that
// read what was recorded only for a factory that records.

namespace UE::Online::Trace::Contract
{

namespace Private
{
	/**
	 * Whether the factory's provider records no child of a non-recording local parent and nothing under an unsampled
	 * trusted trace.
	 */
	template <typename FactoryType>
	constexpr bool FollowsRecordingDecisions()
	{
		if constexpr (requires { FactoryType::bFollowsRecordingDecisions; })
		{
			return FactoryType::bFollowsRecordingDecisions;
		}
		else
		{
			return false;
		}
	}

	/** What the factory recorded for Context: required when State is Recording, and required absent otherwise. */
	template <typename FactoryType>
	TOptional<FRecordedSpanView> FindExpected(const FactoryType& Factory, const FSpanContext& Context, const EExpectedSpanState State)
	{
		INFO(FactoryType::GetName());
		TOptional<FRecordedSpanView> Recorded = Factory.FindRecorded(Context);
		REQUIRE(Recorded.IsSet() == (State == EExpectedSpanState::Recording));
		return Recorded;
	}

	/** Checks a span against the state the factory expects, given the parent it was started under. */
	template <typename FactoryType, typename SpanType>
	void CheckSpanState(const FactoryType& Factory, const SpanType& Span, const EExpectedSpanState State, const FSpanContext& Parent)
	{
		INFO(FactoryType::GetName());
		const FSpanContext& Context = Span.GetContext();
		switch (State)
		{
		case EExpectedSpanState::Null:
			CHECK_FALSE(Context.IsValid());
			CHECK_FALSE(Span.GetHandle().IsValid());
			CHECK_FALSE(Span.IsRecording());
			CHECK_FALSE(Context.IsSampled());
			break;

		case EExpectedSpanState::PassThrough:
			CHECK(TestUtils::IsSameContext(Context, Parent));
			CHECK_FALSE(Span.IsRecording());
			CHECK(Span.GetHandle().IsSampled() == Parent.IsSampled());
			break;

		case EExpectedSpanState::Recording:
		{
			REQUIRE(Context.IsValid());
			CHECK(Span.IsRecording());
			CHECK_FALSE(Context.IsRemote());
			CHECK_FALSE(Context.GetSpanId() == Parent.GetSpanId());
			if (Parent.IsValid())
			{
				CHECK(Context.GetTraceId() == Parent.GetTraceId());
				// A parent from an untrusted peer has its sampling decided again, by the provider.
				if (!Parent.IsFromUntrustedPeer())
				{
					CHECK(Context.IsSampled() == Parent.IsSampled());
				}
			}
			const TOptional<FRecordedSpanView> Recorded = FindExpected(Factory, Context, State);
			CHECK(Recorded->ParentSpanId == Parent.GetSpanId());
			CHECK_FALSE(Recorded->bEnded);
			break;
		}

		default:
			FAIL("Unknown expected state");
			break;
		}
	}
}

template <typename FactoryType>
void RootWithoutParent()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);
	REQUIRE_FALSE(GetCurrentSpanContext().IsValid());

	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Root");
	Private::CheckSpanState(Factory, Span, Factory.GetRootState(), FSpanContext());
	// bRecords picks which cases are registered, so it must say whether roots record.
	CHECK(FactoryType::bRecords == (Factory.GetRootState() == EExpectedSpanState::Recording));
}

template <typename FactoryType>
void ExplicitParentComesFirst()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Current = TestUtils::MakeContext(1, ETraceFlags::Sampled);
	const FSpanActivation Activation(Current);

	SECTION("A sampled local parent.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(2, ETraceFlags::Sampled);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Child", { .Parent = Parent });
		Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
	}

	SECTION("An unsampled local parent.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(3, ETraceFlags::None);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Child", { .Parent = Parent });
		Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
	}

	SECTION("A remote parent from a trusted peer keeps its trace id and sampling decision.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(4, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Child", { .Kind = ESpanKind::Server, .Parent = Parent });
		Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
	}

	SECTION("An unsampled remote parent from a trusted peer: a provider that follows recording decisions drops the span.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(5, ETraceFlags::None, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Child", { .Kind = ESpanKind::Server, .Parent = Parent });
		if (Private::FollowsRecordingDecisions<FactoryType>())
		{
			CHECK_FALSE(Span.IsRecording());
			CHECK_FALSE(Span.IsSampled());
			CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
			CHECK_FALSE(Span.GetContext().GetSpanId() == Parent.GetSpanId());
			Private::FindExpected(Factory, Span.GetContext(), EExpectedSpanState::Null);
		}
		else
		{
			Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
		}
	}

	SECTION("A remote parent from an untrusted peer keeps its trace id; its sampled flag is dropped and the decision is made again.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(4, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
		REQUIRE_FALSE(Parent.IsSampled());
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Child", { .Kind = ESpanKind::Server, .Parent = Parent });
		CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
		Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
	}
}

template <typename FactoryType>
void CurrentSpanIsTheDefaultParent()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Current = TestUtils::MakeContext(5, ETraceFlags::Sampled);
	const FSpanActivation Activation(Current);

	const FOwnedSpan Implicit = StartSpan(OnlineTracingTestScope, "Contract.Implicit");
	Private::CheckSpanState(Factory, Implicit, Factory.GetChildState(), Current);

	const FOwnedSpan Explicit = StartSpan(OnlineTracingTestScope, "Contract.Explicit", { .Parent = FSpanParent::Current() });
	Private::CheckSpanState(Factory, Explicit, Factory.GetChildState(), Current);
}

template <typename FactoryType>
void InvalidParentOrRootIgnoresTheCurrentSpan()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Current = TestUtils::MakeContext(6, ETraceFlags::Sampled);
	const FSpanActivation Activation(Current);

	SECTION("Root().")
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Root", { .Parent = FSpanParent::Root() });
		Private::CheckSpanState(Factory, Span, Factory.GetRootState(), FSpanContext());
		CHECK_FALSE(Span.GetContext().GetTraceId() == Current.GetTraceId());
	}

	SECTION("An invalid context.")
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Root", { .Parent = FSpanContext() });
		Private::CheckSpanState(Factory, Span, Factory.GetRootState(), FSpanContext());
		CHECK_FALSE(Span.GetContext().GetTraceId() == Current.GetTraceId());
	}
}

template <typename FactoryType>
void HandleOrOwnedSpanAsParent()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Remote = TestUtils::MakeContext(7, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Contract.Parent", { .Parent = Remote });
	Private::CheckSpanState(Factory, Parent, Factory.GetChildState(), Remote);

	const FOwnedSpan FromOwned = StartSpan(OnlineTracingTestScope, "Contract.FromOwned", { .Parent = Parent });
	Private::CheckSpanState(Factory, FromOwned, Factory.GetChildState(), Parent.GetContext());

	const FSpanHandle Handle = Parent.GetHandle();
	const FOwnedSpan FromHandle = StartSpan(OnlineTracingTestScope, "Contract.FromHandle", { .Parent = Handle });
	Private::CheckSpanState(Factory, FromHandle, Factory.GetChildState(), Parent.GetContext());
}

template <typename FactoryType>
void DisabledScopePassesThrough()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);
	REQUIRE_FALSE(OnlineTracingOtherTestScope.IsEnabled());

	SECTION("At a root it carries nothing.")
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingOtherTestScope, "Contract.Disabled");
		Private::CheckSpanState(Factory, Span, EExpectedSpanState::Null, FSpanContext());
	}

	SECTION("Under a parent it carries the parent's context.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(8, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingOtherTestScope, "Contract.Disabled", { .Parent = Parent });
		Private::CheckSpanState(Factory, Span, EExpectedSpanState::PassThrough, Parent);
	}

	SECTION("Under a parent from an untrusted peer it carries the parent's context, still untrusted.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(8, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingOtherTestScope, "Contract.Disabled", { .Parent = Parent });
		Private::CheckSpanState(Factory, Span, EExpectedSpanState::PassThrough, Parent);
		CHECK(Span.GetContext().IsFromUntrustedPeer());
	}

	CHECK(Factory.GetNumRecorded() == 0);
}

template <typename FactoryType>
void ContextIsFixedAtStart()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Parent = TestUtils::MakeContext(9, ETraceFlags::Sampled);
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Fixed", { .Parent = Parent });
	const FSpanHandle Handle = Span.GetHandle();
	const FSpanContext AtStart = Span.GetContext();
	REQUIRE(AtStart.IsValid());
	CHECK(TestUtils::IsSameContext(Handle.GetContext(), AtStart));

	Span.End();
	CHECK(TestUtils::IsSameContext(Span.GetContext(), AtStart));
	CHECK(TestUtils::IsSameContext(Handle.GetContext(), AtStart));
	CHECK_FALSE(Span.IsRecording());
	CHECK_FALSE(Handle.IsRecording());

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, AtStart, Factory.GetChildState());
	if (Recorded.IsSet())
	{
		CHECK(Recorded->bEnded);
	}
}

template <typename FactoryType>
void EndIsRepeatableOnAnyThread()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const FSpanContext Parent = TestUtils::MakeContext(11, ETraceFlags::Sampled);
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.End", { .Parent = Parent });
	const FSpanHandle Handle = Span.GetHandle();
	const FSpanContext AtStart = Span.GetContext();
	REQUIRE(AtStart.IsValid());

	TestUtils::RunOnOtherThread([Handle]()
	{
		Handle.End();
		Handle.End();
	});

	// Checked before this thread ends the span, so the other thread's End() is what ended it.
	CHECK_FALSE(Span.IsRecording());
	CHECK_FALSE(Handle.IsRecording());
	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, AtStart, Factory.GetChildState());
	if (Recorded.IsSet())
	{
		CHECK(Recorded->bEnded);
	}

	Span.End();
	Handle.End();
	CHECK_FALSE(Span.IsRecording());
	CHECK(TestUtils::IsSameContext(Span.GetContext(), AtStart));
}

template <typename FactoryType>
void ScopedSpanIsCurrent()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	SECTION("With nothing current.")
	{
		{
			const FScopedSpan Span(OnlineTracingTestScope, "Contract.Scoped");
			Private::CheckSpanState(Factory, Span, Factory.GetRootState(), FSpanContext());
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Span.GetContext()));
		}
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
	}

	SECTION("Under an activated parent.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(10, ETraceFlags::Sampled);
		const FSpanActivation Activation(Parent);
		{
			const FScopedSpan Span(OnlineTracingTestScope, "Contract.Scoped", ESpanKind::Client);
			Private::CheckSpanState(Factory, Span, Factory.GetChildState(), Parent);
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Span.GetContext()));

			const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Contract.ScopedChild");
			Private::CheckSpanState(Factory, Child, Factory.GetChildState(), Span.GetContext());
		}
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Parent));
	}
}

template <typename FactoryType>
void OkIsFinal()
{
	static_assert(FactoryType::bRecords, "Only a factory that records registers this case.");
	FactoryType Factory;
	REQUIRE(Factory.GetRootState() == EExpectedSpanState::Recording);
	Factory.EnableScope(OnlineTracingTestScope);

	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Status", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ERROR(Span, "contract.first");
	UE_ONLINE_TRACE_SET_OK(Span);
	UE_ONLINE_TRACE_SET_ERROR(Span, "contract.second");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	CHECK(Recorded->Status == ESpanStatus::Ok);
	CHECK(Recorded->ErrorCode.IsEmpty());
}

template <typename FactoryType>
void ErrorKeepsItsCode()
{
	static_assert(FactoryType::bRecords, "Only a factory that records registers this case.");
	FactoryType Factory;
	REQUIRE(Factory.GetRootState() == EExpectedSpanState::Recording);
	Factory.EnableScope(OnlineTracingTestScope);

	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Error", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ERROR(Span, "contract.first");
	UE_ONLINE_TRACE_SET_ERROR(Span, "contract.error");
	// Unset changes nothing; no macro writes it, so it goes through the write path directly.
	::UE::Online::Trace::Private::FSpanAccess::SetStatus(Span.GetHandle(), ESpanStatus::Unset, "contract.unset");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	CHECK(Recorded->Status == ESpanStatus::Error);
	CHECK(Recorded->ErrorCode.Equals(TEXT("contract.error"), ESearchCase::CaseSensitive));
}

template <typename FactoryType>
void RepeatedKeyKeepsLastValue()
{
	static_assert(FactoryType::bRecords, "Only a factory that records registers this case.");
	FactoryType Factory;
	REQUIRE(Factory.GetRootState() == EExpectedSpanState::Recording);
	Factory.EnableScope(OnlineTracingTestScope);

	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Attributes", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	REQUIRE(Recorded->Int64Attributes.Num() == 1);
	CHECK(Recorded->Int64Attributes[0].Get<0>().Equals(TEXT("test.count"), ESearchCase::CaseSensitive));
	CHECK(Recorded->Int64Attributes[0].Get<1>() == 2);
}

template <typename FactoryType>
void EventsKeepTheirOrderAndAttributes()
{
	static_assert(FactoryType::bRecords, "Only a factory that records registers this case.");
	FactoryType Factory;
	REQUIRE(Factory.GetRootState() == EExpectedSpanState::Recording);
	Factory.EnableScope(OnlineTracingTestScope);

	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Events", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.first", TestAttributes::Count, 1);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.second");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.third", TestAttributes::Count, 3, TestAttributes::Count, 4);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	REQUIRE(Recorded->Events.Num() == 3);
	CHECK(Recorded->Events[0].Name.Equals(TEXT("contract.first"), ESearchCase::CaseSensitive));
	REQUIRE(Recorded->Events[0].Int64Attributes.Num() == 1);
	CHECK(Recorded->Events[0].Int64Attributes[0].Get<0>().Equals(TEXT("test.count"), ESearchCase::CaseSensitive));
	CHECK(Recorded->Events[0].Int64Attributes[0].Get<1>() == 1);
	CHECK(Recorded->Events[1].Name.Equals(TEXT("contract.second"), ESearchCase::CaseSensitive));
	CHECK(Recorded->Events[1].Int64Attributes.IsEmpty());
	CHECK(Recorded->Events[2].Name.Equals(TEXT("contract.third"), ESearchCase::CaseSensitive));
	REQUIRE(Recorded->Events[2].Int64Attributes.Num() == 1);
	CHECK(Recorded->Events[2].Int64Attributes[0].Get<0>().Equals(TEXT("test.count"), ESearchCase::CaseSensitive));
	CHECK(Recorded->Events[2].Int64Attributes[0].Get<1>() == 4);
}

template <typename FactoryType>
void ValuesAreComputedOnlyWhileRecording()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);

	const bool bExpectRecording = Factory.GetRootState() == EExpectedSpanState::Recording;
	const int32 Expected = bExpectRecording ? 4 : 0;
	int32 NumEvaluated = 0;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Values", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording() == bExpectRecording);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, (++NumEvaluated, 1));
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.event", TestAttributes::Count, (++NumEvaluated, 2));
	UE_ONLINE_TRACE_SET_ERROR(Span, [&NumEvaluated]() -> FTraceErrorCode { ++NumEvaluated; return "contract.error"; }());
	if (UE_ONLINE_TRACE_IS_RECORDING(Span))
	{
		++NumEvaluated;
	}
	CHECK(NumEvaluated == Expected);

	const FSpanContext Context = Span.GetContext();
	Span.End();
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, (++NumEvaluated, 3));
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.late");
	UE_ONLINE_TRACE_SET_OK(Span);
	CHECK(NumEvaluated == Expected);

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	if (Recorded.IsSet())
	{
		REQUIRE(Recorded->Int64Attributes.Num() == 1);
		CHECK(Recorded->Int64Attributes[0].Get<1>() == 1);
		CHECK(Recorded->Events.Num() == 1);
		CHECK(Recorded->Status == ESpanStatus::Error);
	}
}

template <typename FactoryType>
void FullStorageDropsAndCountsNewWrites()
{
	static_assert(FactoryType::bRecords, "Only a factory that records registers this case.");
	FactoryType Factory;
	REQUIRE(Factory.GetRootState() == EExpectedSpanState::Recording);
	Factory.EnableScope(OnlineTracingTestScope);
	const bool bLimited = Factory.LimitStorage(/*MaxAttributesPerSpan*/ 1, /*MaxEventsPerSpan*/ 1);

	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Contract.Full", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.kept");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "contract.dropped");
	UE_ONLINE_TRACE_SET_ERROR(Span, "contract.still_written");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Context, Factory.GetRootState());
	// A recording provider has storage that can run out, so its factory must be able to limit it.
	REQUIRE(bLimited);
	REQUIRE(Recorded->Int64Attributes.Num() == 1);
	CHECK(Recorded->Int64Attributes[0].Get<1>() == 2);
	CHECK(Recorded->NumAttributes == 1);
	CHECK(Recorded->NumDroppedAttributes == 1);
	REQUIRE(Recorded->Events.Num() == 1);
	CHECK(Recorded->Events[0].Name.Equals(TEXT("contract.kept"), ESearchCase::CaseSensitive));
	CHECK(Recorded->NumDroppedEvents == 1);
	// The status needs no new slot, so it is never dropped.
	CHECK(Recorded->Status == ESpanStatus::Error);
	CHECK(Recorded->ErrorCode.Equals(TEXT("contract.still_written"), ESearchCase::CaseSensitive));
	CHECK(Recorded->bEnded);
}

template <typename FactoryType>
void OutOfCapacityStillCarriesTheTrace()
{
	FactoryType Factory;
	Factory.EnableScope(OnlineTracingTestScope);
	const bool bLimited = Factory.LimitSpans(0);

	const FSpanContext Parent = TestUtils::MakeContext(12, ETraceFlags::Sampled);
	const FSpanContext UnsampledParent = TestUtils::MakeContext(13, ETraceFlags::None);
	const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Contract.NoRoom", { .Parent = Parent });
	const FOwnedSpan UnsampledChild = StartSpan(OnlineTracingTestScope, "Contract.NoRoomUnsampled", { .Parent = UnsampledParent });
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Contract.NoRoomRoot", { .Parent = FSpanParent::Root() });
	// A recording provider has a span store that can fill, so its factory must be able to limit it.
	REQUIRE((bLimited || Factory.GetRootState() != EExpectedSpanState::Recording));
	if (!bLimited)
	{
		Private::CheckSpanState(Factory, Child, Factory.GetChildState(), Parent);
		Private::CheckSpanState(Factory, UnsampledChild, Factory.GetChildState(), UnsampledParent);
		Private::CheckSpanState(Factory, Root, Factory.GetRootState(), FSpanContext());
		return;
	}

	// Under a parent: a new span id in the parent's trace, with the parent's sampled flag.
	CHECK_FALSE(Child.IsRecording());
	REQUIRE(Child.IsValid());
	CHECK(Child.GetContext().GetTraceId() == Parent.GetTraceId());
	CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetSpanId());
	CHECK(Child.IsSampled());
	CHECK_FALSE(UnsampledChild.IsRecording());
	CHECK(UnsampledChild.GetContext().GetTraceId() == UnsampledParent.GetTraceId());
	CHECK_FALSE(UnsampledChild.IsSampled());

	// At a root: a new trace that is not sampled.
	CHECK(Root.IsValid());
	CHECK_FALSE(Root.IsRecording());
	CHECK_FALSE(Root.IsSampled());
	CHECK(Factory.GetNumRecorded() == 0);

	// Once there is room again, a dropped span's children still join its trace. A provider that follows recording
	// decisions records no child of a parent it does not record; the others record it.
	REQUIRE(Factory.LimitSpans(TNumericLimits<int32>::Max()));
	const FOwnedSpan Grandchild = StartSpan(OnlineTracingTestScope, "Contract.ChildOfNoRoom", { .Parent = Child });
	CHECK(Grandchild.GetContext().GetTraceId() == Child.GetContext().GetTraceId());
	CHECK(Grandchild.IsSampled() == Child.IsSampled());
	if (Private::FollowsRecordingDecisions<FactoryType>())
	{
		CHECK_FALSE(Grandchild.IsRecording());
		CHECK(Factory.GetNumRecorded() == 0);
		return;
	}
	CHECK(Grandchild.IsRecording());
	const TOptional<FRecordedSpanView> Recorded = Private::FindExpected(Factory, Grandchild.GetContext(), EExpectedSpanState::Recording);
	REQUIRE(Recorded.IsSet());
	CHECK(Recorded->ParentSpanId == Child.GetContext().GetSpanId());
}

} // UE::Online::Trace::Contract

/** Registers one contract case for FactoryType; use a registration macro below to register them all. */
#define UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, Case, Description) \
	TEST_CASE("Contract - " #FactoryType " - " Description, "[OnlineTracing][Contract]") \
	{ \
		::UE::Online::Trace::Contract::Case<::UE::Online::Trace::Contract::FactoryType>(); \
	}

/** Registers every contract case as a test case for FactoryType, a factory from ContractFactories.h that records nothing. */
#define UE_ONLINE_TRACE_REGISTER_CONTRACT_SUITE(FactoryType) \
	static_assert(!::UE::Online::Trace::Contract::FactoryType::bRecords, \
		#FactoryType " records spans; register it with UE_ONLINE_TRACE_REGISTER_RECORDING_CONTRACT_SUITE."); \
	UE_ONLINE_TRACE_PRIVATE_REGISTER_COMMON_CONTRACT_CASES(FactoryType)

/** Registers every contract case, including those that read what was recorded, for a factory that records. */
#define UE_ONLINE_TRACE_REGISTER_RECORDING_CONTRACT_SUITE(FactoryType) \
	static_assert(::UE::Online::Trace::Contract::FactoryType::bRecords, \
		#FactoryType " records nothing; register it with UE_ONLINE_TRACE_REGISTER_CONTRACT_SUITE."); \
	UE_ONLINE_TRACE_PRIVATE_REGISTER_COMMON_CONTRACT_CASES(FactoryType) \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, OkIsFinal, "once a span is Ok it stays Ok, and an error code is kept only with Error") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, ErrorKeepsItsCode, "an error code is kept with Error") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, RepeatedKeyKeepsLastValue, "a repeated attribute key keeps its last value, as one entry") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, EventsKeepTheirOrderAndAttributes, "events keep the order they were added in, with their attributes") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, FullStorageDropsAndCountsNewWrites, "when a span's storage is full a write that needs more is dropped and counted")

/** The cases every factory runs; use one of the two registration macros above. */
#define UE_ONLINE_TRACE_PRIVATE_REGISTER_COMMON_CONTRACT_CASES(FactoryType) \
	static_assert(::UE::Online::Trace::Contract::CSpanContractFactory<::UE::Online::Trace::Contract::FactoryType>, \
		#FactoryType " does not offer what the contract suite needs from a factory; see ContractFactories.h."); \
	static_assert(::UE::Online::Trace::Contract::CRecorderWritesArePrivate<::UE::Online::Trace::Contract::FactoryType::RecorderType>, \
		#FactoryType "'s recorder lets code outside the write path call SetAttribute or AddEvent; keep its overrides private."); \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, RootWithoutParent, "a span with no parent and nothing current has no parent") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, ExplicitParentComesFirst, "an explicit parent takes precedence over the current span") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, CurrentSpanIsTheDefaultParent, "the current span is the parent when none is given") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, InvalidParentOrRootIgnoresTheCurrentSpan, "an invalid explicit parent or Root() ignores the current span") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, HandleOrOwnedSpanAsParent, "a span handle or an owned span can be the parent") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, DisabledScopePassesThrough, "a disabled scope passes its parent through") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, ContextIsFixedAtStart, "a span's context is fixed at start and readable in every state") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, EndIsRepeatableOnAnyThread, "End() can be called more than once and from any thread") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, ScopedSpanIsCurrent, "a scoped span is the current span while it is in scope") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, ValuesAreComputedOnlyWhileRecording, "values are computed only while the span is recording, and writes after End() are ignored") \
	UE_ONLINE_TRACE_CONTRACT_CASE(FactoryType, OutOfCapacityStillCarriesTheTrace, "a span started with no room left is not recorded but carries the trace on")
