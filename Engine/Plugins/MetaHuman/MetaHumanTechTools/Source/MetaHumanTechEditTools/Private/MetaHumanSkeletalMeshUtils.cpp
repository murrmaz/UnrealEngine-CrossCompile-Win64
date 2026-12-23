// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetaHumanSkeletalMeshUtils.h"

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "SkelMeshDNAUtils.h"
#include "DNA.h"
#include "DNAAsset.h"
#include "DNAAssetUserData.h"
#include "DNAUtils.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "AnimationRuntime.h"
#include "InterchangeDnaModule.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/FileHelper.h"
#include "Logging/StructuredLog.h"
#include "Engine/SkeletalMeshLODSettings.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "SkeletalMeshAttributes.h"
#include "StaticMeshEditorData.h"
#include "Async/ParallelFor.h"
#include "VectorUtil.h"

#include "MetaHumanRigEvaluatedState.h"
#include "MetaHumanCoreTechMeshUtils.h"
#include "MetaHumanTechEditToolsLog.h"
#include "MetaHumanCommonDataUtils.h"
#include "MetaHumanMeshMerge.h"

namespace UE::MetaHuman
{
	static TAutoConsoleVariable<bool> CVarRebuildMeshDescriptionAfterInterchange
	{
		TEXT("mh.TechTools.RebuildMeshDescriptionAfterInterchange"),
		true,
		TEXT("Set to true to force an update of the skeletal mesh description after it has been imported through the DNA interchange."),
		ECVF_Default
	};

	template<class IdentityState>
	static void UpdateLODModelVertexPositions(
		USkeletalMesh* InSkelMesh,
		const FMetaHumanRigEvaluatedState& InVerticesAndNormals,
		const IdentityState& InState,
		const FDNAToSkelMeshMap* InDNAToSkelMeshMap,
		ELodUpdateOption InUpdateOption,
		EVertexPositionsAndNormals InVertexUpdateOption,
		TObjectPtr<USkeletalMesh> InMergedHeadAndBody,
		const UE::MetaHuman::FMergedMeshMapping::FVertexMap* InMergedMeshVertexMap,
		bool bInUpdateMergedMeshNormals)
	{
		FSkeletalMeshModel* ImportedModel = InSkelMesh->GetImportedModel();
		// Expects vertex map to be initialized beforehand	
		int32 LODStart = 0;
		int32 LODRangeSize = 1;
		switch (InUpdateOption)
		{
		case ELodUpdateOption::LOD0Only:
			LODRangeSize = FMath::Min(1, ImportedModel->LODModels.Num());
			break;
		case ELodUpdateOption::LOD0AndLOD1Only:
			LODRangeSize = FMath::Min(2, ImportedModel->LODModels.Num());
			break;
		case ELodUpdateOption::LOD1AndHigher:
			LODStart = 1;
			LODRangeSize = ImportedModel->LODModels.Num();
			break;
		case ELodUpdateOption::All:
			LODRangeSize = ImportedModel->LODModels.Num();
			break;
		default:
			check(false);
		}


		for (int32 LODIndex = LODStart; LODIndex < LODRangeSize; LODIndex++)
		{
			if (!InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex.IsValidIndex(LODIndex)
				|| !InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex.IsValidIndex(LODIndex)
				|| !InDNAToSkelMeshMap->OverlappingVertices.IsValidIndex(LODIndex))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "DNA-to-SkelMesh map does not contain data for LOD %d; skipping update", LODIndex);
				continue;
			}

			FMeshDescription* MergedMeshDescription = nullptr;
			int32 MergedMeshLODIndexToCommit = INDEX_NONE;
			const TArray<FVertexID>* OriginalMeshToMergedMesh = nullptr;
			TVertexAttributesRef<FVector3f> MergedVertexPositions;
			TVertexInstanceAttributesRef<FVector3f> MergedInstanceNormals;

			if (InMergedHeadAndBody 
				&& InMergedMeshVertexMap
				&& InMergedMeshVertexMap->OriginalLODVertexMap.IsValidIndex(LODIndex))
			{
				const FMergedMeshMapping::FLODVertexMap& LODMap = InMergedMeshVertexMap->OriginalLODVertexMap[LODIndex];

				if (LODMap.IsValid()
					&& InMergedHeadAndBody->IsValidLODIndex(LODMap.MergedMeshLODIndex)
					&& InMergedHeadAndBody->HasMeshDescription(LODMap.MergedMeshLODIndex))
				{
					MergedMeshDescription = InMergedHeadAndBody->GetMeshDescription(LODMap.MergedMeshLODIndex);

					FSkeletalMeshAttributes Attributes(*MergedMeshDescription);
					MergedVertexPositions = Attributes.GetVertexPositions();	
					MergedInstanceNormals = Attributes.GetVertexInstanceNormals();

					OriginalMeshToMergedMesh = &LODMap.OriginalMeshToMergedMesh;
				}
			}

			FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[LODIndex];
			int32 SectionIndex = 0;
			int32 NumInvalidSourceVertexIndices = 0;
			for (FSkelMeshSection& Section : LODModel.Sections)
			{
				auto SetNormalForSoftSkinVertex = 
				[
					InVertexUpdateOption,
					bInUpdateMergedMeshNormals,
					MergedMeshDescription,
					OriginalMeshToMergedMesh,
					&MergedVertexPositions, 
					&MergedInstanceNormals,
					&NumInvalidSourceVertexIndices,
					&LODModel,
					SectionBaseVertexIndex = Section.BaseVertexIndex
				](
					const FVector3f& InPosition, 
					const FVector3f& InNormal,
					int32 InVertexIndex,
					FSoftSkinVertex& OutVertex)
				{
					if (InVertexUpdateOption == EVertexPositionsAndNormals::PositionOnly || InVertexUpdateOption == EVertexPositionsAndNormals::Both)
					{
						OutVertex.Position = InPosition;
					}

					if (InVertexUpdateOption == EVertexPositionsAndNormals::NormalsOnly || InVertexUpdateOption == EVertexPositionsAndNormals::Both)
					{
						const FVector3f TangentZVector = InNormal.GetSafeNormal();

						// Nothing rebuilds the tangents of a state-driven mesh (RebuildRenderData uploads them as they are), and
						// the vertex's previous tangents belong to its previous normal, so normal mapping would use a skewed frame.
						// Rebuild the frame around the new normal, keeping its handedness so mirrored UVs stay mirrored.
						const FVector3f PreviousTangentZ = FVector3f(OutVertex.TangentZ);
						const float BinormalSign = FVector3f::DotProduct(FVector3f::CrossProduct(PreviousTangentZ, OutVertex.TangentX), OutVertex.TangentY) < 0.0f ? -1.0f : 1.0f;

						FVector3f TangentXVector = OutVertex.TangentX - TangentZVector * FVector3f::DotProduct(OutVertex.TangentX, TangentZVector);
						if (!TangentXVector.Normalize())
						{
							FVector3f UnusedAxis;
							TangentZVector.FindBestAxisVectors(TangentXVector, UnusedAxis);
						}

						OutVertex.TangentX = TangentXVector;
						OutVertex.TangentY = FVector3f::CrossProduct(TangentZVector, TangentXVector) * BinormalSign;

						// Store the normal in TangentZ. The W component carries the basis-determinant sign, which is
						// negative here; the mesh description pass recomputes it from the actual basis.
						OutVertex.TangentZ = FVector4f(TangentZVector, /*Handedness*/-1.0f);
					}

					if (MergedMeshDescription)
					{
						const int32 SourceVertexIndex = SectionBaseVertexIndex + InVertexIndex;
						if (LODModel.GetRawPointIndices().IsValidIndex(SourceVertexIndex))
						{
							// The vertex in the original face or body mesh
							const int32 OriginalMeshVertexIndex = LODModel.GetRawPointIndices()[SourceVertexIndex];

							// OriginalMeshToMergedMesh should contain this index if it was constructed correctly
							if (OriginalMeshToMergedMesh->IsValidIndex(OriginalMeshVertexIndex))
							{
								// The vertex in the merged face and body mesh
								const int32 MergedTargetVertexIndex = (*OriginalMeshToMergedMesh)[OriginalMeshVertexIndex].GetValue();
								if (MergedTargetVertexIndex < 0 || MergedTargetVertexIndex >= MergedVertexPositions.GetNumElements())
								{
									return;
								}
								const FVertexID MergedVertexID(MergedTargetVertexIndex);

								if (InVertexUpdateOption == EVertexPositionsAndNormals::PositionOnly || InVertexUpdateOption == EVertexPositionsAndNormals::Both)
								{
									MergedVertexPositions.Set(MergedVertexID, OutVertex.Position);
								}

								if (bInUpdateMergedMeshNormals
									&& (InVertexUpdateOption == EVertexPositionsAndNormals::NormalsOnly || InVertexUpdateOption == EVertexPositionsAndNormals::Both))
								{
									const TArrayView<const FVertexInstanceID> VertexInstances = MergedMeshDescription->GetVertexVertexInstanceIDs(MergedVertexID);
									for (const FVertexInstanceID Instance : VertexInstances)
									{
										if (Instance.GetValue() < MergedInstanceNormals.GetNumElements())
										{
											MergedInstanceNormals.Set(Instance, OutVertex.TangentZ);
										}
									}
								}
							}
						}
						else 
						{
							NumInvalidSourceVertexIndices++;
						}
					}
				};

				const int32 DNAMeshIndex = InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex[LODIndex][Section.GetVertexBufferIndex()];

				const int32 NumSoftVertices = Section.GetNumVertices();
				const TArray<TArray<int32>>& OverlappingMap = InDNAToSkelMeshMap->OverlappingVertices[LODIndex][SectionIndex];
				int32 VertexBufferIndex = Section.GetVertexBufferIndex();
				const TArray<int32>& ImportVtxToDNAVtxIndex = InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex[LODIndex];
				for (int32 VertexIndex = 0; VertexIndex < NumSoftVertices; VertexIndex++)
				{
					const int32 DNAVertexIndex = ImportVtxToDNAVtxIndex[VertexBufferIndex];

					if (DNAMeshIndex >= 0 && DNAVertexIndex >= 0)
					{
						const FVector3f Position = InState.GetVertex(InVerticesAndNormals.Vertices, DNAMeshIndex, DNAVertexIndex);
						const FVector3f Normal = InState.GetVertex(InVerticesAndNormals.VertexNormals, DNAMeshIndex, DNAVertexIndex);
						SetNormalForSoftSkinVertex(Position, Normal, VertexIndex, Section.SoftVertices[VertexIndex]);

						// Check if the current vertex has overlapping vertices, and then update them as well.
						const TArray<int32>& OverlappedIndices = OverlappingMap[VertexIndex];
						for (int32 OverlappingVertexIndex : OverlappedIndices)
						{
							if (!Section.SoftVertices.IsValidIndex(OverlappingVertexIndex))
							{
								continue;
							}
							SetNormalForSoftSkinVertex(Position, Normal, OverlappingVertexIndex, Section.SoftVertices[OverlappingVertexIndex]);
						}
					}
					VertexBufferIndex++;
				}
				SectionIndex++;
			}

