// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

/**
 * Contains the shared data that is used by all SkeletalMeshComponents (instances).
 */

#include "Animation/MorphTarget.h"
#include "Animation/NodeMappingProviderInterface.h"
#include "Animation/PreviewAssetAttachComponent.h"
#include "Engine/StreamableRenderAsset.h"
#include "EngineDefines.h"
#include "EngineTypes.h"
#include "Interfaces/Interface_AssetUserData.h"
#include "Interfaces/Interface_CollisionDataProvider.h"
#include "Misc/EnumClassFlags.h"
#include "UObject/PerPlatformProperties.h"
#include "PerQualityLevelProperties.h"
#include "ReferenceSkeleton.h"
#include "RenderCommandFence.h"
#include "SkeletalMeshSampling.h"
#include "SkeletalMeshSourceModel.h"
#include "SkinnedAsset.h"
#include "SkinnedAssetCommon.h"
#include "Templates/SubclassOf.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "SkeletalMesh.generated.h"

#define UE_API ENGINE_API

class UAnimSequence;
class UAssetUserData;
class UClothingAssetBase;
class UPhysicsAsset;
class USkeletalMeshEditorData;
class FSkeletalMeshImportData;
class FSkeletalMeshLODModel;
class FSkeletalMeshLODRenderData;
class FSkeletalMeshModel;
class FSkeletalMeshRenderData;
class FSkeletalMeshUpdate;
class FSkinnedAssetAsyncBuildScope;
class FSkinnedAssetAsyncBuildWorker;
class FSkinnedAssetCompilationContext;
class FSkinnedAssetBuildContext;
class FSkinnedAssetPostLoadContext;
class USkeletalMeshLODSettings;
class FEvent;
class USkeletalMesh;
struct FMeshUVChannelInfo;
struct FSkeletalMaterial;
struct FSkinWeightProfileInfo;
class FSkinWeightVertexBuffer;
class UMorphTarget;
enum class ESkeletalMeshGeoImportVersions : uint8;
enum class ESkeletalMeshSkinningImportVersions : uint8;
struct FMeshDescription;
struct FSkeletalMaterialMinimalInfo;

/*-----------------------------------------------------------------------------
	Async Skeletal Mesh Compilation
-----------------------------------------------------------------------------*/

UENUM()
enum class ESkeletalMeshAsyncProperties : uint64
{
	None = 0,
	Materials = 1 << 0,
	Skeleton = 1 << 1,
	RefSkeleton = 1 << 2,
	RetargetBasePose = 1 << 3,
	RefBasesInvMatrix = 1 << 4,
	MeshClothingAssets = 1 << 5,
	SourceModels = 1 << 6,	
	HasActiveClothingAssets = 1 << 7,
	LODSettings = 1 << 8,
	HasVertexColors = 1 << 9,
	VertexColorGuid = 1 << 10,
	MorphTargets = 1 << 11,
	SkeletalMeshRenderData = 1 << 12,
	MeshEditorDataObject = 1 << 13,
	NeverStream = 1 << 14,
	OverrideLODStreamingSettings = 1 << 15,
	SupportLODStreaming = 1 << 16,
	MaxNumStreamedLODs = 1 << 17,
	MaxNumOptionalLODs = 1 << 18,
	ImportedModel = 1 << 19,
	MorphTargetNames = 1 << 20,
	SkinWeightProfiles = 1 << 21,
	CachedComposedRefPoseMatrices = 1 << 22,
	SamplingInfo = 1 << 23,
	NodeMappingData = 1 << 24,
	ShadowPhysicsAsset = 1 << 25,
	SkelMirrorTable = 1 << 26,
	MinLod = 1 << 27,
	DisableBelowMinLodStripping = 1 << 28,
	SkelMirrorAxis = 1 << 29,
	SkelMirrorFlipAxis = 1 << 30,
	DefaultAnimationRig = 1llu << 31,
	NegativeBoundsExtension = 1llu << 32,
	PositiveBoundsExtension = 1llu << 33,
	ExtendedBounds = 1llu << 34,
	// Spare = 1llu << 35,
	EnablePerPolyCollision = 1llu << 36,
	BodySetup = 1llu << 37,
	MorphTargetIndexMap = 1llu << 38,
	FloorOffset = 1llu << 39,
	ImportedBounds = 1llu << 40,
	PhysicsAsset = 1llu << 41,
	AssetImportData = 1llu << 42,
	ThumbnailInfo = 1llu << 43,
	HasCustomDefaultEditorCamera = 1llu << 44,
	DefaultEditorCameraLocation = 1llu << 45,
	DefaultEditorCameraRotation = 1llu << 46,
	RequiresLODScreenSizeConversion = 1llu << 47,
	PostProcessAnimBlueprint = 1llu << 48,
	DefaultEditorCameraLookAt = 1llu << 49,
	PreviewAttachedAssetContainer = 1llu << 50,
	DefaultEditorCameraOrthoZoom = 1llu << 51,
	RequiresLODHysteresisConversion = 1llu << 52,
	bSupportRayTracing = 1llu << 53,
	RayTracingMinLOD = 1llu << 54,
	ClothLODBiasMode = 1llu << 55,
	DefaultMeshDeformer = 1llu << 56,
	OverlayMaterial = 1llu << 57,
	OverlayMaterialMaxDrawDistance = 1llu << 58,
	TargetMeshDeformers = 1llu << 59,
	AlwaysAnimateHiddenBones = 1llu << 60,
	All = MAX_uint64
};

ENUM_CLASS_FLAGS(ESkeletalMeshAsyncProperties);

/** Skeletal mesh build version. This is an internal version for skeletal meshes to avoid having to invalidate the skeletal mesh DDC base key
 *  any time a fix to the render mesh build process is added. The version is automatically set to latest whenever USkeletalMesh::CommitMeshDescription
 *  is called. 
 */
UENUM()
enum class ESkeletalMeshBuildVersion
{
	// Not used. The cooker's hash of USkeletalMesh covers this enum, so removing a value recooks every skeletal mesh
	Invalid								= -1,

	// Initial version
	Initial								= 0,
	
	// Added support for wireframe display of polygons
	PolygonWireframe					= 1,

	// Sort and properly normalize skin weights when storing them as 8 bits, instead of biasing the first influence
	NormalizedEightBitSkinWeights		= 2,

	// Deprecated dummy version (had DDC entries written before VertexToVertexInstanceMap was serialized)
	DirectMeshDescriptionConversion_DEPRECATED = 3,

	// Convert FMeshDescription directly to render data (and reduce directly on FMeshDescription) instead of going through FSkeletalMeshImportData,
	// and serialize VertexToVertexInstanceMap in DDC
	DirectMeshDescriptionConversion		= 4,

	// -----< New versions should be added before this line >------
	BuildVersionPlusOne,
	Latest = BuildVersionPlusOne - 1
};

using FSkeletalMeshCompilationContext UE_DEPRECATED(5.1, "Use FSkinnedAssetCompilationContext instead.") = FSkinnedAssetCompilationContext;
using FSkeletalMeshPostLoadContext UE_DEPRECATED(5.1, "Use FSkinnedAssetPostLoadContext instead.") = FSkinnedAssetPostLoadContext;
using FSkeletalMeshBuildContext UE_DEPRECATED(5.1, "Use FSkinnedAssetBuildContext instead.") = FSkinnedAssetBuildContext;
#if WITH_EDITOR
using FSkeletalMeshAsyncBuildScope UE_DEPRECATED(5.1, "Use FSkinnedAssetAsyncBuildScope instead.") = FSkinnedAssetAsyncBuildScope;
using FSkeletalMeshAsyncBuildWorker UE_DEPRECATED(5.1, "Use FSkinnedAssetAsyncBuildWorker instead.") = FSkinnedAssetAsyncBuildWorker;
using FSkeletalMeshAsyncBuildTask UE_DEPRECATED(5.1, "Use FSkinnedAssetAsyncBuildTask instead.") = FSkinnedAssetAsyncBuildTask;
#endif

struct UE_DEPRECATED(5.0, "FBoneMirrorInfo is deprecated. Please use UMirrorDataTable for mirroring support.") FBoneMirrorInfo;
USTRUCT()
struct FBoneMirrorInfo
{
	GENERATED_USTRUCT_BODY()

	/** The bone to mirror. */
	UPROPERTY(EditAnywhere, Category=BoneMirrorInfo, meta=(ArrayClamp = "RefSkeleton"))
	int32 SourceIndex;

	/** Axis the bone is mirrored across. */
	UPROPERTY(EditAnywhere, Category=BoneMirrorInfo)
	TEnumAsByte<EAxis::Type> BoneFlipAxis;

	FBoneMirrorInfo()
		: SourceIndex(0)
		, BoneFlipAxis(0)
	{
	}

};

struct UE_DEPRECATED(5.0, "FBoneMirrorExport is deprecated. Please use UMirrorDataTable for mirroring support.") FBoneMirrorExport;
USTRUCT()
struct FBoneMirrorExport
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, Category=BoneMirrorExport)
	FName BoneName;

	UPROPERTY(EditAnywhere, Category=BoneMirrorExport)
	FName SourceBoneName;

	UPROPERTY(EditAnywhere, Category=BoneMirrorExport)
	TEnumAsByte<EAxis::Type> BoneFlipAxis;


	FBoneMirrorExport()
		: BoneFlipAxis(0)
	{
	}

};

/** Struct holding parameters needed when creating a new clothing asset or sub asset (LOD) */
USTRUCT()
struct FSkeletalMeshClothBuildParams
{
	GENERATED_BODY()

	UE_API FSkeletalMeshClothBuildParams();

	// Target asset when importing LODs
	UPROPERTY(EditAnywhere, Category = Target)
	TWeakObjectPtr<UClothingAssetBase> TargetAsset;

	// Target LOD to import to when importing LODs
	UPROPERTY(EditAnywhere, Category = Target)
	int32 TargetLod;

	// If reimporting, this will map the old LOD parameters to the new LOD mesh.
	// If adding a new LOD this will map the parameters from the preceeding LOD.
	UPROPERTY(EditAnywhere, Category = Target)
	bool bRemapParameters;

	// Name of the clothing asset 
	UPROPERTY(EditAnywhere, Category = Basic)
	FString AssetName;

	// LOD to extract the section from
	UPROPERTY(EditAnywhere, Category = Basic)
	int32 LodIndex;

	// Section within the specified LOD to extract
	UPROPERTY(EditAnywhere, Category = Basic)
	int32 SourceSection;

	// Whether or not to leave this section behind (if driving a mesh with itself). Enable this if driving a high poly mesh with a low poly
	UPROPERTY(EditAnywhere, Category = Basic)
	bool bRemoveFromMesh;

	// Physics asset to extract collisions from, note this will only extract spheres and Sphyls, as that is what the simulation supports.
	UPROPERTY(EditAnywhere, Category = Collision)
	TSoftObjectPtr<UPhysicsAsset> PhysicsAsset;
};

/**
 * Legacy object for back-compat loading, no longer used by clothing system
 */
