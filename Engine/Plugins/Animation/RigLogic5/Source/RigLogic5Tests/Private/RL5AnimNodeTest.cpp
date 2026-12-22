// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "RL5AnimInstance.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5LocalMeshCheck.h"
#include "RL5MeshMapping.h"
#include "RL5Module.h"
#include "RL5PreviewUserData.h"
#include "RL5RigInstance.h"
#include "RL5Residency.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "AutoRTFM.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/SkeletalMeshActor.h"
#include "Animation/Skeleton.h"
#include "Components/BoxComponent.h"
#include "Components/LODSyncComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/MemStack.h"
#include "Misc/Optional.h"
#include "ReferenceSkeleton.h"
#include "Templates/UniquePtr.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/DNA.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Aliases.h>
#include <dna3algo/Validation.h>
#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>

// The node holds its link, its threshold and one pointer: nothing of a rig, a residency or a mapping is in its type.
static_assert(sizeof(FAnimNode_RL5) <= sizeof(FAnimNode_Base) + sizeof(FPoseLink) + 3 * sizeof(void*), "the node's state is behind its binding");

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeFixtureComparesThePoseBitForBit,
	"RigLogic5.AnimNode.TheFixturesPoseCompareDistinguishesTwoPosesByTheSignOfAZero",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeFixtureComparesThePoseBitForBit::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Of;
	FAnimNodeFixture Other;
	Of.BoneSpace = {FTransform::Identity};
	Other.BoneSpace = Of.BoneSpace;
	int32 NumCurves = 0;
	TestTrue(TEXT("two identity poses are the same"), Other.HoldsThePoseAndCurvesOf(Of, NumCurves));
	Other.BoneSpace[0].SetTranslation(FVector(-0.0, 0.0, 0.0));
	TestFalse(TEXT("a translation of -0 is not the identity's +0"), Other.HoldsThePoseAndCurvesOf(Of, NumCurves));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeWritesTheReferencePoseAtZeroControls,
	"RigLogic5.RL5.AnimNode.WritesTheReferencePoseAtZeroControls",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeWritesTheReferencePoseAtZeroControls::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, true))
	{
		return false;
	}
	Fixture.Tick();

	const FRL5RigInstance* Evaluated = Fixture.Native()->GetRigInstance();
	TestNotNull(TEXT("the node evaluates the rig of the asset attached to the mesh"), Evaluated);

	const float Zero[FAuthoredRig::NumControls] = {0.0f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (!Fixture.Expect(*this, Zero, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("zero controls"), Expected);

	const TArray<FTransform>& ReferencePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
	{
		// The twist joint follows the driver joint's turn in the reference pose.
		if (Joint != FAuthoredRig::TwistJoint)
		{
			TestTrue(FString::Printf(TEXT("zero controls: joint %d is at its reference pose"), Joint), Fixture.BoneSpace[Joint].Equals(ReferencePose[Joint], 1.0e-6));
		}
	}
	TestFalse(TEXT("zero controls: the driver joint's turn in the source pose turns the twist joint"), Fixture.BoneSpace[FAuthoredRig::TwistJoint].Equals(ReferencePose[FAuthoredRig::TwistJoint], 1.0e-3));
	for (const FName Curve : FAuthoredRig::MorphTargetCurves())
	{
		const UE::Anim::FCurveElement* Element = Fixture.FindCurve(Curve);
		TestTrue(TEXT("zero controls: a morph target curve is 0"), Element != nullptr && Element->Value == 0.0f);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAControlMovesBonesAndCurves,
	"RigLogic5.RL5.AnimNode.AControlMovesBonesAndCurves",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAControlMovesBonesAndCurves::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, true))
	{
		return false;
	}
	Fixture.Tick();
	const TArray<FTransform> Rest = Fixture.BoneSpace;
	const UE::Anim::FCurveElement* RestCurve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]);
	const float RestWeight = RestCurve != nullptr ? RestCurve->Value : -1.0f;

	// The first control alone: the jaw and its curves move, the brow and its curve stay.
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 0.5f);
	Fixture.Tick();
	const float Values[FAuthoredRig::NumControls] = {0.5f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (!Fixture.Expect(*this, Values, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("one control at 0.5"), Expected);
	TestFalse(TEXT("the control moves the jaw"), Fixture.BoneSpace[1].Equals(Rest[1], 1.0e-3));
	TestTrue(TEXT("the control leaves the brow"), Fixture.BoneSpace[2].Equals(Rest[2], 0.0));
	TestTrue(TEXT("the control leaves the root"), Fixture.BoneSpace[0].Equals(Rest[0], 0.0));
	const UE::Anim::FCurveElement* Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]);
	TestTrue(TEXT("the control moves its morph target curve"), Curve != nullptr && Curve->Value != RestWeight && Curve->Value == 0.5f);
	Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("the control leaves the other morph target curve"), Curve != nullptr && Curve->Value == 0.0f);

	// Both controls, the first past its range: read clamped to 1.
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 2.0f);
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[1], 0.25f);
	Fixture.Tick();
	const float Clamped[FAuthoredRig::NumControls] = {1.0f, 0.25f};
	if (!Fixture.Expect(*this, Clamped, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("both controls"), Expected);
	TestFalse(TEXT("the second control moves the brow"), Fixture.BoneSpace[2].Equals(Rest[2], 1.0e-3));

	// The same frame against literals, so the composition is pinned by more than a second copy of its
	// formula: the jaw's rotation is its neutral (0, 0, 0.6, 0.8) times the control's 30 degrees about X,
	// in that order (the other order has Y negative), to the precision of half floats, the coarsest
	// weights a rig is created with; the brow keeps the translation X and the rotation of the mesh's
	// reference pose, which the rig does not write.
	TestTrue(TEXT("literal: the jaw's translation"), Fixture.BoneSpace[1].GetTranslation() == FVector(0.0, 1.5, 2.0));
	TestTrue(TEXT("literal: the jaw's rotation"), Fixture.BoneSpace[1].GetRotation().Equals(FQuat(0.20705524, 0.15529143, 0.5795555, 0.77274066), 1.0e-3));
	TestTrue(TEXT("literal: the brow's translation"), Fixture.BoneSpace[2].GetTranslation() == FVector(0.75, 3.0, 4.0625));
	TestTrue(TEXT("literal: the brow's rotation"), Fixture.BoneSpace[2].GetRotation().Equals(FQuat(0.0, 0.6, 0.0, 0.8), 1.0e-6));
	TestTrue(TEXT("literal: the brow's scale"), Fixture.BoneSpace[2].GetScale3D() == FVector(1.03125, 2.0, 1.0));
	Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]);
	TestTrue(TEXT("literal: a control past 1 is read as 1"), Curve != nullptr && Curve->Value == 1.0f);
	Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("literal: the second morph target curve"), Curve != nullptr && Curve->Value == 0.25f);
	Curve = Fixture.FindCurve(FAuthoredRig::AnimatedMapCurve());
	TestTrue(TEXT("literal: the animated map curve"), Curve != nullptr && Curve->Value == 1.0f);

	// A control below its range is read as 0.
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[1], -1.0f);
	Fixture.Tick();
	const float Low[FAuthoredRig::NumControls] = {1.0f, 0.0f};
	if (!Fixture.Expect(*this, Low, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("a control below 0"), Expected);
	Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("literal: a control below 0 is read as 0"), Curve != nullptr && Curve->Value == 0.0f);

	// A control no longer set reads 0: the pose returns to rest.
	Fixture.Native()->ResetControls();
	Fixture.Tick();
	const float Zero[FAuthoredRig::NumControls] = {0.0f, 0.0f};
	if (!Fixture.Expect(*this, Zero, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("controls reset"), Expected);
	for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
	{
		TestTrue(FString::Printf(TEXT("controls reset: joint %d is back at rest"), Joint), Fixture.BoneSpace[Joint].Equals(Rest[Joint], 0.0));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodePassesTheSourcePoseThroughWithoutAnAsset,
	"RigLogic5.RL5.AnimNode.PassesTheSourcePoseThroughWithoutAnAsset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodePassesTheSourcePoseThroughWithoutAnAsset::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, false))
	{
		return false;
	}
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	Fixture.Tick();

	TestNull(TEXT("a mesh without a DNA3 asset has no rig instance"), Fixture.Native()->GetRigInstance());
	const TArray<FTransform>& ReferencePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
	{
		TestTrue(FString::Printf(TEXT("without an asset joint %d stays at the reference pose"), Joint), Fixture.BoneSpace[Joint].Equals(ReferencePose[Joint], 1.0e-6));
	}
	TestNull(TEXT("without an asset no morph target curve is written"), Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]));
	TestNull(TEXT("without an asset no animated map curve is written"), Fixture.FindCurve(FAuthoredRig::AnimatedMapCurve()));

	// The asset attached while the instance runs, its rig made: user data added to a live mesh is not found by the
	// steady updates behind it, and is by the bind of the update behind the next CacheBones, which a recalculation of the
	// required bones brings. The update ahead of the attach is steady: the initialization's CacheBones is behind it.
	Fixture.Tick();
	TakeRigAhead(*this, *Fixture.Asset, *Fixture.Mesh);
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Fixture.Asset.Get();
	Fixture.Mesh->AddAssetUserData(UserData);
	Fixture.Tick();
	TestNull(TEXT("an asset attached to a live mesh is not found by the next update"), Fixture.Native()->GetRigInstance());
	Fixture.AnimInstance->RecalcRequiredBones();
	Fixture.Tick();
	Fixture.Tick();
	TestNotNull(TEXT("an asset attached to a live mesh is evaluated from the update behind the next CacheBones"), Fixture.Native()->GetRigInstance());
	const float Values[FAuthoredRig::NumControls] = {1.0f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (Fixture.Expect(*this, Values, Expected))
	{
		Fixture.TestIsExpected(*this, TEXT("asset attached later"), Expected);
	}
	return true;
}

// A whole image's rig is made on its residency's task behind the node's claim: the node's first update reports nothing,
// its CacheBones asking the rebind; the frame end's bind behind it reports the LOD, which launches the task. Every update
// until the task is taken passes the source pose through; the frame end behind the task's end takes it in its walk and
// binds the node behind it, and the node's next evaluation writes what the rig computes; the frame's end behind has
// nothing to take.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodePassesTheSourcePoseThroughUntilItsRigIsTaken,
	"RigLogic5.RL5.AnimNode.AWholeImagesNodePassesTheSourcePoseThroughUntilTheFrameEndBehindItsTasksEndTakesItsRigAndBindsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodePassesTheSourcePoseThroughUntilItsRigIsTaken::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Fixture.Asset.Get();
	Fixture.Mesh->AddAssetUserData(UserData);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	Fixture.Tick();

	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the node's first update reports nothing: no task"), Residency.IsValid() && !Residency->HasTaskInFlight()
		&& FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == 0u))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("the frame end's bind behind it reports the LOD once, which claims the rig: its task is in flight"),
		Residency->HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == 1u))
	{
		return false;
	}
	Fixture.Tick();
	const TArray<FTransform>& ReferencePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	const auto PassesTheSourcePoseThrough = [&Fixture, &ReferencePose]()
	{
		bool bSourcePose = Fixture.Native()->GetRigInstance() == nullptr && Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]) == nullptr;
		for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
		{
			bSourcePose &= Fixture.BoneSpace[Joint].Equals(ReferencePose[Joint], 1.0e-6);
		}
		return bSourcePose;
	};
	TestTrue(TEXT("the update behind the claim passes the source pose through"), PassesTheSourcePoseThrough());
	TestTrue(TEXT("the task ends on its worker"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }));
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	TestTrue(TEXT("the frame end behind the task's end takes the rig in its walk, waiting for nothing, and binds the node behind it"),
		!Residency->HasTaskInFlight() && Residency->GetRig().Rig.IsValid() && FNativeHost::NodeOf(*Fixture.Native()).IsBound()
		&& FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 1u && FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(*Residency) == 0u);
	Fixture.Tick();
	TestNotNull(TEXT("the node's next evaluation makes the instance"), Fixture.Native()->GetRigInstance());
	const float Values[FAuthoredRig::NumControls] = {1.0f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (Fixture.Expect(*this, Values, Expected))
	{
		Fixture.TestIsExpected(*this, TEXT("in the evaluation behind the frame end that takes the rig"), Expected);
	}

	TestTrue(TEXT("the frame's end behind the take has nothing to take and launches nothing"), !FRL5SharedRigsTestSeam::EndFrame(*Residency, FApp::GetCurrentTime()) && !Residency->HasTaskInFlight());
	Fixture.Tick();
	TestTrue(TEXT("the update behind that frame's end evaluates the same rig"), Fixture.Native()->GetRigInstance() != nullptr && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 1u);
	if (Fixture.Expect(*this, Values, Expected))
	{
		Fixture.TestIsExpected(*this, TEXT("behind the frame's end behind the take"), Expected);
	}
	return true;
}

