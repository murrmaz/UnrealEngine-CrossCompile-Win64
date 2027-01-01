// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "DataInterfaces/OptimusDataInterfaceAdvancedSkeleton.h"
#include "OptimusDeformerInstance.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "Components/SkeletalMeshComponent.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "UObject/Package.h"

namespace UE::Optimus::LayeredSkinningTests
{
	/** A chain of three bones: root, then two children, one under the other. */
	static FReferenceSkeleton MakeRefSkeleton()
	{
		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, nullptr);
			Modifier.Add(FMeshBoneInfo(TEXT("Root"), TEXT("Root"), INDEX_NONE), FTransform::Identity);
			Modifier.Add(FMeshBoneInfo(TEXT("Upper"), TEXT("Upper"), 0), FTransform(FVector(0.0, 0.0, 10.0)));
			Modifier.Add(FMeshBoneInfo(TEXT("Lower"), TEXT("Lower"), 1), FTransform(FQuat(FVector::ZAxisVector, UE_HALF_PI), FVector(0.0, 0.0, 20.0)));
		}

		return RefSkeleton;
	}

	/** A component space pose where each bone also rotates away from its reference transform. */
	static TArray<FTransform> MakePose(const FReferenceSkeleton& RefSkeleton)
	{
		const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
		TArray<FTransform> Pose;
		Pose.Add(FTransform(FVector(5.0, 0.0, 0.0)));
		Pose.Add(FTransform(FQuat(FVector::XAxisVector, UE_PI / 6.0)) * RefPose[1] * Pose[0]);
		Pose.Add(FTransform(FQuat(FVector::YAxisVector, UE_PI / 4.0)) * RefPose[2] * Pose[1]);
		return Pose;
	}

	/** LOD render data with one section and one vertex per given bone, fully weighted to that bone. */
	static TRefCountPtr<FSkeletalMeshLODRenderData> MakeLODWeightedToBones(TConstArrayView<int32> BoneIndices)
	{
		TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeRefCount<FSkeletalMeshLODRenderData>();

		const int32 NumVertices = BoneIndices.Num();
		FSkelMeshRenderSection& Section = LODData->RenderSections.AddDefaulted_GetRef();
		Section.BaseVertexIndex = 0;
		Section.NumVertices = NumVertices;

		TArray<FSkinWeightInfo> Weights;
		Weights.Reserve(NumVertices);
		TArray<FBoneIndexType> SectionBoneMap;
		SectionBoneMap.Reserve(NumVertices);
		for (const int32 BoneIndex : BoneIndices)
		{
			FSkinWeightInfo& Weight = Weights.AddZeroed_GetRef();
			Weight.InfluenceBones[0] = static_cast<FBoneIndexType>(SectionBoneMap.Num());
			Weight.InfluenceWeights[0] = MAX_uint16;
			SectionBoneMap.Add(static_cast<FBoneIndexType>(BoneIndex));
		}

		Section.BoneMap = FSkelMeshBoneMap(MoveTemp(SectionBoneMap));

		FSkinWeightVertexBuffer& WeightBuffer = LODData->SkinWeightVertexBuffer;
		WeightBuffer.SetNeedsCPUAccess(true);
		WeightBuffer.SetMaxBoneInfluences(1);
		WeightBuffer = Weights;
		return LODData;
	}

	/** The bone matrix layered skinning computes for a weighted bone, rooted at the parent of its boundary bone. */
	static FTransform MakeLayeredBoneMatrix(const FTransform& LayerSpaceInitialTransform, const FTransform& BoundaryParentTransform, const FTransform& BoneTransform)
	{
		return (LayerSpaceInitialTransform * BoundaryParentTransform).Inverse() * BoneTransform;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningPerLODTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningUsesEachLODsBoundaries",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningPerLODTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);

	USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Component->SetComponentSpaceTransformsDoubleBuffering(false);
	Component->GetEditableComponentSpaceTransforms() = Pose;

	UOptimusAdvancedSkeletonDataProvider* Provider = NewObject<UOptimusAdvancedSkeletonDataProvider>(GetTransientPackage(), NAME_None, RF_Transient);
	Provider->SkeletalMesh = Component;

	// LOD 0 weights the lower bone, which is then its own boundary. LOD 1 weights only the upper bone, which makes the upper bone the boundary of the whole chain.
	const int32 DetailedLOD = 0;
	const int32 ReducedLOD = 1;
	const TRefCountPtr<FSkeletalMeshLODRenderData> DetailedLODData = MakeLODWeightedToBones({ 2 });
	const TRefCountPtr<FSkeletalMeshLODRenderData> ReducedLODData = MakeLODWeightedToBones({ 1 });

	TArray<FTransform> ReducedMatrices;
	const bool bReducedComputed = Provider->ComputeBoneTransformsForLayeredSkinning(ReducedMatrices, ReducedLOD, *ReducedLODData, ReducedLODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The reduced LOD computes its bone matrices"), bReducedComputed) || !TestEqual(TEXT("The reduced LOD has a matrix per bone"), ReducedMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	const FTransform ExpectedUpper = MakeLayeredBoneMatrix(RefPose[1], Pose[0], Pose[1]);
	TestTrue(TEXT("The reduced LOD roots the upper bone at the root"), ReducedMatrices[1].Equals(ExpectedUpper, UE_KINDA_SMALL_NUMBER));

	// The detailed LOD must build its own boundaries instead of reusing the ones of the LOD computed first.
	TArray<FTransform> DetailedMatrices;
	const bool bDetailedComputed = Provider->ComputeBoneTransformsForLayeredSkinning(DetailedMatrices, DetailedLOD, *DetailedLODData, DetailedLODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The detailed LOD computes its bone matrices"), bDetailedComputed) || !TestEqual(TEXT("The detailed LOD has a matrix per bone"), DetailedMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	const FTransform ExpectedLower = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);
	const FTransform LowerWithReducedBoundary = MakeLayeredBoneMatrix(RefPose[2] * RefPose[1], Pose[0], Pose[2]);
	TestFalse(TEXT("The two boundaries give the lower bone different matrices"), ExpectedLower.Equals(LowerWithReducedBoundary, UE_KINDA_SMALL_NUMBER));
	TestTrue(TEXT("The detailed LOD roots the lower bone at the upper bone"), DetailedMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	// The render thread may still skin with the reduced LOD, so its weighted bones keep their matrices.
	TestTrue(TEXT("The detailed LOD keeps the upper bone matrix of the reduced LOD"), DetailedMatrices[1].Equals(ExpectedUpper, UE_KINDA_SMALL_NUMBER));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningWithoutPoseTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningSkipsComponentWithoutPose",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningWithoutPoseTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();

	// A leader pose follower allocates no component space transforms of its own.
	USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Component->SetComponentSpaceTransformsDoubleBuffering(false);
	Component->GetEditableComponentSpaceTransforms().Reset();

	UOptimusAdvancedSkeletonDataProvider* Provider = NewObject<UOptimusAdvancedSkeletonDataProvider>(GetTransientPackage(), NAME_None, RF_Transient);
	Provider->SkeletalMesh = Component;

	const int32 LODIndex = 0;
	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 2 });
	TArray<FTransform> Matrices;
	const bool bComputed = Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	TestFalse(TEXT("Layered skinning is skipped without a pose that matches the skeleton"), bComputed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningWithoutCPUWeightsTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningSkipsLODWithoutCPUWeights",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningWithoutCPUWeightsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();

	USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Component->SetComponentSpaceTransformsDoubleBuffering(false);
	Component->GetEditableComponentSpaceTransforms() = MakePose(RefSkeleton);

	UOptimusAdvancedSkeletonDataProvider* Provider = NewObject<UOptimusAdvancedSkeletonDataProvider>(GetTransientPackage(), NAME_None, RF_Transient);
	Provider->SkeletalMesh = Component;

	// Cooked skin weights keep no CPU copy once uploaded.
	const int32 LODIndex = 0;
	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 2 });
	LODData->SkinWeightVertexBuffer.SetNeedsCPUAccess(false);

	TArray<FTransform> Matrices;
	const bool bComputed = Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	TestFalse(TEXT("Layered skinning is skipped for skin weights without CPU data"), bComputed);
	TestFalse(TEXT("No boundaries are cached from skin weights without CPU data"), Provider->LayeredSkinLODCaches.IsValidIndex(LODIndex) && Provider->LayeredSkinLODCaches[LODIndex].IsSet());
	return true;
}

