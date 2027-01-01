// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformable/DeformableFleshSimulationModel.h"
#include "ChaosDeformable/DeformableAssetPrivate.h"
#include "Algo/Unique.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "ChaosFlesh/FleshAsset.h"
#include "ChaosFlesh/FleshCollection.h"
#include "Containers/Set.h"
#include "GeometryCollection/Facades/CollectionTransformSourceFacade.h"
#include "GeometryCollection/GeometryCollection.h"
#include "GeometryCollection/ManagedArrayCollection.h"
#include "GeometryCollection/TransformCollection.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"

namespace UE::Chaos::Deformable::Private
{
	namespace FleshSimulationModel
	{
		/** The transforms that are bones: the recorded skeleton roots and their descendants, else every transform, skipping the ones owning geometry. */
		static TArray<bool> FindBoneTransforms(const FManagedArrayCollection& Collection, const TManagedArray<int32>* Parents, const TManagedArray<int32>* TransformToGeometry, int32 NumTransforms)
		{
			TArray<bool> IsRecordedRoot;
			IsRecordedRoot.Init(false, NumTransforms);
			bool bHasRecordedRoot = false;
			using GeometryCollection::Facades::FTransformSource;
			if (const TManagedArray<TSet<int32>>* const SourceRoots = Collection.FindAttribute<TSet<int32>>(FTransformSource::SourceRootsAttributeName, FTransformSource::TransformSourceGroupName))
			{
				for (const TSet<int32>& Roots : SourceRoots->GetConstArray())
				{
					for (const int32 Root : Roots)
					{
						if (IsRecordedRoot.IsValidIndex(Root))
						{
							IsRecordedRoot[Root] = true;
							bHasRecordedRoot = true;
						}
					}
				}
			}

			TArray<bool> IsBone;
			IsBone.SetNumUninitialized(NumTransforms);
			for (int32 TransformIndex = 0; TransformIndex < NumTransforms; ++TransformIndex)
			{
				bool bIsBone = !TransformToGeometry || (*TransformToGeometry)[TransformIndex] == INDEX_NONE;
				if (bIsBone && bHasRecordedRoot)
				{
					// Grouping transforms outside the recorded skeletons, like the root added by EnforceSingleRoot, are not bones
					bIsBone = false;
					for (int32 Ancestor = TransformIndex, Depth = 0; Ancestor >= 0 && Ancestor < NumTransforms && Depth <= NumTransforms; Ancestor = Parents ? (*Parents)[Ancestor] : INDEX_NONE, ++Depth)
					{
						if (IsRecordedRoot[Ancestor])
						{
							bIsBone = true;
							break;
						}
					}
				}
				IsBone[TransformIndex] = bIsBone;
			}
			return IsBone;
		}
	}

