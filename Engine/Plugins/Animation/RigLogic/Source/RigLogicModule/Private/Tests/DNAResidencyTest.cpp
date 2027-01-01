// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"

#include "DNA.h"
#include "DNAReader.h"
#include "DNAUtils.h"
#include "RigResidency.h"
#include "RigResidency.h"
#include "SharedRigRuntimeContext.h"
#include "SkeletalMeshEngineData.h"

// Editor-loaded (eager) assets are never evicted, so these assert on request bookkeeping and
// snapshot identity rather than ResidencyState.

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyClaimCopyDoesNotStealDemand,
	"RigLogic.Residency.ClaimCopyDoesNotStealDemand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyHandleReleaseIsPerOwner,
	"RigLogic.Residency.HandleReleaseIsPerOwner",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyInvalidAndEmptyRequestsAreNoOps,
	"RigLogic.Residency.InvalidAndEmptyRequestsAreNoOps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyClaimSurvivesReinitialize,
	"RigLogic.Residency.ClaimSurvivesReinitialize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyEagerAssetIsNeverEvicted,
	"RigLogic.Residency.EagerAssetIsNeverEvicted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNAResidencyMappingLivesOnSnapshot,
	"RigLogic.Residency.MappingLivesOnSnapshot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace
{
	FString GetTestDNAFilePath()
	{
		return FPaths::Combine(FPaths::EnginePluginsDir(), TEXT("Animation"), TEXT("RigLogic"),
			TEXT("Content"), TEXT("Test"), TEXT("DNA"), TEXT("rl_unit_behavior_test.dna"));
	}

	UDNA* MakeTestDNA()
	{
		UDNA* DNA = NewObject<UDNA>(GetTransientPackage(), NAME_None, RF_Transient);
		if (!DNA->Init(GetTestDNAFilePath(), FDNAConfig()))
		{
			return nullptr;
		}
		return DNA;
	}

	USkeleton* BuildSkeletonForDNA(const IDNAReader& DNAReader)
	{
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		FReferenceSkeletonModifier Modifier(Skeleton);
		const uint16 JointCount = DNAReader.GetJointCount();
		for (uint16 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
		{
			const FString JointName = DNAReader.GetJointName(JointIndex);
			const uint16 ParentIndex = DNAReader.GetJointParentIndex(JointIndex);
			int32 ParentBoneIndex = INDEX_NONE;
			if (ParentIndex != JointIndex)
			{
				ParentBoneIndex = Modifier.FindBoneIndex(FName(*DNAReader.GetJointName(ParentIndex)));
			}
			Modifier.Add(FMeshBoneInfo(FName(*JointName), JointName, ParentBoneIndex), FTransform::Identity);
		}
		return Skeleton;
	}
}

bool FDNAResidencyClaimCopyDoesNotStealDemand::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}
	TestEqual(TEXT("no requests before any claim"), DNA->GetResidency().GetRequestCount(), 0);

	FRigResidencyClaim First;
	First.Update(DNA);
	TestTrue(TEXT("first claim valid"), First.IsValid());
	TestEqual(TEXT("one request after first claim"), DNA->GetResidency().GetRequestCount(), 1);

	FRigResidencyClaim Copy = First;
	TestFalse(TEXT("copy starts empty"), Copy.IsValid());
	TestEqual(TEXT("copy did not add a request"), DNA->GetResidency().GetRequestCount(), 1);

	Copy.Reset();
	TestTrue(TEXT("resetting the empty copy leaves the original held"), First.IsValid());
	TestEqual(TEXT("resetting the empty copy did not remove the original's request"), DNA->GetResidency().GetRequestCount(), 1);

	// Idempotent: re-updating with the same asset must not stack a second row.
	First.Update(DNA);
	TestEqual(TEXT("re-update does not stack"), DNA->GetResidency().GetRequestCount(), 1);

	FRigResidencyClaim Moved = MoveTemp(First);
	TestTrue(TEXT("move transfers demand"), Moved.IsValid());
	TestFalse(TEXT("moved-from is empty"), First.IsValid());
	TestEqual(TEXT("move did not change request count"), DNA->GetResidency().GetRequestCount(), 1);

	Moved.Reset();
	TestEqual(TEXT("all demand released"), DNA->GetResidency().GetRequestCount(), 0);
	return true;
}

