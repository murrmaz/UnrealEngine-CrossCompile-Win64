// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshDuplicatedVerticesBuffer.h"

#include "RHICommandList.h"

void FDuplicatedVerticesBuffer::Init(const int32 NumVertices, const TMap<int32, TArray<int32>>& OverlappingVertices)
{
	int32 NumDups = 0;
	for (auto Iter = OverlappingVertices.CreateConstIterator(); Iter; ++Iter)
	{
		const TArray<int32>& Array = Iter.Value();
		NumDups += Array.Num();
	}

	DupVertData.ResizeBuffer(NumDups ? NumDups : 1);
	DupVertIndexData.ResizeBuffer(NumVertices ? NumVertices : 1);

	uint8* VertData = DupVertData.GetDataPointer();
	uint32 VertStride = DupVertData.GetStride();
	check(VertStride == sizeof(uint32));

	uint8* IndexData = DupVertIndexData.GetDataPointer();
	uint32 IndexStride = DupVertIndexData.GetStride();
	check(IndexStride == sizeof(FIndexLengthPair));

	if (NumDups)
	{
		int32 SubIndex = 0;
		for (int32 Index = 0; Index < NumVertices; ++Index)
		{
			const TArray<int32>* Array = OverlappingVertices.Find(Index);
			FIndexLengthPair NewEntry;
			NewEntry.Length = (Array) ? Array->Num() : 0;
			NewEntry.Index = SubIndex;
			*((FIndexLengthPair*)(IndexData + Index * IndexStride)) = NewEntry;
			if (Array)
			{
				for (const int32 OverlappingVert : *Array)
				{
					*((uint32*)(VertData + SubIndex * VertStride)) = OverlappingVert;
					SubIndex++;
				}
			}
		}
		check(SubIndex == NumDups);
		bHasOverlappingVertices = true;
	}
	else
	{
		FMemory::Memzero(IndexData, NumVertices * sizeof(FIndexLengthPair));
		FMemory::Memzero(VertData, sizeof(uint32));
	}
}

void FDuplicatedVerticesBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	const static FLazyName DuplicatedVerticesBuffeName(TEXT("FDuplicatedVerticesBuffer"));
	{
		FResourceArrayInterface* ResourceArray = DupVertData.GetResourceArray();
		check(ResourceArray->GetResourceDataSize() > 0);

		const FRHIBufferCreateDesc Desc =
			FRHIBufferCreateDesc::CreateVertex(TEXT("DuplicatedVerticesIndexBuffer"), ResourceArray->GetResourceDataSize())
			.AddUsage(BUF_Static | BUF_ShaderResource)
			.SetClassName(DuplicatedVerticesBuffeName)
			.SetOwnerName(GetOwnerName())
			.SetInitActionResourceArray(ResourceArray)
			.DetermineInitialState();

		DuplicatedVerticesIndexBuffer.VertexBufferRHI = RHICmdList.CreateBuffer(Desc);
		DuplicatedVerticesIndexBuffer.VertexBufferSRV = RHICmdList.CreateShaderResourceView(
			DuplicatedVerticesIndexBuffer.VertexBufferRHI,
			FRHIViewDesc::CreateBufferSRV()
				.SetType(FRHIViewDesc::EBufferType::Typed)
				.SetFormat(PF_R32_UINT));
	}

	{
		FResourceArrayInterface* ResourceArray = DupVertIndexData.GetResourceArray();
		check(ResourceArray->GetResourceDataSize() > 0);

		const FRHIBufferCreateDesc Desc =
			FRHIBufferCreateDesc::CreateVertex(TEXT("LengthAndIndexDuplicatedVerticesIndexBuffer"), ResourceArray->GetResourceDataSize())
			.AddUsage(BUF_Static | BUF_ShaderResource)
			.SetClassName(DuplicatedVerticesBuffeName)
			.SetOwnerName(GetOwnerName())
			.SetInitActionResourceArray(ResourceArray)
			.DetermineInitialState();

		LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferRHI = RHICmdList.CreateBuffer(Desc);
		LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferSRV = RHICmdList.CreateShaderResourceView(
			LengthAndIndexDuplicatedVerticesIndexBuffer.VertexBufferRHI,
			FRHIViewDesc::CreateBufferSRV()
				.SetType(FRHIViewDesc::EBufferType::Typed)
				.SetFormat(PF_R32_UINT));
	}
}

void FDuplicatedVerticesBuffer::ReleaseRHI()
{
	DuplicatedVerticesIndexBuffer.SafeRelease();
	LengthAndIndexDuplicatedVerticesIndexBuffer.SafeRelease();
}
