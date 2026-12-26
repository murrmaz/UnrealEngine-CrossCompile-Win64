// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/IndirectArray.h"
#include "MeshUVChannelInfo.h"
#include "RayTracingGeometry.h"
#include "RayTracingGeometryManagerTypes.h"
#include "Rendering/RayTracingStreamableAsset.h"
#include "Serialization/BulkData.h"
#include "StaticMeshLODResources.h"
#include "StaticMeshMaxLODs.h"
#include "StaticMeshSection.h"
#include "Templates/UniquePtr.h"
#include "UObject/PerPlatformProperties.h"

#define UE_API RENDERASSETS_API

class FArchive;
class FStaticMeshNaniteData;
class FStaticMeshRenderData;
class ITargetPlatform;
class UObject;
class UStaticMesh;
struct FResourceSizeEx;
struct FStaticMaterial;
struct FStaticMeshVertexFactories;

namespace Nanite
{
	struct FResources;
}

namespace UE::StaticMesh
{
	/**
	 * Engine's half of the render data and ray tracing proxy types below: the editor functions that need Engine's mesh build
	 * settings or the static mesh's source models. Defined in Engine (StaticMeshEngineRenderData.h); a friend of these types.
	 */
	struct FRenderDataEngine;
}

struct FStaticMeshSectionOpacityMicromapLink
{
	// Used to mark the link as disabled
	static constexpr uint32 InvalidBaseLocation = MAX_uint32;

	uint32 IndexBufferOffset = 0;
	uint32 BaseLocation = InvalidBaseLocation;

	UE_API friend FArchive& operator<<(FArchive& Ar, FStaticMeshSectionOpacityMicromapLink& SectionLink);
};

using FStaticMeshSectionOpacityMicromapLinkArray = TArray<FStaticMeshSectionOpacityMicromapLink>;

struct FStaticMeshRayTracingProxyLOD : public FRayTracingStreamableAsset
{
	FRayTracingGeometry* RayTracingGeometry = nullptr;

	FStaticMeshSectionArray* Sections = nullptr;

	FStaticMeshVertexBuffers* VertexBuffers = nullptr;
	FRawStaticIndexBuffer* IndexBuffer = nullptr;

	RayTracing::FOpacityMicromapArray* OpacityMicromapArray = nullptr;
	FRawStaticIndexBuffer* OpacityMicromapIndexBuffer = nullptr;

	FStaticMeshSectionOpacityMicromapLinkArray* SectionOpacityMicromapLinks = nullptr;

	FByteBulkData StreamableData;
	uint32 BuffersSize = 0;
	uint32 OfflineBVHOffset = 0;
	uint32 OfflineBVHSize = 0;

	bool bOwnsRayTracingGeometry : 1 = true;
	bool bOwnsBuffers : 1 = true;
	bool bBuffersInlined : 1 = false;

	bool bRayTracingGeometryStreamedIn : 1 = false;
	bool bBuffersStreamedIn : 1 = false;

	bool bOfflineBVHMetadataApplied : 1 = false;

	UE_API virtual ~FStaticMeshRayTracingProxyLOD();

	UE_API void ReleaseResources();

	/**
	 * Owner is the static mesh, for the bulk data. bAdoptFallbackMesh: the LOD uses the Nanite fallback mesh, which the cook strips,
	 * so it is saved as owning its buffers and geometry. FStaticMeshRenderData::Serialize computes it for the cook target.
	 */
	UE_API void Serialize(FArchive& Ar, UObject* Owner, int32 Index, bool bAdoptFallbackMesh);

	void SerializeBuffers(FArchive& Ar, uint8 InStripFlags);
	void SerializeRayTracingGeometry(FArchive& Ar, uint8 InStripFlags);
	void SerializeMetaData(FArchive& Ar);

	/** Discard loaded data. Used when a streaming request is cancelled */
	UE_API void DiscardCPUData();

#if RHI_RAYTRACING
	UE_API void SetupRayTracingGeometryInitializer(FRayTracingGeometryInitializer& Initializer, const FDebugName& DebugName, const FName& OwnerName) const;
#endif // RHI_RAYTRACING

	// FRayTracingStreamableAsset
	UE_API virtual uint32 GetRequestSize() const override;
	UE_API virtual uint32 GetRequestSizeBVH() const override;
	UE_API virtual uint32 GetRequestSizeBuffers() const override;
	UE_API virtual bool AreBuffersStreamedIn() const override;
	UE_API virtual bool IsBVHStreamedIn() const override;
	UE_API virtual void IssueRequest(FBulkDataBatchRequest& Request, FIoBuffer& RequestBuffer, EAsyncIOPriorityAndFlags Priority, bool bBuffersOnly = false, uint32 ExtraIOLatencyMs = 0) override;
	UE_API virtual void InitWithStreamedData(FRHICommandListBase& RHICmdList, FMemoryView StreamedData, bool bBuffersOnly = false) override;
	UE_API virtual void ReleaseForStreaming(FRHIResourceReplaceBatcher& Batcher) override;
	UE_API virtual void ReleaseBVHForStreaming(FRHIResourceReplaceBatcher& Batcher) override;
	UE_API virtual void ReleaseBuffersForStreaming(FRHIResourceReplaceBatcher& Batcher) override;
};

