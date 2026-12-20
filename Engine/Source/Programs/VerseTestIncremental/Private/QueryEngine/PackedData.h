// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

// Packs a value and everything it reaches through offset pointers into one allocation that is read in place.
// A packed type is a struct reflected with NESS_REFLECT_STRUCT whose members are plain values, offset pointers,
// arrays and strings (OffsetPtr.h), and structs and C arrays of those. Every member is reflected: the bytes of a
// struct that belong to no reflected member are zero in the packed data, so that equal values pack to equal bytes.
// Packed data is read by the type that packed it, while the type has the schema hash it had then: HashPackedSchema.

#include "QueryEngine/NessBlob.h"
#include "QueryEngine/OffsetPtr.h"
#include "QueryEngine/QueryHash.h"

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "HAL/Platform.h"
#include "Memory/MemoryView.h"
#include "Misc/AssertionMacros.h"
#include "NessBind.h"
#include "NessCtti.h"
#include "Templates/AlignmentTemplates.h"

#include <array>
#include <string_view>
#include <type_traits>
#include <utility>

// Ness sees the offset types as ranges of what they point at, so that the schema of a packed type covers every type
// it reaches. Packed data is not saved with Ness.
namespace Ness
{
template <typename T>
struct TOffsetArrayBinding : IItemRangeBinding
{
	using SizeType = int32;
	using ItemType = T;
	using IItemRangeBinding::IItemRangeBinding;
	inline static constexpr std::string_view RangeBindName = "OffsetArray";

	virtual void MakeItems(FLoadRangeContext& Ctx) const override
	{
		TOffsetArray<T>& Array = Ctx.Request.template GetRange<TOffsetArray<T>>();
		const int32 Num = IntCastChecked<int32>(Ctx.Request.NumTotal());

		Array.Empty();
		Array.Reserve(Num);
		for (int32 Index = 0; Index < Num; ++Index)
		{
			Array.Emplace();
		}
		Ctx.Items.Set(Array.GetData(), Ctx.Request.NumTotal());
	}

	virtual void ReadItems(FSaveRangeContext& Ctx) const override
	{
		const TOffsetArray<T>& Array = Ctx.Request.template GetRange<TOffsetArray<T>>();
		Ctx.Items.SetAll(Array.GetData(), static_cast<uint64>(Array.Num()));
	}
};

// No items if the pointer is null, one if it is not
template <typename T>
struct TOffsetPtrBinding : IItemRangeBinding
{
	using ItemType = T;
	using IItemRangeBinding::IItemRangeBinding;
	inline static constexpr std::string_view RangeBindName = "OffsetPtr";

	static const void*	GetItem(const void* Range)
	{
		const TOffsetPtr<T>& Pointer = *static_cast<const TOffsetPtr<T>*>(Range);
		return Pointer ? Pointer.Get() : nullptr;
	}

	// Loading retains the target, which a packed pointer doesn't own
	static void*		GetItem(void* Range)
	{
		TOffsetPtr<T>& Pointer = *static_cast<TOffsetPtr<T>*>(Range);
		check(!Pointer.IsPacked());
		return Pointer.Get();
	}

	static void			ResetItem(void* Range)
	{
		static_cast<TOffsetPtr<T>*>(Range)->Reset();
	}

	static void*		RecreateItem(void* Range, bool&)
	{
		return &static_cast<TOffsetPtr<T>*>(Range)->Emplace();
	}
};

// Declared as TOffsetPtrBinding, so that the schema has the target. Ness has no way to say what one points at, so
// only a null one is saved or loaded.
template <typename T>
struct TOffsetRefBinding : IItemRangeBinding
{
	using ItemType = T;
	using IItemRangeBinding::IItemRangeBinding;
	inline static constexpr std::string_view RangeBindName = "OffsetRef";

	static const void*	GetItem(const void* Range)
	{
		checkf(!*static_cast<const TOffsetRef<T>*>(Range), TEXT("A TOffsetRef cannot be saved with Ness. Its struct, or the one a handle holds it in, has to be packed."));
		return nullptr;
	}

