// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ChaosDeformableBase/DeformableAssetBase.h"
#include "ChaosDeformableBase/DeformablePieceBase.h"
#include "ReferenceSkeleton.h"
#include "DeformableAsset.generated.h"

#define UE_API CHAOSDEFORMABLEENGINE_API

class FSkeletalMeshModel;
struct FSkeletalMeshLODInfo;
class FSkeletalMeshLODRenderData;
struct FChaosDeformableSimulationModelBase;
struct FManagedArrayCollection;
class UChaosClothAssetBase;
class UDeformableAsset;
class UFleshAsset;

UENUM()
enum class EChaosDeformablePieceAssetType : uint8
{
	None,
	Cloth,
	Flesh
};

UENUM()
enum class EDeformableAssetAsyncProperties : uint64
{
	None = 0,
	ThumbnailInfo = 1 << 0,
	ImportedModel = 1 << 1,
	DeformableCollection = 1 << 2,
	All = MAX_uint32  // Max is uint32 as we need some space for the UChaosDeformableAssetBase ones
};
ENUM_CLASS_FLAGS(EDeformableAssetAsyncProperties);

USTRUCT()
struct FChaosDeformablePiece final : public FChaosDeformablePieceBase
{
	GENERATED_BODY()

	/** Cloth pieces hold a copy of the source cloth model, flesh pieces an empty model with one LOD per collection. */
	TSharedRef<FChaosDeformableSimulationModelBase> SimulationModel;

	UPROPERTY()
	EChaosDeformablePieceAssetType Type = EChaosDeformablePieceAssetType::None;

	UE_API FChaosDeformablePiece();
	UE_API ~FChaosDeformablePiece();
	UE_API FChaosDeformablePiece(
		FName InName,
		FGuid InAssetGuid,
		const UPhysicsAsset* InPhysicsAsset,
		const FChaosDeformableSimulationModelBase& InSimulationModel,
		const TArray<TSharedRef<const FManagedArrayCollection>>& InCollections,
		EChaosDeformablePieceAssetType InType);

	FChaosDeformablePiece(const TArray<FChaosDeformablePiece>& Pieces, int32 ModelIndex) : FChaosDeformablePiece(Pieces[ModelIndex]) {}

	UE_API FChaosDeformablePiece(const UChaosClothAssetBase& ClothAssetBase, int32 ModelIndex);
	UE_API FChaosDeformablePiece(const UFleshAsset& FleshAsset, int32 ModelIndex);
	UE_API FChaosDeformablePiece(const FChaosDeformablePiece& Other);

	UE_API FChaosDeformablePiece(FChaosDeformablePiece&& Other);

	UE_API FChaosDeformablePiece& operator=(const FChaosDeformablePiece& Other);
	UE_API FChaosDeformablePiece& operator=(FChaosDeformablePiece&& Other);

	UE_API bool Serialize(FArchive& Ar);

	/** Remap the model bone indices to a merged skeleton (see UE::Chaos::DeformableAssetBase::MergeSourceAsset). */
	void RemapBoneIndices(const TArray<int32>& BoneMap);
};

template<>
struct TStructOpsTypeTraits<FChaosDeformablePiece> : public TStructOpsTypeTraitsBase2<FChaosDeformablePiece>
{
	enum
	{
		WithSerializer = true,
	};
};

/**
 * Deformable asset that merges cloth, flesh and outfit pieces into one simulation.
 */
UCLASS(MinimalAPI, hidecategories = Object, BlueprintType, PrioritizeCategories = ("Dataflow"))
class UDeformableAsset : public UChaosDeformableAssetBase
{
	GENERATED_BODY()
public:
	UE_API UDeformableAsset(const FObjectInitializer& ObjectInitializer);
	UE_API UDeformableAsset(FVTableHelper& Helper);
	UE_API virtual ~UDeformableAsset() override;

	UE_API void Build(const TArray<TObjectPtr<UObject>>& InAssets);

	//~ Begin UObject interface
	UE_API virtual void Serialize(FArchive& Ar) override;
	UE_API virtual void PostLoad() override;
	//~ End UObject interface

	//~ Begin USkinnedAsset interface
	UE_API virtual bool IsValidLODIndex(int32 Index) const override;
	UE_API virtual bool IsMinLodQualityLevelEnable() const override;
#if WITH_EDITOR
	UE_API virtual FString BuildDerivedDataKey(const ITargetPlatform* TargetPlatform) override;
	virtual const TCHAR* GetDerivedDataPrefix() const override
	{
		return TEXT("CHAOSDEFORMABLE");
	}
	UE_API virtual const TCHAR* GetDerivedDataVersion() const override;
#endif
	//~ End USkinnedAsset interface
	
