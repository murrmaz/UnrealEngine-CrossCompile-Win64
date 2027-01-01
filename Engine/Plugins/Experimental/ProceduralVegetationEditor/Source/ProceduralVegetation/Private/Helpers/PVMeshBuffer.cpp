// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Helpers/PVMeshBuffer.h"

#include "MeshDescriptionBuilder.h"
#include "ProceduralVegetationModule.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "ToDynamicMesh.h"
#include "VectorUtil.h"

#include "Async/ParallelFor.h"

#include "DynamicMesh/DynamicBoneAttribute.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"

#include "GeometryCollection/GeometryCollection.h"
#include "GeometryCollection/GeometryCollectionAlgo.h"

#include "ProfilingDebugging/CpuProfilerTrace.h"

#include "Utils/PVDynamicMeshVertexAttribute.h"

#if WITH_EDITOR
#include "Animation/Skeleton.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"

#include "Materials/MaterialInterface.h"

#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkinWeightProfile.h"

#include "StaticMeshEditorData.h"
#endif

namespace PV::Export
{
	namespace
	{
		// Iterations a worker must be given for the task overhead to pay for itself. Writing one int32 per
		// iteration is bound by memory bandwidth rather than compute, so it needs a much larger batch.
		constexpr int32 MinParallelBatchSize = 4096;
		constexpr int32 MinParallelFillBatchSize = 32768;

		// A valid binormal sign is always +/-1, but MeshDescription defaults the attribute to 0.0f and several
		// importers never author it. Leaking a 0 produces a zero bitangent at build time, which invalidates the
		// tangents of every other source merged into this buffer.
		float SanitizeBinormalSign(const double SourceSign)
		{
			return SourceSign < 0.0 ? -1.0f : 1.0f;
		}

		// Normals are covariant. FTransform cannot shear, so the inverse-transpose reduces to rotating the normal
		// pre-scaled by the reciprocal scale. This also flips the normal for mirroring transforms.
		FVector3d TransformNormal(const FQuat& Rotation, const FVector& InverseScale, const FVector3f& Normal)
		{
			return Rotation.RotateVector(InverseScale * FVector3d(Normal)).GetSafeNormal();
		}

		// Number of bones a source contributes, so serial layout and the parallel writer agree.
		int32 GetNumBonesToAdd(const bool bSourceHasBones, const int32 SourceBoneCount, const FAppendFromMeshOptions& Options)
		{
			if (Options.bCopyBones && bSourceHasBones)
			{
				return SourceBoneCount;
			}
			return Options.bCreateDefaultBoneHierarchy ? 1 : 0;
		}

		// Closest bone (by world-space location) among Bones[0, SearchLimit). INDEX_NONE if none.
		int32 FindClosestBoneIndex(const TArray<FPVMeshBone>& Bones, const int32 SearchLimit, const FVector& WorldLocation)
		{
			int32 ClosestIndex = INDEX_NONE;
			double MinDistanceSq = TNumericLimits<double>::Max();
			for (int32 BoneIndex = 0; BoneIndex < SearchLimit; ++BoneIndex)
			{
				const double DistanceSq = FVector::DistSquared(Bones[BoneIndex].BoneTransform.GetLocation(), WorldLocation);
				if (DistanceSq < MinDistanceSq)
				{
					MinDistanceSq = DistanceSq;
					ClosestIndex = BoneIndex;
				}
			}
			return ClosestIndex;
		}

		// Resolve the parent of a root bone. EffectiveRoot is the live target root (INDEX_NONE if none yet).
		int32 ResolveRootParent(
			const FAppendFromMeshOptions& Options,
			const int32 EffectiveRoot,
			const TArray<FPVMeshBone>& Bones,
			const int32 SearchLimit,
			const FVector& WorldLocation,
			const int32 BoneParentsEntry
		)
		{
			switch (Options.BoneParentCopyBehavior)
			{
			case EBoneParentCopyBehavior::CreateRootBones:
				return INDEX_NONE;
			case EBoneParentCopyBehavior::UseClosestBoneAsParent:
				return FindClosestBoneIndex(Bones, SearchLimit, WorldLocation);
			case EBoneParentCopyBehavior::UseBoneParents:
				return Options.GetParentBone(BoneParentsEntry);
			case EBoneParentCopyBehavior::UseRootBoneAsParent:
			default:
				return EffectiveRoot;
			}
		}

		// Bone transforms are stored world-space; bone poses are parent-relative.
		FTransform GetParentRelativeBoneTransform(const TArray<FPVMeshBone>& Bones, const FPVMeshBone& Bone)
		{
			const FTransform ParentWorld = Bone.BoneParent == INDEX_NONE ? FTransform::Identity : Bones[Bone.BoneParent].BoneTransform;
			return Bone.BoneTransform.GetRelativeTransform(ParentWorld);
		}

		// Presents FPVMeshBuffer through the source-mesh interface UE::Geometry::TToDynamicMesh expects. All ID
		// types are dense buffer indices: vertices, triangles, vertex instances (normals/tangents) and UV entries.
		class FPVMeshBufferSourceAdapter
		{
		public:
			using VertIDType = int32;
			using TriIDType = int32;
			using WedgeIDType = int32;
			using UVIDType = int32;
			using NormalIDType = int32;
			using ColorIDType = int32;

			FPVMeshBufferSourceAdapter(const FPVMeshBuffer& InBuffer, const bool bInCopyBones)
				: Buffer(InBuffer)
				, bCopyBones(bInCopyBones && InBuffer.HasBones() && InBuffer.NumBones() > 0)
			{
				FillIdentity(VertexIDs, Buffer.NumVertices());
				FillIdentity(TriangleIDs, Buffer.NumTriangles());
				FillIdentity(VertexInstanceIDs, Buffer.NumVertexInstances());
				for (int32 ChannelIndex = 0; ChannelIndex < Buffer.GetNumUVChannels(); ++ChannelIndex)
				{
					FillIdentity(UVIDs[ChannelIndex], Buffer.GetUVs(ChannelIndex).Num());
				}
			}

			int32 NumVerts() const { return VertexIDs.Num(); }
			int32 NumTris() const { return TriangleIDs.Num(); }
			int32 NumUVLayers() const { return Buffer.GetNumUVChannels(); }

			const TArray<VertIDType>& GetVertIDs() const { return VertexIDs; }
			FVector3d GetPosition(const VertIDType VertexID) const { return Buffer.GetVertices()[VertexID].Position; }

			const TArray<TriIDType>& GetTriIDs() const { return TriangleIDs; }

			bool GetTri(const TriIDType TriangleID, VertIDType& VertexID0, VertIDType& VertexID1, VertIDType& VertexID2) const
			{
				const UE::Geometry::FIndex3i& Indices = Buffer.GetTriangles()[TriangleID].Indices;
				VertexID0 = Indices.A;
				VertexID1 = Indices.B;
				VertexID2 = Indices.C;
				return true;
			}

			bool HasNormals() const { return true; }
			bool HasTangents() const { return true; }
			bool HasBiTangents() const { return true; }
			bool HasColors() const { return false; }

			void GetWedgeIDs(const TriIDType& TriangleID, WedgeIDType& WedgeID0, WedgeIDType& WedgeID1, WedgeIDType& WedgeID2) const
			{
				WedgeID0 = 3 * TriangleID;
				WedgeID1 = WedgeID0 + 1;
				WedgeID2 = WedgeID0 + 2;
			}

			FVector2f GetWedgeUV(const int32 LayerID, const WedgeIDType WedgeID) const
			{
				const int32 UVID = Buffer.GetTriangles()[WedgeID / 3].UVIndices[LayerID][WedgeID % 3];
				return UVID == IndexConstants::InvalidID ? FVector2f::ZeroVector : GetUV(LayerID, UVID);
			}

			// Only reached for corners the shared-attribute pass rejected, i.e. those with no vertex instance.
			FVector3f GetWedgeNormal(const WedgeIDType WedgeID) const
			{
				const int32 InstanceID = GetWedgeVertexInstance(WedgeID);
				return InstanceID == IndexConstants::InvalidID ? FVector3f::ZAxisVector : GetNormal(InstanceID);
			}

			FVector3f GetWedgeTangent(const WedgeIDType WedgeID) const
			{
				const int32 InstanceID = GetWedgeVertexInstance(WedgeID);
				return InstanceID == IndexConstants::InvalidID ? FVector3f::XAxisVector : GetTangent(InstanceID);
			}

			FVector3f GetWedgeBiTangent(const WedgeIDType WedgeID) const
			{
				const int32 InstanceID = GetWedgeVertexInstance(WedgeID);
				return InstanceID == IndexConstants::InvalidID ? FVector3f::YAxisVector : GetBiTangent(InstanceID);
			}

			FVector4f GetWedgeColor(const WedgeIDType WedgeID) const { return FVector4f::One(); }

			const TArray<UVIDType>& GetUVIDs(const int32 LayerID) const { return UVIDs[LayerID]; }

			FVector2f GetUV(const int32 LayerID, const UVIDType UVID) const
			{
				return FVector2f(Buffer.GetUVs(LayerID)[UVID]);
			}

			bool GetUVTri(const int32 LayerID, const TriIDType& TriangleID, UVIDType& UVID0, UVIDType& UVID1, UVIDType& UVID2) const
			{
				const UE::Geometry::FIndex3i& Indices = Buffer.GetTriangles()[TriangleID].UVIndices[LayerID];
				UVID0 = Indices.A;
				UVID1 = Indices.B;
				UVID2 = Indices.C;
				return !Indices.Contains(IndexConstants::InvalidID);
			}

			const TArray<NormalIDType>& GetNormalIDs() const { return VertexInstanceIDs; }
			const TArray<NormalIDType>& GetTangentIDs() const { return VertexInstanceIDs; }
			const TArray<NormalIDType>& GetBiTangentIDs() const { return VertexInstanceIDs; }

			FVector3f GetNormal(const NormalIDType InstanceID) const
			{
				return FVector3f(Buffer.GetVertexInstances()[InstanceID].Normal);
			}

			FVector3f GetTangent(const NormalIDType InstanceID) const
			{
				return FVector3f(GetTangentVector(InstanceID));
			}

			FVector3f GetBiTangent(const NormalIDType InstanceID) const
			{
				const FPVMeshVertexInstance& Instance = Buffer.GetVertexInstances()[InstanceID];
				return FVector3f(UE::Geometry::VectorUtil::Bitangent(Instance.Normal, GetTangentVector(InstanceID), Instance.Tangent.W));
			}

			bool GetNormalTri(const TriIDType& TriangleID, NormalIDType& ID0, NormalIDType& ID1, NormalIDType& ID2) const
			{
				const UE::Geometry::FIndex3i& Indices = Buffer.GetTriangles()[TriangleID].VertexInstanceIndices;
				ID0 = Indices.A;
				ID1 = Indices.B;
				ID2 = Indices.C;
				return !Indices.Contains(IndexConstants::InvalidID);
			}

			bool GetTangentTri(const TriIDType& TriangleID, NormalIDType& ID0, NormalIDType& ID1, NormalIDType& ID2) const
			{
				return GetNormalTri(TriangleID, ID0, ID1, ID2);
			}