	static void			ResetItem(void* Range)
	{
		*static_cast<TOffsetRef<T>*>(Range) = TOffsetRef<T>();
	}

	static void*		RecreateItem(void*, bool&)
	{
		checkf(false, TEXT("A TOffsetRef cannot be loaded with Ness."));
		return nullptr;
	}
};

template <typename T> struct TRangeBind<TOffsetArray<T>> { using Type = TOffsetArrayBinding<T>; };
template <typename T> struct TRangeBind<TOffsetPtr<T>> { using Type = TUniRangeBinding<TOffsetPtrBinding<T>>; };
template <typename T> struct TRangeBind<TOffsetRef<T>> { using Type = TUniRangeBinding<TOffsetRefBinding<T>>; };
} // namespace Ness

template <typename TItem>
struct TBindNessMember<TOffsetArray<TItem>>
{
	static void Bind() { TBindNessMember<TItem>::Bind(); }
};

template <typename TTarget>
struct TBindNessMember<TOffsetPtr<TTarget>>
{
	static void Bind() { TBindNessMember<TTarget>::Bind(); }
};

template <typename TTarget>
struct TBindNessMember<TOffsetRef<TTarget>>
{
	static void Bind() { TBindNessMember<TTarget>::Bind(); }
};

NESS_REFLECT_STRUCT(, FOffsetString, void, Text);

class FDataPacker;
struct FPackedType;

/** Memory from FMemory::Malloc is aligned to this, and so is packed data that is read where it is */
inline constexpr uint32 GMaxPackedAlignment = 16;

/** A type that is no struct of ours and is packed when it is a value by itself: its bytes are the value. */
template <typename T>
inline constexpr bool TIsPackedByItself = false;

template <>
inline constexpr bool TIsPackedByItself<FQueryHash> = true;

/** A struct is packed if it declares `static constexpr bool bUsesPackedSerializer = true;`. What it reaches needs no mark. */
template <typename T>
concept CUsesPackedSerializer = TIsPackedByItself<T> || requires { requires T::bUsesPackedSerializer; };

/** A type that is not reflected, whose bytes are its value wherever they are. Numbers and enums need no mark. */
template <typename T>
inline constexpr bool TIsPackedLeaf = false;

template <>
inline constexpr bool TIsPackedLeaf<FQueryHash> = true;

template <>
inline constexpr bool TIsPackedLeaf<TQueryHandleUntyped> = true;

template <typename T>
inline constexpr bool TIsPackedLeaf<TQueryHandle<T>> = true;

template <typename T>
inline constexpr bool TIsPackedLeaf<TLazyQueryHandle<T>> = true;

enum class EPackedPointerKind : uint8
{
	Single, // TOffsetPtr
	Array, // TOffsetArray
	Ref, // TOffsetRef
};

/** An offset pointer or array in a packed type, through the structs and C arrays it has as members. */
struct FPackedPointer
{
	uint32 Offset = 0;
	EPackedPointerKind Kind = EPackedPointerKind::Single;
	const FPackedType& (*GetTarget)() = nullptr;
};

/** Where the scan of a block of values tells the packer of the pointers it finds. */
struct FPackedDataScan
{
	FDataPacker& Packer;

	void AddArray(const FOffsetArrayHeader& Array, const FPackedType& ItemType) const;
	void AddSingle(const FOffsetPtrBits& Pointer, const FPackedType& TargetType) const;
};

/** Makes the pointers of a packed block point at the packed copy of what the pointers of its source point at. */
struct FPackedDataFix
{
	const FDataPacker& Packer;
	uint8* PackedData = nullptr;

	void FixArray(const FOffsetArrayHeader& Source, FOffsetArrayHeader& Packed) const;
	void FixSingle(const FOffsetPtrBits& Source, FOffsetPtrBits& Packed) const;

	// Asserts if what the pointer points at is not packed
	void FixRef(const FOffsetPtrBits& Source, FOffsetPtrBits& Packed) const;
};

