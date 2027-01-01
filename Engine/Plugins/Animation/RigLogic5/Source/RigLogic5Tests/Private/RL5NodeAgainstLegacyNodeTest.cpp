// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "AnimNode_RL5.h"
#include "AnimNode_RigLogic.h"
#include "DNA.h"
#include "DNA3Asset.h"
#include "DNA3AssetFactory.h"
#include "DNA3CoordinateSystem.h"
#include "DNA3LegacyDNAConverter.h"
#include "DNA3AssetUserData.h"
#include "DNA3CoordinateConvention.h"
#include "DNA3Image.h"
#include "DNA3ImportOptions.h"
#include "DNAAssetUserData.h"
#include "DNACommon.h"
#include "DNAIndexMapping.h"
#include "DNAReader.h"
#include "DNAUtils.h"
#include "RL5AuthoredRig.h"
#include "RL5MeshMapping.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimNodeBase.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimationAsset.h"
#include "Animation/Skeleton.h"
#include "BoneContainer.h"
#include "BoneIndices.h"
#include "Components/SkeletalMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/MemStack.h"
#include "Misc/Paths.h"
#include "ReferenceSkeleton.h"
#include "RigLogic.h"
#include "SharedRigRuntimeContext.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <arrayview/ArrayView.h>
#include <dna3/Fragment.h>
#include <dna3/Views.h>
#include <dna3/types/Objects.h>
#include <dna3/views/Descriptor.h>
#include <dna3/views/Joints.h>
#include <dna3/views/Twists.h>
#include <dna3algo/Objects.h>
#include <dna3algo/Validation.h>
#include <dna3tools/Convert.h>
#include <dna3tools/Report.h>
#include <pma/ScopedPtr.h>
#include <tdm/Types.h>
#include <trio/streams/MemoryStream.h>

namespace UE::DNA3Editor::LegacyNodeTests
{
	// Both nodes store float weights on the desktop the editor runs on. Translations and scales are sums of
	// the same products; a rotation is a quaternion element, and the widest class between the two evaluators is
	// a half rotation the import rewrites as a twist, which RigLogic 5's own parity tool bounds per rig. The
	// curves' tolerance is that tool's for what an RBF solver feeds ("distance and kernel functions through the
	// platform's libm", absolute). A curve only one node writes counts as 0 on the other side where the mesh is built for the rig.
	static constexpr double JointTolerance = 1.0e-4;
	static constexpr double RotationTolerance = 1.0e-2;
	static constexpr float CurveTolerance = 2.0e-6f;
	// One node in two systems, or on the rig with and without the import's rewrite off what the rewrite
	// changed: the same sums, relabelled.
	static constexpr double SystemTolerance = 1.0e-5;
	// Between a solver's poses the legacy node is the far side: its solver takes the arc between two quaternions
	// as acos(2 dot^2 - 1) in float, which loses the arc where they nearly coincide, in its interpolation matrix
	// too, so every weight is off. Against the weights of the double-precision oracle of RigLogic 5's parity tool
	// carried through the joint rows, on the suite's rigs from a tenth of the way to a pose to 0.999 of it, the
	// legacy library is off by up to translation 1.06e-2 and scale 7.7e-4 and RigLogic 5 by 6.8e-6 and 5.5e-7.
	// A bound is twice the error of the side it checks: the legacy library's between the two nodes, RigLogic 5's
	// between its node in two systems.
	static constexpr double TranslationToleranceBetweenPoses = 2.0 * 1.06e-2;
	static constexpr double ScaleToleranceBetweenPoses = 2.0 * 7.7e-4;
	static constexpr double SystemToleranceBetweenPoses = 2.0 * 6.8e-6;
	// A joint within this of a pose's rotation, element by element, is held at the pose: the legacy plugin's
	// neutral through its float inverse and back.
	static constexpr double PoseTolerance = 1.0e-6;

	// One coordinate system both nodes evaluate in, as the legacy plugin configures a rig in it. The transform
	// policy makes the legacy reader convert the file to the configuration's system.
	struct FSystemCase
	{
		const TCHAR* Label;
		FDNAConfig LegacyConfig;
	};

	// The legacy import factory's configuration from the default settings: a default FDNAConfig under the
	// transform policy.
	static FDNAConfig DefaultLegacyConfig()
	{
		FDNAConfig Config;
		Config.CoordinateSystemTransformPolicy = ECoordinateSystemTransformPolicy::Transform;
		return Config;
	}

	// The legacy configuration's system as the import options name it; one that names none is an error.
	static FDNA3CoordinateSystem SystemOf(FAutomationTestBase& Test, const FDNAConfig& Config)
	{
		const TOptional<FDNA3CoordinateSystem> System = FDNA3LegacyDNAConverter::ConfiguredSystemOf(Config);
		if (!System.IsSet())
		{
			Test.AddError(TEXT("a legacy configuration names no coordinate system"));
		}
		return System.Get(FDNA3CoordinateSystem());
	}

	// The proxy's own initialization and required-bones pass, without a registered component or a world.
	struct FTestAnimInstanceProxy : public FAnimInstanceProxy
	{
		using FAnimInstanceProxy::FAnimInstanceProxy;
		using FAnimInstanceProxy::Initialize;
		using FAnimInstanceProxy::RecalcRequiredBones;
	};

	// Both nodes' source: one pose, in compact pose order, and the control curves.
	struct FPoseAndCurves : public FAnimNode_Base
	{
		virtual void Evaluate_AnyThread(FPoseContext& Output) override
		{
			Output.ResetToRefPose();
			if (Pose.Num() == Output.Pose.GetNumBones())
			{
				for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
				{
					Output.Pose[Bone] = Pose[Bone.GetInt()];
				}
			}
			for (const TPair<FName, float>& Curve : Curves)
			{
				Output.Curve.Set(Curve.Key, Curve.Value);
			}
		}

		TArray<FTransform> Pose;
		TArray<TPair<FName, float>> Curves;
	};

	struct FEvaluated
	{
		TArray<FTransform> Pose;
		TMap<FName, float> Curves;
	};

	static FEvaluated Evaluate(FAnimNode_Base& Node, FAnimInstanceProxy* Proxy)
	{
		FEvaluated Result;
		// The pose context's memory goes back with each evaluation.
		FMemMark MemMark(FMemStack::Get());
		FPoseContext Output(Proxy);
		Node.Evaluate_AnyThread(Output);
		Result.Pose.Reserve(Output.Pose.GetNumBones());
		for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
		{
			Result.Pose.Add(Output.Pose[Bone]);
		}
		Output.Curve.ForEachElement([&Result](const UE::Anim::FCurveElement& Element)
		{
			Result.Curves.Add(Element.Name, Element.Value);
		});
		return Result;
	}

	// What is stated in the system From as it reads in the system To: every axis of To is an axis of From or its
	// opposite, so a translation's elements are relabelled and signed, a scale's relabelled, and a rotation's
	// axis relabelled and signed as a translation is and turned over where the two systems differ in handedness.
	struct FRebase
	{
		FRebase(const FDNA3CoordinateSystem& From, const FDNA3CoordinateSystem& To)
		{
			const EDNA3AxisDirection Source[3] = {From.XAxis, From.YAxis, From.ZAxis};
			const EDNA3AxisDirection Target[3] = {To.XAxis, To.YAxis, To.ZAxis};
			for (int32 T = 0; T < 3; ++T)
			{
				for (int32 S = 0; S < 3; ++S)
				{
					// Left and Right, Up and Down, Front and Back are consecutive enumerators.
					if ((static_cast<uint8>(Source[S]) >> 1) == (static_cast<uint8>(Target[T]) >> 1))
					{
						Axis[T] = S;
						Sign[T] = (Source[S] == Target[T]) ? 1.0 : -1.0;
					}
				}
			}
			const bool bEvenPermutation = (Axis[0] == 0 && Axis[1] == 1) || (Axis[0] == 1 && Axis[1] == 2) || (Axis[0] == 2 && Axis[1] == 0);
			Handedness = (bEvenPermutation ? 1.0 : -1.0) * Sign[0] * Sign[1] * Sign[2];
		}

		FQuat Rotation(const FQuat& Stated) const
		{
			const FVector RotationAxis(Stated.X, Stated.Y, Stated.Z);
			return FQuat(
				Handedness * Sign[0] * RotationAxis[Axis[0]],
				Handedness * Sign[1] * RotationAxis[Axis[1]],
				Handedness * Sign[2] * RotationAxis[Axis[2]],
				Stated.W);
		}

		FTransform Transform(const FTransform& Stated) const
		{
			const FVector Translation = Stated.GetTranslation();
			const FVector Scale = Stated.GetScale3D();
			return FTransform(
				Rotation(Stated.GetRotation()),
				FVector(Sign[0] * Translation[Axis[0]], Sign[1] * Translation[Axis[1]], Sign[2] * Translation[Axis[2]]),
				FVector(Scale[Axis[0]], Scale[Axis[1]], Scale[Axis[2]]));
		}

		int32 Axis[3] = {0, 1, 2};
		double Sign[3] = {1.0, 1.0, 1.0};
		double Handedness = 1.0;
	};

	static FEvaluated Rebased(const FEvaluated& Evaluated, const FDNA3CoordinateSystem& From, const FDNA3CoordinateSystem& To)
	{
		const FRebase Rebase(From, To);
		FEvaluated Result;
		Result.Curves = Evaluated.Curves;
		Result.Pose.Reserve(Evaluated.Pose.Num());
		for (const FTransform& Transform : Evaluated.Pose)
		{
			Result.Pose.Add(Rebase.Transform(Transform));
		}
		return Result;
	}

	// The largest difference of each kind between two evaluations, over the frames accumulated.
	struct FDifference
	{
		double Translation = 0.0;
		double Rotation = 0.0;
		double Scale = 0.0;
		float Curve = 0.0f;
		// The largest value among the curves only one node writes.
		float CurveOfOneNodeAlone = 0.0f;
		int32 CurvesOfTheLegacyNodeAlone = 0;
		int32 CurvesOfTheNodeAlone = 0;
		// How many bones differ by more than 1e-4, summed over the frames accumulated.
		int32 BonesOfDifferentTranslation = 0;
		int32 BonesOfDifferentRotation = 0;
		int32 BonesOfDifferentScale = 0;
		FName WorstCurve;
		float WorstCurveLegacy = 0.0f;
		float WorstCurveNode = 0.0f;
		int32 DifferingCurves = 0;

		void Accumulate(const FEvaluated& Legacy, const FEvaluated& Node)
		{
			AccumulateBones(Legacy, Node, TConstArrayView<uint16>());
			AccumulateCurves(Legacy, Node);
		}

		// Attributes holds, per bone, the attributes compared as FRL5JointMapping's bits; a bone past it is
		// compared whole.
		void AccumulateBones(const FEvaluated& Legacy, const FEvaluated& Node, TConstArrayView<uint16> Attributes)
		{
			for (int32 Bone = 0; Bone < Legacy.Pose.Num() && Bone < Node.Pose.Num(); ++Bone)
			{
				const uint16 Compared = Attributes.IsValidIndex(Bone) ? Attributes[Bone] : FRL5JointMapping::AllAttributes;
				const FTransform& A = Legacy.Pose[Bone];
				const FTransform& B = Node.Pose[Bone];
				double BoneTranslation = 0.0;
				double BoneScale = 0.0;
				for (int32 Axis = 0; Axis < 3; ++Axis)
				{
					if ((Compared & (1 << Axis)) != 0)
					{
						BoneTranslation = FMath::Max(BoneTranslation, FMath::Abs(A.GetTranslation()[Axis] - B.GetTranslation()[Axis]));
					}
					if ((Compared & (0x080 << Axis)) != 0)
					{
						BoneScale = FMath::Max(BoneScale, FMath::Abs(A.GetScale3D()[Axis] - B.GetScale3D()[Axis]));
					}
				}
				BonesOfDifferentTranslation += (BoneTranslation > 1.0e-4) ? 1 : 0;
				Translation = FMath::Max(Translation, BoneTranslation);
				BonesOfDifferentScale += (BoneScale > 1.0e-4) ? 1 : 0;
				Scale = FMath::Max(Scale, BoneScale);
				if ((Compared & FRL5JointMapping::Rotation) != 0)
				{
					// A quaternion and its negation are one rotation.
					const FQuat Q = A.GetRotation();
					const FQuat R = ((Q | B.GetRotation()) < 0.0) ? -B.GetRotation() : B.GetRotation();
					const double BoneRotation = FMath::Max(FMath::Max(FMath::Abs(Q.X - R.X), FMath::Abs(Q.Y - R.Y)), FMath::Max(FMath::Abs(Q.Z - R.Z), FMath::Abs(Q.W - R.W)));
					BonesOfDifferentRotation += (BoneRotation > 1.0e-4) ? 1 : 0;
					Rotation = FMath::Max(Rotation, BoneRotation);
				}
			}
		}

