// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InverseMuscleActivationEditorLibrary.h"

#include "Animation/AnimCurveFilter.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimationAsset.h"
#include "Animation/AnimationPoseData.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/Skeleton.h"
#include "AssetToolsModule.h"
#include "BoneContainer.h"
#include "BonePose.h"
#include "ChaosDeformable/DeformableAsset.h"
#include "ChaosUnifiedDeformableSolver/ChaosDeformableInverseMuscleActivationCore.h"
#include "Curves/RichCurve.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "IAssetTools.h"
#include "InverseMuscleActivationPoseEvaluator.h"
#include "Math/Transform.h"
#include "Misc/FileHelper.h"
#include "Misc/FrameRate.h"
#include "Misc/MemStack.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "ReferenceSkeleton.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Function.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(InverseMuscleActivationEditorLibrary)

#define LOCTEXT_NAMESPACE "InverseMuscleActivationEditorLibrary"

DEFINE_LOG_CATEGORY_STATIC(LogInverseMuscleActivationEditor, Log, All);

namespace UE::Chaos::Deformable::InverseMuscleActivationEditorPrivate
{
	// Fiber activations this close to a bound count as pinned at it.
	constexpr double BoundTolerance = 1.0e-6;

	struct FFrameSample
	{
		int32 Frame = INDEX_NONE;
		double Time = 0.0;
		bool bSolved = false;
	};

	using FOnFrameEvaluated = TFunctionRef<void(const FFrameSample&, const FInverseMuscleActivationPoseEvaluator&, const ::Chaos::FInverseMuscleActivationDiagnostics*)>;

