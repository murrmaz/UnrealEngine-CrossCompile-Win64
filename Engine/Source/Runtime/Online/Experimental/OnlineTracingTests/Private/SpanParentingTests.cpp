// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AutoRTFM.h"
#include "FakeTraceProvider.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanActivation.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "Tests/EnsureScope.h"

// Parenting and activation, mostly with no provider installed: nothing records, and a span either carries nothing
// or passes its parent's context through unchanged.

namespace UE::Online::Trace
{

TEST_CASE("Parenting without a provider - no parent gives a Null span", "[OnlineTracing][Parenting]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	REQUIRE_FALSE(GetCurrentSpanContext().IsValid());

	const FOwnedSpan Owned = StartSpan(OnlineTracingTestScope, "Parenting.Root");
	CHECK_FALSE(Owned.IsValid());
	CHECK_FALSE(Owned.IsRecording());
	CHECK_FALSE(Owned.IsSampled());
	CHECK_FALSE(Owned.GetContext().IsValid());

	const FScopedSpan Scoped(OnlineTracingTestScope, "Parenting.ScopedRoot");
	CHECK_FALSE(Scoped.GetContext().IsValid());
	CHECK_FALSE(Scoped.IsRecording());
}

TEST_CASE("Parenting without a provider - each kind of parent passes through", "[OnlineTracing][Parenting]")
{
	REQUIRE(GetTraceProvider() == nullptr);

	SECTION("An explicit local context.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(1, ETraceFlags::Sampled);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Parenting.Explicit", { .Parent = Parent });
		CHECK(TestUtils::IsSameContext(Span.GetContext(), Parent));
		CHECK(Span.IsValid());
		CHECK(Span.IsSampled());
		CHECK_FALSE(Span.IsRecording());
	}

	SECTION("The current span.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(2, ETraceFlags::None);
		const FSpanActivation Activation(Parent);
		const FOwnedSpan Owned = StartSpan(OnlineTracingTestScope, "Parenting.Current");
		CHECK(TestUtils::IsSameContext(Owned.GetContext(), Parent));
		CHECK_FALSE(Owned.IsSampled());

		const FScopedSpan Scoped(OnlineTracingTestScope, "Parenting.ScopedCurrent");
		CHECK(TestUtils::IsSameContext(Scoped.GetContext(), Parent));
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Parent));
	}

	SECTION("A remote context stays remote, from a trusted peer or not.")
	{
		const FSpanContext FromTrusted = TestUtils::MakeContext(3, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan TrustedSpan = StartSpan(OnlineTracingTestScope, "Parenting.Remote", { .Kind = ESpanKind::Server, .Parent = FromTrusted });
		CHECK(TestUtils::IsSameContext(TrustedSpan.GetContext(), FromTrusted));
		CHECK(TrustedSpan.GetContext().IsRemote());
		CHECK_FALSE(TrustedSpan.GetContext().IsFromUntrustedPeer());

		const FSpanContext FromUntrusted = TestUtils::MakeContext(3, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote);
		const FOwnedSpan UntrustedSpan = StartSpan(OnlineTracingTestScope, "Parenting.Remote", { .Kind = ESpanKind::Server, .Parent = FromUntrusted });
		CHECK(TestUtils::IsSameContext(UntrustedSpan.GetContext(), FromUntrusted));
		CHECK(UntrustedSpan.GetContext().IsRemote());
		CHECK(UntrustedSpan.GetContext().IsFromUntrustedPeer());
	}

	SECTION("A pass-through span as the parent of the next.")
	{
		const FSpanContext Remote = TestUtils::MakeContext(4, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Parenting.Outer", { .Parent = Remote });
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Parenting.Inner", { .Parent = Parent });
		CHECK(TestUtils::IsSameContext(Child.GetContext(), Remote));
	}
}

TEST_CASE("Parenting without a provider - Root() and an invalid parent give a Null span", "[OnlineTracing][Parenting]")
{
	const FSpanActivation Activation(TestUtils::MakeContext(5, ETraceFlags::Sampled));

	const FOwnedSpan FromRoot = StartSpan(OnlineTracingTestScope, "Parenting.Root", { .Parent = FSpanParent::Root() });
	CHECK_FALSE(FromRoot.GetContext().IsValid());

	const FOwnedSpan FromInvalid = StartSpan(OnlineTracingTestScope, "Parenting.Invalid", { .Parent = FSpanContext() });
	CHECK_FALSE(FromInvalid.GetContext().IsValid());

	const FOwnedSpan Empty;
	const FOwnedSpan FromEmpty = StartSpan(OnlineTracingTestScope, "Parenting.Empty", { .Parent = Empty });
	CHECK_FALSE(FromEmpty.GetContext().IsValid());
}

TEST_CASE("FSpanActivation - activations nest and restore the previous context", "[OnlineTracing][Activation]")
{
	REQUIRE_FALSE(GetCurrentSpanContext().IsValid());

	const FSpanContext Outer = TestUtils::MakeContext(10, ETraceFlags::Sampled);
	const FSpanContext Middle = TestUtils::MakeContext(11, ETraceFlags::None);
	const FSpanContext Inner = TestUtils::MakeContext(12, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote);
	{
		const FSpanActivation OuterActivation(Outer);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
		{
			const FSpanActivation MiddleActivation(Middle);
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Middle));
			{
				const FSpanActivation InnerActivation(Inner);
				CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Inner));
			}
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Middle));
		}
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
	}
	CHECK_FALSE(GetCurrentSpanContext().IsValid());
}