namespace UE::Optimus::LayeredSkinningTests
{
	/** A follower without a pose of its own, driven by a leader that stores the upper and lower bones in swapped order. */
	struct FLeaderPoseSetup
	{
		USkeletalMeshComponent* Leader = nullptr;
		USkeletalMeshComponent* Follower = nullptr;
		UOptimusAdvancedSkeletonDataProvider* Provider = nullptr;

		explicit FLeaderPoseSetup(const TArray<FTransform>& FollowerOrderPose)
		{
			Leader = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
			Leader->SetComponentSpaceTransformsDoubleBuffering(false);
			Leader->GetEditableComponentSpaceTransforms() = { FollowerOrderPose[0], FollowerOrderPose[2], FollowerOrderPose[1] };
			Leader->GetEditableBoneVisibilityStates().Init(BVS_Visible, FollowerOrderPose.Num());

			Follower = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
			Follower->SetComponentSpaceTransformsDoubleBuffering(false);
			Follower->GetEditableComponentSpaceTransforms().Reset();
			Follower->LeaderPoseComponent = Leader;
			Follower->GetMutableLeaderBoneMap() = { 0, 2, 1 };

			Provider = NewObject<UOptimusAdvancedSkeletonDataProvider>(GetTransientPackage(), NAME_None, RF_Transient);
			Provider->SkeletalMesh = Follower;
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningLeaderPoseTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningMapsLeaderPose",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningLeaderPoseTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);
	const int32 LODIndex = 0;
	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 2 });