USTRUCT()
struct FClothPhysicsProperties_Legacy
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY()
	float VerticalResistance;
	UPROPERTY()
	float HorizontalResistance;
	UPROPERTY()
	float BendResistance;
	UPROPERTY()
	float ShearResistance;
	UPROPERTY()
	float Friction;
	UPROPERTY()
	float Damping;
	UPROPERTY()
	float TetherStiffness;
	UPROPERTY()
	float TetherLimit;
	UPROPERTY()
	float Drag;
	UPROPERTY()
	float StiffnessFrequency;
	UPROPERTY()
	float GravityScale;
	UPROPERTY()
	float MassScale;
	UPROPERTY()
	float InertiaBlend;
	UPROPERTY()
	float SelfCollisionThickness;
	UPROPERTY()
	float SelfCollisionSquashScale;
	UPROPERTY()
	float SelfCollisionStiffness;
	UPROPERTY()
	float SolverFrequency;
	UPROPERTY()
	float FiberCompression;
	UPROPERTY()
	float FiberExpansion;
	UPROPERTY()
	float FiberResistance;

	FClothPhysicsProperties_Legacy()
		: VerticalResistance(0.f)
		, HorizontalResistance(0.f)
		, BendResistance(0.f)
		, ShearResistance(0.f)
		, Friction(0.f)
		, Damping(0.f)
		, TetherStiffness(0.f)
		, TetherLimit(0.f)
		, Drag(0.f)
		, StiffnessFrequency(0.f)
		, GravityScale(0.f)
		, MassScale(0.f)
		, InertiaBlend(0.f)
		, SelfCollisionThickness(0.f)
		, SelfCollisionSquashScale(0.f)
		, SelfCollisionStiffness(0.f)
		, SolverFrequency(0.f)
		, FiberCompression(0.f)
		, FiberExpansion(0.f)
		, FiberResistance(0.f)
	{
	}
};


// Legacy struct for handling back compat serialization
USTRUCT()
struct FClothingAssetData_Legacy
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY()
	FName AssetName;
	UPROPERTY()
	FString	ApexFileName;
	UPROPERTY()
	bool bClothPropertiesChanged;
	UPROPERTY()
	FClothPhysicsProperties_Legacy PhysicsProperties;

	FClothingAssetData_Legacy()
		: bClothPropertiesChanged(false), PhysicsProperties()
	{
	}

	// serialization
	friend FArchive& operator<<(FArchive& Ar, FClothingAssetData_Legacy& A);
};

/**
 * Strategy used for storing additional cloth deformer mappings depending on the
 * desired use of the RaytracingMinLOD value and of the LODBias console variable.
 */
UENUM()
enum class EClothLODBiasMode : uint8
{
	// Only store the strict minimum amount of cloth deformer mappings to save on memory usage.
	// Raytracing of cloth elements must never be of a different LOD to the one being rendered when using this mode.
	MappingsToSameLOD,

	// Store additional cloth deformer mappings to allow raytracing of the cloth elements at RayTracingMinLOD.
	// Raytracing of cloth elements must never be of a different LOD to the one being rendered, or to the one set in RayTracingMinLOD when using this mode.
	MappingsToMinLOD,

	// Store all cloth deformer mappings at the expense of memory usage, to allow raytracing of the cloth elements at any higher LOD.
	// Use this mode when the RayTracing LODBias console variable is in use.
	MappingsToAnyLOD,
};

#if WITH_EDITOR
/** delegate type for pre skeletal mesh build events */
DECLARE_MULTICAST_DELEGATE_OneParam(FOnPostMeshCache, class USkeletalMesh*);

#endif

#if WITH_EDITORONLY_DATA
namespace NSSkeletalMeshSourceFileLabels
{
	inline FText GeoAndSkinningText()
	{
		static FText GeoAndSkinningText = (NSLOCTEXT("FBXReimport", "ImportContentTypeAll", "Geometry and Skinning Weights"));
		return GeoAndSkinningText;
	}

	inline FText GeometryText()
	{
		static FText GeometryText = (NSLOCTEXT("FBXReimport", "ImportContentTypeGeometry", "Geometry"));
		return GeometryText;
	}
	inline FText SkinningText()
	{
		static FText SkinningText = (NSLOCTEXT("FBXReimport", "ImportContentTypeSkinning", "Skinning Weights"));
		return SkinningText;
	}

	inline const FString& GeoAndSkinningMetaDataValue()
	{
		static FString GeoAndSkinningName("All");
		return GeoAndSkinningName;
	}

	inline const FString& GeometryMetaDataValue()
	{
		static FString GeometryName("Geometry");
		return GeometryName;
	}

	inline const FString& SkinningMetaDataValue()
	{
		static FString SkinningName("SkinningWeights");
		return SkinningName;
	}

	inline FName GetSkeletalMeshLastImportContentTypeMetadataKey()
	{
		static FName SkeletalMeshLastImportContentTypeMetadataKey("SkeletalMeshLastImportContentTypeMetadataKey");
		return SkeletalMeshLastImportContentTypeMetadataKey;
	}
}
#endif

/* Scoped SkeletalMeshRenderData
 * All to get access to SkeletalMeshRenderData for a given platform an ensuring the data are thread-safe during the entire scope
 */
struct FScopedSkeletalMeshRenderData
{
public:
	UE_DEPRECATED(5.4, "This class is deprecated, there is no replacement because this is not a safe async design.")
	UE_API FScopedSkeletalMeshRenderData(USkeletalMesh* Mesh);
	
	UE_API ~FScopedSkeletalMeshRenderData();

	UE_DEPRECATED(5.4, "This class is deprecated, there is no replacement because this is not a safe async design.")
	UE_API const FSkeletalMeshRenderData* GetData() const;
private:
	FEvent* Lock = nullptr;
	USkeletalMesh* Mesh = nullptr;
	FSkeletalMeshRenderData* Data = nullptr;

	friend class USkeletalMesh;
};

/**
 * SkeletalMesh is geometry bound to a hierarchical skeleton of bones which can be animated for the purpose of deforming the mesh.
 * Skeletal Meshes are built up of two parts; a set of polygons composed to make up the surface of the mesh, and a hierarchical skeleton which can be used to animate the polygons.
 * The 3D models, rigging, and animations are created in an external modeling and animation application (3DSMax, Maya, Softimage, etc).
 *
 * @see https://docs.unrealengine.com/latest/INT/Engine/Content/Types/SkeletalMeshes/
 */
UCLASS(Partial, hidecategories=Object, BlueprintType, MinimalAPI)
class USkeletalMesh : public USkinnedAsset, public IInterface_AssetUserData
{
	GENERATED_UCLASS_BODY()

	// This is declared so we can use TUniquePtr<FSkeletalMeshRenderData> with just a forward declare of that class
	UE_API USkeletalMesh(FVTableHelper& Helper);
	UE_API virtual ~USkeletalMesh() override;

#if WITH_EDITOR
	/** Notification when something is about to be changed */
	DECLARE_MULTICAST_DELEGATE(FOnPreMeshChange);
	/** Notification when anything changed */
	DECLARE_MULTICAST_DELEGATE(FOnMeshChanged);
#endif
private:
	/** The imported/editable geometric source data for generating renderable data. */
	UE_DEPRECATED(5.4, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, EditFixedSize, Category=LevelOfDetailModels)
	TArray<FSkeletalMeshSourceModel> SourceModels;

#if WITH_EDITORONLY_DATA
	/** Processed skeletal mesh geometry information (not used at runtime). */
	/** NOTE: This data is slated for removal in future versions of UE. Do not rely on it. Use either the
	 *  render data, or source models, as needed.
	 */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	TSharedPtr<FSkeletalMeshModel> ImportedModel;
#endif

	/** Rendering resources used at runtime */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	TUniquePtr<FSkeletalMeshRenderData> SkeletalMeshRenderData;

	UE_API FSkeletalMeshRenderData* GetSkeletalMeshRenderData() const;

	UE_API void SetSkeletalMeshRenderData(TUniquePtr<FSkeletalMeshRenderData>&& InSkeletalMeshRenderData);

	/** Returns true if the mesh has valid Nanite render data. */
	UE_API bool HasValidNaniteData() const;

public:

	/** Add a new source model and set the reduction setting according to the state of the bAutoGenerated argument. 
	 * \param bAutoGenerated If set to true, the reduction settings are updated to point to a previous LOD with
	 *    editable data and the triangle reduction set to 50% for each LOD between the two (e.g. if this adds LOD 2,
	 *    and the first non-autogenerated LOD is 0, then the reduction settings will be at 25%).
	 * \return The newly created source model.
	 */
	UE_API FSkeletalMeshSourceModel& AddSourceModel(const bool bAutoGenerated = false);
		
	/** Set the number of source models. If adding more LODs than currently exist, empty LODs will be created
	 *  to fill in the gap. If the new size is smaller than the existing LODs, the source geometry for LODs
	 *  at and higher than the number given will be thrown away.
	 */
	UE_API void SetNumSourceModels(const int32 InNumSourceModels);

	/** Remove the source model for the given LOD. LODs above it will be adjusted down.
	 */
	UE_API void RemoveSourceModel(const int32 InLODIndex);

	/** Returns the number of source models.
	 */
	UE_API int32 GetNumSourceModels() const;

	/** Returns a boolean indicating whether the given LOD index is valid or not.
	 * \param InLODIndex The potential LOD index to check for validity.
	 * \return \c true if the given LOD index in InLODIndex is valid.
	*/
	UE_API bool IsSourceModelValid(const int32 InLODIndex) const;	
	
	/** Returns all source models as immutable. See GetSourceModel for description of what each source model contains.
	 *  \return The list of all source models. 
	 */
	UE_API TConstArrayView<FSkeletalMeshSourceModel> GetAllSourceModels() const;

	/** Returns all source models. See GetSourceModel for description of what each source model contains.
	 *  \return The list of all source models. 
	 */
	UE_API TArrayView<FSkeletalMeshSourceModel> GetAllSourceModels();
	
	/** Returns the source model object for the skeletal mesh of a given LOD. This source models stores
	 *  an optional mesh description that the renderable data is generated from. If there is no mesh description
	 *  object, then the geometry of this LOD is automatically generated from an earlier LOD.
	 *  \param InLODIndex The LOD index to retrieve a FSkeletalMeshSourceModel object for. 
	 */
	UE_API const FSkeletalMeshSourceModel& GetSourceModel(const int32 InLODIndex) const;
	
	/** Returns the source model object for the skeletal mesh of a given LOD. This source models stores
	 *  an optional mesh description that the renderable data is generated from. If there is no mesh description
	 *  object, then the geometry of this LOD is automatically generated from an earlier LOD.
	 *  \param InLODIndex The LOD index to retrieve a FSkeletalMeshSourceModel object for. 
	 */
	UE_API FSkeletalMeshSourceModel& GetSourceModel(const int32 InLODIndex);

#if WITH_EDITORONLY_DATA
	/** Returns the MeshDescription object associated with the given LOD index. If there's no import data
	 *  at this LOD, and the LOD is auto-generated, then a \c nullptr is returned.
	 *  \param InLODIndex The LOD index to retrieve a FMeshDescription object for. 
	 */
	UE_API FMeshDescription* GetMeshDescription(const int32 InLODIndex) const;
	
	/** Returns the MeshDescription object associated with the given LOD index. If there's no import data
	 *  at this LOD, and the LOD is auto-generated, then a \c nullptr is returned.
	 *  \param InLODIndex The LOD index to clone a FMeshDescription object from.
	 *  \param OutMeshDescription The target mesh description object to copy the source data into.
	 *  \return \c true if valid mesh description was copied in. \c false if there was no mesh description
	 *     the LOD is automatically generated.
	 */
	UE_API bool CloneMeshDescription(const int32 InLODIndex, FMeshDescription& OutMeshDescription) const;

	/** Returns \c true if this LOD has a mesh description to generate render data from.
	 *  If not, then render data is automatically generated from a lower LOD level.
	 *  Use this rather than GetMeshDescription if the only requirement is to check for existence, since
	 *  this function won't unpack a full mesh description object from bulk storage if it doesn't have to.
	 *  \param InLODIndex The LOD index to check for existence of a mesh description object.
	 *  \return \c This LOD index contains a valid mesh description object.
	 */
	UE_API bool HasMeshDescription(const int32 InLODIndex) const;

