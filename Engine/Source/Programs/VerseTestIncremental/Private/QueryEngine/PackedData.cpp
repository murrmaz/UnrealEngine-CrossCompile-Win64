// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/PackedData.h"

#include "Algo/BinarySearch.h"
#include "Algo/Sort.h"
#include "Containers/Map.h"
#include "HAL/UnrealMemory.h"

static uint64 GetBlockSize(const FPackedBlock& Block)
{
	return Block.Count * Block.Type->Size;
}

FDataPacker::FDataPacker(const void* Root, const FPackedType& RootType, uint64 Count)
{
	AddBlock(static_cast<const uint8*>(Root), RootType, Count);

	// A scan adds what the block's values own as blocks
	for (int32 NumScanned = 0; NumScanned < Blocks.Num(); ++NumScanned)
	{
		const FPackedBlock Block = Blocks[NumScanned];
		if (Block.Type->Scan != nullptr)
		{
			Block.Type->Scan(FPackedDataScan{*this}, Block.Source, Block.Count);
		}
	}

	BlocksBySource.Reserve(Blocks.Num());
	for (int32 Index = 0; Index < Blocks.Num(); ++Index)
	{
		BlocksBySource.Add(Index);
	}
	Algo::Sort(BlocksBySource, [this](int32 A, int32 B) { return Blocks[A].Source < Blocks[B].Source; });

	for (int32 Index = 1; Index < BlocksBySource.Num(); ++Index)
	{
		const FPackedBlock& Before = Blocks[BlocksBySource[Index - 1]];
		checkf(Before.Source + GetBlockSize(Before) <= Blocks[BlocksBySource[Index]].Source, TEXT("Two blocks of packed data share memory: two owners of one value."));
	}
}

void FDataPacker::AddBlock(const uint8* Source, const FPackedType& Type, uint64 Count)
{
	check(Type.Alignment <= GMaxPackedAlignment);
	const uint64 PackedOffset = Align(PackedSize, static_cast<uint64>(Type.Alignment));
	Blocks.Add(FPackedBlock{Source, &Type, Count, PackedOffset});
	PackedSize = PackedOffset + Count * Type.Size;
}

const FPackedBlock* FDataPacker::FindBlock(const uint8* Address) const
{
	const int32 After = Algo::UpperBoundBy(BlocksBySource, Address, [this](int32 Index) { return Blocks[Index].Source; });
	if (After == 0)
	{
		return nullptr;
	}
	const FPackedBlock& Block = Blocks[BlocksBySource[After - 1]];
	return Address < Block.Source + GetBlockSize(Block) ? &Block : nullptr;
}

uint64 FDataPacker::GetPackedOffset(const uint8* Address) const
{
	const FPackedBlock* Block = FindBlock(Address);
	check(Block != nullptr);
	return Block->PackedOffset + static_cast<uint64>(Address - Block->Source);
}

void FDataPacker::Write(uint8* Packed) const
{
	check(IsAligned(Packed, GMaxPackedAlignment) || PackedSize < GMaxPackedAlignment);

	// Zeroed, so the bytes between blocks are
	FMemory::Memzero(Packed, PackedSize);

	for (const FPackedBlock& Block : Blocks)
	{
		FMemory::Memcpy(Packed + Block.PackedOffset, Block.Source, GetBlockSize(Block));
		if (Block.Type->ZeroPadding != nullptr)
		{
			Block.Type->ZeroPadding(Packed + Block.PackedOffset, Block.Count);
		}
	}

	const FPackedDataFix Fix{*this, Packed};
	for (const FPackedBlock& Block : Blocks)
	{
		if (Block.Type->Fix != nullptr)
		{
			Block.Type->Fix(Fix, Block.Source, Packed + Block.PackedOffset, Block.Count);
		}
	}
}

void FPackedDataScan::AddArray(const FOffsetArrayHeader& Array, const FPackedType& ItemType) const
{
	if (Array.Num > 0)
	{
		Packer.AddBlock(static_cast<const uint8*>(Array.Data.Resolve()), ItemType, static_cast<uint64>(Array.Num));
	}
}

