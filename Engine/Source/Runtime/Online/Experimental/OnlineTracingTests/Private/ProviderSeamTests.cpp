// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Concepts/SameAs.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "ContractFactories.h"
#include "FakeTraceProvider.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanActivation.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "Tests/CheckScope.h"
#include "Tests/EnsureScope.h"

#include <atomic>

namespace UE::Online::Trace
{

namespace
{
	constinit FTraceScope LateScope("OnlineTracing.Late");

	/** Calls back into the scope registry from inside a registry callback, which the registry refuses. */
	class FReentrantProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			RefreshTraceScopes();
			return false;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(Request.Parent);
		}
	};

	constinit FTraceScope RegisteredFromCallbackScope("OnlineTracing.RegisteredFromCallback");

	/** Registers a scope from inside ShouldEnableScope, which the registry refuses. */
	class FRegisteringProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			if (!LateRegistration.IsSet())
			{
				LateRegistration.Emplace(RegisteredFromCallbackScope);
			}
			return true;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(Request.Parent);
		}

		/** The registration made during the callback, which the registry refused. */
		mutable TOptional<Private::FTraceScopeRegistration> LateRegistration;
	};

	int32 CountListed(const FTraceScope& Wanted)
	{
		int32 Count = 0;
		ForEachTraceScope([&Wanted, &Count](const FTraceScope& Scope)
		{
			Count += &Scope == &Wanted ? 1 : 0;
		});
		return Count;
	}

	/** Answers every start with a handle the seam must report: recorded without a context, or with the parent's own context. */
	class FMisbehavingProvider final : public ITraceProvider, public ISpanRecorder
	{
	public:
		enum class EMode : uint8
		{
			RecordedWithoutContext,
			ParentsOwnContext,
		};

		explicit FMisbehavingProvider(const EMode InMode)
			: Mode(InMode)
		{
		}

		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return true;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			switch (Mode)
			{
			case EMode::RecordedWithoutContext:
				return MakeSpanHandle(FSpanContext(), *this, FSpanRecordId());
			case EMode::ParentsOwnContext:
			default:
				return MakeSpanHandle(Request.Parent);
			}
		}

		virtual bool IsRecording(const FSpanRecordId Id) const override
		{
			return false;
		}

		virtual void SetStatus(const FSpanRecordId Id, const ESpanStatus Status, const FAnsiStringView ErrorCode) override
		{
		}

		virtual void End(const FSpanRecordId Id) override
		{
		}

	private:
		// Private, as ISpanRecorder requires, so only the write path reaches them.
		virtual void SetAttribute(const FSpanRecordId Id, const FSpanAttribute& Attribute) override
		{
		}

		virtual void AddEvent(const FSpanRecordId Id, const FSpanName Name, const TConstArrayView<FSpanAttribute> Attributes) override
		{
		}

		EMode Mode;
	};

	/** Answers every start with a context in a trace of its own, breaking the parent's trace. */
	class FTraceBreakingProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return true;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(TestUtils::MakeContext(99, ETraceFlags::Sampled));
		}
	};

	/** Answers every start with a handle that records nothing and carries no context. */
	class FContextlessProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return true;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(FSpanContext());
		}
	};

	/** Makes a recorded handle with any record id, so a test can give one outside the recorder contract. */
	class FHandleMaker final : public ITraceProvider
	{
	public:
		static FSpanHandle Make(ISpanRecorder& Recorder, const FSpanRecordId Id)
		{
			return MakeSpanHandle(TestUtils::MakeContext(41, ETraceFlags::Sampled), Recorder, Id);
		}

		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return false;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return FSpanHandle();
		}
	};

	/** Enables only the test scope, from the moment it is installed, and counts the spans that reach it. */
	class FCountingProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return &Scope == &OnlineTracingTestScope;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			NumStarted.fetch_add(1, std::memory_order_relaxed);
			return MakeSpanHandle(TestUtils::MakeContext(40, ETraceFlags::None));
		}

		std::atomic<int32> NumStarted = 0;
	};

	/** Declares its write overrides public, which reopens them through its own type: the control for the checks below. */
	class FPublicWritesRecorder final : public ISpanRecorder
	{
	public:
		virtual bool IsRecording(const FSpanRecordId Id) const override
		{
			return false;
		}

		virtual void SetAttribute(const FSpanRecordId Id, const FSpanAttribute& Attribute) override
		{
		}

		virtual void AddEvent(const FSpanRecordId Id, const FSpanName Name, const TConstArrayView<FSpanAttribute> Attributes) override
		{
		}

		virtual void SetStatus(const FSpanRecordId Id, const ESpanStatus Status, const FAnsiStringView ErrorCode) override
		{
		}

		virtual void End(const FSpanRecordId Id) override
		{
		}
	};

	// Only the write path calls a recorder's SetAttribute and AddEvent, so a named FSpanAttribute built from a temporary
	// string cannot reach a recorder in a later statement, through the interface or through a test recorder's own type.
	static_assert(!Contract::CSetAttributeCallableOutsideWritePath<ISpanRecorder>);
	static_assert(!Contract::CAddEventCallableOutsideWritePath<ISpanRecorder>);
	static_assert(!Contract::CSetAttributeCallableOutsideWritePath<Test::FFakeTraceProvider>);
	static_assert(!Contract::CAddEventCallableOutsideWritePath<Test::FFakeTraceProvider>);
	static_assert(!Contract::CSetAttributeCallableOutsideWritePath<FMisbehavingProvider>);
	static_assert(!Contract::CAddEventCallableOutsideWritePath<FMisbehavingProvider>);
	static_assert(Contract::CRecorderWritesArePrivate<Test::FFakeTraceProvider> && Contract::CRecorderWritesArePrivate<FMisbehavingProvider>);
	static_assert(Contract::CSetAttributeCallableOutsideWritePath<FPublicWritesRecorder> && Contract::CAddEventCallableOutsideWritePath<FPublicWritesRecorder>);
	static_assert(!Contract::CRecorderWritesArePrivate<FPublicWritesRecorder>);

	/** Has no write calls to reach, but is no recorder: the control for the check that a recorder derives from ISpanRecorder. */
	struct FNotARecorder
	{
	};

	static_assert(!Contract::CSetAttributeCallableOutsideWritePath<FNotARecorder> && !Contract::CAddEventCallableOutsideWritePath<FNotARecorder>);
	static_assert(!Contract::CRecorderWritesArePrivate<FNotARecorder> && !Contract::CRecorderWritesArePrivate<FCountingProvider>);

	// Only a provider can make a span handle, so only a handle a provider made can reach a recorder.
	template <typename ProviderType>
	concept CUnrecordedHandleCanBeMade = requires(const FSpanContext& Context) { ProviderType::MakeSpanHandle(Context); };
	template <typename ProviderType>
	concept CRecordedHandleCanBeMade = requires(const FSpanContext& Context, ISpanRecorder& Recorder) { ProviderType::MakeSpanHandle(Context, Recorder, FSpanRecordId()); };

	/** Asks from inside a provider whether both kinds of handle can be made there: the control for the checks below. */
	class FHandleMakingProvider final : public ITraceProvider
	{
	public:
		template <typename ProviderType, typename RecorderType>
		static constexpr bool bCanMakeHandles = requires(const FSpanContext& Context, RecorderType& Recorder)
		{
			{ ProviderType::MakeSpanHandle(Context) } -> UE::CSameAs<FSpanHandle>;
			{ ProviderType::MakeSpanHandle(Context, Recorder, FSpanRecordId()) } -> UE::CSameAs<FSpanHandle>;
		};

		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return false;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(Request.Parent);
		}
	};

	// A provider may hand out a recorder that is not itself a provider, such as one whose write overrides are public.
	static_assert(FHandleMakingProvider::bCanMakeHandles<ITraceProvider, ISpanRecorder>);
	static_assert(FHandleMakingProvider::bCanMakeHandles<FHandleMakingProvider, FPublicWritesRecorder>);
	static_assert(!CUnrecordedHandleCanBeMade<ITraceProvider> && !CRecordedHandleCanBeMade<ITraceProvider>);
	static_assert(!CUnrecordedHandleCanBeMade<FHandleMakingProvider> && !CRecordedHandleCanBeMade<FHandleMakingProvider>);
	static_assert(!CUnrecordedHandleCanBeMade<Test::FFakeTraceProvider> && !CRecordedHandleCanBeMade<Test::FFakeTraceProvider>);

	/** Its unrecorded MakeSpanHandle returns a context, not a handle: the control for the first return type check. */
	struct FMakesContextNotHandle
	{
		static FSpanContext MakeSpanHandle(const FSpanContext& Context);
		static FSpanHandle MakeSpanHandle(const FSpanContext& Context, ISpanRecorder& Recorder, FSpanRecordId Id);
	};

	/** Its recorded MakeSpanHandle returns a reference to a handle: the control for the second, which takes no conversion. */
	struct FMakesHandleReference
	{
		static FSpanHandle MakeSpanHandle(const FSpanContext& Context);
		static const FSpanHandle& MakeSpanHandle(const FSpanContext& Context, ISpanRecorder& Recorder, FSpanRecordId Id);
	};

	static_assert(!FHandleMakingProvider::bCanMakeHandles<FMakesContextNotHandle, ISpanRecorder>);
	static_assert(!FHandleMakingProvider::bCanMakeHandles<FMakesHandleReference, ISpanRecorder>);
}