	/** Creates a new, empty mesh description at the LOD index given. If there was a mesh description there
	 *  prior, that object is destroyed.
	 *  \param InLODIndex The LOD index to create a new mesh description object at.
	 *  \return \c A pointer to the newly created object, or \c nullptr if the method was unable to create anything.
	 */
	UE_API FMeshDescription* CreateMeshDescription(const int32 InLODIndex);

	/** Creates a new mesh description at the LOD index given, moving the contents of the given mesh description
	 *  into it. If there was a mesh description there prior, that object is destroyed.
	 *  \param InLODIndex The LOD index to create a new mesh description object at.
	 *  \param InMeshDescription The mesh description object to initialize from as a copy.
	 *  \return \c A pointer to the newly created object, or \c nullptr if the method was unable to create anything.
	 */
	UE_API FMeshDescription* CreateMeshDescription(const int32 InLODIndex, FMeshDescription&& InMeshDescription);

	
	/* Structure that defines parameters passed into the commit mesh description function */
	struct FCommitMeshDescriptionParams
	{
		FCommitMeshDescriptionParams() {}
		
		/** Ensure that there is a placeholder on the skeletal mesh to hold the morph target delta data prior to
		 *  the mesh rebuild. Set this to off if the morph target placeholder creation is not necessary. If the
		 *  UMorphTarget already exists, then nothing is done.
		 */
		bool bUpdateMorphTargets = true;
		
		/** Update the alternate skin weight profile list based on presence of non-default skin weight attributes in the  
		 *  committed mesh. If a skin weight attribute exists on the mesh but not in the list of profiles, then the profile
		 *  is added. Likewise, if a profile exists but there's no corresponding skin weight attribute then that profile
		 *  is removed.
		 */
		bool bUpdateSkinWeightProfiles = true;
		
		/** Update the LOD's vertex attribute list based on presence of vertex attributes in the committed mesh. 
		 *  If a vertex attribute is defined on the committed mesh but doesn't exist in the list of vertex attributes 
		 *  on the LOD, then that vertex attribute is added to the LOD. Likewise, vertex attribute exists on the LOD, 
		 *  but not on the committed mesh, then the attribute is removed from the LOD. 
		 */
		bool bUpdateVertexAttributes = true;
		
		/** Update the vertex color enabled state/GUID if the mesh description contains non-default vertex colors */
		bool bUpdateVertexColors = true;
		
		/** Mark the package as dirty. If calling CommitMeshDescription from a non-game thread,
		 *  this value should be set to \c false.
		 */
		bool bMarkPackageDirty = true;

		/** Force the render data to update. By default, the render data uses the hash of the mesh to check if
		 *  an update is required, this forces this hash to be unique, causing the render data to update whether
		 *  the mesh has changed or not.
		 */
		bool bForceUpdate = false;
		
		/** Update the render mesh build version on commit. This ensures that the newly committed mesh data is using
		 *  the latest fixes for generating the render data. This flag is ignored if bForceUpdate is true, and the
		 *  build version will be updated to latest regardless.
		 */
		bool bUpdateBuildVersion = true;
	};

	/** Commits the stored mesh description object to bulk storage. This also forces the imported bounds to update
	 *  if the mesh committed is on LOD 0. If there is no stored mesh description, the bulk storage will be emptied.
	 *  \note It is thread-safe to commit multiple meshes simultaneously, as long as they're all on different LODs. 
	 *  \param InLODIndex The LOD index at which to commit the mesh description to bulk storage.
	 *  \param InParams An optional object to control what happens during the commit.
	 *  \return \c true if the commit was successful. Even if there was no mesh description to store, the commit
	 *    is still successful.
	 */
	UE_API bool CommitMeshDescription(const int32 InLODIndex, const FCommitMeshDescriptionParams& InParams = FCommitMeshDescriptionParams());

	/** Mark the bulk data as dirty so that it can be transacted for undo/redo.
	 *  \param InLODIndex The LOD index at which to mark the bulk data dirty.
	 *  \param bInAlwaysMarkPackageDirty Always mark the owning package dirty, even if there was not a transaction open to store into.
	 *  \return \c true if the bulk data was stored in the transaction buffer.
	 */
	UE_API bool ModifyMeshDescription(const int32 InLODIndex, const bool bInAlwaysMarkPackageDirty = true);

	/** Clears a stored mesh description and releases its memory. Leaves the bulk data in place if the mesh
	 *  description is needed again.
	 *  \param InLODIndex The LOD index at which to clear out the mesh description.
	 */
	UE_API void ClearMeshDescription(const int32 InLODIndex);

	/** Clears a all stored mesh descriptions on all LODs and releases their memory. Leaves the bulk data in 
	 *  place if the mesh descriptions are needed again.
	 */
	UE_API void ClearAllMeshDescriptions();

	/** Clears the stored mesh description _and_ the bulk data. Use this to mark the LOD as being auto-generated.
	 *  Once this function is called, the LOD settings for this level should be updated to reflect how the
	 *  geometry should be autogenerated from a prior LOD.
	 *  \param InLODIndex The LOD index at which to clear out the mesh description and bulk data.
	 */
	UE_API void ClearMeshDescriptionAndBulkData(const int32 InLODIndex);


	/** Generally clear data (source models, skeleton, physics, materials, etc) off the skeletal mesh */
	UE_API void Clear();

	//////////////////////////////////////////////////////////////////////////
	// USkeletalMeshEditorData public skeletalmesh API
	// We do not want skeletal mesh client to use directly the asset(function GetMeshEditorData)
	// We have to maintain some sync between the LODModels and the asset to avoid loading the asset when
	// building the DDC key. That is why the asset accessor are private. the data we keep in sync in the LODModels is:
	// IsLODImportedDataBuildAvailable
	// IsLODImportedDataEmpty
	// Raw mesh data DDC string ID, there is no API to retrieve it, since only the LODModels need this value
	

	UE_DEPRECATED(5.4, "Use GetMeshDescription instead.")
	UE_API void LoadLODImportedData(const int32 LODIndex, FSkeletalMeshImportData& OutMesh) const;

	UE_DEPRECATED(5.4, "Use CommitMeshDescription instead.")
	UE_API void SaveLODImportedData(const int32 LODIndex, const FSkeletalMeshImportData& InMesh);

	// End USkeletalMeshEditorData public skeletalmesh API
	//////////////////////////////////////////////////////////////////////////

	/** Get the number of imported vertices. This returns 0 if GetImportedModel() returns a nullptr.
	  * This is the number of vertices as they appear in the source asset, for example 8 for a cube. */
	UE_API int32 GetNumImportedVertices() const;

	/** Get the imported data for this skeletal mesh. */
	virtual FSkeletalMeshModel* GetImportedModel() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ImportedModel);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return ImportedModel.Get();
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
private:
	void SetImportedModel(TSharedPtr<FSkeletalMeshModel> InImportedModel)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ImportedModel);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ImportedModel = InImportedModel;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
public:
#endif //WITH_EDITORONLY_DATA


#if WITH_EDITOR
    /** Warn if the platform supports the minimal number of per vertex bone weights */
	UE_API void ValidateBoneWeights(const ITargetPlatform* TargetPlatform);
	UE_API virtual void BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform) override;
	UE_API virtual void ClearAllCachedCookedPlatformData() override;
#endif

	/** Get the data to use for rendering. USkinnedAsset interface. */
	UE_API virtual FSkeletalMeshRenderData* GetResourceForRendering() const override;

	// The skeleton, sockets, physics assets, per poly collision, clothing assets, post process animation blueprint, node mappings, mesh
	// deformers, animating rig, import data, thumbnail and preview attachments are in FSkeletalMeshEngineData (SkeletalMeshEngineData.h).
	// Use Mesh->GetPartial<FSkeletalMeshEngineData>().

protected:
#if WITH_EDITORONLY_DATA
	UE_API virtual void UpdateMaterialUVChannelData(FMeshUVChannelInfo& UVChannelData, int32 MaterialIndex) override;
#endif

private:
	/** Original imported mesh bounds */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(transient, duplicatetransient)
	FBoxSphereBounds ImportedBounds;

	/** Bounds extended by user values below */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(transient, duplicatetransient)
	FBoxSphereBounds ExtendedBounds;

	const FBoxSphereBounds& GetExtendedBounds() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ExtendedBounds, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return ExtendedBounds;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetExtendedBounds(const FBoxSphereBounds& InExtendedBounds)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ExtendedBounds);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ExtendedBounds = InExtendedBounds;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

protected:
	// The properties below are protected to force the use of the Set* methods for this data
	// in code so we can keep the extended bounds up to date after changing the data.
	// Property editors will trigger property events to correctly recalculate the extended bounds.

	/** Bound extension values in addition to imported bound in the positive direction of XYZ, 
	 *	positive value increases bound size and negative value decreases bound size. 
	 *	The final bound would be from [Imported Bound - Negative Bound] to [Imported Bound + Positive Bound]. */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Mesh)
	FVector PositiveBoundsExtension;

	static FName GetPositiveBoundsExtensionMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, PositiveBoundsExtension);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Bound extension values in addition to imported bound in the negative direction of XYZ, 
	 *	positive value increases bound size and negative value decreases bound size. 
	 *	The final bound would be from [Imported Bound - Negative Bound] to [Imported Bound + Positive Bound]. */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Mesh)
	FVector NegativeBoundsExtension;

	static FName GetNegativeBoundsExtensionMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, NegativeBoundsExtension);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

public:
	/** Get the extended bounds of this mesh (imported bounds plus bounds extension). USkinnedAsset interface. */
	UFUNCTION(BlueprintCallable, Category = Mesh)
	UE_API virtual FBoxSphereBounds GetBounds() const override;

	/** Get the original imported bounds of the skel mesh */
	UFUNCTION(BlueprintCallable, Category = Mesh)
	UE_API FBoxSphereBounds GetImportedBounds() const;

	/** Set the original imported bounds of the skel mesh, will recalculate extended bounds */
	UE_API void SetImportedBounds(const FBoxSphereBounds& InBounds);

	/** Set bound extension values in the positive direction of XYZ, positive value increases bound size */
	UE_API void SetPositiveBoundsExtension(const FVector& InExtension);

	/** Get bound extension values in the positive direction of XYZ **/
	const FVector& GetPositiveBoundsExtension() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ExtendedBounds, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return PositiveBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Set bound extension values in the negative direction of XYZ, positive value increases bound size */
	UE_API void SetNegativeBoundsExtension(const FVector& InExtension);

	/** Get bound extension values in the negative direction of XYZ **/
	const FVector& GetNegativeBoundsExtension() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ExtendedBounds, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return NegativeBoundsExtension;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Calculate the extended bounds based on the imported bounds and the extension values */
	UE_API void CalculateExtendedBounds();

	/** Alters the bounds extension values to fit correctly into the current bounds (so negative values never extend the bounds etc.) */
	UE_API void ValidateBoundsExtension();

#if WITH_EDITOR
	/** This is a bit hacky. If you are inherriting from SkeletalMesh you can opt out of using the skeletal mesh actor factory. Note that this only works for one level of inherritence and is not a good long term solution */
	virtual bool HasCustomActorFactory() const
	{
		return false;
	}

	/** This is a bit hacky. If you are inherriting from SkeletalMesh you can opt out of using the skeletal mesh actor factory. Note that this only works for one level of inherritence and is not a good long term solution */
	virtual bool HasCustomActorReimportFactory() const
	{
		return false;
	}

	UE_API bool IsReadyToRenderInThumbnail() const;

	/* Return true if this skeletalmesh was never build since its creation. USkinnedAsset interface. */
	UE_API virtual bool IsInitialBuildDone() const override;

	/* Return true if the reduction settings are setup to reduce a LOD*/
	UE_API bool IsReductionActive(int32 LODIndex) const;

	/* Get a copy of the reduction settings for a specified LOD index. */
	UE_API struct FSkeletalMeshOptimizationSettings GetReductionSettings(int32 LODIndex) const;

