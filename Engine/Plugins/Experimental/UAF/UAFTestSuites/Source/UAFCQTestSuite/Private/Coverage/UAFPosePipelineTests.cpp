// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS
#if WITH_EDITOR

#include "UAFCoverageCommon.h"

#include "CQTest.h"
#include "UAFEvalHarness.h"

#include "AnimNextTest.h"
#include "UAF/AnimNodes/UAFModifyCurveNode.h"
#include "UAF/AnimNodes/UAFTwoWayBlendNode.h"
#include "RigVMModel/RigVMGraph.h"
#include "RigVMModel/RigVMNode.h"
#include "RigVMModel/RigVMPin.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

namespace UE::UAF::Coverage::PosePipeline
{
	using namespace UE::UAF::Coverage::Eval;

	static const FName ProbeBone(TEXT("pelvis"));
	static const TCHAR* const AlphaVar = TEXT("CovAlpha");
	static const FName ModifiedCurve(TEXT("CovCurve"));

	// Builds a Two Way Blend of InA and InB whose alpha is bound to the Input variable CovAlpha.
	static FDesc MakeBoundBlend(UUAFSystem* InSystem, UAnimSequence* InA, UAnimSequence* InB, bool& bOutVarsOk)
	{
		bOutVarsOk = AddInputVariable(InSystem, FAnimNextParamType::GetType<float>(), AlphaVar, TEXT("0.0"));
		FDesc DescStruct;
		DescStruct.InitializeAs<UE::UAF::FUAFTwoWayBlendDesc>();
		UE::UAF::FUAFTwoWayBlendDesc& Desc = DescStruct.GetMutable<UE::UAF::FUAFTwoWayBlendDesc>();
		Desc.InputA.SetBase(MakeSequencePlayer(InA));
		Desc.InputB.SetBase(MakeSequencePlayer(InB));
		Desc.Alpha = 0.0f;
		Desc.Alpha.SetBinding(MakeVariableBinding(AlphaVar, InSystem));
		Desc.bSyncPhase = false;
		return DescStruct;
	}

	// Returns the serialized System properties plus every node pin default of the System graph, which holds the authored desc.
	// The RigVM literals are not reachable from a test, so the pin defaults stand in for the compiled desc.
	static FString SnapshotAuthoredState(UUAFSystem* InSystem)
	{
		TArray<uint8> Bytes;
		{
			FMemoryWriter Writer(Bytes);
			FObjectAndNameAsStringProxyArchive Archive(Writer, false);
			InSystem->SerializeScriptProperties(Archive);
		}
		FString State = FString::FromHexBlob(Bytes.GetData(), Bytes.Num());
		const URigVMController* Controller = UUAFRigVMAssetLibrary::GetControllerByName(InSystem, TEXT("RigVMGraph"));
		const URigVMGraph* Graph = Controller != nullptr ? Controller->GetGraph() : nullptr;
		if (Graph == nullptr)
		{
			return FString();
		}
		for (const URigVMNode* Node : Graph->GetNodes())
		{
			for (const URigVMPin* Pin : Node->GetPins())
			{
				State += TEXT("|") + Pin->GetPinPath() + TEXT("=") + Pin->GetDefaultValue();
			}
		}
		return State;
	}

// Pose pipeline coverage: per-instance state from one shared authored system, runtime mesh swaps, GC between updates
TEST_CLASS(FUAFPosePipelineTests, "Animation.UAF.Coverage.PosePipeline")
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

