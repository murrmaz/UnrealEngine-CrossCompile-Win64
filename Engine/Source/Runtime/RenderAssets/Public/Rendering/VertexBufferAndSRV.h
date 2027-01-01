// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RHIResources.h"

/** Struct to pool the vertex buffer & SRV together */
struct FVertexBufferAndSRV
{
	FVertexBufferAndSRV() = default;

	FVertexBufferAndSRV(FVertexBufferAndSRV&& RHS)
	{
		*this = MoveTemp(RHS);
	}

	FVertexBufferAndSRV& operator=(FVertexBufferAndSRV&& RHS)
	{
		VertexBufferRHI = MoveTemp(RHS.VertexBufferRHI);
		VertexBufferSRV = MoveTemp(RHS.VertexBufferSRV);
		Size = RHS.Size;
		return *this;
	}

	FVertexBufferAndSRV(const FVertexBufferAndSRV& RHS)
	{
		*this = RHS;
	}

	FVertexBufferAndSRV& operator=(const FVertexBufferAndSRV& RHS)
	{
		VertexBufferRHI = RHS.VertexBufferRHI;
		VertexBufferSRV = RHS.VertexBufferSRV;
		Size = RHS.Size;
		return *this;
	}

	void SafeRelease()
	{
		VertexBufferRHI.SafeRelease();
		VertexBufferSRV.SafeRelease();
		Size = 0;
	}

	FBufferRHIRef VertexBufferRHI;
	FShaderResourceViewRHIRef VertexBufferSRV;
	uint32 Size = 0;
};

/**
 * Helper function to test whether the buffer is valid.
 * @param Buffer Buffer to test
 * @returns True if the buffer is valid otherwise false
 */
inline bool IsValidRef(const FVertexBufferAndSRV& Buffer)
{
	return IsValidRef(Buffer.VertexBufferRHI) && IsValidRef(Buffer.VertexBufferSRV);
}