using FScanPackedArray = void (*)(const FPackedDataScan& Scan, const void* Items, uint64 Count);
using FFixPackedArray = void (*)(const FPackedDataFix& Fix, const void* SourceItems, void* PackedItems, uint64 Count);

/** What the packer needs to know about a type. */
struct FPackedType
{
	uint32 Size = 0;
	uint32 Alignment = 0;

	// Of the size and alignment of the type and of each reflected member, and where each is, through the structs and
	// C arrays it has as members, but not through its pointers.
	uint64 LayoutId = 0;

	// For the schema hash. The packer finds the pointers of values with Scan.
	const FPackedPointer* Pointers = nullptr;
	uint32 NumPointers = 0;

	// Tells the packer of every pointer of values of the type. Null if the type has none.
	FScanPackedArray Scan = nullptr;

	// Rewrites every pointer of packed values of the type. Null if the type has none.
	FFixPackedArray Fix = nullptr;

	// Null if the type has no padding
	FZeroNessPaddingArray ZeroPadding = nullptr;
};

template <typename T>
const FPackedType& GetPackedType();

// The number of pointers after the T at Base is added to the Num that Out has. Counts only if Out is null.
template <typename T>
constexpr size_t FindPackedPointers(FPackedPointer* Out, size_t Num, uint32 Base)
{
	if constexpr (TIsOffsetPtr<T> || TIsOffsetArray<T> || TIsOffsetRef<T>)
	{
		if (Out != nullptr)
		{
			const EPackedPointerKind Kind = TIsOffsetPtr<T> ? EPackedPointerKind::Single : TIsOffsetArray<T> ? EPackedPointerKind::Array : EPackedPointerKind::Ref;
			Out[Num] = FPackedPointer{Base, Kind, &GetPackedType<typename TOffsetTarget<T>::Type>};
		}
		return Num + 1;
	}
	else if constexpr (std::is_array_v<T>)
	{
		using TItem = std::remove_extent_t<T>;
		for (size_t Index = 0; Index < std::extent_v<T>; ++Index)
		{
			Num = FindPackedPointers<TItem>(Out, Num, Base + static_cast<uint32>(Index * sizeof(TItem)));
		}
		return Num;
	}
	else if constexpr (Ness::CttiReflected<T> && std::is_class_v<T>)
	{
		Ness::ForEachVar<Ness::CttiOf<T>>([Out, &Num, Base]<class Var>()
		{
			Num = FindPackedPointers<typename Var::Type>(Out, Num, Base + static_cast<uint32>(Var::Offset));
		});
		return Num;
	}
	else
	{
		static_assert(!std::is_pointer_v<T> && !std::is_member_pointer_v<T> && !std::is_reference_v<T>, "A packed type has a pointer or reference member. Use TOffsetPtr, or TOffsetRef if something else owns the target.");
		static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T> || TIsPackedLeaf<T>, "A member of a packed type is not plain bytes. Use TOffsetPtr, TOffsetArray or FOffsetString, or reflect the struct.");
		static_assert(std::is_trivially_copyable_v<T>);
		return Num;
	}
}

template <typename T>
inline constexpr std::array<FPackedPointer, FindPackedPointers<T>(nullptr, 0, 0)> TPackedPointers = []()
{
	std::array<FPackedPointer, FindPackedPointers<T>(nullptr, 0, 0)> Pointers{};
	FindPackedPointers<T>(Pointers.data(), 0, 0);
	return Pointers;
}();

// Tells the packer of pointer Index of the T at Item. What the pointer is, where and to what is known here, so this
// is a call of AddArray or AddSingle with fixed arguments.
template <typename T, size_t Index>
FORCEINLINE void ScanPackedPointer(const FPackedDataScan& Scan, const uint8* Item)
{
	constexpr FPackedPointer Pointer = TPackedPointers<T>[Index];
	if constexpr (Pointer.Kind == EPackedPointerKind::Array)
	{
		Scan.AddArray(*reinterpret_cast<const FOffsetArrayHeader*>(Item + Pointer.Offset), Pointer.GetTarget());
	}
	else if constexpr (Pointer.Kind == EPackedPointerKind::Single)
	{
		Scan.AddSingle(*reinterpret_cast<const FOffsetPtrBits*>(Item + Pointer.Offset), Pointer.GetTarget());
	}
}

