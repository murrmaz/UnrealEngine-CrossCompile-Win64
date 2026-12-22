// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "DNA3ImageExtension.h"
#include "DNA3Module.h"
#include "RL5AnimInstance.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Residency.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "AssetCompilingManager.h"
#include "Async/TaskGraphInterfaces.h"
#include "Components/SkeletalMeshComponent.h"
#include "Delegates/IDelegateInstance.h"
#include "Engine/Engine.h"
#include "HAL/PlatformProcess.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Tasks/Task.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <initializer_list>

namespace UE::RL5Module::ClaimsTests
{
	using namespace UE::RL5Module::Tests;

	// The fixture's mesh carrying its asset, of a rig of NumLODs LODs, attached here with no rig taken ahead, so no residency
	// of it stands yet.
	static bool BuildMeshWithNoRigAhead(FAutomationTestBase& Test, FAnimNodeFixture& Fixture, uint32 NumLODs = 1u)
	{
		if (!Fixture.BuildMesh(Test, false, NumLODs))
		{
			return false;
		}
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
		UserData->DNA3Asset = Fixture.Asset.Get();
		Fixture.Mesh->AddAssetUserData(UserData);
		return true;
	}

	// BuildMeshWithNoRigAhead, and the native host's component on the mesh.
	static bool BuildWithNoRigAhead(FAutomationTestBase& Test, FAnimNodeFixture& Fixture)
	{
		if (!BuildMeshWithNoRigAhead(Test, Fixture))
		{
			return false;
		}
		Fixture.BuildComponent(URL5AnimInstance::StaticClass());
		return true;
	}

	// A character of two LODs on a streamed image whose reads the test holds, its rig made standing from LOD 1 - LOD 1 reported by the
	// test, as a node at mesh LOD 1 would - and its mesh's mapping, names compared as a component's first bind asks it,
	// published on it: a component at mesh LOD 0 binds to that rig and its report launches the arrival of LOD 0.
	struct FArrivalFixture
	{
		bool Build(FAutomationTestBase& Test, URL5SharedRigs& Rigs, double NowSeconds)
		{
			if (!BuildMeshWithNoRigAhead(Test, Character, 2u))
			{
				return false;
			}
			const TArray<uint8> Bytes(Character.Rig.Image->GetBytes());
			Streamed.Reset(MakeHeldAsset(Character.Rig.Image.ToSharedRef(), Bytes, Held));
			if (!Test.TestTrue(TEXT("a streamed asset of two LODs"), Streamed.IsValid()))
			{
				return false;
			}
			Character.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
			Residency = Rigs.GetResidency(*Streamed);
			if (!Test.TestTrue(TEXT("its residency"), Residency.IsValid()))
			{
				return false;
			}
			bool bAsked = false;
			for (int32 Frame = 0; Frame < 8 && !IsStandingFromLOD(1u, bAsked); ++Frame)
			{
				Residency->KeepAlive(FRL5MeshLOD{1}, nullptr, Character.Mesh.Get());
				if (const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig; Rig.IsValid() && !bAsked)
				{
					Rig->GetMapping(*Character.Mesh, ERL5NameCheck::Compare);
					bAsked = true;
				}
				Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				Residency->WaitForTask();
				FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, NowSeconds);
			}
			return Test.TestTrue(TEXT("the rig stands from LOD 1, the mesh's mapping published on it, nothing in flight"), IsStandingFromLOD(1u, bAsked));
		}

		// bAsked: the mesh's holder was asked for, as a Bind asks, on the rig.
		bool IsStandingFromLOD(uint32 FirstLOD, bool bAsked) const
		{
			const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
			return Rig.IsValid() && Rig->GetFirstLOD().Value == FirstLOD && bAsked && Rig->GetMapping(*Character.Mesh, ERL5NameCheck::Compare).Mapping.IsValid() && !Residency->HasTaskInFlight();
		}

