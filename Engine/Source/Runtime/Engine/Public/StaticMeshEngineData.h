// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshExtension.h"
#include "Interfaces/Interface_CollisionDataProvider.h"

#include "StaticMeshEngineData.generated.h"

#define UE_API ENGINE_API

class FStaticMeshComponentRecreateRenderStateContext;
class UAssetImportData;
class UBodySetup;
class UNavCollisionBase;
class UStaticMeshDescription;
class UThumbnailInfo;
struct FStaticMeshSection;

/**
 * The Engine part of a static mesh: its collision and navigation data, its lighting settings, and the collision data it gives physics as
 * its IInterface_CollisionDataProvider (Cast<IInterface_CollisionDataProvider>(Mesh) returns this partial). With editor-only data it also
 * holds where the mesh was imported from and how its thumbnail is drawn, and in the editor it has the functions that make LODs with
 * Engine code: SetCustomLOD and GenerateLodsInPackage.
 *
 * It is also the mesh's IStaticMeshExtension: UStaticMesh tells it where the mesh is built from mesh descriptions and where its render
 * data is replaced, and it does the collision and navigation work there. Its data in the mesh's stream goes through SerializeExtension,
 * at the points UStaticMesh calls it. After a load and an edit it works in its own PostLoad and PostEditChangeProperty.
 *
 * Use this partial's accessors to read and write its members. For members with an EStaticMeshAsyncProperties
 * flag, the accessors wait for the async build to release them.
 *
 * Partial properties come after the class's own properties in its property list, so [CookedPropertyOrder] in FortniteGame's
 * DefaultEngine.ini puts LightMapResolution, LightMapCoordinateIndex and BodySetup in their unversioned place, and the editor-only
 * bCustomizedCollision, AssetImportData and ThumbnailInfo in theirs in saves that keep editor data. The unversioned header counts
 * transient properties too, so BodySetup needs a line although it isn't written. In games NavCollision is the class's last property.
 *
 * Its Serialize writes nothing, so its place in the stream doesn't depend on its name: UStaticMesh::Serialize calls SerializeExtension
 * where the collision and navigation data are, and Editor.Meshes.StaticMesh.EngineDataSerialize pins their bytes.
 */
UPARTIAL(UStaticMesh)
struct FStaticMeshEngineData : public IInterface_CollisionDataProvider, public IStaticMeshExtension
{
	GENERATED_BODY()

	// The interfaces' generated destructors are protected and not virtual. Partials are destroyed through their own type
	// (FPartialClass::Destructor), so this only keeps the destructor consistent with the virtual functions (C4265).
	virtual ~FStaticMeshEngineData();

	/**
	 * Writes nothing. A load drops the collision data kept for a cooked cooker: it describes the render data the mesh had, and cooked
	 * render data that comes with its own sets it again after this (the partials serialize before the render data).
	 * Old assets also migrate their source file path to the import data subobject here.
	 */
	void Serialize(FArchive& Ar);

	/** After the owner's post load: creates what CreateCollisionObjects creates, for builds without the editor build's post load. */
	void PostLoad();

#if WITH_EDITOR
	/** After an edit of the materials: rebuilds the physics meshes of the body setup, after the editor build's rebuild of the mesh. */
	void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent);
#endif

	/**
	 * Creates the body setup of a mesh that has none, and the navigation collision of a mesh with navigation data, on the game thread.
	 * The editor build calls it at the start of the post load, before the post load can go async.
	 */
	void CreateCollisionObjects();

	/**
	 * Adds the collision tags (CollisionPrims, DefaultCollision, CollisionComplexity and, with editor-only data, PhysicsSize), the
	 * distance field size and the estimated compressed sizes, which are 0 outside the editor. UStaticMesh::GetAssetRegistryTags
	 * forwards here only when the mesh isn't compiling.
	 */
	void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const;

#if WITH_EDITORONLY_DATA
	virtual void GetCompileIndependentAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
#endif

	// These four functions do nothing in games because only the editor has source models.

	/**
	 * Return a new StaticMeshDescription referencing the MeshDescription of the given LOD. Null without the editor.
	 * A function of UStaticMesh for Blueprint and Python, in games too.
	 */
	UFUNCTION(BlueprintCallable, Category="StaticMesh")
	UE_API UStaticMeshDescription* GetStaticMeshDescription(int32 LODIndex);

	/**
	 * Returns vertex color data by position, from LOD 0's mesh description. For matching to reimported meshes that may have changed
	 * or copying vertex paint data from mesh to mesh.
	 *
	 *	@param	VertexColorData		(out)A map of vertex position data and its color. The method fills this map.
	 */
	UE_API void GetVertexColorData(TMap<FVector3f, FColor>& VertexColorData);

	/**
	 * Sets vertex color data by position, in LOD 0's mesh description. Map of vertex color data by position is matched to the vertex
	 * position in the mesh and nearest matching vertex color is used.
	 *
	 *	@param	VertexColorData		A map of vertex position data and color.
	 */
	UE_API void SetVertexColorData(const TMap<FVector3f, FColor>& VertexColorData);

	/** Removes all vertex colors from the mesh descriptions of this mesh and rebuilds it. */
	UE_API void RemoveVertexColors();

