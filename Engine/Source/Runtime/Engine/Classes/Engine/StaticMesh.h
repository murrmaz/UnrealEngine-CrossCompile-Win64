// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/AsyncWork.h"
#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/Object.h"
#include "UObject/StrongObjectPtr.h"
#include "Misc/Guid.h"
#include "Templates/SubclassOf.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/ScriptMacros.h"
#include "Interfaces/Interface_AssetUserData.h"
#include "RenderCommandFence.h"
#include "Interfaces/Interface_AsyncCompilation.h"
#include "MeshUVChannelInfo.h"
#include "Engine/MeshNaniteSettings.h"
#include "Engine/StaticMaterial.h"
#include "Engine/StaticMeshBuildMeshDescriptionsParams.h"
#include "Engine/StreamableRenderAsset.h"
#include "Tasks/Task.h"
#include "Templates/UniquePtr.h"
#include "UObject/PerPlatformProperties.h"
#include "PerQualityLevelProperties.h"

#include "StaticMesh.generated.h"

#define UE_API ENGINE_API

class FSpeedTreeWind;
class FStaticMeshLODGroup;
class FStaticMeshLODSettings;
class FStaticMeshRenderData;
class FStripDataFlags;
class UAssetUserData;
class UMaterialInterface;
class UStaticMeshComponent;
class UStaticMeshDescription;
class FStaticMeshUpdate;
class UPackage;
struct FMeshDescription;
struct FStaticMeshLODResources;
class IStaticMeshComponent;
struct FStaticMeshRenderDataBuildData;
struct FStaticMeshSection;
struct FStaticMeshSourceModel;
struct FVertexInstanceID;
enum class EStaticMeshSerializePoint : uint8;
namespace UE::StaticMesh { struct FRenderDataEngine; }
namespace UE::StaticMesh::Private { struct FStaticMeshBuildHost; }

/*-----------------------------------------------------------------------------
	Async Static Mesh Compilation
-----------------------------------------------------------------------------*/

enum class EStaticMeshAsyncProperties : uint32
{
	None                    = 0,
	RenderData              = 1 << 0,
	//OccluderData            = 1 << 1,
	SourceModels            = 1 << 2,
	SectionInfoMap          = 1 << 3,
	OriginalSectionInfoMap  = 1 << 4,
	NavCollision            = 1 << 5,
	LightmapUVVersion       = 1 << 6,
	BodySetup               = 1 << 7,
	LightingGuid            = 1 << 8,
	ExtendedBounds          = 1 << 9,
	NegativeBoundsExtension = 1 << 10,
	PositiveBoundsExtension = 1 << 11,
	StaticMaterials         = 1 << 12,
	LightmapUVDensity       = 1 << 13,
	IsBuiltAtRuntime        = 1 << 14,
	MinLOD                  = 1 << 15,
	LightMapCoordinateIndex = 1 << 16,
	LightMapResolution      = 1 << 17,
	HiResSourceModel		= 1 << 18,
	UseLegacyTangentScaling = 1 << 19,

	All                     = MAX_uint32
};

inline const TCHAR* ToString(EStaticMeshAsyncProperties Value)
{
	switch (Value)
	{
		case EStaticMeshAsyncProperties::None: 
			return TEXT("None");
		case EStaticMeshAsyncProperties::RenderData: 
			return TEXT("RenderData");
		case EStaticMeshAsyncProperties::SourceModels: 
			return TEXT("SourceModels");
		case EStaticMeshAsyncProperties::SectionInfoMap: 
			return TEXT("SectionInfoMap");
		case EStaticMeshAsyncProperties::OriginalSectionInfoMap:
			return TEXT("OriginalSectionInfoMap");
		case EStaticMeshAsyncProperties::NavCollision: 
			return TEXT("NavCollision");
		case EStaticMeshAsyncProperties::LightmapUVVersion: 
			return TEXT("LightmapUVVersion");
		case EStaticMeshAsyncProperties::BodySetup: 
			return TEXT("BodySetup");
		case EStaticMeshAsyncProperties::LightingGuid: 
			return TEXT("LightingGuid");
		case EStaticMeshAsyncProperties::ExtendedBounds: 
			return TEXT("ExtendedBounds");
		case EStaticMeshAsyncProperties::NegativeBoundsExtension:
			return TEXT("NegativeBoundsExtension");
		case EStaticMeshAsyncProperties::PositiveBoundsExtension:
			return TEXT("PositiveBoundsExtension");
		case EStaticMeshAsyncProperties::StaticMaterials: 
			return TEXT("StaticMaterials");
		case EStaticMeshAsyncProperties::LightmapUVDensity: 
			return TEXT("LightmapUVDensity");
		case EStaticMeshAsyncProperties::IsBuiltAtRuntime: 
			return TEXT("IsBuiltAtRuntime");
		case EStaticMeshAsyncProperties::MinLOD:
			return TEXT("MinLOD");
		case EStaticMeshAsyncProperties::LightMapCoordinateIndex:
			return TEXT("LightMapCoordinateIndex");
		case EStaticMeshAsyncProperties::LightMapResolution:
			return TEXT("LightMapResolution");
		case EStaticMeshAsyncProperties::HiResSourceModel:
			return TEXT("HiResSourceModel");
		case EStaticMeshAsyncProperties::UseLegacyTangentScaling:
			return TEXT("UseLegacyTangentScaling");
		case EStaticMeshAsyncProperties::All:
		default: 
			check(false); 
			return TEXT("Unknown");
	}
}

ENUM_CLASS_FLAGS(EStaticMeshAsyncProperties);

class FStaticMeshPostLoadContext;
class FStaticMeshBuildContext;

#if WITH_EDITOR

// Any thread implicated in the static mesh build must have a valid scope to be granted access to protected properties without causing any stalls.
class FStaticMeshAsyncBuildScope
{
public:
	FStaticMeshAsyncBuildScope(const UStaticMesh* StaticMesh)
	{
		PreviousScope = StaticMeshBeingAsyncCompiled;
		StaticMeshBeingAsyncCompiled = StaticMesh;
	}

	~FStaticMeshAsyncBuildScope()
	{
		check(StaticMeshBeingAsyncCompiled);
		StaticMeshBeingAsyncCompiled = PreviousScope;
	}

	static bool ShouldWaitOnLockedProperties(const UStaticMesh* StaticMesh)
	{
		return StaticMeshBeingAsyncCompiled != StaticMesh;
	}

private:
	const UStaticMesh* PreviousScope = nullptr;
	// Only the thread(s) compiling this static mesh will have full access to protected properties without causing any stalls.
	static thread_local const UStaticMesh* StaticMeshBeingAsyncCompiled;
};

/**
 * Worker used to perform async static mesh compilation.
 */
class AUTORTFM_DISABLE FStaticMeshAsyncBuildWorker : public FNonAbandonableTask
{
public:
	UStaticMesh* StaticMesh;
	TUniquePtr<FStaticMeshPostLoadContext> PostLoadContext;
	TUniquePtr<FStaticMeshBuildContext> BuildContext;

	/** Initialization constructor. */
	FStaticMeshAsyncBuildWorker(
		UStaticMesh* InStaticMesh,
		TUniquePtr<FStaticMeshBuildContext>&& InBuildContext)
		: StaticMesh(InStaticMesh)
		, PostLoadContext(nullptr)
		, BuildContext(MoveTemp(InBuildContext))
	{
	}

	/** Initialization constructor. */
	FStaticMeshAsyncBuildWorker(
		UStaticMesh* InStaticMesh,
		TUniquePtr<FStaticMeshPostLoadContext>&& InPostLoadContext)
		: StaticMesh(InStaticMesh)
		, PostLoadContext(MoveTemp(InPostLoadContext))
		, BuildContext(nullptr)
	{
	}

	void MarkAsCanceled();

	inline TStatId GetStatId() const
	{
		RETURN_QUICK_DECLARE_CYCLE_STAT(FStaticMeshAsyncBuildWorker, STATGROUP_ThreadPoolAsyncTasks);
	}

	void DoWork();
};

struct AUTORTFM_DISABLE FStaticMeshAsyncBuildTask : public FAsyncTask<FStaticMeshAsyncBuildWorker>
{
	FStaticMeshAsyncBuildTask(
		UStaticMesh* InStaticMesh,
		TUniquePtr<FStaticMeshPostLoadContext>&& InPostLoadContext)
		: FAsyncTask<FStaticMeshAsyncBuildWorker>(InStaticMesh, MoveTemp(InPostLoadContext))
		, StaticMesh(InStaticMesh)
	{
	}

	FStaticMeshAsyncBuildTask(
		UStaticMesh* InStaticMesh,
		TUniquePtr<FStaticMeshBuildContext>&& InBuildContext)
		: FAsyncTask<FStaticMeshAsyncBuildWorker>(InStaticMesh, MoveTemp(InBuildContext))
		, StaticMesh(InStaticMesh)
	{
	}

	const UStaticMesh* StaticMesh;
};
#endif // #if WITH_EDITOR

/*-----------------------------------------------------------------------------
	Legacy mesh optimization settings.
-----------------------------------------------------------------------------*/

/** Optimization settings used to simplify mesh LODs. */
UENUM()
enum ENormalMode : int
{
	NM_PreserveSmoothingGroups,
	NM_RecalculateNormals,
	NM_RecalculateNormalsSmooth,
	NM_RecalculateNormalsHard,
	TEMP_BROKEN,
	ENormalMode_MAX,
};

UENUM()
enum EImportanceLevel : int
{
	IL_Off,
	IL_Lowest,
	IL_Low,
	IL_Normal,
	IL_High,
	IL_Highest,
	TEMP_BROKEN2,
	EImportanceLevel_MAX,
};

/** Enum specifying the reduction type to use when simplifying static meshes. */
UENUM()
enum EOptimizationType : int
{
	OT_NumOfTriangles,
	OT_MaxDeviation,
	OT_MAX,
};

/** Old optimization settings. */
USTRUCT()
struct FStaticMeshOptimizationSettings
{
	GENERATED_USTRUCT_BODY()

	/** The method to use when optimizing the skeletal mesh LOD */
	UPROPERTY()
	TEnumAsByte<enum EOptimizationType> ReductionMethod;

	/** If ReductionMethod equals SMOT_NumOfTriangles this value is the ratio of triangles [0-1] to remove from the mesh */
	UPROPERTY()
	float NumOfTrianglesPercentage;

