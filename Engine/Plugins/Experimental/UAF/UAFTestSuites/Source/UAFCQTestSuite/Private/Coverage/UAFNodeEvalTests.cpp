// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS
#if WITH_EDITOR

#include "UAFCoverageCommon.h"

#include "CQTest.h"
#include "UAFEvalHarness.h"

#include "AnimNextTest.h"
#include "Animation/AnimationPoseData.h"
#include "BonePose.h"
#include "Misc/MemStack.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Templates/Tuple.h"
#include "Animation/BlendSpace1D.h"
#include "BlendSpaceController.h"
#include "BlendSpaceScriptingLibrary.h"
#include "SkeletalMeshEngineData.h"
#include "UAF/AnimNodeCore/UAFAnimNodeConfig.h"
#include "UAF/AnimNodes/UAFApplyAdditiveNode.h"
#include "UAF/AnimNodes/UAFBlendByBoolNode.h"
#include "UAF/AnimNodes/UAFBlendSpacePlayerNode.h"
#include "UAF/AnimNodes/UAFSimpleTransitionNode.h"
#include "UAF/AnimNodes/UAFMakeDynamicAdditiveNode.h"
#include "UAF/AnimNodes/UAFScalePlayRateNode.h"
#include "UAF/AnimNodes/UAFTwoWayBlendNode.h"
#include "UAF/AbstractSkeleton/AbstractSkeletonLabelBinding.h"
#include "UAF/AbstractSkeleton/AbstractSkeletonSetBinding.h"
#include "UAF/AnimOpCore/UAFAnimOpValueEvaluator.h"
#include "UAF/ValueRuntime/BoneTransformType.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAF::Coverage::NodeEval
{
	using namespace UE::UAF::Coverage::Eval;

	static const FName ProbeBone(TEXT("pelvis"));
	static const FName RotBone(TEXT("spine_01"));

	static FDesc MakeScalePlayRate(const FDesc& InInput, float InRate)
	{
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFScalePlayRateNodeDesc>();
		UE::UAF::FUAFScalePlayRateNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFScalePlayRateNodeDesc>();
		Desc.PlayRateMultiplier = InRate;
		Desc.Input = InInput;
		return DescStruct;
	}

	static FDesc MakeApplyAdditive(const FDesc& InBase, const FDesc& InAdditive, float InWeight)
	{
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFApplyAdditiveNodeDesc>();
		UE::UAF::FUAFApplyAdditiveNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFApplyAdditiveNodeDesc>();
		Desc.BaseNode.SetBase(InBase);
		Desc.AdditiveNode.SetBase(InAdditive);
		Desc.AdditiveWeight = InWeight;
		return DescStruct;
	}

	static FDesc MakeDynamicAdditive(const FDesc& InBase, const FDesc& InSource)
	{
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFMakeDynamicAdditiveNodeDesc>();
		UE::UAF::FUAFMakeDynamicAdditiveNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFMakeDynamicAdditiveNodeDesc>();
		Desc.BaseNode.SetBase(InBase);
		Desc.SourceNode.SetBase(InSource);
		return DescStruct;
	}

	// Builds a transient 1D blend space on the X axis range [0, 100].
	// BlendParameters is protected, so the axis is pinned through checked reflection rather than relying on the FBlendParameter defaults.
	// Returns nullptr when BlendParameters is missing or retyped, or when the blend space controller refuses a sample,
	// so callers fail loudly instead of running on an unpinned axis or a blend space with missing samples.
	static UBlendSpace1D* MakeBlendSpace1D(USkeleton* InSkeleton, const TArray<TPair<UAnimSequence*, float>>& InSamples)
	{
		UBlendSpace1D* BlendSpace = KeepAlive(NewObject<UBlendSpace1D>(GetTransientPackage(), NAME_None, RF_Transient));
		BlendSpace->SetSkeleton(InSkeleton);
		FBlendParameter* AxisX = FindStructMember<FBlendParameter>(UBlendSpace::StaticClass(), BlendSpace, TEXT("BlendParameters"));
		if (AxisX == nullptr)
		{
			return nullptr;
		}
		AxisX->Min = 0.0f;
		AxisX->Max = 100.0f;
		AxisX->GridNum = 4;
		UBlendSpaceController* Controller = UBlendSpaceScriptingLibrary::GetController(BlendSpace);
		if (Controller == nullptr)
		{
			return nullptr;
		}
		for (const TPair<UAnimSequence*, float>& Sample : InSamples)
		{
			if (Controller->AddAnimationSample(Sample.Key, FVector(Sample.Value, 0.0, 0.0), /*bSetupUndoRedo*/ false) == INDEX_NONE)
			{
				return nullptr;
			}
		}
		BlendSpace->ValidateSampleData();
		BlendSpace->ResampleData();
		return BlendSpace;
	}

	static FDesc MakeBlendSpacePlayer(UBlendSpace* InBlendSpace, float InX)
	{
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFBlendSpacePlayerNodeDesc>();
		UE::UAF::FUAFBlendSpacePlayerNodeDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFBlendSpacePlayerNodeDesc>();
		Desc.BlendSpace.SetConstantValue(InBlendSpace);
		Desc.XAxisSamplePoint = InX;
		Desc.LoopMode = FBindableEnum(UE::UAF::EAnimAssetLoopMode::ForceLoop);
		return DescStruct;
	}

	// Returns the bone transform type a newly built value evaluator resolves from UAF.ForceBoneTransformType.
	// The evaluator maps the CVar to a type only in its constructor. Run Anim Node evaluation (EvaluateValues in
	// UAFAnimNodeUpdate.cpp) builds a new evaluator through that constructor on every evaluation, and none of the nodes in
	// these trees push a type of their own, so this is the type the tree evaluation runs with under the same CVar value.
	// Unset when the evaluator cannot be built.
	static TOptional<EBoneTransformType> ResolveEvaluatorBoneTransformType(USkeleton* InSkeleton)
	{
		TStrongObjectPtr<UAbstractSkeletonSetBinding> Binding(NewObject<UAbstractSkeletonSetBinding>(GetTransientPackage(), NAME_None, RF_Transient));
		Binding->SetSkeleton(InSkeleton);
		// In the editor, SetSkeleton registers delegates on the shared mannequin skeleton that destroying the binding does not remove
		ON_SCOPE_EXIT
		{
			Binding->SetSkeleton(nullptr);
		};
		TStrongObjectPtr<UAbstractSkeletonLabelBinding> Labels(NewObject<UAbstractSkeletonLabelBinding>(GetTransientPackage(), NAME_None, RF_Transient));
		TOptional<FUAFAnimOpValueEvaluationContext> RootContext = FUAFAnimOpValueEvaluationContext::Create(Binding.Get(), Labels.Get(), nullptr, NAME_None);
		if (!RootContext.IsSet())
		{
			return {};
		}
		FMemMark Mark(FMemStack::Get());
		const FUAFAnimOpValueEvaluator Evaluator(nullptr, MoveTemp(*RootContext), 0);
		return Evaluator.GetActiveEvaluationContext().GetBoneTransformType();
	}

// Numeric pose coverage for Sequence Player, Loop Mode, Scale Play Rate, Two Way Blend, Blend Space Player, Attribute Set, forced bone transform types and anim node clusters.
// Systems run on a real UUAFComponent in a transient game world (see UAFEvalHarness.h).
TEST_CLASS(FUAFNodeEvalTests, "Animation.UAF.Coverage.NodeEval")
{
	USkeletalMesh* Mesh = nullptr;

	BEFORE_EACH()
	{
		Mesh = UE::UAF::Coverage::Eval::LoadMannequinMesh();
		ASSERT_THAT(IsNotNull(Mesh, TEXT("Engine mannequin TutorialTPP must load")));
	}

	AFTER_EACH()
	{
		UE::UAF::Coverage::Eval::ReleaseTestObjects();
		UE::UAF::Tests::FUtils::CleanupAfterTests();
	}

	// CovID: G2-002 - Run Anim Node keeps Sequence Player time across frames (no restart per tick)
	// CovID: G2-015 - Sequence Player samples clip pose at time t vs reference (numerical)
	TEST_METHOD(SequencePlayer_TimeAccumulatesAcrossFrames_AndSamplesKeyedPose)
	{
		// pelvis X encodes sampled time (100 cm/s); spine_01 yaws 0 -> 90 deg over the 1 s clip
		UAnimSequence* Sequence = MakeKeyedSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 30, 30,
			{
				FBoneKeySpec{ ProbeBone, [](float A) { return FVector(A * 100.0, 0.0, 0.0); }, nullptr },
				FBoneKeySpec{ RotBone, nullptr, [](float A) { return FQuat(FVector::UpVector, FMath::DegreesToRadians(90.0f * A)); } }
			});
		ASSERT_THAT(IsNotNull(Sequence));

		UUAFSystem* System = nullptr;
		FString Error = BuildSystem(MakeSequencePlayer(Sequence), System);
		ASSERT_THAT(AreEqual(FString(), Error));

		FCoverageRunner Runner;
		Error = Runner.Start(System, Mesh);
		ASSERT_THAT(AreEqual(FString(), Error));

		// 10 x 0.033 s -> 0.33 s accumulated
		Runner.Tick(0.033f, 10);
		const FCoveragePose At033 = Runner.Read();
		ASSERT_THAT(IsTrue(At033.bValid, TEXT("Output pose written")));
		const double X033 = At033.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(33.0, X033, 0.1, FString::Printf(TEXT("pelvis X after 10x0.033s (time*100) = %f"), X033)));

		// Continue to exactly 0.5 s: 0.33 + 17 x 0.01 = 0.50
		Runner.Tick(0.01f, 17);
		const FCoveragePose At05 = Runner.Read();
		ASSERT_THAT(IsTrue(At05.bValid, TEXT("pose refreshed after the 0.01 s ticks")));
		const double X05 = At05.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(50.0, X05, 0.1, FString::Printf(TEXT("pelvis X at 0.5 s = %f"), X05)));

		const FQuat Rot = At05.BoneRotation(RotBone);
		const double YawDeg = FMath::RadiansToDegrees(Rot.GetTwistAngle(FVector::UpVector));
		ASSERT_THAT(IsNear(45.0, YawDeg, 0.05, FString::Printf(TEXT("spine_01 yaw at 0.5 s = %f deg"), YawDeg)));
	}

	// CovID: G2-016 - Loop Mode overrides clip loop flag
	TEST_METHOD(SequencePlayer_LoopModeOverridesClipLoopFlag)
	{
		struct FCase { bool bClipLoop; UE::UAF::EAnimAssetLoopMode Mode; double ExpectedX; const TCHAR* Label; };
		const FCase Cases[] =
		{
			{ false, UE::UAF::EAnimAssetLoopMode::Auto,         100.0, TEXT("clip bLoop=false, Auto -> holds last frame") },
			{ false, UE::UAF::EAnimAssetLoopMode::ForceLoop,     50.0, TEXT("clip bLoop=false, Force Loop -> wraps to 0.5 s") },
			{ true,  UE::UAF::EAnimAssetLoopMode::ForceNonLoop, 100.0, TEXT("clip bLoop=true, Force Non Loop -> holds last frame") },
			{ true,  UE::UAF::EAnimAssetLoopMode::Auto,          50.0, TEXT("clip bLoop=true, Auto -> wraps to 0.5 s") },
		};

		for (const FCase& Case : Cases)
		{
			UAnimSequence* Sequence = MakeTimeProbeSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), ProbeBone, 1.0f, 100.0f, Case.bClipLoop);
			FCoveragePose Pose;
			// 1.5 x clip length
			const FString Error = EvaluateDesc(MakeSequencePlayer(Sequence, Case.Mode), Mesh, 0.05f, 30, Pose);
			ASSERT_THAT(AreEqual(FString(), Error));
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(Case.ExpectedX, X, 0.2, FString::Printf(TEXT("%s: pelvis X = %f"), Case.Label, X)));
		}
	}

	// CovID: G2-044 - Scale Play Rate 2x/0/-1 on inner node
	TEST_METHOD(ScalePlayRate_ScalesFreezesAndReversesInnerTime)
	{
		UAnimSequence* Sequence = MakeTimeProbeSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), ProbeBone, 1.0f, 100.0f, true);

		// 2x for 0.3 s -> 0.6 s
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeScalePlayRate(MakeSequencePlayer(Sequence), 2.0f), Mesh, 0.05f, 6, Pose)));
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(60.0, X, 0.2, FString::Printf(TEXT("rate 2: pelvis X = %f"), X)));
		}
		// 0x from start time 0.25 -> frozen at 0.25
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeScalePlayRate(MakeSequencePlayer(Sequence, UE::UAF::EAnimAssetLoopMode::ForceLoop, 0.25f), 0.0f), Mesh, 0.05f, 6, Pose)));
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(25.0, X, 0.2, FString::Printf(TEXT("rate 0: pelvis X = %f"), X)));
		}
		// -1x from start time 0.5 for 0.3 s -> 0.2 s
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeScalePlayRate(MakeSequencePlayer(Sequence, UE::UAF::EAnimAssetLoopMode::ForceLoop, 0.5f), -1.0f), Mesh, 0.05f, 6, Pose)));
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(20.0, X, 0.2, FString::Printf(TEXT("rate -1 from 0.5: pelvis X = %f"), X)));
		}
		// -1x non-looping from 0.1 for 0.3 s -> clamps at 0
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeScalePlayRate(MakeSequencePlayer(Sequence, UE::UAF::EAnimAssetLoopMode::ForceNonLoop, 0.1f), -1.0f), Mesh, 0.05f, 6, Pose)));
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(0.0, X, 0.2, FString::Printf(TEXT("rate -1 non-looping from 0.1: pelvis X = %f"), X)));
		}
	}

	// CovID: G2-038 - Two Way Blend alpha 0.25/0.35/0.5 maps to ~16%/~28%/50% of B (Hermite-Cubic default blend option)
	TEST_METHOD(TwoWayBlend_AlphaMapsThroughHermiteCubic)
	{
		// Translation is interpolated linearly, so the B weight is read directly off the pelvis X (A = 0 cm, B = 100 cm)
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* SeqA = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(0.0, 0.0, 0.0));
		UAnimSequence* SeqB = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(100.0, 0.0, 0.0));

		for (const float Alpha : { 0.25f, 0.35f, 0.5f, 0.75f })
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeTwoWayBlend(MakeSequencePlayer(SeqA), MakeSequencePlayer(SeqB), Alpha, false), Mesh, 0.033f, 3, Pose)));
			const double Expected = 100.0 * HermiteCubic(Alpha);
			const double X = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(Expected, X, 0.5, FString::Printf(TEXT("alpha %.2f: B weight%% = %f (expected %f)"), Alpha, X, Expected)));
		}
	}

	// CovID: G2-089 - Forcing each bone transform type yields equal pose
	TEST_METHOD(ForceBoneTransformType_AllTypesProduceEqualPose)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		UAnimSequence* SeqA = MakeKeyedSequence(Skeleton, 30, 30,
			{ FBoneKeySpec{ ProbeBone, [](float A) { return FVector(10.0 + 50.0 * A, 5.0, 90.0); }, [](float A) { return FQuat(FVector::UpVector, A); } } });
		UAnimSequence* SeqB = MakeKeyedSequence(Skeleton, 30, 30,
			{ FBoneKeySpec{ RotBone, [](float A) { return FVector(12.0, -3.0, 1.0); }, [](float A) { return FQuat(FVector::ForwardVector, 0.5f * A); } } });
		UAnimSequence* SeqAdd = MakeConstantSequence(Skeleton, RotBone, FVector(12.0, -3.0, 1.0), FQuat(FVector::RightVector, 0.3f));

		auto MakeTree = [SeqA, SeqB, SeqAdd]()
		{
			return MakeApplyAdditive(
				MakeTwoWayBlend(MakeSequencePlayer(SeqA), MakeSequencePlayer(SeqB), 0.4f, false),
				MakeDynamicAdditive(MakeSequencePlayer(SeqB), MakeSequencePlayer(SeqAdd)),
				0.7f);
		};

		FCoveragePose Reference;
		{
			FScopedCVar CVar(TEXT("UAF.ForceBoneTransformType"), TEXT("-1"));
			ASSERT_THAT(IsTrue(CVar.IsValid(), TEXT("UAF.ForceBoneTransformType is registered")));
			ASSERT_THAT(AreEqual(-1, CVar.Variable->GetInt(), TEXT("UAF.ForceBoneTransformType reads -1 for the default reference")));
			const TOptional<EBoneTransformType> Resolved = ResolveEvaluatorBoneTransformType(Skeleton);
			ASSERT_THAT(IsTrue(Resolved.IsSet(), TEXT("a value evaluator can be built for the mesh skeleton")));
			ASSERT_THAT(AreEqual(static_cast<int32>(DEFAULT_BONE_TRANSFORM_TYPE), static_cast<int32>(*Resolved), TEXT("the evaluator resolves -1 to the default bone transform type")));
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeTree(), Mesh, 0.05f, 7, Reference)));
		}
		// A tree stuck at the reference pose would match itself for every type, so prove the tree animates first.
		// The snapshot falls back to the mesh reference pose, so that is the pose to differ from, and a missing pelvis
		// would read FLT_MAX and pass the inequality on its own.
		const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
		const int32 ProbeIndex = RefSkeleton.FindBoneIndex(ProbeBone);
		ASSERT_THAT(IsTrue(ProbeIndex != INDEX_NONE, TEXT("the mesh reference skeleton has a pelvis bone")));
		const FVector RefPelvis = RefSkeleton.GetRefBonePose()[ProbeIndex].GetTranslation();
		FTransform ReferencePelvisTransform;
		ASSERT_THAT(IsTrue(Reference.GetBone(ProbeBone, ReferencePelvisTransform), TEXT("the reference pose has a pelvis bone")));
		const FVector ReferencePelvis = ReferencePelvisTransform.GetTranslation();
		ASSERT_THAT(IsFalse(ReferencePelvis.Equals(RefPelvis, 1.0), FString::Printf(TEXT("reference tree animates the pelvis (%s vs mesh reference %s)"), *ReferencePelvis.ToString(), *RefPelvis.ToString())));

		// The default (-1) resolves to VQVd, so forcing 3 (VQVd) would compare the default with itself and is left out.
		// The pose cannot reveal which type ran, so each override is checked on the evaluator: a CVar read-back alone
		// would still pass if the evaluator stopped honouring it and every case compared the default with itself.
		const TPair<int32, EBoneTransformType> ForcedTypes[] =
		{
			{ 0, EBoneTransformType::VQSf },
			{ 1, EBoneTransformType::VQSd },
			{ 2, EBoneTransformType::VQVf },
		};
		for (const TPair<int32, EBoneTransformType>& Forced : ForcedTypes)
		{
			const int32 Type = Forced.Key;
			FScopedCVar CVar(TEXT("UAF.ForceBoneTransformType"), FString::FromInt(Type));
			ASSERT_THAT(IsTrue(CVar.IsValid(), TEXT("UAF.ForceBoneTransformType is registered")));
			ASSERT_THAT(AreEqual(Type, CVar.Variable->GetInt(), FString::Printf(TEXT("UAF.ForceBoneTransformType override %d took effect"), Type)));
			const TOptional<EBoneTransformType> Resolved = ResolveEvaluatorBoneTransformType(Skeleton);
			ASSERT_THAT(IsTrue(Resolved.IsSet(), FString::Printf(TEXT("type %d: a value evaluator can be built for the mesh skeleton"), Type)));
			ASSERT_THAT(AreEqual(static_cast<int32>(Forced.Value), static_cast<int32>(*Resolved), FString::Printf(TEXT("type %d: the evaluator resolves the forced bone transform type"), Type)));
			ASSERT_THAT(IsTrue(*Resolved != DEFAULT_BONE_TRANSFORM_TYPE, FString::Printf(TEXT("type %d: the forced type differs from the default, so the pose comparison below is not the default against itself"), Type)));
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeTree(), Mesh, 0.05f, 7, Pose)));
			double MaxT = 0.0, MaxR = 0.0;
			bool bNaN = false;
			int32 Compared = 0;
			Pose.MaxDelta(Reference, MaxT, MaxR, bNaN, Compared);
			ASSERT_THAT(IsFalse(bNaN, FString::Printf(TEXT("type %d: no NaN"), Type)));
			ASSERT_THAT(AreEqual(Reference.NumBones, Pose.NumBones));
			ASSERT_THAT(AreEqual(Reference.LocalBones.Num(), Compared, FString::Printf(TEXT("type %d: every bone compared"), Type)));
			ASSERT_THAT(IsTrue(MaxT < 1e-3 && MaxR < 1e-3, FString::Printf(TEXT("type %d vs default: max dT %g cm, max dR %g deg"), Type, MaxT, MaxR)));
		}
	}

