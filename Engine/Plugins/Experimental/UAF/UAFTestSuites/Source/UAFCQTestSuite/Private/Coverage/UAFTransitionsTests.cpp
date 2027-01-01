// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS
#if WITH_EDITOR

#include "UAFCoverageCommon.h"

#include "CQTest.h"
#include "UAFEvalHarness.h"

#include "AnimNextTest.h"
#include "BindableValue/UAFBindableTypes.h"
#include "AlphaBlend.h"
#include "Engine/SkeletalMesh.h"
#include "ReferenceSkeleton.h"
#include "SkeletalMeshEngineData.h"
#include "UAF/AnimNodeCore/UAFTransitionDesc.h"
#include "UAF/AnimNodes/UAFAssetPlayerNode.h"
#include "UAF/AnimNodes/UAFBlendByBoolNode.h"
#include "UAF/AnimNodes/UAFBlendProfileTransitionNode.h"
#include "UAF/AnimNodes/UAFBlendStackNode.h"
#include "UAF/AnimNodes/UAFSequencePlayerNode.h"
#include "UAF/AnimNodes/UAFSimpleTransitionNode.h"
#include "UAF/AnimNodes/UAFTimedTransitionNode.h"
#include "UObject/UnrealType.h"

namespace UE::UAF::Coverage::Transitions
{
	using namespace UE::UAF::Coverage::Eval;

	static const FName ProbeBone(TEXT("pelvis"));
	static const TCHAR* SwitchVar = TEXT("CovSwitch");

	// The mannequin bind pelvis sits at X = 0, so clips A and B may not key X = 0.
	// Otherwise a lost clip or a null pose reads as a correctly played clip.
	static constexpr double ClipAX = -40.0;
	static constexpr double ClipBX = 60.0;
	static constexpr double ClipSpan = ClipBX - ClipAX;

	// The bool is evaluated every update, so a later change of CovSwitch starts a new transition.
	static FDesc MakeSwitch(UUAFSystem* InSystem, const FDesc& InFalse, const FDesc& InTrue, const TInstancedStruct<UE::UAF::FUAFTransitionDesc>& InTransition)
	{
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFBlendByBoolNodeDesc>();
		UE::UAF::FUAFBlendByBoolNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFBlendByBoolNodeDesc>();
		Desc.BoolValue = false;
		Desc.BoolValue.SetBinding(MakeVariableBinding(SwitchVar, InSystem));
		Desc.EvaluationFrequency = UE::UAF::EBlendStackEvaluationFrequency::OnUpdate;
		Desc.FalseNode.SetBase(InFalse);
		Desc.TrueNode.SetBase(InTrue);
		Desc.Transition = InTransition;
		return DescStruct;
	}

	static TInstancedStruct<UE::UAF::FUAFTransitionDesc> MakeSimpleLinear(float InDuration)
	{
		TInstancedStruct<UE::UAF::FUAFTransitionDesc> Transition;
		Transition.InitializeAs<UE::UAF::FUAFSimpleTransitionDesc>();
		UE::UAF::FUAFSimpleTransitionDesc& Desc = Transition.GetMutable<UE::UAF::FUAFSimpleTransitionDesc>();
		Desc.Duration = InDuration;
		Desc.BlendOption = FBindableEnum(EAlphaBlendOption::Linear);
		return Transition;
	}