	/**If ReductionMethod equals SMOT_MaxDeviation this value is the maximum deviation from the base mesh as a percentage of the bounding sphere. */
	UPROPERTY()
	float MaxDeviationPercentage;

	/** The welding threshold distance. Vertices under this distance will be welded. */
	UPROPERTY()
	float WeldingThreshold;

	/** Whether Normal smoothing groups should be preserved. If false then NormalsThreshold is used **/
	UPROPERTY()
	bool bRecalcNormals;

	/** If the angle between two triangles are above this value, the normals will not be
	smooth over the edge between those two triangles. Set in degrees. This is only used when PreserveNormals is set to false*/
	UPROPERTY()
	float NormalsThreshold;

	/** How important the shape of the geometry is (EImportanceLevel). */
	UPROPERTY()
	uint8 SilhouetteImportance;

	/** How important texture density is (EImportanceLevel). */
	UPROPERTY()
	uint8 TextureImportance;

	/** How important shading quality is. */
	UPROPERTY()
	uint8 ShadingImportance;


	FStaticMeshOptimizationSettings()
	: ReductionMethod( OT_MaxDeviation )
	, NumOfTrianglesPercentage( 1.0f )
	, MaxDeviationPercentage( 0.0f )
	, WeldingThreshold( 0.1f )
	, bRecalcNormals( true )
	, NormalsThreshold( 60.0f )
	, SilhouetteImportance( IL_Normal )
	, TextureImportance( IL_Normal )
	, ShadingImportance( IL_Normal )
	{
	}

	/** Serialization for FStaticMeshOptimizationSettings. */
	inline friend FArchive& operator<<( FArchive& Ar, FStaticMeshOptimizationSettings& Settings )
	{
		Ar << Settings.ReductionMethod;
		Ar << Settings.MaxDeviationPercentage;
		Ar << Settings.NumOfTrianglesPercentage;
		Ar << Settings.SilhouetteImportance;
		Ar << Settings.TextureImportance;
		Ar << Settings.ShadingImportance;
		Ar << Settings.bRecalcNormals;
		Ar << Settings.NormalsThreshold;
		Ar << Settings.WeldingThreshold;

		return Ar;
	}

};

/*-----------------------------------------------------------------------------
	UStaticMesh
-----------------------------------------------------------------------------*/

/**
 * Per-section settings.
 */
USTRUCT()
struct FMeshSectionInfo
{
	GENERATED_USTRUCT_BODY()

	/** Index in to the Materials array on UStaticMesh. */
	UPROPERTY()
	int32 MaterialIndex;

	/** If true, collision is enabled for this section. */
	UPROPERTY()
	bool bEnableCollision;

	/** If true, this section will cast shadows. */
	UPROPERTY()
	bool bCastShadow;

	/** If true, this section will be visible in ray tracing Geometry. */
	UPROPERTY()
	bool bVisibleInRayTracing;

	/** If true, this section will affect lighting methods that use Distance Fields. */
	UPROPERTY()
	bool bAffectDistanceFieldLighting;

	/** If true, this section will always considered opaque in ray tracing Geometry. */
	UPROPERTY()
	bool bForceOpaque;

	/** Default values. */
	FMeshSectionInfo()
		: MaterialIndex(0)
		, bEnableCollision(true)
		, bCastShadow(true)
		, bVisibleInRayTracing(true)
		, bAffectDistanceFieldLighting(true)
		, bForceOpaque(false)
	{
	}

	/** Default values with an explicit material index. */
	explicit FMeshSectionInfo(int32 InMaterialIndex)
		: MaterialIndex(InMaterialIndex)
		, bEnableCollision(true)
		, bCastShadow(true)
		, bVisibleInRayTracing(true)
		, bAffectDistanceFieldLighting(true)
		, bForceOpaque(false)
	{
	}

	/** Comparison for mesh section info. */
	friend bool operator==(const FMeshSectionInfo& A, const FMeshSectionInfo& B);
	friend bool operator!=(const FMeshSectionInfo& A, const FMeshSectionInfo& B);
};

/**
 * Map containing per-section settings for each section of each LOD.
 */
USTRUCT()
struct FMeshSectionInfoMap
{
	GENERATED_USTRUCT_BODY()

	/** Maps an LOD+Section to the material it should render with. */
	UPROPERTY()
	TMap<uint32,FMeshSectionInfo> Map;

	/** Serialize. */
	void Serialize(FArchive& Ar);

	/** Clears all entries in the map resetting everything to default. */
	UE_API void Clear();

	/** Get the number of section for a LOD. */
	UE_API int32 GetSectionNumber(int32 LODIndex) const;

	/** Return true if the section exist, false otherwise. */
	UE_API bool IsValidSection(int32 LODIndex, int32 SectionIndex) const;

	/** Gets per-section settings for the specified LOD + section. */
	UE_API FMeshSectionInfo Get(int32 LODIndex, int32 SectionIndex) const;

	/** Sets per-section settings for the specified LOD + section. */
	UE_API void Set(int32 LODIndex, int32 SectionIndex, FMeshSectionInfo Info);

	/** Resets per-section settings for the specified LOD + section to defaults. */
	UE_API void Remove(int32 LODIndex, int32 SectionIndex);

	/** Copies per-section settings from the specified section info map. */
	UE_API void CopyFrom(const FMeshSectionInfoMap& Other);

	/** Returns true if any section of the specified LOD has collision enabled. */
	bool AnySectionHasCollision(int32 LodIndex) const;
};

#if WITH_EDITOR
/**
 * Editor-only outputs of a static mesh build that must be committed back to the owning
 * UStaticMesh by a single deterministic apply step once the build completes
 * (UStaticMesh::ApplyBuildOutputs). The builder itself must not mutate the asset: several of
 * its inputs (e.g. LOD0 section material indices) feed the derived data key, so mid-build
 * writes make the key indeterminate between cache attempts.
 */
struct FStaticMeshBuildOutputs
{
	/** Full post-build section info maps: the pre-build state plus entries the builder produced for generated/reduced LODs. */
	FMeshSectionInfoMap SectionInfoMap;
	FMeshSectionInfoMap OriginalSectionInfoMap;

	/** True if the builder produced section info entries that differ from the pre-build state. */
	bool bSectionInfoMapModified = false;
};
#endif // WITH_EDITOR

USTRUCT()
struct FAssetEditorOrbitCameraPosition
{
	GENERATED_USTRUCT_BODY()

	FAssetEditorOrbitCameraPosition()
		: bIsSet(false)
		, CamOrbitPoint(ForceInitToZero)
		, CamOrbitZoom(ForceInitToZero)
		, CamOrbitRotation(ForceInitToZero)
	{
	}

	FAssetEditorOrbitCameraPosition(const FVector& InCamOrbitPoint, const FVector& InCamOrbitZoom, const FRotator& InCamOrbitRotation)
		: bIsSet(true)
		, CamOrbitPoint(InCamOrbitPoint)
		, CamOrbitZoom(InCamOrbitZoom)
		, CamOrbitRotation(InCamOrbitRotation)
	{
	}

	/** Whether or not this has been set to a valid value */
	UPROPERTY()
	bool bIsSet;

	/** The position to orbit the camera around */
	UPROPERTY()
	FVector	CamOrbitPoint;

	/** The distance of the camera from the orbit point */
	UPROPERTY()
	FVector CamOrbitZoom;

	/** The rotation to apply around the orbit point */
	UPROPERTY()
	FRotator CamOrbitRotation;
};

#if WITH_EDITOR
/** delegate type for pre mesh build events */
DECLARE_MULTICAST_DELEGATE_OneParam(FOnPreMeshBuild, class UStaticMesh*);
/** delegate type for post mesh build events */
DECLARE_MULTICAST_DELEGATE_OneParam(FOnPostMeshBuild, class UStaticMesh*);
#endif

USTRUCT()
struct FStaticMaterialMinimalInfo
{
	GENERATED_USTRUCT_BODY()

	FStaticMaterialMinimalInfo(FName InMaterialSlotName = NAME_None, FString InMaterialObjectPath = FString())
		: MaterialSlotName(InMaterialSlotName), MaterialObjectPath(InMaterialObjectPath)
		{}

	FName MaterialSlotName;
	FString MaterialObjectPath;
};

enum EImportStaticMeshVersion
{
	// Before any version changes were made
	BeforeImportStaticMeshVersionWasAdded,
	// Remove the material re-order workflow
	RemoveStaticMeshSkinxxWorkflow,
	StaticMeshVersionPlusOne,
	LastVersion = StaticMeshVersionPlusOne - 1
};

USTRUCT()
struct FMaterialRemapIndex
{
	GENERATED_USTRUCT_BODY()

	FMaterialRemapIndex()
	{
		ImportVersionKey = 0;
	}

	FMaterialRemapIndex(uint32 VersionKey, TArray<int32> RemapArray)
	: ImportVersionKey(VersionKey)
	, MaterialRemap(RemapArray)
	{
	}

	UPROPERTY()
	uint32 ImportVersionKey;

	UPROPERTY()
	TArray<int32> MaterialRemap;
};

UENUM(BlueprintType)
enum class EStaticMeshPaintSupport : uint8
{
	/** Use the default project setting for whether texture color mesh painting is supported. */
	Default,
	/** Enable texture color mesh painting support. */
	Enabled,
	/** Disable texture color mesh painting support. */
	Disabled,
};

UENUM()
enum class EStaticMeshLODStreaming : uint8
{
	/** Use the default behavior (LOD Group controls LOD streaming). */
	Default,
	/** Enable LOD streaming. */
	Enabled,
	/** Disable LOD streaming. */
	Disabled,
};

/**
 * A StaticMesh is a piece of geometry that consists of a static set of polygons.
 * Static Meshes can be translated, rotated, and scaled, but they cannot have their vertices animated in any way. As such, they are more efficient
 * to render than other types of geometry such as USkeletalMesh, and they are often the basic building block of levels created in the engine.
 *
 * @see https://docs.unrealengine.com/latest/INT/Engine/Content/Types/StaticMeshes/
 * @see AStaticMeshActor, UStaticMeshComponent
 */
UCLASS(hidecategories=Object, customconstructor, MinimalAPI, BlueprintType, config=Engine)
class UStaticMesh : public UStreamableRenderAsset, public IInterface_AssetUserData, public IInterface_AsyncCompilation
{
	GENERATED_UCLASS_BODY()

#if WITH_EDITOR
	/** Notification when bounds changed */
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnExtendedBoundsChanged, const FBoxSphereBounds&);

	/** Notification when anything changed */
	DECLARE_MULTICAST_DELEGATE(FOnMeshChanged);