		FAnimNodeFixture Character;
		TStrongObjectPtr<UDNA3Asset> Streamed;
		FHeldByteSource* Held = nullptr;
		TSharedPtr<FRL5Residency> Residency;
	};

	// What the component handed out behind a frame.
	struct FHandedOut
	{
		bool IsBitForBit(const FHandedOut& Other) const
		{
			if (BoneSpace.Num() != Other.BoneSpace.Num() || MorphTargetCurves.Num() != Other.MorphTargetCurves.Num())
			{
				return false;
			}
			for (int32 Bone = 0; Bone < BoneSpace.Num(); ++Bone)
			{
				if (BoneSpace[Bone].GetTranslation() != Other.BoneSpace[Bone].GetTranslation() || BoneSpace[Bone].GetRotation() != Other.BoneSpace[Bone].GetRotation()
					|| BoneSpace[Bone].GetScale3D() != Other.BoneSpace[Bone].GetScale3D())
				{
					return false;
				}
			}
			for (const TPair<FName, float>& Curve : MorphTargetCurves)
			{
				const float* Found = Other.MorphTargetCurves.Find(Curve.Key);
				if (Found == nullptr || FMemory::Memcmp(Found, &Curve.Value, sizeof(float)) != 0)
				{
					return false;
				}
			}
			return true;
		}

		TArray<FTransform> BoneSpace;
		TMap<FName, float> MorphTargetCurves;
	};

	// How the held evaluation of T1 is reached.
	enum class EHeldCase : uint8
	{
		Bound,
		PastThreshold,
		MeshSetToAnother,
		NotifyBindsAnother,
	};

	// What one run of T1 found: Bound to Finished are of the run whose held evaluation sees a frame end.
	struct FHeldRun
	{
		FHandedOut HandedOut;
		bool bBuilt = false;
		bool bArrivalCompleteAhead = false;
		bool bHeldOnAWorker = false;
		bool bReleasedInTime = false;
		bool bOnHeldRanInTheHold = false;
		bool bInsideTheWorldsTick = false;
		bool bJoinedAtTheFrameEnd = false;
		bool bNotTakenAtTheFrameEnd = false;
		bool bNotifiedInTheFrameEnd = false;
		bool bTakenBehind = false;
		bool bOtherRigStandsBehind = false;
	};

	// One run of T1 for Case: the arrival of LOD 0 completed on the residency's task and its take due, then a world frame
	// whose component's evaluation is held on its worker; there, on the game thread, the gate released and, where
	// bFrameEndInTheHold, a frame end made as a frame end outside every world's tick, the world's count dropped meanwhile.
	static FHeldRun RunHeld(FAutomationTestBase& Test, URL5SharedRigs& Rigs, EHeldCase Case, bool bFrameEndInTheHold)
	{
		FHeldRun Run;
		const double Now = FApp::GetCurrentTime();
		FArrivalFixture Arrival;
		FAnimNodeFixture Other;
		FAnimNodeFixture Another;
		if (!Arrival.Build(Test, Rigs, Now) || !Other.BuildMesh(Test, false) || (Case == EHeldCase::NotifyBindsAnother && !BuildMeshWithNoRigAhead(Test, Another)))
		{
			return Run;
		}
		// The component's first bind, at its registration, reports LOD 0 and launches the arrival, its fetch held.
		const int32 NumFlushesAhead = Arrival.Held->NumFlushes;
		FWorldFixture World;
		if (!World.Build(Test, *Arrival.Character.Mesh))
		{
			return Run;
		}
		USkeletalMeshComponent* Component = World.GetComponent();
		const TSharedRef<FEvaluationGate> Gate = World.Source.Gate;
		World.Tick();
		Arrival.Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		Arrival.Residency->WaitForTask();
		Run.bArrivalCompleteAhead = Arrival.Held->NumFlushes == NumFlushesAhead + 1 && Arrival.Residency->IsTaskComplete();

		switch (Case)
		{
		case EHeldCase::PastThreshold:
			// Past it at every LOD: the node compares any threshold but INDEX_NONE.
			FNativeHost::NodeOf(*World.GetNative()).LODThreshold = -2;
			break;
		case EHeldCase::MeshSetToAnother:
			World.SetMesh(*Other.Mesh);
			break;
		default:
			break;
		}
		FDelegateHandle Notify;
		bool bInTheFrameEnd = false;
		if (Case == EHeldCase::NotifyBindsAnother)
		{
			Notify = Component->RegisterOnBoneTransformsFinalizedDelegate(FOnBoneTransformsFinalizedMultiCast::FDelegate::CreateLambda([&Run, &Another, &bInTheFrameEnd]()
			{
				if (!Another.Component.IsValid())
				{
					Run.bNotifiedInTheFrameEnd = bInTheFrameEnd;
					Another.BuildComponent(URL5AnimInstance::StaticClass());
					// Its first update, the graph's run in the component's animation processing: its CacheBones asks the
					// rebind the frame end's bind behind takes, reporting its LOD.
					Another.Update();
				}
			}));
		}
		const TSharedPtr<FRL5SharedRig> Standing = Arrival.Residency->GetRig().Rig;
		const uint32 NumReservationsAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Arrival.Residency).NumReservations;
		Gate->Arm([&]()
		{
			Run.bInsideTheWorldsTick = !FRL5SharedRigsTestSeam::MakeFrameEnd(Rigs).IsSet();
			Gate->Release();
			if (!bFrameEndInTheHold)
			{
				return;
			}
			FRL5SharedRigsTestSeam::OnWorldTickEnd(Rigs);
			bInTheFrameEnd = true;
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
			bInTheFrameEnd = false;
			Run.bJoinedAtTheFrameEnd = !Component->HandleExistingParallelEvaluationTask(false, false);
			Run.bNotTakenAtTheFrameEnd = Arrival.Residency->IsTaskComplete() && Standing.IsValid() && Standing->GetFirstLOD().Value == 1u;
			Run.bNotTakenAtTheFrameEnd = Run.bNotTakenAtTheFrameEnd && FRL5SharedRigsTestSeam::GetStepRecord(*Arrival.Residency).NumReservations == NumReservationsAhead;
			FRL5SharedRigsTestSeam::OnWorldTickStart(Rigs);
		});
		World.Tick();
		// A hand-off that missed the hold runs here, and does nothing but release.
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		Run.HandedOut.BoneSpace = World.CaptureBoneSpace();
		Run.HandedOut.MorphTargetCurves = World.CaptureMorphTargetCurves();
		Run.bHeldOnAWorker = Gate->bReachedOnAWorker && !Gate->bReachedOnTheGameThread;
		Run.bReleasedInTime = Gate->bReleasedInTime;
		Run.bOnHeldRanInTheHold = Gate->bOnHeldRanInTheHold;
		if (Notify.IsValid())
		{
			Component->UnregisterOnBoneTransformsFinalizedDelegate(Notify);
		}

		for (int32 Frame = 0; Frame < 8 && !Run.bTakenBehind; ++Frame)
		{
			Arrival.Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
			FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			Arrival.Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
			Run.bTakenBehind = Standing->GetFirstLOD().Value == 0u;
		}
		if (Another.Component.IsValid())
		{
			const TSharedPtr<FRL5Residency> OtherResidency = Rigs.GetResidency(*Another.Asset);
			OtherResidency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
			Run.bOtherRigStandsBehind = OtherResidency->GetRig().Rig.IsValid();
		}
		Run.bBuilt = true;
		return Run;
	}
}

