// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "NessDiff.h"
#include "NessLoad.h"
#include "NessUObjectRuntime.h"
#include "Algo/Compare.h"
#include "Hash/xxhash.h"
#include "Math/PreciseFP.h"
#include "UObject/UnrealType.h"

// Temp hacks. Long-term either add FProperty getters for ctor/dtor/hash function pointers
// and delegate APIs for non-intrusive serialization or integrate Ness::UE into Core/CoreUObject.
// Defined once, at global scope, in NessBindContainerHelper.cpp via UE_DEFINE_PRIVATE_MEMBER_PTR.
extern void	 (FProperty::* GInitPropertyValue)(void*) const;
extern void	 (FProperty::* GDestroyPropertyValue)(void*) const;
extern uint32 (FProperty::* GHashPropertyValue)(const void*) const;

namespace Ness::UE
{

////////////////////////////////////////////////////////////////////////////////////////////////
// Foundational building blocks shared by every per-binding-kind factory (NessBindArray.h,
// NessBindSet.h, NessBindMap.h, NessBindOptional.h, NessBindInterface.h, NessBindDelegate.h,
// NessBindString.h, NessBindOverridableContainer.h).

inline uint32 HashRangeBindings(TConstArrayView<FRangeBinding> In)
{
	return static_cast<uint32>(FXxHash64::HashBuffer(In.GetData(), In.NumBytes()).Hash);
}

inline uint32 HashSkipOffset(FMemberBinding In)
{
	uint32 Out = HashCombineFast(GetTypeHash(In.InnermostId), GetTypeHash(In.InnermostType));
	return In.RangeBindings.IsEmpty() ? Out : HashCombineFast(Out, HashRangeBindings(In.RangeBindings));
}

inline bool EqSkipOffset(FMemberBinding A, FMemberBinding B)
{
	return A.InnermostType == B.InnermostType && A.InnermostId == B.InnermostId && Algo::Compare(A.RangeBindings, B.RangeBindings);
}

// Helper to cache various property bindings instead of a TMap KeyFunc
struct FParameterBinding : FMemberBinding
{
	friend uint32 GetTypeHash(FParameterBinding In) { return HashSkipOffset(In); };
	inline bool operator==(FParameterBinding O) const { return EqSkipOffset(*this, O); }
};

inline FStructId IndexParametricUEStruct(FScopeId Scope, FConcreteTypenameId Template, TConstArrayView<FType> Params)
{
	FTypenameId Instantiation(GIds.Indexer.MakeParametricTypeId(Template, Params));
	return GIds.Indexer.IndexStruct({ Scope, Instantiation });
}

inline FSplitStructId IndexSplitParametricUEStruct(FScopeId Scope, FConcreteTypenameId Template, TConstArrayView<FType> BindParams, TConstArrayView<FType> DeclParams)
{
	FStructId BindId = IndexParametricUEStruct(Scope, Template, BindParams);
	FStructId DeclId = Algo::Compare(BindParams, DeclParams) ? BindId
					 : IndexParametricUEStruct(Scope, Template, DeclParams);
	return { FBindId{BindId}, FDeclId{DeclId} };
}

////////////////////////////////////////////////////////////////////////////////////////////////

// Todo: FRefCountedItemRangeBinding is now not trivially destructable
// to handle deletion of duplicated property, which can be remove once we can share FProperty internals instead 
struct FRefCountedItemRangeBinding : IItemRangeBinding
{
	int32	RefCount = 1;

	using IItemRangeBinding::IItemRangeBinding;

