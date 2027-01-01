// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "PixelFormat.h"
#include "RenderResource.h"
#include "Rendering/SkeletalMeshVertexData.h"
#include "Rendering/VertexBufferAndSRV.h"

#define UE_API RENDERASSETS_API

class FSkeletalMeshAttributeVertexBuffer :
	public FRenderResource
{
public:
	UE_API virtual ~FSkeletalMeshAttributeVertexBuffer() override;

	UE_API void Init(
		const EPixelFormat InPixelFormat,
		const int32 InNumVertices,
		const int32 InComponentCount,
		TConstArrayView<float> InValues
		);

	FRHIShaderResourceView* GetSRV() const
	{
		return ValueBuffer.VertexBufferSRV;
	}

	UE_API int32 GetResourceSize() const;
	UE_API void CleanUp();

	UE_API virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
	UE_API virtual void ReleaseRHI() override;
	virtual FString GetFriendlyName() const override { return TEXT("SkeletalMeshAttributeVertexBuffer"); }

	friend FArchive& operator<<(FArchive& Ar, FSkeletalMeshAttributeVertexBuffer& Data)
	{
		Data.Serialize(Ar);
		return Ar;
	}

	UE_API void Serialize(FArchive& Ar);

	struct FCPUData
	{
		FSkeletalMeshVertexDataInterface* Data = nullptr;
		int32 PixelFormat = PF_Unknown;
	};

	FCPUData GetCPUData() const
	{
		FCPUData Out;
		Out.Data = ValueData;
		Out.PixelFormat = PixelFormat;
		return Out;
	}

private:
	void Allocate();
	void SetData(TConstArrayView<float> InValues);

	FVertexBufferAndSRV ValueBuffer;
	FSkeletalMeshVertexDataInterface *ValueData = nullptr;

	int32 ComponentCount = 0;
	int32 PixelFormat = PF_Unknown;
	int32 ComponentStride = 0;
};

#undef UE_API
