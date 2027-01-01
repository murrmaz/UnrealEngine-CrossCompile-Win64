// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/IndirectArray.h"
#include "Math/WeightedRandomSampler.h"
#include "MeshLODSerializeParams.h"
#include "RawIndexBuffer.h"
#include "RayTracingGeometry.h"
#include "Rendering/StaticMeshVertexBuffers.h"
#include "RenderResource.h"
#include "Serialization/BulkData.h"
#include "StaticMeshSection.h"
#include "Templates/RefCounting.h"

#define UE_API RENDERASSETS_API

class FCardRepresentationData;
class FDistanceFieldVolumeData;
struct FResourceSizeEx;
struct FStaticMeshLODResources;

#if WITH_EDITOR
class FStaticMeshLODSettings;
class FStaticMeshRenderData;
class ITargetPlatform;
class UStaticMesh;
struct FStaticMeshRenderDataBuildData;

namespace UE::StaticMesh::Private
{
	/**
	 * Engine-private build of a static mesh's render data, declared here only so that FStaticMeshLODResources and
	 * FStaticMeshRenderData can name it as a friend: it frees and serializes their private buffers.
	 */
	bool CacheRenderDataBuild(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings);
}
#endif

/** Creates distribution for uniformly sampling a mesh section. */
struct FStaticMeshSectionAreaWeightedTriangleSampler : FWeightedRandomSampler
{
	UE_API FStaticMeshSectionAreaWeightedTriangleSampler();
	UE_API void Init(FStaticMeshLODResources* InOwner, int32 InSectionIdx);
	UE_API virtual float GetWeights(TArray<float>& OutWeights) override;

protected:

	FStaticMeshLODResources* Owner;
	int32 SectionIdx;
};

struct FStaticMeshAreaWeightedSectionSampler : FWeightedRandomSampler
{
	UE_API FStaticMeshAreaWeightedSectionSampler();
	UE_API void Init(const FStaticMeshLODResources* InOwner);

protected:

	UE_API virtual float GetWeights(TArray<float>& OutWeights)override;

	TRefCountPtr<const FStaticMeshLODResources> Owner;
};

typedef TArray<FStaticMeshSectionAreaWeightedTriangleSampler, FMemoryImageAllocator> FStaticMeshSectionAreaWeightedTriangleSamplerArray;

/** Represents GPU resource needed for area weighted uniform sampling of a mesh surface. */
class FStaticMeshSectionAreaWeightedTriangleSamplerBuffer : public FRenderResource
{
public:

	UE_API FStaticMeshSectionAreaWeightedTriangleSamplerBuffer();
	UE_API ~FStaticMeshSectionAreaWeightedTriangleSamplerBuffer();

	void Init(FStaticMeshSectionAreaWeightedTriangleSamplerArray* SamplerToUpload) { Samplers = SamplerToUpload; }

	// FRenderResource interface.
	UE_API virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
	UE_API virtual void ReleaseRHI() override;
	virtual FString GetFriendlyName() const override { return TEXT("FStaticMeshSectionAreaWeightedTriangleSamplerBuffer"); }

	const FBufferRHIRef& GetBufferRHI() const { return BufferSectionTriangleRHI; }
	const FShaderResourceViewRHIRef& GetBufferSRV() const { return BufferSectionTriangleSRV; }

private:
	struct SectionTriangleInfo
	{
		float  Prob;
		uint32 Alias;
	};

	FBufferRHIRef BufferSectionTriangleRHI = nullptr;
	FShaderResourceViewRHIRef BufferSectionTriangleSRV = nullptr;

	FStaticMeshSectionAreaWeightedTriangleSamplerArray* Samplers = nullptr;
};


struct FAdditionalStaticMeshIndexBuffers
{
	/** Reversed index buffer, used to prevent changing culling state between drawcalls. */
	FRawStaticIndexBuffer ReversedIndexBuffer;
	/** Reversed depth only index buffer, used to prevent changing culling state between drawcalls. */
	FRawStaticIndexBuffer ReversedDepthOnlyIndexBuffer;
	/** Index buffer resource for rendering wireframe mode. */
	FRawStaticIndexBuffer WireframeIndexBuffer;
};