			if (NumInvalidSourceVertexIndices > 0)
			{
				UE_LOGFMT(LogMetaHumanTechEditTools, Error, "Failed to update merged mesh: Original mesh has {NumInvalidSourceVertexIndices} invalid raw point indices", 
					NumInvalidSourceVertexIndices);
			}
		}
	}

	static void UpdateJoints(USkeletalMesh* InSkelMesh, IDNAReader* InDNAReader, FDNAToSkelMeshMap* InDNAToSkelMeshMap, EMetaHumanCharacterOrientation InCharacterOrientation)
	{
		{	// Scoping of RefSkelModifier
			FReferenceSkeletonModifier RefSkelModifier(InSkelMesh->GetRefSkeleton(), InSkelMesh->GetSkeleton());

			TArray<FTransform> RawBonePose = InSkelMesh->GetRefSkeleton().GetRawRefBonePose();

			// calculate component space ahead of current transform
			TArray<FTransform> ComponentTransforms;
			FAnimationRuntime::FillUpComponentSpaceTransforms(InSkelMesh->GetRefSkeleton(), RawBonePose, ComponentTransforms);

			const TArray<FMeshBoneInfo>& RawBoneInfo = InSkelMesh->GetRefSkeleton().GetRawRefBoneInfo();

			// Update every DNA joint; the highest joint is not necessarily the UE root bone.
			for (uint16 JointIndex = 0; JointIndex < InDNAReader->GetJointCount(); JointIndex++)
			{
				const int32 BoneIndex = InDNAToSkelMeshMap->GetUEBoneIndex(JointIndex);
				if (!ComponentTransforms.IsValidIndex(BoneIndex) || !RawBoneInfo.IsValidIndex(BoneIndex))
				{
					continue;
				}

				FTransform DNATransform = FTransform::Identity;

				// Updating bind pose sets both translation and rotation for this joint.
				FVector Translate = InDNAReader->GetNeutralJointTranslation(JointIndex);
				FVector RotationVector = InDNAReader->GetNeutralJointRotation(JointIndex);
				FRotator Rotation(RotationVector.X, RotationVector.Y, RotationVector.Z);

				if (InDNAReader->GetJointParentIndex(JointIndex) == JointIndex) // This is the highest joint of the dna - not necessarily the UE root bone  
				{
					if (InCharacterOrientation == EMetaHumanCharacterOrientation::Y_UP)
					{
						FQuat YUpToZUpRotation = FQuat(FRotator(0, 0, 90));
						FQuat ComponentRotation = YUpToZUpRotation * FQuat(Rotation);

						DNATransform.SetTranslation(FVector(Translate.X, Translate.Z, -Translate.Y));
						DNATransform.SetRotation(ComponentRotation);
					}
					else if (InCharacterOrientation == EMetaHumanCharacterOrientation::Z_UP)
					{
						DNATransform.SetTranslation(Translate);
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
					DNATransform.SetTranslation(Translate);
					DNATransform.SetRotation(Rotation.Quaternion());

					if (RawBoneInfo[BoneIndex].ParentIndex != INDEX_NONE)
					{
						ComponentTransforms[BoneIndex] = DNATransform * ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex];
					}
				}

				ComponentTransforms[BoneIndex].NormalizeRotation();
			}

			for (uint16 BoneIndex = 0; BoneIndex < RawBoneInfo.Num(); BoneIndex++)
			{
				FTransform LocalTransform;

				if (BoneIndex == 0)
				{
					LocalTransform = ComponentTransforms[BoneIndex];
				}
				else
				{
					if (!ComponentTransforms.IsValidIndex(RawBoneInfo[BoneIndex].ParentIndex))
					{
						continue;
					}

					LocalTransform = ComponentTransforms[BoneIndex].GetRelativeTransform(ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex]);
				}

				LocalTransform.NormalizeRotation();

				RefSkelModifier.UpdateRefPoseTransform(BoneIndex, LocalTransform);
			}
		}

		InSkelMesh->GetRefBasesInvMatrix().Reset();
		InSkelMesh->CalculateInvRefMatrices(); // RefSkelModifier must be destroyed before inverse matrices are updated.
	}

	static FVector3f GetOrientatedPositionOrNormal(const FVector& InVector, EMetaHumanCharacterOrientation InCharacterOrientation)
	{
		FVector3f OutVector = FVector3f{ InVector };
		if (InCharacterOrientation == EMetaHumanCharacterOrientation::Y_UP)
		{
			OutVector = FVector3f{ InVector };
		}
		else if (InCharacterOrientation == EMetaHumanCharacterOrientation::Z_UP)
		{
			OutVector[0] = InVector.X;
			OutVector[1] = -InVector.Z;
			OutVector[2] = InVector.Y;
		}
		else
		{
			check(false);
		}
		return OutVector;
	}

	static void UpdateBaseMesh(
		USkeletalMesh* InSkelMesh, 
		IDNAReader* InDNAReader, 
		FDNAToSkelMeshMap* InDNAToSkelMeshMap, 
		ELodUpdateOption InUpdateOption, 
		EMetaHumanCharacterOrientation InCharacterOrientation)
	{
		FSkeletalMeshModel* ImportedModel = InSkelMesh->GetImportedModel();
		int32 LODStart = 0;
		int32 LODRangeSize = ImportedModel->LODModels.Num();

		if (InUpdateOption == ELodUpdateOption::LOD1AndHigher)
		{
			LODStart = 1;
		}
		else if (InUpdateOption == ELodUpdateOption::LOD0Only)
		{
			LODRangeSize = FMath::Min(1, LODRangeSize);
		}
		else if (InUpdateOption == ELodUpdateOption::LOD0AndLOD1Only)
		{
			LODRangeSize = FMath::Min(2, LODRangeSize);
		}

		// Expects vertex map to be initialized beforehand
		for (int32 LODIndex = LODStart; LODIndex < LODRangeSize; LODIndex++)
		{
			if (!InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex.IsValidIndex(LODIndex)
				|| !InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex.IsValidIndex(LODIndex)
				|| !InDNAToSkelMeshMap->OverlappingVertices.IsValidIndex(LODIndex))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "DNA-to-SkelMesh map does not contain data for LOD %d; skipping update", LODIndex);
				continue;
			}

			FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[LODIndex];
			int32 SectionIndex = 0;
			for (FSkelMeshSection& Section : LODModel.Sections)
			{
				int32& DNAMeshIndex = InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex[LODIndex][Section.GetVertexBufferIndex()];

				// Build a mapping from DNA position index to DNA normal index for this mesh,
				// using the vertex layouts (each layout entry binds a position index to a normal index).
				TArray<int32> DNAPositionToNormalIndex;
				if (DNAMeshIndex >= 0)
				{
					const int32 NumPositions = static_cast<int32>(InDNAReader->GetVertexPositionCount(DNAMeshIndex));
					DNAPositionToNormalIndex.Init(INDEX_NONE, NumPositions);
					const int32 NumLayouts = static_cast<int32>(InDNAReader->GetVertexLayoutCount(DNAMeshIndex));
					const int32 NumNormals = static_cast<int32>(InDNAReader->GetVertexNormalCount(DNAMeshIndex));
					for (int32 LayoutIndex = 0; LayoutIndex < NumLayouts; ++LayoutIndex)
					{
						const FVertexLayout Layout = InDNAReader->GetVertexLayout(DNAMeshIndex, LayoutIndex);
						if (Layout.Position >= 0 && Layout.Position < NumPositions && Layout.Normal >= 0 && Layout.Normal < NumNormals)
						{
							DNAPositionToNormalIndex[Layout.Position] = Layout.Normal;
						}
					}
				}

				const int32 NumSoftVertices = Section.GetNumVertices();
				auto& OverlappingMap = InDNAToSkelMeshMap->OverlappingVertices[LODIndex][SectionIndex];
				int32 VertexBufferIndex = Section.GetVertexBufferIndex();
				for (int32 VertexIndex = 0; VertexIndex < NumSoftVertices; VertexIndex++)
				{
					int32& DNAVertexIndex = InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex[LODIndex][VertexBufferIndex];

					if (DNAMeshIndex >= 0 && DNAVertexIndex >= 0)
					{
						const FVector Position = InDNAReader->GetVertexPosition(DNAMeshIndex, DNAVertexIndex);
						FSoftSkinVertex& Vertex = Section.SoftVertices[VertexIndex];
						Vertex.Position = GetOrientatedPositionOrNormal(Position, InCharacterOrientation);

						if (DNAPositionToNormalIndex.IsValidIndex(DNAVertexIndex))
						{
							const int32 NormalIndex = DNAPositionToNormalIndex[DNAVertexIndex];
							if (NormalIndex != INDEX_NONE)
							{
								const FVector Normal = InDNAReader->GetVertexNormal(DNAMeshIndex, NormalIndex);
								const FVector3f NormalUE = GetOrientatedPositionOrNormal(Normal, InCharacterOrientation);
								Vertex.TangentZ = FVector4f(NormalUE.GetSafeNormal(), /*Handedness*/-1.0f);
							}
						}

						// Check if the current vertex has overlapping vertices, and then update them as well.
						TArray<int32>& OverlappedIndices = OverlappingMap[VertexIndex];
						int32 OverlappingCount = OverlappedIndices.Num();
						for (int32 OverlappingIndex = 0; OverlappingIndex < OverlappingCount; ++OverlappingIndex)
						{
							int32 OverlappingVertexIndex = OverlappedIndices[OverlappingIndex];
							if (!Section.SoftVertices.IsValidIndex(OverlappingVertexIndex))
							{
								continue;
							}
							FSoftSkinVertex& OverlappingVertex = Section.SoftVertices[OverlappingVertexIndex];
							OverlappingVertex.Position = Vertex.Position;
							OverlappingVertex.TangentZ = Vertex.TangentZ;
						}
					}
					VertexBufferIndex++;
				}
				SectionIndex++;
			}
		}
	}

	struct DuplicateUVInfo
	{
		FVector3f Position;
		TArray<FVector2f> NeighbouringUVs;
	};

	void GetTemplateUVsAndPositions(FMeshDescription& InTemplateMeshDescription, TSet<FVertexID>* InVertexIDFilter, TArray<FVector2f>& OutTemplateUVs, TArray<FVector3f>& OutTemplatePositions, TMap<FVector2f, TArray<DuplicateUVInfo>>& OutDuplicateUVInfos)
	{
		OutTemplateUVs.Empty();
		OutTemplatePositions.Empty();
		OutDuplicateUVInfos.Empty();

		FStaticMeshAttributes Attributes(InTemplateMeshDescription);
		TVertexInstanceAttributesConstRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexAttributesRef<FVector3f> MeshVertices = Attributes.GetVertexPositions();

		TMap<FVector2f, int32> FirstUVIndexMap;
		TArray<FVertexID> UVIndexToVertexId;
		TMap<FVertexID, TArray<int32>> VertexIdToUVIndex;

		TMap<FVector2f, TArray<int32>> DuplicateUVIndices;

		for (const FVertexInstanceID VertexInstanceID : InTemplateMeshDescription.VertexInstances().GetElementIDs())
		{
			const FVertexID VertexID = InTemplateMeshDescription.GetVertexInstanceVertex(VertexInstanceID);
			if (InVertexIDFilter && !InVertexIDFilter->Contains(VertexID))
			{
				continue;
			}

			constexpr int32 UVChannel = 0;
			const FVector2f UV = UVs.Get(VertexInstanceID, UVChannel);
			const FVector3f Position = MeshVertices.Get(VertexID);
			const int32 UVIndex = OutTemplateUVs.Num();

			OutTemplateUVs.Add(UV);
			OutTemplatePositions.Add(Position);

			// Look for duplicates and build indices map
			if (int32* FoundFirstUVIndexPtr = FirstUVIndexMap.Find(UV))
			{
				int32 FoundFirstUVIndex = *FoundFirstUVIndexPtr;
				if (OutTemplatePositions[FoundFirstUVIndex] != Position)
				{
					TArray<int32>& DupicatedIndices = DuplicateUVIndices.FindOrAdd(UV);
					if (DupicatedIndices.IsEmpty())
					{
						DupicatedIndices.Add(FoundFirstUVIndex);
					}
					DupicatedIndices.Add(UVIndex);
				}
			}
			else
			{
				FirstUVIndexMap.Add(UV, UVIndex);
			}

			UVIndexToVertexId.Add(VertexID);
			VertexIdToUVIndex.FindOrAdd(VertexID).Add(UVIndex);
		}

		// Build UV info containing neighbouring UVs for each set of duplicates 
		for (const TPair<FVector2f, TArray<int32>>& DuplicateUVGroup : DuplicateUVIndices)
		{
			FVector2f UV = DuplicateUVGroup.Key;
			TArray<UE::MetaHuman::DuplicateUVInfo>& DuplicateInfosGroup = OutDuplicateUVInfos.Emplace(UV);

			for (int32 UVIndex : DuplicateUVGroup.Value)
			{
				UE::MetaHuman::DuplicateUVInfo UVInfo;
				UVInfo.Position = OutTemplatePositions[UVIndex];

				FVertexID VertexID = UVIndexToVertexId[UVIndex];
				for (const FEdgeID EdgeID : InTemplateMeshDescription.GetVertexConnectedEdgeIDs(VertexID))
				{
					const FVertexID Vertex0 = InTemplateMeshDescription.GetEdgeVertex(EdgeID, 0);
					const FVertexID Vertex1 = InTemplateMeshDescription.GetEdgeVertex(EdgeID, 1);

					FVertexID NeighbourVertexID = (Vertex0 == VertexID) ? Vertex1 : Vertex0;
					if (const TArray<int32>* NeighbourUVIndicesPtr = VertexIdToUVIndex.Find(NeighbourVertexID))
					{
						for (int32 NeighbourUVIndex : *NeighbourUVIndicesPtr)
						{
							UVInfo.NeighbouringUVs.Add(OutTemplateUVs[NeighbourUVIndex]);
						}
					}
				}

				DuplicateInfosGroup.Add(UVInfo);
			}
		}
	}

	int32 CountSharedUVs(const TArray<FVector2f>& A, const TArray<FVector2f>& B)
	{
		TSet<FVector2f> SetA(A);
		int32 Count = 0;

		for (const FVector2f& Value : B)
		{
			if (SetA.Contains(Value))
			{
				++Count;
			}
		}

		return Count;
	}

	bool GetUVCorrespondingVertices(
		const TArray<FVector2f>& InTemplateUVs,
		const TArray<FVector3f>& InTemplateVertexPositions,
		const TMap<FVector2f, TArray<DuplicateUVInfo>>& InDuplicateUVInfos,
		const TSharedPtr<IDNAReader>& InArchetypeDNAReader,
		int32 InDNAMeshIndex,
		TArray<FVector3f>& OutVertices)
	{
		OutVertices.Empty();

		if (InDNAMeshIndex < 0 || InDNAMeshIndex >= InArchetypeDNAReader->GetMeshCount())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype does not contain mesh for index %d", InDNAMeshIndex);
			return false;
		}

		const uint32 NumVertices = InArchetypeDNAReader->GetVertexPositionCount(InDNAMeshIndex);
		if (NumVertices == 0)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype contains no vertices for mesh index %d", InDNAMeshIndex);
			return false;
		}

		const int32 NumUVs = InArchetypeDNAReader->GetVertexTextureCoordinateCount(InDNAMeshIndex);
		const int32 NumLayouts = InArchetypeDNAReader->GetVertexLayoutCount(InDNAMeshIndex);
		if (NumUVs == 0)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype contains no UVs for mesh index %d", InDNAMeshIndex);
			return false;
		}

		// Get UVs from the archetype in dna UV order and keep a mapping from dna position to UV indices
		TArray<FVector2f> ArchetypeUVs;
		ArchetypeUVs.Init({}, NumUVs);
		TArray<bool> UVSet;
		UVSet.Init(false, NumUVs);
		TMap<int32, int32> DNAPositionToUVIndices;
		DNAPositionToUVIndices.Reserve(NumUVs);
		TArray<int32> DNAPositionsWithDuplicateUVs;

		for (int32 LayoutIndex = 0; LayoutIndex < NumLayouts; LayoutIndex++)
		{
			FVertexLayout VertexLayout = InArchetypeDNAReader->GetVertexLayout(InDNAMeshIndex, LayoutIndex);
			const int32 DNAPositionIndex = VertexLayout.Position;
			const int32 DNATextureCoordinateIndex = VertexLayout.TextureCoordinate;

			if (DNAPositionIndex < 0 || DNAPositionIndex >= static_cast<int32>(NumVertices)
				|| DNATextureCoordinateIndex < 0 || DNATextureCoordinateIndex >= NumUVs)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype has invalid vertex layout for mesh index %d. Vertex layout %d references out-of-range position %d or texture coordinate %d.", InDNAMeshIndex, LayoutIndex, DNAPositionIndex, DNATextureCoordinateIndex);
				return false;
			}

			const FTextureCoordinate DNATextureCoord = InArchetypeDNAReader->GetVertexTextureCoordinate(InDNAMeshIndex, DNATextureCoordinateIndex);

			// Skel Mesh UV buffer is mirrored in V to DNA. See conversion from DNA to UE basis in MetaHumanInterchangeDnaTranslator.cpp 
			const FVector2f ArchetypeUV = FVector2f(DNATextureCoord.U, 1.0f - DNATextureCoord.V);
			ArchetypeUVs[DNATextureCoordinateIndex] = ArchetypeUV;
			UVSet[DNATextureCoordinateIndex] = true;
			DNAPositionToUVIndices.Emplace(DNAPositionIndex, DNATextureCoordinateIndex);

			if (InDuplicateUVInfos.Contains(ArchetypeUV))
			{
				DNAPositionsWithDuplicateUVs.Add(DNAPositionIndex);
			}
		}

		// Check map has populated all vertex positions
		if (DNAPositionToUVIndices.Num() != NumVertices)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype has invalid vertex layout for mesh index %d. Number of vertex positions does not match number referenced by vertex layout.", InDNAMeshIndex);
			return false;
		}

		// Check UVs have been set for each texture coordinate index
		int32 NumSetUVs = 0;
		for (int32 V = 0; V < UVSet.Num(); ++V)
		{
			if (UVSet[V])
			{
				NumSetUVs++;
			}
		}
		if (NumSetUVs != NumUVs)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA archetype has invalid vertex layout for mesh index %d. Number of texture coordinates does not match number referenced by vertex layout.", InDNAMeshIndex);
			return false;
		}

		// Get template indices in DNA UV order by finding closest corresponding UVs
		TArray<TPair<int32, float>> TemplateUVIndices = UE::MetaHuman::GetClosestUVIndices(InTemplateUVs, ArchetypeUVs);

		// Pre-compute DNA neighbours. Indices are DNA positions
		TMap<int32, TArray<int32>> PositionNeighbours = UE::MetaHuman::GetNeighbouringVertices(InArchetypeDNAReader, InDNAMeshIndex, DNAPositionsWithDuplicateUVs);

		// Iterate in DNA vertex order and get the template vertex position using the corresponding indices
		OutVertices.AddUninitialized(NumVertices);
		for (uint32 DNAPositionIndex = 0; DNAPositionIndex < NumVertices; DNAPositionIndex++)
		{
			int32 DNATextureCoordIndex = DNAPositionToUVIndices[DNAPositionIndex];

			float Dist = TemplateUVIndices[DNATextureCoordIndex].Value;
			if (Dist > UE_KINDA_SMALL_NUMBER)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "UV mismatch. Closest vertex to DNA Position Index %d is above UV distance threshold: %f", DNAPositionIndex, Dist);
				OutVertices.Empty();
				return false;
			}

			int32 TemplateMeshIndex = TemplateUVIndices[DNATextureCoordIndex].Key;
			OutVertices[DNAPositionIndex] = InTemplateVertexPositions[TemplateMeshIndex];

			// Check if there are duplicates and update position using neighbours
			FVector2f ArchetypeUV = ArchetypeUVs[DNATextureCoordIndex];
			if (const TArray<DuplicateUVInfo>* DuplicateUVInfos = InDuplicateUVInfos.Find(ArchetypeUV))
			{
				TArray<FVector2f> NeighbouringUVs;
				if (const TArray<int32>* NeighbourPositions = PositionNeighbours.Find(DNAPositionIndex))
				{
					for (int32 NeighbourPositionIndex : *NeighbourPositions)
					{
						if (int32* NeighbourDNATextureCoordIndex = DNAPositionToUVIndices.Find(NeighbourPositionIndex))
						{
							NeighbouringUVs.Add(ArchetypeUVs[*NeighbourDNATextureCoordIndex]);
						}
					}
				}

				int32 MaxMatchingNeighboursCount = 0;
				bool bMatchedPosition = false;
				FVector3f BestMatchedPosition = {};

				for (const DuplicateUVInfo& CandidateUVInfo : *DuplicateUVInfos)
				{
					int NumMatchingNeighbours = CountSharedUVs(CandidateUVInfo.NeighbouringUVs, NeighbouringUVs);
					if (NumMatchingNeighbours > MaxMatchingNeighboursCount)
					{
						MaxMatchingNeighboursCount = NumMatchingNeighbours;
						BestMatchedPosition = CandidateUVInfo.Position;
						bMatchedPosition = true;
					}
				}

				if (bMatchedPosition)
				{
					OutVertices[DNAPositionIndex] = BestMatchedPosition;
				}
			}
		}

		return true;
	}

}