namespace UE::RL5Module::AnimNodeTests
{
	// The finest LOD the fixture's node reported through one look at its mesh LOD, as the residency's frame end at NowSeconds
	// finds in use: two frames, each an update, an evaluation and a frame end's binds, the first drawn where the component
	// reads rendered, so its evaluation asks the look, and the second evaluating what the look's bind made. Under an
	// eviction delay of 0, with each frame's end later than the last, a LOD in use is one reported or left in that frame. bMeasured
	// holds a mesh object through the updates and the binds.
	inline int32 ReportedLODOf(Tests::FAnimNodeFixture& Fixture, FRL5Residency& Residency, bool bMeasured, double NowSeconds)
	{
		if (Fixture.Component->bRecentlyRendered)
		{
			Tests::RecordDraw(*Fixture.Component);
		}
		for (int32 Frame = 0; Frame < 2; ++Frame)
		{
			TOptional<Tests::FMeshObjectStandIn> StandIn;
			if (bMeasured)
			{
				StandIn.Emplace(*Fixture.Component);
			}
			// The frame's time, which the update stamps the LOD in use with.
			FApp::SetCurrentTime(NowSeconds);
			Fixture.AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
			StandIn.Reset();
			Fixture.Evaluate();
			if (bMeasured)
			{
				StandIn.Emplace(*Fixture.Component);
			}
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
		}
		FRL5SharedRigsTestSeam::EndFrame(Residency, NowSeconds);
		return FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
	}
}

// A node whose component a render measures reports no LOD until the component was rendered, then its mesh LOD, kept as
// the component leaves the view; an initialization of its anim instance reports none again until a render.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeReportsNoLODUntilRendered,
	"RigLogic5.RL5.AnimNode.ANodeReportsNoLODUntilItsComponentWasRendered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeReportsNoLODUntilRendered::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this, true))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const double Now = FApp::GetCurrentTime();
	Fixture.SetMeshLOD(2);
	Fixture.Component->bRecentlyRendered = false;
	{
		const FMeshObjectStandIn StandIn(*Fixture.Component);
		Fixture.AnimInstance->InitializeAnimation();
	}
	// The frame of the LOD the rig was taken ahead at.
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	TestEqual(TEXT("not yet rendered, at mesh LOD 2: no LOD"), ReportedLODOf(Fixture, *Residency, true, Now + 1.0), static_cast<int32>(INDEX_NONE));
	Fixture.Component->bRecentlyRendered = true;
	TestEqual(TEXT("rendered: its mesh LOD"), ReportedLODOf(Fixture, *Residency, true, Now + 2.0), 2);
	Fixture.Component->bRecentlyRendered = false;
	TestEqual(TEXT("out of the view again: its mesh LOD still"), ReportedLODOf(Fixture, *Residency, true, Now + 3.0), 2);
	{
		const FMeshObjectStandIn StandIn(*Fixture.Component);
		Fixture.AnimInstance->InitializeAnimation();
	}
	TestEqual(TEXT("its anim instance initialized again, not rendered since: no LOD"), ReportedLODOf(Fixture, *Residency, true, Now + 4.0), static_cast<int32>(INDEX_NONE));
	return true;
}

// The LOD of a component no render measures - no mesh object where none can render, as here, or a forced LOD -
// is real at once: the node claims its mesh LOD from its first update.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeClaimsTheEnginesLODUnmeasured,
	"RigLogic5.RL5.AnimNode.AComponentWithNoMeshObjectOrAForcedLODClaimsTheEnginesLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeClaimsTheEnginesLODUnmeasured::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this, true))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const double Now = FApp::GetCurrentTime();
	Fixture.SetMeshLOD(2);
	Fixture.Component->bRecentlyRendered = false;
	Fixture.AnimInstance->InitializeAnimation();
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	TestEqual(TEXT("no mesh object, never rendered: its mesh LOD"), ReportedLODOf(Fixture, *Residency, false, Now + 1.0), 2);

	// SetForcedLOD clamps to the mesh's LOD count, which a mesh with no render data does not declare.
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Fixture.Component->ForcedLodModel = 3;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	{
		const FMeshObjectStandIn StandIn(*Fixture.Component);
		Fixture.AnimInstance->InitializeAnimation();
	}
	TestEqual(TEXT("a forced LOD, a mesh object, never rendered: its mesh LOD"), ReportedLODOf(Fixture, *Residency, true, Now + 2.0), 2);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Fixture.Component->ForcedLodModel = 0;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	return true;
}

namespace UE::RL5Module::AnimNodeTests
{
	// A face and a body on one actor, as a LOD Sync syncs a character: the fixture's component, unregistered, owned by the
	// world fixture's actor beside that actor's own component, the body. Nothing ticks the world, so no LOD Sync writes a
	// LOD: the test sets by hand what one would have written, the face's forced LOD 0, never rendered, its mesh LOD 0. The
	// frame's end its rig was taken ahead at is ended.
	struct FSyncedFace
	{
		bool Build(FAutomationTestBase& Test)
		{
			if (!Body.BuildMesh(Test, false) || !World.Build(Test, *Body.Mesh) || !Face.BuildMesh(Test, true))
			{
				return false;
			}
			Face.BuildComponent(URL5AnimInstance::StaticClass(), 0, GetOwner());
			Face.Component->bRecentlyRendered = false;
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			Face.Component->ForcedLodModel = 1;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
			URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			Residency = Rigs != nullptr ? Rigs->GetResidency(*Face.Asset) : nullptr;
			if (!Test.TestTrue(TEXT("the face's residency"), Residency.IsValid()))
			{
				return false;
			}
			NowSeconds = FApp::GetCurrentTime();
			FRL5SharedRigsTestSeam::EndFrame(*Residency, NowSeconds);
			return true;
		}

		// A LOD Sync on the actor at auto, Driver its one Drive entry, the face listed at FaceOption where set.
		ULODSyncComponent& AddLODSync(FName Driver, TOptional<ESyncOption> FaceOption)
		{
			ULODSyncComponent* LODSync = NewObject<ULODSyncComponent>(GetOwner(), NAME_None, RF_Transient);
			LODSync->ComponentsToSync.Add(FComponentSync(Driver, ESyncOption::Drive));
			if (FaceOption.IsSet())
			{
				LODSync->ComponentsToSync.Add(FComponentSync(Face.Component->GetFName(), FaceOption.GetValue()));
			}
			return *LODSync;
		}

		AActor* GetOwner() const
		{
			return World.GetComponent()->GetOwner();
		}

		FName GetBodyName() const
		{
			return World.GetComponent()->GetFName();
		}

		// The LOD the face's node reports through its next update, behind a frame's end a second later than the last.
		int32 NextReportedLOD()
		{
			NowSeconds += 1.0;
			return ReportedLODOf(Face, *Residency, true, NowSeconds);
		}

		Tests::FAnimNodeFixture Body;
		Tests::FWorldFixture World;
		Tests::FAnimNodeFixture Face;
		const Tests::FSetByCode NoGrace{TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0};
		// ReportedLODOf sets each frame's time.
		const Tests::FSetCurrentTime Time{FApp::GetCurrentTime()};
		TSharedPtr<FRL5Residency> Residency;
		double NowSeconds = 0.0;
	};
}

// The forced LOD a LOD Sync at auto writes while no driver was rendered is a placeholder: the node reports none for it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALODSyncSeedIsNotReported,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsIsNotReportedWhileNoDriverWasRendered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeALODSyncSeedIsNotReported::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	TestEqual(TEXT("forced by a LOD Sync at auto, no driver rendered: no LOD"), Synced.NextReportedLOD(), static_cast<int32>(INDEX_NONE));
	return true;
}