	virtual ~FRefCountedItemRangeBinding() = default;
};

struct FRefCountedCustomBinding : ICustomBinding
{
	int32	RefCount = 1;
};

////////////////////////////////////////////////////////////////////////////////////////////////

// Type-erased just enough to call LeafPropertyHash / LeafPropertyIdentical and FLeafRangeLoadView::As/AsBitcast
enum class EPropertyKind : uint8 { Range, Struct, Bool, U8, U16, U32, U64, F32, F64 };

////////////////////////////////////////////////////////////////////////////////////////////////

TUniquePtr<FProperty> DuplicateProperty(const FProperty* In);

inline uint64 NumBytes(int32 NumItems, SIZE_T ItemSize)
{
	return static_cast<uint64>(NumItems) * ItemSize;
}

inline bool HasConstructor(const FProperty* Property)
{
	return !(Property->PropertyFlags & CPF_ZeroConstructor);
}

inline bool HasDestructor(const FProperty* Property)
{
	return !(Property->PropertyFlags & (CPF_IsPlainOldData | CPF_NoDestructor));
}

inline bool HasHash(const FProperty* Property)
{
	return !!(Property->PropertyFlags & CPF_HasGetValueTypeHash);
}

inline void ConstructValue(const FProperty* Property, void* Value)
{
	((*Property).*GInitPropertyValue)(Value);
}

inline void DestroyValue(const FProperty* Property, void* Value)
{
	((*Property).*GDestroyPropertyValue)(Value);
}

inline uint32 HashValue(const FProperty* Property, const void* Item)
{
	return ((*Property).*GHashPropertyValue)(Item);
}

inline void ConstructValues(const FProperty* Property, uint8* Values, int32 Num, SIZE_T Stride)
{
	for (uint8* It = Values, *End = Values + Num*Stride; It != End; It += Stride)
	{
		((*Property).*GInitPropertyValue)(It);
	}
}

inline void MemzeroStrided(uint8* Values, int32 Num, SIZE_T Size, SIZE_T Stride)
{
	for (uint8* It = Values, *End = Values + Num*Stride; It != End; It += Stride)
	{
		FMemory::Memzero(It, Size);
	}
}

inline void DestroyValues(const FProperty* Property, uint8* Values, int32 Num, SIZE_T Stride)
{
	for (uint8* It = Values, *End = Values + Num*Stride; It != End; It += Stride)
	{
		((*Property).*GDestroyPropertyValue)(It);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////

// Helpers to avoid using leaf FProperty instances after binding
//
// Below must match FFloatProperty, FDoubleProperty, FBoolProperty, FEnumProperty, TNumericProperty
// Identical() and GetValueTypeHashInternal() implementations perfectly except not supporting nullptrs
inline uint32	LeafPropertyHash(float In)											{ return ::UE::PreciseFPHash(In); }
inline uint32	LeafPropertyHash(double In)											{ return ::UE::PreciseFPHash(In); }
inline bool		LeafPropertyIdentical(float A, float B)								{ return ::UE::PreciseFPEqual(A, B); }
inline bool		LeafPropertyIdentical(double A, double B)							{ return ::UE::PreciseFPEqual(A, B); }
template<typename T>
inline uint32	LeafPropertyHash(T In) requires (std::is_unsigned_v<T>)				{ return ::GetTypeHash(In); }
template<typename T>
inline bool		LeafPropertyIdentical(T A, T B) requires (std::is_unsigned_v<T>)	{ return A == B; }

template<EPropertyKind Kind>
struct TEquivalentLeafType									{ using Type = void; };
template<> struct TEquivalentLeafType<EPropertyKind::Bool>	{ using Type = bool; };
template<> struct TEquivalentLeafType<EPropertyKind::U8>	{ using Type = uint8; };
template<> struct TEquivalentLeafType<EPropertyKind::U16>	{ using Type = uint16; };
template<> struct TEquivalentLeafType<EPropertyKind::U32>	{ using Type = uint32; };
template<> struct TEquivalentLeafType<EPropertyKind::U64>	{ using Type = uint64; };
template<> struct TEquivalentLeafType<EPropertyKind::F32>	{ using Type = float; };
template<> struct TEquivalentLeafType<EPropertyKind::F64>	{ using Type = double; };

template<EPropertyKind Kind>
using EquivalentLeafType = typename TEquivalentLeafType<Kind>::Type;

template<typename LeafType>
inline auto CastAs(FLeafRangeLoadView In)
{
	if constexpr (std::is_floating_point_v<LeafType>)
	{
		return In.As<LeafType>();
	}
	else
	{
		return In.AsBitCast<LeafType>();
	}
}

inline EPropertyKind GetPropertyKind(FLeafBindType In)
{
	ELeafType Type = ToLeafType(In.Bind.Type);
	ELeafWidth Width = In.Basic.Width;

	if (Type == ELeafType::Float)
	{
		return Width == ELeafWidth::B32 ? EPropertyKind::F32 : EPropertyKind::F64;
	}
	else if (Type == ELeafType::Bool)
	{
		return EPropertyKind::Bool;
	}
	else switch (Width)
	{
		case ELeafWidth::B8:	return EPropertyKind::U8;
		case ELeafWidth::B16:	return EPropertyKind::U16;
		case ELeafWidth::B32:	return EPropertyKind::U32;
		default:				return EPropertyKind::U64;
	}
}

inline EPropertyKind GetPropertyKind(FMemberBinding In)
{
	return (In.RangeBindings.Num() > 0) ? EPropertyKind::Range
										: In.InnermostType.IsStruct()
										? EPropertyKind::Struct
										: GetPropertyKind(In.InnermostType.AsLeaf());
}

// @pre Binding.InnermostId isn't lowered
FMemberSpec ToSpec(FMemberBinding Binding);

////////////////////////////////////////////////////////////////////////////////////////////////

// Inner leaf property, e.g. FEnumProperty, FNumericProperty
template<Arithmetic EquivalentType>
struct TInnerLeafProperty
{
	static constexpr EMemberKind	Kind = EMemberKind::Leaf;
	static constexpr bool			bConstruct = false;
	static constexpr bool			bDestruct = false;
	static constexpr bool			bHashable = true;
	static constexpr int32			Size = sizeof(EquivalentType);

	TInnerLeafProperty(FProperty* In) { check(Size == In->GetElementSize());}

	inline static void				InitItem(void* In)						{} // Note doesn't zero out items about to be overwritten
	inline static void				DestroyItem(void* In)					{}
	inline static EquivalentType	Cast(const void* In)					{ return *static_cast<const EquivalentType*>(In); } // Todo: Consider if BitCast is needed
	inline static uint32			Hash(const void* In)					{ return LeafPropertyHash(Cast(In)); }
	inline static bool				Identical(const void* A, const void* B) { return LeafPropertyIdentical(Cast(A), Cast(B)); }
};

// Inner struct-bound property, e.g. FStructProperty, FNameProperty, FObjectProperty
// Inner range-bound property, e.g. FArrayProperty, FStringProperty, FSetProperty, FOptionalProperty
template <EMemberKind InKind>
struct TInnerStructuralProperty
{
	static constexpr EMemberKind	Kind = InKind;

	TUniquePtr<FProperty>			Property;
	uint32							Size;
	bool							bConstruct;
	bool							bDestruct;
	bool							bHashable;

	TInnerStructuralProperty(FProperty* In)
	: Property(DuplicateProperty(In))
	, Size(In->GetElementSize())
	, bConstruct(HasConstructor(In))
	, bDestruct(HasDestructor(In))
	, bHashable(HasHash(In))
	{}

	inline void						InitItem(void* Item) const
	{
		if (bConstruct)
		{
			ConstructValue(Property.Get(), Item);
		}
		else
		{
			FMemory::Memzero(Item, Size);
		}
	}

	inline void						DestroyItem(void* Item) const
	{
		if (bDestruct)
		{
			DestroyValue(Property.Get(), Item);
		}
	}
};

template<EPropertyKind Kind> struct TSelectInnerProperty		{ using Type = TInnerLeafProperty<EquivalentLeafType<Kind>>; };
template<> struct TSelectInnerProperty<EPropertyKind::Range>	{ using Type = TInnerStructuralProperty<EMemberKind::Range>; };
template<> struct TSelectInnerProperty<EPropertyKind::Struct>	{ using Type = TInnerStructuralProperty<EMemberKind::Struct>; };

template<EPropertyKind Kind>
using TInnerProperty = typename TSelectInnerProperty<Kind>::Type;

template<typename InnerPropertyType>
inline auto	MakeHashFn(const InnerPropertyType& Inner)
{
	if constexpr (InnerPropertyType::Kind == EMemberKind::Leaf)
	{
		return &InnerPropertyType::Hash;
	}
	else
	{
		return [P = Inner.Property.Get()](const void* In) { return HashValue(P, In); };
	}
}

template<typename InnerPropertyType>
inline auto	MakeIdenticalFn(const InnerPropertyType& Inner)
{
	if constexpr (InnerPropertyType::Kind == EMemberKind::Leaf)
	{
		return &InnerPropertyType::Identical;
	}
	else
	{
		return [P = Inner.Property.Get()](const void* A, const void* B) { return P->Identical(A, B); };
	}
}

template<typename InnerPropertyType>
inline void InitStridedItems(const InnerPropertyType& Inner, void* Items, uint64 Num, SIZE_T Stride)
{
	if constexpr (InnerPropertyType::Kind == EMemberKind::Leaf)
	{}
	else if (Inner.bConstruct)
	{
		ConstructValues(Inner.Property.Get(), static_cast<uint8*>(Items), IntCastChecked<int32>(Num), Stride);
	}
	else
	{
		MemzeroStrided(static_cast<uint8*>(Items), IntCastChecked<int32>(Num), Inner.Size, Stride);
	}
}

template<typename InnerPropertyType>
inline void DestroyStridedItems(const InnerPropertyType& Inner, void* Items, uint64 Num, SIZE_T Stride)
{
	if constexpr (InnerPropertyType::Kind == EMemberKind::Leaf)
	{}
	else if (Inner.bDestruct)
	{
		DestroyValues(Inner.Property.Get(), static_cast<uint8*>(Items), IntCastChecked<int32>(Num), Stride);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////

template<typename EquivalentType>
struct TLeafRangeSerializer
{
	using RangeSaver = TLeafRangeSaver<EquivalentType>;
	static constexpr SIZE_T	Size = sizeof(EquivalentType);

	FLeafBindType			LeafBindType;
	FMemberType				InnerType;
	FOptionalInnerId		EnumId;

	explicit TLeafRangeSerializer(FMemberBinding In)
	: LeafBindType(In.InnermostType.AsLeaf())
	, InnerType(ToLeafType(LeafBindType))
	, EnumId(In.InnermostId)
	{
		check(In.RangeBindings.IsEmpty());
		check(InnerType.AsLeaf().Width == WidthOf(Size));
	}

	inline static EquivalentType Cast(const void* In)
	{
		return *static_cast<const EquivalentType*>(In);
	}

	inline FDeepMemberType MakeDeepType() const
	{
		return { FMemberType(DefaultRangeMax), InnerType, 1, EnumId, nullptr };
	}

	inline FMemberSpec SpecMember() const
	{
		return DefaultRangeOf(FMemberSpec(InnerType, FOptionalInnerId(EnumId)));
	}

	inline FLeafMemberBinding GetMemberBinding() const
	{
		return { FUnpackedLeafBindType(LeafBindType), ToOptionalEnum(EnumId), 0 };
	}

	inline static EquivalentType SaveItem(const void* In, const FSaveContext&)
	{
		return Cast(In);
	}

	inline static void LoadItem(void* Dst, FByteReader& SrcBytes, FBitCacheReader& SrcBits, FOptionalSchemaId, const FLoadBatch&) requires (std::is_same_v<EquivalentType, bool>)
	{
		*static_cast<bool*>(Dst) = SrcBits.GrabNext(SrcBytes);
	}

	inline static void LoadItem(void* Dst, FByteReader& SrcBytes, FBitCacheReader&, FOptionalSchemaId, const FLoadBatch&)
	{
		*static_cast<EquivalentType*>(Dst) = Cast(SrcBytes.GrabBytes(Size));
	}
};

// Temporary item that lives in reused buffer
template<class Serializer>
struct TScopedItem
{
	UE_NONCOPYABLE(TScopedItem);
	TScopedItem(const Serializer& InInner, void* Storage)
	: Inner(InInner)
	, Item(Storage)
	{
		Inner.InitItem(Item);
	}
	~TScopedItem()
	{
		if (Item)
		{
			Inner.DestroyItem(Item);
		}
	}

	// Assumes trivial relocatability
	void Relocate(void* Dst)
	{
		FMemory::Memcpy(Dst, Item, Inner.Size);
		Item = nullptr;
	}

	const Serializer&	Inner;
	void*				Item;
};

struct FStructRangeSerializer
{
	using RangeSaver = FStructRangeSaver;

	FMemberType				InnerType;
	FBindId					SaveId;

	explicit FStructRangeSerializer(FMemberBinding Item)
	: InnerType(Item.InnermostType.AsStruct())
	, SaveId(Item.InnermostId.Get().AsStruct())
	{
		check(Item.RangeBindings.IsEmpty());
	}

	inline FDeepMemberType MakeDeepType() const
	{
		return { FMemberType(DefaultRangeMax), InnerType, 1, FInnerId(SaveId), nullptr };
	}

	inline FMemberSpec SpecMember() const
	{
		// Lowercast is safe since FProperty doesnt support type-erasure
		return DefaultRangeOf(LowerCast(SaveId));
	}

	inline FStructMemberBinding GetMemberBinding() const
	{
		return { InnerType.AsStruct(), SaveId, 0 };
	}

	inline FBuiltStruct* SaveItem(const void* In, const FSaveContext& Ctx) const
	{
		return SaveStruct(In, SaveId, Ctx);
	}

	void LoadItem(void* Dst, FByteReader& SrcBytes, FBitCacheReader&, FOptionalSchemaId LoadId, const FLoadBatch& Batch) const
	{
		LoadStruct(Dst, FStructView::MakeValues(SrcBytes.GrabSkippableSlice()), FStructSchemaId{LoadId.Get()}, Batch);
	}
};

struct FNestedRangeSerializer
{
	using RangeSaver = FNestedRangeSaver;

	FOptionalInnerId								InnermostSaveId;
	uint16											NumInners;
	TArray<FMemberType, TInlineAllocator<8>>		InnerTypes;
	TArray<FMemberBindType, TInlineAllocator<8>>	InnerBindTypes;
	TArray<FRangeBinding, TInlineAllocator<2>>		InnerBindings;

	explicit FNestedRangeSerializer(FMemberBinding Item)
	: InnermostSaveId(Item.InnermostId)
	, NumInners(IntCastChecked<uint16>(1 + Item.RangeBindings.Num()))
	, InnerBindings(Item.RangeBindings)
	{
		check(NumInners >= 2);
		for (FRangeBinding Inner : Item.RangeBindings)
		{
			InnerTypes.Emplace(Inner.GetSizeType());
			InnerBindTypes.Emplace(Inner.GetSizeType());
		}
		InnerTypes.Emplace(Item.InnermostType.IsStruct() ? FMemberType(Item.InnermostType.AsStruct())
														 : FMemberType(ToLeafType(Item.InnermostType.AsLeaf())));
		InnerBindTypes.Emplace(Item.InnermostType);
	}

	inline FDeepMemberType MakeDeepType() const
	{
		return { FMemberType(DefaultRangeMax), InnerTypes[0], NumInners, InnermostSaveId, InnerTypes.GetData() };
	}

	inline FMemberSpec SpecMember() const
	{
		// InnermostSaveId is safe since FProperty doesnt support type-erasure
		return DefaultRangeOf(FMemberSpec(InnerTypes, InnermostSaveId));
	}

	inline FRangeMemberBinding GetMemberBinding() const
	{
		return { InnerBindTypes.GetData() + 1, InnerBindings.GetData(), static_cast<uint16>(NumInners - 1), InnermostSaveId, 0 };
	}

	FBuiltRange* SaveItem(const void* In, const FSaveContext& Ctx) const
	{
		return SaveRange(In, GetMemberBinding(), Ctx);
	}

	inline void LoadItem(void* Dst, FByteReader& SrcBytes, FBitCacheReader& SrcBits, FOptionalSchemaId InnermostLoadId, const FLoadBatch& Batch) const
	{
		FRangeLoadSchema Schema = { InnerTypes[1], InnermostLoadId, InnerTypes.GetData() + 2, Batch};
		LoadRange(Dst, SrcBytes, SrcBits, InnerTypes[0].AsRange().MaxSize, Schema, InnerBindings);
	}
};

template<EPropertyKind Kind> struct TSelectRangeSerializer		{ using Type = TLeafRangeSerializer<EquivalentLeafType<Kind>>; };
template<> struct TSelectRangeSerializer<EPropertyKind::Range>	{ using Type = FNestedRangeSerializer; };
template<> struct TSelectRangeSerializer<EPropertyKind::Struct>	{ using Type = FStructRangeSerializer; };

template<EPropertyKind Kind>
using TPropertyRangeSerializer = typename TSelectRangeSerializer<Kind>::Type;

template<EPropertyKind Kind> struct TSelectMemberBinding { using Type = FLeafMemberBinding; };
template<> struct TSelectMemberBinding<EPropertyKind::Range> { using Type = FRangeMemberBinding; };
template<> struct TSelectMemberBinding<EPropertyKind::Struct> { using Type = FStructMemberBinding; };

template<EPropertyKind Kind>
using TPropertyMemberBinding = typename TSelectMemberBinding<Kind>::Type;

template<class KeyBindingType, class ValueBindingType>
struct TPairRangeSerializer : public FStructRangeSerializer
{
	uint64										ValueOffset;
	KeyBindingType								KeyMemberBinding;
	ValueBindingType							ValueMemberBinding;
	const FPredeclaration						Declaration;

	TPairRangeSerializer(FMemberBinding Pair, const KeyBindingType& InKeyMemberBinding, const ValueBindingType& InValueMemberBinding, uint64 InValueOffset, FPredeclaration&& InDeclaration)
	: FStructRangeSerializer(Pair)
	, ValueOffset(InValueOffset)
	, KeyMemberBinding(InKeyMemberBinding)
	, ValueMemberBinding(InValueMemberBinding)
	, Declaration(MoveTemp(InDeclaration))
	{
		check(Pair.InnermostType.IsStruct());
	}

	inline FBuiltStruct* SaveItem(const void* In, const FSaveContext& Ctx) const
	{
		// todo: find a way to reuse this instead of reconstructing (might be able to keep as a reusable mutable member if there are no thread safety concerns)
		FMemberBuilder Builder;
		const uint8* Pair = static_cast<const uint8*>(In);

		// Save keys without delta-serialization
		const FSaveContext NoDefaults = Ctx.WithoutDefaults();
		SaveMember(Builder, Pair,				GIds.Members.Key,	NoDefaults, KeyMemberBinding);
		SaveMember(Builder, Pair + ValueOffset,	GIds.Members.Value,	Ctx,		ValueMemberBinding);
		return Builder.BuildAndReset(Ctx.Scratch, *Declaration, Ctx.GetDebug());
	}
};

// Keyed on the member binding types so that all leaf kinds share one instantiation
template<EPropertyKind KeyKind, EPropertyKind ValueKind>
using TPropertyPairRangeSerializer = TPairRangeSerializer<TPropertyMemberBinding<KeyKind>, TPropertyMemberBinding<ValueKind>>;

////////////////////////////////////////////////////////////////////////////////////////////////

#if !UE_USE_COMPACT_SET_AS_DEFAULT
inline FScriptSparseArray& AsSparseArray(FScriptSet& In) { return reinterpret_cast<FScriptSparseArray&>(In); }
inline FScriptSparseArray& AsSparseArray(FScriptMap& In) { return reinterpret_cast<FScriptSparseArray&>(In); }

// @pre Elems.Num() > 0
inline FExistingItemSlice GetContiguousSlice(int32 Idx, const FScriptSparseArray& Elems, const uint8* Data, SIZE_T Stride)
{
	checkSlow(!Elems.IsEmpty());
	int32 Num = 1;
	for (;!Elems.IsValidIndex(Idx); ++Idx) { checkSlow(Idx < Elems.GetMaxIndex()); }
	for (; Elems.IsValidIndex(Idx + Num); ++Num) {}
	return { Data + NumBytes(Idx, Stride), static_cast<uint64>(Num) };
}

// Save flat TSet/TMap
inline void ReadSparseItems(FExistingItems& Dst, const FScriptSparseArray& Src, const FScriptSparseArrayLayout& Layout)
{
	const uint8* Data = static_cast<const uint8*>(Src.GetData(0, Layout));

	if (Src.IsEmpty())
	{
		Dst.SetAll(nullptr, 0, Layout.Size);
	}
	else if (FExistingItemSlice LastRead = Dst.Slice)
	{
		// Continue partial response
		int64 PriorBytesRead = static_cast<const uint8*>(LastRead.Data) - Data;
		check(PriorBytesRead % Layout.Size == 0);
		int32 LastIdx = (int32)(PriorBytesRead / Layout.Size);
		int32 NextIdx = (int32)(LastIdx + LastRead.Num + /* skip one known invalid */ 1);
		check(NextIdx < Src.GetMaxIndex());
		Dst.Slice = GetContiguousSlice(NextIdx, Src, Data, Layout.Size);
	}
	else if (Src.IsCompact())
	{
		Dst.SetAll(Data, static_cast<uint64>(Src.Num()), Layout.Size);
	}
	else
	{
		// Start partial response
		Dst.NumTotal = Src.Num();
		Dst.Stride = Layout.Size;
		Dst.Slice = GetContiguousSlice(0, Src, Data, Layout.Size);
	}
}
#endif

template<typename ScriptSet>
inline bool IsCompact(const ScriptSet& Set)
{
	return Set.NumUnchecked() == Set.GetMaxIndex();
}

// There's no TScriptSparseArray::SetNumUninitialized() (yet),
// reserve using Empty() and add items one by one instead
template<class ScriptType, class LayoutType>
uint8* SetNumUninitialized(ScriptType& Dst, const LayoutType& Layout, uint64 Num)
{
	check(Dst.IsEmpty());
	Dst.Empty(static_cast<int32>(Num), Layout);
	for (uint64 Idx = 0; Idx < Num; ++Idx)
	{
		Dst.AddUninitialized(Layout);
	}
	check(IsCompact(Dst));

	return static_cast<uint8*>(Dst.GetData(0, Layout));
}

////////////////////////////////////////////////////////////////////////////////////////////////

// Helps save TSet/TMap deltas
template<class ScriptType, class LayoutType>
struct TSubSetIterator
{
	const LayoutType			Layout;
	const ScriptType&			Set;
	const TBitArray<>&			Subset;
	const int32					Max;
	int32						Idx;

	TSubSetIterator(const LayoutType& InLayout, const ScriptType& InSet, const TBitArray<>& InSubset)
	: Layout(InLayout)
	, Set(InSet)
	, Subset(InSubset)
	, Max(InSet.GetMaxIndex())
	, Idx(Max > 0 ? Subset.Find(true) : INDEX_NONE)
	{}

	explicit operator bool() const	{ return Idx != INDEX_NONE; }
	const void* operator*() const	{ return Set.GetData(Idx, Layout); }
	void operator++()				{ Idx = ++Idx < Max ? Subset.FindFrom(true, Idx) : INDEX_NONE; }
	uint32 CountNum() const			{ return Subset.CountSetBits(); }
};

// Helps save TSet/TMap deltas
template<class ScriptType, class LayoutType, class SerializerType>
FTypedRange SaveAll(const ScriptType& Set, const LayoutType& Layout, const SerializerType& Serializer, const FSaveContext& Ctx)
{
	if (Set.IsEmpty())
	{
		return { Serializer.MakeDeepType(), nullptr };
	}

	typename SerializerType::RangeSaver Range(Ctx.Scratch, static_cast<uint64>(Set.Num()));
	for (int32 Idx = 0, Max = Set.GetMaxIndex(); Idx < Max; ++Idx)
	{
		if (Set.IsValidIndex(Idx))
		{
			Range.AddItem(Serializer.SaveItem(Set.GetData(Idx, Layout), Ctx));
		}
	}
	return Range.Finalize(Serializer.MakeDeepType());
}

// Helps save TSet/TMap deltas
template<class SubSetIteratorType, class SerializerType>
FTypedRange SaveSome(SubSetIteratorType& It, const SerializerType& Serializer, const FSaveContext& Ctx)
{
	typename SerializerType::RangeSaver Range(Ctx.Scratch, It.CountNum());
	for (; It; ++It)
	{
		Range.AddItem(Serializer.SaveItem(*It, Ctx));
	}
	return Range.Finalize(Serializer.MakeDeepType());
}

// SaveSetDelta and SaveSetOverrides are instantiated for every binding. To keep them small, the helpers
// they call aren't inlined, which also lets all bindings with the same serializer share the save helpers.

// Makes the flags for a subset of a set with no item flagged
FORCENOINLINE TBitArray<> MakeEmptySubset(int32 MaxIndex);

// Saves all items as a member
template<class ScriptType, class LayoutType, class SerializerType>
FORCENOINLINE void SaveAllAs(FMemberId Name, FMemberBuilder& Dst, const ScriptType& Set, const LayoutType& Layout, const SerializerType& Serializer, const FSaveContext& Ctx)
{
	Dst.AddRange(Name, SaveAll(Set, Layout, Serializer, Ctx));
}

// Saves the flagged items as a member, unless nothing is flagged
template<class ScriptType, class LayoutType, class SerializerType>
FORCENOINLINE void SaveSomeAs(FMemberId Name, FMemberBuilder& Dst, const ScriptType& Set, const LayoutType& Layout, const TBitArray<>& Subset, const SerializerType& Serializer, const FSaveContext& Ctx)
{
	if (TSubSetIterator<ScriptType, LayoutType> It{Layout, Set, Subset})
	{
		Dst.AddRange(Name, SaveSome(It, Serializer, Ctx));
	}
}

// Flags the items in Default whose key isn't in Set
template<typename BindingType, typename ScriptType>
FORCENOINLINE TBitArray<> FindRemovedKeys(const BindingType& Binding, const ScriptType& Set, const ScriptType& Default)
{
	TBitArray<> Out = MakeEmptySubset(Default.GetMaxIndex());
	for (int32 Idx = 0, Max = Default.GetMaxIndex(); Idx < Max; ++Idx)
	{
		Out[Idx] = Default.IsValidIndex(Idx) && !Binding.HasKey(Set, Default.GetData(Idx, Binding.Layout));
	}
	return Out;
}

// Flags the items in Set that aren't in Default
template<typename BindingType, typename ScriptType>
FORCENOINLINE TBitArray<> FindInsertedItems(const BindingType& Binding, const ScriptType& Set, const ScriptType& Default)
{
	TBitArray<> Out = MakeEmptySubset(Set.GetMaxIndex());
	for (int32 Idx = 0, Max = Set.GetMaxIndex(); Idx < Max; ++Idx)
	{
		Out[Idx] = Set.IsValidIndex(Idx) && !Binding.HasItem(Default, Set.GetData(Idx, Binding.Layout));
	}
	return Out;
}

// Semantics should match TBaseDeltaBinding::SaveDelta
template<typename BindingType, typename ScriptType>
FORCENOINLINE void SaveSetDelta(const BindingType& Binding, FMemberBuilder& Dst, const ScriptType& Src, const ScriptType* Default, const FSaveContext& Ctx)
{
	// Save keys and set elements without delta-serialization
	const FSaveContext NoDefaults = Ctx.WithoutDefaults();
	const FSaveContext& ItemCtx = BindingType::bIsSet ? NoDefaults : Ctx;

	if (!Default)
	{
		SaveAllAs(GIds.Members.Assign, Dst, Src, Binding.Layout, Binding.GetItemRange(), ItemCtx);
	}
	else if (Default->IsEmpty())
	{
		checkf(!Src.IsEmpty(), TEXT("SaveSetDelta call with default implies a diff, but both were empty"));
		SaveAllAs(GIds.Members.Insert, Dst, Src, Binding.Layout, Binding.GetItemRange(), ItemCtx);
	}
	else if (Src.IsEmpty())
	{
		SaveAllAs(GIds.Members.Remove, Dst, *Default, Binding.Layout, Binding.GetKeyRange(), NoDefaults);
	}
	else // Neither are empty
	{
		TBitArray<> RemoveIds = FindRemovedKeys(Binding, Src, *Default);
		SaveSomeAs(GIds.Members.Remove, Dst, *Default, Binding.Layout, RemoveIds, Binding.GetKeyRange(), NoDefaults);

		TBitArray<> InsertIds = FindInsertedItems(Binding, Src, *Default);
		SaveSomeAs(GIds.Members.Insert, Dst, Src, Binding.Layout, InsertIds, Binding.GetItemRange(), ItemCtx);

		checkf(!Dst.IsEmpty(), TEXT("SaveSetDelta call with default implies a diff, but found nothing to remove or insert"));
	}
}

template<typename BindingType, typename ScriptType>
void InsertSetItems(const BindingType& Binding, ScriptType& Dst, FRangeLoadView Items)
{
	// Insert
	if (Dst.IsEmpty())
	{
		Binding.AssignEmpty(Dst, Items);
	}
	else
	{
		Binding.InsertNonEmpty(Dst, Items);
	}
}

// Semantics should match TBaseDeltaBinding::LoadDelta
template<typename BindingType, typename ScriptType>
void LoadSetDelta(const BindingType& Binding, ScriptType& Dst, FStructLoadView Src)
{
	FMemberLoader Members(Src);
	FOptionalMemberId Name = Members.PeekName();
	if (Name == GIds.Members.Assign)
	{
		Binding.DestroyAll(Dst);
		Dst.Empty(Dst.Max(), Binding.Layout);
		Binding.AssignEmpty(Dst, Members.GrabRange());
	}
	else if (Name == GIds.Members.Insert)
	{
		InsertSetItems(Binding, Dst, Members.GrabRange());
	}
	else if (Name == GIds.Members.Remove)
	{
		Binding.Remove(Dst, Members.GrabRange());

		if (Members.HasMore())
		{
			check(Members.PeekNameUnchecked() == GIds.Members.Insert);
			InsertSetItems(Binding, Dst, Members.GrabRange());
		}
	}

	check(!Members.HasMore());
}

template<typename BindingType, typename ScriptType>
inline bool DiffSet(const BindingType& Binding, const ScriptType& A, const ScriptType& B)
{
	if (A.NumUnchecked() != B.NumUnchecked())
	{
		return true;
	}

	if (A.NumUnchecked() > 0)
	{
		for (int32 IdxA = 0, MaxA = A.GetMaxIndex(); IdxA < MaxA; ++IdxA)
		{
			if (A.IsValidIndex(IdxA) && !Binding.HasItem(B, A.GetData(IdxA, Binding.Layout)))
			{
				return true;
			}
		}
	}

	return false;
}

// FDiffContext version of DiffSet that tries to generate extra debug info for nested differences inside TMaps
template<typename BindingType, typename ScriptType>
bool DiffMap(const BindingType& Binding, const ScriptType& A, const ScriptType& B, FDiffContext& Ctx)
{
	auto VerifyDebugDiff = [&Binding, &A, &B](bool bDebugDiff) -> bool
	{
#if DO_CHECK
		bool bActualDiff = DiffSet<BindingType, ScriptType>(Binding, A, B);
		check(bDebugDiff == bActualDiff);
		return bActualDiff;
#else
		return bDebugDiff;
#endif
	};

	if (A.NumUnchecked() != B.NumUnchecked())
	{
		return VerifyDebugDiff(true);
	}

	if (A.NumUnchecked() > 0)
	{
		for (int32 IdxA = 0, MaxA = A.GetMaxIndex(); IdxA < MaxA; ++IdxA)
		{
			if (!A.IsValidIndex(IdxA))
			{
				continue;
			}
			const void* KeyA = A.GetData(IdxA, Binding.Layout);
			int32 IdxB = Binding.FindKey(B, KeyA);
			if (IdxB == INDEX_NONE)
			{
				return VerifyDebugDiff(true);
			}

			const void* PairA = KeyA;
			const void* PairB = B.GetData(IdxB, Binding.Layout);
			FBindId ValueId = Binding.PairRange.SaveId;
			// Diff the whole Pair to try to generate extra nested diffs for the different values
			if (DiffStructs(PairA, PairB, ValueId, Ctx))
			{
				return VerifyDebugDiff(true);
			}

			// Fallback to the DiffSet version.
			// This is required since custom bindings may diff a more restricted subset of members than Identical.
			if (!Binding.HasItem(B, PairA))
			{
				return VerifyDebugDiff(true);
			}
		}
	}

	return VerifyDebugDiff(false);
}

} // namespace Ness::UE
