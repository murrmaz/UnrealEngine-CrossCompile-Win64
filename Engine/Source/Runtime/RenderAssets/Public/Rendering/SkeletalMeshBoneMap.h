// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoneIndices.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Templates/RefCounting.h"

#define UE_API RENDERASSETS_API

/** Immutable ref-counted bone index map shared across sections and LODs. */
class FSkelMeshBoneMap
{
	struct FStorage : public TRefCountingMixin<FStorage>
	{
		TArray<FBoneIndexType> Bones;
	};

	TRefCountPtr<FStorage> Storage;

	static TRefCountPtr<FStorage> CreateStorage(TConstArrayView<FBoneIndexType> InBones)
	{
		if (InBones.IsEmpty())
		{
			return {};
		}

		TRefCountPtr<FStorage> Result(new FStorage());
		Result->Bones.Append(InBones.GetData(), InBones.Num());
		return Result;
	}

	static TRefCountPtr<FStorage> CreateStorage(TArray<FBoneIndexType>&& InBones)
	{
		if (InBones.IsEmpty())
		{
			return {};
		}

		TRefCountPtr<FStorage> Result(new FStorage());
		Result->Bones = MoveTemp(InBones);
		return Result;
	}

public:
	using ElementType = FBoneIndexType;
	using SizeType = int32;

	FSkelMeshBoneMap() = default;
	FSkelMeshBoneMap(const FSkelMeshBoneMap&) = default;
	FSkelMeshBoneMap(FSkelMeshBoneMap&&) = default;
	~FSkelMeshBoneMap() = default;

	explicit FSkelMeshBoneMap(TConstArrayView<FBoneIndexType> InBones)
		: Storage(CreateStorage(InBones))
	{
	}

	explicit FSkelMeshBoneMap(TArray<FBoneIndexType>&& InBones)
		: Storage(CreateStorage(MoveTemp(InBones)))
	{
	}

	FSkelMeshBoneMap& operator=(const FSkelMeshBoneMap&) = default;
	FSkelMeshBoneMap& operator=(FSkelMeshBoneMap&&) = default;

	const FBoneIndexType* GetData() const
	{
		return Storage.IsValid() ? Storage->Bones.GetData() : nullptr;
	}

	int32 Num() const
	{
		return Storage.IsValid() ? Storage->Bones.Num() : 0;
	}

	bool IsEmpty() const
	{
		return Num() == 0;
	}

	bool IsValidIndex(int32 Index) const
	{
		return Index >= 0 && Index < Num();
	}

	FBoneIndexType operator[](int32 Index) const
	{
		check(IsValidIndex(Index));
		return Storage->Bones[Index];
	}

	const FBoneIndexType* begin() const
	{
		return GetData();
	}

	const FBoneIndexType* end() const
	{
		return GetData() + Num();
	}

	bool Contains(FBoneIndexType BoneIndex) const
	{
		return Find(BoneIndex) != INDEX_NONE;
	}

	int32 Find(FBoneIndexType BoneIndex) const
	{
		return Storage.IsValid() ? Storage->Bones.Find(BoneIndex) : INDEX_NONE;
	}

	bool operator==(const FSkelMeshBoneMap& Other) const
	{
		if (Storage.GetReference() == Other.Storage.GetReference())
		{
			return true;
		}

		const int32 Count = Num();
		if (Count != Other.Num())
		{
			return false;
		}

		return Count == 0 || FMemory::Memcmp(GetData(), Other.GetData(), static_cast<SIZE_T>(Count) * sizeof(FBoneIndexType)) == 0;
	}

	bool IsSharedWith(const FSkelMeshBoneMap& Other) const
	{
		return Storage.IsValid() && Storage.GetReference() == Other.Storage.GetReference();
	}

	void Reset()
	{
		Storage.SafeRelease();
	}

	SIZE_T GetAllocatedSize() const
	{
		return Storage.IsValid() ? sizeof(FStorage) + Storage->Bones.GetAllocatedSize() : 0;
	}

	UE_API friend FArchive& operator<<(FArchive& Ar, FSkelMeshBoneMap& BoneMap);
};

template <>
struct TIsContiguousContainer<FSkelMeshBoneMap>
{
	static constexpr bool Value = true;
};

#undef UE_API
