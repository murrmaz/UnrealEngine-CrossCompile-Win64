// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshTool/SkeletalMeshToolInternal.h"

#include "MetaHumanTechEditToolsLog.h"
#include "MetaHumanSkeletalMeshUtils.h"
#include "MetaHumanMeshMerge.h"

#include "SkelMeshDNAUtils.h"
#include "DNAReader.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "PhysicsEngine/PhysicsConstraintTemplate.h"
#include "PhysicsEngine/ConstraintInstance.h"
#include "AnimationRuntime.h"
#include "BoneWeights.h"
#include "GPUSkinPublicDefs.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEditorData.h"
#include "Algo/Transform.h"

namespace UE::MetaHuman::MeshOps
{
	static constexpr bool bOutfitResizingRequiresNormals = false;

	// Map DNA joints to skeletal-mesh bone indices through IDNAReader. This avoids a
	// raw dna::Reader / RigLogicLib dependency.
	static void MapJoints(const USkeletalMesh* InTargetSkelMesh, const IDNAReader* InDNAReader, TArray<int32>& OutRLJointToUEBoneIndices)
	{
		const FReferenceSkeleton* RefSkeleton = &InTargetSkelMesh->GetRefSkeleton();
		const uint16 JointCount = InDNAReader->GetJointCount();

		OutRLJointToUEBoneIndices.Empty(JointCount);
		for (uint16 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
		{
			const FString BoneNameString = InDNAReader->GetJointName(JointIndex);
			const FName BoneName{ *BoneNameString };
			const int32 BoneIndex = RefSkeleton->FindBoneIndex(BoneName);
			OutRLJointToUEBoneIndices.Add(BoneIndex);
		}
	}

	// Return the number of vertices in a static-mesh LOD.
	static int32 GetNumberOfVertices(const UStaticMesh* InTemplateStaticMesh, int32 InLodIndex)
	{
		int32 NumVertices = 0;
		if (FMeshDescription* MeshDescription = InTemplateStaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(InLodIndex))
		{
			FStaticMeshAttributes Attributes(*MeshDescription);
			NumVertices = Attributes.GetVertexPositions().GetNumElements();
		}
		return NumVertices;
	}

	// ------------------------------------------------------------------------
	// Mesh reproduction
	// ------------------------------------------------------------------------
	void ReproduceFaceMesh(
		USkeletalMesh* InFaceMesh, 
		TSharedPtr<FDNAToSkelMeshMap> InFaceDnaMap, 
		const FFaceState& InFaceState, 
		const FMetaHumanRigEvaluatedState& InVerticesAndNormals, 
		ELodUpdateOption InUpdateOption, 
		USkeletalMesh* InPreviewMergedHeadAndBody, 
		const FMergedMeshMapping* InPreviewMergedMeshMapping)
	{
		FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
			InFaceMesh,
			InVerticesAndNormals,
			InFaceState,
			*InFaceDnaMap,
			InUpdateOption,
			EVertexPositionsAndNormals::Both,
			InPreviewMergedHeadAndBody,
			InPreviewMergedMeshMapping,
			bOutfitResizingRequiresNormals);

		const bool bRebuildTangents = true;
		USkelMeshDNAUtils::RebuildRenderData_VertexPosition(InFaceMesh, bRebuildTangents);

		// The tool broadcasts after the mesh update completes.
	}

	// Update body ref-pose joints from state values so groom physics can track them, then restore the body.
	// Only the head keeps the joint update needed for grooms. The mapping uses IDNAReader.
	// State values update groom physics, then the body is restored. The head needs the temporary joint update.
	void UpdateBodyMeshNeutralJointsFromState(USkeletalMesh* InBodyMesh, const FBodyState& InBodyState, TSharedRef<IDNAReader> InArchetypeBodyDna)
	{
		USkeletalMesh* InSkelMesh = InBodyMesh;
		TArray<int32> RLJointToUEBoneIndices;
		MapJoints(InSkelMesh, &InArchetypeBodyDna.Get(), RLJointToUEBoneIndices);

		TArray<FTransform> RawBonePose;
		const EMetaHumanCharacterOrientation InCharacterOrientation = EMetaHumanCharacterOrientation::Y_UP;

		FSkeletalMeshEngineData& MeshEngineData = InSkelMesh->GetPartial<FSkeletalMeshEngineData>();

		{	// Scoping of RefSkelModifier
			FReferenceSkeletonModifier RefSkelModifier(InSkelMesh->GetRefSkeleton(), MeshEngineData.GetSkeleton());

			RawBonePose = InSkelMesh->GetRefSkeleton().GetRawRefBonePose();

			TArray<FTransform> ComponentTransforms;
			FAnimationRuntime::FillUpComponentSpaceTransforms(InSkelMesh->GetRefSkeleton(), RawBonePose, ComponentTransforms);

			const TArray<FMeshBoneInfo>& RawBoneInfo = InSkelMesh->GetRefSkeleton().GetRawRefBoneInfo();

			// A state/DNA topology mismatch must not read past the joint mapping. Clamp to the
			// mapped count and skip joints with no bone in this skeleton instead of indexing with INDEX_NONE.
			const int32 NumMappedJoints = FMath::Min<int32>(InBodyState.GetNumberOfJoints(), RLJointToUEBoneIndices.Num());
			if (NumMappedJoints < InBodyState.GetNumberOfJoints())
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "Body state reports %d joints but the mesh DNA maps only %d; the extra joints are ignored.",
					InBodyState.GetNumberOfJoints(), NumMappedJoints);
			}

			for (int32 JointIndex = 0; JointIndex < NumMappedJoints; JointIndex++)
			{
				const int32 BoneIndex = RLJointToUEBoneIndices[JointIndex];
				if (BoneIndex == INDEX_NONE)
				{
					continue;
				}
				const uint16 DnaJointIndex = static_cast<uint16>(JointIndex);

				FTransform DNATransform = FTransform::Identity;

				FVector3f FloatTranslation;
				FRotator3f FloatRotation;
				InBodyState.GetNeutralJointTransform(DnaJointIndex, FloatTranslation, FloatRotation);

				const FVector Translation(FloatTranslation.X, -FloatTranslation.Y, FloatTranslation.Z);
				const FRotator Rotation(-FloatRotation.Yaw, -FloatRotation.Roll, FloatRotation.Pitch);

				if (InArchetypeBodyDna->GetJointParentIndex(DnaJointIndex) == DnaJointIndex) // highest joint of the DNA
				{
					if (InCharacterOrientation == EMetaHumanCharacterOrientation::Y_UP)
					{
						FQuat YUpToZUpRotation = FQuat(FRotator(0, 0, 90));
						FQuat ComponentRotation = YUpToZUpRotation * FQuat(Rotation);

						DNATransform.SetTranslation(FVector(Translation.X, Translation.Z, -Translation.Y));
						DNATransform.SetRotation(ComponentRotation);
					}
					else if (InCharacterOrientation == EMetaHumanCharacterOrientation::Z_UP)
					{
						DNATransform.SetTranslation(Translation);
						DNATransform.SetRotation(Rotation.Quaternion());
					}
					else
					{
						check(false);
					}

					ComponentTransforms[BoneIndex] = DNATransform;
				}
				else
				{
					DNATransform.SetTranslation(Translation);
					DNATransform.SetRotation(Rotation.Quaternion());

					if (ensure(RawBoneInfo[BoneIndex].ParentIndex != INDEX_NONE))
					{
						ComponentTransforms[BoneIndex] = DNATransform * ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex];
					}
				}

