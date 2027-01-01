// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Concepts/Enum.h"
#include "Engine/SkinnedAsset.h"
#include "Dataflow/DataflowContent.h"
#include "Dataflow/DataflowInstance.h"
#include "DeformableAssetBase.generated.h"

#define UE_API CHAOSDEFORMABLEBASEENGINE_API

class FSkeletalMeshModel;
class FSkeletalMeshRenderData;
class FSkinnedAssetCompilationContext;
class ITargetPlatform;
class UDataflow;
class UActorComponent;
class UMaterialInterface;
class UPhysicsAsset;
class USkeleton;
struct FChaosDeformableSimulationModelBase;
struct FManagedArrayCollection;
namespace UE::RenderCore { struct FOnRenderingAvailableRegistration; }

/**
 * Async build property lock identifiers for UChaosDeformableAssetBase.
 * Bits 0-31 are reserved for this base class. Derived classes (e.g. UChaosClothAsset, UDeformableAsset)
 * use bits 32-63 via the generic AcquireAsyncProperty/ReleaseAsyncProperty/WaitUntilAsyncPropertyReleased
 * templates declared on the base, which left-shift derived enum values by 32.
 * The base class uses these bits directly via the EChaosDeformableAssetBaseAsyncProperties specializations.
 */
UENUM()
enum class EChaosDeformableAssetBaseAsyncProperties : uint32
{
	None = 0,
	RenderData = 1 << 0,
	RefSkeleton = 1 << 1,
	HasVertexColors = 1 << 2,
	OverlayMaterial = 1 << 3,
	OverlayMaterialMaxDrawDistance = 1 << 4,
	All = MAX_uint32
};
ENUM_CLASS_FLAGS(EChaosDeformableAssetBaseAsyncProperties);

/**
 * Shared skinned-asset base for the Chaos cloth and deformable asset families.
 * Hosts the render-data lifecycle, async-build property machinery, and DDC/cook pipeline.
 */
UCLASS(Partial, MinimalAPI, Abstract, BlueprintType)
class UChaosDeformableAssetBase
	: public USkinnedAsset
	, public IDataflowContentOwner
	, public IDataflowInstanceInterface
{
	GENERATED_BODY()

public:
	UE_API UChaosDeformableAssetBase(const FObjectInitializer& ObjectInitializer);

	//~ Begin UChaosDeformableAssetBase interface
	/** Set the specified reference skeleton or a default reference skeleton with a simple root if ReferenceSkeleton is nullptr. */
	UE_API virtual void SetReferenceSkeleton(const FReferenceSkeleton* ReferenceSkeleton);

	/** Return whether the asset has any valid simulation models and is simulation enabled. */
	virtual bool HasValidSimulationModels() const
	PURE_VIRTUAL(UChaosDeformableAssetBase::HasValidSimulationModels, return false;);

	/** Return the number of simulation models in this asset. */
	virtual int32 GetNumSimulationModels() const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetNumSimulationModels, return 0;);

	/** Return the simulation model physical data. */
	virtual TSharedPtr<const FChaosDeformableSimulationModelBase> GetSimulationModel(int32 ModelIndex) const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetSimulationModel, return nullptr;);

	/** Return the name of the specified simulation model. */
	virtual FName GetSimulationModelName(int32 ModelIndex) const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetSimulationModelName, return NAME_None;);

	/** Return the collections for this asset model (one per LOD). */
	virtual const TArray<TSharedRef<const FManagedArrayCollection>>& GetCollections(int32 ModelIndex) const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetCollections, static const TArray<TSharedRef<const FManagedArrayCollection>> EmptyArray; return EmptyArray;);

	/** Return the physics asset used for the simulation by this asset model. */
	virtual const UPhysicsAsset* GetPhysicsAssetForModel(int32 ModelIndex) const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetPhysicsAssetForModel, return nullptr;);

	/** Return the physics asset for collision and bounds, or null if the asset doesn't have a single one. */
	virtual UPhysicsAsset* GetPhysicsAsset() const
	{
		return nullptr;
	}

	/** Return the physics asset whose shapes are used for capsule shadows. */
	UFUNCTION(BlueprintGetter)
	UPhysicsAsset* GetShadowPhysicsAsset() const
	{
		return ShadowPhysicsAsset;
	}

	/** Return the skeleton, or null if the asset has none. It isn't a reliable source of the reference skeleton, use GetRefSkeleton for that. */
	virtual USkeleton* GetSkeleton()
	{
		return nullptr;
	}
	virtual const USkeleton* GetSkeleton() const
	{
		return nullptr;
	}

	/** Set the skeleton. Does nothing if the asset type has none. */
	virtual void SetSkeleton(USkeleton* InSkeleton) {}

	/** Return the asset GUID used to match the render sections for this asset model. */
	virtual FGuid GetAssetGuid(int32 ModelIndex) const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetAssetGuid, return FGuid(););