	// Mapped bones take the leader's transforms through the leader bone map.
	{
		FLeaderPoseSetup Setup(Pose);
		TArray<FTransform> Matrices;
		const bool bComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
		if (!TestTrue(TEXT("A follower computes its bone matrices from the leader's pose"), bComputed) || !TestEqual(TEXT("The follower has a matrix per bone"), Matrices.Num(), RefSkeleton.GetNum()))
		{
			return false;
		}

		const FTransform Expected = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);
		const FTransform ExpectedInLeaderOrder = MakeLayeredBoneMatrix(RefPose[2], Pose[2], Pose[1]);
		TestFalse(TEXT("The leader's bone order gives the lower bone a different matrix"), Expected.Equals(ExpectedInLeaderOrder, UE_KINDA_SMALL_NUMBER));
		TestTrue(TEXT("The lower bone uses the leader's mapped transforms"), Matrices[2].Equals(Expected, UE_KINDA_SMALL_NUMBER));
	}

	// A bone missing from the leader composes its ref pose onto its parent.
	{
		FLeaderPoseSetup Setup(Pose);
		Setup.Follower->GetMutableLeaderBoneMap()[2] = INDEX_NONE;

		const TRefCountPtr<FSkeletalMeshLODRenderData> UpperBoundaryLODData = MakeLODWeightedToBones({ 1, 2 });
		TArray<FTransform> Matrices;
		const bool bComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *UpperBoundaryLODData, UpperBoundaryLODData->SkinWeightVertexBuffer, RefSkeleton);
		if (!TestTrue(TEXT("A follower with an unmapped bone computes its bone matrices"), bComputed) || !TestEqual(TEXT("The follower has a matrix per bone"), Matrices.Num(), RefSkeleton.GetNum()))
		{
			return false;
		}

		const FTransform Expected = MakeLayeredBoneMatrix(RefPose[2] * RefPose[1], Pose[0], RefPose[2] * Pose[1]);
		TestFalse(TEXT("The posed upper bone moves the unmapped lower bone away from identity"), Expected.Equals(FTransform::Identity, UE_KINDA_SMALL_NUMBER));
		TestTrue(TEXT("The unmapped lower bone follows the upper bone in its ref pose"), Matrices[2].Equals(Expected, UE_KINDA_SMALL_NUMBER));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningLeaderHiddenBoneTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningCollapsesBonesHiddenOnLeader",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningLeaderHiddenBoneTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);