				ComponentTransforms[BoneIndex].NormalizeRotation();
			}

			for (int32 BoneIndex = 0; BoneIndex < RawBoneInfo.Num(); BoneIndex++)
			{
				FTransform LocalTransform;

				if (BoneIndex == 0)
				{
					LocalTransform = ComponentTransforms[BoneIndex];
				}
				else
				{
					LocalTransform = ComponentTransforms[BoneIndex].GetRelativeTransform(ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex]);
				}

				LocalTransform.NormalizeRotation();

				RefSkelModifier.UpdateRefPoseTransform(BoneIndex, LocalTransform);
			}
		}

		// Restore the body because only the head needs the joint update for grooms.
		{
			FReferenceSkeletonModifier RefSkelModifier(InSkelMesh->GetRefSkeleton(), MeshEngineData.GetSkeleton());
			for (int32 BoneIndex = 0; BoneIndex < RawBonePose.Num(); BoneIndex++)
			{
				RefSkelModifier.UpdateRefPoseTransform(BoneIndex, RawBonePose[BoneIndex]);
			}
		}
	}

	// Reproduce the body mesh and optionally update its DNA state. When the flag is false, the neutral/reference-pose joint data is written temporarily and restored before return; this mutation window is not thread-safe.
	void ReproduceBodyMesh(
		USkeletalMesh* InBodyMesh, 
		TSharedRef<FDNAToSkelMeshMap> InBodyDnaMap, 
		const FBodyState& InBodyState, 
		const FMetaHumanRigEvaluatedState& InVerticesAndNormals, 
		ELodUpdateOption InUpdateOption, 
		bool bInUpdateDnaState, 
		USkeletalMesh* InPreviewMergedHeadAndBody, 
		const FMergedMeshMapping* InPreviewMergedMeshMapping,
		TSharedRef<IDNAReader> InArchetypeBodyDna)
	{
		FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
			InBodyMesh,
			InVerticesAndNormals,
			InBodyState,
			*InBodyDnaMap,
			InUpdateOption,
			EVertexPositionsAndNormals::Both,
			InPreviewMergedHeadAndBody,
			InPreviewMergedMeshMapping,
			bOutfitResizingRequiresNormals);

		const bool bRebuildTangents = true;
		USkelMeshDNAUtils::RebuildRenderData_VertexPosition(InBodyMesh, bRebuildTangents);

		if (bInUpdateDnaState)
		{
			// StateToDna copies archetype data into a new reader without modifying the shared archetype.
			// Alias attaches the new state DNA to the mesh, not the archetype reader.
			{
				TSharedRef<IDNAReader> StateDnaReader = InBodyState.StateToDna(InArchetypeBodyDna->Unwrap());

				const FMetaHumanSkeletalMeshUtils::EUpdateFlags UpdateFlags =
					FMetaHumanSkeletalMeshUtils::EUpdateFlags::Joints |
					FMetaHumanSkeletalMeshUtils::EUpdateFlags::SkinWeights |
					FMetaHumanSkeletalMeshUtils::EUpdateFlags::DNA;

				TSharedRef<FDNAToSkelMeshMap> BodyDnaMapRef = InBodyDnaMap;
				FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(
					StateDnaReader,
					UpdateFlags,
					BodyDnaMapRef,
					EMetaHumanCharacterOrientation::Y_UP,
					InBodyMesh);
				// UpdateSkelMeshFromDNA can replace map internals during mesh mutation; preserve that rebuilt mapping for subsequent updates.
				*InBodyDnaMap = *BodyDnaMapRef;
			}
		}
		else
		{
			UpdateBodyMeshNeutralJointsFromState(InBodyMesh, InBodyState, InArchetypeBodyDna);
		}
	}

	void UpdateBindPose(const FFaceBindPoseSource& InSource, USkeletalMesh* InTargetFaceMesh)
	{
		if (InSource.bUseJointTransforms)
		{
			if (InSource.JointTranslations.Num() > 0 && InSource.ArchetypeBodyDna.IsValid())
			{
				FMetaHumanSkeletalMeshUtils::UpdateBindPoseFromJointTransforms(
					InSource.JointTranslations, InSource.JointRotations, InSource.ArchetypeBodyDna.ToSharedRef(), InTargetFaceMesh);
			}
		}
		else if (InSource.CombinedOrBodyMesh)
		{
			if (InSource.ArchetypeBodyDna.IsValid())
			{
				// Copy only joints named by the filter DNA; leave other head/facial bones to face updates.
				
				TSet<FName> BodyJointNames;
				const int32 JointCount = InSource.ArchetypeBodyDna->GetJointCount();
				BodyJointNames.Reserve(JointCount);
				for (int32 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
				{
					BodyJointNames.Add(FName(*InSource.ArchetypeBodyDna->GetJointName(JointIndex)));
				}
				FMetaHumanSkeletalMeshUtils::UpdateBindPoseFromSource(InSource.CombinedOrBodyMesh, InTargetFaceMesh, &BodyJointNames);
			}
			else
			{
				// Without filter DNA, copy all matching bones; a source with facial bones can overwrite the face's pose.
				FMetaHumanSkeletalMeshUtils::UpdateBindPoseFromSource(InSource.CombinedOrBodyMesh, InTargetFaceMesh);
			}
		}
		// else: empty source (no body model and no fixed body) - the uniform no-op.
	}

	int32 BindFaceJointsToStateDna(
		USkeletalMesh* InFaceMesh,
		TSharedRef<FDNAToSkelMeshMap>& InOutFaceDnaMap,
		TSharedRef<IDNAReader> InStateDna,
		const IDNAReader& InBodyJointsDna,
		EMetaHumanCharacterOrientation InOrientation)
	{
		TSet<FName> BodyJointNames;
		BodyJointNames.Reserve(InBodyJointsDna.GetJointCount());
		for (uint16 JointIndex = 0; JointIndex < InBodyJointsDna.GetJointCount(); ++JointIndex)
		{
			BodyJointNames.Add(FName(*InBodyJointsDna.GetJointName(JointIndex)));
		}

		int32 NumRebound = 0;
		double MaxTranslationChange = 0.0;
		{	// Scoping of RefSkelModifier
			FReferenceSkeletonModifier RefSkelModifier(InFaceMesh->GetRefSkeleton(), InFaceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
			const FReferenceSkeleton& RefSkeleton = InFaceMesh->GetRefSkeleton();
			for (uint16 JointIndex = 0; JointIndex < InStateDna->GetJointCount(); ++JointIndex)
			{
				const uint16 ParentJointIndex = InStateDna->GetJointParentIndex(JointIndex);
				const FName JointName(*InStateDna->GetJointName(JointIndex));
				if (ParentJointIndex == JointIndex || BodyJointNames.Contains(JointName))
				{
					continue;
				}
				const int32 BoneIndex = RefSkeleton.FindRawBoneIndex(JointName);
				const int32 ParentBoneIndex = BoneIndex != INDEX_NONE ? RefSkeleton.GetRawParentIndex(BoneIndex) : INDEX_NONE;
				if (ParentBoneIndex == INDEX_NONE || RefSkeleton.GetBoneName(ParentBoneIndex) != FName(*InStateDna->GetJointName(ParentJointIndex)))
				{
					continue;
				}

				// The local pose of a joint below the DNA's top joint, read as UE::MetaHuman::UpdateJoints reads it.
				const FVector Translation = InStateDna->GetNeutralJointTranslation(JointIndex);
				const FVector Rotation = InStateDna->GetNeutralJointRotation(JointIndex);
				FTransform LocalTransform(FRotator(Rotation.X, Rotation.Y, Rotation.Z), Translation);
				LocalTransform.NormalizeRotation();

				MaxTranslationChange = FMath::Max(MaxTranslationChange,
					FVector::Dist(RefSkeleton.GetRawRefBonePose()[BoneIndex].GetTranslation(), LocalTransform.GetTranslation()));
				RefSkelModifier.UpdateRefPoseTransform(BoneIndex, LocalTransform);
				++NumRebound;
			}
		}
		InFaceMesh->GetRefBasesInvMatrix().Reset();
		InFaceMesh->CalculateInvRefMatrices(); // RefSkelModifier must be destroyed before inverse matrices are updated.

		// Attaches the state DNA and syncs the mesh description to the new bind pose; vertex positions are not read from the DNA.
		FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(InStateDna, FMetaHumanSkeletalMeshUtils::EUpdateFlags::DNA, InOutFaceDnaMap, InOrientation, InFaceMesh);

		UE_LOGF(LogMetaHumanTechEditTools, Verbose, "Bound %d face joints of '%ls' to the face state's joints (largest move %.4f cm).",
			NumRebound, *InFaceMesh->GetName(), MaxTranslationChange);
		return NumRebound;
	}

	// Updates the mesh from installed face state without broadcasting; preview updates need a mesh and valid mapping.
	void ReproduceFaceAfterBody(
		USkeletalMesh* InFaceMesh, 
		const FFaceBindPoseSource& InBindPoseSource, 
		TSharedPtr<FDNAToSkelMeshMap> InFaceDnaMap, 
		const FFaceState& InInstalledFaceState, 
		const FMetaHumanRigEvaluatedState& InFaceVerticesAndNormals, 
		ELodUpdateOption InUpdateOption, 
		bool bInUpdateNeutral, 
		USkeletalMesh* InPreviewMergedHeadAndBody, 
		const FMergedMeshMapping* InPreviewMergedMeshMapping)
	{
		ReproduceFaceMesh(InFaceMesh, InFaceDnaMap, InInstalledFaceState, InFaceVerticesAndNormals, InUpdateOption, InPreviewMergedHeadAndBody, InPreviewMergedMeshMapping);

		if (bInUpdateNeutral)
		{
			UpdateBindPose(InBindPoseSource, InFaceMesh);
		}
	}

	// ------------------------------------------------------------------------
	// Neck adaptation
	// ------------------------------------------------------------------------
	bool BuildCombinedSkinWeightsFromMesh(USkeletalMesh* InCombinedHeadBodyMesh, const IDNAReader& InCombinedArchetypeDna,
		const IDNAReader& InFaceDna, TConstArrayView<int32> InHeadMeshIndexPerLOD, TArray<TPair<int32, TArray<FFloatTriplet>>>& OutWeights)
	{
		OutWeights.Reset();
		check(InCombinedHeadBodyMesh);

		// Titan pairs face LODs 2*N and 2*N+1 with combined-body LOD N. Odd face LODs are
		// interpolated by Titan; they must not consume another combined-body weight block.
		const int32 FaceLODCount = int32(InFaceDna.GetLODCount());
		const int32 SourceLODCount = (FaceLODCount + 1) / 2;
		if (SourceLODCount == 0 || InFaceDna.GetMeshCount() == 0)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to read combined skin weights: face DNA has no head LODs.");
			return false;
		}
		if (InHeadMeshIndexPerLOD.Num() != FaceLODCount)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to read combined skin weights: %d head mesh indices for %d face DNA LODs.",
				InHeadMeshIndexPerLOD.Num(), FaceLODCount);
			return false;
		}

		// A null description marks a body LOD that Titan skips, which gets an empty weight block.
		TArray<const FMeshDescription*> SourceDescriptions;
		TArray<int32> HeadCounts;
		for (int32 SourceLODIndex = 0; SourceLODIndex < SourceLODCount; ++SourceLODIndex)
		{
			const FMeshDescription* MeshDescription = InCombinedHeadBodyMesh->IsValidLODIndex(SourceLODIndex)
				? InCombinedHeadBodyMesh->GetMeshDescription(SourceLODIndex) : nullptr;
			const int32 FaceLODIndex = SourceLODIndex * 2;
			const int32 HeadMeshIndex = InHeadMeshIndexPerLOD[FaceLODIndex];
			if (HeadMeshIndex == INDEX_NONE)
			{
				// Titan requires LOD0, and the odd face LOD reads this block through the even LOD's head vertices.
				const bool bOddLODNeedsBlock = FaceLODIndex + 1 < FaceLODCount && InHeadMeshIndexPerLOD[FaceLODIndex + 1] != INDEX_NONE;
				if (SourceLODIndex == 0 || bOddLODNeedsBlock)
				{
					UE_LOGF(LogMetaHumanTechEditTools, Error,
						"Unable to read combined skin weights from '%ls': the face DNA has no head mesh for LOD%d.",
						*InCombinedHeadBodyMesh->GetPathName(), FaceLODIndex);
					return false;
				}
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"The face DNA has no head mesh for LOD%d; combined LOD%d of '%ls' gives no skin weights and those face LODs keep theirs.",
					FaceLODIndex, SourceLODIndex, *InCombinedHeadBodyMesh->GetPathName());
				SourceDescriptions.Add(nullptr);
				HeadCounts.Add(MeshDescription ? MeshDescription->Vertices().Num() : 0);
				continue;
			}
			if (HeadMeshIndex < 0 || HeadMeshIndex >= int32(InFaceDna.GetMeshCount()))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to read combined skin weights: head mesh index %d for face LOD%d is outside the face DNA.",
					HeadMeshIndex, FaceLODIndex);
				return false;
			}
			if (!MeshDescription)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"Unable to read combined skin weights: combined mesh '%ls' has no LOD%d mesh description.",
					*InCombinedHeadBodyMesh->GetName(), SourceLODIndex);
				return false;
			}

			const int32 VertexCount = MeshDescription->Vertices().Num();
			const uint32 FaceVertexCount = InFaceDna.GetVertexPositionCount(HeadMeshIndex);
			if (FaceVertexCount == 0 || FaceVertexCount > uint32(VertexCount))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error,
					"Unable to read combined skin weights from '%ls' LOD%d: the mesh has %d vertices but must contain the entire nonempty face DNA head prefix (%u vertices).",
					*InCombinedHeadBodyMesh->GetPathName(), SourceLODIndex, VertexCount, FaceVertexCount);
				return false;
			}
			SourceDescriptions.Add(MeshDescription);
			HeadCounts.Add(int32(FaceVertexCount));
		}

		// Columns are combined DNA joints; mesh skin weights index raw reference-skeleton bones.
		const FReferenceSkeleton& RefSkeleton = InCombinedHeadBodyMesh->GetRefSkeleton();
		TArray<int32> JointOfBone;
		JointOfBone.Init(INDEX_NONE, RefSkeleton.GetRawBoneNum());
		for (uint16 JointIndex = 0; JointIndex < InCombinedArchetypeDna.GetJointCount(); ++JointIndex)
		{
			const int32 BoneIndex = RefSkeleton.FindRawBoneIndex(FName(*InCombinedArchetypeDna.GetJointName(JointIndex)));
			if (BoneIndex == INDEX_NONE)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to read combined skin weights from '%ls': DNA joint %d (%ls) has no mesh bone.",
					*InCombinedHeadBodyMesh->GetPathName(), JointIndex, *InCombinedArchetypeDna.GetJointName(JointIndex));
				return false;
			}
			JointOfBone[BoneIndex] = JointIndex;
		}

		for (int32 SourceLODIndex = 0; SourceLODIndex < SourceLODCount; ++SourceLODIndex)
		{
			if (!SourceDescriptions[SourceLODIndex])
			{
				// Titan never reads the block of a body LOD it skips; only the block count must match.
				OutWeights.Emplace(HeadCounts[SourceLODIndex], TArray<FFloatTriplet>());
				continue;
			}
			const FMeshDescription& MeshDescription = *SourceDescriptions[SourceLODIndex];
			const int32 VertexCount = MeshDescription.Vertices().Num();
			const int32 HeadCount = HeadCounts[SourceLODIndex];
			FSkeletalMeshConstAttributes Attributes(MeshDescription);
			FSkinWeightsVertexAttributesConstRef SkinWeights = Attributes.GetVertexSkinWeights();
			TArray<FFloatTriplet> Triplets;
			Triplets.Reserve(VertexCount * 4);
			int32 Ordinal = 0;
			int32 DroppedHeadInfluences = 0;
			// Rows use iteration ordinals, not raw, possibly sparse FVertexID values.
			for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
			{
				const int32 Row = Ordinal++;
				for (UE::AnimationCore::FBoneWeight BoneWeight : SkinWeights.Get(VertexID))
				{
					const int32 Joint = JointOfBone.IsValidIndex(BoneWeight.GetBoneIndex()) ? JointOfBone[BoneWeight.GetBoneIndex()] : INDEX_NONE;
					if (Joint == INDEX_NONE)
					{
						DroppedHeadInfluences += Row < HeadCount ? 1 : 0;
						continue;
					}
					Triplets.Add(FFloatTriplet{Row, Joint, BoneWeight.GetWeight()});
				}
			}

			if (DroppedHeadInfluences > 0)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"Combined mesh '%ls' has %d head influences on bones outside the combined DNA at LOD%d; they are not transferred to the face.",
					*InCombinedHeadBodyMesh->GetPathName(), DroppedHeadInfluences, SourceLODIndex);
			}
			OutWeights.Emplace(VertexCount, MoveTemp(Triplets));
		}
		return true;
	}

	// Unlike USkelMeshDNAUtils::UpdateSkinWeights, this writes all mapped head vertices, regardless of
	// blue vertex color, and adds missing section bones instead of dropping their influences.
	bool TryWriteSkinWeightsFromDna(USkeletalMesh* InSkelMesh, const FDNAToSkelMeshMap& InDnaMap, const IDNAReader& InDna, int32 InDnaMeshIndex, int32 InLODIndex)
	{
		const auto Reject = [InSkelMesh, InLODIndex](const TCHAR* InReason)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to write face skin weights on '%ls' LOD %d: %ls", *GetNameSafe(InSkelMesh), InLODIndex, InReason);
			return false;
		};
		FSkeletalMeshModel* ImportedModel = InSkelMesh ? InSkelMesh->GetImportedModel() : nullptr;
		if (!ImportedModel || !ImportedModel->LODModels.IsValidIndex(InLODIndex)
			|| !InDnaMap.ImportVtxToDNAMeshIndex.IsValidIndex(InLODIndex) || !InDnaMap.ImportVtxToDNAVtxIndex.IsValidIndex(InLODIndex)
			|| InDnaMeshIndex < 0 || InDnaMeshIndex >= InDna.GetMeshCount())
		{
			return Reject(TEXT("Missing requested LOD model, vertex mapping, or DNA mesh."));
		}

		FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[InLODIndex];
		const TArray<int32>& VertexDnaMesh = InDnaMap.ImportVtxToDNAMeshIndex[InLODIndex];
		const TArray<int32>& VertexDnaIndex = InDnaMap.ImportVtxToDNAVtxIndex[InLODIndex];
		const uint32 DnaVertexCount = InDna.GetVertexPositionCount(InDnaMeshIndex);
		const uint32 SkinWeightCount = InDna.GetSkinWeightsCount(InDnaMeshIndex);
		const int32 BoneCount = InSkelMesh->GetRefSkeleton().GetRawBoneNum();
		int32 UpdatedVertices = 0;
		int32 UnmappedInfluences = 0;
		TSet<FBoneIndexType> AddedBones;

		// Validate and quantize before mutating any section, so a bad later vertex cannot leave a partial update.
		struct FSectionSkinWeightUpdate
		{
			TArray<FBoneIndexType> BoneMap;
			TArray<TPair<int32, UE::AnimationCore::FBoneWeights>> Vertices;
		};
		TArray<FSectionSkinWeightUpdate> Updates;
		Updates.SetNum(LODModel.Sections.Num());
		for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
			FSectionSkinWeightUpdate& Update = Updates[SectionIndex];
			Update.BoneMap = Section.BoneMap;
			if (Section.SoftVertices.Num() != Section.NumVertices)
			{
				return Reject(TEXT("Section soft-vertex count does not match its vertex count."));
			}
			const int32 FirstVertex = Section.GetVertexBufferIndex();
			for (int32 VertexIndex = 0; VertexIndex < Section.SoftVertices.Num(); ++VertexIndex)
			{
				const int32 ImportVertexIndex = FirstVertex + VertexIndex;
				if (!VertexDnaMesh.IsValidIndex(ImportVertexIndex) || !VertexDnaIndex.IsValidIndex(ImportVertexIndex))
				{
					return Reject(TEXT("Incomplete vertex mapping for the requested LOD."));
				}
				if (VertexDnaMesh[ImportVertexIndex] != InDnaMeshIndex)
				{
					continue;
				}
				const int32 DnaVertexIndex = VertexDnaIndex[ImportVertexIndex];
				if (DnaVertexIndex < 0 || uint32(DnaVertexIndex) >= DnaVertexCount || uint32(DnaVertexIndex) >= SkinWeightCount)
				{
					return Reject(TEXT("Head vertex maps outside DNA positions or skin-weight rows."));
				}
				const TArrayView<const float> DnaWeights = InDna.GetSkinWeightsValues(InDnaMeshIndex, DnaVertexIndex);
				const TArrayView<const uint16> DnaJoints = InDna.GetSkinWeightsJointIndices(InDnaMeshIndex, DnaVertexIndex);
				if (DnaWeights.Num() != DnaJoints.Num())
				{
					return Reject(TEXT("DNA skin weights and joint indices have different lengths."));
				}

				// Reference-skeleton bones first; they are remapped to section bone-map indices once the strongest influences are known.
				FBoneIndexType InfluenceBones[MAX_TOTAL_INFLUENCES];
				float InfluenceWeights[MAX_TOTAL_INFLUENCES];
				int32 InfluenceCount = 0;
				for (int32 Index = 0; Index < DnaWeights.Num(); ++Index)
				{
					if (!FMath::IsFinite(DnaWeights[Index]) || DnaWeights[Index] < 0.0f
						|| DnaJoints[Index] >= InDna.GetJointCount() || DnaJoints[Index] >= InDnaMap.GetMappedJointCount())
					{
						return Reject(TEXT("DNA contains an invalid skin weight or joint index."));
					}
					const int32 BoneIndex = InDnaMap.GetUEBoneIndex(DnaJoints[Index]);
					if (BoneIndex == INDEX_NONE)
					{
						++UnmappedInfluences;
						continue;
					}
					if (BoneIndex < 0 || BoneIndex >= BoneCount)
					{
						return Reject(TEXT("DNA joint maps outside the mesh reference skeleton."));
					}
					if (DnaWeights[Index] == 0.0f)
					{
						continue;
					}
					if (InfluenceCount < MAX_TOTAL_INFLUENCES)
					{
						InfluenceBones[InfluenceCount] = FBoneIndexType(BoneIndex);
						InfluenceWeights[InfluenceCount] = DnaWeights[Index];
						++InfluenceCount;
						continue;
					}

					// Over the influence limit: keep the strongest influences rather than the first ones in DNA joint order.
					int32 WeakestIndex = 0;
					for (int32 KeptIndex = 1; KeptIndex < InfluenceCount; ++KeptIndex)
					{
						if (InfluenceWeights[KeptIndex] < InfluenceWeights[WeakestIndex])
						{
							WeakestIndex = KeptIndex;
						}
					}
					if (DnaWeights[Index] > InfluenceWeights[WeakestIndex])
					{
						InfluenceBones[WeakestIndex] = FBoneIndexType(BoneIndex);
						InfluenceWeights[WeakestIndex] = DnaWeights[Index];
					}
				}
				if (InfluenceCount == 0)
				{
					return Reject(TEXT("Head vertex has no usable mapped skin influences."));
				}
				for (int32 KeptIndex = 0; KeptIndex < InfluenceCount; ++KeptIndex)
				{
					const FBoneIndexType SkeletonBoneIndex = InfluenceBones[KeptIndex];
					int32 BoneMapIndex = Update.BoneMap.Find(SkeletonBoneIndex);
					if (BoneMapIndex == INDEX_NONE)
					{
						BoneMapIndex = Update.BoneMap.Add(SkeletonBoneIndex);
						AddedBones.Add(SkeletonBoneIndex);
					}
					InfluenceBones[KeptIndex] = FBoneIndexType(BoneMapIndex);
				}
				UE::AnimationCore::FBoneWeights BoneWeights = UE::AnimationCore::FBoneWeights::Create(InfluenceBones, InfluenceWeights, InfluenceCount);
				if (BoneWeights.Num() == 0)
				{
					return Reject(TEXT("Head vertex has no skin influences after quantization."));
				}
				Update.Vertices.Emplace(VertexIndex, MoveTemp(BoneWeights));
				++UpdatedVertices;
			}
		}
		if (UpdatedVertices == 0)
		{
			return Reject(TEXT("No vertices in the requested LOD map to the requested head mesh."));
		}

		for (int32 SectionIndex = 0; SectionIndex < Updates.Num(); ++SectionIndex)
		{
			FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
			FSectionSkinWeightUpdate& Update = Updates[SectionIndex];
			Section.BoneMap = MoveTemp(Update.BoneMap);
			for (const TPair<int32, UE::AnimationCore::FBoneWeights>& VertexUpdate : Update.Vertices)
			{
				FSoftSkinVertex& Vertex = Section.SoftVertices[VertexUpdate.Key];
				FMemory::Memzero(Vertex.InfluenceBones);
				FMemory::Memzero(Vertex.InfluenceWeights);
				int32 OutIndex = 0;
				for (UE::AnimationCore::FBoneWeight BoneWeight : VertexUpdate.Value)
				{
					Vertex.InfluenceBones[OutIndex] = BoneWeight.GetBoneIndex();
					Vertex.InfluenceWeights[OutIndex] = BoneWeight.GetRawWeight();
					++OutIndex;
				}
			}
		}

		// The rebuild regenerates these from the mesh description, but keep the LOD model consistent until then.
		for (FBoneIndexType Bone : AddedBones)
		{
			LODModel.ActiveBoneIndices.AddUnique(Bone);
			LODModel.RequiredBones.AddUnique(Bone);
		}
		LODModel.ActiveBoneIndices.Sort();
		LODModel.RequiredBones.Sort();
		UE_LOGF(LogMetaHumanTechEditTools, Display,
			"Wrote LOD %d skin weights for %d vertices of DNA mesh %d on '%ls' (%d bones added to sections, %d influences on unmapped joints dropped)",
			InLODIndex, UpdatedVertices, InDnaMeshIndex, *InSkelMesh->GetName(), AddedBones.Num(), UnmappedInfluences);
		return true;
	}

	bool TryWriteHeadSkinWeightsFromDnaForAllLODs(USkeletalMesh* InSkelMesh, const FDNAToSkelMeshMap& InDnaMap, const IDNAReader& InDna, TConstArrayView<int32> InHeadMeshIndexPerLOD)
	{
		if (InHeadMeshIndexPerLOD.IsEmpty() || InHeadMeshIndexPerLOD[0] == INDEX_NONE)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to write face skin weights on '%ls': the face DNA has no LOD0 head mesh.", *GetNameSafe(InSkelMesh));
			return false;
		}
		if (!TryWriteSkinWeightsFromDna(InSkelMesh, InDnaMap, InDna, InHeadMeshIndexPerLOD[0], 0))
		{
			return false;
		}

		const FSkeletalMeshModel* ImportedModel = InSkelMesh->GetImportedModel();
		const int32 LODCount = FMath::Min(FMath::Min3(ImportedModel->LODModels.Num(), InDnaMap.ImportVtxToDNAMeshIndex.Num(), int32(InDna.GetLODCount())),
			InHeadMeshIndexPerLOD.Num());
		for (int32 LODIndex = 1; LODIndex < LODCount; ++LODIndex)
		{
			// The body weight transfer leaves a LOD without a head mesh unchanged in the DNA, so the mesh keeps its weights too.
			const int32 HeadMeshIndex = InHeadMeshIndexPerLOD[LODIndex];
			if (HeadMeshIndex == INDEX_NONE)
			{
				continue;
			}

			if (!TryWriteSkinWeightsFromDna(InSkelMesh, InDnaMap, InDna, HeadMeshIndex, LODIndex))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "LOD %d of '%ls' keeps its previous head skin weights.", LODIndex, *InSkelMesh->GetName());
			}
		}
		return true;
	}

	bool TransferCombinedBodySkinWeightsToFace(const FIdentityModels& InIdentityModels, TNotNull<USkeletalMesh*> InCombinedHeadBodyMesh,
		TSharedRef<IDNAReader> InCombinedArchetypeDna, const FFaceState& InFaceState, TNotNull<USkeletalMesh*> InFaceMesh, TSharedRef<FDNAToSkelMeshMap> InFaceDnaMap)
	{
		if (!InIdentityModels.Face.IsValid() || !InIdentityModels.FaceArchetypeDna.IsValid())
		{
			return false;
		}

		// The face state's DNA shares the archetype's mesh layout, so these indices serve both the read and the write.
		const TArray<int32> HeadMeshIndexPerLOD = InIdentityModels.Face->GetHeadMeshIndicesForSkinWeightUpdate(InIdentityModels.FaceArchetypeDna->Unwrap());
		TArray<TPair<int32, TArray<FFloatTriplet>>> CombinedWeights;
		if (!BuildCombinedSkinWeightsFromMesh(InCombinedHeadBodyMesh, InCombinedArchetypeDna.Get(), *InIdentityModels.FaceArchetypeDna,
			HeadMeshIndexPerLOD, CombinedWeights))
		{
			return false;
		}

		// The transfer blends archetype face weights towards the selected body inside the neck mask.
		TSharedRef<IDNAReader> FaceDna = InFaceState.StateToDna(InIdentityModels.FaceArchetypeDna->Unwrap());
		TSharedPtr<IDNAReader> WeightedFaceDna = InIdentityModels.Face->UpdateFaceSkinWeightsFromBodyAndVertexNormals(CombinedWeights, FaceDna->Unwrap(), InFaceState);
		if (!WeightedFaceDna.IsValid())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to update face skin weights from combined mesh '%ls'", *InCombinedHeadBodyMesh->GetPathName());
			return false;
		}

		// Skin weights only: positions and neck bind pose already come from reproduction and bind-pose sync.
		InFaceDnaMap->MapJoints(WeightedFaceDna.Get());
		if (!TryWriteHeadSkinWeightsFromDnaForAllLODs(InFaceMesh, *InFaceDnaMap, *WeightedFaceDna, HeadMeshIndexPerLOD))
		{
			return false;
		}

		// No update flags: sync the edited LOD model to the mesh description and rebuild, without replacing DNA or positions.
		TSharedRef<FDNAToSkelMeshMap> FaceDnaMapRef = InFaceDnaMap;
		FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(WeightedFaceDna.ToSharedRef(), FMetaHumanSkeletalMeshUtils::EUpdateFlags::None,
			FaceDnaMapRef, InFaceState.GetModelOrientation(), InFaceMesh);
		*InFaceDnaMap = *FaceDnaMapRef;
		return true;
	}

	TSharedPtr<IDNAReader> UpdateFaceDnaSkinWeightsFromCombinedMesh(const FIdentityModels& InIdentityModels, TNotNull<USkeletalMesh*> InCombinedHeadBodyMesh,
		TSharedRef<IDNAReader> InCombinedArchetypeDna, const FFaceState& InFaceState, TSharedRef<IDNAReader> InFaceDna)
	{
		if (!InIdentityModels.Face.IsValid())
		{
			return nullptr;
		}

		// The face DNA itself sets the head prefix and LOD layout the combined weights are read for.
		TArray<TPair<int32, TArray<FFloatTriplet>>> CombinedWeights;
		if (!BuildCombinedSkinWeightsFromMesh(InCombinedHeadBodyMesh, InCombinedArchetypeDna.Get(), InFaceDna.Get(),
			InIdentityModels.Face->GetHeadMeshIndicesForSkinWeightUpdate(InFaceDna->Unwrap()), CombinedWeights))
		{
			return nullptr;
		}

		// Weights only: the face DNA's normals are indexed per layout, and its neutral need not be the face state's (an autorig
		// refits it), so the state's per-vertex normals must not replace them.
		TSharedPtr<IDNAReader> WeightedFaceDna = InIdentityModels.Face->UpdateFaceSkinWeightsFromBody(CombinedWeights, InFaceDna->Unwrap());
		if (!WeightedFaceDna.IsValid())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to update face DNA skin weights from combined mesh '%ls'", *InCombinedHeadBodyMesh->GetPathName());
		}
		return WeightedFaceDna;
	}

	FNeckAdaptInputs SnapshotNeckAdaptInputs(USkeletalMesh* InCombinedHeadBodyMesh, TSharedRef<IDNAReader> InCombinedArchetypeDna,
		EMetaHumanCharacterOrientation InOrientation, const IDNAReader* InFaceDna)
	{
		FNeckAdaptInputs Result;

		check(InCombinedHeadBodyMesh);
		if (!InFaceDna)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to snapshot neck-adapt inputs: face DNA is required to validate the head target prefix.");
			return Result;
		}

		// A merged mesh may lack a LOD0 description. Return empty inputs instead of reading null.
		
		FMeshDescription* MeshDescription = InCombinedHeadBodyMesh->GetMeshDescription(0);
		if (!MeshDescription)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "Unable to snapshot neck-adapt inputs: combined mesh '%ls' has no LOD0 mesh description.", *InCombinedHeadBodyMesh->GetName());
			return Result;
		}

		// Combined meshes store their head prefix in face-DNA vertex order, so targets are copied in mesh ordinal order.
		const int32 CombinedVertexCount = MeshDescription->Vertices().Num();
		const uint32 FaceVertexCount = InFaceDna->GetMeshCount() > 0 ? InFaceDna->GetVertexPositionCount(0) : 0;
		if (FaceVertexCount == 0 || FaceVertexCount > uint32(CombinedVertexCount))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Unable to snapshot neck-adapt inputs for '%ls': the combined mesh has %d vertices but must contain the entire nonempty face DNA head prefix (%u vertices).",
				*InCombinedHeadBodyMesh->GetPathName(), CombinedVertexCount, FaceVertexCount);
			return Result;
		}

		// The snapshot owns its copied vertices, so later mesh mutation cannot change the inputs used by AdaptNeckState.
		FSkeletalMeshConstAttributes Attributes(*MeshDescription);
		TVertexAttributesConstRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();

		Result.CombinedVertices.Reserve(VertexPositions.GetNumElements());
		Algo::Transform(MeshDescription->Vertices().GetElementIDs(),
			Result.CombinedVertices,
			[&VertexPositions, InOrientation](const FVertexID& VertexID)
			{
				FVector3f V = VertexPositions[VertexID];
				if (InOrientation == EMetaHumanCharacterOrientation::Y_UP)
				{
					return FVector3f(V.X, V.Z, V.Y);
				}
				// Flip Y to match the internal titan right-hand Z-up representation.
				V.Y = -V.Y;
				return V;
			});

		for (const FVector3f& Vertex : Result.CombinedVertices)
		{
			if (!FMath::IsFinite(Vertex.X) || !FMath::IsFinite(Vertex.Y) || !FMath::IsFinite(Vertex.Z))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Unable to snapshot neck-adapt inputs for '%ls': the combined mesh contains a nonfinite position.",
					*InCombinedHeadBodyMesh->GetPathName());
				return FNeckAdaptInputs();
			}
		}
		TArray<FTransform> RawBonePose = InCombinedHeadBodyMesh->GetRefSkeleton().GetRawRefBonePose();

		// TSharedRef::Get returns a reference; the mapping APIs need its address.
		FDNAToSkelMeshMap CombinedBodyDNAMapping;
		CombinedBodyDNAMapping.InitBaseMesh(&InCombinedArchetypeDna.Get(), InCombinedHeadBodyMesh);
		CombinedBodyDNAMapping.MapJoints(&InCombinedArchetypeDna.Get());

		// Component-space transforms of the current ref pose.
		TArray<FTransform> ComponentTransforms;
		FAnimationRuntime::FillUpComponentSpaceTransforms(InCombinedHeadBodyMesh->GetRefSkeleton(), RawBonePose, ComponentTransforms);

		{
			// Map UE skeleton bones to DNA joints.
			TArray<FTransform> FilteredComponentTransforms;
			FilteredComponentTransforms.Reserve(ComponentTransforms.Num());
			for (int32 JointIndex = 0; JointIndex < InCombinedArchetypeDna->GetJointCount(); ++JointIndex)
			{
				const int32 BoneIndex = CombinedBodyDNAMapping.GetUEBoneIndex(JointIndex);
				if (!ComponentTransforms.IsValidIndex(BoneIndex))
				{
					// Titan reads its expected joint count from a pointer, so never compact away a missing joint.
					UE_LOGF(LogMetaHumanTechEditTools, Error,
						"Unable to snapshot neck-adapt inputs for '%ls': DNA joint %d (%ls) has no valid mesh bone.",
						*InCombinedHeadBodyMesh->GetPathName(), JointIndex, *InCombinedArchetypeDna->GetJointName(JointIndex));
					return FNeckAdaptInputs();
				}
				FilteredComponentTransforms.Add(ComponentTransforms[BoneIndex]);
			}
			Swap(ComponentTransforms, FilteredComponentTransforms);
		}

		Result.BodyJoints.Reserve(ComponentTransforms.Num());
		Algo::Transform(ComponentTransforms, Result.BodyJoints, [InOrientation](FTransform CompTransform)
			{
				if (InOrientation == EMetaHumanCharacterOrientation::Y_UP)
				{
					// Change basis on both sides for UE row-vector transforms. Translation becomes (X, Z, Y),
					// matching the inverse of FState::GetVertex; Titan currently consumes only that translation.
					FMatrix44f SwapYZ = FMatrix44f::Identity;
					SwapYZ.M[1][1] = 0.0f;
					SwapYZ.M[2][2] = 0.0f;
					SwapYZ.M[1][2] = 1.0f;
					SwapYZ.M[2][1] = 1.0f;
					return SwapYZ * FMatrix44f(CompTransform.ToMatrixWithScale()) * SwapYZ;
				}
				// Preserve the existing Z-up joint conversion.
				FQuat Rot(FRotator(0.f, 180.f, 0.f));
				CompTransform.SetLocation(Rot.RotateVector(CompTransform.GetLocation()));
				CompTransform.ConcatenateRotation(Rot);
				CompTransform.NormalizeRotation();
				return FMatrix44f(CompTransform.ToMatrixWithScale());
			});

		return Result;
	}

	TSharedRef<FFaceState> AdaptNeckState(const FFaceState& InFaceState, const FNeckAdaptInputs& InInputs)
	{
		// Use copied mesh inputs so adaptation changes only the new face state.
		TSharedRef<FFaceState> AdaptNeckStateRef = MakeShared<FFaceState>(InFaceState);
		if (InInputs.BodyJoints.IsEmpty() || InInputs.CombinedVertices.IsEmpty())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Skipping neck adaptation: the validated mesh/joint snapshot is empty.");
			return AdaptNeckStateRef;
		}

		FMetaHumanCharacterIdentity::FSettings AdaptNeckSettings = AdaptNeckStateRef->GetSettings();
		AdaptNeckSettings.SetCompatibilityEvaluation(true);
		AdaptNeckSettings.LockBodyFaceState(false);

		AdaptNeckStateRef->SetSettings(AdaptNeckSettings);
		AdaptNeckStateRef->SetBodyJointsAndBodyFaceVertices(InInputs.BodyJoints, InInputs.CombinedVertices);
		AdaptNeckStateRef->AdaptNeck();

		return AdaptNeckStateRef;
	}

	// ------------------------------------------------------------------------
	// Apply DNA to mesh
	// ------------------------------------------------------------------------
	void ApplyDnaToFaceMeshJointsOnly(USkeletalMesh* InFaceMesh, TSharedPtr<FDNAToSkelMeshMap> InFaceDnaMap, TSharedRef<IDNAReader> InMergedDna)
	{
		const FMetaHumanSkeletalMeshUtils::EUpdateFlags SkelMeshUpdateFlags =
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::Joints |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::DNA |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::SkinWeights;

		TSharedRef<FDNAToSkelMeshMap> FaceDnaMapRef = InFaceDnaMap.ToSharedRef();
		FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(InMergedDna, SkelMeshUpdateFlags, FaceDnaMapRef, EMetaHumanCharacterOrientation::Y_UP, InFaceMesh);
		*InFaceDnaMap = *FaceDnaMapRef;
	}

	bool UpdateBodyMeshFromDnaInPlace(USkeletalMesh* InBodyMesh, TSharedPtr<FDNAToSkelMeshMap> InBodyDnaMap, TSharedRef<IDNAReader> InBodyDNAReader)
	{
		// Check every joint of a compatible body DNA resolves by name in the target body SKM
		{
			const FReferenceSkeleton& RefSkeleton = InBodyMesh->GetRefSkeleton();
			const uint16 JointCount = InBodyDNAReader->GetJointCount();
			uint16 ResolvedJointCount = 0;
			for (uint16 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
			{
				if (RefSkeleton.FindBoneIndex(FName(*InBodyDNAReader->GetJointName(JointIndex))) != INDEX_NONE)
				{
					++ResolvedJointCount;
				}
			}
			if (ResolvedJointCount != JointCount)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"Joint count mismatch: %d DNA joints but only %d resolve in '%ls'; rejecting the in-place body update.",
					JointCount, ResolvedJointCount, *InBodyMesh->GetName());
				return false;
			}
		}

		// Check the DNA map size is in range of the DNA reader  
		{
			const int32 MappedLodCount = InBodyDnaMap->ImportDNAVtxToUEVtxIndex.Num();
			if (InBodyDNAReader->GetLODCount() != MappedLodCount)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"DNA LOD count mismatch: %d vs mapped %d; rejecting the in-place body update.",
					InBodyDNAReader->GetLODCount(), MappedLodCount);
				return false;
			}
			for (int32 LodIndex = 0; LodIndex < MappedLodCount; ++LodIndex)
			{
				const TArray<TArray<int32>>& MappedMeshes = InBodyDnaMap->ImportDNAVtxToUEVtxIndex[LodIndex];
				if (InBodyDNAReader->GetMeshCount() != MappedMeshes.Num())
				{
					UE_LOGF(LogMetaHumanTechEditTools, Warning,
						"DNA mesh count mismatch: %d vs mapped %d; rejecting the in-place body update.",
						InBodyDNAReader->GetMeshCount(), MappedMeshes.Num());
					return false;
				}
				for (int32 MeshIndex = 0; MeshIndex < MappedMeshes.Num(); ++MeshIndex)
				{
					if (!MappedMeshes[MeshIndex].IsEmpty()
						&& static_cast<int32>(InBodyDNAReader->GetVertexPositionCount(static_cast<uint16>(MeshIndex))) != MappedMeshes[MeshIndex].Num())
					{
						UE_LOGF(LogMetaHumanTechEditTools, Warning,
							"DNA vertex count mismatch on mesh %d: %u vs mapped %d; rejecting the in-place body update.",
							MeshIndex, InBodyDNAReader->GetVertexPositionCount(static_cast<uint16>(MeshIndex)), MappedMeshes[MeshIndex].Num());
						return false;
					}
				}
			}
		}

		constexpr FMetaHumanSkeletalMeshUtils::EUpdateFlags UpdateFlags =
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::BaseMesh |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::Joints |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::SkinWeights |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::DNA;

		TSharedRef<FDNAToSkelMeshMap> BodyDnaMapRef = InBodyDnaMap.ToSharedRef();
		FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(InBodyDNAReader, UpdateFlags, BodyDnaMapRef, EMetaHumanCharacterOrientation::Y_UP, InBodyMesh);
		*InBodyDnaMap = *BodyDnaMapRef;
		return true;
	}

	// Update a non-fixed body mesh from DNA for a build. Delegated failures are not reported, so partial mesh or map mutation may remain.
	void UpdateBodyMeshFromDnaForBuild(USkeletalMesh* InBodyMesh, TSharedPtr<FDNAToSkelMeshMap> InBodyDnaMap, TSharedRef<IDNAReader> InBodyDNAReader, const FBodyState& InBodyState)
	{
		const FMetaHumanSkeletalMeshUtils::EUpdateFlags UpdateFlags =
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::BaseMesh |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::Joints |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::SkinWeights |
			FMetaHumanSkeletalMeshUtils::EUpdateFlags::DNA;

		TSharedRef<FDNAToSkelMeshMap> BodyDnaMapRef = InBodyDnaMap.ToSharedRef();
		FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(InBodyDNAReader, UpdateFlags, BodyDnaMapRef, EMetaHumanCharacterOrientation::Y_UP, InBodyMesh);
		*InBodyDnaMap = *BodyDnaMapRef;

		// Update the vertex normals from the state.
		const FMetaHumanRigEvaluatedState BodyVerticesAndVertexNormals = InBodyState.GetVerticesAndVertexNormals();
		FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(InBodyMesh, BodyVerticesAndVertexNormals, InBodyState, *InBodyDnaMap, ELodUpdateOption::All, EVertexPositionsAndNormals::NormalsOnly);
		USkelMeshDNAUtils::RebuildRenderData(InBodyMesh);
		FMetaHumanSkeletalMeshUtils::UpdateMeshDescriptionFromLODModel(InBodyMesh);
	}

	// ------------------------------------------------------------------------
	// Conform iteration writes and debug bones
	// ------------------------------------------------------------------------
	bool UpdateMeshesFromConformIteration(
		USkeletalMesh* InFaceMesh, 
		USkeletalMesh* InBodyMesh, 
		TSharedPtr<FDNAToSkelMeshMap> InFaceDnaMap, 
		TSharedPtr<FDNAToSkelMeshMap> InBodyDnaMap, 
		const FFaceState& InFaceState, 
		const FBodyState& InBodyState, 
		const FMetaHumanRigEvaluatedState& InBodyVerticesAndNormals, 
		const FMetaHumanRigEvaluatedState& InFaceVerticesAndNormals, 
		const TArray<FVector3f>& InJointPositions, 
		const TArray<FRotator3f>& InJointRotations, 
		TSharedRef<IDNAReader> InArchetypeBodyDna, 
		TArray<FTransform>& OutDebugBoneTransforms)
	{
		// Reset on entry so a caller reading the out-array after a false return finds it empty. Both body and face reproduction below use LOD0Only regardless of other reproduction options,
		OutDebugBoneTransforms.Reset();

		TArray<FTransform> JointComponentTransforms = FMetaHumanSkeletalMeshUtils::GetUECoordinateComponentTransforms(
			InBodyMesh,
			InArchetypeBodyDna,
			InJointPositions,
			InJointRotations,
			InBodyDnaMap.Get(),
			EMetaHumanCharacterOrientation::Y_UP);

		OutDebugBoneTransforms = JointComponentTransforms;

		FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
			InBodyMesh,
			InBodyVerticesAndNormals,
			InBodyState,
			*InBodyDnaMap,
			ELodUpdateOption::LOD0Only,
			EVertexPositionsAndNormals::Both);

		const bool bRebuildTangents = true;
		USkelMeshDNAUtils::RebuildRenderData_VertexPosition(InBodyMesh, bRebuildTangents);

		FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
			InFaceMesh,
			InFaceVerticesAndNormals,
			InFaceState,
			*InFaceDnaMap,
			ELodUpdateOption::LOD0Only,
			EVertexPositionsAndNormals::Both);

		USkelMeshDNAUtils::RebuildRenderData_VertexPosition(InFaceMesh, bRebuildTangents);

		return true;
	}

	void GetDebugBoneTransforms(USkeletalMesh* InBodyMesh, TSharedPtr<FDNAToSkelMeshMap> InBodyDnaMap, const FBodyState& InBodyState, TSharedRef<IDNAReader> InArchetypeBodyDna, TArray<FTransform>& OutDebugBoneTransforms)
	{
		// Reset on entry so the skip path below does not hand back stale caller data.
		OutDebugBoneTransforms.Reset();

		{
			// Refresh the joint mapping explicitly because the shared map is mutable here.
			InBodyDnaMap->MapJoints(&InArchetypeBodyDna.Get());

			TArray<FVector3f> JointTranslations;
			TArray<FRotator3f> JointRotations;
			InBodyState.GetNeutralJointTransforms(InBodyState.CopyComponentPose(), JointTranslations, JointRotations);
			OutDebugBoneTransforms = FMetaHumanSkeletalMeshUtils::GetUECoordinateComponentTransforms(
				InBodyMesh,
				InArchetypeBodyDna,
				JointTranslations,
				JointRotations,
				InBodyDnaMap.Get(),
				EMetaHumanCharacterOrientation::Y_UP);
		}
	}

	// ------------------------------------------------------------------------
	// Physics
	// ------------------------------------------------------------------------
	void UpdatePhysicsAssetFromBodyState(TNotNull<UPhysicsAsset*> InPhysicsAsset, const FBodyState& InBodyState)
	{
		for (TObjectPtr<USkeletalBodySetup> BodySetup : InPhysicsAsset->SkeletalBodySetups)
		{
			TArray<PhysicsBodyVolume> PhysicsBodyVolumes = InBodyState.GetPhysicsBodyVolumes(BodySetup->BoneName);
			if (!PhysicsBodyVolumes.IsEmpty())
			{
				// Include body-volume edits in the same transaction as constraint updates.
				BodySetup->Modify();
			}

			for (int32 PhysicsBodyIndex = 0; PhysicsBodyIndex < PhysicsBodyVolumes.Num(); PhysicsBodyIndex++)
			{
				if (PhysicsBodyIndex < BodySetup->AggGeom.SphylElems.Num())
				{
					FKSphylElem& SphylElem = BodySetup->AggGeom.SphylElems[PhysicsBodyIndex];
					FTransform BodyTransform = SphylElem.GetTransform();
					BodyTransform.SetTranslation(PhysicsBodyVolumes[PhysicsBodyIndex].Center);
					SphylElem.SetTransform(BodyTransform);

					FVector BoxExtentsVector = PhysicsBodyVolumes[PhysicsBodyIndex].Extent;

					FVector AxisZ = BodyTransform.GetRotation().GetAxisZ().GetAbs();
					if (AxisZ.Z > AxisZ.Y && AxisZ.Z > AxisZ.X)
					{
						SphylElem.Radius = FMath::Max(FMath::Abs(BoxExtentsVector[0]), FMath::Abs(BoxExtentsVector[1])) * 0.5;
						SphylElem.Length = FMath::Max(FMath::Abs(BoxExtentsVector[2]) - (2 * SphylElem.Radius), 0);
					}
					else if (AxisZ.Y > AxisZ.X && AxisZ.Y > AxisZ.Z)
					{
						SphylElem.Radius = FMath::Max(FMath::Abs(BoxExtentsVector[0]), FMath::Abs(BoxExtentsVector[2])) * 0.5;
						SphylElem.Length = FMath::Max(FMath::Abs(BoxExtentsVector[1]) - (2 * SphylElem.Radius), 0);
					}
					else
					{
						SphylElem.Radius = FMath::Max(FMath::Abs(BoxExtentsVector[1]), FMath::Abs(BoxExtentsVector[2])) * 0.5;
						SphylElem.Length = FMath::Max(FMath::Abs(BoxExtentsVector[0]) - (2 * SphylElem.Radius), 0);
					}
				}
				// Volumes fill sphyls before boxes. Subtract the sphyl count to start at the first box.
				else if (const int32 BoxIndex = PhysicsBodyIndex - BodySetup->AggGeom.SphylElems.Num(); BoxIndex < BodySetup->AggGeom.BoxElems.Num())
				{
					FKBoxElem& BoxElem = BodySetup->AggGeom.BoxElems[BoxIndex];
					// Change only position so the authored rotation is preserved.
					FTransform BodyTransform = BoxElem.GetTransform();
					BodyTransform.SetTranslation(PhysicsBodyVolumes[PhysicsBodyIndex].Center);
					BoxElem.SetTransform(BodyTransform);

					// Titan Extent and FKBoxElem both use full sizes, not half-extents.
					BoxElem.X = PhysicsBodyVolumes[PhysicsBodyIndex].Extent.X;
					BoxElem.Y = PhysicsBodyVolumes[PhysicsBodyIndex].Extent.Y;
					BoxElem.Z = PhysicsBodyVolumes[PhysicsBodyIndex].Extent.Z;
				}
				else
				{
					UE_LOGF(LogMetaHumanTechEditTools, Warning, "Physics volume %d for bone '%ls' has no sphyl/box element to receive it and was skipped.",
						PhysicsBodyIndex, *BodySetup->BoneName.ToString());
				}
			}
		}

		for (UPhysicsConstraintTemplate* ConstraintSetup : InPhysicsAsset->ConstraintSetup)
		{
			bool bIsUserConstraint = (ConstraintSetup->DefaultInstance.JointName == TEXT("UserConstraint")) || (ConstraintSetup->DefaultInstance.JointName == TEXT("UserConstraint_0"));
			if (!bIsUserConstraint)
			{
				ConstraintSetup->Modify();
				ConstraintSetup->DefaultInstance.SnapTransformsToDefault(EConstraintTransformComponentFlags::AllPosition, InPhysicsAsset);
			}
		}
	}

	// ------------------------------------------------------------------------
	// Combined mesh. This function delegates to the asset-creating merge path; callers handle measurement user data.
	// ------------------------------------------------------------------------
	USkeletalMesh* CreateCombinedFaceAndBodyMesh(USkeletalMesh* InFaceMesh, USkeletalMesh* InBodyMesh, const FString& InAssetPathAndName)
	{
		return FMetaHumanCharacterMeshMerge::MergeHeadAndBody_CreateAsset(InFaceMesh, InBodyMesh, InAssetPathAndName);
	}

	// ------------------------------------------------------------------------
	// Template-mesh conforming extraction. Non-editor builds skip editor-only extraction and return Success with empty outputs.
	// Archetype DNA readers travel on the identity models.
	// ------------------------------------------------------------------------
	EImportErrorCode GetDataForConforming(const FIdentityModels& InIdentityModels, const UMetaHumanSkeletalMeshEditTool::FConformTemplateMeshes& InTemplateMeshes, const UMetaHumanSkeletalMeshEditTool::FImportFromTemplateParams& InImportParams, TMap<FName, TArray<FVector3f>>& OutVertices)
	{
		// Publish results only on success so failures leave the output empty.
		OutVertices.Empty();

		UObject* InTemplateMesh = InTemplateMeshes.TemplateMesh;
#if WITH_EDITOR
		const int32 Template2MHLODIndex = 0;

		TSharedPtr<IDNAReader> ArchetypeDnaReader = InIdentityModels.FaceArchetypeDna;   
		if (!ArchetypeDnaReader)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get archetype DNA reader");
			return EImportErrorCode::GeneralError;
		}

		if (!InIdentityModels.Face)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get data for conforming: the identity models carry no face model");
			return EImportErrorCode::GeneralError;
		}

		// Mesh indices come from the config: a character carrying only head/teeth/eyes does not match the
		// standard MetaHuman layout.
		using namespace UE::MetaHuman::Private;
		const TMap<FName, int32>& PartMeshIndices = InIdentityModels.HeadFitPartMeshIndices;

		const int32* HeadMeshIndexPtr = PartMeshIndices.Find(HeadFitPartNames::Head);
		if (!HeadMeshIndexPtr)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get data for conforming: the archetype has no head mesh");
			return EImportErrorCode::NoHeadMeshPresent;
		}
		const int32 HeadMeshIndex = *HeadMeshIndexPtr;

		TMap<FName, TArray<FVector3f>> Result;

		// Head first, then whichever declared parts the caller asked to fit.
		TArray<int32> MeshIndices{ HeadMeshIndex };
		TArray<FName> MeshPartNames{ HeadFitPartNames::Head };
		for (const FName PartName : InImportParams.PartsToFit)
		{
			if (PartName == HeadFitPartNames::Head)
			{
				// Already first in the list.
				continue;
			}

			if (const int32* MeshIndex = PartMeshIndices.Find(PartName))
			{
				MeshIndices.Add(*MeshIndex);
				MeshPartNames.Add(PartName);
			}
		}

		if (USkeletalMesh* TemplateSkeletalMesh = Cast<USkeletalMesh>(InTemplateMesh))
		{
			// Own the allocated map locally; it is needed only during extraction.
			
			if (const TUniquePtr<FDNAToSkelMeshMap> DNAToSkelMeshMap{ USkelMeshDNAUtils::CreateMapForUpdatingNeutralMesh(ArchetypeDnaReader.Get(), TemplateSkeletalMesh) })
			{
				for (int32 Mesh = 0; Mesh < MeshIndices.Num(); ++Mesh)
				{
					TArray<FVector3f> CurVertices;
					if (InImportParams.bMatchVerticesByUVs)
					{
						if (!FMetaHumanSkeletalMeshUtils::GetUVCorrespondingSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), ArchetypeDnaReader, MeshIndices[Mesh], CurVertices))
						{
							return EImportErrorCode::InvalidInputData;
						}
					}
					else
					{
						if (!FMetaHumanSkeletalMeshUtils::GetSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), MeshIndices[Mesh], CurVertices))
						{
							return EImportErrorCode::InvalidInputData;
						}
					}

					Result.Add(MeshPartNames[Mesh], MoveTemp(CurVertices));
				}
			}
			else
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to create DNA to skel mesh map");
				return EImportErrorCode::GeneralError;
			}
		}
		else if (UStaticMesh* TemplateStaticMesh = Cast<UStaticMesh>(InTemplateMesh))
		{
			auto GetStaticMeshVertices = [&](UStaticMesh* InStaticMesh, int32 InDNAMeshIndex, int32 InExpectedNumVertices, TArray<FVector3f>& OutStaticMeshVertices) -> bool
			{
				if (InImportParams.bMatchVerticesByUVs)
				{
					return FMetaHumanSkeletalMeshUtils::GetUVCorrespondingStaticMeshVertices(InStaticMesh, Template2MHLODIndex, ArchetypeDnaReader, InDNAMeshIndex, OutStaticMeshVertices);
				}

				if (GetNumberOfVertices(InStaticMesh, Template2MHLODIndex) != InExpectedNumVertices)
				{
					return false;
				}

				return FMetaHumanSkeletalMeshUtils::GetStaticMeshVertices(InStaticMesh, Template2MHLODIndex, OutStaticMeshVertices);
			};
			
			const int32 NumHeadMeshVertices = StateOps::GetNumFaceLOD0MeshVertices(InIdentityModels, HeadFitPartNames::Head);

			TArray<FVector3f> CurVertices;
			if (GetStaticMeshVertices(TemplateStaticMesh, HeadMeshIndex, NumHeadMeshVertices, CurVertices))
			{
				Result.Add(HeadFitPartNames::Head, CurVertices);
			}
			else
			{
				return EImportErrorCode::InvalidHeadMesh;
			}

			// Driven off the supplied templates, not PartsToFit, which gates the skeletal branch above only.
			// A template for a part this character does not declare is skipped.
			for (const TPair<FName, UObject*>& PartTemplate : InTemplateMeshes.PartMeshes)
			{
				if (PartTemplate.Key == HeadFitPartNames::Head || !PartTemplate.Value)
				{
					continue;
				}

				const int32* PartMeshIndexPtr = PartMeshIndices.Find(PartTemplate.Key);
				if (!PartMeshIndexPtr)
				{
					// Nothing to fit this template against. Silent: a UI built from the declared parts cannot
					// offer the slot.
					continue;
				}

				UStaticMesh* PartStaticMesh = Cast<UStaticMesh>(PartTemplate.Value);
				if (!PartStaticMesh)
				{
					// Refused rather than skipped: returning Success with the part missing hides a bad selection.
					UE_LOGF(LogMetaHumanTechEditTools, Error,
						"The '%ls' template mesh must be a static mesh when the head template is a static mesh", *PartTemplate.Key.ToString());
					return EImportErrorCode::InvalidPartMesh;
				}

				const int32 NumPartVertices = StateOps::GetNumFaceLOD0MeshVertices(InIdentityModels, PartTemplate.Key);
				if (!GetStaticMeshVertices(PartStaticMesh, *PartMeshIndexPtr, NumPartVertices, CurVertices))
				{
					UE_LOGF(LogMetaHumanTechEditTools, Error,
						"The '%ls' template mesh is not consistent with this character's topology", *PartTemplate.Key.ToString());
					return EImportErrorCode::InvalidPartMesh;
				}

				Result.Add(PartTemplate.Key, CurVertices);
			}
		}
		else
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get data for conforming as Template Mesh is invalid");
			return EImportErrorCode::InvalidInputData;
		}

		OutVertices = MoveTemp(Result);