bool FDNAResidencyHandleReleaseIsPerOwner::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}

	const FRigResidencyHandle A = DNA->GetResidency().Request(FRigResidencyRequest::All());
	const FRigResidencyHandle B = DNA->GetResidency().Request(FRigResidencyRequest::All());
	TestTrue(TEXT("handles valid and distinct"), A.IsValid() && B.IsValid() && A != B);
	TestEqual(TEXT("two requests"), DNA->GetResidency().GetRequestCount(), 2);
	TestTrue(TEXT("A held"), DNA->GetResidency().IsHandleHeld(A));
	TestTrue(TEXT("B held"), DNA->GetResidency().IsHandleHeld(B));

	DNA->GetResidency().Release(A);
	TestEqual(TEXT("releasing A leaves exactly one request"), DNA->GetResidency().GetRequestCount(), 1);
	TestFalse(TEXT("A no longer held"), DNA->GetResidency().IsHandleHeld(A));
	TestTrue(TEXT("B still held after A released"), DNA->GetResidency().IsHandleHeld(B));

	// Double release of the same handle must not touch B.
	DNA->GetResidency().Release(A);
	TestEqual(TEXT("double release of A is a no-op"), DNA->GetResidency().GetRequestCount(), 1);
	TestTrue(TEXT("B still held after double release of A"), DNA->GetResidency().IsHandleHeld(B));

	DNA->GetResidency().Release(B);
	TestEqual(TEXT("all released"), DNA->GetResidency().GetRequestCount(), 0);
	return true;
}

bool FDNAResidencyInvalidAndEmptyRequestsAreNoOps::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}

	const FRigResidencyHandle A = DNA->GetResidency().Request(FRigResidencyRequest::All());
	TestEqual(TEXT("one request"), DNA->GetResidency().GetRequestCount(), 1);

	// An empty window has no identity and must never drop someone else's row.
	const FRigResidencyHandle Empty = DNA->GetResidency().Request(FRigResidencyRequest::None());
	TestFalse(TEXT("empty request returns invalid handle"), Empty.IsValid());
	TestEqual(TEXT("empty request did not add or remove"), DNA->GetResidency().GetRequestCount(), 1);
	TestTrue(TEXT("A untouched by empty request"), DNA->GetResidency().IsHandleHeld(A));

	// Releasing the invalid sentinel must be ignored.
	DNA->GetResidency().Release(FRigResidencyHandle{});
	TestEqual(TEXT("invalid handle release is a no-op"), DNA->GetResidency().GetRequestCount(), 1);
	TestTrue(TEXT("A untouched by invalid release"), DNA->GetResidency().IsHandleHeld(A));

	// A handle that was never issued must be ignored too.
	FRigResidencyHandle Bogus = A;
	Bogus.Id = A.Id + 12345;
	DNA->GetResidency().Release(Bogus);
	TestEqual(TEXT("unknown handle release is a no-op"), DNA->GetResidency().GetRequestCount(), 1);

	DNA->GetResidency().Release(A);
	TestEqual(TEXT("cleaned up"), DNA->GetResidency().GetRequestCount(), 0);
	return true;
}

bool FDNAResidencyClaimSurvivesReinitialize::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}

	FRigResidencyClaim Claim;
	Claim.Update(DNA);
	TestEqual(TEXT("one request"), DNA->GetResidency().GetRequestCount(), 1);

	// Rebuilding the runtime (SetDNAReader -> Invalidate + Initialize) must not orphan live claims.
	TSharedPtr<FSharedRigRuntimeContext> Before = DNA->GetRigRuntimeContext();
	if (!TestTrue(TEXT("context before reinit"), Before.IsValid()))
	{
		return false;
	}
	DNA->SetDNAReader(Before->DNAReader, EDNACopyPolicy::Alias, ERigLogicInitPolicy::Initialize);

	TestEqual(TEXT("request survived reinitialize"), DNA->GetResidency().GetRequestCount(), 1);
	TestTrue(TEXT("claim still valid after reinitialize"), Claim.IsValid());

	// And Update after the reinit remains idempotent (no duplicate row, no re-request storm).
	Claim.Update(DNA);
	TestEqual(TEXT("still exactly one request"), DNA->GetResidency().GetRequestCount(), 1);

	Claim.Reset();
	TestEqual(TEXT("released"), DNA->GetResidency().GetRequestCount(), 0);
	return true;
}

