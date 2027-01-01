// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Chaos/ChaosCacheToAnimation.h"

#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/Skeleton.h"
#include "AnimationUtils.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Chaos/CacheCollection.h"
#include "Chaos/ChaosCache.h"
#include "Chaos/ChaosCacheInterpolationMode.h"
#include "Engine/SkeletalMesh.h"
#include "GeometryCollection/Facades/CollectionTransformFacade.h"
#include "GeometryCollection/GeometryCollection.h"
#include "GeometryCollection/GeometryCollectionComponent.h"
#include "GeometryCollection/GeometryCollectionEngineConversion.h"
#include "GeometryCollection/GeometryCollectionObject.h"
#include "GeometryCollection/TransformCollection.h"
#include "Materials/MaterialInterface.h"
#include "Misc/PackageName.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogChaosCacheExport, Log, All);

#define LOCTEXT_NAMESPACE "ChaosCacheToAnimation"

namespace UE::ChaosCachingEditor::Private
{
	template <typename T>
	static T* CreateAssetInPackage(const FString& PackageDir, const FString& BaseName)
	{
		FString UniqueName = BaseName;
		FString PackageName = PackageDir / UniqueName;
		int32 Suffix = 0;
		// Check both on-disk (DoesPackageExist) AND in-memory (FindPackage): the export doesn't save,
		// so a second run into the same folder before saving would otherwise reuse a name already held by an
		// unsaved package. NewObject on that outer would then destroy/reinitialize the previously created
		// asset in place, invalidating pointers the earlier caller is still holding.
		while (FPackageName::DoesPackageExist(PackageName) || FindPackage(nullptr, *PackageName) != nullptr)
		{
			UniqueName = FString::Printf(TEXT("%s_%d"), *BaseName, ++Suffix);
			PackageName = PackageDir / UniqueName;
		}

		UPackage* Package = CreatePackage(*PackageName);
		if (!Package)
		{
			return nullptr;
		}

		return NewObject<T>(Package, *UniqueName, RF_Public | RF_Standalone | RF_Transactional);
	}

	template <typename T>
	static T* LoadAssetByName(const FString& PackageDir, const FString& AssetName)
	{
		const FString PackageName = PackageDir / AssetName;
		if (!FPackageName::DoesPackageExist(PackageName))
		{
			return nullptr;
		}
		const FString ObjectPath = PackageName + TEXT(".") + AssetName;
		return LoadObject<T>(nullptr, *ObjectPath);
	}

	static const UGeometryCollection* GetGeometryCollectionFromCache(const UChaosCache& Cache)
	{
		UObject* Template = Cache.GetSpawnableTemplate().DuplicatedTemplate;
		const UGeometryCollectionComponent* GCComp = Cast<UGeometryCollectionComponent>(Template);
		return GCComp ? GCComp->GetRestCollection() : nullptr;
	}