// Tells the packer of every pointer of the Count values of T at Items, in the order of the values.
template <typename T>
void ScanPackedArray(const FPackedDataScan& Scan, const void* Items, uint64 Count)
{
	for (const uint8* Item = static_cast<const uint8*>(Items); Count != 0; --Count, Item += sizeof(T))
	{
		[&Scan, Item]<size_t... Index>(std::index_sequence<Index...>)
		{
			(ScanPackedPointer<T, Index>(Scan, Item), ...);
		}(std::make_index_sequence<TPackedPointers<T>.size()>());
	}
}

// As ScanPackedPointer, to rewrite the pointer of the packed copy of the T at Source.
template <typename T, size_t Index>
FORCEINLINE void FixPackedPointer(const FPackedDataFix& Fix, const uint8* Source, uint8* Packed)
{
	constexpr FPackedPointer Pointer = TPackedPointers<T>[Index];
	if constexpr (Pointer.Kind == EPackedPointerKind::Array)
	{
		Fix.FixArray(*reinterpret_cast<const FOffsetArrayHeader*>(Source + Pointer.Offset), *reinterpret_cast<FOffsetArrayHeader*>(Packed + Pointer.Offset));
	}
	else if constexpr (Pointer.Kind == EPackedPointerKind::Single)
	{
		Fix.FixSingle(*reinterpret_cast<const FOffsetPtrBits*>(Source + Pointer.Offset), *reinterpret_cast<FOffsetPtrBits*>(Packed + Pointer.Offset));
	}
	else
	{
		Fix.FixRef(*reinterpret_cast<const FOffsetPtrBits*>(Source + Pointer.Offset), *reinterpret_cast<FOffsetPtrBits*>(Packed + Pointer.Offset));
	}
}

// Rewrites every pointer of the Count values of T at PackedItems, which are copies of those at SourceItems.
template <typename T>
void FixPackedArray(const FPackedDataFix& Fix, const void* SourceItems, void* PackedItems, uint64 Count)
{
	const uint8* Source = static_cast<const uint8*>(SourceItems);
	for (uint8* Packed = static_cast<uint8*>(PackedItems); Count != 0; --Count, Source += sizeof(T), Packed += sizeof(T))
	{
		[&Fix, Source, Packed]<size_t... Index>(std::index_sequence<Index...>)
		{
			(FixPackedPointer<T, Index>(Fix, Source, Packed), ...);
		}(std::make_index_sequence<TPackedPointers<T>.size()>());
	}
}

// ScanPackedArray and FixPackedArray of T, null if a T has no pointers.
template <typename T>
constexpr FScanPackedArray GetScanPackedArray()
{
	if constexpr (TPackedPointers<T>.size() == 0)
	{
		return nullptr;
	}
	else
	{
		return &ScanPackedArray<T>;
	}
}

template <typename T>
constexpr FFixPackedArray GetFixPackedArray()
{
	if constexpr (TPackedPointers<T>.size() == 0)
	{
		return nullptr;
	}
	else
	{
		return &FixPackedArray<T>;
	}
}

constexpr uint64 HashPackedLayoutValue(uint64 Hash, uint64 Value)
{
	// FNV-1a, a byte at a time
	for (int32 Byte = 0; Byte < 8; ++Byte)
	{
		Hash = (Hash ^ ((Value >> (Byte * 8)) & 0xff)) * 0x100000001b3ull;
	}
	return Hash;
}