#endif
public:
	UE_API ~UStaticMesh();

private:

#if WITH_EDITOR
	/** Used as a bit-field indicating which properties are currently accessed/modified by async compilation. */
	std::atomic<uint32> LockedProperties;

	void AcquireAsyncProperty(EStaticMeshAsyncProperties AsyncProperties = EStaticMeshAsyncProperties::All);
	void ReleaseAsyncProperty(EStaticMeshAsyncProperties AsyncProperties = EStaticMeshAsyncProperties::All);
	UE_API void WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties AsyncProperties) const;
#else
	inline void AcquireAsyncProperty(EStaticMeshAsyncProperties AsyncProperties = EStaticMeshAsyncProperties::All) {};
	inline void ReleaseAsyncProperty(EStaticMeshAsyncProperties AsyncProperties = EStaticMeshAsyncProperties::All) {};
	inline void WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties AsyncProperties) const {}
#endif

	/** Pointer to the data used to render this static mesh. */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	TUniquePtr<class FStaticMeshRenderData> RenderData;

	/** Recompute the streaming LOD bias modifier against the cached resource LOD baseline. */
	void UpdateStreamingLODBiasModifier();

public:
#if WITH_EDITOR
	bool IsCompiling() const override { return AsyncTask != nullptr || LockedProperties.load(std::memory_order_relaxed) != 0; }
	UE_API bool HasAnyDependenciesCompiling() const;
#else
	inline bool IsCompiling() const override { return false; }
	bool HasAnyDependenciesCompiling() const { return false; }
#endif
	
	UE_API FStaticMeshRenderData* GetRenderData();
	UE_API const FStaticMeshRenderData* GetRenderData() const;
	UE_API void SetRenderData(TUniquePtr<class FStaticMeshRenderData>&& InRenderData);

private:
	/** SetRenderData, telling the mesh's extension that the render data was replaced only when bNotifyExtension is set. */
	void SetRenderDataInternal(TUniquePtr<class FStaticMeshRenderData>&& InRenderData, bool bNotifyExtension);
public:

	void RequestUpdateCachedRenderState() const;

#if WITH_EDITORONLY_DATA
	static const float MinimumAutoLODPixelError;

private:
	void SetLightmapUVVersion(int32 InLightmapUVVersion)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightmapUVVersion);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		LightmapUVVersion = InLightmapUVVersion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Map of LOD+Section index to per-section info. */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY()
	FMeshSectionInfoMap SectionInfoMap;

	/**
	 * We need the OriginalSectionInfoMap to be able to build mesh in a non destructive way. Reduce has to play with SectionInfoMap in case some sections disappear.
	 * This member will be update in the following situation
	 * 1. After a static mesh import/reimport
	 * 2. Postload, if the OriginalSectionInfoMap is empty, we will fill it with the current SectionInfoMap
	 *
	 * We do not update it when the user shuffle section in the staticmesh editor because the OriginalSectionInfoMap must always be in sync with the saved rawMesh bulk data.
	 */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY()
	FMeshSectionInfoMap OriginalSectionInfoMap;

public:
	static FName GetSectionInfoMapName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, SectionInfoMap);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** The LOD group to which this mesh belongs. */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::Get/SetLODGroup() or, if absolutely needed, UStaticMesh::SetLODGroup_Unsafe() which bypasses the conditional processing in SetLODGroup(). The Unsafe version is likely to be removed in the near future.")
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, Category=LodSettings)
	FName LODGroup;

	/**
	 * If non-negative, specify the maximum number of streamed LODs. Only has effect if
	 * mesh LOD streaming is enabled for the target platform.
	 */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetNumStreamedLODs().")
	UPROPERTY()
	FPerPlatformInt NumStreamedLODs;

	/* The last import version */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetImportVersion() or UStaticMesh::SetImportVersion().")
	UPROPERTY()
	int32 ImportVersion;

	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetMaterialRemapIndexPerImportVersion()")
	UPROPERTY()
	TArray<FMaterialRemapIndex> MaterialRemapIndexPerImportVersion;

	/** If true, the screen sizes at which LODs swap are computed automatically. */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetAutoComputeLODScreenSize() or UStaticMesh::SetAutoComputeLODScreenSize().")
	UPROPERTY()
	uint8 bAutoComputeLODScreenSize : 1;

	/**
	* If true on post load we need to calculate Display Factors from the
	* loaded LOD distances.
	*/
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetRequiresLODDistanceConversion() or UStaticMesh::SetRequiresLODDistanceConversion().")
	uint8 bRequiresLODDistanceConversion : 1;

	/**
	 * If true on post load we need to calculate resolution independent Display Factors from the
	 * loaded LOD screen sizes.
	 */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetRequiresLODScreenSizeConversion() or UStaticMesh::SetRequiresLODScreenSizeConversion().")
	uint8 bRequiresLODScreenSizeConversion : 1;

	/** Materials used by this static mesh. Individual sections index in to this array. */
	UE_DEPRECATED(5.7, "Do not access this member. It is not meant to be used outside of UStaticMesh.")
	UPROPERTY()
	TArray<TObjectPtr<UMaterialInterface>> Materials_DEPRECATED;

	/** Settings related to building Nanite data. */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use the various NaniteSettings accessor functions.")
	UPROPERTY(EditAnywhere, Category = NaniteSettings)
	FMeshNaniteSettings NaniteSettings;


private:
	/* The lightmap UV generation version used during the last derived data build */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
		UPROPERTY()
	int32 LightmapUVVersion;

	UPROPERTY(EditAnywhere, Category = LodSettings)
	EStaticMeshLODStreaming LODStreaming;

public:

	int32 GetLightmapUVVersion() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightmapUVVersion);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
			return LightmapUVVersion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}


	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	FName GetLODGroup() const
	{
		return LODGroup;
	}

	void SetLODGroup_Unsafe(FName InLODGroup)
	{
		LODGroup = InLODGroup;
	}

	void SetLODStreaming(EStaticMeshLODStreaming InLODStreaming)
	{
		LODStreaming = InLODStreaming;
	}

	static FName GetLODGroupMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, LODGroup);
	}

	const FPerPlatformInt& GetNumStreamedLODs() const
	{
		return NumStreamedLODs;
	}

	FPerPlatformInt& GetNumStreamedLODs()
	{
		return NumStreamedLODs;
	}

	int32 GetImportVersion()
	{
		return ImportVersion;
	}

	void SetImportVersion(int32 Version)
	{
		ImportVersion = Version;
	}
		
	const TArray<FMaterialRemapIndex>& GetMaterialRemapIndexPerImportVersion()
	{
		return MaterialRemapIndexPerImportVersion;
	}

	void AddMaterialRemapIndex(const FMaterialRemapIndex& Index)
	{
		MaterialRemapIndexPerImportVersion.Add(Index);
	}

	bool GetAutoComputeLODScreenSize() const
	{
		return bAutoComputeLODScreenSize;
	}

	void SetAutoComputeLODScreenSize(bool bShouldCompute)
	{
		bAutoComputeLODScreenSize = bShouldCompute;
	}

	static FName GetAutoComputeLODScreenSizeMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, bAutoComputeLODScreenSize);
	}

	bool GetRequiresLODDistanceConversion() const
	{
		return bRequiresLODDistanceConversion;
	}

	void SetRequiresLODDistanceConversion(bool bRequiresConversion)
	{
		bRequiresLODDistanceConversion = bRequiresConversion;
	}

	bool GetRequiresLODScreenSizeConversion() const
	{
		return bRequiresLODScreenSizeConversion;
	}

	void SetRequiresLODScreenSizeConversion(bool bRequiresConversion)
	{
		bRequiresLODScreenSizeConversion = bRequiresConversion;
	}

	const FMeshNaniteSettings& GetNaniteSettings() const
	{
		return NaniteSettings;
	}
	FMeshNaniteSettings& GetNaniteSettings()
	{
		return NaniteSettings;
	}

	void SetNaniteSettings(const FMeshNaniteSettings& Settings)
	{
		NaniteSettings = Settings;
	}

	static FName GetNaniteSettingsMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, NaniteSettings);
	}

	void NotifyNaniteSettingsChanged()
	{
		FProperty* ChangedProperty = FindFProperty<FProperty>(UStaticMesh::StaticClass(), GET_MEMBER_NAME_CHECKED(UStaticMesh, NaniteSettings));
		FPropertyChangedEvent Event(ChangedProperty);
		PostEditChangeProperty(Event);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

#endif // #if WITH_EDITORONLY_DATA

#if WITH_EDITOR
	UFUNCTION(BlueprintCallable, Category = StaticMesh)
	bool IsLODScreenSizeAutoComputed() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bAutoComputeLODScreenSize;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
#endif

	/** Check the QualitLevel property is enabled for MinLod. */
	bool IsMinLodQualityLevelEnable() const;

	UPROPERTY()
	/*PerQuality override. Note: Enable PerQuality override in the Project Settings/ General Settings/ UseStaticMeshMinLODPerQualityLevels*/
	/* Allow more flexibility to set various values driven by the Scalability or Device Profile.*/
	FPerQualityLevelInt MinQualityLevelLOD;

	static FName GetQualityLevelMinLODMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, MinQualityLevelLOD);
	}

	const FPerQualityLevelInt& GetQualityLevelMinLOD() const
	{
		return MinQualityLevelLOD;
	}

	UE_API void SetQualityLevelMinLOD(FPerQualityLevelInt InMinLOD);

	UFUNCTION(BlueprintPure, Category = StaticMesh)
	void GetMinimumLODForQualityLevels(TMap<FName, int32>& QualityLevelMinimumLODs) const
	{
#if WITH_EDITORONLY_DATA
		for (const TPair<int32, int32>& Pair : GetQualityLevelMinLOD().PerQuality)
		{
			QualityLevelMinimumLODs.Add(QualityLevelProperty::QualityLevelToFName(Pair.Key), Pair.Value);
		}
#endif
	}

	UFUNCTION(BlueprintPure, Category = StaticMesh)
	int32 GetMinimumLODForQualityLevel(const FName& QualityLevel) const
	{
#if WITH_EDITORONLY_DATA
		int32 QualityLevelKey = QualityLevelProperty::FNameToQualityLevel(QualityLevel);
		if (const int32* Result = GetQualityLevelMinLOD().PerQuality.Find(QualityLevelKey))
		{
			return *Result;
		}
#endif
		return INDEX_NONE;
	}

	UFUNCTION(BlueprintCallable, Category = StaticMesh, Meta = (ToolTip = "Allow to override min lod quality levels on a staticMesh and it Default value (-1 value for Default dont override its value)."))
	void SetMinLODForQualityLevels(const TMap<EPerQualityLevels, int32>& QualityLevelMinimumLODs, int32 Default = -1)
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		MinQualityLevelLOD.PerQuality = QualityLevelProperty::ConvertQualityLevelData(QualityLevelMinimumLODs);
		MinQualityLevelLOD.Default = Default >= 0 ? Default : MinQualityLevelLOD.Default;