			bool GetBiTangentTri(const TriIDType& TriangleID, NormalIDType& ID0, NormalIDType& ID1, NormalIDType& ID2) const
			{
				return GetNormalTri(TriangleID, ID0, ID1, ID2);
			}

			// The buffer has no colour slot, so HasColors() is false and none of these are reached.
			const TArray<ColorIDType>& GetColorIDs() const { return EmptyIDs; }
			FVector4f GetColor(const ColorIDType ID) const { checkNoEntry(); return FVector4f::One(); }

			bool GetColorTri(const TriIDType& TriangleID, ColorIDType& ID0, ColorIDType& ID1, ColorIDType& ID2) const
			{
				ID0 = ID1 = ID2 = IndexConstants::InvalidID;
				return false;
			}

			int32 NumWeightMapLayers() const { return 0; }
			float GetVertexWeight(const int32 WeightMapIndex, const int32 VertexID) const { checkNoEntry(); return 0.0f; }
			FName GetWeightMapName(const int32 WeightMapIndex) const { checkNoEntry(); return NAME_None; }

			int32 NumSkinWeightAttributes() const { return bCopyBones ? 1 : 0; }

			UE::AnimationCore::FBoneWeights GetVertexSkinWeight(const int32 SkinWeightAttributeIndex, const VertIDType VertexID) const
			{
				const FPVMeshVertex& Vertex = Buffer.GetVertices()[VertexID];

				// Normalisation is off so the quantised weights survive the round trip untouched.
				UE::AnimationCore::FBoneWeightsSettings Settings;
				Settings.SetNormalizeType(UE::AnimationCore::EBoneWeightNormalizeType::None);
				Settings.SetMaxWeightCount(MaxNumBoneInfluences);
				return UE::AnimationCore::FBoneWeights::Create(
					TArrayView<const UE::AnimationCore::FBoneWeight>(
						Vertex.Weights.GetData(),
						FMath::Clamp(Vertex.NumWeights, 0, MaxNumBoneInfluences)
					),
					Settings
				);
			}

			FName GetSkinWeightAttributeName(const int32 SkinWeightAttributeIndex) const
			{
				return FSkeletalMeshAttributes::DefaultSkinWeightProfileName;
			}

			int32 GetNumBones() const { return bCopyBones ? Buffer.NumBones() : 0; }
			FName GetBoneName(const int32 BoneIndex) const { return Buffer.GetBones()[BoneIndex].BoneName; }
			int32 GetBoneParentIndex(const int32 BoneIndex) const { return Buffer.GetBones()[BoneIndex].BoneParent; }
			FTransform GetBonePose(const int32 BoneIndex) const
			{
				return GetParentRelativeBoneTransform(Buffer.GetBones(), Buffer.GetBones()[BoneIndex]);
			}

			FVector4f GetBoneColor(const int32 BoneIndex) const { return FVector4f::One(); }

			int32 GetMaterialIndex(const TriIDType TriangleID) const { return Buffer.GetTriangles()[TriangleID].MaterialID; }

		private:
			static void FillIdentity(TArray<int32>& OutIDs, const int32 Count)
			{
				OutIDs.SetNumUninitialized(Count);

				int32* const IDs = OutIDs.GetData();
				ParallelForTemplate(
					TEXT("FPVMeshBufferSourceAdapter::FillIdentity"),
					Count,
					MinParallelFillBatchSize,
					[IDs](const int32 Index)
						{
							IDs[Index] = Index;
						}
				);
			}

			int32 GetWedgeVertexInstance(const WedgeIDType WedgeID) const
			{
				return Buffer.GetTriangles()[WedgeID / 3].VertexInstanceIndices[WedgeID % 3];
			}

			FVector3d GetTangentVector(const NormalIDType InstanceID) const
			{
				const FVector4d& Tangent = Buffer.GetVertexInstances()[InstanceID].Tangent;
				return FVector3d(Tangent.X, Tangent.Y, Tangent.Z);
			}

			const FPVMeshBuffer& Buffer;
			const bool bCopyBones;

			TArray<int32> VertexIDs;
			TArray<int32> TriangleIDs;
			TArray<int32> VertexInstanceIDs;
			TArray<int32> UVIDs[MaxNumUVChannels];
			TArray<int32> EmptyIDs;
		};
	}

#if WITH_EDITOR
	void FPVMeshBuffer::CopyToStaticMesh(const TObjectPtr<UStaticMesh> InStaticMesh, const int32 LODIndex, const bool bTransactional)
	{
		if (bTransactional)
		{
			InStaticMesh->SetFlags(RF_Transactional);
			InStaticMesh->Modify();
		}

		FStaticMeshEditorData& EditorData = InStaticMesh->GetPartial<FStaticMeshEditorData>();

		if (EditorData.GetNumSourceModels() == 0)
		{
			EditorData.SetNumSourceModels(1);
		}

		FMeshDescription* MeshDescription = EditorData.CreateMeshDescription(LODIndex);

		if (bTransactional)
		{
			EditorData.ModifyMeshDescription(LODIndex);
		}

		FCopyToMeshOptions Options;
		Options.bCopyBones = false;
		CopyToMeshDescription(MeshDescription, Options);

		UStaticMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUseHashAsGuid = true;
		CommitParams.bMarkPackageDirty = bTransactional;
		EditorData.CommitMeshDescription(LODIndex, CommitParams);

		InStaticMesh->GetStaticMaterials().Empty();
		for (const FSoftObjectPath& Material : UniqueMaterials)
		{
			InStaticMesh->AddMaterial(Cast<UMaterialInterface>(Material.TryLoad()));
		}
	}

	void FPVMeshBuffer::CopyToSkeletalMesh(const TObjectPtr<USkeletalMesh> InSkeletalMesh, const int32 LODIndex, const bool bTransactional)
	{
		if (bTransactional)
		{
			InSkeletalMesh->SetFlags(RF_Transactional);
			InSkeletalMesh->Modify();
		}

		{
			FReferenceSkeleton RefSkeleton;
			if (bHasBones)
			{
				FReferenceSkeletonModifier Modifier(RefSkeleton, InSkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
				for (const FPVMeshBone& Bone : Bones)
				{
					Modifier.Add(FMeshBoneInfo(Bone.BoneName, Bone.BoneName.ToString(), Bone.BoneParent),
						GetParentRelativeBoneTransform(Bones, Bone));
				}
			}
			InSkeletalMesh->SetRefSkeleton(RefSkeleton);
			InSkeletalMesh->CalculateInvRefMatrices();
		}

		if (InSkeletalMesh->GetNumSourceModels() == 0)
		{
			InSkeletalMesh->SetNumSourceModels(1);
		}
		if (InSkeletalMesh->GetLODInfo(0) == nullptr)
		{
			InSkeletalMesh->AddLODInfo();
		}

		FSkeletalMeshLODInfo& LODInfo = *InSkeletalMesh->GetLODInfo(0);
		LODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
		LODInfo.ReductionSettings.MaxNumOfTriangles = TNumericLimits<uint32>::Max();
		LODInfo.ReductionSettings.MaxNumOfTrianglesPercentage = TNumericLimits<uint32>::Max();
		LODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
		LODInfo.ReductionSettings.MaxNumOfVerts = TNumericLimits<uint32>::Max();
		LODInfo.ReductionSettings.MaxNumOfVertsPercentage = TNumericLimits<uint32>::Max();
		LODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;

		FMeshDescription* MeshDescription = InSkeletalMesh->CreateMeshDescription(LODIndex);

		if (bTransactional)
		{
			InSkeletalMesh->ModifyMeshDescription(LODIndex);
		}

		FCopyToMeshOptions Options;
		Options.bCopyBones = true;
		CopyToMeshDescription(MeshDescription, Options);

		InSkeletalMesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel);

		InSkeletalMesh->CommitMeshDescription(LODIndex);

		TArray<FSkeletalMaterial>& SkeletalMaterials = InSkeletalMesh->GetMaterials();
		SkeletalMaterials.Empty(UniqueMaterials.Num());
		for (const FSoftObjectPath& Material : UniqueMaterials)
		{
			FSkeletalMaterial SkeletalMaterial(Cast<UMaterialInterface>(Material.TryLoad()), Material.GetAssetFName());
			SkeletalMaterials.Emplace(MoveTemp(SkeletalMaterial));
		}

		InSkeletalMesh->InvalidateDeriveDataCacheGUID();
	}
#endif // WITH_EDITOR

	void FPVMeshBuffer::CopyToMeshDescription(FMeshDescription* InMeshDescription, const FCopyToMeshOptions& Options)
	{
		if (Options.bForceEmpty)
		{
			InMeshDescription->Empty();
		}

		FMeshDescriptionBuilder Builder;
		Builder.SetMeshDescription(InMeshDescription);
		Builder.EnablePolyGroups();
		Builder.SetNumUVLayers(NumUVChannels);

		Builder.SuspendMeshDescriptionIndexing();

		FStaticMeshAttributes Attributes(*InMeshDescription);
		TVertexInstanceAttributesRef<FVector3f> InstanceNormals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector4f> InstanceColors = Attributes.GetVertexInstanceColors();
		TVertexInstanceAttributesRef<FVector3f> InstanceTangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> InstanceBinormalSigns = Attributes.GetVertexInstanceBinormalSigns();

		const int32 VertexOffset = InMeshDescription->Vertices().Num();
		const int32 VertexInstanceOffset = InMeshDescription->VertexInstances().Num();

		Builder.ReserveNewVertices(Vertices.Num());

		for (const FPVMeshVertex& Vertex : Vertices)
		{
			Builder.AppendVertex(Vertex.Position);
		}

		for (const FPVMeshVertexInstance& VertexInstance : VertexInstances)
		{
			const FVertexInstanceID VertexInstanceID = Builder.AppendInstance(FVertexID(VertexOffset + VertexInstance.ParentVertex));
			InstanceNormals.Set(VertexInstanceID, FVector3f(VertexInstance.Normal));
			InstanceTangents.Set(VertexInstanceID, FVector4f(VertexInstance.Tangent));
			InstanceBinormalSigns.Set(VertexInstanceID, SanitizeBinormalSign(VertexInstance.Tangent.W));
			InstanceColors.Set(VertexInstanceID, FVector4f(1.0f, 1.0f, 1.0f, 0.0f));
		}

		TArray<FUVID> ChannelUVIDs[MaxNumUVChannels];
		for (int32 ChannelIndex = 0; ChannelIndex < NumUVChannels; ++ChannelIndex)
		{
			const TArray<FVector2d>& UVChannel = UVs[ChannelIndex];
			ChannelUVIDs[ChannelIndex].SetNumUninitialized(UVChannel.Num());
			for (int32 UVIndex = 0; UVIndex < UVChannel.Num(); ++UVIndex)
			{
				ChannelUVIDs[ChannelIndex][UVIndex] = Builder.AppendUV(FVector2D(UVChannel[UVIndex]), ChannelIndex);
			}
		}

		TArray<FPolygonGroupID> PolygonGroupsIDs;
		PolygonGroupsIDs.Init(INDEX_NONE, NumMaterials());
		for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials(); ++MaterialIndex)
		{
			PolygonGroupsIDs[MaterialIndex] = Builder.AppendPolygonGroup(UniqueMaterials[MaterialIndex].GetAssetFName());
		}