	static void PopulateAnimSequenceFromCache(UAnimSequence& AnimSequence, const UChaosCache& Cache, const FGeometryCollection& Collection, const FFrameRate SampleRate, bool bExportInComponentSpace)
	{
		const GeometryCollection::Facades::FCollectionTransformFacade TransformFacade(Collection);
		const TManagedArray<FString>* BoneNameStrings = TransformFacade.IsValid() ? TransformFacade.FindBoneNames() : nullptr;
		if (!BoneNameStrings)
		{
			UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' - transform facade has no bone names; anim sequence will be empty", *Cache.GetName());
			return;
		}

		USkeleton* AnimSkeleton = AnimSequence.GetSkeleton();
		if (!AnimSkeleton)
		{
			UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' - No skeleton found, anim sequence will be empty", *Cache.GetName());
			return;
		}

		const FReferenceSkeleton& RefSkeleton = AnimSkeleton->GetReferenceSkeleton();
		const TArray<FTransform>& RefBonePose = RefSkeleton.GetRefBonePose();
		const int32 NumBones = RefSkeleton.GetNum();
		if (NumBones <= 0)
		{
			UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' - Empty skeleton; anim sequence will be empty", *Cache.GetName());
			return;
		}

		IAnimationDataController& Controller = AnimSequence.GetController();
		Controller.InitializeModel();
		Controller.OpenBracket(LOCTEXT("ExportChaosCache", "Export Chaos Cache to AnimSequence"));

		Controller.SetFrameRate(SampleRate);

		const int32 NumFrames = FMath::Max(1, FMath::CeilToInt(Cache.RecordedDuration * SampleRate.AsDecimal()));
		Controller.SetNumberOfFrames(FFrameNumber(NumFrames));

		const float FrameInterval = static_cast<float>(SampleRate.AsInterval());

		// Chaos caches don't necessarily start recording at simulation time 0 
		const float StartTime = Cache.GetStartTime();

		// Actor -> component correction ( Recorded transforms are in the recording cache manager actor's local frame )
		const FTransform ComponentToActor = Cache.GetSpawnableTemplate().ComponentTransform;
		const FTransform ComponentToActorInv = bExportInComponentSpace ? ComponentToActor.Inverse() : FTransform::Identity;

		// Compose bone WORLD ref pose by walking the skeleton hierarchy parent-first.
		// GetRefBonePose is guaranteed to be ordered so parents come before children.
		TArray<FTransform> BoneRefWorld;
		BoneRefWorld.SetNum(NumBones);
		for (int32 BoneIdx = 0; BoneIdx < NumBones; ++BoneIdx)
		{
			const int32 ParentIdx = RefSkeleton.GetParentIndex(BoneIdx);
			if (ParentIdx == INDEX_NONE)
			{
				BoneRefWorld[BoneIdx] = RefBonePose[BoneIdx];
			}
			else
			{
				BoneRefWorld[BoneIdx] = RefBonePose[BoneIdx] * BoneRefWorld[ParentIdx];
			}
		}

		// Chaos cache tracks are per-particle and only cover the time the particle was active
		// a leaf piece isn't recorded while its cluster is intact, so its earliest key is at break time, not the piece's true rest.
		// Anchoring the delta on the piece's rest transform from the geometry collection (ComputeCollectionSpaceTransform) gets us the correct actor-space rigid motion 
		// regardless of when the track started.
		// For frames before a track's first key, the piece was still clustered under its parent; we handle that by falling back to "follow parent" (see the per-frame loop below).
		struct FBoneTrackData
		{
			bool bHasTrack = false;
			float FirstKeyTime = 0.0f;                // Cache time at which the track's first key was recorded.
			FTransform CollectionSpaceTransformInv = FTransform::Identity;
			TArray<FTransform> Recorded;              // Length == NumFrames, uniformly sampled.
		};

		TArray<FBoneTrackData> PerBoneData;
		PerBoneData.SetNum(NumBones);

		// Pre-compute all rest world transforms in one batch
		const TArray<FTransform> CollectionSpaceTransforms = TransformFacade.ComputeCollectionSpaceTransforms();

		const int32 NumTracks = Cache.ParticleTracks.Num();
		for (int32 TrackIdx = 0; TrackIdx < NumTracks; ++TrackIdx)
		{
			if (!Cache.TrackToParticle.IsValidIndex(TrackIdx))
			{
				continue;
			}
			const int32 ParticleIdx = Cache.TrackToParticle[TrackIdx];
			if (!BoneNameStrings->IsValidIndex(ParticleIdx))
			{
				continue;
			}

			const FName BoneName(*(*BoneNameStrings)[ParticleIdx]);
			const int32 BoneIdx = RefSkeleton.FindBoneIndex(BoneName);
			if (BoneIdx == INDEX_NONE)
			{
				UE_LOGF(LogChaosCacheExport, Verbose, "Cache '%ls' - skipping particle %d, bone '%ls' not in skeleton", *Cache.GetName(), ParticleIdx, *BoneName.ToString());
				continue;
			}

			FBoneTrackData& Data = PerBoneData[BoneIdx];
			Cache.SampleParticleTrackUniform(TrackIdx, NumFrames, FrameInterval, StartTime, Data.Recorded);
			if (Data.Recorded.Num() != NumFrames)
			{
				continue;
			}

			float FirstKeyTime = 0.0f, LastKeyTime = 0.0f;
			if (!Cache.GetParticleTrackKeyTimeRange(TrackIdx, FirstKeyTime, LastKeyTime))
			{
				continue;
			}
			Data.FirstKeyTime = FirstKeyTime;

			// Anchor delta on the piece's ACTUAL rest world (from the GC), not on Recorded[0].
			// Recorded[0] can be a clamp of the first available key when the track didn't cover frame 0.
			if (!CollectionSpaceTransforms.IsValidIndex(ParticleIdx))
			{
				continue;
			}
			Data.CollectionSpaceTransformInv = CollectionSpaceTransforms[ParticleIdx].Inverse();
			Data.bHasTrack = true;
		}

		// Compute per-bone world transform per frame, parent-first inside each frame so a child can inherit its parent's current motion when the child isn't recorded yet.
		TArray<TArray<FTransform>> BoneWorldPerFrame;
		BoneWorldPerFrame.SetNum(NumBones);
		for (int32 BoneIdx = 0; BoneIdx < NumBones; ++BoneIdx)
		{
			BoneWorldPerFrame[BoneIdx].SetNumUninitialized(NumFrames);
		}

		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			// Compare against the same absolute cache time we sampled at, so frame 0 is anchored at StartTime (== earliest recorded key) rather than at absolute 0.
			const float TimeSeconds = StartTime + static_cast<float>(Frame) * FrameInterval;

			for (int32 BoneIdx = 0; BoneIdx < NumBones; ++BoneIdx)
			{
				const int32 ParentIdx = RefSkeleton.GetParentIndex(BoneIdx);
				const FBoneTrackData& Data = PerBoneData[BoneIdx];
				const bool bTrackActive = Data.bHasTrack && (TimeSeconds >= Data.FirstKeyTime);

				if (bTrackActive)
				{
					// Rigid motion from piece's actual rest to its recorded pose at time T. 
					// Post-multiply by ComponentToActorInv (identity unless bExportInComponentSpace) to shift the anchor from the recording actor's origin to the source component's origin.
					const FTransform DeltaT = Data.CollectionSpaceTransformInv * Data.Recorded[Frame] * ComponentToActorInv;
					BoneWorldPerFrame[BoneIdx][Frame] = BoneRefWorld[BoneIdx] * DeltaT;
				}
				else if (ParentIdx == INDEX_NONE)
				{
					// Root without a track — stay at ref pose.
					BoneWorldPerFrame[BoneIdx][Frame] = BoneRefWorld[BoneIdx];
				}
				else
				{
					// Piece hasn't been simulated at this frame yet (still clustered). 
					// Follow parent's current motion so the child moves rigidly with the parent 
					const FTransform ChildRefLocal = BoneRefWorld[BoneIdx] * BoneRefWorld[ParentIdx].Inverse();
					BoneWorldPerFrame[BoneIdx][Frame] = ChildRefLocal * BoneWorldPerFrame[ParentIdx][Frame];
				}
			}
		}