TEST_CASE("Provider seam - installing returns the previous provider and removing restores it", "[OnlineTracing][Provider]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	{
		Test::FFakeTraceProvider Outer;
		CHECK(Outer.GetPreviousProvider() == nullptr);
		CHECK(GetTraceProvider() == &Outer);
		{
			Test::FFakeTraceProvider Inner;
			CHECK(Inner.GetPreviousProvider() == &Outer);
			CHECK(GetTraceProvider() == &Inner);
		}
		CHECK(GetTraceProvider() == &Outer);
	}
	CHECK(GetTraceProvider() == nullptr);
}

TEST_CASE("Provider seam - TrySetTraceProvider installs only when no provider is installed", "[OnlineTracing][Provider]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	FCountingProvider First;
	FCountingProvider Second;
	CHECK(TrySetTraceProvider(&First));
	CHECK(GetTraceProvider() == &First);
	CHECK(OnlineTracingTestScope.IsEnabled());
	{
		// Refused even where it is the one installed, and no scope is asked again.
		Test::FFakeTraceProvider EnablesNone;
		CHECK_FALSE(TrySetTraceProvider(&Second));
		CHECK(GetTraceProvider() == &EnablesNone);
		CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	}
	CHECK_FALSE(TrySetTraceProvider(&First));
	CHECK(SetTraceProvider(nullptr) == &First);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK(TrySetTraceProvider(&Second));
	CHECK(SetTraceProvider(nullptr) == &Second);
}