#if WITH_EDITOR
	/** Load the running-platform render data from the DDC if cached, otherwise leave the render data untouched for the caller to rebuild. */
	UE_API virtual void CacheDerivedData(FSkinnedAssetCompilationContext* Context);

	/**
	 * Create a simplified copy of this asset suitable for preview rendering (thumbnails, etc.).
	 * @param Outer The outer object for the preview copy.
	 * @param Flags Object flags for the preview copy.
	 * @return A transient asset copy, or nullptr if this asset can be used directly for previewing.
	 */
	virtual UChaosDeformableAssetBase* CreatePreviewAssetCopy(UObject* Outer, EObjectFlags Flags) const { return nullptr; }

	// TODO: Add a virtual sim-preview-render-data hook so CreateSimModelPreviewAsset can move here for SKM-based Deformable previews.
#endif
	//~ End UChaosDeformableAssetBase interface

	//~ Begin IDataflowContentOwner interface
	UE_API virtual TObjectPtr<UDataflowBaseContent> CreateDataflowContent() override;
	UE_API virtual void WriteDataflowContent(const TObjectPtr<UDataflowBaseContent>& DataflowContent) const override;
	UE_API virtual void ReadDataflowContent(const TObjectPtr<UDataflowBaseContent>& DataflowContent) override;
	//~ End IDataflowContentOwner interface

	//~ Begin IDataflowInstanceInterface interface
	UE_API virtual const FDataflowInstance& GetDataflowInstance() const override;
	UE_API virtual FDataflowInstance& GetDataflowInstance() override;
	//~ End IDataflowInstanceInterface interface

	//~ Begin UObject interface
	UE_API virtual void BeginDestroy() override;
	UE_API virtual bool IsReadyForFinishDestroy() override;
	UE_API virtual void Serialize(FArchive& Ar) override;
	UE_API virtual void PostLoad() override;
	UE_API virtual void PostInitProperties() override;
#if WITH_EDITOR
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;

	/** Cooked-save/cook helpers operate on the running-platform render data via BuildDerivedDataKey. */
	UE_API virtual void BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual void ClearAllCachedCookedPlatformData() override;
#endif
	UE_API virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	//~ End UObject interface

#if !UE_BUILD_SHIPPING
	/** Return the memory usage of the render data and simulation models, for the families' memory report console commands. */
	UE_API FString BuildMemoryReport() const;