#endif

	/** List of materials applied to this mesh. */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetMaterials() or USkeletalMesh::SetMaterials().")
	UPROPERTY(EditAnywhere, BlueprintGetter = GetMaterials, BlueprintSetter = SetMaterials, transient, duplicatetransient, Category=SkeletalMesh)
	TArray<FSkeletalMaterial> Materials;

	TArray<FSkeletalMaterialMinimalInfo> SkeletalMaterialsInfoCache;
	mutable FCriticalSection MaterialsInfoCriticalSection;
	UE_API void UpdateSkeletalMaterialsInfoCache(const TArray<FSkeletalMaterial>& InMaterials);
	UE_API const FString ExportSkeletalMaterialsInfo() const;
	
	static FName GetMaterialsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, Materials);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UE_API const TArray<FSkeletalMaterialMinimalInfo> GetCopyOfSkeletalMaterialsInfo() const;

	UE_API static const TArray<FSkeletalMaterialMinimalInfo> ImportSkeletalMaterialsInfo(const FString& InData);

	/** USkinnedAsset interface. */
	virtual TArray<FSkeletalMaterial>& GetMaterials() override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Materials);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return Materials;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	UFUNCTION(BlueprintGetter)
	virtual const TArray<FSkeletalMaterial>& GetMaterials() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Materials, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return Materials;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintSetter)
	UE_API void SetMaterials(const TArray<FSkeletalMaterial>& InMaterials);

	/**
	 * Builds the Nanite data of this mesh for deformers that move its vertices before skinning, such as ML Deformer and Deformer Graph.
	 * They reach Nanite vertices through the Nanite deformation atlas, which needs a UV channel that no two triangles of the mesh share:
	 * the build uses UV channel 0 when it is one and generates a channel otherwise. A mesh with morph targets is built this way for
	 * the triangles they move, whether or not this is set.
	 * Kept at runtime: the Nanite mesh only takes deformers other than its own morph targets when its data was built for them.
	 */
	UPROPERTY(EditAnywhere, Category = Mesh, meta = (DisplayName = "Support Nanite Deformation"))
	bool bSupportNaniteDeformation = false;

	/** Whether deformers can move any triangle of the Nanite mesh through the Nanite deformation atlas, and not only those morph targets move. */
	bool GetSupportNaniteDeformation() const
	{
		return bSupportNaniteDeformation;
	}

#if WITH_EDITORONLY_DATA
	/** List of bones that should be mirrored. */
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	UE_DEPRECATED(4.27, "Please do not access this member directly; Use UMirrorDataTable for mirroring support")
	UPROPERTY(EditAnywhere, editfixedsize, Category=Mirroring)
	TArray<struct FBoneMirrorInfo> SkelMirrorTable;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	/** Settings related to building Nanite data. */
	UPROPERTY(EditAnywhere, Category = Mesh)
	FMeshNaniteSettings NaniteSettings;
	/**
	 * Returns true if this skeletal mesh should have Nanite built for it.
	 */
	UE_API bool IsNaniteEnabled() const;

	const FMeshNaniteSettings& GetNaniteSettings() const
	{
		return NaniteSettings;
	}
	void SetNaniteSettings(const FMeshNaniteSettings& Settings)
	{
		NaniteSettings = Settings;
	}

	void NotifyNaniteSettingsChanged()
	{
		FProperty* ChangedProperty = FindFProperty<FProperty>(USkeletalMesh::StaticClass(), GET_MEMBER_NAME_CHECKED(USkeletalMesh, NaniteSettings));
		FPropertyChangedEvent Event(ChangedProperty);
		PostEditChangeProperty(Event);
	}

	/** Whether the Nanite build of this mesh carries the data of the Nanite deformation atlas: its UV channel and the UVs each cluster group covers. */
	UE_API bool BuildsNaniteDeformationData() const;

	/**
	 * Returns true if this skeletal mesh is a Nanite Assembly
	 */
	UE_API bool IsNaniteAssembly() const;

	/**
	 * Caches the meshes referenced by the Nanite Assembly data for the mesh to be used for build. Must
	 * be called on the game thread before any asynchronous building. You should only need to call this externally
	 * if caching render data manually (as opposed to using CacheDerivedData on the game thread or async mesh build).
	 */
	UE_API void RecacheNaniteAssemblyReferences(bool bWaitForAsyncCompile = true);
	
	/**
	 * Clears the cache of static meshes referenced by the Nanite Assembly data for this mesh. Must be called from the
	 * game thread.
	 */
	UE_API void ClearCachedNaniteAssemblyReferences();

	/**
	 * Returns whether or not Nanite Assembly reference meshes are adequately cached for build (always true for non-assemblies).
	 */
	UE_API bool HasCachedNaniteAssemblyReferences() const;

	/**
	 * Retrieves the cached array of static meshes referenced by the Nanite Assembly data.
	 * NOTE: This array is only meant to contain anything during static mesh build.
	 */
	UE_API const TArray<TObjectPtr<USkeletalMesh>>& GetCachedNaniteAssemblyReferences() const;

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	UE_API virtual int64 GetRequiredMemoryForCompile() const override;
	UE_API virtual TArray<USkinnedAsset*> GetSkinnedAssetDependencies() const override;
	UE_API virtual bool HasCompileDependencies() const override;
	UE_API virtual bool HasAnyDependenciesCompiling() const override;
private:
	void OnNaniteAssemblyReferenceCached(USkeletalMesh* Reference);
	void CacheClothDependencies();

	/** Cache of SkinnedAsset dependencies accessible during the async build. */
	TArray<TWeakObjectPtr<USkinnedAsset>> ClothDependencyCache;
#endif

private:

#if WITH_EDITOR
	FSimpleMulticastDelegate OnVertexAttributesArrayChanged;
#endif

#if WITH_EDITORONLY_DATA
	UPROPERTY(Transient)
	TArray<TObjectPtr<USkeletalMesh>> AssemblyReferenceCache;
#endif

public:
	UPROPERTY(EditAnywhere, Category = LODSettings, meta = (DisplayName = "Quality Level Minimum LOD"))
	FPerQualityLevelInt MinQualityLevelLOD;

	UFUNCTION(BlueprintCallable, Category = StaticMesh, Meta = (ToolTip = "Allow to override min lod quality levels on a skeletalMesh and it Default value (-1 value for Default dont override its value)."))
	void SetMinLODForQualityLevels(const TMap<EPerQualityLevels, int32>& QualityLevelMinimumLODs, int32 Default = -1)
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MinLod);
		MinQualityLevelLOD.PerQuality = QualityLevelProperty::ConvertQualityLevelData(QualityLevelMinimumLODs);
		MinQualityLevelLOD.Default = Default >=0 ? Default : MinQualityLevelLOD.Default;
#endif
	}

	UFUNCTION(BlueprintPure, Category = StaticMesh)
	void GetMinLODForQualityLevels(TMap<EPerQualityLevels, int32>& QualityLevelMinimumLODs, int32& Default) const
	{
#if WITH_EDITORONLY_DATA
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MinLod, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		QualityLevelMinimumLODs = QualityLevelProperty::ConvertQualityLevelData(MinQualityLevelLOD.PerQuality);
		Default = MinQualityLevelLOD.Default;
#endif
	}

	static FName GetQualityLevelMinLodMemberName()
	{
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, MinQualityLevelLOD);
	}

	const FPerQualityLevelInt& GetQualityLevelMinLod() const
	{
		return MinQualityLevelLOD;
	}

	void SetQualityLevelMinLod(FPerQualityLevelInt InMinLod)
	{
			MinQualityLevelLOD = MoveTemp(InMinLod);
	}

	/** Check the QualitLevel property is enabled for MinLod. USkinnedAsset interface. */
	UE_API virtual bool IsMinLodQualityLevelEnable() const override;

	/** USkinnedAsset interface */
	UE_API virtual int32 GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform) const override;
	UE_API virtual void SetSkinWeightProfilesData(int32 LODIndex, FSkinWeightProfilesData& SkinWeightProfilesData) override;	
	UE_API virtual FSkinWeightProfilesData* GetSkinWeightProfilesData(int32 LODIndex) override;

	static UE_API void OnLodStrippingQualityLevelChanged(IConsoleVariable* Variable);

	/*Choose either PerPlatform or PerQuality override. Note: Enable PerQuality override in the Project Settings/ General Settings/ UseSkeletalMeshMinLODPerQualityLevels*/
	UE_API virtual int32 GetMinLodIdx(bool bForceLowestLODIdx = false) const override;
	UE_API virtual int32 GetDefaultMinLod() const override;
	UE_API void SetMinLodIdx(int32 InMinLOD);

	/** Minimum LOD to render. Can be overridden per component as well as set here for all mesh instances here */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetMinLod() or USkeletalMesh::SetMinLod().")
	UPROPERTY(EditAnywhere, Category = LODSettings, meta = (DisplayName = "Minimum LOD"))
	FPerPlatformInt MinLod;

	static FName GetMinLodMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, MinLod);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual const FPerPlatformInt& GetMinLod() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MinLod, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MinLod;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetMinLod(FPerPlatformInt InMinLod)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MinLod);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MinLod = MoveTemp(InMinLod);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** when true all lods below minlod will still be cooked */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetDisableBelowMinLodStripping() or USkeletalMesh::SetDisableBelowMinLodStripping().")
	UPROPERTY(EditAnywhere, Category = LODSettings)
	FPerPlatformBool DisableBelowMinLodStripping;

	static FName GetDisableBelowMinLodStrippingMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, DisableBelowMinLodStripping);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual const FPerPlatformBool& GetDisableBelowMinLodStripping() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DisableBelowMinLodStripping, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return DisableBelowMinLodStripping;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetDisableBelowMinLodStripping(FPerPlatformBool InDisableBelowMinLodStripping)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DisableBelowMinLodStripping);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		DisableBelowMinLodStripping = MoveTemp(InDisableBelowMinLodStripping);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#if WITH_EDITORONLY_DATA
	/** Whether this skeletal mesh overrides default LOD streaming settings. */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetOverrideLODStreamingSettings() or USkeletalMesh::SetOverrideLODStreamingSettings().")
	UPROPERTY(EditAnywhere, Category=LODSettings)
	bool bOverrideLODStreamingSettings;
	static FName GetOverrideLODStreamingSettingsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, bOverrideLODStreamingSettings);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	bool GetOverrideLODStreamingSettings() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverrideLODStreamingSettings, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bOverrideLODStreamingSettings;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetOverrideLODStreamingSettings(bool bInOverrideLODStreamingSettings)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverrideLODStreamingSettings);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bOverrideLODStreamingSettings = bInOverrideLODStreamingSettings;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Whether we can stream the LODs of this mesh */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetSupportLODStreaming() or USkeletalMesh::SetSupportLODStreaming().")
	UPROPERTY(EditAnywhere, Category=LODSettings, meta=(DisplayName="Stream LODs", EditCondition="bOverrideLODStreamingSettings"))
	FPerPlatformBool bSupportLODStreaming;
	static FName GetSupportLODStreamingMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, bSupportLODStreaming);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FPerPlatformBool& GetSupportLODStreaming() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SupportLODStreaming, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bSupportLODStreaming;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetSupportLODStreaming(FPerPlatformBool bInSupportLODStreaming)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SupportLODStreaming);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bSupportLODStreaming = MoveTemp(bInSupportLODStreaming);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Maximum number of LODs that can be streamed */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetMaxNumStreamedLODs() or USkeletalMesh::SetMaxNumStreamedLODs().")
	UPROPERTY(EditAnywhere, Category=LODSettings, meta=(EditCondition="bOverrideLODStreamingSettings"))
	FPerPlatformInt MaxNumStreamedLODs;
	static FName GetMaxNumStreamedLODsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, MaxNumStreamedLODs);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FPerPlatformInt& GetMaxNumStreamedLODs() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MaxNumStreamedLODs, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MaxNumStreamedLODs;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetMaxNumStreamedLODs(FPerPlatformInt InMaxNumStreamedLODs)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MaxNumStreamedLODs);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MaxNumStreamedLODs = MoveTemp(InMaxNumStreamedLODs);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Maximum number of LODs below min LOD level that can be saved to optional pak (currently, need to be either 0 or > num of LODs below MinLod) */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetMaxNumOptionalLODs() or USkeletalMesh::SetMaxNumOptionalLODs().")
	UPROPERTY(EditAnywhere, Category=LODSettings, meta=(EditCondition="bOverrideLODStreamingSettings"))
	FPerPlatformInt MaxNumOptionalLODs;
	static FName GetMaxNumOptionalLODsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, MaxNumOptionalLODs);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FPerPlatformInt& GetMaxNumOptionalLODs() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MaxNumOptionalLODs, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MaxNumOptionalLODs;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetMaxNumOptionalLODs(FPerPlatformInt InMaxNumOptionalLODs)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MaxNumOptionalLODs);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MaxNumOptionalLODs = MoveTemp(InMaxNumOptionalLODs);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetLODSettings() or USkeletalMesh::SetLODSettings().")
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, BlueprintGetter = GetLODSettings, BlueprintSetter = SetLODSettings, Category = LODSettings)
	TObjectPtr<USkeletalMeshLODSettings> LODSettings;

	static FName GetLODSettingsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, LODSettings);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#endif // WITH_EDITORONLY_DATA

	USkeletalMeshLODSettings* GetLODSettings()
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::LODSettings);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
#if WITH_EDITORONLY_DATA
		return LODSettings;
