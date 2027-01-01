// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "RL5AnimInstance.h"
#include "RL5MeshMapping.h"
#include "RL5PreviewUserData.h"
#include "RL5RigInstance.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimationAsset.h"
#include "Animation/SkeletalMeshActor.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/EngineTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/MemStack.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Casts.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace UE::RL5Module::Tests
{
	// The recipe a person follows in the editor on content that stays outside the depot, without the
	// clicks: the mesh gets the DNA3 data and the preview data, a component in an editor world gets
	// URL5AnimInstance as its anim class through the property and updates its animation in the editor,
	// and the world is ticked as the editor ticks it. Asset holds the rig of Mesh, in the mesh's
	// coordinate system; Animation's curves are the rig's controls.
	inline void CheckLocalMesh(FAutomationTestBase& Test, USkeletalMesh* Mesh, UAnimSequenceBase* Animation, UDNA3Asset* Asset)
	{
		if (Mesh->GetAssetUserData<UDNA3AssetUserData>() != nullptr || Mesh->GetAssetUserData<URL5PreviewUserData>() != nullptr)
		{
			Test.AddError(TEXT("the mesh already carries DNA3 or preview data"));
			return;
		}
		UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
		UserData->DNA3Asset = Asset;
		Mesh->AddAssetUserData(UserData);
		URL5PreviewUserData* Preview = NewObject<URL5PreviewUserData>(Mesh, NAME_None, RF_Transient);
		Mesh->AddAssetUserData(Preview);

		// The first use of the rig, measured: TakeRig waits for the compile on the residency's task, and the mesh
		// is mapped on its pass, behind the frame ends made here.
		const double BeforeRig = FPlatformTime::Seconds();
		const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*GEngine->GetEngineSubsystem<URL5SharedRigs>(), *Asset).Rig;
		const double BeforeMapping = FPlatformTime::Seconds();
		FRL5MeshMappingSummary Summary;
		if (Shared.IsValid())
		{
			if (const TSharedPtr<const FRL5MeshMapping> Mapped = PublishedMappingOf(Test, *Shared, *Asset, *Mesh, ERL5NameCheck::Compare))
			{
				Summary = FRL5SharedRigsTestSeam::GetSummary(*Mapped);
			}
		}
		const double AfterMapping = FPlatformTime::Seconds();
		Test.AddInfo(FString::Printf(TEXT("first use: rig %.1f ms, mapping %.1f ms; joints %d of %d, morph targets %d of %d, animated maps %d of %d, raw controls %d of %d"),
			(BeforeMapping - BeforeRig) * 1000.0, (AfterMapping - BeforeMapping) * 1000.0,
			Summary.MappedJoints, Summary.Joints, Summary.MappedMorphTargets, Summary.MorphTargets, Summary.MappedAnimatedMaps, Summary.AnimatedMaps, Summary.MappedControls, Summary.Controls));
		Test.TestTrue(TEXT("the rig compiles and maps joints, morph targets and controls on the mesh"), Shared.IsValid() && Summary.MappedJoints > 0 && Summary.MappedMorphTargets > 0 && Summary.MappedControls > 0);

		UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
		FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
		WorldContext.SetCurrentWorld(World);
		ASkeletalMeshActor* Actor = World->SpawnActor<ASkeletalMeshActor>();
		USkeletalMeshComponent* Component = Actor->GetSkeletalMeshComponent();
		// Nothing renders in a headless run.
		Component->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
		Component->SetSkeletalMeshAsset(Mesh);
		// The anim class as the details panel sets it: an edit of the property.
		FProperty* AnimClass = FindFProperty<FProperty>(USkeletalMeshComponent::StaticClass(), GET_MEMBER_NAME_CHECKED(USkeletalMeshComponent, AnimClass));
		Component->PreEditChange(AnimClass);
		Component->AnimClass = URL5AnimInstance::StaticClass();
		FPropertyChangedEvent AnimClassChanged(AnimClass);
		Component->PostEditChangeProperty(AnimClassChanged);
		Component->SetUpdateAnimationInEditor(true);
		// A mesh's post process anim blueprint runs after the component's anim instance and may hold another
		// rig node that writes the same bones and curves: the component is asked not to run it.
		Test.AddInfo(FString::Printf(TEXT("the mesh has %s post process anim blueprint"), Mesh->GetPartial<FSkeletalMeshEngineData>().GetPostProcessAnimBlueprint() != nullptr ? TEXT("a") : TEXT("no")));
		Component->SetDisablePostProcessBlueprint(true);

		const TArray<FTransform>& ReferencePose = Mesh->GetRefSkeleton().GetRefBonePose();
		bool bFinite = true;
		// One frame's outputs: what the rig instance holds and what the component hands out.
		struct FFrame
		{
			int32 Controls = 0;
			int32 BlendShapeWeights = 0;
			int32 MovedBones = 0;
			int32 MorphTargetCurves = 0;
		};
		const auto NumNonZero = [](TConstArrayView<float> Values)
		{
			int32 Num = 0;
			for (const float Value : Values)
			{
				Num += Value != 0.0f ? 1 : 0;
			}
			return Num;
		};
		// The frame with the most bones off the reference pose among NumFrames ticked ones, the last of them on a tie.
		const auto Tick = [&](int32 NumFrames, float DeltaSeconds)
		{
			FFrame Most;
			for (int32 Index = 0; Index < NumFrames; ++Index)
			{
				// A component ticks its pose once per engine frame.
				++GFrameCounter;
				World->Tick(LEVELTICK_ViewportsOnly, DeltaSeconds);
				FFrame Frame;
				const URL5AnimInstance* Running = Cast<URL5AnimInstance>(Component->GetAnimInstance());
				if (const FRL5RigInstance* RigInstance = Running != nullptr ? Running->GetRigInstance() : nullptr)
				{
					Frame.Controls = NumNonZero(RigInstance->GetValues(rl5::AddressSpace::Control));
					Frame.BlendShapeWeights = NumNonZero(RigInstance->GetValues(rl5::AddressSpace::BlendShapeWeight));
				}
				const TArrayView<const FTransform> BoneSpace = Component->GetBoneSpaceTransformsView();
				for (int32 Bone = 0; Bone < BoneSpace.Num() && Bone < ReferencePose.Num(); ++Bone)
				{
					bFinite = bFinite && !BoneSpace[Bone].ContainsNaN();
					Frame.MovedBones += BoneSpace[Bone].Equals(ReferencePose[Bone], 1.0e-3) ? 0 : 1;
				}
				if (Running != nullptr)
				{
					for (const TPair<FName, float>& MorphTarget : Running->GetAnimationCurveList(EAnimCurveType::MorphTargetCurve))
					{
						bFinite = bFinite && FMath::IsFinite(MorphTarget.Value);
						Frame.MorphTargetCurves += MorphTarget.Value != 0.0f ? 1 : 0;
					}
				}
				if (Frame.MovedBones >= Most.MovedBones)
				{
					Most = Frame;
				}
			}
			return Most;
		};
		const auto Report = [&Test](const TCHAR* What, const FFrame& Frame)
		{
			Test.AddInfo(FString::Printf(TEXT("%s: rig instance %d controls and %d blend shape weights off 0; component %d bones off the reference pose and %d morph target curves off 0"),
				What, Frame.Controls, Frame.BlendShapeWeights, Frame.MovedBones, Frame.MorphTargetCurves));
		};

		// Ten frames: the component hands out a frame's evaluation a tick later.
		FFrame Frame = Tick(10, 0.1f);
		URL5AnimInstance* AnimInstance = Cast<URL5AnimInstance>(Component->GetAnimInstance());
		const bool bRuns = AnimInstance != nullptr && AnimInstance->GetRigInstance() != nullptr;
		Test.TestTrue(TEXT("the component runs the RigLogic 5 anim instance on the mesh's rig"), bRuns);
		Test.AddInfo(FString::Printf(TEXT("component: mesh LOD %d, %d required bones, animation of %.1f s"), Component->GetPredictedLODLevel(), Component->RequiredBones.Num(), Animation->GetPlayLength()));
		Report(TEXT("no input"), Frame);
		Test.TestEqual(TEXT("without an input every bone is at the mesh's reference pose"), Frame.MovedBones, 0);

		// Every control the mapping reads, set on the instance: the rig is evaluated in the ticked frames.
		if (bRuns)
		{
			FRL5SharedRigsTestSeam::GetControlCurves(*Shared->GetMapping(*Mesh, ERL5NameCheck::Compare).Mapping).ForEachElement([AnimInstance](const UE::Anim::FCurveElementIndexed& Control)
			{
				AnimInstance->SetControl(Control.Name, 0.5f);
			});
			Frame = Tick(10, 0.1f);
			Report(TEXT("every control at 0.5"), Frame);
			Test.TestTrue(TEXT("controls set on the instance reach the rig instance"), Frame.Controls > 0);
			Test.TestTrue(TEXT("the rig is evaluated in the ticked frames"), Frame.BlendShapeWeights > 0);
			Test.TestTrue(TEXT("the controls move bones through the rig"), Frame.MovedBones > 0);
			Test.TestTrue(TEXT("the controls drive morph target curves through the rig"), Frame.MorphTargetCurves > 0);
			AnimInstance->ResetControls();
		}

		// The animation alone, 0.4 s a frame, the longest step a world's tick takes: an animation may hold its
		// first seconds at rest.
		{
			FMemMark Mark(FMemStack::Get());
			FBlendedCurve Sampled;
			int32 NumCurves = 0;
			int32 NumNonZeroCurves = 0;
			for (double Time = 0.0; Time < Animation->GetPlayLength() && NumNonZeroCurves == 0; Time += 1.0)
			{
				Sampled.Empty();
				Animation->EvaluateCurveData(Sampled, FAnimExtractContext(Time));
				NumCurves = Sampled.Num();
				Sampled.ForEachElement([&NumNonZeroCurves](const UE::Anim::FCurveElement& Element)
				{
					NumNonZeroCurves += Element.Value != 0.0f ? 1 : 0;
				});
			}
			Test.AddInfo(FString::Printf(TEXT("the animation: %d curves, %d off 0 at the first second that has one"), NumCurves, NumNonZeroCurves));
		}
		Preview->Animation = Animation;
		Frame = Tick(60, 0.4f);
		Report(TEXT("the animation over 60 ticked frames"), Frame);
		Test.TestTrue(TEXT("the animation's curves reach the rig instance"), Frame.Controls > 0);
		Test.TestTrue(TEXT("the animation's curves move bones through the rig"), Frame.MovedBones > 0);
		Test.TestTrue(TEXT("the animation's curves drive morph target curves through the rig"), Frame.MorphTargetCurves > 0);

		// The mesh's last LOD, forced, every control at 0.5 again: the rig evaluates at that LOD, writes fewer
		// joints, and every bone it does not write there keeps the reference pose.
		if (bRuns && Component->GetNumLODs() > 1)
		{
			const int32 MeshLOD = Component->GetNumLODs() - 1;
			const TSharedPtr<const FRL5MeshMapping> Mapping = Shared->GetMapping(*Mesh, ERL5NameCheck::Compare).Mapping;
			Preview->Animation = nullptr;
			FRL5SharedRigsTestSeam::GetControlCurves(*Mapping).ForEachElement([AnimInstance](const UE::Anim::FCurveElementIndexed& Control)
			{
				AnimInstance->SetControl(Control.Name, 0.5f);
			});
			Component->SetForcedLOD(MeshLOD + 1);
			Frame = Tick(10, 0.1f);
			const uint32 RigLOD = AnimInstance->GetRigInstance()->GetLibraryInstance().lod(0u);
			const auto NumWritten = [&Mapping](uint32 LOD, TSet<int32>* OutBones)
			{
				int32 Num = 0;
				for (const FRL5JointMapping& Joint : Mapping->GetLOD(FRL5RigLOD{LOD}).Joints)
				{
					if (Joint.Written != 0)
					{
						++Num;
						if (OutBones != nullptr)
						{
							OutBones->Add(Joint.Bone.GetInt());
						}
					}
				}
				return Num;
			};
			TSet<int32> WrittenBones;
			const int32 NumWrittenHere = NumWritten(RigLOD, &WrittenBones);
			const int32 NumWrittenFinest = NumWritten(0, nullptr);
			int32 NumUnwrittenMoved = 0;
			const TArrayView<const FTransform> BoneSpace = Component->GetBoneSpaceTransformsView();
			for (int32 Bone = 0; Bone < BoneSpace.Num() && Bone < ReferencePose.Num(); ++Bone)
			{
				NumUnwrittenMoved += (!WrittenBones.Contains(Bone) && !BoneSpace[Bone].Equals(ReferencePose[Bone], 1.0e-3)) ? 1 : 0;
			}
			Test.AddInfo(FString::Printf(TEXT("mesh LOD %d of %d forced: rig LOD %u, %d joints written (%d at LOD 0), %d required bones; %d bones the rig does not write there are off the reference pose"),
				Component->GetPredictedLODLevel(), Component->GetNumLODs(), RigLOD, NumWrittenHere, NumWrittenFinest, Component->RequiredBones.Num(), NumUnwrittenMoved));
			Report(TEXT("every control at 0.5 at the forced LOD"), Frame);
			Test.TestEqual(TEXT("the component is at the forced LOD"), Component->GetPredictedLODLevel(), MeshLOD);
			Test.TestEqual(TEXT("the rig evaluates at the mesh LOD's rig LOD"), RigLOD, Mapping->GetRigLOD(FRL5MeshLOD{MeshLOD}).Value);
			Test.TestTrue(TEXT("a coarser LOD writes fewer joints"), NumWrittenHere < NumWrittenFinest);
			Test.TestEqual(TEXT("a bone the rig does not write at the LOD keeps the reference pose"), NumUnwrittenMoved, 0);
			Test.TestTrue(TEXT("the bones the rig moves at the LOD are among the ones it writes there"), Frame.MovedBones <= NumWrittenHere);
		}
		Test.TestTrue(TEXT("every bone and morph target value is finite"), bFinite);

		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
		Mesh->RemoveUserDataOfClass(URL5PreviewUserData::StaticClass());
	}
}

#endif