	// CovID: G2-086 - Authored desc immutable at runtime; instances per character
	TEST_METHOD(SharedSystem_TwoInstances_DriveIndependentAlphas)
	{
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* ClipA = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(0.0, 0.0, 0.0));
		UAnimSequence* ClipB = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(100.0, 0.0, 0.0));

		UUAFSystem* System = nullptr;
		bool bVarsOk = false;
		ASSERT_THAT(AreEqual(FString(), BuildSystem([&](UUAFSystem* InSystem) { return MakeBoundBlend(InSystem, ClipA, ClipB, bVarsOk); }, System)));
		ASSERT_THAT(IsTrue(bVarsOk, TEXT("Input variables created")));

		// Both characters share the authored System, so its state must not change while they run.
		const FString Before = SnapshotAuthoredState(System);
		ASSERT_THAT(IsTrue(Before.Contains(TEXT(".AnimNode=")), TEXT("snapshot holds the Run Anim Node desc pin default")));

		FCoverageRunner Pawn1;
		FCoverageRunner Pawn2;
		ASSERT_THAT(AreEqual(FString(), Pawn1.Start(System, Mesh)));
		ASSERT_THAT(AreEqual(FString(), Pawn2.Start(System, Mesh)));
		ASSERT_THAT(IsTrue(Pawn1.SetInput(AlphaVar, System, 0.25f)));
		ASSERT_THAT(IsTrue(Pawn2.SetInput(AlphaVar, System, 0.75f)));
		for (int32 Frame = 0; Frame < 5; ++Frame)
		{
			Pawn1.Tick(0.033f);
			Pawn2.Tick(0.033f);
		}
		const FCoveragePose Pose1 = Pawn1.Read();
		const FCoveragePose Pose2 = Pawn2.Read();
		ASSERT_THAT(IsTrue(Pose1.bValid && Pose2.bValid, TEXT("both instances evaluated")));
		const double X1 = Pose1.BoneTranslation(ProbeBone).X;
		const double X2 = Pose2.BoneTranslation(ProbeBone).X;
		ASSERT_THAT(IsNear(100.0 * HermiteCubic(0.25f), X1, 0.5, FString::Printf(TEXT("pawn 1 (alpha 0.25) X = %f"), X1)));
		ASSERT_THAT(IsNear(100.0 * HermiteCubic(0.75f), X2, 0.5, FString::Printf(TEXT("pawn 2 (alpha 0.75) X = %f"), X2)));

		const FString After = SnapshotAuthoredState(System);
		ASSERT_THAT(IsTrue(Before == After, TEXT("running two instances changed neither the System properties nor the authored desc pin defaults")));
	}

	// CovID: G2-095 - SetSkeletalMesh at runtime (mesh with a different bone count)
	TEST_METHOD(RuntimeMeshSwap_DifferentBoneCount_RebuildsRefPose)
	{
		USkeletalMesh* Cube = LoadCubeMesh();
		ASSERT_THAT(IsNotNull(Cube));
		const int32 MannequinBones = Mesh->GetRefSkeleton().GetNum();
		const int32 CubeBones = Cube->GetRefSkeleton().GetNum();
		ASSERT_THAT(IsTrue(MannequinBones != CubeBones));

		// A skeleton-independent tree: Modify Curve over an unconnected input (null pose = ref pose on whatever mesh is bound)
		FDesc Tree;
		Tree.InitializeAs<UE::UAF::FUAFModifyCurveNodeDesc>();
		{
			UE::UAF::FUAFModifyCurveNodeDesc& Desc = Tree.GetMutable<UE::UAF::FUAFModifyCurveNodeDesc>();
			Desc.ApplyMode = FBindableEnum(UE::UAF::EUAFModifyCurveApplyMode::Overwrite);
			UE::UAF::FUAFModifyCurveParameters& Parameters = Desc.ModifyCurveParameters.AddDefaulted_GetRef();
			Parameters.CurveName = ModifiedCurve;
			Parameters.CurveValue = 1.0f;
			Desc.Alpha = 1.0f;
		}
		UUAFSystem* System = nullptr;
		ASSERT_THAT(AreEqual(FString(), BuildSystem(Tree, System)));

		FCoverageRunner Runner;
		ASSERT_THAT(AreEqual(FString(), Runner.Start(System, Mesh)));
		Runner.Tick(0.033f, 3);
		const FCoveragePose OnMannequin = Runner.Read();
		ASSERT_THAT(IsTrue(OnMannequin.bValid, TEXT("pose written on the mannequin")));
		ASSERT_THAT(AreEqual(MannequinBones, OnMannequin.NumBones));
		// Modify Curve over an unconnected input outputs the ref pose, so each bone must match the mannequin's ref pose.
		const FReferenceSkeleton& MannequinRefSkeleton = Mesh->GetRefSkeleton();
		for (const TPair<FName, FTransform>& Pair : OnMannequin.LocalBones)
		{
			const int32 BoneIndex = MannequinRefSkeleton.FindBoneIndex(Pair.Key);
			ASSERT_THAT(IsTrue(BoneIndex != INDEX_NONE, *Pair.Key.ToString()));
			ASSERT_THAT(IsTrue(Pair.Value.Equals(MannequinRefSkeleton.GetRefBonePose()[BoneIndex], 1e-3), FString::Printf(TEXT("%s is the ref pose on the mannequin"), *Pair.Key.ToString())));
		}

		Runner.MeshComponent->SetSkeletalMeshAsset(Cube);
		Runner.Tick(0.033f, 3);
		const FCoveragePose OnCube = Runner.Read();
		ASSERT_THAT(IsTrue(OnCube.bValid, TEXT("pose written after swapping to the cube")));
		ASSERT_THAT(AreEqual(CubeBones, OnCube.NumBones, TEXT("ref pose rebuilt for the new mesh's bone count")));
		const FReferenceSkeleton& CubeRefSkeleton = Cube->GetRefSkeleton();
		FTransform CubeRoot;
		ASSERT_THAT(IsTrue(OnCube.GetBone(CubeRefSkeleton.GetBoneName(0), CubeRoot), TEXT("cube root bone in the output pose")));
		ASSERT_THAT(IsTrue(CubeRoot.Equals(CubeRefSkeleton.GetRefBonePose()[0], 1e-3), FString::Printf(TEXT("cube root is the cube's ref pose (%s)"), *CubeRoot.ToString())));

		Runner.MeshComponent->SetSkeletalMeshAsset(Mesh);
		Runner.Tick(0.033f, 3);
		const FCoveragePose Back = Runner.Read();
		ASSERT_THAT(IsTrue(Back.bValid, TEXT("pose written after swapping back")));
		ASSERT_THAT(AreEqual(MannequinBones, Back.NumBones, TEXT("ref pose rebuilt again after swapping back")));
		for (const TPair<FName, FTransform>& Pair : Back.LocalBones)
		{
			ASSERT_THAT(IsFalse(Pair.Value.ContainsNaN(), FString::Printf(TEXT("no NaN on %s after mesh swaps"), *Pair.Key.ToString())));
		}
		// The pose after swapping back matches the pose this runner wrote before the first swap.
		double MaxT = 0.0, MaxR = 0.0;
		bool bNaN = false;
		int32 Compared = 0;
		Back.MaxDelta(OnMannequin, MaxT, MaxR, bNaN, Compared);
		ASSERT_THAT(IsFalse(bNaN, TEXT("no NaN in either mannequin pose")));
		ASSERT_THAT(AreEqual(OnMannequin.LocalBones.Num(), Compared, TEXT("every bone compared")));
		ASSERT_THAT(IsTrue(MaxT < 1e-3 && MaxR < 1e-3, FString::Printf(TEXT("after swapping back vs before the swap: max dT %g cm, max dR %g deg"), MaxT, MaxR)));
	}

	// CovID: G2-097 - Force GC between updates (every 10 frames)
	TEST_METHOD(GarbageCollectionBetweenUpdates_KeepsPoseValid)
	{
		FSkeletalMeshEngineData& EngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		UAnimSequence* ClipA = MakeTimeProbeSequence(EngineData.GetSkeleton(), ProbeBone, 1.0f, 100.0f, true);
		UAnimSequence* ClipB = MakeConstantSequence(EngineData.GetSkeleton(), ProbeBone, FVector(0.0, 0.0, 0.0));
		// Only the Systems may keep the clips alive, or the survival check below proves nothing.
		ForgetTestObject(ClipA);
		ForgetTestObject(ClipB);
		// 291 ticks of 1/60 s end at 4.85 s, off the 1 s loop boundary, so a time reset to a whole second changes the pose.
		const int32 NumTicks = 291;

		auto Run = [&](bool bCollectGarbage, FCoveragePose& OutPose) -> FString
		{
			UUAFSystem* System = nullptr;
			bool bVarsOk = false;
			FString Error = BuildSystem([&](UUAFSystem* InSystem) { return MakeBoundBlend(InSystem, ClipA, ClipB, bVarsOk); }, System);
			if (!Error.IsEmpty())
			{
				return Error;
			}
			if (!bVarsOk)
			{
				return TEXT("Could not create the CovAlpha Input variable");
			}
			FCoverageRunner Runner;
			Error = Runner.Start(System, Mesh);
			if (!Error.IsEmpty())
			{
				return Error;
			}
			if (!Runner.SetInput(AlphaVar, System, 0.3f))
			{
				return TEXT("Could not set the CovAlpha Input variable");
			}
			bool bCollectedLastFrame = false;
			for (int32 Frame = 0; Frame < NumTicks; ++Frame)
			{
				Runner.Tick(1.0f / 60.0f);
				// The first update after each collection must still write a fresh pose.
				if (bCollectedLastFrame && !Runner.Read().bValid)
				{
					return FString::Printf(TEXT("frame %d: no fresh pose on the update after garbage collection"), Frame);
				}
				bCollectedLastFrame = bCollectGarbage && (Frame % 10) == 0;
				if (bCollectedLastFrame)
				{
					CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
				}
			}
			OutPose = Runner.Read();
			return OutPose.bValid ? FString() : FString(TEXT("no fresh pose at the end"));
		};

		const TWeakObjectPtr<UAnimSequence> WeakA = ClipA;
		const TWeakObjectPtr<UAnimSequence> WeakB = ClipB;
		FCoveragePose Reference;
		ASSERT_THAT(AreEqual(FString(), Run(false, Reference)));
		FCoveragePose WithGC;
		ASSERT_THAT(AreEqual(FString(), Run(true, WithGC)));

		double MaxT = 0.0, MaxR = 0.0;
		bool bNaN = false;
		int32 Compared = 0;
		WithGC.MaxDelta(Reference, MaxT, MaxR, bNaN, Compared);
		ASSERT_THAT(IsFalse(bNaN));
		ASSERT_THAT(AreEqual(Reference.LocalBones.Num(), Compared, TEXT("every bone compared")));
		ASSERT_THAT(IsTrue(MaxT < 1e-3 && MaxR < 1e-3, FString::Printf(TEXT("%d frames with GC every 10 frames vs without: max dT %g cm, max dR %g deg"), NumTicks, MaxT, MaxR)));
		// A relative check also passes when both runs stall, so pin the absolute value: clip A at 0.85 s (85 cm), clip B at 0, alpha 0.3.
		const double ExpectedX = 85.0 * (1.0 - HermiteCubic(0.3f));
		ASSERT_THAT(IsNear(ExpectedX, Reference.BoneTranslation(ProbeBone).X, 0.5, FString::Printf(TEXT("without GC: pelvis X %f (expected %f)"), Reference.BoneTranslation(ProbeBone).X, ExpectedX)));
		ASSERT_THAT(IsNear(ExpectedX, WithGC.BoneTranslation(ProbeBone).X, 0.5, FString::Printf(TEXT("with GC: pelvis X %f (expected %f)"), WithGC.BoneTranslation(ProbeBone).X, ExpectedX)));
		ASSERT_THAT(IsTrue(WeakA.IsValid() && WeakB.IsValid(), TEXT("clips referenced only by the Systems survived GC")));
	}

	// CovID: G2-088 - Value Bundle contents end-to-end (bone transforms, float curve, root motion on the Run Anim Node output)
	TEST_METHOD(OutputPose_CarriesBonesCurvesAndRootMotion)
	{
		const FName Curve(TEXT("CovCurve"));
		UAnimSequence* Clip = MakeKeyedSequence(Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), 30, 30,
			{
				FBoneKeySpec{ TEXT("root"), [](float A) { return FVector(130.0 * A, 0.0, 0.0); }, nullptr },
				FBoneKeySpec{ ProbeBone, [](float A) { return FVector(0.0, 0.0, 50.0 + 10.0 * A); }, nullptr }
			},
			{ FCurveKeySpec{ Curve, 0.0f, 1.0f } }, true,
			[](UAnimSequence* InSequence) { InSequence->bEnableRootMotion = true; });

		FCoveragePose Pose;
		ASSERT_THAT(AreEqual(FString(), EvaluateDesc(MakeSequencePlayer(Clip), Mesh, 0.05f, 10, Pose)));	// t = 0.5 s
		ASSERT_THAT(IsNear(55.0, Pose.BoneTranslation(ProbeBone).Z, 0.05, FString::Printf(TEXT("bone transform: pelvis Z = %f"), Pose.BoneTranslation(ProbeBone).Z)));
		const float* CurveValue = Pose.Curves.Find(Curve);
		ASSERT_THAT(IsTrue(CurveValue != nullptr, FString::Printf(TEXT("float curve present on the output pose (%d curves)"), Pose.Curves.Num())));
		CA_ASSUME(CurveValue != nullptr);
		ASSERT_THAT(IsNear(0.5f, *CurveValue, 0.01f, FString::Printf(TEXT("curve value %f at 0.5 s"), *CurveValue)));
		FTransform Delta;
		ASSERT_THAT(IsTrue(Pose.GetRootMotion(Delta), TEXT("RootMotionDelta present")));
		ASSERT_THAT(IsNear(6.5, Delta.GetTranslation().X, 0.1, FString::Printf(TEXT("RootMotionDelta %s (130 cm/s x 0.05 s)"), *Delta.GetTranslation().ToString())));
		ASSERT_THAT(IsTrue(FMath::Abs(Delta.GetTranslation().Y) < 0.1 && FMath::Abs(Delta.GetTranslation().Z) < 0.1, TEXT("RootMotionDelta travels along X only")));
		ASSERT_THAT(IsTrue(Delta.GetRotation().GetNormalized().Equals(FQuat::Identity, 1e-4), TEXT("RootMotionDelta has no rotation")));
	}
};

} // namespace UE::UAF::Coverage::PosePipeline

#endif // WITH_EDITOR
#endif // WITH_DEV_AUTOMATION_TESTS
