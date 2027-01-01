// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "UObject/Interface.h"
#include "UObject/ObjectMacros.h"

#include "StaticMeshDerivedDataEvents.generated.h"

#define UE_API RENDERASSETS_API

#if WITH_EDITOR
class FArchive;
class FStaticMeshRenderData;
class ITargetPlatform;
class UStaticMesh;
struct FIoHash;
struct FResourceSizeEx;
struct FStaticMeshLODSerializeParams;
struct FStaticMeshRenderDataBuildData;
namespace UE::DerivedData { struct FCacheKeyProxy; }

UINTERFACE(MinimalAPI, ScriptPackage=Engine, meta=(CannotImplementInterfaceInBlueprint))
class UStaticMeshDerivedDataEvents : public UInterface
{
	GENERATED_BODY()
};

/**
 * The derived data a mesh's render data was cached with, implemented by its derived data partial: the build data of the running
 * render data and the render data cached for cook platforms, and the decisions that saving the render data needs. Without that
 * partial a mesh has no build data and no cached platform render data.
 */
class IStaticMeshDerivedDataEvents
{
	GENERATED_BODY()

public:
	/** The mesh's derived data partial or the stateless defaults when that partial isn't linked. */
	static UE_API IStaticMeshDerivedDataEvents& Get(UStaticMesh* Mesh);
	static UE_API const IStaticMeshDerivedDataEvents& Get(const UStaticMesh* Mesh);

	/** The mesh's render data for the target platform, cached for it when needed. Null asks the caller to use the running render data. */
	virtual FStaticMeshRenderData* BuildPlatformRenderData(const ITargetPlatform* Platform) { return nullptr; }
	/** Post-load calls it when the mesh has no build partial (IStaticMeshBuildEditorEvents), which would bring an older mesh up to date and build it. */
	virtual void PrepareLoadedMeshForCook() {}
	/** Drops the build data of the running render data and the render data cached for cook platforms. */
	virtual void ResetRunningRenderDataBuildData() {}
	/** Adds the size of the render data cached for cook platforms other than the running one. */
	virtual void GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const {}
	/** The build data of a render data the mesh holds; null for any other render data. */
	virtual const FStaticMeshRenderDataBuildData* FindBuildData(const FStaticMeshRenderData& RenderData) const { return nullptr; }

	/**
	 * Gives the derived data cache key and raw hash of the streaming pages of a render data the mesh holds, for the Nanite
	 * streaming manager to load them from. Returns false when the render data has no such key.
	 */
	virtual bool GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const { return false; }

	/** Sets the section settings and LOD screen sizes of a render data of the mesh from the mesh's own settings. */
	virtual void ResolveSectionInfo(FStaticMeshRenderData& RenderData) {}
	/**
	 * Fills the cook decisions for serializing one LOD of the mesh's render data. The default keeps the caller's values.
	 * Not const: deciding whether a cooked LOD is inlined can build the target platform's render data.
	 */
	virtual void GetLODSerializeParams(FArchive& Ar, int32 LODIndex, FStaticMeshLODSerializeParams& InOutParams) {}
	/** Gives the minimum LOD the target platform cooks for mobile. Returns false when the cooked data keeps none. */
	virtual bool GetCookedMobileMinLODIdx(const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx) const { return false; }
};
#endif

#undef UE_API