#endif
	}

	UFUNCTION(BlueprintPure, Category = StaticMesh)
	void GetMinLODForQualityLevels(TMap<EPerQualityLevels, int32>& QualityLevelMinimumLODs, int32& Default) const
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		QualityLevelMinimumLODs = QualityLevelProperty::ConvertQualityLevelData(MinQualityLevelLOD.PerQuality);
		Default = MinQualityLevelLOD.Default;
#endif
	}

	/*Choose either PerPlatform or PerQuality override. Note: Enable PerQuality override in the Project Settings/ General Settings/ UseStaticMeshMinLODPerQualityLevels*/
	UE_API int32 GetMinLODIdx(bool bForceLowestLODIdx = false) const;
	UE_API int32 GetDefaultMinLOD() const;
	UE_API void SetMinLODIdx(int32 InMinLOD);
	
	/** Computes the LOD Screen Size based on the LODIndex while keeping it within tolerance from the previous LODScreenSize*/
	UE_API static float ComputeLODScreenSize(int32 LODIndex, float PreviousLODScreenSize = -1.0f);

	/** Minimum LOD to use for rendering.  This is the default setting for the mesh and can be overridden by component settings. */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use UStaticMesh::GetMinLOD() or UStaticMesh::SetMinLOD().")
	UPROPERTY()
	FPerPlatformInt MinLOD;

	const FPerPlatformInt& GetMinLOD() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MinLOD;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetMinLOD(FPerPlatformInt InMinLOD)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MinLOD = MoveTemp(InMinLOD);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintPure, Category=StaticMesh)
	void GetMinimumLODForPlatforms(TMap<FName, int32>& PlatformMinimumLODs) const
	{
#if WITH_EDITORONLY_DATA
		PlatformMinimumLODs = GetMinLOD().PerPlatform;
#endif
	}

	UFUNCTION(BlueprintPure, Category=StaticMesh)
	int32 GetMinimumLODForPlatform(const FName& PlatformName) const
	{
#if WITH_EDITORONLY_DATA
		if (const int32* Result = GetMinLOD().PerPlatform.Find(PlatformName))
		{
			return *Result;
		}
#endif
		return INDEX_NONE;
	}

	UFUNCTION(BlueprintCallable, Category=StaticMesh)
	void SetMinimumLODForPlatforms(const TMap<FName, int32>& PlatformMinimumLODs)
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MinLOD.PerPlatform = PlatformMinimumLODs;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
	}

	UFUNCTION(BlueprintCallable, Category=StaticMesh)
	void SetMinimumLODForPlatform(const FName& PlatformName, int32 InMinLOD)
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::MinLOD);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MinLOD.PerPlatform.Add(PlatformName, InMinLOD);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
	}

protected:
	/**
	 * Index of an element to ignore while gathering streaming texture factors.
	 * This is useful to disregard automatically generated vertex data which breaks texture factor heuristics.
	 */
	UPROPERTY(meta = (DisplayAfter = "ExtendedBounds"))
	int32 ElementToIgnoreForTexFactor;

public:

#if WITH_EDITORONLY_DATA
	/**
	 * Returns true if this SM should have Nanite built for it.
	 * This also includes the result of IsNaniteForceEnabled().
	 */
	UE_API bool IsNaniteEnabled() const;

	/**
	 * Returns true if this SM should always have Nanite data built.
	 * This forces the SM to be Nanite even if the flag in the editor is set to false.
	 */
	UE_API bool IsNaniteForceEnabled() const;

	/**
	 * Returns true if this SM is comprised of instanced copies of other SMs for at least
	 * part of its own internal structure.
	 **/
	UE_API bool IsNaniteAssembly() const;

	/**
	 * Returns whether or not Nanite Assembly reference meshes are adequately cached for build (always true for non-assemblies).
	 */
	UE_API bool HasCachedNaniteAssemblyReferences() const;

	/**
	 * Retrieves the cached array of static meshes referenced by the Nanite Assembly data.
	 * NOTE: This array is only meant to contain anything during static mesh build.
	 */
	UE_API const TArray<TObjectPtr<UStaticMesh>>& GetCachedNaniteAssemblyReferences() const;

	/**
	 * Caches the static meshes referenced by the Nanite Assembly data for the mesh to be used for build. Must
	 * be called on the game thread before any asynchronous building. You should only need to call this externally
	 * if caching render data manually (as opposed to using CacheDerivedData on the game thread or async mesh build).
	 */
	UE_API void RecacheNaniteAssemblyReferences(bool bWaitForAsyncCompile = true);

	/**
	 * Removes references previously cached using RecacheNaniteAssemblyReferences(). Must be called from the game thread.
	 */
	UE_API void ClearCachedNaniteAssemblyReferences();
#endif

	// TODO: Temp/deprecated hack - Do not call
	inline bool IsNaniteLandscape() const
	{
		return GetName().StartsWith(TEXT("LandscapeNaniteMesh"));
	}

private:
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(BlueprintGetter = GetStaticMaterials, BlueprintSetter = SetStaticMaterials, Category = StaticMesh)
	TArray<FStaticMaterial> StaticMaterials;

	TArray<FStaticMaterialMinimalInfo> StaticMaterialsInfoCache;
	mutable FTransactionallySafeCriticalSection MaterialsInfoCriticalSection;
	UE_API void UpdateStaticMaterialsInfoCache(const TArray<FStaticMaterial>& InMaterials);
	UE_API const FString ExportStaticMaterialsInfo() const;

#if WITH_EDITORONLY_DATA
	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMesh>> AssemblyReferenceCache;
#endif
#if WITH_EDITOR
	void OnNaniteAssemblyReferenceBuilt(UStaticMesh* Reference);
#endif

public:
	static FName GetStaticMaterialsName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, StaticMaterials);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const TArray<FStaticMaterialMinimalInfo> GetCopyOfStaticMaterialsInfo() const
	{
		UE::TScopeLock Lock(MaterialsInfoCriticalSection);
		return StaticMaterialsInfoCache;
	}

	UE_API static const TArray<FStaticMaterialMinimalInfo> ImportStaticMaterialsInfo(const FString& InData);

	TArray<FStaticMaterial>& GetStaticMaterials()
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::StaticMaterials);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return StaticMaterials;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintGetter)
	const TArray<FStaticMaterial>& GetStaticMaterials() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::StaticMaterials);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return StaticMaterials;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintSetter)
	void SetStaticMaterials(const TArray<FStaticMaterial>& InStaticMaterials)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::StaticMaterials);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		StaticMaterials = InStaticMaterials;
		UpdateStaticMaterialsInfoCache(StaticMaterials);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

private:
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY()
	float LightmapUVDensity;
public:
	void SetLightmapUVDensity(float InLightmapUVDensity)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightmapUVDensity);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		LightmapUVDensity = InLightmapUVDensity;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	float GetLightmapUVDensity() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::LightmapUVDensity);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return LightmapUVDensity;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Whether to support per instance texture color mesh painting on components using this mesh. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = StaticMesh, meta = (DisplayName = "Support Texture Color Mesh Painting"))
	EStaticMeshPaintSupport StaticMeshPaintSupport;

	/** Whether to support per instance texture color mesh painting on components using this mesh. */
	UE_API bool CanMeshPaintTextureColors() const;

	/** The default coordinate index to use when texture color painting on this mesh. */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh, meta = (UIMin = "0", UIMax = "3"))
	int32 MeshPaintTextureCoordinateIndex;

	/** 
	 * The resolution of texture color mesh paint textures on this mesh.
	 * The final size will be rounded up to a power of 2 and a multiple of the "Mesh Paint Tile Size" project setting.
	 * A default value of 0 will auto calculate the size using the "Mesh paint texels per vertex" project setting.
	 */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh, meta = (UIMin = "0", UIMax = "4096", ClampMax = "4096"))
	int32 MeshPaintTextureResolution;

	/** Useful for reducing self shadowing from distance field methods when using world position offset to animate the mesh's vertices. */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	float DistanceFieldSelfShadowBias;

	/** 
	 *	Specifies which mesh LOD to use for complex (per-poly) collision. 
	 *	Sometimes it can be desirable to use a lower poly representation for collision to reduce memory usage, improve performance and behaviour.
	 *	Collision representation does not change based on distance to camera.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = StaticMesh, meta=(DisplayName="LOD For Collision"))
	int32 LODForCollision;

	/** 
	 * Whether to generate a distance field for this mesh, which can be used by DistanceField Indirect Shadows.
	 * This is ignored if the project's 'Generate Mesh Distance Fields' setting is enabled.
	 */
	UPROPERTY(EditAnywhere, Category=StaticMesh)
	uint8 bGenerateMeshDistanceField : 1;

	/** If true, strips unwanted complex collision data aka kDOP tree when cooking for consoles.
		On the Playstation 3 data of this mesh will be stored in video memory. */
	UPROPERTY()
	uint8 bStripComplexCollisionForConsole_DEPRECATED:1;

	/** If true, mesh will have NavCollision property with additional data for navmesh generation and usage.
	    Set to false for distant meshes (always outside navigation bounds) to save memory on collision data. */
	UPROPERTY(EditAnywhere, Category=Navigation)
	uint8 bHasNavigationData:1;

	/**	
		Mesh supports uniformly distributed sampling in constant time.
		Memory cost is 8 bytes per triangle.
		Example usage is uniform spawning of particles.
	*/
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	uint8 bSupportUniformlyDistributedSampling : 1;

	/** 
		If true, complex collision data will store UVs and face remap table for use when performing
	    PhysicalMaterialMask lookups in cooked builds. Note the increased memory cost for this
		functionality.
	*/
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	uint8 bSupportPhysicalMaterialMasks : 1;

