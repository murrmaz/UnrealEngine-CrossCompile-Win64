// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/AllowShrinking.h"
#include "Containers/Array.h"
#include "HAL/Platform.h"
#include "HAL/UnrealMemory.h"
#include "Math/NumericLimits.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AssertionMacros.h"
#include "Misc/CoreMiscDefines.h"
#include "Templates/Function.h"

#include <type_traits>
#include <utility>

// Insert-only hash tables for short-lived lookups in hot loops where TMap is too slow.
// Use TMap if you need Remove, stable element addresses, or large keys.
//
// - TFlatHashMap stores keys and values in the table. One key value is reserved and can't be added.
// - TFlatIndexTable stores only int32 indices into caller-owned data. Lookups take a function that compares keys.
//   It's faster than TFlatHashMap, but each batch of lookups needs an upper bound on its number of adds.
//
// Both use linear probing in a power-of-two table at most half full.

namespace UE
{
namespace Geometry
{

/**
 * @return a hash of Key with NumBits bits, for indexing a power-of-two table. NumBits is in [1, 32].
 * Multiplies Key by 2^64 / golden ratio and keeps the top bits.
 * Keys whose varying bits are all in the high 32 bits can cluster. Fold those into the low bits before hashing.
 */
inline uint32 FibonacciHash(uint64 Key, uint32 NumBits)
{
	checkSlow(NumBits >= 1 && NumBits <= 32);
	return uint32((Key * 0x9E3779B97F4A7C15ull) >> (64 - NumBits));
}

namespace Private
{
	/** @return log2 of the slot count for NumKeys keys. The count is a power of two, at least 16 and at least 2 * NumKeys. */
	inline uint32 FlatTableBitsFor(int32 NumKeys)
	{
		check(NumKeys >= 0 && NumKeys <= (1 << 29));
		return FMath::Max(4u, FMath::CeilLogTwo(uint32(FMath::Max(1, 2 * NumKeys))));
	}
}

/**
 * Hash table of int32 indices into caller-owned data, for finding the first index added with a given key.
 * Doesn't store keys. Pass each lookup the key's bits to hash, and a function that compares keys.
 *
 * Example, with keys in a Keys array:
 *   TFlatIndexTable<> Table;  // keeps its memory between batches
 *   TFlatIndexTable<>::FBatch Batch = Table.Begin(Keys.Num());
 *   // First is the first index added with the same key as Index, or Index if there was none
 *   const int32 First = Batch.FindOrAdd(uint64(Keys[Index]), Index, [&Keys, Index](int32 Other) { return Keys[Other] == Keys[Index]; });
 */
template<typename AllocatorType = FDefaultAllocator>
class TFlatIndexTable
{
public:
	class FBatch;

	/**
	 * Begins a new batch of lookups, clearing the table and reusing its memory.
	 * @param MaxNumAdds Upper bound on the number of indices the batch will add. At most 2^29.
	 */
	FBatch Begin(int32 MaxNumAdds)
	{
		return FBatch(Slots, MaxNumAdds);
	}

	/**
	 * A batch of lookups, started by Begin.
	 * Valid until the next Begin, or until the table is assigned to, moved or destroyed.
	 * Fastest when kept as a local variable.
	 */
	class FBatch
	{
	public:
		// Non-copyable, to keep a single count of the batch's adds
		FBatch(const FBatch&) = delete;
		FBatch& operator=(const FBatch&) = delete;

		/**
		 * @return the found index, or NewIndex if added
		 * @param KeyBits Bits of the key to hash. Equal keys must give equal bits.
		 * @param NewIndex Index to add if no key matches. At least 0.
		 * @param Matches bool(int32 Index). Called with indices already in the table. Return true if Index has the key to find.
		 */
		template<typename MatchFnType>
		int32 FindOrAdd(uint64 KeyBits, int32 NewIndex, MatchFnType&& Matches)
		{
			// One add over the limit gets through before this check. The table always has a free slot for it.
			check(NumAdded <= MaxNumAdds);
			checkSlow(NewIndex >= 0);
			for (uint32 Slot = FibonacciHash(KeyBits, TableBits); ; Slot = (Slot + 1) & SlotMask)
			{
				const int32 Index = SlotData[Slot];
				if (Index == INDEX_NONE)
				{
					++NumAdded;
					SlotData[Slot] = NewIndex;
					return NewIndex;
				}
				if (Matches(Index))
				{
					return Index;
				}
			}
		}

		/** @return the found index, or INDEX_NONE. Takes the same KeyBits and Matches as FindOrAdd. */
		template<typename MatchFnType>
		int32 Find(uint64 KeyBits, MatchFnType&& Matches) const
		{
			for (uint32 Slot = FibonacciHash(KeyBits, TableBits); ; Slot = (Slot + 1) & SlotMask)
			{
				const int32 Index = SlotData[Slot];
				if (Index == INDEX_NONE || Matches(Index))
				{
					return Index;
				}
			}
		}