TEST_CASE("Provider seam - of several threads that call TrySetTraceProvider at once, one installs", "[OnlineTracing][Provider][Threads]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 4;
	constexpr int32 NumRounds = 50;
	for (int32 Round = 0; Round < NumRounds; ++Round)
	{
		FCountingProvider Providers[NumThreads];
		std::atomic<int32> NumInstalled = 0;
		std::atomic<ITraceProvider*> Winner = nullptr;
		TestUtils::FStartBarrier Barrier(NumThreads);
		{
			TArray<TestUtils::FJoinedThread> Threads;
			for (FCountingProvider& Provider : Providers)
			{
				Threads.Emplace([&Provider, &NumInstalled, &Winner, &Barrier]()
				{
					Barrier.Arrive();
					if (TrySetTraceProvider(&Provider))
					{
						NumInstalled.fetch_add(1);
						Winner.store(&Provider);
					}
				});
			}
			for (TestUtils::FJoinedThread& Thread : Threads)
			{
				Thread.Join();
			}
		}
		ITraceProvider* const Installed = SetTraceProvider(nullptr);
		REQUIRE(Barrier.AllArrived());
		REQUIRE(NumInstalled.load() == 1);
		REQUIRE(Installed == Winner.load());
	}
}

TEST_CASE("Provider seam - scopes are enabled only as the installed provider decides", "[OnlineTracing][Provider]")
{
	REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());
	{
		Test::FFakeTraceProvider Provider;
		CHECK_FALSE(OnlineTracingTestScope.IsEnabled());

		Provider.EnableScope(OnlineTracingTestScope);
		CHECK(OnlineTracingTestScope.IsEnabled());
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());

		{
			Test::FFakeTraceProvider Replacement;
			CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
		}
		CHECK(OnlineTracingTestScope.IsEnabled());
	}
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Provider seam - a scope listed while a provider is installed is enabled as it decides", "[OnlineTracing][Provider]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(LateScope);
	CHECK_FALSE(LateScope.IsEnabled());
	{
		const Private::FTraceScopeRegistration Registration(LateScope);
		CHECK(LateScope.IsEnabled());

		int32 NumFound = 0;
		ForEachTraceScope([&NumFound](const FTraceScope& Scope)
		{
			NumFound += &Scope == &LateScope ? 1 : 0;
		});
		CHECK(NumFound == 1);
	}
	CHECK_FALSE(LateScope.IsEnabled());

	int32 NumFoundAfter = 0;
	ForEachTraceScope([&NumFoundAfter](const FTraceScope& Scope)
	{
		NumFoundAfter += &Scope == &LateScope ? 1 : 0;
	});
	CHECK(NumFoundAfter == 0);
}

