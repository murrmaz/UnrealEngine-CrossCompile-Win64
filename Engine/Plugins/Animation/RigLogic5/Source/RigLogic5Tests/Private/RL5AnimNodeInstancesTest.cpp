// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5Module.h"
#include "RL5Residency.h"
#include "RL5Result.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimNodeBase.h"
#include "Animation/Skeleton.h"
#include "Async/Async.h"
#include "Async/Future.h"
#include "BoneContainer.h"
#include "BoneIndices.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IMessageLogListing.h"
#include "Logging/LogVerbosity.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "MessageLogModule.h"
#include "Misc/App.h"
#include "Misc/AppTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/MemStack.h"
#include "Misc/UObjectToken.h"
#include "Modules/ModuleManager.h"
#include "Misc/Optional.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeLock.h"
#include "Misc/StringOutputDevice.h"
#include "ReferenceSkeleton.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtr.h"

#include <dna3/Fragment.h>
#include <dna3/Types.h>
#include <n2io/PersistentId.h>
#include <n2io/Unit.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/modules/Joints.h>
#include <riglogic5/riglogic/Compilation.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>
#include <riglogic5/types/Status.h>

#include <initializer_list>

namespace UE::RL5Module::InstanceTests
{
	using namespace UE::RL5Module::Tests;

	// A mesh of the authored rig's joints carrying the rig's asset, and a proxy nodes are driven through directly. The mesh
	// holds render data of NumRenderLODs LODs, none where 0.
	struct FMeshOfTheAuthoredRig
	{
		bool Build(FAutomationTestBase& Test, uint32 NumLODs = 1u, int32 NumRenderLODs = 0)
		{
			Rig = AuthorRig(Test, NumLODs);
			if (!Rig.Image.IsValid())
			{
				return false;
			}
			Skeleton.Reset(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
			{
				FReferenceSkeletonModifier Modifier(Skeleton.Get());
				for (int32 Index = 0; Index < FAuthoredRig::NumJoints; ++Index)
				{
					const FAuthoredRig::FJoint& Joint = FAuthoredRig::Joints()[Index];
					Modifier.Add(FMeshBoneInfo(Joint.Name, Joint.Name, Index == 0 ? INDEX_NONE : Joint.Parent),
						FTransform(FQuat(Joint.MeshRotation), FVector(Joint.MeshTranslation), FVector(Joint.Scale)));
				}
			}
			Mesh.Reset(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
			Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());
			Mesh->SetRefSkeleton(Skeleton->GetReferenceSkeleton());
			Mesh->SetMorphTargetNames(FAuthoredRig::MorphTargetCurves());
			if (NumRenderLODs > 0)
			{
				MakeRenderData(*Mesh, NumRenderLODs);
			}

			Asset.Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
			if (!Test.TestTrue(TEXT("the asset takes the authored image"), Asset->Import(Rig.Image.ToSharedRef())))
			{
				return false;
			}
			UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh.Get(), NAME_None, RF_Transient);
			UserData->DNA3Asset = Asset.Get();
			Mesh->AddAssetUserData(UserData);
			UE::RL5Module::Tests::TakeRigAhead(Test, *Asset, *Mesh);

			Component.Reset(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
			Component->SetSkinnedAssetAndUpdate(Mesh.Get(), true);
			for (int32 Bone = 0; Bone < FAuthoredRig::NumJoints; ++Bone)
			{
				Component->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
			}
			AnimInstance.Reset(NewObject<UAnimInstance>(Component.Get(), UAnimInstance::StaticClass(), NAME_None, RF_Transient));
			Proxy.Initialize(AnimInstance.Get());
			Proxy.RecalcRequiredBones(Component.Get(), Mesh.Get());
			return Test.TestTrue(TEXT("the required bones"), Proxy.GetRequiredBones().IsValid());
		}

		// A node as an anim instance brings one up, reading Source.
		void Start(FAnimNode_RL5& Node, FPoseAndCurves& Source)
		{
			Node.Source.SetLinkNode(&Source);
			const FAnimationInitializeContext Initialize(&Proxy);
			Node.Initialize_AnyThread(Initialize);
			Node.OnInitializeAnimInstance(&Proxy, AnimInstance.Get());
			const FAnimationCacheBonesContext CacheBones(&Proxy);
			Node.CacheBones_AnyThread(CacheBones);
		}

		TArray<FTransform> Evaluate(FAnimNode_RL5& Node)
		{
			TArray<FTransform> Pose;
			FPoseContext Output(&Proxy);
			Node.Evaluate_AnyThread(Output);
			for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
			{
				Pose.Add(Output.Pose[Bone]);
			}
			return Pose;
		}

		const TArray<FTransform>& ReferencePose() const
		{
			return Mesh->GetRefSkeleton().GetRefBonePose();
		}

		FAuthoredRig Rig;
		TStrongObjectPtr<USkeleton> Skeleton;
		TStrongObjectPtr<USkeletalMesh> Mesh;
		TStrongObjectPtr<UDNA3Asset> Asset;
		TStrongObjectPtr<USkeletalMeshComponent> Component;
		TStrongObjectPtr<UAnimInstance> AnimInstance;
		FTestAnimInstanceProxy Proxy;
	};

	// A node that asked the rig of its mesh's asset and cannot take it: under LODThreshold 0, the frame end's bind behind
	// its start reports mesh LOD 0; its CacheBones behind finds mesh LOD 1, past the threshold, where every bind behind takes
	// no rig; the frame end behind launches the rig's task, a whole image's at the report already, and may take it. Destroying
	// Node is the node's end, its component living on.
	struct FAskerPastItsThreshold
	{
		bool Start(FAutomationTestBase& Test, FMeshOfTheAuthoredRig& Fixture, URL5SharedRigs& Rigs, const FRL5Residency& Residency, double NowSeconds)
		{
			Source.Pose = Fixture.ReferencePose();
			Node = MakeUnique<FAnimNode_RL5>();
			Node->LODThreshold = 0;
			Fixture.Start(*Node, Source);
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			Fixture.Component->SetPredictedLODLevel(1);
			const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
			Node->CacheBones_AnyThread(CacheBones);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, NowSeconds);
			return Test.TestTrue(TEXT("premise: the node's report launched the rig's task, or its take made the rig"), Residency.HasTaskInFlight() || Residency.GetRig().Rig.IsValid());
		}

		// Ahead of Node, which links it as its source.
		FPoseAndCurves Source;
		TUniquePtr<FAnimNode_RL5> Node;
	};

	// A node whose first use's fetch missed: Fixture's mesh names an asset streaming the rig's image from a held source; the
	// node started, bound and updated, its LOD in use; the frame ends at NowSeconds launch the fetch, its reads fail and
	// the frame ends at NowSeconds take the miss.
	struct FMissedFetch
	{
		bool Start(FAutomationTestBase& Test, FMeshOfTheAuthoredRig& Fixture, URL5SharedRigs& Rigs, double NowSeconds)
		{
			Bytes = Fixture.Rig.Image->GetBytes();
			Streamed.Reset(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
			if (!Test.TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()) || !Test.TestNotNull(TEXT("the held source"), Held))
			{
				return false;
			}
			UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
			if (!Test.TestNotNull(TEXT("the mesh's user data"), UserData))
			{
				return false;
			}
			UserData->DNA3Asset = Streamed.Get();
			Residency = Rigs.GetResidency(*Streamed);
			if (!Test.TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
			{
				return false;
			}
			Source.Pose = Fixture.ReferencePose();
			Fixture.Start(Node, Source);
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);
			Node.Update_AnyThread(Update);
			EndFrames(*Streamed, NowSeconds);
			Held->Release([](int32) { return n2io::ReadResult::Status::Failed; });
			EndFrames(*Streamed, NowSeconds);
			return Test.TestTrue(TEXT("premise: one fetch, missed: no rig, Failed, nothing in flight, LOD 0 in use"),
				Held->NumFlushes == 1 && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && !Residency->HasTaskInFlight()
				&& !Residency->GetImage()->HasFetchInFlight() && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0);
		}

		// Served by Held for the asset's life.
		TArray<uint8> Bytes;
		FHeldByteSource* Held = nullptr;
		TStrongObjectPtr<UDNA3Asset> Streamed;
		TSharedPtr<FRL5Residency> Residency;
		// Ahead of Node, which links it as its source.
		FPoseAndCurves Source;
		FAnimNode_RL5 Node;
	};

	// Frame ends at NowSeconds until one walks no residency: those other tests left are released or quiet. Whether one
	// did within 32.
	static bool SettleFrameEnds(URL5SharedRigs& Rigs, double NowSeconds)
	{
		for (int32 Frame = 0; Frame < 32; ++Frame)
		{
			const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(Rigs);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(Rigs, NowSeconds);
			if (FRL5SharedRigsTestSeam::GetNumWalks(Rigs) == Walks)
			{
				return true;
			}
		}
		return false;
	}

	// Node started on Fixture's component, rendered, under an eviction delay above 0: bound by the frame ends at NowSeconds,
	// which settle, its LOD in use. Whether it is.
	static bool StartRendered(FAutomationTestBase& Test, FMeshOfTheAuthoredRig& Fixture, URL5SharedRigs& Rigs, const FRL5Residency& Residency, FAnimNode_RL5& Node, FPoseAndCurves& Source, double NowSeconds)
	{
		Source.Pose = Fixture.ReferencePose();
		Fixture.Component->bRecentlyRendered = true;
		Fixture.Start(Node, Source);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		const bool bSettled = SettleFrameEnds(Rigs, NowSeconds);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		return Test.TestTrue(TEXT("premise: the node is bound, its LOD in use, the frame ends settle"), Node.IsBound() && bSettled && SettleFrameEnds(Rigs, NowSeconds)
			&& FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 0);
	}

	// The finest mesh LOD in use at a frame's end at NowSeconds, which clears the frame's report: under an eviction delay
	// of 0, with each frame's end later than the last, the finest LOD reported since the frame's end before.
	static int32 FinestLODInUseAt(FRL5Residency& Residency, double NowSeconds)
	{
		FRL5SharedRigsTestSeam::EndFrame(Residency, NowSeconds);
		return FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
	}

	// An asset of a fragment that holds nothing but what Author adds to it.
	template <typename AuthorType>
	static UDNA3Asset* AuthorAsset(FAutomationTestBase& Test, uint32 NumLODs, AuthorType&& Author)
	{
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		verify(dna3algo::setLODRanges(Fragment.get(), NumLODs).status == dna3algo::Status::Ok);
		Author(*Fragment);
		const TSharedPtr<FDNA3Image> Image = ToImage(Test, std::move(Fragment));
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		return Image.IsValid() && Test.TestTrue(TEXT("the asset takes the authored image"), Asset->Import(Image.ToSharedRef())) ? Asset : nullptr;
	}
}

// The authored rig's twist joint takes half of the turn about X its driver joint has in the source pose against
// the driver's neutral, which is no turn: literals, a quarter turn giving an eighth, a sixth giving a twelfth, none
// giving none. A delta read the other way round turns the twist joint the other way.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeADriverJointsTurnReachesItsTwistJoint,
	"RigLogic5.RL5.AnimNode.ADriverJointsTurnInTheSourcePoseTurnsItsTwistJointByHalf",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeADriverJointsTurnReachesItsTwistJoint::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	if (!TestTrue(TEXT("the node is bound"), Node.IsBound()))
	{
		return false;
	}

	struct FCase
	{
		const TCHAR* What;
		FQuat DriverTurn;
		FQuat TwistTurn;
	};
	const FCase Cases[] = {
		{TEXT("a quarter turn"), FQuat(0.70710678, 0.0, 0.0, 0.70710678), FQuat(0.38268343, 0.0, 0.0, 0.92387953)},
		{TEXT("a sixth of a turn"), FQuat(0.5, 0.0, 0.0, 0.8660254), FQuat(0.25881905, 0.0, 0.0, 0.96592583)},
		{TEXT("no turn"), FQuat::Identity, FQuat::Identity},
	};
	for (const FCase& Case : Cases)
	{
		Source.Pose = Fixture.ReferencePose();
		Source.Pose[FAuthoredRig::DriverJoint].SetRotation(Case.DriverTurn);
		const TArray<FTransform> Pose = Fixture.Evaluate(Node);
		if (!TestEqual(*FString::Printf(TEXT("%s: bone count"), Case.What), Pose.Num(), FAuthoredRig::NumJoints))
		{
			return false;
		}
		const FQuat Twist = Pose[FAuthoredRig::TwistJoint].GetRotation();
		AddInfo(FString::Printf(TEXT("%s of the driver joint: the twist joint's rotation is (%.8f, %.8f, %.8f, %.8f)"), Case.What, Twist.X, Twist.Y, Twist.Z, Twist.W));
		TestTrue(*FString::Printf(TEXT("%s of the driver joint turns the twist joint by half of it"), Case.What),
			FMath::Abs(Twist.X - Case.TwistTurn.X) <= 1.0e-6 && FMath::Abs(Twist.Y - Case.TwistTurn.Y) <= 1.0e-6 &&
			FMath::Abs(Twist.Z - Case.TwistTurn.Z) <= 1.0e-6 && FMath::Abs(Twist.W - Case.TwistTurn.W) <= 1.0e-6);
		TestTrue(*FString::Printf(TEXT("%s: the driver joint, which the rig does not write, keeps the source pose"), Case.What),
			Pose[FAuthoredRig::DriverJoint].GetRotation() == Source.Pose[FAuthoredRig::DriverJoint].GetRotation());
	}
	return true;
}

// Two nodes on one mesh and one asset, each over its own controls, and a copy of one of them: every node
// evaluates in its own rig instance, so evaluations interleaved in any order give each node its own controls'
// pose, as literals of the authored rig's deltas, and a node's pose is the same bits before and after another
// node ran. A copy, or a node assigned from one, holds nothing of its original's binding; the copy's bind binds it, and
// its first evaluation makes its own instance.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTwoNodesHoldTheirOwnInstances,
	"RigLogic5.RL5.AnimNode.TwoNodesOfOneAssetHoldTheirOwnInstances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTwoNodesHoldTheirOwnInstances::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	static constexpr int32 Jaw = 1;
	static constexpr int32 Brow = 2;

	FPoseAndCurves JawOpen;
	JawOpen.Pose = Fixture.ReferencePose();
	JawOpen.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 1.0f);
	JawOpen.Curves.Emplace(FAuthoredRig::ControlCurves()[1], 0.0f);
	FPoseAndCurves BrowUp;
	BrowUp.Pose = Fixture.ReferencePose();
	BrowUp.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 0.0f);
	BrowUp.Curves.Emplace(FAuthoredRig::ControlCurves()[1], 1.0f);

	FAnimNode_RL5 First;
	FAnimNode_RL5 Second;
	Fixture.Start(First, JawOpen);
	Fixture.Start(Second, BrowUp);
	if (!TestTrue(TEXT("each node is bound"), First.IsBound() && Second.IsBound()))
	{
		return false;
	}

	const auto TestPose = [this](const TCHAR* What, const TArray<FTransform>& Pose, double JawY, double BrowZ, double BrowScaleX)
	{
		if (!TestEqual(*FString::Printf(TEXT("%s: bone count"), What), Pose.Num(), FAuthoredRig::NumJoints))
		{
			return;
		}
		TestEqual(*FString::Printf(TEXT("%s: the jaw's translation Y"), What), Pose[Jaw].GetTranslation().Y, JawY);
		TestEqual(*FString::Printf(TEXT("%s: the brow's translation Z"), What), Pose[Brow].GetTranslation().Z, BrowZ);
		TestEqual(*FString::Printf(TEXT("%s: the brow's scale X"), What), Pose[Brow].GetScale3D().X, BrowScaleX);
	};

	const TArray<FTransform> FirstPose = Fixture.Evaluate(First);
	const TArray<FTransform> SecondPose = Fixture.Evaluate(Second);
	const TArray<FTransform> FirstAgain = Fixture.Evaluate(First);
	const TArray<FTransform> SecondAgain = Fixture.Evaluate(Second);
	TestTrue(TEXT("their first evaluations give the two nodes two rig instances"),
		FRL5SharedRigsTestSeam::GetRigInstance(First) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Second) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(First) != FRL5SharedRigsTestSeam::GetRigInstance(Second));
	TestPose(TEXT("the first node, the jaw's control at 1"), FirstPose, 1.5, 4.0, 1.0);
	TestPose(TEXT("the second node, the brow's control at 1"), SecondPose, 1.0, 4.25, 1.125);
	TestTrue(TEXT("the first node evaluates to the same bits after the second ran"), SameBits(FirstPose, FirstAgain));
	TestTrue(TEXT("the second node evaluates to the same bits after the first ran"), SameBits(SecondPose, SecondAgain));

	FAnimNode_RL5 Copy = First;
	TestTrue(TEXT("a copy holds nothing of its original's binding: bound to no rig, no instance"), !Copy.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Copy) == nullptr && FRL5SharedRigsTestSeam::GetRigInstance(First) != nullptr);
	FAnimNode_RL5 Assigned;
	Assigned = First;
	TestTrue(TEXT("and so does a node assigned from it"), !Assigned.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Assigned) == nullptr);
	Copy.Source.SetLinkNode(&BrowUp);
	Copy.OnInitializeAnimInstance(&Fixture.Proxy, Fixture.AnimInstance.Get());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the copy's bind binds it and makes no instance"), FRL5SharedRigsTestSeam::GetRigInstance(Copy) == nullptr && Copy.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(First) != nullptr);
	const TArray<FTransform> CopyPose = Fixture.Evaluate(Copy);
	const TArray<FTransform> FirstAfterTheCopy = Fixture.Evaluate(First);
	TestTrue(TEXT("the copy's first evaluation gives it an instance of its own"),
		FRL5SharedRigsTestSeam::GetRigInstance(Copy) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(First) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Copy) != FRL5SharedRigsTestSeam::GetRigInstance(First));
	TestTrue(TEXT("the copy over the second node's controls evaluates to the second node's bits"), SameBits(CopyPose, SecondPose));
	TestTrue(TEXT("the first node evaluates to the same bits after its copy ran"), SameBits(FirstPose, FirstAfterTheCopy));
	return true;
}

// A node's binds - its anim instance's initialization and its PreUpdates - make no rig instance; its first evaluation
// behind the bind makes one, which every later evaluation and steady bind keeps, and the two evaluations are the same bits.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeMakesItsInstanceAtItsFirstEvaluation,
	"RigLogic5.RL5.AnimNode.ABindMakesNoRigInstanceAndTheFirstEvaluationBehindItMakesOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeMakesItsInstanceAtItsFirstEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 1.0f);
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("bound by its initialization and two PreUpdates, the node holds no rig instance"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr))
	{
		return false;
	}
	const TArray<FTransform> First = Fixture.Evaluate(Node);
	const FRL5RigInstance* Made = FRL5SharedRigsTestSeam::GetRigInstance(Node);
	TestNotNull(TEXT("its first evaluation makes one"), Made);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	// Asked between the two: an instance dropped by the bind and made again by the evaluation may take the freed address.
	TestTrue(TEXT("a steady bind keeps it"), Made != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Node) == Made);
	const TArray<FTransform> Second = Fixture.Evaluate(Node);
	TestTrue(TEXT("the next evaluation keeps it"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == Made);
	TestTrue(TEXT("the evaluation that made it and the one behind it are the same bits, not the source pose"), SameBits(First, Second) && !SameBits(First, Fixture.ReferencePose()));
	return true;
}

// The first evaluation behind a bind logs its outcome led by the mesh the bind found and asks the proxy for no object: a
// host that pre-evaluates no linked instance evaluates the linked instance's nodes with their proxy's objects cleared.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeLogsTheMeshItsBindFound,
	"RigLogic5.RL5.AnimNode.TheFirstEvaluationLogsTheMeshItsBindFoundWithTheProxysObjectsCleared",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeLogsTheMeshItsBindFound::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	FBindLog Log;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Proxy.ClearObjects();
	Fixture.Evaluate(Node);
	Fixture.Proxy.InitializeObjects(Fixture.AnimInstance.Get());
	TestTrue(TEXT("bound, the evaluation makes the node's rig instance"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);
	if (TestEqual(TEXT("the evaluation logs one line"), Log.Lines.Num(), 1))
	{
		TestTrue(TEXT("led by the mesh the bind found"), Log.Lines[0].StartsWith(Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node bound")));
	}
	return true;
}

// One node through the outcomes a bind has, all but that of an engine without its shared rigs: its line of the
// anim node tree's debug data names the outcome, and the log gets one line, led by the name of what the node is on
// and in the same words, at the first evaluation behind a bind whose outcome is not the last one's, and none while
// it stands; a bind makes no rig instance, and the first evaluation behind it one exactly when bound. A mesh LOD that
// passes the node's LODThreshold between two binds is in the debug line alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeNamesItsBindOutcome,
	"RigLogic5.RL5.AnimNode.TheDebugLineAndTheLogNameTheBindOutcome",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeNamesItsBindOutcome::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	// The authored rig stored while it passed every gate and loaded back with one word of a unit overwritten:
	// bytes the load gates take and the unit layout gate refuses. Stored ahead of the fixture, since the
	// store collects garbage.
	UE::RL5Module::Tests::FStoredAsset OfABrokenLayout;
	AddExpectedError(TEXT("the stored image fails the unit layout gate"), EAutomationExpectedErrorFlags::Contains, 1);
	{
		const UE::RL5Module::Tests::FAuthoredRig Rig = UE::RL5Module::Tests::AuthorRig(*this, 1u);
		const int32 BreakingWord = Rig.Image.IsValid() ? UE::RL5Module::Tests::FindUnitLayoutBreakingWord(*this, *Rig.Image) : INDEX_NONE;
		if (BreakingWord == INDEX_NONE || !OfABrokenLayout.Store(*this, TEXT("NodeOnABrokenLayout"), Rig.Image->GetBytes(), [](UDNA3Asset&) {},
			[BreakingWord](TArrayView<uint8> Stored) { FMemory::Memset(Stored.GetData() + BreakingWord, 0xFF, 8); }))
		{
			return false;
		}
	}

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	const USkeletalMesh* Mesh = Fixture.Mesh.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	FBindLog Log;
	int32 NumLogged = 0;
	// The anim instance the node was last initialized under: its binds read that one's component.
	const UAnimInstance* InitializedUnder = AnimInstance;

	// The outcome as it stands after the node's CacheBones, behind which a bind finds the mesh's user data as it now
	// stands, and two more frame ends' binds through Instance, the node initialized under it where it was under another,
	// and, where Instance is the fixture's anim instance, behind two evaluations through its proxy.
	const auto TestOutcome = [this, &Fixture, &Node, &Log, &NumLogged, &InitializedUnder, Mesh](const TCHAR* What, const UAnimInstance* Instance, bool bBound, const FString& Line, const FString& Logged)
	{
		if (Instance != InitializedUnder)
		{
			Node.OnInitializeAnimInstance(&Fixture.Proxy, Instance);
			InitializedUnder = Instance;
		}
		Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		TestTrue(*FString::Printf(TEXT("%s: the node is bound exactly when it should be, and its binds make no rig instance"), What), Node.IsBound() == bBound && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
		TestEqualSensitive(*FString::Printf(TEXT("%s: the debug line"), What), DebugLineOf(Node, Instance), TEXT("(") + Line + TEXT(")"));
		TestEqual(*FString::Printf(TEXT("%s: no log line from a bind"), What), Log.Lines.Num(), NumLogged);
		if (Instance != Fixture.AnimInstance.Get())
		{
			return;
		}
		Fixture.Evaluate(Node);
		Fixture.Evaluate(Node);
		TestTrue(*FString::Printf(TEXT("%s: behind its evaluations the node holds a rig instance exactly when bound"), What), (FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr) == bBound);
		if (TestEqual(*FString::Printf(TEXT("%s: one log line, however often the node binds and evaluates"), What), Log.Lines.Num(), NumLogged + 1))
		{
			TestEqualSensitive(*FString::Printf(TEXT("%s: the log line"), What), Log.Lines.Last(), Mesh->GetName() + TEXT(": RigLogic 5 node ") + Logged);
		}
		NumLogged = Log.Lines.Num();
	};
	const auto TestPassThrough = [&TestOutcome, AnimInstance](const TCHAR* What, const FString& Reason)
	{
		TestOutcome(What, AnimInstance, false, TEXT("passing the source pose through: ") + Reason, TEXT("passing the source pose through: ") + Reason);
	};

	TestEqualSensitive(TEXT("before its first bind: the debug line"), DebugLineOf(Node, AnimInstance), FString(TEXT("(passing the source pose through: not bound yet)")));

	// The authored rig writes attributes of the jaw and the brow (each in part) and the twist joint (its rotation alone),
	// two channels and one map, and reads the driver joint alone. The log has no mesh LOD to name: it counts the rig's
	// LODs and states the first.
	const FString Bound = TEXT("bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none");
	const FString BoundLogged = TEXT("bound: rig LOD count 1; LOD 0 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none");
	Fixture.Start(Node, Source);
	TestOutcome(TEXT("an asset on the mesh"), AnimInstance, true, Bound, BoundLogged);

	// The threshold is the last mesh LOD evaluated: LOD 1 is past a threshold of 0 and not past one of 1.
	Fixture.Component->SetPredictedLODLevel(1);
	Node.LODThreshold = 0;
	TestEqualSensitive(TEXT("a mesh LOD past the threshold: the debug line"), DebugLineOf(Node, AnimInstance), FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));
	Node.LODThreshold = 1;
	TestEqualSensitive(TEXT("a mesh LOD at the threshold, past the rig's last LOD: the debug line"), DebugLineOf(Node, AnimInstance), TEXT("(") + Bound + TEXT(")"));
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the threshold is no bind outcome: the instance stands"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);
	Fixture.Component->SetPredictedLODLevel(0);
	Node.LODThreshold = INDEX_NONE;

	// A copy holds nothing of its original's binding: the copy's evaluation behind its own bind is the one that logs.
	{
		FAnimNode_RL5 Copy = Node;
		Copy.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		TestEqual(TEXT("a copy of a bound node: no log line from a bind"), Log.Lines.Num(), NumLogged);
		Fixture.Evaluate(Copy);
		Fixture.Evaluate(Node);
		if (TestEqual(TEXT("a copy of a bound node: one log line"), Log.Lines.Num(), NumLogged + 1))
		{
			TestEqualSensitive(TEXT("a copy of a bound node: the log line"), Log.Lines.Last(), Mesh->GetName() + TEXT(": RigLogic 5 node ") + BoundLogged);
		}
		NumLogged = Log.Lines.Num();
	}

	// A mesh carrying no DNA3 asset is also the load errors' warning, one an outcome, naming the mesh and the cure.
	FMessageLog LoadErrors(TEXT("LoadErrors"));
	const int32 NumLoadErrors = LoadErrors.NumMessages(EMessageSeverity::Warning);
	const auto TestLoadErrorsWarned = [this, &LoadErrors, Mesh](const TCHAR* What, int32 NumExpected, const TCHAR* Cure)
	{
		TestEqual(*FString::Printf(TEXT("%s: the binds and evaluations write that many warnings to the load errors"), What), LoadErrors.NumMessages(EMessageSeverity::Warning), NumExpected);
		const TArray<TSharedRef<FTokenizedMessage>>& Messages = FModuleManager::LoadModuleChecked<FMessageLogModule>(TEXT("MessageLog")).GetLogListing(TEXT("LoadErrors"))->GetFilteredMessages();
		bool bMeshToken = false;
		if (Messages.Num() != 0)
		{
			for (const TSharedRef<IMessageToken>& Token : Messages.Last()->GetMessageTokens())
			{
				bMeshToken = bMeshToken || (Token->GetType() == EMessageToken::Object && StaticCastSharedRef<FUObjectToken>(Token)->GetObject().Get() == Mesh);
			}
		}
		TestTrue(*FString::Printf(TEXT("%s: the last names the mesh and the cure"), What),
			bMeshToken && Messages.Last()->ToText().ToString().Contains(Cure));
	};

	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	UserData->DNA3Asset = nullptr;
	TestPassThrough(TEXT("user data without an asset"), TEXT("the mesh's DNA3 asset user data names no asset"));
	TestLoadErrorsWarned(TEXT("user data without an asset"), NumLoadErrors + 1,
		TEXT("names no DNA3 asset: on it the node passes the pose through. Pick the DNA3 asset in the mesh's DNA3 Data."));

	// Its own words, so the listing, which discards an entry whose text its page holds, keeps it beside the one before.
	Fixture.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	TestPassThrough(TEXT("no user data"), TEXT("no DNA3 asset user data on the mesh"));
	TestLoadErrorsWarned(TEXT("no user data"), NumLoadErrors + 2,
		TEXT("has no DNA3 Data: on it the node passes the pose through. Add DNA3 Data to the mesh's Asset User Data and pick the DNA3 asset in it."));

	// An anim instance of a component without a mesh: its binds alone.
	{
		const TStrongObjectPtr<USkeletalMeshComponent> Bare(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
		const TStrongObjectPtr<UAnimInstance> OfBare(NewObject<UAnimInstance>(Bare.Get(), UAnimInstance::StaticClass(), NAME_None, RF_Transient));
		TestOutcome(TEXT("a component without a mesh"), OfBare.Get(), false, TEXT("passing the source pose through: the component has no skeletal mesh"), FString());
	}

	UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	Fixture.Mesh->AddAssetUserData(UserData);

	// The authored asset's twin holding the bytes with their header overwritten: the load gates refuse them.
	const FString LoadGatesRefusal = FString::Printf(TEXT(": the stored image fails the load gates (Header, IndexTable): %hs"), dna3::statusName(dna3::Status::InvalidHeader));
	const TStrongObjectPtr<UDNA3Asset> OfABrokenHeader(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	AddExpectedErrorPlain(OfABrokenHeader->GetPathName() + LoadGatesRefusal, EAutomationExpectedErrorFlags::Contains, 1);
	if (!LoadInPlace(*this, *OfABrokenHeader, *Fixture.Asset, BreakTheHeader))
	{
		return false;
	}
	UserData->DNA3Asset = OfABrokenHeader.Get();
	TestPassThrough(TEXT("an image the load gates refuse"), TEXT("the DNA3 asset's image did not pass its gates: the log's error line on the asset says why"));

	// Two refused images in a row are one outcome of the node: the asset between them sets another.
	UserData->DNA3Asset = Fixture.Asset.Get();
	TestOutcome(TEXT("the asset back on the mesh between two refused images"), AnimInstance, true, Bound, BoundLogged);
	UserData->DNA3Asset = OfABrokenLayout.Asset;
	TestPassThrough(TEXT("an image the unit layout gate refuses"), TEXT("the DNA3 asset's image did not pass its gates: the log's error line on the asset says why"));

	const TStrongObjectPtr<UDNA3Asset> Refused(AuthorAsset(*this, 1u, AuthorMoreControlsThanSlots));
	TSharedPtr<const FDNA3Image> RefusedImage = Refused.IsValid() ? Refused->GetImage() : nullptr;
	if (RefusedImage.IsValid())
	{
		const rl5::Result Refusal = FRL5RigLogic::Validate(RefusedImage->TryLock(), FRL5Configuration());
		TestTrue(TEXT("the library refuses a rig of more raw controls than the Control space has slots"), Refusal.status == rl5::Status::SlotCeilingExceeded);
		// This rig's refusal and the one of the image declaring no number of LODs below, each with the node's warning line.
		AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 4);
		UE::RL5Module::Tests::TakeRigAhead(*this, *Refused, *Fixture.Mesh);
		UserData->DNA3Asset = Refused.Get();
		TestPassThrough(TEXT("a refused rig"), TEXT("the rig was refused: ") + UE::RL5Module::Private::DescribeResult(Refusal));

		// The same asset with its bytes replaced in place by ones whose header is overwritten: the image it
		// handed out is gone, read anew it is refused, and the rig's refusal went with the image.
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		FRL5RigResult Taken;
		if (TestNotNull(TEXT("the shared rigs"), Rigs) && TestTrue(TEXT("the refused rig's verdict is kept for its image"), !(Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Refused)).Rig.IsValid() && Taken.Result.status == Refusal.status))
		{
			UserData->DNA3Asset = Fixture.Asset.Get();
			const int64 NumBytes = RefusedImage->GetBytes().Num();
			RefusedImage.Reset();
			AddExpectedErrorPlain(Refused->GetPathName() + LoadGatesRefusal, EAutomationExpectedErrorFlags::Contains, 1);
			if (LoadInPlace(*this, *Refused, *Refused, BreakTheHeader))
			{
				Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Refused);
				TestFalse(TEXT("the asset holding bytes the load gates refuse compiles no rig"), Taken.Rig.IsValid());
				TestTrue(TEXT("the refusal is its image's, no rig's"), !Refused->GetImage().IsValid() && static_cast<bool>(Taken.Result));
				TestEqual(TEXT("it holds as many bytes as it did"), FDNA3AssetTestSeam::GetBulkData(*Refused)->GetImageSize(), NumBytes);
			}
		}
	}

	// The library makes no rig of an image whose fragments declare no LOD count.
	const TStrongObjectPtr<UDNA3Asset> WithoutLOD(AuthorAsset(*this, 0u, [](dna3::Fragment&) {}));
	if (WithoutLOD.IsValid())
	{
		UE::RL5Module::Tests::TakeRigAhead(*this, *WithoutLOD, *Fixture.Mesh);
		UserData->DNA3Asset = WithoutLOD.Get();
		TestPassThrough(TEXT("an image declaring no LOD count"), TEXT("the rig was refused: ") + UE::RL5Module::Private::DescribeResult(rl5::Result(rl5::Status::InvalidConfiguration)));
	}

	UserData->DNA3Asset = Fixture.Asset.Get();
	TestOutcome(TEXT("the asset back on the mesh"), AnimInstance, true, Bound, BoundLogged);

	// The authored rig at the first of two LODs: each mesh LOD names its own rig LOD and what is written at
	// it, a mesh LOD past the rig's last evaluates the last, and the log states the first.
	const FAuthoredRig OfTwoLODs = AuthorRig(*this, 2u);
	const TStrongObjectPtr<UDNA3Asset> TwoLODs(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (OfTwoLODs.Image.IsValid() && TestTrue(TEXT("the asset takes the image of two LODs"), TwoLODs->Import(OfTwoLODs.Image.ToSharedRef())))
	{
		UE::RL5Module::Tests::TakeRigAhead(*this, *TwoLODs, *Fixture.Mesh);
		UserData->DNA3Asset = TwoLODs.Get();
		TestOutcome(TEXT("a rig of two LODs"), AnimInstance, true,
			TEXT("bound: rig LOD 0 of 2 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none"),
			TEXT("bound: rig LOD count 2; LOD 0 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none"));
		const FString Last = TEXT("(bound: rig LOD 1 of 2 writes 0 joints, 0 morph target curves, 0 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 0 rotation alone, 0 other, 0 none)");
		Fixture.Component->SetPredictedLODLevel(1);
		TestEqualSensitive(TEXT("a rig of two LODs, mesh LOD 1: the debug line"), DebugLineOf(Node, AnimInstance), Last);
		Fixture.Component->SetPredictedLODLevel(5);
		TestEqualSensitive(TEXT("a rig of two LODs, a mesh LOD past its last: the debug line"), DebugLineOf(Node, AnimInstance), Last);
		Fixture.Component->SetPredictedLODLevel(0);
	}
	return true;
}

// A node that binds where a rebind is asked of it finds what a Bind read whole finds: two nodes on one anim instance, the
// first updated, the second binding whole as an anim instance's initialization does, through the changes its CacheBones,
// its threshold and its residency's rebinds stand for - the asset off the mesh's user data, the user data off the mesh,
// new user data, a mesh LOD past the threshold and back, each behind the updated node's CacheBones, the threshold taken
// by its update, a morph target added to the mesh behind its CacheBones and the publish of its new mapping, a garbage
// collection, the asset's image replaced in place - have the same debug line and a rig instance or none alike behind
// each; and the frame end behind the first binds the whole node alone, whose evaluation asked the look its
// re-initialization unlatched, and the next none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeKeyedBindFindsTheWholeOutcome,
	"RigLogic5.RL5.AnimNode.ABindWhereARebindIsAskedFindsWhatABindReadWholeFinds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeKeyedBindFindsTheWholeOutcome::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Keyed;
	FAnimNode_RL5 Whole;
	Fixture.Start(Keyed, Source);
	Fixture.Start(Whole, Source);
	const auto TestTheSame = [this, &Fixture, &Keyed, &Whole, AnimInstance](const TCHAR* What)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		Whole.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
		Fixture.Evaluate(Keyed);
		Fixture.Evaluate(Whole);
		TestEqualSensitive(*FString::Printf(TEXT("%s: the keyed node's debug line is the whole one's"), What), DebugLineOf(Keyed, AnimInstance), DebugLineOf(Whole, AnimInstance));
		TestTrue(*FString::Printf(TEXT("%s: both hold a rig instance, or neither"), What), (FRL5SharedRigsTestSeam::GetRigInstance(Keyed) != nullptr) == (FRL5SharedRigsTestSeam::GetRigInstance(Whole) != nullptr));
	};

	TestTheSame(TEXT("bound"));
	TestTrue(TEXT("bound: the nodes are"), Keyed.IsBound() && Whole.IsBound());
	const uint32 NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	const auto KeyedAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Keyed);
	const auto WholeAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Whole);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const auto KeyedBehind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Keyed);
	const auto WholeBehind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Whole);
	// On a host that cannot render the look finds the LOD real and latches it; on one that can, this component, never
	// drawn, holds a seed.
	const uint32 NumWholeBinds = FApp::CanEverRender() ? 0u : 1u;
	TestEqual(TEXT("the frame end behind: the keyed node, steady, is bound by none"), KeyedBehind.NumBinds, KeyedAhead.NumBinds);
	TestTrue(TEXT("the whole node, its LOD unlatched by its initialization, is looked at once and bound where the look latches it"),
		WholeBehind.NumBinds == WholeAhead.NumBinds + NumWholeBinds && WholeBehind.NumLatchLooks == WholeAhead.NumLatchLooks + 1u);
	TestEqual(TEXT("the residency lookups: the whole node's bind"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs), NumLookups + NumWholeBinds);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("a steady frame end behind looks no residency up"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs), NumLookups + NumWholeBinds);

	// A change of the mesh's user data reaches the keyed node through the bind behind its next CacheBones.
	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	UserData->DNA3Asset = nullptr;
	Keyed.CacheBones_AnyThread(CacheBones);
	TestTheSame(TEXT("the asset off the user data"));
	Fixture.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Keyed.CacheBones_AnyThread(CacheBones);
	TestTheSame(TEXT("the user data off the mesh"));
	UserData = NewObject<UDNA3AssetUserData>(Fixture.Mesh.Get(), NAME_None, RF_Transient);
	UserData->DNA3Asset = Fixture.Asset.Get();
	Fixture.Mesh->AddAssetUserData(UserData);
	Keyed.CacheBones_AnyThread(CacheBones);
	TestTheSame(TEXT("new user data naming the asset"));

	Keyed.LODThreshold = 0;
	Whole.LODThreshold = 0;
	Fixture.Component->SetPredictedLODLevel(1);
	Keyed.CacheBones_AnyThread(CacheBones);
	// The keyed node's update takes the threshold, which a bind alone never reads; the initialization's Bind reads it.
	Keyed.Update_AnyThread(Update);
	{
		// A whole Bind does not wait for the eviction delay past the threshold; the frame end's does.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		TestTheSame(TEXT("a mesh LOD past the threshold"));
	}
	Fixture.Component->SetPredictedLODLevel(0);
	Keyed.CacheBones_AnyThread(CacheBones);
	TestTheSame(TEXT("the mesh LOD back at the threshold"));

	TArray<FName> MorphTargetNames(Fixture.Mesh->GetMorphTargetNames());
	MorphTargetNames.Add(FName(TEXT("AddedMorphTarget")));
	Fixture.Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
	Keyed.CacheBones_AnyThread(CacheBones);
	TestTheSame(TEXT("a morph target added to the mesh, behind the keyed node's CacheBones"));
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's rig stands"), Shared.IsValid()))
	{
		return false;
	}
	PublishedMappingOf(*this, *Shared, *Fixture.Asset, *Fixture.Mesh, ERL5NameCheck::Skip);
	TestTheSame(TEXT("the publish of the mesh's new mapping"));
	TestTrue(TEXT("behind the publish the nodes are bound"), Keyed.IsBound() && Whole.IsBound());

	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	TestTheSame(TEXT("a garbage collection"));

	AddExpectedErrorPlain(Fixture.Asset->GetPathName() + FString::Printf(TEXT(": the stored image fails the load gates (Header, IndexTable): %hs"), dna3::statusName(dna3::Status::InvalidHeader)),
		EAutomationExpectedErrorFlags::Contains, 1);
	if (LoadInPlace(*this, *Fixture.Asset, *Fixture.Asset, BreakTheHeader))
	{
		TestTheSame(TEXT("the asset's image replaced in place"));
		TestFalse(TEXT("behind the image replaced the nodes are not bound"), Keyed.IsBound());
	}
	return true;
}