	static double MaxAbsDifference(TConstArrayView<double> InA, TConstArrayView<double> InB)
	{
		double MaxDifference = 0.0;
		for (int32 Index = 0; Index < InA.Num() && Index < InB.Num(); ++Index)
		{
			MaxDifference = FMath::Max(MaxDifference, FMath::Abs(InA[Index] - InB[Index]));
		}
		return MaxDifference;
	}

// The transitions are driven by a Blend By Bool or an Asset Player bound to Input variables, so every switch goes through the runtime variable path.
TEST_CLASS_WITH_FLAGS(FUAFTransitionsTests, "Animation.UAF.Coverage.Transitions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
{
	USkeletalMesh* Mesh = nullptr;

	BEFORE_EACH()
	{
		Mesh = UE::UAF::Coverage::Eval::LoadMannequinMesh();
		if (Mesh == nullptr)
		{
			ASSERT_FAIL(TEXT("Engine mannequin TutorialTPP must load"));
		}
		const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
		const int32 ProbeIndex = RefSkeleton.FindBoneIndex(ProbeBone);
		ASSERT_THAT(IsTrue(ProbeIndex != INDEX_NONE, FString::Printf(TEXT("mannequin has the probe bone %s"), *ProbeBone.ToString())));
		const double RefProbeX = RefSkeleton.GetRefBonePose()[ProbeIndex].GetTranslation().X;
		ASSERT_THAT(IsTrue(FMath::Abs(RefProbeX - ClipAX) > 10.0 && FMath::Abs(RefProbeX - ClipBX) > 10.0,
			FString::Printf(TEXT("bind pelvis X %f differs from clip A (%f) and clip B (%f)"), RefProbeX, ClipAX, ClipBX)));
	}

	AFTER_EACH()
	{
		UE::UAF::Coverage::Eval::ReleaseTestObjects();
		UE::UAF::Tests::FUtils::CleanupAfterTests();
	}

	// CovID: G2-113 - New transition mid-blend makes running one the source
	TEST_METHOD(Simple_RetransitionMidBlend_IsContinuousAndSettles)
	{
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* ClipA = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(ClipAX, 0.0, 0.0));
		UAnimSequence* ClipB = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(ClipBX, 0.0, 0.0));

		const float DeltaTime = 0.025f;
		const float Duration = 0.3f;
		const int32 FirstBlendTicks = 4;
		const int32 SecondBlendTicks = 24;

		UUAFSystem* System = nullptr;
		bool bVarsOk = true;
		FString Error = BuildSystem([&](UUAFSystem* InSystem)
		{
			bVarsOk &= AddInputVariable(InSystem, FAnimNextParamType::GetType<bool>(), SwitchVar, TEXT("False"));
			return MakeSwitch(InSystem, MakeSequencePlayer(ClipA), MakeSequencePlayer(ClipB), MakeSimpleLinear(Duration));
		}, System);
		ASSERT_THAT(AreEqual(FString(), Error));
		ASSERT_THAT(IsTrue(bVarsOk, TEXT("Input variables created")));

		FCoverageRunner Runner;
		ASSERT_THAT(AreEqual(FString(), Runner.Start(System, Mesh)));
		Runner.Tick(DeltaTime, 4);
		const FCoveragePose Settled = Runner.Read();
		ASSERT_THAT(IsTrue(Settled.bValid, TEXT("system evaluated before the switch")));
		ASSERT_THAT(IsNear(ClipAX, Settled.BoneTranslation(ProbeBone).X, 0.05, TEXT("playing clip A before the switch")));

		TArray<double> PelvisX;
		PelvisX.Add(Settled.BoneTranslation(ProbeBone).X);

		// Every recorded frame must come from a fresh evaluation.
		// Otherwise a stalled System passes the continuity check.
		auto RecordFrame = [&Runner, &PelvisX]() -> bool
		{
			const FCoveragePose Pose = Runner.Read();
			PelvisX.Add(Pose.BoneTranslation(ProbeBone).X);
			return Pose.bValid;
		};

		// The transition advances on the tick that creates it, so after N ticks a linear blend has weight N * dt / Duration.
		const double WeightStep = double(DeltaTime) / double(Duration);
		ASSERT_THAT(IsTrue(Runner.SetInput(SwitchVar, System, true), TEXT("set CovSwitch = true")));
		for (int32 Frame = 1; Frame <= FirstBlendTicks; ++Frame)
		{
			Runner.Tick(DeltaTime);
			ASSERT_THAT(IsTrue(RecordFrame(), FString::Printf(TEXT("A->B frame %d: output pose updated"), Frame)));
			const double Expected = ClipAX + ClipSpan * Frame * WeightStep;
			ASSERT_THAT(IsNear(Expected, PelvisX.Last(), 0.5, FString::Printf(TEXT("A->B frame %d: X = %f (expected %f)"), Frame, PelvisX.Last(), Expected)));
		}
		const double FirstBlendWeight = FirstBlendTicks * WeightStep;
		const double MidBlend = PelvisX.Last();
		ASSERT_THAT(IsNear(ClipAX + ClipSpan * FirstBlendWeight, MidBlend, 0.5,
			FString::Printf(TEXT("0.1 s into the 0.3 s A->B blend X = %f (expected %f)"), MidBlend, ClipAX + ClipSpan * FirstBlendWeight)));

		ASSERT_THAT(IsTrue(Runner.SetInput(SwitchVar, System, false), TEXT("set CovSwitch = false")));
		for (int32 Frame = 0; Frame < SecondBlendTicks; ++Frame)
		{
			Runner.Tick(DeltaTime);
			ASSERT_THAT(IsTrue(RecordFrame(), FString::Printf(TEXT("B->A frame %d: output pose updated"), Frame)));
		}

		// The running A->B blend keeps advancing as the source of B->A, so X first rises above the mid-blend value.
		// A frozen source or a reversed A->B alpha drops below it on the first frame instead.
		const int32 FirstAfterSwitch = 1 + FirstBlendTicks;
		ASSERT_THAT(IsTrue(PelvisX[FirstAfterSwitch] > MidBlend + 1.0 && PelvisX[FirstAfterSwitch + 1] > PelvisX[FirstAfterSwitch] + 1.0,
			FString::Printf(TEXT("after the switch X rises from %f to %f then %f (source still blending toward B)"), MidBlend, PelvisX[FirstAfterSwitch], PelvisX[FirstAfterSwitch + 1])));

		// Both blends are linear, so frame K after the switch is A + Span * (A->B weight) * (B->A source weight).
		// This also pins the second blend's own 0.3 s duration.
		for (int32 Frame = 1; Frame <= SecondBlendTicks; ++Frame)
		{
			const double RunningBlendWeight = FMath::Min(1.0, FirstBlendWeight + Frame * WeightStep);
			const double SourceWeight = FMath::Max(0.0, 1.0 - Frame * WeightStep);
			const double Expected = ClipAX + ClipSpan * RunningBlendWeight * SourceWeight;
			const double Actual = PelvisX[FirstBlendTicks + Frame];
			ASSERT_THAT(IsNear(Expected, Actual, 0.5, FString::Printf(TEXT("B->A frame %d: X = %f (expected %f)"), Frame, Actual, Expected)));
		}

		// A full-range linear blend moves the span over 0.3 s.
		// No frame may step more than that blend's per-frame amount plus 10 percent.
		const double MaxAllowedStep = ClipSpan * WeightStep * 1.1;
		double MaxStep = 0.0;
		for (int32 Index = 1; Index < PelvisX.Num(); ++Index)
		{
			MaxStep = FMath::Max(MaxStep, FMath::Abs(PelvisX[Index] - PelvisX[Index - 1]));
		}
		ASSERT_THAT(IsTrue(MaxStep <= MaxAllowedStep, FString::Printf(TEXT("max per-frame pelvis step %f cm (allowed %f) - a pop would exceed it"), MaxStep, MaxAllowedStep)));

		ASSERT_THAT(IsNear(ClipAX, PelvisX.Last(), 0.05, FString::Printf(TEXT("settled X = %f"), PelvisX.Last())));
	}