		// Convert each cached bone's world  transforms into per-parent local transforms for the AnimSequence.
		// Bones without any track data at all keep the ref pose — we skip authoring a curve for them.
		TArray<FVector3f> PosKeys;
		TArray<FQuat4f>   RotKeys;
		TArray<FVector3f> ScaleKeys;
		PosKeys.SetNumUninitialized(NumFrames);
		RotKeys.SetNumUninitialized(NumFrames);
		ScaleKeys.SetNumUninitialized(NumFrames);

		for (int32 BoneIdx = 0; BoneIdx < NumBones; ++BoneIdx)
		{
			if (!PerBoneData[BoneIdx].bHasTrack)
			{
				continue;
			}

			const int32 ParentIdx = RefSkeleton.GetParentIndex(BoneIdx);
			for (int32 Frame = 0; Frame < NumFrames; ++Frame)
			{
				const FTransform& BoneWorld = BoneWorldPerFrame[BoneIdx][Frame];
				FTransform BoneLocal;
				if (ParentIdx == INDEX_NONE)
				{
					BoneLocal = BoneWorld;
				}
				else
				{
					// LocalTransform = BoneWorld * ParentWorld.Inverse(): world-at-T -> parent-local-at-T.
					BoneLocal = BoneWorld * BoneWorldPerFrame[ParentIdx][Frame].Inverse();
				}
				PosKeys[Frame]   = FVector3f(BoneLocal.GetTranslation());
				RotKeys[Frame]   = FQuat4f(BoneLocal.GetRotation());
				ScaleKeys[Frame] = FVector3f(BoneLocal.GetScale3D());
			}

			const FName BoneName = RefSkeleton.GetBoneName(BoneIdx);
			Controller.AddBoneCurve(BoneName);
			Controller.SetBoneTrackKeys(BoneName, PosKeys, RotKeys, ScaleKeys);
		}