// Each residency asks its own rebinds and wakes its own nodes alone: two meshes, each carrying an asset of its
// own, a node bound on each, past its first update; the publish of one residency's pass Map has that residency's node
// look its residency up at its next Bind, and the other node none - and the other way round.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAResidencyWakesItsOwnNodesAlone,
	"RigLogic5.RL5.AnimNode.AResidencysRebindAskWakesItsOwnNodesAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAResidencyWakesItsOwnNodesAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig First;
	FMeshOfTheAuthoredRig Second;
	if (!First.Build(*this) || !Second.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> FirstResidency = Rigs->GetResidency(*First.Asset);
	const TSharedPtr<FRL5Residency> SecondResidency = Rigs->GetResidency(*Second.Asset);
	if (!TestTrue(TEXT("each asset has a residency of its own"), FirstResidency.IsValid() && SecondResidency.IsValid() && FirstResidency != SecondResidency))
	{
		return false;
	}
	FPoseAndCurves FirstSource;
	FirstSource.Pose = First.ReferencePose();
	FPoseAndCurves SecondSource;
	SecondSource.Pose = Second.ReferencePose();
	FAnimNode_RL5 OnFirst;
	FAnimNode_RL5 OnSecond;
	First.Start(OnFirst, FirstSource);
	Second.Start(OnSecond, SecondSource);
	TestTrue(TEXT("both nodes are bound"), OnFirst.IsBound() && OnSecond.IsBound());

	// The publish's own frame end binds the nodes it asks.
	const auto PublishAPass = [this, Rigs](FRL5Residency& Residency, const TCHAR* What)
	{
		const bool bLaunched = FRL5SharedRigsTestSeam::LaunchMapPass(Residency, 0u);
		TestTrue(*FString::Printf(TEXT("%s: its pass Map is launched and ends within half a minute, polled for"), What),
			bLaunched && WaitUntil([&Residency]() { return Residency.IsTaskComplete(); }));
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
		TestFalse(*FString::Printf(TEXT("%s: the frame's end takes and publishes the pass"), What), Residency.HasTaskInFlight());
	};
	// Each node's binds across Step and one frame end behind it, and the residency lookups, one a bind.
	const auto TestBinds = [this, Rigs, &OnFirst, &OnSecond](const TCHAR* What, TFunctionRef<void()> Step, uint32 NumOnFirst, uint32 NumOnSecond)
	{
		const uint32 LookupsBefore = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		const uint32 FirstBefore = FRL5SharedRigsTestSeam::GetEvaluationRecord(OnFirst).NumBinds;
		const uint32 SecondBefore = FRL5SharedRigsTestSeam::GetEvaluationRecord(OnSecond).NumBinds;
		Step();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		TestEqual(*FString::Printf(TEXT("%s: the binds of the first mesh's node"), What), FRL5SharedRigsTestSeam::GetEvaluationRecord(OnFirst).NumBinds - FirstBefore, NumOnFirst);
		TestEqual(*FString::Printf(TEXT("%s: the binds of the second mesh's node"), What), FRL5SharedRigsTestSeam::GetEvaluationRecord(OnSecond).NumBinds - SecondBefore, NumOnSecond);
		TestEqual(*FString::Printf(TEXT("%s: the residency lookups, one a bind"), What), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) - LookupsBefore, NumOnFirst + NumOnSecond);
	};
	// The initialization's key holds a LOD not real; the first frame end finds it real and binds each node, once.
	TestBinds(TEXT("the first frame end behind the initialization"), []() {}, 1u, 1u);
	TestBinds(TEXT("steady"), []() {}, 0u, 0u);
	TestBinds(TEXT("the first residency's publish"), [&PublishAPass, &FirstResidency]() { PublishAPass(*FirstResidency, TEXT("the first residency")); }, 1u, 0u);
	TestBinds(TEXT("the second residency's publish"), [&PublishAPass, &SecondResidency]() { PublishAPass(*SecondResidency, TEXT("the second residency")); }, 0u, 1u);
	TestTrue(TEXT("both nodes are bound behind the publishes"), OnFirst.IsBound() && OnSecond.IsBound());
	return true;
}

// Every node bound to an asset looks its residency up at its next Bind behind each change of what the residency was made
// of, though no steady frame reads the asset: an import of the image the asset holds, which writes its composition, the
// image it hands out replaced and handed back, an undo on the asset. Two nodes on one anim instance, each once behind each
// change and neither ahead of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAChangedImageRebindsEveryNode,
	"RigLogic5.RL5.AnimNode.AnImportAReplacedImageOrAnUndoHasEveryNodeOfTheAssetLookItsResidencyUpAtItsNextBind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAChangedImageRebindsEveryNode::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const FAuthoredRig Another = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestTrue(TEXT("a second image of the rig stands"), Another.Image.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 First;
	FAnimNode_RL5 Second;
	Fixture.Start(First, Source);
	Fixture.Start(Second, Source);
	UDNA3Asset* Asset = Fixture.Asset.Get();
	const TSharedRef<FDNA3Image> Original = Asset->GetImage().ToSharedRef();
	// The binds of the first node, then of the second, across one frame end, each a residency lookup.
	const auto Lookups = [this, Rigs, &First, &Second]()
	{
		const uint32 LookupsBefore = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		const uint32 FirstBefore = FRL5SharedRigsTestSeam::GetEvaluationRecord(First).NumBinds;
		const uint32 SecondBefore = FRL5SharedRigsTestSeam::GetEvaluationRecord(Second).NumBinds;
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		const TPair<uint32, uint32> Binds(FRL5SharedRigsTestSeam::GetEvaluationRecord(First).NumBinds - FirstBefore, FRL5SharedRigsTestSeam::GetEvaluationRecord(Second).NumBinds - SecondBefore);
		TestEqual(TEXT("one residency lookup a bind"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) - LookupsBefore, Binds.Key + Binds.Value);
		return Binds;
	};
	// The initialization's key holds a LOD not real: the first frame end binds each node.
	Lookups();
	struct FChange
	{
		const TCHAR* Name;
		TFunction<void()> Make;
	};
	const FChange Changes[] = {
		{TEXT("an import of the image the asset holds"), [this, Asset, &Original]() { TestTrue(TEXT("the asset takes the image it holds again"), Asset->Import(Original)); }},
		{TEXT("the image handed out replaced and handed back"), [Asset, &Another, &Original]()
			{
				FDNA3AssetTestSeam::HandOut(*Asset, Another.Image.ToSharedRef());
				FDNA3AssetTestSeam::HandOut(*Asset, Original);
			}},
		{TEXT("an undo on the asset"), [Asset]() { Asset->PostEditUndo(nullptr); }},
	};
	for (const FChange& Change : Changes)
	{
		const TPair<uint32, uint32> Ahead = Lookups();
		TestTrue(*FString::Printf(TEXT("ahead of %s: neither node's Bind looks its residency up"), Change.Name), Ahead.Key == 0u && Ahead.Value == 0u);
		Change.Make();
		const TPair<uint32, uint32> Behind = Lookups();
		TestTrue(*FString::Printf(TEXT("behind %s: each node's Bind looks its residency up once"), Change.Name), Behind.Key == 1u && Behind.Value == 1u);
	}
	TestTrue(TEXT("both nodes are bound behind the changes"), First.IsBound() && Second.IsBound());
	return true;
}

// A node on an asset that hands out no image waits for its residency: no frame end binds it again until the image
// arrives. The arrival asks its rebind; the two frame ends that make the mesh's mapping on the rig taken bind it three
// times - the first ahead of its walk, the mesh's holder unmapped, asking its own rebind, bound again behind that walk,
// which launches the pass, and the second behind the walk that publishes the mapping, to the rig - and the frame end
// behind binds it no more; its next evaluation evaluates the rig. Its twin, on an asset that never gets one, is bound by
// no frame end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeOnAnAssetWithNoImageWaitsForTheImage,
	"RigLogic5.RL5.AnimNode.ANodeOnAnAssetWithNoImageRestsUntilTheImageArrivesAndIsBoundByTheFrameEndsThatMapItsMeshOnTheRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeOnAnAssetWithNoImageWaitsForTheImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Arriving;
	FMeshOfTheAuthoredRig Never;
	if (!Arriving.Build(*this) || !Never.Build(*this))
	{
		return false;
	}
	const FAuthoredRig Arrival = AuthorRig(*this, 1u);
	if (!TestTrue(TEXT("an image to arrive stands"), Arrival.Image.IsValid()))
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> ArrivingAsset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UDNA3Asset> NeverAsset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	Arriving.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = ArrivingAsset.Get();
	Never.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = NeverAsset.Get();
	FPoseAndCurves ArrivingSource;
	ArrivingSource.Pose = Arriving.ReferencePose();
	FPoseAndCurves NeverSource;
	NeverSource.Pose = Never.ReferencePose();
	FAnimNode_RL5 OnArriving;
	FAnimNode_RL5 OnNever;
	Arriving.Start(OnArriving, ArrivingSource);
	Never.Start(OnNever, NeverSource);
	// The first frame end binds a node whose LOD it finds real.
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const uint32 RestedOnArriving = FRL5SharedRigsTestSeam::GetEvaluationRecord(OnArriving).NumBinds;
	const uint32 RestedOnNever = FRL5SharedRigsTestSeam::GetEvaluationRecord(OnNever).NumBinds;
	TestTrue(TEXT("both nodes pass the source pose through"), !OnArriving.IsBound() && !OnNever.IsBound()
		&& SameBits(Arriving.Evaluate(OnArriving), ArrivingSource.Pose) && FRL5SharedRigsTestSeam::GetRigInstance(OnArriving) == nullptr);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	TestTrue(TEXT("16 frame ends bind neither node"), FRL5SharedRigsTestSeam::GetEvaluationRecord(OnArriving).NumBinds == RestedOnArriving
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(OnNever).NumBinds == RestedOnNever);

	TestTrue(TEXT("the image arrives"), ArrivingAsset->Import(Arrival.Image.ToSharedRef()));
	UE::RL5Module::Tests::TakeRigAhead(*this, *ArrivingAsset, *Arriving.Mesh);
	TestTrue(TEXT("the two frame ends that map its mesh on the rig taken bind its node three times, to the rig, and not the twin"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(OnArriving).NumBinds == RestedOnArriving + 3u && OnArriving.IsBound()
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(OnNever).NumBinds == RestedOnNever && !OnNever.IsBound());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the frame end behind binds neither node"), FRL5SharedRigsTestSeam::GetEvaluationRecord(OnArriving).NumBinds == RestedOnArriving + 3u
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(OnNever).NumBinds == RestedOnNever);
	Arriving.Evaluate(OnArriving);
	TestNotNull(TEXT("the node's next evaluation evaluates the rig"), FRL5SharedRigsTestSeam::GetRigInstance(OnArriving));
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	TestEqual(TEXT("16 frame ends more bind the twin no more"), FRL5SharedRigsTestSeam::GetEvaluationRecord(OnNever).NumBinds, RestedOnNever);
	return true;
}

// The key's mesh is compared by address and no steady frame reads the asset: an asset's collection reaches its node
// through the rebind its residency's release asks. A bound node whose mesh stands and whose user data
// no longer names the asset, with no CacheBones between, stays bound until a garbage collection collects the asset, and
// behind it finds no asset at its next Bind.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeACollectedAssetUnbindsItsNode,
	"RigLogic5.RL5.AnimNode.AnAssetCollectedUnderAStandingMeshUnbindsItsNodeAtItsNextBind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeACollectedAssetUnbindsItsNode::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("the node is bound"), Node.IsBound()))
	{
		return false;
	}
	const TWeakObjectPtr<UDNA3Asset> Collected(Fixture.Asset.Get());
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = nullptr;
	Fixture.Asset.Reset();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("ahead of the collection the node stays bound: its steady Bind reads no user data"), Node.IsBound());
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	if (!TestFalse(TEXT("the collection collects the asset"), Collected.IsValid()))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestFalse(TEXT("behind it the node's Bind finds no asset and is bound to no rig"), Node.IsBound());
	return true;
}

// Two nodes waiting on assets that hand out no image, each on a live mesh: one mesh names another asset, whose rig was
// taken on it, which asks nothing; the garbage collection that collects the asset its node waited on asks that node's
// rebind, which the frame end behind binds once, to the rig, and asks nothing of the twin, whose asset lives. Behind it
// a collection and 16 frame ends bind neither node: the collected asset's wait is gone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeACollectedAssetsWaitingNodeIsRebound,
	"RigLogic5.RL5.AnimNode.ACollectedAssetsWaitingNodeIsReboundOnceToWhatItsLiveMeshNamesAndAWaitingTwinIsNot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeACollectedAssetsWaitingNodeIsRebound::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig OnCollected;
	FMeshOfTheAuthoredRig OnKept;
	if (!OnCollected.Build(*this) || !OnKept.Build(*this))
	{
		return false;
	}
	TStrongObjectPtr<UDNA3Asset> Collected(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<UDNA3Asset> Kept(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	UDNA3AssetUserData* CollectedUserData = OnCollected.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	UDNA3AssetUserData* KeptUserData = OnKept.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the first mesh's user data"), CollectedUserData) || !TestNotNull(TEXT("the second mesh's user data"), KeptUserData))
	{
		return false;
	}
	CollectedUserData->DNA3Asset = Collected.Get();
	KeptUserData->DNA3Asset = Kept.Get();
	FPoseAndCurves CollectedSource;
	CollectedSource.Pose = OnCollected.ReferencePose();
	FPoseAndCurves KeptSource;
	KeptSource.Pose = OnKept.ReferencePose();
	FAnimNode_RL5 Waiting;
	FAnimNode_RL5 Twin;
	OnCollected.Start(Waiting, CollectedSource);
	OnKept.Start(Twin, KeptSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	const uint32 WaitingBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Waiting).NumBinds;
	const uint32 TwinBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Twin).NumBinds;
	CollectedUserData->DNA3Asset = OnCollected.Asset.Get();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("premise: both nodes wait, holding no rig, and the user data naming another asset asks no bind"), !Waiting.IsBound() && !Twin.IsBound()
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Waiting).NumBinds == WaitingBinds))
	{
		return false;
	}
	const TWeakObjectPtr<UDNA3Asset> Gone(Collected.Get());
	Collected.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	if (!TestFalse(TEXT("the collection collects the asset the node waited on"), Gone.IsValid()))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the frame end behind binds the waiting node once, to the rig its mesh names, and not the twin"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Waiting).NumBinds == WaitingBinds + 1u && Waiting.IsBound()
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Twin).NumBinds == TwinBinds && !Twin.IsBound());
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	TestTrue(TEXT("a collection and 16 frame ends behind bind neither node"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Waiting).NumBinds == WaitingBinds + 1u
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Twin).NumBinds == TwinBinds);
	OnCollected.Evaluate(Waiting);
	TestNotNull(TEXT("the rebound node's evaluation evaluates the rig"), FRL5SharedRigsTestSeam::GetRigInstance(Waiting));
	return true;
}

// The frame end binds a node on each change it follows while the mesh keeps its asset - the threshold its update takes,
// the mesh LOD behind the node's CacheBones, new user data naming the asset behind it, the node's CacheBones alone, the
// residency's rebind ask, a morph target added to the mesh behind the node's CacheBones, an undo on the asset, the
// asset's image replaced and handed back, the node's re-initialization and the evaluation behind it, the mesh swapped for
// one of the same skeleton and for one of another, each behind the node's CacheBones, as the engine runs it behind a LOD
// change and a mesh set - and looks its residency up once behind each, twice behind the re-initialization on a host
// that cannot render, its own Bind's and the bind of the frame end whose look finds the LOD real that the evaluation
// asked; a bind that finds the mesh's new capture unmapped asks its own rebind, which the frame end behind binds once;
// a steady frame end behind each looks none up.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAKeyedBindLooksUpOnEachChangeItFollows,
	"RigLogic5.RL5.AnimNode.AFrameEndsBindLooksItsResidencyUpOnEachChangeItFollowsAndASteadyFrameEndLooksNoneUp",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAKeyedBindLooksUpOnEachChangeItFollows::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	FMeshOfTheAuthoredRig OfAnotherSkeleton;
	if (!Fixture.Build(*this) || !OfAnotherSkeleton.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const FAuthoredRig Another = AuthorRig(*this, 1u);
	if (!TestTrue(TEXT("the asset has a residency, and a second image of its rig stands"), Residency.IsValid() && Another.Image.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the node is bound"), Node.IsBound());

	USkeletalMesh* Mesh = Fixture.Mesh.Get();
	UDNA3Asset* Asset = Fixture.Asset.Get();
	const TSharedRef<FDNA3Image> Original = Asset->GetImage().ToSharedRef();
	// A mesh of Skeleton's bones and the fixture's morph targets carrying the fixture's asset.
	const auto MeshOn = [Mesh, Asset](USkeleton& Skeleton)
	{
		TStrongObjectPtr<USkeletalMesh> Made(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
		Made->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(&Skeleton);
		Made->SetRefSkeleton(Skeleton.GetReferenceSkeleton());
		Made->SetMorphTargetNames(Mesh->GetMorphTargetNames());
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Made.Get(), NAME_None, RF_Transient);
		UserData->DNA3Asset = Asset;
		Made->AddAssetUserData(UserData);
		return Made;
	};
	// Made at their swaps, with the mesh's morph targets of that moment.
	TStrongObjectPtr<USkeletalMesh> OfTheSameSkeleton;
	TStrongObjectPtr<USkeletalMesh> OnAnotherSkeleton;
	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	struct FChange
	{
		const TCHAR* Name;
		TFunction<void()> Make;
		uint32 NumLookups;
		// The frame end's behind it: the rebind the change's bind asked itself.
		uint32 NumLookupsBehind;
	};
	const FChange Changes[] = {
		{TEXT("the threshold, taken by the node's update"), [&Node, &Update]() { Node.LODThreshold = 4; Node.Update_AnyThread(Update); }, 1u, 0u},
		{TEXT("the mesh LOD, behind the node's CacheBones"), [&Node, &CacheBones, &Fixture]() { Fixture.Component->SetPredictedLODLevel(1); Node.CacheBones_AnyThread(CacheBones); }, 1u, 0u},
		{TEXT("new user data naming the asset, behind the node's CacheBones"), [&Node, &CacheBones, Mesh, Asset]()
			{
				Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
				UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
				UserData->DNA3Asset = Asset;
				Mesh->AddAssetUserData(UserData);
				Node.CacheBones_AnyThread(CacheBones);
			}, 1u, 0u},
		{TEXT("the node's CacheBones"), [&Node, &CacheBones]() { Node.CacheBones_AnyThread(CacheBones); }, 1u, 0u},
		{TEXT("the residency's rebind ask"), [&Residency]() { Residency->MarkRebindDue(); }, 1u, 0u},
		{TEXT("a morph target added to the mesh, behind the node's CacheBones"), [&Node, &CacheBones, Mesh]()
			{
				TArray<FName> MorphTargetNames(Mesh->GetMorphTargetNames());
				MorphTargetNames.Add(FName(TEXT("AddedMorphTarget")));
				Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
				Node.CacheBones_AnyThread(CacheBones);
			}, 1u, 1u},
		{TEXT("an undo on the asset"), [Asset]() { Asset->PostEditUndo(nullptr); }, 1u, 0u},
		{TEXT("the asset's image replaced and handed back"), [Asset, &Another, &Original]()
			{
				FDNA3AssetTestSeam::HandOut(*Asset, Another.Image.ToSharedRef());
				FDNA3AssetTestSeam::HandOut(*Asset, Original);
			}, 1u, 0u},
		{TEXT("the node's re-initialization and the evaluation behind it"), [&Node, &Fixture, AnimInstance]()
			{
				Node.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
				Fixture.Evaluate(Node);
			}, FApp::CanEverRender() ? 1u : 2u, 0u},
		{TEXT("the mesh swapped for one of the same skeleton, behind the node's CacheBones"), [&Node, &CacheBones, &Fixture, &OfTheSameSkeleton, &MeshOn]()
			{
				OfTheSameSkeleton = MeshOn(*Fixture.Skeleton);
				Fixture.Component->SetSkinnedAssetAndUpdate(OfTheSameSkeleton.Get(), true);
				Node.CacheBones_AnyThread(CacheBones);
			}, 1u, 1u},
		{TEXT("the mesh swapped for one of another skeleton, behind the node's CacheBones"), [&Node, &CacheBones, &Fixture, &OfAnotherSkeleton, &OnAnotherSkeleton, &MeshOn]()
			{
				OnAnotherSkeleton = MeshOn(*OfAnotherSkeleton.Skeleton);
				Fixture.Component->SetSkinnedAssetAndUpdate(OnAnotherSkeleton.Get(), true);
				Node.CacheBones_AnyThread(CacheBones);
			}, 1u, 1u},
	};
	const uint32 Bound = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("bound: a steady frame end's residency lookups"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) - Bound, 0u);
	for (const FChange& Change : Changes)
	{
		const uint32 Unchanged = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		Change.Make();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		const uint32 Changed = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		TestEqual(*FString::Printf(TEXT("%s: the frame end's residency lookups"), Change.Name), Changed - Unchanged, Change.NumLookups);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		const uint32 Behind = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		TestEqual(*FString::Printf(TEXT("%s: the residency lookups of the frame end behind, the rebind its bind asked itself"), Change.Name), Behind - Changed, Change.NumLookupsBehind);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		TestEqual(*FString::Printf(TEXT("behind %s: a steady frame end's residency lookups"), Change.Name), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) - Behind, 0u);
	}
	return true;
}

// A head bound on its mesh whose component's mesh is swapped, with no initialization, for one of the same bones in another
// order - jaw and brow traded -: its CacheBones takes no bind's outcome, and one evaluation ahead of any frame end passes the
// source pose through, bit for bit, where the first mesh's mapping would write its joints onto the second mesh's bones of
// their indices. Twice: with nothing waiting, where the node's own copy maps the first mesh; and behind a bind on the
// first mesh the node has not applied, which that evaluation applies once and does not take as its mapping. Behind the
// frame ends that bind and map the second mesh, each of its bones is evaluated as the first mesh's bone of its name.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMeshSwappedWithoutAnInitializationPassesThrough,
	"RigLogic5.RL5.AnimNode.AMeshSwappedWithoutAnInitializationPassesTheSourcePoseThroughUntilTheFrameEndMapsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMeshSwappedWithoutAnInitializationPassesThrough::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const auto Run = [this, Rigs](const TCHAR* What, bool bFirstMeshsBindWaiting)
	{
		FMeshOfTheAuthoredRig Fixture;
		if (!Fixture.Build(*this))
		{
			return;
		}
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
		if (!TestTrue(*FString::Printf(TEXT("%s: the asset has a residency"), What), Residency.IsValid()))
		{
			return;
		}
		FPoseAndCurves Source;
		Source.Pose = Fixture.ReferencePose();
		FAnimNode_RL5 Node;
		Fixture.Start(Node, Source);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		const TArray<FTransform> OnTheFirst = Fixture.Evaluate(Node);
		if (!TestTrue(*FString::Printf(TEXT("%s: premise: bound on the first mesh, its pose not the source's"), What), Node.IsBound() && OnTheFirst.Num() == FAuthoredRig::NumJoints && !SameBits(OnTheFirst, Source.Pose)))
		{
			return;
		}

		// The second mesh's bone Bone is the authored joint Order[Bone]; the order is its own inverse, so the bone of a
		// joint's parent is Order of that parent.
		const int32 Order[FAuthoredRig::NumJoints] = {0, 2, 1, 3, 4};
		const TStrongObjectPtr<USkeleton> Traded(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
		{
			FReferenceSkeletonModifier Modifier(Traded.Get());
			for (int32 Bone = 0; Bone < FAuthoredRig::NumJoints; ++Bone)
			{
				const FAuthoredRig::FJoint& Joint = FAuthoredRig::Joints()[Order[Bone]];
				Modifier.Add(FMeshBoneInfo(Joint.Name, Joint.Name, Bone == 0 ? INDEX_NONE : Order[Joint.Parent]),
					FTransform(FQuat(Joint.MeshRotation), FVector(Joint.MeshTranslation), FVector(Joint.Scale)));
			}
		}
		const TStrongObjectPtr<USkeletalMesh> Second(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
		Second->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Traded.Get());
		Second->SetRefSkeleton(Traded->GetReferenceSkeleton());
		Second->SetMorphTargetNames(FAuthoredRig::MorphTargetCurves());
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Second.Get(), NAME_None, RF_Transient);
		if (!TestNotNull(*FString::Printf(TEXT("%s: the second mesh's user data"), What), UserData))
		{
			return;
		}
		UserData->DNA3Asset = Fixture.Asset.Get();
		Second->AddAssetUserData(UserData);
		if (bFirstMeshsBindWaiting)
		{
			if (!TestTrue(*FString::Printf(TEXT("%s: premise: a rebind asked on the first mesh"), What), FRL5SharedRigsTestSeam::MarkRebindDue(Node)))
			{
				return;
			}
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
		}
		// As SetSkeletalMeshWithoutResettingAnimation swaps it: the required bones made again for the second mesh and the
		// node's CacheBones behind them, no initialization.
		Fixture.Component->SetSkinnedAssetAndUpdate(Second.Get(), false);
		Fixture.Component->RequiredBones.Reset();
		for (int32 Bone = 0; Bone < FAuthoredRig::NumJoints; ++Bone)
		{
			Fixture.Component->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
		}
		Fixture.Component->GetSharedRequiredBones()->Reset();
		Fixture.Proxy.RecalcRequiredBones(Fixture.Component.Get(), Second.Get());
		if (!TestTrue(*FString::Printf(TEXT("%s: premise: the required bones are the second mesh's"), What), Fixture.Proxy.GetRequiredBones().IsValid() && Fixture.Proxy.GetRequiredBones().GetSkeletalMeshAsset() == Second.Get()))
		{
			return;
		}
		// The record's type is the node's private binding's: named through the seam alone.
		const auto AheadOfCacheBones = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
		Node.CacheBones_AnyThread(CacheBones);
		const auto BehindCacheBones = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		TestEqual(*FString::Printf(TEXT("%s: the CacheBones takes no bind's outcome"), What), BehindCacheBones.NumApplies, AheadOfCacheBones.NumApplies);
		Source.Pose = Second->GetRefSkeleton().GetRefBonePose();
		TestTrue(*FString::Printf(TEXT("%s: one evaluation ahead of any frame end passes the source pose through, bit for bit"), What), SameBits(Fixture.Evaluate(Node), Source.Pose));
		const auto BehindTheEvaluation = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		TestEqual(*FString::Printf(TEXT("%s: the evaluation applies the first mesh's waiting bind once, or nothing"), What), BehindTheEvaluation.NumApplies, BehindCacheBones.NumApplies + (bFirstMeshsBindWaiting ? 1u : 0u));

		for (int32 Frame = 0; Frame < 8; ++Frame)
		{
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
		}
		TArray<FTransform> ByName;
		for (int32 Bone = 0; Bone < FAuthoredRig::NumJoints; ++Bone)
		{
			ByName.Add(OnTheFirst[Order[Bone]]);
		}
		const TArray<FTransform> OnTheSecond = Fixture.Evaluate(Node);
		TestTrue(*FString::Printf(TEXT("%s: behind the frame ends that map the second mesh, each of its bones is the first mesh's bone of its name, bit for bit"), What),
			Node.IsBound() && SameBits(OnTheSecond, ByName));
	};
	Run(TEXT("nothing waiting"), false);
	Run(TEXT("the first mesh's bind waiting"), true);
	return true;
}

// A steady frame binds nothing whole: a bound node's Bind, frame after frame with nothing changed, looks no residency
// up, keeps its rig instance and asks its residency for no rebind.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASteadyFrameBindsNothingWhole,
	"RigLogic5.RL5.AnimNode.ASteadyFrameLooksNoResidencyUpAndKeepsWhatItHolds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASteadyFrameBindsNothingWhole::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	const FRL5RigInstance* Instance = FRL5SharedRigsTestSeam::GetRigInstance(Node);
	if (!TestTrue(TEXT("the node is bound and holds its rig instance"), Node.IsBound() && Instance != nullptr))
	{
		return false;
	}
	const uint32 NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	const uint32 NumRebindsAsked = FRL5SharedRigsTestSeam::GetNumRebindsAsked(*Residency);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		Fixture.Evaluate(Node);
	}
	TestEqual(TEXT("sixteen steady frames look no residency up"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs), NumLookups);
	TestTrue(TEXT("and keep the rig instance and ask the residency for no rebind"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) == Instance && FRL5SharedRigsTestSeam::GetNumRebindsAsked(*Residency) == NumRebindsAsked);
	return true;
}

// A steady PreUpdate runs no bind, looks no residency up and reports nothing; each rebind asked of the node - its
// CacheBones, its residency's ask - runs one bind at the next PreUpdate, which reports once, and the PreUpdates behind it
// none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASteadyPreUpdateRunsNoBind,
	"RigLogic5.RL5.AnimNode.ASteadyPreUpdateRunsNoBindAndEachRebindAskedRunsOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASteadyPreUpdateRunsNoBind::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	// A render decided its LOD, on a host that renders: each bind finds it real and reports it.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("the node is bound"), Node.IsBound()))
	{
		return false;
	}
	struct FCounts
	{
		uint32 NumBinds = 0;
		uint32 NumLookups = 0;
		uint32 NumReports = 0;
	};
	// What NumFrames PreUpdates ran: binds, residency lookups, reports.
	const auto Run = [Rigs, &Residency, AnimInstance, &Node](int32 NumFrames)
	{
		const uint32 BindsAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
		const uint32 LookupsAhead = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
		const uint32 ReportsAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports;
		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
		}
		FCounts Counts;
		Counts.NumBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds - BindsAhead;
		Counts.NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs) - LookupsAhead;
		Counts.NumReports = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports - ReportsAhead;
		return Counts;
	};
	const FCounts Steady = Run(16);
	TestTrue(TEXT("sixteen steady PreUpdates: no bind, no residency lookup, no report, no rebind asked"),
		Steady.NumBinds == 0u && Steady.NumLookups == 0u && Steady.NumReports == 0u && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	const TFunction<void()> Asks[] = {
		[&Node, &CacheBones]() { Node.CacheBones_AnyThread(CacheBones); },
		[&Residency]() { Residency->MarkRebindDue(); },
	};
	const TCHAR* const AskNames[] = {TEXT("the node's CacheBones"), TEXT("its residency's rebind ask")};
	for (int32 Ask = 0; Ask < 2; ++Ask)
	{
		Asks[Ask]();
		const bool bAsked = FRL5SharedRigsTestSeam::IsRebindDue(Node);
		const FCounts Behind = Run(1);
		const FCounts Steadily = Run(4);
		TestTrue(*FString::Printf(TEXT("%s: a rebind asked, one bind, one lookup and one report at the next PreUpdate"), AskNames[Ask]),
			bAsked && Behind.NumBinds == 1u && Behind.NumLookups == 1u && Behind.NumReports == 1u);
		TestTrue(*FString::Printf(TEXT("%s: none in the four PreUpdates behind it"), AskNames[Ask]), Steadily.NumBinds == 0u && Steadily.NumLookups == 0u && Steadily.NumReports == 0u);
	}
	return true;
}