void FMetaHumanSkeletalMeshUtils::UpdateSkelMeshFromDNA(
	TSharedRef<IDNAReader> InDNAReader, 
	EUpdateFlags InUpdateFlags, 
	TSharedRef<FDNAToSkelMeshMap>& InOutDNAToSkelMeshMap, 
	EMetaHumanCharacterOrientation InCharacterOrientation, 
	TNotNull<USkeletalMesh*> OutSkeletalMesh)
{
	// The order of execution in this function is fairly important and is split in 3 steps:
	// 1. The USkelMeshDNAUtils update the Import Model LOD data of the Skeletal Mesh since this is the reference for the DNA vertex map
	// 2. The Mesh Description of the Skeletal Mesh is updated from the Import Model so that the internal mesh state is in sync with the changes
	// 3. The Skeleta Mesh is built with the DDC & render data being fully updated
	// 
	// TODO: Note that it is not necessary to do update the whole mesh; the process could be simplified by updating the Mesh Description 
	// directly from the DNA and potentially not re-building the entire Skeletal Mesh instead only the required parts of the cache/DDC

	if (EnumHasAllFlags(InUpdateFlags, EUpdateFlags::Joints))
	{
		InOutDNAToSkelMeshMap->MapJoints(&InDNAReader.Get());
		UE::MetaHuman::UpdateJoints(OutSkeletalMesh, &InDNAReader.Get(), &InOutDNAToSkelMeshMap.Get(), InCharacterOrientation);
	}

	if (EnumHasAllFlags(InUpdateFlags, EUpdateFlags::BaseMesh))
	{
		UE::MetaHuman::UpdateBaseMesh(OutSkeletalMesh, &InDNAReader.Get(), &InOutDNAToSkelMeshMap.Get(), ELodUpdateOption::All, InCharacterOrientation);
	}

	if (EnumHasAllFlags(InUpdateFlags, EUpdateFlags::SkinWeights))
	{
		USkelMeshDNAUtils::UpdateSkinWeights(OutSkeletalMesh, &InDNAReader.Get(), &InOutDNAToSkelMeshMap.Get(), ELodUpdateOption::All);
	}

	if (EnumHasAnyFlags(InUpdateFlags, EUpdateFlags::DNA))
	{
		UDNA* DNAAsset = USkelMeshDNAUtils::GetMeshDNAAsset(OutSkeletalMesh);
		UDNAAsset* LegacyDNAAsset = DNAAsset ? nullptr : USkelMeshDNAUtils::GetMeshDNA(OutSkeletalMesh);
		if (DNAAsset || LegacyDNAAsset)
		{
			// Set the Reader of DNA in skeletal mesh AssetUserData
			USkelMeshDNAUtils::SetDNAReader(OutSkeletalMesh, InDNAReader, EDNACopyPolicy::Alias, ERigLogicInitPolicy::Defer);
			if (DNAAsset)
			{
				DNAAsset->RestoreLegacyUEMHCCompatibility();
			}
			else
			{
				LegacyDNAAsset->RestoreLegacyUEMHCCompatibility();
			}
		}
		else
		{
			// SetDNAReader only writes through existing UDNA/UDNAAsset user data, so on a mesh without DNA user data it would silently no-op
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "UpdateSkelMeshFromDNA: '%ls' carries no DNA user data; the DNA channel update is skipped.", *GetNameSafe(OutSkeletalMesh));
		}
	}

	// Skeletal mesh has changed, so mark it as dirty
	//OutSkeletalMesh->Modify();
	OutSkeletalMesh->MarkPackageDirty();

	// Commit a Mesh Descriptions for each ImportModel LOD
	UpdateMeshDescriptionFromLODModel(OutSkeletalMesh);
	//OutSkeletalMesh->InvalidateDeriveDataCacheGUID();

	OutSkeletalMesh->PostEditChange();

	// Rebuild the DNA map after vertex reordering; retain the old map if the new mapping is empty.
	
	TUniquePtr<FDNAToSkelMeshMap> UpdatedDNAToSkelMeshMap{ USkelMeshDNAUtils::CreateMapForUpdatingNeutralMesh(OutSkeletalMesh) };
	if (UpdatedDNAToSkelMeshMap.IsValid() && !UpdatedDNAToSkelMeshMap->ImportDNAVtxToUEVtxIndex.IsEmpty())
	{
		InOutDNAToSkelMeshMap = TSharedRef<FDNAToSkelMeshMap>(UpdatedDNAToSkelMeshMap.Release());
	}
	else
	{
		UE_LOGF(LogMetaHumanTechEditTools, Warning, 
			"UpdateSkelMeshFromDNA: '%ls' has no DNA user data to rebuild the skel-mesh map from; the caller's map is left unchanged.", *GetNameSafe(OutSkeletalMesh));
	}
}

