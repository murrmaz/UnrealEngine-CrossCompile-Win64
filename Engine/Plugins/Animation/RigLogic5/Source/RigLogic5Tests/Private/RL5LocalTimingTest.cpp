// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR && RIGLOGIC5TESTS_WITH_DNA3EDITOR

#include "AnimGraphNode_RL5.h"
#include "DNA3Asset.h"
#include "RL5AnimBlueprintBuilder.h"
#include "RL5LocalImport.h"

#include "DNA3AssetUserData.h"
#include "RL5MeshMapping.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "AnimGraphNode_Base.h"
#include "Animation/AnimBlueprint.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimNode_LinkedInputPose.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimationAsset.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/SkeletalMeshActor.h"
#include "BoneContainer.h"
#include "BoneIndices.h"
#include "BonePose.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/EngineTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/MemStack.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace UE::RL5Developer::Tests
{
	// The fastest and the median of a set of durations, in microseconds.
	struct FTiming
	{
		double Fastest = 0.0;
		double Median = 0.0;
	};

	static FTiming TimingOf(TArray<double>& Seconds)
	{
		Seconds.Sort();
		FTiming Timing;
		if (Seconds.Num() > 0)
		{
			Timing.Fastest = Seconds[0] * 1.0e6;
			Timing.Median = Seconds[Seconds.Num() / 2] * 1.0e6;
		}
		return Timing;
	}
}