// A steady frame's end walks no residency and samples no bound node: the walk comes back at the first frame's end past the
// earliest time a LOD in use can go out of use, its node's last update behind the eviction delay, and not at that time.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASteadyFrameEndWalksNoResidency,
	"RigLogic5.RL5.AnimNode.ASteadyFrameEndWalksNoResidencyUntilALODInUseCanGoOutOfUse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASteadyFrameEndWalksNoResidency::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	// A render decided its LOD, on a host that renders: the update finds it real and reports it.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	// Again behind the first frame ends, which ask a rebind where the eviction delay set above changed it.
	const bool bSettled = SettleFrameEnds(*Rigs, Start);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("premise: the node is bound, the frame ends settle"), Node.IsBound() && bSettled && SettleFrameEnds(*Rigs, Start))
		|| !TestEqual(TEXT("premise: the node's LOD is in use"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency), 0))
	{
		return false;
	}
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const double OutOfUse = Start + static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 0.1 * static_cast<double>(Frame));
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse);
	TestTrue(TEXT("seventeen steady frame ends, the last at the eviction delay's end: no walk, the LOD in use"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0 && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse + 0.1);
	TestTrue(TEXT("the frame end past it walks once: the LOD out of use, the node not updated asked nothing"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks + 1u && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	return true;
}

// Under an eviction delay of 0, frames a thirtieth of a second apart, each frame's application time set ahead of its
// PreUpdate and update as the engine sets it: an update stamps the frame's application time, which the engine's frame end
// compares with: the head updated every frame keeps its LOD in use over 16 frames, asked nothing. Not updated for one
// frame, its LOD goes out of use at that frame's end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeUpdatedEveryFrameStaysInUseAtNoDelay,
	"RigLogic5.RL5.AnimNode.ANodeUpdatedEveryFrameStaysInUseAtAnEvictionDelayOfZeroOnTheFramesApplicationTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeUpdatedEveryFrameStaysInUseAtNoDelay::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	// Takes the application's time back at the end. Inside, each frame sets it as the engine does.
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	// A render decided its LOD, on a host that renders: the update finds it real and reports it.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	const auto EndFrame = [Rigs, &Node, &Fixture, &Update, Start](int32 Index, bool bUpdated)
	{
		FApp::SetCurrentTime(Start + static_cast<double>(Index) / 30.0);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		if (bUpdated)
		{
			Node.Update_AnyThread(Update);
		}
		FRL5SharedRigsTestSeam::OnEndFrame(*Rigs);
	};
	// The binds, the report, and the rebind the eviction delay's change asks.
	for (int32 Index = 1; Index <= 3; ++Index)
	{
		EndFrame(Index, true);
	}
	if (!TestTrue(TEXT("premise: the node is bound and its LOD in use"), Node.IsBound() && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0))
	{
		return false;
	}
	bool bInUse = true;
	bool bStampedTheFramesTime = true;
	for (int32 Index = 4; Index < 20; ++Index)
	{
		const double FrameTime = Start + static_cast<double>(Index) / 30.0;
		FApp::SetCurrentTime(FrameTime);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		Node.Update_AnyThread(Update);
		const TOptional<double> Stamped = FRL5SharedRigsTestSeam::GetLastUpdatedSeconds(Node);
		bStampedTheFramesTime = bStampedTheFramesTime && Stamped.IsSet() && Stamped.GetValue() == FrameTime && FAppTime::GetApproximateCurrentTime() == FrameTime;
		FRL5SharedRigsTestSeam::OnEndFrame(*Rigs);
		bInUse = bInUse && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0;
	}
	TestTrue(TEXT("updated every frame at an eviction delay of 0: the LOD in use at each of 16 frame ends, the node asked nothing"), bInUse && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	TestTrue(TEXT("each update stamps its frame's application time, the time the frame's end compares with"), bStampedTheFramesTime);
	EndFrame(20, false);
	TestEqual(TEXT("not updated for one frame: its LOD out of use at that frame's end"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency), INDEX_NONE);
	return true;
}

// In use means updated, not evaluated, on the one clock: of two heads on two residencies, the one updated every frame and
// never drawn keeps its LOD past the eviction delay; the one not updated keeps it up to the delay behind its initialization and
// loses it at the first frame's end past it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnUpdatedHeadKeepsItsLOD,
	"RigLogic5.RL5.AnimNode.AHeadUpdatedAndNotDrawnKeepsItsLODAndOneNotUpdatedLosesItAtTheEvictionDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnUpdatedHeadKeepsItsLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Updated;
	FMeshOfTheAuthoredRig Idle;
	if (!Updated.Build(*this) || !Idle.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> OfUpdated = Rigs != nullptr ? Rigs->GetResidency(*Updated.Asset) : nullptr;
	const TSharedPtr<FRL5Residency> OfIdle = Rigs != nullptr ? Rigs->GetResidency(*Idle.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("two residencies"), OfUpdated.IsValid() && OfIdle.IsValid() && OfUpdated != OfIdle))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves UpdatedSource;
	UpdatedSource.Pose = Updated.ReferencePose();
	FPoseAndCurves IdleSource;
	IdleSource.Pose = Idle.ReferencePose();
	FAnimNode_RL5 UpdatedNode;
	FAnimNode_RL5 IdleNode;
	// A render decided their LODs, on a host that renders: the updates find them real and report them.
	Updated.Component->bRecentlyRendered = true;
	Idle.Component->bRecentlyRendered = true;
	Updated.Start(UpdatedNode, UpdatedSource);
	Idle.Start(IdleNode, IdleSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	if (!TestTrue(TEXT("premise: both LODs in use"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfUpdated) == 0 && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfIdle) == 0))
	{
		return false;
	}
	const FAnimationUpdateContext Update(&Updated.Proxy, 0.5f);
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	bool bKept = true;
	bool bIdleKeptUpToTheDelay = true;
	for (int32 Frame = 1; Frame <= 10; ++Frame)
	{
		const double Now = Start + 0.5 * static_cast<double>(Frame);
		FApp::SetCurrentTime(Now);
		UpdatedNode.Update_AnyThread(Update);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		bKept = bKept && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfUpdated) == 0;
		bIdleKeptUpToTheDelay = bIdleKeptUpToTheDelay && (Now - Start > DelaySeconds || FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfIdle) == 0);
	}
	TestTrue(TEXT("the updated head's LOD stays in use through five seconds"), bKept);
	TestTrue(TEXT("the idle head's LOD is in use up to the delay behind its initialization"), bIdleKeptUpToTheDelay);
	TestEqual(TEXT("and out of use past it"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfIdle), INDEX_NONE);
	return true;
}

// A node whose frame ends run every frame and that is never updated - in an inactive branch of its graph - loses its LOD
// once, at the eviction delay behind its initialization and not before, and through three more delays binds, reports and
// fetches no more than its twin, a node of the same rig: none, asked nothing. One update behind them asks the rebind,
// which the frame end behind binds ahead of its walk, reporting the LOD, in use again from that frame's end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeNeverUpdatedLosesItsLODOnce,
	"RigLogic5.RL5.AnimNode.ANodeNeverUpdatedLosesItsLODOnceAtTheEvictionDelayAndOneUpdateReportsItAgainAtTheFrameEndBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeNeverUpdatedLosesItsLODOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Inactive;
	FMeshOfTheAuthoredRig Twin;
	if (!Inactive.Build(*this) || !Twin.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> OfInactive = Rigs != nullptr ? Rigs->GetResidency(*Inactive.Asset) : nullptr;
	const TSharedPtr<FRL5Residency> OfTwin = Rigs != nullptr ? Rigs->GetResidency(*Twin.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("two residencies"), OfInactive.IsValid() && OfTwin.IsValid() && OfInactive != OfTwin))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Inactive.ReferencePose();
	FPoseAndCurves TwinSource;
	TwinSource.Pose = Twin.ReferencePose();
	FAnimNode_RL5 Node;
	FAnimNode_RL5 TwinNode;
	// A render decided their LODs, on a host that renders: the PreUpdates find them real and report them.
	Inactive.Component->bRecentlyRendered = true;
	Twin.Component->bRecentlyRendered = true;
	Inactive.Start(Node, Source);
	Twin.Start(TwinNode, TwinSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	// Again behind the first frame's end, which asks a rebind where the eviction delay set above changed it.
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	if (!TestTrue(TEXT("premise: both nodes bound, both LODs in use"), Node.IsBound() && TwinNode.IsBound()
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfInactive) == 0 && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfTwin) == 0))
	{
		return false;
	}
	struct FCounts
	{
		uint32 NumBinds = 0;
		uint32 NumReports = 0;
		uint32 NumFetches = 0;
	};
	const auto CountOf = [](const FAnimNode_RL5& Of, const FRL5Residency& Residency)
	{
		FCounts Counts;
		Counts.NumBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Of).NumBinds;
		Counts.NumReports = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumBoundNodeReports;
		Counts.NumFetches = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches;
		return Counts;
	};
	const FCounts Ahead = CountOf(Node, *OfInactive);
	const FCounts TwinAhead = CountOf(TwinNode, *OfTwin);
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	bool bInUseToTheDelay = true;
	bool bOutOfUsePastIt = true;
	bool bAsTheTwin = true;
	// Four delays, a frame each half second.
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		const double Now = Start + 0.5 * static_cast<double>(Frame);
		FApp::SetCurrentTime(Now);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		const int32 InUse = FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfInactive);
		bInUseToTheDelay = bInUseToTheDelay && (Now - Start > DelaySeconds || InUse == 0);
		bOutOfUsePastIt = bOutOfUsePastIt && (Now - Start <= DelaySeconds || InUse == INDEX_NONE);
		bAsTheTwin = bAsTheTwin && InUse == FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfTwin);
	}
	const FCounts Behind = CountOf(Node, *OfInactive);
	const FCounts TwinBehind = CountOf(TwinNode, *OfTwin);
	TestTrue(TEXT("its LOD in use up to the delay behind its initialization"), bInUseToTheDelay);
	TestTrue(TEXT("and out of use at every frame's end past it, as its twin's"), bOutOfUsePastIt && bAsTheTwin);
	TestTrue(TEXT("through the four delays no bind, report or fetch, as its twin, and no rebind asked"),
		Behind.NumBinds == Ahead.NumBinds && Behind.NumReports == Ahead.NumReports && Behind.NumFetches == Ahead.NumFetches
		&& TwinBehind.NumBinds == TwinAhead.NumBinds && TwinBehind.NumReports == TwinAhead.NumReports && TwinBehind.NumFetches == TwinAhead.NumFetches
		&& !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	// A rebind pushed at the node out of use - a CacheBones, then the frame end's bind - binds once and reports and fetches
	// nothing.
	const FAnimationCacheBonesContext CacheBones(&Inactive.Proxy);
	Node.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 0.5 * 16.0);
	const FCounts Rebound = CountOf(Node, *OfInactive);
	TestTrue(TEXT("a rebind pushed out of use binds once, reports no LOD, fetches nothing and leaves the LOD out of use"),
		Rebound.NumBinds == Behind.NumBinds + 1u && Rebound.NumReports == Behind.NumReports && Rebound.NumFetches == Behind.NumFetches
		&& !FRL5SharedRigsTestSeam::IsRebindDue(Node) && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfInactive) == INDEX_NONE);

	const double Updated = Start + 0.5 * 17.0;
	FApp::SetCurrentTime(Updated);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const FAnimationUpdateContext Update(&Inactive.Proxy, 0.5f);
	Node.Update_AnyThread(Update);
	const bool bAsked = FRL5SharedRigsTestSeam::IsRebindDue(Node);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Updated);
	const FCounts Reported = CountOf(Node, *OfInactive);
	const bool bInUseAtTheUpdate = FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfInactive) == 0 && !FRL5SharedRigsTestSeam::IsRebindDue(Node);
	const double Next = Updated + 0.5;
	FApp::SetCurrentTime(Next);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Next);
	const FCounts Steady = CountOf(Node, *OfInactive);
	TestTrue(TEXT("one update asks the rebind, which the frame end behind it binds ahead of its walk: the LOD in use from that frame's end"), bAsked && bInUseAtTheUpdate);
	TestTrue(TEXT("that bind binds once and reports once, fetching nothing"),
		Reported.NumBinds == Rebound.NumBinds + 1u && Reported.NumReports == Rebound.NumReports + 1u && Reported.NumFetches == Rebound.NumFetches);
	TestTrue(TEXT("the frame end behind binds, reports and fetches nothing"), Steady.NumBinds == Reported.NumBinds && Steady.NumReports == Reported.NumReports && Steady.NumFetches == Reported.NumFetches);
	TestEqual(TEXT("and the LOD is in use at its end"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfInactive), 0);
	return true;
}

// A LOD a node's bind reported counts for Finish from the report, ahead of any frame's end: with no rig, FinishAllCompilation
// waits for a fetch whose locked image ended while one is reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALODReportedCountsForFinishFromItsReport,
	"RigLogic5.RL5.AnimNode.ALODANodeReportedCountsForFinishFromItsReportAheadOfAnyFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeALODReportedCountsForFinishFromItsReport::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.Build(*this) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency, no rig"), Residency.IsValid() && !Residency->GetRig().Rig.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	// A render decided its LOD, on a host that renders: the PreUpdate finds it real and reports it.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	const bool bNoneAtTheInitialization = !FRL5SharedRigsTestSeam::IsLODReportedOrInUse(*Residency);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the initialization reports no LOD; the bind behind it reports one, which counts ahead of any frame's end"),
		bNoneAtTheInitialization && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == 1u && FRL5SharedRigsTestSeam::IsLODReportedOrInUse(*Residency));
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	TestTrue(TEXT("and at the frame's end behind it, in use"), FRL5SharedRigsTestSeam::IsLODReportedOrInUse(*Residency));
	Held->Release([](int32) { return EStatus::Done; });
	return true;
}

// Frame ends over a crowd - two nodes on a rig and one on a refused rig, each reporting its LOD - walk no residency once
// the refused rig's report is taken: a refusal stands for its residency's life, and its residency is quiet.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARefusedRigIsQuiet,
	"RigLogic5.RL5.AnimNode.FrameEndsOverACrowdWithARefusedRigWalkNoResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARefusedRigIsQuiet::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Healthy;
	FMeshOfTheAuthoredRig OnRefused;
	if (!Healthy.Build(*this) || !OnRefused.Build(*this))
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Refused(AuthorAsset(*this, 1u, AuthorMoreControlsThanSlots));
	if (!TestTrue(TEXT("an asset of a rig the library refuses"), Refused.IsValid()))
	{
		return false;
	}
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 0);
	TakeRigAhead(*this, *Refused, *OnRefused.Mesh);
	OnRefused.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Refused.Get();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> OfRefused = Rigs != nullptr ? Rigs->GetResidency(*Refused) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the refused asset's residency stands refused: no rig, Resident"),
		OfRefused.IsValid() && !OfRefused->GetRig().Rig.IsValid() && OfRefused->GetRig().Fetch == ERL5ImageFetch::Resident))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Healthy.ReferencePose();
	FPoseAndCurves RefusedSource;
	RefusedSource.Pose = OnRefused.ReferencePose();
	FAnimNode_RL5 First;
	FAnimNode_RL5 Second;
	FAnimNode_RL5 OnTheRefused;
	// A render decided their LODs, on a host that renders: the PreUpdates find them real and report them.
	Healthy.Component->bRecentlyRendered = true;
	OnRefused.Component->bRecentlyRendered = true;
	Healthy.Start(First, Source);
	Healthy.Start(Second, Source);
	OnRefused.Start(OnTheRefused, RefusedSource);
	const auto PreUpdateAll = []()
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	};
	PreUpdateAll();
	const bool bSettled = SettleFrameEnds(*Rigs, Start);
	// Again behind the frame ends, which ask a rebind where the eviction delay set above changed it.
	PreUpdateAll();
	if (!TestTrue(TEXT("premise: two nodes bound, the third passing through on the refused rig, the frame ends settle"),
		First.IsBound() && Second.IsBound() && !OnTheRefused.IsBound() && bSettled && SettleFrameEnds(*Rigs, Start))
		|| !TestEqual(TEXT("premise: the refused rig's node reports its LOD"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfRefused), 0))
	{
		return false;
	}
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		const double Now = Start + 0.1 * static_cast<double>(Frame);
		FApp::SetCurrentTime(Now);
		PreUpdateAll();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestEqual(TEXT("sixteen frame ends walk no residency"), FRL5SharedRigsTestSeam::GetNumWalks(*Rigs), Walks);
	TestEqual(TEXT("and the refused rig's LOD stays in use"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfRefused), 0);
	return true;
}

// Each rebind asked reaches every node bound under that residency by its next PreUpdate and no node bound under another:
// an undo on the asset, the residency's own ask (every change of what a bind finds of it), and the eviction delay's
// console variable changed, which the frame's end behind it asks of every residency.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeEachRebindAskReachesItsResidencysNodes,
	"RigLogic5.RL5.AnimNode.EachRebindAskedReachesEveryNodeOfItsResidencyAndNoOther",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeEachRebindAskReachesItsResidencysNodes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig First;
	FMeshOfTheAuthoredRig Second;
	if (!First.Build(*this) || !Second.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> OfFirst = Rigs != nullptr ? Rigs->GetResidency(*First.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the first asset's residency"), OfFirst.IsValid()))
	{
		return false;
	}
	FPoseAndCurves FirstSource;
	FirstSource.Pose = First.ReferencePose();
	FPoseAndCurves SecondSource;
	SecondSource.Pose = Second.ReferencePose();
	FAnimNode_RL5 OnFirst;
	FAnimNode_RL5 AlsoOnFirst;
	FAnimNode_RL5 OnSecond;
	First.Start(OnFirst, FirstSource);
	First.Start(AlsoOnFirst, FirstSource);
	Second.Start(OnSecond, SecondSource);
	const auto BindAll = []()
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	};
	const auto NoneDue = [&OnFirst, &AlsoOnFirst, &OnSecond]()
	{
		return !FRL5SharedRigsTestSeam::IsRebindDue(OnFirst) && !FRL5SharedRigsTestSeam::IsRebindDue(AlsoOnFirst) && !FRL5SharedRigsTestSeam::IsRebindDue(OnSecond);
	};
	BindAll();
	if (!TestTrue(TEXT("premise: the three nodes are bound, none asked"), OnFirst.IsBound() && AlsoOnFirst.IsBound() && OnSecond.IsBound() && NoneDue()))
	{
		return false;
	}
	UDNA3Asset* FirstAsset = First.Asset.Get();
	struct FAsk
	{
		const TCHAR* Name;
		TFunction<void()> Make;
	};
	const FAsk Asks[] = {
		{TEXT("an undo on the first asset"), [FirstAsset]() { FirstAsset->PostEditUndo(nullptr); }},
		{TEXT("the first residency's own ask"), [&OfFirst]() { OfFirst->MarkRebindDue(); }},
	};
	for (const FAsk& Ask : Asks)
	{
		Ask.Make();
		TestTrue(*FString::Printf(TEXT("%s: both nodes of the first residency asked, the second's not"), Ask.Name),
			FRL5SharedRigsTestSeam::IsRebindDue(OnFirst) && FRL5SharedRigsTestSeam::IsRebindDue(AlsoOnFirst) && !FRL5SharedRigsTestSeam::IsRebindDue(OnSecond));
		BindAll();
		TestTrue(*FString::Printf(TEXT("%s: none asked behind the frame end's binds"), Ask.Name), NoneDue());
	}
	{
		const auto NumBindsOf = [](const FAnimNode_RL5& Node) { return FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds; };
		const uint32 OnFirstBinds = NumBindsOf(OnFirst);
		const uint32 AlsoOnFirstBinds = NumBindsOf(AlsoOnFirst);
		const uint32 OnSecondBinds = NumBindsOf(OnSecond);
		const FSetByCode Changed(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 7);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
		TestTrue(TEXT("the eviction delay changed: the frame end that reads it asks every node and binds each behind its walk, none left asked"),
			NumBindsOf(OnFirst) > OnFirstBinds && NumBindsOf(AlsoOnFirst) > AlsoOnFirstBinds && NumBindsOf(OnSecond) > OnSecondBinds && NoneDue());
	}
	return true;
}

// A node destroyed between a rebind asked and the frame's end leaves its survivor as it leaves a survivor with no such
// node: the twin histories - two nodes on one residency, the second destroyed behind the ask, and one node on another
// residency of the same rig - end with the survivors bound alike, each pose bit for bit the other's, and each residency's
// LOD in use the same.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeDestroyedBehindAnAskChangesNoSurvivor,
	"RigLogic5.RL5.AnimNode.ANodeDestroyedBetweenARebindAskedAndTheFrameEndLeavesItsSurvivorAsItsTwin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeDestroyedBehindAnAskChangesNoSurvivor::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig WithTheDestroyed;
	FMeshOfTheAuthoredRig Twin;
	if (!WithTheDestroyed.Build(*this) || !Twin.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*WithTheDestroyed.Asset) : nullptr;
	const TSharedPtr<FRL5Residency> OfTwin = Rigs != nullptr ? Rigs->GetResidency(*Twin.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("two residencies"), Residency.IsValid() && OfTwin.IsValid() && Residency != OfTwin))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = WithTheDestroyed.ReferencePose();
	FPoseAndCurves TwinSource;
	TwinSource.Pose = Twin.ReferencePose();
	FAnimNode_RL5 Survivor;
	TUniquePtr<FAnimNode_RL5> Destroyed = MakeUnique<FAnimNode_RL5>();
	FAnimNode_RL5 TwinSurvivor;
	WithTheDestroyed.Start(Survivor, Source);
	WithTheDestroyed.Start(*Destroyed, Source);
	Twin.Start(TwinSurvivor, TwinSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	WithTheDestroyed.Evaluate(Survivor);
	WithTheDestroyed.Evaluate(*Destroyed);
	Twin.Evaluate(TwinSurvivor);
	Residency->MarkRebindDue();
	OfTwin->MarkRebindDue();
	Destroyed.Reset();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> Pose = WithTheDestroyed.Evaluate(Survivor);
	const TArray<FTransform> TwinPose = Twin.Evaluate(TwinSurvivor);
	TestTrue(TEXT("the survivors are bound alike, neither asked"), Survivor.IsBound() && TwinSurvivor.IsBound() && !FRL5SharedRigsTestSeam::IsRebindDue(Survivor) && !FRL5SharedRigsTestSeam::IsRebindDue(TwinSurvivor));
	TestTrue(TEXT("each pose is the other's, bit for bit, and not the source pose"), SameBits(Pose, TwinPose) && !SameBits(Pose, WithTheDestroyed.ReferencePose()));
	TestEqual(TEXT("each residency's LOD in use is the other's"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency), FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfTwin));
	return true;
}

// A steady frame reads none of the mesh facts a capture compares: behind the mesh's skeleton, bone count and morph target
// names changed in place, which leave a capture read ahead of them not current, a bound node's Binds look no residency
// up and keep the node bound on its rig instance.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASteadyFrameReadsNoMeshCapture,
	"RigLogic5.RL5.AnimNode.ASteadyFrameReadsNoneOfTheMeshsSkeletonBonesOrMorphTargetNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASteadyFrameReadsNoMeshCapture::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	const FRL5RigInstance* Instance = FRL5SharedRigsTestSeam::GetRigInstance(Node);
	if (!TestTrue(TEXT("the node is bound and holds its rig instance"), Node.IsBound() && Instance != nullptr))
	{
		return false;
	}

	const TSharedRef<const FRL5MeshCapture> Ahead = FRL5MeshCapture::Read(*Fixture.Mesh);
	// Another skeleton, of its own GUID, of the authored rig's bones and one more.
	const TStrongObjectPtr<USkeleton> Grown(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
	{
		FReferenceSkeletonModifier Modifier(Grown.Get());
		for (int32 Index = 0; Index < FAuthoredRig::NumJoints; ++Index)
		{
			const FAuthoredRig::FJoint& Joint = FAuthoredRig::Joints()[Index];
			Modifier.Add(FMeshBoneInfo(Joint.Name, Joint.Name, Index == 0 ? INDEX_NONE : Joint.Parent),
				FTransform(FQuat(Joint.MeshRotation), FVector(Joint.MeshTranslation), FVector(Joint.Scale)));
		}
		Modifier.Add(FMeshBoneInfo(FName(TEXT("AddedBone")), FString(TEXT("AddedBone")), 0), FTransform::Identity);
	}
	Fixture.Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Grown.Get());
	Fixture.Mesh->SetRefSkeleton(Grown->GetReferenceSkeleton());
	TArray<FName> MorphTargetNames(Fixture.Mesh->GetMorphTargetNames());
	MorphTargetNames.Add(FName(TEXT("AddedMorphTarget")));
	Fixture.Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
	if (!TestFalse(TEXT("a capture read ahead of the changes is not current behind them"), Ahead->IsCurrent(*Fixture.Mesh, ERL5NameCheck::Skip)))
	{
		return false;
	}

	const uint32 NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	for (int32 Frame = 0; Frame < 4; ++Frame)
	{
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	TestEqual(TEXT("four steady frames behind the changes look no residency up"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs), NumLookups);
	TestTrue(TEXT("and keep the node bound on its rig instance"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == Instance);
	return true;
}

// User data added to a live mesh, with no initialization and no LOD change, is not found by the next frame's Bind and is
// by the Bind behind the node's next CacheBones, as the legacy node finds it: a node on the mesh with its user data
// removed passes the source pose through; the user data added back leaves it so for a frame, and its CacheBones binds it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeUserDataAddedToALiveMeshIsFoundBehindTheNextCacheBones,
	"RigLogic5.RL5.AnimNode.UserDataAddedToALiveMeshIsFoundBehindTheNextCacheBonesNotOnTheNextFrame",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeUserDataAddedToALiveMeshIsFoundBehindTheNextCacheBones::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	const TStrongObjectPtr<UDNA3AssetUserData> UserData(Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>());
	Fixture.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestFalse(TEXT("on the mesh without its user data the node is not bound"), Node.IsBound()))
	{
		return false;
	}
	Fixture.Mesh->AddAssetUserData(UserData.Get());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestFalse(TEXT("the user data added back: the next frame's Bind does not find it"), Node.IsBound());
	Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the Bind behind the node's CacheBones finds it and binds the node"), Node.IsBound());
	return true;
}

// A node on the holder another node's Bind replaced takes up the new holder at its next Bind: a morph target of the
// mesh replaced by one of another name, which the keyed node's steady frame does not read; a node re-initialized ahead
// of it reads the names and its Bind makes the mesh's holder anew, unmapped. The keyed
// node's next Bind finds what the re-initialized node's found, and behind the new holder's publish both are bound alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTakesUpTheHolderAnotherNodesBindMade,
	"RigLogic5.RL5.AnimNode.ANodeOnAReplacedHolderTakesUpTheOneAnotherNodesBindMade",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTakesUpTheHolderAnotherNodesBindMade::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's rig stands"), Shared.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Keyed;
	FAnimNode_RL5 Reinitialized;
	Fixture.Start(Keyed, Source);
	Fixture.Start(Reinitialized, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Keyed);
	Fixture.Evaluate(Reinitialized);
	TArray<FName> MorphTargetNames(Fixture.Mesh->GetMorphTargetNames());
	if (!TestTrue(TEXT("both nodes are bound, on a mesh with a morph target"), Keyed.IsBound() && Reinitialized.IsBound() && MorphTargetNames.Num() > 0))
	{
		return false;
	}
	const uint32 NumLookups = FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("ahead of the replacement the keyed node's Bind returns at its key"), FRL5SharedRigsTestSeam::GetNumResidencyLookups(*Rigs), NumLookups);

	MorphTargetNames[0] = FName(TEXT("ReplacedMorphTarget"));
	Fixture.Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
	Reinitialized.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
	TestFalse(TEXT("the re-initialized node's Bind takes up the mesh's new holder, unmapped"), Reinitialized.IsBound());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestFalse(TEXT("the keyed node's next Bind takes it up too"), Keyed.IsBound());
	TestEqualSensitive(TEXT("the keyed node's debug line is the re-initialized node's"), DebugLineOf(Keyed, AnimInstance), DebugLineOf(Reinitialized, AnimInstance));

	PublishedMappingOf(*this, *Shared, *Fixture.Asset, *Fixture.Mesh, ERL5NameCheck::Skip);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("behind the new holder's publish both nodes are bound"), Keyed.IsBound() && Reinitialized.IsBound());
	TestEqualSensitive(TEXT("behind the publish the keyed node's debug line is the re-initialized node's"), DebugLineOf(Keyed, AnimInstance), DebugLineOf(Reinitialized, AnimInstance));
	return true;
}

// A mesh cleared from the component lets the updated node's rig and holder go at its next PreUpdate behind its CacheBones,
// which the engine runs behind a mesh set, as a node re-initialized on the component finds. The mesh set back binds both
// alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeLetsItsRigGoBehindAClearedMesh,
	"RigLogic5.RL5.AnimNode.ANodeWhoseComponentsMeshIsClearedLetsItsRigGo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeLetsItsRigGoBehindAClearedMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Keyed;
	FAnimNode_RL5 Reinitialized;
	Fixture.Start(Keyed, Source);
	Fixture.Start(Reinitialized, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Keyed);
	if (!TestTrue(TEXT("the keyed node is bound and holds its rig instance"), Keyed.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Keyed) != nullptr))
	{
		return false;
	}

	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	Fixture.Component->SetSkinnedAssetAndUpdate(nullptr, true);
	Keyed.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Reinitialized.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
	TestFalse(TEXT("with the mesh cleared the keyed node is not bound"), Keyed.IsBound());
	TestNull(TEXT("and holds no rig instance"), FRL5SharedRigsTestSeam::GetRigInstance(Keyed));
	TestEqualSensitive(TEXT("with the mesh cleared the keyed node's debug line is the re-initialized node's"), DebugLineOf(Keyed, AnimInstance), DebugLineOf(Reinitialized, AnimInstance));

	Fixture.Component->SetSkinnedAssetAndUpdate(Fixture.Mesh.Get(), true);
	Keyed.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Reinitialized.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
	TestTrue(TEXT("with the mesh set back both nodes are bound"), Keyed.IsBound() && Reinitialized.IsBound());
	TestEqualSensitive(TEXT("with the mesh set back the keyed node's debug line is the re-initialized node's"), DebugLineOf(Keyed, AnimInstance), DebugLineOf(Reinitialized, AnimInstance));
	return true;
}

