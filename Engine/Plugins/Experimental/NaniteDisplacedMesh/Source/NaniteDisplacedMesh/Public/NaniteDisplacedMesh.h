// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/CriticalSection.h"
#include "Interfaces/Interface_AsyncCompilation.h"
#include "IO/IoHash.h"
#include "RenderCommandFence.h"
#include "Rendering/NaniteResources.h"
#include "StaticMeshResources.h"

#if WITH_EDITORONLY_DATA
#include "Nanite/NaniteMeshDataSection.h"
#endif

#include "NaniteDisplacedMesh.generated.h"

#define UE_API NANITEDISPLACEDMESH_API

class FQueuedThreadPool;
enum class EQueuedWorkPriority : uint8;
struct FPropertyChangedEvent;

class FNaniteBuildAsyncCacheTask;
class UNaniteDisplacedMesh;
class UStaticMesh;
class UTexture;
namespace Nanite { struct FNaniteMeshDataStats; }
namespace UE::RenderCore { struct FOnRenderingAvailableRegistration; }

USTRUCT(BlueprintType)
struct FNaniteDisplacedMeshDisplacementMap
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, Category = Displacement)
	TObjectPtr<UTexture2D> Texture;

	UPROPERTY(EditAnywhere, Category = Displacement)
	float Magnitude = 0.0f;

	UPROPERTY(EditAnywhere, Category = Displacement)
	float Center = 0.0f;
		
	/**
	 * UV channel used for sampling the displacement texture.
	 */
	UPROPERTY(EditAnywhere, Category = Texture, AdvancedDisplay, meta = (ClampMin = 0, ClampMax = 7))
	int32 UVChannel = 0;
	
	/**
	 * UV channel used for masking the displacement. If the value is -1, then no masking is applied.
	 */
	UPROPERTY(EditAnywhere, Category = Texture, AdvancedDisplay, meta = (ClampMin = -1, ClampMax = 7))
	int32 MaskUVChannel = 1;

	/** Tiling applied to the sampling UVs before reading the displacement texture (per axis). */
	UPROPERTY(EditAnywhere, Category = Texture, meta = (AllowPreserveRatio))
	FVector2f UVScale = FVector2f(1.0f, 1.0f);

	/** Offset applied to the sampling UVs (after UVScale) before reading the displacement texture. */
	UPROPERTY(EditAnywhere, Category = Texture)
	FVector2f UVBias = FVector2f(0.0f, 0.0f);

	bool operator==(const FNaniteDisplacedMeshDisplacementMap& Other) const = default;
	bool operator!=(const FNaniteDisplacedMeshDisplacementMap& Other) const = default;

	bool IsEquivalent(const FNaniteDisplacedMeshDisplacementMap& Other) const
	{
		if (GenerateDisplacement())
		{
			return *this == Other;
		}

		return !Other.GenerateDisplacement();
	}

	bool GenerateDisplacement() const
	{
		return Texture && Magnitude > 0.f;
	}
};

USTRUCT(BlueprintType)
struct FNaniteDisplacedMeshParams
{
	GENERATED_BODY()

#if WITH_EDITORONLY_DATA

	UPROPERTY(EditAnywhere, Category = Mesh)
	TObjectPtr<UStaticMesh> BaseMesh;

	/** Controls the precisions of the tesselation, lower values leads to higher precision and denser meshes. */
	UPROPERTY(EditAnywhere, Category = Mesh, meta = (ClampMin = 0.1, ClampMax = 1))
	float RelativeError = 0.03f;

	/** Maximum output triangle count. Acts as a soft budget during tessellation and is enforced exactly by the
	 *  Nanite build trim (min of this and RelativeError). 0 = unlimited. */
	UPROPERTY(EditAnywhere, Category = Mesh, meta = (ClampMin = 0))
	int32 MaxTriangleCount = 0;

	/** Minimum displacement feature size in world units; features smaller than this are not tessellated
	 *  (a low-pass for noisy detail maps). 0 = automatic (derived from RelativeError). */
	UPROPERTY(EditAnywhere, Category = Mesh, meta = (ClampMin = 0))
	float MinFeatureSize = 0.0f;

	UPROPERTY(EditAnywhere, Category = Texture)
	TArray<FNaniteDisplacedMeshDisplacementMap> DisplacementMaps;

	/** Default settings. */
	FNaniteDisplacedMeshParams()
		: BaseMesh(nullptr)
		, RelativeError(0.03f)
	{}

	bool operator==(const FNaniteDisplacedMeshParams& Other) const = default;
	bool operator!=(const FNaniteDisplacedMeshParams& Other) const = default;

	bool IsEquivalent(const FNaniteDisplacedMeshParams& Other) const
	{
		if (BaseMesh != Other.BaseMesh ||
			RelativeError != Other.RelativeError ||
			MaxTriangleCount != Other.MaxTriangleCount ||
			MinFeatureSize != Other.MinFeatureSize ||
			DisplacementMaps.Num() != Other.DisplacementMaps.Num())
		{
			return false;
		}

		for (int32 i = 0; i < DisplacementMaps.Num(); i++)
		{
			if (!DisplacementMaps[i].IsEquivalent(Other.DisplacementMaps[i]))
			{
				return false;
			}
		}

		return true;
	}

