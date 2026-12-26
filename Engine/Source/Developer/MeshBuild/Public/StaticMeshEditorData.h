// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"

#include "StaticMeshEditorData.generated.h"

#define UE_API MESHBUILD_API

class FAssetRegistryTagsContext;
class FDataValidationContext;
class ITargetPlatform;
struct FMeshDescription;
struct FMeshReductionSettings;

#if WITH_EDITORONLY_DATA

/**
 * The editor-only data of a static mesh: the source models it is built from, with the functions that read and write the source
 * models and their mesh descriptions. Keeping them in a mesh build partial keeps their type (FStaticMeshSourceModel) out of
 * UStaticMesh's own declaration and out of game builds. Where the mesh was imported from and how its thumbnail is drawn are in
 * FStaticMeshEngineData.
 * Code outside UStaticMesh calls them as Mesh->GetPartial<FStaticMeshEditorData>().X(). UStaticMesh's members of the same names
 * forward here.
 *
 * The source model functions wait for the async build to release the source models before they touch them. The source models are
 * tagged properties of UStaticMesh, so saved meshes load them by name. Partial properties come after the class's own properties in
 * its property list, so [CookedPropertyOrder] in FortniteGame's DefaultEngine.ini keeps their unversioned order in saves that keep
 * editor data.
 *
 * Serialize writes the bulk data of the source models. UStaticMesh::Serialize forwards to it through UE::CoreUObject::Partials::Serialize
 * after the extension's data, lighting guid and sockets that UStaticMesh::SerializeAssetMembers writes. Partials serialize in order of their
 * names, so this must stay the only partial of UStaticMesh that declares Serialize: another one would move the bytes.
 * Editor.Meshes.StaticMesh.EngineDataSerialize pins the bytes, so it fails when these move or another partial writes into the stream.
 *
 * CreateDefaultSubobjects creates the bulk data of the hi-res source model as the "HiResMeshDescription" default subobject of the mesh,
 * which saved meshes bind their export to by that name. DeclareConstructClasses declares its class for UStaticMesh.
 */
UPARTIAL(UStaticMesh)
struct FStaticMeshEditorData
{
	GENERATED_BODY()

	void CreateDefaultSubobjects(const FObjectInitializer& ObjectInitializer);
	static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
	void Serialize(FArchive& Ar);

	// The partial's generated hooks call these wherever editor-only data is built; they do their work only in the editor.

	/**
	 * Validates the source models of a mesh that isn't cooked: LOD 0 must have one, and outside build machines the mesh descriptions
	 * and the hi-res mesh description must not be empty. Returns NotValidated when it finds nothing wrong.
	 */
	EDataValidationResult IsDataValid(FDataValidationContext& Context) const;

	/** Adds the HasHiResMesh and BuildRequiredMemoryEstimate tags. */
	void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const;

#if WITH_EDITOR
	/** Retrieves the names of all LOD groups. */
	static UE_API void GetLODGroups(TArray<FName>& OutLODGroups);

	/** Retrieves the localized display names of all LOD groups. */
	static UE_API void GetLODGroupsDisplayNames(TArray<FText>& OutLODGroupsDisplayNames);

	/** Return true if the reduction settings are setup to reduce a LOD. */
	UE_API bool IsReductionActive(int32 LODIndex) const;

	/** Get a copy of the reduction settings for a specified LOD index. */
	UE_API FMeshReductionSettings GetReductionSettings(int32 LODIndex) const;

	/** Get whether this mesh should use LOD streaming for the given platform. */
	UE_API bool GetEnableLODStreaming(const ITargetPlatform* TargetPlatform) const;

	UE_API void SetLODGroup(FName NewGroup, bool bRebuildImmediately = true, bool bAllowModify = true);

	/** Removes any trailing unused material of StaticMesh. */
	static UE_API void RemoveUnusedMaterialSlots(UStaticMesh* StaticMesh);

	UE_API FStaticMeshSourceModel& AddSourceModel();
	UE_API void SetNumSourceModels(int32 Num);
	UE_API void RemoveSourceModel(int32 Index);
	UE_API const TArray<FStaticMeshSourceModel>& GetSourceModels() const;
	UE_API FStaticMeshSourceModel& GetSourceModel(int32 Index);
	UE_API const FStaticMeshSourceModel& GetSourceModel(int32 Index) const;
	UE_API int32 GetNumSourceModels() const;
	UE_API bool IsSourceModelValid(int32 Index) const;
	UE_API TArray<FStaticMeshSourceModel>&& MoveSourceModels();
	UE_API void SetSourceModels(TArray<FStaticMeshSourceModel>&& InSourceModels);

	UE_API FStaticMeshSourceModel& GetHiResSourceModel();
	UE_API const FStaticMeshSourceModel& GetHiResSourceModel() const;
	UE_API FStaticMeshSourceModel&& MoveHiResSourceModel();
	UE_API void SetHiResSourceModel(FStaticMeshSourceModel&& InSourceModel);