	FFleshPieceSkeleton MakeFleshPieceSkeleton(const FManagedArrayCollection* Collection, const FReferenceSkeleton& FallbackSkeleton, const FString& DebugName)
	{
		FFleshPieceSkeleton Result;
		const TManagedArray<FString>* const BoneNames = Collection ? Collection->FindAttribute<FString>(FTransformCollection::BoneNameAttribute, FTransformCollection::TransformGroup) : nullptr;
		const TManagedArray<int32>* const Parents = Collection ? Collection->FindAttribute<int32>(FTransformCollection::ParentAttribute, FTransformCollection::TransformGroup) : nullptr;
		const TManagedArray<FTransform3f>* const Transforms = Collection ? Collection->FindAttribute<FTransform3f>(FTransformCollection::TransformAttribute, FTransformCollection::TransformGroup) : nullptr;
		const TManagedArray<int32>* const TransformToGeometry = Collection ? Collection->FindAttribute<int32>(FGeometryCollection::TransformToGeometryIndexAttribute, FTransformCollection::TransformGroup) : nullptr;
		const int32 NumTransforms = BoneNames ? BoneNames->Num() : 0;

		const TArray<bool> IsBoneTransform = Collection ? FleshSimulationModel::FindBoneTransforms(*Collection, Parents, TransformToGeometry, NumTransforms) : TArray<bool>();
		auto IsBone = [&IsBoneTransform](int32 TransformIndex)
		{
			return IsBoneTransform[TransformIndex];
		};
		const bool bHasBones = IsBoneTransform.Contains(true);

		if (!bHasBones || !Parents || !Transforms)
		{
			// No named bones in the collection: keep the skeletal mesh skeleton, with collection indices used as is
			Result.ReferenceSkeleton = FallbackSkeleton;
			Result.TransformToBoneIndex.SetNumUninitialized(Result.ReferenceSkeleton.GetRawBoneNum());
			for (int32 BoneIndex = 0; BoneIndex < Result.TransformToBoneIndex.Num(); ++BoneIndex)
			{
				Result.TransformToBoneIndex[BoneIndex] = BoneIndex;
			}
			return Result;
		}

		auto GetBoneAncestor = [Parents, &IsBone, NumTransforms](int32 TransformIndex, FTransform* InOutLocalTransform, const TManagedArray<FTransform3f>& InTransforms)
		{
			int32 Parent = (*Parents)[TransformIndex];
			while (Parent >= 0 && Parent < NumTransforms && !IsBone(Parent))
			{
				if (InOutLocalTransform)
				{
					*InOutLocalTransform = *InOutLocalTransform * FTransform(InTransforms[Parent]);
				}
				Parent = (*Parents)[Parent];
			}
			return Parent >= 0 && Parent < NumTransforms ? Parent : INDEX_NONE;
		};

		Result.TransformToBoneIndex.Init(INDEX_NONE, NumTransforms);
		{
			FReferenceSkeletonModifier Modifier(Result.ReferenceSkeleton, nullptr);
			for (int32 TransformIndex = 0; TransformIndex < NumTransforms; ++TransformIndex)
			{
				if (!IsBone(TransformIndex))
				{
					continue;
				}
				const FName BoneName((*BoneNames)[TransformIndex]);
				const int32 ExistingBoneIndex = Modifier.FindBoneIndex(BoneName);
				if (ExistingBoneIndex != INDEX_NONE)
				{
					UE_LOGF(LogChaosDeformableAsset, Warning, "[%ls] flesh collection bone '%ls' appears more than once; its bindings use the first one.",
						*DebugName, *BoneName.ToString());
					Result.TransformToBoneIndex[TransformIndex] = ExistingBoneIndex;
					continue;
				}

				FTransform LocalTransform((*Transforms)[TransformIndex]);
				const int32 ParentTransformIndex = GetBoneAncestor(TransformIndex, &LocalTransform, *Transforms);
				int32 ParentBoneIndex = ParentTransformIndex != INDEX_NONE ? Result.TransformToBoneIndex[ParentTransformIndex] : INDEX_NONE;
				const bool bIsFirstBone = Modifier.GetReferenceSkeleton().GetRawBoneNum() == 0;
				if (ParentBoneIndex == INDEX_NONE && !bIsFirstBone)
				{
					UE_LOGF(LogChaosDeformableAsset, Warning, "[%ls] flesh collection bone '%ls' has no parent bone listed before it; attaching it to the root.",
						*DebugName, *BoneName.ToString());
					ParentBoneIndex = 0;
				}
				Modifier.Add(FMeshBoneInfo(BoneName, BoneName.ToString(), ParentBoneIndex), LocalTransform);
				Result.TransformToBoneIndex[TransformIndex] = Modifier.GetReferenceSkeleton().GetRawBoneNum() - 1;
			}
		}

		for (int32 TransformIndex = 0; TransformIndex < NumTransforms; ++TransformIndex)
		{
			if (Result.TransformToBoneIndex[TransformIndex] == INDEX_NONE)
			{
				const int32 AncestorTransformIndex = GetBoneAncestor(TransformIndex, nullptr, *Transforms);
				const int32 AncestorBoneIndex = AncestorTransformIndex != INDEX_NONE ? Result.TransformToBoneIndex[AncestorTransformIndex] : INDEX_NONE;
				Result.TransformToBoneIndex[TransformIndex] = AncestorBoneIndex != INDEX_NONE ? AncestorBoneIndex : 0;
			}
		}
		return Result;
	}