bool FMetaHumanSkeletalMeshUtils::DuplicateDNAIntoMesh(TNotNull<USkeletalMesh*> InOutSkeletalMesh, FName InDNAName)
{
	USkeletalMesh* Mesh = InOutSkeletalMesh;
	UDNAAssetUserData* DNAUserData = Mesh->GetAssetUserData<UDNAAssetUserData>();
	if (!DNAUserData || !IsValid(DNAUserData->DNAAsset) || DNAUserData->DNAAsset->IsIn(Mesh))
	{
		// No DNA, or the mesh already owns it. Legacy UDNAAsset user data is itself a mesh subobject, so it is duplicated with the mesh.
		return true;
	}

	// Duplicate into a local first so a failure leaves the mesh referencing its source DNA rather than none.
	const FName OwnedDNAName = InDNAName.IsNone() ? NAME_None : MakeUniqueObjectName(Mesh, UDNA::StaticClass(), InDNAName);
	UDNA* OwnedDNA = DuplicateObject(DNAUserData->DNAAsset.Get(), Mesh, OwnedDNAName);
	if (!IsValid(OwnedDNA))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"DuplicateDNAIntoMesh: could not duplicate DNA '%ls' for '%ls'; the mesh keeps referencing the shared source DNA.",
			*GetNameSafe(DNAUserData->DNAAsset), *Mesh->GetName());
		return false;
	}

	if (!DNAUserData->IsIn(Mesh))
	{
		// The user data itself may still be owned by the source mesh; assigning into it would retarget the source too.
		UDNAAssetUserData* OwnedUserData = DuplicateObject(DNAUserData, Mesh, MakeUniqueObjectName(Mesh, DNAUserData->GetClass(), DNAUserData->GetFName()));
		if (!IsValid(OwnedUserData))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"DuplicateDNAIntoMesh: could not duplicate DNA user data for '%ls'; the mesh keeps referencing the shared source DNA.", *Mesh->GetName());
			return false;
		}
		Mesh->AddAssetUserData(OwnedUserData);
		DNAUserData = OwnedUserData;
	}

	DNAUserData->DNAAsset = OwnedDNA;

	// Match UDNA::PostLoad: only DNA authored in the legacy UEMHC configuration needs its legacy reader restored.
	const FDNAConfig LegacyConfig = FDNAConfig::Legacy();
	if (OwnedDNA->DNAConfig.CoordinateSystem == LegacyConfig.CoordinateSystem
		&& OwnedDNA->DNAConfig.RotationSign == LegacyConfig.RotationSign
		&& OwnedDNA->DNAConfig.RotationSequence == LegacyConfig.RotationSequence
		&& OwnedDNA->DNAConfig.FaceWindingOrder == LegacyConfig.FaceWindingOrder)
	{
		OwnedDNA->RestoreLegacyUEMHCCompatibility();
	}

	return true;
}

void FMetaHumanSkeletalMeshUtils::UpdateMeshDescriptionFromLODModel(TNotNull<USkeletalMesh*> InSkeletalMesh)
{
	for (int32 LODIndex = 0; LODIndex < InSkeletalMesh->GetImportedModel()->LODModels.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODModel& LODModel = InSkeletalMesh->GetImportedModel()->LODModels[LODIndex];
		FMeshDescription MeshDescription;
		LODModel.GetMeshDescription(InSkeletalMesh, LODIndex, MeshDescription);
		InSkeletalMesh->CreateMeshDescription(LODIndex, MoveTemp(MeshDescription));
		InSkeletalMesh->CommitMeshDescription(LODIndex);
	}
}