// FinishAllCompilation under an eviction delay of 0, behind one report of a whole image's LOD - the frame end's bind of
// the node's first update, its CacheBones asking it - and no frame end's walk, returns with the rig standing: its
// Advances find in use the LOD reported, unstamped until a frame's end. The next frame end binds the node to that rig, and its
// evaluation makes the instance, no second compile made. Assumes the editor's FAssetCompilingManager::FinishAllCompilation
// reaches the plugin's compiling manager.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsFinishUnderNoDelayLeavesTheRigStanding,
	"RigLogic5.RL5.Claims.FinishAllCompilationUnderAnEvictionDelayOfZeroBehindOneReportLeavesTheRigStanding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsFinishUnderNoDelayLeavesTheRigStanding::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !BuildWithNoRigAhead(*this, Fixture))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency, no rig standing"), Residency.IsValid() && !Residency->GetRig().Rig.IsValid()))
	{
		return false;
	}
	const FSetByCode NoDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const uint32 NumReportsAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports;
	Fixture.Update();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the frame end's bind behind the node's first update reports its LOD once"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports, NumReportsAhead + 1u);
	FAssetCompilingManager::Get().FinishAllCompilation();
	// A take hands what its task's result held besides the rig to the release, on a worker: read behind it.
	FRL5Residency::WaitForReleases();
	const TWeakPtr<FRL5SharedRig> Made = Residency->GetRig().Rig;
	TestTrue(TEXT("behind one report FinishAllCompilation returns with the rig standing, held by nothing"), Made.IsValid() && !Residency->IsRigHeld());
	Fixture.Tick();
	TestTrue(TEXT("the next frame end binds the node to that rig and its evaluation makes the instance"), Fixture.Native()->GetRigInstance() != nullptr && Made.IsValid() && Residency->GetRig().Rig == Made.Pin());
	TestEqual(TEXT("one compile"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses, 1u);
	return true;
}

// N re-registrations of a component - each an initialization of its anim instance, whose Bind reports no LOD, and the one
// update behind it, whose CacheBones asks the rebind the frame end behind binds, reporting its LOD - with frames ending
// past the eviction delay between them make one compile: the rig made behind the first is kept while the component
// lives, and every later re-registration binds to it. Assumes a
// re-registration re-initializes the anim instance, whose node binds once there, and its component's tick updates it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsReRegistrationsMakeOneCompile,
	"RigLogic5.RL5.Claims.ReRegistrationsWithFramesEndingPastTheEvictionDelayBetweenThemMakeOneCompile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsReRegistrationsMakeOneCompile::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !BuildWithNoRigAhead(*this, Fixture))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const FSetByCode EvictionDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	const double Now = FApp::GetCurrentTime();
	static constexpr int32 NumReRegistrations = 4;
	TWeakPtr<FRL5SharedRig> First;
	bool bOneRig = true;
	for (int32 Index = 0; Index < NumReRegistrations; ++Index)
	{
		const double At = Now + 10.0 * Index;
		Fixture.AnimInstance->InitializeAnimation();
		Fixture.Update();
		// The frame end behind the update binds and reports; one behind each task the first use launches takes it.
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		for (int32 Frame = 0; Frame < 8 && !Residency->GetRig().Rig.IsValid(); ++Frame)
		{
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At + 5.0);
		const TSharedPtr<FRL5SharedRig> Standing = Residency->GetRig().Rig;
		if (Index == 0)
		{
			First = Standing;
		}
		bOneRig &= Standing.IsValid() && Standing == First.Pin();
	}
	TestTrue(TEXT("every frame's end past the delay finds the one rig standing"), bOneRig);
	Fixture.Tick();
	TestTrue(TEXT("and the node evaluates it"), Fixture.Native()->GetRigInstance() != nullptr && First.IsValid());
	TestEqual(TEXT("one compile"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses, 1u);
	return true;
}