#if !UE_BUILD_SHIPPING
	TGuardValue<bool> ForceShowHiddenBones(GSkinnedMeshForceShowHiddenBones, false);
#endif

	FLeaderPoseSetup Setup(Pose);
	const int32 LeaderUpperBoneIndex = 2;
	Setup.Leader->GetEditableBoneVisibilityStates()[LeaderUpperBoneIndex] = BVS_ExplicitlyHidden;

	const int32 LODIndex = 0;
	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 1 });
	TArray<FTransform> Matrices;
	const bool bComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("A follower computes its bone matrices"), bComputed) || !TestEqual(TEXT("The follower has a matrix per bone"), Matrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	FTransform HiddenUpper = Pose[0];
	HiddenUpper.SetScale3D(FVector::ZeroVector);
	const FTransform Expected = MakeLayeredBoneMatrix(RefPose[1], Pose[0], HiddenUpper);
	const FTransform ExpectedVisible = MakeLayeredBoneMatrix(RefPose[1], Pose[0], Pose[1]);
	TestFalse(TEXT("Hiding the upper bone changes its matrix"), Expected.Equals(ExpectedVisible, UE_KINDA_SMALL_NUMBER));
	TestTrue(TEXT("The upper bone hidden on the leader collapses onto the root"), Matrices[1].Equals(Expected, UE_KINDA_SMALL_NUMBER));
	return true;
}

namespace UE::Optimus::LayeredSkinningTests
{
	/** Fills OutWeights with one vertex per entry, fully weighted to the section bone that entry indexes. */
	static void FillSkinWeights(FSkinWeightVertexBuffer& OutWeights, TConstArrayView<int32> SectionBoneIndices)
	{
		TArray<FSkinWeightInfo> Weights;
		Weights.Reserve(SectionBoneIndices.Num());
		for (const int32 SectionBoneIndex : SectionBoneIndices)
		{
			FSkinWeightInfo& Weight = Weights.AddZeroed_GetRef();
			Weight.InfluenceBones[0] = static_cast<FBoneIndexType>(SectionBoneIndex);
			Weight.InfluenceWeights[0] = MAX_uint16;
		}

		OutWeights.SetNeedsCPUAccess(true);
		OutWeights.SetMaxBoneInfluences(1);
		OutWeights = Weights;
	}

	/** A component posed with MakePose and a provider reading it. */
	struct FComponentSetup
	{
		USkeletalMeshComponent* Component = nullptr;
		UOptimusAdvancedSkeletonDataProvider* Provider = nullptr;