// The node's update takes its LODThreshold and asks the rebind; the frame end's bind behind it at a mesh LOD past the
// threshold, under an eviction delay of 0, holds no rig instance: the debug line and one log line say so with the two
// numbers, and the source pose passes through bit for bit. Back at the threshold the frame end behind the node's update
// binds the node, which evaluates as it did.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodePastItsThresholdClaimsNothing,
	"RigLogic5.RL5.AnimNode.ANodePastItsThresholdClaimsNothingAndHoldsNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodePastItsThresholdClaimsNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	FAnimNode_RL5 Node;
	FBindLog Log;

	Fixture.Start(Node, Source);
	TestTrue(TEXT("at mesh LOD 0 the node is bound"), Node.IsBound());
	const TArray<FTransform> Bound = Fixture.Evaluate(Node);
	TestFalse(TEXT("bound, it changes the source pose"), SameBits(Bound, Fixture.ReferencePose()));

	Fixture.Component->SetPredictedLODLevel(1);
	Node.LODThreshold = 1;
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("at mesh LOD 1, its threshold, the node is bound"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);

	const int32 NumLogged = Log.Lines.Num();
	Node.LODThreshold = 0;
	// The update takes the threshold, which a bind alone never reads, and asks the rebind: it reads the proxy's LOD, which
	// this proxy, never pre-updated, holds at 0, within the threshold; the frame end's bind reads the component's LOD 1.
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("the update that takes the threshold asks the rebind"), FRL5SharedRigsTestSeam::IsRebindDue(Node));
	{
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	const FString Reason = TEXT("passing the source pose through: mesh LOD 1 is past LODThreshold 0");
	TestTrue(TEXT("past the threshold: not bound, no rig instance"), !Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
	TestEqualSensitive(TEXT("past the threshold: the debug line"), DebugLineOf(Node, AnimInstance), TEXT("(") + Reason + TEXT(")"));
	TestTrue(TEXT("past the threshold: the source pose passes through"), SameBits(Fixture.Evaluate(Node), Fixture.ReferencePose()));
	Fixture.Evaluate(Node);
	if (TestEqual(TEXT("past the threshold: one log line, however often the node binds and evaluates"), Log.Lines.Num(), NumLogged + 1))
	{
		TestEqualSensitive(TEXT("past the threshold: the log line"), Log.Lines.Last(), Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node ") + Reason);
	}
	TestTrue(TEXT("the residency of a whole image keeps the rig"), Residency->GetRig().Rig.IsValid());

	Fixture.Component->SetPredictedLODLevel(0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestFalse(TEXT("back at the threshold ahead of an update, no rebind is asked: not bound"), Node.IsBound());
	Node.Update_AnyThread(Update);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("back at the threshold: the frame end behind the update binds it again"), Node.IsBound());
	TestTrue(TEXT("and the node evaluates as it did"), SameBits(Fixture.Evaluate(Node), Bound));
	return true;
}

// A mesh whose user data names no asset, or that carries none - a dedicated server loads neither - binds a node that
// reported its LOD to nothing: from then it reports none, holds no rig instance, and passes the source pose through bit for
// bit. Each frame's end below is under an eviction delay of 0, so the LOD in use is the one its frame reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeOfNoAssetClaimsNothing,
	"RigLogic5.RL5.AnimNode.ANodeOnAMeshOfNoAssetOrNoUserDataPassesTheSourcePoseThroughAndClaimsNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeOfNoAssetClaimsNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	// Held by the test, so a frame's end with no LOD in use evicts no rig.
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's residency and its rig"), Shared.IsValid()))
	{
		return false;
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const double Now = FApp::GetCurrentTime();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	FAnimNode_RL5 Node;
	FinestLODInUseAt(*Residency, Now);
	// Each frame's time ahead of its PreUpdate, the clock of the update's stamp and of the frame's end; each PreUpdate
	// has its update behind it, as the engine runs them.
	const FSetCurrentTime Time(Now);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);

	Fixture.Start(Node, Source);
	TestTrue(TEXT("on the asset's mesh the initialization binds the node and reports no LOD"), Node.IsBound() && FinestLODInUseAt(*Residency, Now + 0.5) == INDEX_NONE);
	FApp::SetCurrentTime(Now + 1.0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("on the asset's mesh the node's update reports LOD 0"), Node.IsBound() && FinestLODInUseAt(*Residency, Now + 1.0) == 0);
	TestFalse(TEXT("bound, it changes the source pose"), SameBits(Fixture.Evaluate(Node), Fixture.ReferencePose()));

	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	UserData->DNA3Asset = nullptr;
	// A change of the mesh's user data reaches the node through the bind behind its next CacheBones.
	Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
	FApp::SetCurrentTime(Now + 2.0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("user data of no asset: not bound, no rig instance, no LOD reported"),
		!Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && FinestLODInUseAt(*Residency, Now + 2.0) == INDEX_NONE);
	TestTrue(TEXT("user data of no asset: the source pose passes through"), SameBits(Fixture.Evaluate(Node), Fixture.ReferencePose()));

	UserData->DNA3Asset = Fixture.Asset.Get();
	Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
	FApp::SetCurrentTime(Now + 3.0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("the asset named again: bound and reporting LOD 0"), Node.IsBound() && FinestLODInUseAt(*Residency, Now + 3.0) == 0);

	Fixture.Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
	FApp::SetCurrentTime(Now + 4.0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("no user data: not bound, no rig instance, no LOD reported"),
		!Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && FinestLODInUseAt(*Residency, Now + 4.0) == INDEX_NONE);
	TestTrue(TEXT("no user data: the source pose passes through"), SameBits(Fixture.Evaluate(Node), Fixture.ReferencePose()));
	return true;
}

// A node whose rig's generation has moved past its instance - here by a reserve under a frame end of a
// fragment the rig did not hold - rebinds its instance where it evaluates, with no bind ahead of it, and
// evaluates bit for bit as before: never the source pose.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeBehindItsRigsGeneration,
	"RigLogic5.RL5.AnimNode.AnInstanceBehindTheGenerationRebindsWhereItEvaluates",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeBehindItsRigsGeneration::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	if (!TestTrue(TEXT("the asset's rig, and a frame end outside every world's tick"), Shared.IsValid() && FrameEnd.IsSet()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	if (!TestTrue(TEXT("the node is bound"), Node.IsBound()))
	{
		return false;
	}
	const TArray<FTransform> Bound = Fixture.Evaluate(Node);
	TestFalse(TEXT("bound, it changes the source pose"), SameBits(Bound, Fixture.ReferencePose()));

	// Its second fragment declares one LOD, as many as the rig has: a fragment declaring more is refused.
	const TSharedPtr<FDNA3Image> Other = FDNA3ImageTestSeam::Load(AuthorLODImageBytes(*this, 0u, 2u)).Image;
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedOther = Other.IsValid() ? Other->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
	if (!TestTrue(TEXT("an image of two fragments the rig does not hold"), Other.IsValid() && LockedOther->GetDNA().fragments().size() == 2u))
	{
		return false;
	}
	FRL5RigLogic* const Changed = FRL5SharedRigsTestSeam::GetRigLogic(*Residency, FrameEnd.GetValue());
	if (Changed == nullptr)
	{
		AddError(TEXT("the residency is Idle with its rig: the rig's non-const face"));
		return false;
	}
	FRL5RigLogic& Rig = *Changed;
	const uint64 Generation = Rig.GetLibraryRig().generation();
	const pma::ScopedPtr<rl5::Reservation> Reservation = pma::makeScoped<rl5::Reservation>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	const dna3::Fragment& Arriving = *LockedOther->GetDNA().fragments()[1];
	const rl5::CompilationId JointsOfItsOneLOD{Arriving.assetId(), Arriving.fragmentId(), 0u, rl5::modules::Joints::unitType()};
	const rl5::Result Reserved = Rig.Reserve(Arriving, TConstArrayView<rl5::CompilationId>(&JointsOfItsOneLOD, 1), Reservation.get());
	if (!TestTrue(TEXT("the reserve of a fragment the rig did not hold advances the rig's generation"), static_cast<bool>(Reserved) && Rig.GetLibraryRig().generation() != Generation))
	{
		return false;
	}
	TestTrue(TEXT("behind its rig's generation, with no bind, the node evaluates as it did"), SameBits(Fixture.Evaluate(Node), Bound));
	TestTrue(TEXT("its own instance, rebound to the rig's generation"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Node)->GetLibraryInstance().generation() == Rig.GetLibraryRig().generation());
	TestTrue(TEXT("the reservation is discarded under the frame's end it was made under"), static_cast<bool>(Rig.Discard(Reservation.get())));
	return true;
}

// A holder published with a mapping whose LOD lists are other - whole from LOD 1, where the authored rig evaluates
// nothing - between two evaluations of a node at mesh LOD 0, its Bind between them: the second evaluation caches
// its pose against the new mapping at its first LOD and answers as a node bound fresh does. A node that indexed the
// new mapping with the joints it cached from the old one reads past the new LOD 0's empty list.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARebindRefreshesThePoseCache,
	"RigLogic5.RL5.AnimNode.ARebindRefreshesThePoseCacheAgainstTheMappingItReads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARebindRefreshesThePoseCache::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this, 2u))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (Rigs == nullptr)
	{
		AddError(TEXT("the engine's shared rigs subsystem"));
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency and its rig of two LODs"), Residency.IsValid() && Residency->GetRig().Rig.IsValid()
		&& Residency->GetRig().Rig->GetRigLogic().GetLibraryRig().lods().length() == 2u))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	TestFalse(TEXT("bound at LOD 0, it changes the source pose"), SameBits(Fixture.Evaluate(Node), Fixture.ReferencePose()));
	TestEqual(TEXT("its instance is at rig LOD 0"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr ? FRL5SharedRigsTestSeam::GetRigInstance(Node)->GetLibraryInstance().lod(0u) : MAX_uint32, 0u);

	if (!TestTrue(TEXT("the pass that maps the holders whole from LOD 1 is launched and ends on its worker"),
		FRL5SharedRigsTestSeam::LaunchMapPass(*Residency, 1u) && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	TestFalse(TEXT("the frame end publishes it"), Residency->HasTaskInFlight());

	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> Republished = Fixture.Evaluate(Node);
	TestEqual(TEXT("behind its Bind, the node's instance is at the new mapping's first LOD"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr ? FRL5SharedRigsTestSeam::GetRigInstance(Node)->GetLibraryInstance().lod(0u) : MAX_uint32, 1u);
	FPoseAndCurves FreshSource;
	FreshSource.Pose = Fixture.ReferencePose();
	FreshSource.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	FAnimNode_RL5 Fresh;
	Fixture.Start(Fresh, FreshSource);
	TestTrue(TEXT("and it evaluates as a node bound fresh does"), SameBits(Republished, Fixture.Evaluate(Fresh)));
	return true;
}

// A node on a mesh whose asset hands out a streamed image, the image's reads held by the test, through what
// its residency does. Its initialization's bind reports no LOD and issues nothing; the frame end behind its CacheBones
// binds it, reports LOD 0, issues the one fetch and launches the task behind it, the node passing the source pose through;
// a second node that arrives while it is in flight issues no other; a caller that asks the rig while the task is in
// flight, its reads landed, waits for the task; both nodes bind, to the one rig, behind the frame's end that reads the
// units. With neither node evaluated and a frame's end the eviction delay later, both nodes hold the rig: the rig stands
// however late the frame, its units unloaded behind it, a node evaluates at once, and nothing is fetched. Both updated,
// each asks the rebind the frame end behind binds, reporting its LOD again. Past their threshold, the updates take it and
// the frame end's bind under an eviction delay of 0 lets go; their evaluations apply it: the rig stands for the eviction
// delay behind their last update and is released behind it. A node back at its threshold is a first use: its update
// asks, the frame end behind binds and reports, the image is fetched again and the node binds behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeFollowsItsResidency,
	"RigLogic5.RL5.AnimNode.ANodeFollowsItsResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeFollowsItsResidency::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!Fixture.Build(*this))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the eviction delay"), EvictionDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), EvictionDelay->GetFloat() > 0.0f))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	const double Now = FApp::GetCurrentTime();
	const double Later = Now + EvictionDelay->GetFloat() + 1.0;
	const double Released = Later + EvictionDelay->GetFloat() + 1.0;
	const FString Pending = TEXT("(passing the source pose through: the DNA3 asset's rig is being made)");
	const FString Bound = TEXT("(bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none)");
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	FAnimNode_RL5 Second;
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);

	const uint32 NumReportsAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports;
	Fixture.Start(Node, Source);
	TestTrue(TEXT("the node's initialization reports no LOD and issues nothing"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == NumReportsAhead && Held->NumFlushes == 0 && !Residency->HasTaskInFlight() && !Node.IsBound());
	TestEqualSensitive(TEXT("claimed, nothing fetched yet: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	// Its CacheBones asked the rebind: the frame end binds it, finds its LOD real (no renderer: no mesh object) and reports it.
	EndFrames(*Streamed, Now);
	TestTrue(TEXT("the frame's end behind the node's CacheBones reports its LOD once, issues the one fetch and launches the task behind it"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == NumReportsAhead + 1 && Held->NumFlushes == 1 && Held->NumHeld() > 0 && Residency->HasTaskInFlight() && !Node.IsBound());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	EndFrames(*Streamed, Now);
	TestTrue(TEXT("the frame ends behind it issue no other fetch"), Held->NumFlushes == 1 && !Node.IsBound());
	Fixture.Start(Second, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	EndFrames(*Streamed, Now);
	TestTrue(TEXT("a second node arriving while the fetch is in flight issues no other, and neither is bound"),
		Held->NumFlushes == 1 && !Node.IsBound() && !Second.IsBound());
	TestEqualSensitive(TEXT("the fetch in flight: the second node's debug line"), DebugLineOf(Second, AnimInstance), Pending);

	// The reads land: the task launched behind them stands in flight until a take.
	Held->Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("a caller with no claim that asks the rig while the task is in flight waits for the task and has it"),
		Residency->HasTaskInFlight() && FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Streamed).Rig.IsValid() && !Residency->HasTaskInFlight());
	EndFrames(*Streamed, Now);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("behind the frame's end that reads the units both bind, neither bind making an instance"),
		Node.IsBound() && Second.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Second) == nullptr && Held->NumFlushes == 1);
	TestEqualSensitive(TEXT("bound: the debug line"), DebugLineOf(Node, AnimInstance), Bound);

	EndFrames(*Streamed, Later);
	const bool bStandsExpired = Residency->GetRig().Rig.IsValid();
	const bool bHeldWithTheInlineUnitsAlone = bStandsExpired && Residency->IsRigHeld() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock());
	TestTrue(TEXT("neither node evaluated, a frame's end the eviction delay later: the rig stands, held by both, its units unloaded behind it, and a node evaluates at once"),
		bHeldWithTheInlineUnitsAlone
		&& Fixture.Evaluate(Node).Num() == FAuthoredRig::NumJoints && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr
		&& &FRL5SharedRigsTestSeam::GetRigInstance(Node)->GetRigLogic() == &Residency->GetRig().Rig->GetRigLogic() && Held->NumFlushes == 1);
	EndFrames(*Streamed, Later);
	// Both updated in the frame of Later: the update behind a LOD gone out of use asks the rebind that reports it.
	FApp::SetCurrentTime(Later);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Second.Update_AnyThread(Update);
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("one node evaluated and the other expired, both updated: the rig stands, both are bound, nothing is fetched"),
		Residency->GetRig().Rig.IsValid() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Second.IsBound() && Held->NumFlushes == 1);
	TestEqualSensitive(TEXT("the node not evaluated since is bound still: the debug line"), DebugLineOf(Second, AnimInstance), Bound);
	Fixture.Evaluate(Second);
	TestTrue(TEXT("evaluated, the two nodes hold two instances of the one rig, the residency's"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Second) != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Node) != FRL5SharedRigsTestSeam::GetRigInstance(Second)
		&& Residency->GetRig().Rig.IsValid() && &FRL5SharedRigsTestSeam::GetRigInstance(Second)->GetRigLogic() == &Residency->GetRig().Rig->GetRigLogic());

	// The frame end behind binds both and reports their LOD.
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Component->SetPredictedLODLevel(1);
	Node.LODThreshold = 0;
	Second.LODThreshold = 0;
	// Each update takes the threshold and asks the rebind: it reads the proxy's LOD, which this proxy, never pre-updated,
	// holds at 0, within the threshold; the frame end's bind reads the component's LOD 1.
	Node.Update_AnyThread(Update);
	Second.Update_AnyThread(Update);
	TestTrue(TEXT("both updates that take the threshold ask the rebind, both nodes bound still"),
		FRL5SharedRigsTestSeam::IsRebindDue(Node) && FRL5SharedRigsTestSeam::IsRebindDue(Second) && Node.IsBound() && Second.IsBound());
	{
		// The binds' eviction delay; the residency's stands, at the frames' ends below.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
	}
	TestTrue(TEXT("both nodes past their threshold: the frame end's bind lets go, neither is bound or holds a rig instance"),
		!Node.IsBound() && !Second.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Second) == nullptr);
	TestEqualSensitive(TEXT("past the threshold: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));
	// Each evaluation applies the let-go: the node's own copy of the rig goes.
	Fixture.Evaluate(Node);
	Fixture.Evaluate(Second);
	EndFrames(*Streamed, Later);
	TestTrue(TEXT("ahead of the eviction delay behind their last update the rig stands"), Residency->GetRig().Rig.IsValid());
	EndFrames(*Streamed, Released);
	TestTrue(TEXT("behind it the rig is released, and nothing is fetched"), !Residency->GetRig().Rig.IsValid() && Held->NumFlushes == 1);

	Fixture.Component->SetPredictedLODLevel(0);
	FApp::SetCurrentTime(Released);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Node.Update_AnyThread(Update);
	TestTrue(TEXT("a node back at its threshold is bound to no rig; its update asks the rebind"), !Node.IsBound() && FRL5SharedRigsTestSeam::IsRebindDue(Node));
	TestEqualSensitive(TEXT("back at the threshold ahead of the frame end's bind the node holds nothing: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: holds nothing since mesh LOD 1; bound again at the frame end behind an update within the threshold)")));
	const uint32 NumReportsBack = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports;
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the frame end behind that update binds and reports the LOD once"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports, NumReportsBack + 1);
	TestEqualSensitive(TEXT("a first use again: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Streamed, Released);
	TestTrue(TEXT("it claimed again: the frame's end fetches the image again"), Held->NumFlushes == 2 && Held->NumHeld() > 0);
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Released);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("and the node binds behind it"), Node.IsBound());
	TestEqualSensitive(TEXT("bound again: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	return true;
}

// Through the engine: a component running the native host, ticked by its anim instance's update and by its animation
// processing, on an asset whose streamed image's reads the test holds. At a mesh LOD past the node's threshold the
// node's update releases its binding and the rig where its copy of the eviction delay, its last bind's, has passed - the
// evaluation behind it logging one line -, so the residency releases the rig behind the eviction delay behind its last
// update within the threshold. The update of the frame the LOD is back asks the rebind, the node holding nothing; the
// frame end behind binds once and reports the LOD, a first use, the source pose passing through still, and the frame's
// end behind that bind issues the fetch; behind it the node binds and the component has the pose it had.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeReleasesItsBindingPastItsThresholdThroughTheEngine,
	"RigLogic5.RL5.AnimNode.AComponentTickedPastItsNodesThresholdReleasesTheRigAndClaimsItAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeReleasesItsBindingPastItsThresholdThroughTheEngine::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!Fixture.BuildMesh(*this, true))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the eviction delay"), EvictionDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), EvictionDelay->GetFloat() > 0.0f))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	FBindLog Log;
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 0;
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	const double Now = FApp::GetCurrentTime();
	const double Later = Now + EvictionDelay->GetFloat() + 1.0;
	const double Released = Later + EvictionDelay->GetFloat() + 1.0;
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const float DeltaSeconds = 1.0f / 30.0f;
	const FString Pending = TEXT("(passing the source pose through: the DNA3 asset's rig is being made)");
	const FString Bound = TEXT("(bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none)");
	const FString Past = TEXT("passing the source pose through: mesh LOD 1 is past LODThreshold 0");

	Fixture.Tick();
	const TArray<FTransform> Passed = Fixture.BoneSpace;
	TestEqualSensitive(TEXT("claimed, nothing fetched yet: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Streamed, Now);
	TestTrue(TEXT("the frame's end behind the node's first bind issues the one fetch"), Held->NumFlushes == 1 && Held->NumHeld() > 0);
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Now);
	Fixture.Tick();
	const TArray<FTransform> Evaluated = Fixture.BoneSpace;
	TestEqualSensitive(TEXT("at mesh LOD 0, its threshold, the node is bound: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("bound, the component's pose is not the source pose, and the units past the image's inline data were unloaded behind the rig"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && !SameBits(Evaluated, Passed) && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()));
	// The frame at Later, within the threshold: its update the node's last there.
	FApp::SetCurrentTime(Later);
	Fixture.Tick();

	int32 NumLogged = 0;
	{
		// The frame end that reads the change binds every node, which copies the delay of 0: the node's update past the
		// threshold lets go. A frame end outside the scope reads the change back and copies the delay that stands.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		EndFrames(*Streamed, Later);
		NumLogged = Log.Lines.Num();
		Fixture.Component->SetPredictedLODLevel(1);
		AnimInstance->UpdateAnimation(DeltaSeconds, false);
		Fixture.Evaluate();
	}
	TestTrue(TEXT("past the threshold its update releases the rig instance, its copy of the eviction delay 0, and the evaluation behind it logs the one line"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && Log.Lines.Num() == NumLogged + 1);
	Fixture.Tick();
	Fixture.Tick();
	TestNull(TEXT("the evaluations past the threshold make no rig instance"), FRL5SharedRigsTestSeam::GetRigInstance(Node));
	TestEqualSensitive(TEXT("past the threshold: the debug line"), DebugLineOf(Node, AnimInstance), TEXT("(") + Past + TEXT(")"));
	if (TestEqual(TEXT("past the threshold: one log line, however often the component ticks"), Log.Lines.Num(), NumLogged + 1))
	{
		TestEqualSensitive(TEXT("past the threshold: the log line"), Log.Lines.Last(), Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node ") + Past);
	}
	TestTrue(TEXT("past the threshold: the source pose passes through"), SameBits(Fixture.BoneSpace, Passed));
	EndFrames(*Streamed, Later);
	TestTrue(TEXT("ahead of the eviction delay behind its last update within the threshold the rig stands"), Residency->GetRig().Rig.IsValid());
	EndFrames(*Streamed, Released);
	TestTrue(TEXT("behind it the rig is released, the image holding its inline data alone still, and nothing is fetched"),
		!Residency->GetRig().Rig.IsValid() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()) && Held->NumFlushes == 1);

	Fixture.Component->SetPredictedLODLevel(0);
	FApp::SetCurrentTime(Released);
	// Updated and not evaluated: the graph's update runs in the component's animation processing.
	Fixture.Update();
	TestTrue(TEXT("the update of the frame the LOD is back asks the rebind, and nothing is reported or fetched ahead of its bind"),
		FRL5SharedRigsTestSeam::IsRebindDue(Node) && Held->NumFlushes == 1 && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE);
	TestEqualSensitive(TEXT("back at the threshold ahead of the frame end's bind the node holds nothing: the debug line"), DebugLineOf(Node, AnimInstance),
		TEXT("(passing the source pose through: holds nothing since mesh LOD 1; bound again at the frame end behind an update within the threshold)"));
	const uint32 NumBindsAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
	const uint32 NumReportsAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports;
	Fixture.Tick();
	TestTrue(TEXT("the frame end behind that update binds once and reports the LOD; the source pose passes through still"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds == NumBindsAhead + 1 && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumBoundNodeReports == NumReportsAhead + 1
		&& !FRL5SharedRigsTestSeam::IsRebindDue(Node) && SameBits(Fixture.BoneSpace, Passed));
	TestEqualSensitive(TEXT("a first use again: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Streamed, Released);
	TestTrue(TEXT("the frame's end behind the bind that reported the LOD fetches the image again"), Held->NumFlushes == 2 && Held->NumHeld() > 0);
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Released);
	Fixture.Tick();
	TestEqualSensitive(TEXT("bound again: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("and the component has the pose it had"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && SameBits(Fixture.BoneSpace, Evaluated));
	return true;
}

// Through the engine, a node bound to the rig of a streamed image its asset then replaces, at a mesh LOD
// past its threshold in that same frame. The residency of the image replaced is released where the asset's residency
// is next asked; the frame end behind binds the node under the next image's, a first use there, and the node's own
// copy, that bind not applied, holds the replaced rig: the residency pending release stands over the frame end. The
// component's update, the mesh LOD past the threshold, applies the bind ahead of its threshold's test: it lets go of the
// rig, and of no last reference to it: the residency pending release holds it; its evaluation behind, run on another
// thread, the game thread waiting, holds nothing. The frame's end behind that ends the residency, the rig, and the
// image on the game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeReleasesNoLastReference,
	"RigLogic5.RL5.AnimNode.ANodeApplyingTheBindBehindItsImageReplacedReleasesNoLastReferenceToARigOfAResidencyPendingRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeReleasesNoLastReference::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.BuildMesh(*this, true) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 0;
	const double Now = FApp::GetCurrentTime();

	Fixture.Tick();
	EndFrames(*Streamed, Now);
	Held->Release([](int32) { return EStatus::Done; });
	Held = nullptr;
	EndFrames(*Streamed, Now);
	{
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		Fixture.Tick();
	}
	TWeakPtr<FRL5SharedRig> Rig;
	if (const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed))
	{
		Rig = Residency->GetRig().Rig;
	}
	if (!TestTrue(TEXT("the node is bound to the streamed image's rig"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Rig.IsValid()))
	{
		return false;
	}

	FDNA3AssetTestSeam::HandOut(*Streamed, Fixture.Rig.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfTheNextImage = Rigs->GetResidency(*Streamed);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the asset hands out another image: the frame end binds the node under its residency, a first use there, the next evaluation starting from no instance"),
		OfTheNextImage.IsValid() && !Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
	TestTrue(TEXT("that bind not applied, the residency of the image replaced stands over the frame's end while the node holds its rig"),
		Rig.IsValid() && End->Num == 0);

	Fixture.Component->SetPredictedLODLevel(1);
	AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
	Fixture.Evaluate();
	TestTrue(TEXT("the update past the threshold applies that bind: it lets go of the rig and of no last reference to it"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && Rig.IsValid() && End->Num == 0);
	Async(EAsyncExecution::Thread, [&Fixture]() { Fixture.Evaluate(); }).Wait();
	TestTrue(TEXT("the evaluation past the threshold behind it, on another thread, makes nothing and ends nothing"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && Rig.IsValid() && End->Num == 0);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the frame's end behind it ends the residency pending release: its rig on the release's worker, and its image on the game thread"),
		!Rig.IsValid() && End->Num == 1 && End->bOnTheGameThread);
	return true;
}

// Through the engine, on a whole image's rig, under an eviction delay of 0. A node that released its binding past its threshold says the mesh LOD
// the component is at, wherever past the threshold the LOD has moved since. A LODThreshold changed at an unchanged mesh
// LOD, raised to a number or set to INDEX_NONE, is taken by the node's next update, which asks the rebind: until the frame
// end behind it binds the node, the node passes the source pose through, its debug line saying the mesh LOD it released
// at - not the one the component is at - and when it is bound again. Lowered past the mesh LOD, the update lets go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeSeesARaisedThresholdAtTheNextLODChange,
	"RigLogic5.RL5.AnimNode.AThresholdChangedAtAnUnchangedMeshLODIsTakenByTheNextUpdateAndBoundByTheFrameEndBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeSeesARaisedThresholdAtTheNextLODChange::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, true))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 0;
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);

	Fixture.Tick();
	const TArray<FTransform> Evaluated = Fixture.BoneSpace;
	Fixture.Component->SetPredictedLODLevel(1);
	Fixture.Tick();
	const TArray<FTransform> Passed = Fixture.BoneSpace;
	TestTrue(TEXT("bound at mesh LOD 0, the node releases its binding at mesh LOD 1: the source pose passes through"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && !SameBits(Evaluated, Passed));
	TestEqualSensitive(TEXT("released at mesh LOD 1: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));
	Fixture.Component->SetPredictedLODLevel(2);
	Fixture.Tick();
	const TArray<FTransform> PassedFurther = Fixture.BoneSpace;
	TestEqualSensitive(TEXT("the mesh LOD moved further past the threshold: the debug line says the LOD the component is at"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 2 is past LODThreshold 0)")));

	Fixture.Component->SetPredictedLODLevel(1);
	Fixture.Tick();
	TestEqualSensitive(TEXT("toward detail and past the threshold still: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));

	const FString HoldsNothing = TEXT("(passing the source pose through: holds nothing since mesh LOD 1; bound again at the frame end behind an update within the threshold)");
	const FString Bound = TEXT("(bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none)");
	Fixture.Component->SetPredictedLODLevel(2);
	Fixture.Tick();
	Node.LODThreshold = 2;
	Fixture.Tick();
	TestTrue(TEXT("the threshold raised at an unchanged mesh LOD: the update takes it and asks the rebind, the source pose passing through"),
		FRL5SharedRigsTestSeam::IsRebindDue(Node) && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && SameBits(Fixture.BoneSpace, PassedFurther));
	TestEqualSensitive(TEXT("within the threshold at mesh LOD 2 and bound to nothing: the debug line says the mesh LOD of the let-go"), DebugLineOf(Node, AnimInstance), HoldsNothing);
	Fixture.Tick();
	TestEqualSensitive(TEXT("the frame end behind that update binds the node: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("bound within the raised threshold, the node evaluates its rig"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && !SameBits(Fixture.BoneSpace, PassedFurther));

	// Lowered at the unchanged mesh LOD the update past it lets go at once, its copy of the delay 0; then no threshold.
	Node.LODThreshold = 0;
	Fixture.Tick();
	TestTrue(TEXT("the threshold lowered past the mesh LOD: the update lets go, the source pose passes through"),
		!Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && SameBits(Fixture.BoneSpace, PassedFurther));
	Node.LODThreshold = INDEX_NONE;
	Fixture.Tick();
	TestTrue(TEXT("the threshold set to INDEX_NONE at an unchanged mesh LOD: the update takes it and asks the rebind, the source pose passing through"),
		FRL5SharedRigsTestSeam::IsRebindDue(Node) && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && SameBits(Fixture.BoneSpace, PassedFurther));
	TestEqualSensitive(TEXT("no threshold and bound to nothing: the debug line names no threshold"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: holds nothing since mesh LOD 2; bound again at the frame end behind an update within the threshold)")));
	Fixture.Tick();
	TestEqualSensitive(TEXT("the frame end behind that update binds the node: the debug line"), DebugLineOf(Node, AnimInstance), Bound);

	Fixture.Component->SetPredictedLODLevel(0);
	Fixture.Tick();
	TestEqualSensitive(TEXT("at mesh LOD 0 with no threshold the node is bound: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("and the component has the pose it had"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && SameBits(Fixture.BoneSpace, Evaluated));
	return true;
}

// A component under the streaming console variable, on an asset stored in a package as its stored layout and streamed
// by its own byte source, through the engine and across the mesh LODs forced on the component, the
// debug line at each: claimed and nothing fetched, the source pose passes through; behind the frames'
// ends that fetch and read, the node is bound; past its threshold it releases its binding and the rig is released
// behind the eviction delay; back at the threshold it is a first use again, its LOD reported at the frame behind the
// update that asks it, bound behind its fetch with the pose it had.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeFollowsItsResidencyOnAStoredPackage,
	"RigLogic5.RL5.AnimNode.AComponentUnderTheStreamingVariableFollowsItsResidencyAcrossLODChanges",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeFollowsItsResidencyOnAStoredPackage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	const FStreamInEditor AsAGame;
	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!TestNotNull(TEXT("the streaming console variable"), AsAGame.Variable))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the eviction delay"), EvictionDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), EvictionDelay->GetFloat() > 0.0f) || !Fixture.BuildMesh(*this, false))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("NodeFollows"), Fixture.Rig.Image->GetBytes()))
	{
		return false;
	}
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("the asset hands out a streamed image, and has its residency"), Streamed.IsValid() && Streamed->IsStreamed() && Residency.IsValid()))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 0;
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	const double Now = FApp::GetCurrentTime();
	const double Released = Now + EvictionDelay->GetFloat() + 1.0;
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const FString Pending = TEXT("(passing the source pose through: the DNA3 asset's rig is being made)");
	const FString Bound = TEXT("(bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none)");
	const auto HasLanded = [&Streamed]() { return !Streamed->HasFetchInFlight(); };

	Fixture.Tick();
	const TArray<FTransform> Passed = Fixture.BoneSpace;
	TestEqualSensitive(TEXT("claimed, nothing fetched yet: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Stored.Asset, Now);
	if (!TestTrue(TEXT("the reads of the fetch the frame's end issues land"), WaitUntil(HasLanded)))
	{
		return false;
	}
	EndFrames(*Stored.Asset, Now);
	Fixture.Tick();
	const TArray<FTransform> Evaluated = Fixture.BoneSpace;
	TestEqualSensitive(TEXT("at mesh LOD 0, behind the fetch and its task: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("bound, the component's pose is not the source pose"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && !SameBits(Evaluated, Passed));

	{
		// The frame end that reads the change binds every node, which copies the delay of 0: the node's update past the
		// threshold lets go. A bind outside the scope copies the delay that stands.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		Fixture.Component->SetPredictedLODLevel(1);
		Fixture.Tick();
	}
	TestEqualSensitive(TEXT("mesh LOD 1 forced on the component, past the threshold: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));
	TestTrue(TEXT("past the threshold the source pose passes through"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && SameBits(Fixture.BoneSpace, Passed));
	EndFrames(*Stored.Asset, Now + EvictionDelay->GetFloat());
	TestTrue(TEXT("its last update within the threshold reported its LOD: at the end of that frame, the eviction delay behind the frame's end before, the rig stands"),
		Residency->GetRig().Rig.IsValid());
	EndFrames(*Stored.Asset, Released + EvictionDelay->GetFloat());
	TestFalse(TEXT("the eviction delay behind that update the rig is released"), Residency->GetRig().Rig.IsValid());

	Fixture.Component->SetPredictedLODLevel(0);
	FApp::SetCurrentTime(Released);
	Fixture.Tick();
	TestTrue(TEXT("mesh LOD 0 forced on the component: its update asks the rebind"), FRL5SharedRigsTestSeam::IsRebindDue(Node));
	TestEqualSensitive(TEXT("mesh LOD 0 forced on the component, ahead of the frame end's bind the node holds nothing: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: holds nothing since mesh LOD 1; bound again at the frame end behind an update within the threshold)")));
	// The frame end behind that update binds and reports the LOD.
	Fixture.Tick();
	TestEqualSensitive(TEXT("mesh LOD 0 forced on the component, a first use again behind the frame end's bind: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Stored.Asset, Released);
	if (!TestTrue(TEXT("the fetch's reads land again"), WaitUntil(HasLanded)))
	{
		return false;
	}
	EndFrames(*Stored.Asset, Released);
	Fixture.Tick();
	TestEqualSensitive(TEXT("bound again: the debug line"), DebugLineOf(Node, AnimInstance), Bound);
	TestTrue(TEXT("and the component has the pose it had"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && SameBits(Fixture.BoneSpace, Evaluated));
	return true;
}

// A component on a composed character streamed from its package. Under the streaming console variable, on
// an asset holding a composed character stored in a package as its stored layout, the node on a mesh of both assets' joints
// and morph targets passes the source pose through while the image is being fetched; behind the frames'
// ends that fetch and read, it is bound to the asset's shared rig and writes, at each mesh LOD, the pose and
// the curves the library's own rig under the composition computes there, bit for bit - the member at the
// LOD the composition pairs, every unit of both assets past the inline data unloaded
// behind the rig. Past its
// threshold it releases its binding: the eviction delay behind its last update within it the rig is released. Back under the threshold it is a first use again,
// its LOD reported at the frame behind the update that asks it, bound behind its fetch, and writes at each mesh LOD what the
// library's rig computes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeFollowsTheResidencyOfAComposedCharacter,
	"RigLogic5.RL5.AnimNode.AComponentOfAStreamedComposedCharacterEvaluatesEachMemberAtItsPairedLODAcrossAnUnload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeFollowsTheResidencyOfAComposedCharacter::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	const FStreamInEditor AsAGame;
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!TestNotNull(TEXT("the streaming console variable"), AsAGame.Variable))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the eviction delay"), EvictionDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), EvictionDelay->GetFloat() > 0.0f) || !Whole.Image.IsValid())
	{
		return false;
	}
	FAnimNodeFixture Fixture;
	const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
	Fixture.BuildSkeletalMesh(Prefixes);
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("ComposedNodeFollows"), Whole.Image->GetBytes(), nullptr, TConstArrayView<uint8>(), Whole.Composition))
	{
		return false;
	}
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("the loaded asset names the composition, hands out a streamed image and has its residency under the composition"),
		Stored.Asset->GetComposition() == Whole.Composition && Streamed.IsValid() && Streamed->IsStreamed() && Residency.IsValid() && Residency->GetComposition() == Whole.Composition))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 1;
	// The composing asset's two controls, then the member's.
	const float ControlValues[] = {1.0f, 0.5f, 0.75f, 0.25f};
	Fixture.SetControls(ControlValues);
	const double Now = FApp::GetCurrentTime();
	const double Released = Now + EvictionDelay->GetFloat() + 1.0;
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const FString Pending = TEXT("(passing the source pose through: the DNA3 asset's rig is being made)");
	const auto HasLanded = [&Streamed]() { return !Streamed->HasFetchInFlight(); };

	Fixture.Tick();
	TestEqualSensitive(TEXT("claimed, nothing of the rig fetched yet: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	const TArray<FTransform> Passed = Fixture.BoneSpace;
	TestTrue(TEXT("the node is bound to no rig and the image, its load leaving no fetch in flight, holds the inline units alone"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && !Streamed->HasFetchInFlight() && HoldsTheInlineUnitsAlone(Streamed->TryLock()));
	EndFrames(*Stored.Asset, Now);
	if (!TestTrue(TEXT("the reads of the window's one fetch the frame's end issues land"), WaitUntil(HasLanded)))
	{
		return false;
	}
	EndFrames(*Stored.Asset, Now);

	pma::ScopedPtr<rl5::RigLogic> LibraryRig;
	{
		const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
		if (!TestTrue(TEXT("behind the fetch and its read the residency has the rig, with the composing asset's LODs"), Shared.IsValid() && Shared->GetRigLogic().GetLibraryRig().lods().length() == FComposedRig::NumLODs))
		{
			return false;
		}
		LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, Shared->GetRigLogic());
	}
	if (!TestTrue(TEXT("the library's own rig under the composition is created over the whole image"), static_cast<bool>(LibraryRig)))
	{
		return false;
	}
	const TConstArrayView<FAuthoredRig> OfTheCharacter(Whole.Rigs, 2);
	const auto TestEvaluatesAsTheLibrary = [this, &Fixture, &Node, &LibraryRig, &OfTheCharacter, &ControlValues](const TCHAR* When)
	{
		for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
		{
			Fixture.SetMeshLOD(static_cast<int32>(LOD));
			Fixture.Tick();
			const FRL5RigInstance* Evaluated = FRL5SharedRigsTestSeam::GetRigInstance(Node);
			TestTrue(*FString::Printf(TEXT("%s, mesh LOD %u: the node is bound and evaluates its instance at that LOD"), When, LOD), Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == LOD);
			FAnimNodeFixture::FExpected Expected;
			if (!Fixture.Expect(*this, *LibraryRig, LOD, OfTheCharacter, ControlValues, Expected))
			{
				return false;
			}
			for (FAnimNodeFixture::FExpected::FRig& Rig : Expected.Rigs)
			{
				Rig.bEvaluated = LOD == 0;
				Rig.bMeshActive = LOD == 0;
			}
			Fixture.TestIsExpected(*this, *FString::Printf(TEXT("%s, mesh LOD %u"), When, LOD), Expected);
		}
		return true;
	};
	bool bEvaluatedAhead = false;
	{
		// The frame end that reads the change binds every node, which copies the delay of 0, as a bind of the frame past
		// the threshold does: past it the node lets go at that frame. A bind outside the scope copies the delay that stands.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		bEvaluatedAhead = TestEvaluatesAsTheLibrary(TEXT("behind the first arrival"));
		if (bEvaluatedAhead)
		{
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
			Fixture.SetMeshLOD(2);
			Fixture.Tick();
		}
	}
	if (!bEvaluatedAhead)
	{
		return false;
	}
	TestEqualSensitive(TEXT("mesh LOD 2, past the threshold: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: mesh LOD 2 is past LODThreshold 1)")));
	TestTrue(TEXT("past the threshold the pose is the one that passed through while the image was being fetched"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && SameBits(Fixture.BoneSpace, Passed));
	EndFrames(*Stored.Asset, Now + EvictionDelay->GetFloat());
	TestTrue(TEXT("its last update within the threshold reported its LOD: at the end of that frame, the eviction delay behind the frame's end before, the rig stands, every unit of both assets past the inline data unloaded behind it"),
		Residency->GetRig().Rig.IsValid() && HoldsTheInlineUnitsAlone(Streamed->TryLock()));
	EndFrames(*Stored.Asset, Released + EvictionDelay->GetFloat());
	TestTrue(TEXT("the eviction delay behind that update the rig is released, the image holding its inline data alone still"),
		!Residency->GetRig().Rig.IsValid() && HoldsTheInlineUnitsAlone(Streamed->TryLock()));

	Fixture.SetMeshLOD(0);
	FApp::SetCurrentTime(Released);
	Fixture.Tick();
	TestTrue(TEXT("back under the threshold: its update asks the rebind"), FRL5SharedRigsTestSeam::IsRebindDue(Node));
	TestEqualSensitive(TEXT("back under the threshold, ahead of the frame end's bind the node holds nothing: the debug line"), DebugLineOf(Node, AnimInstance),
		FString(TEXT("(passing the source pose through: holds nothing since mesh LOD 2; bound again at the frame end behind an update within the threshold)")));
	// The frame end behind that update binds and reports the LOD.
	Fixture.Tick();
	TestEqualSensitive(TEXT("back under the threshold, a first use again behind the frame end's bind: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	EndFrames(*Stored.Asset, Released);
	if (!TestTrue(TEXT("the fetch's reads land again"), WaitUntil(HasLanded)))
	{
		return false;
	}
	EndFrames(*Stored.Asset, Released);
	return TestEvaluatesAsTheLibrary(TEXT("behind the second arrival"));
}

// A node on a streamed composed character across a real arrival. Claimed at mesh LOD 1, behind its frames' ends the
// rig stands whole from LOD 1 and the node writes there what the library's own rig under the composition computes,
// every unit past the inline data unloaded behind it. At mesh LOD 0 the frames' ends - a frame end's handle each -
// bring the LOD into THE SAME rig at a later generation, the units unloaded behind it again, and the node, behind the
// generation, rebinds where it evaluates and writes at LOD 0 what the library's rig computes, bit for bit. Where STATS
// is compiled, the mapping it evaluated ahead of the arrival stands behind the publishes while the node holds it, and its
// Bind behind them hands it, its last reference, to one release, which ends it, as the publishes' releases ended
// every other mapping they let go; the node's evaluation record counts and times that Bind's swap and that evaluation's
// rebind; and behind a publish it does not evaluate, its update past its threshold hands its cached mapping to one release
// likewise, and the frame end behind, its eviction delay 0, binds it past its threshold.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyANodeOnAComposedCharacterAcrossAnArrival,
	"RigLogic5.RL5.Residency.ANodeOnAComposedCharacterRebindsAcrossAnArrivalAndEvaluatesAsTheLibrary",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyANodeOnAComposedCharacterAcrossAnArrival::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	const FStreamInEditor AsAGame;
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the streaming console variable"), AsAGame.Variable))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	FAnimNodeFixture Fixture;
	const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
	Fixture.BuildSkeletalMesh(Prefixes);
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("ComposedNodeArrival"), Whole.Image->GetBytes(), nullptr, TConstArrayView<uint8>(), Whole.Composition))
	{
		return false;
	}
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("a streamed image and its residency under the composition"), Streamed.IsValid() && Streamed->IsStreamed() && Residency.IsValid()))
	{
		return false;
	}
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	const float ControlValues[] = {1.0f, 0.5f, 0.75f, 0.25f};
	Fixture.SetControls(ControlValues);
	const double Now = FApp::GetCurrentTime();
	const auto HasLanded = [&Streamed]() { return !Streamed->HasFetchInFlight(); };
	// Frames' ends with a frame end's handle, each behind the reads and the task in flight.
	const auto EndFramesWithTheirHandles = [this, Rigs, &Residency, &HasLanded, Now]()
	{
		bool bLanded = true;
		for (int32 Frame = 0; Frame < 12; ++Frame)
		{
			bLanded &= WaitUntil(HasLanded);
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		}
		return TestTrue(TEXT("the reads of every fetch of the frames' ends land"), bLanded);
	};
	const TConstArrayView<FAuthoredRig> OfTheCharacter(Whole.Rigs, 2);
	pma::ScopedPtr<rl5::RigLogic> LibraryRig;
	const auto TestEvaluatesAsTheLibraryAt = [this, &Fixture, &Node, &LibraryRig, &OfTheCharacter, &ControlValues](uint32 LOD, const TCHAR* When)
	{
		Fixture.SetMeshLOD(static_cast<int32>(LOD));
		Fixture.Tick();
		const FRL5RigInstance* Evaluated = FRL5SharedRigsTestSeam::GetRigInstance(Node);
		TestTrue(*FString::Printf(TEXT("%s, mesh LOD %u: the node is bound and evaluates its instance at that LOD"), When, LOD), Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == LOD);
		FAnimNodeFixture::FExpected Expected;
		if (!Fixture.Expect(*this, *LibraryRig, LOD, OfTheCharacter, ControlValues, Expected))
		{
			return false;
		}
		for (FAnimNodeFixture::FExpected::FRig& Rig : Expected.Rigs)
		{
			Rig.bEvaluated = LOD == 0;
			Rig.bMeshActive = LOD == 0;
		}
		Fixture.TestIsExpected(*this, *FString::Printf(TEXT("%s, mesh LOD %u"), When, LOD), Expected);
		return true;
	};

	Fixture.Tick();
	if (!EndFramesWithTheirHandles())
	{
		return false;
	}
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("claimed at mesh LOD 1, the rig stands whole from LOD 1, every unit past the inline data unloaded behind it"),
		Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && HoldsTheInlineUnitsAlone(Streamed->TryLock())))
	{
		return false;
	}
	LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, Shared->GetRigLogic());
	if (!TestTrue(TEXT("the library's own rig under the composition over the whole image"), static_cast<bool>(LibraryRig)) || !TestEvaluatesAsTheLibraryAt(1u, TEXT("ahead of the arrival")))
	{
		return false;
	}
	const uint64 Generation = Shared->GetRigLogic().GetLibraryRig().generation();
	FRL5Residency::WaitForReleases();
	const TWeakPtr<const FRL5MeshMapping> Evaluated = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	const uint32 PublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumPublishes;
	const auto EvaluatedAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);

	Fixture.SetMeshLOD(0);
	Fixture.Tick();
	if (!EndFramesWithTheirHandles())
	{
		return false;
	}
	TestTrue(TEXT("at mesh LOD 0 the frames' ends bring the LOD into THE SAME rig at a later generation, every unit past the inline data unloaded behind it"),
		Residency->GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && Shared->GetRigLogic().GetLibraryRig().generation() != Generation && HoldsTheInlineUnitsAlone(Streamed->TryLock()));
	// The mesh's one holder: each publish lets one mapping go, the first of them the one the node evaluates.
	FRL5Residency::WaitForReleases();
	const uint32 NumPublished = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumPublishes - PublishesAhead;
	TestTrue(TEXT("behind the publishes, the release waited for, the mapping the node evaluated stands, the node holding it, and the release ended and counted every other mapping they let go"),
		Evaluated.IsValid() && NumPublished > 0u && FRL5SharedRigsTestSeam::GetTestRecord(*Shared)->NumMappingsDestroyed == Ahead.NumMappingsDestroyed + NumPublished - 1u);
	const bool bEvaluates = TestEvaluatesAsTheLibraryAt(0u, TEXT("behind the arrival"));
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Behind = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	TestTrue(TEXT("the node's Bind behind the publishes hands the mapping it let go, its last reference, to one node release, which ends it and counts it"),
		!Evaluated.IsValid() && Behind.NumMappingsDestroyed == Ahead.NumMappingsDestroyed + NumPublished && Behind.NumNodeReleases == Ahead.NumNodeReleases + 1u);
	const auto EvaluatedBehind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	// The swap is a move and a launch, which may take less than one tick of the clock: only its bound is pinned.
	TestTrue(TEXT("that tick's Bind swapped the node's cached mapping and its evaluation rebound the instance made ahead of the arrival, once each and timed, and cached the pose behind them"),
		EvaluatedBehind.NumCreates == EvaluatedAhead.NumCreates && EvaluatedBehind.NumRebinds == EvaluatedAhead.NumRebinds + 1u && EvaluatedBehind.NumSwaps == EvaluatedAhead.NumSwaps + 1u
		&& EvaluatedBehind.NumCachePoses > EvaluatedAhead.NumCachePoses && EvaluatedBehind.RebindSeconds > EvaluatedAhead.RebindSeconds && EvaluatedBehind.SwapSeconds >= EvaluatedAhead.SwapSeconds
		&& EvaluatedBehind.CachePoseSeconds > EvaluatedAhead.CachePoseSeconds);

	// A pass Map's publish the node evaluates no frame behind leaves the node the last reference of its cached mapping,
	// which its update past its threshold, applying the publish's bind, hands to one node release; the frame end behind,
	// its delay 0, binds the node past its threshold, letting go of the holder, which the mesh's entry holds.
	const TWeakPtr<const FRL5MeshMapping> Cached = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	const bool bRepublished = FRL5SharedRigsTestSeam::LaunchMapPass(*Residency, 0u) && EndFramesWithTheirHandles();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Republished = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	Node.LODThreshold = 0;
	Fixture.SetMeshLOD(1);
	{
		// The frame end that reads the change binds every node, which copies the delay of 0: the bind past the threshold
		// lets go at once.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		Fixture.Tick();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Unbound = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	TestTrue(TEXT("behind a publish the node did not evaluate, its update hands its cached mapping, its last reference, to one node release, which ends and counts it, and the frame end behind binds it past its threshold"),
		bRepublished && Republished.NumMappingsDestroyed == Behind.NumMappingsDestroyed && !Node.IsBound() && !Cached.IsValid()
		&& Unbound.NumNodeReleases == Republished.NumNodeReleases + 1u && Unbound.NumMappingsDestroyed == Republished.NumMappingsDestroyed + 1u);
	return bEvaluates;
}

// What a LOD window holds, on the mesh: a composed character whose member is stored finer than every LOD its
// composition pairs it at - no LOD of the character evaluates the member's objects, so neither its window nor the
// whole character's rig holds a slot of them - streamed and claimed at each LOD, coarsest first, puts on every bone
// and every curve, bit for bit, what the same character whole puts there: a node writes what its rig's LOD evaluates
// and nothing else.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAWindowedComposedCharacterIsTheWholeOneOnTheMesh,
	"RigLogic5.RL5.Residency.OnTheMeshAWindowedComposedCharacterIsBitForBitTheWholeOneAtEachLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAWindowedComposedCharacterIsTheWholeOneOnTheMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	const n2io::UnitId MemberLODs[FComposedRig::NumLODs] = {3u, 4u};
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, 0u, MemberLODs);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Whole.Image.IsValid())
	{
		return false;
	}
	const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
	const float ControlValues[] = {1.0f, 0.5f, 0.75f, 0.25f};
	FAnimNodeFixture WholeOne;
	WholeOne.BuildSkeletalMesh(Prefixes);
	if (!WholeOne.BuildAsset(*this, Whole.Image, Whole.Composition, true))
	{
		return false;
	}
	WholeOne.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	WholeOne.SetControls(ControlValues);
	const TSharedPtr<FRL5SharedRig> WholeShared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *WholeOne.Asset).Rig;

	const FStreamInEditor AsAGame;
	FAnimNodeFixture Windowed;
	Windowed.BuildSkeletalMesh(Prefixes);
	FStreamedAsset Stored;
	if (!TestTrue(TEXT("the streaming console variable and the whole character's rig"), AsAGame.Variable != nullptr && WholeShared.IsValid())
		|| !Stored.Store(*this, TEXT("ComposedOnTheMesh"), Whole.Image->GetBytes(), nullptr, TConstArrayView<uint8>(), Whole.Composition))
	{
		return false;
	}
	Windowed.AttachAsset(*this, Stored.Asset);
	Windowed.BuildComponent(URL5AnimInstance::StaticClass(), 1);
	Windowed.SetControls(ControlValues);
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("a streamed image and its residency under the composition"), Streamed.IsValid() && Streamed->IsStreamed() && Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	const auto HasLanded = [&Streamed]() { return !Streamed->HasFetchInFlight(); };
	// Frames' ends with a frame end's handle, each behind the reads and the task in flight.
	const auto EndFramesWithTheirHandles = [this, Rigs, &Residency, &HasLanded, Now]()
	{
		bool bLanded = true;
		for (int32 Frame = 0; Frame < 12; ++Frame)
		{
			bLanded &= WaitUntil(HasLanded);
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		}
		return TestTrue(TEXT("the reads of every fetch of the frames' ends land"), bLanded);
	};
	// Both components at LOD, each node bound at it: every bone and every curve of the windowed one, bit for bit, the whole one's.
	const auto TestIsTheWholeOneAt = [this, &Windowed, &WholeOne](uint32 LOD)
	{
		bool bSame = Windowed.BoneSpace.Num() == WholeOne.BoneSpace.Num() && Windowed.BoneSpace.Num() > 0;
		for (FAnimNodeFixture* Fixture : {&Windowed, &WholeOne})
		{
			Fixture->SetMeshLOD(static_cast<int32>(LOD));
			Fixture->Tick();
			const FRL5RigInstance* Evaluated = Fixture->Native()->GetRigInstance();
			bSame &= Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == LOD;
		}
		int32 NumCurves = 0;
		bSame &= Windowed.HoldsThePoseAndCurvesOf(WholeOne, NumCurves);
		TestTrue(*FString::Printf(TEXT("mesh LOD %u: both nodes are bound at that LOD, and every bone and every curve of the windowed character is, bit for bit, the whole one's"), LOD),
			bSame);
	};

	Windowed.Tick();
	if (!EndFramesWithTheirHandles())
	{
		return false;
	}
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	// The member's objects are stored at a chunk whose set holds neither LOD the composition pairs: the library leaves
	// that chunk out of every rig of the character, the whole one's included.
	if (!TestTrue(TEXT("claimed at mesh LOD 1, the windowed rig stands from LOD 1 and the member's objects bind neither to it nor to the whole rig"),
		Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && OutputsByIdAt(Shared->GetRigLogic(), Whole.Rigs[1], 1u).Num() == 0 && OutputsByIdAt(WholeShared->GetRigLogic(), Whole.Rigs[1], 1u).Num() == 0))
	{
		return false;
	}
	TestIsTheWholeOneAt(1u);

	Windowed.SetMeshLOD(0);
	Windowed.Tick();
	if (!EndFramesWithTheirHandles())
	{
		return false;
	}
	TestTrue(TEXT("at mesh LOD 0 the LOD arrives into the same rig, to which the member's objects do not bind still"),
		Residency->GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && OutputsByIdAt(Shared->GetRigLogic(), Whole.Rigs[1], 0u).Num() == 0);
	TestIsTheWholeOneAt(0u);
	return true;
}

// Through the engine: a component bound to the rig of a streamed image, then updated and not evaluated for
// longer than the eviction delay - its anim instance's update and the animation processing with no evaluation that runs
// the graph's update, as a component ticked and not rendered runs them. Its node's updates keep its LOD in use and it keeps its rig: the residency's rig
// stands, held, with the inline data of the image alone resident, and nothing is fetched. The first evaluation behind
// them writes the pose the component had, at once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeEvaluatedAgainBehindAnExpiry,
	"RigLogic5.RL5.AnimNode.ANodeEvaluatedAgainBehindAnExpiryEvaluatesAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeEvaluatedAgainBehindAnExpiry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.BuildMesh(*this, true) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	const double Now = FApp::GetCurrentTime();
	const double Late = Now + 1000.0;
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const FString Bound = TEXT("(bound: rig LOD 0 of 1 writes 3 joints, 2 morph target curves, 1 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 1 rotation alone, 2 other, 1 none)");

	Fixture.Tick();
	const TArray<FTransform> Passed = Fixture.BoneSpace;
	EndFrames(*Streamed, Now);
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Now);
	Fixture.Tick();
	const TArray<FTransform> Evaluated = Fixture.BoneSpace;
	if (!TestTrue(TEXT("the node is bound and the component's pose is not the source pose"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && !SameBits(Evaluated, Passed)))
	{
		return false;
	}
	EndFrames(*Streamed, Now);

	bool bKeeps = true;
	for (int32 Frame = 0; Frame < 3; ++Frame)
	{
		FApp::SetCurrentTime(Late + Frame);
		Fixture.Update();
		EndFrames(*Streamed, Late + Frame);
		const bool bStands = Residency->GetRig().Rig.IsValid();
		bKeeps &= FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && bStands && Residency->IsRigHeld() && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0;
	}
	TestTrue(TEXT("updated and not evaluated past the eviction delay, the node keeps its LOD in use and its rig, and the residency's stands, held"), bKeeps);
	TestTrue(TEXT("the inline data of the image alone is resident, and nothing was fetched"), HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()) && Held->NumFlushes == 1);
	TestEqualSensitive(TEXT("updated and not evaluated: the debug line"), DebugLineOf(Node, AnimInstance), Bound);

	FApp::SetCurrentTime(Late + 3.0);
	Fixture.Tick();
	TestTrue(TEXT("the first evaluation behind the updates writes the pose the component had, at once"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && SameBits(Fixture.BoneSpace, Evaluated));
	EndFrames(*Streamed, Late + 3.0);
	TestTrue(TEXT("and nothing is fetched for it"), Held->NumFlushes == 1 && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()));
	Held->Release([](int32) { return EStatus::Done; });
	return true;
}

// A node that holds no rig: the fetch its LOD asked for failed, and the node was updated and not evaluated since. Its
// updates keep its LOD in use, so it drives the retry: none within the retry delay behind the miss, one at the first
// frame's end past it. Its first evaluation behind that retry passes the source pose through one frame fewer than a
// node's first arrival - the frame's end that takes the rig alone, the fetch already out - where each read lands and
// the task ends within its frame.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeUpdatedWithNoRigDrivesTheRetry,
	"RigLogic5.RL5.AnimNode.ANodeUpdatedAndNotEvaluatedWithNoRigDrivesTheRetryOfAFailedFetch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeUpdatedWithNoRigDrivesTheRetry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!Fixture.Build(*this))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the eviction delay"), EvictionDelay))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), EvictionDelay->GetFloat() > 0.0f))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	const double Now = FApp::GetCurrentTime();
	const double Expired = Now + EvictionDelay->GetFloat();
	// The frame's time, the clock of the updates' stamps and of the frames' ends.
	const FSetCurrentTime Time(Now);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);
	const FString Pending = TEXT("(passing the source pose through: the DNA3 asset's rig is being made)");
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;

	// The frames of source pose from a node's evaluation to its bind: each frame evaluates the node, lands
	// the reads held, waits for the task, ends, and updates the node.
	const auto ArrivalFrames = [&Fixture, Rigs, AnimInstance](FAnimNode_RL5& Arriving, FHeldByteSource& Reads, FRL5Residency& Of, double NowSeconds, bool& bOutSourcePose)
	{
		int32 NumFrames = 0;
		bOutSourcePose = true;
		while (!Arriving.IsBound() && NumFrames < 16)
		{
			bOutSourcePose &= SameBits(Fixture.Evaluate(Arriving), Fixture.ReferencePose());
			if (Reads.NumHeld() > 0)
			{
				Reads.Release([](int32) { return EStatus::Done; });
			}
			Of.WaitForTask();
			FRL5SharedRigsTestSeam::Advance(*Rigs, NowSeconds);
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			++NumFrames;
		}
		return NumFrames;
	};

	// The node's ask: its first update, behind the initialization that reports no LOD.
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqualSensitive(TEXT("claimed, nothing fetched yet: the debug line"), DebugLineOf(Node, AnimInstance), Pending);
	bool bFirstSourcePose = false;
	const int32 NumFirstFrames = ArrivalFrames(Node, *Held, *Residency, Now, bFirstSourcePose);
	TestTrue(TEXT("a first arrival: the source pose passes through until the node is bound, behind one fetch"), bFirstSourcePose && Node.IsBound() && Held->NumFlushes == 1);
	TestEqual(TEXT("a first arrival: frames of source pose"), NumFirstFrames, 2);

	FHeldByteSource* HeldAgain = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Other(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, HeldAgain));
	if (!TestTrue(TEXT("a second asset hands out the image streamed from a held source of its own"), Other.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Other.Get();
	const TSharedPtr<FRL5Residency> OfTheOther = Rigs->GetResidency(*Other);
	if (!TestTrue(TEXT("the second asset's residency"), OfTheOther.IsValid()))
	{
		return false;
	}
	AddExpectedErrorPlain(Other->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FAnimNode_RL5 Idle;
	Fixture.Start(Idle, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Idle.Update_AnyThread(Update);
	EndFrames(*Other, Now);
	HeldAgain->Release([](int32) { return EStatus::Failed; });
	EndFrames(*Other, Now);
	FApp::SetCurrentTime(Expired);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Idle.Update_AnyThread(Update);
	EndFrames(*Other, Expired);
	TestEqual(TEXT("updated, not evaluated, within the retry delay behind the miss: no retry"), HeldAgain->NumFlushes, 1);
	FApp::SetCurrentTime(Expired + 1000.0);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Idle.Update_AnyThread(Update);
	EndFrames(*Other, Expired + 1000.0);
	TestTrue(TEXT("updated and not evaluated, its LOD in use: the frame's end past the retry delay issues the retry of the fetch that failed, its reads held"),
		!Idle.IsBound() && !OfTheOther->GetRig().Rig.IsValid() && OfTheOther->GetRig().Fetch == ERL5ImageFetch::Failed && HeldAgain->NumFlushes == 2 && HeldAgain->NumHeld() > 0);
	TestEqualSensitive(TEXT("behind the miss with no rig: the debug line"), DebugLineOf(Idle, AnimInstance), FString(TEXT("(passing the source pose through: the DNA3 asset's image did not arrive)")));
	bool bSecondSourcePose = false;
	const int32 NumSecondFrames = ArrivalFrames(Idle, *HeldAgain, *OfTheOther, Expired + 1000.0, bSecondSourcePose);
	TestTrue(TEXT("its first evaluation behind the retry's issue: the source pose until the node is bound, behind no further fetch"),
		bSecondSourcePose && Idle.IsBound() && HeldAgain->NumFlushes == 2);
	TestEqual(TEXT("behind the retry its update drove: one frame fewer of source pose than a first arrival's, the fetch already out"), NumSecondFrames, NumFirstFrames - 1);
	// No read is left unanswered: the images end with their assets.
	TestTrue(TEXT("and no fetch is in flight behind either arrival"), Held->NumHeld() == 0 && HeldAgain->NumHeld() == 0);
	Held->Release([](int32) { return EStatus::Done; });
	HeldAgain->Release([](int32) { return EStatus::Done; });
	return true;
}

// Through the engine, a node whose LOD lapsed while it held its rig - not updated for the eviction delay - then
// updated at a mesh LOD past its threshold, the proxy calling no PreUpdate there. The lapse released no rig: the node
// holds it. The update releases the node's own copy of the rig, and no last reference to it: the bound node's outcome
// holds it until the next frame's end publishes the release, and the residency holds it still; that frame's end evicts
// it, as no LOD has been reported since.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeBehindALapseTheRigGoesAtTheNextFrameEnd,
	"RigLogic5.RL5.AnimNode.ANodePastItsThresholdBehindALapseReleasesNoLastReferenceAndTheRigGoesAtTheNextFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeBehindALapseTheRigGoesAtTheNextFrameEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.BuildMesh(*this, true) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 0;
	const double Now = FApp::GetCurrentTime();
	const double Late = Now + 1000.0;

	Fixture.Tick();
	EndFrames(*Streamed, Now);
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Now);
	{
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		Fixture.Tick();
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	TWeakPtr<FRL5SharedRig> Rig;
	if (Residency.IsValid())
	{
		Rig = Residency->GetRig().Rig;
	}
	if (!TestTrue(TEXT("the node is bound to the streamed image's rig"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Rig.IsValid()))
	{
		return false;
	}
	EndFrames(*Streamed, Now);
	EndFrames(*Streamed, Late);
	const bool bStandsExpired = Residency->GetRig().Rig.IsValid();
	TestTrue(TEXT("not updated past the eviction delay, its LOD lapsed: the frames' ends evict no rig, the node holds it"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Rig.IsValid() && bStandsExpired && Residency->IsRigHeld());

	Fixture.Component->SetPredictedLODLevel(1);
	AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
	Fixture.Evaluate();
	const bool bHeldAheadOfTheFrameEnd = Residency->IsRigHeld();
	const FRL5SharedRig* BoundNodeRig = FRL5SharedRigsTestSeam::GetBoundNodeRig(Node);
	TestTrue(TEXT("the update past the threshold releases the node's copy and no last reference: the bound node holds the rig to the frame's end"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && Rig.IsValid() && bHeldAheadOfTheFrameEnd && !Node.IsBound()
		&& BoundNodeRig != nullptr && BoundNodeRig == Residency->GetRig().Rig.Get());
	EndFrames(*Streamed, Late);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the end of that update's frame evicts the rig, no LOD reported since the lapse, and it ends on the release's worker"),
		!Rig.IsValid() && !Residency->GetRig().Rig.IsValid());
	Held->Release([](int32) { return EStatus::Done; });
	return true;
}

// A node updated and evaluated less often than the eviction delay. The rig its LOD asked for arrives between two of its
// updates: the frame end that takes it binds the node behind its walk, and the bind's outcome holds the rig. Frames end
// past the delay with no update: the rig stands, the node bound, its next evaluation applies the bind and makes the
// instance on that rig, and one fetch is all that was issued.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeUpdatedLessOftenThanTheEvictionDelay,
	"RigLogic5.RL5.AnimNode.ANodeUpdatedLessOftenThanTheEvictionDelayIsBoundByTheFrameEndThatTakesItsRigAndEvaluatesItNext",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeUpdatedLessOftenThanTheEvictionDelay::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	const double Delay = EvictionDelay != nullptr ? EvictionDelay->GetFloat() : 0.0;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestTrue(TEXT("an eviction delay above 0"), Delay > 0.0))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	const double Now = FApp::GetCurrentTime();
	const double Interval = Delay + 1.0;
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;

	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	EndFrames(*Streamed, Now);
	const bool bIssued = Held->NumFlushes == 1 && Held->NumHeld() > 0;
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Now);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	const bool bArrived = Residency.IsValid() && Residency->GetRig().Rig.IsValid();
	if (!TestTrue(TEXT("the rig the node's LOD asked for arrives between two of its updates: the frame end that takes it binds the node, the bind holding the rig, not applied"),
		bIssued && bArrived && Residency->IsRigHeld() && Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr))
	{
		return false;
	}
	EndFrames(*Streamed, Now + Interval - 0.5);
	TestTrue(TEXT("frames end past the eviction delay with no update: the rig stands and the node is bound"), Residency->GetRig().Rig.IsValid() && Node.IsBound());
	Fixture.Evaluate(Node);
	TestTrue(TEXT("its next evaluation, the interval behind the one before: it applies the bind and makes the instance on the residency's rig"),
		FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Residency->GetRig().Rig.IsValid()
		&& &FRL5SharedRigsTestSeam::GetRigInstance(Node)->GetRigLogic() == &Residency->GetRig().Rig->GetRigLogic());
	TestEqual(TEXT("fetches issued since the node first reported its LOD"), Held->NumFlushes, 1);
	return true;
}

// A node bound behind the frame's end that takes the unload the Advance of its rig's take launched, every unit of its streamed
// image having landed and that task having given the memory of the units past the inline data back, evaluates
// the pose a node over the whole image does, bit for bit, and again behind the next frame's end. Under the stomp
// allocator a read of a unit given back faults.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeEvaluatesAsBeforeWithItsImagesUnitsUnloaded,
	"RigLogic5.RL5.AnimNode.ANodeEvaluatesAsBeforeWithItsImagesUnitsUnloaded",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeEvaluatesAsBeforeWithItsImagesUnitsUnloaded::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.Build(*this) || !TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	// Bound to the whole image's rig, taken ahead: every unit resident.
	FAnimNode_RL5 OfTheWholeImage;
	Fixture.Start(OfTheWholeImage, Source);
	const bool bBoundToTheWholeImage = OfTheWholeImage.IsBound();
	const auto Whole = Fixture.Evaluate(OfTheWholeImage);
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	FAnimNode_RL5 Node;

	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	// The frame's end behind the node's first update issues the fetch and launches the first use's task behind it: the
	// units landed are read through the locked image the ended task hands back, ahead of the take.
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	Held->Release([](int32) { return EStatus::Done; });
	Residency->WaitForTask();
	const TArray<FUnitState> Units = Residency->IsTaskComplete() ? UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Residency)) : TArray<FUnitState>();
	const bool bEveryUnitLanded = Units.Num() > 0 && NumWithStatus(Units, n2io::UnitStatus::Ready) == Units.Num();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	// The take's Advance launched the task that unloads alone; the frame's end behind it takes it.
	Residency->WaitForTask();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const bool bBoundUnloaded = Node.IsBound() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock());
	const auto Unloaded = Fixture.Evaluate(Node);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	const auto Behind = Fixture.Evaluate(Node);
	TestTrue(TEXT("bound to the whole image's rig, the node changes the source pose"), bBoundToTheWholeImage && !SameBits(Whole, Fixture.ReferencePose()));
	TestTrue(TEXT("every unit landed, the node binds behind the unload's take with the units past the inline data unloaded by the task, and evaluates the whole image's pose bit for bit"),
		bEveryUnitLanded && bBoundUnloaded && SameBits(Unloaded, Whole));
	TestTrue(TEXT("and so it does behind the next frame's end"), SameBits(Behind, Whole));
	return true;
}