	// CovID: G2-020 - Sequence Player Sequence field has no bind chip; Asset Player Asset field is bindable
	TEST_METHOD(SequencePlayerSequence_NotBindable_AssetPlayerAsset_Bindable)
	{
		const FProperty* SequenceProperty = UE::UAF::FUAFSequencePlayerNodeDesc::StaticStruct()->FindPropertyByName(TEXT("Sequence"));
		ASSERT_THAT(IsNotNull(SequenceProperty, TEXT("Sequence Player has a Sequence property")));
		ASSERT_THAT(IsTrue(SequenceProperty != nullptr && SequenceProperty->IsA<FObjectPropertyBase>(), TEXT("Sequence Player Sequence is a plain object property (no binding)")));
		const FProperty* AssetProperty = UE::UAF::FUAFAssetPlayerNodeDesc::StaticStruct()->FindPropertyByName(TEXT("Asset"));
		ASSERT_THAT(IsNotNull(AssetProperty, TEXT("Asset Player has an Asset property")));
		const FStructProperty* AssetStructProperty = CastField<FStructProperty>(AssetProperty);
		ASSERT_THAT(IsTrue(AssetStructProperty != nullptr && AssetStructProperty->Struct != nullptr && AssetStructProperty->Struct->IsChildOf(FBindableValueBase::StaticStruct()),
			TEXT("Asset Player Asset is a bindable value")));
	}