#else
		const bool bCallOutsideOf_WithEditorOnlyData = false;
		ensure(bCallOutsideOf_WithEditorOnlyData);
		return nullptr;
#endif // WITH_EDITORONLY_DATA
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintGetter)
	const USkeletalMeshLODSettings* GetLODSettings() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::LODSettings, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
#if WITH_EDITORONLY_DATA
		return LODSettings;
#else
		const bool bCallOutsideOf_WithEditorOnlyData = false;
		ensure(bCallOutsideOf_WithEditorOnlyData);
		return nullptr;
#endif // WITH_EDITORONLY_DATA
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UFUNCTION(BlueprintSetter)
	UE_API void SetLODSettings(USkeletalMeshLODSettings* InLODSettings);

#if WITH_EDITOR
	/** Get whether this mesh should use LOD streaming for the given platform. Do not use bSupportLODStreaming directly. Call this method instead. USkinnedAsset Interface. */
	UE_API virtual bool GetEnableLODStreaming(const class ITargetPlatform* TargetPlatform) const override;

	/** Get the maximum number of LODs that can be streamed. Do not use MaxNumStreamedLODs directly. Call this method instead. USkinnedAsset Interface. */
	UE_API virtual int32 GetMaxNumStreamedLODs(const class ITargetPlatform* TargetPlatform) const override;

	/** Get the maximum number of optional LODs. Do not use MaxNumOptionalLODs directly. Call this method instead. USkinnedAsset Interface. */
	UE_API virtual int32 GetMaxNumOptionalLODs(const class ITargetPlatform* TargetPlatform) const override;

	/* Build a LOD model for the given render data. USkinnedAsset Interface. */
	UE_API virtual bool BuildLODModel(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, int32 LODIndex) override;
#endif

#if WITH_EDITORONLY_DATA
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetSkelMirrorAxis() or USkeletalMesh::SetSkelMirrorAxis().")
	UPROPERTY(EditAnywhere, Category=Mirroring)
	TEnumAsByte<EAxis::Type> SkelMirrorAxis;


	UE_DEPRECATED(4.27, "Please do not access this member directly; Use UMirrorDataTable for mirroring support")
	UPROPERTY(EditAnywhere, Category=Mirroring)
	TEnumAsByte<EAxis::Type> SkelMirrorFlipAxis;
#endif 

	/** If true, use 32 bit UVs. If false, use 16 bit UVs to save memory */
	UPROPERTY()
	uint8 bUseFullPrecisionUVs_DEPRECATED :1;

	/** If true, tangents will be stored at 16 bit vs 8 bit precision */
	UPROPERTY()
	uint8 bUseHighPrecisionTangentBasis_DEPRECATED : 1;

	UE_DEPRECATED(5.5, "This functionality has been removed. Use FSkeletalMeshLODInfo::bHasBeenSimplified instead.")
	static FName GetHasBeenSimplifiedMemberName()
	{
		return NAME_None;
	}

	UE_DEPRECATED(5.5, "This functionality has been removed. Use FSkeletalMeshLODInfo::bHasBeenSimplified instead.")
	bool GetHasBeenSimplified() const;

	UE_DEPRECATED(5.5, "This functionality has been removed. Use FSkeletalMeshLODInfo::bHasBeenSimplified instead.")
	static void SetHasBeenSimplified(bool bInHasBeenSimplified)
	{
	}

	/** Whether or not the mesh has vertex colors */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetHasVertexColors() or USkeletalMesh::SetHasVertexColors().")
	UPROPERTY()
	uint8 bHasVertexColors:1;

	static FName GetbHasVertexColorsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, bHasVertexColors);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Return whether the mesh has vertex colors. USkinnedAsset interface. */
	UFUNCTION(BlueprintPure, Category = Mesh, meta = (DisplayName = "Has Vertex Colors", ScriptName = "HasVertexColors", Keywords = "vertex color"))
	virtual bool GetHasVertexColors() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::HasVertexColors, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bHasVertexColors != 0;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetHasVertexColors(bool InbHasVertexColors)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::HasVertexColors);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bHasVertexColors = InbHasVertexColors;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	//caching optimization to avoid recalculating in non-editor builds
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::HasActiveClothingAssets() or USkeletalMesh::SetHasActiveClothingAssets().")
	uint8 bHasActiveClothingAssets : 1;

	static FName GetHasActiveClothingAssetsMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, bHasActiveClothingAssets);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetHasActiveClothingAssets(const bool InbHasActiveClothingAssets)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::HasActiveClothingAssets);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bHasActiveClothingAssets = InbHasActiveClothingAssets;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#if WITH_EDITORONLY_DATA
	/** The guid to compute the ddc key, it must be dirty when we change the vertex color. */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetVertexColorGuid() or USkeletalMesh::SetVertexColorGuid().")
	UPROPERTY()
	FGuid VertexColorGuid;

	static FName GetVertexColorGuidMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, VertexColorGuid);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	
	FGuid GetVertexColorGuid() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::VertexColorGuid, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return VertexColorGuid;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetVertexColorGuid(FGuid InVertexColorGuid)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::VertexColorGuid);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		VertexColorGuid = InVertexColorGuid;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	static UE_API FText GetSourceFileLabelFromIndex(int32 SourceFileIndex);

	/** Path to the resource used to construct this skeletal mesh */
	UPROPERTY()
	FString SourceFilePath_DEPRECATED;

	/** Date/Time-stamp of the file from the last import */
	UPROPERTY()
	FString SourceFileTimestamp_DEPRECATED;

	/** Should we use a custom camera transform when viewing this mesh in the tools */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetHasCustomDefaultEditorCamera() or USkeletalMesh::SetHasCustomDefaultEditorCamera().")
	UPROPERTY()
	bool bHasCustomDefaultEditorCamera;

	static FName GetHasCustomDefaultEditorCameraMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, bHasCustomDefaultEditorCamera);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	bool GetHasCustomDefaultEditorCamera() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::HasCustomDefaultEditorCamera, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bHasCustomDefaultEditorCamera;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetHasCustomDefaultEditorCamera(bool bInHasCustomDefaultEditorCamera)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::HasCustomDefaultEditorCamera);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bHasCustomDefaultEditorCamera = bInHasCustomDefaultEditorCamera;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Default camera location */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetDefaultEditorCameraLocation() or USkeletalMesh::SetDefaultEditorCameraLocation().")
	UPROPERTY()
	FVector DefaultEditorCameraLocation;

	static FName GetDefaultEditorCameraLocationMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, DefaultEditorCameraLocation);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FVector& GetDefaultEditorCameraLocation() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraLocation, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return DefaultEditorCameraLocation;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetDefaultEditorCameraLocation(FVector InDefaultEditorCameraLocation)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraLocation);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		DefaultEditorCameraLocation = InDefaultEditorCameraLocation;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Default camera rotation */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetDefaultEditorCameraRotation() or USkeletalMesh::SetDefaultEditorCameraRotation().")
	UPROPERTY()
	FRotator DefaultEditorCameraRotation;

	static FName GetDefaultEditorCameraRotationMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, DefaultEditorCameraRotation);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FRotator& GetDefaultEditorCameraRotation() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraRotation, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return DefaultEditorCameraRotation;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetDefaultEditorCameraRotation(FRotator InDefaultEditorCameraRotation)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraRotation);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		DefaultEditorCameraRotation = InDefaultEditorCameraRotation;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Default camera look at */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetDefaultEditorCameraLookAt() or USkeletalMesh::SetDefaultEditorCameraLookAt().")
	UPROPERTY()
	FVector DefaultEditorCameraLookAt;

	static FName GetDefaultEditorCameraLookAtMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, DefaultEditorCameraLookAt);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FVector& GetDefaultEditorCameraLookAt() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraLookAt, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return DefaultEditorCameraLookAt;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetDefaultEditorCameraLookAt(FVector InDefaultEditorCameraLookAt)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraLookAt);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		DefaultEditorCameraLookAt = InDefaultEditorCameraLookAt;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Default camera ortho zoom */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetDefaultEditorCameraOrthoZoom() or USkeletalMesh::SetDefaultEditorCameraOrthoZoom().")
	UPROPERTY()
	float DefaultEditorCameraOrthoZoom;

	static FName GetDefaultEditorCameraOrthoZoomMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, DefaultEditorCameraOrthoZoom);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	float GetDefaultEditorCameraOrthoZoom() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraOrthoZoom, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return DefaultEditorCameraOrthoZoom;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetDefaultEditorCameraOrthoZoom(float InDefaultEditorCameraOrthoZoom)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::DefaultEditorCameraOrthoZoom);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		DefaultEditorCameraOrthoZoom = InDefaultEditorCameraOrthoZoom;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 * If true on post load we need to calculate resolution independent Display Factors from the
	 * loaded LOD screen sizes.
	 */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetRequiresLODScreenSizeConversion() or USkeletalMesh::SetRequiresLODScreenSizeConversion().")
	uint32 bRequiresLODScreenSizeConversion : 1;

	bool GetRequiresLODScreenSizeConversion() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RequiresLODScreenSizeConversion, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bRequiresLODScreenSizeConversion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetRequiresLODScreenSizeConversion(bool bInRequiresLODScreenSizeConversion)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RequiresLODScreenSizeConversion);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bRequiresLODScreenSizeConversion = bInRequiresLODScreenSizeConversion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 * If true on post load we need to calculate resolution independent LOD hysteresis from the
	 * loaded LOD hysteresis.
	 */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetRequiresLODHysteresisConversion() or USkeletalMesh::SetRequiresLODHysteresisConversion().")
	uint32 bRequiresLODHysteresisConversion : 1;

	bool GetRequiresLODHysteresisConversion() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RequiresLODHysteresisConversion, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bRequiresLODHysteresisConversion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetRequiresLODHysteresisConversion(bool bInRequiresLODHysteresisConversion)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RequiresLODHysteresisConversion);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bRequiresLODHysteresisConversion = bInRequiresLODHysteresisConversion;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#endif // WITH_EDITORONLY_DATA

	/**
	 * If true, a ray tracing acceleration structure will be built for this mesh and it may be used in ray tracing effects
	 */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = RayTracing)
	uint8 bSupportRayTracing : 1;

	/** USkinnedAsset interface. */
	virtual bool GetSupportRayTracing() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::bSupportRayTracing, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return bSupportRayTracing;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetSupportRayTracing(bool InSupportRayTracing)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::bSupportRayTracing);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		bSupportRayTracing = InSupportRayTracing;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 * LOD bias for ray tracing. When non-zero, a different LOD level other than the predicted LOD level will be used for ray tracing. Advanced features like morph targets and cloth simulation may not work properly.
	 */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = RayTracing)
	int32 RayTracingMinLOD;

	/** USkinnedAsset interface. */
	virtual int32 GetRayTracingMinLOD() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RayTracingMinLOD, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return RayTracingMinLOD;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetRayTracingMinLOD(int32 InRayTracingMinLOD)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RayTracingMinLOD);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		RayTracingMinLOD = InRayTracingMinLOD;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 * Set the strategy used for storing the additional cloth deformer mappings depending on the desired use of Raytracing LOD bias.
	 * This parameter is only used in relation to raytracing of the cloth sections.
	 */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = RayTracing)
	EClothLODBiasMode ClothLODBiasMode;

	EClothLODBiasMode GetClothLODBiasMode() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ClothLODBiasMode, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return ClothLODBiasMode;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetClothLODBiasMode(EClothLODBiasMode InClothLODBiasMode)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ClothLODBiasMode);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ClothLODBiasMode = InClothLODBiasMode;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/**
	 *	Returns the list of all morph targets of this skeletal mesh
	 *  @return	The list of morph targets
	 */
	UFUNCTION(BlueprintPure, Category = Mesh, meta = (DisplayName = "Get All Morph Target Names", ScriptName = "GetAllMorphTargetNames", Keywords = "morph shape"))
	UE_API TArray<FString> K2_GetAllMorphTargetNames() const;

	/** USkinnedAsset interface. */
	UE_API virtual TConstArrayView<FName> GetMorphTargetNames() const override;
	UE_API virtual int32 GetNumMorphTargets() const override;
	UE_API virtual int32 FindMorphTargetIndex(FName MorphTargetName) const override;

	/** Replaces the ordered morph target name list and rebuilds the name-to-index lookup table. */
	UE_API void SetMorphTargetNames(TConstArrayView<FName> InMorphTargetNames);

	/** A fence which is used to keep track of the rendering thread releasing the static mesh resources. */
	FRenderCommandFence ReleaseResourcesFence;

	/** New Reference skeleton type **/
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetRefSkeleton() or USkeletalMesh::SetRefSkeleton().")
	FReferenceSkeleton RefSkeleton;

	static FName GetRefSkeletonMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, RefSkeleton);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual FReferenceSkeleton& GetRefSkeleton() override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefSkeleton);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return RefSkeleton;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual const FReferenceSkeleton& GetRefSkeleton() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefSkeleton, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return RefSkeleton;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	UE_API void SetRefSkeleton(const FReferenceSkeleton& InRefSkeleton);

	/** Map of morph target name to index into USkeletalMesh::MorphTargets**/
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetMorphTargetIndexMap() or USkeletalMesh::SetMorphTargetIndexMap().")
	TMap<FName, int32> MorphTargetIndexMap;

	static FName GetMorphTargetIndexMapMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, MorphTargetIndexMap);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	TMap<FName, int32>& GetMorphTargetIndexMap()
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetIndexMap);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MorphTargetIndexMap;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const TMap<FName, int32>& GetMorphTargetIndexMap() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetIndexMap, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return MorphTargetIndexMap;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetMorphTargetIndexMap(const TMap<FName, int32>& InMorphTargetIndexMap)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetIndexMap);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		MorphTargetIndexMap = InMorphTargetIndexMap;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Reference skeleton precomputed bases. */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetRefBasesInvMatrix() or USkeletalMesh::SetRefBasesInvMatrix().")
	TArray<FMatrix44f> RefBasesInvMatrix;

	static FName GetRefBasesInvMatrixMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, RefBasesInvMatrix);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual TArray<FMatrix44f>& GetRefBasesInvMatrix() override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefBasesInvMatrix);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
			return RefBasesInvMatrix;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** USkinnedAsset interface. */
	virtual const TArray<FMatrix44f>& GetRefBasesInvMatrix() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefBasesInvMatrix, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return RefBasesInvMatrix;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetRefBasesInvMatrix(const TArray<FMatrix44f>& InRefBasesInvMatrix)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefBasesInvMatrix);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		RefBasesInvMatrix = InRefBasesInvMatrix;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