// A node bound at mesh LOD 0 that crosses its LODThreshold and comes back within the eviction delay frees nothing and makes
// nothing: past the threshold its updates and evaluations keep its instance and pass the source pose through bit for bit,
// no release runs, and back within the threshold it evaluates, on the same instance, as it did. Through the engine: an
// evaluation reads the threshold at its proxy's LOD, which the proxy's own update takes from the component.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeCrossingItsThresholdKeepsItsInstance,
	"RigLogic5.RL5.AnimNode.ANodeCrossingItsLODThresholdAndBackKeepsItsInstance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeCrossingItsThresholdKeepsItsInstance::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Fixture.Build(*this, true) && Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's rig"), Shared.IsValid()))
	{
		return false;
	}
	// Far longer than the test runs.
	const FSetByCode Grace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 1000);
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	// The source pose as the component hands it out: the reference pose, each rotation normalized.
	TArray<FTransform> SourcePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	for (FTransform& Transform : SourcePose)
	{
		Transform.NormalizeRotation();
	}
	Fixture.Tick();
	const TArray<FTransform> Bound = Fixture.BoneSpace;
	const FRL5RigInstance* Made = FRL5SharedRigsTestSeam::GetRigInstance(Node);
	if (!TestTrue(TEXT("bound at mesh LOD 0, the node evaluates its instance and changes the source pose"), Made != nullptr && !SameBits(Bound, SourcePose)))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	const uint32 NumReleasesAhead = FRL5SharedRigsTestSeam::GetTestRecord(*Shared)->NumNodeReleases;
	const uint32 NumCreatesAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumCreates;

	Node.LODThreshold = 0;
	Fixture.Component->SetPredictedLODLevel(1);
	Fixture.Tick();
	const TArray<FTransform> Past = Fixture.BoneSpace;
	Fixture.Tick();
	TestTrue(TEXT("past the threshold the node keeps its instance"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == Made);
	TestTrue(TEXT("past the threshold the source pose passes through"), SameBits(Past, SourcePose));
	TestEqualSensitive(TEXT("past the threshold: the debug line"), DebugLineOf(Node, AnimInstance), FString(TEXT("(passing the source pose through: mesh LOD 1 is past LODThreshold 0)")));

	Fixture.Component->SetPredictedLODLevel(0);
	Fixture.Tick();
	TestTrue(TEXT("back within the threshold the node evaluates as it did"), SameBits(Fixture.BoneSpace, Bound));
	TestTrue(TEXT("on the same instance"), FRL5SharedRigsTestSeam::GetRigInstance(Node) == Made);
	FRL5Residency::WaitForReleases();
	TestEqual(TEXT("across the crossing and back no release runs"), FRL5SharedRigsTestSeam::GetTestRecord(*Shared)->NumNodeReleases, NumReleasesAhead);
	TestEqual(TEXT("and no instance is made"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumCreates, NumCreatesAhead);
	return true;
}

// Through the engine: a node that stays past its LODThreshold longer than the eviction delay behind its last evaluation
// within it releases its binding once, at its first update behind the delay - its instance, rig and mapping, one line
// logged, no release run as its rig still lists the mapping - and nothing more however often it is updated and evaluated there; ahead of the delay it
// holds its instance, and an evaluation past the threshold behind the delay lets nothing go. The delay is the node's copy,
// taken by its last bind: here the frame end that reads the delay's change, behind the update at the finer mesh LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodePastItsThresholdLetsGoBehindTheEvictionDelay,
	"RigLogic5.RL5.AnimNode.ANodePastItsLODThresholdLetsGoBehindTheEvictionDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodePastItsThresholdLetsGoBehindTheEvictionDelay::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FAnimNodeFixture Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Fixture.Build(*this, true) && Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset's rig"), Shared.IsValid()))
	{
		return false;
	}
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Fixture.Native()->SetControl(FAuthoredRig::ControlCurves()[0], 1.0f);
	FBindLog Log;
	bool bHeldAhead = false;
	TArray<FTransform> Passed;
	{
		// Far longer than the test runs.
		const FSetByCode Grace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 1000);
		Fixture.Tick();
		const FRL5RigInstance* Made = FRL5SharedRigsTestSeam::GetRigInstance(Node);
		Node.LODThreshold = 0;
		Fixture.Component->SetPredictedLODLevel(1);
		Fixture.Tick();
		Fixture.Tick();
		Passed = Fixture.BoneSpace;
		bHeldAhead = Made != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Node) == Made && Node.IsBound();
	}
	const FRL5RigInstance* Held = FRL5SharedRigsTestSeam::GetRigInstance(Node);
	const int32 NumLogged = Log.Lines.Num();
	FRL5Residency::WaitForReleases();
	const uint32 NumReleasesAhead = FRL5SharedRigsTestSeam::GetTestRecord(*Shared)->NumNodeReleases;
	{
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		Fixture.Component->SetPredictedLODLevel(0);
		AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	}
	Fixture.Component->SetPredictedLODLevel(1);
	Fixture.Evaluate();
	const bool bHeldByTheEvaluation = Held != nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Node) == Held && Node.IsBound();
	AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
	Fixture.Evaluate();
	const bool bReleasedByTheUpdate = FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr && !Node.IsBound();
	Fixture.Tick();
	const TArray<FTransform> Behind = Fixture.BoneSpace;
	Fixture.Tick();

	TestTrue(TEXT("ahead of the eviction delay the node past its threshold holds its instance"), bHeldAhead);
	TestTrue(TEXT("its evaluation past the threshold behind the delay lets nothing go"), bHeldByTheEvaluation);
	TestTrue(TEXT("its first update behind the delay releases its binding"), bReleasedByTheUpdate);
	TestTrue(TEXT("and the source pose passes through, as ahead of the release"), SameBits(Behind, Passed));
	TestNull(TEXT("updates and evaluations past the threshold behind it hold no instance"), FRL5SharedRigsTestSeam::GetRigInstance(Node));
	if (TestEqual(TEXT("one line logged for the release, however often the component ticks"), Log.Lines.Num(), NumLogged + 1))
	{
		TestEqualSensitive(TEXT("the log line"), Log.Lines.Last(), Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node passing the source pose through: mesh LOD 1 is past LODThreshold 0"));
	}
	FRL5Residency::WaitForReleases();
	TestEqual(TEXT("the let-go ends nothing on the release: the rig still lists the mapping the node held"), FRL5SharedRigsTestSeam::GetTestRecord(*Shared)->NumNodeReleases, NumReleasesAhead);
	return true;
}

// Each joint attribute the rig writes replaces the incoming pose's value: a source pose whose every written attribute is
// moved - none of them read by the rig - evaluates to the same pose, bit for bit, as the reference pose does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAWrittenAttributeReplacesTheIncomingPose,
	"RigLogic5.RL5.AnimNode.AWrittenAttributeReplacesTheIncomingPose",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAWrittenAttributeReplacesTheIncomingPose::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Fixture.Build(*this) && Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	const TSharedPtr<const FRL5MeshMapping> Mapping = Shared.IsValid() ? PublishedMappingOf(*this, *Shared, *Fixture.Asset, *Fixture.Mesh, ERL5NameCheck::Skip) : nullptr;
	if (!TestTrue(TEXT("the mesh's mapping"), Mapping.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Add(TPair<FName, float>(FAuthoredRig::ControlCurves()[0], 1.0f));
	TArray<FTransform> Moved = Source.Pose;
	int32 NumMoved = 0;
	for (const FRL5JointMapping& Joint : Mapping->GetLOD(FRL5RigLOD()).Joints)
	{
		if (Joint.Written == 0 || !Moved.IsValidIndex(Joint.Bone.GetInt()))
		{
			continue;
		}
		FTransform& Bone = Moved[Joint.Bone.GetInt()];
		FVector Translation = Bone.GetTranslation();
		FVector Scale = Bone.GetScale3D();
		for (int32 Element = 0; Element < 3; ++Element)
		{
			Translation[Element] += (Joint.Written & (1u << Element)) != 0 ? 1.5 : 0.0;
			Scale[Element] *= (Joint.Written & (1u << (FRL5JointMapping::FirstScaleAttribute + Element))) != 0 ? 2.0 : 1.0;
		}
		Bone.SetTranslation(Translation);
		Bone.SetScale3D(Scale);
		if ((Joint.Written & FRL5JointMapping::Rotation) != 0)
		{
			Bone.SetRotation(Bone.GetRotation() * FQuat(FVector::XAxisVector, 0.3));
		}
		++NumMoved;
	}
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	const TArray<FTransform> FromTheReference = Fixture.Evaluate(Node);
	Source.Pose = Moved;
	const TArray<FTransform> FromTheMoved = Fixture.Evaluate(Node);
	TestTrue(TEXT("the rig writes attributes of some joints, and the moved source pose is another"), NumMoved > 0 && !SameBits(Moved, Fixture.ReferencePose()));
	TestTrue(TEXT("bound, the node changes the source pose"), !SameBits(FromTheReference, Fixture.ReferencePose()));
	TestTrue(TEXT("the moved source evaluates to the same pose, bit for bit: every written attribute replaces what came in"), SameBits(FromTheMoved, FromTheReference));
	return true;
}

// A copy of a node holds no binding: unbound, no instance, no rig LOD; its own first bind makes one, and a node
// assigned from another keeps the binding it holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeACopiedNodeHoldsNoBinding,
	"RigLogic5.RL5.AnimNode.ACopiedNodeHoldsNoBinding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeACopiedNodeHoldsNoBinding::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	Fixture.Evaluate(Node);
	if (!TestTrue(TEXT("the node is bound, evaluates at rig LOD 0 and holds its instance"),
		Node.IsBound() && Node.GetRigLOD() == 0 && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr))
	{
		return false;
	}
	FAnimNode_RL5 Copy = Node;
	TestTrue(TEXT("its copy holds no binding: unbound, no instance, no rig LOD"),
		!FRL5SharedRigsTestSeam::HasBinding(Copy) && !Copy.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Copy) == nullptr && Copy.GetRigLOD() == INDEX_NONE);
	Copy.Source.SetLinkNode(&Source);
	Copy.OnInitializeAnimInstance(&Fixture.Proxy, Fixture.AnimInstance.Get());
	Fixture.Evaluate(Copy);
	TestTrue(TEXT("the copy's first bind makes a binding of its own, and its evaluation an instance of its own"),
		FRL5SharedRigsTestSeam::HasBinding(Copy) && Copy.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Copy) != nullptr
		&& FRL5SharedRigsTestSeam::GetRigInstance(Copy) != FRL5SharedRigsTestSeam::GetRigInstance(Node));
	const FRL5RigInstance* CopysOwn = FRL5SharedRigsTestSeam::GetRigInstance(Copy);
	Copy = Node;
	TestTrue(TEXT("assigned from the node, the copy keeps the binding it holds"), Copy.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Copy) == CopysOwn);
	return true;
}

// The initialization's bind that takes a rig starts the eviction delay, each update within the threshold again: a node
// bound and not yet evaluated whose mesh LOD passes its threshold keeps its binding through its updates there until the
// delay its last bind within the threshold copied runs out behind its last update within it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeABoundNodeNotYetEvaluatedKeepsItsBinding,
	"RigLogic5.RL5.AnimNode.ANodeBoundAndNotYetEvaluatedKeepsItsBindingPastItsThresholdForTheEvictionDelayOfItsLastBindWithinIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeABoundNodeNotYetEvaluatedKeepsItsBinding::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FAnimNodeFixture Fixture;
	if (!Fixture.Build(*this, true))
	{
		return false;
	}
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs)
		|| !TestTrue(TEXT("bound by its anim instance's initialization and never evaluated"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr))
	{
		return false;
	}
	Node.LODThreshold = 0;
	{
		// Far longer than the test runs, copied by the frame end's bind behind the update that takes the threshold.
		const FSetByCode Grace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 1000);
		AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
		Fixture.Component->SetPredictedLODLevel(1);
		// The graph's update past the threshold runs in the component's processing, which evaluates nothing there.
		Fixture.Tick();
		Fixture.Tick();
	}
	TestTrue(TEXT("past its threshold within the eviction delay behind the bind that took the rig, its updates keep the binding"), Node.IsBound());
	{
		// The frame end that reads the delay's change binds the node, within the threshold behind its update there.
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
		Fixture.Component->SetPredictedLODLevel(0);
		AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
		TestTrue(TEXT("within the threshold its update keeps the binding"), Node.IsBound());
		Fixture.Component->SetPredictedLODLevel(1);
		Fixture.Tick();
		TestEqual(TEXT("the update reads the mesh LOD past the threshold"), AnimInstance->GetLODLevel(), 1);
		TestEqual(TEXT("the eviction delay reads no delay"), FRL5Residency::GetEvictionDelaySeconds(), 0.0f);
	}
	TestTrue(TEXT("behind the delay its update lets the binding go"), !Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
	return true;
}

