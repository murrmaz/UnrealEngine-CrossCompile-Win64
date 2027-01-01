// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/DynamicRHIResourceArray.h"
#include "RenderResource.h"

#define UE_API RENDERASSETS_API

class FPositionVertexBuffer;
class FRawStaticIndexBuffer16or32Interface;
class FRHIResourceReplaceBatcher;
class FRHIShaderResourceView;

namespace SkeletalMeshHalfEdgeUtility
{
	UE_API void BuildHalfEdgeBuffers(const FRawStaticIndexBuffer16or32Interface& IndexBuffer, const FPositionVertexBuffer& VertexBuffer, TResourceArray<int32>& OutVertexToEdge, TResourceArray<int32>& OutEdgeToTwinEdge);
}

/*
 * Render resource containing the half edge buffers.
 */
class FSkeletalMeshHalfEdgeBuffer : public FRenderResource
{
public:
	/** Builds the half edge data from the mesh's triangles. The index and vertex buffers must have their CPU data. */
	UE_API void Init(const FRawStaticIndexBuffer16or32Interface& IndexBuffer, const FPositionVertexBuffer& VertexBuffer);

	/** Init from externally built half edge data. */
	UE_API void Init(TResourceArray<int32>&& InVertexToEdge, TResourceArray<int32>&& InEdgeToTwinEdge);

	struct FRHIInfo
	{
		FBufferRHIRef VertexToEdgeBufferRHI;
		FBufferRHIRef EdgeToTwinEdgeBufferRHI;
	};

	UE_API FRHIInfo CreateRHIBuffer(FRHICommandListBase& RHICmdList);

	UE_API void InitRHIForStreaming(FRHIInfo RHIInfo, FRHIResourceReplaceBatcher& Batcher);
	UE_API void ReleaseRHIForStreaming(FRHIResourceReplaceBatcher& Batcher);

	UE_API void InitRHI(FRHICommandListBase& RHICmdList) override;

	UE_API void ReleaseRHI() override;

	UE_API bool IsCPUDataValid() const;

	UE_API bool IsReadyForRendering() const;

	UE_API void CleanUp();

	UE_API int32 GetResourceSize() const;

	UE_API void Serialize(FArchive& Ar);

	friend FArchive& operator<<(FArchive& Ar, FSkeletalMeshHalfEdgeBuffer& HalfEdgeBuffer)
	{
		HalfEdgeBuffer.Serialize(Ar);
		return Ar;
	}

	FRHIShaderResourceView* GetVertexToEdgeBufferSRV() const
	{
		return VertexToEdgeBufferSRV;
	}

	FRHIShaderResourceView* GetEdgeToTwinEdgeBufferSRV() const
	{
		return EdgeToTwinEdgeBufferSRV;
	}

	UE_API FSkeletalMeshHalfEdgeBuffer();
	UE_API ~FSkeletalMeshHalfEdgeBuffer();

private:
	uint32 GetMinBufferSize() const;

	TResourceArray<int32> VertexToEdgeData;
	TResourceArray<int32> EdgeToTwinEdgeData;

	FBufferRHIRef VertexToEdgeBufferRHI;
	FShaderResourceViewRHIRef VertexToEdgeBufferSRV;
	FBufferRHIRef EdgeToTwinEdgeBufferRHI;
	FShaderResourceViewRHIRef EdgeToTwinEdgeBufferSRV;
};

#undef UE_API
