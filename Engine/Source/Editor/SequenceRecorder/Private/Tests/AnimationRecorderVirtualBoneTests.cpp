// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationRecorder.h"
#include "Animation/AnimationRecordingSettings.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnimationRecorderSkipsVirtualBonesTest, "Editor.SequenceRecorder.AnimationRecorder.SkipsVirtualBones",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimationRecorderSkipsVirtualBonesTest::RunTest(const FString& Parameters)
{
	UWorld* const World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	const USkeletalMesh* const SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
	if (!TestNotNull(TEXT("Editor world"), World) || !TestNotNull(TEXT("SkeletalCube mesh"), SourceMesh) || !TestNotNull(TEXT("SkeletalCube skeleton"), SourceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()))
	{
		return false;
	}

	// Work on transient copies so the virtual bone does not touch the engine assets
	const TStrongObjectPtr<USkeleton> Skeleton(DuplicateObject<USkeleton>(SourceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), GetTransientPackage()));
	const TStrongObjectPtr<USkeletalMesh> Mesh(DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage()));
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());

	const FReferenceSkeleton& SkeletonRefSkeleton = Skeleton->GetReferenceSkeleton();
	const int32 NumRawBones = SkeletonRefSkeleton.GetRawBoneNum();
	FName VirtualBoneName;
	if (!TestTrue(TEXT("Virtual bone added"), Skeleton->AddNewVirtualBone(SkeletonRefSkeleton.GetBoneName(0), SkeletonRefSkeleton.GetBoneName(NumRawBones - 1), VirtualBoneName)))
	{
		return false;
	}
	TestEqual(TEXT("Mesh reference skeleton holds the virtual bone"), Mesh->GetRefSkeleton().GetNum(), NumRawBones + 1);

	USkeletalMeshComponent* const Component = NewObject<USkeletalMeshComponent>(World->GetCurrentLevel(), NAME_None, RF_Transient);
	Component->SetSkeletalMesh(Mesh.Get());
	Component->RegisterComponentWithWorld(World);
	ON_SCOPE_EXIT
	{
		Component->UnregisterComponent();
		Component->MarkAsGarbage();
	};
	TestEqual(TEXT("Component space transforms include the virtual bone"), Component->GetComponentSpaceTransforms().Num(), NumRawBones + 1);

	TestFalse(TEXT("Virtual bones are not recorded by default (recording settings)"), FAnimationRecordingSettings().bRecordVirtualBones);
	TestFalse(TEXT("Virtual bones are not recorded by default (recorder)"), FAnimationRecorder().bRecordVirtualBones != 0);

	// Records one frame and returns the bone track names of the recorded animation
	auto RecordTrackNames = [&](const bool bRecordVirtualBones)
	{
		const TStrongObjectPtr<UAnimSequence> AnimSequence(NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient));
		AnimSequence->SetSkeleton(Skeleton.Get());

		FAnimationRecorder Recorder;
		Recorder.bRecordTransforms = true;
		Recorder.bRecordVirtualBones = bRecordVirtualBones;
		Recorder.bSetRetargetSourceAsset = false;
		Recorder.bRecordMorphTargets = false;
		Recorder.bRecordAttributeCurves = false;
		Recorder.bRecordMaterialCurves = false;
		Recorder.bSkipCurvesWithZeroValue = false;
		Recorder.bRemoveExcludedCurves = false;
		Recorder.bTransactRecording = false;
		Recorder.StartRecord(Component, AnimSequence.Get());
		Recorder.UpdateRecord(Component, 1.0f / 30.0f);
		Recorder.StopRecord(/*bShowMessage=*/false);

		TArray<FName> TrackNames;
		AnimSequence->GetDataModel()->GetBoneTrackNames(TrackNames);
		return TrackNames;
	};

	const TArray<FName> DefaultTrackNames = RecordTrackNames(/*bRecordVirtualBones=*/false);
	TestFalse(TEXT("Recorded animation has no track for the virtual bone"), DefaultTrackNames.Contains(VirtualBoneName));
	TestEqual(TEXT("Recorded animation has one track per raw bone"), DefaultTrackNames.Num(), NumRawBones);

	const TArray<FName> VirtualBoneTrackNames = RecordTrackNames(/*bRecordVirtualBones=*/true);
	TestTrue(TEXT("With bRecordVirtualBones the recorded animation has a track for the virtual bone"), VirtualBoneTrackNames.Contains(VirtualBoneName));
	TestEqual(TEXT("With bRecordVirtualBones the recorded animation has one track per raw and virtual bone"), VirtualBoneTrackNames.Num(), NumRawBones + 1);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