		// Named null compares every curve; otherwise the curves it holds where bNamedOnes, the others where not.
		void AccumulateCurves(const FEvaluated& Legacy, const FEvaluated& Node, const TSet<FName>* Named = nullptr, bool bNamedOnes = false)
		{
			for (const TPair<FName, float>& Element : Legacy.Curves)
			{
				if (Named != nullptr && Named->Contains(Element.Key) != bNamedOnes)
				{
					continue;
				}
				const float* Other = Node.Curves.Find(Element.Key);
				if (Other == nullptr)
				{
					++CurvesOfTheLegacyNodeAlone;
					CurveOfOneNodeAlone = FMath::Max(CurveOfOneNodeAlone, FMath::Abs(Element.Value));
					continue;
				}
				const float CurveDifference = FMath::Abs(Element.Value - *Other);
				DifferingCurves += (CurveDifference > 0.0f) ? 1 : 0;
				if (CurveDifference > Curve)
				{
					WorstCurve = Element.Key;
					WorstCurveLegacy = Element.Value;
					WorstCurveNode = *Other;
				}
				Curve = FMath::Max(Curve, CurveDifference);
			}
			for (const TPair<FName, float>& Element : Node.Curves)
			{
				if (!Legacy.Curves.Contains(Element.Key) && (Named == nullptr || Named->Contains(Element.Key) == bNamedOnes))
				{
					++CurvesOfTheNodeAlone;
					CurveOfOneNodeAlone = FMath::Max(CurveOfOneNodeAlone, FMath::Abs(Element.Value));
				}
			}
		}
	};

	// A control's value at a frame: 0 at frame 0, then spread over [0, 1] by an integer hash.
	static float ControlValue(uint32 Frame, uint32 Control)
	{
		if (Frame == 0)
		{
			return 0.0f;
		}
		const uint32 Hash = (Control * 2654435761u) ^ (Frame * 2246822519u);
		return static_cast<float>((Hash >> 8) & 0xFFFFu) / 65535.0f;
	}

	// A joint's rotation off its pose at a frame past 0, spread by the same hash over every axis and up to a
	// radian: stated in the default import options' system and read in System, so a frame is one pose in
	// every system.
	static FQuat SpreadRotation(uint32 Frame, uint32 Joint, const FDNA3CoordinateSystem& System)
	{
		const auto Spread = [Frame, Joint](uint32 Element) { return static_cast<double>(ControlValue(Frame, Joint * 4u + Element)) * 2.0 - 1.0; };
		const FVector Axis = FVector(Spread(0), Spread(1), Spread(2)).GetSafeNormal(UE_SMALL_NUMBER, FVector::XAxisVector);
		return FRebase(FDNA3CoordinateSystem(), System).Rotation(FQuat(Axis, Spread(3)));
	}

	static FName CurveOf(const FString& RigName)
	{
		FString Object;
		FString Attribute;
		return RigName.Split(TEXT("."), &Object, &Attribute) ? FName(*(Object + TEXT("_") + Attribute)) : FName(*RigName);
	}

	// The converter's result for a legacy file is the suite's twin: a twin the semantic gate refuses is a rig the
	// import refuses, with error lines this test would have to expect one by one.
	static bool PassesTheSemanticGate(const FString& TwinPath)
	{
		TArray<uint8> TwinBytes;
		const TSharedPtr<FDNA3Image> Twin = FFileHelper::LoadFileToArray(TwinBytes, *TwinPath) ? FDNA3ImageTestSeam::Load(MoveTemp(TwinBytes)).Image : nullptr;
		return Twin.IsValid() && dna3algo::validate(Twin->TryLock()->GetDNA());
	}

	// The legacy plugin rewrites some files as it loads them (a rig authored Z-up under a Y-up declaration): its
	// reader then declares another system than the file, which the twin states as written, and the two nodes
	// evaluate different rigs.
	static bool IsRepairedByTheLegacyPlugin(const FString& LegacyPath, const FString& TwinPath)
	{
		TArray<uint8> TwinBytes;
		const TSharedPtr<FDNA3Image> Twin = FFileHelper::LoadFileToArray(TwinBytes, *TwinPath) ? FDNA3ImageTestSeam::Load(MoveTemp(TwinBytes)).Image : nullptr;
		const TSharedPtr<IDNAReader> Reader = LoadDNAFromFile(LegacyPath);
		if (!Twin.IsValid() || !Reader.IsValid())
		{
			return false;
		}
		const tdm::coord_sys Written = Twin->TryLock()->GetDNA().fragments()[0]->descriptor().coordinateSystem();
		const FCoordinateSystem Read = Reader->GetCoordinateSystem();
		return static_cast<int32>(Written.x) != static_cast<int32>(Read.XAxis) ||
			static_cast<int32>(Written.y) != static_cast<int32>(Read.YAxis) ||
			static_cast<int32>(Written.z) != static_cast<int32>(Read.ZAxis);
	}

	// The system the file declares, as its twin states it as written, configured for the legacy plugin under the
	// transform policy with the file's rotation sequence: the legacy reader converts nothing there, so the legacy
	// node is an oracle of the whole rig, its ML outputs included. Unset where the twin does not load.
	static TOptional<FSystemCase> FilesOwnSystemOf(const FString& TwinPath)
	{
		TArray<uint8> TwinBytes;
		const TSharedPtr<FDNA3Image> Twin = FFileHelper::LoadFileToArray(TwinBytes, *TwinPath) ? FDNA3ImageTestSeam::Load(MoveTemp(TwinBytes)).Image : nullptr;
		if (!Twin.IsValid())
		{
			return {};
		}
		const auto Locked = Twin->TryLock();
		if (Locked->GetDNA().fragments().size() == 0u)
		{
			return {};
		}
		const dna3::Fragment& Fragment = *Locked->GetDNA().fragments()[0];
		const FDNA3CoordinateSystem System = UE::DNA3Editor::Private::SystemOf(Fragment);
		const auto Direction = [](EDNA3AxisDirection Axis) { return static_cast<EDirection>(Axis); };
		const auto Sign = [](EDNA3RotationDirection Rotation) { return Rotation == EDNA3RotationDirection::Negative ? ERotationDirection::Negative : ERotationDirection::Positive; };
		FSystemCase Own{TEXT("the file's own system"), DefaultLegacyConfig()};
		Own.LegacyConfig.CoordinateSystem.XAxis = Direction(System.XAxis);
		Own.LegacyConfig.CoordinateSystem.YAxis = Direction(System.YAxis);
		Own.LegacyConfig.CoordinateSystem.ZAxis = Direction(System.ZAxis);
		Own.LegacyConfig.RotationSign = FRotationSign(Sign(System.XRotation), Sign(System.YRotation), Sign(System.ZRotation));
		Own.LegacyConfig.FaceWindingOrder = System.FaceWinding == EDNA3FaceWinding::Clockwise ? EFaceWindingOrder::CW : EFaceWindingOrder::CCW;
		Own.LegacyConfig.RotationSequence = static_cast<decltype(Own.LegacyConfig.RotationSequence)>(Fragment.descriptor().rotationSequence());
		return Own;
	}

	// A legacy RBF solver every raw control of which is a rotation element of a bone the legacy node reads:
	// those bones, and their rotations at each of the solver's poses.
	struct FLegacySolver
	{
		FString Name;
		TArray<int32> Bones;
		TArray<TArray<FQuat>> Poses;
	};

	// What the legacy node reads off the incoming pose of a mesh, from its own mapping and the legacy reader.
	struct FLegacyDrivers
	{
		// The bones whose rotations it feeds to raw controls.
		TArray<int32> Bones;
		TArray<FLegacySolver> Solvers;
		// The solvers of the rig's first LOD, Solvers among them.
		int32 NumSolvers = 0;
	};

	static bool IsAt(const FQuat& Rotation, const FQuat& Pose)
	{
		return FMath::Max(FMath::Max(FMath::Abs(Rotation.X - Pose.X), FMath::Abs(Rotation.Y - Pose.Y)), FMath::Max(FMath::Abs(Rotation.Z - Pose.Z), FMath::Abs(Rotation.W - Pose.W))) <= PoseTolerance;
	}

	static FLegacyDrivers ReadLegacyDrivers(UDNA* LegacyAsset, const USkeletalMesh& Mesh)
	{
		using FDriver = FDNAIndexMapping::FMeshPoseBoneControlAttributeMapping;

		FLegacyDrivers Drivers;
		const TSharedPtr<IDNAReader> Reader = LegacyAsset->GetDNAReader();
		const TSharedPtr<FSharedRigRuntimeContext> Context = LegacyAsset->GetRigRuntimeContext();
		const TSharedPtr<FDNAIndexMapping> Mapping = LegacyAsset->GetDNAIndexMapping(Mesh.GetPartial<FSkeletalMeshEngineData>().GetSkeleton(), &Mesh);
		if (!Reader.IsValid() || !Context.IsValid() || !Mapping.IsValid() || Reader->GetLODCount() == 0)
		{
			return Drivers;
		}
		// The legacy node reads a joint as the inverse of its neutral rotation times the pose's: a pose's values
		// are read off the neutral, the inverse of that inverse, times them.
		TArray<const FDriver*> Read;
		for (const FDriver& Driver : Mapping->DriverJointsToControlAttributesMap)
		{
			if (Context->InverseNeutralJointRotations.IsValidIndex(Driver.DNAJointIndex))
			{
				Read.Add(&Driver);
				Drivers.Bones.Add(Driver.MeshPoseBoneIndex.GetInt());
			}
		}
		for (const uint16 Solver : Reader->GetRBFSolverIndicesForLOD(0))
		{
			++Drivers.NumSolvers;
			const TArrayView<const uint16> Controls = Reader->GetRBFSolverRawControlIndices(Solver);
			const TArrayView<const float> Values = Reader->GetRBFSolverRawControlValues(Solver);
			const auto ElementOf = [&Controls](int32 Control) { return Control != INDEX_NONE ? static_cast<int32>(Controls.Find(static_cast<uint16>(Control))) : INDEX_NONE; };
			FLegacySolver Posed;
			TArray<FQuat> Neutral;
			// Per bone, where its four elements are among a pose's values.
			TArray<int32> Elements;
			for (const FDriver* Driver : Read)
			{
				const int32 Element[4] = {ElementOf(Driver->RotationX), ElementOf(Driver->RotationY), ElementOf(Driver->RotationZ), ElementOf(Driver->RotationW)};
				if (Element[0] != INDEX_NONE && Element[1] != INDEX_NONE && Element[2] != INDEX_NONE && Element[3] != INDEX_NONE)
				{
					const FQuat& Inverse = Context->InverseNeutralJointRotations[Driver->DNAJointIndex];
					Posed.Bones.Add(Driver->MeshPoseBoneIndex.GetInt());
					Neutral.Add(FQuat(-Inverse.X, -Inverse.Y, -Inverse.Z, Inverse.W) / Inverse.SizeSquared());
					Elements.Append(Element, 4);
				}
			}
			if (Posed.Bones.Num() == 0 || Posed.Bones.Num() * 4 != Controls.Num() || Values.Num() % Controls.Num() != 0)
			{
				continue;
			}
			for (int32 Pose = 0; Pose < Values.Num() / Controls.Num(); ++Pose)
			{
				const float* Value = Values.GetData() + Pose * Controls.Num();
				TArray<FQuat>& Rotations = Posed.Poses.AddDefaulted_GetRef();
				for (int32 Bone = 0; Bone < Posed.Bones.Num(); ++Bone)
				{
					const int32* Element = Elements.GetData() + Bone * 4;
					Rotations.Add(Neutral[Bone] * FQuat(Value[Element[0]], Value[Element[1]], Value[Element[2]], Value[Element[3]]));
				}
			}
			Posed.Name = Reader->GetRBFSolverName(Solver);
			Drivers.Solvers.Add(MoveTemp(Posed));
		}
		return Drivers;
	}

	// The control curves of one compared frame.
	using FFrameCurves = TArray<TPair<FName, float>>;

	// What both nodes take in at one compared frame: the control curves, and the rotations of the bones the
	// incoming pose turns off the source pose.
	struct FInputFrame
	{
		FFrameCurves Curves;
		TMap<int32, FQuat> Turned;
	};

	// The pose of Solver the incoming pose of Frame holds every bone of it at; INDEX_NONE between its poses.
	static int32 PoseHeld(const FLegacySolver& Solver, const FInputFrame& Frame, const TArray<FTransform>& SourcePose)
	{
		for (int32 Pose = 0; Pose < Solver.Poses.Num(); ++Pose)
		{
			bool bHeld = true;
			for (int32 Bone = 0; bHeld && Bone < Solver.Bones.Num(); ++Bone)
			{
				const FQuat* Turned = Frame.Turned.Find(Solver.Bones[Bone]);
				bHeld = SourcePose.IsValidIndex(Solver.Bones[Bone]) && IsAt(Turned != nullptr ? *Turned : SourcePose[Solver.Bones[Bone]].GetRotation(), Solver.Poses[Pose][Bone]);
			}
			if (bHeld)
			{
				return Pose;
			}
		}
		return INDEX_NONE;
	}