void FPackedDataScan::AddSingle(const FOffsetPtrBits& Pointer, const FPackedType& TargetType) const
{
	if (const void* Target = Pointer.Resolve())
	{
		Packer.AddBlock(static_cast<const uint8*>(Target), TargetType, 1);
	}
}

void FPackedDataFix::FixArray(const FOffsetArrayHeader& Source, FOffsetArrayHeader& Packed) const
{
	// An array with no items packs as null, whatever memory it had
	Packed = FOffsetArrayHeader();
	if (Source.Num > 0)
	{
		const uint8* Items = PackedData + Packer.GetPackedOffset(static_cast<const uint8*>(Source.Data.Resolve()));
		Packed.Data.SetPackedDistance(Items - reinterpret_cast<const uint8*>(&Packed));
		Packed.Num = Source.Num;
		Packed.Max = Source.Num;
	}
}

void FPackedDataFix::FixSingle(const FOffsetPtrBits& Source, FOffsetPtrBits& Packed) const
{
	if (const void* Target = Source.Resolve())
	{
		const uint8* PackedTarget = PackedData + Packer.GetPackedOffset(static_cast<const uint8*>(Target));
		Packed.SetPackedDistance(PackedTarget - reinterpret_cast<const uint8*>(&Packed));
	}
}

void FPackedDataFix::FixRef(const FOffsetPtrBits& Source, FOffsetPtrBits& Packed) const
{
	if (const void* Target = Source.Resolve())
	{
		checkf(Packer.FindBlock(static_cast<const uint8*>(Target)) != nullptr, TEXT("A TOffsetRef points at a value that is not packed: no TOffsetPtr or TOffsetArray of the packed value owns it."));
		FixSingle(Source, Packed);
	}
}

TArray64<uint8> PackDataUntyped(const void* Root, const FPackedType& Type, uint64 Count)
{
	const FDataPacker Packer(Root, Type, Count);

	TArray64<uint8> Packed;
	Packed.SetNumUninitialized(static_cast<int64>(Packer.GetPackedSize()));
	Packer.Write(Packed.GetData());
	return Packed;
}

FQueryHash HashPackedSchemaUntyped(const FQueryHash& NessSchemaHash, const FPackedType& Type)
{
	static const ANSICHAR Tag[] = "Packed";

	FQueryHashBuilder Builder;
	Builder.Update(NessSchemaHash);
	Builder.Update(Tag, sizeof(Tag));
	const auto HashValue = [&Builder](uint64 Value)
	{
		Builder.Update(&Value, sizeof(Value));
	};

	// In the order they are first reached. A pointer is hashed as the index of its target, as types reach each other.
	TArray<const FPackedType*> Types;
	TMap<const FPackedType*, int32> IndexByType;
	const auto FindOrAdd = [&Types, &IndexByType](const FPackedType& Reached)
	{
		if (const int32* Index = IndexByType.Find(&Reached))
		{
			return *Index;
		}
		IndexByType.Add(&Reached, Types.Num());
		return Types.Add(&Reached);
	};
	FindOrAdd(Type);

	for (int32 Index = 0; Index < Types.Num(); ++Index)
	{
		const FPackedType& Reached = *Types[Index];
		HashValue(Reached.Size);
		HashValue(Reached.Alignment);
		HashValue(Reached.LayoutId);
		HashValue(Reached.NumPointers);
		for (uint32 PointerIndex = 0; PointerIndex < Reached.NumPointers; ++PointerIndex)
		{
			const FPackedPointer& Pointer = Reached.Pointers[PointerIndex];
			HashValue(Pointer.Offset);
			HashValue(static_cast<uint64>(Pointer.Kind));
			HashValue(static_cast<uint64>(FindOrAdd(Pointer.GetTarget())));
		}
	}
	return Builder.Finalize();
}