	/**
	 * Runs the anim node's per-frame solve over the sampled frames of AnimSequence (all of them when Frames is empty), in the given order,
	 * calling OnFrame after each one. Returns false with OutError when the setup is invalid.
	 */
	static bool EvaluateFrames(
		const UDeformableAsset* DeformableAsset,
		const UAnimSequence* AnimSequence,
		const FInverseMuscleActivationEvaluationSettings& Settings,
		TConstArrayView<int32> Frames,
		bool bCollectDiagnostics,
		FInverseMuscleActivationPoseEvaluator& Evaluator,
		FString& OutError,
		FOnFrameEvaluated OnFrame)
	{
		if (!DeformableAsset || !AnimSequence)
		{
			OutError = TEXT("A deformable asset and an animation sequence are required.");
			return false;
		}
		USkeleton* const Skeleton = AnimSequence->GetSkeleton();
		if (!Skeleton)
		{
			OutError = FString::Printf(TEXT("'%s' has no skeleton."), *AnimSequence->GetPathName());
			return false;
		}
		if (AnimSequence->IsValidAdditive())
		{
			OutError = FString::Printf(TEXT("'%s' is additive; only full-pose sequences are supported."), *AnimSequence->GetPathName());
			return false;
		}

		USkeletalMesh* const SkeletalMesh = Settings.SkeletalMesh ? Settings.SkeletalMesh.Get() : Skeleton->GetPreviewMesh();
		if (SkeletalMesh && !SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
		{
			OutError = FString::Printf(TEXT("'%s' has no skeleton."), *SkeletalMesh->GetPathName());
			return false;
		}
		UE_CLOGF(SkeletalMesh && SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() != Skeleton, LogInverseMuscleActivationEditor, Warning,
			"Inverse muscle activation: '%ls' uses skeleton '%ls', the sequence uses '%ls'; the pose is retargeted as at runtime.",
			*SkeletalMesh->GetPathName(), *SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()->GetPathName(), *Skeleton->GetPathName());
		UObject& BoneAsset = SkeletalMesh ? static_cast<UObject&>(*SkeletalMesh) : static_cast<UObject&>(*Skeleton);
		const int32 NumRequiredBones = SkeletalMesh ? SkeletalMesh->GetRefSkeleton().GetNum() : Skeleton->GetReferenceSkeleton().GetNum();

		TArray<FBoneIndexType> RequiredBoneIndices;
		RequiredBoneIndices.SetNumUninitialized(NumRequiredBones);
		for (int32 BoneIdx = 0; BoneIdx < NumRequiredBones; ++BoneIdx)
		{
			RequiredBoneIndices[BoneIdx] = static_cast<FBoneIndexType>(BoneIdx);
		}
		FBoneContainer RequiredBones;
		RequiredBones.InitializeTo(RequiredBoneIndices, UE::Anim::FCurveFilterSettings(UE::Anim::ECurveFilterMode::DisallowAll), BoneAsset);

		Evaluator.RefreshRig(DeformableAsset, Settings.ModelIndex, Settings.CollectionLODIndex, Settings.bClampActivationToOne, Settings.bBakeIfMissing,
			Settings.CurveNamePrefix, Settings.CurveNameOverrides);
		Evaluator.CacheBoneMapping(RequiredBones);
		Evaluator.SetHingeJoints(Settings.HingeJoints);
		if (!Evaluator.IsReady())
		{
			OutError = FString::Printf(TEXT("No valid inverse muscle activation rig for model %d LOD %d of '%s', or its joint bones are missing from '%s' (see the log)."),
				Settings.ModelIndex, Settings.CollectionLODIndex, *DeformableAsset->GetPathName(), *BoneAsset.GetPathName());
			return false;
		}

		const int32 NumSampledKeys = AnimSequence->GetNumberOfSampledKeys();
		const FFrameRate FrameRate = AnimSequence->GetSamplingFrameRate();
		TArray<int32> FramesToEvaluate;
		if (Frames.IsEmpty())
		{
			FramesToEvaluate.SetNumUninitialized(NumSampledKeys);
			for (int32 Frame = 0; Frame < NumSampledKeys; ++Frame)
			{
				FramesToEvaluate[Frame] = Frame;
			}
		}
		else
		{
			for (const int32 Frame : Frames)
			{
				if (Frame >= 0 && Frame < NumSampledKeys)
				{
					FramesToEvaluate.Add(Frame);
				}
				else
				{
					UE_LOGF(LogInverseMuscleActivationEditor, Warning, "Inverse muscle activation: frame %d is outside [0, %d) of '%ls'; skipped.", Frame, NumSampledKeys, *AnimSequence->GetPathName());
				}
			}
		}
		if (FramesToEvaluate.IsEmpty())
		{
			OutError = FString::Printf(TEXT("No frame of '%s' to evaluate."), *AnimSequence->GetPathName());
			return false;
		}

		::Chaos::FInverseMuscleActivationSolveOptions SolveOptions;
		SolveOptions.PassiveScale = Settings.PassiveScale;
		SolveOptions.PeakTensionScale = Settings.PeakTensionScale;
		::Chaos::FInverseMuscleActivationDiagnostics Diagnostics;
		Evaluator.ResetWarmStart();
		for (const int32 Frame : FramesToEvaluate)
		{
			// Pose, curve and attributes live on the anim memory stack, so they are scoped to the frame.
			FMemMark Mark(FMemStack::Get());
			FCompactPose Pose;
			Pose.SetBoneContainer(&RequiredBones);
			Pose.ResetToRefPose();
			FBlendedCurve Curve;
			Curve.InitFrom(RequiredBones);
			UE::Anim::FStackAttributeContainer Attributes;
			FAnimationPoseData PoseData(Pose, Curve, Attributes);

			FFrameSample Sample;
			Sample.Frame = Frame;
			Sample.Time = FrameRate.AsSeconds(Frame);
			AnimSequence->GetAnimationPose(PoseData, FAnimExtractContext(Sample.Time));

			if (!Settings.bWarmStart)
			{
				Evaluator.ResetWarmStart();
			}
			Sample.bSolved = Evaluator.Evaluate(Pose, FTransform::Identity, Settings.Gravity, Settings.ExternalForces, Settings.BoneMassScale, SolveOptions,
				bCollectDiagnostics ? &Diagnostics : nullptr);
			OnFrame(Sample, Evaluator, (bCollectDiagnostics && Sample.bSolved) ? &Diagnostics : nullptr);
		}
		return true;
	}

	static FString GetMuscleName(const FInverseMuscleActivationPoseEvaluator& Evaluator, int32 MuscleIdx)
	{
		const FName CurveName = Evaluator.GetMuscleOutputCurveNames()[MuscleIdx];
		return CurveName.IsNone() ? FString::Printf(TEXT("Muscle_%d"), MuscleIdx) : CurveName.ToString();
	}

	static TSharedRef<FJsonValueArray> MakeNumberArray(TConstArrayView<double> Values)
	{
		TArray<TSharedPtr<FJsonValue>> JsonValues;
		JsonValues.Reserve(Values.Num());
		for (const double Value : Values)
		{
			JsonValues.Add(MakeShared<FJsonValueNumber>(Value));
		}
		return MakeShared<FJsonValueArray>(JsonValues);
	}

	static TSharedRef<FJsonValueArray> MakeVectorValue(const FVector& Vector)
	{
		return MakeNumberArray({ Vector.X, Vector.Y, Vector.Z });
	}
} // namespace UE::Chaos::Deformable::InverseMuscleActivationEditorPrivate

bool UInverseMuscleActivationEditorLibrary::EvaluateInverseMuscleActivation(
	UDeformableAsset* DeformableAsset,
	UAnimSequence* AnimSequence,
	const FInverseMuscleActivationEvaluationSettings& Settings,
	const TArray<int32>& Frames,
	const FString& JsonFilePath,
	FString& OutSummary)
{
	using namespace UE::Chaos::Deformable;
	using namespace UE::Chaos::Deformable::InverseMuscleActivationEditorPrivate;

	TArray<TSharedPtr<FJsonValue>> JsonFrames;
	TArray<FString> MuscleNames;
	TArray<FString> RowNames;
	TArray<TArray<int32>> MuscleFibers;
	const TCHAR* const AxisNames[3] = { TEXT("X"), TEXT("Y"), TEXT("Z") };

	int32 NumFrames = 0;
	int32 NumSolved = 0;
	double MaxAbsResidual = -1.0;
	FString MaxResidualLocation;
	double SumFractionAtZero = 0.0;
	double SumFractionAtOne = 0.0;
	double MaxNormalizedLength = -1.0;
	FString MaxNormalizedLengthLocation;
	TArray<float> MusclePeakActivation;
	TArray<int32> MusclePeakFrame;

	FInverseMuscleActivationPoseEvaluator Evaluator;
	FString Error;
	const bool bEvaluated = EvaluateFrames(DeformableAsset, AnimSequence, Settings, Frames, /*bCollectDiagnostics = */ true, Evaluator, Error,
		[&](const FFrameSample& Sample, const FInverseMuscleActivationPoseEvaluator& FrameEvaluator, const ::Chaos::FInverseMuscleActivationDiagnostics* Diagnostics)
	{
		const ::Chaos::FInverseMuscleActivationRig& Rig = *FrameEvaluator.GetRig();
		if (MuscleNames.IsEmpty())
		{
			for (int32 MuscleIdx = 0; MuscleIdx < Rig.NumMuscles; ++MuscleIdx)
			{
				MuscleNames.Add(GetMuscleName(FrameEvaluator, MuscleIdx));
			}
			for (int32 JointIdx = 0; JointIdx < Rig.NumJoints; ++JointIdx)
			{
				for (const TCHAR* const AxisName : AxisNames)
				{
					RowNames.Add(Rig.BoneName[Rig.JointBoneIndices[JointIdx]].ToString() + TEXT(".") + AxisName);
				}
			}
			MuscleFibers.SetNum(Rig.NumMuscles);
			for (int32 FiberIdx = 0; FiberIdx < Rig.NumFibers; ++FiberIdx)
			{
				if (MuscleFibers.IsValidIndex(Rig.FiberMuscleIndex[FiberIdx]))
				{
					MuscleFibers[Rig.FiberMuscleIndex[FiberIdx]].Add(FiberIdx);
				}
			}
			MusclePeakActivation.Init(-1.f, Rig.NumMuscles);
			MusclePeakFrame.Init(INDEX_NONE, Rig.NumMuscles);
		}

		++NumFrames;
		TSharedRef<FJsonObject> JsonFrame = MakeShared<FJsonObject>();
		JsonFrame->SetNumberField(TEXT("frame"), Sample.Frame);
		JsonFrame->SetNumberField(TEXT("time"), Sample.Time);
		JsonFrame->SetBoolField(TEXT("solved"), Sample.bSolved);
		JsonFrames.Add(MakeShared<FJsonValueObject>(JsonFrame));
		if (!Sample.bSolved || !Diagnostics)
		{
			return;
		}
		++NumSolved;

		TArray<double> Activations;
		Activations.SetNumUninitialized(Rig.NumMuscles);
		for (int32 MuscleIdx = 0; MuscleIdx < Rig.NumMuscles; ++MuscleIdx)
		{
			Activations[MuscleIdx] = FrameEvaluator.GetCurveValue(MuscleIdx);
			if (Activations[MuscleIdx] > MusclePeakActivation[MuscleIdx])
			{
				MusclePeakActivation[MuscleIdx] = float(Activations[MuscleIdx]);
				MusclePeakFrame[MuscleIdx] = Sample.Frame;
			}
		}

		for (int32 Row = 0; Row < Diagnostics->Residual.Num(); ++Row)
		{
			if (FMath::Abs(Diagnostics->Residual[Row]) > MaxAbsResidual)
			{
				MaxAbsResidual = FMath::Abs(Diagnostics->Residual[Row]);
				MaxResidualLocation = FString::Printf(TEXT("frame %d, %s"), Sample.Frame, *RowNames[Row]);
			}
		}

		int32 NumAtZero = 0;
		int32 NumAtOne = 0;
		for (const double FiberActivation : Diagnostics->FiberActivation)
		{
			NumAtZero += (FiberActivation <= BoundTolerance) ? 1 : 0;
			NumAtOne += (FiberActivation >= 1.0 - BoundTolerance) ? 1 : 0;
		}
		const double NumFibers = double(FMath::Max(Diagnostics->FiberActivation.Num(), 1));
		const double FractionAtZero = double(NumAtZero) / NumFibers;
		const double FractionAtOne = double(NumAtOne) / NumFibers;
		SumFractionAtZero += FractionAtZero;
		SumFractionAtOne += FractionAtOne;

		TArray<double> MuscleMedianLength;
		TArray<double> MuscleMaxLength;
		MuscleMedianLength.Init(0.0, Rig.NumMuscles);
		MuscleMaxLength.Init(0.0, Rig.NumMuscles);
		TArray<double> Lengths;
		for (int32 MuscleIdx = 0; MuscleIdx < Rig.NumMuscles; ++MuscleIdx)
		{
			Lengths.Reset();
			for (const int32 FiberIdx : MuscleFibers[MuscleIdx])
			{
				Lengths.Add(Diagnostics->FiberNormalizedLength[FiberIdx]);
			}
			if (Lengths.IsEmpty())
			{
				continue;
			}
			Lengths.Sort();
			const int32 Middle = Lengths.Num() / 2;
			MuscleMedianLength[MuscleIdx] = (Lengths.Num() % 2) ? Lengths[Middle] : 0.5 * (Lengths[Middle - 1] + Lengths[Middle]);
			MuscleMaxLength[MuscleIdx] = Lengths.Last();
			if (Lengths.Last() > MaxNormalizedLength)
			{
				MaxNormalizedLength = Lengths.Last();
				MaxNormalizedLengthLocation = FString::Printf(TEXT("frame %d, %s"), Sample.Frame, *MuscleNames[MuscleIdx]);
			}
		}

		JsonFrame->SetField(TEXT("activations"), MakeNumberArray(Activations));
		JsonFrame->SetField(TEXT("externalTorque"), MakeNumberArray(Diagnostics->ExternalTorque));
		JsonFrame->SetField(TEXT("passiveTorque"), MakeNumberArray(Diagnostics->PassiveTorque));
		JsonFrame->SetField(TEXT("activeTorque"), MakeNumberArray(Diagnostics->ActiveTorque));
		JsonFrame->SetField(TEXT("maxPositiveActiveTorque"), MakeNumberArray(Diagnostics->MaxPositiveActiveTorque));
		JsonFrame->SetField(TEXT("maxNegativeActiveTorque"), MakeNumberArray(Diagnostics->MaxNegativeActiveTorque));
		JsonFrame->SetField(TEXT("residual"), MakeNumberArray(Diagnostics->Residual));
		JsonFrame->SetField(TEXT("muscleTorqueAtOne"), MakeNumberArray(Diagnostics->MuscleTorqueAtOne));
		TArray<double> Pivots;
		for (const FVector3f& Pivot : FrameEvaluator.GetJointPivots())
		{
			Pivots.Append({ double(Pivot.X), double(Pivot.Y), double(Pivot.Z) });
		}
		JsonFrame->SetField(TEXT("jointPivots"), MakeNumberArray(Pivots));
		JsonFrame->SetNumberField(TEXT("fractionFibersAtZero"), FractionAtZero);
		JsonFrame->SetNumberField(TEXT("fractionFibersAtOne"), FractionAtOne);
		JsonFrame->SetField(TEXT("muscleMedianNormalizedLength"), MakeNumberArray(MuscleMedianLength));
		JsonFrame->SetField(TEXT("muscleMaxNormalizedLength"), MakeNumberArray(MuscleMaxLength));
	});

	if (!bEvaluated)
	{
		OutSummary = TEXT("Inverse muscle activation evaluation failed: ") + Error;
		UE_LOGF(LogInverseMuscleActivationEditor, Error, "%ls", *OutSummary);
		return false;
	}

	if (!JsonFilePath.IsEmpty())
	{
		TSharedRef<FJsonObject> JsonSettings = MakeShared<FJsonObject>();
		JsonSettings->SetNumberField(TEXT("modelIndex"), Settings.ModelIndex);
		JsonSettings->SetNumberField(TEXT("collectionLODIndex"), Settings.CollectionLODIndex);
		JsonSettings->SetBoolField(TEXT("clampActivationToOne"), Settings.bClampActivationToOne);
		JsonSettings->SetField(TEXT("gravity"), MakeVectorValue(Settings.Gravity));
		JsonSettings->SetBoolField(TEXT("warmStart"), Settings.bWarmStart);
		JsonSettings->SetNumberField(TEXT("passiveScale"), Settings.PassiveScale);
		JsonSettings->SetNumberField(TEXT("boneMassScale"), Settings.BoneMassScale);
		JsonSettings->SetNumberField(TEXT("peakTensionScale"), Settings.PeakTensionScale);
		TArray<TSharedPtr<FJsonValue>> JsonForces;
		for (const FInverseMuscleActivationExternalForce& ExternalForce : Settings.ExternalForces)
		{
			TSharedRef<FJsonObject> JsonForce = MakeShared<FJsonObject>();
			JsonForce->SetStringField(TEXT("bone"), ExternalForce.BoneName.ToString());
			JsonForce->SetField(TEXT("force"), MakeVectorValue(ExternalForce.Force));
			JsonForce->SetStringField(TEXT("forceSpace"), ExternalForce.ForceSpace == EInverseMuscleActivationForceSpace::World ? TEXT("World") : TEXT("Component"));
			JsonForce->SetNumberField(TEXT("heldMass"), ExternalForce.HeldMass);
			JsonForce->SetField(TEXT("localOffset"), MakeVectorValue(ExternalForce.LocalOffset));
			JsonForces.Add(MakeShared<FJsonValueObject>(JsonForce));
		}
		JsonSettings->SetArrayField(TEXT("externalForces"), JsonForces);

		TSharedRef<FJsonObject> JsonRoot = MakeShared<FJsonObject>();
		JsonRoot->SetStringField(TEXT("deformableAsset"), DeformableAsset->GetPathName());
		JsonRoot->SetStringField(TEXT("animSequence"), AnimSequence->GetPathName());
		JsonRoot->SetStringField(TEXT("skeletalMesh"), Settings.SkeletalMesh ? Settings.SkeletalMesh->GetPathName() : FString());
		JsonRoot->SetStringField(TEXT("torqueUnits"), TEXT("kg cm^2/s^2 (1 N m = 1e4)"));
		JsonRoot->SetObjectField(TEXT("settings"), JsonSettings);
		TArray<TSharedPtr<FJsonValue>> JsonMuscleNames;
		for (const FString& MuscleName : MuscleNames)
		{
			JsonMuscleNames.Add(MakeShared<FJsonValueString>(MuscleName));
		}
		JsonRoot->SetArrayField(TEXT("muscles"), JsonMuscleNames);
		TArray<TSharedPtr<FJsonValue>> JsonRowNames;
		for (const FString& RowName : RowNames)
		{
			JsonRowNames.Add(MakeShared<FJsonValueString>(RowName));
		}
		JsonRoot->SetArrayField(TEXT("jointRows"), JsonRowNames);
		if (const ::Chaos::FInverseMuscleActivationRig* const Rig = Evaluator.GetRig())
		{
			auto BoneNames = [Rig](const TArray<int32>& Bones)
			{
				TArray<TSharedPtr<FJsonValue>> Names;
				for (const int32 BoneIdx : Bones)
				{
					Names.Add(MakeShared<FJsonValueString>(Rig->BoneName.IsValidIndex(BoneIdx) ? Rig->BoneName[BoneIdx].ToString() : FString()));
				}
				return Names;
			};
			JsonRoot->SetArrayField(TEXT("muscleOriginBone"), BoneNames(Rig->MuscleOriginBone));
			JsonRoot->SetArrayField(TEXT("muscleInsertionBone"), BoneNames(Rig->MuscleInsertionBone));
		}
		JsonRoot->SetArrayField(TEXT("frames"), JsonFrames);

		FString JsonString;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&JsonString);
		FJsonSerializer::Serialize(JsonRoot, Writer);
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(JsonFilePath), /*Tree = */ true);
		if (!FFileHelper::SaveStringToFile(JsonString, *JsonFilePath))
		{
			OutSummary = FString::Printf(TEXT("Inverse muscle activation evaluation failed: could not write '%s'."), *JsonFilePath);
			UE_LOGF(LogInverseMuscleActivationEditor, Error, "%ls", *OutSummary);
			return false;
		}
	}

	TArray<int32> MuscleOrder;
	for (int32 MuscleIdx = 0; MuscleIdx < MusclePeakActivation.Num(); ++MuscleIdx)
	{
		MuscleOrder.Add(MuscleIdx);
	}
	MuscleOrder.Sort([&MusclePeakActivation](int32 A, int32 B) { return MusclePeakActivation[A] > MusclePeakActivation[B]; });
	FString TopMuscles = NumSolved > 0 ? FString() : FString(TEXT("none"));
	for (int32 OrderIdx = 0; NumSolved > 0 && OrderIdx < FMath::Min(MuscleOrder.Num(), 5); ++OrderIdx)
	{
		const int32 MuscleIdx = MuscleOrder[OrderIdx];
		TopMuscles += FString::Printf(TEXT("%s%s %.3f (frame %d)"), OrderIdx > 0 ? TEXT(", ") : TEXT(""), *MuscleNames[MuscleIdx], MusclePeakActivation[MuscleIdx], MusclePeakFrame[MuscleIdx]);
	}
	const double SolvedCount = double(FMath::Max(NumSolved, 1));
	OutSummary = FString::Printf(
		TEXT("%s on %s: %d/%d frames solved, %d muscles, %d joint rows.\n")
		TEXT("Max |residual| %.4g (%s).\n")
		TEXT("Mean fiber fraction at 0: %.3f, at 1: %.3f.\n")
		TEXT("Max L/L0 %.3f (%s).\n")
		TEXT("Peak activations: %s.%s"),
		*AnimSequence->GetName(), *DeformableAsset->GetName(), NumSolved, NumFrames, MuscleNames.Num(), RowNames.Num(),
		FMath::Max(MaxAbsResidual, 0.0), *MaxResidualLocation,
		SumFractionAtZero / SolvedCount, SumFractionAtOne / SolvedCount,
		FMath::Max(MaxNormalizedLength, 0.0), *MaxNormalizedLengthLocation,
		*TopMuscles,
		JsonFilePath.IsEmpty() ? TEXT("") : *FString::Printf(TEXT("\nJSON: %s"), *JsonFilePath));
	UE_LOGF(LogInverseMuscleActivationEditor, Display, "%ls", *OutSummary);
	return NumSolved > 0;
}