#if WITH_EDITORONLY_DATA
/** Editor-only data for one static mesh LOD. It lives beside FStaticMeshLODResources so the LOD resources hold only what a cooked game renders. */
struct FStaticMeshLODEditorData
{
	/** Scratch bulk data that the cook writes the LOD's buffers through. */
	FByteBulkData BulkData;

	/** Derived data key of the LOD when it is cached on its own. */
	FString DerivedDataKey;

	/** Map of wedge index to vertex index. */
	TArray<int32> WedgeMap;
};
#endif

/** What the owning static mesh decided for serializing one LOD. ClassDataStripFlags comes from FStaticMeshLODResources::GenerateClassStripFlags. */
struct FStaticMeshLODSerializeParams : public FMeshLODSerializeParams
{
	/** Keep the vertex and index data CPU accessible after init. */
	bool bAllowCPUAccess = false;

#if WITH_EDITOR
	/** Cooking for a platform that doesn't use ray tracing. */
	bool bStripRayTracingGeometry = false;
#endif

#if WITH_EDITORONLY_DATA
	/** The LOD's editor-only data: its wedge map is serialized with the LOD, and the cook writes streamed buffers through its bulk data. */
	FStaticMeshLODEditorData* EditorData = nullptr;
#endif
};

/** What the owning mesh decided for initializing one LOD's render resources. */
struct FStaticMeshLODInitParams
{
	/** Name of the LOD, used for the render resources. */
	FName OwnerName;

	/** Name of the mesh, used for the RHI debug names. */
	FName DebugName;

	int32 LODIndex = 0;

	/** Build the GPU buffer for uniformly distributed triangle sampling. */
	bool bSupportGpuUniformlyDistributedSampling = false;

	/** False if the mesh disabled ray tracing, so this LOD must have no ray tracing geometry. */
	bool bSupportRayTracing = true;

#if RHI_RAYTRACING
	bool bIsStreamableLOD = false;

	/** The mesh's first resident LOD. Read on the render thread, since streaming may change it. */
	const uint8* CurrentFirstLODIdx = nullptr;

	/** The mesh's ray tracing geometry group. Read on the render thread, after the owner registered it. */
	const RayTracing::FGeometryGroupHandle* RayTracingGeometryGroupHandle = nullptr;
#endif
};

/**
 * Rendering resources needed to render an individual static mesh LOD.
 * This structure is ref counted to allow the LOD streamer to evaluate the number of readers to it (readers that could access the CPU data).
 * Because the stream out clears the CPU readable data, CPU code that samples it must ensure to only reference LODs above CurrentFirstLODIdx.
 */
struct FStaticMeshLODResources : public UE::Private::FQueryableRefCountedObject
{
public:

	/** Sections for this LOD. */
	FStaticMeshSectionArray Sections;

	/** Distance field data associated with this mesh, null if not present.  */
	class FDistanceFieldVolumeData* DistanceFieldData = nullptr;

	/** Card Representation data associated with this mesh, null if not present.  */
	class FCardRepresentationData* CardRepresentationData;

	/** Geometry for ray tracing. */
	FRayTracingGeometry* RayTracingGeometry = nullptr;

	/** The bounds of the source mesh data for this LOD */
	FBoxSphereBounds SourceMeshBounds { ForceInit };

	/** The maximum distance by which this LOD deviates from the base from which it was generated. */
	float MaxDeviation;

	/** True if the depth only index buffers contained data at init. Needed as it will not be available to the CPU afterwards. */
	uint32 bHasDepthOnlyIndices : 1;

	/** True if the reversed index buffers contained data at init. Needed as it will not be available to the CPU afterwards. */
	uint32 bHasReversedIndices : 1;

	/** True if the reversed index buffers contained data at init. Needed as it will not be available to the CPU afterwards. */
	uint32 bHasReversedDepthOnlyIndices : 1;