// A bind whose outcome turns to a refused rig writes one warning to the editor's load errors, behind tokens of the mesh
// and the asset; a steady bind writes none, and the evaluation behind it logs the refusal as a warning.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARefusedRigWritesOneMessage,
	"RigLogic5.RL5.AnimNode.ARefusedRigWritesOneMessageWithTheMeshsToken",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARefusedRigWritesOneMessage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Refused(AuthorAsset(*this, 1u, AuthorMoreControlsThanSlots));
	if (!TestTrue(TEXT("an asset of a rig the library refuses"), Refused.IsValid()))
	{
		return false;
	}
	// The rig's refusal, and the node's line at its evaluation.
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 2);
	TakeRigAhead(*this, *Refused, *Fixture.Mesh);
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Refused.Get();
	FMessageLog LoadErrors(TEXT("LoadErrors"));
	const int32 NumBefore = LoadErrors.NumMessages(EMessageSeverity::Warning);
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	FBindLog Log;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the binds write one message to the load errors"), LoadErrors.NumMessages(EMessageSeverity::Warning), NumBefore + 1);
	const TArray<TSharedRef<FTokenizedMessage>>& Messages = FModuleManager::LoadModuleChecked<FMessageLogModule>(TEXT("MessageLog")).GetLogListing(TEXT("LoadErrors"))->GetFilteredMessages();
	bool bMeshToken = false;
	bool bAssetToken = false;
	if (Messages.Num() != 0)
	{
		for (const TSharedRef<IMessageToken>& Token : Messages.Last()->GetMessageTokens())
		{
			const UObject* Named = Token->GetType() == EMessageToken::Object ? StaticCastSharedRef<FUObjectToken>(Token)->GetObject().Get() : nullptr;
			bMeshToken = bMeshToken || Named == Fixture.Mesh.Get();
			bAssetToken = bAssetToken || Named == Refused.Get();
		}
	}
	TestTrue(TEXT("the message holds the mesh's token and the asset's"), bMeshToken && bAssetToken);
	Fixture.Evaluate(Node);
	TestTrue(TEXT("the evaluation logs the refusal once, a warning, led by the mesh"),
		Log.Lines.Num() == 1 && Log.Lines[0].StartsWith(Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node passing the source pose through: the rig was refused")));
	return true;
}

// A node destroyed while bound lets go of what it holds as its release does: a publish its node evaluated no frame
// behind leaves the node the last reference of its cached mapping, which the node's destruction hands to one node
// release, which ends it on the release's worker and counts it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeADestroyedNodeReleasesItsMapping,
	"RigLogic5.RL5.AnimNode.ANodeDestroyedWhileBoundEndsItsMappingOffTheGameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeADestroyedNodeReleasesItsMapping::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Fixture.Build(*this) ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the asset's rig"), Shared.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	TOptional<FAnimNode_RL5> Node;
	Node.Emplace();
	Fixture.Start(Node.GetValue(), Source);
	Fixture.Evaluate(Node.GetValue());
	const TWeakPtr<const FRL5MeshMapping> Cached = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	if (!TestTrue(TEXT("the node is bound and evaluates the mesh's mapping"), Node->IsBound() && Cached.IsValid())
		|| !TestTrue(TEXT("a pass that maps the mesh again is launched and ends on its worker"),
			FRL5SharedRigsTestSeam::LaunchMapPass(*Residency, 0u) && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FApp::GetCurrentTime());
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	if (!TestTrue(TEXT("the frame end publishes another mapping, and the node's is held by the node alone"),
		Cached.IsValid() && Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping != Cached.Pin()))
	{
		return false;
	}
	Node.Reset();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Behind = *FRL5SharedRigsTestSeam::GetTestRecord(*Shared);
	TestTrue(TEXT("the node's destruction hands its cached mapping, its last reference, to one node release, which ends it and counts it"),
		!Cached.IsValid() && Behind.NumNodeReleases == Ahead.NumNodeReleases + 1u && Behind.NumMappingsDestroyed == Ahead.NumMappingsDestroyed + 1u);
	return true;
}

#if STATS
// The first evaluation behind a bind makes the node's instance; a steady evaluation behind it allocates nothing from
// the plugin's memory resources: each category's live and peak bytes stand where they stood through 100 of them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeASteadyEvaluationAllocatesNothing,
	"RigLogic5.RL5.AnimNode.ASteadyEvaluationAllocatesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeASteadyEvaluationAllocatesNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 1.0f);
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	Fixture.Evaluate(Node);
	Fixture.Evaluate(Node);
	if (!TestTrue(TEXT("the node is bound and holds its instance"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	const TSharedRef<FDNA3MemoryResources>& Resources = FDNA3ImageTestSeam::GetMemoryResources();
	TArray<FDNA3MemoryResource::FCount> Ahead;
	for (int32 Category = 0; Category < static_cast<int32>(EDNA3MemoryCategory::Num); ++Category)
	{
		FDNA3MemoryResource* Resource = Resources->Get(static_cast<EDNA3MemoryCategory>(Category));
		Resource->ResetPeak();
		Ahead.Add(Resource->GetCount());
	}
	for (int32 Each = 0; Each < 100; ++Each)
	{
		Fixture.Evaluate(Node);
	}
	for (int32 Category = 0; Category < static_cast<int32>(EDNA3MemoryCategory::Num); ++Category)
	{
		const FDNA3MemoryResource::FCount Behind = Resources->Get(static_cast<EDNA3MemoryCategory>(Category))->GetCount();
		TestTrue(*FString::Printf(TEXT("memory category %d: the live and peak bytes stand where they stood"), Category),
			Behind.LiveBytes == Ahead[Category].LiveBytes && Behind.PeakBytes == Ahead[Category].PeakBytes);
	}
	return true;
}
#endif


// Two nodes on one mesh, both reported LOD 0, its streamed first use ending between two of the seam's frame-end binds:
// neither takes it, and both pass the source pose through that frame; the frame's end takes it, asks every node bound
// under the residency for a rebind and binds each once behind its walk, and each node's evaluation behind evaluates the
// rig at the LOD it reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAFirstUseEndedAheadOfAPreUpdateIsTakenAtTheFrameEnd,
	"RigLogic5.RL5.AnimNode.AFirstUseEndedAheadOfItsNodesPreUpdatesIsTakenAtTheFrameEndAndEachNodeEvaluatesItInTheFrameBehind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAFirstUseEndedAheadOfAPreUpdateIsTakenAtTheFrameEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.Build(*this))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Ahead;
	FAnimNode_RL5 Behind;
	// The asks: each node's first update, behind its initialization that reports no LOD. A render decided the LOD, on a
	// host that renders: the update finds it real and reports it.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Ahead, Source);
	Fixture.Start(Behind, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	if (!TestTrue(TEXT("the frame's end behind both asks launches the one first use"), Residency->HasTaskInFlight() && Held->NumFlushes == 1))
	{
		return false;
	}

	// A rebind that frame's end asked, where the eviction delay another test set changed, runs at these, the reads held.
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();

	// The frame: the first PreUpdate ahead of the task's end, the second behind it.
	const uint32 AheadBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Ahead).NumBinds;
	const uint32 BehindBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Behind).NumBinds;
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Held->Release([](int32) { return EStatus::Done; });
	if (!TestTrue(TEXT("the task ends on its worker"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Ahead);
	Fixture.Evaluate(Behind);
	TestTrue(TEXT("neither steady frame-end bind binds or takes the ended first use: no first use taken, the task out, no rig"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Ahead).NumBinds == AheadBinds && FRL5SharedRigsTestSeam::GetEvaluationRecord(Behind).NumBinds == BehindBinds
		&& FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 0u && Residency->HasTaskInFlight() && !Residency->GetRig().Rig.IsValid());
	TestTrue(TEXT("both nodes pass the source pose through this frame, with no instance"),
		FRL5SharedRigsTestSeam::GetRigInstance(Ahead) == nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Behind) == nullptr);

	// The frame's end, then the frame behind it.
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	TestTrue(TEXT("the frame's end takes the first use, asks both nodes for a rebind and binds each once behind its walk, none left asked"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFirstUses == 1u && Residency->GetRig().Rig.IsValid()
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Ahead).NumBinds == AheadBinds + 1u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Behind).NumBinds == BehindBinds + 1u
		&& !FRL5SharedRigsTestSeam::IsRebindDue(Ahead) && !FRL5SharedRigsTestSeam::IsRebindDue(Behind));
	Fixture.Evaluate(Ahead);
	Fixture.Evaluate(Behind);
	const FRL5RigInstance* OfAhead = FRL5SharedRigsTestSeam::GetRigInstance(Ahead);
	const FRL5RigInstance* OfBehind = FRL5SharedRigsTestSeam::GetRigInstance(Behind);
	TestTrue(TEXT("and each evaluates the rig, at the LOD it reported"),
		OfAhead != nullptr && OfBehind != nullptr && OfAhead->GetLibraryInstance().lod(0u) == 0u && OfBehind->GetLibraryInstance().lod(0u) == 0u);
	return true;
}

// A second mesh reported while a streamed first use is out, then the take at a report: the first use maps the mesh it was
// handed, timed in the step record's MappingsSeconds; the second mesh's holder stands unmapped, the report that took
// launches no task, and the frame's end behind it launches the pass Map that maps the second mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMeshReportedWhileTheFirstUseIsOutIsMappedByTheFrameEndsPassMap,
	"RigLogic5.RL5.AnimNode.AMeshReportedWhileTheFirstUseIsOutStandsUnmappedAtAReportsTakeAndTheFrameEndsPassMapMapsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMeshReportedWhileTheFirstUseIsOutIsMappedByTheFrameEndsPassMap::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	FMeshOfTheAuthoredRig Other;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Fixture.Build(*this) || !Other.Build(*this))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	Residency->KeepAlive(FRL5MeshLOD{0}, Fixture.Component.Get(), Fixture.Mesh.Get());
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	if (!TestTrue(TEXT("the frame's end launches the first use, handed the first mesh"), Residency->HasTaskInFlight() && Held->NumHeld() > 0))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0}, Other.Component.Get(), Other.Mesh.Get());
	Held->Release([](int32) { return EStatus::Done; });
	if (!TestTrue(TEXT("the task ends on its worker"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); })))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("the report behind the task's end takes the rig and launches no task"), Shared.IsValid() && !Residency->HasTaskInFlight()))
	{
		return false;
	}
	TestTrue(TEXT("the first use mapped the mesh it was handed, and the second mesh's holder stands unmapped"),
		Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping.IsValid() && !Shared->GetMapping(*Other.Mesh, ERL5NameCheck::Skip).Mapping.IsValid());
	TestTrue(TEXT("the first use's mappings are timed apart, a part of FirstUseSeconds"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).MappingsSeconds >= 0.0 && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).MappingsSeconds <= FRL5SharedRigsTestSeam::GetStepRecord(*Residency).FirstUseSeconds);
	TestEqual(TEXT("and none was made on the game thread"), FRL5SharedRigsTestSeam::GetNumMappingsCreatedOnTheGameThread(Shared->GetRigLogic()), 0u);
	Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	const bool bMapEnded = Residency->HasTaskInFlight() && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); });
	Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	const TSharedPtr<FRL5SharedRig> Mapped = Residency->GetRig().Rig;
	TestTrue(TEXT("the frame's end behind the take launches the pass Map, whose take maps the second mesh"),
		bMapEnded && Mapped.IsValid() && Mapped->GetMapping(*Other.Mesh, ERL5NameCheck::Skip).Mapping.IsValid());
	return true;
}
// A bound node evaluated K times records K evaluations, each of its four stages - the input fill, the library call, the
// pose write, the curve write - timed above 0 over them and no longer in sum than the test's own clock around them, and
// K times the joints and curves its LOD's lists write: the mapping's joints with a written attribute, all on the required
// bones here, and its morph target and animated map curves.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTheEvaluationRecordTimesTheStages,
	"RigLogic5.RL5.AnimNode.TheEvaluationRecordTimesTheFourStagesOfEveryEvaluationAndCountsWhatItWrote",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTheEvaluationRecordTimesTheStages::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	// Enough evaluations that a stage shorter than one step of the clock reads above 0 in sum.
	constexpr uint32 NumEvaluations = 256;
	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 1.0f);
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	Fixture.Evaluate(Node);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the node is bound and its first evaluation made its instance"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr)
		|| !TestTrue(TEXT("the asset's rig"), Shared.IsValid()))
	{
		return false;
	}
	const TSharedPtr<const FRL5MeshMapping> Mapping = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	if (!TestTrue(TEXT("the mesh's mapping"), Mapping.IsValid()))
	{
		return false;
	}
	const FRL5LODMapping& LOD = Mapping->GetLOD(FRL5RigLOD());
	uint64 NumWrittenJoints = 0;
	for (const FRL5JointMapping& Joint : LOD.Joints)
	{
		NumWrittenJoints += Joint.Written != 0 ? 1u : 0u;
	}
	// The written curves of each kind, by the flag the kind sets.
	uint64 NumMorphTargetCurves = 0;
	uint64 NumAnimatedMapCurves = 0;
	LOD.Curves.ForEachElement([&NumMorphTargetCurves, &NumAnimatedMapCurves](const FRL5WrittenCurve& Curve)
	{
		NumMorphTargetCurves += EnumHasAnyFlags(Curve.Flags, UE::Anim::ECurveElementFlags::MorphTarget) ? 1u : 0u;
		NumAnimatedMapCurves += EnumHasAnyFlags(Curve.Flags, UE::Anim::ECurveElementFlags::Material) ? 1u : 0u;
	});
	const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	TestEqual(TEXT("the first evaluation is one evaluation"), Ahead.NumEvaluations, 1u);
	TestTrue(TEXT("the authored rig writes joints and curves of both kinds at LOD 0"), NumWrittenJoints > 0u && NumMorphTargetCurves > 0u && NumAnimatedMapCurves > 0u);

	const uint64 StartCycles = FPlatformTime::Cycles64();
	for (uint32 Evaluation = 0; Evaluation < NumEvaluations; ++Evaluation)
	{
		Fixture.Evaluate(Node);
	}
	const double ClockSeconds = FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - StartCycles);
	const auto Behind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);

	const double ReadInputs = Behind.ReadInputsSeconds - Ahead.ReadInputsSeconds;
	const double EvaluateRig = Behind.EvaluateRigSeconds - Ahead.EvaluateRigSeconds;
	const double WritePose = Behind.WritePoseSeconds - Ahead.WritePoseSeconds;
	const double WriteCurves = Behind.WriteCurvesSeconds - Ahead.WriteCurvesSeconds;
	AddInfo(FString::Printf(TEXT("over %u evaluations: input fill %.9f s, library call %.9f s, pose write %.9f s, curve write %.9f s, the test's clock %.9f s"),
		NumEvaluations, ReadInputs, EvaluateRig, WritePose, WriteCurves, ClockSeconds));
	TestEqual(TEXT("K evaluations are K in the record"), Behind.NumEvaluations - Ahead.NumEvaluations, NumEvaluations);
	TestEqual(TEXT("each entered the curve write"), Behind.NumCurveWrites - Ahead.NumCurveWrites, NumEvaluations);
	TestTrue(TEXT("the input fill is timed"), ReadInputs > 0.0);
	TestTrue(TEXT("the library call is timed"), EvaluateRig > 0.0);
	TestTrue(TEXT("the pose write is timed"), WritePose > 0.0);
	TestTrue(TEXT("the curve write is timed"), WriteCurves > 0.0);
	// The stages are disjoint spans of the one clock inside the test's span: one nanosecond holds the rounding of
	// their seconds summed apart.
	TestTrue(TEXT("the four stages in sum are no longer than the test's clock around them"), ReadInputs + EvaluateRig + WritePose + WriteCurves <= ClockSeconds + 1.0e-9);
	TestEqual(TEXT("the joints written are K times the LOD's written joints"), Behind.NumWrittenJoints - Ahead.NumWrittenJoints, NumEvaluations * NumWrittenJoints);
	TestEqual(TEXT("the morph target curves written are K times the LOD's"), Behind.NumWrittenMorphTargetCurves - Ahead.NumWrittenMorphTargetCurves, uint64{NumEvaluations} * NumMorphTargetCurves);
	TestEqual(TEXT("the animated map curves written are K times the LOD's"), Behind.NumWrittenAnimatedMapCurves - Ahead.NumWrittenAnimatedMapCurves, uint64{NumEvaluations} * NumAnimatedMapCurves);
	TestTrue(TEXT("and no evaluation rebinds, makes an instance or caches the pose again"),
		Behind.NumRebinds == Ahead.NumRebinds && Behind.NumCreates == Ahead.NumCreates && Behind.NumCachePoses == Ahead.NumCachePoses);
	return true;
}

// A node passing the source pose through records no evaluation and no stage time: with no asset, past its LODThreshold
// (its instance kept), and over an additive pose.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAPassThroughRecordsNoEvaluation,
	"RigLogic5.RL5.AnimNode.ANodePassingTheSourcePoseThroughRecordsNoEvaluationAndNoStageTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAPassThroughRecordsNoEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	// The record's type is the binding's, which a test does not name: it reads the record through the seam alone.
	const auto NoStages = [](const auto& A)
	{
		return A.NumEvaluations == 0u && A.NumCurveWrites == 0u && A.ReadInputsSeconds == 0.0 && A.EvaluateRigSeconds == 0.0 && A.WritePoseSeconds == 0.0 && A.WriteCurvesSeconds == 0.0
			&& A.NumWrittenJoints == 0u && A.NumWrittenMorphTargetCurves == 0u && A.NumWrittenAnimatedMapCurves == 0u;
	};
	const auto SameStages = [](const auto& A, const auto& B)
	{
		return A.NumEvaluations == B.NumEvaluations && A.NumCurveWrites == B.NumCurveWrites && A.ReadInputsSeconds == B.ReadInputsSeconds && A.EvaluateRigSeconds == B.EvaluateRigSeconds
			&& A.WritePoseSeconds == B.WritePoseSeconds && A.WriteCurvesSeconds == B.WriteCurvesSeconds && A.NumWrittenJoints == B.NumWrittenJoints
			&& A.NumWrittenMorphTargetCurves == B.NumWrittenMorphTargetCurves && A.NumWrittenAnimatedMapCurves == B.NumWrittenAnimatedMapCurves;
	};
	{
		FAnimNodeFixture NoAsset;
		if (!NoAsset.Build(*this, false))
		{
			return false;
		}
		const FAnimNode_RL5& Node = FNativeHost::NodeOf(*NoAsset.Native());
		NoAsset.Tick();
		NoAsset.Tick();
		TestTrue(TEXT("with no asset: no evaluation, no stage time"), !Node.IsBound() && NoStages(FRL5SharedRigsTestSeam::GetEvaluationRecord(Node)));
	}
	{
		FAnimNodeFixture Past;
		if (!Past.Build(*this, true))
		{
			return false;
		}
		// Far longer than the test runs.
		const FSetByCode Grace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 1000);
		FAnimNode_RL5& Node = FNativeHost::NodeOf(*Past.Native());
		Past.Tick();
		const auto Bound = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		if (!TestTrue(TEXT("within its threshold the node evaluates"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Bound.NumEvaluations > 0u))
		{
			return false;
		}
		Node.LODThreshold = 0;
		Past.Component->SetPredictedLODLevel(1);
		Past.Tick();
		Past.Tick();
		TestTrue(TEXT("past its threshold, its instance kept: no evaluation, no stage time"),
			FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && SameStages(FRL5SharedRigsTestSeam::GetEvaluationRecord(Node), Bound));
	}
	{
		FMemMark MemMark(FMemStack::Get());
		FMeshOfTheAuthoredRig Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FPoseAndCurves Source;
		FAnimNode_RL5 Node;
		Fixture.Start(Node, Source);
		AddExpectedMessagePlain(TEXT("RigLogic 5 node passing the source pose through: the pose it evaluates is additive"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		FPoseContext Additive(&Fixture.Proxy, true);
		Node.Evaluate_AnyThread(Additive);
		TestTrue(TEXT("over an additive pose: no evaluation, no stage time"), Node.IsBound() && NoStages(FRL5SharedRigsTestSeam::GetEvaluationRecord(Node)));
	}
	return true;
}

// The cached pose's one guard: a cached pose whose listed joints reach the rig's last Transform slot evaluates; one
// whose joints reach one slot further, past the rig's values and so past its instance's, passes the source pose through
// by the guard's ensure, evaluates nothing and stays stale, the guard tried again at the next evaluation.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTheCachedPosesGuard,
	"RigLogic5.RL5.AnimNode.ACachedPoseWhoseJointsReachPastTheRigsValuesPassesTheSourcePoseThroughAndEvaluatesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTheCachedPosesGuard::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 1.0f);
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	const TArray<FTransform> Evaluated = Fixture.Evaluate(Node);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the node is bound, evaluated once, and changes the source pose"),
		Shared.IsValid() && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumEvaluations == 1u && !SameBits(Evaluated, Fixture.ReferencePose())))
	{
		return false;
	}
	const int32 NumNeutral = Shared->GetRigLogic().GetValues(rl5::AddressSpace::Transform).Num();
	// The first written joint's span ending at LastSlot.
	const auto PlaceAWrittenJointAt = [&Node](int32 LastSlot)
	{
		bool bPlaced = false;
		return FRL5SharedRigsTestSeam::RewriteTheBoundJoints(Node, [LastSlot, &bPlaced](TArray<FRL5JointMapping>& Joints)
		{
			for (FRL5JointMapping& Joint : Joints)
			{
				if (!bPlaced && Joint.Written != 0)
				{
					Joint.Base = static_cast<rl5::Slot>(LastSlot - (FRL5JointMapping::NumAttributes - 1));
					bPlaced = true;
				}
			}
		}) && bPlaced;
	};
	if (!TestTrue(TEXT("the rig's Transform values"), NumNeutral >= FRL5JointMapping::NumAttributes)
		|| !TestTrue(TEXT("a written joint placed at the rig's last Transform slot"), PlaceAWrittenJointAt(NumNeutral - 1)))
	{
		return false;
	}
	const auto AtTheLast = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	Fixture.Evaluate(Node);
	const auto Inside = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	TestTrue(TEXT("at the rig's last slot the pose is cached again and evaluated: the bound is the values' own"),
		Inside.NumCachePoses == AtTheLast.NumCachePoses + 1u && Inside.NumEvaluations == AtTheLast.NumEvaluations + 1u);

	if (!TestTrue(TEXT("a written joint placed one slot past the rig's values"), PlaceAWrittenJointAt(NumNeutral)))
	{
		return false;
	}
	ExpectEnsure(*this, TEXT("bHeld"), FString::Printf(TEXT("a RigLogic 5 pose's joints reach Transform slot %d, past the rig's %d values"), NumNeutral, NumNeutral));
	const TArray<FTransform> Past = Fixture.Evaluate(Node);
	const auto Refused = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	TestTrue(TEXT("past the rig's values the source pose passes through, bit for bit"), SameBits(Past, Fixture.ReferencePose()));
	TestTrue(TEXT("the guard refused the cached pose and nothing was evaluated"),
		Refused.NumCachePoses == Inside.NumCachePoses + 1u && Refused.NumEvaluations == Inside.NumEvaluations && Refused.NumWrittenJoints == Inside.NumWrittenJoints
		&& Refused.ReadInputsSeconds == Inside.ReadInputsSeconds && Refused.EvaluateRigSeconds == Inside.EvaluateRigSeconds);
	const TArray<FTransform> Again = Fixture.Evaluate(Node);
	const auto RefusedAgain = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	TestTrue(TEXT("the pose stays stale: the next evaluation tries the guard again, passes the source pose through and evaluates nothing"),
		SameBits(Again, Fixture.ReferencePose()) && RefusedAgain.NumCachePoses == Refused.NumCachePoses + 1u && RefusedAgain.NumEvaluations == Refused.NumEvaluations);
	return true;
}

namespace UE::RL5Module::InstanceTests
{
	// Source with every joint of Joints composed in turn, in their order, by the per-joint rule written out here.
	static TArray<FTransform> ComposedJointByJoint(TConstArrayView<FRL5JointMapping> Joints, const TArray<FTransform>& Source, TConstArrayView<float> Neutral, TConstArrayView<float> Delta, uint32 LaneStride)
	{
		TArray<FTransform> Pose = Source;
		for (const FRL5JointMapping& Joint : Joints)
		{
			const auto N = [&Neutral, &Joint](int32 Attribute) { return Neutral[Joint.Base + Attribute]; };
			const auto D = [&Delta, &Joint, LaneStride](int32 Attribute) { return Delta[static_cast<int32>(rl5::address(static_cast<rl5::Slot>(Joint.Base + Attribute), 0, LaneStride))]; };
			FTransform& Transform = Pose[Joint.Bone.GetInt()];
			FVector Translation = Transform.GetTranslation();
			FVector Scale = Transform.GetScale3D();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				if ((Joint.Written & (1 << Axis)) != 0)
				{
					Translation[Axis] = N(Axis) + D(Axis);
				}
				const int32 ScaleAttribute = FRL5JointMapping::FirstScaleAttribute + Axis;
				if ((Joint.Written & (1 << ScaleAttribute)) != 0)
				{
					Scale[Axis] = N(ScaleAttribute) + D(ScaleAttribute);
				}
			}
			Transform.SetTranslation(Translation);
			Transform.SetScale3D(Scale);
			if ((Joint.Written & FRL5JointMapping::Rotation) != 0)
			{
				Transform.SetRotation(FQuat(N(3), N(4), N(5), N(6)) * FQuat(D(3), D(4), D(5), D(6)));
			}
		}
		return Pose;
	}
}

// The node's pose write against a composition joint by joint in the mapping's order, bit for bit, over the authored rig's
// bound joints rewritten to masks of every kind - all attributes, translation only, rotation only, none - and to a second
// joint on one bone, of another mask and another joint's span: before its bone's own joint, then behind it, so a write
// that takes a bone's two joints out of the mapping's order is distinguished. Each rewrite is a mapping the next evaluation
// caches its joints from, once, ahead of its write, and only then: its pose is the whole rewrite's, never part of the last.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeThePoseWriteIsTheMappingsJointByJoint,
	"RigLogic5.RL5.AnimNode.ThePoseWriteIsTheMappingsCompositionJointByJointInItsOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeThePoseWriteIsTheMappingsJointByJoint::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[0], 0.5f);
	Source.Curves.Emplace(FAuthoredRig::ControlCurves()[1], 0.25f);
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	Fixture.Evaluate(Node);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5SharedRig> Shared = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestTrue(TEXT("the node is bound and evaluated once"), Shared.IsValid() && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumEvaluations == 1u))
	{
		return false;
	}

	constexpr int32 Jaw = 1;
	constexpr int32 Brow = 2;
	constexpr int32 Twist = 4;
	// The mapping's own joints, each rewrite made from them.
	TArray<FRL5JointMapping> Mapped;
	const auto TestWritesJointByJoint = [this, &Fixture, &Node, &Shared, &Mapped](const TCHAR* What, uint16 JawMask, uint16 BrowMask, uint16 TwistMask, int32 SecondOn, int32 SpanOf, uint16 SecondMask, bool bSecondFirst)
	{
		TArray<FRL5JointMapping> Rewritten;
		const bool bRewritten = FRL5SharedRigsTestSeam::RewriteTheBoundJoints(Node, [&](TArray<FRL5JointMapping>& Joints)
		{
			if (Mapped.IsEmpty())
			{
				Mapped = Joints;
			}
			Joints = Mapped;
			FRL5JointMapping Second;
			for (FRL5JointMapping& Joint : Joints)
			{
				const int32 Bone = Joint.Bone.GetInt();
				Joint.Written = Bone == Jaw ? JawMask : Bone == Brow ? BrowMask : Bone == Twist ? TwistMask : uint16{0};
				Second.Base = Bone == SpanOf ? Joint.Base : Second.Base;
			}
			Second.Bone = FMeshPoseBoneIndex(SecondOn);
			Second.Written = SecondMask;
			Joints.Insert(Second, bSecondFirst ? 0 : Joints.Num());
			Rewritten = Joints;
		});
		const auto Before = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		const TArray<FTransform> Written = Fixture.Evaluate(Node);
		const auto After = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		const FRL5RigInstance* Instance = FRL5SharedRigsTestSeam::GetRigInstance(Node);
		if (!TestTrue(FString::Printf(TEXT("%s: the bound joints are rewritten"), What), bRewritten) || !TestNotNull(*FString::Printf(TEXT("%s: the node holds its instance"), What), Instance))
		{
			return;
		}
		TestTrue(FString::Printf(TEXT("%s: the evaluation caches the rewritten joints once, then writes the four written ones"), What),
			After.NumCachePoses == Before.NumCachePoses + 1u && After.NumEvaluations == Before.NumEvaluations + 1u && After.NumWrittenJoints == Before.NumWrittenJoints + 4u);
		const TConstArrayView<float> Neutral = Shared->GetRigLogic().GetValues(rl5::AddressSpace::Transform);
		const TConstArrayView<float> Delta = Instance->GetValues(rl5::AddressSpace::Transform);
		const uint32 LaneStride = Instance->GetLibraryInstance().laneStride();
		const TArray<FTransform> Expected = ComposedJointByJoint(Rewritten, Fixture.ReferencePose(), Neutral, Delta, LaneStride);
		TestTrue(FString::Printf(TEXT("%s: the pose is the joint by joint composition in the mapping's order, bit for bit"), What), SameBits(Written, Expected));

		// The bone's two joints the other way round: a pose of its own, so the order of the two is what the pin above sees.
		TArray<FRL5JointMapping> Swapped = Rewritten;
		const int32 SecondAt = bSecondFirst ? 0 : Swapped.Num() - 1;
		const FRL5JointMapping Second = Swapped[SecondAt];
		Swapped.RemoveAt(SecondAt);
		Swapped.Insert(Second, bSecondFirst ? Swapped.Num() : 0);
		TestFalse(FString::Printf(TEXT("%s: the bone's two joints composed the other way round give another pose"), What),
			SameBits(ComposedJointByJoint(Swapped, Fixture.ReferencePose(), Neutral, Delta, LaneStride), Expected));

		const TArray<FTransform> Again = Fixture.Evaluate(Node);
		const auto Steady = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		TestTrue(FString::Printf(TEXT("%s: the next evaluation caches nothing and writes the same pose"), What),
			Steady.NumCachePoses == After.NumCachePoses && Steady.NumEvaluations == After.NumEvaluations + 1u && SameBits(Again, Written));
	};
	// A mask-only order would take the jaw's second joint, a mask below all attributes, ahead of its first.
	TestWritesJointByJoint(TEXT("the jaw's second joint behind its first"), FRL5JointMapping::AllAttributes, FRL5JointMapping::Translation, FRL5JointMapping::Rotation,
		Jaw, Brow, static_cast<uint16>(0x001 | FRL5JointMapping::Scale), false);
	// A mask-only order would take the twist's own joint, translation only, ahead of the second one, all attributes.
	TestWritesJointByJoint(TEXT("the twist's second joint ahead of its first"), FRL5JointMapping::Rotation, FRL5JointMapping::AllAttributes, FRL5JointMapping::Translation,
		Twist, Jaw, FRL5JointMapping::AllAttributes, true);
	return true;
}

// The frame end binds and writes the bound node alone; the node applies at its next update or evaluation, once, so a node
// neither updated nor evaluated - in an inactive branch of its graph - holds its rig until then. Behind the mesh cleared
// the frame end's bind leaves the node on its rig; the evaluation behind it applies once and lets the rig go, and one
// more applies nothing. Behind the mesh set back the rig the bind took stands across frame ends past the eviction delay,
// held by the bound node, and the evaluation behind them applies once and makes its instance. Behind an image handed out in
// the asset's place the rig of the image replaced stands across a frame end while the node holds it; the evaluation
// behind applies once, the residency of the image replaced ends at a frame end, its rig with it, and the frame ends
// behind walk nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAFrameEndsBindIsAppliedAtTheNodesNextEvaluation,
	"RigLogic5.RL5.AnimNode.AFrameEndsBindIsAppliedOnceAtTheNodesNextEvaluationWhichLetsTheRigOfAReplacedImageGo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAFrameEndsBindIsAppliedAtTheNodesNextEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const FAuthoredRig Another = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid())
		|| !TestTrue(TEXT("a second image of the rig stands"), Another.Image.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	if (!TestTrue(TEXT("premise: the node is bound and holds the rig"), Node.IsBound() && Residency->IsRigHeld()))
	{
		return false;
	}
	const uint32 Applied = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies;

	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	Fixture.Component->SetSkinnedAssetAndUpdate(nullptr, true);
	Node.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the frame end's bind behind the mesh cleared, neither update nor evaluation behind it: the bound node unbound, nothing applied, the rig held by the node"),
		!Node.IsBound() && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied && Residency->IsRigHeld());
	Fixture.Evaluate(Node);
	TestTrue(TEXT("the evaluation behind it applies once and lets the rig go"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 1u && !Residency->IsRigHeld());
	Fixture.Evaluate(Node);
	TestEqual(TEXT("one more applies nothing"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies, Applied + 1u);

	Fixture.Component->SetSkinnedAssetAndUpdate(Fixture.Mesh.Get(), true);
	Node.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const double Now = FApp::GetCurrentTime();
	for (int32 Frame = 1; Frame <= 4; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now + 10.0 * static_cast<double>(Frame));
	}
	const bool bStandsPastTheDelay = Residency->GetRig().Rig.IsValid();
	TestTrue(TEXT("behind the mesh set back the rig stands across frame ends past the eviction delay, held by the bound node, nothing applied"),
		bStandsPastTheDelay && Residency->IsRigHeld() && Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 1u);
	Fixture.Evaluate(Node);
	TestTrue(TEXT("the evaluation behind them applies once and makes the rig's instance"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 2u && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);

	const TWeakPtr<FRL5SharedRig> Replaced = Residency->GetRig().Rig;
	Residency.Reset();
	const double Later = Now + 50.0;
	FDNA3AssetTestSeam::HandOut(*Fixture.Asset, Another.Image.ToSharedRef());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Later);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the image handed out the rig of the image replaced stands across a frame end while the node holds it, nothing applied"),
		Replaced.IsValid() && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 2u);
	Fixture.Evaluate(Node);
	const bool bAppliedOnce = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 3u;
	const bool bSettled = SettleFrameEnds(*Rigs, Later);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the evaluation behind applies once"), bAppliedOnce);
	TestTrue(TEXT("the residency of the image replaced ends at a frame end, its rig with it, and the frame ends settle"), bSettled && !Replaced.IsValid());
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	for (int32 Frame = 1; Frame <= 4; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Later);
	}
	TestEqual(TEXT("the frame ends behind walk nothing"), FRL5SharedRigsTestSeam::GetNumWalks(*Rigs), Walks);
	return true;
}

// A residency pending release whose rig a node neither updated nor evaluated still holds rests: the frame ends behind
// its first walk settle and 16 more walk nothing, the rig standing; the node's evaluation lets the rig go, and the frame
// end behind it ends the residency and its rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHeldResidencyPendingReleaseRests,
	"RigLogic5.RL5.AnimNode.AResidencyPendingReleaseWhoseRigANodeHoldsWalksNoFrameEndUntilTheNodeLetsGo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHeldResidencyPendingReleaseRests::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const FAuthoredRig Another = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid())
		|| !TestTrue(TEXT("a second image of the rig stands"), Another.Image.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	const TWeakPtr<FRL5SharedRig> Replaced = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("premise: the node is bound and holds the rig"), Node.IsBound() && Residency->IsRigHeld() && Replaced.IsValid()))
	{
		return false;
	}
	// The residency is the subsystem's alone from here on; the weak reference reads its state where the frame ends do not rest.
	const TWeakPtr<FRL5Residency> Pending = Residency;
	Residency.Reset();
	const double Later = FApp::GetCurrentTime() + 50.0;
	FDNA3AssetTestSeam::HandOut(*Fixture.Asset, Another.Image.ToSharedRef());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	// The bind behind the hand-out reports the node's LOD to the next image's residency, which launches its whole image's
	// task: its frame ends poll it until they take it, so it is waited for ahead of them.
	if (const TSharedPtr<FRL5Residency> Next = Rigs->GetResidency(*Fixture.Asset))
	{
		Next->WaitForTask();
	}
	const bool bSettled = SettleFrameEnds(*Rigs, Later);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Later);
	}
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the image handed out the frame ends settle"), bSettled);
	TestEqual(TEXT("behind the image handed out 16 more frame ends walk nothing"), FRL5SharedRigsTestSeam::GetNumWalks(*Rigs), Walks);
	TestTrue(TEXT("behind the image handed out the replaced rig is held by the node"), Replaced.IsValid());
	if (!bSettled || FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) != Walks)
	{
		// A walk that visits nothing is the pending release's or an expiry's; one that visits is a listed residency's.
		const TSharedPtr<FRL5Residency> PendingNow = Pending.Pin();
		AddInfo(FString::Printf(TEXT("over the 16 frame ends: walks %u, visits %u, frame end binds %u; the residency pending release %s, task in flight %d, complete %d, fetch in flight %d, rig held %d"),
			FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) - Walks, FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) - Visits, FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs) - Binds,
			PendingNow.IsValid() ? TEXT("stands") : TEXT("ended"), PendingNow.IsValid() && PendingNow->HasTaskInFlight() ? 1 : 0, PendingNow.IsValid() && PendingNow->IsTaskComplete() ? 1 : 0,
			PendingNow.IsValid() && PendingNow->GetImage()->HasFetchInFlight() ? 1 : 0, PendingNow.IsValid() && PendingNow->IsRigHeld() ? 1 : 0));
		if (const TSharedPtr<FRL5Residency> Replacing = Rigs->GetResidency(*Fixture.Asset))
		{
			const FRL5ResidencyStats Stats = Replacing->GetStats();
			// Read ahead of the pin below, which holds the rig itself.
			const bool bHeld = Replacing->IsRigHeld();
			const TSharedPtr<FRL5SharedRig> Standing = Replacing->GetRig().Rig;
			AddInfo(FString::Printf(TEXT("the asset's residency now: task in flight %d, a first use %d, complete %d, fetch in flight %d, finest LOD in use %d, rig %d, held %d, taken %d, live holders %d"),
				Stats.bTaskInFlight ? 1 : 0, Replacing->HasFirstUseInFlight() ? 1 : 0, Replacing->IsTaskComplete() ? 1 : 0, Stats.bFetchInFlight ? 1 : 0, Stats.MinMeshLODInUse, Standing.IsValid() ? 1 : 0, bHeld ? 1 : 0,
				FRL5SharedRigsTestSeam::IsRigTaken(*Replacing) ? 1 : 0, Standing.IsValid() ? FRL5SharedRigsTestSeam::GetNumLiveHolders(*Standing) : -1));
		}
		FStringOutputDevice Listed;
		Listed.SetAutoEmitLineTerminator(true);
		Rigs->ListResidencies(&Listed);
		AddInfo(FString::Printf(TEXT("the residencies of the frame ends that do not rest: %s"), *Listed));
	}
	Fixture.Evaluate(Node);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Later);
	FRL5Residency::WaitForReleases();
	TestEqual(TEXT("the frame end behind the evaluation that lets it go walks"), FRL5SharedRigsTestSeam::GetNumWalks(*Rigs), Walks + 1u);
	TestFalse(TEXT("and ends the residency and its rig"), Replaced.IsValid());
	return true;
}