template <typename T>
constexpr uint64 GetPackedLayoutId(uint64 Hash)
{
	Hash = HashPackedLayoutValue(Hash, sizeof(T));
	Hash = HashPackedLayoutValue(Hash, alignof(T));
	if constexpr (std::is_array_v<T>)
	{
		Hash = GetPackedLayoutId<std::remove_extent_t<T>>(Hash);
	}
	else if constexpr (Ness::CttiReflected<T> && std::is_class_v<T>)
	{
		Ness::ForEachVar<Ness::CttiOf<T>>([&Hash]<class Var>()
		{
			Hash = HashPackedLayoutValue(Hash, Var::Offset);
			Hash = GetPackedLayoutId<typename Var::Type>(Hash);
		});
	}
	return Hash;
}

template <typename T>
inline constexpr FPackedType TPackedType = {
	static_cast<uint32>(sizeof(T)),
	static_cast<uint32>(alignof(T)),
	GetPackedLayoutId<T>(0xcbf29ce484222325ull),
	TPackedPointers<T>.data(),
	static_cast<uint32>(TPackedPointers<T>.size()),
	GetScanPackedArray<T>(),
	GetFixPackedArray<T>(),
	GetZeroNessPaddingArray<T>()};
template <typename T>
const FPackedType& GetPackedType()
{
	return TPackedType<T>;
}

/** A run of values of one type that is copied as it is */
struct FPackedBlock
{
	const uint8* Source = nullptr;
	const FPackedType* Type = nullptr;
	uint64 Count = 0;
	uint64 PackedOffset = 0;
};

/**
 * Packs values in two steps. Making it lays out the values and what they reach, which gives the size.
 * Write then puts the packed bytes where the caller has room for them.
 */
class FDataPacker
{
public:
	FDataPacker(const void* Root, const FPackedType& RootType, uint64 Count);

	FDataPacker(const FDataPacker&) = delete;
	FDataPacker& operator=(const FDataPacker&) = delete;

	uint64 GetPackedSize() const { return PackedSize; }

	// Writes the GetPackedSize() bytes. Packed must be aligned to GMaxPackedAlignment, unless they are fewer than that.
	void Write(uint8* Packed) const;

	// The block goes after the blocks so far
	void AddBlock(const uint8* Source, const FPackedType& Type, uint64 Count);

	// The block that has the address, null if none does
	const FPackedBlock* FindBlock(const uint8* Address) const;

	uint64 GetPackedOffset(const uint8* Address) const;

private:
	TArray<FPackedBlock, TInlineAllocator<8>> Blocks;

	// Indices into Blocks, by Source
	TArray<int32, TInlineAllocator<8>> BlocksBySource;

	// Of the blocks so far
	uint64 PackedSize = 0;
};

/**
 * The Count values at Root and what they reach, packed. The first bytes are the values themselves.
 * Equal values pack to equal bytes. Packed data can be packed again, which gives the same bytes.
 * Asserts if a TOffsetRef points at what is not packed with them.
 */
TArray64<uint8> PackDataUntyped(const void* Root, const FPackedType& Type, uint64 Count = 1);

/** The schema hash with what packed data also depends on: that the type is packed, and the layout of the type and of every type it reaches. */
FQueryHash HashPackedSchemaUntyped(const FQueryHash& NessSchemaHash, const FPackedType& Type);

/** What HashNessSchema is for a type that is not packed. A layout Ness does not see changes it, such as the order of the members in the struct. */
template <CUsesPackedSerializer T>
FQueryHash HashPackedSchema()
{
	return HashPackedSchemaUntyped(HashNessSchema<T>(), GetPackedType<T>());
}

template <CUsesPackedSerializer T>
TArray64<uint8> PackData(const T& Root)
{
	return PackDataUntyped(&Root, GetPackedType<T>());
}

/** The value that was packed, read where it is. Good for as long as the bytes stay where they are. */
template <typename T>
const T* ViewPackedData(FMemoryView Bytes)
{
	check(Bytes.GetSize() >= sizeof(T) && IsAligned(Bytes.GetData(), alignof(T)));
	return static_cast<const T*>(Bytes.GetData());
}