#if WITH_EDITOR
	/**
	 * Add or change the LOD data specified by LodIndex with the content of the source static mesh.
	 *
	 * @Param SourceStaticMesh - The data we want to use to add or modify the specified lod
	 * @Param LodIndex - The lod index we want to add or modify.
	 * @Param SourceDataFilename - The source filename that needs to be set into the LOD to allow re-import.
	 */
	UE_API bool SetCustomLOD(const UStaticMesh* SourceStaticMesh, int32 LodIndex, const FString& SourceDataFilename);

	/**
	 * Replaces the reduced LODs of the mesh's LOD group by source models made with the mesh utilities, clears the group and rebuilds the
	 * mesh, so that the package keeps the generated LODs. Does nothing when the mesh utilities make no LODs.
	 */
	UE_API void GenerateLodsInPackage();
#endif

	// The accessors of this partial's members. Code outside UStaticMesh calls them as Mesh->GetPartial<FStaticMeshEngineData>().X().
	// Those of members with an EStaticMeshAsyncProperties flag wait for the async build to release the member, as UStaticMesh's do.
	// The four light map accessors are also the IStaticMeshExtension methods, for modules that can't name this partial.

	UE_API virtual int32 GetLightMapResolution() const override;
	UE_API virtual void SetLightMapResolution(int32 InLightMapResolution) override;
	UE_API static FName GetLightMapResolutionName();

	UE_API virtual int32 GetLightMapCoordinateIndex() const override;
	UE_API virtual void SetLightMapCoordinateIndex(int32 InLightMapCoordinateIndex) override;
	UE_API static FName GetLightMapCoordinateIndexName();

	UE_API UBodySetup* GetBodySetup() const;
	UE_API void SetBodySetup(UBodySetup* InBodySetup);
	UE_API static FName GetBodySetupName();

	UE_API UNavCollisionBase* GetNavCollision() const;
	UE_API void SetNavCollision(UNavCollisionBase* InNavCollision);

#if WITH_EDITORONLY_DATA
	/** If the user has modified collision in any way or has custom collision imported. */
	UE_API bool GetCustomizedCollision() const;
	UE_API void SetCustomizedCollision(bool bInCustomizedCollision);

	// The import data and the thumbnail info have no EStaticMeshAsyncProperties flag, so their accessors don't wait.
	UE_API UAssetImportData* GetAssetImportData() const;
	UE_API void SetAssetImportData(UAssetImportData* InAssetImportData);
	UE_API static FName GetAssetImportDataMemberName();

	UE_API UThumbnailInfo* GetThumbnailInfo() const;
	UE_API void SetThumbnailInfo(UThumbnailInfo* InThumbnailInfo);
	UE_API static FName GetThumbnailInfoMemberName();
#endif

	/** Creates the body setup of a mesh that has none, with the BlockAll collision profile. */
	UE_API void CreateBodySetup();

	/** Creates or updates the navigation collision of a mesh with navigation data and a body setup, and clears it otherwise. */
	UE_API void CreateNavCollision(const bool bIsUpdate = false);

	/** Clears the navigation collision and creates it again. */
	UE_API void RecreateNavCollision();

	/** The bounds of the navigation collision, or of the mesh when it has none, transformed by LocalToWorld. */
	UE_API FBox GetNavigationBounds(const FTransform& LocalToWorld) const;

	/** Whether the mesh has navigation data. */
	UE_API bool IsNavigationRelevant() const;

	/** Clears the mesh's navigation data and its navigation collision. */
	UE_API void MarkAsNotHavingNavigationData();

#if WITH_EDITOR
	/** Tells the navigation system about every static mesh component that uses the mesh, after its navigation collision changed. */
	UE_API void BroadcastNavCollisionChange();
#endif

	/**
	 * Processes the specified static mesh for light map UV problems.
	 *
	 * @param	InStaticMesh					Static mesh to process
	 * @param	InOutAssetsWithMissingUVSets	Array of assets that we found with missing UV sets
	 * @param	InOutAssetsWithBadUVSets		Array of assets that we found with bad UV sets
	 * @param	InOutAssetsWithValidUVSets		Array of assets that we found with valid UV sets
	 * @param	bInVerbose						If true, log the items as they are found
	 */
	UE_API static void CheckLightMapUVs(UStaticMesh* InStaticMesh, TArray<FString>& InOutAssetsWithMissingUVSets, TArray<FString>& InOutAssetsWithBadUVSets, TArray<FString>& InOutAssetsWithValidUVSets, bool bInVerbose = true);

#if WITH_EDITORONLY_DATA
	/** Importing data and options used for this mesh */
	UPROPERTY(EditAnywhere, Instanced, Category=ImportSettings)
	TObjectPtr<UAssetImportData> AssetImportData;

	/** Information for thumbnail rendering */
	UPROPERTY(VisibleAnywhere, Instanced, AdvancedDisplay, Category=StaticMesh)
	TObjectPtr<UThumbnailInfo> ThumbnailInfo;