		explicit FComponentSetup(const TArray<FTransform>& Pose)
		{
			Component = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
			Component->SetComponentSpaceTransformsDoubleBuffering(false);
			Component->GetEditableComponentSpaceTransforms() = Pose;

			Provider = NewObject<UOptimusAdvancedSkeletonDataProvider>(GetTransientPackage(), NAME_None, RF_Transient);
			Provider->SkeletalMesh = Component;
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningComponentWeightsTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningUsesComponentSkinWeights",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningComponentWeightsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);
	const int32 LODIndex = 0;

	// The LOD weights both bones of the chain. The component's weights put both vertices on the lower bone, which makes it its own boundary.
	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 1, 2 });
	FSkinWeightVertexBuffer ComponentWeights;
	FillSkinWeights(ComponentWeights, { 1, 1 });
	const FTransform ExpectedLower = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);

	TArray<FTransform> LODWeightMatrices;
	const FComponentSetup LODWeightSetup(Pose);
	const bool bLODWeightsComputed = LODWeightSetup.Provider->ComputeBoneTransformsForLayeredSkinning(LODWeightMatrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The LOD weights compute bone matrices"), bLODWeightsComputed) || !TestEqual(TEXT("The LOD weights give a matrix per bone"), LODWeightMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestFalse(TEXT("The LOD weights don't make the lower bone its own boundary"), LODWeightMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	TArray<FTransform> Matrices;
	const FComponentSetup Setup(Pose);
	const bool bComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(Matrices, LODIndex, *LODData, ComponentWeights, RefSkeleton);
	if (!TestTrue(TEXT("The component weights compute bone matrices"), bComputed) || !TestEqual(TEXT("The component weights give a matrix per bone"), Matrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestTrue(TEXT("The component weights make the lower bone its own boundary"), Matrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	// Weights for a different vertex count belong to another mesh, so they give no matrices.
	FSkinWeightVertexBuffer MismatchedWeights;
	FillSkinWeights(MismatchedWeights, { 1 });
	TArray<FTransform> MismatchedMatrices;
	const FComponentSetup MismatchedSetup(Pose);
	const bool bMismatchedComputed = MismatchedSetup.Provider->ComputeBoneTransformsForLayeredSkinning(MismatchedMatrices, LODIndex, *LODData, MismatchedWeights, RefSkeleton);
	TestFalse(TEXT("Weights with another vertex count compute no bone matrices"), bMismatchedComputed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningRenderStateTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningRebuildsForNewRenderState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningRenderStateTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);
	const int32 LODIndex = 0;

	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 1, 2 });
	FSkinWeightVertexBuffer NewWeights;
	FillSkinWeights(NewWeights, { 1, 1 });
	const FTransform ExpectedLower = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);

	const FComponentSetup Setup(Pose);
	UOptimusDeformerInstance* OptimusInstance = NewObject<UOptimusDeformerInstance>(GetTransientPackage(), NAME_None, RF_Transient);
	UMeshDeformerInstance* Instance = OptimusInstance;
	OptimusInstance->SetMeshComponent(Setup.Component);
	Setup.Provider->SetDeformerInstance(OptimusInstance);
	Instance->AllocateResources();

	TArray<FTransform> OldMatrices;
	const bool bOldComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(OldMatrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The first render state computes bone matrices"), bOldComputed) || !TestEqual(TEXT("The first render state gives a matrix per bone"), OldMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestFalse(TEXT("The first weights don't make the lower bone its own boundary"), OldMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	TArray<FTransform> SameStateMatrices;
	Setup.Provider->ComputeBoneTransformsForLayeredSkinning(SameStateMatrices, LODIndex, *LODData, NewWeights, RefSkeleton);
	TestTrue(TEXT("The same render state keeps its boundaries"), SameStateMatrices.Num() == OldMatrices.Num() && SameStateMatrices[2].Equals(OldMatrices[2], UE_KINDA_SMALL_NUMBER));

	// A weight change recreates the component's render state, which reallocates the deformer instance's resources.
	Instance->ReleaseResources();
	Instance->AllocateResources();

	TArray<FTransform> NewMatrices;
	const bool bNewComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(NewMatrices, LODIndex, *LODData, NewWeights, RefSkeleton);
	if (!TestTrue(TEXT("The new render state computes bone matrices"), bNewComputed) || !TestEqual(TEXT("The new render state gives a matrix per bone"), NewMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestTrue(TEXT("The new render state uses the new weights"), NewMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	Instance->ReleaseResources();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningBoundComponentTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningFollowsBoundComponentWeights",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningBoundComponentTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);
	const int32 LODIndex = 0;

	const TRefCountPtr<FSkeletalMeshLODRenderData> LODData = MakeLODWeightedToBones({ 1, 2 });
	FSkinWeightVertexBuffer NewWeights;
	FillSkinWeights(NewWeights, { 1, 1 });
	const FTransform ExpectedLower = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);

	// The deformer belongs to another component, so its render state revision doesn't change with this component's weights.
	const FComponentSetup OwnerSetup(Pose);
	const FComponentSetup BoundSetup(Pose);
	UOptimusDeformerInstance* OptimusInstance = NewObject<UOptimusDeformerInstance>(GetTransientPackage(), NAME_None, RF_Transient);
	OptimusInstance->SetMeshComponent(OwnerSetup.Component);
	BoundSetup.Provider->SetDeformerInstance(OptimusInstance);

	TArray<FTransform> OldMatrices;
	const bool bOldComputed = BoundSetup.Provider->ComputeBoneTransformsForLayeredSkinning(OldMatrices, LODIndex, *LODData, LODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The first weights compute bone matrices"), bOldComputed) || !TestEqual(TEXT("The first weights give a matrix per bone"), OldMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestFalse(TEXT("The first weights don't make the lower bone its own boundary"), OldMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));

	TArray<FTransform> NewMatrices;
	const bool bNewComputed = BoundSetup.Provider->ComputeBoneTransformsForLayeredSkinning(NewMatrices, LODIndex, *LODData, NewWeights, RefSkeleton);
	if (!TestTrue(TEXT("The changed weights compute bone matrices"), bNewComputed) || !TestEqual(TEXT("The changed weights give a matrix per bone"), NewMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestTrue(TEXT("The bound component's changed weights are used"), NewMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FOptimusLayeredSkinningKeepsOtherLODsTest, "System.Plugins.DeformerGraph.AdvancedSkeleton.LayeredSkinningKeepsOtherLODsForNewRenderState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FOptimusLayeredSkinningKeepsOtherLODsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Optimus::LayeredSkinningTests;

	const FReferenceSkeleton RefSkeleton = MakeRefSkeleton();
	const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
	const TArray<FTransform> Pose = MakePose(RefSkeleton);

	// LOD 1 weights only the upper bone and LOD 0 only the lower bone, so the upper bone's matrix can only come from LOD 1's boundaries.
	const int32 DetailedLOD = 0;
	const int32 ReducedLOD = 1;
	const TRefCountPtr<FSkeletalMeshLODRenderData> DetailedLODData = MakeLODWeightedToBones({ 2 });
	const TRefCountPtr<FSkeletalMeshLODRenderData> ReducedLODData = MakeLODWeightedToBones({ 1 });
	const FTransform ExpectedUpper = MakeLayeredBoneMatrix(RefPose[1], Pose[0], Pose[1]);
	const FTransform ExpectedLower = MakeLayeredBoneMatrix(RefPose[2], Pose[1], Pose[2]);

	const FComponentSetup Setup(Pose);
	UOptimusDeformerInstance* OptimusInstance = NewObject<UOptimusDeformerInstance>(GetTransientPackage(), NAME_None, RF_Transient);
	UMeshDeformerInstance* Instance = OptimusInstance;
	OptimusInstance->SetMeshComponent(Setup.Component);
	Setup.Provider->SetDeformerInstance(OptimusInstance);
	Instance->AllocateResources();

	TArray<FTransform> ReducedMatrices;
	const bool bReducedComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(ReducedMatrices, ReducedLOD, *ReducedLODData, ReducedLODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The reduced LOD computes its bone matrices"), bReducedComputed) || !TestEqual(TEXT("The reduced LOD has a matrix per bone"), ReducedMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestTrue(TEXT("The reduced LOD roots the upper bone at the root"), ReducedMatrices[1].Equals(ExpectedUpper, UE_KINDA_SMALL_NUMBER));
	TestFalse(TEXT("The upper bone's layered matrix isn't the identity"), ExpectedUpper.Equals(FTransform::Identity, UE_KINDA_SMALL_NUMBER));

	Instance->ReleaseResources();
	Instance->AllocateResources();

	TArray<FTransform> DetailedMatrices;
	const bool bDetailedComputed = Setup.Provider->ComputeBoneTransformsForLayeredSkinning(DetailedMatrices, DetailedLOD, *DetailedLODData, DetailedLODData->SkinWeightVertexBuffer, RefSkeleton);
	if (!TestTrue(TEXT("The detailed LOD computes its bone matrices"), bDetailedComputed) || !TestEqual(TEXT("The detailed LOD has a matrix per bone"), DetailedMatrices.Num(), RefSkeleton.GetNum()))
	{
		return false;
	}

	TestTrue(TEXT("The detailed LOD roots the lower bone at the upper bone"), DetailedMatrices[2].Equals(ExpectedLower, UE_KINDA_SMALL_NUMBER));
	TestTrue(TEXT("The new render state keeps the reduced LOD's upper bone matrix"), DetailedMatrices[1].Equals(ExpectedUpper, UE_KINDA_SMALL_NUMBER));

	Instance->ReleaseResources();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