// With 1,000 unrelated skeletal mesh components alive, a move that changes the rig - the take of a pass of the
// residency's task under a frame's end - joins the evaluations of the residency's own components alone: the components
// joined number the residency's set, one. Assumes nothing but the plugin: no engine walk is made.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsAMoveJoinsTheResidencysComponentsAlone,
	"RigLogic5.RL5.Claims.AMoveJoinsTheResidencysOwnComponentsAloneAmongAThousandOthers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsAMoveJoinsTheResidencysComponentsAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this, true))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency and its rig"), Residency.IsValid() && Residency->GetRig().Rig.IsValid()))
	{
		return false;
	}
	TArray<TStrongObjectPtr<USkeletalMeshComponent>> Unrelated;
	for (int32 Index = 0; Index < 1000; ++Index)
	{
		Unrelated.Emplace(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
	}
	Fixture.Tick();
	const int32 NumInTheSet = FRL5SharedRigsTestSeam::GetNumComponents(*Residency);
	const uint32 JoinedAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumComponentsJoined;
	const bool bTaken = FRL5SharedRigsTestSeam::LaunchMapPass(*Residency, 0u) && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); });
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	if (!TestTrue(TEXT("the pass is launched, ends, and the frame's end takes it"), bTaken && !Residency->HasTaskInFlight()))
	{
		return false;
	}
	TestEqual(TEXT("the residency's set is the fixture's component"), NumInTheSet, 1);
	TestEqual(TEXT("the components joined at the move number the residency's set"), static_cast<int32>(FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumComponentsJoined - JoinedAhead), NumInTheSet);
	return true;
}

// Through the engine, in a game world under its parallel evaluation: a component's evaluation held on its worker by a
// gate in its node's source, and the arrival of a finer LOD completed on the residency's task, its take due. A frame end
// made there returns only behind the evaluation - the component's task joined - and takes nothing; the pose handed out is,
// bit for bit, the twin's whose hold sees no frame end; the frame ends behind take the arrival and publish it. Again with
// the node past its threshold; again with the component's mesh set to another mesh of no asset, its node not updated on
// the residency's mesh since; and again with the evaluation's post-evaluation binding a component of another asset - a
// residency added and a component reported inside both walks -, which leaves them whole. Assumes the world's tick dispatches
// the engine's parallel evaluation task for a registered, ticking component and runs a game-thread task while it waits
// for it; HandleExistingParallelEvaluationTask(true, true) waits for that task and runs its post-evaluation, and answers
// false where none stands; the bone transforms finalized delegate runs in that post-evaluation, as a queued notify does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsAFrameEndJoinsAHeldEvaluationAheadOfATake,
	"RigLogic5.RL5.Claims.AFrameEndWithAnArrivalsTakeDueReturnsOnlyBehindAComponentsHeldEvaluationAndTakesNothingThere",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsAFrameEndJoinsAHeldEvaluationAheadOfATake::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TPair<EHeldCase, const TCHAR*> Cases[] = {
		{EHeldCase::Bound, TEXT("the node bound")},
		{EHeldCase::PastThreshold, TEXT("the node past its threshold")},
		{EHeldCase::MeshSetToAnother, TEXT("the component's mesh set to another")},
		{EHeldCase::NotifyBindsAnother, TEXT("the post-evaluation binding a component of another asset")},
	};
	for (const TPair<EHeldCase, const TCHAR*>& Case : Cases)
	{
		const FHeldRun Held = RunHeld(*this, *Rigs, Case.Key, true);
		const FHeldRun Twin = RunHeld(*this, *Rigs, Case.Key, false);
		if (!TestTrue(*FString::Printf(TEXT("%s: both runs are built"), Case.Value), Held.bBuilt && Twin.bBuilt))
		{
			return false;
		}
		TestTrue(*FString::Printf(TEXT("%s: the arrival's task has completed ahead of the frame, its take due"), Case.Value), Held.bArrivalCompleteAhead && Twin.bArrivalCompleteAhead);
		TestTrue(*FString::Printf(TEXT("%s: the evaluation is the engine's parallel task, held on its worker and released within the hold"), Case.Value),
			Held.bHeldOnAWorker && Held.bReleasedInTime && Twin.bHeldOnAWorker && Twin.bReleasedInTime);
		TestTrue(*FString::Printf(TEXT("%s: the hold's hand-off runs on the game thread inside the world's tick, the evaluation held"), Case.Value),
			Held.bOnHeldRanInTheHold && Held.bInsideTheWorldsTick && Twin.bOnHeldRanInTheHold && Twin.bInsideTheWorldsTick);
		TestTrue(*FString::Printf(TEXT("%s: the frame end returns only behind the evaluation, the component's task joined"), Case.Value), Held.bJoinedAtTheFrameEnd);
		TestTrue(*FString::Printf(TEXT("%s: the frame end takes nothing"), Case.Value), Held.bNotTakenAtTheFrameEnd);
		TestTrue(*FString::Printf(TEXT("%s: the pose handed out is the twin's, bit for bit"), Case.Value), Held.HandedOut.IsBitForBit(Twin.HandedOut));
		TestTrue(*FString::Printf(TEXT("%s: the frame ends behind take the arrival and publish it"), Case.Value), Held.bTakenBehind && Twin.bTakenBehind);
		if (Case.Key == EHeldCase::NotifyBindsAnother)
		{
			TestTrue(*FString::Printf(TEXT("%s: it binds inside the frame end, and both walks stay whole: the other asset's rig stands behind"), Case.Value),
				Held.bNotifiedInTheFrameEnd && Held.bOtherRigStandsBehind && Twin.bOtherRigStandsBehind);
		}
	}
	return true;
}

