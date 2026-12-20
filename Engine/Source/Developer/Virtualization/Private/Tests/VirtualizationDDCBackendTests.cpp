// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "Async/Async.h"
#include "Compression/CompressedBuffer.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheInterface.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataValue.h"
#include "IVirtualizationBackend.h"
#include "Memory/SharedBuffer.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreMisc.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "VirtualizationDDCBackend.h"
#include "Virtualization/VirtualizationSystem.h"

namespace UE::Virtualization
{

namespace
{

/** An in-memory graph, so that the tests need no Zen server and no network. */
const TCHAR* const MemoryGraphEntry = TEXT(", Bucket=\"VATest\", Graph=\"(VATestMemory=(Type=Memory))\"");

/** Uses the global cache but only its local stores, so that the tests never write test payloads to shared storage. */
const TCHAR* const GlobalLocalOnlyEntry = TEXT(", Bucket=\"VATest\", RemoteStorage=False");

IVirtualizationBackend& AsBase(FDDCBackend& Backend)
{
	return Backend;
}

/** Returns a payload that no other test run has pushed, so that it cannot already be in a cache. */
FCompressedBuffer MakeUniquePayload()
{
	const FGuid Guid = FGuid::NewGuid();
	return FCompressedBuffer::Compress(FSharedBuffer::Clone(&Guid, sizeof(Guid)));
}

bool PushPayload(FDDCBackend& Backend, const FCompressedBuffer& Payload)
{
	FPushRequest Request(Payload.GetRawHash(), Payload, FString(TEXT("VirtualizationDDCBackendTests")));
	const bool bResult = AsBase(Backend).PushData(MakeArrayView(&Request, 1), IVirtualizationBackend::EPushFlags::Force);
	return bResult && Request.GetResult().WasPushed();
}

bool PullPayload(FDDCBackend& Backend, const FCompressedBuffer& Payload)
{
	FPullRequest Request(Payload.GetRawHash());
	FText Errors;
	AsBase(Backend).PullData(MakeArrayView(&Request, 1), IVirtualizationBackend::EPullFlags::None, Errors);
	return Request.IsSuccess() && Request.GetPayload().GetRawHash() == Payload.GetRawHash();
}

/** Returns true if the payload is in the local stores of the global cache. */
bool IsInGlobalCache(const FCompressedBuffer& Payload)
{
	FDDCBackend GlobalBackend(TEXT("Project"), TEXT("VATestGlobal"), TEXT("VATestGlobal"));
	AsBase(GlobalBackend).Initialize(GlobalLocalOnlyEntry);
	return AsBase(GlobalBackend).DoesPayloadExist(Payload.GetRawHash());
}

/**
 * Returns true if the global cache stores a value when it may only use its local stores.
 * Build machines can run with no local store (UE-LocalDataCachePath=None), and then a push through the global cache
 * with RemoteStorage=False has nowhere to go. The value is put directly, so that a broken push in FDDCBackend still fails the tests.
 */
bool CanStoreInGlobalLocalCache()
{
	const FCompressedBuffer Payload = MakeUniquePayload();

	UE::DerivedData::FCacheKey Key;
	Key.Bucket = UE::DerivedData::FCacheBucket(TEXTVIEW("VATest"));
	Key.Hash = Payload.GetRawHash();

	bool bStored = false;
	UE::DerivedData::FRequestOwner Owner(UE::DerivedData::EPriority::Blocking);
	UE::DerivedData::GetCache().PutValue({ {{TEXT("VirtualizationDDCBackendTests")}, Key, UE::DerivedData::FValue(Payload), UE::DerivedData::ECachePolicy::Local} }, Owner,
		[&bStored](UE::DerivedData::FCachePutValueResponse&& Response)
		{
			bStored = Response.Status == UE::DerivedData::EStatus::Ok;
		});
	Owner.Wait();

	return bStored;
}

/** Returns true if the test can push payloads through the global cache, and says why not when it cannot. */
bool CanPushToGlobalCache(FAutomationTestBase& Test)
{
	if (CanStoreInGlobalLocalCache())
	{
		return true;
	}

	Test.AddInfo(TEXT("Skipped the push checks through the global cache because none of its local stores accepts a put."));
	return false;
}

/** Returns true, and says why, when -VADDCGraph= is already on the command line. It would override every graph the test sets. */
bool IsGraphSetOnCommandLine(FAutomationTestBase& Test)
{
	FString GraphNameOrConfig;
	if (FParse::Value(FCommandLine::Get(), TEXT("-VADDCGraph="), GraphNameOrConfig, /*bShouldStopOnSeparator*/ false))
	{
		Test.AddInfo(TEXT("Skipped because -VADDCGraph= is set on the command line and overrides the graphs this test sets."));
		return true;
	}

	return false;
}

/** Appends a value to the command line and restores the original command line when it goes out of scope. */
class FScopedCommandLineAppend
{
public:
	explicit FScopedCommandLineAppend(const TCHAR* Value)
		: OriginalCommandLine(FCommandLine::Get())
	{
		FCommandLine::Set(*FString::Printf(TEXT("%s %s"), *OriginalCommandLine, Value));
	}