#if WITH_EDITORONLY_DATA

	/** Height offset for the floor mesh in the editor */
	UE_DEPRECATED(4.27, "Please do not access this member directly; use USkeletalMesh::GetFloorOffset() or USkeletalMesh::SetFloorOffset().")
	UPROPERTY()
	float FloorOffset;

	static FName GetFloorOffsetMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, FloorOffset);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	float GetFloorOffset() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::FloorOffset, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return FloorOffset;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetFloorOffset(float InFloorOffset)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::FloorOffset);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		FloorOffset = InFloorOffset;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	// The visual size of the bones in the viewport (saved between sessions). This is set from the viewport Character>Bones menu
	UE_DEPRECATED(5.7, "Please do not access this member directly, it will become private soon; use USkeletalMesh::GetBoneDrawSize() or USkeletalMesh::SetBoneDrawSize().")
	UPROPERTY()
	float BoneDrawSize = 1.0f;

	float GetBoneDrawSize() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return BoneDrawSize;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	void SetBoneDrawSize(float Size)
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		BoneDrawSize = Size;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
#endif

#if WITH_EDITOR
	/*
	* Handle some common preparation steps between async post load and async build. USkinnedAsset interface.
	*/
	UE_API virtual void PrepareForAsyncCompilation() override;

	/** Returns false if there is currently an async task running. USkinnedAsset interface. */
	UE_API virtual bool IsAsyncTaskComplete() const override;

#endif // WITH_EDITOR

	/* Get whether or not any bound clothing assets exist for this mesh **/
	UE_API bool HasActiveClothingAssets() const;

	/* Get whether or not any bound clothing assets exist for this mesh's given LOD**/
	UE_API bool HasActiveClothingAssetsForLOD(int32 LODIndex) const;

	/* Compute whether or not any bound clothing assets exist for this mesh **/
	UE_API bool ComputeActiveClothingAssets() const;

	static FName GetSamplingInfoMemberName()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return GET_MEMBER_NAME_CHECKED(USkeletalMesh, SamplingInfo);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const FSkeletalMeshSamplingInfo& GetSamplingInfo() const 
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SamplingInfo, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return SamplingInfo;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

private:
	FSkeletalMeshSamplingInfo& GetSamplingInfoInternal()
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SamplingInfo);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return SamplingInfo;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

public:
#if WITH_EDITOR
	void SetSamplingInfo(const FSkeletalMeshSamplingInfo& InSamplingInfo)
	{ 
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SamplingInfo);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		SamplingInfo = InSamplingInfo;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	
	const FOnPreMeshChange& GetOnPreMeshChange() const { return OnPreMeshChange; }
	FOnPreMeshChange& GetOnPreMeshChange() { return OnPreMeshChange; }
	const FOnMeshChanged& GetOnMeshChanged() const { return OnMeshChanged; }
	FOnMeshChanged& GetOnMeshChanged() { return OnMeshChanged; }
#endif

	/** 
	True if this mesh LOD needs to keep it's data on CPU. USkinnedAsset interface.
	*/
	UE_API virtual bool NeedCPUData(int32 LODIndex)const override;

protected:

	/** Defines if and how to generate a set of precomputed data allowing targeted and fast sampling of this mesh on the CPU. */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = "Sampling", meta=(ShowOnlyInnerProperties))
	FSkeletalMeshSamplingInfo SamplingInfo;

	/** Array of user data stored with the asset */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Instanced, Category=SkeletalMesh)
	TArray<TObjectPtr<UAssetUserData>> AssetUserData;

#if WITH_EDITORONLY_DATA
	/** Array of user data stored with the asset */
	UE_DEPRECATED(5.7, "EditorOnly data will become private in the future. Use the GetAssetUserDataEditorOnly() accessor instead.")
	UPROPERTY(EditAnywhere, AdvancedDisplay, Instanced, Category=SkeletalMesh)
	TArray<TObjectPtr<UAssetUserData>> AssetUserDataEditorOnly;

	TArray<TObjectPtr<UAssetUserData>>& GetAssetUserDataEditorOnly()
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return AssetUserDataEditorOnly;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	const TArray<TObjectPtr<UAssetUserData>>& GetAssetUserDataEditorOnly() const
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return AssetUserDataEditorOnly;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
#endif
#if WITH_EDITOR
	FOnPreMeshChange OnPreMeshChange;
	FOnMeshChanged OnMeshChanged;
#endif


	friend struct FSkeletalMeshUpdateContext;
	friend class FSkeletalMeshUpdate;
	friend struct FSkeletalMeshBuildData;
	friend struct FSkeletalMeshEngineData;

private:
	/** Cached matrices from GetComposedRefPoseMatrix */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	TArray<FMatrix> CachedComposedRefPoseMatrices;

	TArray<FMatrix>& GetCachedComposedRefPoseMatrices() 
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::CachedComposedRefPoseMatrices);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return CachedComposedRefPoseMatrices;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	const TArray<FMatrix>& GetCachedComposedRefPoseMatrices() const
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::CachedComposedRefPoseMatrices, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return CachedComposedRefPoseMatrices;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

public:
	/**
	* Initialize the mesh's render resources.
	*/
	UE_API void InitResources();

	/**
	* Releases the mesh's render resources.
	*/
	UE_API void ReleaseResources();

	/**
	* Flush current render state
	*/
	UE_API void FlushRenderState();

	/** Release CPU access version of buffer */
	UE_API void ReleaseCPUResources();

	/** Allocate a new FSkeletalMeshRenderData and assign to SkeletalMeshRenderData member.  */
	UE_API void AllocateResourceForRendering();

	/**
	 * Returns the UV channel data for a given material index. Used by the texture streamer.
	 * This data applies to all lod-section using the same material. USkinnedAsset interface.
	 *
	 * @param MaterialIndex		the material index for which to get the data for.
	 * @return the data, or null if none exists.
	 */
	UE_API virtual const FMeshUVChannelInfo* GetUVChannelData(int32 MaterialIndex) const override;

	//~ Begin UObject Interface.