	/** Get an estimate of the peak amount of memory required to build this mesh. */
	UE_API int64 GetBuildRequiredMemoryEstimate() const;

	/** Returns true if LODs of this static mesh may share texture lightmaps. */
	UE_API bool CanLODsShareStaticLighting() const;

	/**
	 * Return the MeshDescription associate to the LODIndex. The mesh description can be created on the fly if it was null
	 * and there is a FRawMesh data for this LODIndex.
	 */
	UE_API FMeshDescription* GetMeshDescription(int32 LodIndex) const;

	/**
	 * Clone the MeshDescription associated to the LODIndex.
	 *
	 * This will make a copy of any pending mesh description that hasn't been committed or will deserialize
	 * from the bulkdata or rawmesh directly if no current working copy exists.
	 */
	UE_API bool CloneMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const;

	UE_API bool IsMeshDescriptionValid(int32 LodIndex) const;
	UE_API FMeshDescription* CreateMeshDescription(int32 LodIndex);
	UE_API FMeshDescription* CreateMeshDescription(int32 LodIndex, FMeshDescription InMeshDescription);

	/**
	 * Serialize the mesh description into its more optimized form.
	 *
	 * @param	LodIndex	Index of the StaticMesh LOD.
	 * @param	Params		Different options to use when committing mesh description
	 */
	UE_API void CommitMeshDescription(int32 LodIndex, const UStaticMesh::FCommitMeshDescriptionParams& Params = UStaticMesh::FCommitMeshDescriptionParams());

	/** Clears the cached mesh description for the given LOD. Note that this does not empty the bulk data. */
	UE_API void ClearMeshDescription(int32 LodIndex);

	/** Clears cached mesh descriptions for all LODs. */
	UE_API void ClearMeshDescriptions();

	UE_API bool LoadHiResMeshDescription(FMeshDescription& OutMeshDescription) const;
	UE_API bool CloneHiResMeshDescription(FMeshDescription& OutMeshDescription) const;
	UE_API FMeshDescription* CreateHiResMeshDescription();
	UE_API FMeshDescription* CreateHiResMeshDescription(FMeshDescription InMeshDescription);
	UE_API FMeshDescription* GetHiResMeshDescription() const;
	UE_API bool IsHiResMeshDescriptionValid() const;
	UE_API void CommitHiResMeshDescription(const UStaticMesh::FCommitMeshDescriptionParams& Params = UStaticMesh::FCommitMeshDescriptionParams());
	UE_API void ClearHiResMeshDescription();

	/** Performs a Modify on the StaticMeshDescription object pertaining to the given LODIndex. */
	UE_API bool ModifyMeshDescription(int32 LodIndex, bool bAlwaysMarkDirty = true);

	/** Performs a Modify on StaticMeshDescription objects for all LODs. */
	UE_API bool ModifyAllMeshDescriptions(bool bAlwaysMarkDirty = true);

	/** Performs a Modify on the hi-res StaticMeshDescription. */
	UE_API bool ModifyHiResMeshDescription(bool bAlwaysMarkDirty = true);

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
	 * @param	UVChannelIndex		Index of the UV channel to set.
	 * @param	TexCoords			The texture coordinates to set on the UV channel.
	 * @return true if the UV channel could be set.
	 */
	UE_API bool SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2D>& TexCoords);
	UE_API bool SetUVChannel(int32 LODIndex, int32 UVChannelIndex, const TMap<FVertexInstanceID, FVector2f>& TexCoords);

	/**
	 * Returns the number of UV channels for the given LOD of a StaticMesh.
	 * @param	LODIndex			Index of the StaticMesh LOD.
	 * @return the number of UV channels.
	 */
	UE_API int32 GetNumUVChannels(int32 LODIndex) const;

	/** Converts legacy LODDistance in the source models to Display Factor. The post load calls it for packages saved before screen sizes. */
	UE_API void ConvertLegacyLODDistance();

	/** Converts legacy LOD screen area in the source models to resolution-independent screen size. The post load calls it for older packages. */
	UE_API void ConvertLegacyLODScreenArea();

	/**
	 * Converts legacy RawMesh to MeshDescription. Only the derived data caching of the render data calls it: it is the one place
	 * that may normalize the asset before its derived data key is computed.
	 */
	UE_API void ConvertLegacySourceData();
#endif // WITH_EDITOR

private:
#if WITH_EDITOR
	/** Deserialize MeshDescription for the specified LodIndex from BulkData, DDC or RawMesh. */
	bool LoadMeshDescription(int32 LodIndex, FMeshDescription& OutMeshDescription) const;
#endif

	/** Imported raw mesh bulk data. */
	UPROPERTY(Setter = None, Getter = None)
	TArray<FStaticMeshSourceModel> SourceModels;

	/** Optional hi-res source data */
	UPROPERTY(Setter = None, Getter = None)
	FStaticMeshSourceModel HiResSourceModel;
};

#endif // WITH_EDITORONLY_DATA

#undef UE_API