		for (const FPVMeshTriangle& Triangle : Triangles)
		{
			const FTriangleID TriangleID = Builder.AppendTriangle(
				FVertexInstanceID(VertexInstanceOffset + Triangle.VertexInstanceIndices.A),
				FVertexInstanceID(VertexInstanceOffset + Triangle.VertexInstanceIndices.B),
				FVertexInstanceID(VertexInstanceOffset + Triangle.VertexInstanceIndices.C),
				PolygonGroupsIDs[Triangle.MaterialID]
			);
			for (int32 ChannelIndex = 0; ChannelIndex < NumUVChannels; ++ChannelIndex)
			{
				const UE::Geometry::FIndex3i UVIndices = Triangle.UVIndices[ChannelIndex];
				if (!UVIndices.Contains(IndexConstants::InvalidID))
				{
					Builder.AppendUVTriangle(
						TriangleID,
						ChannelUVIDs[ChannelIndex][UVIndices.A],
						ChannelUVIDs[ChannelIndex][UVIndices.B],
						ChannelUVIDs[ChannelIndex][UVIndices.C],
						ChannelIndex
					);
				}
			}
		}

		if (bHasBones && Options.bCopyBones)
		{
			FSkeletalMeshAttributes SkeletalAttributes(*InMeshDescription);
			SkeletalAttributes.Register(true);
			const int32 BonesStart = SkeletalAttributes.GetNumBones();

			SkeletalAttributes.ReserveNewBones(Bones.Num());

			const FSkeletalMeshAttributes::FBoneNameAttributesRef BoneNames = SkeletalAttributes.GetBoneNames();
			const FSkeletalMeshAttributes::FBoneParentIndexAttributesRef BoneParentIndices = SkeletalAttributes.GetBoneParentIndices();
			const FSkeletalMeshAttributes::FBonePoseAttributesRef BonePoses = SkeletalAttributes.GetBonePoses();

			for (const FPVMeshBone& Bone : Bones)
			{
				const FBoneID BoneID = SkeletalAttributes.CreateBone();
				BoneNames.Set(BoneID, FName(Bone.BoneName));
				BoneParentIndices.Set(BoneID, Bone.BoneParent == INDEX_NONE ? INDEX_NONE : BonesStart + Bone.BoneParent);
				BonePoses.Set(BoneID, GetParentRelativeBoneTransform(Bones, Bone));
			}

			FSkinWeightsVertexAttributesRef VertexSkinWeights = SkeletalAttributes.GetVertexSkinWeights();
			for (int32 VertexIndex = 0; VertexIndex < Vertices.Num(); ++VertexIndex)
			{
				const FPVMeshVertex& Vertex = Vertices[VertexIndex];

				TStaticArray<UE::AnimationCore::FBoneWeight, MaxNumBoneInfluences> Weights = Vertex.Weights;
				for (int32 WeightIndex = 0; WeightIndex < Vertex.NumWeights; ++WeightIndex)
				{
					UE::AnimationCore::FBoneWeight& Weight = Weights[WeightIndex];
					Weight.SetBoneIndex(BonesStart + Weight.GetBoneIndex());
				}

				VertexSkinWeights.Set(
					FVertexID(VertexOffset + VertexIndex),
					TArrayView<const UE::AnimationCore::FBoneWeight>(Weights.GetData(), Vertex.NumWeights)
				);
			}
		}