TEST_CASE("FSpanActivation - activates contexts, handles and spans", "[OnlineTracing][Activation]")
{
	const FSpanContext Remote = TestUtils::MakeContext(13, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FOwnedSpan Owned = StartSpan(OnlineTracingTestScope, "Activation.Owned", { .Parent = Remote });
	REQUIRE(TestUtils::IsSameContext(Owned.GetContext(), Remote));

	{
		const FSpanActivation Activation(Owned);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Remote));
	}
	{
		const FSpanActivation Activation(Owned.GetHandle());
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Remote));
	}
	{
		const FSpanActivation Outer(Remote);
		const FScopedSpan Scoped(OnlineTracingTestScope, "Activation.Scoped");
		// Something else is current, so only activating the scoped span can make Remote current again.
		const FSpanContext Other = TestUtils::MakeContext(18, ETraceFlags::None);
		const FSpanActivation Hide(Other);
		REQUIRE(TestUtils::IsSameContext(GetCurrentSpanContext(), Other));
		const FSpanActivation Activation(Scoped);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Remote));
	}
	CHECK_FALSE(GetCurrentSpanContext().IsValid());
}

TEST_CASE("FSpanActivation - activating an invalid context hides the outer one", "[OnlineTracing][Activation]")
{
	const FSpanContext Outer = TestUtils::MakeContext(14, ETraceFlags::Sampled);
	const FSpanActivation OuterActivation(Outer);
	{
		const FSpanActivation Empty(FSpanContext{});
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Activation.UnderEmpty");
		CHECK_FALSE(Span.GetContext().IsValid());
	}
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
}

TEST_CASE("FSpanActivation - activations that end out of order are reported", "[OnlineTracing][Activation]")
{
	const FSpanContext First = TestUtils::MakeContext(19, ETraceFlags::Sampled);
	const FSpanContext Second = TestUtils::MakeContext(20, ETraceFlags::Sampled);
	{
		TOptional<FSpanActivation> FirstActivation;
		TOptional<FSpanActivation> SecondActivation;
		FirstActivation.Emplace(First);
		SecondActivation.Emplace(Second);

		ResetEnsureState();
		CHECK_ENSURE(FirstActivation.Reset());
		ResetEnsureState();
		CHECK_ENSURE(SecondActivation.Reset());
	}
	// The second activation put back what it replaced, so clear what the misuse left behind.
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), First));
	Private::ExchangeCurrentSpanContext(FSpanContext());
}

TEST_CASE("FScopedSpan - a scoped span that ends out of order is reported", "[OnlineTracing][Activation]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	{
		TOptional<FScopedSpan> Scoped;
		Scoped.Emplace(OnlineTracingTestScope, FSpanName("Activation.OutOfOrder"));
		REQUIRE(Scoped->IsRecording());
		TOptional<FSpanActivation> Inner;
		Inner.Emplace(TestUtils::MakeContext(21, ETraceFlags::Sampled));

		ResetEnsureState();
		CHECK_ENSURE(Scoped.Reset());
		ResetEnsureState();
		CHECK_ENSURE(Inner.Reset());
	}
	Private::ExchangeCurrentSpanContext(FSpanContext());
}

TEST_CASE("FSpanActivation - two activations of one context that end out of order are reported, naming the span", "[OnlineTracing][Activation]")
{
	const FSpanContext Before = TestUtils::MakeContext(24, ETraceFlags::Sampled);
	const FSpanContext Same = TestUtils::MakeContext(25, ETraceFlags::Sampled);
	const FSpanActivation BeforeActivation(Before);
	{
		TOptional<FSpanActivation> Outer;
		TOptional<FSpanActivation> Inner;
		Outer.Emplace(Same);
		Inner.Emplace(Same);

		ResetEnsureState();
		FString Message;
		{
			FEnsureScope Ensures([&Message](const FEnsureHandlerArgs& Args)
			{
				Message = Args.Message;
				return true;
			});
			Outer.Reset();
#if DO_ENSURE
			CHECK(Ensures.GetCount() == 1);
			CHECK(Message.Contains(LexToString(Same.GetSpanId()), ESearchCase::CaseSensitive));
			CHECK(Message.Contains(LexToString(Same.GetTraceId()), ESearchCase::CaseSensitive));
#endif
		}
		// Reported, and still restored: what the outer activation replaced is current again.
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Before));

		ResetEnsureState();
		CHECK_ENSURE(Inner.Reset());
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Same));
	}
}