	UE_API void ClearInvalidAssetsForDisplacement();

	/*
	 * Does the settings would result in the creation of some rendering data
	 */
	UE_API bool IsDisplacementRequired() const;

	static UE_API bool CanUseAssetForDisplacement(const UObject* InAsset);

#endif // WITH_EDITORONLY_DATA
};

#if WITH_EDITOR && WITH_EDITORONLY_DATA
struct FValidatedNaniteDisplacedMeshParams
{
	FValidatedNaniteDisplacedMeshParams(const FNaniteDisplacedMeshParams& InParams)
		: ValidatedParams(InParams)
	{
		ValidatedParams.ClearInvalidAssetsForDisplacement();
	}

	FValidatedNaniteDisplacedMeshParams(FNaniteDisplacedMeshParams&& InParams)
		: ValidatedParams(MoveTemp(InParams))
	{
		ValidatedParams.ClearInvalidAssetsForDisplacement();
	}

	/*
	 * Does the settings would result in the creation of some rendering data
	 */
	UE_API bool IsDisplacementRequired() const;

	operator const FNaniteDisplacedMeshParams&() const
	{
		return ValidatedParams;
	}

	// Consume the validated nanite displaced mesh params
	FNaniteDisplacedMeshParams ConvertToNaniteDisplacedMeshParams()
	{
		return MoveTemp(ValidatedParams);
	}

private:
	FNaniteDisplacedMeshParams ValidatedParams;
};

#endif //WITH_EDITOR && WITH_EDITORONLY_DATA

struct FNaniteData
{
	TPimplPtr<Nanite::FResources> ResourcesPtr;

#if WITH_EDITORONLY_DATA
	// Material section information that matches displaced mesh. Build input for cooking; a cooked game never reads it.
	Nanite::FMeshDataSectionArray MeshSections;

	// Diagnostic per-category byte breakdown of the built Nanite data (see Nanite::FNaniteMeshDataStats).
	// Populated by the build and carried through the displaced-mesh DDC value; editor-only.
	// Null when there is no breakdown, for example a DDC record written before it existed.
	TPimplPtr<Nanite::FNaniteMeshDataStats> MeshDataStats;
#endif
};

UCLASS(MinimalAPI)
class UNaniteDisplacedMesh : public UObject, public IInterface_AsyncCompilation
{
	GENERATED_BODY()

	friend class FNaniteBuildAsyncCacheTask;

public:
	UE_API UNaniteDisplacedMesh(const FObjectInitializer& Init);

	UE_API virtual void Serialize(FArchive& Ar) override;
	UE_API virtual void PostLoad() override;
	UE_API virtual void BeginDestroy() override;
	UE_API virtual bool IsReadyForFinishDestroy() override;
	UE_API virtual bool NeedsLoadForTargetPlatform(const ITargetPlatform* TargetPlatform) const override;

	UE_API void InitResources();
	UE_API void ReleaseResources();

	UE_API bool HasValidNaniteData() const;

	inline Nanite::FResources* GetNaniteData()
	{
		return Data.ResourcesPtr.Get();
	}

	inline const Nanite::FResources* GetNaniteData() const
	{
		return Data.ResourcesPtr.Get();
	}

#if WITH_EDITOR
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual void BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual void ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual void ClearAllCachedCookedPlatformData() override;

	/** Return the FNaniteData for a specific target platform, or nullptr if it hasn't been built.
	 *  The running platform's data lives in the main Data field; other platforms live in the
	 *  internal per-platform cache keyed by the platform's DDC key hash. Call
	 *  BeginCacheForCookedPlatformData + poll IsCachedCookedPlatformDataLoaded first. */
	UE_API FNaniteData* GetNaniteDataForPlatform(const ITargetPlatform* TargetPlatform);

	/** Return a multi-line textual breakdown of the inputs that feed CreateDerivedDataKeyHash
	 *  for the given platform: version GUIDs, the base mesh's static mesh DDC key (which
	 *  carries the platform-variable suffix tokens), displacement-map settings, and the ARM
	 *  suffix when applicable. Diagnostic only — diffing this string between two builds
	 *  localizes which component caused the DDC key to flip. Empty if Nanite or displacement
	 *  isn't enabled for the platform. */
	UE_API FString GetDerivedDataKeyDescription(const ITargetPlatform* TargetPlatform) const;