		Builder.ResumeMeshDescriptionIndexing();
	}

	void FPVMeshBuffer::CopyToDynamicMesh(UE::Geometry::FDynamicMesh3& OutMesh, const FCopyToDynamicMeshOptions& Options) const
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FPVMeshBuffer::CopyToDynamicMesh);

		checkf(
			Options.bForceEmpty || (OutMesh.VertexCount() == 0 && OutMesh.TriangleCount() == 0),
			TEXT("CopyToDynamicMesh replaces the target mesh; set bForceEmpty to acknowledge discarding its contents.")
		);

		for (const TPair<FName, TConstArrayView<int32>>& VertexAttribute : Options.VertexIntAttributes)
		{
			checkf(
				VertexAttribute.Value.Num() == Vertices.Num(),
				TEXT("Vertex attribute '%s' holds %d values but the buffer has %d vertices."),
				*VertexAttribute.Key.ToString(),
				VertexAttribute.Value.Num(),
				Vertices.Num()
			);
		}

		const FPVMeshBufferSourceAdapter SourceAdapter(*this, Options.bCopyBones);
		auto GetTriangleMaterialID = [&SourceAdapter](const int32& TriangleID)
			{
				return SourceAdapter.GetMaterialIndex(TriangleID);
			};

		// Named local, not a temporary: the attribute pass below reads ToSrcVertIDMap.
		UE::Geometry::TToDynamicMesh<FPVMeshBufferSourceAdapter> Converter;
		Converter.Convert(OutMesh, SourceAdapter, GetTriangleMaterialID, GetTriangleMaterialID, Options.bCopyTangents);

		// Convert() clears the mesh and discards its attributes, so nothing may be attached before this point.
		for (const TPair<FName, TConstArrayView<int32>>& VertexAttribute : Options.VertexIntAttributes)
		{
			const PV::TDynamicMeshVertexAttributeDefinition<int32> Definition(VertexAttribute.Key);
			PV::TDynamicMeshVertexAttributeExt<int32>& Target = Definition.GetOrAttachAttribute(OutMesh);

			const TConstArrayView<int32> SourceValues = VertexAttribute.Value;
			const TArray<int32>& ToSourceVertex = Converter.ToSrcVertIDMap;
			ParallelForTemplate(
				TEXT("FPVMeshBuffer::CopyToDynamicMesh::VertexAttributes"),
				OutMesh.MaxVertexID(),
				MinParallelBatchSize,
				[&OutMesh, &Target, SourceValues, &ToSourceVertex](const int32 VertexID)
					{
						if (OutMesh.IsVertex(VertexID))
						{
							Target.SetValue(VertexID, SourceValues[ToSourceVertex[VertexID]]);
						}
					}
			);
		}

		if (OutMesh.VertexCount() != Vertices.Num() || OutMesh.TriangleCount() != Triangles.Num())
		{
			// FDynamicMesh3 cannot hold non-manifold edges, duplicate triangles or degenerates.
			UE_LOGF(LogProceduralVegetation, Warning,
				"CopyToDynamicMesh altered the topology: %d/%d vertices and %d/%d triangles. Non-manifold vertices were "
				"duplicated and duplicate or degenerate triangles dropped.",
				OutMesh.VertexCount(), Vertices.Num(), OutMesh.TriangleCount(), Triangles.Num());
		}
	}

	void FPVMeshBuffer::AppendFromMeshDescription(
		FMeshDescription* const InMeshDescription,
		const FAppendFromMeshOptions& Options
	)
	{
		check(InMeshDescription);
		check(Options.InstanceMaterials.Num() == 1);

		const FStaticMeshConstAttributes StaticAttributes(*InMeshDescription);

		const FTransform Transform = Options.GetTransform();
		const FQuat Rotation = Transform.GetRotation();
		const FVector InverseScale = FTransform::GetSafeScaleReciprocal(Transform.GetScale3D());

		// A mirroring transform reverses triangle orientation and swaps the handedness of the tangent frame.
		const bool bIsMirrored = Transform.GetDeterminant() < 0.0;
		const float BinormalSignScale = bIsMirrored ? -1.0f : 1.0f;
		const int32 Corner1 = bIsMirrored ? 2 : 1;
		const int32 Corner2 = bIsMirrored ? 1 : 2;

		const int32 SourceUVChannels = FMath::Min(InMeshDescription->GetNumUVElementChannels(), MaxNumUVChannels);
		NumUVChannels = FMath::Max(SourceUVChannels, NumUVChannels);

		const TVertexAttributesConstRef<FVector3f> VertexPositions = StaticAttributes.GetVertexPositions();
		const TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceNormals = StaticAttributes.GetVertexInstanceNormals();
		const TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceTangents = StaticAttributes.GetVertexInstanceTangents();
		const TVertexInstanceAttributesConstRef<float> VertexInstanceBinormalSigns = StaticAttributes.GetVertexInstanceBinormalSigns();
		const TVertexInstanceAttributesConstRef<FVertexID> VertexInstanceIDs = StaticAttributes.GetVertexInstanceVertexIndices();
		const TTriangleAttributesConstRef<FPolygonGroupID> TrianglePolygonGroups = StaticAttributes.GetTrianglePolygonGroupIndices();
		const TTriangleAttributesConstRef<TArrayView<FUVID>> TriangleUVIndices = StaticAttributes.GetTriangleUVIndices();
		const TTriangleAttributesConstRef<TArrayView<FVertexInstanceID>> TriangleVertexInstanceIDs = StaticAttributes.
			GetTriangleVertexInstanceIndices();

		const int32 VertexOffset = Vertices.Num();
		Vertices.SetNum(VertexOffset + InMeshDescription->Vertices().Num());
		const int32 VertexInstanceOffset = VertexInstances.Num();
		VertexInstances.SetNum(VertexInstanceOffset + InMeshDescription->VertexInstances().Num());
		const int32 TriangleOffset = Triangles.Num();
		Triangles.SetNum(TriangleOffset + InMeshDescription->Triangles().Num());

		TArray<TArray<int32>> UVIDToIndex;
		UVIDToIndex.SetNum(SourceUVChannels);
		for (int32 SourceChannelIndex = 0; SourceChannelIndex < SourceUVChannels; ++SourceChannelIndex)
		{
			const FUVArray& SourceUVElements = InMeshDescription->UVs(SourceChannelIndex);
			const TUVAttributesConstRef<FVector2f> SourceUVCoordinates = StaticAttributes.GetUVCoordinates(SourceChannelIndex);

			TArray<int32>& IDMap = UVIDToIndex[SourceChannelIndex];
			IDMap.SetNumUninitialized(SourceUVElements.GetArraySize());
			int32 UVOffset = UVs[SourceChannelIndex].Num();
			UVs[SourceChannelIndex].SetNum(UVOffset + SourceUVElements.Num());
			for (const FUVID UVID : SourceUVElements.GetElementIDs())
			{
				IDMap[UVID] = UVOffset;
				UVs[SourceChannelIndex][UVOffset++] = FVector2d(SourceUVCoordinates[UVID]);
			}
		}

		TArray<int32> VertexIDToIndex;
		VertexIDToIndex.SetNum(InMeshDescription->Vertices().GetArraySize());
		int32 VertexIdx = VertexOffset;
		for (const FVertexID VertexID : InMeshDescription->Vertices().GetElementIDs())
		{
			FPVMeshVertex& Vertex = Vertices[VertexIdx];
			Vertex.Position = Transform.TransformPosition(FVector3d(VertexPositions[VertexID]));
			Vertex.NumWeights = 0;
			VertexIDToIndex[VertexID] = VertexIdx++;
		}

		TArray<int32> VertexInstanceIDToIndex;
		VertexInstanceIDToIndex.SetNum(InMeshDescription->VertexInstances().GetArraySize());
		int32 VertexInstanceIdx = VertexInstanceOffset;
		for (const FVertexInstanceID VertexInstanceID : InMeshDescription->VertexInstances().GetElementIDs())
		{
			FPVMeshVertexInstance& Instance = VertexInstances[VertexInstanceIdx];
			Instance.Normal = TransformNormal(Rotation, InverseScale, VertexInstanceNormals[VertexInstanceID]);
			Instance.Tangent = Transform.TransformVector(FVector3d(VertexInstanceTangents[VertexInstanceID])).GetSafeNormal();
			Instance.Tangent.W = SanitizeBinormalSign(VertexInstanceBinormalSigns[VertexInstanceID]) * BinormalSignScale;
			Instance.ParentVertex = VertexIDToIndex[VertexInstanceIDs[VertexInstanceID]];
			VertexInstanceIDToIndex[VertexInstanceID] = VertexInstanceIdx++;
		}

		const TArray<FSoftObjectPath>& InstanceMaterials = Options.GetMaterials();
		TArray<int32> PolygonGroupToMaterialID;
		PolygonGroupToMaterialID.SetNum(InMeshDescription->PolygonGroups().GetArraySize());
		for (const FPolygonGroupID PolygonGroupID : InMeshDescription->PolygonGroups().GetElementIDs())
		{
			check(InstanceMaterials.IsValidIndex(PolygonGroupID));
			PolygonGroupToMaterialID[PolygonGroupID] = AddUniqueMaterial(InstanceMaterials[PolygonGroupID]);
		}

		int32 TriangleIdx = TriangleOffset;
		for (const FTriangleID TriangleID : InMeshDescription->Triangles().GetElementIDs())
		{
			const TArrayView<const FVertexInstanceID>& TriangleIndices = TriangleVertexInstanceIDs[TriangleID];
			check(TriangleIndices.Num() == 3);

			FPVMeshTriangle& Triangle = Triangles[TriangleIdx++];
			Triangle.VertexInstanceIndices = UE::Geometry::FIndex3i(
				VertexInstanceIDToIndex[TriangleIndices[0]],
				VertexInstanceIDToIndex[TriangleIndices[Corner1]],
				VertexInstanceIDToIndex[TriangleIndices[Corner2]]
			);
			Triangle.Indices = UE::Geometry::FIndex3i(
				VertexIDToIndex[VertexInstanceIDs[TriangleIndices[0]]],
				VertexIDToIndex[VertexInstanceIDs[TriangleIndices[Corner1]]],
				VertexIDToIndex[VertexInstanceIDs[TriangleIndices[Corner2]]]
			);
			Triangle.MaterialID = PolygonGroupToMaterialID[TrianglePolygonGroups[TriangleID]];
			const int32 NumChannels = FMath::Min(MaxNumUVChannels, TriangleUVIndices.GetNumChannels());
			for (int32 ChannelIndex = 0; ChannelIndex < NumChannels; ++ChannelIndex)
			{
				const TArrayView<const FUVID> UVIDs = TriangleUVIndices.Get(TriangleID, ChannelIndex);
				check(UVIDs.Num() == 3);
				Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i(
					UVIDs[0] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[0]] : IndexConstants::InvalidID,
					UVIDs[Corner1] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[Corner1]] : IndexConstants::InvalidID,
					UVIDs[Corner2] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[Corner2]] : IndexConstants::InvalidID
				);
			}
			for (int32 ChannelIndex = NumChannels; ChannelIndex < MaxNumUVChannels; ++ChannelIndex)
			{
				Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i::Invalid();
			}
		}

		if (bHasBones)
		{
			const FSkeletalMeshAttributesShared SkeletalAttributes(*InMeshDescription);
			const bool bSourceHasBones = SkeletalAttributes.HasBones() && SkeletalAttributes.GetNumBones() > 0;
			const int32 BoneOffset = Bones.Num();
			const int32 SearchLimit = BoneOffset;
			const int32 RootSnapshot = GetRootBoneIndex();
			constexpr int32 BoneParentsEntry = 0;

			const int32 NumBonesToAdd = GetNumBonesToAdd(bSourceHasBones, SkeletalAttributes.GetNumBones(), Options);
			if (NumBonesToAdd > 0)
			{
				Bones.SetNum(BoneOffset + NumBonesToAdd);
			}

			int32 VertexParentBoneIndex = INDEX_NONE;
			if (Options.bCopyBones && bSourceHasBones)
			{
				const TMeshAttributesConstRef<FBoneID, FName> BoneNames = SkeletalAttributes.GetBoneNames();
				const TMeshAttributesConstRef<FBoneID, int32> BoneParentIndices = SkeletalAttributes.GetBoneParentIndices();
				const TMeshAttributesConstRef<FBoneID, FTransform> BonePoses = SkeletalAttributes.GetBonePoses();

				int32 EffectiveRoot = RootSnapshot;
				int32 LocalIndex = 0;
				for (const FBoneID BoneID : SkeletalAttributes.Bones().GetElementIDs())
				{
					const int32 DstIndex = BoneOffset + LocalIndex++;
					FPVMeshBone& Bone = Bones[DstIndex];
					Bone.BoneName = *(Options.BoneNamePrefix + BoneNames[BoneID].ToString());

					const int32 SourceParent = BoneParentIndices[BoneID];
					const FTransform ParentWorld = SourceParent == INDEX_NONE ? Transform : Bones[BoneOffset + SourceParent].BoneTransform;
					Bone.BoneTransform = FTransform(BonePoses[BoneID]) * ParentWorld;

					if (SourceParent == INDEX_NONE)
					{
						Bone.BoneParent = ResolveRootParent(
							Options,
							EffectiveRoot,
							Bones,
							SearchLimit,
							Bone.BoneTransform.GetLocation(),
							BoneParentsEntry
						);
					}
					else
					{
						Bone.BoneParent = BoneOffset + SourceParent;
					}

					if (Bone.BoneParent == INDEX_NONE && EffectiveRoot == INDEX_NONE)
					{
						EffectiveRoot = DstIndex;
					}
				}

				const FSkinWeightsVertexAttributesConstRef SkinWeights = SkeletalAttributes.GetVertexSkinWeights();
				if (SkinWeights.IsValid())
				{
					for (const FVertexID VertexID : InMeshDescription->Vertices().GetElementIDs())
					{
						FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
						const FVertexBoneWeightsConst BoneWeights = SkinWeights.Get(VertexID);
						Vertex.NumWeights = FMath::Min(BoneWeights.Num(), MaxNumBoneInfluences);
						for (int32 Index = 0; Index < Vertex.NumWeights; ++Index)
						{
							UE::AnimationCore::FBoneWeight Weight = BoneWeights[Index];
							Weight.SetBoneIndex(BoneOffset + Weight.GetBoneIndex());
							Vertex.Weights[Index] = Weight;
						}
					}
				}
			}
			else if (Options.bCreateDefaultBoneHierarchy)
			{
				FPVMeshBone& Bone = Bones[BoneOffset];
				Bone.BoneName = *(Options.BoneNamePrefix + FString::Printf(TEXT("_%d"), BoneOffset));
				Bone.BoneParent = ResolveRootParent(Options, RootSnapshot, Bones, SearchLimit, Transform.GetLocation(), BoneParentsEntry);
				Bone.BoneTransform = Transform;
				VertexParentBoneIndex = BoneOffset;
			}
			else
			{
				VertexParentBoneIndex = ResolveRootParent(Options, RootSnapshot, Bones, SearchLimit, Transform.GetLocation(), BoneParentsEntry);
			}

			if (!(Options.bCopyBones && bSourceHasBones) && VertexParentBoneIndex != INDEX_NONE)
			{
				for (const FVertexID VertexID : InMeshDescription->Vertices().GetElementIDs())
				{
					FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
					Vertex.NumWeights = 1;
					Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(VertexParentBoneIndex), 1.0f);
				}
			}
		}
	}

	void FPVMeshBuffer::AppendFromMeshDescriptions(
		const TArray<TSharedPtr<FMeshDescription>>& InMeshDescriptions,
		const FAppendFromMeshOptions& Options
	)
	{
		const int32 NumMeshes = InMeshDescriptions.Num();
		check(NumMeshes == Options.InstanceTransforms.Num());
		check(NumMeshes == Options.InstanceMaterials.Num());

		TArray<int32> VertexStart;
		VertexStart.SetNumUninitialized(NumMeshes);
		TArray<int32> VertexInstanceStart;
		VertexInstanceStart.SetNumUninitialized(NumMeshes);
		TArray<int32> TriangleStart;
		TriangleStart.SetNumUninitialized(NumMeshes);
		TArray<int32> BoneStart;
		BoneStart.SetNumUninitialized(NumMeshes);
		TArray<TStaticArray<int32, MaxNumUVChannels>> UVStart;
		UVStart.SetNumUninitialized(NumMeshes);

		TArray<TArray<int32>> PerMeshPolygonGroupToMaterialID;
		PerMeshPolygonGroupToMaterialID.SetNum(NumMeshes);

		const int32 InitialBoneCount = Bones.Num();
		const int32 RootSnapshot = GetRootBoneIndex();

		int32 VertexCount = Vertices.Num();
		int32 VertexInstanceCount = VertexInstances.Num();
		int32 TriangleCount = Triangles.Num();
		int32 BoneCount = InitialBoneCount;
		int32 UVCount[MaxNumUVChannels] = {};
		for (int32 ChannelIndex = 0; ChannelIndex < MaxNumUVChannels; ++ChannelIndex)
		{
			UVCount[ChannelIndex] = UVs[ChannelIndex].Num();
		}

		int32 TotalUVChannels = NumUVChannels;

		for (int32 MeshIndex = 0; MeshIndex < NumMeshes; ++MeshIndex)
		{
			const TSharedPtr<FMeshDescription>& MeshDescription = InMeshDescriptions[MeshIndex];
			if (!MeshDescription)
			{
				continue;
			}

			VertexStart[MeshIndex] = VertexCount;
			VertexInstanceStart[MeshIndex] = VertexInstanceCount;
			TriangleStart[MeshIndex] = TriangleCount;
			BoneStart[MeshIndex] = BoneCount;

			VertexCount += MeshDescription->Vertices().Num();
			VertexInstanceCount += MeshDescription->VertexInstances().Num();
			TriangleCount += MeshDescription->Triangles().Num();
			TotalUVChannels = FMath::Max(TotalUVChannels, MeshDescription->GetNumUVElementChannels());

			TArray<int32>& PolygonGroupToMaterialID = PerMeshPolygonGroupToMaterialID[MeshIndex];
			PolygonGroupToMaterialID.SetNum(MeshDescription->PolygonGroups().GetArraySize());
			const TArray<FSoftObjectPath>& InstanceMaterials = Options.GetMaterials(MeshIndex);
			for (const FPolygonGroupID PolygonGroupID : MeshDescription->PolygonGroups().GetElementIDs())
			{
				check(InstanceMaterials.IsValidIndex(PolygonGroupID));
				PolygonGroupToMaterialID[PolygonGroupID] = AddUniqueMaterial(InstanceMaterials[PolygonGroupID]);
			}

			if (bHasBones)
			{
				const FSkeletalMeshAttributesShared SkeletalAttributes(*MeshDescription);
				const bool bSourceHasBones = SkeletalAttributes.HasBones() && SkeletalAttributes.GetNumBones() > 0;
				BoneCount += GetNumBonesToAdd(bSourceHasBones, SkeletalAttributes.GetNumBones(), Options);
			}
		}

		NumUVChannels = FMath::Min(TotalUVChannels, MaxNumUVChannels);

		for (int32 MeshIndex = 0; MeshIndex < NumMeshes; ++MeshIndex)
		{
			const TSharedPtr<FMeshDescription>& MeshDescription = InMeshDescriptions[MeshIndex];
			if (!MeshDescription)
			{
				continue;
			}
			for (int32 ChannelIndex = 0; ChannelIndex < NumUVChannels; ++ChannelIndex)
			{
				UVStart[MeshIndex][ChannelIndex] = UVCount[ChannelIndex];
				UVCount[ChannelIndex] += ChannelIndex < MeshDescription->GetNumUVElementChannels() ? MeshDescription->UVs(ChannelIndex).Num() : 0;
			}
		}

		Vertices.SetNum(VertexCount);
		VertexInstances.SetNum(VertexInstanceCount);
		Triangles.SetNum(TriangleCount);
		for (int32 ChannelIndex = 0; ChannelIndex < NumUVChannels; ++ChannelIndex)
		{
			UVs[ChannelIndex].SetNum(UVCount[ChannelIndex]);
		}
		if (BoneCount > InitialBoneCount)
		{
			Bones.SetNum(BoneCount);
		}

		ParallelFor(
			NumMeshes,
			[&](const int32 MeshIndex)
				{
					const TSharedPtr<FMeshDescription>& MeshDescription = InMeshDescriptions[MeshIndex];
					if (!MeshDescription)
					{
						return;
					}

					const FTransform Transform = Options.GetTransform(MeshIndex);
					const FQuat Rotation = Transform.GetRotation();
					const FVector InverseScale = FTransform::GetSafeScaleReciprocal(Transform.GetScale3D());

					// A mirroring transform reverses triangle orientation and swaps the handedness of the tangent frame.
					const bool bIsMirrored = Transform.GetDeterminant() < 0.0;
					const float BinormalSignScale = bIsMirrored ? -1.0f : 1.0f;
					const int32 Corner1 = bIsMirrored ? 2 : 1;
					const int32 Corner2 = bIsMirrored ? 1 : 2;
					
					const FStaticMeshConstAttributes StaticAttributes(*MeshDescription);

					const TVertexAttributesConstRef<FVector3f> VertexPositions = StaticAttributes.GetVertexPositions();
					const TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceNormals = StaticAttributes.GetVertexInstanceNormals();
					const TVertexInstanceAttributesConstRef<FVector3f> VertexInstanceTangents = StaticAttributes.GetVertexInstanceTangents();
					const TVertexInstanceAttributesConstRef<float> VertexInstanceBinormalSigns = StaticAttributes.GetVertexInstanceBinormalSigns();
					const TVertexInstanceAttributesConstRef<FVertexID> VertexInstanceIDs = StaticAttributes.GetVertexInstanceVertexIndices();
					const TTriangleAttributesConstRef<FPolygonGroupID> TrianglePolygonGroups = StaticAttributes.GetTrianglePolygonGroupIndices();
					const TTriangleAttributesConstRef<TArrayView<FUVID>> TriangleUVIndices = StaticAttributes.GetTriangleUVIndices();
					const TTriangleAttributesConstRef<TArrayView<FVertexInstanceID>> TriangleVertexInstanceIDs = StaticAttributes.
						GetTriangleVertexInstanceIndices();

					TArray<int32> VertexIDToIndex;
					VertexIDToIndex.SetNum(MeshDescription->Vertices().GetArraySize());
					int32 VertexIdx = VertexStart[MeshIndex];
					for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
					{
						FPVMeshVertex& Vertex = Vertices[VertexIdx];
						Vertex.Position = Transform.TransformPosition(FVector3d(VertexPositions[VertexID]));
						Vertex.NumWeights = 0;
						VertexIDToIndex[VertexID] = VertexIdx++;
					}

					TArray<int32> VertexInstanceIDToIndex;
					VertexInstanceIDToIndex.SetNum(MeshDescription->VertexInstances().GetArraySize());
					int32 VertexInstanceIdx = VertexInstanceStart[MeshIndex];
					for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
					{
						FPVMeshVertexInstance& Instance = VertexInstances[VertexInstanceIdx];
						Instance.Normal = TransformNormal(Rotation, InverseScale, VertexInstanceNormals[VertexInstanceID]);
						Instance.Tangent = Transform.TransformVector(FVector3d(VertexInstanceTangents[VertexInstanceID])).GetSafeNormal();
						Instance.Tangent.W = SanitizeBinormalSign(VertexInstanceBinormalSigns[VertexInstanceID]) * BinormalSignScale;
						Instance.ParentVertex = VertexIDToIndex[VertexInstanceIDs[VertexInstanceID]];
						VertexInstanceIDToIndex[VertexInstanceID] = VertexInstanceIdx++;
					}

					TArray<int32> UVIDToIndex[MaxNumUVChannels];
					const int32 NumChannels = FMath::Min(MaxNumUVChannels, MeshDescription->GetNumUVElementChannels());
					for (int32 SourceChannelIndex = 0; SourceChannelIndex < NumChannels; ++SourceChannelIndex)
					{
						const FUVArray& SourceUVElements = MeshDescription->UVs(SourceChannelIndex);
						const TUVAttributesConstRef<FVector2f> SourceUVCoordinates = StaticAttributes.GetUVCoordinates(SourceChannelIndex);

						TArray<int32>& IDMap = UVIDToIndex[SourceChannelIndex];
						IDMap.SetNumUninitialized(SourceUVElements.GetArraySize());
						int32 UVOffset = UVStart[MeshIndex][SourceChannelIndex];
						for (const FUVID UVID : SourceUVElements.GetElementIDs())
						{
							IDMap[UVID] = UVOffset;
							UVs[SourceChannelIndex][UVOffset++] = FVector2d(SourceUVCoordinates[UVID]);
						}
					}

					const TArray<int32>& PolygonGroupToMaterialID = PerMeshPolygonGroupToMaterialID[MeshIndex];

					int32 TriangleIdx = TriangleStart[MeshIndex];
					for (const FTriangleID TriangleID : MeshDescription->Triangles().GetElementIDs())
					{
						const TArrayView<const FVertexInstanceID>& TriangleIndices = TriangleVertexInstanceIDs[TriangleID];

						FPVMeshTriangle& Triangle = Triangles[TriangleIdx++];
						Triangle.VertexInstanceIndices = UE::Geometry::FIndex3i(
							VertexInstanceIDToIndex[TriangleIndices[0]],
							VertexInstanceIDToIndex[TriangleIndices[Corner1]],
							VertexInstanceIDToIndex[TriangleIndices[Corner2]]
						);
						Triangle.Indices = UE::Geometry::FIndex3i(
							VertexIDToIndex[VertexInstanceIDs[TriangleIndices[0]]],
							VertexIDToIndex[VertexInstanceIDs[TriangleIndices[Corner1]]],
							VertexIDToIndex[VertexInstanceIDs[TriangleIndices[Corner2]]]
						);

						Triangle.MaterialID = PolygonGroupToMaterialID[TrianglePolygonGroups[TriangleID]];
						const int32 NumTriangleUVChannels = FMath::Min(MaxNumUVChannels, TriangleUVIndices.GetNumChannels());
						for (int32 ChannelIndex = 0; ChannelIndex < NumTriangleUVChannels; ++ChannelIndex)
						{
							const TArrayView<const FUVID> UVIDs = TriangleUVIndices.Get(TriangleID, ChannelIndex);
							check(UVIDs.Num() == 3);
							Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i(
								UVIDs[0] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[0]] : 0,
								UVIDs[Corner1] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[Corner1]] : 0,
								UVIDs[Corner2] != IndexConstants::InvalidID ? UVIDToIndex[ChannelIndex][UVIDs[Corner2]] : 0
							);
						}
						for (int32 ChannelIndex = NumTriangleUVChannels; ChannelIndex < MaxNumUVChannels; ++ChannelIndex)
						{
							Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i::Invalid();
						}
					}

					if (bHasBones)
					{
						const FSkeletalMeshAttributesShared SkeletalAttributes(*MeshDescription);
						const bool bSourceHasBones = SkeletalAttributes.HasBones() && SkeletalAttributes.GetNumBones() > 0;
						const int32 BoneOffset = BoneStart[MeshIndex];

						int32 VertexParentBoneIndex = INDEX_NONE;
						if (Options.bCopyBones && bSourceHasBones)
						{
							const TMeshAttributesConstRef<FBoneID, FName> BoneNames = SkeletalAttributes.GetBoneNames();
							const TMeshAttributesConstRef<FBoneID, int32> BoneParentIndices = SkeletalAttributes.GetBoneParentIndices();
							const TMeshAttributesConstRef<FBoneID, FTransform> BonePoses = SkeletalAttributes.GetBonePoses();

							int32 EffectiveRoot = RootSnapshot;
							int32 LocalIndex = 0;
							for (const FBoneID BoneID : SkeletalAttributes.Bones().GetElementIDs())
							{
								const int32 DstIndex = BoneOffset + LocalIndex++;
								FPVMeshBone& Bone = Bones[DstIndex];
								Bone.BoneName = *(Options.BoneNamePrefix + BoneNames[BoneID].ToString());

								const int32 SourceParent = BoneParentIndices[BoneID];
								const FTransform ParentWorld = SourceParent == INDEX_NONE
									? Transform
									: Bones[BoneOffset + SourceParent].BoneTransform;
								Bone.BoneTransform = FTransform(BonePoses[BoneID]) * ParentWorld;

								if (SourceParent == INDEX_NONE)
								{
									Bone.BoneParent = ResolveRootParent(
										Options,
										EffectiveRoot,
										Bones,
										InitialBoneCount,
										Bone.BoneTransform.GetLocation(),
										MeshIndex
									);
								}
								else
								{
									Bone.BoneParent = BoneOffset + SourceParent;
								}

								if (Bone.BoneParent == INDEX_NONE && EffectiveRoot == INDEX_NONE)
								{
									EffectiveRoot = DstIndex;
								}
							}

							const FSkinWeightsVertexAttributesConstRef SkinWeights = SkeletalAttributes.GetVertexSkinWeights();
							if (SkinWeights.IsValid())
							{
								for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
								{
									FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
									const FVertexBoneWeightsConst BoneWeights = SkinWeights.Get(VertexID);
									Vertex.NumWeights = FMath::Min(BoneWeights.Num(), MaxNumBoneInfluences);
									for (int32 Index = 0; Index < Vertex.NumWeights; ++Index)
									{
										UE::AnimationCore::FBoneWeight Weight = BoneWeights[Index];
										Weight.SetBoneIndex(BoneOffset + Weight.GetBoneIndex());
										Vertex.Weights[Index] = Weight;
									}
								}
							}
						}
						else if (Options.bCreateDefaultBoneHierarchy)
						{
							FPVMeshBone& Bone = Bones[BoneOffset];
							Bone.BoneName = *(Options.BoneNamePrefix + FString::Printf(TEXT("_%d"), BoneOffset));
							Bone.BoneParent = ResolveRootParent(Options, RootSnapshot, Bones, InitialBoneCount, Transform.GetLocation(), MeshIndex);
							Bone.BoneTransform = Transform;
							VertexParentBoneIndex = BoneOffset;
						}
						else
						{
							VertexParentBoneIndex = ResolveRootParent(Options, RootSnapshot, Bones, InitialBoneCount, Transform.GetLocation(),
								MeshIndex);
						}

						if (!(Options.bCopyBones && bSourceHasBones) && VertexParentBoneIndex != INDEX_NONE)
						{
							for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
							{
								FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
								Vertex.NumWeights = 1;
								Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(VertexParentBoneIndex), 1.0f);
							}
						}
					}
				}
		);
	}

	void FPVMeshBuffer::AppendFromGeometryCollection(
		const FGeometryCollection& InCollection,
		const FAppendFromMeshOptions& Options
	)
	{
		check(Options.InstanceMaterials.Num() == 1);

		const FTransform Transform = Options.GetTransform();
		const FQuat Rotation = Transform.GetRotation();
		const FVector InverseScale = FTransform::GetSafeScaleReciprocal(Transform.GetScale3D());

		const int32 NumVerts = InCollection.Vertex.Num();
		const int32 NumFaces = InCollection.Indices.Num();
		const int32 NumTransforms = InCollection.Transform.Num();

		const bool bSourceHasBones = NumTransforms > 0 && InCollection.BoneMap.Num() == NumVerts;

		const int32 VertexOffset = Vertices.Num();
		const int32 VertexInstanceOffset = VertexInstances.Num();
		int32 UVOffsets[MaxNumUVChannels];

		NumUVChannels = FMath::Min(FMath::Max(InCollection.NumUVLayers(), NumUVChannels), MaxNumUVChannels);
		for (int32 ChannelIndex = 0; ChannelIndex < NumUVChannels; ++ChannelIndex)
		{
			UVOffsets[ChannelIndex] = UVs[ChannelIndex].Num();
			UVs[ChannelIndex].SetNum(UVOffsets[ChannelIndex] + NumVerts);
		}

		const int32 TriangleOffset = Triangles.Num();
		const int32 BoneOffset = Bones.Num();

		Vertices.SetNum(VertexOffset + NumVerts);
		VertexInstances.SetNum(VertexInstanceOffset + NumVerts);
		Triangles.SetNum(TriangleOffset + NumFaces);

		ParallelFor(NumVerts, [&](const int32 VertexIndex)
			{
				FPVMeshVertex& Vertex = Vertices[VertexOffset + VertexIndex];
				Vertex.Position = Transform.TransformPosition(FVector3d(InCollection.Vertex[VertexIndex]));
				Vertex.NumWeights = 0;

				FPVMeshVertexInstance& Instance = VertexInstances[VertexInstanceOffset + VertexIndex];
				Instance.ParentVertex = VertexOffset + VertexIndex;
				Instance.Normal = TransformNormal(Rotation, InverseScale, InCollection.Normal[VertexIndex]);
				Instance.Tangent = Transform.TransformVector(FVector3d(InCollection.TangentU[VertexIndex])).GetSafeNormal();
				Instance.Tangent.W = 1.0f;
			}
		);

		ParallelFor(NumUVChannels, [&](const int32 UVChannelIndex)
			{
				TArray<FVector2d>& UVChannel = GetUVs(UVChannelIndex);
				if (const TManagedArray<FVector2f>* const CurrentUVLayer = InCollection.FindUVLayer(UVChannelIndex))
				{
					for (int32 Index = 0; Index < NumVerts; ++Index)
					{
						UVChannel[UVOffsets[UVChannelIndex] + Index] = FVector2d((*CurrentUVLayer)[Index]);
					}
				}
				else
				{
					for (int32 Index = 0; Index < NumVerts; ++Index)
					{
						UVChannel[UVOffsets[UVChannelIndex] + Index] = FVector2d::ZeroVector;
					}
				}
			}
		);

		const TArray<FSoftObjectPath>& InstanceMaterials = Options.GetMaterials();
		TArray<int32> SourceMaterialToGlobalID;
		SourceMaterialToGlobalID.SetNum(InstanceMaterials.Num());
		for (int32 SourceMaterialID = 0; SourceMaterialID < InstanceMaterials.Num(); ++SourceMaterialID)
		{
			SourceMaterialToGlobalID[SourceMaterialID] = AddUniqueMaterial(InstanceMaterials[SourceMaterialID]);
		}

		ParallelFor(NumFaces, [&](const int32 FaceIndex)
			{
				const FIntVector& Face = InCollection.Indices[FaceIndex];

				const int32 FaceMaterialID = InCollection.MaterialID[FaceIndex] == INDEX_NONE ? 0 : InCollection.MaterialID[FaceIndex];
				check(SourceMaterialToGlobalID.IsValidIndex(FaceMaterialID));

				FPVMeshTriangle& Triangle = Triangles[TriangleOffset + FaceIndex];
				Triangle.Indices = UE::Geometry::FIndex3i(
					VertexOffset + Face.X,
					VertexOffset + Face.Y,
					VertexOffset + Face.Z
				);
				Triangle.VertexInstanceIndices = UE::Geometry::FIndex3i(
					VertexInstanceOffset + Face.X,
					VertexInstanceOffset + Face.Y,
					VertexInstanceOffset + Face.Z
				);

				for (int32 UVChannelIndex = 0; UVChannelIndex < NumUVChannels; ++UVChannelIndex)
				{
					Triangle.UVIndices[UVChannelIndex] = UE::Geometry::FIndex3i(
						UVOffsets[UVChannelIndex] + Face.X,
						UVOffsets[UVChannelIndex] + Face.Y,
						UVOffsets[UVChannelIndex] + Face.Z
					);
				}

				Triangle.MaterialID = SourceMaterialToGlobalID[FaceMaterialID];
			}
		);

		if (bHasBones)
		{
			const int32 SearchLimit = BoneOffset;
			const int32 RootSnapshot = GetRootBoneIndex();
			constexpr int32 BoneParentsEntry = 0;

			const int32 NumBonesToAdd = GetNumBonesToAdd(bSourceHasBones, NumTransforms, Options);
			if (NumBonesToAdd > 0)
			{
				Bones.SetNum(BoneOffset + NumBonesToAdd);
			}

			int32 VertexParentBoneIndex = INDEX_NONE;
			if (Options.bCopyBones && bSourceHasBones)
			{
				// GeometryCollection bone transforms are parent-relative; accumulate to world.
				TArray<FTransform> GlobalTransforms;
				GeometryCollectionAlgo::GlobalMatrices(InCollection.Transform, InCollection.Parent, GlobalTransforms);

				int32 EffectiveRoot = RootSnapshot;
				for (int32 BoneIndex = 0; BoneIndex < NumTransforms; ++BoneIndex)
				{
					const int32 DstIndex = BoneOffset + BoneIndex;
					FPVMeshBone& Bone = Bones[DstIndex];
					Bone.BoneName = *(Options.BoneNamePrefix + InCollection.BoneName[BoneIndex]);
					Bone.BoneTransform = GlobalTransforms[BoneIndex] * Transform;

					const int32 SourceParent = InCollection.Parent[BoneIndex];
					if (SourceParent == INDEX_NONE)
					{
						Bone.BoneParent = ResolveRootParent(
							Options,
							EffectiveRoot,
							Bones,
							SearchLimit,
							Bone.BoneTransform.GetLocation(),
							BoneParentsEntry
						);
					}
					else
					{
						Bone.BoneParent = BoneOffset + SourceParent;
					}

					if (Bone.BoneParent == INDEX_NONE && EffectiveRoot == INDEX_NONE)
					{
						EffectiveRoot = DstIndex;
					}
				}

				for (int32 Index = 0; Index < NumVerts; ++Index)
				{
					FPVMeshVertex& Vertex = Vertices[VertexOffset + Index];
					Vertex.NumWeights = 1;
					Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(BoneOffset + InCollection.BoneMap[Index]), 1.0f);
				}
			}
			else if (Options.bCreateDefaultBoneHierarchy)
			{
				FPVMeshBone& Bone = Bones[BoneOffset];
				Bone.BoneName = *(Options.BoneNamePrefix + FString::Printf(TEXT("_%d"), BoneOffset));
				Bone.BoneTransform = Transform;
				Bone.BoneParent = ResolveRootParent(Options, RootSnapshot, Bones, SearchLimit, Transform.GetLocation(), BoneParentsEntry);
				VertexParentBoneIndex = BoneOffset;
			}
			else
			{
				VertexParentBoneIndex = FindClosestBoneIndex(Bones, SearchLimit, Transform.GetLocation());
			}

			if (!(Options.bCopyBones && bSourceHasBones) && VertexParentBoneIndex != INDEX_NONE)
			{
				for (int32 Index = 0; Index < NumVerts; ++Index)
				{
					FPVMeshVertex& Vertex = Vertices[VertexOffset + Index];
					Vertex.NumWeights = 1;
					Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(VertexParentBoneIndex), 1.0f);
				}
			}
		}
	}

	void FPVMeshBuffer::AppendFromDynamicMesh(const UE::Geometry::FDynamicMesh3& InMesh, const FAppendFromMeshOptions& Options)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FPVMeshBuffer::AppendFromDynamicMesh);

		check(Options.InstanceMaterials.Num() == 1);

		const FTransform Transform = Options.GetTransform();
		const FQuat Rotation = Transform.GetRotation();
		const FVector InverseScale = FTransform::GetSafeScaleReciprocal(Transform.GetScale3D());

		// A mirroring transform reverses triangle orientation and swaps the handedness of the tangent frame.
		const bool bIsMirrored = Transform.GetDeterminant() < 0.0;
		const float BinormalSignScale = bIsMirrored ? -1.0f : 1.0f;
		const int32 CornerOrder[3] = {0, bIsMirrored ? 2 : 1, bIsMirrored ? 1 : 2};

		const UE::Geometry::FDynamicMeshAttributeSet* const Attributes = InMesh.HasAttributes() ? InMesh.Attributes() : nullptr;
		const UE::Geometry::FDynamicMeshNormalOverlay* const NormalOverlay = Attributes ? Attributes->PrimaryNormals() : nullptr;
		const UE::Geometry::FDynamicMeshNormalOverlay* const TangentOverlay = Attributes ? Attributes->PrimaryTangents() : nullptr;
		const UE::Geometry::FDynamicMeshNormalOverlay* const BiTangentOverlay = Attributes ? Attributes->PrimaryBiTangents() : nullptr;

		const int32 SourceUVChannels = Attributes ? FMath::Min(Attributes->NumUVLayers(), MaxNumUVChannels) : 0;
		NumUVChannels = FMath::Max(SourceUVChannels, NumUVChannels);

		const UE::Geometry::FDynamicMeshUVOverlay* UVOverlays[MaxNumUVChannels] = {};
		for (int32 ChannelIndex = 0; Attributes && ChannelIndex < SourceUVChannels; ++ChannelIndex)
		{
			UVOverlays[ChannelIndex] = Attributes->GetUVLayer(ChannelIndex);
		}

		const int32 VertexOffset = Vertices.Num();
		Vertices.SetNum(VertexOffset + InMesh.VertexCount());

		TArray<int32> VertexIDToIndex;
		VertexIDToIndex.SetNumUninitialized(InMesh.MaxVertexID());
		if (InMesh.IsCompactV())
		{
			// Dense vertex IDs, so the running counter collapses to VertexOffset + VertexID.
			ParallelForTemplate(
				TEXT("FPVMeshBuffer::AppendFromDynamicMesh::Vertices"),
				InMesh.VertexCount(),
				MinParallelBatchSize,
				[this, &InMesh, &VertexIDToIndex, &Transform, VertexOffset](const int32 VertexID)
					{
						FPVMeshVertex& Vertex = Vertices[VertexOffset + VertexID];
						Vertex.Position = Transform.TransformPosition(InMesh.GetVertex(VertexID));
						Vertex.NumWeights = 0;
						VertexIDToIndex[VertexID] = VertexOffset + VertexID;
					}
			);
		}
		else
		{
			int32 VertexIdx = VertexOffset;
			for (const int32 VertexID : InMesh.VertexIndicesItr())
			{
				FPVMeshVertex& Vertex = Vertices[VertexIdx];
				Vertex.Position = Transform.TransformPosition(InMesh.GetVertex(VertexID));
				Vertex.NumWeights = 0;
				VertexIDToIndex[VertexID] = VertexIdx++;
			}
		}

		TArray<int32> UVElementToIndex[MaxNumUVChannels];
		for (int32 ChannelIndex = 0; ChannelIndex < SourceUVChannels; ++ChannelIndex)
		{
			const UE::Geometry::FDynamicMeshUVOverlay* const UVOverlay = UVOverlays[ChannelIndex];

			TArray<int32>& IDMap = UVElementToIndex[ChannelIndex];
			IDMap.SetNumUninitialized(UVOverlay->MaxElementID());
			TArray<FVector2d>& UVChannel = UVs[ChannelIndex];
			const int32 UVOffset = UVChannel.Num();
			UVChannel.SetNum(UVOffset + UVOverlay->ElementCount());

			if (UVOverlay->IsCompact())
			{
				ParallelForTemplate(
					TEXT("FPVMeshBuffer::AppendFromDynamicMesh::UVs"),
					UVOverlay->ElementCount(),
					MinParallelBatchSize,
					[&IDMap, &UVChannel, UVOverlay, UVOffset](const int32 ElementID)
						{
							IDMap[ElementID] = UVOffset + ElementID;
							UVChannel[UVOffset + ElementID] = FVector2d(UVOverlay->GetElement(ElementID));
						}
				);
			}
			else
			{
				int32 UVIdx = UVOffset;
				for (const int32 ElementID : UVOverlay->ElementIndicesItr())
				{
					IDMap[ElementID] = UVIdx;
					UVChannel[UVIdx++] = FVector2d(UVOverlay->GetElement(ElementID));
				}
			}
		}

		const TArray<FSoftObjectPath>& InstanceMaterials = Options.GetMaterials();
		const UE::Geometry::FDynamicMeshMaterialAttribute* const MaterialIDs =
			Attributes && Attributes->HasMaterialID() ? Attributes->GetMaterialID() : nullptr;
		TArray<int32> SourceMaterialToGlobalID;
		SourceMaterialToGlobalID.SetNumUninitialized(InstanceMaterials.Num());
		for (int32 SourceMaterialID = 0; SourceMaterialID < InstanceMaterials.Num(); ++SourceMaterialID)
		{
			SourceMaterialToGlobalID[SourceMaterialID] = AddUniqueMaterial(InstanceMaterials[SourceMaterialID]);
		}

		// A triangle corner is identified by its normal element, falling back to its parent vertex where the normal
		// overlay leaves the triangle unset. Both key a flat table holding the first (tangent, bitangent, instance)
		// triple seen, so the common case needs no hashing; a second tangent frame on the same key spills to the map.
		const int32 NormalElementCapacity = NormalOverlay ? NormalOverlay->MaxElementID() : 0;
		TArray<UE::Geometry::FIndex3i> CornerToInstance;
		CornerToInstance.Init(UE::Geometry::FIndex3i::Invalid(), NormalElementCapacity + InMesh.MaxVertexID());
		TMap<UE::Geometry::FIndex3i, int32> SplitFrameToInstance;

		const int32 VertexInstanceOffset = VertexInstances.Num();
		VertexInstances.Reserve(VertexInstanceOffset + FMath::Max(NormalOverlay ? NormalOverlay->ElementCount() : 0, InMesh.VertexCount()));

		const auto AddVertexInstance = [this, &VertexIDToIndex, NormalOverlay, TangentOverlay, BiTangentOverlay,
				&Rotation, &InverseScale, &Transform, BinormalSignScale]
			(const int32 SourceVertexID, const int32 NormalID, const int32 TangentID, const int32 BiTangentID)
			{
				const FVector3f SourceNormal = NormalID != IndexConstants::InvalidID
					? NormalOverlay->GetElement(NormalID)
					: FVector3f::ZAxisVector;
				const FVector3f SourceTangent = TangentID != IndexConstants::InvalidID
					? TangentOverlay->GetElement(TangentID)
					: FVector3f::XAxisVector;

				// Recovered in the source frame, matching how CopyToDynamicMesh derived the bitangent from it.
				const double SourceSign = BiTangentID != IndexConstants::InvalidID
					? UE::Geometry::VectorUtil::BitangentSign(
						FVector3d(SourceNormal),
						FVector3d(SourceTangent),
						FVector3d(BiTangentOverlay->GetElement(BiTangentID))
					)
					: 1.0;

				const int32 InstanceIndex = VertexInstances.AddUninitialized();
				FPVMeshVertexInstance& Instance = VertexInstances[InstanceIndex];
				Instance.ParentVertex = VertexIDToIndex[SourceVertexID];
				Instance.Normal = TransformNormal(Rotation, InverseScale, SourceNormal);
				Instance.Tangent = Transform.TransformVector(FVector3d(SourceTangent)).GetSafeNormal();
				Instance.Tangent.W = SanitizeBinormalSign(SourceSign) * BinormalSignScale;
				return InstanceIndex;
			};

		const int32 TriangleOffset = Triangles.Num();
		Triangles.SetNum(TriangleOffset + InMesh.TriangleCount());

		int32 TriangleIdx = TriangleOffset;
		for (const int32 TriangleID : InMesh.TriangleIndicesItr())
		{
			const UE::Geometry::FIndex3i SourceVertices = InMesh.GetTriangle(TriangleID);
			const UE::Geometry::FIndex3i NormalTri = NormalOverlay && NormalOverlay->IsSetTriangle(TriangleID)
				? NormalOverlay->GetTriangle(TriangleID)
				: UE::Geometry::FIndex3i::Invalid();
			const UE::Geometry::FIndex3i TangentTri = TangentOverlay && TangentOverlay->IsSetTriangle(TriangleID)
				? TangentOverlay->GetTriangle(TriangleID)
				: UE::Geometry::FIndex3i::Invalid();
			const UE::Geometry::FIndex3i BiTangentTri = BiTangentOverlay && BiTangentOverlay->IsSetTriangle(TriangleID)
				? BiTangentOverlay->GetTriangle(TriangleID)
				: UE::Geometry::FIndex3i::Invalid();

			FPVMeshTriangle& Triangle = Triangles[TriangleIdx++];
			for (int32 Slot = 0; Slot < 3; ++Slot)
			{
				const int32 Corner = CornerOrder[Slot];
				const int32 SourceVertexID = SourceVertices[Corner];
				const int32 NormalID = NormalTri[Corner];
				const int32 TangentID = TangentTri[Corner];
				const int32 BiTangentID = BiTangentTri[Corner];

				const int32 CornerKey = NormalID != IndexConstants::InvalidID ? NormalID : NormalElementCapacity + SourceVertexID;
				UE::Geometry::FIndex3i& Cached = CornerToInstance[CornerKey];
				if (Cached.C == IndexConstants::InvalidID)
				{
					Cached = UE::Geometry::FIndex3i(TangentID, BiTangentID, AddVertexInstance(SourceVertexID, NormalID, TangentID, BiTangentID));
					Triangle.VertexInstanceIndices[Slot] = Cached.C;
				}
				else if (Cached.A == TangentID && Cached.B == BiTangentID)
				{
					Triangle.VertexInstanceIndices[Slot] = Cached.C;
				}
				else
				{
					const UE::Geometry::FIndex3i SplitKey(CornerKey, TangentID, BiTangentID);
					if (const int32* const Found = SplitFrameToInstance.Find(SplitKey))
					{
						Triangle.VertexInstanceIndices[Slot] = *Found;
					}
					else
					{
						Triangle.VertexInstanceIndices[Slot] = AddVertexInstance(SourceVertexID, NormalID, TangentID, BiTangentID);
						SplitFrameToInstance.Add(SplitKey, Triangle.VertexInstanceIndices[Slot]);
					}
				}

				Triangle.Indices[Slot] = VertexIDToIndex[SourceVertexID];
			}

			const int32 RawMaterialID = MaterialIDs ? MaterialIDs->GetValue(TriangleID) : 0;
			const int32 SourceMaterialID = RawMaterialID == INDEX_NONE ? 0 : RawMaterialID;
			check(SourceMaterialToGlobalID.IsValidIndex(SourceMaterialID));
			Triangle.MaterialID = SourceMaterialToGlobalID[SourceMaterialID];

			for (int32 ChannelIndex = 0; ChannelIndex < SourceUVChannels; ++ChannelIndex)
			{
				const UE::Geometry::FDynamicMeshUVOverlay* const UVOverlay = UVOverlays[ChannelIndex];
				if (!UVOverlay->IsSetTriangle(TriangleID))
				{
					Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i::Invalid();
					continue;
				}

				const UE::Geometry::FIndex3i UVTri = UVOverlay->GetTriangle(TriangleID);
				for (int32 Slot = 0; Slot < 3; ++Slot)
				{
					Triangle.UVIndices[ChannelIndex][Slot] = UVElementToIndex[ChannelIndex][UVTri[CornerOrder[Slot]]];
				}
			}
			for (int32 ChannelIndex = SourceUVChannels; ChannelIndex < MaxNumUVChannels; ++ChannelIndex)
			{
				Triangle.UVIndices[ChannelIndex] = UE::Geometry::FIndex3i::Invalid();
			}
		}

		if (bHasBones)
		{
			const bool bSourceHasBones = Attributes && Attributes->HasBones() && Attributes->GetNumBones() > 0;
			const int32 SourceBoneCount = bSourceHasBones ? Attributes->GetNumBones() : 0;
			const int32 BoneOffset = Bones.Num();
			const int32 SearchLimit = BoneOffset;
			const int32 RootSnapshot = GetRootBoneIndex();
			constexpr int32 BoneParentsEntry = 0;

			const int32 NumBonesToAdd = GetNumBonesToAdd(bSourceHasBones, SourceBoneCount, Options);
			if (NumBonesToAdd > 0)
			{
				Bones.SetNum(BoneOffset + NumBonesToAdd);
			}

			int32 VertexParentBoneIndex = INDEX_NONE;
			if (Options.bCopyBones && bSourceHasBones)
			{
				const UE::Geometry::FDynamicMeshBoneNameAttribute* const BoneNames = Attributes->GetBoneNames();
				const UE::Geometry::FDynamicMeshBoneParentIndexAttribute* const BoneParentIndices = Attributes->GetBoneParentIndices();
				const UE::Geometry::FDynamicMeshBonePoseAttribute* const BonePoses = Attributes->GetBonePoses();

				int32 EffectiveRoot = RootSnapshot;
				for (int32 LocalIndex = 0; LocalIndex < SourceBoneCount; ++LocalIndex)
				{
					const int32 DstIndex = BoneOffset + LocalIndex;
					FPVMeshBone& Bone = Bones[DstIndex];
					Bone.BoneName = *(Options.BoneNamePrefix + BoneNames->GetValue(LocalIndex).ToString());

					const int32 SourceParent = BoneParentIndices->GetValue(LocalIndex);
					const FTransform ParentWorld = SourceParent == INDEX_NONE ? Transform : Bones[BoneOffset + SourceParent].BoneTransform;
					Bone.BoneTransform = BonePoses->GetValue(LocalIndex) * ParentWorld;

					if (SourceParent == INDEX_NONE)
					{
						Bone.BoneParent = ResolveRootParent(
							Options,
							EffectiveRoot,
							Bones,
							SearchLimit,
							Bone.BoneTransform.GetLocation(),
							BoneParentsEntry
						);
					}
					else
					{
						Bone.BoneParent = BoneOffset + SourceParent;
					}

					if (Bone.BoneParent == INDEX_NONE && EffectiveRoot == INDEX_NONE)
					{
						EffectiveRoot = DstIndex;
					}
				}

				if (const UE::Geometry::FDynamicMeshVertexSkinWeightsAttribute* const SkinWeights =
					Attributes->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName))
				{
					for (const int32 VertexID : InMesh.VertexIndicesItr())
					{
						FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
						UE::AnimationCore::FBoneWeights BoneWeights;
						SkinWeights->GetValue(VertexID, BoneWeights);
						Vertex.NumWeights = FMath::Min(BoneWeights.Num(), MaxNumBoneInfluences);
						for (int32 Index = 0; Index < Vertex.NumWeights; ++Index)
						{
							UE::AnimationCore::FBoneWeight Weight = BoneWeights[Index];
							Weight.SetBoneIndex(BoneOffset + Weight.GetBoneIndex());
							Vertex.Weights[Index] = Weight;
						}
					}
				}
			}
			else if (Options.bCreateDefaultBoneHierarchy)
			{
				FPVMeshBone& Bone = Bones[BoneOffset];
				Bone.BoneName = *(Options.BoneNamePrefix + FString::Printf(TEXT("_%d"), BoneOffset));
				Bone.BoneParent = ResolveRootParent(Options, RootSnapshot, Bones, SearchLimit, Transform.GetLocation(), BoneParentsEntry);
				Bone.BoneTransform = Transform;
				VertexParentBoneIndex = BoneOffset;
			}
			else
			{
				VertexParentBoneIndex = ResolveRootParent(Options, RootSnapshot, Bones, SearchLimit, Transform.GetLocation(), BoneParentsEntry);
			}

			if (!(Options.bCopyBones && bSourceHasBones) && VertexParentBoneIndex != INDEX_NONE)
			{
				for (const int32 VertexID : InMesh.VertexIndicesItr())
				{
					FPVMeshVertex& Vertex = Vertices[VertexIDToIndex[VertexID]];
					Vertex.NumWeights = 1;
					Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(static_cast<FBoneIndexType>(VertexParentBoneIndex), 1.0f);
				}
			}
		}
	}

	void FPVMeshBuffer::SetNumVertices(const int32 NumVertices)
	{
		Vertices.SetNum(NumVertices);
	}

	void FPVMeshBuffer::SetNumTriangles(const int32 NumTriangles)
	{
		Triangles.SetNum(NumTriangles);
	}

	void FPVMeshBuffer::SetNumVertexInstances(const int32 NumVertexInstances)
	{
		VertexInstances.SetNum(NumVertexInstances);
	}

	void FPVMeshBuffer::SetNumBones(const int32 NumBones)
	{
		bHasBones = NumBones > 0;
		Bones.SetNum(NumBones);
	}

	void FPVMeshBuffer::SetBufferSizes(
		const int32 NumVertices,
		const int32 NumTriangles,
		const int32 NumVertexInstances,
		const int32 NumBones
	)
	{
		if (NumVertices > 0)
		{
			SetNumVertices(NumVertices);
		}
		if (NumTriangles > 0)
		{
			SetNumTriangles(NumTriangles);
		}
		if (NumVertexInstances > 0)
		{
			SetNumVertexInstances(NumVertexInstances);
		}
		if (NumBones > 0)
		{
			SetNumBones(NumBones);
		}
	}

	const TArray<FPVMeshVertex>& FPVMeshBuffer::GetVertices() const
	{
		return Vertices;
	}

	const TArray<FPVMeshVertexInstance>& FPVMeshBuffer::GetVertexInstances() const
	{
		return VertexInstances;
	}

	const TArray<FPVMeshTriangle>& FPVMeshBuffer::GetTriangles() const
	{
		return Triangles;
	}

	const TArray<FPVMeshBone>& FPVMeshBuffer::GetBones() const
	{
		return Bones;
	}

	int32 FPVMeshBuffer::NumVertices() const
	{
		return Vertices.Num();
	}

	int32 FPVMeshBuffer::NumTriangles() const
	{
		return Triangles.Num();
	}

	int32 FPVMeshBuffer::NumVertexInstances() const
	{
		return VertexInstances.Num();
	}

	int32 FPVMeshBuffer::NumBones() const
	{
		return Bones.Num();
	}

	int32 FPVMeshBuffer::NumMaterials() const
	{
		return UniqueMaterials.Num();
	}

	bool FPVMeshBuffer::HasBones() const
	{
		return bHasBones;
	}

	const TArray<FSoftObjectPath>& FPVMeshBuffer::GetUniqueMaterials() const
	{
		return UniqueMaterials;
	}

	int32 FPVMeshBuffer::AddUniqueMaterial(const FSoftObjectPath& Material)
	{
		return UniqueMaterials.AddUnique(Material);
	}

	int32 FPVMeshBuffer::GetNumUVChannels() const
	{
		return NumUVChannels;
	}

	void FPVMeshBuffer::SetNumUVChannels(const int32 InNumUVChannels)
	{
		NumUVChannels = FMath::Clamp(InNumUVChannels, 0, MaxNumUVChannels);
	}

	TArray<FVector2d>& FPVMeshBuffer::GetUVs(int32 Index)
	{
		check(Index >=0 && Index < NumUVChannels);
		return UVs[Index];
	}

	const TArray<FVector2d>& FPVMeshBuffer::GetUVs(int32 Index) const
	{
		check(Index >=0 && Index < NumUVChannels);
		return UVs[Index];
	}

	void FPVMeshBuffer::SetVertexPosition(const int32 Index, const FVector3d& Position)
	{
		Vertices[Index].Position = Position;
	}

	void FPVMeshBuffer::SetVertexBoneWeights(const int32 Index, const TArrayView<const UE::AnimationCore::FBoneWeight> InWeights)
	{
		FPVMeshVertex& Vertex = Vertices[Index];
		Vertex.NumWeights = FMath::Min(InWeights.Num(), MaxNumBoneInfluences);
		for (int32 i = 0; i < Vertex.NumWeights; ++i)
		{
			Vertex.Weights[i] = CopyTemp(InWeights[i]);
		}
	}

	void FPVMeshBuffer::SetVertex(const int32 Index, const FPVMeshVertex& Vertex)
	{
		Vertices[Index] = Vertex;
	}

	void FPVMeshBuffer::SetVertexInstanceNormal(const int32 Index, const FVector3d& Normal)
	{
		VertexInstances[Index].Normal = Normal;
	}

	void FPVMeshBuffer::SetVertexInstanceParent(const int32 Index, const int32 ParentVertexIndex)
	{
		VertexInstances[Index].ParentVertex = ParentVertexIndex;
	}

	void FPVMeshBuffer::SetVertexInstance(const int32 Index, const FPVMeshVertexInstance& Instance)
	{
		VertexInstances[Index] = Instance;
	}

	void FPVMeshBuffer::SetTriangleVertexInstances(const int32 Index, const UE::Geometry::FIndex3i& VertexInstanceIndices)
	{
		Triangles[Index].VertexInstanceIndices = VertexInstanceIndices;
	}

	void FPVMeshBuffer::SetTriangleVertices(const int32 Index, const UE::Geometry::FIndex3i& VertexIndices)
	{
		Triangles[Index].Indices = VertexIndices;
	}

	void FPVMeshBuffer::SetTriangleMaterialID(const int32 Index, const int32 MaterialID)
	{
		check(UniqueMaterials.IsValidIndex(MaterialID));
		Triangles[Index].MaterialID = MaterialID;
	}

	void FPVMeshBuffer::SetTriangle(const int32 Index, const FPVMeshTriangle& Triangle)
	{
		check(UniqueMaterials.IsValidIndex(Triangle.MaterialID));
		Triangles[Index] = Triangle;
	}

	void FPVMeshBuffer::SetBoneName(const int32 Index, const FStringView Name)
	{
		Bones[Index].BoneName = Name.GetData();
	}

	void FPVMeshBuffer::SetBoneParent(const int32 Index, const int32 ParentBoneIndex)
	{
		Bones[Index].BoneParent = ParentBoneIndex;
	}

	void FPVMeshBuffer::SetBoneTransform(const int32 Index, const FTransform& Transform)
	{
		Bones[Index].BoneTransform = Transform;
	}

	void FPVMeshBuffer::SetBone(const int32 Index, const FPVMeshBone& Bone)
	{
		Bones[Index] = Bone;
	}

	void FPVMeshBuffer::EnableBones(const bool bCreateDefaultRootBone)
	{
		bHasBones = true;
		if (bCreateDefaultRootBone)
		{
			Bones.SetNum(1);
			Bones[0] = FPVMeshBone{TEXT("Root"), INDEX_NONE, FTransform::Identity};
			// Assign all vertices to the root bone
			for (FPVMeshVertex& Vertex : Vertices)
			{
				Vertex.NumWeights = 1;
				Vertex.Weights[0] = UE::AnimationCore::FBoneWeight(0, 1.0f);
			}
		}
	}

	void FPVMeshBuffer::DisableBones()
	{
		bHasBones = false;
		Bones.Reset();
	}

	int32 FPVMeshBuffer::GetRootBoneIndex()
	{
		int RootBoneIndex = INDEX_NONE;
		for (int32 BoneIndex = 0; BoneIndex < Bones.Num(); BoneIndex++)
		{
			if (Bones[BoneIndex].BoneParent == INDEX_NONE)
			{
				RootBoneIndex = BoneIndex;
				break;
			}
		}
		return RootBoneIndex;
	}
}