TEST_CASE("Provider seam - a span started once its scope reads enabled reaches the first provider, installed on another thread: a smoke test that cannot detect a missing fence", "[OnlineTracing][Provider]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}

	// Only weakly ordered hardware could start such a span without the provider; strongly ordered hardware never does.
	constexpr int32 NumInstalls = 16;
	FCountingProvider Provider;
	int32 NumReachedProvider = 0;
	for (int32 Install = 0; Install < NumInstalls; ++Install)
	{
		REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());
		TestUtils::FJoinedThread Installer([&Provider]()
		{
			SetTraceProvider(&Provider);
		});
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (!OnlineTracingTestScope.IsEnabled() && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		const bool bEnabledInTime = OnlineTracingTestScope.IsEnabled();
		{
			const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.FirstInstall", { .Parent = FSpanParent::Root() });
			NumReachedProvider += Span.GetContext().IsValid() ? 1 : 0;
		}
		Installer.Join();
		SetTraceProvider(nullptr);
		// Stops at the first install that never enabled the scope, rather than waiting MaxWait for each of the others.
		REQUIRE(bEnabledInTime);
	}
	CHECK(NumReachedProvider == NumInstalls);
	CHECK(Provider.NumStarted.load(std::memory_order_relaxed) == NumInstalls);
}

