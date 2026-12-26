// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "UObject/Interface.h"
#include "UObject/ObjectMacros.h"

#include "StaticMeshExtension.generated.h"

class FArchive;
class FAssetRegistryTagsContext;
class ITargetPlatform;
struct FStaticMeshBuildMeshDescriptionsParams;

/** The points of a static mesh's stream where IStaticMeshExtension::SerializeExtension reads or writes its data. */
enum class EStaticMeshSerializePoint : uint8
{
	/** In the mesh's own data, right after the flag that says whether it is cooked. Every save and load of the mesh. */
	Asset,

	/**
	 * At the end of cooked render data that keeps the data cooking needs, which a cook for a cooked cooker does. Only in those
	 * streams, and only in builds with editor-only data.
	 */
	CookedPlatformData,
};

UINTERFACE(MinimalAPI, meta=(CannotImplementInterfaceInBlueprint))
class UStaticMeshExtension : public UInterface
{
	GENERATED_BODY()
};

/**
 * What a module that extends UStaticMesh is told about the mesh, at the points where its data is serialized, where its render data is
 * replaced and where it is built from mesh descriptions: the points no partial hook reaches. A partial of UStaticMesh implements it,
 * and UStaticMesh reaches it with Cast<IStaticMeshExtension>(Mesh). Without one, the mesh skips the calls, and handles the
 * extension's data in its stream as SerializeExtension says.
 *
 * It also gives modules below the extension's the mesh settings the extension keeps: the light map resolution and coordinate index.
 */
class IStaticMeshExtension
{
	GENERATED_BODY()

public:
	/**
	 * Reads or writes the extension's data at a point of the mesh's stream. The data has no size in the stream, so UStaticMesh must know
	 * its layout to do without an extension.
	 * Asset: two object references reserved for the extension (one before VER_UE4_STATIC_MESH_STORE_NAV_COLLISION). An implementation must
	 * keep this layout: in builds without Engine, a mesh without an extension drops them when it loads and writes null ones when it saves.
	 * CookedPlatformData: only the extension knows the layout.
	 * In every other case UStaticMesh fails when it reaches a point that has data and finds no extension.
	 */
	virtual void SerializeExtension(FArchive& Ar, EStaticMeshSerializePoint Point) = 0;

	/** Begin a mesh description build before releasing any existing render resources. Paired with OnBuiltFromMeshDescriptions. */
	virtual void OnBeginBuildFromMeshDescriptions(bool bHadRenderResources) = 0;

	/**
	 * UStaticMesh::BuildFromMeshDescriptions built the mesh with Params and updated its section info. The render data was built by the
	 * fast path when Params.bFastBuild is set, which builds without editor-only data always do; otherwise UStaticMesh::Build built it.
	 * bHadRenderResources: the mesh's render resources were initialized before the build.
	 */
	virtual void OnBuiltFromMeshDescriptions(const FStaticMeshBuildMeshDescriptionsParams& Params, bool bHadRenderResources) = 0;

#if WITH_EDITORONLY_DATA
	/** Called for non-default meshes during UStaticMesh::PostInitProperties, before subclass initialization resumes. */
	virtual void InitializeAssetImportData() = 0;

	/** UV densities changed or were explicitly rebuilt. May run on a compilation thread. */
	virtual void OnUVChannelDataUpdated() = 0;

	/** Add tags that are available even during compilation, without waiting for the mesh build. */
	virtual void GetCompileIndependentAssetRegistryTags(FAssetRegistryTagsContext Context) const = 0;

	/**
	 * UStaticMesh::SetRenderData replaced the render data. Not called when the mesh loads cooked render data, which comes with the
	 * extension's data for it (EStaticMeshSerializePoint::CookedPlatformData). Only builds with editor-only data have data that
	 * describes the render data.
	 */
	virtual void OnRenderDataReplaced() = 0;
#endif

#if WITH_EDITOR
	/** Whether cooked Nanite data for this platform puts its streamable pages in optional bulk data. Without an extension, it doesn't. */
	virtual bool ShouldCookStreamablePagesAsOptional(const ITargetPlatform* TargetPlatform) const { return false; }
#endif

	// The mesh's light map settings, which the extension keeps. They wait for the mesh's async build to release them, as UStaticMesh's
	// own accessors of build-time properties do.

	/** Returns the resolution of the mesh's light map. */
	virtual int32 GetLightMapResolution() const = 0;

	/** Sets the resolution of the mesh's light map. */
	virtual void SetLightMapResolution(int32 InLightMapResolution) = 0;

	/** Returns the UV channel that holds the mesh's light map coordinates. */
	virtual int32 GetLightMapCoordinateIndex() const = 0;

	/** Sets the UV channel that holds the mesh's light map coordinates. */
	virtual void SetLightMapCoordinateIndex(int32 InLightMapCoordinateIndex) = 0;
};