// The forced LOD stands as the LOD Sync wrote it, no driver rendered; then the driver turns rendered ahead of the face's
// update, as a render landing behind the LOD Sync's tick does. The second look is the face's own draw's to ask: a face
// that is not drawn while its driver is waits for its first draw.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALODSyncsLODIsReportedFromTheUpdateBehindADriversRender,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsIsReportedFromTheUpdateBehindTheFirstThatFindsADriverRendered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeALODSyncsLODIsReportedFromTheUpdateBehindADriversRender::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	USkeletalMeshComponent* Driver = Synced.World.GetComponent();
	Driver->SetLastRenderTime(static_cast<float>(Driver->GetWorld()->GetTimeSeconds()));
	TestEqual(TEXT("the update that first finds the driver rendered: no LOD"), Synced.NextReportedLOD(), static_cast<int32>(INDEX_NONE));
	// The face drawn behind its tick: its render time moved, its bit still clear.
	UE::RL5Module::Tests::RecordDraw(*Synced.Face.Component);
	TestEqual(TEXT("the update behind it: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

// The forced LOD stands as the LOD Sync wrote it, no driver rendered; then the face itself turns rendered ahead of its
// update, as a render landing behind the LOD Sync's tick does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALODSyncsLODIsReportedFromTheUpdateBehindTheComponentsRender,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsIsReportedFromTheUpdateBehindTheFirstThatFindsItRendered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeALODSyncsLODIsReportedFromTheUpdateBehindTheComponentsRender::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	Synced.Face.Component->bRecentlyRendered = true;
	TestEqual(TEXT("the update that first finds the face rendered: no LOD"), Synced.NextReportedLOD(), static_cast<int32>(INDEX_NONE));
	TestEqual(TEXT("the update behind it: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

// The forced LOD stands as the LOD Sync wrote it and the face is rendered: a bound node drained twice into one frame end's
// binds looks twice in that frame end and stays unlatched; the look of the next frame end latches it, and the frame end
// behind looks no more.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTwoLooksInOneFrameEndLatchNoMeasuredLOD,
	"RigLogic5.RL5.AnimNode.TwoLooksInOneFrameEndLatchNoLODSyncsMeasuredLODAndALookInEachOfTwoFrameEndsDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeTwoLooksInOneFrameEndLatchNoMeasuredLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	Synced.Face.Component->bRecentlyRendered = true;
	const FMeshObjectStandIn StandIn(*Synced.Face.Component);
	const FAnimNode_RL5& Node = FNativeHost::NodeOf(*Synced.Face.Native());
	const uint32 Looks = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumLatchLooks;
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	FRL5SharedRigsTestSeam::DrainBoundNodes();
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	FRL5SharedRigsTestSeam::DrainBoundNodes();
	FRL5SharedRigsTestSeam::BindDrained();
	TestEqual(TEXT("drained twice into one frame end's binds: two looks in it"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumLatchLooks, Looks + 2u);
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the next frame end looks again: the two looks of one frame end latched nothing"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumLatchLooks, Looks + 3u);
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the frame end behind looks no more: the look of a later frame end latched it"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumLatchLooks, Looks + 3u);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALODSyncsStatedLODIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersLODSyncListsAtAStatedForcedLODIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeALODSyncsStatedLODIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive).ForcedLOD = 0;
	TestEqual(TEXT("forced by a LOD Sync's ForcedLOD 0, no driver rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

// The LOD Sync writes nothing where no Drive entry names a component of its owner.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncResolvingNoDriverListsIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsWithNoDriverResolvedIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncResolvingNoDriverListsIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(FName(TEXT("NoComponentOfTheOwner")), ESyncOption::Passive);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto resolving no driver: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

// The LOD Sync's resolution keeps a Drive entry only where it names a primitive that syncs its LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncDrivenByAPrimitiveThatSyncsNoLODListsIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsWithItsDriveEntryOnAPrimitiveThatSyncsNoLODIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncDrivenByAPrimitiveThatSyncsNoLODListsIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	const UBoxComponent* Box = NewObject<UBoxComponent>(Synced.GetOwner(), NAME_None, RF_Transient);
	Synced.AddLODSync(Box->GetFName(), ESyncOption::Passive);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto driven by a box: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncListsAsDisabledIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsAsDisabledIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncListsAsDisabledIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Disabled);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto listing it as Disabled, no driver rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncListsIsReportedAtOnceUnderForceLOD,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsIsReportedAtOnceUnderRForceLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncListsIsReportedAtOnceUnderForceLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	const UE::RL5Module::Tests::FSetByCode ForceLOD(TEXT("r.ForceLOD"), 1);
	TestNotNull(TEXT("r.ForceLOD"), ForceLOD.Variable);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto listing it, r.ForceLOD 1, no driver rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncListsIsReportedAtOnceUnderSkeletalMeshForceLOD,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersAutoLODSyncListsIsReportedAtOnceUnderRSkeletalMeshForceLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncListsIsReportedAtOnceUnderSkeletalMeshForceLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), ESyncOption::Passive);
	const UE::RL5Module::Tests::FSetByCode ForceLOD(TEXT("r.SkeletalMeshForceLOD"), 0);
	TestNotNull(TEXT("r.SkeletalMeshForceLOD"), ForceLOD.Variable);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto listing it, r.SkeletalMeshForceLOD 0, no driver rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODWithNoLODSyncIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentWhoseOwnerHasNoLODSyncIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODWithNoLODSyncIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	TestEqual(TEXT("forced, its owner with no LOD Sync, never rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAForcedLODALODSyncDoesNotListIsReportedAtOnce,
	"RigLogic5.RL5.AnimNode.AForcedLODOnAComponentItsOwnersLODSyncDoesNotListIsReportedAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAForcedLODALODSyncDoesNotListIsReportedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	FSyncedFace Synced;
	if (!Synced.Build(*this))
	{
		return false;
	}
	Synced.AddLODSync(Synced.GetBodyName(), NullOpt);
	TestEqual(TEXT("forced, its owner's LOD Sync at auto not listing it, no driver rendered: its mesh LOD"), Synced.NextReportedLOD(), 0);
	return true;
}

// A host that cannot render, a server among them, evaluates at the component's own LOD: its node binds, reports that LOD
// and writes the rig's pose at it, bit for bit the library's; a forced LOD is the component's LOD. On a host that
// renders, the unforced LOD of a component never rendered is not reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHostThatCannotRenderEvaluatesAtItsComponentsLOD,
	"RigLogic5.RL5.AnimNode.AHostThatCannotRenderBindsAndEvaluatesAtItsComponentsLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeAHostThatCannotRenderEvaluatesAtItsComponentsLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's residency and its rig of two LODs"), Shared.IsValid() && Shared->GetRigLogic().GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	if (FApp::CanEverRender())
	{
		AddInfo(TEXT("this host renders: an unforced LOD is not reported until a render; the gate's host cannot render"));
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const double Now = FApp::GetCurrentTime();
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	const float Values[FAuthoredRig::NumControls] = {1.0f, 0.0f};
	const rl5::RigLogic& Library = Shared->GetRigLogic().GetLibraryRig();
	FAnimNodeFixture::FExpected Expected;

	TestEqual(TEXT("no forced LOD: the LOD the node reports"), ReportedLODOf(Fixture, *Residency, false, Now + 1.0), FApp::CanEverRender() ? static_cast<int32>(INDEX_NONE) : 0);
	TestTrue(TEXT("no forced LOD: bound at the component's LOD"), Fixture.Native()->GetRigInstance() != nullptr && Fixture.Native()->GetRigInstance()->GetLibraryInstance().lod(0u) == 0u);
	if (!Fixture.Expect(*this, Library, 0u, TConstArrayView<FAuthoredRig>(&Fixture.Rig, 1), Values, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("no forced LOD"), Expected);

	// A forced LOD of 2 is mesh LOD 1, the predicted LOD the engine gives the component; SetForcedLOD clamps to the
	// mesh's LOD count, which a mesh with no render data does not declare.
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Fixture.Component->ForcedLodModel = 2;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	Fixture.SetMeshLOD(1);
	// The frame's update stamps the LOD it leaves ahead of the CacheBones that asks the frame end's bind, which reports the
	// forced one: under a delay of 0 the LOD left is in use at that frame's end, and out of use at a later one.
	TestEqual(TEXT("a forced LOD: the frame end of the frame that reports it finds the LOD left in use"), ReportedLODOf(Fixture, *Residency, false, Now + 2.0), 0);
	TestEqual(TEXT("a forced LOD: the LOD the node reports"), ReportedLODOf(Fixture, *Residency, false, Now + 3.0), 1);
	TestTrue(TEXT("a forced LOD: bound at the component's LOD"), Fixture.Native()->GetRigInstance() != nullptr && Fixture.Native()->GetRigInstance()->GetLibraryInstance().lod(0u) == 1u);
	if (Fixture.Expect(*this, Library, 1u, TConstArrayView<FAuthoredRig>(&Fixture.Rig, 1), Values, Expected))
	{
		// The authored rig's second LOD evaluates none of its objects.
		Expected.Rigs[0].bEvaluated = false;
		Expected.Rigs[0].bMeshActive = false;
		Fixture.TestIsExpected(*this, TEXT("a forced LOD"), Expected);
	}
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Fixture.Component->ForcedLodModel = 0;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	return true;
}

// At a rig LOD that maps no curve the node evaluates, enters no curve write and leaves every curve of its source, a
// control's and one no control reads, as the source gave it: the pose and curves bit for bit those of a twin passing the
// pose through.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARigLODThatMapsNoCurveLeavesTheCurves,
	"RigLogic5.RL5.AnimNode.ARigLODThatMapsNoCurveLeavesEveryCurveOfThePoseAsTheSourceGaveIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeARigLODThatMapsNoCurveLeavesTheCurves::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Bound;
	FAnimNodeFixture PassingThrough;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Bound.BuildMesh(*this, true, 2u) || !PassingThrough.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	Bound.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	PassingThrough.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	const FName NoControlsCurve(TEXT("NoControlReadsThisCurve"));
	for (const FAnimNodeFixture* Each : {&Bound, &PassingThrough})
	{
		Each->Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
		Each->Native()->SetControl(NoControlsCurve, 0.5f);
	}
	Bound.Tick();
	PassingThrough.Tick();

	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Bound.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	const TSharedPtr<const FRL5MeshMapping> Mapping = Shared.IsValid() ? Shared->GetMapping(*Bound.Mesh, ERL5NameCheck::Skip).Mapping : nullptr;
	if (!TestTrue(TEXT("the mesh's mapping, whose rig LOD 1 maps no morph target and no animated map"),
		Mapping.IsValid() && Mapping->GetNumLODs() == 2u && Mapping->GetLOD(FRL5RigLOD{1u}).Curves.Num() == 0))
	{
		return false;
	}
	const FAnimNode_RL5& Node = FNativeHost::NodeOf(*Bound.Native());
	const FRL5RigInstance* Evaluated = Bound.Native()->GetRigInstance();
	const auto Record = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	TestTrue(TEXT("the node is bound and its evaluation ran at rig LOD 1 to its writes"),
		Node.IsBound() && Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == 1u && Record.NumEvaluations > 0u);
	TestTrue(TEXT("it wrote no curve"), Record.NumWrittenMorphTargetCurves == 0u && Record.NumWrittenAnimatedMapCurves == 0u);
	TestTrue(TEXT("and no evaluation entered the curve write: none timed it"), Record.NumCurveWrites == 0u && Record.WriteCurvesSeconds == 0.0);
	TestFalse(TEXT("its twin is bound to no rig"), FNativeHost::NodeOf(*PassingThrough.Native()).IsBound());
	int32 NumCurves = 0;
	TestTrue(TEXT("the pose and every curve, the two set ones among them, are the twin's bit for bit"),
		Bound.HoldsThePoseAndCurvesOf(PassingThrough, NumCurves) && NumCurves >= 2 && Bound.FindCurve(NoControlsCurve) != nullptr);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeReadsTheMeshsPreviewControls,
	"RigLogic5.RL5.AnimNode.ReadsTheMeshsPreviewControls",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeReadsTheMeshsPreviewControls::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, true))
	{
		return false;
	}
	// What a person sets in the mesh's details panel: no call on the anim instance.
	URL5PreviewUserData* Preview = NewObject<URL5PreviewUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	Preview->Controls.Add(FAuthoredRig::ControlCurves()[0], 0.5f);
	Fixture.Mesh->AddAssetUserData(Preview);
	Fixture.Tick();
	const float Values[FAuthoredRig::NumControls] = {0.5f, 0.0f};
	FAnimNodeFixture::FExpected Expected;
	if (!Fixture.Expect(*this, Values, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("a control set on the mesh"), Expected);
	const UE::Anim::FCurveElement* Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[0]);
	TestTrue(TEXT("literal: the mesh's control value reaches the rig"), Curve != nullptr && Curve->Value == 0.5f);

	// A value edited on the mesh is read at the next update; one set on the instance wins over the mesh's.
	Preview->Controls.Add(FAuthoredRig::ControlCurves()[1], 0.75f);
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	Fixture.Tick();
	const float Both[FAuthoredRig::NumControls] = {1.0f, 0.75f};
	if (!Fixture.Expect(*this, Both, Expected))
	{
		return false;
	}
	Fixture.TestIsExpected(*this, TEXT("controls on the mesh and on the instance"), Expected);
	Curve = Fixture.FindCurve(FAuthoredRig::MorphTargetCurves()[1]);
	TestTrue(TEXT("literal: a value edited on the mesh is read"), Curve != nullptr && Curve->Value == 0.75f);
	return true;
}

// The node on content that stays outside the depot: a skeletal mesh and an animation of the local
// project and the DNA3 image of that mesh's rig, each named by an environment variable.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALocalMeshFollowsItsPreviewAnimation,
	"RigLogic5.RL5.AnimNode.ALocalMeshFollowsItsPreviewAnimation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5AnimNodeALocalMeshFollowsItsPreviewAnimation::RunTest(const FString& Parameters)
{
	const FString MeshPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_MESH"));
	const FString AnimationPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_ANIMATION"));
	const FString ImagePath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_DNA3"));
	if (MeshPath.IsEmpty() || AnimationPath.IsEmpty() || ImagePath.IsEmpty())
	{
		AddWarning(TEXT("skipped: RL5_TEST_MESH, RL5_TEST_ANIMATION and RL5_TEST_DNA3 name a skeletal mesh, an animation and the mesh's DNA3 image"));
		return true;
	}
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *MeshPath);
	UAnimSequenceBase* Animation = LoadObject<UAnimSequenceBase>(nullptr, *AnimationPath);
	TArray<uint8> Bytes;
	if (Mesh == nullptr || Animation == nullptr || !FFileHelper::LoadFileToArray(Bytes, *ImagePath))
	{
		AddError(TEXT("the mesh, the animation or the image named by the environment does not load"));
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = UE::RL5Module::Tests::ImportImage(*this, MoveTemp(Bytes));
	if (!Image.IsValid())
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!Asset->Import(Image.ToSharedRef()))
	{
		AddError(TEXT("the asset refuses the image"));
		return false;
	}
	UE::RL5Module::Tests::CheckLocalMesh(*this, Mesh, Animation, Asset.Get());
	return true;
}

// The wrappers against an instance of the library itself, which the fixture's expectations are read from. A
// wrapped instance given a LOD, the two controls and the driver joint's rotation, evaluated through the
// wrapped rig, holds in the control space and in every output space, bit for bit, what the library's own
// instance of that rig holds given the same - the rotation's four components each a value of its own - and
// not what one never given the rotation holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AWrappedInstanceHoldsTheBitsOfTheLibrarysOwn,
	"RigLogic5.RL5.Evaluate.AWrappedInstanceHoldsTheBitsOfTheLibrarysOwn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AWrappedInstanceHoldsTheBitsOfTheLibrarysOwn::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const TSharedPtr<FRL5RigLogic> RigLogic = Rig.Image.IsValid() ? ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), FRL5Configuration())) : nullptr;
	if (!TestTrue(TEXT("the authored rig compiles"), RigLogic.IsValid()))
	{
		return false;
	}
	const rl5::RigLogic& Library = RigLogic->GetLibraryRig();
	const TUniquePtr<FRL5RigInstance> Wrapped = FRL5RigInstance::Create(*RigLogic, 1);
	const pma::ScopedPtr<rl5::RigInstance> Own{rl5::RigInstance::create(Library, 1u)};
	const pma::ScopedPtr<rl5::RigInstance> Unturned{rl5::RigInstance::create(Library, 1u)};
	const float ControlValues[FAuthoredRig::NumControls] = {0.75f, 0.25f};
	const FQuat4f Rotation(0.1f, 0.2f, 0.4f, 0.8888194f);
	const n2io::PersistentId Driver = Rig.JointIds[FAuthoredRig::DriverJoint];
	bool bStaged = Wrapped.IsValid() && Own && Unturned && Wrapped->GetLibraryInstance().setLOD(0, 0) && Own->setLOD(0u, 0u) && Unturned->setLOD(0u, 0u);
	for (int32 Control = 0; bStaged && Control < FAuthoredRig::NumControls; ++Control)
	{
		bStaged = Wrapped->GetLibraryInstance().setControl(0u, Rig.ControlIds[Control], ControlValues[Control]) && Own->setControl(0u, Rig.ControlIds[Control], ControlValues[Control])
			&& Unturned->setControl(0u, Rig.ControlIds[Control], ControlValues[Control]);
	}
	bStaged = bStaged && Wrapped->GetLibraryInstance().setTransform(0u, Driver, rl5::fquat{Rotation.X, Rotation.Y, Rotation.Z, Rotation.W}) && Own->setTransform(0u, Driver, rl5::fquat{Rotation.X, Rotation.Y, Rotation.Z, Rotation.W});
	if (!TestTrue(TEXT("the wrapped instance and the library's own take the LOD, the controls and the rotation"), bStaged))
	{
		return false;
	}
	RigLogic->Evaluate(*Wrapped);
	Library.evaluate(Own.get());
	Library.evaluate(Unturned.get());

	static constexpr rl5::AddressSpace Spaces[] = {rl5::AddressSpace::Control, rl5::AddressSpace::Transform, rl5::AddressSpace::BlendShapeWeight, rl5::AddressSpace::AnimatedMap};
	bool bUnturnedDiffers = false;
	for (const rl5::AddressSpace Space : Spaces)
	{
		const TConstArrayView<float> OfTheWrapped = static_cast<const FRL5RigInstance&>(*Wrapped).GetValues(Space);
		const rl5::ConstArrayView<float> OfItsOwn = static_cast<const rl5::RigInstance&>(*Own).values(Space);
		const rl5::ConstArrayView<float> OfTheUnturned = static_cast<const rl5::RigInstance&>(*Unturned).values(Space);
		const SIZE_T NumBytes = static_cast<SIZE_T>(OfTheWrapped.Num()) * sizeof(float);
		TestTrue(*FString::Printf(TEXT("space %d: the wrapped instance holds the bits of the library's own"), static_cast<int32>(Space)),
			OfTheWrapped.Num() > 0 && static_cast<SIZE_T>(OfItsOwn.size()) == static_cast<SIZE_T>(OfTheWrapped.Num()) && FMemory::Memcmp(OfTheWrapped.GetData(), OfItsOwn.data(), NumBytes) == 0);
		bUnturnedDiffers = bUnturnedDiffers || (static_cast<SIZE_T>(OfTheUnturned.size()) == static_cast<SIZE_T>(OfTheWrapped.Num()) && FMemory::Memcmp(OfTheWrapped.GetData(), OfTheUnturned.data(), NumBytes) != 0);
	}
	TestTrue(TEXT("and not those of an instance never given the rotation: the rotation reaches the rig"), bUnturnedDiffers);
	return true;
}