	/** Set a per-process salt that is mixed into CreateDerivedDataKeyHash to force the DDC
	 *  key to differ between builds. Used by determinism-investigation tools to ensure each
	 *  iteration of a loop actually re-runs the Nanite builder instead of returning cached
	 *  bytes from a previous build. Pass an empty string to clear. Intentionally NOT
	 *  surfaced in GetDerivedDataKeyDescription so the description stays comparable across
	 *  diagnostic iterations. Diagnostic use only — pollutes the DDC with salt-keyed
	 *  entries that will never be re-read; pair with -DDC=Cold to keep the local cache
	 *  clean. */
	UE_API static void SetDiagnosticDDCKeySalt(FStringView Salt);
	UE_API static FString GetDiagnosticDDCKeySalt();

	/** Returns whether or not the asset is currently being compiled */
	UE_API bool IsCompiling() const override;

	/** Try to cancel any pending async tasks.
	 *  Returns true if there is no more async tasks pending, false otherwise.
	 */
	UE_API bool TryCancelAsyncTasks();

	/** Returns false if there is currently an async task running */
	UE_API bool IsAsyncTaskComplete() const;

	/**
	* Wait until all async tasks are complete, up to a time limit
	* Returns true if all tasks are completed
	**/
	UE_API bool WaitForAsyncTasks(float TimeLimitSeconds);

	/** Make sure all async tasks are completed before returning */
	UE_API void FinishAsyncTasks();

private:
	friend class FNaniteDisplacedMeshCompilingManager;
	UE_API void Reschedule(FQueuedThreadPool* InThreadPool, EQueuedWorkPriority InPriority);
#endif

public:
#if WITH_EDITORONLY_DATA
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Parameters, meta=(EditCondition = "bIsEditable"))
	FNaniteDisplacedMeshParams Parameters;

	/**
	 * Was this asset created by a procedural tool?
	 * This flag is generally set by tool that created the asset.
	 * It's used to tell the users that they shouldn't modify the asset by themselves.
	 */
	UPROPERTY(VisibleAnywhere, BlueprintReadWrite, Category = Asset, AdvancedDisplay)
	bool bIsEditable = true;
#endif

private:
	bool bIsInitialized = false;

	// Data used to render this displaced mesh with Nanite.
	FNaniteData Data;

	FRenderCommandFence ReleaseResourcesFence;

#if WITH_EDITOR
	static void HandleRenderingAvailable();
	static UE::RenderCore::FOnRenderingAvailableRegistration RenderingAvailableRegistration;
#endif // WITH_EDITOR

#if WITH_EDITOR
	UE_API FIoHash CreateDerivedDataKeyHash(const ITargetPlatform* TargetPlatform);
	UE_API FIoHash BeginCacheDerivedData(const ITargetPlatform* TargetPlatform);
	UE_API bool PollCacheDerivedData(const FIoHash& KeyHash) const;
	UE_API void EndCacheDerivedData(const FIoHash& KeyHash);

	/** Synchronously cache and return derived data for the target platform. */
	UE_API FNaniteData& CacheDerivedData(const ITargetPlatform* TargetPlatform);

	FIoHash DataKeyHash;
	TMap<FIoHash, TUniquePtr<FNaniteData>> DataByPlatformKeyHash;
	TMap<FIoHash, TPimplPtr<FNaniteBuildAsyncCacheTask>> CacheTasksByKeyHash;

	/**
	 * Cooked data per platform, published on the game thread when IsCachedCookedPlatformDataLoaded succeeds. Cook saves,
	 * which may run on worker threads, only read it. Published data is never rebuilt or freed until its platform is cleared.
	 * A null entry is published empty data, which each save creates locally.
	 */
	TMap<const ITargetPlatform*, const FNaniteData*> CookedDataByPlatform;
	FRWLock CookedDataLock;
	UE_API void PublishCookedData(const ITargetPlatform* TargetPlatform, const FIoHash& KeyHash);
	/** Key of a running platform build that went into DataByPlatformKeyHash because Data was published, leaving Data stale. */
	FIoHash DivertedRunningPlatformKeyHash;
	UE_API void RebuildDivertedRunningPlatformData();

	DECLARE_MULTICAST_DELEGATE(FOnNaniteDisplacedMeshRenderingDataChanged);
	FOnNaniteDisplacedMeshRenderingDataChanged OnRenderingDataChanged;
#endif

public:
#if WITH_EDITOR
	typedef FOnNaniteDisplacedMeshRenderingDataChanged::FDelegate FOnRebuild;
	UE_API FDelegateHandle RegisterOnRenderingDataChanged(const FOnRebuild& Delegate);
	UE_API void UnregisterOnRenderingDataChanged(FDelegateUserObject Unregister);
	UE_API void UnregisterOnRenderingDataChanged(FDelegateHandle Handle);

	UE_API void NotifyOnRenderingDataChanged();
#endif

private:
	friend class UGeneratedNaniteDisplacedMeshEditorSubsystem;
#if WITH_EDITOR
	DECLARE_EVENT_OneParam(UNaniteDisplacedMesh, FOnNaniteDisplacmentMeshDependenciesChanged, UNaniteDisplacedMesh*);
	static UE_API FOnNaniteDisplacmentMeshDependenciesChanged OnDependenciesChanged;
#endif
};

#undef UE_API