// A rig nobody took, no LOD of it in use and the node that asked it alive, rests: the node reported LOD 0 of a whole image
// and is past its threshold at the take, where its bind takes no rig. Behind the visit that finds no LOD in use the frame
// ends settle and 16 more walk nothing and visit nothing, the rig kept. The frame end past an eviction delay behind that
// visit visits it once and keeps it; the node's end, its component living, lists the residency, and the frame end behind
// it evicts the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARigNobodyTookRestsWhileItsAskerLives,
	"RigLogic5.RL5.AnimNode.ARigNobodyTookWithNoLODInUseRestsWhileTheNodeThatAskedItLivesAndGoesAtTheFrameEndBehindItsEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARigNobodyTookRestsWhileItsAskerLives::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	FMeshOfTheAuthoredRig Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("an image of the authored rig"), Authored.Image.IsValid()) || !Fixture.Build(*this))
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestTrue(TEXT("the asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("its residency, no rig standing"), Residency.IsValid() && !Residency->GetRig().Rig.IsValid()))
	{
		return false;
	}
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Asset.Get();
	const double Now = FApp::GetCurrentTime();
	FAskerPastItsThreshold Asker;
	if (!Asker.Start(*this, Fixture, *Rigs, *Residency, Now))
	{
		return false;
	}
	// A frame end behind each task the report's first use launches, until a take makes the rig: a take may launch another.
	for (int32 Frame = 0; Frame < 8 && !Residency->GetRig().Rig.IsValid(); ++Frame)
	{
		Residency->WaitForTask();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	// A take hands what its task's result held besides the rig to the release, on a worker: read behind it.
	FRL5Residency::WaitForReleases();
	const bool bMade = TestTrue(TEXT("premise: the asker's report makes the rig within eight frame ends"), Residency->GetRig().Rig.IsValid());
	const bool bHeldByNobody = TestFalse(TEXT("premise: the rig is held by nobody"), Residency->IsRigHeld());
	const bool bTakenByNobody = TestFalse(TEXT("premise: the rig is taken by nobody"), FRL5SharedRigsTestSeam::IsRigTaken(*Residency));
	if (!bMade || !bHeldByNobody || !bTakenByNobody)
	{
		AddInfo(FString::Printf(TEXT("premise: task in flight %d, complete %d, fetch %d"), Residency->HasTaskInFlight() ? 1 : 0, Residency->IsTaskComplete() ? 1 : 0,
			static_cast<int32>(Residency->GetRig().Fetch)));
		return false;
	}
	const double PastTheDelay = Now + 3.0;
	const bool bSettled = SettleFrameEnds(*Rigs, PastTheDelay);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const uint32 Advances = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances;
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheDelay);
	}
	TestTrue(TEXT("past the delay no LOD is in use, the frame ends settle and 16 more walk nothing and visit nothing, the rig kept"),
		bSettled && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE && FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks
		&& FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits && Residency->GetRig().Rig.IsValid());

	const double PastTheBackstop = PastTheDelay + 2.5;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheBackstop);
	TestTrue(TEXT("the frame end past an eviction delay behind the visit visits it once and keeps the rig, the node that asked it living"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances + 1u && Residency->GetRig().Rig.IsValid());
	const TWeakPtr<FRL5SharedRig> Kept = Residency->GetRig().Rig;
	Asker.Node.Reset();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheBackstop);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the node's end lists the residency: the frame end behind it visits it once and evicts the rig, the node's component living"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances + 2u && !Residency->GetRig().Rig.IsValid() && !Kept.IsValid()
		&& Fixture.Component.IsValid());
	return true;
}

// A rig nobody has taken yet is kept while the node that asked it lives, at an eviction delay of 2, 0 and -1: the node
// reported LOD 0 of a streamed image and is past its threshold at the take, where its bind takes no rig; the rig arriving
// behind one fetch, a garbage collection behind the take, keeps it past the delay, and a caller asking it then is handed
// that rig with no other fetch. Its twin, the node destroyed ahead of the take, has the rig evicted at the first frame's
// end past the delay while the node's component lives, the image holding its inline units alone at the frame's end behind
// it: a node's end ends its claim.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARigNobodyTookIsKeptWhileItsAskerLives,
	"RigLogic5.RL5.AnimNode.ARigNobodyHasTakenIsKeptThroughACollectionWhileTheNodeThatAskedItLivesAndGoesPastTheDelayBehindItsEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARigNobodyTookIsKeptWhileItsAskerLives::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	for (const int32 Delay : {2, 0, -1})
	{
		for (const bool bDestroyed : {false, true})
		{
			const FString What = FString::Printf(TEXT("delay %d, %s"), Delay, bDestroyed ? TEXT("the node destroyed ahead of the take") : TEXT("a collection behind the take"));
			FMeshOfTheAuthoredRig Fixture;
			if (!Fixture.Build(*this))
			{
				return false;
			}
			const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
			FHeldByteSource* Held = nullptr;
			const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
			const TSharedPtr<FRL5Residency> Residency = Streamed.IsValid() ? Rigs->GetResidency(*Streamed) : nullptr;
			if (!TestTrue(*FString::Printf(TEXT("%s: a streamed asset and its residency"), *What), Residency.IsValid()))
			{
				return false;
			}
			Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Streamed.Get();
			const FSetByCode EvictionDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), Delay);
			const double Now = FApp::GetCurrentTime();
			const double PastTheDelay = Now + FMath::Max(Delay, 0) + 1.0;

			FAskerPastItsThreshold Asker;
			if (!Asker.Start(*this, Fixture, *Rigs, *Residency, Now))
			{
				return false;
			}
			const bool bIssued = TestTrue(*FString::Printf(TEXT("%s: the frame's end behind the report issues one fetch, its reads held"), *What), Held->NumFlushes == 1 && Held->NumHeld() > 0);
			Held->Release([](int32) { return EStatus::Done; });
			if (bDestroyed)
			{
				Asker.Node.Reset();
			}
			// A frame end behind each task the first use launches, until a take makes the rig: a take may launch another.
			for (int32 Frame = 0; Frame < 8 && !Residency->GetRig().Rig.IsValid(); ++Frame)
			{
				Residency->WaitForTask();
				FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
			}
			// A take hands what its task's result held besides the rig to the release, on a worker: read behind it.
			FRL5Residency::WaitForReleases();
			const bool bArrived = TestTrue(*FString::Printf(TEXT("%s: the rig arrives"), *What), Residency->GetRig().Rig.IsValid());
			const bool bHeldByNobody = TestFalse(*FString::Printf(TEXT("%s: the rig is held by nobody"), *What), Residency->IsRigHeld());
			const bool bTakenByNobody = TestFalse(*FString::Printf(TEXT("%s: the rig is taken by nobody"), *What), FRL5SharedRigsTestSeam::IsRigTaken(*Residency));
			if (!bIssued || !bArrived || !bHeldByNobody || !bTakenByNobody)
			{
				return false;
			}
			if (bDestroyed)
			{
				FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheDelay);
				TestTrue(*FString::Printf(TEXT("%s: the first frame's end past the delay evicts the rig, the node's component living"), *What),
					!Residency->GetRig().Rig.IsValid() && Fixture.Component.IsValid());
				// The eviction returns ahead of the take of the unload the rig's take launched: the frame end behind takes it.
				Residency->WaitForTask();
				FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheDelay);
				TestTrue(*FString::Printf(TEXT("%s: the frame's end behind it takes the unload, the image holding its inline units alone"), *What),
					!Residency->HasTaskInFlight() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()));
				continue;
			}
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheDelay);
			const TSharedPtr<FRL5SharedRig> Kept = Residency->GetRig().Rig;
			TestTrue(*FString::Printf(TEXT("%s: the frame's end past the delay keeps the rig nobody took, the node that asked it living"), *What), Kept.IsValid());
			TestTrue(*FString::Printf(TEXT("%s: a caller asking it then is handed that rig"), *What), Kept.IsValid() && FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Streamed).Rig == Kept);
			TestEqual(*FString::Printf(TEXT("%s: fetches issued"), *What), Held->NumFlushes, 1);
		}
	}
	return true;
}

// A whole image's rig of two LODs under WhenUnused, mesh LOD 1 in use, rests: no retire is due where the image is not
// streamed, so behind the frame ends that make the rig they settle and 16 more walk nothing and visit nothing, the LOD in
// use and the rig standing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAWholeImagesRigAtACoarserLODRests,
	"RigLogic5.RL5.AnimNode.AWholeImagesRigInUseAtALODCoarserThanItsFirstUnderWhenUnusedRests",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAWholeImagesRigAtACoarserLODRests::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("an image of the authored rig"), Authored.Image.IsValid()))
	{
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<USkeletalMeshComponent> Asker(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestTrue(TEXT("the asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("its residency, of a whole image, evicting WhenUnused"), Residency.IsValid() && !Residency->GetImage()->IsStreamed()
		&& FRL5SharedRigsTestSeam::GetEviction(*Residency) == EDNA3EvictionPolicy::WhenUnused))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	Residency->KeepAlive(FRL5MeshLOD{1}, Asker.Get());
	for (int32 Frame = 0; Frame < 8 && !Residency->GetRig().Rig.IsValid(); ++Frame)
	{
		Residency->WaitForTask();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	FRL5Residency::WaitForReleases();
	const TWeakPtr<FRL5SharedRig> Made = Residency->GetRig().Rig;
	const TSharedPtr<FRL5SharedRig> Pinned = Made.Pin();
	const bool bFromLOD0Of2 = Pinned.IsValid() && Pinned->GetFirstLOD().Value == 0u && Pinned->GetRigLogic().GetLibraryRig().lods().length() == 2u
		&& Pinned->GetLODLimit().EvaluatedLODOf(1u) == 1u;
	if (!TestTrue(TEXT("premise: the report of mesh LOD 1 makes the rig whole, from rig LOD 0 of 2, mesh LOD 1 evaluated at rig LOD 1"), bFromLOD0Of2))
	{
		return false;
	}
	const bool bSettled = SettleFrameEnds(*Rigs, Now);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestTrue(TEXT("mesh LOD 1 in use, coarser than the rig's first: the frame ends settle and 16 more walk nothing and visit nothing, the rig standing"),
		bSettled && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 1 && FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks
		&& FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits && Made.IsValid() && Residency->GetRig().Rig == Pinned);
	return true;
}

// A collected asset's residency pending release, its rig held by the copy of a node whose bind found no asset and so
// lists its bound node in no residency, rests; the node's evaluation lets the rig go, and the frame end behind it walks and
// ends the residency and its rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeACollectedAssetsHeldResidencyGoesBehindTheLetGo,
	"RigLogic5.RL5.AnimNode.ACollectedAssetsResidencyWhoseRigANodeListedInNoResidencyHoldsGoesAtTheFrameEndBehindTheLetGo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeACollectedAssetsHeldResidencyGoesBehindTheLetGo::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	const TWeakPtr<FRL5SharedRig> Held = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("premise: the node is bound and holds the rig"), Node.IsBound() && Residency->IsRigHeld() && Held.IsValid()))
	{
		return false;
	}
	// The residency is the subsystem's alone from here on.
	Residency.Reset();
	const TWeakObjectPtr<UDNA3Asset> Collected(Fixture.Asset.Get());
	Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = nullptr;
	Fixture.Asset.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	const double Now = FApp::GetCurrentTime();
	const bool bSettled = SettleFrameEnds(*Rigs, Now);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	FRL5Residency::WaitForReleases();
	if (!TestTrue(TEXT("premise: the asset collected, the node bound to no rig, the frame ends settle, the rig held by the node's copy"),
		!Collected.IsValid() && !Node.IsBound() && bSettled && Held.IsValid()))
	{
		return false;
	}
	Fixture.Evaluate(Node);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the frame end behind the evaluation that lets it go walks and ends the residency and its rig"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks + 1u && !Held.IsValid());
	return true;
}

// A residency pending release whose rig a caller's own reference holds, which no bound node lists, rests behind the walk
// that queued it, its eviction delay's expiry listed there. The let-go pushes nothing: a frame end ahead of the expiry
// walks nothing; the one past it, with no other expiry due and nothing listed, walks and ends the residency and its
// rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAPendingReleaseHeldByNoNodeEndsAtItsExpiry,
	"RigLogic5.RL5.AnimNode.AResidencyPendingReleaseWhoseRigNoNodeHoldsEndsAtTheFrameEndPastItsEvictionDelayWithNothingElseDue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAPendingReleaseHeldByNoNodeEndsAtItsExpiry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const FAuthoredRig Another = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid())
		|| !TestTrue(TEXT("a second image of the rig stands"), Another.Image.IsValid()))
	{
		return false;
	}
	TSharedPtr<FRL5SharedRig> Holder = Residency->GetRig().Rig;
	const TWeakPtr<FRL5SharedRig> Held = Holder;
	const TWeakPtr<FRL5Residency> Released = Residency;
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	// A walk pushes every expiry one eviction delay behind it at most: the frame ends at Start, Start + 1 and
	// Start + delay + 0.5 leave the pending release's, at Start + 1 + delay, the one expiry due at the last frame end.
	const double Start = FApp::GetCurrentTime() + 50.0;
	const bool bSettledAhead = SettleFrameEnds(*Rigs, Start);
	FDNA3AssetTestSeam::HandOut(*Fixture.Asset, Another.Image.ToSharedRef());
	const TSharedPtr<FRL5Residency> OfAnother = Rigs->GetResidency(*Fixture.Asset);
	Residency.Reset();
	const bool bSettled = SettleFrameEnds(*Rigs, Start + 1.0);
	const bool bSettledPastTheOthers = SettleFrameEnds(*Rigs, Start + DelaySeconds + 0.5);
	if (!TestTrue(TEXT("premise: a delay of 2, the rig held by the holder, the residency pending release behind the image handed out, the frame ends settle"),
		DelaySeconds > 1.0 && Holder.IsValid() && OfAnother.IsValid() && Released.IsValid() && OfAnother != Released.Pin() && bSettledAhead && bSettled
		&& bSettledPastTheOthers))
	{
		return false;
	}
	Holder.Reset();
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + DelaySeconds + 0.75);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the let-go pushes nothing: the frame end ahead of the expiry walks nothing, the residency and its rig stand"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks && Released.IsValid() && Held.IsValid());
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 1.0 + DelaySeconds + 0.25);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the frame end past the expiry, nothing else due, walks once and ends the residency and its rig"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks + 1u && !Released.IsValid() && !Held.IsValid());
	return true;
}

// An evaluation outside a tick, on the game thread, between a rebind asked and the frame end that binds it evaluates the
// outcome the node holds, whole: the pose and instance of the evaluation ahead of the ask, nothing applied. The one
// behind the frame end applies the new outcome once, whole: its pose, record and instance are those of a twin node on
// the same component that saw no evaluation between. The node's Evaluate_AnyThread is called directly: it pins the
// outcome's hand-off through Generation.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnOffTickEvaluationEvaluatesAWholeOutcome,
	"RigLogic5.RL5.AnimNode.AnEvaluationOutsideATickAheadOfOrBehindAFrameEndsBindEvaluatesTheOldOrTheNewOutcomeWhole",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnOffTickEvaluationEvaluatesAWholeOutcome::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Evaluated;
	FAnimNode_RL5 Twin;
	Fixture.Start(Evaluated, Source);
	Fixture.Start(Twin, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> Ahead = Fixture.Evaluate(Evaluated);
	Fixture.Evaluate(Twin);
	const FRL5RigInstance* const InstanceAhead = FRL5SharedRigsTestSeam::GetRigInstance(Evaluated);
	const uint32 AppliedAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Evaluated).NumApplies;
	const uint32 TwinAppliedAhead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Twin).NumApplies;
	if (!TestTrue(TEXT("premise: both nodes are bound and evaluate the rig"), Evaluated.IsBound() && Twin.IsBound() && InstanceAhead != nullptr))
	{
		return false;
	}

	// The mesh cleared, its CacheBones asking each node's rebind: the frame end binds both to no mesh.
	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	Fixture.Component->SetSkinnedAssetAndUpdate(nullptr, true);
	Evaluated.CacheBones_AnyThread(CacheBones);
	Twin.CacheBones_AnyThread(CacheBones);
	const TArray<FTransform> Between = Fixture.Evaluate(Evaluated);
	TestTrue(TEXT("the evaluation between the ask and the frame end evaluates the outcome held, whole: its pose and instance, nothing applied"),
		SameBits(Between, Ahead) && FRL5SharedRigsTestSeam::GetRigInstance(Evaluated) == InstanceAhead && FRL5SharedRigsTestSeam::GetEvaluationRecord(Evaluated).NumApplies == AppliedAhead);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> Behind = Fixture.Evaluate(Evaluated);
	const TArray<FTransform> TwinBehind = Fixture.Evaluate(Twin);
	TestTrue(TEXT("the evaluation behind the frame end applies the new outcome once, whole, as the twin's does"),
		SameBits(Behind, TwinBehind) && SameBits(Behind, Source.Pose) && !Evaluated.IsBound()
		&& FRL5SharedRigsTestSeam::GetRigInstance(Evaluated) == nullptr && FRL5SharedRigsTestSeam::GetRigInstance(Twin) == nullptr
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Evaluated).NumApplies == AppliedAhead + 1u
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Twin).NumApplies == TwinAppliedAhead + 1u);
	return true;
}

// A node destroyed off the game thread between its rebind asked and the frame end leaves the survivor on its component
// as the twin history without it does: the frame end binds the survivor alone, and the survivor's pose, binds and applies
// are the twin's, bit for bit; the destroyed node's bound node is dropped unbound.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeDestroyedOffTheGameThreadLeavesTheSurvivorAsItsTwin,
	"RigLogic5.RL5.AnimNode.ANodeDestroyedOffTheGameThreadAheadOfTheFrameEndLeavesTheSurvivorAsTheHistoryWithoutIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeDestroyedOffTheGameThreadLeavesTheSurvivorAsItsTwin::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	struct FHistory
	{
		bool bBuilt = false;
		TArray<FTransform> Pose;
		uint32 NumBinds = 0;
		uint32 NumApplies = 0;
		uint32 NumFrameEndBinds = 0;
		// The references to the rig behind the releases: a destroyed bound node's outcome left standing holds one more.
		int32 NumRigReferences = 0;
	};
	const auto Run = [this, Rigs](bool bWithDestroyed)
	{
		FHistory History;
		FMemMark MemMark(FMemStack::Get());
		FMeshOfTheAuthoredRig Fixture;
		if (!Fixture.Build(*this))
		{
			return History;
		}
		FPoseAndCurves Source;
		Source.Pose = Fixture.ReferencePose();
		FAnimNode_RL5 Survivor;
		TUniquePtr<FAnimNode_RL5> Destroyed;
		Fixture.Start(Survivor, Source);
		if (bWithDestroyed)
		{
			Destroyed = MakeUnique<FAnimNode_RL5>();
			Fixture.Start(*Destroyed, Source);
		}
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		Fixture.Evaluate(Survivor);
		// The record's type is the node's private binding's: named through the seam alone.
		const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Survivor);
		const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
		Survivor.CacheBones_AnyThread(CacheBones);
		if (Destroyed.IsValid())
		{
			Destroyed->CacheBones_AnyThread(CacheBones);
			Async(EAsyncExecution::Thread, [&Destroyed]() { Destroyed.Reset(); }).Wait();
		}
		const uint32 FrameEndBindsAhead = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		History.NumFrameEndBinds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs) - FrameEndBindsAhead;
		History.Pose = Fixture.Evaluate(Survivor);
		FRL5Residency::WaitForReleases();
		const auto Behind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Survivor);
		History.NumBinds = Behind.NumBinds - Ahead.NumBinds;
		History.NumApplies = Behind.NumApplies - Ahead.NumApplies;
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Fixture.Asset);
		const TSharedPtr<FRL5SharedRig> Rig = Residency.IsValid() ? Residency->GetRig().Rig : TSharedPtr<FRL5SharedRig>();
		History.NumRigReferences = Rig.IsValid() ? Rig.GetSharedReferenceCount() : 0;
		History.bBuilt = Survivor.IsBound() && Rig.IsValid();
		return History;
	};
	const FHistory WithDestroyed = Run(true);
	const FHistory Without = Run(false);
	if (!TestTrue(TEXT("both histories are built, the survivor bound"), WithDestroyed.bBuilt && Without.bBuilt))
	{
		return false;
	}
	TestEqual(TEXT("the frame end binds the survivor alone"), WithDestroyed.NumFrameEndBinds, 1u);
	TestEqual(TEXT("the frame end's binds are the twin's"), WithDestroyed.NumFrameEndBinds, Without.NumFrameEndBinds);
	TestTrue(TEXT("the survivor's pose, binds and applies are the twin's"),
		SameBits(WithDestroyed.Pose, Without.Pose) && WithDestroyed.NumBinds == Without.NumBinds && WithDestroyed.NumApplies == Without.NumApplies);
	TestEqual(TEXT("the destroyed node's bound node holds no reference to the rig: the references are the twin's"), WithDestroyed.NumRigReferences, Without.NumRigReferences);
	return true;
}

// Two frame end binds, each applied by the evaluation behind it: the first, a pass-through, drops the instance and lets
// its holder go through the release; the evaluation behind the second makes the instance again. Twin histories: the mesh
// cleared and set back, each behind a frame end's bind and an evaluation; against one bind asked and one evaluation,
// which keeps its instance; and the same two binds with no evaluation between, which one evaluation applies once, the
// instance kept. The rig's release counts and the poses are the twin's, bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTwoBindsTwoApplies,
	"RigLogic5.RL5.AnimNode.TwoBindsEachAppliedByTheEvaluationBehindItEndAsTheTwinWithOneBind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTwoBindsTwoApplies::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 TwoBinds;
	FAnimNode_RL5 OneBind;
	FAnimNode_RL5 Unapplied;
	Fixture.Start(TwoBinds, Source);
	Fixture.Start(OneBind, Source);
	Fixture.Start(Unapplied, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(TwoBinds);
	Fixture.Evaluate(OneBind);
	Fixture.Evaluate(Unapplied);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	const TSharedPtr<FRL5SharedRig> Rig = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("premise: the three nodes bound on the residency's rig"), Rig.IsValid() && TwoBinds.IsBound() && OneBind.IsBound() && Unapplied.IsBound()))
	{
		return false;
	}
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Before = *FRL5SharedRigsTestSeam::GetTestRecord(*Rig);
	const auto AheadOfTwoBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(TwoBinds);
	const auto AheadOfOneBind = FRL5SharedRigsTestSeam::GetEvaluationRecord(OneBind);
	const auto AheadOfUnapplied = FRL5SharedRigsTestSeam::GetEvaluationRecord(Unapplied);

	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	Fixture.Component->SetSkinnedAssetAndUpdate(nullptr, true);
	TwoBinds.CacheBones_AnyThread(CacheBones);
	Unapplied.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(TwoBinds);
	TestTrue(TEXT("the evaluation behind the first bind applies it: the node passes the source pose through and holds no instance"),
		!TwoBinds.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(TwoBinds) == nullptr);
	Fixture.Component->SetSkinnedAssetAndUpdate(Fixture.Mesh.Get(), true);
	TwoBinds.CacheBones_AnyThread(CacheBones);
	Unapplied.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	OneBind.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> TwoBindsPose = Fixture.Evaluate(TwoBinds);
	const TArray<FTransform> OneBindPose = Fixture.Evaluate(OneBind);
	const TArray<FTransform> UnappliedPose = Fixture.Evaluate(Unapplied);
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts After = *FRL5SharedRigsTestSeam::GetTestRecord(*Rig);
	const auto OfTwoBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(TwoBinds);
	const auto OfOneBind = FRL5SharedRigsTestSeam::GetEvaluationRecord(OneBind);
	const auto OfUnapplied = FRL5SharedRigsTestSeam::GetEvaluationRecord(Unapplied);
	TestTrue(TEXT("all bound, each bind applied once: the two-bind node's instance made again, the one-bind node's kept"),
		TwoBinds.IsBound() && OneBind.IsBound() && OfTwoBinds.NumApplies == AheadOfTwoBinds.NumApplies + 2u && OfOneBind.NumApplies == AheadOfOneBind.NumApplies + 1u
		&& OfTwoBinds.NumCreates == AheadOfTwoBinds.NumCreates + 1u && OfOneBind.NumCreates == AheadOfOneBind.NumCreates);
	// The pass-through bind it never applied goes with the bind behind it: one apply finds the outcome its copy holds.
	TestTrue(TEXT("two binds ahead of one evaluation: one apply, the instance kept, as the one-bind node"),
		Unapplied.IsBound() && OfUnapplied.NumApplies == AheadOfUnapplied.NumApplies + 1u && OfUnapplied.NumCreates == AheadOfUnapplied.NumCreates);
	TestTrue(TEXT("the rig's release counts are the twin's: the first bind's holder let go of, nothing destroyed"),
		After.NumMappingsDestroyed == Before.NumMappingsDestroyed && After.NumRigNamesDestroyed == Before.NumRigNamesDestroyed);
	TestTrue(TEXT("each pose is the others', bit for bit, and not the source pose"),
		SameBits(TwoBindsPose, OneBindPose) && SameBits(UnappliedPose, OneBindPose) && !SameBits(TwoBindsPose, Fixture.ReferencePose()));
	return true;
}

// A node whose mesh named no asset at its initialization, bound twice ahead of its first evaluation, to the rig of one
// asset and then to the distinct rig of another the mesh names behind it: the evaluation applies the last bind once and
// makes one instance, of the second rig; nothing holds the first rig but its residency; the pose is bit for bit the twin's,
// a node initialized on the second asset and evaluated once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTwoRigsBoundAheadOfTheFirstEvaluation,
	"RigLogic5.RL5.AnimNode.TheFirstEvaluationBehindBindsToTwoDistinctRigsAppliesTheLastOnceAndEvaluatesAsTheTwinOnItsRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTwoRigsBoundAheadOfTheFirstEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const FAuthoredRig SecondImage = AuthorRig(*this, 1u);
	const TStrongObjectPtr<UDNA3Asset> Second(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestTrue(TEXT("the second asset takes an image of its own"), SecondImage.Image.IsValid() && Second->Import(SecondImage.Image.ToSharedRef())))
	{
		return false;
	}
	UE::RL5Module::Tests::TakeRigAhead(*this, *Second, *Fixture.Mesh);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> OfTheFirst = Rigs->GetResidency(*Fixture.Asset);
	const TSharedPtr<FRL5Residency> OfSecond = Rigs->GetResidency(*Second);
	if (!TestTrue(TEXT("premise: two residencies, each with its rig"), OfTheFirst.IsValid() && OfSecond.IsValid() && OfTheFirst != OfSecond
		&& OfTheFirst->GetRig().Rig.IsValid() && OfSecond->GetRig().Rig.IsValid() && OfTheFirst->GetRig().Rig != OfSecond->GetRig().Rig))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's user data"), UserData))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 TwoRigs;
	UserData->DNA3Asset = nullptr;
	Fixture.Start(TwoRigs, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("premise: on a mesh naming no asset the node holds no rig"), !TwoRigs.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(TwoRigs) == nullptr))
	{
		return false;
	}
	const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(TwoRigs);
	UserData->DNA3Asset = Fixture.Asset.Get();
	FRL5SharedRigsTestSeam::MarkRebindDue(TwoRigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const bool bBoundToTheFirst = TwoRigs.IsBound() && OfTheFirst->IsRigHeld();
	UserData->DNA3Asset = Second.Get();
	FRL5SharedRigsTestSeam::MarkRebindDue(TwoRigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> TwoRigsPose = Fixture.Evaluate(TwoRigs);
	const auto Behind = FRL5SharedRigsTestSeam::GetEvaluationRecord(TwoRigs);
	const FRL5RigInstance* Instance = FRL5SharedRigsTestSeam::GetRigInstance(TwoRigs);
	if (!TestNotNull(TEXT("the evaluation makes the node's instance"), Instance))
	{
		return false;
	}
	TestTrue(TEXT("two binds, the first holding the first rig, one apply and one instance made"), bBoundToTheFirst && TwoRigs.IsBound() && Behind.NumBinds == Ahead.NumBinds + 2u
		&& Behind.NumApplies == Ahead.NumApplies + 1u && Behind.NumCreates == Ahead.NumCreates + 1u);
	TestTrue(TEXT("the instance is of the second rig"), &Instance->GetRigLogic() == &OfSecond->GetRig().Rig->GetRigLogic());
	TestTrue(TEXT("nothing holds the first rig but its residency; the node holds the second"), !OfTheFirst->IsRigHeld() && OfSecond->IsRigHeld());
	FAnimNode_RL5 Twin;
	Fixture.Start(Twin, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const TArray<FTransform> TwinPose = Fixture.Evaluate(Twin);
	TestTrue(TEXT("the pose is the twin's on the second rig, bit for bit, and not the source pose"), Twin.IsBound() && SameBits(TwoRigsPose, TwinPose)
		&& !SameBits(TwoRigsPose, Fixture.ReferencePose()));
	return true;
}

// A bound node pushed from two threads at once is drained once, at the frame end behind the pushes, which binds it ahead of
// its walk and visits its residency once, the one its bind's report listed among them; the frame end behind it drains and
// visits nothing; one pushed behind a drain is drained at the next frame end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeABoundNodeIsDrainedOnceAPush,
	"RigLogic5.RL5.AnimNode.ABoundNodePushedFromTwoThreadsAtOnceIsDrainedOnceAndOnePushedBehindTheDrainIsNotLost",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeABoundNodeIsDrainedOnceAPush::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Node);
	if (!TestTrue(TEXT("premise: the node is bound, the frame ends settle"), Node.IsBound() && SettleFrameEnds(*Rigs, Start)))
	{
		return false;
	}
	const uint32 Drained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
	TFuture<bool> First = Async(EAsyncExecution::ThreadPool, [&Node]() { return FRL5SharedRigsTestSeam::MarkRebindDue(Node); });
	TFuture<bool> Second = Async(EAsyncExecution::ThreadPool, [&Node]() { return FRL5SharedRigsTestSeam::MarkRebindDue(Node); });
	const bool bFirst = First.Get();
	const bool bSecond = Second.Get();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	TestTrue(TEXT("two pushes at once: drained once, bound once ahead of the walk, its residency visited once, none left asked"),
		bFirst && bSecond && FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs) == Drained + 1u && FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 1u
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds == Binds + 1u && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	TestTrue(TEXT("the frame end behind it drains and visits nothing: the walk behind the bind visited what its report listed"),
		FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs) == Drained + 1u && FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 1u);
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	TestEqual(TEXT("one pushed behind the drain is drained at the next frame end"), FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs), Drained + 2u);
	return true;
}

// Two heads on two residencies, their stamps a second apart and the first a second behind Start, at which each fixture's
// take of the rig ahead reported LOD 0 with no node: steady frame ends visit no residency; the frame end past that report's
// eviction delay visits both, their heads' LODs in use; the frame end past the first head's eviction delay visits its
// residency alone, its LOD out of use, the other's in use.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAFrameEndVisitsTheExpiredAlone,
	"RigLogic5.RL5.AnimNode.SteadyFrameEndsVisitNoResidencyAndAnExpiryVisitsItsOwnAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAFrameEndVisitsTheExpiredAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Stopped;
	FMeshOfTheAuthoredRig Later;
	if (!Stopped.Build(*this) || !Later.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> OfStopped = Rigs != nullptr ? Rigs->GetResidency(*Stopped.Asset) : nullptr;
	const TSharedPtr<FRL5Residency> OfLater = Rigs != nullptr ? Rigs->GetResidency(*Later.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("two residencies"), OfStopped.IsValid() && OfLater.IsValid() && OfStopped != OfLater))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	Source.Pose = Stopped.ReferencePose();
	FPoseAndCurves LaterSource;
	LaterSource.Pose = Later.ReferencePose();
	FAnimNode_RL5 StoppedNode;
	FAnimNode_RL5 LaterNode;
	Stopped.Component->bRecentlyRendered = true;
	Later.Component->bRecentlyRendered = true;
	{
		const FSetCurrentTime First(Start + 1.0);
		Stopped.Start(StoppedNode, Source);
	}
	{
		const FSetCurrentTime Second(Start + 2.0);
		Later.Start(LaterNode, LaterSource);
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	const bool bSettled = SettleFrameEnds(*Rigs, Start);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("premise: both bound, both LODs in use, the frame ends settle"), StoppedNode.IsBound() && LaterNode.IsBound() && bSettled && SettleFrameEnds(*Rigs, Start)
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfStopped) == 0 && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfLater) == 0))
	{
		return false;
	}
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 0.1 * static_cast<double>(Frame));
	}
	TestEqual(TEXT("sixteen steady frame ends visit no residency"), FRL5SharedRigsTestSeam::GetNumVisits(*Rigs), Visits);
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + DelaySeconds + 0.05);
	TestTrue(TEXT("the frame end past the takes' reports visits both residencies, both LODs in use by their heads"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 2u && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfStopped) == 0
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfLater) == 0);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 1.0 + DelaySeconds + 0.05);
	TestTrue(TEXT("the frame end past the first head's eviction delay visits its residency alone: its LOD out of use, the other's in use"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 3u && FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfStopped) == INDEX_NONE
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(*OfLater) == 0);
	return true;
}

// Two heads on two residencies at one time: one bound and at rest, the other's first use launched, its fetch's reads
// held. Each of 16 frame ends visits one residency, the launching one, which the walk lists again while its task is out;
// the reads landed, the first use is taken, and the frame ends behind it visit none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAFirstUseOutIsTheOneResidencyVisited,
	"RigLogic5.RL5.AnimNode.WhileOneFirstUseIsOutEachFrameEndVisitsItsResidencyAloneAndNotAResidencyAtRest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAFirstUseOutIsTheOneResidencyVisited::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig AtRest;
	FMeshOfTheAuthoredRig Launching;
	if (!AtRest.Build(*this) || !Launching.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Launching.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Launching.Rig.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Streamed.IsValid()))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the held source"), Held))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Launching.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the launching mesh's user data"), UserData))
	{
		return false;
	}
	UserData->DNA3Asset = Streamed.Get();
	const TSharedPtr<FRL5Residency> OfAtRest = Rigs->GetResidency(*AtRest.Asset);
	const TSharedPtr<FRL5Residency> OfLaunching = Rigs->GetResidency(*Streamed);
	if (!TestTrue(TEXT("two residencies"), OfAtRest.IsValid() && OfLaunching.IsValid() && OfAtRest != OfLaunching))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves AtRestSource;
	AtRestSource.Pose = AtRest.ReferencePose();
	FPoseAndCurves LaunchingSource;
	LaunchingSource.Pose = Launching.ReferencePose();
	FAnimNode_RL5 AtRestNode;
	FAnimNode_RL5 LaunchingNode;
	AtRest.Start(AtRestNode, AtRestSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	AtRest.Evaluate(AtRestNode);
	if (!TestTrue(TEXT("premise: the node at rest is bound, the frame ends settle"), AtRestNode.IsBound() && SettleFrameEnds(*Rigs, Start)))
	{
		return false;
	}
	const FAnimationUpdateContext Update(&Launching.Proxy, 0.5f);
	Launching.Start(LaunchingNode, LaunchingSource);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	LaunchingNode.Update_AnyThread(Update);
	EndFrames(*Streamed, Start);
	if (!TestTrue(TEXT("premise: the first use is out, its fetch's reads held, no rig made"), OfLaunching->HasFirstUseInFlight() && Held->NumFlushes == 1 && Held->NumHeld() > 0
		&& !OfLaunching->GetRig().Rig.IsValid()))
	{
		return false;
	}
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	}
	TestTrue(TEXT("16 frame ends while the first use is out visit one residency each"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 16u && OfLaunching->HasFirstUseInFlight());
	Held->Release([](int32) { return EStatus::Done; });
	EndFrames(*Streamed, Start);
	if (!TestTrue(TEXT("the reads landed, the first use is taken: the rig made, the frame ends settle"), OfLaunching->GetRig().Rig.IsValid() && !OfLaunching->HasTaskInFlight()
		&& SettleFrameEnds(*Rigs, Start)))
	{
		return false;
	}
	const uint32 Taken = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start);
	}
	TestEqual(TEXT("behind the take 16 frame ends visit no residency"), FRL5SharedRigsTestSeam::GetNumVisits(*Rigs), Taken);
	return true;
}