	// CovID: G2-020 - Asset Player bound to object variable swaps clip with Transition
	TEST_METHOD(AssetPlayer_BoundClipVariable_SwapsWithDefaultTransition)
	{
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* ClipA = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(ClipAX, 0.0, 0.0));
		UAnimSequence* ClipB = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(ClipBX, 0.0, 0.0));
		const TCHAR* const ClipVar = TEXT("CovClip");
		const float DeltaTime = 0.025f;
		// The default transition matches the Anim Blueprint Blend Poses by Bool default: 0.1 s through Hermite-Cubic.
		// The value is pinned here rather than read from UAFTransitionDesc.h, so a drift of the default fails this test.
		const float DefaultDuration = 0.1f;

		UUAFSystem* System = nullptr;
		bool bVarsOk = true;
		ASSERT_THAT(AreEqual(FString(), BuildSystem([&](UUAFSystem* InSystem)
		{
			bVarsOk &= AddInputVariable(InSystem, FAnimNextParamType::GetType<TObjectPtr<UAnimSequence>>(), ClipVar, TEXT("None"));
			FDesc DescStruct;
			DescStruct.InitializeAs<UE::UAF::FUAFAssetPlayerNodeDesc>();
			UE::UAF::FUAFAssetPlayerNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFAssetPlayerNodeDesc>();
			Desc.Asset.SetBinding(MakeVariableBinding(ClipVar, InSystem));
			return DescStruct;
		}, System)));
		ASSERT_THAT(IsTrue(bVarsOk, TEXT("Input variables created")));

		FCoverageRunner Runner;
		ASSERT_THAT(AreEqual(FString(), Runner.Start(System, Mesh)));
		ASSERT_THAT(IsTrue(Runner.SetInput(ClipVar, System, TObjectPtr<UAnimSequence>(ClipA)), TEXT("set Clip = A")));
		Runner.Tick(DeltaTime, 12);
		const FCoveragePose PlayingA = Runner.Read();
		ASSERT_THAT(IsTrue(PlayingA.bValid, TEXT("output pose updated while playing clip A")));
		ASSERT_THAT(IsNear(ClipAX, PlayingA.BoneTranslation(ProbeBone).X, 0.05, TEXT("playing clip A")));

		ASSERT_THAT(IsTrue(Runner.SetInput(ClipVar, System, TObjectPtr<UAnimSequence>(ClipB)), TEXT("set Clip = B")));
		for (int32 Frame = 1; Frame <= 8; ++Frame)
		{
			Runner.Tick(DeltaTime);
			const FCoveragePose Pose = Runner.Read();
			ASSERT_THAT(IsTrue(Pose.bValid, FString::Printf(TEXT("swap frame %d: output pose updated"), Frame)));
			const float Alpha = FMath::Min(1.0f, float(Frame) * DeltaTime / DefaultDuration);
			const double Expected = ClipAX + ClipSpan * HermiteCubic(Alpha);
			const double Actual = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(Expected, Actual, 0.5, FString::Printf(TEXT("%.3f s after the swap X = %f (expected %f for a 0.1 s Hermite-Cubic blend)"), Frame * DeltaTime, Actual, Expected)));
		}
	}

	// Flips the CovSwitch bool from false to true after InPreTicks frames.
	// Appends the pelvis X of each of the InPostTicks frames after the flip to OutX.
	// Returns an empty string on success, otherwise the error.
	FString RecordSwitch(const TInstancedStruct<UE::UAF::FUAFTransitionDesc>& InTransition, UAnimSequence* InFalseClip, UAnimSequence* InTrueClip,
		float InDeltaTime, int32 InPreTicks, int32 InPostTicks, TArray<double>& OutX)
	{
		UUAFSystem* System = nullptr;
		bool bVarsOk = true;
		FString Error = BuildSystem([&](UUAFSystem* InSystem)
		{
			bVarsOk &= AddInputVariable(InSystem, FAnimNextParamType::GetType<bool>(), SwitchVar, TEXT("False"));
			return MakeSwitch(InSystem, MakeSequencePlayer(InFalseClip), MakeSequencePlayer(InTrueClip), InTransition);
		}, System);
		if (!Error.IsEmpty())
		{
			return Error;
		}
		if (!bVarsOk)
		{
			return TEXT("Could not create the CovSwitch Input variable");
		}
		FCoverageRunner Runner;
		Error = Runner.Start(System, Mesh);
		if (!Error.IsEmpty())
		{
			return Error;
		}
		Runner.Tick(InDeltaTime, InPreTicks);
		if (!Runner.SetInput(SwitchVar, System, true))
		{
			return TEXT("Could not set the CovSwitch Input variable");
		}
		for (int32 Frame = 0; Frame < InPostTicks; ++Frame)
		{
			Runner.Tick(InDeltaTime);
			const FCoveragePose Pose = Runner.Read();
			if (!Pose.bValid)
			{
				return FString::Printf(TEXT("frame %d: output pose not updated"), Frame);
			}
			OutX.Add(Pose.BoneTranslation(ProbeBone).X);
		}
		return FString();
	}

	// Records the same switch three times: a profile-less Blend Profile Transition with InProfilePhaseSync, and Simple
	// Transitions without and with Continuous Phase Sync.
	// Source and Target both encode their normalized time in the pelvis X.
	// Their lengths differ, so phase sync changes the blended pelvis X.
	// Returns an empty string on success, otherwise the error.
	FString RecordPhaseSyncSeries(
		UE::UAF::EUAFTimedTransitionPhaseSync InProfilePhaseSync,
		TArray<double>& OutProfileX,
		TArray<double>& OutSimpleNoneX,
		TArray<double>& OutSimpleSyncX)
	{
		const float DeltaTime = 0.025f;
		const int32 PreTicks = 14;
		const int32 PostTicks = 10;

		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* Source = MakeTimeProbeSequence(EngineData.GetSkeleton(), ProbeBone, 1.0f, 100.0f, true);
		UAnimSequence* Target = MakeKeyedSequence(EngineData.GetSkeleton(), 21, 30,
			{ FBoneKeySpec{ ProbeBone, [](float InAlpha) { return FVector(100.0 * InAlpha, 0.0, 0.0); }, nullptr } });

		auto MakeSimple = [](UE::UAF::EUAFTimedTransitionPhaseSync InSync)
		{
			TInstancedStruct<UE::UAF::FUAFTransitionDesc> Transition = MakeSimpleLinear(0.3f);
			Transition.GetMutable<UE::UAF::FUAFSimpleTransitionDesc>().PhaseSync = FBindableEnum(InSync);
			return Transition;
		};

		TInstancedStruct<UE::UAF::FUAFTransitionDesc> Profile;
		UE::UAF::FUAFBlendProfileTransitionDesc* ProfileDesc = InitializeByReflection<UE::UAF::FUAFBlendProfileTransitionDesc>(Profile, TEXT("/Script/UAFAnimNode.UAFBlendProfileTransitionDesc"));
		if (ProfileDesc == nullptr)
		{
			return TEXT("Blend Profile Transition desc struct not found");
		}
		ProfileDesc->Duration = 0.3f;
		ProfileDesc->BlendOption = FBindableEnum(EAlphaBlendOption::Linear);
		ProfileDesc->PhaseSync = FBindableEnum(InProfilePhaseSync);
		ProfileDesc->BlendProfile.SetConstantValue(nullptr);

		FString Error = RecordSwitch(Profile, Source, Target, DeltaTime, PreTicks, PostTicks, OutProfileX);
		if (Error.IsEmpty())
		{
			Error = RecordSwitch(MakeSimple(UE::UAF::EUAFTimedTransitionPhaseSync::None), Source, Target, DeltaTime, PreTicks, PostTicks, OutSimpleNoneX);
		}
		if (Error.IsEmpty())
		{
			Error = RecordSwitch(MakeSimple(UE::UAF::EUAFTimedTransitionPhaseSync::Continuous), Source, Target, DeltaTime, PreTicks, PostTicks, OutSimpleSyncX);
		}
		if (Error.IsEmpty() && (OutProfileX.Num() != PostTicks || OutSimpleNoneX.Num() != PostTicks || OutSimpleSyncX.Num() != PostTicks))
		{
			Error = FString::Printf(TEXT("expected %d frames per series, got %d / %d / %d"), PostTicks, OutProfileX.Num(), OutSimpleNoneX.Num(), OutSimpleSyncX.Num());
		}
		return Error;
	}

	// CovID: G2-129 - Blend Profile transition without a profile behaves as a Simple Transition (Phase Sync None)
	// It holds with or without the UE-415795 fix. The Continuous case is in BlendProfileTransition_NoProfile_HonoursPhaseSync_KnownBug.
	TEST_METHOD(BlendProfileTransition_NoProfile_PhaseSyncNone_BehavesAsSimple)
	{
		TArray<double> ProfileX;
		TArray<double> SimpleNoneX;
		TArray<double> SimpleSyncX;
		ASSERT_THAT(AreEqual(FString(), RecordPhaseSyncSeries(UE::UAF::EUAFTimedTransitionPhaseSync::None, ProfileX, SimpleNoneX, SimpleSyncX)));

		// Control: Continuous Phase Sync visibly changes a Simple Transition on these clips, by about 29 cm.
		const double SyncVsNone = MaxAbsDifference(SimpleSyncX, SimpleNoneX);
		ASSERT_THAT(IsTrue(SyncVsNone > 10.0, FString::Printf(TEXT("control: Simple with Continuous sync differs from Simple without sync (max diff %f)"), SyncVsNone)));

		const double ProfileVsNone = MaxAbsDifference(ProfileX, SimpleNoneX);
		ASSERT_THAT(IsTrue(ProfileVsNone < 0.05, FString::Printf(TEXT("profile-less Blend Profile (Phase Sync None) == Simple without sync (max diff %f)"), ProfileVsNone)));
	}