#if WITH_EDITORONLY_DATA
private:
	// If true, will incorrectly scale tangents when applying a non-uniform BuildScale to match what legacy code did. Only use for consistency on old assets.
	UE_DEPRECATED(5.4, "Please do not access this member directly; use UStaticMesh::GetLegacyTangentScaling() or UStaticMesh::SetLegacyTangentScaling().")
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	uint8 bUseLegacyTangentScaling : 1;
public:

	bool GetLegacyTangentScaling() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::UseLegacyTangentScaling);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bUseLegacyTangentScaling;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetLegacyTangentScaling(bool bInUseLegacyTangentScaling)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::UseLegacyTangentScaling);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bUseLegacyTangentScaling = bInUseLegacyTangentScaling;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	
	/** Settings related to building Ray Tracing Proxy data. */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use the various RayTracingProxySettings accessors.")
	UPROPERTY(EditAnywhere, Category = RayTracingProxySettings)
	FMeshRayTracingProxySettings RayTracingProxySettings;

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FMeshRayTracingProxySettings& GetRayTracingProxySettings() const
	{
		return RayTracingProxySettings;
	}
	FMeshRayTracingProxySettings& GetRayTracingProxySettings()
	{
		return RayTracingProxySettings;
	}
	void SetRayTracingProxySettings(const FMeshRayTracingProxySettings& Settings)
	{
		RayTracingProxySettings = Settings;
	}

	static FName GetRayTracingProxySettingsMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, RayTracingProxySettings);
	}

	void NotifyRayTracingProxySettingsChanged()
	{
		FProperty* ChangedProperty = FindFProperty<FProperty>(UStaticMesh::StaticClass(), UStaticMesh::GetRayTracingProxySettingsMemberName());
		FPropertyChangedEvent Event(ChangedProperty);
		PostEditChangeProperty(Event);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS


#endif // WITH_EDITORONLY_DATA

	/**
	 * If true, a ray tracing acceleration structure will be built for this mesh and it may be used in ray tracing effects
	 */
	UPROPERTY(EditAnywhere, Category = RayTracing)
	uint8 bSupportRayTracing : 1;

	static FName GetSupportRayTracingMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, bSupportRayTracing);
	}

	UPROPERTY()
	uint8 bDoFastBuild : 1;

private:

	UPROPERTY()
	uint8 bIsBuiltAtRuntime_DEPRECATED : 1;

public:

	UE_DEPRECATED(5.0, "IsBuiltAtRuntime() is no longer used.")
	bool IsBuiltAtRuntime() const
	{
		return false;
	}

	UE_DEPRECATED(5.0, "SetIsBuiltAtRuntime() is no longer used.")
	void SetIsBuiltAtRuntime(bool InIsBuiltAtRuntime)
	{
	}
protected:
	/** Tracks whether InitResources has been called, and rendering resources are initialized. */
	uint8 bRenderingResourcesInitialized:1;

public:
	/** 
	 *	If true, will keep geometry data CPU-accessible in cooked builds, rather than uploading to GPU memory and releasing it from CPU memory.
	 *	This is required if you wish to access StaticMesh geometry data on the CPU at runtime in cooked builds (e.g. to convert StaticMesh to ProceduralMeshComponent)
	 */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	uint8 bAllowCPUAccess:1;

	/**
	 * If true, a GPU buffer containing required data for uniform mesh surface sampling will be created at load time.
	 * It is created from the cpu data so bSupportUniformlyDistributedSampling is also required to be true.
	 */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category = StaticMesh)
	uint8 bSupportGpuUniformlyDistributedSampling : 1;

	/** A fence which is used to keep track of the rendering thread releasing the static mesh resources. */
	FRenderCommandFence ReleaseResourcesFence;

#if WITH_EDITORONLY_DATA
	/** Path to the resource used to construct this static mesh */
	UE_DEPRECATED(5.7, "Do not access this member. It is not meant to be used outside of UStaticMesh.")
	UPROPERTY()
	FString SourceFilePath_DEPRECATED;

	/** Date/Time-stamp of the file from the last import */
	UE_DEPRECATED(5.7, "Do not access this member. It is not meant to be used outside of UStaticMesh.")
	UPROPERTY()
	FString SourceFileTimestamp_DEPRECATED;

	/** The stored camera position to use as a default for the static mesh editor */
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use UStaticMesh::GetEditorCameraPosition() or UStaticMesh::SetEditorCameraPosition().")
	UPROPERTY()
	FAssetEditorOrbitCameraPosition EditorCameraPosition;
#endif // WITH_EDITORONLY_DATA

	/** The lighting guid, a unique ID for tracking/caching this mesh during distributed lighting. Null without editor-only data. */
	UE_API const FGuid& GetLightingGuid() const;
	UE_API void SetLightingGuid(const FGuid& InLightingGuid = FGuid::NewGuid());

	/**
	 *	Array of named socket locations, set up in editor and used as a shortcut instead of specifying
	 *	everything explicitly to AttachComponent in the StaticMeshComponent.
	 */
	UPROPERTY()
	TArray<TObjectPtr<class UStaticMeshSocket>> Sockets;

	/** Data that is only available if this static mesh is an imported SpeedTree */
	TSharedPtr<class FSpeedTreeWind> SpeedTreeWind;

	/** Bound extension values in the positive direction of XYZ, positive value increases bound size */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use UStaticMesh::GetPositiveBoundsExtension() or UStaticMesh::SetPositiveBoundsExtension.")
	UPROPERTY(EditDefaultsOnly, AdvancedDisplay, Category = StaticMesh)
	FVector PositiveBoundsExtension;

	const FVector& GetPositiveBoundsExtension() const
	{
		// No need for WaitUntilAsyncPropertyReleased here as this is only read during async Build/Postload
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return PositiveBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetPositiveBoundsExtension(FVector InPositiveBoundsExtension)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::PositiveBoundsExtension);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		PositiveBoundsExtension = InPositiveBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	static FName GetPositiveBoundsExtensionName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, PositiveBoundsExtension);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Bound extension values in the negative direction of XYZ, positive value increases bound size */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use UStaticMesh::GetNegativeBoundsExtension() or UStaticMesh::SetNegativeBoundsExtension.")
	UPROPERTY(EditDefaultsOnly, AdvancedDisplay, Category = StaticMesh)
	FVector NegativeBoundsExtension;
	
	const FVector& GetNegativeBoundsExtension() const
	{
		// No need for WaitUntilAsyncPropertyReleased here as this is not modified during async Build/Postload
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return NegativeBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetNegativeBoundsExtension(FVector InNegativeBoundsExtension)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::NegativeBoundsExtension);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		NegativeBoundsExtension = InNegativeBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	static FName GetNegativeBoundsExtensionName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(UStaticMesh, NegativeBoundsExtension);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Original mesh bounds extended with Positive/NegativeBoundsExtension */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY()
	FBoxSphereBounds ExtendedBounds;
public:

	const FBoxSphereBounds& GetExtendedBounds() const
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::ExtendedBounds);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return ExtendedBounds;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetExtendedBounds(const FBoxSphereBounds& InExtendedBounds)
	{
		WaitUntilAsyncPropertyReleased(EStaticMeshAsyncProperties::ExtendedBounds);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ExtendedBounds = InExtendedBounds;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

#if WITH_EDITOR
		OnExtendedBoundsChanged.Broadcast(InExtendedBounds);
#endif
	}

#if WITH_EDITOR
	FOnExtendedBoundsChanged OnExtendedBoundsChanged;
	FOnMeshChanged OnMeshChanged;

	/** This transient guid is use by the automation framework to modify the DDC key to force a build. */
	FGuid BuildCacheAutomationTestGuid;
#endif

protected:

	/** Array of user data stored with the asset */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Instanced, Category = StaticMesh)
	TArray<TObjectPtr<UAssetUserData>> AssetUserData;

	friend class FStaticMeshCompilingManager;
	friend class FStaticMeshAsyncBuildWorker;
	friend struct FStaticMeshBuildEvents;
	friend struct FStaticMeshEditorData;
	friend struct FStaticMeshEngineData;
	friend struct FStaticMeshUpdateContext;
	friend class FStaticMeshUpdate;
	friend struct UE::StaticMesh::FRenderDataEngine;
	friend struct UE::StaticMesh::Private::FStaticMeshBuildHost;

#if WITH_EDITORONLY_DATA
	/**
	 * The strip flags of the stream that Serialize reads or writes, for FStaticMeshEditorData::Serialize. Only set while Serialize runs;
	 * the partial clears it when it takes them, so Serialize can tell that it ran.
	 */
	const FStripDataFlags* SerializeStripFlags = nullptr;
#endif

private:
	/**
	 * Writes the members of the stream that come between its flags and the source models: the extension's data at
	 * EStaticMeshSerializePoint::Asset, the lighting guid and the sockets. Editor.Meshes.StaticMesh.EngineDataSerialize pins their bytes.
	 */
	void SerializeAssetMembers(FArchive& Ar, const FStripDataFlags& StripFlags);

	/** Reads or writes the extension's data at a point of the stream. Fails when the mesh has no extension to do it. */
	void SerializeExtension(FArchive& Ar, EStaticMeshSerializePoint Point);

	/** The partial that does the work on the mesh's render data. Fails when the mesh has none: its render data can't be loaded or drawn without it. */
	class IStaticMeshRenderResources& GetRenderResources() const;

#if WITH_EDITORONLY_DATA
	/** Unique ID for tracking/caching this mesh during distributed lighting. Serialize writes it in every build; only the editor keeps it. */
	FGuid LightingGuid;
#endif

public:
#if WITH_EDITORONLY_DATA
	UPROPERTY(Instanced)
	TObjectPtr<class UObject> EditableMesh_DEPRECATED;

	UPROPERTY(EditAnywhere, Category = Collision)
	TObjectPtr<class UStaticMesh> ComplexCollisionMesh;
#endif

	/**
	 * Registers the mesh attributes required by the mesh description for a static mesh.
	 */
	UE_DEPRECATED(4.24, "Please use FStaticMeshAttributes::Register to do this.")
	UE_API static void RegisterMeshAttributes( FMeshDescription& MeshDescription );