	uint32 bHasColorVertexData : 1;

	uint32 bHasWireframeIndices : 1;

	/** True if vertex and index data are serialized inline */
	uint32 bBuffersInlined : 1;

	/** True if this LOD is optional. That is, vertex and index data may not be available */
	uint32 bIsOptionalLOD : 1;

	uint32 DepthOnlyNumTriangles;

	/** Sum of all vertex and index buffer sizes. Calculated in SerializeBuffers */
	uint32 BuffersSize;

	FByteBulkData StreamingBulkData;

#if STATS
	uint32 StaticMeshIndexMemory;
#endif

	FStaticMeshVertexBuffers VertexBuffers;

	/** Index buffer resource for rendering. */
	FRawStaticIndexBuffer IndexBuffer;

	/** Index buffer resource for rendering in depth only passes. */
	FRawStaticIndexBuffer DepthOnlyIndexBuffer;

	FAdditionalStaticMeshIndexBuffers* AdditionalIndexBuffers = nullptr;

	/**	Allows uniform random selection of mesh sections based on their area. */
	FStaticMeshAreaWeightedSectionSampler AreaWeightedSampler;
	/**	Allows uniform random selection of triangles on each mesh section based on triangle area. */
	FStaticMeshSectionAreaWeightedTriangleSamplerArray AreaWeightedSectionSamplers;
	/** Allows uniform random selection of triangles on GPU. It is not cooked and serialised but created at runtime from AreaWeightedSectionSamplers when it is available and static mesh bSupportGpuUniformlyDistributedSampling=true*/
	FStaticMeshSectionAreaWeightedTriangleSamplerBuffer AreaWeightedSectionSamplersBuffer;

	/** Default constructor. Add a reference if not stored with a TRefCountPtr */
	UE_API FStaticMeshLODResources(bool bAddRef = true);

	UE_API ~FStaticMeshLODResources();

	template <typename TBatcher>
	void ReleaseRHIForStreaming(TBatcher& Batcher)
	{
		VertexBuffers.StaticMeshVertexBuffer.ReleaseRHIForStreaming(Batcher);
		VertexBuffers.PositionVertexBuffer.ReleaseRHIForStreaming(Batcher);
		VertexBuffers.ColorVertexBuffer.ReleaseRHIForStreaming(Batcher);

		IndexBuffer.ReleaseRHIForStreaming(Batcher);
		DepthOnlyIndexBuffer.ReleaseRHIForStreaming(Batcher);

		if (AdditionalIndexBuffers)
		{
			AdditionalIndexBuffers->ReversedIndexBuffer.ReleaseRHIForStreaming(Batcher);
			AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.ReleaseRHIForStreaming(Batcher);
			AdditionalIndexBuffers->WireframeIndexBuffer.ReleaseRHIForStreaming(Batcher);
		}
	}

	/** Initializes all rendering resources. */
	UE_API void InitResources(const FStaticMeshLODInitParams& Params);

	/** Releases all rendering resources. */
	UE_API void ReleaseResources();

	/** Owner is the package object for the bulk data. */
	UE_API void Serialize(FArchive& Ar, UObject* Owner, int32 Idx, const FStaticMeshLODSerializeParams& Params);

	static UE_API uint8 GenerateClassStripFlags(bool bStripMinLodData, bool bStripRayTracingResources);

	/** True if r.SupportDepthOnlyIndexBuffers is set, so loaded LODs keep their depth-only index buffers. Exported for the editor tests. */
	static UE_API bool AreDepthOnlyIndexBuffersEnabled();

	/** True if r.SupportReversedIndexBuffers is set, so loaded LODs keep their reversed index buffers. Exported for the editor tests. */
	static UE_API bool AreReversedIndexBuffersEnabled();

	UE_API void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const;

#if RHI_RAYTRACING
	UE_API void SetupRayTracingGeometryInitializer(FRayTracingGeometryInitializer& Initializer, const FDebugName& DebugName, const FName& OwnerName) const;
#endif // RHI_RAYTRACING