	// The frames that turn the joints a rig reads, under Curves. Each solver's bones go from the source pose to
	// each of its poses that is another, along the arc the pose's quaternion states: halfway and to the pose
	// itself, and nine tenths of the way to its last pose; solvers sharing no bone are turned in one frame.
	// Then every bone of Read is turned at once by a spread rotation, at three frames.
	static void AddTurnedFrames(const FLegacyDrivers& Drivers, TConstArrayView<int32> Read, const TArray<FTransform>& SourcePose, const FDNA3CoordinateSystem& System, const FFrameCurves& Curves, TArray<FInputFrame>& Frames)
	{
		static constexpr double NearThePose = 0.9;
		int32 NumPoses = 0;
		for (const FLegacySolver& Solver : Drivers.Solvers)
		{
			NumPoses = FMath::Max(NumPoses, Solver.Poses.Num());
		}
		for (int32 Pose = 0; Pose < NumPoses; ++Pose)
		{
			for (const double Way : {0.5, NearThePose, 1.0})
			{
				TArray<const FLegacySolver*> Left;
				for (const FLegacySolver& Solver : Drivers.Solvers)
				{
					if (Solver.Poses.IsValidIndex(Pose) && PoseHeld(Solver, FInputFrame(), SourcePose) != Pose && (Way != NearThePose || Pose == Solver.Poses.Num() - 1))
					{
						Left.Add(&Solver);
					}
				}
				while (Left.Num() > 0)
				{
					FInputFrame Frame;
					Frame.Curves = Curves;
					for (int32 Index = 0; Index < Left.Num();)
					{
						const FLegacySolver& Solver = *Left[Index];
						if (Solver.Bones.ContainsByPredicate([&Frame](int32 Bone) { return Frame.Turned.Contains(Bone); }))
						{
							++Index;
							continue;
						}
						for (int32 Bone = 0; Bone < Solver.Bones.Num(); ++Bone)
						{
							const FQuat& At = Solver.Poses[Pose][Bone];
							Frame.Turned.Add(Solver.Bones[Bone], Way < 1.0 ? FQuat::SlerpFullPath(SourcePose[Solver.Bones[Bone]].GetRotation(), At, Way) : At);
						}
						Left.RemoveAt(Index);
					}
					Frames.Add(MoveTemp(Frame));
				}
			}
		}
		for (uint32 Spread = 1; Read.Num() > 0 && Spread <= 3; ++Spread)
		{
			FInputFrame& Frame = Frames.AddDefaulted_GetRef();
			Frame.Curves = Curves;
			for (const int32 Bone : Read)
			{
				Frame.Turned.Add(Bone, SourcePose[Bone].GetRotation() * SpreadRotation(Spread, static_cast<uint32>(Bone), System));
			}
		}
	}

	// Every defined object of one kind in a fragment, with its table position.
	class FDefinedObjects final : public dna3algo::ObjectEnumerator
	{
	public:
		FDefinedObjects(const dna3::Fragment& Fragment, n2io::ObjectType Type)
		{
			dna3algo::definedObjects(Fragment, Type, this);
		}

		virtual bool visit(n2io::PersistentId Id, const dna3algo::ObjectSlot& At) override
		{
			Ids.Add(Id);
			Slots.Add(At);
			return true;
		}

		TArray<n2io::PersistentId> Ids;
		TArray<dna3algo::ObjectSlot> Slots;
	};

	// What the import's half-rotation rewrite changed of a rig on a mesh, read from the rig imported with it
	// and without it.
	struct FRewrite
	{
		// A bone a twist the rewrite added drives, and the solver of that twist's name among
		// FLegacyDrivers::Solvers: the rewrite names the twist after the solver it replaces.
		struct FJoint
		{
			int32 Bone = INDEX_NONE;
			int32 Solver = INDEX_NONE;
		};

		TArray<FJoint> Joints;
		// Per bone, the attributes the rig writes without the rewrite and not with it, as FRL5JointMapping's bits.
		TArray<uint16> DroppedRows;
		int32 NumDroppedRows = 0;
	};

	// The bone of RefSkeleton named as the joint Id of Joints, Fragment's; INDEX_NONE for none.
	static int32 BoneOf(const dna3::Fragment& Fragment, const FDefinedObjects& Joints, n2io::PersistentId Id, const FReferenceSkeleton& RefSkeleton)
	{
		const int32 Joint = Joints.Ids.IndexOfByKey(Id);
		if (Joint == INDEX_NONE)
		{
			return INDEX_NONE;
		}
		const auto JointNames = Fragment.joints(static_cast<uint32>(Joints.Slots[Joint].unit)).names();
		if (Joints.Slots[Joint].slot >= JointNames.length())
		{
			return INDEX_NONE;
		}
		const auto Text = JointNames[Joints.Slots[Joint].slot];
		const FUTF8ToTCHAR Converted(Text.data(), static_cast<int32>(Text.length()));
		return RefSkeleton.FindBoneIndex(FName(*FString::ConstructFromPtrSize(Converted.Get(), Converted.Length())));
	}

	static FRewrite ReadRewrite(const FDNA3LockedImage& LockedWith, const FDNA3LockedImage& LockedWithout, const FRL5LODMapping& MappingWith, const FRL5LODMapping& MappingWithout, const FReferenceSkeleton& RefSkeleton, const FLegacyDrivers& Drivers)
	{
		const auto NameOf = [](const auto& Text)
		{
			const FUTF8ToTCHAR Converted(Text.data(), static_cast<int32>(Text.length()));
			return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
		};

		FRewrite Rewrite;
		TArray<uint16> Written;
		Written.Init(0, RefSkeleton.GetNum());
		Rewrite.DroppedRows.Init(0, RefSkeleton.GetNum());
		for (const FRL5JointMapping& Joint : MappingWith.Joints)
		{
			Written[Joint.Bone.GetInt()] = Joint.Written;
		}
		for (const FRL5JointMapping& Joint : MappingWithout.Joints)
		{
			const uint16 Dropped = static_cast<uint16>(Joint.Written & ~Written[Joint.Bone.GetInt()]);
			Rewrite.DroppedRows[Joint.Bone.GetInt()] = Dropped;
			Rewrite.NumDroppedRows += static_cast<int32>(FMath::CountBits(Dropped));
		}

		TArray<n2io::PersistentId> Before;
		for (const dna3::Fragment* Fragment : LockedWithout.GetDNA().fragments())
		{
			Before.Append(FDefinedObjects(*Fragment, dna3::objects::Twist).Ids);
		}
		for (const dna3::Fragment* Fragment : LockedWith.GetDNA().fragments())
		{
			const FDefinedObjects Twists(*Fragment, dna3::objects::Twist);
			const FDefinedObjects Joints(*Fragment, dna3::objects::Joint);
			for (int32 Twist = 0; Twist < Twists.Ids.Num(); ++Twist)
			{
				if (Before.Contains(Twists.Ids[Twist]))
				{
					continue;
				}
				const dna3algo::ObjectSlot At = Twists.Slots[Twist];
				const auto Table = Fragment->twists(static_cast<uint32>(At.unit));
				const auto Names = Table.names();
				const auto Outputs = Table.outputJointIds();
				const FString Name = At.slot < Names.length() ? NameOf(Names[At.slot]) : FString();
				const int32 Solver = Drivers.Solvers.IndexOfByPredicate([&Name](const FLegacySolver& Each) { return Each.Name.Equals(Name, ESearchCase::CaseSensitive); });
				if (At.slot >= Outputs.length())
				{
					continue;
				}
				const auto Driven = Outputs[At.slot];
				for (n2io::LengthType Output = 0; Output < Driven.length(); ++Output)
				{
					const int32 Bone = BoneOf(*Fragment, Joints, Driven[Output], RefSkeleton);
					if (Bone != INDEX_NONE)
					{
						Rewrite.Joints.Add({Bone, Solver});
					}
				}
			}
		}
		return Rewrite;
	}

	// What a compared frame feeds both nodes: no control at the source pose; controls at the source pose; turned
	// joints that hold no solver at a pose; turned joints that hold a solver at one of its poses the source pose
	// does not hold it at.
	enum class EFrameType : uint8
	{
		Rest,
		Controls,
		BetweenPoses,
		AtPoses,
		Num
	};

	// What both nodes gave on one mesh over a list of frames.
	struct FCompared
	{
		const FDifference& Of(EFrameType FrameType) const
		{
			return OfFrameType[static_cast<int32>(FrameType)];
		}

		bool bEvaluated = false;
		// The largest differences between the two nodes over the frames of each kind, on what is comparable.
		// Not compared: a row the rewrite dropped; an attribute the nodes are no oracle of each other for (FNoOracle); the rotation of a joint a rewritten solver drives where the
		// incoming pose holds the solver at none of its poses; at a frame that holds a solver at a pose, every
		// translation, scale and curve, the solver's distance to that pose being an arc cosine at 1, which the
		// last bit of a float puts at 0 or some 5e-4 radians off it in the legacy node, the weights of every pose
		// following; at a frame that turns joints between the poses, the curves the legacy node moves there,
		// which are its solvers' weights.
		FDifference OfFrameType[static_cast<int32>(EFrameType::Num)];
		// The rotations of the joints rewritten solvers drive, where the incoming pose holds the solver at one
		// of its poses, and between its poses.
		FDifference AtSolverPoses;
		FDifference BetweenSolverPoses;
		FDifference OnDroppedRows;
		// The translations, scales and curves not compared at the frames that hold a solver at a pose, and the
		// curves not compared at the other frames that turn joints.
		FDifference OnSolverOutputsAtPoses;
		FDifference OnSolverCurvesBetweenPoses;
		// The joints rewritten solvers drive that were compared at every pose of their solver.
		int32 NumJointsComparedAtEveryPose = 0;
		// Every frame but the first moved the legacy node's outputs off its pose of no controls, on the bones
		// the frame leaves to the source pose.
		bool bEveryFrameMoved = true;
		// Bones each node holds off the incoming pose at the frame of no controls, by 1e-3.
		int32 NodeBonesOffTheSourcePoseAtRest = 0;
		int32 LegacyBonesOffTheSourcePoseAtRest = 0;
		// The type of each frame, and what each node gave at it.
		TArray<EFrameType> FrameTypes;
		TArray<FEvaluated> Legacy;
		TArray<FEvaluated> Node;
	};