namespace UE::RL5Module::ClaimsTests
{
	// What one run of the held bind test found.
	struct FHeldBindRun
	{
		FHandedOut HandedOut;
		bool bBuilt = false;
		bool bHeldOnAWorker = false;
		bool bAsked = false;
		bool bReturnedAheadOfTheRelease = false;
		bool bTaskStandingAtTheReturn = false;
		bool bRebindTaken = false;
		bool bNewOutcomeWhole = false;
		uint32 BindsAhead = 0;
		uint32 BindsBehind = 0;
		uint32 AppliesAhead = 0;
		uint32 AppliesBehindTheTick = 0;
		uint32 AppliesAFrameBehind = 0;
	};

	// A world's component bound to its rig, its mesh's asset then taken off the mesh's user data and the node's rebind asked
	// and bound by a frame end's bind, which finds no asset and lets the rig go: where bInTheHold, on the game thread while
	// the component's evaluation is held on its worker, which the gate releases once the hand-off returns; else ahead of the
	// world's tick.
	static FHeldBindRun RunBindAroundAHeldEvaluation(FAutomationTestBase& Test, URL5SharedRigs& Rigs, bool bInTheHold)
	{
		FHeldBindRun Run;
		FAnimNodeFixture Character;
		FWorldFixture World;
		if (!BuildMeshWithNoRigAhead(Test, Character) || !World.Build(Test, *Character.Mesh))
		{
			return Run;
		}
		const TSharedPtr<FRL5Residency> Residency = Rigs.GetResidency(*Character.Asset);
		FAnimNode_RL5& Node = FNativeHost::NodeOf(*World.GetNative());
		for (int32 Frame = 0; Frame < 8 && Residency.IsValid() && !(Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr); ++Frame)
		{
			World.Tick();
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, FApp::GetCurrentTime());
		}
		UDNA3AssetUserData* UserData = Character.Mesh->GetAssetUserData<UDNA3AssetUserData>();
		if (!Test.TestTrue(TEXT("premise: the node is bound and holds a rig instance"), Residency.IsValid() && Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr)
			|| !Test.TestNotNull(TEXT("premise: the mesh's DNA3 asset user data"), UserData))
		{
			return Run;
		}
		USkeletalMeshComponent* Component = World.GetComponent();
		const TSharedRef<FEvaluationGate> Gate = World.Source.Gate;
		const auto AskAndBind = [&Run, &Node, UserData]()
		{
			const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
			Run.BindsAhead = Ahead.NumBinds;
			Run.AppliesAhead = Ahead.NumApplies;
			UserData->DNA3Asset = nullptr;
			Run.bAsked = FRL5SharedRigsTestSeam::MarkRebindDue(Node) && FRL5SharedRigsTestSeam::IsRebindDue(Node);
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			Run.BindsBehind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
		};
		UE::Tasks::FTask Releasing;
		if (bInTheHold)
		{
			Gate->Arm([&Run, &Releasing, &AskAndBind, Gate, Component]()
			{
				// For a bind that waits for the evaluation, which the gate releases only once the hand-off returns: this
				// release lets it return, behind the release, in a second rather than at the gate's hold limit. The second
				// keeps it behind the reading of a bind that does not wait.
				Releasing = UE::Tasks::Launch(UE_SOURCE_LOCATION, [Gate]()
				{
					FPlatformProcess::Sleep(1.0f);
					Gate->Release();
				});
				AskAndBind();
				// Set by the held thread once the release wakes it.
				Run.bReturnedAheadOfTheRelease = !Gate->bReleasedInTime.load();
				Run.bTaskStandingAtTheReturn = Component->HandleExistingParallelEvaluationTask(false, false);
			});
		}
		else
		{
			AskAndBind();
			Gate->Arm([]() {});
		}
		World.Tick();
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		Releasing.Wait();
		Run.HandedOut.BoneSpace = World.CaptureBoneSpace();
		Run.HandedOut.MorphTargetCurves = World.CaptureMorphTargetCurves();
		Run.bHeldOnAWorker = Gate->bReachedOnAWorker && !Gate->bReachedOnTheGameThread && Gate->bOnHeldRanInTheHold && Gate->bReleasedInTime;
		Run.bRebindTaken = !FRL5SharedRigsTestSeam::IsRebindDue(Node);
		Run.AppliesBehindTheTick = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies;
		// The node's own copy is the bind's whole: bound to no rig, its instance gone.
		Run.bNewOutcomeWhole = !Node.IsBound() && Node.GetRigLOD() == INDEX_NONE && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr;
		World.Tick();
		Run.AppliesAFrameBehind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies;
		Run.bBuilt = true;
		return Run;
	}
}

