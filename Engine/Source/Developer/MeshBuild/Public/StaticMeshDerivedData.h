// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "StaticMeshRenderDataBuildData.h"
#include "Templates/Function.h"

#include "StaticMeshDerivedData.generated.h"

#define UE_API MESHBUILD_API

#if WITH_EDITOR
class FStaticMeshRenderData;
struct FResourceSizeEx;

/**
 * The derived data of a static mesh's render data: the build data of the owner's running render data and the render data
 * cached for cook platforms other than the running one. Both belong to the running render data they were made with:
 * UStaticMesh::SetRenderData drops them before it replaces it, through IStaticMeshDerivedDataEvents.
 *
 * Code outside UStaticMesh reads them as Mesh->GetPartial<FStaticMeshDerivedData>().X().
 */
UPARTIAL(UStaticMesh)
struct FStaticMeshDerivedData : public IStaticMeshDerivedDataEvents
{
	GENERATED_BODY()

	virtual ~FStaticMeshDerivedData() = default;

	/**
	 * Returns the build data of a render data the owner holds: its running render data or one cached for a cook platform.
	 * Null for any other render data.
	 */
	UE_API virtual const FStaticMeshRenderDataBuildData* FindBuildData(const FStaticMeshRenderData& RenderData) const override;

	/** Returns the derived data key of the owner's running render data; empty when it wasn't cached through the derived data cache. */
	UE_API const FString& GetRenderDataDerivedDataKey() const;

	/** Returns the estimated compressed size of the owner's running render data, including the Nanite data; 0 when it isn't known. */
	UE_API uint64 GetEstimatedCompressedSize() const;

	/** Returns the estimated compressed size of the Nanite data of the owner's running render data, streaming and non-streaming included; 0 when it isn't known. */
	UE_API uint64 GetEstimatedNaniteCompressedSize() const;

	/** Calls Visitor on each render data cached for a cook platform other than the running one, the most recently cached first. */
	UE_API void ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor);

	/** The key and raw hash the Nanite streaming pages of a render data the owner holds were cached under; false for any other render data. */
	UE_API virtual bool GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const override;

	/** Adds the size of the render data cached for cook platforms other than the running one. */
	UE_API virtual void GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const override;

	/**
	 * Drops the build data of the running render data and the render data cached for cook platforms. UStaticMesh::SetRenderData
	 * calls this before it replaces the running render data, and the build partial once the async build is canceled and before
	 * the render data is freed, since the Nanite build data may be loading streaming pages into the running render data.
	 */
	UE_API virtual void ResetRunningRenderDataBuildData() override;

private:
	// Write access for the render data caching, which is still in Engine's build partial. These exist only until the caching
	// code moves into this partial, which removes them.
	friend struct FStaticMeshBuildEvents;
	FStaticMeshRenderDataBuildData& GetRunningBuildDataForWrite() { return RunningBuildData; }
	TArray<FStaticMeshPlatformRenderData>& GetCachedPlatformRenderDataForWrite() { return CachedPlatformRenderData; }
	FStaticMeshRenderDataBuildData* FindBuildDataForWrite(const FStaticMeshRenderData& RenderData) { return const_cast<FStaticMeshRenderDataBuildData*>(FindBuildData(RenderData)); }

	/** The build data of the owner's running render data. */
	FStaticMeshRenderDataBuildData RunningBuildData;

	/** The render data cached for cook platforms other than the running one, the most recently cached first. */
	TArray<FStaticMeshPlatformRenderData> CachedPlatformRenderData;
};
#endif // WITH_EDITOR

#undef UE_API