		int32 Num() const
		{
			return NumAdded;
		}

	private:
		friend TFlatIndexTable;

		FBatch(TArray<int32, AllocatorType>& Slots, int32 InMaxNumAdds)
			: TableBits(Private::FlatTableBitsFor(InMaxNumAdds))
			, MaxNumAdds(InMaxNumAdds)
		{
			Slots.SetNumUninitialized(1 << TableBits, EAllowShrinking::No);
			// Fill through locals. Stores through SlotData could alias the members.
			int32* const Data = Slots.GetData();
			const uint32 Mask = uint32(Slots.Num() - 1);
			for (uint32 Slot = 0; Slot <= Mask; ++Slot)
			{
				Data[Slot] = INDEX_NONE;
			}
			SlotData = Data;
			SlotMask = Mask;
		}

		int32* SlotData = nullptr;
		uint32 SlotMask = 0;
		uint32 TableBits = 0;
		int32 NumAdded = 0;
		int32 MaxNumAdds = 0;
	};

private:
	TArray<int32, AllocatorType> Slots;
};

/** Key functions for TFlatHashMap with integer keys */
template<typename KeyType>
struct TFlatHashMapKeyFuncs
{
	static_assert(std::is_integral_v<KeyType>, "Provide key functions for non-integer keys");

	/** Key reserved to mark unused table entries. Can't be added to the map. */
	static constexpr KeyType EmptyKey = TNumericLimits<KeyType>::Max();

	/** @return the bits of Key to hash. Equal keys must give equal bits. */
	static uint64 GetKeyBits(KeyType Key)
	{
		return uint64(Key);
	}

	static bool Matches(KeyType A, KeyType B)
	{
		return A == B;
	}
};

/**
 * Insert-only hash map that stores small, trivially copyable keys and values in its table.
 * KeyFuncs::EmptyKey is reserved and can't be added.
 * Reset keeps the allocation, for reusing one map across batches.
 *
 * For non-integer keys, pass a KeyFuncs with the same members as TFlatHashMapKeyFuncs.
 */
template<typename KeyType, typename ValueType, typename KeyFuncs = TFlatHashMapKeyFuncs<KeyType>, typename AllocatorType = FDefaultAllocator>
class TFlatHashMap
{
	static_assert(std::is_trivially_copyable_v<KeyType> && std::is_trivially_copyable_v<ValueType>, "TFlatHashMap holds trivially copyable keys and values");

public:
	TFlatHashMap() = default;
	// GrowSlots is scratch and isn't copied
	TFlatHashMap(const TFlatHashMap& Other)
		: Slots(Other.Slots)
		, NumEntries(Other.NumEntries)
		, TableBits(Other.TableBits)
	{
	}

	TFlatHashMap& operator=(const TFlatHashMap& Other)
	{
		if (this != &Other)
		{
			Slots = Other.Slots;
			NumEntries = Other.NumEntries;
			TableBits = Other.TableBits;
		}
		return *this;
	}

	/** Leaves Other empty */
	TFlatHashMap(TFlatHashMap&& Other)
		: Slots(MoveTemp(Other.Slots))
		, GrowSlots(MoveTemp(Other.GrowSlots))
		, NumEntries(Other.NumEntries)
		, TableBits(Other.TableBits)
	{
		Other.NumEntries = 0;
		Other.TableBits = 0;
	}

	/** Leaves Other empty */
	TFlatHashMap& operator=(TFlatHashMap&& Other)
	{
		if (this != &Other)
		{
			Slots = MoveTemp(Other.Slots);
			GrowSlots = MoveTemp(Other.GrowSlots);
			NumEntries = Other.NumEntries;
			TableBits = Other.TableBits;
			Other.NumEntries = 0;
			Other.TableBits = 0;
		}
		return *this;
	}

	/**
	 * Clears entries without freeing memory.
	 * @param ExpectedNum Reserves room for at least this many entries, up to 2^29
	 */
	void Reset(int32 ExpectedNum = 0)
	{
		NumEntries = 0;
		SetTableSize(Private::FlatTableBitsFor(ExpectedNum));
	}

	int32 Num() const
	{
		return NumEntries;
	}

	bool IsEmpty() const
	{
		return NumEntries == 0;
	}

	SIZE_T GetAllocatedSize() const
	{
		return Slots.GetAllocatedSize() + GrowSlots.GetAllocatedSize();
	}

	/** @return the value for Key, or nullptr */
	const ValueType* Find(const KeyType& Key) const
	{
		if (NumEntries == 0)
		{
			return nullptr;
		}
		const FSlot& Slot = Slots[FindSlot(Key)];
		return IsEmptySlot(Slot) ? nullptr : &Slot.Value;
	}