// Through the engine, in a game world under its parallel evaluation: a bound node's rebind asked while its component's
// evaluation is held on its worker, the mesh's asset taken off it first, so the bind lets the rig go. The frame end's bind
// made there returns with the evaluation still held, the component's task standing, and binds
// once; the held evaluation, which applies a bind behind its source, applies it once, whole: the node's copy is the bind's
// and the pose handed out is, bit for bit, the twin's whose bind runs ahead of the world's tick. The frame behind applies
// nothing more. Assumes the world's tick dispatches the engine's parallel task for a registered, ticking component and runs
// a game-thread task while it waits for it, and that HandleExistingParallelEvaluationTask(false, false) answers whether that
// task stands, waiting for nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsAFrameEndsBindLeavesAHeldEvaluationTheWholeOutcome,
	"RigLogic5.RL5.Claims.AFrameEndsBindOfANodeWhoseEvaluationIsHeldReturnsAheadOfItAndTheEvaluationAppliesTheWholeOutcome",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsAFrameEndsBindLeavesAHeldEvaluationTheWholeOutcome::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const FHeldBindRun Held = RunBindAroundAHeldEvaluation(*this, *Rigs, true);
	const FHeldBindRun Twin = RunBindAroundAHeldEvaluation(*this, *Rigs, false);
	if (!TestTrue(TEXT("both runs are built"), Held.bBuilt && Twin.bBuilt))
	{
		return false;
	}
	TestTrue(TEXT("the evaluation is the engine's parallel task, held on its worker; the hand-off runs in the hold"), Held.bHeldOnAWorker && Twin.bHeldOnAWorker);
	TestTrue(TEXT("the node's rebind is asked"), Held.bAsked && Twin.bAsked);
	TestTrue(TEXT("the frame end's bind returns ahead of the task's release of the evaluation"), Held.bReturnedAheadOfTheRelease);
	TestTrue(TEXT("the component's task stands at its return: nothing joined it"), Held.bTaskStandingAtTheReturn);
	TestEqual(TEXT("the frame end binds the node once"), Held.BindsBehind, Held.BindsAhead + 1u);
	TestTrue(TEXT("its rebind taken"), Held.bRebindTaken && Twin.bRebindTaken);
	TestEqual(TEXT("the held evaluation applies the bind once"), Held.AppliesBehindTheTick, Held.AppliesAhead + 1u);
	TestEqual(TEXT("as the twin's update applies its bind once"), Twin.AppliesBehindTheTick, Twin.AppliesAhead + 1u);
	TestTrue(TEXT("whole: the node's copy is the bind's, bound to no rig, its instance gone"), Held.bNewOutcomeWhole && Twin.bNewOutcomeWhole);
	TestTrue(TEXT("the pose handed out is the twin's, bit for bit"), Held.HandedOut.IsBitForBit(Twin.HandedOut));
	TestEqual(TEXT("the frame behind applies nothing more"), Held.AppliesAFrameBehind, Held.AppliesBehindTheTick);
	TestEqual(TEXT("nor the twin's"), Twin.AppliesAFrameBehind, Twin.AppliesBehindTheTick);
	return true;
}

namespace UE::RL5Module::ClaimsTests
{
	// What one run of the let-go test found.
	struct FLetGoRun
	{
		bool bBuilt = false;
		bool bBoundAhead = false;
		bool bUpdatedOnTheGameThread = false;
		bool bBoundAtTheUpdate = false;
		bool bBoundBehind = true;
		int32 FinestLODAtTheUpdatesFrameEnd = INDEX_NONE;
		int32 FinestLODPastIt = INDEX_NONE;
		bool bRigStandsAtTheUpdatesFrameEnd = false;
		bool bRigStandsPastIt = true;
		uint32 NumNodeReleases = 0;
	};

