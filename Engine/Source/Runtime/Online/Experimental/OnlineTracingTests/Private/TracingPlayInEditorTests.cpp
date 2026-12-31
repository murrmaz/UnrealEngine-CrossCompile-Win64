// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/Count.h"
#include "CoreTypes.h"
#include "HAL/PlatformProcess.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <type_traits>

// The play-in-editor instance: in the context's padding, read at a root on the game thread, inherited by local
// children, carried by the record and the snapshot, -1 outside the editor; and the net modes the integration names.

namespace UE::Online::Trace
{

static_assert(sizeof(FSpanContext) == 32);
static_assert(alignof(FSpanContext) == 16);
static_assert(std::has_unique_object_representations_v<FSpanContext>);

namespace
{
	/** Instance 3 on any thread, so only the provider's game-thread check tells them apart. */
	int32 ReadInstanceThree()
	{
		return 3;
	}
}

TEST_CASE("PlayInEditor - the context holds the instance in its padding, -1 by default, set only on a local context and compared by equality", "[OnlineTracing][PlayInEditor][Context]")
{
	const FSpanContext Local = TestUtils::MakeContext(81, ETraceFlags::Sampled, ESpanContextOrigin::Local);
	CHECK(Local.GetPlayInEditorId() == -1);
	CHECK(FSpanContext().GetPlayInEditorId() == -1);
	const FSpanContext WithInstance = Private::FSpanAccess::WithPlayInEditorId(Local, 2);
	CHECK(WithInstance.GetPlayInEditorId() == 2);
	CHECK(WithInstance != Local);
	CHECK(WithInstance.GetTraceId() == Local.GetTraceId());
	const FSpanContext Remote = TestUtils::MakeContext(82, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	CHECK(Private::FSpanAccess::WithPlayInEditorId(Remote, 2).GetPlayInEditorId() == -1);
	CHECK(Private::FSpanAccess::WithPlayInEditorId(FSpanContext(), 2).GetPlayInEditorId() == -1);
}

TEST_CASE("PlayInEditor - a root on the game thread reads the injected instance, a child on another thread inherits it, and the snapshot carries it", "[OnlineTracing][PlayInEditor][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	REQUIRE(IsInGameThread());
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.bReadPlayInEditorId = true;
		Config.GetPlayInEditorId = &ReadInstanceThree;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "PlayInEditor.Root", { .Parent = FSpanParent::Root() });
	REQUIRE(Root.IsRecording());
	CHECK(Root.GetContext().GetPlayInEditorId() == 3);
	CHECK(Provider.RequireSlot(Root.GetContext()).PlayInEditorId == 3);
	const FSpanContext RootContext = Root.GetContext();
	int16 ChildInstance = 0;
	int16 OtherRootInstance = 0;
	FSpanContext ChildContext;
	FSpanContext OtherRootContext;
	TestUtils::RunOnOtherThread([&RootContext, &ChildInstance, &OtherRootInstance, &ChildContext, &OtherRootContext]()
	{
		FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "PlayInEditor.Child", { .Parent = RootContext });
		ChildInstance = Child.GetContext().GetPlayInEditorId();
		ChildContext = Child.GetContext();
		// Off the game thread a root has no instance, whatever the reader says.
		FOwnedSpan OtherRoot = StartSpan(OnlineTracingTestScope, "PlayInEditor.OtherRoot", { .Parent = FSpanParent::Root() });
		OtherRootInstance = OtherRoot.GetContext().GetPlayInEditorId();
		OtherRootContext = OtherRoot.GetContext();
	});
	CHECK(ChildInstance == 3);
	CHECK(OtherRootInstance == -1);
	struct FInstanceSink final : ISpanSnapshotSink
	{
		struct FReceived
		{
			FTraceId TraceId;
			FSpanId SpanId;
			int16 Instance = -1;
		};

		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Received.Add({ Snapshot.TraceId, Snapshot.SpanId, Snapshot.PlayInEditorId });
			}
		}

		/** -2 for a span it never received. By both ids: a span id is unique only within its trace. */
		int16 Find(const FSpanContext& Context) const
		{
			const FReceived* const Found = Received.FindByPredicate([&Context](const FReceived& Entry)
			{
				return Entry.TraceId == Context.GetTraceId() && Entry.SpanId == Context.GetSpanId();
			});
			return Found ? Found->Instance : int16(-2);
		}

		TArray<FReceived> Received;
	} Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Root.End();
	Provider.Pump();
	CHECK(Sink.Received.Num() == 3);
	// The root and its child carry the instance; the span outside it carries none.
	CHECK(Sink.Find(RootContext) == 3);
	CHECK(Sink.Find(ChildContext) == 3);
	CHECK(Sink.Find(OtherRootContext) == -1);
}