#endif

	//~ Begin USkinnedAsset interface
	UE_API virtual FReferenceSkeleton& GetRefSkeleton() override;
	UE_API virtual const FReferenceSkeleton& GetRefSkeleton() const override;
	UE_API virtual FSkeletalMeshLODInfo* GetLODInfo(int32 Index) override;
	UE_API virtual const FSkeletalMeshLODInfo* GetLODInfo(int32 Index) const override;
	virtual FMatrix GetComposedRefPoseMatrix(FName BoneName) const override
	{
		return FMatrix::Identity;
	}
	virtual FMatrix GetComposedRefPoseMatrix(int32 BoneIndex) const override
	{
		return FMatrix::Identity;
	}
	UE_API virtual const FMeshUVChannelInfo* GetUVChannelData(int32 MaterialIndex) const override;
	virtual bool GetSupportRayTracing() const override
	{
		return bSupportRayTracing;
	}
	virtual int32 GetRayTracingMinLOD() const override
	{
		return RayTracingMinLOD;
	}
	virtual TArray<FMatrix44f>& GetRefBasesInvMatrix() override
	{
		return RefBasesInvMatrix;
	}
	virtual const TArray<FMatrix44f>& GetRefBasesInvMatrix() const override
	{
		return RefBasesInvMatrix;
	}
	UE_DEPRECATED_OVERRIDE(5.5, "Use GetLODInfo and GetLODNum instead.")
	virtual TArray<FSkeletalMeshLODInfo>& GetLODInfoArray() override
	{
		return LODInfo;
	}
	UE_DEPRECATED_OVERRIDE(5.5, "Use GetLODInfo and GetLODNum instead.")
	virtual const TArray<FSkeletalMeshLODInfo>& GetLODInfoArray() const override
	{
		return LODInfo;
	}
	UE_API virtual FSkeletalMeshRenderData* GetResourceForRendering() const override;
	virtual int32 GetDefaultMinLod() const override
	{
		return 0;
	}
	virtual const FPerPlatformInt& GetMinLod() const override
	{
		return MinLod;
	}
	virtual TArray<FSkeletalMaterial>& GetMaterials() override
	{
		return Materials;
	}
	virtual const TArray<FSkeletalMaterial>& GetMaterials() const override
	{
		return Materials;
	}
	virtual bool IsMaterialUsed(int32 MaterialIndex) const override
	{
		return Materials.IsValidIndex(MaterialIndex);
	}
	virtual int32 GetLODNum() const override
	{
		return LODInfo.Num();
	}
	virtual FBoxSphereBounds GetBounds() const override
	{
		return Bounds;
	}
	virtual bool HasHalfEdgeBuffer(int32 LODIndex) const override
	{
		return false;
	}

	/** Get the default overlay material used by this mesh */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Material")
	UE_API virtual class UMaterialInterface* GetOverlayMaterial() const override;
	/** Get the default overlay material max draw distance used by this mesh */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Material")
	UE_API virtual float GetOverlayMaterialMaxDrawDistance() const override;
	virtual bool IsValidLODIndex(int32 Index) const override
	{
		return LODInfo.IsValidIndex(Index);
	}
	UE_API virtual int32 GetMinLodIdx(bool bForceLowestLODIdx = false) const override;
	virtual bool NeedCPUData(int32 LODIndex) const override
	{
		return false;
	}
	UE_API virtual bool GetHasVertexColors() const override;
	UE_API virtual int32 GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform) const override;
	virtual const FPerPlatformBool& GetDisableBelowMinLodStripping() const override
	{
		return DisableBelowMinLodStripping;
	}
	UE_API virtual bool IsMinLodQualityLevelEnable() const override;

#if WITH_EDITOR
	virtual bool GetEnableLODStreaming(const class ITargetPlatform* TargetPlatform) const override
	{
		return false;
	}
	virtual int32 GetMaxNumStreamedLODs(const class ITargetPlatform* TargetPlatform) const override
	{
		return 0;
	}
	virtual int32 GetMaxNumOptionalLODs(const ITargetPlatform* TargetPlatform) const override
	{
		return 0;
	}

	/** Build the LOD model of the imported model from the running-platform render data, for assets that are merged from already built pieces. */
	UE_API virtual bool BuildLODModel(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, int32 LODIndex) override;
#endif
#if WITH_EDITORONLY_DATA
	/** Default GetImportedModel returns the inherited MeshModel; derived classes override to add async-property waits. */
	virtual FSkeletalMeshModel* GetImportedModel() const override
	{
		return MeshModel.Get();
	}