	// A world's component bound at mesh LOD 0 to a whole image's rig under an eviction delay of 0 and a threshold of 0, then
	// forced to mesh LOD 1, past it, for one frame, its anim instance updated in the engine's parallel task where
	// bParallelUpdate, else on the game thread; the frame end at the time of the one before, and one a second later.
	static FLetGoRun RunLetGo(FAutomationTestBase& Test, URL5SharedRigs& Rigs, bool bParallelUpdate)
	{
		FLetGoRun Run;
		const FSetByCode NoDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		const FSetByCode ParallelUpdate(TEXT("a.ParallelAnimUpdate"), bParallelUpdate ? 1 : 0);
		const FSetByCode ForceParallelUpdate(TEXT("a.ForceParallelAnimUpdate"), bParallelUpdate ? 1 : 0);
		FAnimNodeFixture Character;
		FWorldFixture World;
		if (!BuildMeshWithNoRigAhead(Test, Character) || !World.Build(Test, *Character.Mesh))
		{
			return Run;
		}
		const TSharedPtr<FRL5Residency> Residency = Rigs.GetResidency(*Character.Asset);
		FAnimNode_RL5& Node = FNativeHost::NodeOf(*World.GetNative());
		Node.LODThreshold = 0;
		double Now = FApp::GetCurrentTime();
		// Each frame's time, the clock of the update's stamp and of the frame's end.
		const FSetCurrentTime Time(Now);
		// The rig, then the mesh's mapping, each behind a frame's end.
		for (int32 Frame = 0; Frame < 8 && !(Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr); ++Frame)
		{
			Now += 1.0;
			FApp::SetCurrentTime(Now);
			World.Tick();
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
		}
		Run.bBoundAhead = Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr;
		const TWeakPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
		uint32 NumNodeReleasesAhead = 0;
		if (const TSharedPtr<FRL5SharedRig> Pinned = Rig.Pin())
		{
			NumNodeReleasesAhead = FRL5SharedRigsTestSeam::GetTestRecord(*Pinned)->NumNodeReleases;
		}
		// Past it as a game crosses it: the LOD moves, the threshold stands. A threshold moved at a standing LOD leaves the
		// node's PreUpdate called, whose Bind lets go on the game thread ahead of the update.
		World.GetComponent()->SetForcedLOD(2);
		World.Tick();
		Run.bUpdatedOnTheGameThread = World.Source.bUpdatedOnTheGameThread;
		Run.bBoundAtTheUpdate = World.Source.bNodeBoundAtTheUpdate;
		Run.bBoundBehind = Node.IsBound();
		FRL5Residency::WaitForReleases();
		if (const TSharedPtr<FRL5SharedRig> Pinned = Rig.Pin())
		{
			Run.NumNodeReleases = FRL5SharedRigsTestSeam::GetTestRecord(*Pinned)->NumNodeReleases - NumNodeReleasesAhead;
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
		Run.FinestLODAtTheUpdatesFrameEnd = FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency);
		Run.bRigStandsAtTheUpdatesFrameEnd = Residency->GetRig().Rig.IsValid();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now + 1.0);
		FRL5Residency::WaitForReleases();
		Run.FinestLODPastIt = FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency);
		Run.bRigStandsPastIt = Rig.IsValid();
		Run.bBuilt = true;
		return Run;
	}

	static constexpr int32 NumRacingWorlds = 4;
	static constexpr int32 NumRacingFrames = 64;

	struct FRaceRun
	{
		bool bBuilt = false;
		// Each world's bone-space pose behind its tick, world by world, frame by frame.
		TArray<TArray<FTransform>> Poses;
		uint32 NumFrameEndBinds = 0;
		uint32 NumUpdatesOnAWorker = 0;
	};

	// NumRacingWorlds worlds, a component each on one mesh of a whole image's rig, updated and evaluated on workers under
	// the engine's parallel update forced on, for NumRacingFrames frames behind their first binds. Where bAskEveryFrame,
	// each frame each node's update on its worker asks a rebind - its threshold changed, within it - and, where
	// bGameThreadAsks, the game thread asks every node another behind the worlds' ticks - the asset's image notified as replaced -,
	// each bound at a frame end.
	static FRaceRun RunRace(FAutomationTestBase& Test, URL5SharedRigs& Rigs, bool bAskEveryFrame, bool bGameThreadAsks)
	{
		FRaceRun Run;
		const FSetByCode ParallelUpdate(TEXT("a.ParallelAnimUpdate"), 1);
		const FSetByCode ForceParallelUpdate(TEXT("a.ForceParallelAnimUpdate"), 1);
		FAnimNodeFixture Character;
		FWorldFixture Worlds[NumRacingWorlds];
		if (!BuildMeshWithNoRigAhead(Test, Character))
		{
			return Run;
		}
		for (FWorldFixture& World : Worlds)
		{
			if (!World.Build(Test, *Character.Mesh))
			{
				return Run;
			}
		}
		const TSharedPtr<FRL5Residency> Residency = Rigs.GetResidency(*Character.Asset);
		if (!Residency.IsValid())
		{
			return Run;
		}
		// The game thread's ask is the product's: the module's image extension, which reaches the engine's URL5SharedRigs.
		const IDNA3ImageExtension* Extension = FDNA3Module::Get().GetImageExtension();
		if (!Test.TestNotNull(TEXT("the module's image extension"), Extension))
		{
			return Run;
		}
		const double Now = FApp::GetCurrentTime();
		const auto AllBound = [&Worlds]()
		{
			for (const FWorldFixture& World : Worlds)
			{
				URL5AnimInstance* Native = World.GetNative();
				if (Native == nullptr || FRL5SharedRigsTestSeam::GetRigInstance(FNativeHost::NodeOf(*Native)) == nullptr)
				{
					return false;
				}
			}
			return true;
		};
		for (int32 Frame = 0; Frame < 16 && !AllBound(); ++Frame)
		{
			for (FWorldFixture& World : Worlds)
			{
				World.Tick();
			}
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
		}
		if (!AllBound())
		{
			return Run;
		}
		const uint32 BindsAhead = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(Rigs);
		for (int32 Frame = 0; Frame < NumRacingFrames; ++Frame)
		{
			for (FWorldFixture& World : Worlds)
			{
				if (bAskEveryFrame)
				{
					FNativeHost::NodeOf(*World.GetNative()).LODThreshold = 4 + (Frame & 1);
				}
				World.Tick();
				Run.NumUpdatesOnAWorker += World.Source.bUpdatedOnTheGameThread ? 0u : 1u;
				Run.Poses.Add(World.CaptureBoneSpace());
			}
			if (bAskEveryFrame && bGameThreadAsks)
			{
				Extension->OnImageReplaced(*Character.Asset);
			}
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, Now);
		}
		Run.NumFrameEndBinds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(Rigs) - BindsAhead;
		Run.bBuilt = true;
		return Run;
	}
}