// A rig instance is made for one lane up to the most lanes whose lane stride a view indexes, and refused, null, for no
// lane and for one lane past that bound: no refusal is fatal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ARefusedInstanceIsNullNotFatal,
	"RigLogic5.RL5.Evaluate.ARefusedInstanceIsNullNotFatal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ARefusedInstanceIsNullNotFatal::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	const TSharedPtr<FRL5RigLogic> RigLogic = Rig.Image.IsValid() ? ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), FRL5Configuration())) : nullptr;
	if (!TestTrue(TEXT("the authored rig compiles"), RigLogic.IsValid()))
	{
		return false;
	}
	const uint64 MaxLaneStride = static_cast<uint64>(MAX_int32) / rl5::kInvalidSlot;
	const uint32 MaxNumLanes = static_cast<uint32>(MaxLaneStride) - 16u;
	TestNull(TEXT("no lane: refused"), FRL5RigInstance::Create(*RigLogic, 0).Get());
	TestNull(TEXT("one lane past the bound: refused"), FRL5RigInstance::Create(*RigLogic, MaxNumLanes + 1u).Get());
	const TUniquePtr<FRL5RigInstance> Widest = FRL5RigInstance::Create(*RigLogic, MaxNumLanes);
	const uint32 LaneStride = Widest.IsValid() ? Widest->GetLibraryInstance().laneStride() : 0u;
	TestTrue(TEXT("the most lanes the bound admits: an instance whose lane stride a view indexes"),
		Widest.IsValid() && Widest->GetLibraryInstance().lanes() == MaxNumLanes && LaneStride >= MaxNumLanes && static_cast<uint64>(LaneStride) <= MaxLaneStride
		&& Widest->GetValues(rl5::AddressSpace::Control).Num() % static_cast<int32>(LaneStride) == 0);
	const TUniquePtr<FRL5RigInstance> One = FRL5RigInstance::Create(*RigLogic, 1);
	TestTrue(TEXT("one lane: an instance of one lane"), One.IsValid() && One->GetLibraryInstance().lanes() == 1u && &One->GetRigLogic() == RigLogic.Get());
	return true;
}

namespace UE::RL5Module::AnimNodeTests
{
	// What a streamed residency's first use fetched and what followed it, from its step record; EvaluatedLOD is the rig
	// LOD a node's instance evaluates, MAX_uint32 where it has none; the residency's finest mesh LOD in use and its rig's first
	// resident LOD, INDEX_NONE where none is.
	struct FFirstUseFigures
	{
		uint32 NumFirstUses = 0;
		uint32 NumFetches = 0;
		uint32 NumReservations = 0;
		uint32 NumPublishes = 0;
		uint32 NumUnitsFetched = 0;
		uint64 NumBytesFetched = 0;
		uint32 EvaluatedLOD = MAX_uint32;
		int32 FinestMeshLODInUse = INDEX_NONE;
		int32 FirstResidentRigLOD = INDEX_NONE;
	};

	inline FFirstUseFigures FiguresOf(const FRL5Residency& Residency, const FRL5RigInstance* Instance)
	{
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		FFirstUseFigures Figures;
		Figures.NumFirstUses = Record.NumFirstUses;
		Figures.NumFetches = Record.NumFetches;
		Figures.NumReservations = Record.NumReservations;
		Figures.NumPublishes = Record.NumPublishes;
		Figures.NumUnitsFetched = Record.NumUnitsFetched;
		Figures.NumBytesFetched = Record.NumBytesFetched;
		Figures.EvaluatedLOD = Instance != nullptr ? Instance->GetLibraryInstance().lod(0u) : MAX_uint32;
		const FRL5ResidencyStats Stats = Residency.GetStats();
		Figures.FinestMeshLODInUse = Stats.MinMeshLODInUse;
		Figures.FirstResidentRigLOD = Stats.FirstResidentRigLOD;
		return Figures;
	}

	// One frame as an engine frame makes it: the fixture's update and evaluation where one is handed, the game thread's
	// tasks, every read held answered, the task waited for once its reads landed, then the frame's end.
	inline void RunFrame(URL5SharedRigs& Rigs, FRL5Residency& Residency, Tests::FHeldByteSource& Held, Tests::FAnimNodeFixture* Fixture, double NowSeconds)
	{
		// The frame's time, set once ahead of its updates as the engine sets it: the clock of the update's stamp and of
		// the frame's end.
		FApp::SetCurrentTime(NowSeconds);
		if (Fixture != nullptr)
		{
			Fixture->Tick();
		}
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		if (Held.NumHeld() > 0)
		{
			Held.Release([](int32) { return n2io::ReadResult::Status::Done; });
		}
		if (!Residency.GetImage()->HasFetchInFlight())
		{
			Residency.WaitForTask();
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, NowSeconds);
	}

	// Enough frames for a first use and an arrival behind it to end on the authored rig.
	constexpr int32 NumSettlingFrames = 12;

	// The figures of two runs' residencies, every one but the LOD evaluated.
	inline bool SameRecord(const FFirstUseFigures& A, const FFirstUseFigures& B)
	{
		return A.NumFirstUses == B.NumFirstUses && A.NumFetches == B.NumFetches && A.NumReservations == B.NumReservations && A.NumPublishes == B.NumPublishes
			&& A.NumUnitsFetched == B.NumUnitsFetched && A.NumBytesFetched == B.NumBytesFetched && A.FinestMeshLODInUse == B.FinestMeshLODInUse && A.FirstResidentRigLOD == B.FirstResidentRigLOD;
	}

	// A stretch of a twin's frames, MeshLOD reported at each by the test.
	struct FReported
	{
		int32 MeshLOD = 0;
		int32 NumFrames = NumSettlingFrames;
	};

	// A stretch of a character's frames: its component's mesh LOD, the streaming state its node reads in place of its
	// mesh's (unset: the mesh's own), and the number of frames.
	struct FStep
	{
		int32 MeshLOD = 0;
		TOptional<FRL5MeshStreamingState> Streaming;
		int32 NumFrames = NumSettlingFrames;
	};

	// The oracle: a residency of its own over Bytes under Policy and Eviction, each step's LOD reported to it by the test at every
	// frame and once more behind the step's frames, as the character's update behind them reports it, the frames
	// SecondsPerFrame apart; the figures behind each step.
	inline TArray<FFirstUseFigures> TwinThrough(FAutomationTestBase& Test, Tests::FAnimNodeFixture& Fixture, TConstArrayView<uint8> Bytes, EDNA3ResidencyPolicy Policy, EDNA3EvictionPolicy Eviction, TConstArrayView<FReported> Steps, double SecondsPerFrame)
	{
		TArray<FFirstUseFigures> Figures;
		URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
		Tests::FHeldByteSource* Held = nullptr;
		const TStrongObjectPtr<UDNA3Asset> Twin(Tests::MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
		if (Rigs == nullptr || !Twin.IsValid())
		{
			Test.AddError(TEXT("the twin's asset hands out no streamed image"));
			return Figures;
		}
		const Tests::FSetCurrentTime Time(FApp::GetCurrentTime());
		Twin->bOverrideResidency = true;
		Twin->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(Policy);
		Twin->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(Eviction);
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Twin);
		if (!Residency.IsValid())
		{
			Test.AddError(TEXT("the twin's residency"));
			return Figures;
		}
		const double Now = FApp::GetCurrentTime();
		int32 Frame = 0;
		for (const FReported& Step : Steps)
		{
			for (int32 Each = 0; Each < Step.NumFrames; ++Each, ++Frame)
			{
				Residency->KeepAlive(FRL5MeshLOD{Step.MeshLOD});
				RunFrame(*Rigs, *Residency, *Held, nullptr, Now + SecondsPerFrame * static_cast<double>(Frame));
			}
			Residency->KeepAlive(FRL5MeshLOD{Step.MeshLOD});
			Figures.Add(FiguresOf(*Residency, nullptr));
		}
		return Figures;
	}

	// MeshLOD reported to the twin from its first frame.
	inline FFirstUseFigures TwinFirstUseAt(FAutomationTestBase& Test, Tests::FAnimNodeFixture& Fixture, TConstArrayView<uint8> Bytes, EDNA3ResidencyPolicy Policy, int32 MeshLOD)
	{
		const FReported Steps[] = {{MeshLOD, NumSettlingFrames}};
		const TArray<FFirstUseFigures> Figures = TwinThrough(Test, Fixture, Bytes, Policy, EDNA3EvictionPolicy::Never, Steps, 0.0);
		return Figures.Num() == 1 ? Figures[0] : FFirstUseFigures();
	}

