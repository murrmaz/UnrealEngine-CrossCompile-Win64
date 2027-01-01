// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "PixelFormat.h"
#include "UObject/NameTypes.h"

#define UE_API RENDERASSETS_API

class FSkeletalMeshAttributeVertexBuffer;

/** The vertex attribute buffers of one skeletal mesh LOD, by attribute name. */
struct FSkeletalMeshVertexAttributeRenderData
{
	UE_API ~FSkeletalMeshVertexAttributeRenderData();

	/**
	 * Adds or replaces the buffer of an attribute.
	 * @param InPixelFormat	Format of one component: PF_R8, PF_R16F or PF_R32_FLOAT
	 * @param InValues		InComponentCount values per vertex
	 */
	UE_API void AddAttribute(
		const FName InName,
		const EPixelFormat InPixelFormat,
		const int32 InNumVertices,
		const int32 InComponentCount,
		const TArray<float>& InValues
		);

	UE_API FSkeletalMeshAttributeVertexBuffer* GetAttributeBuffer(FName InName) const;

	UE_API void InitResources();
	UE_API void ReleaseResources();
	UE_API void CleanUp();
	UE_API int32 GetResourceSize() const;

	UE_API void Serialize(FArchive& Ar);

	friend FArchive& operator<<(FArchive& Ar, FSkeletalMeshVertexAttributeRenderData& RenderData)
	{
		RenderData.Serialize(Ar);
		return Ar;
	}

private:
	TMap<FName, FSkeletalMeshAttributeVertexBuffer*> Buffers;
};

#undef UE_API
