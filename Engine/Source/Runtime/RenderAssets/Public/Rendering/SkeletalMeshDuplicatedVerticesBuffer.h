// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RenderResource.h"
#include "Rendering/SkeletalMeshVertexData.h"
#include "Rendering/VertexBufferAndSRV.h"

#define UE_API RENDERASSETS_API

struct FIndexLengthPair
{
    uint32 Length;
    uint32 Index;

    /**
    * Serializer
    *
    * @param Ar - archive to serialize with
    * @param V - vertex to serialize
    * @return archive that was used
    */
    friend FArchive& operator<<(FArchive& Ar, FIndexLengthPair& V)
    {
        Ar << V.Length
            << V.Index;
        return Ar;
    }
};
template<> struct TCanBulkSerialize<FIndexLengthPair> { enum { Value = true }; };

class FDuplicatedVerticesBuffer : public FRenderResource
{
public:
    FVertexBufferAndSRV DuplicatedVerticesIndexBuffer;
    FVertexBufferAndSRV LengthAndIndexDuplicatedVerticesIndexBuffer;

    TSkeletalMeshVertexData<uint32> DupVertData;
    TSkeletalMeshVertexData<FIndexLengthPair> DupVertIndexData;

    bool bHasOverlappingVertices;

    FDuplicatedVerticesBuffer()
#if WITH_EDITOR
	// Keep CPU copy in editor for geometry operations
	: DupVertData(true), DupVertIndexData(true)
#else
	: DupVertData(false), DupVertIndexData(false)
#endif
	, bHasOverlappingVertices(false) {}

    /** Destructor. */
	virtual ~FDuplicatedVerticesBuffer() = default;

	UE_API void Init(const int32 NumVertices, const TMap<int32, TArray<int32>>& OverlappingVertices);

	void ReleaseCPUResources()
	{
		DupVertData.Discard();
		DupVertIndexData.Discard();
	}

	// FRenderResource interface.
	UE_API virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
	UE_API virtual void ReleaseRHI() override;
	virtual FString GetFriendlyName() const override { return TEXT("FDuplicatedVerticesBuffer"); }

	friend FArchive& operator<<(FArchive& Ar, FDuplicatedVerticesBuffer& Data)
	{
		Ar << Data.DupVertData;
		Ar << Data.DupVertIndexData;

		return Ar;
	}
};

#undef UE_API