#if UE_UAF_ENABLE_ANIM_NODE_CLUSTERS
	// CovID: G2-091 - Cluster mode produces identical pose and notifies
	// Registered only while clusters are compiled in, so a build without them reports no result instead of a pass
	TEST_METHOD(AnimNodeClusters_OnOffProduceIdenticalPoseAndCurves)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		const FName Curve(TEXT("CovCurve"));
		UAnimSequence* SeqA = MakeKeyedSequence(Skeleton, 30, 30,
			{ FBoneKeySpec{ ProbeBone, [](float A) { return FVector(100.0 * A, 0.0, 90.0); }, nullptr } },
			{ FCurveKeySpec{ Curve, 0.0f, 1.0f } });
		UAnimSequence* SeqB = MakeKeyedSequence(Skeleton, 21, 30,
			{ FBoneKeySpec{ RotBone, nullptr, [](float A) { return FQuat(FVector::UpVector, A); } } },
			{ FCurveKeySpec{ Curve, 2.0f, 2.0f } });

		auto MakeTree = [SeqA, SeqB]()
		{
			return MakeScalePlayRate(MakeTwoWayBlend(MakeSequencePlayer(SeqA), MakeSequencePlayer(SeqB), 0.3f, true), 1.25f);
		};

		auto Run = [this, &MakeTree](const TCHAR* InValue, FCoveragePose& OutPose) -> FString
		{
			FScopedCVar CVar(TEXT("UAF.EnableAnimNodeClusters"), InValue);
			if (!CVar.IsValid())
			{
				return TEXT("UAF.EnableAnimNodeClusters not registered");
			}
			UUAFSystem* System = nullptr;
			FString Error = BuildSystem(MakeTree(), System);
			if (!Error.IsEmpty())
			{
				return Error;
			}
			FCoverageRunner Runner;
			Error = Runner.Start(System, Mesh);
			if (!Error.IsEmpty())
			{
				return Error;
			}
			// long run: catches leaks/instability across many updates
			Runner.Tick(1.0f / 60.0f, 600);
			OutPose = Runner.Read();
			return OutPose.bValid ? FString() : FString(TEXT("no pose"));
		};

		FCoveragePose Off, On;
		ASSERT_THAT(AreEqual(FString(), Run(TEXT("0"), Off)));
		ASSERT_THAT(AreEqual(FString(), Run(TEXT("1"), On)));

		double MaxT = 0.0, MaxR = 0.0;
		bool bNaN = false;
		int32 Compared = 0;
		On.MaxDelta(Off, MaxT, MaxR, bNaN, Compared);
		ASSERT_THAT(IsFalse(bNaN));
		ASSERT_THAT(AreEqual(Off.LocalBones.Num(), Compared, TEXT("every bone compared")));
		ASSERT_THAT(IsTrue(MaxT < 1e-3 && MaxR < 1e-3, FString::Printf(TEXT("clusters on vs off: max dT %g cm, max dR %g deg"), MaxT, MaxR)));

		const float* CurveOff = Off.Curves.Find(Curve);
		const float* CurveOn = On.Curves.Find(Curve);
		ASSERT_THAT(IsTrue(CurveOff != nullptr && CurveOn != nullptr, TEXT("blended curve present with clusters on and off")));
		ASSERT_THAT(IsNear(*CurveOff, *CurveOn, 1e-4f, FString::Printf(TEXT("curve off %f vs on %f"), *CurveOff, *CurveOn)));
	}