TEST_CASE("Provider seam - a start request carries the scope, name, kind and resolved parent", "[OnlineTracing][Provider]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	SECTION("The current span, a literal name and the default kind.")
	{
		const FSpanContext Current = TestUtils::MakeContext(1, ETraceFlags::Sampled);
		const FSpanActivation Activation(Current);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Current");

		REQUIRE(Provider.GetNumStarted() == 1);
		const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
		CHECK(Started.ScopeName.Equals(TEXT("OnlineTracing.Test"), ESearchCase::CaseSensitive));
		CHECK(Started.Name.Equals(TEXT("Seam.Current"), ESearchCase::CaseSensitive));
		CHECK(Started.Kind == ESpanKind::Internal);
		CHECK(TestUtils::IsSameContext(Started.Parent, Current));
		CHECK(TestUtils::IsSameContext(Span.GetContext(), Started.Context));
	}

	SECTION("An explicit remote parent and a kind.")
	{
		const FSpanContext Remote = TestUtils::MakeContext(2, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Named", { .Kind = ESpanKind::Server, .Parent = Remote });

		REQUIRE(Provider.GetNumStarted() == 1);
		const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
		CHECK(Started.Name.Equals(TEXT("Seam.Named"), ESearchCase::CaseSensitive));
		CHECK(Started.Kind == ESpanKind::Server);
		CHECK(TestUtils::IsSameContext(Started.Parent, Remote));
	}

	SECTION("Root() hides the current span.")
	{
		const FSpanActivation Activation(TestUtils::MakeContext(3, ETraceFlags::Sampled));
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Root", { .Parent = FSpanParent::Root() });

		REQUIRE(Provider.GetNumStarted() == 1);
		CHECK_FALSE(Provider.GetStarted(0).Parent.IsValid());
	}

	SECTION("A disabled scope never reaches the provider.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(4, ETraceFlags::Sampled);
		const FOwnedSpan Span = StartSpan(OnlineTracingOtherTestScope, "Seam.Disabled", { .Parent = Parent });
		CHECK(Provider.GetNumStarted() == 0);
		CHECK(TestUtils::IsSameContext(Span.GetContext(), Parent));
	}
}

TEST_CASE("Provider seam - a recording scoped span is current until it leaves scope, then ends", "[OnlineTracing][Provider]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	const FSpanContext Outer = TestUtils::MakeContext(5, ETraceFlags::Sampled);
	const FSpanActivation Activation(Outer);
	{
		const FScopedSpan Span(OnlineTracingTestScope, "Seam.Scoped", ESpanKind::Client);
		CHECK(Span.IsRecording());
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Span.GetContext()));
		CHECK(TestUtils::IsSameContext(Span.GetHandle().GetContext(), Span.GetContext()));

		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Seam.ScopedChild");
		REQUIRE(Provider.GetNumStarted() == 2);
		CHECK(TestUtils::IsSameContext(Provider.GetStarted(1).Parent, Span.GetContext()));
		CHECK(Provider.GetStarted(0).Kind == ESpanKind::Client);
	}
	CHECK(Provider.GetStarted(0).bEnded);
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
}

} // UE::Online::Trace