TEST_CASE("PlayInEditor - with the reader off, as outside editor builds by default, every instance is -1", "[OnlineTracing][PlayInEditor]")
{
#if !WITH_EDITOR
	CHECK_FALSE(FTracingProviderConfig().bReadPlayInEditorId);
#endif
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.bReadPlayInEditorId = false;
		Config.GetPlayInEditorId = &ReadInstanceThree;
	});
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "PlayInEditor.Off", { .Parent = FSpanParent::Root() });
	REQUIRE(Root.IsRecording());
	CHECK(Root.GetContext().GetPlayInEditorId() == -1);
	CHECK(Provider.RequireSlot(Root.GetContext()).PlayInEditorId == -1);
	Root.End();
}

TEST_CASE("PlayInEditor - net modes are stored per instance, replaced, cut to 16 bytes, at most 16 instances, with no provider refused", "[OnlineTracing][PlayInEditor][Integration]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingNetModeName Name;
	CHECK_FALSE(Provider.FindPlayInEditorNetMode(0, Name));
	CHECK(Install.Installer.SetPlayInEditorNetMode(0, ANSITEXTVIEW("ListenServer")));
	CHECK(Install.Installer.SetPlayInEditorNetMode(1, ANSITEXTVIEW("Client")));
	REQUIRE(Provider.FindPlayInEditorNetMode(1, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("Client"));
	CHECK(Install.Installer.SetPlayInEditorNetMode(1, ANSITEXTVIEW("AVeryLongNetModeNameIndeed")));
	REQUIRE(Provider.FindPlayInEditorNetMode(1, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("AVeryLongNetMode"));
	for (int32 Instance = 2; Instance < 16; ++Instance)
	{
		CHECK(Install.Installer.SetPlayInEditorNetMode(Instance, ANSITEXTVIEW("Client")));
	}
	CHECK(Warnings.GetLines().IsEmpty());
	CHECK_FALSE(Install.Installer.SetPlayInEditorNetMode(16, ANSITEXTVIEW("Client")));
	CHECK_FALSE(Install.Installer.SetPlayInEditorNetMode(-1, ANSITEXTVIEW("Client")));
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK_FALSE(Provider.FindPlayInEditorNetMode(16, Name));
	Install.Installer.Shutdown();
	CHECK_FALSE(Install.Installer.SetPlayInEditorNetMode(0, ANSITEXTVIEW("Client")));
	CHECK(Warnings.GetLines().Num() == 2);
}

TEST_CASE("PlayInEditor - a sink copies the net mode table once per drain and reads the copy, which later changes do not reach", "[OnlineTracing][PlayInEditor][Integration]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingNetModeTable Table;
	Provider.CopyPlayInEditorNetModes(Table);
	CHECK(Table.GetNum() == 0);
	CHECK(Install.Installer.SetPlayInEditorNetMode(0, ANSITEXTVIEW("ListenServer")));
	CHECK(Install.Installer.SetPlayInEditorNetMode(3, ANSITEXTVIEW("Client")));
	Provider.CopyPlayInEditorNetModes(Table);
	CHECK(Table.GetNum() == 2);
	FTracingNetModeName Name;
	REQUIRE(Table.Find(3, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("Client"));
	REQUIRE(Table.Find(0, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("ListenServer"));
	CHECK_FALSE(Table.Find(1, Name));
	CHECK_FALSE(Table.Find(-1, Name));
	// A copy: an instance reassigned after it was made shows only in the next drain's copy.
	CHECK(Install.Installer.SetPlayInEditorNetMode(3, ANSITEXTVIEW("Server")));
	REQUIRE(Table.Find(3, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("Client"));
	Provider.CopyPlayInEditorNetModes(Table);
	REQUIRE(Table.Find(3, Name));
	CHECK(Name.ToView() == ANSITEXTVIEW("Server"));
}
} // UE::Online::Trace