#if WITH_EDITOR
private:
	int32 PostEditChangeStackCounter;

	//When loading a legacy asset (saved before the skeletalmesh build refactor), we need to create the user sections data.
	//This function should be call only in the PostLoad
	void CreateUserSectionsDataForLegacyAssets();


	/*
	 * This function will enforce the user section data is coherent with the sections.
	 */
	void PostLoadValidateUserSectionData();

	/*
	 * This function will ensure we have valid tangent in all LODs. If we found an invalid tangent axis, we will try to set it with the cross product of the two other axis.
	 * If the two other axes are also bad, it will simply apply the triangle normals, which will facet the mesh.
	 * It will validate tangents only for assets that do not have source build data. (This means assets imported before the build refactor that was done in UE 4.24.)
	 * @note - If it finds a bad normal, it will LOG a warning to let the user know they have to re-import their mesh.
	 */
	void PostLoadVerifyAndFixBadTangent();


	/** After all loading is done and fixups completed, attempt to recover any LOD models into source model slots that
	 *  are still empty.
	 */
	void PostLoadRecoverConvertLODModelsToMeshDescription();

	/** 
	 *  Check if Quality and Platform MinLOD settings are valid 
	 */
	void CheckForValidMinLODs(FPerQualityLevelInt& QualityLocalMinLOD, FPerPlatformInt& LocalMinLOD, int32& OutMinAvailableLOD, TArray<TPair<int32, FName>>& OutInvalidMinLODs) const;

	//We want to avoid calling post edit change multiple time during import and build process.

	/*
	 * This function will increment the PostEditChange stack counter.
	 * It will return the stack counter value. (the value should be >= 1)
	 */
	UE_API int32 StackPostEditChange();
	
	/*
	 * This function will decrement the stack counter.
	 * It will return the stack counter value. (the value should be >= 0)
	 */
	UE_API int32 UnStackPostEditChange();

	friend class FScopedSkeletalMeshPostEditChange;
public:
	/**
	* If derive data cache key do not match, regenerate derived data and re-create any render state based on that.
	*/
	UE_API void Build();

	/**
	* Lock the skeletalmesh properties until the caller trigger the Event parameter.
	* The returned Event memory is all handle by the LockPropertiesUntil function, do not  return the event to the pool
	* 
	* @Return - Return the Event caller must trigger to unlock the skeletal mesh properties
	*/
	UE_API FEvent* LockPropertiesUntil();

	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;

private:	
	bool bTransacting = false;
public:
	bool IsTransacting() const;
	
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;

	UE_API virtual void PreEditUndo() override;
	UE_API virtual void PostEditUndo() override;
	UE_API virtual void GetAssetRegistryTagMetadata(TMap<FName, FAssetRegistryTagMetadata>& OutMetadata) const override;

	UE_API virtual EDataValidationResult IsDataValid(class FDataValidationContext& Context) const override;

#endif // WITH_EDITOR
	UE_API virtual void BeginDestroy() override;
	UE_API virtual bool IsReadyForFinishDestroy() override;
	UE_API virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	UE_API virtual void Serialize(FArchive& Ar) override;
#if WITH_EDITORONLY_DATA
	static UE_API void DeclareCustomVersions(FArchive& Ar, const UClass* SpecificSubclass);
#endif
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void PostLoad() override;
#if WITH_EDITORONLY_DATA
	UE_API static void AppendToClassSchema(FAppendToClassSchemaContext& Context);
	UE_API static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
#endif
#if WITH_EDITOR
	UE_API virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override;
#endif

	UE_API virtual bool IsPostLoadThreadSafe() const override;
	UE_API virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	UE_API virtual FString GetDesc() override;
	UE_API virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	UE_API virtual void GetPreloadDependencies(TArray<UObject*>& OutDeps) override;
	//~ End UObject Interface.

	//~ Begin UStreamableRenderAsset Interface.
	UE_API virtual int32 CalcCumulativeLODSize(int32 NumLODs) const override;
	UE_API virtual FIoFilenameHash GetMipIoFilenameHash(const int32 MipIndex) const override;
	UE_API virtual bool DoesMipDataExist(const int32 MipIndex) const override;
	UE_API virtual bool StreamOut(int32 NewMipCount) override;
	UE_API virtual bool StreamIn(int32 NewMipCount, bool bHighPrio) override;
	UE_API virtual bool HasPendingRenderResourceInitialization() const override;
	virtual EStreamableRenderAssetType GetRenderAssetType() const final override { return EStreamableRenderAssetType::SkeletalMesh; }
	//~ End UStreamableRenderAsset Interface.

	/**
	* Cancels any pending static mesh streaming actions if possible.
	* Returns when no more async loading requests are in flight.
	*/
	static UE_API void CancelAllPendingStreamingActions();


	/** Setup-only routines - not concerned with the instance. */

	UE_API void CalculateInvRefMatrices();

#if WITH_EDITORONLY_DATA
	// Asset registry information for morph target names
	UE_API static const FName MorphNamesTag;
	UE_API static const FString MorphNamesTagDelimiter;

	// Asset registry information for scalar material param names
	UE_API static const FName MaterialParamNamesTag;
	UE_API static const FString MaterialParamNamesTagDelimiter;
#endif

#if WITH_EDITOR
	/** Calculate the required bones for a Skeletal Mesh LOD, including possible extra influences */
	static UE_API void CalculateRequiredBones(FSkeletalMeshLODModel& LODModel, const struct FReferenceSkeleton& RefSkeleton, const TMap<FBoneIndexType, FBoneIndexType> * BonesToRemove);
#endif // WITH_EDITOR

	// @todo document
	UE_API FMatrix GetRefPoseMatrix( int32 BoneIndex ) const;

	/** 
	 * Get the component orientation of a bone or socket. Transforms by parent bones.
	 * USkinnedAsset interface.
	 */
	UE_API virtual FMatrix GetComposedRefPoseMatrix( FName InBoneName ) const override;
	UE_API virtual FMatrix GetComposedRefPoseMatrix( int32 InBoneIndex ) const override;

#if WITH_EDITOR
	/**
	* Makes sure all attached objects are valid and removes any that aren't.
	*
	* @return		NumberOfBrokenAssets
	*/
	UE_API int32 ValidatePreviewAttachedObjects();

#endif // #if WITH_EDITOR

	/**
	* Verify SkeletalMeshLOD is set up correctly	
	*/
	UE_DEPRECATED(5.5, "Use GetLODInfo()->ScreenSize to manually verify a LOD's screen size settings.")
	UE_API void DebugVerifySkeletalMeshLOD();

	/* Initialize morph targets and rebuild the render data */
	UE_API void InitMorphTargetsAndRebuildRenderData();

	UE_API void UnregisterAllMorphTarget();

	/** Initialize MorphSets look up table : MorphTargetIndexMap */
	UE_API void InitMorphTargets(bool bInKeepEmptyMorphTargets = false);

	/** 
	 * Checks whether the provided section is using APEX cloth. if bCheckCorrespondingSections is true
	 * disabled sections will defer to correspond sections to see if they use cloth (non-cloth sections
	 * are disabled and another section added when cloth is enabled, using this flag allows for a check
	 * on the original section to succeed)
	 * @param InSectionIndex Index to check
	 * @param bCheckCorrespondingSections Whether to check corresponding sections for disabled sections
	 */
	UFUNCTION(BlueprintCallable, Category="Clothing Simulation")
	UE_API bool IsSectionUsingCloth(int32 InSectionIndex, bool bCheckCorrespondingSections = true) const;

	
#if WITH_EDITORONLY_DATA
	/** Convert legacy screen size (based on fixed resolution) into screen size (diameter in screen units) */
	UE_API void ConvertLegacyLODScreenSize();
#endif
	

	//~ Begin IInterface_AssetUserData Interface
	UE_API virtual void AddAssetUserData(UAssetUserData* InUserData) override;
	UE_API virtual void RemoveUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass) override;
	UE_API virtual UAssetUserData* GetAssetUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass) override;
	UE_API virtual const TArray<UAssetUserData*>* GetAssetUserDataArray() const override;
	//~ End IInterface_AssetUserData Interface

#if WITH_EDITOR
private:	
	/** Called after derived mesh data is cached */
	FOnPostMeshCache PostMeshCached;
public:
	/** Get multicast delegate broadcast post to mesh data caching */
	FOnPostMeshCache& OnPostMeshCached() { return PostMeshCached; }

	/**
	* Force the creation of a new GUID use to build the derive data cache key.
	* Next time a build happen the whole skeletal mesh will be rebuild.
	* Use this when you change stuff not in the skeletal mesh ddc key, like the geometry (import, re-import)
	* Every big data should not be in the ddc key and should use this function, because its slow to create a key with big data.
	*/
	UE_API void InvalidateDeriveDataCacheGUID();

	/** Generate the derived data key for the given platform. USkinnedAsset interface. */
	UE_API virtual FString BuildDerivedDataKey(const ITargetPlatform* TargetPlatform) override;

	/**
	 * Overload that pins the direct-conversion override CVar value captured at build start so async builds
	 * cannot mismatch the DDC key and serialized payload if the CVar changes mid-build.
	 */
	UE_API FString BuildDerivedDataKey(const ITargetPlatform* TargetPlatform, int32 DirectConversionOverride);

	/** Returns the current value of r.SkeletalMesh.DirectConversionOverride for pinning across an async build. */
	static UE_API int32 GetDirectConversionOverride();

	/** Generate the derived data key used to fetch derived data */
	UE_API FString GetDerivedDataKey();

	/** Get a skeletal mesh render data for requested platform. */
	UE_API static void GetPlatformSkeletalMeshRenderData(const ITargetPlatform* Platform, FScopedSkeletalMeshRenderData& Out);
#endif 

private:

#if WITH_EDITOR
	/** Generate SkeletalMeshRenderData from ImportedModel */
	UE_API void CacheDerivedData(FSkinnedAssetCompilationContext* ContextPtr);
	
	/**
	 * Caches derived renderable for cooked platforms currently active.
	 */
	UE_API void PrepareDerivedDataForActiveTargetPlatforms();

	/**
	 * Initial step for the building process - Can't be done in parallel. USkinnedAsset Interface.
	 */
	UE_API virtual void BeginBuildInternal(FSkinnedAssetBuildContext& Context) override;

	/**
	 * Thread-safe part. USkinnedAsset Interface.
	 */
	UE_API virtual void ExecuteBuildInternal(FSkinnedAssetBuildContext& Context) override;

	/**
	 * Complete the building process - Can't be done in parallel. USkinnedAsset Interface.
	 */
	UE_API virtual void FinishBuildInternal(FSkinnedAssetBuildContext& Context) override;

	/**
	 * Copy build/load context result data to the skeletalmesh member on the game thread - Can't be done in parallel.
	 */
	UE_API void ApplyFinishBuildInternalData(FSkinnedAssetCompilationContext* ContextPtr);



	/**
	 * Initial step for the building process - Can't be done in parallel. USkinnedAsset Interface.
	 */
	UE_API virtual void BeginAsyncTaskInternal(FSkinnedAsyncTaskContext& Context) override;

	/**
	 * Thread-safe part. USkinnedAsset Interface.
	 */
	UE_API virtual void ExecuteAsyncTaskInternal(FSkinnedAsyncTaskContext& Context) override;

	/**
	 * Complete the building process - Can't be done in parallel. USkinnedAsset Interface.
	 */
	UE_API virtual void FinishAsyncTaskInternal(FSkinnedAsyncTaskContext& Context) override;

#endif

	/**
	* Create a new GUID for the source Model data, regenerate derived data and re-create any render state based on that.
	*/
	UE_API void InvalidateRenderData();

#if WITH_EDITORONLY_DATA
	/**
	* In older data, the bEnableShadowCasting flag was stored in LODInfo
	* so it needs moving over to materials
	*/
	UE_API void MoveDeprecatedShadowFlagToMaterials();

	/*
	* Ask the reference skeleton to rebuild the NameToIndexMap array. This is use to load old package before this array was created.
	*/
	UE_API void RebuildRefSkeletonNameToIndexMap();

	/*
	* In version prior to FEditorObjectVersion::RefactorMeshEditorMaterials
	* The material slot is containing the "Cast Shadow" and the "Recompute Tangent" flag
	* We move those flag to sections to allow artist to control those flag at section level
	* since its a section flag.
	*/
	UE_API void MoveMaterialFlagsToSections();