#if WITH_EDITORONLY_DATA
	/*
	 * Return the MeshDescription associate to the LODIndex. The mesh description can be created on the fly if it was null
	 * and there is a FRawMesh data for this LODIndex.
	 */
	UE_API FMeshDescription* GetMeshDescription(int32 LodIndex) const;

	/* 
	 * Clone the MeshDescription associated to the LODIndex.
	 *
	 * This will make a copy of any pending mesh description that hasn't been committed or will deserialize
	 * from the bulkdata or rawmesh directly if no current working copy exists.
	 */
	UE_API bool CloneMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const;

	UE_API bool IsMeshDescriptionValid(int32 LodIndex) const;
	UE_API FMeshDescription* CreateMeshDescription(int32 LodIndex);
	UE_API FMeshDescription* CreateMeshDescription(int32 LodIndex, FMeshDescription MeshDescription);

	/** Structure that defines parameters passed into the commit mesh description function */
	struct FCommitMeshDescriptionParams
	{
		FCommitMeshDescriptionParams()
			: bMarkPackageDirty(true)
			, bUseHashAsGuid(false)
		{}

		/**
		* If set to false, the caller can be from any thread but will have the
		* responsability to call MarkPackageDirty() from the main thread.
		*/
		bool bMarkPackageDirty;

		/**
		* Uses a hash as the GUID, useful to prevent recomputing content already in cache.
		*/
		bool bUseHashAsGuid;
	};

	/**
	 * Serialize the mesh description into its more optimized form.
	 *
	 * @param	LodIndex	Index of the StaticMesh LOD.
	 * @param	Params		Different options to use when committing mesh description
	 */
	UE_API void CommitMeshDescription(int32 LodIndex, const FCommitMeshDescriptionParams& Params = FCommitMeshDescriptionParams());

	/**
	 * Clears the cached mesh description for the given LOD.
	 * Note that this does not empty the bulk data.
	 */
	UE_API void ClearMeshDescription(int32 LodIndex);

	/**
	 * Clears cached mesh descriptions for all LODs.
	 */
	UE_API void ClearMeshDescriptions();

	UE_API bool LoadHiResMeshDescription(FMeshDescription& OutMeshDescription) const;
	UE_API bool CloneHiResMeshDescription(FMeshDescription& OutMeshDescription) const;
	UE_API FMeshDescription* CreateHiResMeshDescription();
	UE_API FMeshDescription* CreateHiResMeshDescription(FMeshDescription MeshDescription);
	UE_API FMeshDescription* GetHiResMeshDescription() const;
	UE_API bool IsHiResMeshDescriptionValid() const;
	UE_API void CommitHiResMeshDescription(const FCommitMeshDescriptionParams& Params = FCommitMeshDescriptionParams());
	UE_API void ClearHiResMeshDescription();

	/**
	 * Performs a Modify on the StaticMeshDescription object pertaining to the given LODIndex
	 */
	UE_API bool ModifyMeshDescription(int32 LodIndex, bool bAlwaysMarkDirty = true);

	/**
	 * Performs a Modify on StaticMeshDescription objects for all LODs
	 */
	UE_API bool ModifyAllMeshDescriptions(bool bAlwaysMarkDirty = true);

	/**
	 * Performs a Modify on the hi-res StaticMeshDescription
	 */
	UE_API bool ModifyHiResMeshDescription(bool bAlwaysMarkDirty = true);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FAssetEditorOrbitCameraPosition& GetEditorCameraPosition()
	{
		return EditorCameraPosition;
	}

	void SetEditorCameraPosition(const FAssetEditorOrbitCameraPosition& Position)
	{
		EditorCameraPosition = Position;
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	/**
	 * Adds an empty UV channel at the end of the existing channels on the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @return true if a UV channel was added.
	 */
	UE_API bool AddUVChannel(int32 LODIndex);

	/**
	 * Inserts an empty UV channel at the specified channel index on the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @param	UVChannelIndex		Index where to insert the UV channel.
	 * @return true if a UV channel was added.
	 */
	UE_API bool InsertUVChannel(int32 LODIndex, int32 UVChannelIndex);

	/**
	 * Removes the UV channel at the specified channel index on the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @param	UVChannelIndex		Index where to remove the UV channel.
	 * @return true if the UV channel was removed.
	 */
	UE_API bool RemoveUVChannel(int32 LODIndex, int32 UVChannelIndex);

	/**
	 * Sets the texture coordinates at the specified UV channel index on the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @param	UVChannelIndex		Index where to remove the UV channel.
	 * @param	TexCoords			The texture coordinates to set on the UV channel.
	 * @return true if the UV channel could be set.
	 */
	UE_API bool SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2D>& TexCoords);

	/**
	 * Sets the texture coordinates at the specified UV channel index on the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @param	UVChannelIndex		Index where to remove the UV channel.
	 * @param	TexCoords			The texture coordinates to set on the UV channel.
	 * @return true if the UV channel could be set.
	 */
	UE_API bool SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2f>& TexCoords);

#endif

	/** Create an empty StaticMeshDescription object, to describe a static mesh at runtime */
	UFUNCTION(BlueprintCallable, Category="StaticMesh")
	static UE_API UStaticMeshDescription* CreateStaticMeshDescription(UObject* Outer = nullptr);

	/** Builds static mesh LODs from the array of StaticMeshDescriptions passed in */
	UFUNCTION(BlueprintCallable, Category="StaticMesh")
	UE_API void BuildFromStaticMeshDescriptions(const TArray<UStaticMeshDescription*>& StaticMeshDescriptions, bool bBuildSimpleCollision = false, bool bFastBuild = true);

	using FBuildMeshDescriptionsLODParams = FStaticMeshBuildMeshDescriptionsLODParams;

	 /** Structure that defines parameters passed into the build mesh description function */
	using FBuildMeshDescriptionsParams = FStaticMeshBuildMeshDescriptionsParams;

	/**
	 * Builds static mesh render buffers from a list of MeshDescriptions, one per LOD.
	 */
	UE_API bool BuildFromMeshDescriptions(const TArray<const FMeshDescription*>& MeshDescriptions, const FBuildMeshDescriptionsParams& Params = FBuildMeshDescriptionsParams());
	
	/** Builds a LOD resource from a MeshDescription */
	UE_API void BuildFromMeshDescription(const FMeshDescription& MeshDescription, FStaticMeshLODResources& LODResources);

	/** Exports static mesh LOD render data to a MeshDescription */
	UE_API void ExportStaticMeshLOD(const FStaticMeshLODResources& InLODResources, FMeshDescription& OutMeshDescription) const;

	/**
	 * Returns the number of UV channels for the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @return the number of UV channels.
	 */
	UE_API int32 GetNumUVChannels(int32 LODIndex) const;

	/**
	 * Default constructor
	 */
	UE_API UStaticMesh(const FObjectInitializer& ObjectInitializer = FObjectInitializer::Get());

	//~ Begin UObject Interface.
#if WITH_EDITOR
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual void PostEditUndo() override;
	UE_API virtual EDataValidationResult IsDataValid(class FDataValidationContext& Context) const override;
	UE_API virtual void GetAssetRegistryTagMetadata(TMap<FName, FAssetRegistryTagMetadata>& OutMetadata) const override;
	
	UE_API virtual void WillNeverCacheCookedPlatformDataAgain() override;
	UE_API virtual void ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual void ClearAllCachedCookedPlatformData() override;
	UE_API virtual void BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform) override;
	UE_API void SetLODGroup(FName NewGroup, bool bRebuildImmediately = true, bool bAllowModify = true);

	FOnExtendedBoundsChanged& GetOnExtendedBoundsChanged() { return OnExtendedBoundsChanged; }
	FOnMeshChanged& GetOnMeshChanged() { return OnMeshChanged; }

	/*
	 * Static function that remove any trailing unused material.
	 *
	 * @Param StaticMesh - The static mesh we want to remove the trailing materials.
	 */
	UE_API static void RemoveUnusedMaterialSlots(UStaticMesh* StaticMesh);

	//SourceModels API
	UE_API FStaticMeshSourceModel& AddSourceModel();

	/** Blueprint and Python call it through FStaticMeshSourceModelFunctions::SetNumSourceModels, a function of UStaticMesh for them. */
	UE_API void SetNumSourceModels(int32 Num);

	UE_API void RemoveSourceModel(int32 Index);
	UE_API const TArray<FStaticMeshSourceModel>& GetSourceModels() const;
	UE_API FStaticMeshSourceModel& GetSourceModel(int32 Index);
	UE_API const FStaticMeshSourceModel& GetSourceModel(int32 Index) const;
	UE_API int32 GetNumSourceModels() const;
	UE_API bool IsSourceModelValid(int32 Index) const;
	UE_API TArray<FStaticMeshSourceModel>&& MoveSourceModels();
	UE_API void SetSourceModels(TArray<FStaticMeshSourceModel>&& SourceModels);

	UE_API FStaticMeshSourceModel& GetHiResSourceModel();
	UE_API const FStaticMeshSourceModel& GetHiResSourceModel() const;
	UE_API FStaticMeshSourceModel&& MoveHiResSourceModel();
	UE_API void SetHiResSourceModel(FStaticMeshSourceModel&& SourceModel);

	UE_API FMeshSectionInfoMap& GetSectionInfoMap();
	UE_API const FMeshSectionInfoMap& GetSectionInfoMap() const;
	UE_API FMeshSectionInfoMap& GetOriginalSectionInfoMap();
	UE_API const FMeshSectionInfoMap& GetOriginalSectionInfoMap() const;

#if WITH_EDITOR
	/**
	 * Rebuilds the SectionInfoMap so its material assignments are a pure function of source data
	 * (the persisted SectionInfoMap and OriginalSectionInfoMap) rather than the possibly
	 * derived-data-cache-fetched render data, keeping built output out of the derived data key.
	 * The section domain (which LOD/section pairs exist) is taken from the render data, which must
	 * be present. Called during PostLoad; exposed for testing the render-data-independence of the
	 * derivation.
	 */
	UE_API void RebuildSectionInfoMap();
#endif

	UE_API bool IsAsyncTaskComplete() const;
	
	/** Try to cancel any pending async tasks.
	 *  Returns true if there is no more async tasks pending, false otherwise.
	 */
	UE_API bool TryCancelAsyncTasks();

	TUniquePtr<FStaticMeshAsyncBuildTask> AsyncTask;