	ValueType* Find(const KeyType& Key)
	{
		return const_cast<ValueType*>(std::as_const(*this).Find(Key));
	}

	bool Contains(const KeyType& Key) const
	{
		return Find(Key) != nullptr;
	}

	/**
	 * @return the value for Key, adding Key with NewValue first if it isn't in the map.
	 * The reference is valid until the next add.
	 * @param bOutAdded True if Key was added
	 */
	ValueType& FindOrAdd(const KeyType& Key, const ValueType& NewValue, bool& bOutAdded)
	{
		check(!KeyFuncs::Matches(Key, KeyFuncs::EmptyKey));
		int32 SlotIdx = Slots.IsEmpty() ? INDEX_NONE : FindSlot(Key);
		if (SlotIdx != INDEX_NONE && !IsEmptySlot(Slots[SlotIdx]))
		{
			bOutAdded = false;
			return Slots[SlotIdx].Value;
		}

		// Copy the arguments, then set bOutAdded, before Grow reallocates the table.
		// All three may refer into the table, and Key and NewValue may refer to bOutAdded.
		const FSlot NewSlot{ Key, NewValue };
		bOutAdded = true;
		if (2 * (NumEntries + 1) > Slots.Num())
		{
			Grow();
			SlotIdx = FindSlot(NewSlot.Key);
		}
		Slots[SlotIdx] = NewSlot;
		++NumEntries;
		return Slots[SlotIdx].Value;
	}

	ValueType& FindOrAdd(const KeyType& Key, const ValueType& NewValue)
	{
		bool bAdded;
		return FindOrAdd(Key, NewValue, bAdded);
	}

	/** Calls Visit for every entry, in arbitrary but deterministic order */
	void ForEach(TFunctionRef<void(const KeyType& Key, ValueType& Value)> Visit)
	{
		for (FSlot& Slot : Slots)
		{
			if (!IsEmptySlot(Slot))
			{
				Visit(Slot.Key, Slot.Value);
			}
		}
	}

private:
	struct FSlot
	{
		KeyType Key;
		ValueType Value;
	};

	static bool IsEmptySlot(const FSlot& Slot)
	{
		return KeyFuncs::Matches(Slot.Key, KeyFuncs::EmptyKey);
	}

	void SetTableSize(uint32 NewTableBits)
	{
		TableBits = NewTableBits;
		Slots.SetNumUninitialized(1 << TableBits, EAllowShrinking::No);
		FSlot* SlotData = Slots.GetData();
		const int32 NumSlots = Slots.Num();
		for (int32 SlotIdx = 0; SlotIdx < NumSlots; ++SlotIdx)
		{
			SlotData[SlotIdx].Key = KeyFuncs::EmptyKey;
		}
	}

	/** @return the index of the slot with Key, or of the empty slot to add Key in if it's not in the table */
	int32 FindSlot(const KeyType& Key) const
	{
		checkSlow(!Slots.IsEmpty());
		const FSlot* SlotData = Slots.GetData();
		const uint32 SlotMask = uint32(Slots.Num() - 1);
		uint32 SlotIdx = FibonacciHash(KeyFuncs::GetKeyBits(Key), TableBits);
		while (!IsEmptySlot(SlotData[SlotIdx]) && !KeyFuncs::Matches(SlotData[SlotIdx].Key, Key))
		{
			SlotIdx = (SlotIdx + 1) & SlotMask;
		}
		return int32(SlotIdx);
	}

	/** Doubles the table and re-inserts every entry */
	void Grow()
	{
		// Copy the old table into GrowSlots and resize Slots in place. Both keep their allocations across Reset.
		const int32 NumOldSlots = Slots.Num();
		GrowSlots.SetNumUninitialized(NumOldSlots, EAllowShrinking::No);
		FMemory::Memcpy(GrowSlots.GetData(), Slots.GetData(), sizeof(FSlot) * NumOldSlots);
		SetTableSize(FMath::Max(Private::FlatTableBitsFor(NumEntries + 1), TableBits + 1));
		const FSlot* OldSlotData = GrowSlots.GetData();
		for (int32 OldIdx = 0; OldIdx < NumOldSlots; ++OldIdx)
		{
			if (!IsEmptySlot(OldSlotData[OldIdx]))
			{
				Slots[FindSlot(OldSlotData[OldIdx].Key)] = OldSlotData[OldIdx];
			}
		}
	}

	TArray<FSlot, AllocatorType> Slots;
	/** Copy of the table while Grow reinserts it */
	TArray<FSlot, AllocatorType> GrowSlots;
	int32 NumEntries = 0;
	uint32 TableBits = 0;
};

} // end namespace UE::Geometry
} // end namespace UE