	// A node's character spawned on a streamed asset over Bytes under Policy, Eviction and ReadAhead: its anim instance
	// initialized at mesh LOD InitializedLOD, forced to ForcedLOD from then on where it is set, a frame's end, then each
	// step's frames, SecondsPerFrame apart, each with its update and evaluation, and one update and evaluation behind them;
	// the figures behind each step.
	inline TArray<FFirstUseFigures> SpawnedThrough(FAutomationTestBase& Test, Tests::FAnimNodeFixture& Fixture, TConstArrayView<uint8> Bytes, EDNA3ResidencyPolicy Policy, EDNA3EvictionPolicy Eviction,
		EDNA3ReadAheadPolicy ReadAhead, int32 InitializedLOD, TOptional<int32> ForcedLOD, TConstArrayView<FStep> Steps, double SecondsPerFrame)
	{
		TArray<FFirstUseFigures> Figures;
		URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
		Tests::FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = Tests::MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
		if (Rigs == nullptr || Asset == nullptr)
		{
			Test.AddError(TEXT("the character's asset hands out no streamed image"));
			return Figures;
		}
		const Tests::FSetCurrentTime Time(FApp::GetCurrentTime());
		Asset->bOverrideResidency = true;
		Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(Policy);
		Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(Eviction);
		Asset->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(ReadAhead);
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
		UserData->DNA3Asset = Asset;
		Fixture.Mesh->AddAssetUserData(UserData);
		Fixture.BuildComponent(URL5AnimInstance::StaticClass(), InitializedLOD);
		if (ForcedLOD.IsSet())
		{
			// SetForcedLOD clamps to the mesh's LOD count, which a mesh with no render data does not declare. A spawn forced
			// from its first frame: its anim instance initialized under the forced LOD, its predicted LOD the seed.
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			Fixture.Component->ForcedLodModel = ForcedLOD.GetValue() + 1;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
			Fixture.AnimInstance->InitializeAnimation();
		}
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
		if (!Residency.IsValid())
		{
			Test.AddError(TEXT("the character's residency"));
			return Figures;
		}
		const double Now = FApp::GetCurrentTime();
		// The initialization's frame end: the character made after its world's tick, as a driver or a spawn late in the
		// frame makes it.
		FApp::SetCurrentTime(Now);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		int32 Frame = 0;
		bool bStreamingSet = false;
		for (const FStep& Step : Steps)
		{
			Fixture.SetMeshLOD(Step.MeshLOD);
			if ((bStreamingSet || Step.Streaming.IsSet()) && !Fixture.Native()->SetStreamingState(Step.Streaming.GetPtrOrNull()))
			{
				Test.AddError(TEXT("the character's node has no binding to read a streaming state"));
				break;
			}
			bStreamingSet = Step.Streaming.IsSet();
			for (int32 Each = 0; Each < Step.NumFrames; ++Each, ++Frame)
			{
				RunFrame(*Rigs, *Residency, *Held, &Fixture, Now + SecondsPerFrame * static_cast<double>(Frame));
			}
			Fixture.Tick();
			Figures.Add(FiguresOf(*Residency, Fixture.Native()->GetRigInstance()));
		}
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		Fixture.Component->ForcedLodModel = 0;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		return Figures;
	}

	// UpdatedLOD reported by the character's updates from its first frame, its mesh's own streaming state read.
	inline FFirstUseFigures SpawnedFirstUse(FAutomationTestBase& Test, Tests::FAnimNodeFixture& Fixture, TConstArrayView<uint8> Bytes, EDNA3ResidencyPolicy Policy, int32 InitializedLOD, TOptional<int32> ForcedLOD, int32 UpdatedLOD)
	{
		const FStep Steps[] = {{UpdatedLOD, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}};
		const TArray<FFirstUseFigures> Figures = SpawnedThrough(Test, Fixture, Bytes, Policy, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, InitializedLOD, ForcedLOD, Steps, 0.0);
		return Figures.Num() == 1 ? Figures[0] : FFirstUseFigures();
	}
}

// A character initialized at mesh LOD 2 whose first update finds LOD 1 takes ONE first use, at LOD 1, and no arrival:
// one fetch, no reservation, no publish, the units and bytes of its twin's first use with LOD 1 reported, and its node evaluates
// rig LOD 1. Its initialization reports no LOD: the LOD it reads is the tick's before it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAFirstUseIsLaunchedAtTheFirstUpdatesLOD,
	"RigLogic5.RL5.AnimNode.AFirstUseIsLaunchedAtTheLODTheFirstUpdateReportsWithNoArrival",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAFirstUseIsLaunchedAtTheFirstUpdatesLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	const FFirstUseFigures Twin = TwinFirstUseAt(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 1);
	const FFirstUseFigures Spawned = SpawnedFirstUse(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 2, TOptional<int32>(), 1);
	TestTrue(TEXT("premise: the twin's one first use fetched units"), Twin.NumFirstUses == 1u && Twin.NumFetches == 1u && Twin.NumUnitsFetched > 0u);
	TestEqual(TEXT("one first use"), Spawned.NumFirstUses, 1u);
	TestEqual(TEXT("one fetch"), Spawned.NumFetches, 1u);
	TestEqual(TEXT("no reservation: no arrival"), Spawned.NumReservations, 0u);
	TestEqual(TEXT("no publish: no arrival"), Spawned.NumPublishes, 0u);
	TestTrue(TEXT("the units and bytes of the twin's first use at LOD 1"), Spawned.NumUnitsFetched == Twin.NumUnitsFetched && Spawned.NumBytesFetched == Twin.NumBytesFetched);
	TestEqual(TEXT("evaluated at rig LOD 1"), Spawned.EvaluatedLOD, 1u);
	return true;
}

// A character forced to LOD 1 from its first frame - its anim instance initialized under the forced LOD, its predicted
// LOD the seed 0 until its component's tick applies the force - takes ONE first use, at LOD 1: it fetches the units and
// bytes of its twin's first use with LOD 1 reported, fewer than LOD 0's, and evaluates rig LOD 1.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASpawnForcedToALODFetchesThatLODAlone,
	"RigLogic5.RL5.AnimNode.ASpawnForcedToALODFetchesThatLODsUnitsAloneAtItsFirstUse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASpawnForcedToALODFetchesThatLODAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	const FFirstUseFigures AtLOD0 = TwinFirstUseAt(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 0);
	const FFirstUseFigures AtLOD1 = TwinFirstUseAt(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 1);
	if (!TestTrue(TEXT("premise: a first use at LOD 0 fetches more units than one at LOD 1"), AtLOD0.NumUnitsFetched > AtLOD1.NumUnitsFetched && AtLOD1.NumUnitsFetched > 0u))
	{
		return false;
	}
	const FFirstUseFigures Spawned = SpawnedFirstUse(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 0, TOptional<int32>(1), 1);
	TestTrue(TEXT("one first use, one fetch, no arrival"), Spawned.NumFirstUses == 1u && Spawned.NumFetches == 1u && Spawned.NumReservations == 0u && Spawned.NumPublishes == 0u);
	TestTrue(TEXT("the units and bytes of LOD 1's first use, none of LOD 0's"), Spawned.NumUnitsFetched == AtLOD1.NumUnitsFetched && Spawned.NumBytesFetched == AtLOD1.NumBytesFetched);
	TestEqual(TEXT("evaluated at rig LOD 1"), Spawned.EvaluatedLOD, 1u);
	return true;
}

// An Eager asset's character keeps Eager's meaning: its one first use, launched at its first update's report of LOD 1,
// asks LOD 0 - the units and bytes of its twin's first use with LOD 0 reported - with no arrival, and its node evaluates rig LOD 1.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnEagerFirstUseAsksLOD0,
	"RigLogic5.RL5.AnimNode.AnEagerFirstUseLaunchedAtTheFirstUpdatesReportAsksLOD0",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnEagerFirstUseAsksLOD0::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	const FFirstUseFigures AtLOD0 = TwinFirstUseAt(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, 0);
	const FFirstUseFigures Spawned = SpawnedFirstUse(*this, Fixture, Bytes, EDNA3ResidencyPolicy::Eager, 2, TOptional<int32>(), 1);
	TestTrue(TEXT("premise: the twin's first use at LOD 0 fetched units"), AtLOD0.NumFirstUses == 1u && AtLOD0.NumUnitsFetched > 0u);
	TestTrue(TEXT("one first use, one fetch, no arrival"), Spawned.NumFirstUses == 1u && Spawned.NumFetches == 1u && Spawned.NumReservations == 0u && Spawned.NumPublishes == 0u);
	TestTrue(TEXT("the units and bytes of LOD 0's first use"), Spawned.NumUnitsFetched == AtLOD0.NumUnitsFetched && Spawned.NumBytesFetched == AtLOD0.NumBytesFetched);
	TestEqual(TEXT("evaluated at rig LOD 1"), Spawned.EvaluatedLOD, 1u);
	return true;
}

// A node whose component a render measures and never rendered reports no LOD: frame after frame its residency launches
// nothing and fetches nothing, holds no rig and keeps the component as its asker, and the node passes the source pose
// through. Its first update behind a render reports its mesh LOD, and the frames behind it take one first use at that LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANeverRealLODLaunchesNothing,
	"RigLogic5.RL5.AnimNode.ANodeWhoseLODIsNeverRealLaunchesNothingAndHoldsNoRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANeverRealLODLaunchesNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	Fixture.Mesh->AddAssetUserData(UserData);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	Fixture.Component->bRecentlyRendered = false;
	{
		const FMeshObjectStandIn StandIn(*Fixture.Component);
		Fixture.AnimInstance->InitializeAnimation();
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	bool bNothingReported = true;
	for (int32 Frame = 0; Frame < NumSettlingFrames; ++Frame)
	{
		bNothingReported &= ReportedLODOf(Fixture, *Residency, true, Now + static_cast<double>(Frame)) == INDEX_NONE;
	}
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	TestTrue(TEXT("never rendered: no LOD reported at any frame's end"), bNothingReported);
	TestTrue(TEXT("nothing launched, nothing fetched, no rig"),
		!Residency->HasTaskInFlight() && Held->NumFlushes == 0 && Record.NumFetches == 0u && Record.NumFirstUses == 0u && !Residency->GetRig().Rig.IsValid());
	TestEqual(TEXT("the component kept as the residency's asker"), FRL5SharedRigsTestSeam::GetNumComponents(*Residency), 1);
	TestNull(TEXT("the node holds no rig instance: it passes the source pose through"), Fixture.Native()->GetRigInstance());

	Fixture.Component->bRecentlyRendered = true;
	const double Rendered = Now + static_cast<double>(NumSettlingFrames);
	TestEqual(TEXT("rendered: its next look reports its mesh LOD"), ReportedLODOf(Fixture, *Residency, true, Rendered), 1);
	for (int32 Frame = 0; Frame < NumSettlingFrames; ++Frame)
	{
		RunFrame(*Rigs, *Residency, *Held, &Fixture, Rendered);
	}
	Fixture.Tick();
	const FFirstUseFigures Figures = FiguresOf(*Residency, Fixture.Native()->GetRigInstance());
	TestTrue(TEXT("behind the render: one first use, one fetch, no arrival"), Figures.NumFirstUses == 1u && Figures.NumFetches == 1u && Figures.NumReservations == 0u && Figures.NumPublishes == 0u);
	TestEqual(TEXT("evaluated at rig LOD 1"), Figures.EvaluatedLOD, 1u);
	return true;
}

namespace UE::RL5Module::AnimNodeTests
{
	inline TOptional<FRL5MeshStreamingState> StreamingState(int32 RequestedFirstLOD, int32 ResidentFirstLOD)
	{
		return TOptional<FRL5MeshStreamingState>(FRL5MeshStreamingState{FRL5MeshLOD{RequestedFirstLOD}, FRL5MeshLOD{ResidentFirstLOD}});
	}
}