namespace UE::Online::Trace
{

TEST_CASE("Provider seam - a provider callback that calls back into the registry is refused", "[OnlineTracing][Provider][Threads]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	FReentrantProvider Reentrant;
	{
		TOptional<Test::FScopedProviderInstall> Install;
		// On another thread, so a callback that waits on the lock its caller holds stops the run instead of hanging.
		int32 NumEnsures = 0;
		const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
		TestUtils::RunOnOtherThread([&Install, &Reentrant, &NumEnsures]()
		{
			ResetEnsureState();
			FEnsureScope Ensures;
			Install.Emplace(Reentrant);
			NumEnsures = Ensures.GetCount();
		});
		CHECK(NumEnsures == (DO_ENSURE ? 1 : 0));
		CHECK(GetTraceProvider() == &Reentrant);
		CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	}
	CHECK(GetTraceProvider() == nullptr);

	// The registry still works once the callback has returned.
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	CHECK(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Provider seam - a scope visitor that installs a provider is refused and changes nothing", "[OnlineTracing][Provider]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	int32 NumVisited = 0;
	ITraceProvider* Returned = nullptr;
	const auto Visitor = [&NumVisited, &Returned](const FTraceScope& Scope)
	{
		if (NumVisited++ == 0)
		{
			Returned = SetTraceProvider(nullptr);
		}
	};
	ResetEnsureState();
	CHECK_ENSURE(ForEachTraceScope(Visitor));

	CHECK(NumVisited > 1);
	CHECK(Returned == &Provider);
	CHECK(GetTraceProvider() == &Provider);
	CHECK(OnlineTracingTestScope.IsEnabled());

	// Refused before the installed provider is looked at, since the lock is held.
	NumVisited = 0;
	bool bTryReturned = true;
	const auto TryVisitor = [&NumVisited, &bTryReturned](const FTraceScope& Scope)
	{
		if (NumVisited++ == 0)
		{
			bTryReturned = TrySetTraceProvider(nullptr);
		}
	};
	ResetEnsureState();
	CHECK_ENSURE(ForEachTraceScope(TryVisitor));
	CHECK(NumVisited > 1);
	CHECK_FALSE(bTryReturned);
	CHECK(GetTraceProvider() == &Provider);
}

TEST_CASE("Provider seam - a scope visitor that lists scopes again is refused", "[OnlineTracing][Provider][Threads]")
{
	// Without the refusal the inner call would wait on the lock the outer call holds.
	int32 NumVisited = 0;
	int32 NumInner = 0;
	const auto Visitor = [&NumVisited, &NumInner](const FTraceScope& Scope)
	{
		if (NumVisited++ == 0)
		{
			ForEachTraceScope([&NumInner](const FTraceScope& InnerScope)
			{
				++NumInner;
			});
		}
	};
	// On another thread, so a regression that waits on that lock stops the run instead of hanging it.
	int32 NumEnsures = 0;
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	TestUtils::RunOnOtherThread([&Visitor, &NumEnsures]()
	{
		ResetEnsureState();
		FEnsureScope Ensures;
		ForEachTraceScope(Visitor);
		NumEnsures = Ensures.GetCount();
	});
	CHECK(NumEnsures == (DO_ENSURE ? 1 : 0));

	CHECK(NumVisited > 1);
	CHECK(NumInner == 0);
	CHECK(CountListed(OnlineTracingTestScope) == 1);
}

TEST_CASE("Provider seam - a scope registered from a provider callback is refused and stays unlisted", "[OnlineTracing][Provider]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	REQUIRE(GetTraceProvider() == nullptr);
	FRegisteringProvider Registering;
	{
		TOptional<Test::FScopedProviderInstall> Install;
		ResetEnsureState();
		CHECK_ENSURE(Install.Emplace(Registering));
		REQUIRE(Registering.LateRegistration.IsSet());
		CHECK(CountListed(RegisteredFromCallbackScope) == 0);
		CHECK_FALSE(RegisteredFromCallbackScope.IsEnabled());
		// The scopes that were listed are enabled as the provider decided.
		CHECK(OnlineTracingTestScope.IsEnabled());
	}
	// The refused registration owns nothing, so destroying it changes nothing.
	Registering.LateRegistration.Reset();
	CHECK(CountListed(RegisteredFromCallbackScope) == 0);
	CHECK(CountListed(OnlineTracingTestScope) == 1);
}

TEST_CASE("Provider seam - a provider whose span leaves the parent's trace is reported", "[OnlineTracing][Provider]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FTraceBreakingProvider Breaking;
	const Test::FScopedProviderInstall Install(Breaking);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	const FSpanContext Parent = TestUtils::MakeContext(23, ETraceFlags::Sampled);
	ResetEnsureState();
	CHECK_ENSURE(StartSpan(OnlineTracingTestScope, "Seam.Broken", { .Parent = Parent }));

	// A root may start any trace.
	ResetEnsureState();
	FEnsureScope Ensures;
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Seam.Root", { .Parent = FSpanParent::Root() });
	CHECK(Ensures.GetCount() == 0);
	CHECK(Root.IsValid());
}

TEST_CASE("Provider seam - a recorded span without a context is reported", "[OnlineTracing][Provider]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FMisbehavingProvider Misbehaving(FMisbehavingProvider::EMode::RecordedWithoutContext);
	const Test::FScopedProviderInstall Install(Misbehaving);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	ResetEnsureState();
	CHECK_ENSURE(StartSpan(OnlineTracingTestScope, "Seam.NoContext", { .Parent = FSpanParent::Root() }));
}

TEST_CASE("Provider seam - an unrecorded span without a context, at a root, is not reported", "[OnlineTracing][Provider]")
{
	FContextlessProvider Contextless;
	const Test::FScopedProviderInstall Install(Contextless);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	ResetEnsureState();
	FEnsureScope Ensures;
	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Contextless", { .Parent = FSpanParent::Root() });
	CHECK(Ensures.GetCount() == 0);
	CHECK_FALSE(Span.IsValid());
	CHECK_FALSE(Span.IsRecording());
}

TEST_CASE("Provider seam - an unrecorded span without a context, under a valid parent, is reported", "[OnlineTracing][Provider]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FContextlessProvider Contextless;
	const Test::FScopedProviderInstall Install(Contextless);
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	const FSpanContext Parent = TestUtils::MakeContext(23, ETraceFlags::Sampled);

	ResetEnsureState();
	CHECK_ENSURE(StartSpan(OnlineTracingTestScope, "Seam.ContextlessUnderParent", { .Parent = Parent }));
}

TEST_CASE("Provider seam - a record id's index fits 16 bits and its generation 48, each a checked error otherwise, so its packed form tells every live span apart", "[OnlineTracing][Provider]")
{
	FMisbehavingProvider Recorder(FMisbehavingProvider::EMode::RecordedWithoutContext);
	const FSpanRecordId Highest{ FSpanRecordId::MaxIndex, FSpanRecordId::MaxGeneration };
	const FSpanHandle Handle = FHandleMaker::Make(Recorder, Highest);
	CHECK(Handle.IsValid());
	const FSpanRecordId Unpacked = Private::FSpanAccess::UnpackRecordId(Private::FSpanAccess::PackRecordId(Highest));
	CHECK(Unpacked.Index == Highest.Index);
	CHECK(Unpacked.Generation == Highest.Generation);
	// The first index past the bound and the next generation of index 0 would share a packed value.
	CHECK(Private::FSpanAccess::PackRecordId(FSpanRecordId{ 0, 1 }) != Private::FSpanAccess::PackRecordId(FSpanRecordId{ FSpanRecordId::MaxIndex, 0 }));
	REQUIRE_CHECK(FHandleMaker::Make(Recorder, FSpanRecordId{ FSpanRecordId::MaxIndex + 1, 0 }));
	// A wider generation would unpack as another, so a transaction's abort could not end the span.
	REQUIRE_CHECK(FHandleMaker::Make(Recorder, FSpanRecordId{ 0, FSpanRecordId::MaxGeneration + 1 }));
}

TEST_CASE("Provider seam - a scope still read enabled after its provider went passes the parent through", "[OnlineTracing][Provider]")
{
	// The seam's own fallback for a provider removed after the scope was read enabled, reached directly, as no
	// single-threaded case can reach it through StartSpan.
	REQUIRE(GetTraceProvider() == nullptr);
	const FSpanContext Parent = TestUtils::MakeContext(3, ETraceFlags::Sampled);
	const FSpanHandle Handle = Private::StartSpanInProvider(OnlineTracingTestScope, "Seam.NoProvider", ESpanKind::Internal, Parent);
	CHECK_FALSE(Handle.IsRecording());
	CHECK(TestUtils::IsSameContext(Handle.GetContext(), Parent));
}

TEST_CASE("Provider seam - a span given its parent's span id is reported, naming the scope and the span", "[OnlineTracing][Provider]")
{
#if DO_ENSURE
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FMisbehavingProvider Misbehaving(FMisbehavingProvider::EMode::ParentsOwnContext);
	const Test::FScopedProviderInstall Install(Misbehaving);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	const FSpanContext Parent = TestUtils::MakeContext(28, ETraceFlags::Sampled);
	ResetEnsureState();
	FString Message;
	FEnsureScope Ensures([&Message](const FEnsureHandlerArgs& Args)
	{
		Message = Args.Message;
		return true;
	});
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.ParentsId", { .Parent = Parent });
	}
	CHECK(Ensures.GetCount() == 1);
	CHECK(Message.Contains(TEXT("OnlineTracing.Test"), ESearchCase::CaseSensitive));
	CHECK(Message.Contains(TEXT("Seam.ParentsId"), ESearchCase::CaseSensitive));
#else
	SKIP("Only builds with ensures report what a provider returned.");
#endif
}

TEST_CASE("Fake provider - a fake made after 255 others still gives a child its own span id", "[OnlineTracing][StandIn]")
{
	Test::FFakeTraceProvider Outer;
	Outer.EnableScope(OnlineTracingTestScope);
	FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Seam.LongLivedParent");
	REQUIRE(Parent.IsRecording());
	// Enough fakes come and go that a one-byte instance number would come round to the outer fake's again.
	for (int32 Index = 0; Index < 255; ++Index)
	{
		const Test::FFakeTraceProvider Passing;
	}
	{
		Test::FFakeTraceProvider Inner;
		Inner.EnableScope(OnlineTracingTestScope);
		ResetEnsureState();
		FEnsureScope Ensures;
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Seam.LateChild", { .Parent = Parent });
		CHECK(Ensures.GetCount() == 0);
		CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetContext().GetSpanId());
	}
	Parent.End();
}