using FStaticMeshRayTracingProxyLODArray = TIndirectArray<FStaticMeshRayTracingProxyLOD>;

struct FStaticMeshRayTracingProxy
{
	FStaticMeshRayTracingProxyLODArray LODs;

	/**
	 * The vertex factories of LODs, one per LOD, when the proxy has LODs of its own (!bUsingRenderingLODs). Null until the mesh's
	 * render resources partial makes them, and always null when the proxy uses the rendering LODs, which render with the render data's
	 * vertex factories. The partial frees them (IStaticMeshRenderResources::FreeVertexFactories) before the proxy is destroyed;
	 * RenderAssets can't, since they are RenderScene's type.
	 * Read them through UE::StaticMesh::GetRayTracingLODVertexFactories.
	 */
	TArray<FStaticMeshVertexFactories>* LODVertexFactories = nullptr;

	bool bUsingRenderingLODs = false;

#if WITH_EDITORONLY_DATA
	int32 PreviewLODLevel = INDEX_NONE;
#endif

	UE_API ~FStaticMeshRayTracingProxy();
};

/**
 * FStaticMeshRenderData - All data needed to render a static mesh.
 *
 * It serializes itself and initializes and releases its resources. The vertex factories and Nanite resources are the renderer's: the
 * mesh's IStaticMeshRenderResources makes and releases them. The editor work that needs Engine (the section info, the UV densities
 * and the per-LOD cook settings) is in UE::StaticMesh::FRenderDataEngine, reached through IStaticMeshBuildEditorEvents.
 */
class FStaticMeshRenderData
{
public:

	/** Default constructor. */
	UE_API FStaticMeshRenderData();
	UE_API ~FStaticMeshRenderData();

	/**
	 * Per-LOD resources. For compatibility reasons, the FStaticMeshLODResources array are not referenced through TRefCountPtr.
	 * The LODResource still has a ref count of at least 1, see FStaticMeshLODResources() constructor.
	 */
	FStaticMeshLODResourcesArray LODResources;

	/**
	 * The vertex factories of each LOD, the same count as LODResources. Null until the mesh's render resources partial makes them on the
	 * game thread. The partial frees them (IStaticMeshRenderResources::FreeVertexFactories) with the LOD resources and before the
	 * render data is destroyed, not on release,
	 * so render thread readers of a released render data never see it change. They are the renderer's types (RenderScene) and the
	 * render data only points to them. Read them through UE::StaticMesh::GetLODVertexFactories.
	 */
	TArray<FStaticMeshVertexFactories>* LODVertexFactories = nullptr;

#if WITH_EDITORONLY_DATA
	/** Editor-only data per LOD, always the same size as LODResources. Indirect so each LOD's bulk data keeps its address. */
	TIndirectArray<FStaticMeshLODEditorData> LODEditorData;
#endif

	/** Screen size to switch LODs */
	FPerPlatformFloat ScreenSize[MAX_STATIC_MESH_LODS];

	/**
	 * Nanite-specific derived data (resources, fallback metadata, size estimates). Always
	 * allocated alongside the render data; use HasValidNaniteData to distinguish meshes that
	 * actually built Nanite data. Most consumers only need GetNaniteResources below; include
	 * StaticMeshNaniteData.h for the full type.
	 */
	TUniquePtr<FStaticMeshNaniteData> NaniteData;

	/** Convenience access to the Nanite resource data within NaniteData. */
	UE_API Nanite::FResources* GetNaniteResources();
	UE_API const Nanite::FResources* GetNaniteResources() const;

	/** Ray tracing representation of this mesh, null if not present.  */
	FStaticMeshRayTracingProxy* RayTracingProxy = nullptr;

	/** Bounds of the renderable mesh. */
	FBoxSphereBounds Bounds;

#if RHI_RAYTRACING
	RayTracing::FGeometryGroupHandle RayTracingGeometryGroupHandle;
#endif

	bool IsInitialized() const
	{
		return bIsInitialized;
	}

	UE_API bool HasValidNaniteData() const;

#if !WITH_EDITOR
	/** The editor version, which emulates the platform's value, is FRenderDataEngine::HasNaniteFallbackMesh. */
	UE_API bool HasNaniteFallbackMesh(EShaderPlatform ShaderPlatform) const;
#endif

	/** True if LODs share static lighting data. */
	bool bLODsShareStaticLighting;

	/** True if rhi resources are initialized */
	bool bReadyForStreaming;