	~FScopedCommandLineAppend()
	{
		FCommandLine::Set(*OriginalCommandLine);
	}

private:
	FString OriginalCommandLine;
};

} // namespace

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphNotSetTest, "System.Virtualization.DDCBackend.Graph.NotSet",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphNotSetTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
	TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(GlobalLocalOnlyEntry));
	TestFalse(TEXT("No dedicated cache without Graph="), Backend.HasDedicatedCache());

	if (CanPushToGlobalCache(*this))
	{
		const FCompressedBuffer Payload = MakeUniquePayload();
		TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
		TestTrue(TEXT("Payload is in the global cache"), IsInGlobalCache(Payload));
		TestTrue(TEXT("Pull"), PullPayload(Backend, Payload));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphSharedTest, "System.Virtualization.DDCBackend.Graph.SharedWithGlobal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphSharedTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	const FString GlobalGraphName = GetDerivedDataCacheRef().GetGraphName();
	if (GlobalGraphName.StartsWith(TEXT("(")))
	{
		AddInfo(TEXT("The global graph is an inline config, which is never shared, so there is nothing to test"));
		return true;
	}

	const bool bCanPushToGlobalCache = CanPushToGlobalCache(*this);

	for (const FString& GraphName : { GlobalGraphName, GlobalGraphName.ToLower(), GlobalGraphName.ToUpper() })
	{
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, Graph=%s"), GlobalLocalOnlyEntry, *GraphName);
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
		TestFalse(*FString::Printf(TEXT("Graph=%s shares the global cache"), *GraphName), Backend.HasDedicatedCache());

		if (bCanPushToGlobalCache)
		{
			const FCompressedBuffer Payload = MakeUniquePayload();
			TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
			TestTrue(TEXT("Payload is in the global cache"), IsInGlobalCache(Payload));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphInlineTest, "System.Virtualization.DDCBackend.Graph.InlineConfig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphInlineTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
	TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(MemoryGraphEntry));
	TestTrue(TEXT("Inline graph creates a dedicated cache"), Backend.HasDedicatedCache());

	const FCompressedBuffer Payload = MakeUniquePayload();
	TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
	TestTrue(TEXT("Payload exists in the dedicated cache"), AsBase(Backend).DoesPayloadExist(Payload.GetRawHash()));
	TestTrue(TEXT("Pull uses the dedicated cache"), PullPayload(Backend, Payload));
	TestFalse(TEXT("Payload is not in the global cache"), IsInGlobalCache(Payload));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphFallbackTest, "System.Virtualization.DDCBackend.Graph.Fallback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphFallbackTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	{
		// Expected message patterns are regular expressions, so the brackets are escaped.
		AddExpectedMessage(TEXT("is not in \\[DerivedDataCacheGraphs\\]"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, Graph=VATestGraphThatDoesNotExist"), GlobalLocalOnlyEntry);
		TestTrue(TEXT("Initialize does not fail for an unknown graph"), AsBase(Backend).Initialize(Entry));
		TestFalse(TEXT("Unknown graph falls back to the global cache"), Backend.HasDedicatedCache());

		if (CanPushToGlobalCache(*this))
		{
			const FCompressedBuffer Payload = MakeUniquePayload();
			TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
			TestTrue(TEXT("Payload is in the global cache"), IsInGlobalCache(Payload));
		}
	}

	{
		AddExpectedMessage(TEXT("Unknown type 'VATestNoSuchType'"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		AddExpectedMessage(TEXT("Failed to create at least one cache store"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		AddExpectedMessage(TEXT("failed to create, falling back to the global DDC cache"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, Graph=\"(VATestBroken=(Type=VATestNoSuchType))\""), GlobalLocalOnlyEntry);
		TestTrue(TEXT("Initialize does not fail for a graph with no usable store"), AsBase(Backend).Initialize(Entry));
		TestFalse(TEXT("Graph with no usable store falls back to the global cache"), Backend.HasDedicatedCache());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphOffMainThreadTest, "System.Virtualization.DDCBackend.Graph.OffMainThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphOffMainThreadTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	AddExpectedMessage(TEXT("was not initialized on the main thread"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);

	FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
	TFuture<bool> Result = Async(EAsyncExecution::Thread, [&Backend]()
	{
		return AsBase(Backend).Initialize(MemoryGraphEntry);
	});

	TestTrue(TEXT("Initialize off the main thread does not fail"), Result.Get());
	TestFalse(TEXT("No dedicated cache is created off the main thread"), Backend.HasDedicatedCache());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphPolicyTest, "System.Virtualization.DDCBackend.Graph.StoragePolicy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphPolicyTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	{
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, RemoteStorage=False"), MemoryGraphEntry);
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
		TestTrue(TEXT("Dedicated cache"), Backend.HasDedicatedCache());

		const FCompressedBuffer Payload = MakeUniquePayload();
		TestTrue(TEXT("Push to the local memory store"), PushPayload(Backend, Payload));
		TestTrue(TEXT("Payload exists with local storage allowed"), AsBase(Backend).DoesPayloadExist(Payload.GetRawHash()));
	}

	{
		// The memory store is a local store, so with local storage disabled the dedicated graph has no store to use.
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, LocalStorage=False"), MemoryGraphEntry);
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
		TestTrue(TEXT("Dedicated cache"), Backend.HasDedicatedCache());

		const FCompressedBuffer Payload = MakeUniquePayload();
		PushPayload(Backend, Payload);
		TestFalse(TEXT("Payload is not stored in a local store with local storage disabled"), AsBase(Backend).DoesPayloadExist(Payload.GetRawHash()));
		TestFalse(TEXT("Payload is not in the global cache"), IsInGlobalCache(Payload));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphCommandLineTest, "System.Virtualization.DDCBackend.Graph.CommandLineOverride",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphCommandLineTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
	{
		FScopedCommandLineAppend CommandLine(TEXT("-VADDCGraph=(VATestMemory=(Type=Memory))"));

		// The ini value names a graph that does not exist, so a dedicated cache can only come from the command line.
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(TEXT(", Bucket=\"VATest\", Graph=VATestGraphThatDoesNotExist")));
		TestTrue(TEXT("Command line graph wins over the ini value"), Backend.HasDedicatedCache());
	}

	// The command line is restored first, otherwise the global cache check would also pick up the override.
	const FCompressedBuffer Payload = MakeUniquePayload();
	TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
	TestTrue(TEXT("Payload is in the dedicated cache"), AsBase(Backend).DoesPayloadExist(Payload.GetRawHash()));
	TestFalse(TEXT("Payload is not in the global cache"), IsInGlobalCache(Payload));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphReuseGlobalTest, "System.Virtualization.DDCBackend.Graph.ReuseGlobalGraphs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphReuseGlobalTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	const FString GlobalGraphName = GetDerivedDataCacheRef().GetGraphName();
	if (GlobalGraphName.StartsWith(TEXT("(")))
	{
		AddInfo(TEXT("The global graph is an inline config, which cannot be in ReuseGlobalGraphs, so there is nothing to test"));
		return true;
	}

	{
		// The list is trimmed and compared case-insensitively, and the global graph does not have to be first.
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, RemoteStorage=False, ReuseGlobalGraphs=\"VATestOtherGraph, %s\""), MemoryGraphEntry, *GlobalGraphName.ToLower());
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
		TestFalse(TEXT("Global graph in ReuseGlobalGraphs shares the global cache"), Backend.HasDedicatedCache());

		if (CanPushToGlobalCache(*this))
		{
			const FCompressedBuffer Payload = MakeUniquePayload();
			TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
			TestTrue(TEXT("Payload is in the global cache"), IsInGlobalCache(Payload));
		}
	}

	{
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		const FString Entry = FString::Printf(TEXT("%s, ReuseGlobalGraphs=\"VATestGraphA,VATestGraphB\""), MemoryGraphEntry);
		TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
		TestTrue(TEXT("Global graph not in ReuseGlobalGraphs creates a dedicated cache"), Backend.HasDedicatedCache());

		const FCompressedBuffer Payload = MakeUniquePayload();
		TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
		TestTrue(TEXT("Payload is in the dedicated cache"), AsBase(Backend).DoesPayloadExist(Payload.GetRawHash()));
		TestFalse(TEXT("Payload is not in the global cache"), IsInGlobalCache(Payload));
	}

	{
		FDDCBackend Backend(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		{
			FScopedCommandLineAppend CommandLine(TEXT("-VADDCGraph=(VATestMemory=(Type=Memory))"));

			const FString Entry = FString::Printf(TEXT(", Bucket=\"VATest\", Graph=VATestGraphThatDoesNotExist, ReuseGlobalGraphs=\"%s\""), *GlobalGraphName);
			TestTrue(TEXT("Initialize"), AsBase(Backend).Initialize(Entry));
			TestTrue(TEXT("Command line graph ignores ReuseGlobalGraphs"), Backend.HasDedicatedCache());
		}

		const FCompressedBuffer Payload = MakeUniquePayload();
		TestTrue(TEXT("Push"), PushPayload(Backend, Payload));
		TestFalse(TEXT("Payload is not in the global cache"), IsInGlobalCache(Payload));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDDCBackendGraphLifetimeTest, "System.Virtualization.DDCBackend.Graph.Lifetime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDDCBackendGraphLifetimeTest::RunTest(const FString& Parameters)
{
	if (IsGraphSetOnCommandLine(*this))
	{
		return true;
	}

	constexpr int32 NumIterations = 25;
	for (int32 Iteration = 0; Iteration < NumIterations; ++Iteration)
	{
		TUniquePtr<FDDCBackend> Backend = MakeUnique<FDDCBackend>(TEXT("Project"), TEXT("VATest"), TEXT("VATest"));
		if (!TestTrue(TEXT("Initialize"), AsBase(*Backend).Initialize(MemoryGraphEntry)) || !TestTrue(TEXT("Dedicated cache"), Backend->HasDedicatedCache()))
		{
			break;
		}

		const FCompressedBuffer Payload = MakeUniquePayload();
		TestTrue(TEXT("Push"), PushPayload(*Backend, Payload));
		TestTrue(TEXT("Pull"), PullPayload(*Backend, Payload));
	}
	return true;
}

} // namespace UE::Virtualization

#endif //WITH_DEV_AUTOMATION_TESTS