	// Both nodes on Mesh, which carries the legacy asset and the DNA3 asset, over Frames, the first of which
	// sets no control and turns no joint. SourcePose is the incoming pose of both nodes at every frame, but
	// for the joints the frame turns, and comes from neither: an attribute the RigLogic 5 node leaves to the
	// pose is then compared with the legacy node's neutral plus its delta, so a row the conversion dropped
	// shows as a difference.
	static FCompared CompareNodes(FAutomationTestBase& Test, const FString& What, USkeletalMesh* Mesh, TConstArrayView<FInputFrame> Frames, const TArray<FTransform>& SourcePose, const FLegacyDrivers& Drivers, const FRewrite& Rewrite, TConstArrayView<uint16> NoOracle)
	{
		FCompared Compared;
		const TStrongObjectPtr<USkeletalMeshComponent> Component(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
		Component->SetSkinnedAssetAndUpdate(Mesh, true);
		const int32 NumBones = Mesh->GetRefSkeleton().GetNum();
		Component->RequiredBones.Reset(NumBones);
		for (int32 Bone = 0; Bone < NumBones; ++Bone)
		{
			Component->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
		}
		const TStrongObjectPtr<UAnimInstance> AnimInstance(NewObject<UAnimInstance>(Component.Get(), UAnimInstance::StaticClass(), NAME_None, RF_Transient));
		FTestAnimInstanceProxy Proxy;
		Proxy.Initialize(AnimInstance.Get());
		Proxy.RecalcRequiredBones(Component.Get(), Mesh);
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the required bones"), *What), Proxy.GetRequiredBones().IsValid()))
		{
			return Compared;
		}

		FPoseAndCurves Source;
		FAnimNode_RigLogic LegacyNode;
		FAnimNode_RL5 Node;
		LegacyNode.AnimSequence.SetLinkNode(&Source);
		Node.Source.SetLinkNode(&Source);
		{
			const FAnimationInitializeContext Initialize(&Proxy);
			LegacyNode.Initialize_AnyThread(Initialize);
			Node.Initialize_AnyThread(Initialize);
			Node.OnInitializeAnimInstance(&Proxy, AnimInstance.Get());
			const FAnimationCacheBonesContext CacheBones(&Proxy);
			LegacyNode.CacheBones_AnyThread(CacheBones);
			Node.CacheBones_AnyThread(CacheBones);
		}
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the RigLogic 5 node is bound"), *What), Node.IsBound()) || Frames.Num() == 0)
		{
			return Compared;
		}

		Source.Curves = Frames[0].Curves;
		Source.Pose = SourcePose;
		const FEvaluated LegacyAtRest = Evaluate(LegacyNode, &Proxy);
		TArray<int32> PoseAtRest;
		for (const FLegacySolver& Solver : Drivers.Solvers)
		{
			PoseAtRest.Add(PoseHeld(Solver, FInputFrame(), SourcePose));
		}

		TArray<TSet<int32>> PosesCompared;
		PosesCompared.SetNum(Rewrite.Joints.Num());
		TArray<uint16> Untouched;
		TArray<uint16> Comparable;
		TArray<uint16> AtPoses;
		TArray<uint16> BetweenPoses;
		TArray<uint16> SolverOutputs;
		TSet<FName> SolverCurves;
		Compared.FrameTypes.Reserve(Frames.Num());
		Compared.Legacy.Reserve(Frames.Num());
		Compared.Node.Reserve(Frames.Num());
		for (int32 Frame = 0; Frame < Frames.Num(); ++Frame)
		{
			Source.Curves = Frames[Frame].Curves;
			Source.Pose = SourcePose;
			Untouched.Init(FRL5JointMapping::AllAttributes, NumBones);
			for (const TPair<int32, FQuat>& Turned : Frames[Frame].Turned)
			{
				if (Source.Pose.IsValidIndex(Turned.Key))
				{
					Source.Pose[Turned.Key].SetRotation(Turned.Value);
					Untouched[Turned.Key] = 0;
				}
			}
			const FEvaluated& Legacy = Compared.Legacy.Add_GetRef(Evaluate(LegacyNode, &Proxy));
			const FEvaluated& Given = Compared.Node.Add_GetRef(Evaluate(Node, &Proxy));

			bool bHoldsASolverAtAPose = false;
			for (int32 Solver = 0; !bHoldsASolverAtAPose && Solver < Drivers.Solvers.Num(); ++Solver)
			{
				const int32 Pose = PoseHeld(Drivers.Solvers[Solver], Frames[Frame], SourcePose);
				bHoldsASolverAtAPose = Pose != INDEX_NONE && Pose != PoseAtRest[Solver];
			}
			const EFrameType FrameType = (Frame == 0) ? EFrameType::Rest : (Frames[Frame].Turned.Num() == 0 ? EFrameType::Controls : (bHoldsASolverAtAPose ? EFrameType::AtPoses : EFrameType::BetweenPoses));
			Compared.FrameTypes.Add(FrameType);

			Comparable.Init(FRL5JointMapping::AllAttributes, NumBones);
			AtPoses.Init(0, NumBones);
			BetweenPoses.Init(0, NumBones);
			SolverOutputs.Init(0, NumBones);
			SolverCurves.Reset();
			for (int32 Bone = 0; Bone < NumBones && Bone < Rewrite.DroppedRows.Num(); ++Bone)
			{
				Comparable[Bone] = static_cast<uint16>(Comparable[Bone] & ~Rewrite.DroppedRows[Bone]);
			}
			for (int32 Bone = 0; Bone < NumBones && Bone < NoOracle.Num(); ++Bone)
			{
				Comparable[Bone] = static_cast<uint16>(Comparable[Bone] & ~NoOracle[Bone]);
			}
			for (int32 Joint = 0; Joint < Rewrite.Joints.Num(); ++Joint)
			{
				const FRewrite::FJoint& Rewritten = Rewrite.Joints[Joint];
				const int32 Pose = Drivers.Solvers.IsValidIndex(Rewritten.Solver) ? PoseHeld(Drivers.Solvers[Rewritten.Solver], Frames[Frame], SourcePose) : INDEX_NONE;
				if (Pose != INDEX_NONE)
				{
					AtPoses[Rewritten.Bone] = FRL5JointMapping::Rotation;
					PosesCompared[Joint].Add(Pose);
				}
				else
				{
					BetweenPoses[Rewritten.Bone] = FRL5JointMapping::Rotation;
					Comparable[Rewritten.Bone] = static_cast<uint16>(Comparable[Rewritten.Bone] & ~FRL5JointMapping::Rotation);
				}
			}
			if (FrameType == EFrameType::AtPoses)
			{
				for (int32 Bone = 0; Bone < NumBones; ++Bone)
				{
					SolverOutputs[Bone] = static_cast<uint16>(Comparable[Bone] & ~FRL5JointMapping::Rotation);
					Comparable[Bone] = static_cast<uint16>(Comparable[Bone] & FRL5JointMapping::Rotation);
				}
			}
			if (FrameType == EFrameType::BetweenPoses)
			{
				for (const TPair<FName, float>& Curve : Legacy.Curves)
				{
					const float* AtRest = LegacyAtRest.Curves.Find(Curve.Key);
					if (AtRest == nullptr || FMath::Abs(Curve.Value - *AtRest) > CurveTolerance)
					{
						SolverCurves.Add(Curve.Key);
					}
				}
			}
			FDifference& OfTheFrameType = Compared.OfFrameType[static_cast<int32>(FrameType)];
			OfTheFrameType.AccumulateBones(Legacy, Given, Comparable);
			if (FrameType == EFrameType::AtPoses)
			{
				Compared.OnSolverOutputsAtPoses.AccumulateBones(Legacy, Given, SolverOutputs);
				Compared.OnSolverOutputsAtPoses.AccumulateCurves(Legacy, Given);
			}
			else
			{
				OfTheFrameType.AccumulateCurves(Legacy, Given, &SolverCurves, false);
				Compared.OnSolverCurvesBetweenPoses.AccumulateCurves(Legacy, Given, &SolverCurves, true);
			}
			Compared.AtSolverPoses.AccumulateBones(Legacy, Given, AtPoses);
			Compared.BetweenSolverPoses.AccumulateBones(Legacy, Given, BetweenPoses);
			if (Rewrite.DroppedRows.Num() == NumBones)
			{
				Compared.OnDroppedRows.AccumulateBones(Legacy, Given, Rewrite.DroppedRows);
			}

			FDifference Moved;
			Moved.AccumulateBones(LegacyAtRest, Legacy, Untouched);
			Moved.AccumulateCurves(LegacyAtRest, Legacy);
			if (Frames[Frame].Turned.Num() == 0)
			{
				FDifference Difference;
				Difference.Accumulate(Legacy, Given);
				Test.AddInfo(FString::Printf(TEXT("%s, frame %d: %d bones, %d and %d curves; largest difference translation %.3g, rotation %.3g (%d bones above 1e-4), scale %.3g, curve %.3g; curves of the legacy node alone %d, of the node alone %d, the largest of them %.3g; the legacy node moved from its pose of no controls by translation %.3g, rotation %.3g, curve %.3g"),
					*What, Frame, Legacy.Pose.Num(), Legacy.Curves.Num(), Given.Curves.Num(),
					Difference.Translation, Difference.Rotation, Difference.BonesOfDifferentRotation, Difference.Scale, Difference.Curve,
					Difference.CurvesOfTheLegacyNodeAlone, Difference.CurvesOfTheNodeAlone, Difference.CurveOfOneNodeAlone,
					Moved.Translation, Moved.Rotation, Moved.Curve));
				if (Difference.Curve > CurveTolerance)
				{
					Test.AddInfo(FString::Printf(TEXT("%s, frame %d: %d curves differ; the curve of the largest difference is %s: legacy %.9g, node %.9g"),
						*What, Frame, Difference.DifferingCurves, *Difference.WorstCurve.ToString(), Difference.WorstCurveLegacy, Difference.WorstCurveNode));
				}
			}
			if (Frame == 0)
			{
				for (int32 Bone = 0; Bone < Source.Pose.Num() && Bone < Given.Pose.Num() && Bone < Legacy.Pose.Num(); ++Bone)
				{
					Compared.NodeBonesOffTheSourcePoseAtRest += Given.Pose[Bone].Equals(Source.Pose[Bone], 1.0e-3) ? 0 : 1;
					Compared.LegacyBonesOffTheSourcePoseAtRest += Legacy.Pose[Bone].Equals(Source.Pose[Bone], 1.0e-3) ? 0 : 1;
				}
			}
			else
			{
				// A frame that moves nothing compares two poses of no controls.
				Compared.bEveryFrameMoved = Compared.bEveryFrameMoved && (Moved.Translation > JointTolerance || Moved.Rotation > RotationTolerance || Moved.Curve > 0.0f);
			}
		}
		for (int32 Joint = 0; Joint < Rewrite.Joints.Num(); ++Joint)
		{
			const int32 Solver = Rewrite.Joints[Joint].Solver;
			Compared.NumJointsComparedAtEveryPose += (Drivers.Solvers.IsValidIndex(Solver) && PosesCompared[Joint].Num() == Drivers.Solvers[Solver].Poses.Num()) ? 1 : 0;
		}
		Compared.bEvaluated = true;
		return Compared;
	}

	// The mapping the RigLogic 5 node evaluates an asset's rig through on a mesh; null for a rig that is
	// refused.
	static TSharedPtr<const FRL5MeshMapping> MappingOf(FAutomationTestBase& Test, UDNA3Asset& Asset, const USkeletalMesh& Mesh)
	{
		URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
		const TSharedPtr<FRL5SharedRig> Rig = Rigs != nullptr ? FRL5SharedRigsTestSeam::TakeRig(*Rigs, Asset).Rig : nullptr;
		if (!Rig.IsValid())
		{
			return nullptr;
		}
		return UE::RL5Module::Tests::PublishedMappingOf(Test, *Rig, Asset, Mesh, ERL5NameCheck::Compare);
	}

	// The rig's file as a DNA3 asset: a legacy file's bytes through the converter, a .dna3 file imported.
	static bool MakeAsset(const FString& SourcePath, const UDNA3ImportOptions& Options, UDNA3Asset* Asset)
	{
		if (FPaths::GetExtension(SourcePath).ToLower() != TEXT("dna"))
		{
			return UDNA3AssetFactory::ImportFile(SourcePath, Options, Asset);
		}
		TArray<uint8> Legacy;
		return FFileHelper::LoadFileToArray(Legacy, *SourcePath) && UDNA3AssetFactory::ImportSource(FDNA3LegacyDNAConverter().ConvertSource(SourcePath, Legacy), Options, Asset);
	}

	// A legacy file converted without the half-rotation rewrite and imported from the image as a file, so that
	// the factory converts its coordinate system and validates it as it does any image. Report takes the
	// conversion's entries.
	static bool ImportWithoutTheRewrite(const FString& LegacyPath, const UDNA3ImportOptions& Options, UDNA3Asset* Asset, dna3tools::Report* Report)
	{
		TArray<uint8> Legacy;
		if (!FFileHelper::LoadFileToArray(Legacy, *LegacyPath))
		{
			return false;
		}
		dna3tools::ImportConfig Config;
		Config.pruneDeltas = FDNA3LegacyDNAConverter().ConversionConfig.bPruneDeltas;
		Config.rewriteHalfRotationsAsTwists = false;
		const av::ConstArrayView<char> LegacyBytes{reinterpret_cast<const char*>(Legacy.GetData()), static_cast<std::size_t>(Legacy.Num())};
		const pma::ScopedPtr<trio::MemoryStream> Stream = pma::makeScoped<trio::MemoryStream>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		if (!dna3tools::convertDNAToDNA3Stream(LegacyBytes, Stream.get(), Report, &Config, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)))
		{
			return false;
		}
		const FString ImagePath = FPaths::Combine(FPaths::ProjectIntermediateDir(), TEXT("RigLogic5Tests"), FGuid::NewGuid().ToString() + TEXT(".dna3"));
		const TArrayView64<const uint8> Image(reinterpret_cast<const uint8*>(Stream->mappedData()), static_cast<int64>(Stream->mappedSize()));
		const bool bImported = FFileHelper::SaveArrayToFile(Image, *ImagePath) && UDNA3AssetFactory::ImportFile(ImagePath, Options, Asset);
		IFileManager::Get().Delete(*ImagePath);
		return bImported;
	}

	// Per bone of RefSkeleton, the attributes the two nodes are no oracle of each other for, of the classes the rig
	// file and its conversion state, each group (translation, rotation or scale) whole:
	// - each joint group several ML networks of the legacy rig write at a LOD they share, as the conversion's
	//   MLJointsGroupWrittenBySeveralNetworks entries name them ("joint J G: ..." by Reader's joint index): the rig
	//   keeps the first network's pairings of the group alone, where the legacy evaluator adds every translation and
	//   scale writer and reads its first rotation writer - the class RigLogic 5's parity tool declares as
	//   duplicate-ml-writers;
	// - each group the ML writes of a joint the legacy rig lists at no LOD, as the conversion's
	//   MLScatterJointListedAtNoLOD entries name them ("joint J (name): ..."): the legacy evaluator forwards no ML
	//   output to such a joint, where the rig keeps the rows and evaluates them - the parity tool's
	//   trimmed-ml-outputs;
	// - where the conversion reports the ML joint module's convention keys absent (MLJointsConventionKeysAbsent) and
	//   the rig is compared in another system than the file's own, every group the ML writes, as the TransformScatter
	//   operations of Image, the rig as imported, name them: the legacy evaluator reads such a module in the file's
	//   convention, and the legacy plugin converts every other part of the rig into the configured system, so the
	//   legacy node adds the networks' outputs in the file's frame to joints in the configured one.
	// Each count holds the attributes its class adds to those of the classes above it.
	struct FNoOracle
	{
		TArray<uint16> Attributes;
		int32 NumOfSeveralWriters = 0;
		int32 NumOfTheJointsListedAtNoLOD = 0;
		int32 NumOfTheUnconvertedML = 0;
	};