// The engine's state of a mesh by the asset's LOD index - AssetLODBias + MaxNumLODs less a number of LODs counted from the
// coarsest -, and the LOD a real mesh LOD's report widens to: the requested first LOD where it is finer than the resident
// one and than the mesh LOD; never coarser than the mesh LOD, and finer only as far as the request.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeLODToReportOfAStreamingState,
	"RigLogic5.RL5.AnimNode.ARealLODsReportWidensToTheFinerLODItsMeshsStreamingRequestsAndNoFurther",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeLODToReportOfAStreamingState::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::AnimNodeTests;

	TestFalse(TEXT("a cleared state is no state"), ToMeshStreamingState(FStreamableRenderResourceState()).IsSet());
	// An asset of four LODs whose first a cook left out: three in the resource, LOD 3 resident, LODs 2 and 3 requested.
	FStreamableRenderResourceState Streamed;
	Streamed.bSupportsStreaming = 1;
	Streamed.NumNonStreamingLODs = 1;
	Streamed.NumNonOptionalLODs = 3;
	Streamed.MaxNumLODs = 3;
	Streamed.AssetLODBias = 1;
	Streamed.NumResidentLODs = 1;
	Streamed.NumRequestedLODs = 2;
	const TOptional<FRL5MeshStreamingState> Read = ToMeshStreamingState(Streamed);
	TestTrue(TEXT("the asset's indices: requested first LOD 1 + 3 - 2 = 2, resident first LOD 1 + 3 - 1 = 3"),
		Read.IsSet() && Read->RequestedFirstLOD.Value == 2 && Read->ResidentFirstLOD.Value == 3);
	TestEqual(TEXT("mesh LOD 3 under that request reports LOD 2"), LODToReportOf(FRL5MeshLOD{3}, Read).Value, 2);
	// A mesh no streaming drives: every LOD resident from its load, nothing requested beyond them.
	FStreamableRenderResourceState Whole;
	Whole.MaxNumLODs = 3;
	Whole.NumNonStreamingLODs = 3;
	Whole.NumNonOptionalLODs = 3;
	Whole.NumResidentLODs = 3;
	Whole.NumRequestedLODs = 3;
	const TOptional<FRL5MeshStreamingState> ReadWhole = ToMeshStreamingState(Whole);
	TestTrue(TEXT("a mesh that does not stream: requested and resident first LOD 0"), ReadWhole.IsSet() && ReadWhole->RequestedFirstLOD.Value == 0 && ReadWhole->ResidentFirstLOD.Value == 0);
	TestEqual(TEXT("a mesh that does not stream reports its mesh LOD"), LODToReportOf(FRL5MeshLOD{2}, ReadWhole).Value, 2);

	TestEqual(TEXT("no state: the mesh LOD"), LODToReportOf(FRL5MeshLOD{2}, TOptional<FRL5MeshStreamingState>()).Value, 2);
	TestEqual(TEXT("requested equal to resident: the mesh LOD"), LODToReportOf(FRL5MeshLOD{2}, StreamingState(2, 2)).Value, 2);
	TestEqual(TEXT("requested finer than resident by one: the requested LOD"), LODToReportOf(FRL5MeshLOD{2}, StreamingState(1, 2)).Value, 1);
	TestEqual(TEXT("by two: the requested LOD, none finer"), LODToReportOf(FRL5MeshLOD{2}, StreamingState(0, 2)).Value, 0);
	TestEqual(TEXT("a request coarser than the mesh LOD: the mesh LOD, never coarser"), LODToReportOf(FRL5MeshLOD{0}, StreamingState(1, 2)).Value, 0);
	TestEqual(TEXT("a streaming out, requested coarser than resident: the mesh LOD"), LODToReportOf(FRL5MeshLOD{1}, StreamingState(2, 1)).Value, 1);
	return true;
}

// A character at mesh LOD 2 whose mesh's streaming asks LOD 1 beyond its resident LOD 2 has the rig of LOD 1 made before
// its first update at LOD 1, which evaluates it at once. Its step record, derived: the first use at LOD 2 (one first use,
// one fetch), then the request's arrival of LOD 1 (one fetch, one reservation, one publish): first uses 1, fetches 2,
// reservations 1, publishes 1, the units and bytes of its twin with 2 and then 1 reported; the update at LOD 1 behind it fetches,
// reserves and publishes nothing. While the request stands its updates at LOD 2 evaluate LOD 2.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAStreamingRequestMakesTheFinerLODsRigAhead,
	"RigLogic5.RL5.AnimNode.AMeshsStreamingRequestForAFinerLODMakesItsRigBeforeTheFirstUpdateAtIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAStreamingRequestMakesTheFinerLODsRigAhead::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	const FReported Reported[] = {{2, NumSettlingFrames}, {1, NumSettlingFrames}, {1, 0}};
	const TArray<FFirstUseFigures> Twin = TwinThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, Reported, 0.0);
	const FStep Steps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {2, StreamingState(1, 2), NumSettlingFrames}, {1, StreamingState(1, 1), 0}};
	const TArray<FFirstUseFigures> Spawned = SpawnedThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), Steps, 0.0);
	if (!TestTrue(TEXT("three steps each"), Twin.Num() == 3 && Spawned.Num() == 3))
	{
		return false;
	}
	TestTrue(TEXT("premise: no request, a first use at LOD 2 alone"), Spawned[0].NumFirstUses == 1u && Spawned[0].NumFetches == 1u && Spawned[0].NumReservations == 0u && Spawned[0].EvaluatedLOD == 2u);
	// The authored rig lists no unit at LOD 1 or 2, and an arrival asks no Singleton: the arrival of LOD 1 reads nothing.
	TestTrue(TEXT("the request: one more fetch, the arrival of LOD 1, reading no unit, reserved and published"),
		Spawned[1].NumFirstUses == 1u && Spawned[1].NumFetches == 2u && Spawned[1].NumReservations == 1u && Spawned[1].NumPublishes == 1u && Spawned[1].NumUnitsFetched == Spawned[0].NumUnitsFetched);
	TestTrue(TEXT("the request's figures are those of its twin with LOD 1 reported"), SameRecord(Spawned[1], Twin[1]) && Spawned[1].FirstResidentRigLOD == 1);
	TestEqual(TEXT("its updates at LOD 2 evaluate LOD 2 while the request stands"), Spawned[1].EvaluatedLOD, 2u);
	TestTrue(TEXT("the first update at LOD 1 fetches, reserves and publishes nothing"), SameRecord(Spawned[2], Spawned[1]) && SameRecord(Spawned[2], Twin[2]));
	TestEqual(TEXT("the first update at LOD 1 evaluates rig LOD 1"), Spawned[2].EvaluatedLOD, 1u);
	return true;
}

// A request the engine withdraws before its LOD was resident narrows the report as a LOD change does: the arrival its
// frame's end issued publishes, and the LOD goes out of use the eviction delay behind its last report and is retired under
// WhenUnused, figure for figure as its twin with LOD 1 reported for one frame; the frame of the request issues the arrival at its
// end, one frame behind the twin's report, which issues it mid-frame.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAWithdrawnStreamingRequestNarrows,
	"RigLogic5.RL5.AnimNode.AStreamingRequestWithdrawnNarrowsTheReportAsALODChangeDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAWithdrawnStreamingRequestNarrows::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	// A second a frame: the eviction delay runs out within the last step.
	const double SecondsPerFrame = 1.0;
	const FReported Reported[] = {{2, NumSettlingFrames}, {1, 1}, {2, NumSettlingFrames}};
	const TArray<FFirstUseFigures> Twin = TwinThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused, Reported, SecondsPerFrame);
	const FStep Steps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {2, StreamingState(1, 2), 1}, {2, StreamingState(2, 2), NumSettlingFrames}};
	const TArray<FFirstUseFigures> Spawned = SpawnedThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), Steps, SecondsPerFrame);
	if (!TestTrue(TEXT("three steps each"), Twin.Num() == 3 && Spawned.Num() == 3))
	{
		return false;
	}
	TestTrue(TEXT("premise: the twin's arrival was issued and its LOD retired behind the delay"), Twin[1].NumFetches == 2u && Twin[2].FirstResidentRigLOD == 2 && Twin[2].FinestMeshLODInUse == 2);
	TestTrue(TEXT("each step's figures are the twin's"), SameRecord(Spawned[0], Twin[0]) && SameRecord(Spawned[2], Twin[2]));
	TestTrue(TEXT("the request's frame: the twin's fetches and LOD in use, the arrival issued at its end"),
		Spawned[1].NumFetches == Twin[1].NumFetches && Spawned[1].FinestMeshLODInUse == Twin[1].FinestMeshLODInUse);
	TestTrue(TEXT("withdrawn: LOD 2 in use, the rig back at LOD 2, evaluated at LOD 2"), Spawned[2].FinestMeshLODInUse == 2 && Spawned[2].FirstResidentRigLOD == 2 && Spawned[2].EvaluatedLOD == 2u);
	return true;
}

// A mesh that does not stream - every LOD resident from its load - and a mesh whose state the engine holds none of report
// what the update finds: figure for figure, the same LOD change from 2 to 1 under both and under the twin with it reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMeshThatDoesNotStreamReportsItsLOD,
	"RigLogic5.RL5.AnimNode.AMeshThatDoesNotStreamOrHasNoStreamingStateReportsTheLODItsUpdateFinds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMeshThatDoesNotStreamReportsItsLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Whole;
	FAnimNodeFixture Unread;
	if (!Whole.BuildMesh(*this, false, 3u) || !Unread.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Whole.Rig.Image->GetBytes());
	const TArray<uint8> UnreadBytes(Unread.Rig.Image->GetBytes());
	if (!TestTrue(TEXT("premise: the two fixtures author the same bytes"), Bytes == UnreadBytes))
	{
		return false;
	}
	const FReported Reported[] = {{2, NumSettlingFrames}, {1, NumSettlingFrames}};
	const TArray<FFirstUseFigures> Twin = TwinThrough(*this, Whole, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, Reported, 0.0);
	const FStep WholeSteps[] = {{2, StreamingState(0, 0), NumSettlingFrames}, {1, StreamingState(0, 0), NumSettlingFrames}};
	const FStep UnreadSteps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {1, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}};
	const TArray<FFirstUseFigures> OfWhole = SpawnedThrough(*this, Whole, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), WholeSteps, 0.0);
	const TArray<FFirstUseFigures> OfUnread = SpawnedThrough(*this, Unread, UnreadBytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), UnreadSteps, 0.0);
	if (!TestTrue(TEXT("two steps each"), Twin.Num() == 2 && OfWhole.Num() == 2 && OfUnread.Num() == 2))
	{
		return false;
	}
	TestFalse(TEXT("premise: the engine holds no streaming state of a mesh with no render data"), ToMeshStreamingState(Unread.Mesh->GetStreamableResourceState()).IsSet());
	for (int32 Step = 0; Step < 2; ++Step)
	{
		TestTrue(*FString::Printf(TEXT("step %d: the mesh that does not stream, the mesh with no state and the twin, figure for figure"), Step),
			SameRecord(OfWhole[Step], Twin[Step]) && SameRecord(OfUnread[Step], Twin[Step]) && OfWhole[Step].EvaluatedLOD == OfUnread[Step].EvaluatedLOD);
	}
	TestTrue(TEXT("the LOD change is an arrival at the update that finds LOD 1"), OfWhole[1].NumFetches == 2u && OfWhole[1].NumPublishes == 1u && OfWhole[1].EvaluatedLOD == 1u);
	return true;
}