#endif
		return EImportErrorCode::Success;
	}

	EImportErrorCode GetMeshForBodyConformingFromMeshes(const FIdentityModels& InIdentityModels, UObject* InBodyTemplateMesh, UObject* InHeadTemplateMesh, bool bInMatchVerticesByUVs, TArray<FVector3f>& OutVertices)
	{
		OutVertices.Empty();
#if WITH_EDITOR
		if (!IsValid(InBodyTemplateMesh))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Metahuman character or body template not provided.");
			return EImportErrorCode::GeneralError;
		}
		TSharedPtr<IDNAReader> BodyDnaReader = InIdentityModels.BodyArchetypeDna;
		TSharedPtr<IDNAReader> CombinedDnaReader = InIdentityModels.CombinedArchetypeDna;
		if (!BodyDnaReader || !CombinedDnaReader)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get archetype DNA reader");
			return EImportErrorCode::GeneralError;
		}
		const int32 Template2MHLODIndex = 0;
		const int32 DNAArchetypeMeshIndex = 0;
		const int32 NumBodyMeshVertices = BodyDnaReader->GetVertexPositionCount(0);
		const int32 NumCombinedBodyMeshVertices = CombinedDnaReader->GetVertexPositionCount(0);

		if (USkeletalMesh* TemplateSkeletalMesh = Cast<USkeletalMesh>(InBodyTemplateMesh))
		{
			// Own the allocated map locally; it is needed only during extraction.
			
			if (const TUniquePtr<FDNAToSkelMeshMap> DNAToSkelMeshMap{ USkelMeshDNAUtils::CreateMapForUpdatingNeutralMesh(BodyDnaReader.Get(), TemplateSkeletalMesh) })
			{
				if (bInMatchVerticesByUVs)
				{
					if (!FMetaHumanSkeletalMeshUtils::GetUVCorrespondingSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), BodyDnaReader, DNAArchetypeMeshIndex, OutVertices))
					{
						OutVertices.Empty();
						return EImportErrorCode::InvalidInputData;
					}
				}
				else
				{
					if (!FMetaHumanSkeletalMeshUtils::GetSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), DNAArchetypeMeshIndex, OutVertices))
					{
						OutVertices.Empty();
						return EImportErrorCode::InvalidInputData;
					}
				}
			}
			else
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to create DNA to skel mesh map");
				return EImportErrorCode::GeneralError;
			}
		}
		else if (UStaticMesh* TemplateStaticMesh = Cast<UStaticMesh>(InBodyTemplateMesh))
		{
			TArray<FVector3f> CurVertices;
			if (bInMatchVerticesByUVs)
			{
				if (FMetaHumanSkeletalMeshUtils::GetUVCorrespondingStaticMeshVertices(TemplateStaticMesh, Template2MHLODIndex, BodyDnaReader, DNAArchetypeMeshIndex, CurVertices))
				{
					OutVertices = CurVertices;
				}
				else
				{
					return EImportErrorCode::InvalidInputData;
				}
			}
			else
			{
				int32 NumMeshVertices = GetNumberOfVertices(TemplateStaticMesh, Template2MHLODIndex);
				if (NumMeshVertices != NumBodyMeshVertices && NumMeshVertices != NumCombinedBodyMeshVertices)
				{
					return EImportErrorCode::InvalidInputData;
				}

				if (FMetaHumanSkeletalMeshUtils::GetStaticMeshVertices(TemplateStaticMesh, Template2MHLODIndex, CurVertices))
				{
					OutVertices = CurVertices;
				}
				else
				{
					return EImportErrorCode::InvalidInputData;
				}
			}
		}
		else
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get data for conforming as Template Mesh is invalid");
			return EImportErrorCode::InvalidInputData;
		}

		if (InHeadTemplateMesh)
		{
			TArray<FVector3f> HeadVertices;
			const EImportErrorCode HeadStatus = GetHeadVerticesForBodyConformingFromMesh(
				InIdentityModels, InHeadTemplateMesh, bInMatchVerticesByUVs, HeadVertices);
			if (HeadStatus != EImportErrorCode::Success)
			{
				OutVertices.Empty();
				return HeadStatus;
			}

			const EImportErrorCode CombineStatus = StateOps::CombineHeadAndBodyVerticesForConforming(
				InIdentityModels, HeadVertices, OutVertices);
			if (CombineStatus != EImportErrorCode::Success)
			{
				return CombineStatus;
			}
		}