// A rig its node holds with no LOD in use - the node not updated past the eviction delay - rests: the frame ends behind
// its LOD going out of use visit nothing. The node letting go of it - the frame end's bind, its evaluation's apply -
// visits it at the next frame end; a reference a caller
// holds of its own keeps the rig, and dropped, which lists nothing, the rig goes at the first frame end an eviction delay
// behind the visit that found its LOD out of use, and not at the frame end behind the drop.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARigHeldWithNoLODInUseRests,
	"RigLogic5.RL5.AnimNode.ARigHeldWithNoLODInUseRestsUntilItsNodeLetsGoOrAnEvictionDelayPasses",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARigHeldWithNoLODInUseRests::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	FAnimNode_RL5 Node;
	if (!StartRendered(*this, Fixture, *Rigs, *Residency, Node, Source, Start))
	{
		return false;
	}
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const double OutOfUse = Start + DelaySeconds + 0.05;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse);
	TestTrue(TEXT("the frame end past the eviction delay visits the residency: no LOD in use, the rig held"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 1u && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE && Residency->IsRigHeld());
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse + 0.1 * static_cast<double>(Frame));
	}
	TestTrue(TEXT("sixteen frame ends behind it visit nothing, the rig held"), FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 1u && Residency->IsRigHeld());

	TSharedPtr<FRL5SharedRig> Held = Residency->GetRig().Rig;
	const FAnimationCacheBonesContext CacheBones(&Fixture.Proxy);
	Fixture.Component->SetSkinnedAssetAndUpdate(nullptr, true);
	Node.CacheBones_AnyThread(CacheBones);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	// The let-go the frame end bound is the node's to apply: its evaluation drops its own copy of the rig.
	Fixture.Evaluate(Node);
	const double LetGo = OutOfUse + 1.7;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, LetGo);
	TestTrue(TEXT("the node letting go visits the residency at the next frame end: the caller's reference keeps the rig"),
		!Node.IsBound() && FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 2u && Residency->GetRig().Rig.IsValid());
	Held.Reset();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, LetGo + 0.1);
	TestTrue(TEXT("the caller's reference dropped lists nothing: the frame end behind visits nothing, the rig stands"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 2u && Residency->GetRig().Rig.IsValid());
	// What the node's apply and the bind let go of goes through the release, on a worker.
	FRL5Residency::WaitForReleases();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse + DelaySeconds + 0.05);
	TestTrue(TEXT("the frame end past an eviction delay behind the visit that found no LOD in use visits it and the rig goes"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 3u && !Residency->GetRig().Rig.IsValid());
	return true;
}

// A rig its node holds with no LOD in use rests; the node destroyed on the game thread, holding the rig, has its residency
// visited at the next frame end, ahead of any eviction delay's expiry, and the rig, held by nothing, goes there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeDestroyedHoldingARigVisitsItsResidency,
	"RigLogic5.RL5.AnimNode.ANodeDestroyedHoldingARigWithNoLODInUseHasItsResidencyVisitedAtTheNextFrameEndWhereTheRigGoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeDestroyedHoldingARigVisitsItsResidency::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const TSharedPtr<FRL5Residency> Residency = Rigs != nullptr ? Rigs->GetResidency(*Fixture.Asset) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestTrue(TEXT("the asset has a residency"), Residency.IsValid()))
	{
		return false;
	}
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FPoseAndCurves Source;
	TUniquePtr<FAnimNode_RL5> Node = MakeUnique<FAnimNode_RL5>();
	if (!StartRendered(*this, Fixture, *Rigs, *Residency, *Node, Source, Start))
	{
		return false;
	}
	const double DelaySeconds = static_cast<double>(FRL5Residency::GetEvictionDelaySeconds());
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const double OutOfUse = Start + DelaySeconds + 0.05;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse + 0.1);
	if (!TestTrue(TEXT("premise: the frame end past the eviction delay visits the residency, no LOD in use, the rig held; the frame end behind it visits nothing"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 1u && FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE && Residency->IsRigHeld()))
	{
		return false;
	}
	const TWeakPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
	Node.Reset();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, OutOfUse + 1.7);
	TestTrue(TEXT("the node's destruction visits the residency at the next frame end, and the rig, held by nothing, goes"),
		FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits + 2u && !Residency->GetRig().Rig.IsValid());
	FRL5Residency::WaitForReleases();
	TestFalse(TEXT("the rig ends on the release's worker"), Rig.IsValid());
	return true;
}

// A node initialized under a streamed asset, reported no LOD and so given no rig, is listed in the asset's residency;
// destroyed on the game thread, it is listed there no more at once, with no frame end behind its end and no other bind
// under the asset.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeDestroyedHoldingNoRigIsListedNoMore,
	"RigLogic5.RL5.AnimNode.ANodeDestroyedOnTheGameThreadHoldingNoRigIsListedInItsResidencyNoMoreAtItsEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeDestroyedHoldingNoRigIsListedNoMore::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const TArray<uint8> Bytes(Fixture.Rig.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Streamed(MakeHeldAsset(Fixture.Rig.Image.ToSharedRef(), Bytes, Held));
	const TSharedPtr<FRL5Residency> Residency = Streamed.IsValid() ? Rigs->GetResidency(*Streamed) : nullptr;
	if (!TestTrue(TEXT("a streamed asset and its residency"), Residency.IsValid()) || !TestNotNull(TEXT("the held source"), Held))
	{
		return false;
	}
	UDNA3AssetUserData* UserData = Fixture.Mesh->GetAssetUserData<UDNA3AssetUserData>();
	if (!TestNotNull(TEXT("the mesh's user data"), UserData))
	{
		return false;
	}
	UserData->DNA3Asset = Streamed.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	TUniquePtr<FAnimNode_RL5> Node = MakeUnique<FAnimNode_RL5>();
	Fixture.Start(*Node, Source);
	if (!TestTrue(TEXT("premise: the initialization lists the node's bound node in the residency, no rig made, nothing fetched"),
		FRL5SharedRigsTestSeam::GetNumBoundNodes(*Residency) == 1 && !Node->IsBound() && !Residency->GetRig().Rig.IsValid() && Held->NumFlushes == 0))
	{
		return false;
	}
	Node.Reset();
	TestEqual(TEXT("the node's end on the game thread takes its bound node off the residency's list at once"), FRL5SharedRigsTestSeam::GetNumBoundNodes(*Residency), 0);
	return true;
}

// A missed fetch whose retry is switched off - a retry delay of 0 or -1 - rests while its node's updates keep its LOD in
// use: behind the frame ends that take the miss and bind the rebind it asks, 16 frame ends within the eviction delay visit
// the residency none and issue nothing. The delay raised to 1 while it rests is read at its next visit, the first frame end
// past the eviction delay behind the update its last visit found: the frame end ahead of it issues nothing, that one
// issues the fetch again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMissWhoseRetryIsSwitchedOffRests,
	"RigLogic5.RL5.AnimNode.AMissedFetchWhoseRetryIsSwitchedOffRestsWhileItsLODIsInUseAndReadsADelayRaisedAtItsNextVisit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMissWhoseRetryIsSwitchedOffRests::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	IConsoleVariable* RetryDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyRetryDelay"));
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the retry delay"), RetryDelay))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 2);
	for (const int32 Off : {0, -1})
	{
		const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
		const FSetByCode Retry(TEXT("a.RigLogic5.ResidencyRetryDelay"), Off);
		FMeshOfTheAuthoredRig Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		const double Start = FApp::GetCurrentTime();
		const FSetCurrentTime Time(Start);
		FMissedFetch Missed;
		if (!Missed.Start(*this, Fixture, *Rigs, Start))
		{
			return false;
		}
		FHeldByteSource* const Held = Missed.Held;
		const TSharedPtr<FRL5Residency>& Residency = Missed.Residency;
		FAnimNode_RL5& Node = Missed.Node;
		const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);
		const uint32 Advances = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances;
		for (int32 Frame = 1; Frame <= 16; ++Frame)
		{
			const double At = Start + 0.1 * static_cast<double>(Frame);
			const FSetCurrentTime Updated(At);
			Node.Update_AnyThread(Update);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		}
		TestTrue(*FString::Printf(TEXT("retry delay %d: 16 frame ends within the eviction delay, the node updated in each, visit the residency none and issue nothing"), Off),
			FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances && Held->NumFlushes == 1);

		RetryDelay->Set(1.0f, ECVF_SetByCode);
		{
			const FSetCurrentTime Updated(Start + 1.9);
			Node.Update_AnyThread(Update);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 1.9);
		}
		TestTrue(*FString::Printf(TEXT("retry delay %d raised to 1: the frame end ahead of the eviction delay's end visits it none and issues nothing"), Off),
			FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances && Held->NumFlushes == 1);
		{
			const FSetCurrentTime Updated(Start + 2.05);
			Node.Update_AnyThread(Update);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 2.05);
		}
		TestTrue(*FString::Printf(TEXT("retry delay %d raised to 1: the frame end past the eviction delay visits it once, its LOD in use, and issues the fetch again"), Off),
			FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances + 1u && Held->NumFlushes == 2 && Held->NumHeld() > 0);
		// No read is left unanswered: the retry misses again, which logs nothing more, and the residency rests.
		Held->Release([](int32) { return EStatus::Failed; });
	}
	return true;
}

// A missed fetch under a retry delay of 1, its node's updates keeping its LOD in use within the eviction delay of 2:
// the frame ends at 0.1 to 0.9 seconds behind the miss visit the residency none and issue nothing; the first frame end
// past the retry delay visits it once and issues the fetch again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMissIsVisitedAtItsRetry,
	"RigLogic5.RL5.AnimNode.AMissedFetchIsVisitedAtTheFirstFrameEndPastItsRetryDelayAndAtNoneAhead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMissIsVisitedAtItsRetry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;
	using EStatus = n2io::ReadResult::Status;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	const FSetByCode Retry(TEXT("a.RigLogic5.ResidencyRetryDelay"), 1);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FMissedFetch Missed;
	if (!Missed.Start(*this, Fixture, *Rigs, Start))
	{
		return false;
	}
	FHeldByteSource* const Held = Missed.Held;
	const TSharedPtr<FRL5Residency>& Residency = Missed.Residency;
	FAnimNode_RL5& Node = Missed.Node;
	const FAnimationUpdateContext Update(&Fixture.Proxy, 0.5f);
	// Settled at the miss's time: a frame end reading the retry delay changed since the last walk lists the waiting retry.
	if (!TestTrue(TEXT("premise: the frame ends at the miss's time settle"), SettleFrameEnds(*Rigs, Start)))
	{
		return false;
	}
	const uint32 Advances = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances;
	for (int32 Frame = 1; Frame <= 9; ++Frame)
	{
		const double At = Start + 0.1 * static_cast<double>(Frame);
		const FSetCurrentTime Updated(At);
		Node.Update_AnyThread(Update);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
	}
	TestTrue(TEXT("the frame ends within the retry delay behind the miss, the node updated in each, visit the residency none and issue nothing"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances && Held->NumFlushes == 1);
	{
		const FSetCurrentTime Updated(Start + 1.05);
		Node.Update_AnyThread(Update);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 1.05);
	}
	TestTrue(TEXT("the first frame end past the retry delay visits it once, its LOD in use, and issues the fetch again"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances + 1u && Held->NumFlushes == 2 && Held->NumHeld() > 0
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == 0);
	// No read is left unanswered: the retry misses again, which logs nothing more.
	Held->Release([](int32) { return EStatus::Failed; });
	return true;
}

// A missed first use whose node stops ahead of its retry, under an eviction delay of 2 and a retry delay of 5: the frame
// ends to 3 seconds behind the miss find its LOD out of use and take the unload behind it, the miss standing with nothing
// to fetch again. The first frame end past the retry delay visits the residency at most once, at the deadline listed while
// the LOD was in use; the 16 behind it visit it none and issue nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAMissWhoseNodeStoppedListsNoRetry,
	"RigLogic5.RL5.AnimNode.AMissedFetchWhoseNodeStopsAheadOfItsRetryHasItsResidencyVisitedAtNoFrameEndPastTheRetryDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAMissWhoseNodeStoppedListsNoRetry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	const FSetByCode Retry(TEXT("a.RigLogic5.ResidencyRetryDelay"), 5);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	const double Start = FApp::GetCurrentTime();
	const FSetCurrentTime Time(Start);
	FMissedFetch Missed;
	if (!Missed.Start(*this, Fixture, *Rigs, Start))
	{
		return false;
	}
	FHeldByteSource* const Held = Missed.Held;
	const TSharedPtr<FRL5Residency>& Residency = Missed.Residency;
	// The node stops: no update behind the miss.
	for (int32 Frame = 1; Frame <= 12; ++Frame)
	{
		Residency->WaitForTask();
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Start + 0.25 * static_cast<double>(Frame));
	}
	if (!TestTrue(TEXT("premise: 3 seconds behind the miss no LOD is in use, the unload taken, nothing in flight, one fetch issued"),
		FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency) == INDEX_NONE && !Residency->HasTaskInFlight() && !Residency->GetImage()->HasFetchInFlight() && Held->NumFlushes == 1))
	{
		return false;
	}
	const double PastTheRetry = Start + 5.25;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheRetry);
	const uint32 Advances = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances;
	for (int32 Frame = 1; Frame <= 16; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, PastTheRetry + 0.1 * static_cast<double>(Frame));
	}
	TestTrue(TEXT("the 16 frame ends behind the first past the retry delay visit the residency none and issue nothing"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == Advances && Held->NumFlushes == 1);
	return true;
}

// The node has no pre-update, so the engine lists it among no proxy's pre-update nodes; a steady frame end binds no
// bound node and visits no residency; a rebind asked is bound at the frame end behind and applied at the node's next
// update, once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeTheBindRunsAtTheFrameEndAlone,
	"RigLogic5.RL5.AnimNode.TheNodeHasNoPreUpdateAndASteadyFrameEndBindsNothingWhileARebindAskedIsBoundAtTheFrameEndBehind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeTheBindRunsAtTheFrameEndAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	TestFalse(TEXT("the node has no pre-update: the engine lists it among no proxy's pre-update nodes"), Node.HasPreUpdate());
	// Rendered, so its LOD is latched at the first frame end and its evaluations load no render time.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	const double Now = FApp::GetCurrentTime();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	Node.Update_AnyThread(Update);
	Fixture.Evaluate(Node);
	if (!TestTrue(TEXT("premise: the node is bound and the frame ends settle"), Node.IsBound() && SettleFrameEnds(*Rigs, Now)))
	{
		return false;
	}
	const uint32 Binds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs);
	const uint32 Drained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const uint32 Applied = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies;
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		Node.Update_AnyThread(Update);
		Fixture.Evaluate(Node);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestTrue(TEXT("sixteen steady frames: no bound node drained, no bind, no residency visited, nothing applied"),
		FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs) == Binds && FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs) == Drained
		&& FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied);
	FRL5SharedRigsTestSeam::MarkRebindDue(Node);
	const uint32 NodeBinds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	TestTrue(TEXT("a rebind asked: bound at the frame end behind, once, nothing applied yet"),
		FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs) == Binds + 1u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds == NodeBinds + 1u
		&& FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied && !FRL5SharedRigsTestSeam::IsRebindDue(Node));
	Node.Update_AnyThread(Update);
	Fixture.Evaluate(Node);
	TestEqual(TEXT("the node's next update applies it, once, and its evaluation nothing more"), FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies, Applied + 1u);
	return true;
}

namespace UE::RL5Module::InstanceTests
{
	// The looks at an unlatched mesh LOD the frame ends made for Nodes, summed.
	template <SIZE_T NumNodes>
	uint32 SumLatchLooks(const FAnimNode_RL5 (&Nodes)[NumNodes])
	{
		uint32 Sum = 0;
		for (const FAnimNode_RL5& Node : Nodes)
		{
			Sum += FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumLatchLooks;
		}
		return Sum;
	}
}

// Unrendered heads the engine updates and never evaluates, as a tick option that refreshes no unrendered bones runs
// them, cost no frame end anything: no look at their LOD, no bound node drained.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeUnlatchedHeadsNeverEvaluatedAreLookedAtByNoFrameEnd,
	"RigLogic5.RL5.AnimNode.UnlatchedHeadsNeverEvaluatedAreLookedAtByNoFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeUnlatchedHeadsNeverEvaluatedAreLookedAtByNoFrameEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const FMeshObjectStandIn StandIn(*Fixture.Component);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Nodes[4];
	for (FAnimNode_RL5& Node : Nodes)
	{
		Fixture.Start(Node, Source);
	}
	const double Now = FApp::GetCurrentTime();
	if (!TestTrue(TEXT("premise: the frame ends settle"), SettleFrameEnds(*Rigs, Now)))
	{
		return false;
	}
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	const uint32 Looks = SumLatchLooks(Nodes);
	const uint32 Drained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		for (FAnimNode_RL5& Node : Nodes)
		{
			Node.Update_AnyThread(Update);
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestTrue(TEXT("sixteen frame ends, every head updated and none evaluated: no look, no bound node drained"),
		SumLatchLooks(Nodes) == Looks && FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs) == Drained);
	return true;
}

namespace UE::RL5Module::InstanceTests
{
	// One head on the authored rig's mesh, its render data of NumRenderLODs LODs, its component holding a mesh object on
	// any host, never drawn, started behind the frame ends settled; rendered where bRendered, ahead of its start.
	struct FOneHead
	{
		bool Build(FAutomationTestBase& Test, int32 NumRenderLODs, bool bRendered = false)
		{
			Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
			if (!Test.TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(Test, 1u, NumRenderLODs))
			{
				return false;
			}
			StandIn.Emplace(*Fixture.Component);
			Now = FApp::GetCurrentTime();
			Source.Pose = Fixture.ReferencePose();
			Fixture.Component->bRecentlyRendered = bRendered;
			Fixture.Start(Nodes[0], Source);
			return Test.TestTrue(TEXT("premise: the frame ends settle"), SettleFrameEnds(*Rigs, Now));
		}

		// One frame: the head's update, its evaluation, a frame end.
		void RunEvaluatedFrame()
		{
			const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
			Nodes[0].Update_AnyThread(Update);
			Fixture.Evaluate(Nodes[0]);
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		}

		uint32 GetNumLooks() const
		{
			return SumLatchLooks(Nodes);
		}

		uint32 GetNumLoads() const
		{
			return FRL5SharedRigsTestSeam::GetEvaluationRecord(Nodes[0]).NumRenderTimeLoads;
		}

		FMeshOfTheAuthoredRig Fixture;
		FPoseAndCurves Source;
		FAnimNode_RL5 Nodes[1];
		URL5SharedRigs* Rigs = nullptr;
		double Now = 0.0;
		// Last: let go of first.
		TOptional<FMeshObjectStandIn> StandIn;
	};
}

// A head never drawn, of a mesh of several LODs, evaluated 64 times: its first evaluation asks the one look, and the 63
// behind it ask none - no bound node drained, no look, no walk, no bind - each loading the render time.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHeadNeverDrawnIsLookedAtOnce,
	"RigLogic5.RL5.AnimNode.AHeadNeverDrawnEvaluated64TimesIsLookedAtOnceFromItsFirstEvaluationAndAsksNothingBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHeadNeverDrawnIsLookedAtOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2))
	{
		return false;
	}
	const uint32 Looks = Head.GetNumLooks();
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the first evaluation: one look at its frame end"), Head.GetNumLooks(), Looks + 1u);
	const uint32 Drained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Head.Rigs);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Head.Rigs);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Head.Rigs);
	for (int32 Frame = 1; Frame < 64; ++Frame)
	{
		Head.RunEvaluatedFrame();
	}
	TestTrue(TEXT("the 63 evaluations behind it: no bound node drained, no look, no walk, no bind"),
		FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Head.Rigs) == Drained && Head.GetNumLooks() == Looks + 1u
		&& FRL5SharedRigsTestSeam::GetNumWalks(*Head.Rigs) == Walks && FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Head.Rigs) == Binds);
	TestEqual(TEXT("unlatched, each of the 64 evaluations loads the render time"), Head.GetNumLoads(), 64u);
	return true;
}

// A head never drawn, of a mesh of one LOD, is latched by its first look and reports its LOD there; its evaluations behind
// load no render time.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAOneLODHeadIsLatchedByItsFirstLook,
	"RigLogic5.RL5.AnimNode.AHeadNeverDrawnOfAMeshOfOneLODIsLatchedByItsFirstLookAndLoadsNoRenderTimeBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAOneLODHeadIsLatchedByItsFirstLook::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 1))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Head.Rigs->GetResidency(*Head.Fixture.Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("the look of its start's frame end latched it, bound, its LOD reported: one look"),
		Head.GetNumLooks() == 1u && Head.Nodes[0].IsBound() && FRL5SharedRigsTestSeam::IsLODReportedOrInUse(*Residency));
	Head.RunEvaluatedFrame();
	TestTrue(TEXT("its next evaluation runs the rig"), FRL5SharedRigsTestSeam::GetRigInstance(Head.Nodes[0]) != nullptr);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		Head.RunEvaluatedFrame();
	}
	TestTrue(TEXT("latched: 17 evaluations load no render time and ask no look"), Head.GetNumLoads() == 0u && Head.GetNumLooks() == 1u);
	TestEqual(TEXT("never drawn, it holds its one LOD in use, the rig of mesh LOD 0"), FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency), 0);
	return true;
}

// An unlatched head whose render time moves asks at its next evaluation and is looked at at that frame end; a look that
// finds the LOD not real is asked again only behind the next move, and the look behind a draw found rendered latches and
// binds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHeadWhoseRenderTimeMovesAsksAtItsNextEvaluation,
	"RigLogic5.RL5.AnimNode.AnUnlatchedHeadWhoseRenderTimeMovesAsksALookAtItsNextEvaluationAndAgainOnlyBehindTheNextMove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHeadWhoseRenderTimeMovesAsksAtItsNextEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2))
	{
		return false;
	}
	Head.RunEvaluatedFrame();
	const uint32 Looks = Head.GetNumLooks();
	const uint32 Binds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Head.Nodes[0]).NumBinds;
	// Drawn behind its tick: the time moved, the bit clear.
	RecordDraw(*Head.Fixture.Component);
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the time moved: looked at at the frame end of its next evaluation"), Head.GetNumLooks(), Looks + 1u);
	for (int32 Frame = 0; Frame < 4; ++Frame)
	{
		Head.RunEvaluatedFrame();
	}
	TestTrue(TEXT("the look found it not real, the time still: four evaluations ask nothing, nothing bound"),
		Head.GetNumLooks() == Looks + 1u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Head.Nodes[0]).NumBinds == Binds);
	RecordDraw(*Head.Fixture.Component);
	Head.Fixture.Component->bRecentlyRendered = true;
	Head.RunEvaluatedFrame();
	TestTrue(TEXT("drawn again and found rendered: looked at, latched and bound at that frame end"),
		Head.GetNumLooks() == Looks + 2u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Head.Nodes[0]).NumBinds == Binds + 1u);
	return true;
}

// An unlatched head loads the render time its component's tick reads: where bUseScreenRenderStateForUpdate is set, the
// on-screen time alone, so a draw off screen asks nothing and one on screen asks; where it is clear, the time of any
// draw, so either asks.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnUnlatchedHeadLoadsTheRenderTimeItsTickReads,
	"RigLogic5.RL5.AnimNode.AnUnlatchedHeadAsksBehindADrawOnScreenAloneWhereItsComponentReadsTheScreenRenderStateAndBehindAnyDrawElse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnUnlatchedHeadLoadsTheRenderTimeItsTickReads::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2))
	{
		return false;
	}
	USkeletalMeshComponent& Component = *Head.Fixture.Component;
	// The flag as the initialization and the look of the frame end behind it take it; the evaluation behind them asks its
	// one look; the looks counted from there.
	const auto InitializeUnder = [&Head, &Component](bool bScreenRenderState)
	{
		Component.bUseScreenRenderStateForUpdate = bScreenRenderState;
		Head.Nodes[0].OnInitializeAnimInstance(&Head.Fixture.Proxy, Head.Fixture.AnimInstance.Get());
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Head.Rigs, Head.Now);
		Head.RunEvaluatedFrame();
		return Head.GetNumLooks();
	};
	uint32 Looks = InitializeUnder(true);
	RecordDraw(Component, false);
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the flag set: a draw off screen asks nothing"), Head.GetNumLooks(), Looks);
	RecordDraw(Component, true);
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the flag set: a draw on screen asks one look"), Head.GetNumLooks(), Looks + 1u);
	Looks = InitializeUnder(false);
	RecordDraw(Component, false);
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the flag clear: a draw off screen asks one look"), Head.GetNumLooks(), Looks + 1u);
	RecordDraw(Component, true);
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("the flag clear: a draw on screen asks one look"), Head.GetNumLooks(), Looks + 2u);
	return true;
}

// A latched head never loads its component's render time, drawn every frame.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALatchedHeadLoadsNoRenderTime,
	"RigLogic5.RL5.AnimNode.ALatchedHeadDrawnEveryFrameLoadsNoRenderTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeALatchedHeadLoadsNoRenderTime::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2, true))
	{
		return false;
	}
	const uint32 Looks = Head.GetNumLooks();
	for (int32 Frame = 0; Frame < 32; ++Frame)
	{
		RecordDraw(*Head.Fixture.Component);
		Head.RunEvaluatedFrame();
	}
	TestTrue(TEXT("latched by its start's look: 32 drawn evaluations load no render time and ask no look"),
		Head.Nodes[0].IsBound() && Head.GetNumLoads() == 0u && Head.GetNumLooks() == Looks);
	return true;
}

// A node initialized again asks one look again from its next evaluation, and none in the 19 behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeANodeInitializedAgainAsksOneLookAgain,
	"RigLogic5.RL5.AnimNode.AnUnlatchedNodeInitializedAgainAsksOneLookFromItsNextEvaluationAndNoneInTheNineteenBehind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeANodeInitializedAgainAsksOneLookAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2))
	{
		return false;
	}
	for (int32 Frame = 0; Frame < 4; ++Frame)
	{
		Head.RunEvaluatedFrame();
	}
	Head.Nodes[0].OnInitializeAnimInstance(&Head.Fixture.Proxy, Head.Fixture.AnimInstance.Get());
	// The frame end of whatever the initialization asked itself.
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Head.Rigs, Head.Now);
	const uint32 Looks = Head.GetNumLooks();
	Head.RunEvaluatedFrame();
	TestEqual(TEXT("initialized again: its next evaluation asks one look"), Head.GetNumLooks(), Looks + 1u);
	for (int32 Frame = 0; Frame < 19; ++Frame)
	{
		Head.RunEvaluatedFrame();
	}
	TestEqual(TEXT("the 19 evaluations behind it: none"), Head.GetNumLooks(), Looks + 1u);
	return true;
}

// An unlatched head evaluated with its proxy's objects cleared, as a host that pre-evaluates no linked instance evaluates
// one, asks its first look and loads its render time all the same: the evaluation asks the proxy for no object.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAnUnlatchedHeadAsksWithTheProxysObjectsCleared,
	"RigLogic5.RL5.AnimNode.AnUnlatchedHeadEvaluatedWithItsProxysObjectsClearedAsksItsFirstLookAndLoadsItsRenderTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAnUnlatchedHeadAsksWithTheProxysObjectsCleared::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FOneHead Head;
	if (!Head.Build(*this, 2))
	{
		return false;
	}
	const uint32 Looks = Head.GetNumLooks();
	Head.Fixture.Proxy.ClearObjects();
	Head.Fixture.Evaluate(Head.Nodes[0]);
	Head.Fixture.Proxy.InitializeObjects(Head.Fixture.AnimInstance.Get());
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Head.Rigs, Head.Now);
	TestTrue(TEXT("one load, one look at the frame end behind"), Head.GetNumLoads() == 1u && Head.GetNumLooks() == Looks + 1u);
	return true;
}

// A look that finds an unrendered head's LOD still not real does nothing more: sixteen heads evaluated over sixteen frame
// ends are looked at once each, from their first evaluations, and no frame end walks, visits a residency or binds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeALookThatFindsTheLODNotRealOpensNoWalk,
	"RigLogic5.RL5.AnimNode.ALookThatFindsAnUnrenderedHeadsLODNotRealWalksVisitsAndBindsNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeALookThatFindsTheLODNotRealOpensNoWalk::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const FMeshObjectStandIn StandIn(*Fixture.Component);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Nodes[16];
	for (FAnimNode_RL5& Node : Nodes)
	{
		Fixture.Start(Node, Source);
	}
	const double Now = FApp::GetCurrentTime();
	if (!TestTrue(TEXT("premise: the frame ends settle"), SettleFrameEnds(*Rigs, Now)))
	{
		return false;
	}
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	const uint32 Looks = SumLatchLooks(Nodes);
	const uint32 Walks = FRL5SharedRigsTestSeam::GetNumWalks(*Rigs);
	const uint32 Visits = FRL5SharedRigsTestSeam::GetNumVisits(*Rigs);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs);
	for (int32 Frame = 0; Frame < 16; ++Frame)
	{
		for (FAnimNode_RL5& Node : Nodes)
		{
			Node.Update_AnyThread(Update);
			Fixture.Evaluate(Node);
		}
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestEqual(TEXT("sixteen heads over sixteen evaluated frames: one look each"), SumLatchLooks(Nodes), Looks + 16u);
	TestTrue(TEXT("no walk, no residency visited, no bind"),
		FRL5SharedRigsTestSeam::GetNumWalks(*Rigs) == Walks && FRL5SharedRigsTestSeam::GetNumVisits(*Rigs) == Visits && FRL5SharedRigsTestSeam::GetNumFrameEndBinds(*Rigs) == Binds);
	return true;
}

// A head that turns rendered is looked at no earlier than its first evaluation, latched and bound at that evaluation's
// frame end, applies the bind at its next update and asks no look again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeAHeadTurnedRenderedIsLatchedAtTheFrameEndOfItsFirstEvaluation,
	"RigLogic5.RL5.AnimNode.AHeadTurnedRenderedIsLatchedAndBoundAtTheFrameEndOfItsFirstEvaluationAndAsksNoLookAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeAHeadTurnedRenderedIsLatchedAtTheFrameEndOfItsFirstEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const FMeshObjectStandIn StandIn(*Fixture.Component);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Nodes[1];
	FAnimNode_RL5& Node = Nodes[0];
	Fixture.Start(Node, Source);
	const double Now = FApp::GetCurrentTime();
	if (!TestTrue(TEXT("premise: the frame ends settle"), SettleFrameEnds(*Rigs, Now)))
	{
		return false;
	}
	const FAnimationUpdateContext Update(&Fixture.Proxy, 1.0f / 30.0f);
	Fixture.Component->bRecentlyRendered = true;
	const uint32 Looks = SumLatchLooks(Nodes);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds;
	for (int32 Frame = 0; Frame < 4; ++Frame)
	{
		Node.Update_AnyThread(Update);
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	}
	TestTrue(TEXT("rendered, updated and not evaluated: no look, no bind"),
		SumLatchLooks(Nodes) == Looks && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds == Binds);
	Node.Update_AnyThread(Update);
	Fixture.Evaluate(Node);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	TestTrue(TEXT("its first evaluation: looked at, latched and bound at its frame end"),
		SumLatchLooks(Nodes) == Looks + 1u && FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumBinds == Binds + 1u);
	const uint32 Applied = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies;
	Node.Update_AnyThread(Update);
	Fixture.Evaluate(Node);
	TestTrue(TEXT("its next update applies the bind and its evaluation runs the rig"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Node).NumApplies == Applied + 1u && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);
	for (int32 Frame = 0; Frame < 32; ++Frame)
	{
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
		Node.Update_AnyThread(Update);
		Fixture.Evaluate(Node);
	}
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	TestEqual(TEXT("latched: 32 evaluations behind ask no look"), SumLatchLooks(Nodes), Looks + 1u);
	return true;
}

// Rebinds asked from another thread while the game thread drains and binds frame end after frame end are never lost: a
// rebind still asked when the asking stops is bound by the frame end behind, so none is left asked with its bound node off
// the queue. It catches a flag left set with its bound node off the queue, the loss a reorder on the drain's side makes,
// which no program order of one thread reproduces; it cannot catch a flag a bind clears behind a push, which leaves the
// flag false: the pin of the bind's own push below holds that.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeRebindsAskedAgainstFrameEndsAreNeverLost,
	"RigLogic5.RL5.AnimNode.RebindsAskedFromAnotherThreadAgainstFrameEndsAreBoundByTheFrameEndBehindTheLast",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeRebindsAskedAgainstFrameEndsAreNeverLost::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Node;
	// Latched, so a frame end binds it for an ask alone.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	if (!TestTrue(TEXT("premise: bound, no rebind asked"), Node.IsBound() && !FRL5SharedRigsTestSeam::IsRebindDue(Node)))
	{
		return false;
	}
	bool bAnyRefused = false;
	for (int32 Round = 0; Round < 16 && !bAnyRefused; ++Round)
	{
		TFuture<bool> Asker = Async(EAsyncExecution::Thread, [&Node]()
		{
			bool bAsked = true;
			for (int32 Ask = 0; Ask < 4096; ++Ask)
			{
				bAsked = FRL5SharedRigsTestSeam::MarkRebindDue(Node) && bAsked;
			}
			return bAsked;
		});
		while (!Asker.IsReady())
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
		}
		bAnyRefused = !Asker.Get();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		if (FRL5SharedRigsTestSeam::IsRebindDue(Node))
		{
			AddError(FString::Printf(TEXT("round %d: a rebind still asked behind the frame end that follows the last ask"), Round));
			return false;
		}
	}
	TestFalse(TEXT("every ask reached the bound node"), bAnyRefused);
	return true;
}

// A latched node's bound node drained, a rebind asked from the test's thread between the drain and the bind, and the bind
// itself asking its residency's rebind - its first on a mesh holder the re-initialized node made, unmapped -: neither ask
// is lost; the bound node is bound once more at the next frame end, and the frame end behind drains nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimNodeARebindTheBindAsksItselfIsNotLost,
	"RigLogic5.RL5.AnimNode.ARebindAskedBetweenTheDrainAndTheBindAndOneTheBindAsksItselfAreBoundAtTheNextFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimNodeARebindTheBindAsksItselfIsNotLost::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::InstanceTests;

	FMemMark MemMark(FMemStack::Get());
	FMeshOfTheAuthoredRig Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs))
	{
		return false;
	}
	const UAnimInstance* AnimInstance = Fixture.AnimInstance.Get();
	FPoseAndCurves Source;
	Source.Pose = Fixture.ReferencePose();
	FAnimNode_RL5 Keyed;
	FAnimNode_RL5 Reinitialized;
	// Latched, so a frame end binds the keyed node for an ask alone.
	Fixture.Component->bRecentlyRendered = true;
	Fixture.Start(Keyed, Source);
	Fixture.Start(Reinitialized, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	Fixture.Evaluate(Keyed);
	Fixture.Evaluate(Reinitialized);
	TArray<FName> MorphTargetNames(Fixture.Mesh->GetMorphTargetNames());
	if (!TestTrue(TEXT("premise: both nodes are bound, on a mesh with a morph target"), Keyed.IsBound() && Reinitialized.IsBound() && MorphTargetNames.Num() > 0))
	{
		return false;
	}
	MorphTargetNames[0] = FName(TEXT("ReplacedMorphTarget"));
	Fixture.Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
	Reinitialized.OnInitializeAnimInstance(&Fixture.Proxy, AnimInstance);
	const uint32 Binds = FRL5SharedRigsTestSeam::GetEvaluationRecord(Keyed).NumBinds;
	FRL5SharedRigsTestSeam::DrainBoundNodes();
	FRL5SharedRigsTestSeam::MarkRebindDue(Keyed);
	FRL5SharedRigsTestSeam::BindDrained();
	TestTrue(TEXT("bound once, on the unmapped holder: the rebind its own bind asked is left asked"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Keyed).NumBinds == Binds + 1u && !Keyed.IsBound() && FRL5SharedRigsTestSeam::IsRebindDue(Keyed));
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("the next frame end binds it once more, none left asked"),
		FRL5SharedRigsTestSeam::GetEvaluationRecord(Keyed).NumBinds == Binds + 2u && !FRL5SharedRigsTestSeam::IsRebindDue(Keyed));
	const uint32 Drained = FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestEqual(TEXT("the frame end behind drains nothing"), FRL5SharedRigsTestSeam::GetNumBoundNodesDrained(*Rigs), Drained);
	return true;
}

#endif