	static FNoOracle ReadNoOracle(const dna3tools::Report& Report, const TSharedPtr<IDNAReader>& Reader, const FDNA3LockedImage& Image, bool bInTheFilesSystem, const FReferenceSkeleton& RefSkeleton)
	{
		const auto GroupOf = [](dna3::JointAttribute Attribute)
		{
			const uint8 Tag = static_cast<uint8>(Attribute);
			return static_cast<uint16>(Tag >= static_cast<uint8>(dna3::JointAttribute::TranslationX) && Tag <= static_cast<uint8>(dna3::JointAttribute::TranslationZ) ? FRL5JointMapping::Translation
				: Tag >= static_cast<uint8>(dna3::JointAttribute::EulerX) && Tag <= static_cast<uint8>(dna3::JointAttribute::QuaternionW) ? FRL5JointMapping::Rotation
				: Tag >= static_cast<uint8>(dna3::JointAttribute::ScaleX) && Tag <= static_cast<uint8>(dna3::JointAttribute::ScaleZ) ? FRL5JointMapping::Scale : 0);
		};
		const auto CountOf = [](TConstArrayView<uint16> Attributes)
		{
			int32 Num = 0;
			for (const uint16 Each : Attributes)
			{
				Num += static_cast<int32>(FMath::CountBits(Each));
			}
			return Num;
		};

		FNoOracle NoOracle;
		NoOracle.Attributes.Init(0, RefSkeleton.GetNum());
		TArray<bool> ListedAtNoLOD;
		ListedAtNoLOD.Init(false, RefSkeleton.GetNum());
		bool bAnyListedAtNoLOD = false;
		bool bConventionKeysAbsent = false;
		const FString Key(TEXT("joint "));
		for (std::size_t Index = 0; Reader.IsValid() && Index < Report.length(); ++Index)
		{
			const dna3tools::Report::Code Code = Report.code(Index);
			bConventionKeysAbsent |= Code == dna3tools::Report::Code::MLJointsConventionKeysAbsent;
			if (Code != dna3tools::Report::Code::MLJointsGroupWrittenBySeveralNetworks && Code != dna3tools::Report::Code::MLScatterJointListedAtNoLOD)
			{
				continue;
			}
			const FString Note(UTF8_TO_TCHAR(Report.where(Index).data()));
			for (int32 At = Note.Find(Key, ESearchCase::CaseSensitive); At != INDEX_NONE; At = Note.Find(Key, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + Key.Len()))
			{
				const int32 Digits = At + Key.Len();
				int32 End = Digits;
				while (End < Note.Len() && FChar::IsDigit(Note[End]))
				{
					++End;
				}
				const FString Group = Note.Mid(End);
				const bool bListedAtNoLOD = Code == dna3tools::Report::Code::MLScatterJointListedAtNoLOD && Group.StartsWith(TEXT(" ("), ESearchCase::CaseSensitive);
				const uint16 Attributes = static_cast<uint16>(Code != dna3tools::Report::Code::MLJointsGroupWrittenBySeveralNetworks ? 0
					: Group.StartsWith(TEXT(" translation:"), ESearchCase::CaseSensitive) ? FRL5JointMapping::Translation
					: Group.StartsWith(TEXT(" rotation:"), ESearchCase::CaseSensitive) ? FRL5JointMapping::Rotation
					: Group.StartsWith(TEXT(" scale:"), ESearchCase::CaseSensitive) ? FRL5JointMapping::Scale : 0);
				const int32 Joint = End > Digits ? FCString::Atoi(*Note.Mid(Digits, End - Digits)) : INDEX_NONE;
				const int32 Bone = ((Attributes != 0 || bListedAtNoLOD) && Joint >= 0 && Joint < static_cast<int32>(Reader->GetJointCount())) ? RefSkeleton.FindBoneIndex(FName(*Reader->GetJointName(static_cast<uint16>(Joint)))) : INDEX_NONE;
				if (NoOracle.Attributes.IsValidIndex(Bone))
				{
					NoOracle.Attributes[Bone] = static_cast<uint16>(NoOracle.Attributes[Bone] | Attributes);
					ListedAtNoLOD[Bone] = ListedAtNoLOD[Bone] || bListedAtNoLOD;
					bAnyListedAtNoLOD = bAnyListedAtNoLOD || bListedAtNoLOD;
				}
			}
		}
		NoOracle.NumOfSeveralWriters = CountOf(NoOracle.Attributes);
		const bool bTheMLUnconverted = bConventionKeysAbsent && !bInTheFilesSystem;
		if (!bAnyListedAtNoLOD && !bTheMLUnconverted)
		{
			return NoOracle;
		}
		// Per bone, the groups the ML writes.
		TArray<uint16> MLWritten;
		MLWritten.Init(0, RefSkeleton.GetNum());
		for (const dna3::Fragment* Fragment : Image.GetDNA().fragments())
		{
			const FDefinedObjects Joints(*Fragment, dna3::objects::Joint);
			for (uint32 Chunk = 0; Chunk < Fragment->unitIdSpan(); ++Chunk)
			{
				if (!Fragment->unit(dna3::units::mlTransformScatter, Chunk))
				{
					continue;
				}
				const auto Scatters = Fragment->mlTransformScatters(Chunk).transformScatters();
				for (n2io::LengthType Entry = 0; Entry < Scatters.length(); ++Entry)
				{
					const auto Outputs = Scatters[Entry].outputJointIds();
					const auto Written = Scatters[Entry].outputAttributes();
					for (n2io::LengthType Output = 0; Output < Outputs.length() && Output < Written.length(); ++Output)
					{
						const int32 Bone = BoneOf(*Fragment, Joints, Outputs[Output], RefSkeleton);
						if (MLWritten.IsValidIndex(Bone))
						{
							MLWritten[Bone] = static_cast<uint16>(MLWritten[Bone] | GroupOf(Written[Output]));
						}
					}
				}
			}
		}
		for (int32 Bone = 0; Bone < MLWritten.Num(); ++Bone)
		{
			NoOracle.Attributes[Bone] = static_cast<uint16>(NoOracle.Attributes[Bone] | (ListedAtNoLOD[Bone] ? MLWritten[Bone] : 0));
		}
		NoOracle.NumOfTheJointsListedAtNoLOD = CountOf(NoOracle.Attributes) - NoOracle.NumOfSeveralWriters;
		if (bTheMLUnconverted)
		{
			for (int32 Bone = 0; Bone < MLWritten.Num(); ++Bone)
			{
				NoOracle.Attributes[Bone] = static_cast<uint16>(NoOracle.Attributes[Bone] | MLWritten[Bone]);
			}
		}
		NoOracle.NumOfTheUnconvertedML = CountOf(NoOracle.Attributes) - NoOracle.NumOfSeveralWriters - NoOracle.NumOfTheJointsListedAtNoLOD;
		return NoOracle;
	}

	// What both nodes gave for one rig file on one mesh in one system.
	struct FRigCompared
	{
		// The legacy reader re-expresses each control's rotation delta on its own in the sequence its
		// configuration asks for, which is the rig's under several controls only where that is the sequence the
		// image declares (the source's with its axes relabelled). Elsewhere the legacy node's joints are no
		// oracle: it does not read as itself across systems there.
		bool bLegacyJointsAreTheRigs = false;
		FRewrite Rewrite;
		// Not compared in either import.
		FNoOracle NoOracle;
		// The rig as the DNA3 asset made of its file, and a legacy rig the rewrite changed without the rewrite.
		FCompared Imported;
		FCompared WithoutTheRewrite;
		// The RigLogic 5 node on the rig as imported against itself on the rig without the rewrite, over every
		// frame, on everything but the rows the rewrite dropped and the rotations of the joints its twists drive.
		FDifference AcrossTheRewrite;
	};