#endif
	//~ End USkinnedAsset interface

	const FPerQualityLevelInt& GetQualityLevelMinLod() const
	{
		return MinQualityLevelLOD;
	}
	void SetQualityLevelMinLod(FPerQualityLevelInt InMinLod)
	{
		MinQualityLevelLOD = MoveTemp(InMinLod);
	}

	/** Change the default overlay material used by this mesh */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Material")
	UE_API void SetOverlayMaterial(class UMaterialInterface* NewOverlayMaterial);
	/** Change the default overlay material max draw distance used by this mesh */
	UFUNCTION(BlueprintCallable, Category = "Rendering|Material")
	UE_API void SetOverlayMaterialMaxDrawDistance(float InMaxDrawDistance);

	/**
	 * Set the Dataflow graph asset for this asset.
	 * @param InDataflow The new dataflow asset.
	 */
	UE_API void SetDataflow(UDataflow* InDataflow);

	/** Return the Dataflow graph asset associated to this asset if any. */
	UE_API UDataflow* GetDataflow();

	/** Return the Dataflow graph asset associated to this asset if any, const version. */
	UE_API const UDataflow* GetDataflow() const;

	/**
	 * Return whether there is a Dataflow graph associated with this asset.
	 * This function can be used in EditCondition.
	 */
	UFUNCTION()
	bool HasDataflow() const
	{
		return GetDataflow() != nullptr;
	}

	UE_API void SetHasVertexColors(bool InbHasVertexColors);

protected:
	/** Current quality level for the quality-level minimum LOD, read from this asset type's MinLodQualityLevel console variable. Only used when IsMinLodQualityLevelEnable returns true. */
	virtual int32 GetMinLodQualityLevel() const
	{
		return INDEX_NONE;
	}

#if WITH_EDITOR
	/** DDC key prefix that distinguishes this asset type's cache entries, e.g. "CHAOSCLOTH", "CHAOSDEFORMABLE". */
	virtual const TCHAR* GetDerivedDataPrefix() const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetDerivedDataPrefix, return TEXT(""););

	/** DDC key version GUID; bump to invalidate cached entries when the on-disk layout changes. */
	virtual const TCHAR* GetDerivedDataVersion() const
	PURE_VIRTUAL(UChaosDeformableAssetBase::GetDerivedDataVersion, return TEXT(""););

	/** Append build settings to a DDC key suffix: GPU bone limits, bone influences, LODInfo GUIDs. */
	UE_API void AppendBuildSettingsToDDCKey(FString& InOutKeySuffix, const ITargetPlatform* TargetPlatform);

	/** Store the current running-platform render data to DDC and set the head DerivedDataKey. */
	UE_API void StoreDerivedData();

	/** True once the head render data carries a DerivedDataKey: set by Build->Store, DDC hit, or cooked-load. */
	UE_API virtual bool IsInitialBuildDone() const override;

	/** Prepare an empty FSkeletalMeshModel sized to the current head render data, used by BuildLODModel on a Cache miss. */
	UE_API virtual void PrepareMeshModel();

	/** True when the asset ships without its own render mesh. */
	virtual bool ShouldStripRenderData() const { return false; }

	/** Maintain the cooked-load head invariant: head holds running-platform render data with matching DerivedDataKey. */
	UE_API void EstablishCookedHeadKey();

	/** Cooked-save render data switch on Ar.CookingTarget(); builds the per-platform variant on miss. */
	UE_API FSkeletalMeshRenderData* GetSerializeRenderData(FArchive& Ar);

	/** Asset-specific BeginPostLoadInternal work, called on the game thread. */
	virtual void BeginPostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context) {}

	/** Asset-specific ExecutePostLoadInternal work, may run on a worker thread. */
	virtual void ExecutePostLoadAssetImpl(FSkinnedAssetPostLoadContext& Context) {}

	//~ Begin USkinnedAsset interface
	UE_API virtual void BeginBuildInternal(FSkinnedAssetBuildContext& Context) override;
	UE_API virtual void FinishBuildInternal(FSkinnedAssetBuildContext& Context) override;
	//~ End USkinnedAsset interface

	/** Convert the per-platform minimum LOD to the per-quality-level minimum LOD when enabled and not yet set. */
	UE_API void ConvertMinLodToQualityLevel();