// What one evaluation costs on a local face mesh, for the legacy rig node and for the RigLogic 5 node:
// each sits alone in a compiled anim blueprint between the input pose and the output pose, on a
// component of the mesh in an editor world, and is given the reference pose and the curves of the
// animation at 256 times in turn; a third blueprint without a rig node is the cost both share. Timed
// is UAnimInstance::ParallelEvaluateAnimation on the game thread, at the mesh's first and last LOD;
// the library's evaluate alone is timed on the same control values. RL5_TEST_TIMING is the number of
// evaluations per measurement; the other variables are the local import test's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ALocalMeshIsTimedUnderBothRigNodes,
	"RigLogic5.RL5.Timing.ALocalMeshIsTimedUnderBothRigNodes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5ALocalMeshIsTimedUnderBothRigNodes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Developer::Tests;

	const FString MeshPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_MESH"));
	const FString AnimationPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_ANIMATION"));
	const FString SourcePath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SOURCE"));
	const FString System = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SYSTEM"));
	const int32 NumEvaluations = FCString::Atoi(*FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_TIMING")));
	if (MeshPath.IsEmpty() || AnimationPath.IsEmpty() || SourcePath.IsEmpty() || NumEvaluations <= 0)
	{
		AddWarning(TEXT("skipped: RL5_TEST_MESH, RL5_TEST_ANIMATION, RL5_TEST_SOURCE and RL5_TEST_TIMING name a skeletal mesh, an animation, the mesh's rig file and the number of evaluations to time"));
		return true;
	}
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *MeshPath);
	UAnimSequenceBase* Animation = LoadObject<UAnimSequenceBase>(nullptr, *AnimationPath);
	UClass* LegacyNode = LoadClass<UAnimGraphNode_Base>(nullptr, TEXT("/Script/RigLogicDeveloper.AnimGraphNode_RigLogic"));
	if (Mesh == nullptr || Animation == nullptr || LegacyNode == nullptr || Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() == nullptr || Mesh->GetAssetUserData<UDNA3AssetUserData>() != nullptr)
	{
		AddError(TEXT("the mesh, the animation or the legacy graph node does not load, or the mesh already carries DNA3 data"));
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Asset(ImportLocalRig(*this, SourcePath, System));
	if (!Asset.IsValid())
	{
		return false;
	}
	UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
	UserData->DNA3Asset = Asset.Get();
	Mesh->AddAssetUserData(UserData);

	static const TCHAR* NodeNames[3] = {TEXT("no rig node"), TEXT("legacy node"), TEXT("RigLogic 5 node")};
	UClass* NodeClasses[3] = {nullptr, LegacyNode, UAnimGraphNode_RL5::StaticClass()};
	TStrongObjectPtr<UAnimBlueprint> Blueprints[3];
	bool bCompiled = true;
	for (int32 Node = 0; Node < 3; ++Node)
	{
		Blueprints[Node].Reset(MakeBlueprint(*this, Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), NodeClasses[Node]));
		bCompiled = bCompiled && Blueprints[Node].IsValid();
	}

	// The animation's curves at 256 times over its length, read once.
	static constexpr int32 NumTimes = 256;
	TArray<FBlendedHeapCurve> Curves;
	Curves.SetNum(NumTimes);
	{
		FMemMark Mark(FMemStack::Get());
		for (int32 Index = 0; Index < NumTimes; ++Index)
		{
			FBlendedCurve Sampled;
			Animation->EvaluateCurveData(Sampled, FAnimExtractContext(Animation->GetPlayLength() * Index / NumTimes));
			Curves[Index].CopyFrom(Sampled);
		}
	}

	UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
	FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
	WorldContext.SetCurrentWorld(World);
	ASkeletalMeshActor* Actor = World->SpawnActor<ASkeletalMeshActor>();
	USkeletalMeshComponent* Component = Actor->GetSkeletalMeshComponent();
	Component->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
	Component->SetSkeletalMeshAsset(Mesh);
	Component->SetUpdateAnimationInEditor(true);
	Component->SetDisablePostProcessBlueprint(true);
	FProperty* AnimClass = FindFProperty<FProperty>(USkeletalMeshComponent::StaticClass(), GET_MEMBER_NAME_CHECKED(USkeletalMeshComponent, AnimClass));
	const auto Tick = [World](int32 NumFrames)
	{
		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			++GFrameCounter;
			World->Tick(LEVELTICK_ViewportsOnly, 0.033f);
		}
	};

	const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*GEngine->GetEngineSubsystem<URL5SharedRigs>(), *Asset).Rig;
	if (Shared.IsValid())
	{
		UE::RL5Module::Tests::PublishedMappingOf(*this, *Shared, *Asset, *Mesh, ERL5NameCheck::Compare);
	}
	const int32 MeshLODs[2] = {0, FMath::Max(Component->GetNumLODs() - 1, 0)};
	for (int32 LODIndex = 0; LODIndex < 2 && bCompiled && Shared.IsValid(); ++LODIndex)
	{
		const int32 MeshLOD = MeshLODs[LODIndex];
		Component->SetForcedLOD(MeshLOD + 1);
		FTiming Timings[3];
		int32 NumBonesMoved[3] = {0, 0, 0};
		int32 NumCurvesOut[3] = {0, 0, 0};
		for (int32 Node = 0; Node < 3; ++Node)
		{
			Component->PreEditChange(AnimClass);
			Component->AnimClass = Blueprints[Node]->GeneratedClass;
			FPropertyChangedEvent AnimClassChanged(AnimClass);
			Component->PostEditChangeProperty(AnimClassChanged);
			Tick(4);
			UAnimInstance* AnimInstance = Component->GetAnimInstance();
			FAnimNode_LinkedInputPose* Input = AnimInstance != nullptr ? AnimInstance->GetLinkedInputPoseNode() : nullptr;
			if (AnimInstance == nullptr || Input == nullptr || Component->GetPredictedLODLevel() != MeshLOD)
			{
				AddError(FString::Printf(TEXT("%s: the component does not run the blueprint at mesh LOD %d"), NodeNames[Node], MeshLOD));
				continue;
			}
			const FBoneContainer& RequiredBones = AnimInstance->GetRequiredBonesOnAnyThread();
			const TArray<FTransform>& ReferencePose = Mesh->GetRefSkeleton().GetRefBonePose();
			TArray<double> Seconds;
			Seconds.Reserve(NumEvaluations);
			// The proxy holds its component only between the instance's pre and post evaluation.
			AnimInstance->PreEvaluateAnimation();
			// A tenth more evaluations first, untimed.
			for (int32 Index = -NumEvaluations / 10; Index < NumEvaluations; ++Index)
			{
				Input->CachedInputPose.ResetToRefPose(RequiredBones);
				Input->CachedInputCurve.CopyFrom(Curves[(Index + NumTimes * 8) % NumTimes]);
				Input->bIsCachedInputPoseInitialized = true;
				FMemMark Mark(FMemStack::Get());
				FCompactPose Pose;
				FBlendedHeapCurve Curve;
				UE::Anim::FHeapAttributeContainer Attributes;
				FParallelEvaluationData Evaluated = {Curve, Pose, Attributes};
				const uint64 Before = FPlatformTime::Cycles64();
				AnimInstance->ParallelEvaluateAnimation(false, Mesh, Evaluated);
				const uint64 After = FPlatformTime::Cycles64();
				if (Index >= 0)
				{
					Seconds.Add(FPlatformTime::ToSeconds64(After - Before));
				}
				if (Index == NumEvaluations - 1)
				{
					for (const FCompactPoseBoneIndex Bone : Pose.ForEachBoneIndex())
					{
						NumBonesMoved[Node] += Pose[Bone].Equals(ReferencePose[RequiredBones.MakeMeshPoseIndex(Bone).GetInt()], 1.0e-3) ? 0 : 1;
					}
					NumCurvesOut[Node] = Curve.Num();
				}
			}
			AnimInstance->PostEvaluateAnimation();
			Timings[Node] = TimingOf(Seconds);
		}

		// The library's evaluate alone, on the control values the node reads from the same curves.
		FTiming Library;
		const TSharedPtr<const FRL5MeshMapping> Mapping = Shared->GetMapping(*Mesh, ERL5NameCheck::Compare).Mapping;
		if (!TestTrue(TEXT("the mesh's mapping is published"), Mapping.IsValid()))
		{
			break;
		}
		const uint32 RigLOD = Mapping->GetRigLOD(FRL5MeshLOD{MeshLOD}).Value;
		{
			const FRL5RigLogic& RigLogic = Shared->GetRigLogic();
			const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(RigLogic, 1);
			Instance->GetLibraryInstance().setLOD(0, RigLOD);
			TArray<double> Seconds;
			Seconds.Reserve(NumEvaluations);
			for (int32 Index = -NumEvaluations / 10; Index < NumEvaluations; ++Index)
			{
				Mapping->ReadControls(Curves[(Index + NumTimes * 8) % NumTimes], Instance->GetValues(rl5::AddressSpace::Control), Instance->GetLibraryInstance().laneStride(), ERL5ControlRange::Clamped);
				const uint64 Before = FPlatformTime::Cycles64();
				RigLogic.Evaluate(*Instance);
				const uint64 After = FPlatformTime::Cycles64();
				if (Index >= 0)
				{
					Seconds.Add(FPlatformTime::ToSeconds64(After - Before));
				}
			}
			Library = TimingOf(Seconds);
		}

		AddInfo(FString::Printf(TEXT("mesh LOD %d (rig LOD %u), %d evaluations each, microseconds as fastest / median: %s %.1f / %.1f; %s %.1f / %.1f (%d bones moved, %d curves out); %s %.1f / %.1f (%d bones moved, %d curves out); the library's evaluate alone %.1f / %.1f"),
			MeshLOD, RigLOD, NumEvaluations,
			NodeNames[0], Timings[0].Fastest, Timings[0].Median,
			NodeNames[1], Timings[1].Fastest, Timings[1].Median, NumBonesMoved[1], NumCurvesOut[1],
			NodeNames[2], Timings[2].Fastest, Timings[2].Median, NumBonesMoved[2], NumCurvesOut[2],
			Library.Fastest, Library.Median));
		TestTrue(TEXT("both rig nodes move bones in the timed evaluations"), NumBonesMoved[1] > 0 && NumBonesMoved[2] > 0);
	}
	TestTrue(TEXT("the three anim blueprints compile and the rig is shared"), bCompiled && Shared.IsValid());

	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);
	Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	return true;
}

#endif