	// The rig's file through both nodes on Mesh, which carries LegacyAsset, in System; FileSystem is the one the
	// file declares. The frames are
	// ControlFrames, the first of which sets no control, at the mesh's reference pose, then the frames that
	// turn the joints either node reads under the first one's curves. False when the rig could not be set up.
	static bool CompareOnMesh(FAutomationTestBase& Test, const FString& What, USkeletalMesh* Mesh, UDNA* LegacyAsset, const FString& SourcePath, const FDNA3CoordinateSystem& System, const FDNA3CoordinateSystem& FileSystem, TConstArrayView<FFrameCurves> ControlFrames, FRigCompared& OutCompared)
	{
		const TStrongObjectPtr<UDNA3ImportOptions> Options(NewObject<UDNA3ImportOptions>(GetTransientPackage(), NAME_None, RF_Transient));
		Options->CoordinateSystem = System;
		const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		if (!Test.TestTrue(*FString::Printf(TEXT("%s imports as a DNA3 asset"), *What), MakeAsset(SourcePath, *Options, Asset.Get())))
		{
			return false;
		}
		const TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
		OutCompared.bLegacyJointsAreTheRigs = Image.IsValid() &&
			static_cast<int32>(Image->TryLock()->GetDNA().fragments()[0]->descriptor().rotationSequence()) == static_cast<int32>(LegacyAsset->DNAConfig.RotationSequence);

		const TArray<FTransform>& SourcePose = Mesh->GetRefSkeleton().GetRefBonePose();
		const FLegacyDrivers Drivers = ReadLegacyDrivers(LegacyAsset, *Mesh);
		const TSharedPtr<const FRL5MeshMapping> Mapping = MappingOf(Test, *Asset, *Mesh);
		TArray<int32> Read = Drivers.Bones;
		int32 NumReadByTheNode = 0;
		int32 NumReadByBoth = 0;
		if (Mapping.IsValid())
		{
			for (const FRL5JointMapping& Joint : Mapping->GetLOD(Mapping->GetRigLOD(FRL5MeshLOD())).Joints)
			{
				if ((Joint.Read & FRL5JointMapping::Rotation) != 0)
				{
					++NumReadByTheNode;
					NumReadByBoth += Drivers.Bones.Contains(Joint.Bone.GetInt()) ? 1 : 0;
					Read.AddUnique(Joint.Bone.GetInt());
				}
			}
		}
		TArray<FInputFrame> Frames;
		for (const FFrameCurves& Curves : ControlFrames)
		{
			Frames.AddDefaulted_GetRef().Curves = Curves;
		}
		if (ControlFrames.Num() > 0)
		{
			AddTurnedFrames(Drivers, Read, SourcePose, System, ControlFrames[0], Frames);
		}
		int32 NumPoses = 0;
		for (const FLegacySolver& Solver : Drivers.Solvers)
		{
			NumPoses += Solver.Poses.Num();
		}
		Test.AddInfo(FString::Printf(TEXT("%s: the RigLogic 5 node reads the rotations of %d joints and the legacy node of %d, %d of them the same; %d of the %d RBF solvers of the legacy rig's first LOD read those joints alone, with %d poses in all; %d frames turn joints"),
			*What, NumReadByTheNode, Drivers.Bones.Num(), NumReadByBoth, Drivers.Solvers.Num(), Drivers.NumSolvers, NumPoses, Frames.Num() - ControlFrames.Num()));

		const TStrongObjectPtr<UDNA3Asset> WithoutTheRewrite(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		if (FPaths::GetExtension(SourcePath).ToLower() == TEXT("dna"))
		{
			dna3tools::Report Report{FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)};
			if (!Test.TestTrue(*FString::Printf(TEXT("%s imports without the half-rotation rewrite"), *What), ImportWithoutTheRewrite(SourcePath, *Options, WithoutTheRewrite.Get(), &Report)))
			{
				return false;
			}
			const bool bInTheFilesSystem = FileSystem.XAxis == System.XAxis && FileSystem.YAxis == System.YAxis && FileSystem.ZAxis == System.ZAxis
				&& FileSystem.XRotation == System.XRotation && FileSystem.YRotation == System.YRotation && FileSystem.ZRotation == System.ZRotation;
			if (Image.IsValid())
			{
				OutCompared.NoOracle = ReadNoOracle(Report, LegacyAsset->GetDNAReader(), Image->TryLock(), bInTheFilesSystem, Mesh->GetRefSkeleton());
			}
			const FNoOracle& NoOracle = OutCompared.NoOracle;
			const int32 NumNotCompared = NoOracle.NumOfSeveralWriters + NoOracle.NumOfTheJointsListedAtNoLOD + NoOracle.NumOfTheUnconvertedML;
			if (NumNotCompared > 0)
			{
				Test.AddInfo(FString::Printf(TEXT("%s: %d attributes not compared, the legacy node no oracle for them: %d of joint groups several ML networks write at a LOD they share, of which the conversion keeps the first; %d more the ML writes of joints the legacy rig lists at no LOD, to which the legacy evaluator forwards no ML output; %d more the ML writes, its convention keys absent, in another system than the file's own, where the legacy plugin leaves the ML outputs in the file's frame"),
					*What, NumNotCompared, NoOracle.NumOfSeveralWriters, NoOracle.NumOfTheJointsListedAtNoLOD, NoOracle.NumOfTheUnconvertedML));
			}
			const TSharedPtr<const FDNA3Image> ImageWithout = WithoutTheRewrite->GetImage();
			const TSharedPtr<const FRL5MeshMapping> MappingWithout = MappingOf(Test, *WithoutTheRewrite, *Mesh);
			if (Image.IsValid() && ImageWithout.IsValid() && Mapping.IsValid() && MappingWithout.IsValid())
			{
				OutCompared.Rewrite = ReadRewrite(Image->TryLock(), ImageWithout->TryLock(), Mapping->GetLOD(Mapping->GetRigLOD(FRL5MeshLOD())), MappingWithout->GetLOD(MappingWithout->GetRigLOD(FRL5MeshLOD())), Mesh->GetRefSkeleton(), Drivers);
			}
		}

		const auto Compare = [&](const FString& Which, UDNA3Asset* Compared, const FRewrite& Rewrite)
		{
			UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
			UserData->DNA3Asset = Compared;
			Mesh->AddAssetUserData(UserData);
			FCompared Result = CompareNodes(Test, Which, Mesh, Frames, SourcePose, Drivers, Rewrite, OutCompared.NoOracle.Attributes);
			Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
			return Result;
		};
		OutCompared.Imported = Compare(What, Asset.Get(), OutCompared.Rewrite);
		if (!OutCompared.Imported.bEvaluated)
		{
			return false;
		}
		const auto AddTurnedInfo = [&Test](const FString& Which, const FCompared& Compared)
		{
			const FDifference& Between = Compared.Of(EFrameType::BetweenPoses);
			const FDifference& At = Compared.Of(EFrameType::AtPoses);
			int32 NumBetween = 0;
			int32 NumAt = 0;
			for (const EFrameType FrameType : Compared.FrameTypes)
			{
				NumBetween += (FrameType == EFrameType::BetweenPoses) ? 1 : 0;
				NumAt += (FrameType == EFrameType::AtPoses) ? 1 : 0;
			}
			Test.AddInfo(FString::Printf(TEXT("%s, with joints turned, on what is compared: over the %d frames that hold no solver at a pose the nodes differ by at most translation %.3g, rotation %.3g, scale %.3g, curve %.3g; over the %d that hold one, by translation %.3g, rotation %.3g, scale %.3g, curve %.3g"),
				*Which, NumBetween, Between.Translation, Between.Rotation, Between.Scale, Between.Curve, NumAt, At.Translation, At.Rotation, At.Scale, At.Curve));
			Test.AddInfo(FString::Printf(TEXT("%s, with joints turned, not compared: where a solver is held at a pose, translations differ by up to %.3g (%d bones above 1e-4, summed over the frames), scales by up to %.3g (%d) and curves by up to %.3g; elsewhere the curves the legacy node moves differ by up to %.3g"),
				*Which, Compared.OnSolverOutputsAtPoses.Translation, Compared.OnSolverOutputsAtPoses.BonesOfDifferentTranslation, Compared.OnSolverOutputsAtPoses.Scale, Compared.OnSolverOutputsAtPoses.BonesOfDifferentScale,
				Compared.OnSolverOutputsAtPoses.Curve, Compared.OnSolverCurvesBetweenPoses.Curve));
		};
		const FCompared& Imported = OutCompared.Imported;
		if (Frames.Num() > ControlFrames.Num())
		{
			AddTurnedInfo(What, Imported);
		}
		if (OutCompared.Rewrite.Joints.Num() > 0 || OutCompared.Rewrite.NumDroppedRows > 0)
		{
			Test.AddInfo(FString::Printf(TEXT("%s: the import rewrote solvers as twists driving %d joints, %d of them compared at every pose of their solver; their rotations differ between the nodes by at most %.3g where the incoming pose holds the solver at one of its poses and, not compared, by up to %.3g between its poses"),
				*What, OutCompared.Rewrite.Joints.Num(), Imported.NumJointsComparedAtEveryPose, Imported.AtSolverPoses.Rotation, Imported.BetweenSolverPoses.Rotation));
			Test.AddInfo(FString::Printf(TEXT("%s: the rewrite dropped %d rows, not compared, on which the nodes differ by up to translation %.3g, scale %.3g"),
				*What, OutCompared.Rewrite.NumDroppedRows, Imported.OnDroppedRows.Translation, Imported.OnDroppedRows.Scale));
			const FString WhatWithout = What + TEXT(" without the rewrite");
			OutCompared.WithoutTheRewrite = Compare(WhatWithout, WithoutTheRewrite.Get(), FRewrite());
			const FCompared& Without = OutCompared.WithoutTheRewrite;
			AddTurnedInfo(WhatWithout, Without);

			TArray<uint16> Kept = OutCompared.Rewrite.DroppedRows;
			for (uint16& Attributes : Kept)
			{
				Attributes = static_cast<uint16>(FRL5JointMapping::AllAttributes & ~Attributes);
			}
			for (const FRewrite::FJoint& Joint : OutCompared.Rewrite.Joints)
			{
				Kept[Joint.Bone] = static_cast<uint16>(Kept[Joint.Bone] & ~FRL5JointMapping::Rotation);
			}
			for (int32 Frame = 0; Frame < Imported.Node.Num() && Frame < Without.Node.Num(); ++Frame)
			{
				OutCompared.AcrossTheRewrite.AccumulateBones(Without.Node[Frame], Imported.Node[Frame], Kept);
				OutCompared.AcrossTheRewrite.AccumulateCurves(Without.Node[Frame], Imported.Node[Frame]);
			}
			Test.AddInfo(FString::Printf(TEXT("%s: the RigLogic 5 node on the rig as imported against itself on the rig without the rewrite, over %d frames, off the rows the rewrite dropped and the rotations of the joints its twists drive: translation %.3g, rotation %.3g, scale %.3g, curve %.3g"),
				*What, FMath::Min(Imported.Node.Num(), Without.Node.Num()), OutCompared.AcrossTheRewrite.Translation, OutCompared.AcrossTheRewrite.Rotation, OutCompared.AcrossTheRewrite.Scale, OutCompared.AcrossTheRewrite.Curve));
		}
		if (!OutCompared.bLegacyJointsAreTheRigs)
		{
			Test.AddInfo(FString::Printf(TEXT("%s: translations, scales, and rotations past the frame of no controls are not compared with the legacy node: the legacy configuration asks for another rotation sequence than the image declares"), *What));
		}
		return true;
	}

	// Whether the two nodes gave the same on what Compared holds comparable. bMeshIsTheRigs: the mesh has a
	// curve for everything either node writes, so a curve only one of them writes is a difference.
	static bool TestSame(FAutomationTestBase& Test, const FString& What, const FCompared& Compared, bool bLegacyJointsAreTheRigs, bool bMeshIsTheRigs)
	{
		const FDifference& AtRest = Compared.Of(EFrameType::Rest);
		const FDifference& BetweenPoses = Compared.Of(EFrameType::BetweenPoses);
		FDifference PastRest;
		for (const EFrameType FrameType : {EFrameType::Controls, EFrameType::BetweenPoses, EFrameType::AtPoses})
		{
			const FDifference& OfTheFrameType = Compared.Of(FrameType);
			PastRest.Translation = FMath::Max(PastRest.Translation, (FrameType != EFrameType::BetweenPoses) ? OfTheFrameType.Translation : 0.0);
			PastRest.Rotation = FMath::Max(PastRest.Rotation, OfTheFrameType.Rotation);
			PastRest.Scale = FMath::Max(PastRest.Scale, (FrameType != EFrameType::BetweenPoses) ? OfTheFrameType.Scale : 0.0);
			PastRest.Curve = FMath::Max(PastRest.Curve, OfTheFrameType.Curve);
			PastRest.CurveOfOneNodeAlone = FMath::Max(PastRest.CurveOfOneNodeAlone, OfTheFrameType.CurveOfOneNodeAlone);
		}
		bool bSame = true;
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: translations at the source pose within %.3g"), *What, JointTolerance),
			!bLegacyJointsAreTheRigs || FMath::Max(AtRest.Translation, PastRest.Translation) <= JointTolerance);
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: translations between the solvers' poses within %.3g"), *What, TranslationToleranceBetweenPoses),
			!bLegacyJointsAreTheRigs || BetweenPoses.Translation <= TranslationToleranceBetweenPoses);
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: rotations within %.3g"), *What, RotationTolerance),
			AtRest.Rotation <= RotationTolerance && (!bLegacyJointsAreTheRigs || PastRest.Rotation <= RotationTolerance));
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: scales at the source pose within %.3g"), *What, JointTolerance),
			!bLegacyJointsAreTheRigs || FMath::Max(AtRest.Scale, PastRest.Scale) <= JointTolerance);
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: scales between the solvers' poses within %.3g"), *What, ScaleToleranceBetweenPoses),
			!bLegacyJointsAreTheRigs || BetweenPoses.Scale <= ScaleToleranceBetweenPoses);
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: curves within %.3g"), *What, CurveTolerance),
			FMath::Max(FMath::Max(AtRest.Curve, PastRest.Curve), bMeshIsTheRigs ? FMath::Max(AtRest.CurveOfOneNodeAlone, PastRest.CurveOfOneNodeAlone) : 0.0f) <= CurveTolerance);
		bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: the controls and the turned joints move the legacy node's outputs"), *What), Compared.bEveryFrameMoved);
		return bSame;
	}

	// The two nodes gave the same for the rig as imported. Where the import rewrote solvers as twists: every
	// joint they drive was compared at each of its solver's poses, the rig without the rewrite is the legacy
	// node's with nothing of the rewrite left out, and the rewrite changed nothing else of what the RigLogic 5
	// node gives.
	static bool TestSameAsTheLegacyNode(FAutomationTestBase& Test, const FString& What, const FRigCompared& Rig, bool bMeshIsTheRigs)
	{
		bool bSame = TestSame(Test, What, Rig.Imported, Rig.bLegacyJointsAreTheRigs, bMeshIsTheRigs);
		if (Rig.Rewrite.Joints.Num() > 0 || Rig.Rewrite.NumDroppedRows > 0)
		{
			bSame &= Test.TestEqual(*FString::Printf(TEXT("%s: the joints rewritten solvers drive, compared at every pose of their solver"), *What), Rig.Imported.NumJointsComparedAtEveryPose, Rig.Rewrite.Joints.Num());
			bSame &= Rig.WithoutTheRewrite.bEvaluated && TestSame(Test, What + TEXT(" without the rewrite"), Rig.WithoutTheRewrite, Rig.bLegacyJointsAreTheRigs, bMeshIsTheRigs);
			bSame &= Test.TestTrue(*FString::Printf(TEXT("%s: the rewrite changes nothing but the joints its twists drive and the rows it dropped"), *What),
				Rig.WithoutTheRewrite.bEvaluated && Rig.AcrossTheRewrite.Translation <= SystemTolerance && Rig.AcrossTheRewrite.Rotation <= SystemTolerance && Rig.AcrossTheRewrite.Scale <= SystemTolerance &&
				FMath::Max(Rig.AcrossTheRewrite.Curve, Rig.AcrossTheRewrite.CurveOfOneNodeAlone) <= CurveTolerance);
		}
		return bSame;
	}

	// One legacy rig file through both nodes on one mesh in one system: the legacy node over the file as the legacy
	// plugin reads it under the system's configuration, the RigLogic 5 node over the same file imported into that
	// system. FileSystem: the one the file declares. False when the rig differs or could not be set up.
	static bool CompareOnRig(FAutomationTestBase& Test, int32 RigIndex, const FString& LegacyPath, const FSystemCase& System, const FDNA3CoordinateSystem& FileSystem, FRigCompared& OutCompared)
	{
		const FString What = FString::Printf(TEXT("legacy rig %d in %s"), RigIndex, System.Label);

		const TSharedPtr<IDNAReader> Reader = LoadDNAFromFile(LegacyPath);
		if (!Test.TestTrue(*FString::Printf(TEXT("%s reads as a legacy rig"), *What), Reader.IsValid()))
		{
			return false;
		}

		FMemMark MemMark(FMemStack::Get());
		const TStrongObjectPtr<UDNA> LegacyAsset(NewObject<UDNA>(GetTransientPackage(), NAME_None, RF_Transient));
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the legacy asset initializes under the system's configuration"), *What), LegacyAsset->Init(LegacyPath, System.LegacyConfig)))
		{
			return false;
		}
		// The mesh's reference pose is the legacy rig's neutral in that system, ten values a joint, as a mesh the
		// rig drives has it: the incoming pose of both nodes.
		const TSharedPtr<FSharedRigRuntimeContext> LegacyContext = LegacyAsset->GetRigRuntimeContext();
		const TArrayView<const float> Neutral = LegacyContext.IsValid() && LegacyContext->RigLogic.IsValid() ? LegacyContext->RigLogic->GetNeutralJointValues() : TArrayView<const float>();
		if (!Test.TestEqual(*FString::Printf(TEXT("%s: the legacy rig's neutral values, ten a joint"), *What), Neutral.Num(), static_cast<int32>(Reader->GetJointCount()) * 10))
		{
			return false;
		}
		const TStrongObjectPtr<USkeleton> Skeleton(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
		{
			FReferenceSkeletonModifier Modifier(Skeleton.Get());
			for (uint16 Joint = 0; Joint < Reader->GetJointCount(); ++Joint)
			{
				const FString Name = Reader->GetJointName(Joint);
				const uint16 Parent = Reader->GetJointParentIndex(Joint);
				const int32 ParentBone = (Parent != Joint) ? Modifier.FindBoneIndex(FName(*Reader->GetJointName(Parent))) : INDEX_NONE;
				const float* N = Neutral.GetData() + Joint * 10;
				Modifier.Add(FMeshBoneInfo(FName(*Name), Name, ParentBone), FTransform(FQuat(N[3], N[4], N[5], N[6]), FVector(N[0], N[1], N[2]), FVector(N[7], N[8], N[9])));
			}
		}

		const TStrongObjectPtr<USkeletalMesh> Mesh(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());
		Mesh->SetRefSkeleton(Skeleton->GetReferenceSkeleton());
		{
			// Empty morph targets, kept: only their names matter to either node.
			TSet<FName> Names;
			TArray<FName> MorphTargetNames(Mesh->GetMorphTargetNames());
			for (uint16 LOD = 0; LOD < Reader->GetLODCount(); ++LOD)
			{
				for (const uint16 MappingIndex : Reader->GetMeshBlendShapeChannelMappingIndicesForLOD(LOD))
				{
					const FMeshBlendShapeChannelMapping Mapping = Reader->GetMeshBlendShapeChannelMapping(MappingIndex);
					const FName Name(*(Reader->GetMeshName(Mapping.MeshIndex) + TEXT("__") + Reader->GetBlendShapeChannelName(Mapping.BlendShapeChannelIndex)));
					if (!Names.Contains(Name))
					{
						Names.Add(Name);
						MorphTargetNames.Add(Name);
					}
				}
			}
			Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
		}

		UDNAAssetUserData* LegacyUserData = NewObject<UDNAAssetUserData>(Mesh.Get(), NAME_None, RF_Transient);
		LegacyUserData->DNAAsset = LegacyAsset.Get();
		Mesh->AddAssetUserData(LegacyUserData);

		// The legacy node reads a region's ML mask from its curve and takes 0 for a curve that is absent: every
		// mask is fed as 1, a rig evaluated whole.
		TArray<FFrameCurves> Frames;
		Frames.SetNum(3);
		for (int32 Frame = 0; Frame < Frames.Num(); ++Frame)
		{
			for (uint16 Control = 0; Control < Reader->GetRawControlCount(); ++Control)
			{
				Frames[Frame].Emplace(CurveOf(Reader->GetRawControlName(Control)), ControlValue(static_cast<uint32>(Frame), Control));
			}
			for (uint16 MeshIndex = 0; MeshIndex < Reader->GetMeshCount(); ++MeshIndex)
			{
				for (uint16 Region = 0; Region < Reader->GetMeshRegionCount(MeshIndex); ++Region)
				{
					Frames[Frame].Emplace(FName(*(TEXT("CTRL_ML_") + Reader->GetMeshRegionName(MeshIndex, Region))), 1.0f);
				}
			}
		}
		if (!CompareOnMesh(Test, What, Mesh.Get(), LegacyAsset.Get(), LegacyPath, SystemOf(Test, System.LegacyConfig), FileSystem, Frames, OutCompared))
		{
			return false;
		}
		const FCompared& Imported = OutCompared.Imported;
		const FDifference& AtRest = Imported.Of(EFrameType::Rest);
		const FDifference& UnderControls = Imported.Of(EFrameType::Controls);
		Test.AddInfo(FString::Printf(TEXT("%s, from the reference pose: at rest the RigLogic 5 node holds %d bones off it and the legacy node %d; bones differing between the nodes at rest by translation %d (largest %.3g), rotation %d (%.3g), scale %d (%.3g); under controls, summed over the frames, by translation %d (%.3g), rotation %d (%.3g), scale %d (%.3g)"),
			*What, Imported.NodeBonesOffTheSourcePoseAtRest, Imported.LegacyBonesOffTheSourcePoseAtRest,
			AtRest.BonesOfDifferentTranslation, AtRest.Translation, AtRest.BonesOfDifferentRotation, AtRest.Rotation, AtRest.BonesOfDifferentScale, AtRest.Scale,
			UnderControls.BonesOfDifferentTranslation, UnderControls.Translation, UnderControls.BonesOfDifferentRotation, UnderControls.Rotation, UnderControls.BonesOfDifferentScale, UnderControls.Scale));
		return TestSameAsTheLegacyNode(Test, What, OutCompared, true);
	}
}

