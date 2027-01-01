// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "PackedNormal.h"
#include "Components.h"
#include "Containers/DynamicRHIResourceArray.h"
#include "Rendering/StaticMeshVertexBuffer.h"
#include "RenderMath.h"
#include "Rendering/SkeletalMeshVertexData.h"

struct FSoftSkinVertex;

/**
* Base vertex data for GPU skinned skeletal meshes
*	make sure to update GpuSkinCacheCommon.usf if the member sizes/order change!
*/
struct TGPUSkinVertexBase
{
	// Tangent, U-direction
	FPackedNormal	TangentX;
	// Normal
	FPackedNormal	TangentZ;

	inline FVector3f GetTangentY() const
	{
		return FVector3f(GenerateYAxis(TangentX, TangentZ));
	}

	/** Serializer */
	void Serialize(FArchive& Ar);
};

/**
* 16 bit UV version of skeletal mesh vertex
*	make sure to update GpuSkinCacheCommon.usf if the member sizes/order change!
*/
template<uint32 InNumTexCoords>
struct TGPUSkinVertexFloat16Uvs : public TGPUSkinVertexBase
{
	constexpr static uint32 NumTexCoords = InNumTexCoords;
	constexpr static EStaticMeshVertexUVType StaticMeshVertexUVType = EStaticMeshVertexUVType::Default;

	/** full float position **/
	FVector3f			Position;
	/** half float UVs */
	FVector2DHalf	UVs[NumTexCoords];

	/**
	* Serializer
	*
	* @param Ar - archive to serialize with
	* @param V - vertex to serialize
	* @return archive that was used
	*/
	friend FArchive& operator<<(FArchive& Ar, TGPUSkinVertexFloat16Uvs& V)
	{
		V.Serialize(Ar);
		Ar << V.Position;

		for (uint32 UVIndex = 0; UVIndex < NumTexCoords; UVIndex++)
		{
			Ar << V.UVs[UVIndex];
		}
		return Ar;
	}
};

/**
* 32 bit UV version of skeletal mesh vertex
*	make sure to update GpuSkinCacheCommon.usf if the member sizes/order change!
*/
template<uint32 InNumTexCoords>
struct TGPUSkinVertexFloat32Uvs : public TGPUSkinVertexBase
{
	constexpr static uint32 NumTexCoords = InNumTexCoords;
	constexpr static EStaticMeshVertexUVType StaticMeshVertexUVType = EStaticMeshVertexUVType::HighPrecision;

	/** full float position **/
	FVector3f			Position;
	/** full float UVs */
	FVector2f UVs[NumTexCoords];

	/**
	* Serializer
	*
	* @param Ar - archive to serialize with
	* @param V - vertex to serialize
	* @return archive that was used
	*/
	friend FArchive& operator<<(FArchive& Ar, TGPUSkinVertexFloat32Uvs& V)
	{
		V.Serialize(Ar);
		Ar << V.Position;

		for (uint32 UVIndex = 0; UVIndex < NumTexCoords; UVIndex++)
		{
			Ar << V.UVs[UVIndex];
		}
		return Ar;
	}
};