#endif // WITH_EDITORONLY_DATA

	/**
	* Test whether all the flags in an array are identical (could be moved to Array.h?)
	*/
	UE_API bool AreAllFlagsIdentical( const TArray<bool>& BoolArray ) const;

	/**
	 * Wait for the asset to finish compilation to protect internal skinned asset data from race conditions during async build.
	 * This should be called before accessing all async accessible properties.
	 */
	UE_API void WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType = ESkinnedAssetAsyncPropertyLockType::ReadWrite) const;

	/** Convert async property from enum value to string. USkinnedAsset interface. */
	UE_API virtual FString GetAsyncPropertyName(uint64 Property) const override;

public:
	/*
	 * Add New LOD info entry to LODInfo array
	 * 
	 * This adds one entry with correct setting
	 * If it's using LODSettings, it will copy from that setting
	 * If not, it will auto calculate based on what is previous LOD setting
	 *
	 */
	UE_API FSkeletalMeshLODInfo& AddLODInfo();
	/*
	 * Add New LOD info entry with entry
	 * 
	 * This is used by  import code, where they want to override this
	 *
	 * @param NewLODInfo : new LOD info to be added
	 */
	UE_API int32 AddLODInfo(const FSkeletalMeshLODInfo& NewLODInfo);
	
	/* 
	 * Remove LOD info of given index
	 */
	UE_DEPRECATED(5.7, "Use RemoveSourceModel() instead.")
	UE_API void RemoveLODInfo(int32 Index);
	
	/*
	 * Reset whole entry
	 */
	UE_DEPRECATED(5.7, "Use SetNumSourceModels(0) instead.")
	UE_API void ResetLODInfo();

	/*
	 * Returns whole array of LODInfo non-const. USkinnedAsset interface.
	 */
	UE_DEPRECATED_OVERRIDE(5.5, "Use GetLODInfo and GetLODNum instead.")
	UE_API virtual TArray<FSkeletalMeshLODInfo>& GetLODInfoArray() override;

	/*
	 * Returns whole array of LODInfo const. USkinnedAsset interface.
	 */
	UE_DEPRECATED_OVERRIDE(5.5, "Use GetLODInfo and GetLODNum instead.")
	UE_API virtual const TArray<FSkeletalMeshLODInfo>& GetLODInfoArray() const override;

	/* 
	 * Get LODInfo of the given index non-const. USkinnedAsset interface.
	 */
	UE_API virtual FSkeletalMeshLODInfo* GetLODInfo(int32 Index) override;
	
	/* 
	 * Get LODInfo of the given index const. USkinnedAsset interface.
	 */	
	UE_API virtual const FSkeletalMeshLODInfo* GetLODInfo(int32 Index) const override;

private:

	/** Update the given LOD based on a previous LOD, setting it to auto-generated based on the
	 *  first non-autogenerated LOD, with 50% reduction in triangle count per-LOD.
	 */
	void CopyAutogeneratedLODInfoFromPreviousLOD(int32 InLODIndex);
public:
	
#if WITH_EDITOR
	UE_API FSimpleMulticastDelegate& GetOnVertexAttributesArrayChanged();
#endif
	
	/**
	 *	Get BakePose for the given LOD
	 */
	UE_API const UAnimSequence* GetBakePose(int32 LODIndex) const;

	/* 
	 * Get Default LOD Setting of this mesh
	 */
	UE_API const USkeletalMeshLODSettings* GetDefaultLODSetting() const; 

	/* 
	 * Return true if given index's LOD is valid. USkinnedAsset interface.
	 */
	UE_API virtual bool IsValidLODIndex(int32 Index) const override;

	/* 
	 * Returns total number of LOD. USkinnedAsset interface.
	 */
	UE_API virtual int32 GetLODNum() const override;

	/** Returns the number of vertices of the Nanite representation of this mesh. */
	UE_API int32 GetNumNaniteVertices() const;

	/** Returns the number of triangles of the Nanite representation of this mesh. */
	UE_API int32 GetNumNaniteTriangles() const;

	/** USkinnedAsset interface. */
	UE_API virtual bool IsMaterialUsed(int32 MaterialIndex) const override;

	const TArray<FSkinWeightProfileInfo>& GetSkinWeightProfiles() const 
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkinWeightProfiles, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return SkinWeightProfiles; 
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	TArray<FSkinWeightProfileInfo>& GetSkinWeightProfiles() 
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkinWeightProfiles); 
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return SkinWeightProfiles; 
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	UE_API void AddSkinWeightProfile(const FSkinWeightProfileInfo& Profile);

	int32 GetNumSkinWeightProfiles() const 
	{ 
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkinWeightProfiles, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return SkinWeightProfiles.Num(); 
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Releases all allocated Skin Weight Profile resources; components using them drop their references first and request their active profiles again afterwards */
	UE_API void ReleaseSkinWeightProfileResources();

	/**
	 *	Returns the list of the names of all the skin weight profile on this skeletal mesh
	 *  @return	The list of skin weight profiles.
	 */
	UFUNCTION(BlueprintPure, Category = Mesh, meta = (DisplayName = "Get All Skin Weight Profile Names", ScriptName = "GetAllSkinWeightProfileNames", Keywords = "skin weight profile"))
	UE_API TArray<FString> K2_GetAllSkinWeightProfileNames() const;

protected:
	/** Set of skin weight profiles associated with this mesh */
	UE_DEPRECATED(5.0, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, Category = SkinWeights, EditFixedSize, Meta=(NoResetToDefault))
	TArray<FSkinWeightProfileInfo> SkinWeightProfiles;

	/** Default translucent material to blend on top of this mesh. Mesh will be rendered twice - once with a base material and once with overlay material */
	UE_DEPRECATED(5.3, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Rendering)
	TObjectPtr<UMaterialInterface> OverlayMaterial;

	/** Default max draw distance for overlay material. A distance of 0 indicates that overlay will be culled using primitive max distance. */
	UE_DEPRECATED(5.3, "This must be protected for async build, always use the accessors even internally.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Rendering)
	float OverlayMaterialMaxDrawDistance;

	/**
	 * Axis that the skeletal mesh is facing. Default is the Y axis.
	 * The facing axis represents the MeshDescription's orientation and is set on import.
	 * Therefore, if this property is modified elsewhere, the associated MeshDescription should be appropriately modified to reflect the new orientation.
	 */
	UPROPERTY(VisibleAnywhere, Category = Mesh, BlueprintGetter = GetForwardAxis)
	TEnumAsByte<EAxis::Type> ForwardAxis = EAxis::Y;

public:
	/** True if this mesh LOD builds the half edge buffer. USkinnedAsset interface.	*/
	UE_API virtual bool HasHalfEdgeBuffer(int32 LODIndex)const override;
	
	/** Get the default overlay material used by this mesh */
	UFUNCTION(BlueprintCallable, Category="Rendering|Material")
	virtual class UMaterialInterface* GetOverlayMaterial() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverlayMaterial, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return OverlayMaterial;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Change the default overlay material used by this mesh */
	UFUNCTION(BlueprintCallable, Category="Rendering|Material")
	void SetOverlayMaterial(class UMaterialInterface* NewOverlayMaterial)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverlayMaterial);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		OverlayMaterial = NewOverlayMaterial;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}
	
	/** Get the default overlay material max draw distance used by this mesh */
	UFUNCTION(BlueprintCallable, Category="Rendering|Material")
	virtual float GetOverlayMaterialMaxDrawDistance() const override
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverlayMaterialMaxDrawDistance, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		return OverlayMaterialMaxDrawDistance;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Change the default overlay material max draw distance used by this mesh */
	UFUNCTION(BlueprintCallable, Category="Rendering|Material")
	void SetOverlayMaterialMaxDrawDistance(float InMaxDrawDistance)
	{
		WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::OverlayMaterialMaxDrawDistance);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		OverlayMaterialMaxDrawDistance = InMaxDrawDistance;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	/** Get the forward axis used by this mesh */
	UFUNCTION(BlueprintCallable, Category = Mesh)
	TEnumAsByte<EAxis::Type> GetForwardAxis() const
	{
		return ForwardAxis;
	}

	/** Set the forward axis used by this mesh */
	void SetForwardAxis(TEnumAsByte<EAxis::Type> InForwardAxis)
	{
		ForwardAxis = InForwardAxis;
	}

	/** Returns the current build version for this skeletal mesh. Used by the render mesh build process to know which features to apply
	 *  during the build, so that even as new build features are added, all existing meshes don't get regenerated each time, but only those
	 *  whose build version has been updated, via CommitMeshDescription.
	 */
	ESkeletalMeshBuildVersion GetBuildVersion() const
	{
		return BuildVersion;
	}

#if WITH_EDITORONLY_DATA
	/** Returns true if this skeletal mesh should use the direct FMeshDescription-to-render-data conversion path,
	 *  taking into account both the mesh's BuildVersion and the global override CVar (r.SkeletalMesh.DirectConversionOverride).
	 */
	UE_API bool ShouldUseDirectConversion() const;
#endif
	
private:
	/** Internal build version of this skeletal mesh. Used to determine which parts of the build pipeline to apply
	 *  to the skeletal mesh. Helps in keeping DDC churn down as mesh build features are added. 
	 */
	UPROPERTY()
	ESkeletalMeshBuildVersion BuildVersion = ESkeletalMeshBuildVersion::Initial; 
	
	/**
	 * Initial step for the Post Load process - Can't be done in parallel. USkinnedAsset Interface.
	 */
	UE_API virtual void BeginPostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;

	/**
	 * Thread-safe part of the Post Load. USkinnedAsset interface.
	 */
	UE_API virtual void ExecutePostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;

	/**
	 * Complete the postload process - Can't be done in parallel. USkinnedAsset interface.
	 */
	UE_API virtual void FinishPostLoadInternal(FSkinnedAssetPostLoadContext& Context) override;

private:
	void RebuildMorphTargetIndexMap();

	/** Makes all components that use this mesh look up their active morph targets again. */
	void RefreshComponentMorphTargets();

	/** Authoritative ordered morph target names defining morph indices across all LODs and render buffers. */
	TArray<FName> MorphTargetNames;

	/**
	 * Fully deprecated properties.
	 */
	 
#if WITH_EDITORONLY_DATA
	UPROPERTY()
	TObjectPtr<USkeletalMeshEditorData> MeshEditorDataObject_DEPRECATED;

#endif //WITH_EDITORONLY_DATA
	
	UPROPERTY()
	TArray<FSkeletalMeshLODInfo> LODInfo_DEPRECATED;
	
};

struct FSkeletalMeshBuildParameters
{
	FSkeletalMeshBuildParameters(USkeletalMesh* InSkeletalMesh, const ITargetPlatform* InTargetPlatform, int32 InLODIndex, bool bInRegenDepLODs)
		: SkeletalMesh(InSkeletalMesh)
		, TargetPlatform(InTargetPlatform)
		, LODIndex(InLODIndex)
		, bRegenDepLODs(bInRegenDepLODs)
	{}

	USkeletalMesh* SkeletalMesh;
	const ITargetPlatform* TargetPlatform;
	const int32 LODIndex;
	const bool bRegenDepLODs;
};

/**
 * Refresh Physics Asset Change
 * 
 * Physics Asset has been changed, so it will need to recreate physics state to reflect it
 * Utilities functions to propagate new Physics Asset for InSkeletalMesh
 *
 * @param	InSkeletalMesh	SkeletalMesh that physics asset has been changed for
 */
UE_API void RefreshSkelMeshOnPhysicsAssetChange(const USkeletalMesh* InSkeletalMesh);

UE_API FVector GetSkeletalMeshRefVertLocation(const USkeletalMesh* Mesh, const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const int32 VertIndex);
UE_API void GetSkeletalMeshRefTangentBasis(const USkeletalMesh* Mesh, const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const int32 VertIndex, FVector3f& OutTangentX, FVector3f& OutTangentY, FVector3f& OutTangentZ);

#undef UE_API