#endif

	//~ Begin Interface_CollisionDataProvider Interface
	virtual bool GetPhysicsTriMeshData(struct FTriMeshCollisionData* CollisionData, bool InUseAllTriData) override;
	virtual bool ContainsPhysicsTriMeshData(bool InUseAllTriData) const override;
	virtual bool PollAsyncPhysicsTriMeshData(bool InUseAllTriData) const override;
	virtual bool GetTriMeshSizeEstimates(struct FTriMeshCollisionDataEstimates& OutTriMeshEstimates, bool bInUseAllTriData) const override;
	virtual bool WantsNegXTriMesh() override
	{
		return true;
	}
	virtual void GetMeshId(FString& OutMeshId) override;
	//~ End Interface_CollisionDataProvider Interface

	//~ Begin IStaticMeshExtension Interface
	/**
	 * Asset: the body setup and navigation collision references, which fix up the collision profile of old data, and when counting
	 * memory the two objects. CookedPlatformData: the collision data kept for a cooked cooker (CollisionDataForCookedCooker).
	 */
	virtual void SerializeExtension(FArchive& Ar, EStaticMeshSerializePoint Point) override;
	virtual void OnBeginBuildFromMeshDescriptions(bool bHadRenderResources) override;
	/**
	 * After a fast build, gives the mesh a fresh body setup, with a box around the render bounds when Params asks for simple collision
	 * (UStaticMesh::Build does its own). Then recreates the physics state of the components that use the mesh, when it had render
	 * resources before the build.
	 */
	virtual void OnBuiltFromMeshDescriptions(const FStaticMeshBuildMeshDescriptionsParams& Params, bool bHadRenderResources) override;
#if WITH_EDITORONLY_DATA
	virtual void InitializeAssetImportData() override;
	virtual void OnUVChannelDataUpdated() override;
	/** Drops the collision data kept for a cooked cooker, which describes the old render data. */
	virtual void OnRenderDataReplaced() override;
#endif
#if WITH_EDITOR
	/** The renderer setting bNaniteStreamableBulkDataOptional for the platform. */
	virtual bool ShouldCookStreamablePagesAsOptional(const ITargetPlatform* TargetPlatform) const override;
#endif
	//~ End IStaticMeshExtension Interface

#if WITH_EDITORONLY_DATA
	/** Keeps the collision data a cooked cooker loads with the cooked render data, which physics gets instead of building it from the LODs. */
	void SetCollisionDataForCookedCooker(TUniquePtr<FTriMeshCollisionData> InCollisionData)
	{
		CollisionDataForCookedCooker = MoveTemp(InCollisionData);
	}
#endif

private:
	friend class UStaticMesh;

	/** Held across the build until the components' physics states have been recreated. */
	TUniquePtr<FStaticMeshComponentRecreateRenderStateContext> RecreateRenderStateContext;

	bool GetPhysicsTriMeshDataCheckComplex(struct FTriMeshCollisionData* CollisionData, bool bInUseAllTriData, bool bInCheckComplexCollisionMesh);
	bool PollAsyncPhysicsTriMeshDataCheckComplex(bool InUseAllTriData, bool bInCheckComplexCollisionMesh) const;
	bool ContainsPhysicsTriMeshDataCheckComplex(bool InUseAllTriData, bool bInCheckComplexCollisionMesh) const;
	bool SectionHasCollisionEnabled(const FStaticMeshSection& Section, int32 LODIndex, int32 SectionIndex) const;

	UPROPERTY(EditAnywhere, Category=StaticMesh, meta=(ClampMax = 4096, ToolTip="The light map resolution", FixedIncrement="4.0"))
	int32 LightMapResolution = 4;

	/** The light map coordinate index */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category=StaticMesh, meta=(ToolTip="The light map coordinate index", UIMin = "0", UIMax = "3"))
	int32 LightMapCoordinateIndex = 0;

	// Physics data.
	// Partial members can't be DuplicateTransient (UHT allows it only on class members). Transient already
	// keeps BodySetup and NavCollision out of DuplicateObject (the duplicate writer is persistent), and
	// Serialize writes both by hand.
	UPROPERTY(EditAnywhere, transient, Instanced, Category = StaticMesh)
	TObjectPtr<UBodySetup> BodySetup;

	/** Pre-build navigation collision */
	UPROPERTY(VisibleAnywhere, transient, Instanced, Category = Navigation, meta = (EditCondition = "bHasNavigationData"))
	TObjectPtr<UNavCollisionBase> NavCollision;

#if WITH_EDITORONLY_DATA
	/** If the user has modified collision in any way or has custom collision imported. Used for determining if to auto generate collision on import */
	UPROPERTY(EditAnywhere, Category = Collision)
	bool bCustomizedCollision = false;

	/**
	 * The collision data a static mesh cooked for the cooked cooker platform (see TCookedCookerTargetPlatform) carries with its render
	 * data. The cooked cooker can cook a new spline mesh that deforms a cooked static mesh, so it asks for the mesh's collision data.
	 * Null everywhere else.
	 */
	TUniquePtr<FTriMeshCollisionData> CollisionDataForCookedCooker;
#endif // WITH_EDITORONLY_DATA
};

#undef UE_API