#if UAF_COVERAGE_KNOWN_BUGS
	// CovID: G2-129 - KNOWN BUG (UE-415795): the Blend Profile Transition shows an editable Phase Sync field but ignores it.
	// Symptom: with no profile and Phase Sync Continuous, the transition blends exactly like a Simple Transition without sync.
	// Suspected cause: FUAFBlendProfileTransitionDesc::CreateInstance does not forward PhaseSync on either branch:
	// with no profile it makes FUAFSimpleTransitionNode without it, and FUAFBlendProfileTransitionNode takes no Phase Sync.
	// Repro: Blend By Bool between two clips of different lengths, Blend Profile Transition with no profile and Phase Sync Continuous; the target does not start phase matched.
	// Expected once fixed: the profile-less Blend Profile Transition matches a Simple Transition with the same Phase Sync.
	TEST_METHOD(BlendProfileTransition_NoProfile_HonoursPhaseSync_KnownBug)
	{
		TArray<double> ProfileX;
		TArray<double> SimpleNoneX;
		TArray<double> SimpleSyncX;
		ASSERT_THAT(AreEqual(FString(), RecordPhaseSyncSeries(UE::UAF::EUAFTimedTransitionPhaseSync::Continuous, ProfileX, SimpleNoneX, SimpleSyncX)));

		// Without this control, a Phase Sync that stopped doing anything would make all three series match and pass as fixed.
		const double SyncVsNone = MaxAbsDifference(SimpleSyncX, SimpleNoneX);
		ASSERT_THAT(IsTrue(SyncVsNone > 10.0, FString::Printf(TEXT("control: Simple with Continuous sync differs from Simple without sync (max diff %f)"), SyncVsNone)));

		const double ProfileVsSync = MaxAbsDifference(ProfileX, SimpleSyncX);
		ASSERT_THAT(IsTrue(ProfileVsSync < 0.05, FString::Printf(TEXT("profile-less Blend Profile (Phase Sync Continuous) == Simple with Continuous sync (max diff %f)"), ProfileVsSync)));
	}
#endif // UAF_COVERAGE_KNOWN_BUGS
};

} // namespace UE::UAF::Coverage::Transitions

#endif // WITH_EDITOR
#endif // WITH_DEV_AUTOMATION_TESTS