#endif // WITH_EDITOR

	UE_API virtual void Serialize(FArchive& Ar) override;
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void PostLoad() override;
#if WITH_EDITORONLY_DATA
	UE_API static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
	UE_API static void AppendToClassSchema(FAppendToClassSchemaContext& Context);
#endif
#if WITH_EDITOR
	UE_API virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override;

	/**
	 * Whether static meshes cooked for the given platform keep their ray tracing data. Use this instead of
	 * ITargetPlatform::UsesRayTracing on static mesh cook and build paths: it excludes the underlying config read
	 * from the cook's per-package access tracking, because those paths run conditionally (e.g. only on DDC misses)
	 * and would record the config dependency non-deterministically. The setting is instead recorded for every
	 * static mesh as an explicit cook dependency in OnCookEvent.
	 */
	UE_API static bool DoesTargetPlatformUseRayTracing(const class ITargetPlatform* TargetPlatform);
#endif
	UE_API virtual bool IsPostLoadThreadSafe() const override;
	UE_API virtual void BeginDestroy() override;
	UE_API virtual bool IsReadyForFinishDestroy() override;
	UE_API virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	UE_API virtual FString GetDesc() override;
	UE_API virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	UE_API virtual bool CanBeClusterRoot() const override;
	//~ End UObject Interface.

	//~ Begin UStreamableRenderAsset Interface
	UE_API virtual int32 CalcCumulativeLODSize(int32 NumLODs) const final override;
	UE_API virtual FIoFilenameHash GetMipIoFilenameHash(const int32 MipIndex) const final override;
	UE_API virtual bool DoesMipDataExist(const int32 MipIndex) const final override;
	UE_API virtual bool HasPendingRenderResourceInitialization() const final override;
	UE_API virtual bool StreamOut(int32 NewMipCount) final override;
	UE_API virtual bool StreamIn(int32 NewMipCount, bool bHighPrio) final override;
	UE_API virtual EStreamableRenderAssetType GetRenderAssetType() const final override;
	//~ End UStreamableRenderAsset Interface

	/**
	* Cancels any pending static mesh streaming actions if possible.
	* Returns when no more async loading requests are in flight.
	*/
	UE_API static void CancelAllPendingStreamingActions();

	/**
	 * Contains all the parameters required to build the mesh.
	 */
	struct FBuildParameters
	{
		// Required to work around a Clang bug
#if PLATFORM_COMPILER_CLANG
		FBuildParameters()
			: bInSilent(false)
			, OutErrors(nullptr)
			, bInRebuildUVChannelData(false)
			, bInEnforceLightmapRestrictions(false)
		{
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			bIgnoreBoundsDiff = false;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}
#else
		FBuildParameters() = default;
#endif

		FBuildParameters(const FBuildParameters& Other)
		{
			bInSilent = Other.bInSilent;
			OutErrors = Other.OutErrors;
			bInRebuildUVChannelData = Other.bInRebuildUVChannelData;
			bInEnforceLightmapRestrictions = Other.bInEnforceLightmapRestrictions;

			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			bIgnoreBoundsDiff = Other.bIgnoreBoundsDiff;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}

		// If true will not popup a progress dialog.
		bool bInSilent = false;

		// If provided, will contain the errors that occurred during this process.This will prevent async static mesh compilation because OutErrors could get out of scope.
		TArray<FText>* OutErrors = nullptr;

		// Whether to completely rebuild the UV Channel data after the render data has been computed.
		bool bInRebuildUVChannelData = false;

		// Whether to call EnforceLightmapRestrictions as part of the build process.
		bool bInEnforceLightmapRestrictions = false;

		// Whether to avoid outputting a warning if the render data and MeshDescription bounds differ too much.
		UE_DEPRECATED(5.7, "This option no longer has any effect and will be removed in a future release.")
		bool bIgnoreBoundsDiff = false;
	};

	/**
	 * Rebuilds renderable data for this static mesh, automatically made async if enabled.
	 * @param		bInSilent	If true will not popup a progress dialog.
	 * @param [out]	OutErrors	If provided, will contain the errors that occurred during this process. This will prevent async static mesh compilation because OutErrors could get out of scope.
	 */
	UE_API void Build(bool bInSilent, TArray<FText>* OutErrors = nullptr);

	/**
	 * Rebuilds renderable data for a batch of static meshes.
	 * @param		InStaticMeshes		The list of all static meshes to build.
	 * @param		bInSilent			If true will not popup a progress dialog.
	 * @param		InProgressCallback	If provided, will be used to abort task and report progress to higher level functions (should return true to continue, false to abort).
	 * @param [out]	OutErrors			If provided, will contain the errors that occurred during this process. This will prevent async static mesh compilation because OutErrors could get out of scope.
	 */
	UE_API static void BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, bool bInSilent, TFunction<bool(UStaticMesh*)> InProgressCallback = nullptr, TArray<FText>* OutErrors = nullptr);

	/**
	 * Rebuilds renderable data for this static mesh, automatically made async if enabled.
	 * @param		BuildParameters	  Contains all the information required to build the mesh.
	 */
	UE_API void Build(const FBuildParameters& BuildParameters = FBuildParameters());

	/**
	 * Rebuilds renderable data for a batch of static meshes.
	 * @param		InStaticMeshes		The list of all static meshes to build.
	 * @param		BuildParameters	    Contains all the parameters required to build the mesh.
	 * @param		InProgressCallback	If provided, will be used to abort task and report progress to higher level functions (should return true to continue, false to abort).
	 */
	UE_API static void BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const FBuildParameters& BuildParameters = FBuildParameters(), TFunction<bool(UStaticMesh*)> InProgressCallback = nullptr);

	/**
	 * Initialize the static mesh's render resources.
	 */
	UE_API virtual void InitResources();

	/**
	 * Releases the static mesh's render resources.
	 */
	UE_API virtual void ReleaseResources();

	/**
	 * Update missing material UV channel data used for texture streaming. 
	 *
	 * @param bRebuildAll		If true, rebuild everything and not only missing data.
	 */
	UE_API void UpdateUVChannelData(bool bRebuildAll);

	/**
	 * Returns the material bounding box. Computed from all lod-section using the material index.
	 *
	 * @param MaterialIndex			Material Index to look at
	 * @param TransformMatrix		Matrix to be applied to the position before computing the bounds
	 *
	 * @return false if some parameters are invalid
	 */
	UE_API FBox GetMaterialBox(int32 MaterialIndex, const FTransform& Transform) const;

	/**
	 * Returns the UV channel data for a given material index. Used by the texture streamer.
	 * This data applies to all lod-section using the same material.
	 *
	 * @param MaterialIndex		the material index for which to get the data for.
	 * @return the data, or null if none exists.
	 */
	UE_API const FMeshUVChannelInfo* GetUVChannelData(int32 MaterialIndex) const;

	/**
	 * Returns the number of vertices for the specified LOD.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API int32 GetNumVertices(int32 LODIndex) const;

	/**
	 * Returns the number of triangles in the render data for the specified LOD.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API int32 GetNumTriangles(int32 LODIndex) const;

	/**
	 * Returns the number of tex coords for the specified LOD.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API int32 GetNumTexCoords(int32 LODIndex) const;

	/**
	 * Returns the number of vertices of the Nanite representation of this mesh.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API int32 GetNumNaniteVertices() const;

	/**
	 * Returns the number of triangles of the Nanite representation of this mesh.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API int32 GetNumNaniteTriangles() const;

	/**
	 * Returns the number of LODs used by the mesh.
	 */
	UFUNCTION(BlueprintPure, Category = "StaticMesh", meta=(ScriptName="GetNumLods"))
	UE_API int32 GetNumLODs() const;

	/**
	 * Returns true if the mesh has data that can be rendered.
	 */
	UE_API bool HasValidRenderData(bool bCheckLODForVerts = true, int32 LODIndex = INDEX_NONE) const;

	/**
	 * Returns true if the mesh has valid Nanite render data.
	 */
	UFUNCTION(BlueprintPure, Category = StaticMesh)
	UE_API bool HasValidNaniteData() const;

	/**
	 * Returns true if the mesh has Nanite fallback on a specific shader platform.
	 */
	UE_API bool HasNaniteFallbackMesh(EShaderPlatform ShaderPlatform) const;

	/**
	 * Returns the number of bounds of the mesh.
	 *
	 * @return	The bounding box represented as box origin with extents and also a sphere that encapsulates that box
	 */
	UFUNCTION( BlueprintPure, Category="StaticMesh" )
	UE_API FBoxSphereBounds GetBounds() const;

	/** Returns the bounding box, in local space including bounds extension(s), of the StaticMesh asset */
	UFUNCTION(BlueprintPure, Category="StaticMesh")
	UE_API FBox GetBoundingBox() const;

	/** Returns number of Sections that this StaticMesh has, in the supplied LOD (LOD 0 is the highest) */
	UFUNCTION(BlueprintPure, Category = "StaticMesh")
	UE_API int32 GetNumSections(int32 InLOD) const;

	/**
	 * Gets a Material given a Material Index and an LOD number
	 *
	 * @return Requested material
	 */
	UFUNCTION(BlueprintPure, Category = "StaticMesh")
	UE_API UMaterialInterface* GetMaterial(int32 MaterialIndex) const;

	/**
	 * Adds a new material and return its slot name
	 */
	UFUNCTION(BlueprintCallable, Category = "StaticMesh")
	UE_API FName AddMaterial(UMaterialInterface* Material);

	/**
	 * Gets a Material index given a slot name
	 *
	 * @return Requested material
	 */
	UFUNCTION(BlueprintPure, Category = "StaticMesh")
	UE_API int32 GetMaterialIndex(FName MaterialSlotName) const;

	UE_API int32 GetMaterialIndexFromImportedMaterialSlotName(FName ImportedMaterialSlotName) const;


	UE_API void GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, TFunctionRef<UMaterialInterface*(int32)> OverrideMaterial) const;

	/**
	 * Returns the render data to use for exporting the specified LOD. This method should always
	 * be called when exporting a static mesh.
	 */
	UE_API const FStaticMeshLODResources& GetLODForExport(int32 LODIndex) const;

	/** Return the number of sections of the StaticMesh with collision enabled */
	int32 GetNumSectionsWithCollision() const;

	//~ Begin IInterface_AssetUserData Interface
	UE_API virtual void AddAssetUserData(UAssetUserData* InUserData) override;
	UE_API virtual void RemoveUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass) override;
	UE_API virtual UAssetUserData* GetAssetUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass) override;
	UE_API virtual const TArray<UAssetUserData*>* GetAssetUserDataArray() const override;
	//~ End IInterface_AssetUserData Interface


	/**
	 *	Add a socket object in this StaticMesh.
	 */
	UFUNCTION(BlueprintCallable, Category = "StaticMesh")
	UE_API void AddSocket(UStaticMeshSocket* Socket);

	/**
	 *	Find a socket object in this StaticMesh by name.
	 *	Entering NAME_None will return NULL. If there are multiple sockets with the same name, will return the first one.
	 */
	UFUNCTION(BlueprintPure, Category = "StaticMesh")
	UE_API class UStaticMeshSocket* FindSocket(FName InSocketName) const;

	/**
	 *	Remove a socket object in this StaticMesh by providing it's pointer. Use FindSocket() if needed.
	 */
	UFUNCTION(BlueprintCallable, Category = "StaticMesh")
	UE_API void RemoveSocket(UStaticMeshSocket* Socket);

	/**
	 * Returns a list of sockets with the provided tag.
	 */
	UFUNCTION(BlueprintPure, Category = "StaticMesh")
	UE_API TArray<UStaticMeshSocket*> GetSocketsByTag(const FString& InSocketTag) const;

	/** Make sure the Lightmap UV point on a valid UVChannel */
	UE_API void EnforceLightmapRestrictions(bool bUseRenderData = true);

	/** Calculates the extended bounds */
	UE_API void CalculateExtendedBounds();

	inline bool AreRenderingResourcesInitialized() const { return bRenderingResourcesInitialized; }

	/** Helper function for resource tracking, construct a name using the mesh's path name and LOD index . */
	static FName GetLODPathName(const UStaticMesh* Mesh, int32 LODIndex);