void FMetaHumanSkeletalMeshUtils::UpdateMeshDescriptionFromLODModelVerticesNormalsAndTangents(TNotNull<USkeletalMesh*> InSkeletalMesh)
{
	// based on void FSkeletalMeshLODModel::GetMeshDescription(const USkeletalMesh * InSkeletalMesh, const int32 InLODIndex, FMeshDescription & OutMeshDescription) const

	TArray<bool> IsUpdated;
	IsUpdated.AddDefaulted(InSkeletalMesh->GetImportedModel()->LODModels.Num());

	// run all LODs in parallel as USkeletalMesh::CommitMeshDescription is threadsafe
	ParallelFor(InSkeletalMesh->GetImportedModel()->LODModels.Num(), [&](int32 LODIndex)
	{
		IsUpdated[LODIndex] = false;
		const FSkeletalMeshLODModel& LODModel = InSkeletalMesh->GetImportedModel()->LODModels[LODIndex];
		FMeshDescription* MeshDescription = InSkeletalMesh->GetMeshDescription(LODIndex);
		if (!MeshDescription)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "No mesh description for LOD %d", LODIndex);
			return;
		}
		InSkeletalMesh->ModifyMeshDescription(LODIndex);

		FSkeletalMeshAttributes MeshAttributes(*MeshDescription);
		TVertexAttributesRef<FVector3f> VertexPositions = MeshAttributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> VertexInstanceNormals = MeshAttributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> VertexInstanceTangents = MeshAttributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> VertexInstanceBinormalSigns = MeshAttributes.GetVertexInstanceBinormalSigns();

		// Map the section vertices back to the import vertices to remove seams, but only if there's
		// mapping available.
		TArray<int32> SourceToTargetVertexMap;
		int32 TargetVertexCount = 0;

		if (LODModel.GetRawPointIndices().Num() == LODModel.NumVertices)
		{
			SourceToTargetVertexMap.Reserve(LODModel.GetRawPointIndices().Num());
			for (const uint32 VertexIndex : LODModel.GetRawPointIndices())
			{
				SourceToTargetVertexMap.Add(VertexIndex);
				TargetVertexCount = FMath::Max(TargetVertexCount, static_cast<int32>(VertexIndex));
			}
			TargetVertexCount += 1;
		}
		else
		{
			SourceToTargetVertexMap.Reserve(LODModel.NumVertices);
			for (uint32 Index = 0; Index < LODModel.NumVertices; Index++)
			{
				SourceToTargetVertexMap.Add(Index);
			}
			TargetVertexCount = LODModel.NumVertices;
		}

		if (MeshDescription->Vertices().Num() != TargetVertexCount)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "Mesh Description does not match Skeletal Mesh model for LOD %d", LODIndex);
			return;
		}

		// verify that the target normals, tangents, and sign match in size
		int32 NextVertexInstanceID = 0;
		for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); SectionIndex++)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
			NextVertexInstanceID += Section.NumTriangles * 3;
		}
		if (NextVertexInstanceID != MeshDescription->VertexInstances().Num())
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "Mesh Description does not match Skeletal Mesh model for LOD %d", LODIndex);
			return;
		}

		NextVertexInstanceID = 0;
		for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); SectionIndex++)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];

			const TArray<FSoftSkinVertex>& SourceVertices = Section.SoftVertices;
			for (int32 VertexIndex = 0; VertexIndex < SourceVertices.Num(); VertexIndex++)
			{
				const int32 SourceVertexIndex = VertexIndex + Section.BaseVertexIndex;
				const int32 TargetVertexIndex = SourceToTargetVertexMap[SourceVertexIndex];
				// the original method creates a target VertexIDs array that is incremental
				//const FVertexID VertexID = VertexIDs[TargetVertexIndex];
				const FVertexID VertexID = FVertexID(TargetVertexIndex);
				VertexPositions.Set(VertexID, SourceVertices[VertexIndex].Position);
			}

			for (int32 TriangleID = 0; TriangleID < int32(Section.NumTriangles); TriangleID++)
			{
				const int32 VertexIndexBase = TriangleID * 3 + Section.BaseIndex;

				for (int32 Corner = 0; Corner < 3; Corner++)
				{
					const int32 SourceVertexIndex = LODModel.IndexBuffer[VertexIndexBase + Corner];
					const int32 TargetVertexIndex = SourceToTargetVertexMap[SourceVertexIndex];

					//const FVertexID VertexID = VertexIDs[TargetVertexIndex];
					const FVertexID VertexID = FVertexID(TargetVertexIndex);
					const FVertexInstanceID VertexInstanceID = FVertexInstanceID(NextVertexInstanceID++);
					const FSoftSkinVertex& SourceVertex = SourceVertices[SourceVertexIndex - Section.BaseVertexIndex];

					// set normals, tangents, and sign
					VertexInstanceNormals.Set(VertexInstanceID, SourceVertex.TangentZ);
					VertexInstanceTangents.Set(VertexInstanceID, SourceVertex.TangentX);
					VertexInstanceBinormalSigns.Set(VertexInstanceID, FMatrix44f(
						SourceVertex.TangentX.GetSafeNormal(),
						SourceVertex.TangentY.GetSafeNormal(),
						FVector3f(SourceVertex.TangentZ.GetSafeNormal()),
						FVector3f::ZeroVector).Determinant() < 0.0f ? -1.0f : +1.0f);

				}
			}
		}
		
		IsUpdated[LODIndex] = true;

		InSkeletalMesh->CommitMeshDescription(LODIndex);
	});

	for (int32 LODIndex = 0; LODIndex < InSkeletalMesh->GetImportedModel()->LODModels.Num(); ++LODIndex)
	{
		if (!IsUpdated[LODIndex])
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "Full mesh description update for lod %d", LODIndex);
			const FSkeletalMeshLODModel& LODModel = InSkeletalMesh->GetImportedModel()->LODModels[LODIndex];
			FMeshDescription MeshDescription;
			LODModel.GetMeshDescription(InSkeletalMesh, LODIndex, MeshDescription);
			InSkeletalMesh->CreateMeshDescription(LODIndex, MoveTemp(MeshDescription));
			InSkeletalMesh->CommitMeshDescription(LODIndex);
		}
	}
}

bool FMetaHumanSkeletalMeshUtils::CompareDnaToStateVertices(
	TSharedPtr<const IDNAReader> InDNAReader, 
	const TArray<FVector3f>& InStateVertices, 
	TSharedPtr<const FMetaHumanCharacterIdentity::FState> InState, 
	float Tolerance /*= UE_KINDA_SMALL_NUMBER*/,
	TConstArrayView<int32> InMeshIndicesToCheck /*= {}*/)
{
	const int32 MeshCount = InDNAReader->GetMeshCount();
	for (int32 MeshIndex = 0; MeshIndex < MeshCount; MeshIndex++)
	{
		// Skip meshes not in the input list (when one was provided).
		if (!InMeshIndicesToCheck.IsEmpty() && !InMeshIndicesToCheck.Contains(MeshIndex))
		{
			continue;
		}

		const int32 VertexCount = InDNAReader->GetVertexPositionCount(MeshIndex);
		for (int32 DNAVertexIndex = 0; DNAVertexIndex < VertexCount; DNAVertexIndex++)
		{
			const FVector UpdatedPosition = InDNAReader->GetVertexPosition(MeshIndex, DNAVertexIndex);
			const FVector3f StatePosition = InState->GetVertex(InStateVertices, MeshIndex, DNAVertexIndex);
			const bool bPositionsEqual = StatePosition.Equals(FVector3f{ UpdatedPosition }, Tolerance);
			if (!bPositionsEqual)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning, "Vertex position mismatch at mesh %d (%ls) and index %d, DNA: %f,%f,%f, State: %f,%f,%f", MeshIndex, *InDNAReader->GetMeshName(MeshIndex), DNAVertexIndex,
					UpdatedPosition.X, UpdatedPosition.Y, UpdatedPosition.Z, StatePosition.X, StatePosition.Y, StatePosition.Z);
				return false;
			}
		}
	}

	return true;
}

bool FMetaHumanSkeletalMeshUtils::CheckDNACompatibility(IDNAReader* InDnaReaderA, IDNAReader* InDnaReaderB)
{
	if (!InDnaReaderA || !InDnaReaderB)
	{
		return false;
	}

	// Joints
	{
		const uint16 JointCountA = InDnaReaderA->GetJointCount();
		const uint16 JointCountB = InDnaReaderB->GetJointCount();

		// Compare joint count
		if (JointCountA != JointCountB)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "Joint count mismatch: %d vs %d", JointCountA, JointCountB);
			return false;
		}

		bool bJointsOk = true;
		TStringBuilder<0> ResultMsg;

		for (uint16 JointIndex = 0; JointIndex < JointCountA; JointIndex++)
		{
			const uint16 JointParentA = InDnaReaderA->GetJointParentIndex(JointIndex);
			const uint16 JointParentB = InDnaReaderB->GetJointParentIndex(JointIndex);

			// Compare joint names
			if (InDnaReaderA->GetJointName(JointIndex) != InDnaReaderB->GetJointName(JointIndex))
			{
				ResultMsg.Appendf(TEXT("Joint name mismatch: '%s' vs '%s'"), *InDnaReaderA->GetJointName(JointIndex), *InDnaReaderB->GetJointName(JointIndex));
				ResultMsg.AppendChar('\n');
				bJointsOk = false;
				continue;
			}

			// Compare parents
			if (InDnaReaderA->GetJointParentIndex(JointIndex) != InDnaReaderB->GetJointParentIndex(JointIndex))
			{
				ResultMsg.Appendf(TEXT("Joint parent mismatch for joint '%s': '%s' vs '%s'"), *InDnaReaderA->GetJointName(JointIndex), *InDnaReaderA->GetJointName(JointParentA), *InDnaReaderB->GetJointName(JointParentB));
				ResultMsg.AppendChar('\n');
				bJointsOk = false;
			}
		}

		if (!bJointsOk)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "%ls", *ResultMsg);
			return false;
		}
	}

	// Meshes
	{
		bool bMeshesOk = true;

		const uint16 MeshCountA = InDnaReaderA->GetMeshCount();
		const uint16 MeshCountB = InDnaReaderB->GetMeshCount();
		const uint16 MeshCount = FMath::Max(MeshCountA, MeshCountB);

		TStringBuilder<0> ResultMsg;

		// Compare mesh count
		if (MeshCountA != MeshCountB)
		{
			ResultMsg.Appendf(TEXT("Mesh count mismatch: %u vs %u\n"), MeshCountA, MeshCountB);
			bMeshesOk = false;
		}

		for (uint16 MeshIndex = 0; MeshIndex < MeshCount; MeshIndex++)
		{
			if (MeshIndex < MeshCountA && MeshIndex < MeshCountB)
			{
				const uint32 VertexCountA = InDnaReaderA->GetVertexPositionCount(MeshIndex);
				const uint32 VertexCountB = InDnaReaderB->GetVertexPositionCount(MeshIndex);

				// Compare vertex count
				if (VertexCountA != VertexCountB)
				{
					ResultMsg.Appendf(TEXT("Vertex count mismatch on mesh '%s' (mesh index: %u): %u vs %u\n"), *InDnaReaderA->GetMeshName(MeshIndex), MeshIndex, VertexCountA, VertexCountB);
					bMeshesOk = false;
				}
			}
			else
			{
				break;
			}
		}

		if (!bMeshesOk)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning, "%ls", *ResultMsg);
			return false;
		}
	}

	return true;
}

void FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
	TNotNull<USkeletalMesh*> InSkelMesh, 
	const FMetaHumanRigEvaluatedState& InVerticesAndNormals,
	const FMetaHumanCharacterIdentity::FState& InState,
	const FDNAToSkelMeshMap& InDNAToSkelMeshMap,
	ELodUpdateOption InUpdateOption,
	EVertexPositionsAndNormals InVertexUpdateOption, 
	TObjectPtr<USkeletalMesh> InMergedHeadAndBody,
	const UE::MetaHuman::FMergedMeshMapping* InMergedMeshMapping,
	bool bInUpdateMergedMeshNormals)
{
	UE::MetaHuman::UpdateLODModelVertexPositions<FMetaHumanCharacterIdentity::FState>(
		InSkelMesh, 
		InVerticesAndNormals, 
		InState, 
		&InDNAToSkelMeshMap, 
		InUpdateOption, 
		InVertexUpdateOption,
		InMergedHeadAndBody, 
		InMergedMeshMapping ? &InMergedMeshMapping->FaceVertexMap : nullptr,
		bInUpdateMergedMeshNormals);
}

void FMetaHumanSkeletalMeshUtils::UpdateLODModelVertexPositions(
	TNotNull<USkeletalMesh*> InSkelMesh, 
	const FMetaHumanRigEvaluatedState& InVerticesAndNormals,
	const FMetaHumanCharacterBodyIdentity::FState& InState,
	const FDNAToSkelMeshMap& InDNAToSkelMeshMap, 
	ELodUpdateOption InUpdateOption, 
	EVertexPositionsAndNormals InVertexUpdateOption,
	TObjectPtr<USkeletalMesh> InMergedHeadAndBody,
	const UE::MetaHuman::FMergedMeshMapping* InMergedMeshMapping,
	bool bInUpdateMergedMeshNormals)
{
	UE::MetaHuman::UpdateLODModelVertexPositions<FMetaHumanCharacterBodyIdentity::FState>(
		InSkelMesh, 
		InVerticesAndNormals, 
		InState, 
		&InDNAToSkelMeshMap, 
		InUpdateOption, 
		InVertexUpdateOption,
		InMergedHeadAndBody, 
		InMergedMeshMapping ? &InMergedMeshMapping->BodyVertexMap : nullptr,
		bInUpdateMergedMeshNormals);
}

TArray<FTransform> FMetaHumanSkeletalMeshUtils::GetUECoordinateComponentTransforms(TNotNull<USkeletalMesh*> InSkelMesh, 
	   const TSharedPtr<IDNAReader>& InArchetypeDNAReader, 
	   const TArray<FVector3f>& InJointPositions, 
	   const TArray<FRotator3f>& InJointRotations,
	   FDNAToSkelMeshMap* InDNAToSkelMeshMap, 
	   EMetaHumanCharacterOrientation InCharacterOrientation)
{
	if (!InDNAToSkelMeshMap)
	{
		const FString SkelMeshName = InSkelMesh->GetName();
		UE_LOGFMT(LogMetaHumanTechEditTools, Error,
			"GetUECoordinateComponentTransforms: DNA-to-SkelMesh map is null for '{SkelMeshName}'; ", SkelMeshName);
		return {};
	}

	if (InJointPositions.Num() != InJointRotations.Num() || 
		InJointPositions.Num() != InArchetypeDNAReader->GetJointCount())
	{
		return {};
	}

	// Re-build the joint table when its size doesn't match this DNA.
	const int32 MappedJointCount = InDNAToSkelMeshMap->GetMappedJointCount();
	const int32 DNAJointCount = InArchetypeDNAReader->GetJointCount();
	if (MappedJointCount != DNAJointCount)
	{
		UE_LOGFMT(LogMetaHumanTechEditTools, Display,
			"GetUECoordinateComponentTransforms: joint table not mapped for this DNA "
			"(mapped {MappedJointCount}, expected {DNAJointCount}); rebuilding via MapJoints.",
			MappedJointCount, DNAJointCount);
		InDNAToSkelMeshMap->MapJoints(InArchetypeDNAReader.Get());
	}

	// Delegate to the index-mapped overload with the map's joint-to-bone association.
	TArray<int32> JointToBoneIndices;
	JointToBoneIndices.Reserve(DNAJointCount);
	for (int32 JointIndex = 0; JointIndex < DNAJointCount; ++JointIndex)
	{
		JointToBoneIndices.Add(InDNAToSkelMeshMap->GetUEBoneIndex(JointIndex));
	}

	return GetUECoordinateComponentTransforms(InSkelMesh, InArchetypeDNAReader, InJointPositions, InJointRotations, JointToBoneIndices, InCharacterOrientation);
}

TArray<FTransform> FMetaHumanSkeletalMeshUtils::GetUECoordinateComponentTransforms(TNotNull<USkeletalMesh*> InSkelMesh,
	const TSharedPtr<IDNAReader>& InArchetypeDNAReader,
	const TArray<FVector3f>& InJointPositions,
	const TArray<FRotator3f>& InJointRotations,
	TConstArrayView<int32> InJointToBoneIndices,
	EMetaHumanCharacterOrientation InCharacterOrientation)
{
	if (InJointPositions.Num() != InJointRotations.Num() ||
		InJointPositions.Num() != InArchetypeDNAReader->GetJointCount() ||
		InJointPositions.Num() != InJointToBoneIndices.Num())
	{
		return {};
	}

	TArray<FTransform> ComponentTransforms;
	FAnimationRuntime::FillUpComponentSpaceTransforms(InSkelMesh->GetRefSkeleton(), InSkelMesh->GetRefSkeleton().GetRawRefBonePose(), ComponentTransforms);
	
	const TArray<FMeshBoneInfo>& RawBoneInfo = InSkelMesh->GetRefSkeleton().GetRawRefBoneInfo();
	for (uint16 JointIndex = 0; JointIndex < InJointPositions.Num(); JointIndex++)
	{
		const int32 BoneIndex = InJointToBoneIndices[JointIndex];
		if (BoneIndex < 0 || BoneIndex >= ComponentTransforms.Num())
		{
			continue;
		}

		FTransform DNATransform = FTransform::Identity;

		// Convert to UE coordinates in component space here
		FVector Translation(InJointPositions[JointIndex].X, -InJointPositions[JointIndex].Y, InJointPositions[JointIndex].Z);
		FRotator Rotation(-InJointRotations[JointIndex].Yaw, -InJointRotations[JointIndex].Roll, InJointRotations[JointIndex].Pitch);
			
		if (InArchetypeDNAReader->GetJointParentIndex(JointIndex) == JointIndex) // This is the highest joint of the dna - not necessarily the UE root bone  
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

			if (RawBoneInfo[BoneIndex].ParentIndex != INDEX_NONE)
			{
				ComponentTransforms[BoneIndex] = DNATransform * ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex];
			}
		}

		ComponentTransforms[BoneIndex].NormalizeRotation();
	}
	return ComponentTransforms;
}

TMap<FName, FTransform> FMetaHumanSkeletalMeshUtils::UpdateBindPoseFromSource(TNotNull<USkeletalMesh*> InSourceSkelMesh, TNotNull<USkeletalMesh*> InTargetSkelMesh, const TSet<FName>* InBoneNameFilter)
{
	TMap<FName, FTransform> UpdatedBoneTransforms;

	// Scoping of RefSkelModifier
	{
		FReferenceSkeletonModifier RefSkelModifier(InTargetSkelMesh->GetRefSkeleton(), InTargetSkelMesh->GetSkeleton());

		TArray<FTransform> SourceRawBonePose = InSourceSkelMesh->GetRefSkeleton().GetRawRefBonePose();
		TArray<FMeshBoneInfo> SourceBoneInfo = InSourceSkelMesh->GetRefSkeleton().GetRefBoneInfo();

		// Set bone transforms from source pose by matching bone name
		for (int32 SourceBoneIndex = 0; SourceBoneIndex < SourceBoneInfo.Num(); SourceBoneIndex++)
		{
			FName SourceBoneName = SourceBoneInfo[SourceBoneIndex].Name;
			if (InBoneNameFilter && !InBoneNameFilter->Contains(SourceBoneName))
			{
				continue;
			}

			const int32 TargetBoneIndex = InTargetSkelMesh->GetRefSkeleton().FindBoneIndex(SourceBoneName);
			if (TargetBoneIndex == INDEX_NONE)
			{
				continue;
			}

			FName TargetBoneName = InTargetSkelMesh->GetRefSkeleton().GetBoneName(TargetBoneIndex);
		
			const FTransform& SourceBoneTransform = SourceRawBonePose[SourceBoneIndex];

			RefSkelModifier.UpdateRefPoseTransform(TargetBoneIndex, SourceBoneTransform);

			UpdatedBoneTransforms.Add(TargetBoneName, SourceBoneTransform);
		}
	}
	InTargetSkelMesh->GetRefBasesInvMatrix().Reset();
	InTargetSkelMesh->CalculateInvRefMatrices(); // RefSkelModifier must be destroyed before inverse matrices are updated.

	return UpdatedBoneTransforms;
}