// Through the engine, in game worlds under the engine's parallel update and evaluation: nodes asked a rebind every frame,
// by their updates on workers and by the game thread, and bound at frame ends, hand
// out each frame the poses of the twin history no ask reaches, bit for bit; every update ran on a worker, and the frame
// ends bound each node at least once a frame; with the workers' asks alone, exactly once a frame: no worker's ask is lost.
// The worlds tick one after another and each completes its task inside its tick, so no bind overlaps a worker: it pins
// the asks' hand-off and the poses, not an overlap. Assumes the world's tick dispatches the engine's parallel task for a
// registered, ticking component under a.ForceParallelAnimUpdate and completes it inside the tick.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsFrameEndBindsAgainstParallelWorkers,
	"RigLogic5.RL5.Claims.FrameEndBindsAskedEveryFrameAgainstParallelUpdatesAndEvaluationsHandOutTheTwinsPoses",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsFrameEndBindsAgainstParallelWorkers::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const FRaceRun Asked = RunRace(*this, *Rigs, true, true);
	const FRaceRun WorkersAsked = RunRace(*this, *Rigs, true, false);
	const FRaceRun Twin = RunRace(*this, *Rigs, false, false);
	if (!TestTrue(TEXT("the three runs are built and bound ahead"), Asked.bBuilt && WorkersAsked.bBuilt && Twin.bBuilt))
	{
		return false;
	}
	const uint32 NumUpdates = static_cast<uint32>(NumRacingWorlds * NumRacingFrames);
	TestEqual(TEXT("every update ran on a worker"), Asked.NumUpdatesOnAWorker, NumUpdates);
	TestTrue(TEXT("the frame ends bound each node at least once a frame"), Asked.NumFrameEndBinds >= NumUpdates);
	TestEqual(TEXT("asked by the workers alone, the frame ends bound each node once a frame"), WorkersAsked.NumFrameEndBinds, NumUpdates);
	bool bSame = Asked.Poses.Num() == Twin.Poses.Num() && Asked.Poses.Num() == static_cast<int32>(NumUpdates);
	for (int32 Index = 0; bSame && Index < Asked.Poses.Num(); ++Index)
	{
		bSame = SameBits(Asked.Poses[Index], Twin.Poses[Index]);
	}
	TestTrue(TEXT("each frame's poses are the twin's, bit for bit"), bSame);
	return true;
}

// Through the engine, in a game world: a node past its threshold lets go in its Update_AnyThread under the engine's
// parallel update, on the task's worker, and leaves the residency's report as its twin updated on the game thread does:
// the update finds it bound and leaves it unbound, the frame's end at the time of the one before finds the LOD the last
// bind reported in use and the rig standing, the one a second later neither, and no node release ran, its rig listing the
// mapping it held. Assumes the engine
// runs the anim instance's update inside the component's parallel evaluation task under a.ParallelAnimUpdate forced on
// (a.ForceParallelAnimUpdate), and on the game thread under a.ParallelAnimUpdate 0; that a root node past its LOD
// threshold is updated still; and that the proxy calls no PreUpdate of a node whose mesh LOD moved past its threshold.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ClaimsAParallelUpdatesLetGoReportsAsTheGameThreads,
	"RigLogic5.RL5.Claims.TheLetGoOfAParallelUpdateLeavesTheResidencysReportAsTheGameThreadsUpdateDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ClaimsAParallelUpdatesLetGoReportsAsTheGameThreads::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ClaimsTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const FLetGoRun Parallel = RunLetGo(*this, *Rigs, true);
	const FLetGoRun GameThread = RunLetGo(*this, *Rigs, false);
	if (!TestTrue(TEXT("both runs are built and bound ahead"), Parallel.bBuilt && GameThread.bBuilt && Parallel.bBoundAhead && GameThread.bBoundAhead))
	{
		return false;
	}
	TestTrue(TEXT("the parallel update runs on a worker, its twin's on the game thread"), !Parallel.bUpdatedOnTheGameThread && GameThread.bUpdatedOnTheGameThread);
	TestTrue(TEXT("each update finds the node bound and leaves it unbound: the update lets go, no bind ahead of it"),
		Parallel.bBoundAtTheUpdate && !Parallel.bBoundBehind && GameThread.bBoundAtTheUpdate && !GameThread.bBoundBehind);
	TestEqual(TEXT("the frame's end at the time of the one before: the LOD the last bind reported is in use"), Parallel.FinestLODAtTheUpdatesFrameEnd, 0);
	TestEqual(TEXT("the frame's end at the time of the one before: the LODs in use are the twin's"), Parallel.FinestLODAtTheUpdatesFrameEnd, GameThread.FinestLODAtTheUpdatesFrameEnd);
	TestTrue(TEXT("the frame's end at the time of the one before: the rig stands in both"), Parallel.bRigStandsAtTheUpdatesFrameEnd && GameThread.bRigStandsAtTheUpdatesFrameEnd);
	TestEqual(TEXT("a second later no LOD is in use"), Parallel.FinestLODPastIt, INDEX_NONE);
	TestEqual(TEXT("a second later the LODs in use are the twin's"), Parallel.FinestLODPastIt, GameThread.FinestLODPastIt);
	TestTrue(TEXT("a second later the rig is evicted in both"), !Parallel.bRigStandsPastIt && !GameThread.bRigStandsPastIt);
	TestEqual(TEXT("no node release ran: the rig still lists the mapping the node held"), Parallel.NumNodeReleases, 0u);
	TestEqual(TEXT("the node releases are the twin's"), Parallel.NumNodeReleases, GameThread.NumNodeReleases);
	return true;
}

#endif