		Controller.NotifyPopulated();
		Controller.CloseBracket();
	}
} // namespace UE::ChaosCachingEditor::Private

namespace UE::ChaosCachingEditor
{
	TArray<FChaosCacheExportedAssets> ExportChaosCacheCollection(const UChaosCacheCollection& InCacheCollection, const FChaosCacheExportOptions& InOptions)
	{
		using namespace UE::ChaosCachingEditor::Private;

		TArray<FChaosCacheExportedAssets> Results;

		if (!InOptions.SampleRate.IsValid() || InOptions.SampleRate.AsDecimal() <= 0.0)
		{
			UE_LOGF(LogChaosCacheExport, Error, "ExportChaosCacheCollection: invalid sample rate");
			return Results;
		}

		const FString CacheCollectionName = InCacheCollection.GetName();


		struct FSkeletalAssetsPerRestCollection
		{
			USkeletalMesh* SkeletalMesh = nullptr;
			USkeleton* Skeleton = nullptr;

			bool IsValid() const
			{
				return (SkeletalMesh && Skeleton);
			}

			void Clear()
			{
				Skeleton = nullptr;
				SkeletalMesh = nullptr;
			}
		};
		TMap<const UGeometryCollection*, FSkeletalAssetsPerRestCollection> SkeletalAssetsPerRestCollection;

		for (const UChaosCache* CachePtr : InCacheCollection.GetCaches())
		{
			if (!CachePtr)
			{
				continue;
			}

			const FName CacheName = CachePtr->GetFName();
			
			const UGeometryCollection* RestCollection = GetGeometryCollectionFromCache(*CachePtr);
			if (!RestCollection)
			{
				UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' has no UGeometryCollectionComponent template - skipped", *CacheName.ToString());
				continue;
			}

			const TSharedPtr<FGeometryCollection, ESPMode::ThreadSafe> Collection = RestCollection->GetGeometryCollection();
			if (!Collection.IsValid())
			{
				UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' rest collection has no geometry - skipped", *CacheName.ToString());
				continue;
			}

			// Because multiple caches can share the same rest collection, the exported asset names should not use the cache name as a base
			const FString SkelAssetsExportBaseName = CacheCollectionName + TEXT("_") + RestCollection->GetFName().ToString();
			const FString SkelName = TEXT("SK_") + SkelAssetsExportBaseName;
			const FString SkelMeshName = TEXT("SKM_") + SkelAssetsExportBaseName;

			FSkeletalAssetsPerRestCollection& SkeletalAssets = SkeletalAssetsPerRestCollection.FindOrAdd(RestCollection);
			if (InOptions.bReuseExistingSkeleton && !SkeletalAssets.IsValid())
			{
				if (SkeletalAssets.Skeleton == nullptr)
				{
					SkeletalAssets.Skeleton = LoadAssetByName<USkeleton>(InOptions.AssetPackagePath, SkelName);
				}
				if (SkeletalAssets.SkeletalMesh == nullptr)
				{
					SkeletalAssets.SkeletalMesh = LoadAssetByName<USkeletalMesh>(InOptions.AssetPackagePath, SkelMeshName);
				}
			}
			bool bSkeletonWasCreated = false;

			// Check if we can reuse existing assets
			if (InOptions.bReuseExistingSkeleton)
			{
				if (SkeletalAssets.IsValid())
				{
					const int32 SkelBoneCount = SkeletalAssets.Skeleton->GetReferenceSkeleton().GetNum();
					const int32 CollectionTransformCount = Collection->NumElements(FTransformCollection::TransformGroup);
					if (SkelBoneCount != CollectionTransformCount)
					{
						SkeletalAssets.Clear(); // clear for regeneration
						UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' - existing skeleton '%ls' has %d bones but rest collection has %d transforms; Creating new ones", *CacheName.ToString(), *SkelName, SkelBoneCount, CollectionTransformCount);
					}
				}
				else
				{
					UE_LOGF(LogChaosCacheExport, Warning, "Cache '%ls' - reuse requested but '%ls' and/or '%ls' not found in %ls; Creating new ones", *CacheName.ToString(), *SkelName, *SkelMeshName, *InOptions.AssetPackagePath);
				}
			}

			if (!SkeletalAssets.IsValid())
			{
				SkeletalAssets.Skeleton = CreateAssetInPackage<USkeleton>(InOptions.AssetPackagePath, SkelName);
				if (SkeletalAssets.Skeleton == nullptr)
				{
					SkeletalAssets.Clear();
					UE_LOGF(LogChaosCacheExport, Error, "Failed to create skeleton asset (%ls) for cache '%ls'", *SkelName, *CacheName.ToString());
					continue;
				}
				SkeletalAssets.SkeletalMesh = CreateAssetInPackage<USkeletalMesh>(InOptions.AssetPackagePath, SkelMeshName);
				if (SkeletalAssets.SkeletalMesh == nullptr)
				{
					SkeletalAssets.Clear();
					UE_LOGF(LogChaosCacheExport, Error, "Failed to create skeletal mesh asset (%ls) for cache '%ls'", *SkelMeshName, *CacheName.ToString());
					continue;
				}

				FGeometryCollectionEngineConversion::ConvertCollectionToSkeletalMesh(*Collection, RestCollection->Materials, *SkeletalAssets.SkeletalMesh, *SkeletalAssets.Skeleton);
				SkeletalAssets.SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(SkeletalAssets.Skeleton);

				bSkeletonWasCreated = true;
			}
			
			if (!SkeletalAssets.IsValid())
			{
				ensure(false);
				continue;
			}

			// export animation 
			const FString AnimExportBaseName = SkelAssetsExportBaseName + TEXT("_") + CacheName.ToString();
			const FString AnimName = TEXT("A_") + AnimExportBaseName;
			UAnimSequence* AnimSequence = CreateAssetInPackage<UAnimSequence>(InOptions.AssetPackagePath, AnimName);
			if (!AnimSequence)
			{
				UE_LOGF(LogChaosCacheExport, Error, "Failed to create AnimSequence asset for cache '%ls'", *CacheName.ToString());
				continue;
			}
			AnimSequence->SetSkeleton(SkeletalAssets.Skeleton);
			AnimSequence->BoneCompressionSettings = FAnimationUtils::GetDefaultAnimationRecorderBoneCompressionSettings();

			PopulateAnimSequenceFromCache(*AnimSequence, *CachePtr, *Collection, InOptions.SampleRate, InOptions.bExportInComponentSpace);

			if (bSkeletonWasCreated)
			{
				FAssetRegistryModule::AssetCreated(SkeletalAssets.Skeleton);
				FAssetRegistryModule::AssetCreated(SkeletalAssets.SkeletalMesh);
				SkeletalAssets.Skeleton->MarkPackageDirty();
				SkeletalAssets.SkeletalMesh->MarkPackageDirty();
			}
			FAssetRegistryModule::AssetCreated(AnimSequence);
			AnimSequence->MarkPackageDirty();

			FChaosCacheExportedAssets Entry;
			Entry.CacheName    = FName(*CachePtr->GetName());
			Entry.Skeleton     = SkeletalAssets.Skeleton;
			Entry.SkeletalMesh = SkeletalAssets.SkeletalMesh;
			Entry.AnimSequence = AnimSequence;
			Results.Add(MoveTemp(Entry));
		}

		return Results;
	}
}

TArray<FChaosCacheExportedAssets> UChaosCacheAnimationExportLibrary::ExportChaosCacheCollectionToAnimation(
	const UChaosCacheCollection* CacheCollection,
	FChaosCacheExportOptions Options)
{
	if (!CacheCollection)
	{
		UE_LOGF(LogChaosCacheExport, Error, "ExportChaosCacheCollectionToAnimation: null CacheCollection");
		return {};
	}
	return UE::ChaosCachingEditor::ExportChaosCacheCollection(*CacheCollection, Options);
}

#undef LOCTEXT_NAMESPACE