#endif
		return EImportErrorCode::Success;
	}

	EImportErrorCode GetHeadVerticesForBodyConformingFromMesh(const FIdentityModels& InIdentityModels, UObject* InHeadTemplateMesh, bool bInMatchVerticesByUVs, TArray<FVector3f>& OutHeadVertices)
	{
		OutHeadVertices.Empty();
#if WITH_EDITOR
		if (!IsValid(InHeadTemplateMesh))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Head template mesh not provided for body conforming.");
			return EImportErrorCode::InvalidHeadMesh;
		}

		TSharedPtr<IDNAReader> HeadDnaReader = InIdentityModels.FaceArchetypeDna;
		if (!HeadDnaReader)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Face archetype DNA reader missing from identity models");
			return EImportErrorCode::GeneralError;
		}

		const int32 Template2MHLODIndex = 0;
		const int32 DNAArchetypeMeshIndex = 0;
		const int32 NumHeadMeshVertices = static_cast<int32>(HeadDnaReader->GetVertexPositionCount(0));

		TArray<FVector3f> CurVertices;
		if (USkeletalMesh* TemplateSkeletalMesh = Cast<USkeletalMesh>(InHeadTemplateMesh))
		{
			if (const TUniquePtr<FDNAToSkelMeshMap> DNAToSkelMeshMap{ USkelMeshDNAUtils::CreateMapForUpdatingNeutralMesh(HeadDnaReader.Get(), TemplateSkeletalMesh) })
			{
				const bool bExtracted = bInMatchVerticesByUVs
					? FMetaHumanSkeletalMeshUtils::GetUVCorrespondingSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), HeadDnaReader, 0, CurVertices)
					: FMetaHumanSkeletalMeshUtils::GetSkeletalMeshVertices(TemplateSkeletalMesh, Template2MHLODIndex, DNAToSkelMeshMap.Get(), 0, CurVertices);
				if (!bExtracted)
				{
					return EImportErrorCode::InvalidHeadMesh;
				}
			}
			else
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to create DNA to skel mesh map");
				return EImportErrorCode::GeneralError;
			}
		}
		else if (UStaticMesh* TemplateStaticMesh = Cast<UStaticMesh>(InHeadTemplateMesh))
		{
			if (bInMatchVerticesByUVs)
			{
				if (!FMetaHumanSkeletalMeshUtils::GetUVCorrespondingStaticMeshVertices(TemplateStaticMesh, Template2MHLODIndex, HeadDnaReader, DNAArchetypeMeshIndex, CurVertices))
				{
					return EImportErrorCode::InvalidHeadMesh;
				}
			}
			else
			{
				if (GetNumberOfVertices(TemplateStaticMesh, Template2MHLODIndex) != NumHeadMeshVertices)
				{
					return EImportErrorCode::InvalidHeadMesh;
				}
				if (!FMetaHumanSkeletalMeshUtils::GetStaticMeshVertices(TemplateStaticMesh, Template2MHLODIndex, CurVertices))
				{
					return EImportErrorCode::InvalidHeadMesh;
				}
			}
		}
		else
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Failed to get data for conforming as Template Mesh is invalid");
			return EImportErrorCode::InvalidInputData;
		}

		if (CurVertices.Num() != NumHeadMeshVertices)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Head template for body conforming has %i vertices, expected %i",
				CurVertices.Num(), NumHeadMeshVertices);
			return EImportErrorCode::InvalidHeadMesh;
		}

		OutHeadVertices = MoveTemp(CurVertices);