// Every legacy rig of the suite whose twin passes the semantic validation and that the legacy plugin loads as
// written, through the legacy node and through the RigLogic 5 node on one mesh, over the same controls and the
// same incoming pose, at the reference pose and with the joints the rig reads turned, in the default import
// options' coordinate system, in another and in the file's own: bones and curves within their tolerances, and the
// RigLogic 5 node's pose in the default system is its pose in each other one, read in the default system. The rigs are local;
// a machine without the suite reports the test skipped.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5NodeEvaluatesAsTheLegacyNode,
	"RigLogic5.RL5.AnimNode.EvaluatesAsTheLegacyNodeOnTheSuitesLegacyRigs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5NodeEvaluatesAsTheLegacyNode::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::LegacyNodeTests;

	const FString Suite = FPlatformMisc::GetEnvironmentVariable(TEXT("DNA3_TEST_SUITE_DIR"));
	if (Suite.IsEmpty())
	{
		AddWarning(TEXT("skipped: DNA3_TEST_SUITE_DIR is not set; it names the suite directory"));
		return true;
	}
	TArray<FString> Names;
	IFileManager::Get().FindFiles(Names, *FPaths::Combine(Suite, TEXT("*.dna")), true, false);
	Names.Sort();

	const FSystemCase Systems[] = {
		{TEXT("the default system"), DefaultLegacyConfig()},
		{TEXT("(left, down, front) with positive rotations"), FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform)}};
	TestTrue(TEXT("the legacy plugin's default configuration names the default import options' system"),
		SystemOf(*this, Systems[0].LegacyConfig) == GetDefault<UDNA3ImportOptions>()->CoordinateSystem);

	int32 ComparedCount = 0;
	for (int32 Index = 0; Index < Names.Num(); ++Index)
	{
		const FString TwinPath = FPaths::Combine(Suite, TEXT("dna3"), FPaths::GetBaseFilename(Names[Index]) + TEXT(".dna3"));
		if (!FPaths::FileExists(TwinPath))
		{
			continue;
		}
		if (!PassesTheSemanticGate(TwinPath))
		{
			AddWarning(FString::Printf(TEXT("skipped: legacy rig %d's twin does not load or does not pass the semantic validation"), Index));
			continue;
		}
		if (IsRepairedByTheLegacyPlugin(FPaths::Combine(Suite, Names[Index]), TwinPath))
		{
			AddWarning(FString::Printf(TEXT("skipped: the legacy plugin rewrites legacy rig %d as it loads it, into another coordinate system than the file declares"), Index));
			continue;
		}
		const TOptional<FSystemCase> Own = FilesOwnSystemOf(TwinPath);
		if (!TestTrue(*FString::Printf(TEXT("legacy rig %d's twin states the file's own system"), Index), Own.IsSet()))
		{
			continue;
		}
		// The file's own system, where it is neither of the others: the one where the legacy node is an oracle of every
		// attribute of the rig.
		const FDNA3CoordinateSystem FileSystem = SystemOf(*this, Own->LegacyConfig);
		TArray<FSystemCase, TInlineAllocator<3>> RigSystems(Systems, UE_ARRAY_COUNT(Systems));
		if (!RigSystems.ContainsByPredicate([this, &FileSystem](const FSystemCase& Each) { return SystemOf(*this, Each.LegacyConfig) == FileSystem; }))
		{
			RigSystems.Add(Own.GetValue());
		}
		TArray<FRigCompared, TInlineAllocator<3>> Compared;
		Compared.SetNum(RigSystems.Num());
		for (int32 System = 0; System < RigSystems.Num(); ++System)
		{
			CompareOnRig(*this, Index, FPaths::Combine(Suite, Names[Index]), RigSystems[System], FileSystem, Compared[System]);
		}
		++ComparedCount;

		// One rig in several systems is one pose: a node's evaluation in the default system is its evaluation in each
		// other one, read in the default system. At the source pose that is the same sums; with joints turned
		// between the poses a solver reads its drivers relabelled, a float apart ahead of its kernel; nothing
		// bounds a frame that holds a solver at a pose.
		const FDNA3CoordinateSystem Default = SystemOf(*this, RigSystems[0].LegacyConfig);
		const FCompared& InTheDefault = Compared[0].Imported;
		for (int32 System = 1; System < RigSystems.Num(); ++System)
		{
			const FDNA3CoordinateSystem Other = SystemOf(*this, RigSystems[System].LegacyConfig);
			const FCompared& InTheOther = Compared[System].Imported;
			if (InTheDefault.Node.Num() == 0 || InTheOther.Node.Num() != InTheDefault.Node.Num())
			{
				continue;
			}
			FDifference OfTheNode[static_cast<int32>(EFrameType::Num)];
			FDifference OfTheLegacyNode[static_cast<int32>(EFrameType::Num)];
			int32 NumFrames[static_cast<int32>(EFrameType::Num)] = {};
			for (int32 Frame = 0; Frame < InTheDefault.Node.Num(); ++Frame)
			{
				// A frame is of the same kind in both systems unless a pose is held in one alone.
				const int32 FrameType = static_cast<int32>(FMath::Max(InTheDefault.FrameTypes[Frame], InTheOther.FrameTypes[Frame]));
				++NumFrames[FrameType];
				OfTheNode[FrameType].Accumulate(Rebased(InTheOther.Node[Frame], Other, Default), InTheDefault.Node[Frame]);
				OfTheLegacyNode[FrameType].Accumulate(Rebased(InTheOther.Legacy[Frame], Other, Default), InTheDefault.Legacy[Frame]);
			}
			const TCHAR* const FrameTypeNames[static_cast<int32>(EFrameType::Num)] = {TEXT("at the frame of no controls"), TEXT("under controls"), TEXT("with joints turned between the solvers' poses"), TEXT("with joints turned and a solver held at a pose")};
			for (int32 FrameType = 0; FrameType < static_cast<int32>(EFrameType::Num); ++FrameType)
			{
				if (NumFrames[FrameType] > 0)
				{
					AddInfo(FString::Printf(TEXT("legacy rig %d, the default system against %s read in it, %s (%d frames): the node differs by translation %.3g, rotation %.3g, scale %.3g, curve %.3g; the legacy node by translation %.3g, rotation %.3g, scale %.3g, curve %.3g"),
						Index, RigSystems[System].Label, FrameTypeNames[FrameType], NumFrames[FrameType], OfTheNode[FrameType].Translation, OfTheNode[FrameType].Rotation, OfTheNode[FrameType].Scale, OfTheNode[FrameType].Curve,
						OfTheLegacyNode[FrameType].Translation, OfTheLegacyNode[FrameType].Rotation, OfTheLegacyNode[FrameType].Scale, OfTheLegacyNode[FrameType].Curve));
				}
			}
			const FDifference& AtRest = OfTheNode[static_cast<int32>(EFrameType::Rest)];
			const FDifference& UnderControls = OfTheNode[static_cast<int32>(EFrameType::Controls)];
			const FDifference& BetweenPoses = OfTheNode[static_cast<int32>(EFrameType::BetweenPoses)];
			TestTrue(*FString::Printf(TEXT("legacy rig %d: the node's pose in the default system is its pose in %s"), Index, RigSystems[System].Label),
				FMath::Max(AtRest.Translation, UnderControls.Translation) <= SystemTolerance && FMath::Max(AtRest.Rotation, UnderControls.Rotation) <= SystemTolerance &&
				FMath::Max(AtRest.Scale, UnderControls.Scale) <= SystemTolerance && FMath::Max(AtRest.Curve, UnderControls.Curve) <= CurveTolerance);
			TestTrue(*FString::Printf(TEXT("legacy rig %d: with joints turned between the solvers' poses, the node's pose in the default system is its pose in %s: translations and scales within %.3g, rotations and curves within the nodes' tolerances"), Index, RigSystems[System].Label, SystemToleranceBetweenPoses),
				BetweenPoses.Translation <= SystemToleranceBetweenPoses && BetweenPoses.Rotation <= RotationTolerance && BetweenPoses.Scale <= SystemToleranceBetweenPoses && BetweenPoses.Curve <= CurveTolerance);
		}
	}
	if (ComparedCount == 0)
	{
		AddWarning(FString::Printf(TEXT("skipped: %s holds no legacy .dna with a twin under dna3/ that passes the semantic validation"), *Suite));
	}
	return true;
}