TMap<FName, FTransform> FMetaHumanSkeletalMeshUtils::UpdateBindPoseFromJointTransforms(
	const TArray<FVector3f>& InJointTranslations, 
	const TArray<FRotator3f>& InJointRotations, 
	TSharedRef<IDNAReader> InArchetypeDna, 
	TNotNull<USkeletalMesh*> InTargetSkelMesh)
{
	TMap<FName, FTransform> UpdatedBoneTransforms;

	const int32 JointCount = InArchetypeDna->GetJointCount();
	if (InJointTranslations.Num() != InJointRotations.Num() || InJointTranslations.Num() != JointCount)
	{
		UE_LOGFMT(LogMetaHumanTechEditTools, Error,
			"UpdateBindPoseFromJointTransforms: joint transform counts ({NumTranslations} translations, {NumRotations} rotations) "
			"do not match the archetype DNA joint count ({JointCount}) for '{SkelMeshName}'.",
			InJointTranslations.Num(), InJointRotations.Num(), JointCount, InTargetSkelMesh->GetName());
		return UpdatedBoneTransforms;
	}

	// Match GetJointName(i) to target bones using case-insensitive FName comparison, as UpdateBindPoseFromSource does.
	TArray<int32> JointToBoneIndices;
	JointToBoneIndices.Reserve(JointCount);
	for (int32 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
	{
		JointToBoneIndices.Add(InTargetSkelMesh->GetRefSkeleton().FindBoneIndex(FName(*InArchetypeDna->GetJointName(JointIndex))));
	}

	// Convert DNA transforms to UE component space, including Y_UP-to-Z_UP rotation for the DNA root joint.
	
	const TArray<FTransform> ComponentTransforms = GetUECoordinateComponentTransforms(
		InTargetSkelMesh, InArchetypeDna, InJointTranslations, InJointRotations, JointToBoneIndices, EMetaHumanCharacterOrientation::Y_UP);
	if (ComponentTransforms.IsEmpty())
	{
		return UpdatedBoneTransforms;
	}

	// Scoping of RefSkelModifier
	{
		FReferenceSkeletonModifier RefSkelModifier(InTargetSkelMesh->GetRefSkeleton(), InTargetSkelMesh->GetSkeleton());

		const TArray<FMeshBoneInfo>& RawBoneInfo = InTargetSkelMesh->GetRefSkeleton().GetRawRefBoneInfo();
		for (int32 JointIndex = 0; JointIndex < JointCount; ++JointIndex)
		{
			const int32 BoneIndex = JointToBoneIndices[JointIndex];
			if (BoneIndex == INDEX_NONE)
			{
				continue;
			}

			// Convert matched bones from component space to local transforms; leave unmatched bones' local transforms
			// unchanged.
			FTransform LocalTransform;
			if (RawBoneInfo[BoneIndex].ParentIndex == INDEX_NONE)
			{
				LocalTransform = ComponentTransforms[BoneIndex];
			}
			else
			{
				LocalTransform = ComponentTransforms[BoneIndex].GetRelativeTransform(ComponentTransforms[RawBoneInfo[BoneIndex].ParentIndex]);
			}
			LocalTransform.NormalizeRotation();

			RefSkelModifier.UpdateRefPoseTransform(BoneIndex, LocalTransform);
			UpdatedBoneTransforms.Add(RawBoneInfo[BoneIndex].Name, LocalTransform);
		}
	}
	InTargetSkelMesh->GetRefBasesInvMatrix().Reset();
	InTargetSkelMesh->CalculateInvRefMatrices(); // RefSkelModifier must be destroyed before inverse matrices are updated.

	return UpdatedBoneTransforms;
}

void FMetaHumanSkeletalMeshUtils::EnableRecomputeTangents(TNotNull<USkeletalMesh*> InSkelMesh)
{
	// Use the PersonaMeshDetails tangent-recompute settings.
	auto SetSkelMeshSourceSectionUserData = [](FSkeletalMeshLODModel& LODModel, const int32 SectionIndex, const int32 OriginalSectionIndex)
	{
		FSkelMeshSourceSectionUserData& SourceSectionUserData = LODModel.UserSectionsData.FindOrAdd(OriginalSectionIndex);
		SourceSectionUserData.bDisabled = LODModel.Sections[SectionIndex].bDisabled;
		SourceSectionUserData.bCastShadow = LODModel.Sections[SectionIndex].bCastShadow;
		SourceSectionUserData.bVisibleInRayTracing = LODModel.Sections[SectionIndex].bVisibleInRayTracing;
		SourceSectionUserData.bRecomputeTangent = LODModel.Sections[SectionIndex].bRecomputeTangent;
		SourceSectionUserData.RecomputeTangentsVertexMaskChannel = LODModel.Sections[SectionIndex].RecomputeTangentsVertexMaskChannel;
		SourceSectionUserData.GenerateUpToLodIndex = LODModel.Sections[SectionIndex].GenerateUpToLodIndex;
		SourceSectionUserData.CorrespondClothAssetIndex = LODModel.Sections[SectionIndex].CorrespondClothAssetIndex;
		SourceSectionUserData.ClothingData = LODModel.Sections[SectionIndex].ClothingData;
	};

	// Green mask for recompute tangents is currently set to LODs [0-3]
	FSkeletalMeshModel* ImportedModelForLODCount = InSkelMesh->GetImportedModel();
	if (!ImportedModelForLODCount)
	{
		UE_LOGFMT(LogMetaHumanTechEditTools, Warning, "No imported model data for skeletal mesh {MeshName}", InSkelMesh->GetName());
	}
	int32 LODNumberInMesh = ImportedModelForLODCount ? ImportedModelForLODCount->LODModels.Num() : 0;
	int32 LODsForRecompute = LODNumberInMesh > 4 ? 4 : LODNumberInMesh;
	for (int32 LODIndex = 0; LODIndex < LODsForRecompute; ++LODIndex)
	{
		FSkeletalMeshModel* ImportedModel = InSkelMesh->GetImportedModel();
		if (!ImportedModel || LODIndex >= ImportedModel->LODModels.Num())
		{
			UE_LOGFMT(LogMetaHumanTechEditTools, Warning, "No imported model data for LOD {LODIndex}", LODIndex);
			continue;
		}

		FSkeletalMeshLODInfo* LODInfo = InSkelMesh->GetLODInfo(LODIndex);
		if (!LODInfo || ImportedModel->LODModels[LODIndex].Sections.IsEmpty())
		{
			continue;
		}
		LODInfo->SkinCacheUsage = ESkinCacheUsage::Enabled;
		
		FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[LODIndex];
		// Recompute tangents from green mask is only valid for section with skin
		FSkelMeshSection& Section = LODModel.Sections[0];
		Section.bRecomputeTangent = true;
		Section.RecomputeTangentsVertexMaskChannel = ESkinVertexColorChannel::Green;
		SetSkelMeshSourceSectionUserData(LODModel, 0, Section.OriginalDataSectionIndex);
	}

	InSkelMesh->Build();
	InSkelMesh->PostEditChange();
	InSkelMesh->InitResources();
}

TArray<FVector3f> FMetaHumanSkeletalMeshUtils::GetComponentSpaceJointTranslations(TNotNull<USkeletalMesh*> InSkelMesh)
{
	TArray<FTransform> RawBonePose = InSkelMesh->GetRefSkeleton().GetRawRefBonePose();
	TArray<FTransform> ComponentTransforms;
	FAnimationRuntime::FillUpComponentSpaceTransforms(InSkelMesh->GetRefSkeleton(), RawBonePose, ComponentTransforms);

	TArray<FVector3f> ComponentSpaceTranslations;
	ComponentSpaceTranslations.AddUninitialized(ComponentTransforms.Num());
	for (int32 I = 0; I < ComponentTransforms.Num(); I++)
	{
		FVector ComponentTranslation = ComponentTransforms[I].GetTranslation();
		ComponentSpaceTranslations[I] = FVector3f(ComponentTranslation.X, ComponentTranslation.Y, ComponentTranslation.Z);
	}

	return ComponentSpaceTranslations;
}

bool FMetaHumanSkeletalMeshUtils::GetStaticMeshVertices(const TNotNull<UStaticMesh*> InTemplateStaticMesh, int32 InLodIndex, TArray<FVector3f>& OutVertices)
{
	OutVertices.Empty();
	
	FMeshDescription* MeshDescription = InTemplateStaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(InLodIndex);
	if (!MeshDescription)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Template mesh does not contain mesh description for Lod %d", InLodIndex);
		return false;
	}
	
	FStaticMeshAttributes Attributes(*MeshDescription);
	TVertexAttributesRef<FVector3f> TemplateMeshVertexPositions = Attributes.GetVertexPositions();
	
	OutVertices.Reset(TemplateMeshVertexPositions.GetNumElements());

	for (int32 Index = 0; Index < TemplateMeshVertexPositions.GetNumElements(); ++Index)
	{
		const FVector3f OriginalVertex = TemplateMeshVertexPositions.Get(Index);
		OutVertices.Add(OriginalVertex);
	}

	return true;
}

bool FMetaHumanSkeletalMeshUtils::GetSkeletalMeshVertices(
	const TNotNull<USkeletalMesh*> InTemplateSkeletalMesh,
	int32 InLodIndex,
	const TNotNull<FDNAToSkelMeshMap*> InDNAToSkelMeshMap,
	int32 InDNAMeshIndex,
	TArray<FVector3f>& OutVertices)
{
	OutVertices.Empty();

	FSkeletalMeshModel* ImportedModel = InTemplateSkeletalMesh->GetImportedModel();
	if (!ImportedModel || InLodIndex < 0 || InLodIndex >= ImportedModel->LODModels.Num())
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Template mesh does not contain LOD %d", InLodIndex);
		return false;
	}

	if (!InDNAToSkelMeshMap->ImportDNAVtxToUEVtxIndex.IsValidIndex(InLodIndex)
		|| !InDNAToSkelMeshMap->ImportDNAVtxToUEVtxIndex[InLodIndex].IsValidIndex(InDNAMeshIndex))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA-to-SkelMesh map does not contain a vertex mapping for LOD %d, DNA mesh index %d", InLodIndex, InDNAMeshIndex);
		return false;
	}

	if (!InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex.IsValidIndex(InLodIndex)
		|| !InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex.IsValidIndex(InLodIndex))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA-to-SkelMesh map does not contain vertex data for LOD %d", InLodIndex);
		return false;
	}

	OutVertices.AddUninitialized(InDNAToSkelMeshMap->ImportDNAVtxToUEVtxIndex[InLodIndex][InDNAMeshIndex].Num());
	const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[InLodIndex];

	TArray<bool> VerticesSet;
	VerticesSet.Init(false, OutVertices.Num());

	int32 TotalNumSoftVertices = 0;
	for (const FSkelMeshSection& Section : LODModel.Sections)
	{
		TotalNumSoftVertices += Section.GetNumVertices();
	}

	for (const FSkelMeshSection& Section : LODModel.Sections)
	{
		const int32& DNAMeshIndex = InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex[InLodIndex][Section.GetVertexBufferIndex()];
		if (DNAMeshIndex == InDNAMeshIndex)
		{
			const int32 NumSoftVertices = Section.GetNumVertices();
			int32 VertexBufferIndex = Section.GetVertexBufferIndex();

			for (int32 VertexIndex = 0; VertexIndex < NumSoftVertices; VertexIndex++)
			{
				const int32& DNAVertexIndex = InDNAToSkelMeshMap->ImportVtxToDNAVtxIndex[InLodIndex][VertexBufferIndex++];

				if (DNAVertexIndex >= 0 && DNAVertexIndex < OutVertices.Num())
				{
					const FSoftSkinVertex& Vertex = Section.SoftVertices[VertexIndex];
					OutVertices[DNAVertexIndex] = FVector3f{ Vertex.Position.X, Vertex.Position.Y, Vertex.Position.Z };
					VerticesSet[DNAVertexIndex] = true;
				}
				else
				{
					return false;
				}
			}
		}
	}

	// Check all vertices have been set
	for (int32 V = 0; V < VerticesSet.Num(); ++V)
	{
		if (!VerticesSet[V])
		{
			return false;
		}
	}

	return true;
}

