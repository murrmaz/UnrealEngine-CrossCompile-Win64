// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "Compression/CompressedBuffer.h"
#include "CoreGlobals.h"
#include "Features/IModularFeatures.h"
#include "IO/IoHash.h"
#include "Memory/SharedBuffer.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ConfigCacheIni.h"
#include "Templates/Function.h"
#include "Virtualization/VirtualizationSystem.h"
#include "IVirtualizationBackend.h"
#include "VirtualizationManager.h"

namespace UE::Virtualization
{

namespace
{

// What a test backend does, read by its config entry name.
struct FQueryBehaviour
{
	TSet<FIoHash> Held;
	bool bFailExists = false;
	bool bFailConnect = false;
	TMap<FIoHash, FCompressedBuffer> Payloads;
	TMap<FIoHash, int32> PullFailuresLeft; // Pulls of a payload that fail before one succeeds
	TFunction<void()> OnPullFailed;
};

TMap<FString, FQueryBehaviour>& BehaviourTable()
{
	static TMap<FString, FQueryBehaviour> Table;
	return Table;
}

class FQueryTestBackend : public IVirtualizationBackend
{
public:
	FQueryTestBackend(FStringView ConfigName, FStringView DebugName, EOperations Operations)
		: IVirtualizationBackend(ConfigName, DebugName, Operations)
	{
	}

private:
	virtual bool Initialize(const FString& ConfigEntry) override { return true; }

	virtual EConnectionStatus OnConnect() override
	{
		const FQueryBehaviour* Row = BehaviourTable().Find(GetConfigName());
		return Row && !Row->bFailConnect ? EConnectionStatus::Connected : EConnectionStatus::Error;
	}

	virtual bool PushData(TArrayView<FPushRequest> Requests, EPushFlags Flags) override { return false; }
	virtual bool PullData(TArrayView<FPullRequest> Requests, EPullFlags Flags, FText& OutErrors) override
	{
		FQueryBehaviour* Row = BehaviourTable().Find(GetConfigName());
		if (!Row)
		{
			return false;
		}

		bool bFailed = false;
		for (FPullRequest& Request : Requests)
		{
			int32* FailuresLeft = Row->PullFailuresLeft.Find(Request.GetIdentifier());
			if (FailuresLeft && *FailuresLeft > 0)
			{
				--*FailuresLeft;
				bFailed = true;
			}
			else if (const FCompressedBuffer* Payload = Row->Payloads.Find(Request.GetIdentifier()))
			{
				Request.SetPayload(*Payload);
			}
		}

		if (bFailed)
		{
			OutErrors = INVTEXT("Simulated outage");
			if (Row->OnPullFailed)
			{
				Row->OnPullFailed();
			}
		}
		return !bFailed;
	}

	virtual bool DoesPayloadExist(const FIoHash& Id) override
	{
		const FQueryBehaviour* Row = BehaviourTable().Find(GetConfigName());
		return Row && Row->Held.Contains(Id);
	}