	//~ Begin UChaosDeformableAssetBase interface
	virtual bool HasValidSimulationModels() const override;
	virtual int32 GetNumSimulationModels() const override;
	virtual FName GetSimulationModelName(int32 ModelIndex) const override;
	virtual TSharedPtr<const FChaosDeformableSimulationModelBase> GetSimulationModel(int32 ModelIndex) const override;
	UE_API virtual const TArray<TSharedRef<const FManagedArrayCollection>>& GetCollections(int32 ModelIndex) const override;
	UE_API virtual const UPhysicsAsset* GetPhysicsAssetForModel(int32 ModelIndex) const override;
	UE_API virtual FGuid GetAssetGuid(int32 ModelIndex) const override;
	//~ End UChaosDeformableAssetBase interface

	//~ Begin deformable simulation model accessors
	/** Return the piece asset type (cloth or flesh) of the specified model. */
	UE_API virtual EChaosDeformablePieceAssetType GetAssetType(int32 ModelIndex) const;

	/** Return whether any piece has simulation mesh data at the given LOD. */
	UE_API bool HasAnySimulationMeshData(int32 LodIndex) const;
	//~ End deformable simulation model accessors

	/** Return the per-LOD collections holding this asset's solver-shared data; entry 0 also carries the LOD-invariant keys. */
	UE_API const TArray<TSharedRef<const FManagedArrayCollection>>& GetDeformableCollections() const;

	/** Return the collection carrying the LOD-invariant keys (the LOD 0 entry by convention), or null when no collections are authored. */
	UE_API TSharedPtr<const FManagedArrayCollection> GetLODInvariantCollection() const;

	/** Replace the per-LOD collections. */
	UE_API void SetDeformableCollections(TArray<FManagedArrayCollection>&& InCollections);

	/** Update property values on the per-LOD and piece collections without rebuilding; false (and no change) if the layout doesn't match. */
	UE_API bool UpdateCollectionProperties(TArray<FManagedArrayCollection>&& InDeformableCollections, const TArray<TArray<TSharedRef<const FManagedArrayCollection>>>& InPieceCollections);

	/** Return the resolved per-LOD solver property collections; lazily resolved from the per-LOD and piece collections. */
	UE_API const TArray<TSharedRef<const FManagedArrayCollection>>& GetSolverPropertyCollections() const;
	UE_API const TArray<FChaosDeformablePiece>& GetPieces() const;

	/** Return the data between pieces (embedded spring sets keyed by piece guid) merged from the input assets, one collection per LOD. */
	TConstArrayView<TSharedRef<const FManagedArrayCollection>> GetCrossPieceCollections() const;
private:
	//~ Begin USkinnedAsset interface
#if WITH_EDITOR
	/** Thread-safe part. USkinnedAsset Interface. */
	UE_API virtual void ExecuteBuildInternal(FSkinnedAssetBuildContext& Context) override;
	virtual void BeginPostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context) override;
	virtual void ExecutePostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context) override;
#endif
	/** Convert async property from enum value to string. */
	UE_API virtual FString GetAsyncPropertyName(uint64 Property) const override;
	//~ End USkinnedAsset interface

	//~ Begin UChaosDeformableAssetBase interface
	virtual void PostSerializeCookedRenderData() override;
	virtual int32 GetMinLodQualityLevel() const override;
	//~ End UChaosDeformableAssetBase interface

	/** Rebuild the per-LOD solver property collections from the LOD-invariant and piece collections. */
	void ResolveSolverPropertyCollections(int32 NumLODs);

	/** Merge one source asset's pieces, skeleton, materials, render data and cross-piece springs into this asset. */
	void MergeSourceAsset(const FReferenceSkeleton& InRefSkeleton, const FSkeletalMeshRenderData* InRenderData, TConstArrayView<FSkeletalMaterial> InMaterials,
		TArray<FChaosDeformablePiece>&& InPieces, TConstArrayView<TSharedRef<const FManagedArrayCollection>> InCrossPieceCollections,
		FSkeletalMeshRenderData& OutRenderData);

	/** A unique identifier as used by the section rendering code. */
	UPROPERTY()
	FGuid AssetGuid;

	UPROPERTY()
	TArray<FChaosDeformablePiece> Pieces;

	/** Data between pieces (embedded spring sets keyed by piece guid), one collection per LOD; mirrors UChaosOutfitAsset::CrossClothCollections, serialized manually. */
	TArray<TSharedRef<const FManagedArrayCollection>> CrossPieceCollections;

	/** Per-LOD collections holding solver-shared data (entry 0 carries the LOD-invariant keys by convention); serialized manually since a TSharedRef can't be a UPROPERTY. */
	TArray<TSharedRef<const FManagedArrayCollection>> DeformableCollections;

	/** Per-LOD solver property collections; not serialized, deterministically re-resolved from the per-LOD and piece collections. */
	TArray<TSharedRef<const FManagedArrayCollection>> SolverPropertyCollections;
};

#undef UE_API