	FFleshPieceSkeleton MakeFleshPieceSkeleton(const UFleshAsset& FleshAsset)
	{
		const TSharedPtr<const FFleshCollection> Collection = FleshAsset.GetFleshCollection();
		return MakeFleshPieceSkeleton(Collection.Get(), FleshAsset.GetRefSkeleton(), FleshAsset.GetName());
	}

	void RemapFleshRenderBones(const TArray<int32>& TransformToBoneIndex, FSkeletalMeshRenderData& InOutRenderData)
	{
		auto RemapBones = [&TransformToBoneIndex](TArray<FBoneIndexType>& InOutBones, bool bUniqueSorted)
		{
			for (FBoneIndexType& Bone : InOutBones)
			{
				if (TransformToBoneIndex.IsValidIndex(Bone))
				{
					Bone = (FBoneIndexType)TransformToBoneIndex[Bone];
				}
			}
			if (bUniqueSorted)
			{
				InOutBones.Sort();
				InOutBones.SetNum(Algo::Unique(InOutBones));
			}
		};

		InOutRenderData.RemapBoneMaps([&TransformToBoneIndex](FBoneIndexType Bone)
		{
			return TransformToBoneIndex.IsValidIndex(Bone) ? static_cast<FBoneIndexType>(TransformToBoneIndex[Bone]) : Bone;
		});

		for (FSkeletalMeshLODRenderData& LODRenderData : InOutRenderData.LODRenderData)
		{
			const bool bUniqueSorted = true;
			RemapBones(LODRenderData.ActiveBoneIndices, bUniqueSorted);
			RemapBones(LODRenderData.RequiredBones, bUniqueSorted);
		}
	}

	// Flesh simulation geometry lives in the tetrahedral collections, so the model only provides the LOD count and the used bones
	// Used bones are indexed like the collection's transforms, so the solver's bone lookups line up with the bindings
	FChaosDeformableSimulationModelBase MakeFleshSimulationModel(int32 NumLods, const FFleshPieceSkeleton& FleshSkeleton)
	{
		FChaosDeformableSimulationModelBase SimulationModel;
		SimulationModel.DeformableSimulationLodModels.SetNum(NumLods);

		const TArray<FMeshBoneInfo>& BoneInfos = FleshSkeleton.ReferenceSkeleton.GetRawRefBoneInfo();
		const int32 NumUsedBones = FleshSkeleton.TransformToBoneIndex.Num();
		SimulationModel.UsedBoneNames.Reserve(NumUsedBones);
		SimulationModel.UsedBoneIndices.Reserve(NumUsedBones);
		for (const int32 BoneIndex : FleshSkeleton.TransformToBoneIndex)
		{
			const int32 ValidBoneIndex = BoneInfos.IsValidIndex(BoneIndex) ? BoneIndex : 0;
			SimulationModel.UsedBoneNames.Add(BoneInfos.IsValidIndex(ValidBoneIndex) ? BoneInfos[ValidBoneIndex].Name : NAME_None);
			SimulationModel.UsedBoneIndices.Add(ValidBoneIndex);
		}
		SimulationModel.ReferenceBoneIndex = BoneInfos.Num() ? 0 : INDEX_NONE;

		// Bound bones need skinning matrices even when no render section uses them, and flesh bindings can use any collection bone
		TArray<uint16> RequiredBones;
		RequiredBones.Reserve(BoneInfos.Num());
		for (int32 BoneIndex = 0; BoneIndex < BoneInfos.Num(); ++BoneIndex)
		{
			RequiredBones.Add((uint16)BoneIndex);
		}
		for (FChaosDeformableSimulationLodModel& LodModel : SimulationModel.DeformableSimulationLodModels)
		{
			LodModel.RequiredExtraBoneIndices = RequiredBones;
		}
		return SimulationModel;
	}

	TArray<TSharedRef<const FManagedArrayCollection>> GetFleshCollections(const UFleshAsset& FleshAsset)
	{
		return FleshAsset.GetFleshCollection().IsValid() ?
			TArray<TSharedRef<const FManagedArrayCollection>>{ FleshAsset.GetFleshCollection().ToSharedRef() } :
			TArray<TSharedRef<const FManagedArrayCollection>>();
	}
}  // namespace UE::Chaos::Deformable::Private