// The two nodes on a skeletal mesh of the local project, which stays outside the depot: RL5_TEST_MESH names the
// mesh, which carries its legacy asset, RL5_TEST_ANIMATION an animation whose curves are the controls, and
// RL5_TEST_SOURCE the rig's own file, legacy or DNA3. The file is imported into the system the mesh's legacy asset
// is configured in, where both nodes agree on every bone and every curve both write, at the mesh's reference
// pose and with the joints the rig reads turned, and the RigLogic 5 node rests on the reference pose; and into
// the default system where that is another, where the mapping finds the skeleton out of the rig's joint frame
// and a node on the mesh binds to no rig: a rig stored in another system than its mesh is refused. The nodes
// are evaluated directly, so a post process anim blueprint of the mesh takes no part.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5NodeEvaluatesAsTheLegacyNodeOnALocalMesh,
	"RigLogic5.RL5.AnimNode.EvaluatesAsTheLegacyNodeOnALocalMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5NodeEvaluatesAsTheLegacyNodeOnALocalMesh::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::LegacyNodeTests;

	const FString MeshPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_MESH"));
	const FString AnimationPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_ANIMATION"));
	const FString SourcePath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SOURCE"));
	if (MeshPath.IsEmpty() || AnimationPath.IsEmpty() || SourcePath.IsEmpty())
	{
		AddWarning(TEXT("skipped: RL5_TEST_MESH, RL5_TEST_ANIMATION and RL5_TEST_SOURCE name a skeletal mesh carrying its legacy asset, an animation and the rig's file"));
		return true;
	}
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *MeshPath);
	const UAnimSequenceBase* Animation = LoadObject<UAnimSequenceBase>(nullptr, *AnimationPath);
	const UDNAAssetUserData* LegacyUserData = Mesh != nullptr ? Mesh->GetAssetUserData<UDNAAssetUserData>() : nullptr;
	UDNA* LegacyAsset = LegacyUserData != nullptr ? LegacyUserData->DNAAsset.Get() : nullptr;
	const TSharedPtr<IDNAReader> Reader = LegacyAsset != nullptr ? LegacyAsset->GetDNAReader() : nullptr;
	if (Mesh == nullptr || Animation == nullptr || LegacyAsset == nullptr || !Reader.IsValid() || Mesh->GetAssetUserData<UDNA3AssetUserData>() != nullptr)
	{
		AddError(TEXT("the mesh or the animation does not load, the mesh carries no legacy asset with a reader, or it already carries DNA3 data"));
		return false;
	}

	FMemMark MemMark(FMemStack::Get());
	TArray<FName> Masks;
	for (uint16 MeshIndex = 0; MeshIndex < Reader->GetMeshCount(); ++MeshIndex)
	{
		for (uint16 Region = 0; Region < Reader->GetMeshRegionCount(MeshIndex); ++Region)
		{
			Masks.AddUnique(FName(*(TEXT("CTRL_ML_") + Reader->GetMeshRegionName(MeshIndex, Region))));
		}
	}
	const auto AddMasks = [&Masks](FFrameCurves& Frame)
	{
		for (const FName Mask : Masks)
		{
			if (!Frame.ContainsByPredicate([Mask](const TPair<FName, float>& Curve) { return Curve.Key == Mask; }))
			{
				Frame.Emplace(Mask, 1.0f);
			}
		}
	};
	// No control; the animation at six times across its length; every raw control at a spread value.
	static constexpr int32 NumSamples = 6;
	TArray<FFrameCurves> Frames;
	Frames.SetNum(NumSamples + 2);
	int32 NumAnimatedCurves = 0;
	for (int32 Sample = 0; Sample < NumSamples; ++Sample)
	{
		FBlendedCurve Sampled;
		Animation->EvaluateCurveData(Sampled, FAnimExtractContext(static_cast<double>(Animation->GetPlayLength()) * (Sample + 0.5) / NumSamples));
		FFrameCurves& Frame = Frames[Sample + 1];
		Sampled.ForEachElement([&Frame](const UE::Anim::FCurveElement& Element)
		{
			Frame.Emplace(Element.Name, Element.Value);
		});
		NumAnimatedCurves = FMath::Max(NumAnimatedCurves, Frame.Num());
	}
	for (uint16 Control = 0; Control < Reader->GetRawControlCount(); ++Control)
	{
		Frames.Last().Emplace(CurveOf(Reader->GetRawControlName(Control)), ControlValue(1, Control));
	}
	for (FFrameCurves& Frame : Frames)
	{
		AddMasks(Frame);
	}

	const FDNA3CoordinateSystem MeshSystem = SystemOf(*this, LegacyAsset->DNAConfig);
	const FDNA3CoordinateSystem DefaultSystem;

	// The mesh's own legacy asset through the converter, as the editor's action takes it, beside the rig's file.
	{
		const TStrongObjectPtr<UDNA3ImportOptions> Options(NewObject<UDNA3ImportOptions>(GetTransientPackage(), NAME_None, RF_Transient));
		Options->CoordinateSystem = MeshSystem;
		const auto Census = [this, Mesh](UDNA3Asset* Asset, int32& OutPairs, int32& OutMapped)
		{
			const TSharedPtr<const FDNA3Image> Image = Asset->GetImage();
			OutPairs = Image.IsValid() ? static_cast<int32>(Image->TryLock()->GetDNA().fragments()[0]->meshBlendShapeChannelMappings(0u).mappings().length()) : 0;
			const TSharedPtr<const FRL5MeshMapping> Mapping = MappingOf(*this, *Asset, *Mesh);
			OutMapped = Mapping.IsValid() ? Mapping->GetLOD(Mapping->GetRigLOD(FRL5MeshLOD())).Joints.Num() : 0;
		};
		const TStrongObjectPtr<UDNA3Asset> OfTheAsset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		const TStrongObjectPtr<UDNA3Asset> OfTheFile(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		TArray<uint8> Written;
		SaveDNAToBuffer(Reader.Get(), EDNADataLayer::All, Written);
		const bool bOfTheAsset = UDNA3AssetFactory::ImportSource(FDNA3LegacyDNAConverter().ConvertSource(LegacyAsset->GetPathName(), Written), *Options, OfTheAsset.Get());
		const bool bOfTheFile = MakeAsset(SourcePath, *Options, OfTheFile.Get());
		if (TestTrue(TEXT("the mesh's own legacy asset and the rig's file both convert"), bOfTheAsset && bOfTheFile))
		{
			int32 AssetPairs = 0;
			int32 AssetJoints = 0;
			int32 FilePairs = 0;
			int32 FileJoints = 0;
			Census(OfTheAsset.Get(), AssetPairs, AssetJoints);
			Census(OfTheFile.Get(), FilePairs, FileJoints);
			AddInfo(FString::Printf(TEXT("converted from the mesh's own legacy asset: %d mesh and blend shape channel pairs, %d joints on bones; from the rig's file: %d and %d"), AssetPairs, AssetJoints, FilePairs, FileJoints));
			TestEqual(TEXT("the legacy asset's conversion maps as many joints as the file's"), AssetJoints, FileJoints);
			if (AssetPairs != FilePairs)
			{
				AddWarning(FString::Printf(TEXT("the mesh's own legacy asset holds %d of the file's %d mesh and blend shape channel pairs: a DNA3 asset converted from it drives fewer morph targets"), AssetPairs, FilePairs));
			}
		}
	}
	AddInfo(FString::Printf(TEXT("the mesh: %d bones, %d joints and %d raw controls in its legacy asset, %d mask curves; the animation: %d curves; the mesh's system is %s"),
		Mesh->GetRefSkeleton().GetNum(), static_cast<int32>(Reader->GetJointCount()), static_cast<int32>(Reader->GetRawControlCount()), Masks.Num(), NumAnimatedCurves,
		MeshSystem == DefaultSystem ? TEXT("the default one") : TEXT("another than the default one")));

	// The system the rig's file declares, as its conversion states it: CompareOnMesh reads it for a legacy file alone.
	FDNA3CoordinateSystem FileSystem;
	if (FPaths::GetExtension(SourcePath).ToLower() == TEXT("dna"))
	{
		TArray<uint8> Legacy;
		const FDNA3ImportSource Converted = FFileHelper::LoadFileToArray(Legacy, *SourcePath) ? FDNA3LegacyDNAConverter().ConvertSource(SourcePath, Legacy) : FDNA3ImportSource();
		if (!TestTrue(TEXT("the rig's file converts and its image holds a fragment"), Converted.Image.IsValid() && Converted.Image->TryLock()->GetDNA().fragments().size() > 0u))
		{
			return false;
		}
		FileSystem = UE::DNA3Editor::Private::SystemOf(*Converted.Image->TryLock()->GetDNA().fragments()[0]);
	}

	const auto Compare = [&](const TCHAR* What, const FDNA3CoordinateSystem& System, FRigCompared& OutCompared)
	{
		if (!CompareOnMesh(*this, What, Mesh, LegacyAsset, SourcePath, System, FileSystem, Frames, OutCompared))
		{
			return false;
		}
		const FCompared& Imported = OutCompared.Imported;
		const FDifference& AtRest = Imported.Of(EFrameType::Rest);
		const FDifference& UnderControls = Imported.Of(EFrameType::Controls);
		AddInfo(FString::Printf(TEXT("%s: at rest the RigLogic 5 node holds %d bones off the reference pose and the legacy node %d; largest differences at rest translation %.3g, rotation %.3g; under controls translation %.3g, rotation %.3g, scale %.3g, curve %.3g"),
			What, Imported.NodeBonesOffTheSourcePoseAtRest, Imported.LegacyBonesOffTheSourcePoseAtRest,
			AtRest.Translation, AtRest.Rotation,
			UnderControls.Translation, UnderControls.Rotation, UnderControls.Scale, UnderControls.Curve));
		return true;
	};

	FRigCompared InTheMeshsSystem;
	if (Compare(TEXT("the rig in the mesh's system"), MeshSystem, InTheMeshsSystem))
	{
		TestEqual(TEXT("in the mesh's system the RigLogic 5 node rests on the reference pose"), InTheMeshsSystem.Imported.NodeBonesOffTheSourcePoseAtRest, 0);
		TestSameAsTheLegacyNode(*this, TEXT("the rig in the mesh's system"), InTheMeshsSystem, false);
	}
	if (!(MeshSystem == DefaultSystem))
	{
		const TStrongObjectPtr<UDNA3ImportOptions> Options(NewObject<UDNA3ImportOptions>(GetTransientPackage(), NAME_None, RF_Transient));
		Options->CoordinateSystem = DefaultSystem;
		// The pair's verdict, once, where its mapping is taken.
		AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 1);
		const TStrongObjectPtr<UDNA3Asset> InTheDefaultSystem(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		const TSharedPtr<const FRL5MeshMapping> Mapping = MakeAsset(SourcePath, *Options, InTheDefaultSystem.Get()) ? MappingOf(*this, *InTheDefaultSystem, *Mesh) : nullptr;
		if (TestTrue(TEXT("the rig in the default system imports and maps onto the mesh"), Mapping.IsValid()))
		{
			AddInfo(FString::Printf(TEXT("the rig in the default system: more than half of the %d bones compared are turned %.2f degrees or more from their joints' neutral rotations in the reference pose"),
				Mapping->GetSkeletonFrame().NumComparedJoints, Mapping->GetSkeletonFrame().ReferenceAngle));
			TestFalse(TEXT("a rig in another system than its mesh finds the skeleton out of its joint frame"), Mapping->GetSkeletonFrame().IsSkeletonInRigFrame());

			UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
			UserData->DNA3Asset = InTheDefaultSystem.Get();
			Mesh->AddAssetUserData(UserData);
			{
				const TStrongObjectPtr<USkeletalMeshComponent> Component(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
				Component->SetSkinnedAssetAndUpdate(Mesh, true);
				const TStrongObjectPtr<UAnimInstance> AnimInstance(NewObject<UAnimInstance>(Component.Get(), UAnimInstance::StaticClass(), NAME_None, RF_Transient));
				FTestAnimInstanceProxy Proxy;
				Proxy.Initialize(AnimInstance.Get());
				FAnimNode_RL5 Node;
				Node.OnInitializeAnimInstance(&Proxy, AnimInstance.Get());
				FNodeDebugData DebugData(AnimInstance.Get());
				Node.GatherDebugData(DebugData);
				bool bNamed = false;
				for (const FNodeDebugData::FFlattenedDebugData& Line : DebugData.GetFlattenedDebugData())
				{
					bNamed = bNamed || Line.DebugLine.Contains(TEXT("the skeleton is not in the rig's joint frame"));
				}
				TestTrue(TEXT("and a node on the mesh binds to no rig, for that reason"), !Node.IsBound() && bNamed);
			}
			Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
		}
	}
	return true;
}

#endif