	virtual bool DoPayloadsExist(TArrayView<const FIoHash> PayloadIds, TArray<bool>& OutResults) override
	{
		const FQueryBehaviour* Row = BehaviourTable().Find(GetConfigName());
		if (!Row || Row->bFailExists)
		{
			return false;
		}
		return IVirtualizationBackend::DoPayloadsExist(PayloadIds, OutResults);
	}
};

// Stands for Perforce.
class FQueryTestPushPullBackend final : public FQueryTestBackend
{
public:
	FQueryTestPushPullBackend(FStringView ProjectName, FStringView ConfigName, FStringView DebugName)
		: FQueryTestBackend(ConfigName, DebugName, EOperations::Push | EOperations::Pull)
	{
	}
};

// Stands for Lore.
class FQueryTestPullOnlyBackend final : public FQueryTestBackend
{
public:
	FQueryTestPullOnlyBackend(FStringView ProjectName, FStringView ConfigName, FStringView DebugName)
		: FQueryTestBackend(ConfigName, DebugName, EOperations::Pull)
	{
	}
};

UE_REGISTER_VIRTUALIZATION_BACKEND_FACTORY(FQueryTestPushPullBackend, QueryTestPushPull);
UE_REGISTER_VIRTUALIZATION_BACKEND_FACTORY(FQueryTestPullOnlyBackend, QueryTestPullOnly);

struct FBackendRow
{
	FString Name;
	bool bPullOnly = false;
	bool bReadOnly = false;
	TArray<int32> Held; // Indices into the three query ids
	bool bFailExists = false;
	bool bFailConnect = false;
};

struct FQueryCase
{
	TArray<FBackendRow> Persistent;
	TArray<FBackendRow> Cache;
	EStorageType StorageType = EStorageType::Persistent;
	EQueryResult ExpectedResult = EQueryResult::Success;
	TArray<EPayloadStatus> ExpectedStatuses; // Checked only on success
};

FBackendRow PushPull(const TCHAR* Name, TArray<int32> Held)
{
	FBackendRow Row;
	Row.Name = Name;
	Row.Held = MoveTemp(Held);
	return Row;
}

FBackendRow PullOnly(const TCHAR* Name, TArray<int32> Held)
{
	FBackendRow Row = PushPull(Name, MoveTemp(Held));
	Row.bPullOnly = true;
	return Row;
}

FString MakeHierarchy(const TArray<FBackendRow>& Rows)
{
	FString Out = TEXT("(");
	for (int32 Index = 0; Index < Rows.Num(); ++Index)
	{
		Out += FString::Printf(TEXT("%sEntry=%s"), Index ? TEXT(", ") : TEXT(""), *Rows[Index].Name);
	}
	return Out + TEXT(")");
}

// A graph named on the command line replaces the graph of these tests, and the manager then stops the process.
bool IsBackendGraphOnCommandLine(FAutomationTestBase& Test)
{
	FString CmdLineGraph;
	if (FParse::Value(FCommandLine::Get(), TEXT("-VABackendGraph="), CmdLineGraph)
		|| FParse::Value(FCommandLine::Get(), TEXT("-VA-BackendGraph="), CmdLineGraph))
	{
		Test.AddInfo(TEXT("A backend graph is set on the command line, skipping"));
		return true;
	}
	return false;
}

bool RunQueryCase(FAutomationTestBase& Test, const FQueryCase& Case)
{
	if (IsBackendGraphOnCommandLine(Test))
	{
		return true;
	}

	const FIoHash Ids[] = { FIoHash::HashBuffer("query-a", 7), FIoHash::HashBuffer("query-b", 7), FIoHash::HashBuffer("query-c", 7) };

	FConfigFile ConfigFile;
	ConfigFile.SetString(TEXT("Core.VirtualizationModule"), TEXT("BackendGraph"), TEXT("QueryTestGraph"));

	TMap<FString, FQueryBehaviour>& Table = BehaviourTable();
	Table.Reset();

	auto AddHierarchy = [&](const TCHAR* Key, const TArray<FBackendRow>& Rows)
	{
		if (Rows.IsEmpty())
		{
			return;
		}
		ConfigFile.SetString(TEXT("QueryTestGraph"), Key, *MakeHierarchy(Rows));
		for (const FBackendRow& Row : Rows)
		{
			FQueryBehaviour& Behaviour = Table.Add(Row.Name);
			for (int32 Held : Row.Held)
			{
				Behaviour.Held.Add(Ids[Held]);
			}
			Behaviour.bFailExists = Row.bFailExists;
			Behaviour.bFailConnect = Row.bFailConnect;

			ConfigFile.SetString(TEXT("QueryTestGraph"), *Row.Name,
				*FString::Printf(TEXT("(Type=%s%s)"), Row.bPullOnly ? TEXT("QueryTestPullOnly") : TEXT("QueryTestPushPull"),
					Row.bReadOnly ? TEXT(", ReadOnly=true") : TEXT("")));
		}
	};
	AddHierarchy(TEXT("CacheStorageHierarchy"), Case.Cache);
	AddHierarchy(TEXT("PersistentStorageHierarchy"), Case.Persistent);

	bool bPassed = false;
	{
		FVirtualizationManager Manager;
		IVirtualizationSystem& System = Manager;
		System.Initialize(FInitParams(TEXT("Test"), ConfigFile));

		TArray<EPayloadStatus> Statuses;
		const EQueryResult Result = System.QueryPayloadStatuses(Ids, Case.StorageType, Statuses);

		bPassed = Test.TestEqual(TEXT("Query result"), Result, Case.ExpectedResult);
		if (Case.ExpectedResult == EQueryResult::Success)
		{
			bPassed &= Test.TestEqual(TEXT("Status count"), Statuses.Num(), Case.ExpectedStatuses.Num());
			for (int32 Index = 0; Index < Statuses.Num() && Index < Case.ExpectedStatuses.Num(); ++Index)
			{
				bPassed &= Test.TestEqual(*FString::Printf(TEXT("Status %d"), Index), Statuses[Index], Case.ExpectedStatuses[Index]);
			}
		}
	}

	Table.Reset();
	return bPassed;
}

#define QUERY_CASE(CaseName) \
	static FQueryCase Make##CaseName##Case(); \
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(F##CaseName##QueryTest, "System.Virtualization.Manager.Query." #CaseName, \
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter) \
	bool F##CaseName##QueryTest::RunTest(const FString& Parameters) { return RunQueryCase(*this, Make##CaseName##Case()); } \
	static FQueryCase Make##CaseName##Case()

constexpr EPayloadStatus NF = EPayloadStatus::NotFound;
constexpr EPayloadStatus FA = EPayloadStatus::FoundAll;
constexpr EPayloadStatus FP = EPayloadStatus::FoundPartial;

FQueryCase Failure(TArray<FBackendRow> Persistent)
{
	FQueryCase Case;
	Case.Persistent = MoveTemp(Persistent);
	Case.ExpectedResult = EQueryResult::Failure_Unknown;
	return Case;
}

FQueryCase Success(TArray<FBackendRow> Persistent, TArray<EPayloadStatus> Expected)
{
	FQueryCase Case;
	Case.Persistent = MoveTemp(Persistent);
	Case.ExpectedStatuses = MoveTemp(Expected);
	return Case;
}

FBackendRow Failing(FBackendRow Row)
{
	Row.bFailExists = true;
	return Row;
}

FBackendRow Disconnected(FBackendRow Row)
{
	Row.bFailConnect = true;
	return Row;
}

// Cases that fail until pull-only backends are asked.

QUERY_CASE(PullOnlyPresent) { return Success({ PullOnly(TEXT("Pull"), { 0 }) }, { FA, NF, NF }); }

QUERY_CASE(MixedPullOnlyHolds) { return Success({ PushPull(TEXT("Push"), {}), PullOnly(TEXT("Pull"), { 0 }) }, { FP, NF, NF }); }

QUERY_CASE(PushDisconnectedPullHolds)
{
	return Success({ Disconnected(PushPull(TEXT("Push"), { 0 })), PullOnly(TEXT("Pull"), { 0 }) }, { FP, NF, NF });
}

QUERY_CASE(ReadOnlyPersistentCounts)
{
	FBackendRow Row = PushPull(TEXT("Push"), { 0 });
	Row.bReadOnly = true;
	return Success({ Row }, { FA, NF, NF });
}

QUERY_CASE(PullOnlyFailing) { return Failure({ Failing(PullOnly(TEXT("Pull"), { 0 })) }); }

QUERY_CASE(PullOnlyNotConnected) { return Failure({ Disconnected(PullOnly(TEXT("Pull"), { 0 })) }); }

QUERY_CASE(AllPushDisconnected) { return Failure({ Disconnected(PushPull(TEXT("Push"), { 0 })) }); }

// Cases that must keep their result across the change.

QUERY_CASE(PullOnlyMissing) { return Success({ PullOnly(TEXT("Pull"), {}) }, { NF, NF, NF }); }

QUERY_CASE(MixedPullMissing) { return Success({ PushPull(TEXT("Push"), { 0 }), PullOnly(TEXT("Pull"), {}) }, { FA, NF, NF }); }

// A pull-only backend without an answer may hold what the others miss, so a miss is then not reported as NotFound.

QUERY_CASE(MixedPullFailing) { return Failure({ PushPull(TEXT("Push"), { 0 }), Failing(PullOnly(TEXT("Pull"), { 0 })) }); }

QUERY_CASE(MixedPullNotConnected) { return Failure({ PushPull(TEXT("Push"), { 0 }), Disconnected(PullOnly(TEXT("Pull"), { 0 })) }); }

QUERY_CASE(MixedPullFailingAllHeld)
{
	return Success({ PushPull(TEXT("Push"), { 0, 1, 2 }), Failing(PullOnly(TEXT("Pull"), {})) }, { FA, FA, FA });
}

QUERY_CASE(PushOnlyUnchanged) { return Success({ PushPull(TEXT("PushA"), { 0, 1 }), PushPull(TEXT("PushB"), { 0 }) }, { FA, FP, NF }); }

QUERY_CASE(PushFailingAborts) { return Failure({ Failing(PushPull(TEXT("Push"), { 0 })) }); }

QUERY_CASE(EmptyHierarchyUnchanged)
{
	// A cache backend keeps the graph valid; the persistent hierarchy stays empty.
	FQueryCase Case = Success({}, { NF, NF, NF });
	Case.Cache = { PushPull(TEXT("CachePush"), { 0 }) };
	return Case;
}

QUERY_CASE(CacheHierarchyUnaffected)
{
	// A persistent pull-only backend must not show up in a cache query.
	FQueryCase Case = Success({ PullOnly(TEXT("Pull"), { 1 }) }, { FA, NF, NF });
	Case.Cache = { PushPull(TEXT("CachePush"), { 0 }) };
	Case.StorageType = EStorageType::Cache;
	return Case;
}

// A pull that fails a few times then succeeds must log consecutive attempt numbers, even when another pull succeeds in between.
bool RunPullRetryCase(FAutomationTestBase& Test, bool bOtherPullSucceedsBetweenAttempts)
{
	if (IsBackendGraphOnCommandLine(Test))
	{
		return true;
	}

	constexpr int32 FailedAttempts = 3;
	constexpr int32 RetryCount = 5;

	const FCompressedBuffer Retried = FCompressedBuffer::Compress(FSharedBuffer::Clone("retry-a", 7));
	const FCompressedBuffer Other = FCompressedBuffer::Compress(FSharedBuffer::Clone("retry-b", 7));

	FConfigFile ConfigFile;
	ConfigFile.SetString(TEXT("Core.VirtualizationModule"), TEXT("BackendGraph"), TEXT("QueryTestGraph"));
	// An unattended process and an interactive editor under FUnattendedScriptScope read different settings.
	for (const TCHAR* Key : { TEXT("UnattendedRetryCount"), TEXT("UnattendedScriptRetryCount") })
	{
		ConfigFile.SetString(TEXT("Core.VirtualizationModule"), Key, *LexToString(RetryCount));
	}
	for (const TCHAR* Key : { TEXT("UnattendedRetryTimer"), TEXT("UnattendedScriptRetryTimer") })
	{
		ConfigFile.SetString(TEXT("Core.VirtualizationModule"), Key, TEXT("0"));
	}
	ConfigFile.SetString(TEXT("QueryTestGraph"), TEXT("PersistentStorageHierarchy"), TEXT("(Entry=Pull)"));
	ConfigFile.SetString(TEXT("QueryTestGraph"), TEXT("Pull"), TEXT("(Type=QueryTestPullOnly)"));

	TMap<FString, FQueryBehaviour>& Table = BehaviourTable();
	Table.Reset();
	FQueryBehaviour& Behaviour = Table.Add(TEXT("Pull"));
	Behaviour.Payloads.Add(Retried.GetRawHash(), Retried);
	Behaviour.Payloads.Add(Other.GetRawHash(), Other);
	Behaviour.PullFailuresLeft.Add(Retried.GetRawHash(), FailedAttempts);

	for (int32 Attempt = 0; Attempt < FailedAttempts; ++Attempt)
	{
		Test.AddExpectedMessagePlain(FString::Printf(TEXT("Failed to pull from any backend on attempt (%d/%d)"), Attempt, RetryCount),
			ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	}
	Test.AddExpectedMessagePlain(TEXT("Failed to pull payload"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, FailedAttempts);

	bool bPassed = false;
	{
		UE::FUnattendedScriptScope NoPrompt;

		FVirtualizationManager Manager;
		IVirtualizationSystem& System = Manager;
		System.Initialize(FInitParams(TEXT("Test"), ConfigFile));

		if (bOtherPullSucceedsBetweenAttempts)
		{
			Behaviour.OnPullFailed = [SystemPtr = &System, OtherId = Other.GetRawHash()]() { SystemPtr->PullData(OtherId); };
		}

		bPassed = Test.TestEqual(TEXT("Pulled payload"), System.PullData(Retried.GetRawHash()).GetRawHash(), Retried.GetRawHash());
		Behaviour.OnPullFailed = nullptr;
	}

	Table.Reset();
	return bPassed;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPullRetryOtherPullSucceedsTest, "System.Virtualization.Manager.PullRetry.OtherPullSucceeds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPullRetryOtherPullSucceedsTest::RunTest(const FString& Parameters) { return RunPullRetryCase(*this, true); }

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPullRetryUninterruptedTest, "System.Virtualization.Manager.PullRetry.Uninterrupted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPullRetryUninterruptedTest::RunTest(const FString& Parameters) { return RunPullRetryCase(*this, false); }

} // namespace

} // namespace UE::Virtualization

#endif // WITH_DEV_AUTOMATION_TESTS