TEST_CASE("Fake provider - enables scopes by name, not by address", "[OnlineTracing][StandIn]")
{
	Test::FFakeTraceProvider Provider;
	{
		FTraceScope Gone("OnlineTracing.ByName");
		const Private::FTraceScopeRegistration Registration(Gone);
		Provider.EnableScope(Gone);
		CHECK(Gone.IsEnabled());
	}
	// A later scope with that name is enabled and one with another name is not, wherever either one lives.
	FTraceScope SameName("OnlineTracing.ByName");
	FTraceScope OtherName("OnlineTracing.NotByName");
	const Private::FTraceScopeRegistration SameNameRegistration(SameName);
	const Private::FTraceScopeRegistration OtherNameRegistration(OtherName);
	CHECK(SameName.IsEnabled());
	CHECK_FALSE(OtherName.IsEnabled());
}

TEST_CASE("Fake provider - tells close double values apart", "[OnlineTracing][StandIn]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Doubles");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 1.0000001);
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 1.0000002);
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 0.5);
	}
	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	REQUIRE(Started.Writes.Num() == 3);
	CHECK_FALSE(Started.Writes[0].Equals(Started.Writes[1], ESearchCase::CaseSensitive));
	CHECK(Started.Writes[2].Equals(TEXT("attr test.ratio=0.5"), ESearchCase::CaseSensitive));
}