TEST_CASE("FSpanActivation - an activation ended on another thread changes neither thread's context, and is reported in builds with ensures", "[OnlineTracing][Activation]")
{
	const FSpanContext Here = TestUtils::MakeContext(26, ETraceFlags::Sampled);
	const FSpanContext There = TestUtils::MakeContext(27, ETraceFlags::None);
	TOptional<FSpanActivation> HereActivation;
	HereActivation.Emplace(Here);

	int32 NumEnsuresThere = 0;
	bool bThereStillCurrent = false;
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	TestUtils::RunOnOtherThread([&HereActivation, &There, &NumEnsuresThere, &bThereStillCurrent]()
	{
		const FSpanActivation ThereActivation(There);
		{
			// The ensure handler is per thread, so this thread counts the ensures it raises.
			ResetEnsureState();
			FEnsureScope Ensures;
			HereActivation.Reset();
			NumEnsuresThere = Ensures.GetCount();
		}
		bThereStillCurrent = TestUtils::IsSameContext(GetCurrentSpanContext(), There);
	});

	CHECK(NumEnsuresThere == (DO_ENSURE ? 1 : 0));
	CHECK(bThereStillCurrent);
	// The misused activation's context stays current on the thread that made it; clear what it left behind.
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Here));
	Private::ExchangeCurrentSpanContext(FSpanContext());
	Private::ResetActivationDepthForTest();
}

TEST_CASE("FSpanActivation - nested activations that end in order report nothing", "[OnlineTracing][Activation]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	ResetEnsureState();
	FEnsureScope Ensures;
	{
		const FSpanActivation Outer(TestUtils::MakeContext(22, ETraceFlags::Sampled));
		const FSpanActivation Inner(FSpanContext{});
		const FScopedSpan Scoped(OnlineTracingTestScope, "Activation.InOrder");
		REQUIRE(Scoped.IsRecording());
		const FSpanActivation InsideScoped(Scoped);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Scoped.GetContext()));
	}
	CHECK(Ensures.GetCount() == 0);
	CHECK_FALSE(GetCurrentSpanContext().IsValid());
}

TEST_CASE("FSpanActivation - an activation on another thread does not leak into this one", "[OnlineTracing][Activation]")
{
	const FSpanContext Here = TestUtils::MakeContext(15, ETraceFlags::Sampled);
	const FSpanContext There = TestUtils::MakeContext(16, ETraceFlags::None);
	const FSpanActivation Activation(Here);

	bool bOtherStartedEmpty = false;
	bool bOtherSawItsOwn = false;
	bool bOtherRestored = false;
	TestUtils::RunOnOtherThread([&There, &bOtherStartedEmpty, &bOtherSawItsOwn, &bOtherRestored]()
	{
		bOtherStartedEmpty = !GetCurrentSpanContext().IsValid();
		{
			const FSpanActivation OtherActivation(There);
			bOtherSawItsOwn = TestUtils::IsSameContext(GetCurrentSpanContext(), There);
		}
		bOtherRestored = !GetCurrentSpanContext().IsValid();
	});

	CHECK(bOtherStartedEmpty);
	CHECK(bOtherSawItsOwn);
	CHECK(bOtherRestored);
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Here));
}

TEST_CASE("FSpanActivation - a captured context continues the trace on another thread", "[OnlineTracing][Activation]")
{
	const FSpanContext Parent = TestUtils::MakeContext(17, ETraceFlags::Sampled);
	FSpanContext ChildOnWorker;
	TestUtils::RunOnOtherThread([Parent, &ChildOnWorker]()
	{
		const FSpanActivation Activation(Parent);
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Activation.Worker");
		ChildOnWorker = Child.GetContext();
	});
	CHECK(TestUtils::IsSameContext(ChildOnWorker, Parent));
}

#if UE_AUTORTFM
TEST_CASE("FSpanActivation - a thread's first activation, made in a transaction, commits with it", "[OnlineTracing][Activation][AutoRTFM]")
{
	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		SKIP("AutoRTFM's runtime is off, so a transaction runs open and can neither abort nor retry.");
	}
	const FSpanContext Context = TestUtils::MakeContext(28, ETraceFlags::Sampled);
	AutoRTFM::ETransactionResult Result = AutoRTFM::ETransactionResult::AbortedByRequest;
	bool bRestored = false;
	// A new thread, so its first activation takes the thread's token inside the transaction.
	TestUtils::RunOnOtherThread([&Context, &Result, &bRestored]()
	{
		Result = AutoRTFM::Transact([&Context]()
		{
			const FSpanActivation Activation(Context);
		});
		bRestored = !GetCurrentSpanContext().IsValid();
	});
	CHECK(Result == AutoRTFM::ETransactionResult::Committed);
	CHECK(bRestored);
}
#endif

} // UE::Online::Trace