bool FDNAResidencyEagerAssetIsNeverEvicted::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}

	TSharedPtr<FSharedRigRuntimeContext> Context = DNA->GetRigRuntimeContext();
	if (!TestTrue(TEXT("eager asset has a context"), Context.IsValid()))
	{
		return false;
	}

	// Request then release via the destructor, and separately via an explicit immediate release.
	// An editor-loaded asset has no bulk to restore from, so neither may touch the runtime.
	{
		FRigResidencyClaim Claim;
		Claim.Update(DNA);
		TestEqual(TEXT("one request"), DNA->GetResidency().GetRequestCount(), 1);
	}
	TestEqual(TEXT("claim dtor released"), DNA->GetResidency().GetRequestCount(), 0);
	TestTrue(TEXT("eager runtime still resident after dtor release"), DNA->GetRigRuntimeContext() == Context);

	{
		FRigResidencyClaim Claim;
		Claim.Update(DNA);
		Claim.Reset(/*bImmediate=*/true);
	}
	TestEqual(TEXT("immediate release removed the row"), DNA->GetResidency().GetRequestCount(), 0);
	TestTrue(TEXT("eager runtime still resident after immediate release"), DNA->GetRigRuntimeContext() == Context);
	TestEqual(TEXT("state still Loaded"), DNA->GetResidency().GetState(), ERigResidencyState::Loaded);

	// Polling the (non-existent) deadline must not evict either.
	DNA->GetResidency().EvictIfDue();
	TestTrue(TEXT("eager runtime still resident after poll"), DNA->GetRigRuntimeContext() == Context);
	return true;
}

bool FDNAResidencyMappingLivesOnSnapshot::RunTest(const FString& Parameters)
{
	UDNA* DNA = MakeTestDNA();
	if (!TestNotNull(TEXT("DNA"), DNA))
	{
		return false;
	}

	TSharedPtr<FSharedRigRuntimeContext> FirstContext = DNA->GetRigRuntimeContext();
	if (!TestTrue(TEXT("eager context"), FirstContext.IsValid()))
	{
		return false;
	}

	USkeleton* Skeleton = BuildSkeletonForDNA(*FirstContext->DNAReader);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	Mesh->SetRefSkeleton(Skeleton->GetReferenceSkeleton());

	TSharedPtr<FDNAIndexMapping> MappingA = DNA->GetDNAIndexMapping(Skeleton, Mesh);
	TSharedPtr<FDNAIndexMapping> MappingB = FirstContext->GetOrCreateIndexMapping(Skeleton, Mesh);
	TestTrue(TEXT("mapping from UDNA"), MappingA.IsValid());
	TestTrue(TEXT("same mapping on snapshot"), MappingA == MappingB);

	DNA->SetDNAReader(FirstContext->DNAReader, EDNACopyPolicy::Alias, ERigLogicInitPolicy::Initialize);
	TSharedPtr<FSharedRigRuntimeContext> SecondContext = DNA->GetRigRuntimeContext();
	TestTrue(TEXT("rebuilt context"), SecondContext.IsValid());
	TestTrue(TEXT("new snapshot"), SecondContext != FirstContext);

	TSharedPtr<FDNAIndexMapping> MappingAfter = DNA->GetDNAIndexMapping(Skeleton, Mesh);
	TestTrue(TEXT("new snapshot has its own mapping"), MappingAfter.IsValid());
	TestTrue(TEXT("old mapping not reused"), MappingAfter != MappingA);
	return true;
}

#endif