#endif
		return EImportErrorCode::Success;
	}

	EImportErrorCode GetJointsForBodyConformingFromMesh(const FIdentityModels& InIdentityModels, USkeletalMesh* InSkelMesh, TArray<FVector3f>& OutJointWorldTranslations, TArray<FVector3f>& OutJointRotations)
	{
		OutJointRotations.Empty();
		OutJointWorldTranslations.Empty();
#if WITH_EDITOR
		if (!IsValid(InSkelMesh))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Input body skeletal mesh template not provided.");
			return EImportErrorCode::GeneralError;
		}
		TArray<int32> RLJointToUEBoneIndices;
		TSharedPtr<IDNAReader> ArchetypeDnaReader = InIdentityModels.BodyArchetypeDna;   
		if (!ArchetypeDnaReader)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "Body archetype DNA reader missing from identity models");
			return EImportErrorCode::GeneralError;
		}
		MapJoints(InSkelMesh, ArchetypeDnaReader.Get(), RLJointToUEBoneIndices);
		TArray<FVector3f> TemplateMeshComponentJointTranslations = FMetaHumanSkeletalMeshUtils::GetComponentSpaceJointTranslations(InSkelMesh);
		const TArray<FTransform>& RawBonePose = InSkelMesh->GetRefSkeleton().GetRawRefBonePose();

		const int32 NumJoints = ArchetypeDnaReader->GetJointCount();
		// Size both outputs by DNA joints, not skeleton bones, to avoid unwritten entries.
		OutJointRotations.SetNumUninitialized(NumJoints);
		OutJointWorldTranslations.SetNumUninitialized(NumJoints);
		for (int32 JointIndex = 0; JointIndex < NumJoints; JointIndex++)
		{
			const int32 BoneIndex = RLJointToUEBoneIndices[JointIndex];
			if (BoneIndex == INDEX_NONE)
			{
				FString BoneName = ArchetypeDnaReader->GetJointName(static_cast<uint16>(JointIndex));
				UE_LOGF(LogMetaHumanTechEditTools, Error, "Selected skel mesh must be consistent with MetaHuman topology. Bone: %ls not found in template mesh.", *BoneName);
				// Empty both arrays on every non-Success return so callers never receive partially written results.
				OutJointRotations.Empty();
				OutJointWorldTranslations.Empty();
				return EImportErrorCode::InvalidInputBones;
			}
			OutJointWorldTranslations[JointIndex] = TemplateMeshComponentJointTranslations[BoneIndex];
			FVector Euler = FVector::DegreesToRadians(RawBonePose[BoneIndex].GetRotation().Rotator().Euler());
			OutJointRotations[JointIndex].X = Euler.X;
			OutJointRotations[JointIndex].Y = Euler.Y;
			OutJointRotations[JointIndex].Z = Euler.Z;
		}
#endif
		return EImportErrorCode::Success;
	}
}