bool FMetaHumanSkeletalMeshUtils::GetUVCorrespondingStaticMeshVertices(
	const TNotNull<UStaticMesh*> InTemplateStaticMesh,
	int32 InLodIndex,
	const TSharedPtr<IDNAReader>& InArchetypeDNAReader,
	int32 InDNAMeshIndex,
	TArray<FVector3f>& OutVertices)
{
	OutVertices.Empty();

	FMeshDescription* MeshDescription = InTemplateStaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(InLodIndex);
	if (!MeshDescription)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Template mesh does not contain mesh description for Lod %d", InLodIndex);
		return false;
	}

	TArray<FVector2f> TemplateUVs;
	TArray<FVector3f> TemplateVertexPositions;
	TMap<FVector2f, TArray<UE::MetaHuman::DuplicateUVInfo>> DuplicateUVInfos;
	UE::MetaHuman::GetTemplateUVsAndPositions(*MeshDescription, nullptr, TemplateUVs, TemplateVertexPositions, DuplicateUVInfos);

	return UE::MetaHuman::GetUVCorrespondingVertices(TemplateUVs, TemplateVertexPositions, DuplicateUVInfos, InArchetypeDNAReader, InDNAMeshIndex, OutVertices);
}

bool FMetaHumanSkeletalMeshUtils::GetUVCorrespondingSkeletalMeshVertices(
	const TNotNull<USkeletalMesh*> InTemplateSkelMesh,
	int32 InLodIndex,
	const TNotNull<FDNAToSkelMeshMap*> InDNAToSkelMeshMap,
	const TSharedPtr<IDNAReader>& InArchetypeDNAReader,
	int32 InDNAMeshIndex,
	TArray<FVector3f>& OutVertices)
{
	OutVertices.Empty();

	FSkeletalMeshModel* ImportedModel = InTemplateSkelMesh->GetImportedModel();
	if (!ImportedModel || InLodIndex < 0 || InLodIndex >= ImportedModel->LODModels.Num())
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Template mesh does not contain LOD %d", InLodIndex);
		return false;
	}

	if (!InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex.IsValidIndex(InLodIndex))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "DNA-to-SkelMesh map does not contain a vertex mesh index mapping for LOD %d", InLodIndex);
		return false;
	}

	// Get UVs and positions from template mesh
	const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[InLodIndex];
	
	FMeshDescription MeshDescription;
	LODModel.GetMeshDescription(InTemplateSkelMesh, InLodIndex, MeshDescription);

	// Create a vertex id filter to only check vertices that map to the input DNA mesh index
	TSet<FVertexID> VertexIdsFilter;
	{
		TArray<uint32> SourceToTargetVertexMap;
		if (LODModel.GetRawPointIndices().Num() == LODModel.NumVertices)
		{
			SourceToTargetVertexMap.Reserve(LODModel.GetRawPointIndices().Num());

			for (const uint32 VertexIndex : LODModel.GetRawPointIndices())
			{
				SourceToTargetVertexMap.Add(VertexIndex);
			}
		}
		else
		{
			SourceToTargetVertexMap.Reserve(LODModel.NumVertices);
			for (uint32 Index = 0; Index < LODModel.NumVertices; Index++)
			{
				SourceToTargetVertexMap.Add(Index);
			}
		}

		for (const FSkelMeshSection& Section : LODModel.Sections)
		{
			const int32 DNAMeshIndex = InDNAToSkelMeshMap->ImportVtxToDNAMeshIndex[InLodIndex][Section.GetVertexBufferIndex()];
			if (DNAMeshIndex == InDNAMeshIndex)
			{
				const uint32 NumSoftVertices = Section.GetNumVertices();
				for (uint32 VertexIndex = 0; VertexIndex < NumSoftVertices; VertexIndex++)
				{
					const FSoftSkinVertex& SoftVertex = Section.SoftVertices[VertexIndex];
					const uint32 SourceVertexIndex = VertexIndex + Section.BaseVertexIndex;
					const uint32 TargetVertexIndex = SourceToTargetVertexMap[SourceVertexIndex];
					const FVertexID VertexID = FVertexID(TargetVertexIndex);
					VertexIdsFilter.Add(VertexID);
				}
			}
		}
	}

	TArray<FVector2f> TemplateUVs;
	TArray<FVector3f> TemplateVertexPositions;
	TMap<FVector2f, TArray<UE::MetaHuman::DuplicateUVInfo>> DuplicateUVInfos;
	UE::MetaHuman::GetTemplateUVsAndPositions(MeshDescription, &VertexIdsFilter, TemplateUVs, TemplateVertexPositions, DuplicateUVInfos);

	return UE::MetaHuman::GetUVCorrespondingVertices(TemplateUVs, TemplateVertexPositions, DuplicateUVInfos, InArchetypeDNAReader, InDNAMeshIndex, OutVertices);
}

USkeletalMesh* FMetaHumanSkeletalMeshUtils::GetSkeletalMeshAssetFromDNA(
	const TSharedPtr<IDNAReader>& InDNAReader, 
	const FString& InAssetPath, 
	const FString& InAssetName,
	USkeleton* InSkeleton)
{
	FDNAConfig DNAConfig = FDNAConfig::Legacy(ECoordinateSystemTransformPolicy::Transform);

	FInterchangeDnaModule& DNAImportModule = FInterchangeDnaModule::GetModule();
	if (USkeletalMesh* SkelMeshAsset = DNAImportModule.ImportSync(InAssetName, InAssetPath, InDNAReader, InSkeleton, DNAConfig))
	{
		// Interchange system doesn't make an asset transient when the transient path is supplied
		bool bIsTransientAsset = false;
		if (InAssetPath.Contains("Engine/Transient") || InAssetPath.Contains("Engine.Transient"))
		{
			SkelMeshAsset->GetPackage()->SetFlags(RF_Transient);
			bIsTransientAsset = true;
		}

		if (UE::MetaHuman::CVarRebuildMeshDescriptionAfterInterchange.GetValueOnAnyThread())
		{
			// This seems to clear any extra allocated data for blend shapes in the mesh description during the interchange calls
			UpdateMeshDescriptionFromLODModel(SkelMeshAsset);

			// This frees around 1.5GB of memory after importing the mesh from DNA. It is skipped for a transient asset
			// because the mesh returned here is only referenced from the stack and could be collected.
			if (!bIsTransientAsset)
			{
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}
		}

		return SkelMeshAsset;
	}

	return nullptr;
}

USkeletalMesh* FMetaHumanSkeletalMeshUtils::CreateArchetypeSkelMeshFromDNA(const EMetaHumanImportDNAType InImportDNAType, TSharedPtr<IDNAReader>& OutArchetypeDnaReader, USkeleton* InSkeleton)
{
	USkeletalMesh* SkelMeshAsset = nullptr;

	const FString DNAPath = FMetaHumanCommonDataUtils::GetArchetypeDNAPath(InImportDNAType);

	TArray<uint8> DNADataAsBuffer;
	if (FFileHelper::LoadFileToArray(DNADataAsBuffer, *DNAPath))
	{
		FString ArchetypeAssetName = GetTransientArchetypeMeshAssetName(InImportDNAType);
		OutArchetypeDnaReader = ReadDNAFromBuffer(&DNADataAsBuffer, EDNADataLayer::All);
		if (OutArchetypeDnaReader)
		{
			const FString UniqueAssetName = MakeUniqueObjectName(GetTransientPackage(), USkeletalMesh::StaticClass(), FName{ ArchetypeAssetName }, EUniqueObjectNameOptions::GloballyUnique).ToString();
			SkelMeshAsset = GetSkeletalMeshAssetFromDNA(OutArchetypeDnaReader, TEXT("/Engine/Transient"), UniqueAssetName, InSkeleton);
		}
	}

	return SkelMeshAsset;
}

FString FMetaHumanSkeletalMeshUtils::GetTransientArchetypeMeshAssetName(const EMetaHumanImportDNAType InImportDNAType)
{
	FString ArchetypeAssetName;
	switch (InImportDNAType)
	{
	case EMetaHumanImportDNAType::Face:
		ArchetypeAssetName = TEXT("Face");
		break;
	case EMetaHumanImportDNAType::Body:
		ArchetypeAssetName = TEXT("Body");
		break;
	case EMetaHumanImportDNAType::Combined:
		ArchetypeAssetName = TEXT("Combined");
		break;
	default:
		ArchetypeAssetName = TEXT("Default");
		break;
	}

	return ArchetypeAssetName;
}

void FMetaHumanSkeletalMeshUtils::PopulateSkelMeshData(TNotNull<USkeletalMesh*> InSkelMesh, TSharedPtr<IDNAReader> InDNAReader, bool bIsFaceMesh)
{
	FInterchangeDnaModule::GetModule().CreateAndAttachDNAToSkeletalMesh(InSkelMesh, InDNAReader);

	if (bIsFaceMesh)
	{
		EnableRecomputeTangents(InSkelMesh);
	}
	else
	{
		InSkelMesh->PostEditChange();
	}
}

void FMetaHumanSkeletalMeshUtils::PopulateSkelMeshData(TNotNull<USkeletalMesh*> InSkelMesh, TSharedPtr<IDNAReader> InDNAReader, bool bIsFaceMesh, FMaterialPolicy InFaceMaterialPolicy)
{
	FInterchangeDnaModule::GetModule().CreateAndAttachDNAToSkeletalMesh(InSkelMesh, InDNAReader);

	if (bIsFaceMesh)
	{
		InFaceMaterialPolicy(InSkelMesh->GetMaterials());
		EnableRecomputeTangents(InSkelMesh);
	}
	else
	{
		InSkelMesh->PostEditChange();
	}
}