TEST_CASE("Fake provider - counts calls for spans it never started and refuses to go with any", "[OnlineTracing][StandIn]")
{
	TOptional<Test::FFakeTraceProvider> Fake;
	Fake.Emplace();
	{
		// Scoped, so no handle to the fake outlives it.
		const FSpanHandle Stranger = Fake->MakeHandleToUnstartedSpan(TestUtils::MakeContext(29, ETraceFlags::Sampled), FSpanRecordId{ 7, 1 });
		CHECK_FALSE(Stranger.IsRecording());
		Stranger.End();
	}
	CHECK(Fake->GetNumUnknownIdCalls() == 2);
	REQUIRE_CHECK(Fake.Reset());
	CHECK(GetTraceProvider() == nullptr);
}

TEST_CASE("Fake provider - gives every span its own id, under a nested fake too, and names its events", "[OnlineTracing][StandIn]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	SECTION("Many spans from one fake.")
	{
		constexpr int32 NumSpans = 300;
		TSet<FString> SpanIds;
		for (int32 Index = 0; Index < NumSpans; ++Index)
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Seam.Many");
			REQUIRE(Span.IsValid());
			SpanIds.Add(LexToString(Span.GetContext().GetSpanId()));
			UE_ONLINE_TRACE_ADD_EVENT(Span, "Seam.NamedEvent");
		}
		CHECK(SpanIds.Num() == NumSpans);
		REQUIRE(Provider.GetNumStarted() == NumSpans);
		const Test::FFakeTraceProvider::FStartedSpan Last = Provider.GetStarted(NumSpans - 1);
		REQUIRE(Last.Writes.Num() == 1);
		CHECK(Last.Writes[0].Equals(TEXT("event Seam.NamedEvent"), ESearchCase::CaseSensitive));
	}

	SECTION("A child from a nested fake, under the outer fake's span.")
	{
		FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Seam.OuterParent");
		REQUIRE(Parent.IsRecording());
		{
			Test::FFakeTraceProvider Inner;
			Inner.EnableScope(OnlineTracingTestScope);
			ResetEnsureState();
			FEnsureScope Ensures;
			const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Seam.InnerChild", { .Parent = Parent });
			CHECK(Ensures.GetCount() == 0);
			CHECK(Child.GetContext().GetTraceId() == Parent.GetContext().GetTraceId());
			CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetContext().GetSpanId());
		}
		Parent.End();
	}
}

} // UE::Online::Trace