UAnimSequence* UInverseMuscleActivationEditorLibrary::BakeInverseMuscleActivationCurves(
	UDeformableAsset* DeformableAsset,
	UAnimSequence* AnimSequence,
	const FInverseMuscleActivationEvaluationSettings& Settings,
	const FString& NewAssetPath,
	FString& OutSummary)
{
	using namespace UE::Chaos::Deformable;
	using namespace UE::Chaos::Deformable::InverseMuscleActivationEditorPrivate;

	auto Fail = [&OutSummary](const FString& Error) -> UAnimSequence*
	{
		OutSummary = TEXT("Inverse muscle activation bake failed: ") + Error;
		UE_LOGF(LogInverseMuscleActivationEditor, Error, "%ls", *OutSummary);
		return nullptr;
	};

	FText PackageNameError;
	if (!FPackageName::IsValidLongPackageName(NewAssetPath, /*bIncludeReadOnlyRoots = */ false, &PackageNameError))
	{
		return Fail(FString::Printf(TEXT("'%s' is not a valid asset path: %s"), *NewAssetPath, *PackageNameError.ToString()));
	}
	if (FPackageName::DoesPackageExist(NewAssetPath))
	{
		return Fail(FString::Printf(TEXT("'%s' already exists."), *NewAssetPath));
	}

	TArray<TArray<FRichCurveKey>> MuscleKeys;
	TArray<FName> CurveNames;
	int32 NumFrames = 0;
	int32 NumFailed = 0;
	FInverseMuscleActivationPoseEvaluator Evaluator;
	FString Error;
	const bool bEvaluated = EvaluateFrames(DeformableAsset, AnimSequence, Settings, TConstArrayView<int32>(), /*bCollectDiagnostics = */ false, Evaluator, Error,
		[&](const FFrameSample& Sample, const FInverseMuscleActivationPoseEvaluator& FrameEvaluator, const ::Chaos::FInverseMuscleActivationDiagnostics*)
	{
		if (CurveNames.IsEmpty())
		{
			CurveNames = TArray<FName>(FrameEvaluator.GetMuscleOutputCurveNames());
			MuscleKeys.SetNum(CurveNames.Num());
		}
		++NumFrames;
		if (!Sample.bSolved)
		{
			// The node passes the incoming curves through on a failed solve; the frame gets no key.
			++NumFailed;
			return;
		}
		for (int32 MuscleIdx = 0; MuscleIdx < CurveNames.Num(); ++MuscleIdx)
		{
			if (!CurveNames[MuscleIdx].IsNone())
			{
				MuscleKeys[MuscleIdx].Add(FRichCurveKey(float(Sample.Time), FrameEvaluator.GetCurveValue(MuscleIdx)));
			}
		}
	});
	if (!bEvaluated)
	{
		return Fail(Error);
	}

	IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	UAnimSequence* const NewSequence = Cast<UAnimSequence>(AssetTools.DuplicateAsset(FPackageName::GetShortName(NewAssetPath), FPackageName::GetLongPackagePath(NewAssetPath), AnimSequence));
	if (!NewSequence)
	{
		return Fail(FString::Printf(TEXT("could not duplicate '%s' to '%s'."), *AnimSequence->GetPathName(), *NewAssetPath));
	}

	int32 NumCurves = 0;
	IAnimationDataController& Controller = NewSequence->GetController();
	Controller.OpenBracket(LOCTEXT("BakeCurves", "Bake inverse muscle activation curves"), /*bShouldTransact = */ false);
	for (int32 MuscleIdx = 0; MuscleIdx < CurveNames.Num(); ++MuscleIdx)
	{
		if (CurveNames[MuscleIdx].IsNone() || MuscleKeys[MuscleIdx].IsEmpty())
		{
			continue;
		}
		const FAnimationCurveIdentifier CurveId(CurveNames[MuscleIdx], ERawCurveTrackTypes::RCT_Float);
		// A curve the source already has keeps its entry; its keys are replaced below.
		if (!NewSequence->GetDataModel()->FindFloatCurve(CurveId))
		{
			Controller.AddCurve(CurveId, AACF_Editable, /*bShouldTransact = */ false);
		}
		if (Controller.SetCurveKeys(CurveId, MuscleKeys[MuscleIdx], /*bShouldTransact = */ false))
		{
			++NumCurves;
		}
	}
	Controller.CloseBracket(/*bShouldTransact = */ false);
	NewSequence->MarkPackageDirty();

	OutSummary = FString::Printf(TEXT("Baked %d inverse muscle activation curves over %d frames (%d failed solves) of '%s' into '%s' (unsaved)."),
		NumCurves, NumFrames, NumFailed, *AnimSequence->GetPathName(), *NewSequence->GetPathName());
	UE_LOGF(LogInverseMuscleActivationEditor, Display, "%ls", *OutSummary);
	return NewSequence;
}

#undef LOCTEXT_NAMESPACE