#endif

	// CovID: G2-024 - Blend Space Player X/Y produces correct sample weights (numeric)
	TEST_METHOD(BlendSpacePlayer_1D_SampleWeightsAreLinearInX)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		UAnimSequence* Idle = MakeConstantSequence(Skeleton, ProbeBone, FVector(0.0, 0.0, 0.0));
		UAnimSequence* Walk = MakeConstantSequence(Skeleton, ProbeBone, FVector(100.0, 0.0, 0.0));
		UBlendSpace1D* BlendSpace = MakeBlendSpace1D(Skeleton, { { Idle, 0.0f }, { Walk, 100.0f } });
		ASSERT_THAT(IsNotNull(BlendSpace, TEXT("Blend space is built with its axis and every sample")));
		ASSERT_THAT(AreEqual(2, BlendSpace->GetNumberOfBlendSamples()));
		ASSERT_THAT(IsTrue(BlendSpace->GetBlendParameter(0).Min == 0.0f && BlendSpace->GetBlendParameter(0).Max == 100.0f, TEXT("blend space X axis is [0, 100]")));

		// The pelvis X of the blended pose equals 100 * weight(Walk)
		for (const float X : { 0.0f, 25.0f, 60.0f, 100.0f })
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeBlendSpacePlayer(BlendSpace, X), Mesh, 0.05f, 3, Pose)));
			const double PelvisX = Pose.BoneTranslation(ProbeBone).X;
			ASSERT_THAT(IsNear(double(X), PelvisX, 0.1, FString::Printf(TEXT("X = %.0f: Walk weight*100 = %f (expected %.1f; 25 -> 0.75/0.25)"), X, PelvisX, X)));
		}
	}

	// CovID: G2-025 - Blend Space Player does not sync samples of different lengths
	TEST_METHOD(BlendSpacePlayer_SamplesOfDifferentLengthAdvanceIndependently)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		// Sample A (1.0 s) drives pelvis X, sample B (1.3 s) drives spine_01 Y; each = 100 * its own normalized time
		UAnimSequence* SampleA = MakeKeyedSequence(Skeleton, 30, 30,
			{ FBoneKeySpec{ ProbeBone, [](float A) { return FVector(100.0 * A, 0.0, 0.0); }, nullptr },
			  FBoneKeySpec{ RotBone, [](float) { return FVector::ZeroVector; }, nullptr } });
		UAnimSequence* SampleB = MakeKeyedSequence(Skeleton, 39, 30,
			{ FBoneKeySpec{ ProbeBone, [](float) { return FVector::ZeroVector; }, nullptr },
			  FBoneKeySpec{ RotBone, [](float A) { return FVector(0.0, 100.0 * A, 0.0); }, nullptr } });
		UBlendSpace1D* BlendSpace = MakeBlendSpace1D(Skeleton, { { SampleA, 0.0f }, { SampleB, 100.0f } });
		ASSERT_THAT(IsNotNull(BlendSpace, TEXT("Blend space is built with its axis and every sample")));

		// The pure sample at X = 0 measures the time encoding before the 50/50 blend.
		FCoveragePose PureA;
		ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeBlendSpacePlayer(BlendSpace, 0.0f), Mesh, 0.05f, 12, PureA)));
		const double TimeA = PureA.BoneTranslation(ProbeBone).X / 100.0;
		// A frozen player reads 0 here and would satisfy both relative checks below, so pin the absolute time first.
		ASSERT_THAT(IsNear(0.6, TimeA, 0.01, FString::Printf(TEXT("pure sample A played 12 x 0.05 s: sampled time %f (expected 0.6)"), TimeA)));

		FCoveragePose Mid;
		ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeBlendSpacePlayer(BlendSpace, 50.0f), Mesh, 0.05f, 12, Mid)));
		const double PhaseA = Mid.BoneTranslation(ProbeBone).X / 50.0;
		const double PhaseB = Mid.BoneTranslation(RotBone).Y / 50.0;
		// Independent advance: both samples played the same seconds, so B's normalized time = A's seconds / 1.3
		ASSERT_THAT(IsNear(TimeA, PhaseA, 0.01, FString::Printf(TEXT("sample A normalized time %f (expected %f)"), PhaseA, TimeA)));
		ASSERT_THAT(IsNear(TimeA / 1.3, PhaseB, 0.01, FString::Printf(TEXT("sample B normalized time %f (expected %f = same seconds / 1.3, i.e. not phase-synced)"), PhaseB, TimeA / 1.3)));
	}

	// CovID: G2-004 - Attribute Set = None computes everything; unknown set name -> warning + bind pose
	TEST_METHOD(RunAnimNode_AttributeSet_NoneAnimates_UnknownFallsBackToBindPose)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		UAnimSequence* Sequence = MakeConstantSequence(Skeleton, ProbeBone, FVector(42.0, 0.0, 0.0));
		// An unresolved set falls back to the mesh reference pose (SetRefPose in EvaluateValues), not the USkeleton one
		const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
		const int32 ProbeIndex = RefSkeleton.FindBoneIndex(ProbeBone);
		ASSERT_THAT(IsTrue(ProbeIndex != INDEX_NONE, TEXT("the mesh reference skeleton has a pelvis bone")));
		const FVector RefPelvis = RefSkeleton.GetRefBonePose()[ProbeIndex].GetTranslation();
		ASSERT_THAT(IsFalse(FMath::IsNearlyEqual(RefPelvis.X, 42.0, 0.05), TEXT("the keyed pelvis X differs from the mesh reference, so the None check can fail")));

		// None: the whole default set is computed
		{
			FCoveragePose Pose;
			ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeSequencePlayer(Sequence), Mesh, 0.05f, 3, Pose)));
			ASSERT_THAT(IsNear(42.0, Pose.BoneTranslation(ProbeBone).X, 0.05, TEXT("Attribute Set None: pelvis animated")));
		}

		// Unknown set: warning (per evaluation, and it does not name the set) and bind pose output, no crash
		{
			TestRunner->AddExpectedMessage(TEXT("Value evaluation could not resolve its named set"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0);
			UUAFSystem* System = nullptr;
			ASSERT_THAT(AreEqual(FString(), BuildSystem([Sequence](UUAFSystem*) { return MakeSequencePlayer(Sequence); }, System, TEXT("Bogus"))));
			FCoverageRunner Runner;
			ASSERT_THAT(AreEqual(FString(), Runner.Start(System, Mesh)));
			Runner.Tick(0.05f, 3);
			const FCoveragePose Pose = Runner.Read();
			ASSERT_THAT(IsTrue(Pose.bValid, TEXT("pose still written")));
			const FVector Pelvis = Pose.BoneTranslation(ProbeBone);
			ASSERT_THAT(IsTrue(Pelvis.Equals(RefPelvis, 0.05), FString::Printf(TEXT("Attribute Set 'Bogus': pelvis %s is the bind pose %s"), *Pelvis.ToString(), *RefPelvis.ToString())));
		}
	}

	// CovID: G2-018 - Clip Rate Scale=2 is ignored by Sequence Player; Scale Play Rate 2x gives 2.0 s
	TEST_METHOD(SequencePlayer_IgnoresClipRateScale_ScalePlayRateApplies)
	{
		UAnimSequence* Sequence = MakeTimeProbeSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), ProbeBone, 2.0f, 100.0f, true);
		Sequence->RateScale = 2.0f;

		FCoveragePose Plain;
		ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeSequencePlayer(Sequence), Mesh, 0.05f, 10, Plain)));
		const double PlainX = Plain.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(50.0, PlainX, 0.2, FString::Printf(TEXT("clip RateScale 2, 0.5 s played: sampled time*100 = %f (RateScale ignored -> 50)"), PlainX)));

		FCoveragePose Scaled;
		ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeScalePlayRate(MakeSequencePlayer(Sequence), 2.0f), Mesh, 0.05f, 10, Scaled)));
		const double ScaledX = Scaled.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(100.0, ScaledX, 0.2, FString::Printf(TEXT("Scale Play Rate 2: sampled time*100 = %f (expected 100)"), ScaledX)));
	}

	// CovID: G2-026 - Changing bound Blend Space variable mid-play has no effect until re-entry
	TEST_METHOD(BlendSpacePlayer_BoundBlendSpaceChange_AppliesOnlyOnReentry)
	{
		USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		UBlendSpace1D* BlendSpaceA = MakeBlendSpace1D(Skeleton, {
			{ MakeConstantSequence(Skeleton, ProbeBone, FVector(0.0, 0.0, 0.0)), 0.0f },
			{ MakeConstantSequence(Skeleton, ProbeBone, FVector(100.0, 0.0, 0.0)), 100.0f } });
		UBlendSpace1D* BlendSpaceB = MakeBlendSpace1D(Skeleton, {
			{ MakeConstantSequence(Skeleton, ProbeBone, FVector(200.0, 0.0, 0.0)), 0.0f },
			{ MakeConstantSequence(Skeleton, ProbeBone, FVector(300.0, 0.0, 0.0)), 100.0f } });
		ASSERT_THAT(IsTrue(BlendSpaceA != nullptr && BlendSpaceB != nullptr, TEXT("Blend space is built with its axis and every sample")));
		static const TCHAR* BlendSpaceVar = TEXT("CovBlendSpace");
		static const TCHAR* AwayVar = TEXT("CovAway");

		UUAFSystem* System = nullptr;
		bool bVarsOk = true;
		ASSERT_THAT(AreEqual(FString(), BuildSystem([&bVarsOk, BlendSpaceA, Skeleton](UUAFSystem* InSystem)
		{
			bVarsOk &= AddInputVariable(InSystem, FAnimNextParamType::GetType<TObjectPtr<UBlendSpace>>(), BlendSpaceVar, TEXT("None"));
			bVarsOk &= AddInputVariable(InSystem, FAnimNextParamType::GetType<bool>(), AwayVar, TEXT("False"));
			FDesc Player = MakeBlendSpacePlayer(BlendSpaceA, 50.0f);
			Player.GetMutable<UE::UAF::FUAFBlendSpacePlayerNodeDesc>().BlendSpace.SetBinding(MakeVariableBinding(BlendSpaceVar, InSystem));

			// Blend By Bool lets the test leave and re-enter the Blend Space Player (instant transitions)
			FDesc Switch;
			Switch.InitializeAs<UE::UAF::FUAFBlendByBoolNodeDesc>();
			UE::UAF::FUAFBlendByBoolNodeDesc& Desc = Switch.GetMutable<UE::UAF::FUAFBlendByBoolNodeDesc>();
			Desc.BoolValue = false;
			Desc.BoolValue.SetBinding(MakeVariableBinding(AwayVar, InSystem));
			Desc.FalseNode.SetBase(Player);
			Desc.TrueNode.SetBase(MakeSequencePlayer(MakeConstantSequence(Skeleton, ProbeBone, FVector(-50.0, 0.0, 0.0))));
			TInstancedStruct<UE::UAF::FUAFTransitionDesc> Instant;
			Instant.InitializeAs<UE::UAF::FUAFSimpleTransitionDesc>();
			Instant.GetMutable<UE::UAF::FUAFSimpleTransitionDesc>().Duration = 0.0f;
			Desc.Transition = Instant;
			return Switch;
		}, System)));
		ASSERT_THAT(IsTrue(bVarsOk, TEXT("Input variables created")));

		FCoverageRunner Runner;
		ASSERT_THAT(AreEqual(FString(), Runner.Start(System, Mesh)));
		ASSERT_THAT(IsTrue(Runner.SetInput(BlendSpaceVar, System, TObjectPtr<UBlendSpace>(BlendSpaceA))));
		// Re-enter once so the player is created with BS_A bound
		ASSERT_THAT(IsTrue(Runner.SetInput(AwayVar, System, true)));
		Runner.Tick(0.05f, 2);
		ASSERT_THAT(IsTrue(Runner.SetInput(AwayVar, System, false)));
		Runner.Tick(0.05f, 3);
		const FCoveragePose Playing = Runner.Read();
		ASSERT_THAT(IsTrue(Playing.bValid, TEXT("system evaluated while playing BS_A")));
		ASSERT_THAT(IsNear(50.0, Playing.BoneTranslation(ProbeBone).X, 0.2, TEXT("playing BS_A at X = 50")));

		ASSERT_THAT(IsTrue(Runner.SetInput(BlendSpaceVar, System, TObjectPtr<UBlendSpace>(BlendSpaceB))));
		Runner.Tick(0.05f, 5);
		const FCoveragePose AfterSwap = Runner.Read();
		ASSERT_THAT(IsTrue(AfterSwap.bValid, TEXT("system evaluated after the Blend Space swap")));
		const double Stale = AfterSwap.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(50.0, Stale, 0.2, FString::Printf(TEXT("bound Blend Space switched to BS_B mid-play: pose stays BS_A (X = %f)"), Stale)));

		ASSERT_THAT(IsTrue(Runner.SetInput(AwayVar, System, true)));
		Runner.Tick(0.05f, 2);
		ASSERT_THAT(IsTrue(Runner.SetInput(AwayVar, System, false)));
		Runner.Tick(0.05f, 3);
		const FCoveragePose Reentry = Runner.Read();
		ASSERT_THAT(IsTrue(Reentry.bValid, TEXT("system evaluated after re-entry")));
		const double Reentered = Reentry.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(250.0, Reentered, 0.2, FString::Printf(TEXT("after re-entry the node is re-created with BS_B (X = %f)"), Reentered)));
	}
};

} // namespace UE::UAF::Coverage::NodeEval

#endif // WITH_EDITOR
#endif // WITH_DEV_AUTOMATION_TESTS