// Eager keeps its meaning under a request, whatever its read-ahead policy: its one first use asks LOD 0, no arrival
// follows, and every step's fetches, units, bytes, rig LODs, LOD in use and LOD evaluated are those of the same character
// with no request, and those of the character under the request whose read-ahead policy is Never: a rig whole from the
// limit's finest LOD has no arrival a request could make due, so its residency reads none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnEagerCharacterUnderAStreamingRequest,
	"RigLogic5.RL5.AnimNode.AnEagerCharacterUnderAStreamingRequestFetchesWhatItFetchesWithoutOneUnderEitherReadAheadPolicy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnEagerCharacterUnderAStreamingRequest::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Requested;
	FAnimNodeFixture Unrequested;
	FAnimNodeFixture NotReadAhead;
	if (!Requested.BuildMesh(*this, false, 3u) || !Unrequested.BuildMesh(*this, false, 3u) || !NotReadAhead.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Requested.Rig.Image->GetBytes());
	const TArray<uint8> UnrequestedBytes(Unrequested.Rig.Image->GetBytes());
	const TArray<uint8> NotReadAheadBytes(NotReadAhead.Rig.Image->GetBytes());
	if (!TestTrue(TEXT("premise: the three fixtures author the same bytes"), Bytes == UnrequestedBytes && Bytes == NotReadAheadBytes))
	{
		return false;
	}
	const FFirstUseFigures AtLOD0 = TwinFirstUseAt(*this, Requested, Bytes, EDNA3ResidencyPolicy::OnDemand, 0);
	const FStep RequestedSteps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {2, StreamingState(1, 2), NumSettlingFrames}, {1, StreamingState(1, 1), 0}};
	const FStep UnrequestedSteps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {1, TOptional<FRL5MeshStreamingState>(), 0}};
	const TArray<FFirstUseFigures> With = SpawnedThrough(*this, Requested, Bytes, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), RequestedSteps, 0.0);
	const TArray<FFirstUseFigures> Without = SpawnedThrough(*this, Unrequested, UnrequestedBytes, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 2, TOptional<int32>(), UnrequestedSteps, 0.0);
	const TArray<FFirstUseFigures> Unread = SpawnedThrough(*this, NotReadAhead, NotReadAheadBytes, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, 2, TOptional<int32>(), RequestedSteps, 0.0);
	if (!TestTrue(TEXT("three steps each"), With.Num() == 3 && Without.Num() == 3 && Unread.Num() == 3))
	{
		return false;
	}
	for (int32 Step = 0; Step < 3; ++Step)
	{
		TestTrue(*FString::Printf(TEXT("step %d: under the request, Never fetches and evaluates what When Mesh Streams does"), Step),
			SameRecord(Unread[Step], With[Step]) && Unread[Step].EvaluatedLOD == With[Step].EvaluatedLOD);
	}
	TestTrue(TEXT("one first use of LOD 0's units, no arrival"), With[2].NumFirstUses == 1u && With[2].NumFetches == 1u && With[2].NumReservations == 0u && With[2].NumPublishes == 0u
		&& With[2].NumUnitsFetched == AtLOD0.NumUnitsFetched && With[2].NumBytesFetched == AtLOD0.NumBytesFetched);
	TestTrue(TEXT("no request is read: LOD 2 in use with it and without it"), With[1].FinestMeshLODInUse == 2 && Without[1].FinestMeshLODInUse == 2);
	for (int32 Step = 0; Step < 3; ++Step)
	{
		FFirstUseFigures Fetched = With[Step];
		Fetched.FinestMeshLODInUse = Without[Step].FinestMeshLODInUse;
		TestTrue(*FString::Printf(TEXT("step %d: what the character with no request fetches and evaluates"), Step),
			SameRecord(Fetched, Without[Step]) && With[Step].EvaluatedLOD == Without[Step].EvaluatedLOD);
	}
	return true;
}

// Two characters of one mesh and one DNA3 asset - one residency -, the near one at LOD 1 and the far one at LOD 2 under
// the mesh's request for LOD 1: the far one's widened report is the near one's LOD, so the widening costs nothing - the
// residency fetches once and makes one rig: the figures of the twin with LOD 1 reported, and the two nodes' instances of one rig,
// each at its own LOD. It pins a cost that is absent, so it holds without the widening too.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTwoCharactersOfOneMeshUnderARequest,
	"RigLogic5.RL5.AnimNode.AFarCharactersWidenedReportOnTheMeshOfANearOneMakesNoSecondFetchOrRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTwoCharactersOfOneMeshUnderARequest::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Near;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Near.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Near.Rig.Image->GetBytes());
	const FFirstUseFigures AtLOD1 = TwinFirstUseAt(*this, Near, Bytes, EDNA3ResidencyPolicy::OnDemand, 1);
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(Near.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	Asset->bOverrideResidency = true;
	Asset->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::WhenMeshStreams);
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Near.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	Near.Mesh->AddAssetUserData(UserData);
	FAnimNodeFixture Far;
	Far.Rig = Near.Rig;
	Far.Prefixes = Near.Prefixes;
	Far.Skeleton.Reset(Near.Skeleton.Get());
	Far.Mesh.Reset(Near.Mesh.Get());
	Near.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	Far.BuildComponent(URL5AnimInstance::StaticClass(), 2);
	const FRL5MeshStreamingState Request{FRL5MeshLOD{1}, FRL5MeshLOD{2}};
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("one residency, both nodes reading the mesh's request"), Residency.IsValid() && Near.Native()->SetStreamingState(&Request) && Far.Native()->SetStreamingState(&Request)))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	for (int32 Frame = 0; Frame < NumSettlingFrames; ++Frame)
	{
		Near.Tick();
		RunFrame(*Rigs, *Residency, *Held, &Far, Now);
	}
	Near.Tick();
	Far.Tick();
	const FFirstUseFigures OfNear = FiguresOf(*Residency, Near.Native()->GetRigInstance());
	const FFirstUseFigures OfFar = FiguresOf(*Residency, Far.Native()->GetRigInstance());
	TestTrue(TEXT("one first use, one fetch, no arrival: the figures of the twin with LOD 1 reported"), OfNear.NumFirstUses == 1u && OfNear.NumFetches == 1u && OfNear.NumReservations == 0u && OfNear.NumPublishes == 0u
		&& OfNear.NumUnitsFetched == AtLOD1.NumUnitsFetched && OfNear.NumBytesFetched == AtLOD1.NumBytesFetched);
	const FRL5RigInstance* NearInstance = Near.Native()->GetRigInstance();
	const FRL5RigInstance* FarInstance = Far.Native()->GetRigInstance();
	TestTrue(TEXT("one rig: two instances of it"), NearInstance != nullptr && FarInstance != nullptr && NearInstance != FarInstance && &NearInstance->GetRigLogic() == &FarInstance->GetRigLogic());
	TestTrue(TEXT("each evaluates its own LOD: the near one 1, the far one 2"), OfNear.EvaluatedLOD == 1u && OfFar.EvaluatedLOD == 2u);
	return true;
}