	uint8 NumInlinedLODs;

	uint8 CurrentFirstLODIdx;

	uint8 LODBiasModifier;

#if WITH_EDITORONLY_DATA

	/** Map of material index -> original material index at import time. */
	TArray<int32> MaterialIndexToImportIndex;

	/** UV data used for streaming accuracy debug view modes. In sync for rendering thread */
	TArray<FMeshUVChannelInfo> UVChannelDataPerMaterial;

	UE_API void SyncUVChannelData(const TArray<FStaticMaterial>& ObjectData);
#endif // #if WITH_EDITORONLY_DATA

	/** Count the number of LODs that are inlined and not streamable. Starting from the last LOD and stopping at the first non inlined LOD. */
	UE_API int32 GetNumNonStreamingLODs() const;
	/** Count the number of LODs that not optional and guarantied to be installed. Starting from the last LOD and stopping at the first optional LOD. */
	UE_API int32 GetNumNonOptionalLODs() const;

	/** Compute the size of this resource. */
	UE_API void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const;

	/** Get the estimated memory overhead of buffers marked as NeedsCPUAccess. */
	UE_API SIZE_T GetCPUAccessMemoryOverhead() const;

	/** Allocate LOD resources. The vertex factories of earlier LODs are freed first (IStaticMeshRenderResources::FreeVertexFactories). */
	UE_API void AllocateLODResources(int32 NumLODs);

	UE_API void BuildAreaWeighedSamplingData();

	UE_API void InitializeRayTracingRepresentationFromRenderingLODs();

	/** Return first valid LOD index starting at MinLODIdx. */
	UE_API int32 GetFirstValidLODIdx(int32 MinLODIdx) const;

	/** Return the current first LODIdx that can be used. */
	inline int32 GetCurrentFirstLODIdx(int32 MinLODIdx) const
	{
		return GetFirstValidLODIdx(FMath::Max<int32>(CurrentFirstLODIdx, MinLODIdx));
	}

	/**
	 * Return the current first LOD that can be used for rendering starting at MinLODIdx.
	 * This takes into account the streaming status from CurrentFirstLODIdx,
	 * and MinLODIdx is expected to be UStaticMesh::MinLOD, which is platform specific.
	 */
	inline const FStaticMeshLODResources* GetCurrentFirstLOD(int32 MinLODIdx) const
	{
		const int32 LODIdx = GetCurrentFirstLODIdx(MinLODIdx);
		return LODResources.IsValidIndex(LODIdx) ? &LODResources[LODIdx] : nullptr;
	}

	/**
	 * Serializes the render data of Owner: the LODs, the ray tracing proxy, and for cooked data the Nanite resources and the inlined
	 * distance field and card data. bCooked: the archive holds cooked data. The editor's cook decisions come from the mesh's build
	 * partial (IStaticMeshBuildEditorEvents); without it the render data serializes as in a cooked game.
	 */
	UE_API void Serialize(FArchive& Ar, UStaticMesh* Owner, bool bCooked);

	/** Initializes the render resources of the LODs and the ray tracing proxy, then the mesh's vertex factories and Nanite resources. */
	UE_API void InitResources(UStaticMesh* Owner);

	/**
	 * Releases the render resources of the render data, which Owner initialized. The vertex factories are released, not freed:
	 * Owner's render resources partial frees them once the release has completed.
	 */
	UE_API void ReleaseResources(UStaticMesh* Owner);

#if WITH_EDITOR
	/** Whether cooked data for this platform keeps the card representation data. */
	UE_API static bool KeepsCardRepresentationData(const ITargetPlatform* TargetPlatform);
#endif

private:
	friend struct UE::StaticMesh::FRenderDataEngine;
#if WITH_EDITOR
	friend bool UE::StaticMesh::Private::CacheRenderDataBuild(FStaticMeshRenderData&, FStaticMeshRenderDataBuildData&, const ITargetPlatform*, UStaticMesh*, const FStaticMeshLODSettings&);
#endif

	/** Frees the LOD resources. The vertex factories are freed first (IStaticMeshRenderResources::FreeVertexFactories). */
	UE_API void FreeLODResources();

	void SerializeRayTracingProxy(FArchive& Ar, UObject* Owner, bool bCooked);
	void SerializeInlineDataRepresentations(FArchive& Ar, UStaticMesh* Owner);
	void InitRayTracingProxyResources(UStaticMesh* Owner);
	void InitRayTracingProxyLOD(FStaticMeshRayTracingProxyLOD& RayTracingLOD, UStaticMesh* Owner, int32 LODIndex);
	void ReleaseRayTracingProxyResources();

#if WITH_EDITORONLY_DATA
	/** Allow the editor to explicitly update section information. */
	friend class FLevelOfDetailSettingsLayout;
#endif // #if WITH_EDITORONLY_DATA
	bool bIsInitialized = false;
};

#undef UE_API
