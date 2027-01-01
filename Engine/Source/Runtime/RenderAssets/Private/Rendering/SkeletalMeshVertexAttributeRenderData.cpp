// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshVertexAttributeRenderData.h"

#include "Rendering/SkeletalMeshAttributeVertexBuffer.h"
#include "RenderingThread.h"

FSkeletalMeshVertexAttributeRenderData::~FSkeletalMeshVertexAttributeRenderData()
{
	for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
	{
		delete BufferItem.Value;
	}
}


void FSkeletalMeshVertexAttributeRenderData::AddAttribute(
	const FName InName,
	const EPixelFormat InPixelFormat,
	const int32 InNumVertices,
	const int32 InComponentCount,
	const TArray<float>& InValues
	)
{
	check(InComponentCount >= 1 && InComponentCount <= 4);

	FSkeletalMeshAttributeVertexBuffer* Buffer;
	if (Buffers.Contains(InName))
	{
		Buffer = Buffers[InName];
	}
	else
	{
		Buffer = Buffers.Add(InName, new FSkeletalMeshAttributeVertexBuffer);
	}

	Buffer->Init(InPixelFormat, InNumVertices, InComponentCount, InValues);
}


FSkeletalMeshAttributeVertexBuffer* FSkeletalMeshVertexAttributeRenderData::GetAttributeBuffer(FName InName) const
{
	FSkeletalMeshAttributeVertexBuffer* const* BufferPtr = Buffers.Find(InName);
	return BufferPtr ? *BufferPtr : nullptr;
}

void FSkeletalMeshVertexAttributeRenderData::InitResources()
{
	check(IsInGameThread());
	for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
	{
		BeginInitResource(BufferItem.Value);
	}
}

void FSkeletalMeshVertexAttributeRenderData::ReleaseResources()
{
	check(IsInGameThread());
	for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
	{
		BeginReleaseResource(BufferItem.Value);
	}
}


void FSkeletalMeshVertexAttributeRenderData::CleanUp()
{
	for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
	{
		BufferItem.Value->CleanUp();
	}
}


int32 FSkeletalMeshVertexAttributeRenderData::GetResourceSize() const
{
	int32 Size = 0;
	for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
	{
		Size += BufferItem.Value->GetResourceSize();
	}
	return Size;
}

void FSkeletalMeshVertexAttributeRenderData::Serialize(FArchive& Ar)
{
	if (Ar.IsLoading())
	{
		static const FName BufferResourceName("FSkeletalMeshVertexAttributeRenderData.FSkeletalMeshAttributeVertexBuffer");

		int32 Count;
		Ar << Count;
		for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
		{
			delete BufferItem.Value;
		}
		Buffers.Reset();
		for (int32 Index = 0; Index < Count && !Ar.IsError(); Index++)
		{
			FName Name;
			Ar << Name;
			FSkeletalMeshAttributeVertexBuffer* Buffer = new FSkeletalMeshAttributeVertexBuffer;
			Buffer->Serialize(Ar);
			Buffers.Add(Name, Buffer);
			Buffer->SetResourceName(BufferResourceName);
		}
	}
	else
	{
		int32 Count = Buffers.Num();
		Ar << Count;
		for (const TTuple<FName, FSkeletalMeshAttributeVertexBuffer*>& BufferItem: Buffers)
		{
			FName Name = BufferItem.Key;
			Ar << Name;
			BufferItem.Value->Serialize(Ar);
		}
	}
}
