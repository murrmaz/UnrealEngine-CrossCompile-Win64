// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "ChooserAnimTestUtils.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "SkeletalMeshEngineData.h"

namespace UE::ChooserCQTests
{
	constexpr int32 NumFrames = 15;
	constexpr float FrameDelta = 1.f / 30.f;
	constexpr float SamePoseToleranceCm = 0.5f;   // chooser-driven pose vs. the same sequence played directly
	constexpr float SamePoseToleranceDeg = 1.f;   // same, per-bone component-space rotation
	constexpr float SamePoseToleranceScale = 0.01f; // same, per-bone component-space scale (any axis)
	constexpr float DifferentPoseMinCm = 5.f;     // MF_Idle vs MF_Run_Fwd differ by far more than this
	constexpr float NotRefPoseMinCm = 1.f;        // an animated pose is not the bind/T pose

	struct FCaseContent
	{
		USkeleton* Skeleton = nullptr;
		USkeletalMesh* Mesh = nullptr;
		UAnimSequence* Idle = nullptr;
		UAnimSequence* Run = nullptr;
	};

	inline bool LoadCaseContent(FAutomationTestBase& Test, FCaseContent& Out)
	{
		Out.Skeleton = LoadObject<USkeleton>(nullptr, MannequinSkeletonPath);
		Out.Mesh = LoadObject<USkeletalMesh>(nullptr, MannequinMeshPath);
		Out.Idle = LoadObject<UAnimSequence>(nullptr, IdleAnimPath);
		Out.Run = LoadObject<UAnimSequence>(nullptr, RunFwdAnimPath);
		Test.TestNotNull(TEXT("SK_Mannequin skeleton loads (run with QAGame)"), Out.Skeleton);
		Test.TestNotNull(TEXT("SKM_Quinn skeletal mesh loads"), Out.Mesh);
		Test.TestNotNull(TEXT("MF_Idle loads"), Out.Idle);
		Test.TestNotNull(TEXT("MF_Run_Fwd loads"), Out.Run);
		// The editor compresses animation data asynchronously; sample only once compressed data is ready.
		for (UAnimSequence* Anim : { Out.Idle, Out.Run })
		{
			if (Anim)
			{
				Anim->WaitOnExistingCompression(true);
				Test.TestTrue(*FString::Printf(TEXT("%s has valid compressed data"), *Anim->GetName()), Anim->IsCompressedDataValid());
			}
		}
		if (Out.Mesh && Out.Skeleton)
		{
			Test.TestTrue(TEXT("SKM_Quinn uses the SK_Mannequin skeleton"), Out.Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() == Out.Skeleton);
		}
		return Out.Skeleton && Out.Mesh && Out.Idle && Out.Run;
	}

	/** Asserts Component is playing Expected through its Chooser Player: node asset, pose equal to Expected played directly,
	 *  pose different from Other played directly, and not the reference pose. */
	inline void AssertPlaying(FAutomationTestBase& Test, const FString& Who, USkeletalMeshComponent* Component, UAnimSequence* Expected,
		USkeletalMeshComponent* ExpectedControl, USkeletalMeshComponent* OtherControl)
	{
		UAnimationAsset* Playing = GetChooserPlayerAsset(Component);
		// Identity, not short name: a same-named asset from another package must not pass.
		Test.TestTrue(*FString::Printf(TEXT("%s: Chooser Player is playing %s (got %s)"), *Who, *Expected->GetPathName(), *GetPathNameSafe(Playing)),
			Playing == Expected);

		// Pose both controls at the chooser node's own play time, so the comparison is frame-exact.
		const float PlayTime = GetChooserPlayerTime(Component);
		Test.AddInfo(FString::Printf(TEXT("%s: chooser player time %.3fs world time %.3f tickreg=%d tickenabled=%d begunplay=%d"), *Who, PlayTime,
			Component->GetWorld()->GetTimeSeconds(), Component->PrimaryComponentTick.IsTickFunctionRegistered(), Component->PrimaryComponentTick.IsTickFunctionEnabled(), Component->GetWorld()->HasBegunPlay()));
		Test.TestGreaterThan(*FString::Printf(TEXT("%s: Chooser Player playback time advances (s)"), *Who), PlayTime, 0.1f);
		// ... on every tick: callers tick NumFrames frames of FrameDelta (TickWorld) before this, so a player that stalls for even
		// one of them ends short of the full time. The controls are posed at PlayTime, so the pose checks alone cannot see a stall.
		Test.TestEqual(*FString::Printf(TEXT("%s: Chooser Player played every ticked frame (s)"), *Who), PlayTime, NumFrames * FrameDelta, 0.5f * FrameDelta);
		PoseControlAt(ExpectedControl, FMath::Max(PlayTime, 0.f));
		PoseControlAt(OtherControl, FMath::Max(PlayTime, 0.f));
		const float ToExpected = MaxBoneTranslationDelta(Component, ExpectedControl);
		const float ToExpectedDeg = MaxBoneRotationDeltaDeg(Component, ExpectedControl);
		const float ToExpectedScale = MaxBoneScaleDelta(Component, ExpectedControl);
		const float ToOther = MaxBoneTranslationDelta(Component, OtherControl);
		const float FromRef = MaxDeltaFromRefPose(Component);
		Test.AddInfo(FString::Printf(TEXT("%s: controls playing=%d/%d pos=%.3f/%.3f from-ref=%.3f/%.3f"), *Who,
			ExpectedControl->IsPlaying(), OtherControl->IsPlaying(), ExpectedControl->GetPosition(), OtherControl->GetPosition(),
			MaxDeltaFromRefPose(ExpectedControl), MaxDeltaFromRefPose(OtherControl)));
		Test.AddInfo(FString::Printf(TEXT("%s: max bone delta to %s=%.3fcm, to other=%.3fcm, from ref pose=%.3fcm"),
			*Who, *Expected->GetName(), ToExpected, ToOther, FromRef));
		Test.TestLessThan(*FString::Printf(TEXT("%s: pose matches %s played directly (max bone delta cm)"), *Who, *Expected->GetName()),
			ToExpected, SamePoseToleranceCm);
		Test.AddInfo(FString::Printf(TEXT("%s: max bone rotation delta to %s=%.4fdeg, scale delta=%.5f"), *Who, *Expected->GetName(), ToExpectedDeg, ToExpectedScale));
		Test.TestLessThan(*FString::Printf(TEXT("%s: pose rotations match %s played directly (max bone delta deg)"), *Who, *Expected->GetName()),
			ToExpectedDeg, SamePoseToleranceDeg);
		Test.TestLessThan(*FString::Printf(TEXT("%s: pose scales match %s played directly (max bone scale delta)"), *Who, *Expected->GetName()),
			ToExpectedScale, SamePoseToleranceScale);
		Test.TestGreaterThan(*FString::Printf(TEXT("%s: pose differs from the other animation (max bone delta cm)"), *Who),
			ToOther, DifferentPoseMinCm);
		Test.TestGreaterThan(*FString::Printf(TEXT("%s: pose is animated, not the reference/T pose (max bone delta cm)"), *Who),
			FromRef, NotRefPoseMinCm);
	}
}