#if WITH_EDITOR

	/**
	 * Sets a Material given a Material Index
	 */
	UFUNCTION(BlueprintCallable, Category = "StaticMesh")
	UE_API void SetMaterial(int32 MaterialIndex, UMaterialInterface* NewMaterial);

	/**
	 * Returns true if LODs of this static mesh may share texture lightmaps.
	 */
	UE_API bool CanLODsShareStaticLighting() const;

	/**
	 * Retrieves the names of all LOD groups.
	 */
	UE_API static void GetLODGroups(TArray<FName>& OutLODGroups);

	/**
	 * Retrieves the localized display names of all LOD groups.
	 */
	UE_API static void GetLODGroupsDisplayNames(TArray<FText>& OutLODGroupsDisplayNames);

	/** Get multicast delegate broadcast prior to mesh building */
	FOnPreMeshBuild& OnPreMeshBuild() { return PreMeshBuild; }

	/** Get multicast delegate broadcast after mesh building */
	FOnPostMeshBuild& OnPostMeshBuild() { return PostMeshBuild; }
	

	/* Return true if the reduction settings are setup to reduce a LOD*/
	UE_API bool IsReductionActive(int32 LODIndex) const;

	/* Get a copy of the reduction settings for a specified LOD index. */
	UE_API struct FMeshReductionSettings GetReductionSettings(int32 LODIndex) const;

	/** Get whether this mesh should use LOD streaming for the given platform. */
	bool GetEnableLODStreaming(const class ITargetPlatform* TargetPlatform) const;

	/* Get a static mesh render data for requested platform. */
	static UE_API FStaticMeshRenderData& GetPlatformStaticMeshRenderData(UStaticMesh* Mesh, const ITargetPlatform* Platform);

	/** Set a per-process salt that is appended to BuildStaticMeshDerivedDataKeySuffix to
	 *  force the DDC key to differ between otherwise-identical builds. Used by
	 *  determinism-investigation tools so each iteration of a loop produces a unique key
	 *  and re-runs the builder rather than returning cached bytes. Pass empty to clear.
	 *  Diagnostic use only — pollutes the DDC with salt-keyed entries that will never be
	 *  re-read; pair with -DDC=Cold to keep the local cache clean. */
	static UE_API void SetDiagnosticDDCKeySalt(FStringView Salt);
	static UE_API FString GetDiagnosticDDCKeySalt();

private:
	/**
	 * Converts legacy LODDistance in the source models to Display Factor
	 */
	void ConvertLegacyLODDistance();

	/**
	 * Converts legacy LOD screen area in the source models to resolution-independent screen size
	 */
	void ConvertLegacyLODScreenArea();

	/**
	 * Fixes up static meshes that were imported with sections that had zero triangles.
	 */
	void FixupZeroTriangleSections();

	/**
	* Converts legacy RawMesh to MeshDescription.
	*/
	void ConvertLegacySourceData();
	
	/**
	 * Verify if the static mesh can be built.
	 */
	bool CanBuild() const;

	/**
	 * Initial step for the static mesh building process - Can't be done in parallel.
	 */
	void BeginBuildInternal(FStaticMeshBuildContext* Context = nullptr);

	/**
	 * Build the static mesh
	 */
	bool ExecuteBuildInternal(const FBuildParameters& BuildParameters);

	/**
	 * Complete the static mesh building process - Can't be done in parallel.
	 */
	void FinishBuildInternal(const TArray<IStaticMeshComponent*>& InAffectedComponents, bool bHasRenderDataChanged, bool bShouldComputeExtendedBounds = true);

#if WITH_EDITORONLY_DATA
	/**
	 * Deserialize MeshDescription for the specified LodIndex from BulkData, DDC or RawMesh.
	 */
	bool LoadMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const;
#endif

public:
#if WITH_EDITOR
	/**
	 * Commits the outputs of a static mesh build back onto this asset. This is the single
	 * sanctioned place where built results may mutate the asset; it must run before the built
	 * render data is serialized to the derived data cache (UE::StaticMesh::CacheRenderData) so the
	 * cached payload observes the same section info the next key computation will.
	 */
	UE_API void ApplyBuildOutputs(const FStaticMeshBuildOutputs& BuildOutputs);

	/**
	 * Whether the mesh was loaded from a cooked package (cooked for the editor, or an automatic optional package of a cook). Its render data
	 * was loaded with it and it has no source to build from. This stays true when the mesh is renamed into another package, e.g. a package
	 * generated by a cook package splitter.
	 */
	UE_API bool IsLoadedFromCookedPackage() const;
#endif

	/**
	 * Get an estimate of the peak amount of memory required to build this mesh.
	 */
	UE_API int64 GetBuildRequiredMemoryEstimate() const;

private:
	// Filled at CommitDescription time and reused during build
	TOptional<FBoxSphereBounds> CachedMeshDescriptionBounds;

	void CheckForValidMinLODs(FPerQualityLevelInt& QualityLocalMinLOD, FPerPlatformInt& LocalMinLOD, int32& OutMinAvailableLOD, TArray<TPair<int32, FName>>& OutInvalidMinLODs) const;

	FOnPreMeshBuild PreMeshBuild;
	FOnPostMeshBuild PostMeshBuild;

	/**
	 * Fixes up the material when it was converted to the new staticmesh build process
	 */
	bool bCleanUpRedundantMaterialPostLoad;

	/**
	 * Guard to ignore re-entrant PostEditChange calls.
	 */
	bool bIsInPostEditChange = false;

	/** Set when the mesh's render data is loaded inline from a cooked package, see IsLoadedFromCookedPackage */
	bool bLoadedCookedRenderData = false;
#endif // #if WITH_EDITOR

	/**
	 * Initial step for the Post Load process - Can't be done in parallel.
	 */
	void BeginPostLoadInternal(FStaticMeshPostLoadContext& Context);

	/**
	 * Thread-safe part of the Post Load
	 */
	void ExecutePostLoadInternal(FStaticMeshPostLoadContext& Context);

	/**
	 * Complete the static mesh postload process - Can't be done in parallel.
	 */
	void FinishPostLoadInternal(FStaticMeshPostLoadContext& Context);
};

class FStaticMeshCompilationContext
{
public:
	/** Exported for EditorTests. */
	UE_API FStaticMeshCompilationContext();
	// Non-copyable
	FStaticMeshCompilationContext(const FStaticMeshCompilationContext&) = delete;
	FStaticMeshCompilationContext& operator=(const FStaticMeshCompilationContext&) = delete;
	// Movable
	FStaticMeshCompilationContext(FStaticMeshCompilationContext&&) = delete;
	FStaticMeshCompilationContext& operator=(FStaticMeshCompilationContext&&) = delete;

	bool bShouldComputeExtendedBounds = false;
	bool bIsEditorLoadingPackage = false;
	UE::Tasks::FCancellationToken CancellationToken;
};

class FStaticMeshPostLoadContext : public FStaticMeshCompilationContext
{
public:
	bool bNeedsMeshUVDensityFix = false;
	bool bNeedsMaterialFixup = false;
	bool bIsCookedForEditor = false;
};

class FStaticMeshBuildContext : public FStaticMeshCompilationContext
{
public:
	FStaticMeshBuildContext(const UStaticMesh::FBuildParameters& InBuildParameters)
		: BuildParameters(InBuildParameters)
	{
	}

	UStaticMesh::FBuildParameters BuildParameters;
	bool bHasRenderDataChanged = false;
};

namespace UE::Private::StaticMesh
{
#if WITH_EDITOR
	UE_API FString BuildStaticMeshDerivedDataKey(const ITargetPlatform* TargetPlatform, UStaticMesh* Mesh, const FStaticMeshLODGroup& LODGroup);
#endif
}

namespace UE::StaticMesh
{
#if WITH_EDITOR
	/**
	 * Caches the render data of a static mesh for the target platform through the derived data cache, building it
	 * when the cache has no usable entry, then starts the owner's distance field and mesh card builds for it.
	 * RenderData is filled in place and is expected to be empty. Nothing is started when the caching is cancelled
	 * or fails, or when the owner is a Nanite landscape. To cache the owner's running render data and keep its build
	 * data on the owner, use FStaticMeshBuildEvents::CacheRunningRenderData instead.
	 *
	 * @param RenderData The render data to fill; it is either the owner's own render data or the render data of a cook platform.
	 * @param BuildData The build data of RenderData: receives the key it was cached under, the attempt count and the estimated size.
	 * @param TargetPlatform The platform to build the render data for.
	 * @param Owner The static mesh the render data belongs to.
	 * @param LODSettings The LOD settings of the platform, used to resolve the owner's LOD group.
	 */
	UE_API void CacheRenderData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings);
#endif
}

#undef UE_API