#endif

	/**
	 * Serialize the render data of a cooked asset.
	 * @return false when saving failed, in which case the archive error is already set.
	 */
	UE_API bool SerializeCookedRenderData(FArchive& Ar);

	/** Called after loading cooked render data and before establishing its DDC key, e.g. to match LODInfo to the cooked LODs. */
	virtual void PostSerializeCookedRenderData() {}

	/** Size LODInfo to the cooked render data's LOD count, floored at the one LOD minimum a built asset always has. */
	UE_API void MatchLODInfoToCookedRenderData();

	/** Resolve the names of base-class async property bits (bits 0-31) for diagnostic logging. */
	UE_API virtual FString GetAsyncPropertyName(uint64 Property) const override;

	/** Resolve the names of both the derived-class async property bits (bits 32-63) and the base-class bits. */
	template <UE::CEnum EnumType>
	FString GetAsyncPropertyNameWithDerived(uint64 Property) const
	{
		constexpr uint64 DerivedShift = 32ull;
		constexpr uint64 BaseMask = (1ull << DerivedShift) - 1ull;

		FString Result;
		if (const uint64 DerivedBits = Property >> DerivedShift)
		{
			Result = StaticEnum<EnumType>()->GetValueOrBitfieldAsString(DerivedBits);
		}
		if (const uint64 BaseBits = Property & BaseMask)
		{
			const FString BaseName = UChaosDeformableAssetBase::GetAsyncPropertyName(BaseBits);
			if (!BaseName.IsEmpty())
			{
				if (!Result.IsEmpty())
				{
					Result += TEXT("|");
				}
				Result += BaseName;
			}
		}
		return Result;
	}

	/** Update all properties for components currently using this asset, directly or through Skeletal Mesh clothing data. */
	UE_API virtual void OnPropertyChanged(const bool bReregisterComponents = false) const;

	/** Update all components and Skeletal Mesh clothing data currently using this asset. Game thread only. */
	UE_API virtual void OnAssetChanged(const bool bReregisterComponents = true) const;

	/** Return all components currently using this asset, directly or through Skeletal Mesh clothing data. Game thread only. */
	UE_API virtual TArray<UActorComponent*> GetDependentComponents() const;

	/** Finish any pending async compilation of this asset before rebuilding it. */
	UE_API void FinishAsyncCompilation();

	/** Reregister all components using this asset to reset the simulation in case anything has changed. */
	UE_DEPRECATED(5.7, "Use OnAssetChanged instead.")
	UE_API void ReregisterComponents() const;

	/** Lock properties that should not be modified/accessed during async build. */
	template <UE::CEnum EnumType>
	void AcquireAsyncProperty(const EnumType AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType = ESkinnedAssetAsyncPropertyLockType::ReadWrite)
	{
		checkf((uint64)AsyncProperties <= (uint64)TNumericLimits<uint32>::Max(), TEXT("Cannot have more than 32 async properties per derived class."));
		Super::AcquireAsyncProperty((uint64)AsyncProperties << 32ull, LockType);
	}

	/** Release properties that should not be modified/accessed during async build. */
	template <UE::CEnum EnumType>
	void ReleaseAsyncProperty(const EnumType AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType = ESkinnedAssetAsyncPropertyLockType::ReadWrite)
	{
		checkf((uint64)AsyncProperties <= (uint64)TNumericLimits<uint32>::Max(), TEXT("Cannot have more than 32 async properties per derived class."));
		Super::ReleaseAsyncProperty((uint64)AsyncProperties << 32ull, LockType);
	}

	/**
	 * Wait for the asset to finish compilation to protect internal skinned asset data from race conditions during async build.
	 * This should be called before accessing all async accessible properties.
	 */
	template <UE::CEnum EnumType>
	void WaitUntilAsyncPropertyReleased(const EnumType AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType = ESkinnedAssetAsyncPropertyLockType::ReadWrite) const
	{
		checkf((uint64)AsyncProperties <= (uint64)TNumericLimits<uint32>::Max(), TEXT("Cannot have more than 32 async properties per derived class."));
		WaitUntilAsyncPropertyReleasedInternal((uint64)AsyncProperties << 32ull, LockType);
	}

	/** Set render data. */
	UE_API void SetResourceForRendering(TUniquePtr<FSkeletalMeshRenderData>&& InSkeletalMeshRenderData);

	/** Initialize all render resources. */
	UE_API void InitResources();

	/** Safely release the render data. */
	UE_API void ReleaseResources();

	/** Pre-calculate refpose-to-local transforms. */
	UE_API void CalculateInvRefMatrices();

	/** Calculate bounds from the render data's position vertex buffer. */
	UE_API void CalculateBounds();

	/** Set the screen sizes of the LODInfo entries from FirstLODIndex onward, each LOD halving the previous LOD's screen size. */
	UE_API void SetDefaultScreenSizes(int32 FirstLODIndex);

	UE_DEPRECATED(5.6, "This property isn't deprecated, but the proper getter and setter should be used instead in order to preserve correct behavior.")
	UPROPERTY(EditAnywhere, Category = "Dataflow")
	FDataflowInstance DataflowInstance;

	/** List of materials for this asset. Set by the Dataflow evaluation. */
	UPROPERTY(EditAnywhere, Category = Materials, Meta = (EditCondition = "!HasDataflow()"))
	TArray<FSkeletalMaterial> Materials;

	/** Struct containing information for each LOD level, such as materials to use, and when use the LOD. Not currently editable or customizable through the Dataflow. */
	UPROPERTY(VisibleAnywhere, EditFixedSize, Category = LevelOfDetails)
	TArray<FSkeletalMeshLODInfo> LODInfo;

	/** Set the Minimum LOD by Quality Level. This property is used when this asset type's Min LOD Per Quality Levels project setting is enabled. Otherwise, the (per platform) Minimum LOD value is used.*/
	UPROPERTY(EditAnywhere, Category = LODSettings, meta = (DisplayName = "Quality Level Minimum LOD"))
	FPerQualityLevelInt MinQualityLevelLOD = 0;

	UPROPERTY(EditAnywhere, Category = LODSettings)
	FPerPlatformBool DisableBelowMinLodStripping;

	/** Set the Minimum LOD by platform. This property is overridden by "Quality Level Minimum LOD" when this asset type's Min LOD Per Quality Levels project setting is enabled.*/
	UPROPERTY(EditAnywhere, Category = LODSettings, Meta = (DisplayName = "Minimum LOD"))
	FPerPlatformInt MinLod = 0;

	/** Enable raytracing for this asset. */
	UPROPERTY(EditAnywhere, Category = RayTracing)
	uint8 bSupportRayTracing : 1;

	/** Minimum raytracing LOD for this asset. */
	UPROPERTY(EditAnywhere, Category = RayTracing)
	int32 RayTracingMinLOD;

	/**
	 * Physics asset whose shapes will be used for shadowing when components have bCastCharacterCapsuleDirectShadow or bCastCharacterCapsuleIndirectShadow enabled.
	 * Only spheres and sphyl shapes in the physics asset can be supported.  The more shapes used, the higher the cost of the capsule shadows will be.
	 */
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, BlueprintGetter = GetShadowPhysicsAsset, Category = Lighting)
	TObjectPtr<class UPhysicsAsset> ShadowPhysicsAsset;

	/** Default translucent material to blend on top of this mesh. Mesh will be rendered twice - once with a base material and once with overlay material */
	UE_DEPRECATED(5.6, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = Rendering)
	TObjectPtr<class UMaterialInterface> OverlayMaterial;

	/** Default max draw distance for overlay material. A distance of 0 indicates that overlay will be culled using primitive max distance. */
	UE_DEPRECATED(5.6, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = Rendering)
	float OverlayMaterialMaxDrawDistance;

	UE_DEPRECATED(5.6, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY()
	uint8 bHasVertexColors : 1 = false;

	/** Reference skeleton created from the provided skeleton asset. */
	UE_DEPRECATED(5.4, "This must be protected for async build, always use the accessors even internally.")
	FReferenceSkeleton RefSkeleton;

	/** Bounds for this asset. */
	UPROPERTY()
	FBoxSphereBounds Bounds;

	/** A fence which is used to keep track of the rendering thread releasing the static mesh resources. */
	FRenderCommandFence ReleaseResourcesFence;

#if WITH_EDITORONLY_DATA
	/** Transient source mesh model used to feed BuildLODModel during Cache(); built in PrepareMeshModel() and reset once GetPlatformSkeletalMeshRenderData() finishes caching. */
	TSharedPtr<FSkeletalMeshModel> MeshModel;
#endif

private:
	/** Lock base-class async property bits (0-31) directly, without the derived-class left-shift by 32. */
	template <>
	void AcquireAsyncProperty<EChaosDeformableAssetBaseAsyncProperties>(const EChaosDeformableAssetBaseAsyncProperties AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType)
	{
		Super::AcquireAsyncProperty((uint64)AsyncProperties, LockType);
	}

	/** Release base-class async property bits (0-31) directly, without the derived-class left-shift by 32. */
	template <>
	void ReleaseAsyncProperty<EChaosDeformableAssetBaseAsyncProperties>(const EChaosDeformableAssetBaseAsyncProperties AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType)
	{
		Super::ReleaseAsyncProperty((uint64)AsyncProperties, LockType);
	}

	/** Wait for base-class async property bits (0-31) directly, without the derived-class left-shift by 32. */
	template <>
	void WaitUntilAsyncPropertyReleased<EChaosDeformableAssetBaseAsyncProperties>(const EChaosDeformableAssetBaseAsyncProperties AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType) const
	{
		WaitUntilAsyncPropertyReleasedInternal((uint64)AsyncProperties, LockType);
	}

	//~ Begin USkinnedAsset interface
	UE_API virtual void BeginPostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;
	UE_API virtual void ExecutePostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;
	UE_API virtual void FinishPostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;
	//~ End USkinnedAsset interface

#if WITH_EDITOR
	/** Get or build platform-specific render data for cooking via the linked-list pattern. */
	UE_API FSkeletalMeshRenderData& GetPlatformSkeletalMeshRenderData(const ITargetPlatform* TargetPlatform, bool bIsSerializeSaving);

	/** Register the OnPackageReloaded delegate to call OnAssetChanged() when reloading this asset. */
	void RegisterOnPackageReloadedDelegate();
	/** Unregister the OnPackageReloaded delegate. */
	void UnregisterOnPackageReloadedDelegate();
#endif

#if WITH_EDITOR
	static void HandleRenderingAvailable();
	static UE::RenderCore::FOnRenderingAvailableRegistration RenderingAvailableRegistration;
#endif // WITH_EDITOR

	/** Rendering data. */
	TUniquePtr<FSkeletalMeshRenderData> SkeletalMeshRenderData;

	/** Reference skeleton precomputed bases. */
	TArray<FMatrix44f> RefBasesInvMatrix;

	/** Mesh-space ref pose, where parent matrices are applied to ref pose matrices. */
	TArray<FMatrix> CachedComposedRefPoseMatrices;
};

#undef UE_API