// Under Never, a hundred heads of one streamed asset standing at mesh LOD 2, its rig lacking the finer LODs its limit
// allows, cost the frame ends what heads at mesh LOD 0 do: over sixteen frame ends, every head updated and evaluated, no
// frame end walks - none lists the residency - and none visits it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHundredHeadsAtACoarseLODWithNoReadAheadAreNeverVisited,
	"RigLogic5.RL5.AnimNode.AHundredHeadsStandingAtMeshLOD2UnderReadAheadPolicyNeverAreListedWalkedAndVisitedByNoFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHundredHeadsAtACoarseLODWithNoReadAheadAreNeverVisited::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	constexpr int32 NumHeads = 100;
	FAnimNodeFixture First;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !First.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(First.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(First.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	Asset->bOverrideResidency = true;
	Asset->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::Never);
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(First.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	First.Mesh->AddAssetUserData(UserData);
	TArray<TUniquePtr<FAnimNodeFixture>> Heads;
	for (int32 Head = 0; Head < NumHeads; ++Head)
	{
		TUniquePtr<FAnimNodeFixture> Made = MakeUnique<FAnimNodeFixture>();
		Made->Rig = First.Rig;
		Made->Prefixes = First.Prefixes;
		Made->Skeleton.Reset(First.Skeleton.Get());
		Made->Mesh.Reset(First.Mesh.Get());
		Made->BuildComponent(URL5AnimInstance::StaticClass(), 2);
		Heads.Add(MoveTemp(Made));
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("one residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	const auto RunCrowdFrame = [&Heads, Rigs, &Residency, Held, Now]()
	{
		for (const TUniquePtr<FAnimNodeFixture>& Head : Heads)
		{
			Head->Tick();
		}
		RunFrame(*Rigs, *Residency, *Held, nullptr, Now);
	};
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	for (int32 Frame = 0; Frame < NumSettlingFrames; ++Frame)
	{
		RunCrowdFrame();
	}
	const FFirstUseFigures Settled = FiguresOf(*Residency, Heads[0]->Native()->GetRigInstance());
	if (!TestTrue(TEXT("premise: one first use, the rig at LOD 2 alone, evaluated at LOD 2"),
		Settled.NumFirstUses == 1u && Settled.NumFetches == 1u && Settled.FirstResidentRigLOD == 2 && Settled.EvaluatedLOD == 2u))
	{
		return false;
	}
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		RunCrowdFrame();
	}
	TestEqual(TEXT("sixteen frame ends walk nothing: none lists the residency"), FRL5SharedRigsTestSeam::GetNumWalks(*Rigs), Walks);
	TestEqual(TEXT("sixteen frame ends visit no residency"), FRL5SharedRigsTestSeam::GetNumVisits(*Rigs), Visits);
	return true;
}

// Two heads of one streamed asset on one mesh, initialized in one frame ahead of its frame end: the first head's
// initialization bind makes the asset's residency and claims the mesh with its capture; the second head's finds both and
// makes neither again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASecondHeadInTheFirstsFrameMakesNoResidencyAndCapturesNoMesh,
	"RigLogic5.RL5.AnimNode.ASecondHeadOfAnAssetInitializedInTheFrameOfTheFirstMakesNoResidencyAndCapturesNoMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASecondHeadInTheFirstsFrameMakesNoResidencyAndCapturesNoMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;

	FAnimNodeFixture First;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !First.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(First.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(First.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(First.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	First.Mesh->AddAssetUserData(UserData);
	First.BuildComponent(URL5AnimInstance::StaticClass(), 2);
	// Held, so a residency made in its place could not take its address. One the lookup made itself would hold no claim.
	const TSharedPtr<FRL5Residency> MadeByTheFirst = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the first head's initialization makes the asset's residency"), MadeByTheFirst.IsValid()))
	{
		return false;
	}
	const TArray<TWeakPtr<const FRL5MeshCapture>> FirstClaims = FRL5SharedRigsTestSeam::GetClaimedCaptures(*MadeByTheFirst);
	if (!TestTrue(TEXT("and claims its mesh with its capture"), FirstClaims.Num() == 1 && FirstClaims[0].IsValid()))
	{
		return false;
	}
	const uint32 Lookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	FAnimNodeFixture Second;
	Second.Rig = First.Rig;
	Second.Prefixes = First.Prefixes;
	Second.Skeleton.Reset(First.Skeleton.Get());
	Second.Mesh.Reset(First.Mesh.Get());
	Second.BuildComponent(URL5AnimInstance::StaticClass(), 2);
	TestTrue(TEXT("premise: the second head's initialization binds, looking the residency up"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) > Lookups);
	TestTrue(TEXT("the second head's initialization makes no residency: the first head's stands"), Rigs->GetResidency(*Asset) == MadeByTheFirst);
	const TArray<TWeakPtr<const FRL5MeshCapture>> SecondClaims = FRL5SharedRigsTestSeam::GetClaimedCaptures(*MadeByTheFirst);
	TestTrue(TEXT("and captures no mesh: the one claim holds the first head's capture"), SecondClaims.Num() == 1 && SecondClaims[0].IsValid() && SecondClaims[0].Pin() == FirstClaims[0].Pin());
	return true;
}

// Two heads of one streamed asset on one mesh, the second initialized while the first head's first use is out, its
// fetch's reads held: the first use took the first head's claim, so the second head's initialization captures the mesh
// again. The reads landed, the one first use makes the rig both heads evaluate, and the take keeps no
// claim: the second capture ends on the release's worker.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASecondHeadWhileTheFirstUseIsOutCapturesTheMeshAgain,
	"RigLogic5.RL5.AnimNode.ASecondHeadInitializedWhileItsAssetsFirstUseIsOutCapturesTheMeshAgainAndTheFirstUseMakesTheOneRigWithNoClaimLeft",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASecondHeadWhileTheFirstUseIsOutCapturesTheMeshAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture First;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !First.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(First.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	UDNA3Asset* Asset = MakeHeldAsset(First.Rig.Image.ToSharedRef(), Bytes, Held);
	if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the held source"), Held))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(First.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset;
	First.Mesh->AddAssetUserData(UserData);
	First.BuildComponent(URL5AnimInstance::StaticClass(), 2);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the first head's initialization makes the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	for (int32 Frame = 0; Frame < NumSettlingFrames && !Residency->HasFirstUseInFlight(); ++Frame)
	{
		First.Tick();
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
	if (!TestTrue(TEXT("premise: the first use is out, its fetch's reads held, the first head's claim taken into it"), Residency->HasFirstUseInFlight() && Held->NumHeld() > 0
		&& FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency).Num() == 0))
	{
		return false;
	}
	FAnimNodeFixture Second;
	Second.Rig = First.Rig;
	Second.Prefixes = First.Prefixes;
	Second.Skeleton.Reset(First.Skeleton.Get());
	Second.Mesh.Reset(First.Mesh.Get());
	Second.BuildComponent(URL5AnimInstance::StaticClass(), 2);
	const TArray<TWeakPtr<const FRL5MeshCapture>> Again = FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency);
	if (!TestTrue(TEXT("the second head's initialization captures the mesh again, the first use still out"), Again.Num() == 1 && Again[0].IsValid() && Residency->HasFirstUseInFlight()))
	{
		return false;
	}
	for (int32 Frame = 0; Frame < NumSettlingFrames; ++Frame)
	{
		First.Tick();
		RunFrame(*Rigs, *Residency, *Held, &Second, Now);
	}
	FRL5Residency::WaitForReleases();
	const URL5AnimInstance* FirstNative = First.Native();
	const URL5AnimInstance* SecondNative = Second.Native();
	if (!TestNotNull(TEXT("the first head's anim instance"), FirstNative) || !TestNotNull(TEXT("the second head's anim instance"), SecondNative))
	{
		return false;
	}
	const FRL5Residency::FStepRecord Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	const FRL5RigInstance* FirstInstance = FirstNative->GetRigInstance();
	const FRL5RigInstance* SecondInstance = SecondNative->GetRigInstance();
	TestTrue(TEXT("one first use: the rig made"), Record.NumFirstUses == 1u && Residency->GetRig().Rig.IsValid());
	TestTrue(TEXT("both heads evaluate the one rig"), FirstInstance != nullptr && SecondInstance != nullptr && FirstInstance != SecondInstance
		&& &FirstInstance->GetRigLogic() == &SecondInstance->GetRigLogic());
	TestTrue(TEXT("the take keeps no claim and the second capture has ended"), FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency).Num() == 0 && !Again[0].IsValid());
	return true;
}

// Under Never, a character at mesh LOD 2 whose mesh streams LOD 1 in has the rig of LOD 1 asked by its first update at
// mesh LOD 1 and not before: while the mesh streams, one fetch and the rig at LOD 2; at the first update at mesh LOD 1
// (frame 0) LOD 1 is not yet asked and the node evaluates rig LOD 2; twelve frames on it was asked once - one more fetch,
// one reservation, one publish, the twin's figures with LOD 1 reported - and the node evaluates rig LOD 1.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeWithNoReadAheadTheFinerLODIsAskedByTheUpdateAtIt,
	"RigLogic5.RL5.AnimNode.UnderReadAheadPolicyNeverAMeshStreamingAFinerLODInAsksNothingAndTheFirstUpdateAtItAsksItsRigLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeWithNoReadAheadTheFinerLODIsAskedByTheUpdateAtIt::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	const FReported Reported[] = {{2, NumSettlingFrames}, {1, NumSettlingFrames}};
	const TArray<FFirstUseFigures> Twin = TwinThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, Reported, 0.0);
	const FStep Steps[] = {{2, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {2, StreamingState(1, 2), NumSettlingFrames}, {1, StreamingState(1, 1), 0},
		{1, StreamingState(1, 1), NumSettlingFrames}};
	const TArray<FFirstUseFigures> Spawned = SpawnedThrough(*this, Fixture, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, 2, TOptional<int32>(), Steps, 0.0);
	if (!TestTrue(TEXT("two steps of the twin, four of the character"), Twin.Num() == 2 && Spawned.Num() == 4))
	{
		return false;
	}
	TestTrue(TEXT("while the mesh streams LOD 1 in: no arrival asked, the rig at LOD 2, evaluated at LOD 2"),
		SameRecord(Spawned[1], Spawned[0]) && Spawned[1].NumFetches == 1u && Spawned[1].FirstResidentRigLOD == 2 && Spawned[1].EvaluatedLOD == 2u);
	TestTrue(TEXT("frame 0 at mesh LOD 1: LOD 1 not yet asked, evaluated at rig LOD 2"), Spawned[2].NumFetches == 1u && Spawned[2].EvaluatedLOD == 2u);
	TestTrue(TEXT("frame 12 at mesh LOD 1: asked once, the twin's figures with LOD 1 reported"),
		Spawned[3].NumFetches == 2u && Spawned[3].NumReservations == 1u && Spawned[3].NumPublishes == 1u && SameRecord(Spawned[3], Twin[1]));
	TestEqual(TEXT("frame 12 at mesh LOD 1: evaluated at rig LOD 1"), Spawned[3].EvaluatedLOD, 1u);
	return true;
}

// A rig that holds the finest LOD its limit allows reads no streaming request under either read-ahead policy: a character
// at mesh LOD 0 under a request of its mesh fetches and evaluates the same under When Mesh Streams and under Never.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARigAtItsFinestLODIsTheSameUnderEitherReadAheadPolicy,
	"RigLogic5.RL5.AnimNode.ACharacterWhoseRigHoldsItsFinestLODFetchesAndEvaluatesTheSameUnderEitherReadAheadPolicy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARigAtItsFinestLODIsTheSameUnderEitherReadAheadPolicy::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::AnimNodeTests;

	FAnimNodeFixture WithReadAhead;
	FAnimNodeFixture NotReadAhead;
	if (!WithReadAhead.BuildMesh(*this, false, 3u) || !NotReadAhead.BuildMesh(*this, false, 3u))
	{
		return false;
	}
	const TArray<uint8> Bytes(WithReadAhead.Rig.Image->GetBytes());
	const TArray<uint8> NotReadAheadBytes(NotReadAhead.Rig.Image->GetBytes());
	if (!TestTrue(TEXT("premise: the two fixtures author the same bytes"), Bytes == NotReadAheadBytes))
	{
		return false;
	}
	const FStep Steps[] = {{0, TOptional<FRL5MeshStreamingState>(), NumSettlingFrames}, {0, StreamingState(0, 1), NumSettlingFrames}};
	const TArray<FFirstUseFigures> On = SpawnedThrough(*this, WithReadAhead, Bytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams, 0, TOptional<int32>(), Steps, 0.0);
	const TArray<FFirstUseFigures> Off = SpawnedThrough(*this, NotReadAhead, NotReadAheadBytes, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, 0, TOptional<int32>(), Steps, 0.0);
	if (!TestTrue(TEXT("two steps each"), On.Num() == 2 && Off.Num() == 2))
	{
		return false;
	}
	TestTrue(TEXT("premise: the rig at LOD 0, evaluated at LOD 0"), On[1].FirstResidentRigLOD == 0 && On[1].EvaluatedLOD == 0u);
	for (int32 Step = 0; Step < 2; ++Step)
	{
		TestTrue(*FString::Printf(TEXT("step %d: When Mesh Streams and Never, figure for figure"), Step), SameRecord(On[Step], Off[Step]) && On[Step].EvaluatedLOD == Off[Step].EvaluatedLOD);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeHandOffOutsideATransactionIsTheCallersAtOnce,
	"RigLogic5.RL5.AnimNode.Transaction.OutsideATransactionAHandOffIsDeferredToNoCommitAndMakesNoWork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeHandOffOutsideATransactionIsTheCallersAtOnce::RunTest(const FString& Parameters)
{
	bool bMade = false;
	const bool bDeferred = UE::RL5Module::Private::DeferredToCommit([&bMade]
	{
		bMade = true;
		return [] {};
	});
	TestTrue(TEXT("the caller does its work at once: nothing is deferred, no work is made for a commit"), !bDeferred && !bMade);
	return true;
}

#if UE_AUTORTFM
namespace UE::RL5Module::TransactionTests
{
	// The mesh's DNA3 asset user data naming the fixture's asset, attached with no rig taken ahead: the node's next bind
	// makes the asset's residency.
	void AttachAssetAlone(UE::RL5Module::Tests::FAnimNodeFixture& Fixture)
	{
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
		UserData->DNA3Asset = Fixture.Asset.Get();
		Fixture.Mesh->AddAssetUserData(UserData);
	}
}

// Runs in a target compiled with AutoRTFM, its runtime enabled (an editor of the Verse VM); skipped elsewhere.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeInitializedInsideACommittedTransaction,
	"RigLogic5.RL5.AnimNode.Transaction.ANodeInitializedInsideACommittedTransactionEndsBitForBitAsItsTwinInitializedOutsideOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeInitializedInsideACommittedTransaction::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::TransactionTests;

	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		AddInfo(TEXT("SKIPPED: the AutoRTFM runtime is disabled"));
		return true;
	}
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Outside;
	FAnimNodeFixture Inside;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Outside.Build(*this, false) || !Inside.Build(*this, false))
	{
		return false;
	}
	AttachAssetAlone(Outside);
	AttachAssetAlone(Inside);
	Outside.AnimInstance->InitializeAnimation();
	const AutoRTFM::ETransactionResult Result = AutoRTFM::Transact([&Inside] { Inside.AnimInstance->InitializeAnimation(); });
	if (!TestTrue(TEXT("the initialization's transaction commits"), Result == AutoRTFM::ETransactionResult::Committed))
	{
		return false;
	}
	URL5AnimInstance* const OutsideNative = Outside.Native();
	URL5AnimInstance* const InsideNative = Inside.Native();
	if (!TestNotNull(TEXT("the twin's native host"), OutsideNative) || !TestNotNull(TEXT("the native host"), InsideNative))
	{
		return false;
	}
	const FAnimNodeFixture* const Twins[] = {&Outside, &Inside};
	for (int32 Frame = 0; Frame < 6; ++Frame)
	{
		Outside.Tick();
		Inside.Tick();
		for (const FAnimNodeFixture* Each : Twins)
		{
			const TSharedPtr<FRL5Residency> Residency = FRL5SharedRigsTestSeam::GetResidencyWithoutAnEditor(*Rigs, *Each->Asset);
			if (!TestTrue(TEXT("the bind made the asset's residency"), Residency.IsValid()))
			{
				return false;
			}
			Residency->WaitForTask();
		}
	}
	TestTrue(TEXT("both nodes are bound"), FNativeHost::NodeOf(*OutsideNative).IsBound() && FNativeHost::NodeOf(*InsideNative).IsBound());
	TestTrue(TEXT("the pose is the twin's, bit for bit"), SameBits(Outside.BoneSpace, Inside.BoneSpace));
	// Initialized again on the mesh with no asset: the bind lets go of the rig, its holder handed to the release.
	Outside.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Inside.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Outside.AnimInstance->InitializeAnimation();
	const AutoRTFM::ETransactionResult Again = AutoRTFM::Transact([&Inside] { Inside.AnimInstance->InitializeAnimation(); });
	if (!TestTrue(TEXT("the second initialization's transaction commits"), Again == AutoRTFM::ETransactionResult::Committed))
	{
		return false;
	}
	Outside.Tick();
	Inside.Tick();
	TestTrue(TEXT("neither node is bound once its mesh carries no asset"), !FNativeHost::NodeOf(*OutsideNative).IsBound() && !FNativeHost::NodeOf(*InsideNative).IsBound());
	TestTrue(TEXT("the pose passed through is the twin's, bit for bit"), SameBits(Outside.BoneSpace, Inside.BoneSpace));
	return true;
}

// Runs in a target compiled with AutoRTFM, its runtime enabled (an editor of the Verse VM); skipped elsewhere.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeInitializedInsideAnAbortedTransaction,
	"RigLogic5.RL5.AnimNode.Transaction.ANodeInitializedInsideAnAbortedTransactionLeavesTheSharedRigsAsTheyWere",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeInitializedInsideAnAbortedTransaction::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::Tests;
	using namespace UE::RL5Module::TransactionTests;

	if (!AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
	{
		AddInfo(TEXT("SKIPPED: the AutoRTFM runtime is disabled"));
		return true;
	}
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this, false))
	{
		return false;
	}
	AttachAssetAlone(Fixture);
	// What earlier tests left queued goes ahead of the counts.
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const uint32 NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	const AutoRTFM::ETransactionResult Result = AutoRTFM::Transact([&Fixture]
	{
		Fixture.AnimInstance->InitializeAnimation();
		AutoRTFM::AbortTransaction();
	});
	if (!TestTrue(TEXT("the initialization's transaction aborts"), Result == AutoRTFM::ETransactionResult::AbortedByRequest))
	{
		return false;
	}
	const uint32 NumDrained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestFalse(TEXT("no residency stands for the asset: the one the bind made went with the abort"), UE::RL5Module::GetResidencyStats(*Fixture.Asset).IsSet());
	TestTrue(TEXT("no lookup is recorded"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) == NumLookups);
	TestTrue(TEXT("nothing was pushed: the frame end behind drains no bound node"), FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs) == NumDrained);
	return true;
}
#endif

#endif