	/** Get the estimated memory overhead of buffers marked as NeedsCPUAccess. */
	UE_API SIZE_T GetCPUAccessMemoryOverhead() const;

	/** Return the triangle count of this LOD. */
	UE_API int32 GetNumTriangles() const;

	/** Return the number of vertices in this LOD. */
	UE_API int32 GetNumVertices() const;

	UE_API int32 GetNumTexCoords() const;

private:
	enum EClassDataStripFlag : uint8
	{
		CDSF_AdjacencyData_DEPRECATED = 1,
		CDSF_MinLodData = 2,
		CDSF_ReversedIndexBuffer = 4,
		CDSF_RayTracingResources = 8
	};

	/**
	 * Due to discard on load, size of an static mesh LOD is not known at cook time and
	 * this struct is used to keep track of all the information needed to compute LOD size
	 * at load time
	 */
	struct FStaticMeshBuffersSize
	{
		uint32 SerializedBuffersSize = 0;
		uint32 DepthOnlyIBSize       = 0;
		uint32 ReversedIBsSize       = 0;

		void Clear()
		{
			SerializedBuffersSize = 0;
			DepthOnlyIBSize = 0;
			ReversedIBsSize = 0;
		}

		UE_API uint32 CalcBuffersSize() const;

		friend FArchive& operator<<(FArchive& Ar, FStaticMeshBuffersSize& Info)
		{
			Ar << Info.SerializedBuffersSize;
			Ar << Info.DepthOnlyIBSize;
			Ar << Info.ReversedIBsSize;
			return Ar;
		}
	};

	/** Compute the size of VertexBuffers and add the result to OutSize */
	static void AccumVertexBuffersSize(const FStaticMeshVertexBuffers& VertexBuffers, uint32& OutSize);

	/** Compute the size of IndexBuffer and add the result to OutSize */
	static void AccumIndexBufferSize(const FRawStaticIndexBuffer& IndexBuffer, uint32& OutSize);

	/** Compute the size of RayTracingGeometry and add the result to OutSize */
	static void AccumRayTracingGeometrySize(const FRayTracingGeometry& RayTracingGeometry, uint32& OutSize);

	/**
	 * Serialize vertex and index buffer data for this LOD
	 * OutBuffersSize - Size of all serialized data in bytes
	 */
	UE_API void SerializeBuffers(FArchive& Ar, bool bAllowCPUAccess, FName OwnerName, uint8 InStripFlags, FStaticMeshBuffersSize& OutBuffersSize);

	/**
	 * Serialize availability information such as bHasDepthOnlyIndices and size of buffers so it
	 * can be retrieved without loading in actual vertex or index data
	 */
	void SerializeAvailabilityInfo(FArchive& Ar);

	void ClearAvailabilityInfo();

	template <bool bIncrement>
	void UpdateIndexMemoryStats();

	template <bool bIncrement>
	void UpdateVertexMemoryStats() const;

	/** Exported for the editor tests. */
	UE_API void IncrementMemoryStats();

	/** Exported for the editor tests. */
	UE_API void DecrementMemoryStats();

	/** Discard loaded vertex and index data. Used when streaming out a LOD, or when a streaming request is cancelled. Exported for the editor tests. */
	UE_API void DiscardCPUData();

	friend class FStaticMeshLODResourcesTest;
	friend class FStaticMeshRenderData;
	friend class FStaticMeshStreamIn;
	friend class FStaticMeshStreamIn_IO;
	friend class FStaticMeshStreamOut;
#if WITH_EDITOR
	friend bool UE::StaticMesh::Private::CacheRenderDataBuild(FStaticMeshRenderData&, FStaticMeshRenderDataBuildData&, const ITargetPlatform*, UStaticMesh*, const FStaticMeshLODSettings&);
#endif
};

using FStaticMeshLODResourcesArray = TIndirectArray<FStaticMeshLODResources>;

#undef UE_API
