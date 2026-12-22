// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NessUpgrade.h"
#include "NessMount.h"
#include "NessInternalUpgrade.h"
#include "NessIndex.h"
#include "NessIndexCpp.h"
#include "NessInternalBind.h"
#include "NessInternalBuild.h"
#include "NessInternalFormat.h"
#include "NessInternalRead.h"
#include "NessPrint.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "Algo/Find.h"
#include "Algo/IsSorted.h"
#include "Algo/Sort.h"
#include "Algo/StableSort.h"
#include "Containers/BitArray.h"
#include "Misc/StringBuilder.h"
#include "Templates/ValueOrError.h"
#include <type_traits>

namespace Ness
{

static_assert(sizeof(FLooseType) == sizeof(uint64), "AsInt() requirement");
static_assert(std::has_unique_object_representations_v<FLooseType>, "AsInt() requirement");

static FUnpackedLeafType ArithmeticLeafType(EInnermostKind Arithmetic)
{
	switch (Arithmetic)
	{
	case EInnermostKind::Bool:		return {ELeafType::Bool, ELeafWidth::B8};
	case EInnermostKind::S8:		return {ELeafType::IntS, ELeafWidth::B8};
	case EInnermostKind::S16:		return {ELeafType::IntS, ELeafWidth::B16};
	case EInnermostKind::S32:		return {ELeafType::IntS, ELeafWidth::B32};
	case EInnermostKind::S64:		return {ELeafType::IntS, ELeafWidth::B64};
	case EInnermostKind::U8:		return {ELeafType::IntU, ELeafWidth::B8};
	case EInnermostKind::U16:		return {ELeafType::IntU, ELeafWidth::B16};
	case EInnermostKind::U32:		return {ELeafType::IntU, ELeafWidth::B32};
	case EInnermostKind::U64:		return {ELeafType::IntU, ELeafWidth::B64};
	case EInnermostKind::F32:		return {ELeafType::Float, ELeafWidth::B32};
	case EInnermostKind::F64:		return {ELeafType::Float, ELeafWidth::B64};
	case EInnermostKind::UTF8:		return {ELeafType::Unicode, ELeafWidth::B8};
	case EInnermostKind::UTF16:		return {ELeafType::Unicode, ELeafWidth::B16};
	case EInnermostKind::UTF32:		return {ELeafType::Unicode, ELeafWidth::B32};
	default:						check(false); return {ELeafType::Bool, ELeafWidth::B8};
	}
}

inline bool IsDecomposed(FInnermostType T)
{
	return (T.Kind == EInnermostKind::Struct && T.Struct.IsDecomposed) || (T.Kind==EInnermostKind::Enum && T.Enum.IsDecomposed);
}

static FLooseType FlipDecomposedTo(FLooseType Type, bool bValue)
{
	if (Type.InnermostIsStruct())
	{
		check(Type.InnermostType.Struct.IsDecomposed == !bValue);
		Type.InnermostType.Struct.IsDecomposed = bValue;
	}
	else
	{
		check(Type.InnermostIsEnum());
		check(Type.InnermostType.Enum.IsDecomposed == !bValue);
		Type.InnermostType.Enum.IsDecomposed = bValue;
	}
	return Type;
}

static FLooseType MarkDecomposed(FLooseType Type)
{
	return FlipDecomposedTo(Type, 1);	
}

static FLooseType ClearDecomposed(FLooseType Type)
{
	return FlipDecomposedTo(Type, 0);	
}

inline bool CompareDecomposedAndRecomposed(FLooseType Decomposed, FLooseType Recomposed)
{
	return ClearDecomposed(Decomposed).CompareAll(Recomposed);
}

void FLooseMember::RecordDynamicType(FLooseType In)
{
	check(Type.InnermostType == InnermostDynamicStruct);
	check(!Type.InnermostId || Type.InnermostId == In.InnermostId && Type.InnermostVersion == In.InnermostVersion);
	Type.InnermostId = In.InnermostId;
	Type.InnermostVersion = In.InnermostVersion;
}

static void DebugPrintVersion(FString& Out, uint16 Version)
{
	if (Version)
	{
		Out.AppendChar('@');
		Out.AppendInt(Version);
	}
}

static FString PrintType(const FDebugIds& Debug, FLooseType Type)
{
	FString Out;
	Out.Reserve(64);
	for (uint32 N = Type.NumRanges; N; --N)
	{
		Out.AppendChar('[');
	}

	if (Type.InnermostIsStruct())
	{
		Out.Append(Type.InnermostId ? Debug.Print(Type.InnermostId.Get().AsStruct()) : "struct");
		DebugPrintVersion(Out, Type.InnermostVersion);
		Out.Append(Type.InnermostType.Struct.IsDynamic ? "(dynamic)" : "");
		Out.Append(Type.InnermostType.Struct.IsDecomposed ? "(decomposed)" : "");
	}
	else if (Type.InnermostIsEnum())
	{
		Out.Append(Type.InnermostId ? Debug.Print((Type.InnermostId.Get().AsEnum())) : "enum");
		DebugPrintVersion(Out, Type.InnermostVersion);
		Out.Append(Type.InnermostType.Enum.FlagMode ? "(flag)" : "(flat)");
		Out.Append(Type.InnermostType.Enum.IsDecomposed ? "(decomposed)" : "");
	}
	else
	{
		Out.Append(ToString(ArithmeticLeafType(Type.InnermostType.Kind)));
	}

	if (Type.OptionalParameter)
	{
		Out.AppendChar('?');
	}

	for (uint32 N = Type.NumRanges; N; --N)
	{
		Out.AppendChar(']');
	}

	return Out;
}

////////////////////////////////////////////////////////////////////////////////////////////////

struct F64BitIndexIterator
{
	uint64					Bits = 0;
	
	uint8					operator*() const						{ checkSlow(Bits); return static_cast<uint8>(FMath::FloorLog2NonZero_64(Bits)); }
	void					operator++() 							{ Bits -= (uint64(1) << operator*()); }
	bool					operator!=(F64BitIndexIterator O) const	{ return Bits != O.Bits; }
};

// Range-based for adapter
struct F64BitIndexRange
{
	uint64					Bits = 0;
	
	F64BitIndexIterator		begin() const	{ return {Bits}; }
	F64BitIndexIterator		end() const		{ return {0}; }
};
inline F64BitIndexRange BitIndices(uint64 Bits) { return {Bits}; }

//struct FFlags
//{
//	uint64 Bits = 0;
//
//	void Raise(uint8 Idx) { Bits |= (uint64(1) << Idx); }
//	void Lower(uint8 Idx) { Bits &= ~(uint64(1) << Idx); }
//	explicit operator bool() const { return !!Bits; }
//};

struct FEnumeratorIdSetIterator : F64BitIndexIterator
{
	FEnumeratorIdSetIterator(uint64 Bits) : F64BitIndexIterator{.Bits = Bits} {}
	FEnumeratorId	operator*() const { return { .Idx = F64BitIndexIterator::operator*() }; }
};
static FEnumeratorIdSetIterator begin(FEnumeratorIdSet Flags)		{ return {Flags.Bits}; }
static FEnumeratorIdSetIterator end(FEnumeratorIdSet)				{ return {0}; }

static F64BitIndexIterator		begin(FEnumeratorIndexSet Flags)	{ return {Flags.Bits}; }
static F64BitIndexIterator		end(FEnumeratorIndexSet)			{ return {0}; }

////////////////////////////////////////////////////////////////////////////////////////////////

namespace Upgrade
{

static bool FlagMissing(const IDeclarations& Declarations, const FStructDeclaration* Declared, TArrayView<FLooseMember> Members);

inline uint32 HashMix(uint64 I)
{
	return HashCombineFast(static_cast<uint32>(I >> 32), static_cast<uint32>(I));
}

struct FComparableLooseType
{
	uint64 Int;
	FComparableLooseType(FLooseType Type) : Int(BitCast<uint64>(Type.WithoutMetadata())) {}
	inline bool operator==(const FComparableLooseType&) const = default;
	friend inline uint32 GetTypeHash(FComparableLooseType T) { return HashMix(T.Int); }
};

inline bool operator==(FLooseParameter A, FLooseParameter B)
{ 
	return A.Name == B.Name && FComparableLooseType(A.Type) == FComparableLooseType(B.Type);
}

inline uint32 GetTypeHash(FLooseParameter P)
{
	return HashMix(FComparableLooseType(P.Type).Int + P.Name.Idx);
}

FString FDebugPrinter::Print(FLooseType Type) const { return PrintType(*this, Type); }
	
// Experimental TLS debug printer
thread_local FDebugPrinter* TlsDebug;

static FString TlsPrint(FLooseType T) { return TlsDebug->Print(T); }

////////////////////////////////////////////////////////////////////////////////////////////////

struct FFriend
{
	static FLooseMember&			Edit(FIn& I)						{ return I; }
	static FLooseMember&			Edit(FOut& O)						{ return O; }
	static FLooseMember*			Edit(FOut* Os)						{ return Os; }
	static const FLooseMember&		Read(const FOut& O)					{ return O; }
	static TArrayView<FLooseMember>	Edit(TArrayView<FOut> Os)			{ return MakeArrayView(static_cast<FLooseMember*>(Os.GetData()), Os.Num()); }

	template<class T>
	static T*						NewRange(FContext Ctx, uint64 Num)	{ return Ctx.Scratch.AllocateArray<T>(Num, T{}); }
	static FScratchAllocator&		Scratch(FContext Ctx)				{ return Ctx.Scratch; }
};

////////////////////////////////////////////////////////////////////////////////////////////////

static TSet<FNameId> GetDeclaredOrder(const FEnumDeclaration& Decl)
{
	TSet<FNameId> Out;
	Out.Reserve(Decl.NumEnumerators);
	for (FEnumerator Enumerator : Decl.GetEnumerators())
	{
		Out.Add(Enumerator.Name);
	}
	return Out;
}

static FParameterIdSet GetDeclaredOrder(const FStructDeclaration& Decl)
{
	FParameterIdSet Out;
	Out.Reserve(Decl.NumMembers);
	if (Decl.Super)
	{
		Out.Add(NoId);
	}
	for (FMemberId Name : Decl.GetMemberOrder())
	{
		Out.Add(Name);
	}
	return Out;
}

template<class IndexerT, typename IdT>
IndexerT& GetIndexer(TMap<IdT, TUniquePtr<IndexerT>>& Map, IdT Id, const IDeclarations& Declarations)
{
	TUniquePtr<IndexerT>& Out = Map.FindOrAdd(Id);
	if (!Out)
	{
		const auto Decl = Declarations.Find(Id);
		Out.Reset(Decl ? new IndexerT(GetDeclaredOrder(*Decl)) : new IndexerT);
	}
	return *Out;
}

FEnumeratorIndexer& FLooseIndexers::Get(FEnumId Id) { return GetIndexer(/* in-out */ Enums, Id, Declarations); }
FParameterIndexer& FLooseIndexers::Get(FDeclId Id)	{ return GetIndexer(/* in-out */ Structs, Id, Declarations); }

////////////////////////////////////////////////////////////////////////////////////////////////

static FMemoryView ViewSkippableSlice(const void* Slice)
{
	uint32 NumBytesRead;
	uint64 Size = ReadVarUInt(Slice, NumBytesRead);
	return FMemoryView((const uint8*)Slice + NumBytesRead, Size);
}

static FStructView AsSourceStruct(FLooseValue Value, FSchemaBatchId Batch)
{
	return {{FStructSchemaId{Value.Meta.InnermostSchema.Get()}, Batch}, FByteReader(Value.Data.Struct.Source, Value.Meta.Num)};
}

class FSourceStructRangeReader
{
public:
	FSourceStructRangeReader(FStructRange Structs, uint64 Num) : SourceIt(Structs.Source), NumLeft(Num) {}

	bool			HasMore() const							{ return NumLeft > 0; }
	FStructView		GrabView(FStructSchemaHandle Schema)	{ return FStructView::Make(Schema, GrabSlice()); }	
	FMemoryView		GrabSlice()
	{
		check(NumLeft);
		NumLeft--;
		FMemoryView Out = ViewSkippableSlice(SourceIt);
		SourceIt = Out.GetDataEnd();
		return Out;
	}

private:
	const void*		SourceIt;
	uint64			NumLeft;
};

////////////////////////////////////////////////////////////////////////////////////////////////

//@pre Idx < 64
inline void SetBit(uint64& Word, uint32 Idx, bool bValue)
{
	uint64 Mask = uint64(1) << Idx;
	if (bValue)
	{
		Word |= Mask;
	}
	else
	{
		Word &= ~Mask;
	}
}

static uint64 OutlinedHiBit = uint64(1) << 63;

inline bool IsOutlined(FEnumeratorIdSet Flags)
{
	return Flags.Bits & OutlinedHiBit;
}

inline uint64* AsOutlined(FEnumeratorIdSet Flags)
{
	return reinterpret_cast<uint64*>(Flags.Bits << 1);
}

FEnumeratorIdSet NewOutlined(FScratchAllocator& Scratch, uint16 NumEnumeratorIds)
{
	uint64* Words = Scratch.AllocateArray<uint64>(Align(NumEnumeratorIds, 64) / 64);
	uint64 Bits = OutlinedHiBit | (reinterpret_cast<uint64>(Words) >> 1);
	return { Bits };
}

////////////////////////////////////////////////////////////////////////////////////////////////

inline ELooseState GetInnermostState(FLooseMetadata Meta)
{
	if (!Meta.IsSet)
	{
		return ELooseState::Unset;
	}
	else if (Meta.InnermostSchema)
	{
		return ELooseState::Source;
	}

	return Meta.IsFullyUpgraded ? ELooseState::UpgradedLoose : ELooseState::Loose;
}

inline FStructMember AsStruct(FLooseType Type, FLooseMetadata Meta, FStructData Data)
{
	check(Type.IsStruct());
	FDeclId Id = Type.InnermostId.Get().AsStructDeclId();
	FOptionalStructSchemaId Schema = ToOptionalStruct(Meta.InnermostSchema);
	return { Id, Schema, Meta.Name, Type.InnermostVersion, GetInnermostState(Meta), Meta.Mismatch, Meta.Num, Data };
}

inline FEnumMember AsEnum(FLooseType Type, FLooseMetadata Meta, FEnumData Data)
{
	check(Type.IsEnum());
	FEnumId Id = Type.InnermostId.Get().AsEnum();
	FOptionalEnumSchemaId Schema = ToOptionalEnum(Meta.InnermostSchema);
	return { Id, Schema, Meta.Name, Type.InnermostVersion, GetInnermostState(Meta), Type.InnermostType.Enum.FlagMode, IntCastChecked<uint16>(Meta.Num), Data };
}

inline FRangeMember AsRange(FLooseMember In)
{
	check(In.GetType().IsRange());
	return { In.GetType(), In.GetValue().Meta, In.GetValue().Data.Range };
}

inline FEnumMember AsEnum(FLooseMember In)
{
	return AsEnum(In.GetType(), In.GetValue().Meta, In.GetValue().Data.Enum);
}

inline FStructMember AsStruct(FLooseMember In)
{
	return AsStruct(In.GetType(), In.GetValue().Meta, In.GetValue().Data.Struct);
}

inline FStructView AsSource(FStructSchemaId Id, FSchemaBatchId Batch, FByteReader Data)
{
	return { {Id, Batch}, Data };
}

inline FStructView AsSource(FStructMember In, FSchemaBatchId Batch)
{
	check(In.State == ELooseState::Source);
	return { {In.Schema.Get(), Batch}, FByteReader(In.Data.Source, In.Num) };
}

static FLooseMember AsMember(FStructMember In)
{
	FLooseType Type = {.InnermostType = InnermostStaticStruct, .InnermostVersion = In.Version, .InnermostId = FInnerId(In.Id) };
	FLooseMetadata Meta = { .IsSet = 1, .IsFullyUpgraded = In.State == ELooseState::UpgradedLoose, .Mismatch = In.Mismatch, .Name = In.Name, .Num = In.Num };
	FLooseData Data = { .Struct = In.Data };	
	return FLooseMember(Type, {Meta, Data});
}

#if DO_CHECK

// Opaque enums ignore flag mode and reuse FInEnum/FOutEnum[Item] for simplicity
// ReflectItem lack type info and report flag enums as flat, this works around that
inline bool OpaqueEnumEquals(FInnermostType Actual, FInnermostType Expected) 
{
	return Actual == InnermostFlagEnum && Expected == InnermostFlatEnum;
}

void CheckRangeType(FLooseType Actual, uint16 NumNamed, FInnermostType InnermostType, uint8 NumRanges)
{
	FLooseType Expected = {.NumRanges = NumRanges, .InnermostType = InnermostType};

	checkf(Actual.NumRanges == NumRanges && (Actual.InnermostType == InnermostType || OpaqueEnumEquals(Actual.InnermostType, InnermostType)), 
		TEXT("Parameter is a %s, not a %s"), *TlsPrint(Actual), *TlsPrint(Expected));
	check(IsDecomposed(InnermostType) == !!NumNamed);
	check(!IsDecomposed(InnermostType) || Actual.InnermostId);
}
#endif

////////////////////////////////////////////////////////////////////////////////////////////////

FInStruct FIn::Struct() const
{
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostStaticStruct);
	check(Value);
	return FInStruct(Type, Value);
}

FInStruct FIn::OptStruct() const
{
	check(Type.OptionalParameter);
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostStaticStruct);
	return FInStruct(Type, Value);
}

FInAny FIn::StructAny() const
{
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostDynamicStruct);
	check(Value);
	return FInAny(Type, Value);
}

FInMembers FIn::StructMembers() const
{
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostDecomposedStruct);
	check(Value.Meta.Num > 0);
	check(Value);
	check(Value.Data.Struct.Loose);
	return FInMembers(Type, Value);
}

FInMembers FIn::OptStructMembers() const
{
	check(Type.OptionalParameter);
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostDecomposedStruct);
	check(!Value || Value.Meta.Num > 0);
	return FInMembers(Type, Value);
}

FInEnum FIn::Enum() const
{
	check(Type.IsEnum());
	check(!Type.InnermostType.Enum.IsDecomposed);
	check(Value.Meta.Num == 0);
	check(!Value.Meta.InnermostSchema); // All enum are loosened since out enum ranges cant mix loose/source enums
	check(Value);
	return FInEnum(Type, Value.Data.Enum.Loose.Enumerator);
}

////////////////////////////////////////////////////////////////////////////////////////////////

FOut::FOut(FOutParameter Param)
: FLooseMember(Param.Type, FLooseValue{{.Name = Param.Name, .Num = Param.NumInners}, {}})
{
	check(Param.NumInners == 0 || Param.Type.InnermostType.Kind == EInnermostKind::Enum || Param.Type.IsRange());
}

FOut::FOut(FOutParameter Param, FOut* Members, bool bSet)
: FLooseMember(Param.Type, FLooseValue{{.IsSet = bSet, .Name = Param.Name, .Num = Param.NumInners}, {.Struct = {.Loose = Members}}})
{
	check(Param.NumInners > 0);
}

FOutFlags FOut::EnumFlags()
{
	check(Type.IsEnum());
	check(Type.InnermostType.Enum.FlagMode);
	check(!Value.Meta.InnermostSchema);
	check(Value.Meta.Num > 0 && Value.Meta.Num <= 64);
	return FOutFlags(Type, Value);
}

FOutStruct FOut::Struct()
{
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostStaticStruct);
	return FOutStruct(Type, Value);
}

inline bool InnermostIsDecomposedStruct(FLooseType Type)
{
	return Type.InnermostIsStruct() && Type.InnermostType.Struct.IsDecomposed;
}

// Call Func with each struct of a [nested] range and the index of the struct among them all
template<typename FuncType>
uint64 VisitStructs(uint8 Depth, FLooseRange Range, FuncType&& Func, uint64 Idx = 0)
{
	if (Depth > 1)
	{
		for (FLooseRange Inner : MakeArrayView64(Range.Data.Ranges, Range.Num))
		{
			Idx = VisitStructs(Depth - 1, Inner, Func, Idx);
		}
	}
	else
	{
		for (FLooseValue& Struct : MakeArrayView64(Range.Data.Structs.Loose, Range.Num))
		{
			Func(Struct, Idx++);
		}
	}
	return Idx;
}

// Undo what the op assigned to the members, also in the structs listed inside
static void UnsetMembers(FLooseValue& Struct)
{
	for (FLooseMember& Member : MakeArrayView64(Struct.Data.Struct.Loose, Struct.Meta.Num))
	{
		const FLooseType Type = Member.GetType();
		FLooseValue& Value = Member.EditTypechecked();
		if (Type.IsRange())
		{
			checkf(!Value.Meta.IsSet, TEXT("EmptyStruct can't empty members with a range that the op has assigned or created"));
		}
		else if (Type.IsStruct() && IsDecomposed(Type.InnermostType))
		{
			// Keeps its list. An injected list is always set.
			UnsetMembers(Value);
			Value.Meta = {.IsSet = IsInjection(Type), .Name = Value.Meta.Name, .Num = Value.Meta.Num};
		}
		else
		{
			// An enum with listed enumerators keeps their count
			const bool bDecomposed = Type.InnermostIsEnum() && IsDecomposed(Type.InnermostType);
			Value = {{.Name = Value.Meta.Name, .Num = bDecomposed ? Value.Meta.Num : 0}, {}};
		}
	}
}

void FOutMembers::operator=(FEmptyStruct)
{
	UnsetMembers(Value);
	Value.Meta.IsSet = 1;
}

FOutMembers FOut::StructMembers()
{
	check(Type.IsStruct());
	check(Type.InnermostType == InnermostDecomposedStruct);
	check(!Value.Meta.InnermostSchema);
	check(Value.Meta.Num > 0);
	check(Value.Data.Struct.Loose); // Allocated up front, also while the struct is unset
	return FOutMembers(Type, Value);
}

void FOutStruct::operator=(FInStruct In)
{
	checkf(Type.InnermostId == In.GetType().InnermostId, TEXT("Set wrong struct type"));
	checkf(Type.InnermostVersion == In.GetType().InnermostVersion, TEXT("Set wrong struct version"));
	Value.SetNamed(In.GetValue());
}

void FOutAny::operator=(FInStruct In)
{
	Owner.RecordDynamicType(In.GetType());
	Value.SetNamed(In.GetValue());
}

void FOutEnum::operator=(FInEnum In)
{
	check(Type.Compare(In.Type));
	Value.Meta.IsSet = 1;
	Value.Data.Enum.Loose.Enumerator = In.Value;
}

void FOutFlag::operator=(bool bValue)
{
	Out.Meta.IsSet = 1;
	SetBit(Out.Data.Enum.Loose.Enumerator.Flags.Bits, Idx, bValue);
}

void FOutFlag::operator=(TOptional<bool> bValue)
{
	if (bValue)
	{
		operator=(*bValue);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////

void FOutBoolItem::operator=(bool bValue)
{
	if (bValue)
	{
		Out |= Mask;
	}
	else
	{
		Out &= ~Mask;
	}	
}

void FOutBoolIt::Increment()
{
	Mask <<= 1;
	if (Mask == 0)
	{
		++Byte;
		Mask = 1;
	}
}

void FOutEnumItem::operator=(FInEnum In)
{
	check(Type.Compare(In.Type));
	Out = In.Value;
}

void FOutEnumeratorItem::operator=(uint16 Index)
{
	check(Index < Max);
	Out.Index = Index;
}

void FOutFlagItem::operator=(bool bValue)
{
	SetBit(Out.Bits, Idx, bValue);
}

void FOutFlagsItem::operator=(uint64 Indices)
{
	check(FMath::FloorLog2_64(Indices) < Max);
	Out.Bits = Indices;
}

////////////////////////////////////////////////////////////////////////////////////////////////

void FOutRange::Set(const FInRange& In)
{
	check(In.NumNamed == NumNamed);
	checkf(!IsDecomposed(Out.GetType().InnermostType), TEXT("A range with listed members or enumerators can't be assigned, create it with New()"));
	if (ParentItem)
	{
		// The structs or enums of a range that an op gets are loose, like the ones an op creates
		check(In.Type.InnermostType == Out.GetType().InnermostType && In.Type.InnermostId == Out.GetType().InnermostId && In.Type.InnermostVersion == Out.GetType().InnermostVersion);
		Set(FLooseNestedRange{In.Value.Meta.Num, In.Value.Data.Range});
		return;
	}

	check(Out.GetType().Compare(In.Type));
	checkf(!Out.GetValue().Meta.IsSet, TEXT("Range was already assigned or created with New()"));
	Out.EditTypechecked().SetNamed(In.Value);
}

void FOutRange::Set(const FItems& In, uint8 NumRanges)
{
	check(In.NumNamed == NumNamed);
	checkf(!IsDecomposed(Out.GetType().InnermostType), TEXT("A range with listed members or enumerators can't be assigned, create it with New()"));
	check(In.Type.NumRanges == NumRanges - 1 && InnermostOf(In.Type).Compare(InnermostOf(Out.GetType())));
	Set(In.Value, In.bSet);
}

void FOutRange::Set(FLooseNestedRange In, bool bSet)
{
	if (ParentItem)
	{
		checkf(!ParentItem->Num, TEXT("Range was already assigned or created with New()"));
		*ParentItem = In;
		return;
	}

	FLooseValue& Value = Out.EditTypechecked();
	checkf(!Value.Meta.IsSet, TEXT("Range was already assigned or created with New()"));
	Value.Meta = {.IsSet = bSet, .Name = Value.Meta.Name, .Num = In.Num};
	Value.Data.Range = In.Data;
}

FRangeData FOutRange::NewRanges(uint64 Num, FContext Ctx) const
{
	return { .Ranges = FFriend::NewRange<FLooseNestedRange>(Ctx, Num) };
}
FRangeData FOutRange::NewStructs(uint64 Num, FContext Ctx) const
{
	return { .Structs = {.Loose = FFriend::NewRange<FLooseValue>(Ctx, Num)} };
}
FRangeData FOutRange::NewEnums(uint64 Num, FContext Ctx) const
{
	return { .Enums = {.Loose = FFriend::NewRange<FEnumLooseData>(Ctx, Num)} };
}
FRangeData FOutRange::NewEnumerators(uint64 Num, FContext Ctx) const
{
	return { .Enums = {.Loose = FFriend::NewRange<FEnumLooseData>(Ctx, Num)} };
}
FRangeData FOutRange::NewFlags(uint64 Num, FContext Ctx) const
{
	return { .Enums = {.Loose = FFriend::Scratch(Ctx).AllocateArray<FEnumLooseData>(Num, FEnumLooseData{.Decomposed = {.Flags = {}}})} };
}
FRangeData FOutRange::NewBools(uint64 Num, FContext Ctx) const
{
	return { .Arithmetics = {.Loose = FFriend::NewRange<uint8>(Ctx, (Num + 7) / 8)} };
}
FRangeData FOutRange::NewArithmetics(uint64 Num, FContext Ctx, uint32 SizeOf) const
{
	return { .Arithmetics = {.Loose = FFriend::Scratch(Ctx).AllocateZeroed(Num * SizeOf, SizeOf)} };
}

////////////////////////////////////////////////////////////////////////////////////////////////

FEnumLoosener::~FEnumLoosener()
{
	if (Exists() && !IsFlag())
	{
		TMap<uint64, FEnumeratorId> Empty;
		Swap(reinterpret_cast<FFlatEnumLoosener*>(Ptr & PtrMask)->ConstantNames, Empty);
	}
}

FEnumLooseners::FEnumLooseners(TConstArrayView<FEnumTransformation> Xforms, uint32 InNumStructs)
: Data(Xforms.GetData())
, NumStructs(InNumStructs)
, NumSchemas(InNumStructs + Xforms.Num())
{}

const FEnumLoosener& FEnumLooseners::operator[](FEnumSchemaId Id) const
{ 
	check(Id.Idx >= NumStructs && Id.Idx < NumSchemas);
	return Data[Id.Idx - NumStructs].Source;
}

static FEnumLooseners ViewLooseners(FBatchContext& Ctx)
{
	return FEnumLooseners(Ctx.Transformations.Enums, Ctx.Transformations.Schemas.NumStructs);
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FLooseType MakeLooseType(const FSourceSchemas& Schemas, FStructSchemaId Id)
{
	return { .InnermostType = InnermostStaticStruct, .InnermostVersion = Schemas.StructVersions[Id.Idx], .InnermostId = FInnerId(Schemas.RuntimeIds[Id]) };
}

static FStructSchemaId GetDeclaredSuper(const FSourceSchemas& Schemas, FStructSchemaId Id)
{
	return ResolveStructSchema(*Schemas.Batch, Id).GetSuper().Get();
}

// @return the schema of struct Id if the save skipped it and saved one of its supers, SavedAs, in its place
static FOptionalStructSchemaId FindSkippedSchema(const FTransformations& Xforms, FDeclId Id, FStructSchemaId SavedAs)
{
	if (Xforms.Schemas.RuntimeIds[SavedAs] == Id)
	{
		return NoId;
	}

	const int32 Idx = Xforms.StructLookup.FindId(Id).AsInteger(); // Follows schema order
	checkf(Idx >= 0 && static_cast<uint32>(Idx) < Xforms.Schemas.NumStructs, TEXT("'%s' was saved in place of '%s', which has no schema in the batch. Only a super that the save skipped has another struct saved in its place."),
		*TlsDebug->Print(Xforms.Schemas.RuntimeIds[SavedAs]), *TlsDebug->Print(Id));
	return FStructSchemaId{ static_cast<uint32>(Idx) };
}

// @return whether a saved struct Id must be upgraded
static bool IsUnmatched(const FTransformations& Xforms, FDeclId Id, FStructSchemaId SavedAs)
{
	if (Xforms.UnmatchedStructs[SavedAs.Idx])
	{
		return true;
	}

	// A matching struct can be saved in place of supers that changed, e.g. were bumped or renamed
	if (const FOptionalStructSchemaId Skipped = FindSkippedSchema(Xforms, Id, SavedAs))
	{
		for (FStructSchemaId It = Skipped.Get(); It != SavedAs; It = GetDeclaredSuper(Xforms.Schemas, It))
		{
			if (Xforms.UnmatchedStructs[It.Idx])
			{
				return true;
			}
		}
	}

	return false;
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FEnumeratorData Loosen(const FFlatEnumLoosener& Loosener, uint64 Constant)
{
	return { .Flat = Loosener.ConstantNames.FindChecked(Constant) };
}

static FEnumeratorData Loosen(const FFlagEnumLoosener& Loosener, uint64 Flags)
{
	FEnumeratorIdSet Out;
	for (uint8 FlagIdx : BitIndices(Flags))
	{
		FEnumeratorId Name = Loosener.FlagNames[FlagIdx];
		check(Name.Idx < 64); // todo: support >64 loose enumerators (e.g. scratch allocate bitset and maybe store num words in FLooseMeta::Num)
		Out.Bits |= uint64(1) << Name.Idx;
	}
	return { .Flags = Out };
}

static FEnumeratorData Loosen(const FEnumLoosener& Loosener, uint64 Constant)
{
	// @see LoosenerRequired()
	return	!Loosener.Exists()	? BitCast<FEnumeratorData>(Constant) :
			Loosener.IsFlag()	? Loosen(Loosener.AsFlag(), Constant) : Loosen(Loosener.AsFlat(), Constant);
}

static uint64 Fasten(TConstArrayView<FEnumerator> Enumerators, FEnumeratorId Flat, const FEnumeratorIndexer& Indexer)
{
	FNameId Name = Indexer.Resolve(Flat);
	const FEnumerator* Enumerator = Algo::FindBy(Enumerators, Name, &FEnumerator::Name);
	check(Enumerator);
	return Enumerator->Constant;
}

static uint64 Fasten(TConstArrayView<FEnumerator> Enumerators, FEnumeratorIdSet Flags, const FEnumeratorIndexer& Indexer)
{
	// opt: O(N^2). Make a FEnumFlagFastener with e.g. TMap<FEnumeratorId, uint64> or TSet<FEnumeratorId> + Decl ptr
	uint64 Constants = 0;
	for (FEnumeratorId Flag : Flags)
	{
		Constants |= Fasten(Enumerators, Flag, Indexer);
	}
	return Constants;
}

static uint64 Fasten(FEnumFastener Fastener, FEnumeratorId Flat, const FEnumeratorIndexer& Indexer)
{
	return Fastener.Decl ? Fasten(Fastener.Decl->GetEnumerators(), Flat, Indexer) : Flat.Idx;
}

static uint64 Fasten(FEnumFastener Fastener, FEnumeratorIdSet Flags, const FEnumeratorIndexer& Indexer)
{
	return Fastener.Decl ? Fasten(Fastener.Decl->GetEnumerators(), Flags, Indexer) : Flags.Bits;
}

////////////////////////////////////////////////////////////////////////////////////////////////

static uint64 GetIntegerValue(FLeafView In)
{
	if (In.Leaf.Type == ELeafType::Bool)
	{
		return In.Value.bValue;
	}

	uint64 Out = 0;
	FMemory::Memcpy(&Out, In.Value.Ptr, SizeOf(In.Leaf.Width));
	return Out;
}

FLooseMemberReader::FLooseMemberReader(const FLooseSchema& Schema, FStructView Source, FEnumLooseners InLooseners, FScratchAllocator& InScratch)
: FMemberReader(Source)
, Parameters(Schema.Members)
, Scratch(InScratch)
, Looseners(InLooseners)
{}

FLooseParameter FLooseMemberReader::Peek() const
{
	check(HasMore());
	return Parameters[MemberIdx];
}

FLooseValue FLooseMemberReader::Grab()
{
	FLooseParameter Next = Peek();
	if (Next.Type.IsRange())
	{
		FRangeMember Range = ToLooseRange(Next.Name, Next.Type, FMemberReader::GrabRange());
		return { Range.Meta, { .Range = Range.Data } };
	}
	else if (Next.Type.IsStruct())
	{
		FStructView Struct = FMemberReader::GrabStruct();
		FLooseMetadata Meta = { .IsSet = 1, .Name = Next.Name, .InnermostSchema = Struct.Schema.Id, .Num = Struct.Values.CheckableSize() };
		return { Meta, {.Struct = { Struct.Values.Peek() }} };
	}
	
	FLeafView Leaf = GrabLeaf();
	uint64 Value = GetIntegerValue(Leaf);
	FLooseMetadata Meta = { .IsSet = 1, .Name = Next.Name };

	if (Leaf.Enum)
	{
		const FEnumLoosener& Loosener = Looseners[Leaf.Enum.Get()];
		if (Loosener.Needed())
		{
			FEnumeratorData Data = Next.Type.InnermostType.Enum.FlagMode 
								 ? Loosen(Loosener.AsFlag(), Value)
								 : Loosen(Loosener.AsFlat(), Value);
			return { Meta, {.Enum = {.Loose = {.Enumerator = Data }}} };		
		}
		else // source schema matches declaration
		{
			Meta.InnermostSchema = ToOptionalSchema(Leaf.Enum);
			return { Meta, {.Enum = {.Source = Value}} };	
		}
	}
	else
	{
		return { Meta, FLooseData{.Arithmetic = Value} };
	}
}

FRangeMember FLooseMemberReader::ToLooseRange(FParameterId Name, FLooseType Type, FRangeView Range)
{
	FOptionalSchemaId SchemaId = GetSchema(Range).InnermostSchema;
	FLooseMetadata Meta = { .IsSet = 1, .IsSourceRange = 1, .Name = Name, .InnermostSchema = SchemaId, .Num = Range.Num() };
	if (Type.NumRanges > 1)
	{
		Meta.IsSourceRange = 0;
		return { Type, Meta, {.Ranges = LoosenRanges(Range.AsRanges())} };
	}
	else if (Type.InnermostType.Kind == EInnermostKind::Struct)
	{
		return { Type, Meta, {.Structs = {.Source = GetValues(Range).GetData()}} };
	}
	else if (Type.InnermostType.Kind == EInnermostKind::Enum)
	{
		return { Type, Meta, {.Enums = {.Source = GetValues(Range).GetData()}} };
	}
	else
	{
		return { Type, Meta, {.Arithmetics = {.Source = GetValues(Range).GetData()}} };
	}
}

FLooseNestedRange* FLooseMemberReader::LoosenRanges(FNestedRangeView Ins)
{
	checkSlow(Ins.GetSchema().ItemType.IsRange());
	FLooseNestedRange* Outs = Scratch.AllocateArray<FLooseNestedRange>(Ins.Num());
	FLooseNestedRange* OutIt = Outs;
	FMemberType ItemType = Ins.GetSchema().NestedItemTypes[0];
	bool bEnum = IsEnum(ItemType);
	if (ItemType.IsRange())
	{
		for (FRangeView In : Ins)
		{
			*OutIt++ = { In.Num(), {.Ranges = LoosenRanges(In.AsRanges())} };
		}
	}
	else if (ItemType.IsStruct())
	{
		for (FRangeView In : Ins)
		{
			*OutIt++ = { In.Num(), {.Structs = {.Source = GetValues(In).GetData()}} };
		}
	}
	else if (bEnum)
	{
		for (FRangeView In : Ins)
		{
			*OutIt++ = { In.Num(), {.Enums = {.Source = GetValues(In).GetData()}} };
		}
	}
	else
	{
		for (FRangeView In : Ins)
		{
			*OutIt++ = { In.Num(), {.Arithmetics = {.Source = GetValues(In).GetData()}} };
		}
	}

	return Outs;
}

////////////////////////////////////////////////////////////////////////////////////////////////

template<class T>
T PopFirst(TArrayView<T>& View)
{
	T Out = View[0];
	View.RightChopInline(1);
	return Out;
}

template<class T, typename SizeType>
TArrayView<T, SizeType> PopFront(TArrayView<T, SizeType>& View, int64 Num)
{
	TArrayView<T, SizeType> Out = View.Slice(0, static_cast<SizeType>(Num));
	View = TArrayView<T, SizeType>(Out.GetData() + Num, View.Num() - static_cast<SizeType>(Num));
	return Out;
}

template<class T, typename SizeType>
void MemcpyView(T* Dst, TConstArrayView<T, SizeType> Src)
{
	FMemory::Memcpy(Dst, Src.GetData(), Src.NumBytes());
}

template<class T, typename U>
void MemcpyView(T* Dst, U&& Src)
{
	MemcpyView(Dst, MakeConstArrayView(Src));
}

////////////////////////////////////////////////////////////////////////////////////////////////

static constexpr uint32 OutputStackSize = 2048;

FOutputStack::FOutputStack(FScratchAllocator& InScratch)
: Data(static_cast<FOut*>(InScratch.Allocate(sizeof(FOut) * 2048, alignof(FOut))))
, Scratch(InScratch)
{}

// Pop an op output parameter and the parameters of its struct members, mirrors FOutputStack::Push()
static FOutParameter PopOutput(TConstArrayView<FOutParameter>& InOutParams)
{
	FOutParameter Out = PopFirst(/* in-out */ InOutParams);
	if (Out.Type.InnermostIsStruct()) // Enums list enumerators, which aren't parameters
	{
		for (uint8 Idx = 0; Idx < Out.NumInners; ++Idx)
		{
			(void)PopOutput(/* in-out */ InOutParams);
		}
	}
	return Out;
}

static FOut CreateOutput(FOutParameter Param, TConstArrayView<FOutParameter>& InOutParams, FScratchAllocator& Scratch, bool bInjected);

// @param bInjected	the output injects, its member lists are always set
static FOut* CreateOutputMembers(uint32 Num, TConstArrayView<FOutParameter>& InOutParams, FScratchAllocator& Scratch, bool bInjected)
{
	FOut* Members = static_cast<FOut*>(Scratch.Allocate(sizeof(FOut) * Num, alignof(FOut)));
	for (uint32 Idx = 0; Idx < Num; ++Idx)
	{
		FOutParameter Member = PopFirst(InOutParams);
		new (Members + Idx) FOut(CreateOutput(Member, InOutParams, Scratch, bInjected));
	}
	return Members;
}

// Create an op output, or a member of one, and pop the parameters of its own members
static FOut CreateOutput(FOutParameter Param, TConstArrayView<FOutParameter>& InOutParams, FScratchAllocator& Scratch, bool bInjected)
{
	if (!Param.NumInners || !Param.Type.InnermostIsStruct())
	{
		return FOut(Param);
	}

	// A member list inside a struct emitted whole never injects, however it was listed
	if (!bInjected)
	{
		Param.Type.SomeMembersParameter = 0;
	}

	if (!Param.Type.IsRange())
	{
		return FOut(Param, CreateOutputMembers(Param.NumInners, /* in-out */ InOutParams, Scratch, bInjected), bInjected);
	}

	// The structs of a range get their members when the op creates the range
	const FOutParameter* Members = InOutParams.GetData();
	for (uint8 Idx = 0; Idx < Param.NumInners; ++Idx)
	{
		(void)PopOutput(/* in-out */ InOutParams);
	}
	FOut Out(Param);
	FFriend::Edit(Out).EditTypechecked().Data.Range.Arithmetics.Source = Members; // Until the op creates the range
	return Out;
}

// A range that the op didn't create holds its member parameters, which must not be read as structs
static void ClearUncreatedRange(FLooseValue& Value)
{
	Value = {{.Name = Value.Meta.Name}, {}};
}

// @return the parameters of a struct's members, and of the members inside them
static TConstArrayView<FOutParameter> ViewMembers(const FOutParameter* First, uint32 NumMembers)
{
	const FOutParameter* It = First;
	for (; NumMembers; --NumMembers, ++It)
	{
		NumMembers += It->Type.InnermostIsStruct() ? It->NumInners : 0;
	}
	return MakeArrayView(First, static_cast<int32>(It - First));
}

static void CheckNumNamed(const FLooseMember& Range, uint16 NumNamed)
{
	checkf(NumNamed == Range.GetValue().Meta.Num, TEXT("The output lists %d members of each struct, not %d"), static_cast<int32>(Range.GetValue().Meta.Num), NumNamed);
}

FOutRange::FOutRange(FLooseMember& O, uint16 N)
: Out(O)
, NumNamed(N)
, ParentItem(nullptr)
, Members(InnermostIsDecomposedStruct(O.GetType()) && !O.GetValue().Meta.IsSet ? static_cast<const FOutParameter*>(O.GetValue().Data.Range.Arithmetics.Source) : nullptr)
{
	if (Members)
	{
		CheckNumNamed(Out, NumNamed);
	}
}

FRangeData FOutRange::NewMembers(uint64 Num, FContext Ctx) const
{
	checkf(Members, TEXT("Range was already assigned or created with New()"));

	// Each struct is unset until the op assigns one of its members
	const TConstArrayView<FOutParameter> AllMembers = ViewMembers(Members, NumNamed);
	FLooseValue* Structs = FFriend::NewRange<FLooseValue>(Ctx, Num);
	for (FLooseValue& Struct : MakeArrayView64(Structs, Num))
	{
		TConstArrayView<FOutParameter> Params = AllMembers;
		Struct.Meta.Num = NumNamed;
		Struct.Data.Struct.Loose = FFriend::Edit(CreateOutputMembers(NumNamed, /* in-out */ Params, FFriend::Scratch(Ctx), IsInjection(Out.GetType())));
	}
	return { .Structs = {.Loose = Structs} };
}

FOuts FOutputStack::Push(TConstArrayView<FOutParameter> Params)
{
	check(Num + Params.Num() < OutputStackSize);

	// TPagedArray impl -- requires adding TPagedArray::SetNumUninitialized
	//int32 Idx = Stack.Num();
	//Stack.SetNumUninitialized(Idx + Params.Num());
	//check(&Stack[Idx + Params.Num() - 1] - &Stack[Idx] == Params.Num() - 1);
	//// Copy expected types so FOut can type-check
	//FOut* OutIt = &Stack[Idx];
	//for (FLooseParameter Param : Params)
	//{
	//	new (OutIt++) FOut(Param); 
	//}

	const int32 Idx = Num;
	while (!Params.IsEmpty())
	{
		FOutParameter Param = PopFirst(/* in-out */ Params);
		new (Data + Num) FOut(CreateOutput(Param, /* in-out */ Params, Scratch, IsInjection(Param.Type)));
		++Num;
	}
	
	return MakeArrayView(Data + Idx, Num - Idx);
}

void FOutputStack::Pop(int32 InNum)
{
	static_assert(std::is_trivially_destructible_v<FOut>);
	checkSlow(Num >= InNum);
	Num -= InNum;
}

FOutputScope::FOutputScope(FOutputStack& InStack, TConstArrayView<FOutParameter> Params)
: Stack(InStack)
, Outputs(Stack.Push(Params))
{}

////////////////////////////////////////////////////////////////////////////////////////////////

inline TConstArrayView<const FVersionUpgrades*> ViewVersions(const FStructUpgrades& Struct)
{
	return MakeArrayView(Struct.Versions, Struct.NumVersions);
}

inline const FVersionUpgrades* FindVersion(const FStructUpgrades& Struct, uint16 Version)
{
	return Version >= Struct.FirstVersion && Version < Struct.FirstVersion + Struct.NumVersions
		? Struct.Versions[Version - Struct.FirstVersion] : nullptr;
}

inline const FVersionUpgrades* GetVersion(const FStructUpgrades& Struct, uint16 Version)
{
	check(Version >= Struct.FirstVersion && Version < Struct.FirstVersion + Struct.NumVersions);
	return Struct.Versions[Version - Struct.FirstVersion];
}

using FStepOrMismatch = TValueOrError<FStep, EMismatch>; // Outdated, Future or Unknown if the version can't be upgraded

// @param Upgrades	null if the struct has no chronicle
// @param Declared	version that the struct is declared as, unset if it isn't declared
static FStepOrMismatch FindStep(const FStructUpgrades* Upgrades, FOptionalVersion Declared, FDeclId Id, uint16 Version)
{
	if (!Upgrades && !Declared)
	{
		return MakeError(EMismatch::Unknown);
	}

	// A renamed struct has no version after the renamed one
	const bool bRenamed = Upgrades && Upgrades->RenamedTo;
	const int32 Last = Upgrades ? Upgrades->FirstVersion + Upgrades->NumVersions - 1 : Declared.Get();
	const int32 First = Upgrades ? Upgrades->FirstVersion : Last;
	const int32 Latest = Upgrades && !bRenamed ? Upgrades->FinalVersion : Last;
	if (Version < First || Version > Latest)
	{
		return MakeError(Version < First ? EMismatch::Outdated : EMismatch::Future);
	}

	const FVersionUpgrades* Ops = Upgrades ? FindVersion(*Upgrades, Version) : nullptr;
	if (bRenamed && Version == Last)
	{
		return MakeValue(FStep{Ops, Upgrades->RenamedTo.Get(), Upgrades->FinalVersion, false});
	}
	else if (Version < Latest)
	{
		return MakeValue(FStep{Ops, Id, static_cast<uint16>(Version + 1), false});
	}
	else if (!Declared)
	{
		// The final step types its outcome by the declaration
		return MakeError(EMismatch::Unknown);
	}

	return MakeValue(FStep{Ops, Id, Version, true});
}

// Link-time step lookup
struct FSteps
{
	const TMap<FDeclId, FStructUpgradesPtr>&	Upgrades;
	const IDeclarations&						Declarations;
};

static FSteps GetSteps(const FHistory& History)
{
	return {History.CompiledUpgrades, History.Latest};
}

static FStepOrMismatch FindStep(FSteps Steps, FDeclId Id, uint16 Version)
{
	const FStructUpgradesPtr* Upgrades = Steps.Upgrades.Find(Id);
	const FStructDeclaration* Declared = Steps.Declarations.Find(Id);
	return FindStep(Upgrades ? Upgrades->Get() : nullptr, Declared ? FOptionalVersion(Declared->Version) : FOptionalVersion(), Id, Version);
}

// Run-time lookup, the batch has an entry for every struct that is saved or that ops name
static FStepOrMismatch FindStep(const FTransformations& Xforms, FDeclId Id, uint16 Version)
{
	const int32 Idx = Xforms.StructLookup.FindId(Id).AsInteger();
	return FindStep(Xforms.Structs[Idx].Upgrades, Xforms.DeclaredVersions[Idx], Id, Version);
}

// @param Steps	FSteps of the history or the transformations of a batch
// @return whether upgrading a struct, or the structs of a range, step by step gives it another type
template<class StepsType>
static bool CanBecome(const StepsType& Steps, FLooseType From, FLooseType To)
{
	// A decomposed type marks where an outer writes members into the struct, it isn't a value
	if (From.NumRanges != To.NumRanges || !From.InnermostIsStruct() || !To.InnermostIsStruct() || !From.InnermostId || !To.InnermostId ||
		IsDecomposed(From.InnermostType) || IsDecomposed(To.InnermostType))
	{
		return false;
	}

	// Renames don't form a cycle
	const FDeclId ToId = To.InnermostId.Get().AsStructDeclId();
	FDeclId Id = From.InnermostId.Get().AsStructDeclId();
	uint16 Version = From.InnermostVersion;
	for (FStepOrMismatch Step = FindStep(Steps, Id, Version); Step.HasValue() && !Step.GetValue().bFinal; Step = FindStep(Steps, Id, Version))
	{
		Id = Step.GetValue().NextId;
		Version = Step.GetValue().NextVersion;
		if (Id == ToId && Version == To.InnermostVersion)
		{
			return true;
		}
	}
	return false;
}

template<class StepsType>
static bool Reaches(const StepsType& Steps, FLooseType From, FLooseType To)
{
	return From.Compare(To) || CanBecome(Steps, From, To);
}

template<class StepsType>
static FStepOrMismatch FindStep(const StepsType& Steps, FLooseType Type)
{
	return FindStep(Steps, Type.InnermostId.Get().AsStructDeclId(), Type.InnermostVersion);
}

static const FLooseSchema* ObtainTargetSchema(FBatchContext& Ctx, FDeclId Id)
{
	const FLooseSchema*& Cache = Ctx.Transformations[Id].TargetSchema;
	if (!Cache)
	{
		Cache = Ctx.TargetSchemas.Obtain(Id, Ctx.Declarations, Ctx.LooseIds.Get(Id));
	}
	return Cache;
}

static FLooseType GetNextType(FLooseType Type, FStep Step)
{
	Type.InnermostId = FInnerId(Step.NextId);
	Type.InnermostVersion = Step.NextVersion;
	return Type;
}

template<class StepsType>
static FLooseType FindLastType(const StepsType& Steps, FLooseType Type)
{
	if (Type.InnermostIsStruct() && Type.InnermostId)
	{
		// Renames don't form a cycle
		for (FStepOrMismatch Step = FindStep(Steps, Type); Step.HasValue() && !Step.GetValue().bFinal; Step = FindStep(Steps, Type))
		{
			Type = GetNextType(Type, Step.GetValue());
		}
	}
	return Type;
}

// @return whether two whole values are the same struct at some stage of its upgrades
template<class StepsType>
static bool SameChain(const StepsType& Steps, FLooseType A, FLooseType B)
{
	return !IsDecomposed(A.InnermostType) && !IsDecomposed(B.InnermostType) && FindLastType(Steps, A).Compare(FindLastType(Steps, B));
}

// @return whether a whole member that an outer injects replaces a value that reaches its mark. It replaces the member at the
//		   stage of its upgrades that is injected and at later stages. An earlier stage is first upgraded for the matches before the mark.
template<class StepsType>
static bool Replaces(const StepsType& Steps, FLooseType Mark, FLooseType Value)
{
	return !IsDecomposed(Mark.InnermostType) && Reaches(Steps, Mark, Value);
}

// @return the type of what remains of a decomposed struct member, which the ops of its version have upgraded a step
template<class StepsType>
static FLooseType GetRemainsType(const StepsType& Steps, FLooseType Type)
{
	// A struct that can't be upgraded keeps its type
	const FStepOrMismatch Step = FindStep(Steps, Type);
	return Step.HasValue() ? GetNextType(Type, Step.GetValue()) : Type;
}

inline TConstArrayView<FMiniSlice> ViewNameMatches(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.NameMatches, static_cast<int32>(Version.NumNames));
}

inline TConstArrayView<FMemberMatch> ViewMatches(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetMatches(), static_cast<int32>(Version.NumMatches));
}

// @return the matches of a member name, in the order that a value travels them
inline TConstArrayView<FMemberMatch> ViewTimeline(const FVersionUpgrades& Version, FParameterId Name)
{
	const FMiniSlice Slice = Version.NameMatches[Name.Idx];
	return MakeArrayView(Version.GetMatches() + Slice.Idx, static_cast<int32>(Slice.Num));
}

inline TConstArrayView<FOp> ViewOps(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetOps(), static_cast<int32>(Version.NumOps));
}

inline TConstArrayView<FDecompositionPtr> ViewDecompositions(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetDecompositions(), static_cast<int32>(Version.NumDecompositions));
}

inline TConstArrayView<FDecomposedTarget> ViewDecompTargets(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetDecompTargets(), static_cast<int32>(Version.Split.NumTargets));
}

inline TConstArrayView<FDecomposedTarget> ViewInjectors(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetInjectors(), static_cast<int32>(Version.Split.NumInjectors));
}

// Extraction targets followed by injectors
inline TConstArrayView<FDecomposedTarget> ViewAllTargets(const FVersionUpgrades& Version)
{
	return MakeArrayView(Version.GetDecompTargets(), Version.Split.NumTargets + Version.Split.NumInjectors);
}

inline TConstArrayView<FOutParameter> ViewOutputs(const FVersionUpgrades& Version, FOp Op)
{
	return MakeArrayView(Version.GetOutputs() + Op.Outputs.Idx, Op.Outputs.Num);
}

inline TConstArrayView<FDecomposedTarget> ViewDecompTargets(const FEnumDecomposition& Decomp)
{
	return MakeArrayView(&Decomp.Target, 1);
}

inline TConstArrayView<FDecomposedTarget> ViewDecompTargets(FDecompositionPtr Decomp, FLooseType Type)
{
	return Type.InnermostIsStruct() ? ViewDecompTargets(*Decomp.Struct) : ViewDecompTargets(*Decomp.Enum);
}

////////////////////////////////////////////////////////////////////////////////////////////////

inline bool Flip(FBitReference Bit)
{
	Bit = !Bit;
	return Bit;
}

static void ConstructTypedMembers(TArrayView<FLooseMember> Out, int32 NumExtracted, TConstArrayView<FMiniSlice> NameMatches, TConstArrayView<FMemberMatch> Matches, TConstArrayView<FDecompositionPtr> Decomps)
{
	TBitArray<> Done(false, Out.Num());
	
	for (const FMiniSlice& MatchSlice : NameMatches)
	{
		uint16 NameIdx = static_cast<uint16>(&MatchSlice - NameMatches.GetData());
		for (FMemberMatch Match : Matches.Slice(MatchSlice.Idx, MatchSlice.Num))
		{
			if (Match.What == EMatch::Extract)
			{
				check(Flip(Done[Match.Dest.Extract]));
				new (&Out[Match.Dest.Extract]) FLooseMember(Match.Type, {{.Name = {NameIdx}}});
			}
			else if (Match.What == EMatch::Inject)
			{
				const int32 WithheldIdx = NumExtracted + Match.Dest.Inject;
				check(Flip(Done[WithheldIdx]));
				new (&Out[WithheldIdx]) FLooseMember(Match.Type, {{.Name = {NameIdx}}});
			}
			else if (Match.What == EMatch::Decomp)
			{
				FDecompositionPtr Decomp = Decomps[Match.Dest.Decomp];
				FLooseType Type = MarkDecomposed(Match.Type);
				for (FDecomposedTarget Target : ViewDecompTargets(Decomp, Type))
				{
					if (Target.What == EMatch::Extract)
					{
						// Same type as Take() gives the extracted member, the match might belong to a lower outer
						Type.OptionalParameter = Target.Optional;
						Type.SomeMembersParameter = Target.Access == EAccess::SomeMembers;
						check(Flip(Done[Target.Dest.Extract]));
						new (&Out[Target.Dest.Extract]) FLooseMember(Type, {{.Name = {NameIdx}}});
					}
				}
			}
		}
	}
	check(Done.Find(false) == INDEX_NONE);
}

static FRoutes* CreateRoutes(FScratchAllocator& Scratch, const FVersionUpgrades& Upgrades, IExtractor& Extractor)
{
	const FDecomposedSplit Split = Upgrades.Split;
	const int32 NumMembers = Split.TotalMembers + Split.TotalInjected;
	const FRoutes Header = { Split, Extractor, Split.NumInjectors ? MAX_uint64 >> (64 - Split.NumInjectors) : 0 };
	const uint32 Size = offsetof(FRoutes, Members) + NumMembers * sizeof(FLooseMember) + Split.NumTargets * sizeof(uint16) + Split.TotalInjected * sizeof(EInjection);
	static_assert(alignof(FLooseMember) >= alignof(uint16) && alignof(uint16) >= alignof(EInjection), "Trailing arrays are stored in falling alignment order, without padding");
	static_assert(uint8(EInjection::Open) == 0, "Zeroed injections are open");
	FRoutes* Out = new (Scratch.AllocateZeroed(Size, alignof(FRoutes))) FRoutes(Header);

	// Extract type information from matches to type-check optional inputs in op execution
	ConstructTypedMembers(/* out */ MakeArrayView(Out->Members, NumMembers), Split.TotalMembers, ViewNameMatches(Upgrades), ViewMatches(Upgrades), ViewDecompositions(Upgrades));

	// Initialize target counters for countdown
	uint16* TargetCounterIt = Out->GetTargetCounters();
	for (FDecomposedTarget Target : ViewDecompTargets(Upgrades))
	{
		*TargetCounterIt++ = Target.NumMembers;
	}

	return Out;
}

static TArrayView<FInputDependencies*> AllocatePartialInputs(FScratchAllocator& Scratch, uint16 MaxOps)
{
	FInputDependencies** Deps = MaxOps ? Scratch.AllocateArray<FInputDependencies*>(MaxOps, nullptr) : nullptr;
	return MakeArrayView(Deps, MaxOps);
}

static TArrayView<uint64> AllocateCompleteInputs(FScratchAllocator& Scratch, int32 MaxOps)
{
	const int32 NumWords = (MaxOps + 63) / 64;
	return MakeArrayView(NumWords ? Scratch.AllocateArray<uint64>(NumWords, uint64(0)) : nullptr, NumWords);
}

static bool HasPolyaryOps(const FVersionUpgrades& Version)
{
	for (FOp Op : ViewOps(Version))
	{
		if (Op.NumInputs() > 1)
		{
			return true;
		}
	}
	return false;
}

// Only versions that inject into inner structs, or might forward what an outer injects, need to keep track of them
static TArrayView<FParkedInner> AllocateParked(FScratchAllocator& Scratch, const FVersionUpgrades& Version)
{
	uint16 Num = Version.NumInjections || Version.Split.NumInjectors ? Version.NumDecompositions : 0;
	return MakeArrayView(Num ? Scratch.AllocateArray<FParkedInner>(Num, FParkedInner{}) : nullptr, Num);
}

// Versions without ops of their own share this
static const FVersionUpgrades NoOps = {};

FInstanceUpgrader::FInstanceUpgrader(FBatchContext& InCtx, FStep InStep, FInstanceInfo Nfo)
: Ctx(InCtx)
, Step(InStep)
, Info(Nfo)
, Current(InStep.Ops ? InStep.Ops : &NoOps)
, NumNames(Current->NumNames)
, PartialInputs(AllocatePartialInputs(Ctx.Scratch, HasPolyaryOps(*Current) ? Current->NumOps : 0))
, CompleteInputs(AllocateCompleteInputs(Ctx.Scratch, Current->NumOps))
, Parked(AllocateParked(Ctx.Scratch, *Current))
{
}

FInstanceUpgrader::FInstanceUpgrader(FBatchContext& InCtx, FStep InStep, const FVersionUpgrades& Linked, FInstanceInfo Nfo, IExtractor& Outer)
: Ctx(InCtx)
, Step(InStep)
, Info(Nfo)
, Current(&Linked)
, NumNames(Linked.NumNames)
, PartialInputs(AllocatePartialInputs(Ctx.Scratch, HasPolyaryOps(Linked) ? Linked.NumOps : 0))
, CompleteInputs(AllocateCompleteInputs(Ctx.Scratch, Linked.NumOps))
, Parked(AllocateParked(Ctx.Scratch, Linked))
, Routes(CreateRoutes(Ctx.Scratch, Linked, Outer))
{
	check(Linked.Split.NumTargets + Linked.Split.NumInjectors > 0);
}

// @return the step of a decomposed member, which only finishes the member if this step finishes its own struct
FStep FInstanceUpgrader::FindMemberStep(FDeclId Id, uint16 Version) const
{
	// A member that can't be upgraded is still decomposed. What remains keeps its type and is flagged when it's finished.
	const FStepOrMismatch Found = FindStep(Ctx.Transformations, Id, Version);
	FStep Out = Found.HasValue() ? Found.GetValue() : FStep{nullptr, Id, Version, false};
	Out.bFinal &= Step.bFinal;
	return Out;
}

FInstanceUpgrader::~FInstanceUpgrader()
{
	check(NumParked == 0);
}

static FLooseMember MakeMember(FLooseParameter Param)
{
	FLooseValue UnsetNamedValue = {{.Name = Param.Name}, {}};
	return FLooseMember(Param.Type, UnsetNamedValue);
}

static TArrayView<FLooseMember> CreateUntypedMembers(uint16 Num, FBatchContext& Ctx)
{
	FLooseMember* Out = Ctx.Scratch.AllocateUninitialized<FLooseMember>(Num);
	for (uint16 Idx = 0; Idx < Num; ++Idx)
	{
		new (Out + Idx) FLooseMember(Ctx.UnknownType, {{.Name = {Idx}}});
	}
	return MakeArrayView(Out, Num);
}

static TArrayView<FLooseMember> CreateMembersInNameOrder(TConstArrayView<FLooseParameter> Params, FBatchContext& Ctx)
{
	int32 Num = 0;
	for (FLooseParameter Param : Params)
	{
		Num = FMath::Max(Num, Param.Name.Idx + 1);
	}

	TArrayView<FLooseMember> Out = CreateUntypedMembers(IntCastChecked<uint16>(Num), Ctx);
	for (FLooseParameter Param : Params)
	{
		check(Out[Param.Name.Idx].GetType().CompareAll(Ctx.UnknownType));
		Out[Param.Name.Idx] = FLooseMember(Param.Type, Out[Param.Name.Idx].GetValue());
	}

	return Out;
}

void FInstanceUpgrader::Expect()
{
	const FLooseSchema* Target = Step.bFinal ? ObtainTargetSchema(Ctx, Info.Id) : nullptr;
	check(Target || !Step.bFinal);
	Outcome = Target ? CreateMembersInNameOrder(Target->GetMembers(), Ctx)
					 : CreateUntypedMembers(IntCastChecked<uint16>(Ctx.LooseIds.Get(Info.Id).Num()), Ctx);
}

struct FMatchHelper
{
	explicit FMatchHelper(const FVersionUpgrades& Version)
	: NameMatches(ViewNameMatches(Version))
	, AllMatches(ViewMatches(Version))
	{}

	TConstArrayView<FMiniSlice>		NameMatches;
	TConstArrayView<FMemberMatch>	AllMatches;
};

void FInstanceUpgrader::Feed(FLooseMemberReader&& It)
{
	const FMatchHelper Helper(*Current);
	while (It.HasMore())
	{
		FLooseParameter Next = It.Peek();
		Dispatch(Next.Type, It.Grab(), /* MatchFrom */ 0, Helper);
	}
	bFedOrAbsent = true;
}

void FInstanceUpgrader::Feed(TConstArrayView<FLooseMember> Members)
{
	// Members can outnumber NumNames, e.g. if names were indexed after ops were compiled or a renamed struct had more names
	const FMatchHelper Helper(*Current);
	for (FLooseMember Member : Members)
	{
		if (Member)
		{
			Dispatch(Member.GetType(), Member.GetValue(), /* MatchFrom */ 0, Helper);
		}
	}
	bFedOrAbsent = true;
}

void FInstanceUpgrader::Feed(FStructMember In)
{
	check(Info.Version == In.Version);
	check(In.Mismatch == EMismatch::No);

	switch (In.State)
	{
		case ELooseState::Source:
		{
			if (const FOptionalStructSchemaId Skipped = FindSkippedSchema(Ctx.Transformations, In.Id, In.Schema.Get()))
			{
				// What was saved is the super of this struct
				const FSourceSchemas& Schemas = Ctx.Transformations.Schemas;
				check(Schemas.StructVersions[Skipped.Get().Idx] == In.Version);
				const FLooseMetadata Meta = { .IsSet = 1, .Name = Ctx.LooseIds.Get(In.Id).IndexSuper(), .InnermostSchema = In.Schema.Get(), .Num = In.Num };
				Dispatch(MakeLooseType(Schemas, GetDeclaredSuper(Schemas, Skipped.Get())), {Meta, {.Struct = In.Data}}, /* MatchFrom */ 0);
				bFedOrAbsent = true;
				break;
			}

			const FLooseSchema& SourceSchema = *Ctx.Transformations[In.Schema.Get()].SourceSchema;
			check(SourceSchema.Version == In.Version);
			Feed(FLooseMemberReader(SourceSchema, AsSource(In, Ctx.Batch), ViewLooseners(Ctx), Ctx.Scratch));
			break;
		}
		case ELooseState::Loose:
		case ELooseState::UpgradedLoose: // E.g. moved whole to a member that is decomposed, the ops of its final version run again
			Feed(MakeArrayView(In.Data.Loose, IntCastChecked<int32>(In.Num)));
			break;
		default:
			checkf(false, TEXT("Unset"));
			break;
	}
}

// @return whether an unmatched struct, or range of structs, must be upgraded to become what is declared.
//		   Saved structs only if their schema doesn't match the declaration.
static bool NeedsStep(FLooseType Type, FLooseMetadata Meta, FBatchContext& Ctx)
{
	if (!Type.InnermostId || Type.InnermostType != InnermostStaticStruct) // todo: enums and dynamic structs
	{
		return false;
	}
	return Meta.IsSet && !Meta.IsFullyUpgraded &&
		(!Meta.InnermostSchema || IsUnmatched(Ctx.Transformations, Type.InnermostId.Get().AsStructDeclId(), FStructSchemaId{Meta.InnermostSchema.Get()}));
}

FORCENOINLINE static FLooseMember RunStep(FLooseType Type, FLooseValue Value, FStep Step, FBatchContext& Ctx)
{
	FStructMember In = AsStruct(Type, Value.Meta, Value.Data.Struct);
	FInstanceUpgrader Upgrader(Ctx, Step, {In.Id, In.Version, In.Name});
	return AsMember(Upgrader.Upgrade(In));
}

// @return whether a match that follows doesn't take the struct as it is but takes it once it has been upgraded further
bool FInstanceUpgrader::IsWanted(FLooseType Type, FParameterId Name, uint8 MatchFrom) const
{
	for (FMemberMatch Match : Name.Idx < NumNames ? ViewTimeline(*Current, Name).RightChop(MatchFrom) : TConstArrayView<FMemberMatch>())
	{
		// A mark replaces every later stage, also of a struct that is renamed into a later stage
		if (Match.What == EMatch::Inject	? SameChain(Ctx.Transformations, Match.Type, Type) && !Replaces(Ctx.Transformations, Match.Type, Type)
											: CanBecome(Ctx.Transformations, Type, Match.Type))
		{
			return true;
		}
	}
	return false;
}

// Source range of source structs -> loose range of source structs
static FStructRange LoosenStructRangeOnly(FLooseNestedRange Range, FSchemaId Schema, FScratchAllocator& Scratch)
{
	FLooseValue* Out = Scratch.AllocateArray<FLooseValue>(Range.Num, FLooseValue{{.IsSet = 1, .InnermostSchema = Schema}});
	FSourceStructRangeReader SourceIt(Range.Data.Structs, Range.Num);
	for (uint64 Idx = 0; Idx < Range.Num; ++Idx)
	{
		const FMemoryView Bytes = SourceIt.GrabSlice();
		Out[Idx].Meta.Num = Bytes.GetSize();
		Out[Idx].Data.Struct.Source = FStructView::MakeValues(Bytes).Peek();
	}
	return { .Loose = Out };
}

template<typename T, typename LoosenerType>
void LoosenEnums(FEnumLooseData* Dst, TConstArrayView64<T> Src, const LoosenerType& Loosener)
{
	for (T Constant : Src)
	{
		*Dst++ = { .Enumerator = Loosen(Loosener, Constant) };
	}
}

template<typename T>
void BitCastEnums(FEnumLooseData* Dst, TConstArrayView64<T> Src)
{
	for (T Constant : Src)
	{
		*Dst++ = { .Enumerator = BitCast<FEnumeratorData>(uint64(Constant)) };
	}
}

template<typename T>
void LoosenEnums(FEnumLooseData* Dst, const T* Src, uint64 Num, const FEnumLoosener& Loosener)
{
	// @see LoosenerRequired()
	if (!Loosener.Exists())
	{
		return BitCastEnums<T>(Dst, MakeArrayView64(Src, Num));
	}

	return Loosener.IsFlag()	? LoosenEnums<T>(Dst, MakeArrayView64(Src, Num), Loosener.AsFlag())
								: LoosenEnums<T>(Dst, MakeArrayView64(Src, Num), Loosener.AsFlat());
}

static FEnumRange LoosenEnums(ELeafWidth SourceWidth, FLooseNestedRange Range, const FEnumLoosener& Loosener, FScratchAllocator& Scratch)
{
	const void* Src = Range.Data.Enums.Source;
	FEnumLooseData* Dst = Scratch.AllocateArray<FEnumLooseData>(Range.Num);
	switch (SourceWidth)
	{
		case ELeafWidth::B8:	LoosenEnums(Dst, static_cast<const uint8* >(Src), Range.Num, Loosener); break;
		case ELeafWidth::B16:	LoosenEnums(Dst, static_cast<const uint16*>(Src), Range.Num, Loosener); break;
		case ELeafWidth::B32:	LoosenEnums(Dst, static_cast<const uint32*>(Src), Range.Num, Loosener); break;
		case ELeafWidth::B64:	LoosenEnums(Dst, static_cast<const uint64*>(Src), Range.Num, Loosener); break;
		default:				check(false); break;
	}

	return { .Loose = Dst };
}

static FRangeData LoosenRangeForInput(FLooseType Type, FLooseNestedRange Value, FSchemaId SchemaId, FBatchContext& Ctx)
{
	check(Value.Num);

	FLooseType ItemType = ItemOf(Type);
	if (ItemType.IsRange())
	{
		FLooseNestedRange* Out = Ctx.Scratch.AllocateArray<FLooseNestedRange>(Value.Num);
		for (uint64 Idx = 0; Idx < Value.Num; ++Idx)
		{
			const FLooseNestedRange Range = Value.Data.Ranges[Idx];
			Out[Idx] = {Range.Num, Range.Num ? LoosenRangeForInput(ItemType, Range, SchemaId, Ctx) : Range.Data};
		}
		return {.Ranges = Out};
	}
	else if (ItemType.IsStruct())
	{
		check(!Type.InnermostType.Struct.IsDecomposed);
		return { .Structs = LoosenStructRangeOnly(Value, SchemaId, Ctx.Scratch) };
	}
	else
	{
		check(ItemType.IsEnum());
		check(!Type.InnermostType.Enum.IsDecomposed);
		FEnumSchemaId Id(SchemaId);
		const FEnumSchema& Schema = ResolveEnumSchema(Ctx.Batch, Id);
		return { .Enums = LoosenEnums(Schema.Width, Value, ViewLooseners(Ctx)[Id], Ctx.Scratch) };
	}
}

static FLooseValue LoosenForInput(FLooseType Type, FLooseValue Value, FSchemaId SchemaId, FBatchContext& Ctx)
{
	if (Type.IsRange())
	{
		check(Type.NumRanges > 1 || Value.Meta.IsSourceRange);
		if (uint64 Num = Value.Meta.Num)
		{
			Value.Data.Range = LoosenRangeForInput(Type, {Value.Meta.Num, Value.Data.Range}, SchemaId, Ctx);
		}
	}
	else
	{
		check(Type.IsEnum());
		Value.Data.Enum.Loose.Enumerator = Loosen(ViewLooseners(Ctx)[FEnumSchemaId(SchemaId)], Value.Data.Enum.Source);
	}

	Value.Meta.InnermostSchema = NoId;
	Value.Meta.IsSourceRange = 0;
	return Value;
}

static FRangeData StepItems(FLooseType Type, FLooseRange Range, FStep Step, FBatchContext& Ctx, bool& bOutMismatch)
{
	const FLooseType ItemType = ItemOf(Type);
	if (ItemType.IsRange())
	{
		FLooseRange* Out = Ctx.Scratch.AllocateArray<FLooseRange>(Range.Num);
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx)
		{
			const FLooseRange Nested = Range.Data.Ranges[Idx];
			Out[Idx] = {Nested.Num, StepItems(ItemType, Nested, Step, Ctx, /* out */ bOutMismatch)};
		}
		return {.Ranges = Out};
	}

	FLooseValue* Out = Ctx.Scratch.AllocateArray<FLooseValue>(Range.Num);
	for (uint64 Idx = 0; Idx < Range.Num; ++Idx)
	{
		FLooseValue Item = Range.Data.Structs.Loose[Idx];
		if (NeedsStep(ItemType, Item.Meta, Ctx))
		{
			Item = RunStep(ItemType, Item, Step, Ctx).GetValue();
			bOutMismatch |= Item.IsMismatch();
		}
		Out[Idx] = Item;
	}
	return {.Structs = {.Loose = Out}};
}

// The structs of a range share its type, which gets the next type also when the range is empty
static FLooseMember StepRange(FLooseType Type, FLooseValue Value, FStep Step, FBatchContext& Ctx)
{
	if (Value.Meta.InnermostSchema)
	{
		Value = LoosenForInput(Type, Value, Value.Meta.InnermostSchema.Get(), Ctx);
	}

	bool bMismatch = false;
	Value.Data.Range = StepItems(Type, {Value.Meta.Num, Value.Data.Range}, Step, Ctx, /* out */ bMismatch);
	Value.Meta.IsFullyUpgraded = Step.bFinal;
	Value.Meta.Mismatch = bMismatch ? EMismatch::Inners : EMismatch::No;
	return FLooseMember(GetNextType(Type, Step), Value);
}

// Ops get saved enums and ranges as loose values
static FLooseValue LoosenForOp(FLooseType Type, FLooseValue Value, FBatchContext& Ctx)
{
	const bool bSaved = Value.Meta.InnermostSchema && (Type.InnermostIsEnum() || Type.IsRange());
	return bSaved ? LoosenForInput(Type, Value, Value.Meta.InnermostSchema.Get(), Ctx) : Value;
}

// @param MatchFrom	first match on the name's timeline that can get the value. Fed values start at 0. Op outputs skip the matches of
//					their own and earlier ops, injected and released values skip the matches up to and including their mark.
void FInstanceUpgrader::Dispatch(FLooseType Type, FLooseValue Value, uint8 MatchFrom, FMatchHelper Helper)
{
	FParameterId Name = Value.Meta.Name;
	{
		// Names that no op of this version mentions have no matches
		const FMiniSlice NameMatches = Name.Idx < NumNames ? Helper.NameMatches[Name.Idx] : FMiniSlice(0, 0);
Rematch:
		for (uint32 Idx = MatchFrom; Idx < NameMatches.Num; ++Idx)
		{
			const FMemberMatch Match = Helper.AllMatches[NameMatches.Idx + Idx];
			if (Match.What == EMatch::Inject ? !Replaces(Ctx.Transformations, Match.Type, Type) : !Match.Type.Compare(Type))
			{
				continue;
			}

			switch (Match.What)
			{
			case EMatch::Op:
				Input(Match, LoosenForOp(Type, Value, Ctx));
				return;
			case EMatch::Decomp:
				Decompose(Type, Value, Match.Dest.Decomp, /* MatchRemainsFrom */ static_cast<uint8>(Idx + 1));
				return;
			case EMatch::Extract:
				if (Extract(Match, LoosenForOp(Type, Value, Ctx)))
				{
					return;
				}
				break; // Extracted a copy or got a duplicate, travel on
			case EMatch::Inject:
				if (Withhold(Match, Type, Value))
				{
					return;
				}
				break; // Nothing is injected at the mark, travel on
			}
		}

		// Unmatched. Upgrade a struct, or the structs of a range, a step and offer it to the matches as its next type.
		// Only the final step upgrades what no match wants as a later type, ops of later steps might want it as it is.
		if (NeedsStep(Type, Value.Meta, Ctx))
		{
			const FStepOrMismatch Next = FindStep(Ctx.Transformations, Type);
			if (Next.HasError())
			{
				// Too old, too new or unknown. Ops of later steps can still take it as it is, so only the final step gives up.
				if (Step.bFinal)
				{
					Value.Meta.Mismatch = Next.GetError();
				}
			}
			else if (Step.bFinal || IsWanted(Type, Name, MatchFrom))
			{
				const FLooseMember Upgraded = Type.IsRange() ? StepRange(Type, Value, Next.GetValue(), Ctx) : RunStep(Type, Value, Next.GetValue(), Ctx);
				checkSlow(Name.Idx == Upgraded.GetName().Idx);

				Type = Upgraded.GetType();
				Value = Upgraded.GetValue();

				// It has its next type unless the step was final. Still only scan the matches that follow the writer,
				// e.g. the upgraded remains of a decomposed struct can't reach earlier ops.
				if (!Next.GetValue().bFinal && !Value.IsMismatch())
				{
					goto Rematch;
				}
			}
		}
	}

	// Unmatched
	Stash(Type, Value);
}

void FInstanceUpgrader::Dispatch(FLooseType Type, FLooseValue Value, uint8 MatchFrom)
{
	Dispatch(Type, Value, MatchFrom, FMatchHelper(*Current));
}

void FInstanceUpgrader::Stash(FLooseType Type, FLooseValue Value)
{
	EMismatch Mismatch = Value.Meta.Mismatch;
	FParameterId Name = Value.Meta.Name;
	if (Mismatch == EMismatch::No && !Step.bFinal && Name.Idx >= static_cast<uint32>(Outcome.Num()))
	{
		// An untyped outcome fits any name, also one indexed after the outcome was created, e.g. when another struct was renamed into this one
		const TArrayView<FLooseMember> Grown = CreateUntypedMembers(IntCastChecked<uint16>(Ctx.LooseIds.Get(Info.Id).Num()), Ctx);
		check(Name.Idx < static_cast<uint32>(Grown.Num()));
		MemcpyView(Grown.GetData(), MakeConstArrayView(Outcome));
		Outcome = Grown;
	}

	if (Mismatch != EMismatch::No)
	{}
	else if (Name.Idx >= static_cast<uint32>(Outcome.Num()))
	{
		Mismatch = EMismatch::Surplus;
	}
	else if (FLooseMember& Out = Outcome[Name.Idx]; Out)
	{
		Mismatch = EMismatch::Duplicate;
		Out.EditTypechecked().SetFirstMismatch(EMismatch::Duplicate);
	}
	else if (!Step.bFinal) // Untyped outcome
	{
		Out = FLooseMember(Type, Value);
		return;
	}
	else if (Type.Compare(Out.GetType()))
	{
		Out.SetTypechecked(Value);
		return;
	}
	else
	{
		Mismatch = EMismatch::Type;
	}

	Value.Meta.Mismatch = Mismatch;
	Mismatches.Emplace(Type, Value);
}

inline void SetOnce(FLooseValue& Dst, FLooseValue Src)
{
	check(!Dst);
	Dst = Src;
}

static FLooseValue ToValue(FLooseRange Range, FParameterId Name)
{
	return {{.IsSet = 1, .Name = Name, .Num = Range.Num}, {.Range = Range.Data}};
}

static FLooseMember* GetTargetMembers(FRoutes& Routes, TConstArrayView<FDecomposedTarget> Targets, uint8 TargetIdx)
{
	FLooseMember* Out = Routes.Members;
	for (FDecomposedTarget Skip : Targets.Left(TargetIdx))
	{
		Out += Skip.NumMembers;
	}
	check(Out + Targets[TargetIdx].NumMembers <= Routes.Members + Routes.Split.TotalMembers);
	return Out;
}

// Helps decompose [nested] range of structs, collects extracted struct members into flat lists and reassembles nested range hierarchy at the end
class FItemExtractor : public IExtractor
{
public:
	FItemExtractor(const FVersionUpgrades& Decomp, FLooseType RangeType, FParameterId InName, FLooseRange Range, FInstanceUpgrader& InOuter)
	: Upgrades(Decomp)
	, Type(RangeType)
	, Name(InName)
	, Original(Range)
	, Depth(RangeType.NumRanges)
	, Split(Decomp.Split)
	, Targets(Decomp.GetDecompTargets())
	, NumFlat(CountInnermostItems(Depth, Range))
	, Outer(InOuter)
	, Scratch(InOuter.Ctx.Scratch)
	{
		check(Type.InnermostType == InnermostStaticStruct);
		FlatParts.Init(nullptr, Split.NumTargets);
		NumTaken.Init(0, Split.NumTargets);
		Delivered.Init(false, Split.NumTargets);
	}

	uint64 Num() const { return NumFlat; }
	FLooseRange GetRange() const { return Original; }

	// Choose the struct whose upgrader is called next, for upgraders that aren't called one struct at a time
	void Seek(uint64 Idx)
	{
		check(Idx < NumFlat);
		FlatIdx = Idx;
	}

	virtual void Take(FDecomposedTarget Target, uint8 TargetIdx, FInstanceInfo Inner, FLooseMember* Members) override
	{
		check(TargetIdx < Split.NumTargets);
		check(FlatIdx < NumFlat);
		++NumTaken[TargetIdx];

		uint16 NumMembers = Targets[TargetIdx].NumMembers;
		FLooseMetadata Meta = {.IsSet = 1, .Num = NumMembers};
		FLooseValue*& FlatPart = FlatParts[TargetIdx];
		if (!FlatPart)
		{
			FLooseValue Archetype = CloneUnset(Members, NumMembers);
			FlatPart = Scratch.AllocateArray<FLooseValue>(NumFlat, Archetype);
		}

		FlatPart[FlatIdx] = { Meta, {.Struct = {.Loose = Members}}};
	}

	void Advance(FLooseValue Remains)
	{
		if (Remains)
		{
			bMismatch |= Remains.IsMismatch();
			if (!FlatRemains)
			{
				FlatRemains = CreateUnsetFlatArray(Remains.Data.Struct.Loose, IntCastChecked<uint16>(Remains.Meta.Num));
			}
			FlatRemains[FlatIdx] = Remains;
		}

		++FlatIdx;
	}

	// A range can't have a struct that isn't there. It gives no members and stops the range.
	void AdvanceMissing()
	{
		Advance({{.IsSet = 1, .Mismatch = EMismatch::Missing}, {}});
	}

	// Input what the structs gave a target as an unflattened [nested] range of structs, the first time it's called for the target
	void Deliver(uint8 Idx)
	{
		if (Delivered[Idx])
		{
			return;
		}
		Delivered[Idx] = true;

		// A range without structs gives every target an empty range. A struct without the listed members is as good as
		// one with them if all are optional. Otherwise the target gets nothing if no struct has them, like from a single
		// struct, and if only some have them the target can't get a range, which stops them here.
		FLooseValue* FlatPart = FlatParts[Idx];
		bool bGetsRange = NumTaken[Idx] == NumFlat;
		if (!bGetsRange)
		{
			if (!FlatPart)
			{
				// No struct has the listed members, create the unset members that such a struct gives
				FRoutes* Routes = CreateRoutes(Scratch, Upgrades, *this);
				FlatPart = CreateUnsetFlatArray(GetTargetMembers(*Routes, MakeArrayView(Targets, Split.NumTargets), Idx), Targets[Idx].NumMembers);
			}
			bGetsRange = IsAllOptional(FlatPart[0]);
		}

		const FLooseValue Part = { {.IsSet = 1, .Name = Name, .Num = Original.Num}, { .Range = UnflattenItems(FlatPart) } };
		if (bGetsRange)
		{
			Outer.Take(Targets[Idx], MarkDecomposed(Type), Part);
		}
		else if (NumTaken[Idx] > 0)
		{
			FLooseValue Stranded = Part;
			Stranded.Meta.Mismatch = EMismatch::Missing;
			Outer.Stash(MarkDecomposed(Type), Stranded);
		}
	}

	// Deliver to the targets that every struct gave their members, at once if the target has none
	void DeliverComplete()
	{
		for (uint8 Idx = 0, Num = Split.NumTargets; Idx < Num; ++Idx)
		{
			if (NumTaken[Idx] == NumFlat || !Targets[Idx].NumMembers)
			{
				Deliver(Idx);
			}
		}
	}

	// Deliver to the remaining targets, @return Remains if any
	FLooseValue Finalize()
	{
		for (uint8 Idx = 0, Num = Split.NumTargets; Idx < Num; ++Idx)
		{
			Deliver(Idx);
		}

		// Reconstruct [nested] ranges from potential flat remains. When members can be left every struct leaves a struct,
		// and a range without structs is still a range.
		if (FlatRemains || Split.LeaveSome)
		{
			// Without LeaveSome only mismatched structs remain, e.g. ones with members that weren't listed
			FLooseMetadata Meta = { .IsSet = 1, .Name = Name, .Num = Original.Num };
			Meta.Mismatch = bMismatch ? EMismatch::Inners : EMismatch::No;
			return { Meta, {.Range = UnflattenItems(FlatRemains)} };
		}
		
		return { {.Name = Name}, {} };
	}

private:
	const FVersionUpgrades&						Upgrades;
	const FLooseType							Type;
	const FParameterId							Name;
	const FLooseRange							Original;
	const uint8									Depth;
	const FDecomposedSplit						Split;
	const FDecomposedTarget* const				Targets;
	const uint64								NumFlat;
	uint64										FlatIdx = 0;
	TArray<FLooseValue*, TInlineAllocator<2>>	FlatParts;
	TArray<uint64, TInlineAllocator<2>>			NumTaken;			// Structs that gave their listed members to each target
	TBitArray<>									Delivered;			// Targets that got their range, or can't get one
	FLooseValue*								FlatRemains = nullptr;
	bool										bMismatch = false;	// Some item that remains is mismatched
	FInstanceUpgrader&							Outer;				// Owner of the range, takes the members extracted for each target
	FScratchAllocator&							Scratch;

	static bool IsAllOptional(FLooseValue MemberList)
	{
		return !Algo::AnyOf(MakeArrayView64(MemberList.Data.Struct.Loose, MemberList.Meta.Num), [](const FLooseMember& Member) { return !Member.IsOptional(); });
	}

	FLooseValue CloneUnset(const FLooseMember* Members, uint16 Num)
	{
		FLooseMember* UnsetMembers = Scratch.AllocateUninitialized<FLooseMember>(Num);
		for (uint32 Idx = 0; Idx < Num; ++Idx)
		{
			new (UnsetMembers + Idx) FLooseMember(Members[Idx].GetType(), {{.Name = Members[Idx].GetName()}});
		}
		return { {.IsSet = 1, .Num = Num }, {.Struct = {.Loose = UnsetMembers}} };
	}

	FLooseValue* CreateUnsetFlatArray(const FLooseMember* Members, uint16 Num)
	{
		FLooseValue UnsetClone = CloneUnset(Members, Num);
		return Scratch.AllocateArray<FLooseValue>(NumFlat, UnsetClone);
	}

	static FRangeData UnflattenStructRange(uint8 Depth, FLooseRange Original, TArrayView64<FLooseValue>& Structs, FScratchAllocator& Scratch)
	{
		if (Depth > 1)
		{
			FLooseRange* Out = Scratch.AllocateArray<FLooseRange>(Original.Num);
			FLooseRange* OutIt = Out;
			for (FLooseRange Inner : MakeArrayView64(Original.Data.Ranges, Original.Num))
			{
				*OutIt++ = { Inner.Num, UnflattenStructRange(Depth - 1, Inner, /* in-out */ Structs, Scratch) };
			}

			return { .Ranges = Out };
		}

		TArrayView64<FLooseValue> Out = PopFront(/* in-out */ Structs, int64(Original.Num));
		return { .Structs = {.Loose = Out.GetData()} };
	}

	// Allocate and reconstruct [nested] ranges from flattened items
	FRangeData UnflattenItems(FLooseValue* FlatItems)
	{
		TArrayView64<FLooseValue> Structs(FlatItems, NumFlat);
		FRangeData Out = UnflattenStructRange(Depth, Original, /* in-out */ Structs, Scratch);
		check(Structs.IsEmpty());
		return Out;
	}

	static uint64 CountInnermostItems(uint8 Depth, FLooseRange Range)
	{
		if (Depth > 1)
		{
			uint64 Out = 0;
			for (FLooseRange InnerRange : MakeArrayView64(Range.Data.Ranges, Range.Num))
			{
				Out += CountInnermostItems(Depth - 1, InnerRange);
			}
			return Out;
		}

		return Range.Num;
	}
};

// @return false if Value should travel on, i.e. it was copied or the member was already extracted
bool FInstanceUpgrader::Extract(FMemberMatch Match, FLooseValue Value)
{
	checkSlow(Match.What == EMatch::Extract);
	const uint8 TargetIdx = Match.Part.Target;
	const uint16 ExtractIdx = Match.Dest.Extract;
	check(ExtractIdx < Routes->Split.TotalMembers);
	FLooseMember& Extracted = Routes->Members[ExtractIdx];
	check(Match.Type.Compare(Extracted.GetType()));
	if (Extracted)
	{
		return false;
	}

	uint16& TargetCounter = Routes->GetTargetCounter(TargetIdx);
	checkf(TargetCounter > 0, TEXT("'%s' of '%s' reached an outer op that was already told the member is absent. Ops linked in the wrong order?"),
		*Print(Value.Meta.Name), *Ctx.Debug.Print(Info.Id));

	Extracted.SetTypechecked(Value);

	const TConstArrayView<FDecomposedTarget> Targets = ViewDecompTargets(*Current);
	const FDecomposedTarget Target = Targets[TargetIdx];
	if (--TargetCounter == 0)
	{
		Routes->Outer.Take(Target, TargetIdx, Info, GetTargetMembers(*Routes, Targets, TargetIdx));
	}

	return Target.Access != EAccess::CopySomeMembers;
}

void FInstanceUpgrader::Take(FDecomposedTarget Target, uint8 TargetIdx, FInstanceInfo Inner, FLooseMember* Members)
{
	FLooseType Type = { .NumRanges = 0, .InnermostType = InnermostDecomposedStruct, .InnermostVersion = Inner.Version, .InnermostId = FInnerId(Inner.Id) };
	FLooseValue Value = { .Meta = {.IsSet = 1, .Name = Inner.Name, .Num = Target.NumMembers}, .Data = {.Struct = {.Loose = Members}} };
	Take(Target, Type, Value);
}

void FInstanceUpgrader::Take(FDecomposedTarget Target, FLooseType Type, FLooseValue Value)
{
	Type.OptionalParameter = Target.Optional;
	// Must equal the type that FOps::IndexParameter() made for the op input, optional inputs are type-checked against it
	Type.SomeMembersParameter = Target.Access == EAccess::SomeMembers;
	FMemberMatch Match = {Type, Target.Dest, Target.Part, Target.What};
	if (Match.What == EMatch::Op)
	{
		Input(Match, Value);
	}
	else // Nested decomposition
	{
		check(Match.What == EMatch::Extract);
		Extract(Match, Value);
	}
}

// @return whether inputs that reach an op are late since Flush() already ran it with the inputs it had, or is about to
bool FInstanceUpgrader::IsFlushed(uint16 OpIdx) const
{
	if (const uint16* Order = Current->GetFlushOrder())
	{
		return MakeArrayView(Order, NumFlushed).Contains(OpIdx);
	}
	return OpIdx < NumFlushed;
}

// @return whether a flushed op won't output anything more, unlike the op that Flush() is still running
bool FInstanceUpgrader::IsPassed(uint16 OpIdx) const
{
	return OpIdx != FlushingOp && IsFlushed(OpIdx);
}

void FInstanceUpgrader::Input(FMemberMatch Match, FLooseValue Value)
{
	checkSlow(Match.What == EMatch::Op);
	check(Match.Dest.Op < Current->NumOps);
	check(!Value.IsMismatch());
	checkf(!IsFlushed(Match.Dest.Op), TEXT("'%s' reached op %d of '%s' after the op was flushed. Ops linked in the wrong order?"),
		*Print(Value.Meta.Name), Match.Dest.Op, *Ctx.Debug.Print(Info.Id));
	FOp Op =  Current->GetOps()[Match.Dest.Op];
	uint64& CompleteWord = CompleteInputs[Match.Dest.Op / 64];
	const uint64 CompleteBit = uint64(1) << (Match.Dest.Op % 64);
	if ((CompleteWord & CompleteBit) || (Op.NumInputs() > 1 && PartialInputs[Match.Dest.Op] && PartialInputs[Match.Dest.Op]->Inputs[Match.Part.Input]))
	{
		// An op input only takes one value
		Value.Meta.Mismatch = EMismatch::Duplicate;
		Stash(Match.Type.WithoutMetadata(), Value);
		return;
	}

	FIn In(Match.Type, Value);
	if (Op.NumInputs() == 1)
	{
		CompleteWord |= CompleteBit;
		Run(Op, &In); // Unary op
	}
	else
	{
		FInputDependencies*& Deps = PartialInputs[Match.Dest.Op];
		if (Deps == nullptr)
		{
			FInputDependencies Header = {Op.NumRequiredInputs, Op.NumOptionalInputs};
			uint32 Size = offsetof(FInputDependencies, Inputs) + sizeof(FIn) * Op.NumInputs();
			Deps = new (Ctx.Scratch.Allocate(Size, alignof(FInputDependencies))) FInputDependencies(Header);
			FMemory::Memzero(Deps->Inputs, sizeof(FIn) * Op.NumInputs());
			bAnyPartialInputs = true;
		}

		Deps->Inputs[Match.Part.Input] = In;

		int32& NumMissing = Match.Type.OptionalParameter ? Deps->MissingOptional : Deps->MissingRequired;
		check(NumMissing > 0);
		--NumMissing;

		if (Deps->MissingRequired + Deps->MissingOptional == 0)
		{
			CompleteWord |= CompleteBit;
			Run(Op, Deps->Inputs);

			// Let Flush know Op has executed
			Deps = nullptr;
		}
	}
}

static FLooseValue LoosenStruct(const FLooseSchema& LooseSchema, FStructView Source, FEnumLooseners Looseners, FScratchAllocator& Scratch)
{
	TArray<FLooseMember, TInlineAllocator<16>> Members;
	FLooseMemberReader It(LooseSchema, Source, Looseners, Scratch);
	while (It.HasMore())
	{
		FLooseParameter Param = It.Peek(); // Peek() before Grab()
		Members.Emplace(Param.Type, It.Grab());
	}
	
	uint64 Num(Members.Num());
	return {{.IsSet = 1, .Num = Num }, {.Struct = {.Loose = Scratch.CloneArray(Num, Members.GetData())}}};
}

static const FLooseSchema& ObtainSourceSchema(FBatchContext& Ctx, FDeclId Id, FStructSchemaId SchemaId);

template<bool bInnermostStruct>
FRangeData LoosenItemsForDecomposition(FLooseType ItemType, FSchemaId SchemaId, FLooseRange Range, FBatchContext& Ctx)
{
	if (ItemType.IsRange())
	{
		// Makes new ranges. Other values can share the saved ones, e.g. when an op copied the struct that has the range.
		FLooseType InnerItemType = ItemOf(ItemType);
		FLooseNestedRange* Out = Ctx.Scratch.AllocateArray<FLooseNestedRange>(Range.Num);
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx)
		{
			const FLooseNestedRange Item = Range.Data.Ranges[Idx];
			Out[Idx] = {Item.Num, LoosenItemsForDecomposition<bInnermostStruct>(InnerItemType, SchemaId, Item, Ctx)};
		}
		return {.Ranges = Out};
	}
	else if constexpr (bInnermostStruct)
	{
		check(!ItemType.InnermostType.Struct.IsDecomposed);
		FDeclId Id = ItemType.InnermostId.Get().AsStructDeclId();
		const FLooseSchema& LooseSchema = ObtainSourceSchema(Ctx, Id, FStructSchemaId(SchemaId));
		FEnumLooseners Looseners = ViewLooseners(Ctx);

		FLooseValue* Out = Ctx.Scratch.AllocateArray<FLooseValue>(Range.Num);
		FStructSchemaHandle Schema = { FStructSchemaId(SchemaId), Ctx.Batch };
		FSourceStructRangeReader SourceIt(Range.Data.Structs, Range.Num);
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx)
		{
			Out[Idx] = LoosenStruct(LooseSchema, SourceIt.GrabView(Schema), Looseners, Ctx.Scratch);
		}

		return {.Structs = {.Loose = Out}};
	}
	else
	{
		check(ItemType.IsEnum());
		check(!ItemType.InnermostType.Enum.IsDecomposed);
		FEnumSchemaId Id(SchemaId);
		const FEnumSchema& Schema = ResolveEnumSchema(Ctx.Batch, Id);
		return { .Enums = LoosenEnums(Schema.Width, Range, ViewLooseners(Ctx)[Id], Ctx.Scratch) };
	}
}

template<bool bInnermostStruct>
FLooseRange LoosenRangeForDecomposition(FLooseType Type, FLooseValue Value, FBatchContext& Ctx)
{
	FLooseRange In = {Value.Meta.Num, Value.Data.Range};
	FOptionalSchemaId Schema = Value.Meta.InnermostSchema;
	FRangeData Out = Schema ? LoosenItemsForDecomposition<bInnermostStruct>(ItemOf(Type), Schema.Get(), In, Ctx)
							: In.Data;
	return {In.Num, Out};
}

void FInstanceUpgrader::Decompose(FLooseType Type, FLooseValue Value, uint16 DecompIdx, uint8 MatchRemainsFrom)
{
	checkSlow(Value.Meta.IsSet);
	check(DecompIdx < Current->NumDecompositions);
	FDecompositionPtr Decomp = Current->GetDecompositions()[DecompIdx];

	if (Type.InnermostIsStruct())
	{
		checkSlow(Decomp.Struct);
		Decompose(Type, Value, *Decomp.Struct, DecompIdx, MatchRemainsFrom);
	}
	else
	{
		checkSlow(Decomp.Enum);
		Decompose(Type, Value, *Decomp.Enum);
	}
}

void FInstanceUpgrader::Decompose(FLooseType Type, FLooseValue Value, const FEnumDecomposition& Decomp)
{	
	check(Value);
	checkf(!Decomp.LeaveSome, TEXT("ListEnumeratorsToCopy/ListFlagsToCopy/ListSomeFlags not implemented yet"));
	checkf(Decomp.NumTargets == 1, TEXT("Decomposing enums into multiple parts not implemented yet"));
	const FDecomposedTarget Target = Decomp.Target;
	
	FLooseValue Decomposed = { .Meta = {.IsSet = 1, .Name = Value.Meta.Name} };
	if (Decomp.InputOrder.IsEmpty() && Value.Meta.IsFullyUpgraded)
	{
		Decomposed = Value;
	}
	else if (Type.IsRange())
	{
		FLooseRange Original = LoosenRangeForDecomposition<false>(Type, Value, Ctx);
		Decomposed.Data.Range = Decompose(ItemOf(Type), Original, Decomp);
		Decomposed.Meta.Num = Value.Meta.Num;
	}
	else
	{
		Decomposed.Data.Enum.Loose.Decomposed = Decompose(AsEnum(Type, Value.Meta, Value.Data.Enum), Decomp);
		Decomposed.Meta.Num = Target.NumMembers;
	}

	Type.InnermostType.Enum.IsDecomposed = 1;
	Take(Target, Type, Decomposed);
	//Redispatch(Type, Result.Remains);
}

static bool IsAnySet(TConstArrayView<FLooseMember> Members)
{
	for (const FLooseMember& Member : Members)
	{
		if (Member)
		{
			return true;
		}
	}
	return false;
}

static FLooseValue ToRemains(FStructMember Remains, bool bLeaveSome)
{
	FLooseValue Out = { {.IsSet = 1, .IsFullyUpgraded = Remains.State == ELooseState::UpgradedLoose, .Mismatch = Remains.Mismatch, .Name = Remains.Name, .Num = Remains.Num}, {.Struct = Remains.Data} };

	if (!bLeaveSome)
	{
		if (IsAnySet(MakeArrayView(Remains.Data.Loose, IntCastChecked<int32>(Remains.Num))))
		{
			// ListMembers failed to list all members (EAccess::AllMembers)
			Out.SetFirstMismatch(EMismatch::Unlisted);
		}
		else
		{
			Out.Meta.IsSet = Out.IsMismatch();
		}
	}

	return Out;
}

// @param MatchFrom first match that follows the decomposition of the whole value
void FInstanceUpgrader::Redispatch(FLooseType Type, FLooseValue Remains, uint8 MatchFrom)
{
	if (Remains)
	{
		checkSlow(!Remains.Meta.InnermostSchema);
		if (Remains.IsMismatch())
		{
			Stash(Type, Remains);
		}
		else
		{
			Dispatch(Type, Remains, MatchFrom);
		}
	}
}

void FInstanceUpgrader::Decompose(const FLooseType Type, FLooseValue Value, const FVersionUpgrades& Decomp, uint16 DecompIdx, uint8 MatchRemainsFrom)
{
	check(Type.IsRange() == Decomp.Split.IsRange);
	check(!Type.InnermostType.Struct.IsDecomposed);

	FParameterId Name = Value.Meta.Name;
	if (Decomp.Split.NumInjectors)
	{
		// Feed an inner upgrader that stays parked until all injectors have closed
		FParkedInner& Inner = Parked[DecompIdx];
		if (Inner.Upgrader && Inner.Upgrader->bFedOrAbsent)
		{
			Value.Meta.Mismatch = EMismatch::Duplicate;
			Stash(Type, Value);
			return;
		}

		if (!Inner.Upgrader)
		{
			Spawn(DecompIdx, Type, Name);
		}
		Visit(Inner, [=](FInnerUpgrader& Upgrader) { Upgrader.Feed(Type, Value); });
		return;
	}

	// The ops of the decomposed version run, so what remains has the next type
	const FStep MemberStep = FindMemberStep(Type.InnermostId.Get().AsStructDeclId(), Type.InnermostVersion);
	FLooseValue Remains;
	if (Type.IsRange())
	{
		FLooseRange Original = LoosenRangeForDecomposition<true>(Type, Value, Ctx);
		FItemExtractor RangeSplitter(Decomp, Type, Name, Original, /* out */ *this);

		// Decompose range into parts and remains collected by RangeSplitter
		Decompose(ItemOf(Type), Original, Decomp, MemberStep, /* out */ RangeSplitter);

		// Unflatten collected structs into struct ranges
		Remains = RangeSplitter.Finalize();
		Remains.Meta.IsFullyUpgraded = MemberStep.bFinal;
	}
	else
	{
		Remains = ToRemains(Decompose(AsStruct(Type, Value.Meta, Value.Data.Struct), Decomp, MemberStep, /* out */ *this), Decomp.Split.LeaveSome);
	}

	Redispatch(GetNextType(Type.WithoutMetadata(), MemberStep), Remains, MatchRemainsFrom);
}

void FInstanceUpgrader::Decompose(FLooseType ItemType, FLooseRange Range, const FVersionUpgrades& Decomp, FStep MemberStep, FItemExtractor& OutSplitter)
{
	if (Range.Num == 0)
	{}
	else if (ItemType.IsRange())
	{
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx) 
		{
			Decompose(ItemOf(ItemType), Range.Data.Ranges[Idx], Decomp, MemberStep, OutSplitter);
		}
	}
	else
	{
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx) 
		{
			FLooseValue Item = Range.Data.Structs.Loose[Idx];
			if (!Item.Meta.IsSet)
			{
				OutSplitter.AdvanceMissing();
				continue;
			}

			const FStructMember Decomposed = Decompose(AsStruct(ItemType, Item.Meta, Item.Data.Struct), Decomp, MemberStep, OutSplitter);
			OutSplitter.Advance(ToRemains(Decomposed, Decomp.Split.LeaveSome));
		}
	}
}

FRangeData FInstanceUpgrader::Decompose(FLooseType ItemType, FLooseRange Range, const FEnumDecomposition& Decomp)
{
	if (Range.Num == 0)
	{
		return Range.Data;
	}
	else if (ItemType.IsRange())
	{
		FLooseRange* Out = Ctx.Scratch.AllocateUninitialized<FLooseNestedRange>(Range.Num);
		//for (FLooseNestedRange Item : MakeArrayView64(Range.Data.Ranges, Range.Num))
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx) 
		{
			FLooseRange Item = Range.Data.Ranges[Idx];
			new (Out + Idx) FLooseRange{Item.Num, Decompose(ItemOf(ItemType), Item, Decomp)};
		}
		return {.Ranges = Out};
	}
	else
	{
		FEnumLooseData* Out = Ctx.Scratch.AllocateUninitialized<FEnumLooseData>(Range.Num);
		FEnumId Id = ItemType.InnermostId.Get().AsEnum();
		FEnumMember Item = { Id, NoId, {}, ItemType.InnermostVersion, ELooseState::Loose, ItemType.InnermostType.Enum.FlagMode, 0, {.Loose = {}} };
		for (uint64 Idx = 0; Idx < Range.Num; ++Idx) 
		{
			Item.Data.Loose = Range.Data.Enums.Loose[Idx];
			new (Out + Idx) FEnumLooseData{.Decomposed = Decompose(Item, Decomp)};
			
		}
		return {.Enums = {.Loose = Out}};
	}
}

FEnumIndexData FInstanceUpgrader::Decompose(FEnumMember In, const FEnumDecomposition& Decomp)
{
	FEnumeratorData Enumerator = {};
	if (In.State == ELooseState::Source)
	{
		Enumerator = Loosen(Ctx.Transformations[In.Schema.Get()].Source, In.Data.Source);
	}
	else
	{
		Enumerator = In.Data.Loose.Enumerator;
	}

	return Reorder(Enumerator, Decomp.InputOrder, In.FlagMode);
}

static int32 GetInputIndex(FEnumeratorId Name, const TSet<FEnumeratorId>& Order)
{
	FSetElementId Idx = Order.FindId(Name);
	check(Idx.IsValidId());
	return Idx.AsInteger();
}

FEnumIndexData FInstanceUpgrader::Reorder(FEnumeratorData In, const TSet<FEnumeratorId>& Order, bool bFlagMode)
{
	if (Order.IsEmpty())
	{
		return BitCast<FEnumIndexData>(In);
	}
	return bFlagMode ? Reorder(In.Flags, Order) : Reorder(In.Flat, Order); 
}

FEnumIndexData FInstanceUpgrader::Reorder(FEnumeratorId Flat, const TSet<FEnumeratorId>& Order)
{
	return { .Flat = { .Index = static_cast<uint16>(GetInputIndex(Flat, Order)) } };
}

FEnumIndexData FInstanceUpgrader::Reorder(FEnumeratorIdSet Flags, const TSet<FEnumeratorId>& Order)
{
	uint64 Indices = 0;
	for (FEnumeratorId Flag : Flags)
	{
		int32 OutIdx = GetInputIndex(Flag, Order);
		check(OutIdx < 64); 
		Indices |= uint64(1) << OutIdx;
	}
	return { .Flags { .Bits = Indices } };
}

inline TConstArrayView<FLooseMember> ViewInjectedMembers(const FLooseMember& Injection)
{
	return MakeArrayView(Injection.GetValue().Data.Struct.Loose, IntCastChecked<int32>(Injection.GetValue().Meta.Num));
}

static bool IsAnyInjected(const FLooseMember& Injection);

// @return if any member is set, looks into nested injections since those of a struct are always set
static bool IsAnyInjected(FLooseValue Struct)
{
	for (const FLooseMember& Member : MakeArrayView64(Struct.Data.Struct.Loose, Struct.Meta.Num))
	{
		if (IsInjection(Member.GetType()) ? IsAnyInjected(Member) : !!Member)
		{
			return true;
		}
	}
	return false;
}

static bool IsAnyInjected(uint8 Depth, FLooseRange Range)
{
	if (Depth > 1)
	{
		for (FLooseRange Inner : MakeArrayView64(Range.Data.Ranges, Range.Num))
		{
			if (IsAnyInjected(Depth - 1, Inner))
			{
				return true;
			}
		}
		return false;
	}

	for (const FLooseValue& Struct : MakeArrayView64(Range.Data.Structs.Loose, Range.Num))
	{
		if (IsAnyInjected(Struct))
		{
			return true;
		}
	}
	return false;
}

// @return whether there is any member to inject into a struct, or into the structs of a range
static bool IsAnyInjected(const FLooseMember& Injection)
{
	if (!Injection)
	{
		return false;
	}
	else if (!Injection.GetType().IsRange())
	{
		return IsAnyInjected(Injection.GetValue());
	}

	return IsAnyInjected(Injection.GetType().NumRanges, {Injection.GetValue().Meta.Num, Injection.GetValue().Data.Range});
}

// @return a copy in the form of extracted members, to record as a mismatch
static FRangeData CopyInjected(uint8 Depth, FLooseRange Range, FScratchAllocator& Scratch)
{
	if (Depth > 1)
	{
		FLooseRange* Out = Scratch.CloneArray(Range.Num, Range.Data.Ranges);
		for (FLooseRange& Inner : MakeArrayView64(Out, Range.Num))
		{
			Inner.Data = CopyInjected(Depth - 1, Inner, Scratch);
		}
		return {.Ranges = Out};
	}

	FLooseValue* Out = Scratch.CloneArray(Range.Num, Range.Data.Structs.Loose);
	for (FLooseValue& Struct : MakeArrayView64(Out, Range.Num))
	{
		Struct.Meta.IsSet = 1;
		Struct.Data.Struct.Loose = Scratch.CloneArray(Struct.Meta.Num, Struct.Data.Struct.Loose);
		for (FLooseMember& Member : MakeArrayView64(Struct.Data.Struct.Loose, Struct.Meta.Num))
		{
			FLooseValue& Value = Member.EditTypechecked();
			if (!IsInjection(Member.GetType()))
			{}
			else if (!Member.GetType().IsRange())
			{
				// A struct is copied like a range of one
				Value = CopyInjected(1, {1, {.Structs = {.Loose = &Value}}}, Scratch).Structs.Loose[0];
			}
			else if (Value.Meta.IsSet)
			{
				Value.Data.Range = CopyInjected(Member.GetType().NumRanges, {Value.Meta.Num, Value.Data.Range}, Scratch);
			}
			else
			{
				ClearUncreatedRange(Value);
			}
		}
	}
	return {.Structs = {.Loose = Out}};
}

static bool HasSameLengths(uint8 Depth, FLooseRange A, FLooseRange B)
{
	if (A.Num != B.Num)
	{
		return false;
	}
	for (uint64 Idx = 0; Depth > 1 && Idx < A.Num; ++Idx)
	{
		if (!HasSameLengths(Depth - 1, A.Data.Ranges[Idx], B.Data.Ranges[Idx]))
		{
			return false;
		}
	}
	return true;
}

inline bool IsSuppliedTo(FDecomposedTarget Target, EMatch By, uint16 OuterIdx)
{
	return Target.What == By && (By == EMatch::Op ? Target.Dest.Op : Target.Part.Target) == OuterIdx;
}

// Upgrades the structs of a range that outer ops inject into, with one parked upgrader per struct
class FRangeUpgrader final : public FInnerUpgrader
{
public:
	FRangeUpgrader(FBatchContext& InCtx, FStep InStep, const FVersionUpgrades& Linked, FLooseType InType, FParameterId InName, FInstanceUpgrader& InOuter)
	: Ctx(InCtx)
	, Step(InStep)
	, Upgrades(Linked)
	, Type(InType)
	, Name(InName)
	, Outer(InOuter)
	, OpenInjectors(MAX_uint64 >> (64 - Linked.Split.NumInjectors))
	, OpenInStructs(OpenInjectors)
	{
		check(Linked.Split.NumInjectors);
	}

	virtual void Feed(FLooseType FedType, FLooseValue Value) override
	{
		check(!Items && FedType.Compare(Type));
		Spawn(LoosenRangeForDecomposition<true>(Type, Value, Ctx));
		Relay();
		Zip(Items->GetRange(), [StructType = InnermostOf(Type)](FInstanceUpgrader& Struct, const FLooseValue& Fed) { Struct.Feed(StructType, Fed); });
		bFedOrAbsent = true;
		Deliver();
	}

	virtual void Inject(uint8 Injector, const FLooseMember& Injection) override
	{
		if (IsAnyInjected(Injection))
		{
			Waiting.Add({Injector, Injection});
		}
		Close(Injector);
	}

	virtual void Close(uint8 Injector) override
	{
		SetBit(/* out */ OpenInjectors, Injector, false);
		Relay();
		Deliver();
	}

	virtual void Supply(EMatch By, uint16 OuterIdx) override
	{
		Relay();

		// Every struct has the same targets
		const TConstArrayView<FDecomposedTarget> Targets = ViewDecompTargets(Upgrades);
		if (Algo::AnyOf(Targets, [=](FDecomposedTarget Target) { return IsSuppliedTo(Target, By, OuterIdx); }))
		{
			ForEachStruct([=](FInstanceUpgrader& Struct) { Struct.Supply(By, OuterIdx); });
		}
		Deliver();

		// No struct will give these targets more, deliver what was given
		for (uint8 Idx = 0; Items && Idx < Targets.Num(); ++Idx)
		{
			if (IsSuppliedTo(Targets[Idx], By, OuterIdx))
			{
				Items->Deliver(Idx);
			}
		}
	}

	virtual bool HasOpenInjectors() const override	{ return !!OpenInjectors; }

	virtual FLooseValue Unpark() override
	{
		Relay();
		if (!Items)
		{
			return {{.Name = Name}, {}};
		}

		for (uint64 Idx = 0, Num = Items->Num(); Idx < Num; ++Idx)
		{
			Items->Seek(Idx);
			if (FInstanceUpgrader* Struct = Structs[Idx])
			{
				Items->Advance(Struct->Unpark());
				Struct->~FInstanceUpgrader();
			}
			else
			{
				Items->AdvanceMissing();
			}
		}

		FLooseValue Remains = Items->Finalize();
		Remains.Meta.IsFullyUpgraded = Step.bFinal;
		return Remains;
	}

private:
	struct FInjection
	{
		uint8			Injector;
		FLooseMember	Members;
	};

	FBatchContext&							Ctx;
	const FStep								Step;					// Of each struct
	const FVersionUpgrades&					Upgrades;				// Of each struct, linked with the ops of the outer
	const FLooseType						Type;					// Of the range
	const FParameterId						Name;
	FInstanceUpgrader&						Outer;
	uint64									OpenInjectors;			// Bit per injector that hasn't run nor been flushed past
	uint64									OpenInStructs;			// Bit per injector that the struct upgraders haven't been told is closed
	TArray<FInjection, TInlineAllocator<2>>	Waiting;				// Until the range arrives or is known not to, in the order ops injected
	TOptional<FItemExtractor>				Items;					// Set once the range arrived
	TArrayView64<FInstanceUpgrader*>		Structs;				// Null for a struct that isn't there

	void Spawn(FLooseRange Range)
	{
		Items.Emplace(Upgrades, Type, Name, Range, Outer);
		const uint64 Num = Items->Num();
		Structs = MakeArrayView64(Num ? Ctx.Scratch.AllocateArray<FInstanceUpgrader*>(Num, nullptr) : nullptr, Num);

		const FInstanceInfo Info = {Type.InnermostId.Get().AsStructDeclId(), Type.InnermostVersion};
		VisitStructs(Type.NumRanges, Range, [&](const FLooseValue& Struct, uint64 Idx)
		{
			if (Struct.Meta.IsSet)
			{
				FInstanceUpgrader* Upgrader = new (Ctx.Scratch) FInstanceUpgrader(Ctx, Step, Upgrades, Info, *Items);
				Upgrader->Expect();
				Structs[Idx] = Upgrader;
			}
		});
	}

	// Call Func with each struct's upgrader and its counterpart in Range, which has the same lengths as the fed range
	template<typename FuncType>
	void Zip(FLooseRange Range, FuncType&& Func)
	{
		VisitStructs(Type.NumRanges, Range, [&](const FLooseValue& Struct, uint64 Idx)
		{
			if (FInstanceUpgrader* Upgrader = Structs[Idx])
			{
				Items->Seek(Idx);
				Func(*Upgrader, Struct);
			}
		});
	}

	template<typename FuncType>
	void ForEachStruct(FuncType&& Func)
	{
		if (Items)
		{
			Zip(Items->GetRange(), [&](FInstanceUpgrader& Struct, const FLooseValue&) { Func(Struct); });
		}
	}

	// Pass waiting injections and closed injectors on to the structs, once the range arrived or can't
	void Relay()
	{
		if (Items || bFedOrAbsent)
		{
			for (const FInjection& Injection : Waiting)
			{
				Apply(Injection);
			}
			Waiting.Reset();

			for (uint8 Injector : BitIndices(OpenInStructs & ~OpenInjectors))
			{
				ForEachStruct([Injector](FInstanceUpgrader& Struct) { Struct.Close(Injector); });
			}
			OpenInStructs = OpenInjectors;
		}
	}

	void Apply(const FInjection& Injection)
	{
		const FLooseRange Range = {Injection.Members.GetValue().Meta.Num, Injection.Members.GetValue().Data.Range};
		const FLooseType StructType = InnermostOf(Injection.Members.GetType());
		if (Items && HasSameLengths(Type.NumRanges, Items->GetRange(), Range))
		{
			Zip(Range, [&](FInstanceUpgrader& Struct, const FLooseValue& Members) { Struct.Inject(Injection.Injector, FLooseMember(StructType, Members)); });
		}
		else
		{
			// Members for another number of structs than there are stop here, also when there is no range
			const FRangeData Stopped = CopyInjected(Type.NumRanges, Range, Ctx.Scratch);
			Outer.Stash(Injection.Members.GetType(), {{.IsSet = 1, .Mismatch = EMismatch::Length, .Name = Name, .Num = Range.Num}, {.Range = Stopped}});
		}
	}

	void Deliver()
	{
		if (Items)
		{
			Items->DeliverComplete();
		}
	}
};

static TArrayView<FLooseMember> Fuse(TArrayView<FLooseMember> As, TConstArrayView<FLooseMember> Bs, FScratchAllocator& Scratch)
{
	// Compact As
	int32 Pos = 0;
	for (FLooseMember& A : As)
	{
		check(!A.IsMismatch() || A.GetValue().Meta.Mismatch == EMismatch::Duplicate);
		if (A)
		{
			As[Pos++] = A;
		}
	}

	// Place mismatches last, might contain EMismatch::Duplicate
	Algo::StableSort(As.Left(Pos), [](FLooseMember A1, FLooseMember A2) { return A1.GetValue().IsMismatch() < A2.GetValue().IsMismatch(); });

	// Place Bs after compacted As, reallocate if needed
	TArrayView<FLooseMember> Out(As.GetData(), Pos + Bs.Num());
	if (Out.Num() > As.Num())
	{
		static_assert(std::is_trivially_copyable_v<FLooseMember> && std::is_trivially_destructible_v<FLooseMember>);
		Out = MakeArrayView(reinterpret_cast<FLooseMember*>(Scratch.Allocate(Out.NumBytes(), alignof(FLooseMember))), Out.Num());
		MemcpyView(Out.GetData(), MakeConstArrayView(As.Left(Pos)));
	}
	MemcpyView(&Out[Pos], Bs);

	return Out;
}


FStructMember FInstanceUpgrader::Decompose(FStructMember In, const FVersionUpgrades& Decomp, FStep MemberStep, IExtractor& To)
{
	check(!Decomp.Split.NumInjectors);
	FInstanceUpgrader Upgrader(Ctx, MemberStep, Decomp, {In.Id, In.Version, In.Name}, To);
	return Upgrader.Upgrade(In);
}

////////////////////////////////////////////////////////////////////////////////////////////////

// @return index among a name's matches of the match that decomposes a member or marks where a member is injected
static uint8 FindMatch(const FVersionUpgrades& Version, FParameterId Name, EMatch What, uint16 DestIdx)
{
	static_assert(sizeof(FMatchIdx) == sizeof(DestIdx));
	const TConstArrayView<FMemberMatch> Timeline = ViewTimeline(Version, Name);
	for (int32 Idx = 0; Idx < Timeline.Num(); ++Idx)
	{
		const FMemberMatch Match = Timeline[Idx];
		if (Match.What == What && Match.Dest.Decomp == DestIdx)
		{
			return static_cast<uint8>(Idx);
		}
	}
	checkNoEntry();
	return 0;
}

// Create an inner upgrader that stays parked until all outer ops that inject into it have closed
void FInstanceUpgrader::Spawn(uint16 DecompIdx, FLooseType Type, FParameterId Name)
{
	FParkedInner& Inner = Parked[DecompIdx];
	check(!Inner.Upgrader && !Inner.VisitDepth);
	const FVersionUpgrades& Decomp = *Current->GetDecompositions()[DecompIdx].Struct;
	const FDeclId Id = Type.InnermostId.Get().AsStructDeclId();
	const FStep MemberStep = FindMemberStep(Id, Type.InnermostVersion);
	if (Type.IsRange())
	{
		Inner.Upgrader = new (Ctx.Scratch) FRangeUpgrader(Ctx, MemberStep, Decomp, Type.WithoutMetadata(), Name, *this);
	}
	else
	{
		FInstanceUpgrader* Upgrader = new (Ctx.Scratch) FInstanceUpgrader(Ctx, MemberStep, Decomp, {Id, Type.InnermostVersion, Name}, *this);
		Upgrader->Expect();
		Inner.Upgrader = Upgrader;
	}
	Inner.Name = Name;
	++NumParked;
	Inner.Upgrader->bFedOrAbsent = CantArrive(Inner);

	// Injectors that closed before we spawned won't inject anymore
	const TConstArrayView<FDecomposedTarget> Injectors = ViewInjectors(Decomp);
	for (uint8 Injector = 0; Injector < Injectors.Num(); ++Injector)
	{
		const FDecomposedTarget Target = Injectors[Injector];
		if (Target.What == EMatch::Op ? IsPassed(Target.Dest.Op) : Routes->GetInjection(Target.Dest.Inject) != EInjection::Open)
		{
			Inner.Upgrader->Close(Injector);
		}
	}
}

// Call into a parked inner upgrader, if any, and retire it when it's done and no other call into it remains on the stack.
// Calls into an upgrader can make it run ops that call back out and in again.
void FInstanceUpgrader::Visit(FParkedInner& Inner, TFunctionRef<void(FInnerUpgrader&)> Call)
{
	if (FInnerUpgrader* Upgrader = Inner.Upgrader)
	{
		// The call might flush ops that take inner structs of the inner, which must know by then if those can still arrive
		Upgrader->bFedOrAbsent |= CantArrive(Inner);

		++Inner.VisitDepth;
		Call(*Upgrader);
		if (--Inner.VisitDepth == 0)
		{
			Upgrader->bFedOrAbsent |= CantArrive(Inner);
			if (Upgrader->bFedOrAbsent && !Upgrader->HasOpenInjectors())
			{
				Retire(Inner);
			}
		}
	}
}

void FInstanceUpgrader::Visit(TFunctionRef<void(FInnerUpgrader&)> Call)
{
	for (FParkedInner& Inner : Parked)
	{
		Visit(Inner, Call);
	}
}

// @return whether an inner struct that hasn't arrived no longer can, neither from source, an op output nor an outer
bool FInstanceUpgrader::CantArrive(const FParkedInner& Inner) const
{
	const uint16 DecompIdx = IntCastChecked<uint16>(&Inner - Parked.GetData());
	const uint16 LastEmitter = Current->GetDecompositions()[DecompIdx].Struct->Split.LastEmitter;
	if (!bFedOrAbsent || NumInFlight || (LastEmitter != NoOp && !IsPassed(LastEmitter)))
	{
		return false;
	}

	// An outer might still inject the whole struct, or replace one that is withheld, at a mark that precedes the decomposition.
	// Like when ops are ordered, the struct only gets here if no op or extraction in between takes it.
	const TConstArrayView<FMemberMatch> Timeline = ViewTimeline(*Current, Inner.Name);
	const uint8 DecompMatch = FindMatch(*Current, Inner.Name, EMatch::Decomp, DecompIdx);
	const FLooseType Type = Timeline[DecompMatch].Type;
	for (int32 Idx = DecompMatch; Idx-- > 0;)
	{
		const FMemberMatch Earlier = Timeline[Idx];
		if (Earlier.What == EMatch::Inject)
		{
			if (Routes->GetInjection(Earlier.Dest.Inject) == EInjection::Open && SameChain(Ctx.Transformations, Earlier.Type, Type))
			{
				return false;
			}
		}
		else if (Earlier.What == EMatch::Decomp && Earlier.Type.InnermostIsStruct())
		{
			// What remains of the struct decomposed as an earlier type, if anything can, gets here once its parked upgrader retires
			const bool bLeaves = Current->GetDecompositions()[Earlier.Dest.Decomp].Struct->Split.LeaveSome;
			if (bLeaves && (Parked[Earlier.Dest.Decomp].Upgrader || CanSpawn(Earlier.Dest.Decomp)) && Reaches(Ctx.Transformations, GetRemainsType(Ctx.Transformations, Earlier.Type), Type))
			{
				return false;
			}
		}
		else if (!Earlier.Type.Compare(Type))
		{}
		else if (Earlier.What == EMatch::Op)
		{
			break;
		}
		// An extraction takes one value
		else if (!Routes->Members[Earlier.Dest.Extract] && Current->GetDecompTargets()[Earlier.Part.Target].Access != EAccess::CopySomeMembers)
		{
			break;
		}
	}
	return true;
}

// @return whether an op or an outer can still inject into a decomposed inner struct, which creates the struct if it's absent
bool FInstanceUpgrader::CanSpawn(uint16 DecompIdx) const
{
	for (FDecomposedTarget Injector : ViewInjectors(*Current->GetDecompositions()[DecompIdx].Struct))
	{
		if (Injector.What == EMatch::Op ? !IsPassed(Injector.Dest.Op) : Routes->GetInjection(Injector.Dest.Inject) == EInjection::Open)
		{
			return true;
		}
	}
	return false;
}

// Finish an inner upgrader that has received everything and dispatch what remains of the inner struct
void FInstanceUpgrader::Retire(FParkedInner& Inner)
{
	FInnerUpgrader* Upgrader = Inner.Upgrader;
	check(Upgrader->bFedOrAbsent && !Upgrader->HasOpenInjectors() && !Inner.VisitDepth);

	// Unpark first, finishing might run ops in both upgraders. What remains is on its way until it's dispatched,
	// which tells upgraders parked for a later type that they might get it.
	Inner.Upgrader = nullptr;
	--NumParked;
	++NumInFlight;

	const FLooseValue Remains = Upgrader->Unpark();
	Upgrader->~FInnerUpgrader();

	// Let the matches that follow the decomposition have the remains, which have the next type
	const uint8 MatchIdx = FindMatch(*Current, Inner.Name, EMatch::Decomp, IntCastChecked<uint16>(&Inner - Parked.GetData()));
	const FLooseType Type = ViewTimeline(*Current, Inner.Name)[MatchIdx].Type.WithoutMetadata();
	Redispatch(GetNextType(Type, FindMemberStep(Type.InnermostId.Get().AsStructDeclId(), Type.InnermostVersion)), Remains, MatchIdx + 1);
	--NumInFlight;
}

// Give the members that an op or an outer injects to the inner upgrader. A new inner struct is created if needed, a range isn't.
void FInstanceUpgrader::Route(uint16 DecompIdx, uint8 Injector, const FLooseMember& Injection)
{
	FParkedInner& Inner = Parked[DecompIdx];
	if (!Inner.Upgrader && IsAnyInjected(Injection))
	{
		Spawn(DecompIdx, ClearDecomposed(Injection.GetType()), Injection.GetName());
	}

	// With nothing to inject into a missing inner struct, the injector is closed by Pass(), Close() or Spawn() if the struct arrives later
	Visit(Inner, [=](FInnerUpgrader& Upgrader) { Upgrader.Inject(Injector, Injection); });
}

// Find the inner struct that an outer of this injects into via InjectIdx, one of the members it injects into this
FInjectorRef FInstanceUpgrader::FindInnerInjector(uint16 InjectIdx) const
{
	const FLooseMember& Mark = Routes->GetWithheld()[InjectIdx];
	const FLooseType Type = ClearDecomposed(Mark.GetType());
	for (FMemberMatch Match : ViewTimeline(*Current, Mark.GetName()))
	{
		if (Match.What == EMatch::Decomp && Match.Type.Compare(Type))
		{
			const TConstArrayView<FDecomposedTarget> Injectors = ViewInjectors(*Current->GetDecompositions()[Match.Dest.Decomp].Struct);
			for (const FDecomposedTarget& Injector : Injectors)
			{
				if (Injector.What == EMatch::Inject && Injector.Dest.Inject == InjectIdx)
				{
					return {Match.Dest.Decomp, static_cast<uint8>(&Injector - Injectors.GetData())};
				}
			}
		}
	}
	checkNoEntry();
	return {};
}

// Get what an op that's about to be flushed extracts from parked inner upgraders
void FInstanceUpgrader::Pull(uint16 OpIdx)
{
	Visit([OpIdx](FInnerUpgrader& Inner) { Inner.Supply(EMatch::Op, OpIdx); });
}

// Close the injectors of a flushed op, they're still open if the op never ran or injected nothing into a missing inner struct
void FInstanceUpgrader::Pass(uint16 OpIdx)
{
	TConstArrayView<FOutParameter> Outputs = ViewOutputs(*Current, Current->GetOps()[OpIdx]);
	while (Outputs.Num())
	{
		FOutParameter Output = PopOutput(/* in-out */ Outputs);
		if (IsInjection(Output.Type))
		{
			Visit(Parked[Output.Decomp], [Output](FInnerUpgrader& Inner) { Inner.Close(Output.Injector); });
		}
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////

static uint16 GetFirstInjectIdx(TConstArrayView<FDecomposedTarget> Injectors, uint8 Injector)
{
	uint16 Out = 0;
	for (FDecomposedTarget Skip : Injectors.Left(Injector))
	{
		Out += Skip.NumMembers;
	}
	return Out;
}

// @return the first match past a mark, where values injected into or released from it start
static uint8 MatchFromMark(const FVersionUpgrades& Version, FParameterId Name, uint16 InjectIdx)
{
	return FindMatch(Version, Name, EMatch::Inject, InjectIdx) + 1;
}

void FInstanceUpgrader::Feed(FLooseType Type, FLooseValue Value)
{
	Feed(AsStruct(Type, Value.Meta, Value.Data.Struct));
}

void FInstanceUpgrader::Inject(uint8 Injector, const FLooseMember& Injection)
{
	Inject(Injector, ViewInjectedMembers(Injection));
}

FLooseValue FInstanceUpgrader::Unpark()
{
	return ToRemains(Finish(Info.Name), Routes->Split.LeaveSome);
}

// Receive members from an outer op, they have precedence over values that reached or will reach their marks
void FInstanceUpgrader::Inject(uint8 Injector, TConstArrayView<FLooseMember> Members)
{
	const TConstArrayView<FDecomposedTarget> Injectors = ViewInjectors(*Current);
	check(Members.Num() == Injectors[Injector].NumMembers);
	checkf(Routes->IsOpen(Injector), TEXT("Member '%s' of '%s' was injected after the injecting op was flushed. Ops linked in the wrong order?"),
		*Print(Members[0].GetName()), *Ctx.Debug.Print(Info.Id));

	uint16 InjectIdx = GetFirstInjectIdx(Injectors, Injector);
	for (const FLooseMember& Member : Members)
	{
		if (!Member)
		{}
		else if (IsInjection(Member.GetType()))
		{
			// Forward members that the outer injects into an inner struct of this. Spawn() needs the injection to be open.
			const FInjectorRef To = FindInnerInjector(InjectIdx);
			Route(To.DecompIdx, To.Injector, Member);
			Routes->GetInjection(InjectIdx) = EInjection::Injected;
		}
		else
		{
			Routes->GetInjection(InjectIdx) = EInjection::Injected;
			FLooseMetadata& Withheld = Routes->GetWithheld()[InjectIdx].EditTypechecked().Meta;
			Withheld.IsSet = 0; // Discard
			Withheld.Mismatch = EMismatch::No;

			const bool bStruct = Member.GetType().InnermostIsStruct();
			NumInFlight += bStruct;
			Dispatch(Member.GetType().WithoutMetadata(), Member.GetValue(), MatchFromMark(*Current, Member.GetName(), InjectIdx));
			NumInFlight -= bStruct;
		}
		++InjectIdx;
	}

	Close(Injector);
}

// The injecting outer op won't inject any more members, release what its open marks withheld
void FInstanceUpgrader::Close(uint8 Injector)
{
	if (Routes->IsOpen(Injector))
	{
		const TConstArrayView<FDecomposedTarget> Injectors = ViewInjectors(*Current);
		const uint16 InjectIdx = GetFirstInjectIdx(Injectors, Injector);
		for (uint16 Idx = InjectIdx, End = InjectIdx + Injectors[Injector].NumMembers; Idx < End; ++Idx)
		{
			if (Routes->GetInjection(Idx) == EInjection::Open)
			{
				Routes->GetInjection(Idx) = EInjection::Absent;
				Release(Idx);
			}

			// Close the injector of an inner struct that this forwards to
			if (IsInjection(Routes->GetWithheld()[Idx].GetType()))
			{
				const FInjectorRef To = FindInnerInjector(Idx);
				Visit(Parked[To.DecompIdx], [To](FInnerUpgrader& Upgrader) { Upgrader.Close(To.Injector); });
			}
		}

		SetBit(/* out */ Routes->OpenInjectors, Injector, false);
	}
}

// Keep a value that reached the mark of an open injector until we know if the injector replaces it
// @return whether the value stopped at the mark, it travels on if the injector closed without injecting
bool FInstanceUpgrader::Withhold(FMemberMatch Mark, FLooseType Type, FLooseValue Value)
{
	const EInjection Injection = Routes->GetInjection(Mark.Dest.Inject);
	if (Injection == EInjection::Open)
	{
		if (FLooseMember& Withheld = Routes->GetWithheld()[Mark.Dest.Inject]; !Withheld)
		{
			Withheld = FLooseMember(Type, Value); // Might be a later stage of the member than the mark is for
		}
		else
		{
			// Only a duplicate if the withheld value is released, an injected value replaces both
			Withheld.EditTypechecked().SetFirstMismatch(EMismatch::Duplicate);
		}
		return true;
	}

	// Discard the value if another was injected, the injected value has precedence
	return Injection == EInjection::Injected;
}

// Let a withheld value travel on past its mark
void FInstanceUpgrader::Release(uint16 InjectIdx)
{
	if (FLooseMember& Withheld = Routes->GetWithheld()[InjectIdx]; Withheld)
	{
		FLooseValue Value = Withheld.GetValue();
		const bool bDuplicate = Value.IsMismatch();
		Value.Meta.Mismatch = EMismatch::No;
		Withheld.EditTypechecked().Meta.IsSet = 0;
		Withheld.EditTypechecked().Meta.Mismatch = EMismatch::No;

		// The mark is closed already. A struct can make outer ops run on its way and is still expected by a parked inner upgrader.
		const bool bStruct = Withheld.GetType().InnermostIsStruct();
		NumInFlight += bStruct;
		Dispatch(Withheld.GetType().WithoutMetadata(), Value, MatchFromMark(*Current, Value.Meta.Name, InjectIdx));
		NumInFlight -= bStruct;

		// The first value travelled on, report the values that followed it to the mark
		if (bDuplicate)
		{
			Value.Meta.Mismatch = EMismatch::Duplicate;
			Stash(Withheld.GetType().WithoutMetadata(), Value);
		}
	}
}

// Give the outer everything that one of its ops extracts, or that one of its own extraction targets forwards from this.
// Flushes the inner ops that might still write those members, the rest of the members are then known to be absent.
// @param By		EMatch::Op for an outer op that's about to be flushed, EMatch::Extract for an outer target that's about to be settled
// @param OuterIdx	index of the outer op or outer target
void FInstanceUpgrader::Supply(EMatch By, uint16 OuterIdx)
{
	const TConstArrayView<FDecomposedTarget> Targets = ViewDecompTargets(*Current);
	for (uint8 TargetIdx = 0; TargetIdx < Targets.Num(); ++TargetIdx)
	{
		const FDecomposedTarget Target = Targets[TargetIdx];
		if (IsSuppliedTo(Target, By, OuterIdx))
		{
			Flush(Target.NumFlushes);
			Settle(TargetIdx);
		}
	}
}

void FInstanceUpgrader::Recompose(FRangeData Out, uint64 Num, uint8 Depth, TConstArrayView<FEnumeratorId> Order, FInnermostEnumType Type)
{
	if (Depth > 1)
	{
		for (FLooseNestedRange Inner : TConstArrayView64<FLooseNestedRange>(Out.Ranges, Num))
		{
			Recompose(Inner.Data, Inner.Num, Depth - 1, Order, Type);
		}
	}
	else
	{
		for (FEnumLooseData& Enum : TArrayView64<FEnumLooseData>(Out.Enums.Loose, Num))
		{
			Enum.Enumerator = Recompose(Enum.Decomposed, Order, Type);
		}
	}
}

// Opt: avoid creating "no-op" recompositions if IsDeclarationOrder(Order)
FEnumeratorData FInstanceUpgrader::Recompose(FEnumIndexData In, TConstArrayView<FEnumeratorId> Order, FInnermostEnumType Type)
{
	check(Type.IsDecomposed);
	if (Type.FlagMode)
	{
		FEnumeratorIdSet Out = {};
		for (uint8 InputIdx : In.Flags)
		{
			FEnumeratorId Enumerator = Order[InputIdx];
			check(Enumerator.Idx < 64); // todo: implement large FEnumeratorIdSet support
			Out.Bits |= uint64(1) << Enumerator.Idx;
		}

		return { .Flags = Out };
	}
	else
	{
		return { .Flat = Order[In.Flat.Index] };
	}
}

static TConstArrayView<FEnumeratorId> GetRecompOrder(const FVersionUpgrades& Version, FOutParameter Output)
{
	const uint16& Jump = Version.GetRecompJumps()[Output.RecompIdx];
	return MakeArrayView(reinterpret_cast<const FEnumeratorId*>(&Jump + Jump), Output.NumInners);
}

// @return whether the op assigned any member of the struct
bool FInstanceUpgrader::Recompose(FLooseValue Struct, TConstArrayView<FOutParameter> Members)
{
	bool bAnySet = false;
	for (FLooseMember& Member : MakeArrayView64(Struct.Data.Struct.Loose, Struct.Meta.Num))
	{
		Recompose(Member, /* in-out */ Members);
		bAnySet |= !!Member;
	}
	return bAnySet;
}

// Turn a decomposed output or member into a whole value. A struct is set if the op assigned any of its members or EmptyStruct.
void FInstanceUpgrader::Recompose(FLooseMember& Output, TConstArrayView<FOutParameter>& InOutParams)
{
	const TConstArrayView<FOutParameter> Members = InOutParams.RightChop(1);
	const FOutParameter Param = PopOutput(/* in-out */ InOutParams);
	const FLooseType Type = Output.GetType();
	FLooseValue& Value = Output.EditTypechecked();
	if (!Param.NumInners || IsInjection(Type))
	{
		// Injections stay decomposed, their members are given to an inner upgrader instead of being dispatched as a struct
	}
	else if (Type.InnermostIsEnum())
	{
		if (Output) // An enum that the op left unset has no enumerators to recompose
		{
			TConstArrayView<FEnumeratorId> Order = GetRecompOrder(*Current, Param);
			if (Type.IsRange())
			{
				Recompose(Value.Data.Range, Value.Meta.Num, Type.NumRanges, Order, Type.InnermostType.Enum);
			}
			else
			{
				check(Value.Meta.Num == Param.NumInners);
				Value.Meta.Num = 0; // Reset num enumerator indices
				FEnumLooseData& Enum = Value.Data.Enum.Loose;
				Enum.Enumerator = Recompose(Enum.Decomposed, Order, Type.InnermostType.Enum);
			}
			Output.MarkEnumRecomposed();
		}
	}
	else if (Type.IsRange())
	{
		if (!Output)
		{
			ClearUncreatedRange(Value);
		}
		VisitStructs(Type.NumRanges, {Value.Meta.Num, Value.Data.Range}, [&](FLooseValue& Struct, uint64) { Struct.Meta.IsSet |= static_cast<uint8>(Recompose(Struct, Members)); });
		Output.MarkStructRecomposed();
	}
	else
	{
		Value.Meta.IsSet |= static_cast<uint8>(Recompose(Value, Members));
		Output.MarkStructRecomposed();
	}
}

void FInstanceUpgrader::Recompose(FOuts Outputs, TConstArrayView<FOutParameter> Params)
{
	checkSlow(Outputs.Num() <= Params.Num());
	for (FLooseMember& Output : FFriend::Edit(Outputs))
	{
		const FLooseType Expected = Params[0].Type;
		check(Output.GetType().CompareAll(Expected));
		Recompose(Output, /* in-out */ Params);
		checkf(Output || Expected.OptionalParameter || IsInjection(Expected), TEXT("Required output '%s' missing while upgrading %s"),
			*Print(Output.GetName()), *Ctx.Debug.Print(Info.Id));
	}
}

void FInstanceUpgrader::Run(FOp Op, const FIn* Inputs)
{
	TConstArrayView<FOutParameter> OutParams(Current->GetOutputs() + Op.Outputs.Idx, Op.Outputs.Num);
	FOutputScope Scope(Ctx.OutputStack, OutParams);

	(*Op.Function)(MakeArrayView(Inputs, Op.NumInputs()), Scope.Outputs, Ctx.OpCtx);

	Recompose(Scope.Outputs, OutParams);

	for (const FOut& Output : Scope.Outputs)
	{
		const FOutParameter Param = PopOutput(/* in-out */ OutParams);
		const FLooseMember& Member = FFriend::Read(Output);
		if (IsInjection(Param.Type))
		{
			Route(Param.Decomp, Param.Injector, Member);
		}
		else if (Member)
		{
			Dispatch(Member.GetType(), Member.GetValue(), Param.MatchFrom);
		}
	}
}

static int64 DebugVersionNo(const FStructUpgrades& Struct, const FVersionUpgrades* Version)
{
	FVersionUpgrades const*const* Pos = Algo::Find(ViewVersions(Struct), Version);
	return Struct.FirstVersion + (Pos - Struct.Versions);
}

inline bool CompareAll(const FLooseMember& Actual, FLooseParameter Expected)
{
	return Actual.GetName() == Expected.Name && Actual.GetType().CompareAll(Expected.Type);
}

// Enables type-checking FIn::OptXyz() functions
static void MakeMissingInputs(TArrayView<FIn> OutInputs, TConstArrayView<FLooseParameter> OptionalInputs)
{
	int32 Idx = 0;
	for (FIn& Input : OutInputs)
	{
		if (FLooseMember& In = FFriend::Edit(Input))
		{
			check(!In.GetType().OptionalParameter || CompareAll(In, OptionalInputs[Idx]));
			Idx += In.GetType().OptionalParameter;
		}
		else
		{
			In = MakeMember(OptionalInputs[Idx++]);
		}
	}
	check(Idx == OptionalInputs.Num());
}

static bool Absent(FParameterId Name, TConstArrayView<FLooseMember> Members)
{
	return !Algo::FindBy(Members, Name, &FLooseMember::GetName);
}

// Give the outer what was extracted for one of its op parameters. Members that weren't extracted are absent from now on.
// The outer gets nothing new if the target was already given or settled.
void FInstanceUpgrader::Settle(uint8 TargetIdx)
{
	// Parked inner upgraders might still forward members to the target
	Visit([TargetIdx](FInnerUpgrader& Inner) { Inner.Supply(EMatch::Extract, TargetIdx); });

	const TConstArrayView<FDecomposedTarget> Targets = ViewDecompTargets(*Current);
	const FDecomposedTarget Target = Targets[TargetIdx];
	const TArrayView<FLooseMember> Members(GetTargetMembers(*Routes, Targets, TargetIdx), Target.NumMembers);
	uint16& TargetCounter = Routes->GetTargetCounter(TargetIdx);
	if (TargetCounter > 0 && TargetCounter < Target.NumMembers)
	{
		bool bMissingRequired = false;
		int32 NumUnsetOptionals = 0;
		for (const FLooseMember& Member : Members)
		{
			if (!Member && !Member.IsOptional() && Absent(Member.GetName(), Mismatches))
			{
				bMissingRequired = true;
				Mismatches.Add_GetRef(Member).EditTypechecked().SetFirstMismatch(EMismatch::Missing);
			}
			NumUnsetOptionals += static_cast<int32>(!Member && Member.IsOptional() && !Member.IsMismatch());
		}

		if (TargetCounter == NumUnsetOptionals)
		{
			check(!bMissingRequired);
			TargetCounter = 0;
			Routes->Outer.Take(Target, TargetIdx, Info, Members.GetData());
		}
		// Stash partially extracted members in remains (this) unless copied
		else if (Target.Access != EAccess::CopySomeMembers)
		{
			check(!Mismatches.IsEmpty()); // Check remains is considered a mismatch

			for (const FLooseMember& Member : Members)
			{
				if (Member)
				{
					Stash(Member.GetType(), Member.GetValue());
				}
			}
		}
	}

	// Let Extract() detect members that arrive too late
	TargetCounter = 0;
}

FLooseParameter FInstanceUpgrader::FindInput(uint16 OpIdx, uint8 InputIdx) const
{
	for (uint32 NameIdx = 0; NameIdx < Current->NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		for (FMemberMatch Match : ViewTimeline(*Current, Name))
		{
			if (Match.What == EMatch::Op && Match.Dest.Op == OpIdx && Match.Part.Input == InputIdx)
			{
				return {Name, Match.Type};
			}
			else if (Match.What == EMatch::Decomp)
			{
				for (FDecomposedTarget Target : ViewDecompTargets(Current->GetDecompositions()[Match.Dest.Decomp], Match.Type))
				{
					if (Target.What == EMatch::Op && Target.Dest.Op == OpIdx && Target.Part.Input == InputIdx)
					{
						FLooseType Type = MarkDecomposed(Match.Type);
						Type.OptionalParameter = Target.Optional;
						Type.SomeMembersParameter = Target.Access == EAccess::SomeMembers;
						return {Name, Type};
					}
				}
			}
		}
	}
	checkNoEntry();
	return {};
}

// An op that lacks a required input never runs, the inputs it got stop here as mismatches instead of travelling on
void FInstanceUpgrader::Strand(uint16 OpIdx, FInputDependencies& Deps)
{
	const FOp Op = Current->GetOps()[OpIdx];
	for (uint8 Idx = 0; Idx < Op.NumInputs(); ++Idx)
	{
		FLooseMember Input = FFriend::Edit(Deps.Inputs[Idx]);
		if (Input)
		{
			Input.EditTypechecked().Meta.Mismatch = EMismatch::Stranded;
			Mismatches.Add(Input);
		}
		else if (const FLooseParameter Param = FindInput(OpIdx, Idx); !Param.Type.OptionalParameter)
		{
			Mismatches.Add_GetRef(MakeMember(Param)).EditTypechecked().Meta.Mismatch = EMismatch::Missing;
		}
	}
}

// Flush ops in flush order, they run if they received some but not all of their optional inputs
// @param NumOps	total number of flushed ops to reach
void FInstanceUpgrader::Flush(uint16 NumOps)
{
	NumOps = FMath::Min(NumOps, Current->NumOps);
	if (Parked.IsEmpty() && !bAnyPartialInputs)
	{
		NumFlushed = FMath::Max(NumFlushed, NumOps);
		return;
	}

	const uint16* Order = Current->GetFlushOrder();
	while (NumFlushed < NumOps)
	{
		const uint16 OpIdx = Order ? Order[NumFlushed] : NumFlushed;
		if (NumParked)
		{
			Pull(OpIdx);
		}

		++NumFlushed;

		// Empty unless some op is polyary
		if (FInputDependencies* Deps = PartialInputs.IsValidIndex(OpIdx) ? PartialInputs[OpIdx] : nullptr)
		{
			PartialInputs[OpIdx] = nullptr;

			FOp Op =  Current->GetOps()[OpIdx];
			if (Deps->MissingRequired > 0)
			{
				Strand(OpIdx, *Deps);
			}
			else
			{
				check(Deps->MissingOptional > 0);
				check(Deps->MissingOptional < Op.NumOptionalInputs + (Op.NumRequiredInputs > 0));
				MakeMissingInputs(/* out */ MakeArrayView(Deps->Inputs, Op.NumInputs()), MakeArrayView(Current->GetOptionalInputs() + Op.OptionalInputIdx, Op.NumOptionalInputs));
				FlushingOp = OpIdx;
				Run(Op, Deps->Inputs);
				FlushingOp = NoOp;
			}
		}

		if (Parked.Num())
		{
			Pass(OpIdx);
		}
	}
}

static void RenameMembers(TArrayView<FLooseMember> Members, const FParameterIndexer& From, FParameterIndexer& To)
{
	for (FLooseMember& Member : Members)
	{
		if (Member || Member.IsMismatch())
		{
			FOptionalMemberId Name = From.Resolve(Member.GetName());
			FParameterId Reindexed = To.Index(Name);
			Member.Rename(Reindexed);
		}
		else
		{
			Member.Rename({});
		}
	}
}

FLooseStruct FInstanceUpgrader::Finish(EMismatch& OutMismatch)
{
	Flush(FlushAllOps);

	// Inner structs that haven't arrived by now never will, which lets their upgraders retire. One can wait for what remains of another.
	for (uint16 NumLeft = MAX_uint16; NumParked && NumParked < NumLeft;)
	{
		NumLeft = NumParked;
		Visit([](FInnerUpgrader&) {});
	}
	checkf(NumParked == 0, TEXT("Inner upgrader still parked when finishing '%s'"), *Ctx.Debug.Print(Info.Id));

	if (Routes)
	{
		check(!Routes->OpenInjectors);
		for (uint8 TargetIdx = 0; TargetIdx < Routes->Split.NumTargets; ++TargetIdx)
		{
			Settle(TargetIdx);
		}
	}

	if (Mismatches.Num() > 0)
	{
		OutMismatch = Routes ? EMismatch::Remains : EMismatch::Inners;
		Outcome = Fuse(Outcome, Mismatches, Ctx.Scratch);
	}

	// A bump or rename gives the struct its next type, a rename also moves the members to the names of the new struct
	if (Step.NextId != Info.Id)
	{
		RenameMembers(Outcome, Ctx.LooseIds.Get(Info.Id), Ctx.LooseIds.Get(Step.NextId));
	}

	return { Step.NextId, Step.NextVersion, IntCastChecked<uint16>(Outcome.Num()), Outcome.GetData() };
}

FString FInstanceUpgrader::Print(FParameterId Parameter) const
{
	return Ctx.Debug.Print(Ctx.LooseIds.Get(Info.Id).Resolve(Parameter));
}

FString FInstanceUpgrader::Print(FLooseType Type) const
{
	return Ctx.Debug.Print(Type);
}

FLooseStruct FInstanceUpgrader::Upgrade(FStructView In, const FLooseSchema& From, EMismatch& OutMismatch)
{
	check(Info.Version == From.Version);
	Expect();
	Feed(FLooseMemberReader(From, In, ViewLooseners(Ctx), Ctx.Scratch));
	return Finish(OutMismatch);
}

FLooseStruct FInstanceUpgrader::Upgrade(FLooseStruct In, EMismatch& OutMismatch)
{
	check(Info.Version == In.Version);
	Expect();
	Feed(MakeArrayView(In.Members, In.Num));
	return Finish(OutMismatch);
}

FStructMember FInstanceUpgrader::Finish(FParameterId Name)
{
	EMismatch Mismatch = EMismatch::No;
	FLooseStruct Out = Finish(/* out */ Mismatch);
	// A finished struct keeps its type, so it is marked to not be upgraded again
	ELooseState State = Step.bFinal ? ELooseState::UpgradedLoose : ELooseState::Loose;
	return { Out.Id, NoId, Name, Out.Version, State, Mismatch, Out.Num, { .Loose = Out.Members } };
}

FStructMember FInstanceUpgrader::Upgrade(FStructMember In)
{
	Expect();
	Feed(In);
	return Finish(In.Name);
}

////////////////////////////////////////////////////////////////////////////////////////////////

struct FImplicitFlags
{
	uint64 operator[](int32 Idx) const { return uint64(1) << Idx; } 
};

struct FImplicitConstants
{
	uint64 operator[](int32 Idx) const { return uint64(Idx); } 
};

template<typename T>
static bool	MatchEnumerators(TConstArrayView<FEnumerator> Declaration, TConstArrayView<FNameId> Names, T Constants)
{
	if (Names.Num() > Declaration.Num())
	{
		return false;
	}

	for (int32 Idx = 0; Idx < Names.Num(); ++Idx)
	{
		FEnumerator Needed = {Names[Idx], Constants[Idx]};
		int32 FoundIdx = Declaration.Find(Needed);
		if (FoundIdx == INDEX_NONE)
		{
			return false;
		}

		// Drop first enumerator if that matched to avoid O(N^2) in normal case, can be optimized better...
		Declaration.RightChopInline(FoundIdx == 0);
	}
	
	return true;
}

// Check if a persisted enum schema matches latest declared schema
static bool	MatchEnum(const FEnumDeclaration& Decl, const FEnumSchema& Schema)
{
	// Flag mode can differ if constants happen to match (unlikely)
	
	// The width of the declaration and the schema can differ based on
	// how an enum member is stored (e.g., TEnumAsByte<EMyType>). For
	// this reason don't compare those widths, instead check individual
	// enumerators.

	TConstArrayView<FEnumerator> Enumerators = Decl.GetEnumerators();
	TConstArrayView<FNameId> SchemaNames(Schema.Footer, Schema.Num);
	if (!Schema.ExplicitConstants)
	{
		return Schema.FlagMode	? MatchEnumerators(Enumerators, SchemaNames, FImplicitFlags{})
								: MatchEnumerators(Enumerators, SchemaNames, FImplicitConstants{});
	}
	else switch (Schema.Width)
	{
		case ELeafWidth::B8:	return MatchEnumerators(Enumerators, SchemaNames, GetConstants<uint8>(Schema));
		case ELeafWidth::B16:	return MatchEnumerators(Enumerators, SchemaNames, GetConstants<uint16>(Schema));
		case ELeafWidth::B32:	return MatchEnumerators(Enumerators, SchemaNames, GetConstants<uint32>(Schema));
		case ELeafWidth::B64:	return MatchEnumerators(Enumerators, SchemaNames, GetConstants<uint64>(Schema));
		default:				check(false); return false;
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////

static bool IsDynamicStruct(FMemberType Type)
{
	return Type.IsStruct() && Type.AsStruct().IsDynamic;
}

// Strip the dynamic bit so a concretized (static) schema struct member compares equal to its
// declared-dynamic counterpart; dynamic-ness is data-driven, not part of shape compatibility.
static FMemberType WithoutDynamic(FMemberType Type)
{
	if (Type.IsStruct())
	{
		FStructType Struct = Type.AsStruct();
		Struct.IsDynamic = 0;
		return FMemberType(Struct);
	}
	return Type;
}

// Declared members whose innermost type is a dynamic struct. Each may concretize into one extra inner
// schema on the save side, so a schema's NamedInnerSchemas can exceed the declaration's NumInnerIds by
// up to this many while still being compatible.
static uint16 CountDynamicStructMembers(const FStructDeclaration& Decl)
{
	TConstArrayView<FMemberType> RangeTypes = MakeArrayView(Decl.GetInnerRangeTypes(), Decl.NumInnerRanges);
	uint16 Count = 0;
	int32 RangeIdx = 0;
	for (FMemberType Type : MakeArrayView(Decl.GetTypes(), Decl.NumMembers))
	{
		const FMemberType Innermost = Type.IsRange() ? GrabInnerRangeTypes(RangeTypes, /* in-out */ RangeIdx).Last() : Type;
		Count += static_cast<uint16>(IsDynamicStruct(Innermost));
	}
	return Count;
}

// A schema's member/name/inner-schema arrays reduced to named-only members for like-for-like comparison
// with a declaration, which keeps its super out of band in Decl.Super:
//	- Names/Types drop the super member, which a super-using schema materializes as Footer[0]. (Note the
//	  super MEMBER is present only when UsesSuper - the wider SkipDeclaredSuperSchema, which also covers
//	  ESuper::Unused, governs only the inner-SCHEMA array, not the member/name arrays.)
//	- InnerSchemas/NumInnerSchemas drop the declared super schema and a materialized non-dynamic super
//	  member's own inner schema, to match Decl.GetInnerIds()/NumInnerIds.
struct FNamedSchemaView
{
	TConstArrayView<FMemberId>		Names;
	TConstArrayView<FMemberType>	Types;
	TConstArrayView<FMemberType>	RangeTypes;
	const FSchemaId*				InnerSchemas = nullptr;
	uint16							NumInnerSchemas = 0;
	bool							bSuperMemberOwnsInnerId = false;
};

static FNamedSchemaView MakeNamedSchemaView(const FStructSchema& Schema)
{
	bool bUsesSuper = UsesSuper(Schema.Inheritance);

	// A super-using schema always materializes the super as Footer[0], so it is counted here.
	check(!bUsesSuper || Schema.NumMembers >= 1);

	bool bSkipSuperSchema = SkipDeclaredSuperSchema(Schema.Inheritance);
	bool bSuperMemberOwnsInnerId = bUsesSuper && !Schema.Footer[0].AsStruct().IsDynamic;
	uint16 NumSuperInnerSchemas = static_cast<uint16>(bSkipSuperSchema) + static_cast<uint16>(bSuperMemberOwnsInnerId);

	FNamedSchemaView Out;
	Out.Names = Schema.GetMemberNames();
	Out.Types = MakeArrayView(Schema.Footer + static_cast<int32>(bUsesSuper), Schema.NumMembers - static_cast<uint16>(bUsesSuper));
	Out.RangeTypes = Schema.GetRangeTypes();
	Out.InnerSchemas = Schema.GetInnerSchemas() + NumSuperInnerSchemas;
	Out.NumInnerSchemas = Schema.NumInnerSchemas - NumSuperInnerSchemas;
	Out.bSuperMemberOwnsInnerId = bSuperMemberOwnsInnerId;
	check(Out.Names.Num() == Out.Types.Num());
	return Out;
}

// Resolve the schema's saved super, if any, to a declaration id comparable with Decl.Super
static FOptionalDeclId GetSchemaSuper(const FStructSchema& Schema, FInnerIds RuntimeIds)
{
	return Schema.GetSuper() ? ToOptional(RuntimeIds[Schema.GetSuper().Get()]) : NoId;
}

// Lockstep cursors for walking a schema's and a declaration's parallel per-member arrays. Each side
// advances its range-type and inner-id cursor by what that side actually stores.
struct FMemberMatchState
{
	FInnerIds						RuntimeIds;
	const IDeclarations&			Declarations;
	TConstArrayView<FMemberType>	SchemaRangeTypes;
	TConstArrayView<FMemberType>	DeclRangeTypes;
	const FSchemaId*				SchemaInnerIds;
	const FInnerId*					DeclInnerIds;
	int32							SchemaRangeIdx = 0;
	int32							DeclRangeIdx = 0;
	int32							SchemaInnerIdx = 0;
	int32							DeclInnerIdx = 0;
};

static FMemberMatchState MakeMatchState(const FNamedSchemaView& Named, const FStructDeclaration& Decl, FInnerIds RuntimeIds, const IDeclarations& Declarations)
{
	return { RuntimeIds, Declarations, Named.RangeTypes, MakeArrayView(Decl.GetInnerRangeTypes(), Decl.NumInnerRanges), Named.InnerSchemas, Decl.GetInnerIds() };
}

// Step the declaration-side cursors past a declared member the save omitted
static void SkipDeclaredMember(FMemberType DeclType, FMemberMatchState& State)
{
	const FMemberType Innermost = DeclType.IsRange() ? GrabInnerRangeTypes(State.DeclRangeTypes, /* in-out */ State.DeclRangeIdx).Last() : DeclType;
	State.DeclInnerIdx += static_cast<int32>(HasInnerId(Innermost));
}

// Match one saved member against its declared counterpart: the member type, any nested range types and,
// when both sides hold a concrete inner, the inner struct/enum id. The dynamic bit is ignored throughout
// so a concretized (static) schema struct member still matches its declared-dynamic counterpart.
static bool MatchMember(FMemberType SchemaType, FMemberType DeclType, FMemberMatchState& State)
{
	if (WithoutDynamic(SchemaType) != WithoutDynamic(DeclType))
	{
		return false;
	}

	FMemberType SchemaInnermost = SchemaType;
	FMemberType DeclInnermost = DeclType;
	if (DeclType.IsRange())
	{
		TConstArrayView<FMemberType> SchemaNested = GrabInnerRangeTypes(State.SchemaRangeTypes, /* in-out */ State.SchemaRangeIdx);
		TConstArrayView<FMemberType> DeclNested = GrabInnerRangeTypes(State.DeclRangeTypes, /* in-out */ State.DeclRangeIdx);
		if (SchemaNested.Num() != DeclNested.Num())
		{
			return false;
		}
		for (int32 NestedIdx = 0; NestedIdx < DeclNested.Num(); ++NestedIdx)
		{
			if (WithoutDynamic(SchemaNested[NestedIdx]) != WithoutDynamic(DeclNested[NestedIdx]))
			{
				return false;
			}
		}
		SchemaInnermost = SchemaNested.Last();
		DeclInnermost = DeclNested.Last();
	}

	// A declared-dynamic struct member has no inner id; its schema counterpart has an inner schema only
	// when the batch concretized a single observed type. Advance each cursor by what its own side stores,
	// and only compare when both sides hold a concrete inner.
	bool bDeclHasInnerId       = HasInnerId(DeclInnermost);
	bool bSchemaHasInnerSchema = HasInnerId(SchemaInnermost);

	if (bDeclHasInnerId && bSchemaHasInnerSchema)
	{
		const FInnerId SchemaId = State.RuntimeIds[State.SchemaInnerIds[State.SchemaInnerIdx++]];
		const FInnerId DeclId = State.DeclInnerIds[State.DeclInnerIdx++];
		// Declarations store bind-space struct inner ids; the schema resolves to decl-space
		// (IndexAllRuntimeIds uses IndexDeclId). These coincide for non-lowered types but
		// differ for lowered ones (e.g. a range-typed map key), so lower before rejecting.
		if (SchemaId != DeclId &&
			!(DeclInnermost.IsStruct() && FInnerId(State.Declarations.Lower(DeclId.AsStructBindId())) == SchemaId))
		{
			return false;
		}
	}
	else
	{
		State.SchemaInnerIdx += static_cast<int32>(bSchemaHasInnerSchema);
		State.DeclInnerIdx   += static_cast<int32>(bDeclHasInnerId);
	}

	return true;
}

static bool	MatchDenseStruct(const FStructDeclaration& Decl, const FStructSchema& Schema, FInnerIds RuntimeIds, const IDeclarations& Declarations)
{
	// A sparse save can lack members, which the declaration now requires
	if (Schema.Version != Decl.Version || !Schema.IsDense)
	{
		return false;
	}

	const FNamedSchemaView Named = MakeNamedSchemaView(Schema);

	// A struct type referenced only through empty ranges (e.g. an empty TArray<FVector>) is noted as an inner
	// schema during save but never populated with members, so it is emitted as an empty placeholder. (A schema
	// whose only content is a materialized super member owning an inner schema is not a placeholder.)
	if (Named.Types.IsEmpty() && Named.NumInnerSchemas == 0 && !Named.bSuperMemberOwnsInnerId && Schema.NumRangeTypes == 0)
	{
		return true;
	}

	// Match header. A dense (RequireAll) struct must match member-for-member, so the named counts are exact -
	// except that each declared-dynamic struct member concretizes into one extra inner schema on the save
	// side when the batch stored a single observed type (RequiresDynamicStructSchema). Allow NumInnerSchemas
	// to exceed NumInnerIds by up to that many; the per-member walk below reconciles exactly which members
	// concretized.
	if (Named.Types.Num() != Decl.NumMembers ||
		Schema.NumRangeTypes != Decl.NumInnerRanges ||
		Named.NumInnerSchemas < Decl.NumInnerIds ||
		Named.NumInnerSchemas > Decl.NumInnerIds + CountDynamicStructMembers(Decl))
	{
		return false;
	}

	// Match member names
	if (!Algo::Compare(Decl.GetMemberOrder(), Named.Names))
	{
		return false;
	}

	// Match super
	if (Decl.Super != GetSchemaSuper(Schema, RuntimeIds))
	{
		return false;
	}

	// Dense names already matched in order, so schema member Idx corresponds to declaration member Idx one-for-one.
	TConstArrayView<FMemberType> DeclTypes = MakeArrayView(Decl.GetTypes(), Decl.NumMembers);
	FMemberMatchState State = MakeMatchState(Named, Decl, RuntimeIds, Declarations);

	for (int32 Idx = 0; Idx < Named.Types.Num(); ++Idx)
	{
		if (!MatchMember(Named.Types[Idx], DeclTypes[Idx], State))
		{
			return false;
		}
	}

	// The dense walk visits every member one-for-one, so both inner-id cursors must land exactly at the
	// end of their arrays.
	check(State.SchemaInnerIdx == Named.NumInnerSchemas && State.DeclInnerIdx == Decl.NumInnerIds);

	return true;
}

static bool	MatchSparseStruct(const FStructDeclaration& Decl, const FStructSchema& Schema, FInnerIds RuntimeIds, const IDeclarations& Declarations)
{
	const FNamedSchemaView Named = MakeNamedSchemaView(Schema);

	// Match header. A sparse save may omit declared members, so the named counts are upper bounds rather
	// than exact. A declared-dynamic struct member has no inner id but may concretize into one inner
	// schema on the save side, so allow NumInnerSchemas to exceed NumInnerIds by the count of dynamic
	// struct members; the per-member walk reconciles them.
	if (Schema.Version != Decl.Version ||
		Named.Types.Num() > Decl.NumMembers ||
		Named.NumInnerSchemas > Decl.NumInnerIds + CountDynamicStructMembers(Decl) ||
		Schema.NumRangeTypes > Decl.NumInnerRanges)
	{
		return false;
	}

	// Match super
	if (Schema.GetSuper() && Decl.Super != GetSchemaSuper(Schema, RuntimeIds))
	{
		return false;
	}

	TConstArrayView<FMemberId> DeclNames = Decl.GetMemberOrder();
	TConstArrayView<FMemberType> DeclTypes = MakeArrayView(Decl.GetTypes(), Decl.NumMembers);
	FMemberMatchState State = MakeMatchState(Named, Decl, RuntimeIds, Declarations);

	int32 DeclIdx = 0;
	for (int32 SchemaIdx = 0; SchemaIdx < Named.Names.Num(); ++SchemaIdx)
	{
		// Skip declared members the save omitted, stepping their range-type and inner-id cursors past them.
		for (; DeclIdx < DeclNames.Num() && DeclNames[DeclIdx] != Named.Names[SchemaIdx]; ++DeclIdx)
		{
			SkipDeclaredMember(DeclTypes[DeclIdx], State);
		}

		if (DeclIdx == DeclNames.Num())
		{
			return false; // saved member is no longer declared (removed or renamed)
		}

		if (!MatchMember(Named.Types[SchemaIdx], DeclTypes[DeclIdx], State))
		{
			return false;
		}

		++DeclIdx;
	}

	// Every saved inner schema must have been consumed
	check(State.SchemaInnerIdx == Named.NumInnerSchemas);

	return true;
}

// Check if a persisted struct schema matches latest declared schema
static bool	MatchStruct(const FStructDeclaration& Decl, const FStructSchema& Schema, FInnerIds RuntimeIds, const IDeclarations& Declarations)
{
	bool bAllowSparse = (Decl.Occupancy == EMemberPresence::AllowSparse);

	if (!bAllowSparse)
	{
		return MatchDenseStruct(Decl, Schema, RuntimeIds, Declarations);
	}

	return MatchSparseStruct(Decl, Schema, RuntimeIds, Declarations);
}

////////////////////////////////////////////////////////////////////////////////////////////////

struct FNestedMemberType
{
	FMemberType			Type;
	uint32				NumInnerRanges = 0;
	const FMemberType*	InnerRangeTypes = nullptr;
};

// CreateSourceSchema/CreateTargetSchema/FastenStruct helper
struct FMemberTypeIterator
{
	const FMemberType*				TypeIt;
	const FMemberType*				TypeEnd;
	const FMemberType*				RangeIt;
	const FMemberType*				RangeEnd;

	FMemberTypeIterator(TConstArrayView<FMemberType> TypesWithoutSuper, TConstArrayView<FMemberType> RangeTypes)
	: TypeIt(TypesWithoutSuper.GetData())
	, TypeEnd(TypeIt + TypesWithoutSuper.Num())
	, RangeIt(RangeTypes.GetData())
	, RangeEnd(RangeIt + RangeTypes.Num())
	{}

	~FMemberTypeIterator()
	{
		check(TypeIt == TypeEnd);
		check(RangeIt == RangeEnd);
	}

	FNestedMemberType Grab()
	{
		check(TypeIt < TypeEnd);
		FMemberType Type = *TypeIt++;
		return Type.IsRange() ? GrabInnerRanges(Type) : FNestedMemberType{Type};
	}

	FNestedMemberType GrabInnerRanges(FMemberType Type)
	{
		const FMemberType* Out = RangeIt;
		while ((RangeIt++)->IsRange())
		{
			check(RangeIt <= RangeEnd);
		}
		return {Type, static_cast<uint32>(RangeIt - Out), Out};
	}
};

struct FMidMemberType
{
	FMidMemberType(FNestedMemberType In)
	: NumRanges(static_cast<uint8>(In.NumInnerRanges))
	, Innermost(In.NumInnerRanges ? In.InnerRangeTypes[In.NumInnerRanges - 1] : In.Type)
	{
		check(In.NumInnerRanges < MaxRangeNesting);
	}

	uint8							NumRanges;
	FMemberType						Innermost;
};

// CreateSourceSchema helper
struct FSchemaInnermostIdIterator
{
	const FSchemaId*				It;
	FInnerIds						RuntimeIds;
	TConstArrayView<uint16>			StructVersions;
	const TBitArray<>&				EnumFlagModes;

	FInnerId GrabStruct(uint16& OutVersion)
	{
		OutVersion = StructVersions[It->Idx];
		FSchemaId Id = *It++;
		return RuntimeIds[Id];
	}

	FInnerId GrabEnum(EEnumMode& OutMode)
	{
		OutMode = EnumFlagModes[It->Idx - StructVersions.Num()] ? EEnumMode::Flag : EEnumMode::Flat;
		FSchemaId Id = *It++;
		return RuntimeIds[Id];
	}
};

// CreateTargetSchema helper
struct FDeclaredInnermostIdIterator
{
	const FInnerId*					It;
	const IDeclarations&			Declarations;
	
	FInnerId						Grab()
	{
		return *It++;
	}

	FInnerId						GrabStruct(uint16& OutVersion)
	{
		OutVersion = Declarations.Get(It->AsStruct()).Version;
		return Grab();
	}

	FInnerId						GrabEnum(EEnumMode& OutMode)
	{
		OutMode = Declarations.Get(It->AsEnum()).Mode;
		return Grab();
	}
};

static FInnermostLeafType ArithmeticToInnermost(ELeafType Type, ELeafWidth Width)
{
	// todo: checkSlow for illegal type and width combinations
	static constexpr EInnermostKind SInts[4]	= {EInnermostKind::S8, EInnermostKind::S16, EInnermostKind::S32, EInnermostKind::S64};
	static constexpr EInnermostKind UInts[4]	= {EInnermostKind::U8, EInnermostKind::U16, EInnermostKind::U32, EInnermostKind::U64};
	static constexpr EInnermostKind Chars[4]	= {EInnermostKind::UTF8, EInnermostKind::UTF16, EInnermostKind::UTF32, EInnermostKind::UTF32};
	static constexpr EInnermostKind Floats[4]	= {EInnermostKind::F32, EInnermostKind::F32, EInnermostKind::F32, EInnermostKind::F64};

	switch (Type)
	{
	case ELeafType::Bool:		return { EInnermostKind::Bool };
	case ELeafType::IntS:		return { SInts[(uint8)Width] };
	case ELeafType::IntU:		return { UInts[(uint8)Width] };
	case ELeafType::Float:		return { Floats[(uint8)Width] };
	case ELeafType::Hex:		return { UInts[(uint8)Width] };
	case ELeafType::Unicode:	return { Chars[(uint8)Width] };
	default:					check(false); return {};
	}
}

// CreateSourceSchema/CreateTargetSchema helper
template <typename InnermostIterator>
FInnermostType GrabInnermost(InnermostIterator& InnermostIt, FMemberType In, FOptionalInnerId& OutId, uint16& OutVersion)
{
	if (In.IsStruct())
	{
		FStructType InStruct = In.AsStruct();
		checkSlow(!InStruct.IsSuper);
		if (InStruct.IsDynamic)
		{
			return InnermostDynamicStruct;
		}
		OutId = ToOptional(InnermostIt.GrabStruct(OutVersion));
		return InnermostStaticStruct;
	}

	FUnpackedLeafType Leaf = In.AsLeaf();
	if (Leaf.Type == ELeafType::Enum)
	{
		EEnumMode Mode;
		OutId = ToOptional(InnermostIt.GrabEnum(/* out */ Mode));
		return { .Enum = { EInnermostKind::Enum, Mode == EEnumMode::Flag } };
	}

	return { .Leaf = ArithmeticToInnermost(Leaf.Type, Leaf.Width) };
}

// CreateSourceSchema helper
struct FSourceLooseTypeIterator
{
	FSourceLooseTypeIterator(const FNamedSchemaView& Named, const FSourceSchemas& Schemas)
	: TypeIt(Named.Types, Named.RangeTypes)
	, InnerIdIt({Named.InnerSchemas, Schemas.RuntimeIds, Schemas.StructVersions, Schemas.EnumFlagModes})
	{}

	FMemberTypeIterator			TypeIt;
	FSchemaInnermostIdIterator	InnerIdIt;

	FLooseType					Grab()
	{
		FMidMemberType Mid = TypeIt.Grab();
		FLooseType Out = { .NumRanges = Mid.NumRanges };
		Out.InnermostType = GrabInnermost(/* in-out */ InnerIdIt, Mid.Innermost, Out.InnermostId, Out.InnermostVersion);
		return Out;
	}
};

// CreateTargetSchema/FastenStruct helper
struct FTargetLooseTypeIterator
{
	FTargetLooseTypeIterator(const FStructDeclaration& Struct, const IDeclarations& Types)
	: TypeIt(MakeArrayView(Struct.GetTypes(), Struct.NumMembers), 
			 MakeArrayView(Struct.GetInnerRangeTypes(), Struct.NumInnerRanges))
	, InnerIdIt({Struct.GetInnerIds(), Types})
	{}

	FMemberTypeIterator				TypeIt;
	FDeclaredInnermostIdIterator	InnerIdIt;

	FLooseType						GrabLoose()
	{
		FMidMemberType Mid = TypeIt.Grab();
		FLooseType Out = { .NumRanges = Mid.NumRanges };
		Out.InnermostType = GrabInnermost(/* in-out */ InnerIdIt, Mid.Innermost, Out.InnermostId, Out.InnermostVersion);
		return Out;
	}

	FDeepMemberType					GrabMember()
	{
		FNestedMemberType Mid = TypeIt.Grab();
		FMemberType InnerRangeType = Mid.InnerRangeTypes ? Mid.InnerRangeTypes[0] : Mid.Type;
		FMemberType InnermostType = Mid.NumInnerRanges ? Mid.InnerRangeTypes[Mid.NumInnerRanges - 1] : Mid.Type;
		FOptionalInnerId InnermostId = IsStructOrEnum(InnermostType) ? ToOptional(InnerIdIt.Grab()) : NoId;
		return { Mid.Type, InnerRangeType, static_cast<uint16>(Mid.NumInnerRanges), InnermostId, Mid.InnerRangeTypes };
	}
};

static FLooseType IndexUnknownType(FLiteralIndexerBase& Ids)
{
	FStructId UnknownType = Ids.IndexStruct(FType(NoId, FTypenameId(Ids.IndexTypenameLiteral("__unknown_type__"))));
	return { .OptionalParameter = 1, .InnermostType = InnermostStaticStruct, .InnermostVersion = 0xBAAD, .InnermostId = FInnerId(UnknownType) };
}


// FBatchUpgrader::Upgrade helper
struct FBatchRun
{
	FBatchRun(const FHistory& Upgrades, FScratchAllocator& InScratch, TConstArrayView<FInnerId> InnerIds)
	: RuntimeIds{{InnerIds}}
	, History(Upgrades)
	, Scratch(InScratch)
	, UnknownType(IndexUnknownType(History.Ids))
	, Debug(Upgrades.Ids, History.LooseIds)
	{
		TlsDebug = &Debug;
	}
	~FBatchRun()
	{
		TlsDebug = nullptr;
	}

	FInnerIds						RuntimeIds;
	FTransformations				Transformations;
	const FHistory&					History;
	FScratchAllocator&				Scratch;
	FSchemaBatchId					SourceBatch;
	FLooseType						UnknownType;
	FDebugPrinter					Debug;

	void							CreateTransformations(const TBitArray<>& MatchingSchemas, const FSchemaBatch& Batch);
	FUpgradedInstance				UpgradeOrRebuild(FStructView Source);
	FUpgradedInstance				UpgradeStruct(FStructView Source, FDeclId Id, const FLooseSchema& SourceSchema) const;
	FBuiltStruct*					RebuildStruct(FStructView Source, FDeclId Id) const;
	void							RebuildMembers(FMemberBuilder& Out, FStructView Source, FDeclId Id) const;
	FTypedValue						RebuildValue(FMemberReader& It) const;
	FTypedValue						RebuildValue(FLeafView Leaf) const;
	FTypedValue						RebuildValue(FMemberType Type, FRangeView Range) const;
	FTypedValue						RebuildValue(FStructView Struct) const;
	FBuiltRange*					RebuildRange(FRangeView Range) const;
	FBuiltRange*					RebuildLeaves(FLeafRangeView Leaves) const;
	FBuiltRange*					RebuildRanges(FNestedRangeView Ranges) const;
	FBuiltRange*					RebuildStructs(FStructRangeView Structs) const;
	FBuiltRange*					RebuildStructs(FStructRangeView Structs, FDeclId Id) const;
	FBuiltStruct*					FastenStruct(FLooseStruct Loose) const;
	void							FastenMembers(FMemberBuilder& Out, FStructMember Struct) const;
	void							FastenMembers(FMemberBuilder& Out, TConstArrayView<FLooseMember> Members, const FParameterIndexer& Names, const FStructDeclaration& Declaration) const;
	FBuiltValue						FastenMember(FLooseMember Member, FMemberType Declared) const;
	uint64							FastenEnum(FEnumMember Enum) const;
	FBuiltStruct*					FastenStruct(FStructMember Struct) const;
	FBuiltRange*					FastenRange(FRangeMember Range, FMemberType Declared) const;
	FBuiltRange*					FastenRange(FLooseType Type, FLooseMetadata Meta, FRangeData Data, FMemberType Declared) const;
	FBuiltRange*					FastenRanges(FLooseType Type, FLooseMetadata Meta, TConstArrayView64<FLooseNestedRange> Ranges, FMemberType Declared) const;
	FBuiltRange*					FastenStructs(FDeclId Id, FLooseMetadata Meta, FStructRange Structs) const;
	FBuiltRange*					FastenEnums(FEnumId Id, FLooseMetadata Meta, FRangeData Data, ELeafWidth Width) const;
	FBuiltRange*					FastenArithmetics(EInnermostKind Kind, uint64 Num, const void* Data) const;
	FBuiltRange*					FastenLeaves(uint64 Num, FMemoryView Data) const;
};

static FLooseSchema* CreateSchema(FScratchAllocator& Scratch, uint16 Version, uint16 NumMembers)
{
	const uint32 Size = offsetof(FLooseSchema, Members) + NumMembers * sizeof(FLooseParameter);
	FLooseSchema Header = {.Version = Version, .NumMembers = NumMembers};
	return new (Scratch.Allocate(Size, alignof(FLooseSchema))) FLooseSchema(Header);
}

static FLooseSchema* CreateSourceSchema(const FStructSchema& Schema, const FSourceSchemas& Schemas, FParameterIndexer& ParamIds, FScratchAllocator& Scratch)
{
	FLooseSchema* Out = CreateSchema(Scratch, Schema.Version, Schema.NumMembers);
	TArrayView<FLooseParameter> Params(Out->Members, Schema.NumMembers);
	if (UsesSuper(Schema.Inheritance))
	{
		// Typed as the declared super, whichever ancestor was saved
		Params[0] = { ParamIds.IndexSuper(), MakeLooseType(Schemas, Schema.GetSuper().Get()) };
		Params.RightChopInline(1);
	}

	const FNamedSchemaView Named = MakeNamedSchemaView(Schema);
	check(Named.Names.Num() == Params.Num());
	const FMemberId* NameIt = Named.Names.GetData();
	FSourceLooseTypeIterator TypeIt(Named, Schemas);
	for (FLooseParameter& Param : Params)
	{
		Param.Name = ParamIds.Index(*NameIt++);
		Param.Type = TypeIt.Grab();
	}
	return Out;
}

static FLooseSchema* CreateTargetSchema(const FStructDeclaration& Struct, const IDeclarations& Types, FParameterIndexer& ParamIds)
{
	// A declaration keeps its super out of band, the loose schema has it as its first member
	uint16 Num = IntCastChecked<uint16>(Struct.NumMembers + (Struct.Super ? 1 : 0));
	const uint32 Size = offsetof(FLooseSchema, Members) + Num * sizeof(FLooseParameter);
	FLooseSchema Header = {.Version = Struct.Version, .NumMembers = Num};
	FLooseSchema* Out = new (FMemory::Malloc(Size, alignof(FLooseSchema))) FLooseSchema(Header);

	TArrayView<FLooseParameter> Parameters(Out->Members, Num);
	if (FOptionalDeclId Super = Struct.Super)
	{
		uint16 SuperVersion = Types.Get(Super.Get()).Version;
		Parameters[0].Name = ParamIds.IndexSuper();
		Parameters[0].Type = FLooseType{ 0, 0, 0, InnermostStaticStruct, SuperVersion, ToOptionalInner(Super) };
		Parameters.RightChopInline(1);
	}

	const FMemberId* NameIt = Struct.GetMemberOrder().GetData();
	FTargetLooseTypeIterator TypeIt(Struct, Types);
	for (FLooseParameter& Parameter : Parameters)
	{
		Parameter.Name = ParamIds.Index(*NameIt++);
		Parameter.Type = TypeIt.GrabLoose();
	}

	return Out;
}

static TArray<uint16> ExtractVersions(TSchemaRange<const FStructSchema> Schemas)
{
	TArray<uint16> Out;
	Out.Reserve(Schemas.Num());
	for (const FStructSchema& Schema : Schemas)
	{
		Out.Add(Schema.Version);
	}
	return Out;
}

static TBitArray<> ExtractFlagModes(TSchemaRange<const FEnumSchema> Schemas)
{
	TBitArray<> Out;
	Out.Reserve(Schemas.Num());
	for (const FEnumSchema& Schema : Schemas)
	{
		Out.Add(Schema.FlagMode);
	}
	return Out;
}

static void AddInputSchemas(TBitArray<>& OutEnums, TBitArray<>& OutStructs, const FTransformations& Xforms, const FVersionUpgrades& Version)
{
	for (FMemberMatch Match : ViewMatches(Version))
	{
		if (FOptionalInnerId Id = Match.Type.InnermostId)
		{
			if (Match.Type.InnermostIsEnum())
			{
				FSetElementId Idx = Xforms.EnumLookup.FindId(Id.Get().AsEnum());
				if (Idx.IsValidId() && Idx.AsInteger() < OutEnums.Num())
				{
					OutEnums[Idx.AsInteger()] = true;
				}
			}
			else if (Match.What == EMatch::Decomp)
			{
				check(Match.Type.InnermostIsStruct());
				FSetElementId Idx = Xforms.StructLookup.FindId(Id.Get().AsStructDeclId());
				if (Idx.IsValidId() && Idx.AsInteger() < OutStructs.Num())
				{
					OutStructs[Idx.AsInteger()] = true;
				}

				// Outer ops might also extract from or inject into members of the member
				AddInputSchemas(/* out */ OutEnums, /* out */ OutStructs, Xforms, *Version.GetDecompositions()[Match.Dest.Decomp].Struct);
			}
		}
	}
}

// Add the structs that ops take, decompose and emit and the enums that they emit
static void AddNamedIds(TCompactSet<FDeclId>& OutStructs, TCompactSet<FEnumId>& OutEnums, const FVersionUpgrades& Version)
{
	const FOutParameter* Outputs = Version.GetOutputs();
	for (FOp Op : MakeArrayView(Version.GetOps(), Version.NumOps))
	{
		for (FOutParameter Output : MakeArrayView(Outputs + Op.Outputs.Idx, Op.Outputs.Num))
		{
			if (Output.Type.InnermostId)
			{
				FInnerId Inner = Output.Type.InnermostId.Get();
				if (Output.Type.InnermostIsStruct())
				{
					OutStructs.Emplace(Inner.AsStruct());
				}
				else
				{
					check(Output.Type.InnermostIsEnum());
					OutEnums.Add(Inner.AsEnum());
				}
			}
		}
	}

	for (FMemberMatch Match : ViewMatches(Version))
	{
		if (Match.Type.InnermostIsStruct() && Match.Type.InnermostId)
		{
			OutStructs.Emplace(Match.Type.InnermostId.Get().AsStruct());
		}

		// Decomposed members run their own ops
		if (Match.What == EMatch::Decomp && Match.Type.InnermostIsStruct())
		{
			AddNamedIds(/* out */ OutStructs, /* out */ OutEnums, *Version.GetDecompositions()[Match.Dest.Decomp].Struct);
		}
	}
}

static bool LoosenerRequired(const FFlatEnumLoosener& Loosener)
{
	for (TPair<uint64, FEnumeratorId> Pair : Loosener.ConstantNames)
	{
		if (Pair.Key != Pair.Value.Idx)
		{
			return true;
		}
	}
	return false;
}

static bool LoosenerRequired(const FFlagEnumLoosener& Loosener, uint32 Num)
{
	for (uint32 Idx = 0; Idx < Num; ++Idx)
	{
		if (Loosener.FlagNames[Idx].Idx != Idx)
		{
			return true;
		}
	}
	return false;
}

template<typename T>
static FEnumLoosener CreateFlatLoosener(const FEnumSchema& Schema, bool bNeeded, FEnumeratorIndexer& Ids, FScratchAllocator& Scratch)
{
	FFlatEnumLoosener Out;
	Out.ConstantNames.Reserve(Schema.Num);
	const FNameId* Names = Schema.Footer;
	if (const T* Constants = Schema.ExplicitConstants ? GetConstants<T>(Schema).GetData() : nullptr)
	{
		for (uint32 Idx = 0, Num = Schema.Num; Idx < Num; ++Idx)
		{
			Out.ConstantNames.Emplace(Constants[Idx], Ids.Index(Names[Idx]));
		}
	}
	else
	{
		for (uint32 Idx = 0, Num = Schema.Num; Idx < Num; ++Idx)
		{
			Out.ConstantNames.Emplace(Idx, Ids.Index(Names[Idx]));
		}
	}

	return LoosenerRequired(Out) ? FEnumLoosener(bNeeded, new (Scratch) FFlatEnumLoosener(MoveTemp(Out))) : FEnumLoosener();
}

template<typename T>
static FEnumLoosener CreateFlagLoosener(const FEnumSchema& Schema, bool bNeeded, FEnumeratorIndexer& Ids, FScratchAllocator& Scratch)
{
	FFlagEnumLoosener Out = {};
	if (const T* Constants = Schema.ExplicitConstants ? GetConstants<T>(Schema).GetData() : nullptr)
	{
		for (uint32 Idx = 0, Num = Schema.Num; Idx < Num; ++Idx)
		{
			check(FMath::CountBits64(Constants[Idx]) == 1);
			uint64 BitIdx = FMath::FloorLog2NonZero_64(Constants[Idx]);
			Out.FlagNames[static_cast<int32>(BitIdx)] = Ids.Index(Schema.Footer[Idx]);
		}
	}
	else
	{
		for (uint32 Idx = 0, Num = Schema.Num; Idx < Num; ++Idx)
		{
			Out.FlagNames[Idx] = Ids.Index(Schema.Footer[Idx]);
		}
	}

	return LoosenerRequired(Out, Schema.Num) ? FEnumLoosener(bNeeded, *new (Scratch) FFlagEnumLoosener(Out)) : FEnumLoosener();
}

static FEnumLoosener CreateEnumLoosener(const FEnumSchema& Schema, bool bNeeded, FEnumeratorIndexer& Ids, FScratchAllocator& Scratch)
{
	switch (Schema.Width)
	{
		case ELeafWidth::B8:	return Schema.FlagMode	? CreateFlagLoosener<uint8 >(Schema, bNeeded, Ids, Scratch)
														: CreateFlatLoosener<uint8 >(Schema, bNeeded, Ids, Scratch);
		case ELeafWidth::B16:	return Schema.FlagMode	? CreateFlagLoosener<uint16>(Schema, bNeeded, Ids, Scratch)
														: CreateFlatLoosener<uint16>(Schema, bNeeded, Ids, Scratch);
		case ELeafWidth::B32:	return Schema.FlagMode	? CreateFlagLoosener<uint32>(Schema, bNeeded, Ids, Scratch)
														: CreateFlatLoosener<uint32>(Schema, bNeeded, Ids, Scratch);
		case ELeafWidth::B64:	return Schema.FlagMode	? CreateFlagLoosener<uint64>(Schema, bNeeded, Ids, Scratch)
														: CreateFlatLoosener<uint64>(Schema, bNeeded, Ids, Scratch);
		default:				check(false); return FEnumLoosener();
	}
}

// Contiguous constants will match contiguous declaration order of FEnumeratorId indices
static bool RequiresFastening(TConstArrayView<FEnumerator> Enumerators, EEnumMode Mode)
{
	if (Mode == EEnumMode::Flat)
	{
		for (int32 Idx = 0; Idx < Enumerators.Num(); ++Idx)
		{
			if (Enumerators[Idx].Constant != uint32(Idx))
			{
				return true;
			}
		}
	}
	else
	{
		for (int32 Idx = 0; Idx < Enumerators.Num(); ++Idx)
		{
			if (Enumerators[Idx].Constant != (uint64(1) << Idx))
			{
				return true;
			}
		}
	}

	return false;
}

static FEnumFastener CreateEnumFastener(const FEnumDeclaration* Decl, FScratchAllocator& Scratch)
{
	return { Decl && RequiresFastening(Decl->GetEnumerators(), Decl->Mode) ? Decl : nullptr };
}

static const FLooseSchema& ObtainSourceSchema(FBatchContext& Ctx, FDeclId Id, FStructSchemaId SchemaId)
{
	const FTransformation& Xform = Ctx.Transformations[Id];
	const FLooseSchema*& Cache = Xform.SourceSchema;
	if (!Cache)
	{
		const FSourceSchemas& Schemas = Ctx.Transformations.Schemas;
		const FStructSchema& Schema = GetStructSchemas(*Schemas.Batch)[SchemaId.Idx];
		Cache = CreateSourceSchema(Schema, Schemas, Ctx.LooseIds.Get(Id), Ctx.Scratch);
	}

	return *Cache;
}

void FBatchRun::CreateTransformations(const TBitArray<>& MatchingSchemas, const FSchemaBatch& Batch)
{
	FLooseIndexers& LooseIds = History.LooseIds;
	const IDeclarations& Declarations = History.Latest;
	const TMap<FDeclId, FStructUpgradesPtr>& CompiledUpgrades = History.CompiledUpgrades;
	const TSchemaRange<const FStructSchema> StructSchemas = GetStructSchemas(Batch);
	const TSchemaRange<const FEnumSchema> EnumSchemas = GetEnumSchemas(Batch);
	Transformations.Schemas = { uint32(StructSchemas.Num()), &Batch, RuntimeIds, ExtractVersions(StructSchemas),  ExtractFlagModes(EnumSchemas) }; 

	TArray<FTransformation>& StructXforms = Transformations.Structs;
	TCompactSet<FDeclId>& StructLookup = Transformations.StructLookup;
	TArray<FEnumTransformation>& EnumXforms = Transformations.Enums;
	TCompactSet<FEnumId>& EnumLookup = Transformations.EnumLookup;
	StructXforms.SetNum(StructSchemas.Num());
	Transformations.UnmatchedStructs.Init(false, StructSchemas.Num());
	StructLookup.Reserve(StructSchemas.Num());
	EnumXforms.SetNum(EnumSchemas.Num());
	EnumLookup.Reserve(EnumSchemas.Num());
	
	// Create initial struct transforms
	for (uint32 Idx = 0; int32(Idx) < StructSchemas.Num(); ++Idx)
	{
		FDeclId Id = RuntimeIds[FStructSchemaId{Idx}];
		FTransformation& Xform = StructXforms[Idx];
		// Also needed if the saved schema matches, ops can emit earlier versions of the struct
		const FStructUpgradesPtr* Upgrades = CompiledUpgrades.Find(Id);
		Xform.Upgrades = Upgrades ? Upgrades->Get() : nullptr;
		if (!MatchingSchemas[Idx])
		{
			FParameterIndexer& Ids = LooseIds.Get(Id);
			Transformations.UnmatchedStructs[Idx] = true;
			Xform.SourceSchema = CreateSourceSchema(StructSchemas[Idx], Transformations.Schemas, Ids, Scratch);
		}

		// Ensure lookup add order follow source schema id index
		StructLookup.Add(Id);
	}
	checkf(StructLookup.Num() == StructSchemas.Num(), TEXT("Batch has several schemas of the same struct"));

	// Create initial enum transforms
	for (uint32 Idx = StructSchemas.Num(); const FEnumSchema& Schema : EnumSchemas)
	{
		FEnumId Id = RuntimeIds[FEnumSchemaId{Idx}];
		FEnumTransformation& Xform = EnumXforms[EnumLookup.Num()];
		Xform.bMatched = MatchingSchemas[Idx];
		if (!Xform.bMatched)
		{
			FEnumeratorIndexer& Ids = LooseIds.Get(Id);
			Xform.Source = CreateEnumLoosener(Schema, /* bNeeded */ true, Ids, Scratch);
			Xform.Loose = CreateEnumFastener(Declarations.Find(Id), Scratch);
		}
	
		// Ensure lookup add order follow source schema id index
		EnumLookup.Add(Id);
		++Idx;
	}
	
	// Find renames and the types that upgrade ops name, which might not be part of the schema batch
	TCompactSet<FDeclId> Named;
	TBitArray<> EnumInputSchemas(false, EnumSchemas.Num());
	TBitArray<> StructDecompSchemas(false, StructSchemas.Num());
	TArrayView<FTransformation> Unscanned = StructXforms;
	while (Unscanned.Num() > 0)
	{
		for (const FTransformation& Xform : Unscanned)
		{
			if (const FStructUpgrades* Upgrades = Xform.Upgrades)
			{
				for (const FVersionUpgrades* Version : ViewVersions(*Upgrades))
				{
					AddInputSchemas(/* out */ EnumInputSchemas, /* out */ StructDecompSchemas, Transformations, *Version);
					AddNamedIds(/* out */ Named, /* out */ EnumLookup, *Version);
				}

				if (Upgrades->RenamedTo)
				{
					const FDeclId RenamedTo = Upgrades->RenamedTo.Get();
					Named.Add(RenamedTo);
					const int32 FinalIdx = StructLookup.Add(RenamedTo).AsInteger();
					if (FinalIdx < StructSchemas.Num())
					{
						// Fine if ops emit the old struct, which is then renamed into a struct of the batch
						const FSetElementId Idx = FSetElementId::FromInteger(static_cast<int32>(&Xform - StructXforms.GetData()));
						const bool bSaved = Idx.AsInteger() < StructSchemas.Num();
						checkf(!bSaved, TEXT("Batch contains both '%s' and '%s' that it was renamed to. All structs in a batch must be saved with the same declarations."),
							*Debug.Print(StructLookup.Get(Idx)), *Debug.Print(RenamedTo));
					}
				}
			}
		}

		// Add an FTransformation for the named structs that lack one, with or without upgrades, so operator[](FDeclId) can return a reference
		StructLookup.Append(Named);
		int32 Idx = StructXforms.Num();
		StructXforms.SetNum(StructLookup.Num());
		Unscanned = MakeArrayView(StructXforms).RightChop(Idx);
		for (FTransformation& Xform : Unscanned)
		{
			FDeclId Id = StructLookup.Get(FSetElementId::FromInteger(Idx));			
			const FStructUpgradesPtr* Upgrades = CompiledUpgrades.Find(Id);
			Xform.Upgrades = Upgrades ? Upgrades->Get() : nullptr;
			++Idx;
		}
	}

	Transformations.DeclaredVersions.SetNum(StructXforms.Num());
	for (int32 Idx = 0; Idx < StructXforms.Num(); ++Idx)
	{
		if (const FStructDeclaration* Declared = Declarations.Find(StructLookup.Get(FSetElementId::FromInteger(Idx))))
		{
			Transformations.DeclaredVersions[Idx] = Declared->Version;
		}
	}

	// Create source schemas for decomposed structs that are up to date
	for (int32 Idx = StructDecompSchemas.FindFrom(true, 0); Idx != INDEX_NONE; Idx = StructDecompSchemas.FindFrom(true, Idx + 1))
	{
		FDeclId Id = StructLookup.Get(FSetElementId::FromInteger(Idx));	
		FTransformation& Xform = Transformations.Structs[Idx];
		// A saved struct can lack members that are declared, e.g. members that had their default value.
		Xform.SourceSchema = Xform.SourceSchema	? Xform.SourceSchema
												: CreateSourceSchema(StructSchemas[Idx], Transformations.Schemas, LooseIds.Get(Id), Scratch);
	}

	// Create source looseners for all input enums
	TBitArray<> MissingLooseners;
	MissingLooseners.AddRange(MatchingSchemas, EnumSchemas.Num(), StructSchemas.Num());
	MissingLooseners.CombineWithBitwiseAND(EnumInputSchemas, EBitwiseOperatorFlags::MinSize);
	for (TConstSetBitIterator<> It(MissingLooseners); It; ++It)
	{
		int32 Idx = It.GetIndex();
		FEnumId Id = EnumLookup.Get(FSetElementId::FromInteger(Idx));
		FEnumTransformation& Xform = EnumXforms[Idx];
		check(!Xform.Source.Exists());
		Xform.Source = CreateEnumLoosener(EnumSchemas[Idx], /* bNeeded */ false, LooseIds.Get(Id), Scratch);
		// Create fastener too, only needed for output enums
		Xform.Loose = CreateEnumFastener(Declarations.Find(Id), Scratch);
	}

	// Create fasteners for enum outputs that lack schema in the batch
	EnumXforms.SetNum(EnumLookup.Num());
	TArrayView<FEnumTransformation> OutputEnumXforms = MakeArrayView(EnumXforms).RightChop(EnumSchemas.Num());
	for (int32 Idx = EnumSchemas.Num(); FEnumTransformation& Xform : OutputEnumXforms)
	{
		FEnumId Id = EnumLookup.Get(FSetElementId::FromInteger(Idx));
		FEnumeratorIndexer& Ids = LooseIds.Get(Id);
		Xform.Loose = CreateEnumFastener(Declarations.Find(Id), Scratch);
		++Idx;
		// todo: cache fasteners in History.LatestSchemas?
	}
}

// @param In isn't mismatched
static FLooseStruct ReorderAsDeclaration(FLooseStruct In, const FLooseSchema& Declared, EMismatch& OutMismatch, FScratchAllocator& Scratch, FDebugPrinter Debug)
{
	// opt: check if In members have consecutive names, if so type-check and return In
	//		could also compact and only return IsSet members and reuse the existing In allocation

	FLooseMember* OutIt = static_cast<FLooseMember*>(Scratch.AllocateZeroed(Declared.NumMembers * sizeof(FLooseMember), alignof(FLooseMember)));
	for (FLooseParameter Param : Declared.GetMembers())
	{
		new (OutIt++) FLooseMember(MakeMember(Param));
	}

	TArray<FLooseMember> Mismatches;
	TArrayView<FLooseMember> Out(OutIt - Declared.NumMembers, Declared.NumMembers);
	for (FLooseMember Src : MakeArrayView(In.Members, In.Num))
	{
		if (Src)
		{
			FParameterId Name = Src.GetName();
			FLooseMember* Dst = Name.Idx < Out.Num() ? &Out[Name.Idx] : nullptr;
			if (Dst && Src.GetType().Compare(Dst->GetType()) && !*Dst)
			{
				Dst->SetTypechecked(Src.GetValue());
			}
			else
			{
				Src.EditTypechecked().SetFirstMismatch(Dst ? (*Dst ? EMismatch::Duplicate : EMismatch::Type): EMismatch::Surplus);
				Mismatches.Add(Src);
			}
		}
	}

	if (Mismatches.Num())
	{
		// Report first mismatch type
		OutMismatch = Mismatches[0].GetValue().Meta.Mismatch;
		check(OutMismatch != EMismatch::No);

		int32 NumAll = Declared.NumMembers + Mismatches.Num();
		FLooseMember* All = static_cast<FLooseMember*>(Scratch.AllocateZeroed(NumAll * sizeof(FLooseMember), alignof(FLooseMember)));
		MemcpyView(All, Out);
		MemcpyView(All + Declared.NumMembers, Mismatches);
		Out = MakeArrayView(All, NumAll);
	}

	return { In.Id, In.Version, IntCastChecked<uint16>(Out.Num()), Out.GetData() };
}

static bool FlagMissingItems(const IDeclarations& Declarations, const FStructDeclaration* Declared, FRangeData Range, uint64 Num, uint8 Depth)
{
	bool bOut = false;
	if (Depth > 1)
	{
		for (FLooseNestedRange& Inner : MakeArrayView64(Range.Ranges, Num))
		{
			bOut |= FlagMissingItems(Declarations, Declared, Inner.Data, Inner.Num, Depth - 1);
		}
	}
	else
	{
		for (FLooseValue& Item : MakeArrayView64(Range.Structs.Loose, Num))
		{
			if (!Item.Meta.IsSet)
			{
				// A range can't have a struct that isn't there, e.g. an op put an absent optional struct into the range it made
				Item.SetFirstMismatch(EMismatch::Missing);
				bOut = true;
			}
			else if (!Item.Meta.InnermostSchema && FlagMissing(Declarations, Declared, MakeArrayView(Item.Data.Struct.Loose, IntCastChecked<int32>(Item.Meta.Num))))
			{
				Item.SetFirstMismatch(EMismatch::Inners);
				bOut = true;
			}
		}
	}
	return bOut;
}

// Flag the members that an upgraded struct, or a loose struct inside it, lacks although its declaration requires all members.
// Saved structs have them all, but ops might not produce one, and the builder can't fasten such a struct.
static bool FlagMissing(const IDeclarations& Declarations, const FStructDeclaration* Declared, TArrayView<FLooseMember> Members)
{
	const bool bRequireAll = Declared && Declared->Occupancy == EMemberPresence::RequireAll;
	bool bOut = false;
	for (FLooseMember& Member : Members)
	{
		const FLooseType Type = Member.GetType();
		FLooseValue& Value = Member.EditTypechecked();
		if (!Value.Meta.IsSet)
		{
			if (bRequireAll) // Also when an earlier visit flagged it, structs can share members
			{
				Value.SetFirstMismatch(EMismatch::Missing);
				bOut = true;
			}
		}
		else if (Type.InnermostType == InnermostStaticStruct && Type.InnermostId && !Value.Meta.InnermostSchema)
		{
			const FStructDeclaration* Inner = Declarations.Find(Type.InnermostId.Get().AsStructDeclId());
			if (Type.IsRange()	? FlagMissingItems(Declarations, Inner, Value.Data.Range, Value.Meta.Num, Type.NumRanges)
								: FlagMissing(Declarations, Inner, MakeArrayView(Value.Data.Struct.Loose, IntCastChecked<int32>(Value.Meta.Num))))
			{
				Value.SetFirstMismatch(EMismatch::Inners);
				bOut = true;
			}
		}
	}
	return bOut;
}

FUpgradedInstance FBatchRun::UpgradeStruct(FStructView Source, FDeclId Id, const FLooseSchema& SourceSchema) const
{
	FBatchContext Ctx = { Transformations, History.LatestSchemas, History.Latest, Scratch, History.Ids, History.LooseIds, UnknownType, Source.Schema.Batch, {Scratch}, FContext(Scratch), Debug };
	FStepOrMismatch Step = FindStep(Transformations, Id, SourceSchema.Version);
	if (Step.HasError())
	{
		// Too old, too new or unknown, return the saved members as they are
		const FLooseValue Saved = LoosenStruct(SourceSchema, Source, ViewLooseners(Ctx), Scratch);
		return { Id, MakeArrayView(Saved.Data.Struct.Loose, IntCastChecked<int32>(Saved.Meta.Num)), nullptr, Step.GetError() };
	}

	EMismatch Mismatch = EMismatch::No;
	FLooseStruct Upgraded = FInstanceUpgrader(Ctx, Step.GetValue(), {Id, SourceSchema.Version}).Upgrade(Source, SourceSchema, /* out */ Mismatch);
	while (Mismatch == EMismatch::No && !Step.GetValue().bFinal)
	{
		Step = FindStep(Transformations, Upgraded.Id, Upgraded.Version);
		if (Step.HasError())
		{
			Mismatch = Step.GetError();
			break;
		}
		Upgraded = FInstanceUpgrader(Ctx, Step.GetValue(), {Upgraded.Id, Upgraded.Version}).Upgrade(Upgraded, /* out */ Mismatch);
	}

	if (Mismatch == EMismatch::No && FlagMissing(History.Latest, History.Latest.Find(Upgraded.Id), MakeArrayView(Upgraded.Members, Upgraded.Num)))
	{
		Mismatch = EMismatch::Inners;
	}

	const FBuiltStruct* Fixed = Mismatch == EMismatch::No ? FastenStruct(Upgraded) : nullptr;
	return { Upgraded.Id, MakeArrayView(Upgraded.Members, Upgraded.Num), Fixed, Mismatch };
}

FUpgradedInstance FBatchRun::UpgradeOrRebuild(FStructView Source)
{
	SourceBatch = Source.Schema.Batch;
	FDeclId Id = RuntimeIds[Source.Schema.Id];
	const FTransformation& Xform = Transformations[Source.Schema.Id];
	return Transformations.UnmatchedStructs[Source.Schema.Id.Idx] ? UpgradeStruct(Source, Id, *Xform.SourceSchema) : FUpgradedInstance{ Id, {}, RebuildStruct(Source, Id) };
}

static bool CompareLeaf(ELeafType Expected, EInnermostKind Actual)
{
	switch (Actual)
	{
		case EInnermostKind::Enum:		return Expected == ELeafType::Enum;
		case EInnermostKind::Bool:		return Expected == ELeafType::Bool;
		case EInnermostKind::S8:		return Expected == ELeafType::IntS;
		case EInnermostKind::S16:		return Expected == ELeafType::IntS;
		case EInnermostKind::S32:		return Expected == ELeafType::IntS;
		case EInnermostKind::S64:		return Expected == ELeafType::IntS;
		case EInnermostKind::U8:		return Expected == ELeafType::IntU;
		case EInnermostKind::U16:		return Expected == ELeafType::IntU;
		case EInnermostKind::U32:		return Expected == ELeafType::IntU;
		case EInnermostKind::U64:		return Expected == ELeafType::IntU;
		case EInnermostKind::F32:		return Expected == ELeafType::Float;
		case EInnermostKind::F64:		return Expected == ELeafType::Float;
		case EInnermostKind::UTF8:		return Expected == ELeafType::Unicode;
		case EInnermostKind::UTF16:		return Expected == ELeafType::Unicode;
		case EInnermostKind::UTF32:		return Expected == ELeafType::Unicode;	
		default:						return false;
	}	
}

static bool CompareInnermost(FMemberType Expected, EInnermostKind Actual)
{
	return Expected.IsStruct() ? Actual == EInnermostKind::Struct : CompareLeaf(Expected.AsLeaf().Type, Actual);
}

static void CheckSchema(FDeepMemberType Expected, FLooseType Actual)
{
	check(Expected.InnermostId == Actual.InnermostId);
	check(Expected.NumInnerRanges == Actual.NumRanges);
	check(CompareInnermost(Expected.GetInnermostType(), Actual.InnermostType.Kind));
}

FBuiltStruct* FBatchRun::FastenStruct(FLooseStruct Struct) const
{
	const FParameterIndexer& Names = History.LooseIds.Get(Struct.Id);
	const FStructDeclaration& Declaration = History.Latest.Get(Struct.Id);

	FMemberBuilder Out;
	FastenMembers(Out, MakeArrayView(Struct.Members, Struct.Num), Names, Declaration);
	return Out.BuildAndReset(Scratch, Declaration, Debug); 
}

void FBatchRun::FastenMembers(FMemberBuilder& Out, TConstArrayView<FLooseMember> Members, const FParameterIndexer& Names, const FStructDeclaration& Declaration) const
{
	// Fasten super, which is the first member in declared order
	if (FOptionalDeclId SuperId = Declaration.Super)
	{
		FLooseMember Super = Members[0];
		Members.RightChopInline(1);

		check(Super.GetType().InnermostType == InnermostStaticStruct);
		check(ToOptionalDeclId(Super.GetType().InnermostId) == SuperId);
		check(Names.Resolve(Super.GetName()) == NoId);
		if (Super)
		{
			FastenMembers(Out, AsStruct(Super));
			Out.BuildSuperStruct(Scratch, History.Latest.Get(SuperId.Get()), Debug);
		}
	}
	check(Members.Num() == Declaration.NumMembers);

	// Fasten named members
	FTargetLooseTypeIterator DeclIt(Declaration, History.Latest);
	for (FLooseMember Member : Members)
	{
		FDeepMemberType Declared = DeclIt.GrabMember();
		if (Member)
		{
			CheckSchema(Declared, Member.GetType());
			FBuiltValue Value = FastenMember(Member, Declared.GetInnermostType());
			FMemberId Name = Names.Resolve(Member.GetName()).Get();
			Out.Add(Name, {Declared, Value});
		}
		else if (!Member.GetType().CompareAll(UnknownType))
		{
			CheckSchema(Declared, Member.GetType());
		}
	}
}

FBuiltValue FBatchRun::FastenMember(FLooseMember Member, FMemberType Declared) const
{
	FLooseType Type = Member.GetType();
	if (Type.IsRange())
	{
		return { .Range = FastenRange(AsRange(Member), Declared) };
	}
	else if (Type.IsStruct())
	{
		return { .Struct = FastenStruct(AsStruct(Member)) };
	}
	else if (Type.IsEnum())
	{
		return { .Leaf = FastenEnum(AsEnum(Member)) };
	}
	else
	{
		return { .Leaf = Member.GetValue().Data.Arithmetic };
	}
}

void FBatchRun::FastenMembers(FMemberBuilder& Out, FStructMember Struct) const
{
	check(Struct.Mismatch == EMismatch::No);

	if (Struct.State == ELooseState::Source)
	{
		RebuildMembers(Out, AsSource(Struct, SourceBatch), Struct.Id);
		return;
	}
	
	FLooseStruct Loose = { .Id = Struct.Id, .Version = Struct.Version, .Num = IntCastChecked<uint16>(Struct.Num), .Members = Struct.Data.Loose };
	if (Struct.State == ELooseState::Loose)
	{
		const FLooseSchema* Declared = History.LatestSchemas.Obtain(Struct.Id, History.Latest, History.LooseIds.Get(Struct.Id));
		check(Declared);
		Loose = ReorderAsDeclaration(Loose, *Declared, /* out */ Struct.Mismatch, Scratch, Debug);
		check(Struct.Mismatch == EMismatch::No);
	}
		
	FastenMembers(Out, MakeArrayView(Loose.Members, Loose.Num), History.LooseIds.Get(Struct.Id), History.Latest.Get(Struct.Id));
}

FBuiltStruct* FBatchRun::FastenStruct(FStructMember Struct) const
{
	FMemberBuilder Out;
	FastenMembers(Out, Struct);
	return Out.BuildAndReset(Scratch, History.Latest.Get(Struct.Id), Debug);
}

uint64 FBatchRun::FastenEnum(FEnumMember Enum) const
{
	if (Enum.State == ELooseState::Source)
	{
		const FEnumTransformation& Xform = Transformations[Enum.Schema.Get()];
		if (Xform.bMatched)
		{
			return Enum.Data.Source;
		}
		Enum.Data.Loose.Enumerator = Loosen(Xform.Source, Enum.Data.Source);
	}
	//checkf(Enum.State == ELooseState::UpgradedLoose, TEXT("Enum not fully upgraded"));
	FEnumFastener Fastener = Transformations[Enum.Id].Loose;
	const FEnumeratorIndexer& Indexer = History.LooseIds.Get(Enum.Id); // opt: No need to lookup if no fastener...
	return Enum.FlagMode ? Fasten(Fastener, Enum.Data.Loose.Enumerator.Flags, Indexer)
						 : Fasten(Fastener, Enum.Data.Loose.Enumerator.Flat, Indexer);
}

FBuiltRange* FBatchRun::FastenRange(FRangeMember Range, FMemberType Declared) const
{
	return FastenRange(Range.Type, Range.Meta, Range.Data, Declared);
}

FBuiltRange* FBatchRun::FastenRange(FLooseType Type, FLooseMetadata Meta, FRangeData Data, FMemberType Declared) const
{
	if (Type.NumRanges > 1)
	{
		return FastenRanges(Type, Meta, MakeArrayView64(Data.Ranges, Meta.Num), Declared);
	}
	else if (Type.InnermostIsStruct())
	{
		return FastenStructs(Type.InnermostId.Get().AsStructDeclId(), Meta, Data.Structs);
	}
	else if (Type.InnermostIsEnum())
	{
		return FastenEnums(Type.InnermostId.Get().AsEnum(), Meta, Data, Declared.AsLeaf().Width);
	}
	else
	{
		return FastenArithmetics(Type.InnermostType.Kind, Meta.Num, Data.Arithmetics.Source);
	}
}

FBuiltRange* FBatchRun::FastenRanges(FLooseType Type, FLooseMetadata Meta, TConstArrayView64<FLooseNestedRange> Ranges, FMemberType Declared) const
{
	if (Ranges.IsEmpty())
	{
		return nullptr;
	}

	FBuiltRange* Out = FBuiltRange::Create(Scratch, Ranges.Num(), sizeof(FBuiltRange*));
	FBuiltRange** OutIt = reinterpret_cast<FBuiltRange**>(Out->Data);

	const FLooseType ItemType = ItemOf(Type);
	for (FLooseNestedRange Range : Ranges)
	{
		Meta.Num = Range.Num;
		*OutIt++ = FastenRange(ItemType, Meta, Range.Data, Declared);
	}

	return Out;
}

FBuiltRange* FBatchRun::FastenStructs(FDeclId Id, FLooseMetadata Meta, FStructRange Structs) const
{
	if (Meta.Num == 0)
	{
		return nullptr;
	}
	
	const FParameterIndexer& Names = History.LooseIds.Get(Id);
	const FStructDeclaration& Declaration = History.Latest.Get(Id);

	FBuiltRange* Out = FBuiltRange::Create(Scratch, Meta.Num, sizeof(FBuiltStruct*));
	FBuiltStruct** OutIt = reinterpret_cast<FBuiltStruct**>(Out->Data);
	FMemberBuilder Tmp;
	if (Meta.InnermostSchema)
	{
		FStructSchemaHandle Schema = { FStructSchemaId(Meta.InnermostSchema.Get()), SourceBatch };
		for (FSourceStructRangeReader SourceIt(Structs, Meta.Num); SourceIt.HasMore();)
		{
			RebuildMembers(Tmp, SourceIt.GrabView(Schema), Id);
			*OutIt++ = Tmp.BuildAndReset(Scratch, Declaration, Debug); 
		}
	}
	else
	{
		for (FLooseValue Struct : TConstArrayView64<FLooseValue>(Structs.Loose, Meta.Num))
		{
			if (Struct.Meta.InnermostSchema)
			{
				RebuildMembers(Tmp, AsSourceStruct(Struct, SourceBatch), Id);
			}
			else
			{
				FastenMembers(Tmp, MakeArrayView(Struct.Data.Struct.Loose, IntCastChecked<int32>(Struct.Meta.Num)), Names, Declaration);
			}
			*OutIt++ = Tmp.BuildAndReset(Scratch, Declaration, Debug); 
		}
		
	}
	check(OutIt == Out->AsStructs().GetData() + Meta.Num);
	return Out;
}

template<typename T>
FBuiltRange* FastenLooseEnums(TConstArrayView64<FEnumLooseData> Ins, FEnumFastener Fastener, const FEnumeratorIndexer& Indexer, FScratchAllocator& Scratch)
{
	const uint64 Num = Ins.Num();
	FBuiltRange* Out = FBuiltRange::Create(Scratch, Num, sizeof(T)); 
	T* OutIt = reinterpret_cast<T*>(Out->Data);
	
	if (Fastener.Decl == nullptr)
	{
		for (FEnumLooseData In : Ins)
		{
			*OutIt++ = IntCastChecked<T>(BitCast<uint64>(In.Enumerator));
		}
	}
	else if (Fastener.Decl->Mode == EEnumMode::Flat)
	{
		for (FEnumLooseData In : Ins)
		{
			*OutIt++ = IntCastChecked<T>(Fasten(Fastener, In.Enumerator.Flat, Indexer));
		}
	}
	else
	{
		for (FEnumLooseData In : Ins)
		{
			*OutIt++ = IntCastChecked<T>(Fasten(Fastener, In.Enumerator.Flags, Indexer));
		}
	}

	return Out;
}

FBuiltRange* FBatchRun::FastenEnums(FEnumId Id, FLooseMetadata Meta, FRangeData Data, ELeafWidth Width) const
{
	if (Meta.Num == 0)
	{
		return nullptr;
	}

	if (Meta.InnermostSchema)
	{
		// Saved constants are copied if the enum matches its declaration and the member kept its width
		const FEnumSchemaId SchemaId(Meta.InnermostSchema.Get());
		const FEnumSchema& Schema = ResolveEnumSchema(SourceBatch, SchemaId);
		const FEnumTransformation& Xform = Transformations[SchemaId];
		if (Xform.bMatched && Schema.Width == Width)
		{
			return FBuiltRange::Create(Scratch, Meta.Num, SizeOf(Schema.Width), Data.Enums.Source);
		}

		Data.Enums = LoosenEnums(Schema.Width, {Meta.Num, Data}, Xform.Source, Scratch);
	}

	TArrayView64<FEnumLooseData> Enums(Data.Enums.Loose, Meta.Num);
	FEnumFastener Fastener = Transformations[Id].Loose;
	const FEnumeratorIndexer& Indexer = History.LooseIds.Get(Id);
	switch (Width)
	{
		case ELeafWidth::B8:		return FastenLooseEnums<uint8 >(Enums, Fastener, Indexer, Scratch);
		case ELeafWidth::B16:		return FastenLooseEnums<uint16>(Enums, Fastener, Indexer, Scratch);
		case ELeafWidth::B32:		return FastenLooseEnums<uint32>(Enums, Fastener, Indexer, Scratch);
		case ELeafWidth::B64:		return FastenLooseEnums<uint64>(Enums, Fastener, Indexer, Scratch);
	}

	check(false);
	return nullptr;
}

FBuiltRange* FBatchRun::FastenArithmetics(EInnermostKind Kind, uint64 Num, const void* Data) const
{
	if (Num == 0)
	{
		return nullptr;
	}

	SIZE_T LeafSize = SizeOf(ArithmeticLeafType(Kind).Width);
	FBuiltRange* Out = FBuiltRange::Create(Scratch, Num, LeafSize);
	if (Kind == EInnermostKind::Bool)
	{
		FBoolRangeView(Data, Num).Copy(Out->Data, Num); // bits -> bools
	}
	else
	{
		FMemory::Memcpy(Out->Data, Data, Num * LeafSize);
	}

	return Out;
}

FBuiltStruct* FBatchRun::RebuildStruct(FStructView Source, FDeclId Id) const
{	
	FMemberBuilder Out;
	RebuildMembers(Out, Source, Id);
	return Out.BuildAndReset(Scratch, History.Latest.Get(Id), Debug);
}

// @param Id	type of the rebuilt struct, see FindSkippedSchema()
void FBatchRun::RebuildMembers(FMemberBuilder& Out, FStructView Source, FDeclId Id) const
{
	if (const FDeclId SavedId = RuntimeIds[Source.Schema.Id]; SavedId != Id)
	{
		checkf(!IsUnmatched(Transformations, Id, Source.Schema.Id), TEXT("'%s' was saved in place of '%s' and must be upgraded instead of rebuilt"), *Debug.Print(SavedId), *Debug.Print(Id));
		Out.AddSuperStruct(SavedId, RebuildStruct(Source, SavedId));
		return;
	}

	FMemberReader It(Source);
	if (It.HasMore() && IsSuper(It.PeekType()))
	{
		FStructView Super = It.GrabStruct();
		FDeclId SuperId = RuntimeIds[Super.Schema.Id];
		Out.AddSuperStruct(SuperId, RebuildStruct(Super, SuperId));
	}

	while (It.HasMore())
	{
		FMemberId Name = It.PeekNameUnchecked();
		Out.Add(Name, RebuildValue(It));
	}
}

FTypedValue	FBatchRun::RebuildValue(FMemberReader& It) const
{
	FMemberType Type = It.PeekType();
	switch (Type.GetKind())
	{
	case EMemberKind::Leaf:		return RebuildValue(It.GrabLeaf());
	case EMemberKind::Range:	return RebuildValue(Type, It.GrabRange());
	case EMemberKind::Struct:	return RebuildValue(It.GrabStruct());
	}
	check(false);
	return {};
}

FTypedValue	FBatchRun::RebuildValue(FLeafView In) const
{
	FOptionalEnumId Enum = In.Enum ? ToOptional(RuntimeIds[In.Enum.Get()]) : NoId;
	FBuiltMember Out(FMemberId{}, In.Leaf, Enum, GetIntegerValue(In));
	return {Out.DeepType, Out.Value};
}

static uint16 CountRanges(FRangeSchema Schema)
{
	if (!Schema.ItemType.IsRange())
	{
		return 1;
	}

	uint32 Idx = 0;
	while (Schema.NestedItemTypes[Idx++].IsRange());
	return IntCastChecked<uint16>(1 + Idx);
}

FTypedValue	FBatchRun::RebuildValue(FMemberType Type, FRangeView Range) const
{
	FRangeSchema InSchema = GetSchema(Range);
	FDeepMemberType Member = { Type, InSchema.ItemType, CountRanges(InSchema), RuntimeIds[InSchema.InnermostSchema], 
								InSchema.ItemType.IsRange() ? InSchema.NestedItemTypes : nullptr };
	FBuiltRange* OutValue = RebuildRange(Range);
	return { Member, { .Range = OutValue } };
}

FTypedValue FBatchRun::RebuildValue(FStructView Struct) const
{
	FDeclId Id = RuntimeIds[Struct.Schema.Id];
	FDeepMemberType Member = { DefaultStructType, DefaultStructType, 0,  FInnerId(Id), nullptr };
	return { Member, { .Struct = RebuildStruct(Struct, Id) } };
}

FBuiltRange* FBatchRun::RebuildRange(FRangeView Range) const
{
	if (Range.Num())
	{
		switch (Range.GetItemType().GetKind())
		{
		case EMemberKind::Leaf:		return RebuildLeaves(Range.AsLeaves());
		case EMemberKind::Range:	return RebuildRanges(Range.AsRanges());
		case EMemberKind::Struct:	return RebuildStructs(Range.AsStructs());
		}
	}
	return nullptr;
}


FBuiltRange* FBatchRun::RebuildLeaves(FLeafRangeView Leaves) const
{
	FUnpackedLeafType Leaf = GetType(Leaves);
	FBuiltRange* Out = FBuiltRange::Create(Scratch, Leaves.Num(), SizeOf(Leaf.Width));
	if (Leaf.Type == ELeafType::Bool)
	{
		Leaves.AsBools().Copy(Out->Data, Leaves.Num()); // bits -> bools
	}
	else
	{
		FMemory::Memcpy(Out->Data, GetValues(Leaves), Leaves.Num() * SizeOf(Leaf.Width));
	}

	return Out;
}

FBuiltRange* FBatchRun::RebuildRanges(FNestedRangeView Ranges) const
{
	FBuiltRange* Out = FBuiltRange::Create(Scratch, Ranges.Num(), sizeof(FBuiltRange*));
	FBuiltRange** OutIt = reinterpret_cast<FBuiltRange**>(Out->Data);
	for (FRangeView Range : Ranges)
	{
		*OutIt++ = RebuildRange(Range);
	}
	return Out;
}

FBuiltRange* FBatchRun::RebuildStructs(FStructRangeView Structs) const
{
	return RebuildStructs(Structs, RuntimeIds[Structs.GetSchema().Id]);
}

FBuiltRange* FBatchRun::RebuildStructs(FStructRangeView Structs, FDeclId Id) const
{
	const FStructDeclaration& Declaration = History.Latest.Get(Id);

	FBuiltRange* Out = FBuiltRange::Create(Scratch, Structs.Num(), sizeof(FBuiltStruct*));
	FBuiltStruct** OutIt = reinterpret_cast<FBuiltStruct**>(Out->Data);
	FMemberBuilder Tmp;
	for (FStructView Struct : Structs)
	{
		RebuildMembers(Tmp, Struct, Id);
		*OutIt++ = Tmp.BuildAndReset(Scratch, Declaration, Debug);
	}
	return Out;
}

////////////////////////////////////////////////////////////////////////////////////////////////

FBatchUpgrader::FBatchUpgrader(const FSchemaBatch& InBatch, TConstArrayView<FInnerId> InRuntimeIds, FIdIndexerBase& Ids)
: Batch(InBatch)
, RuntimeIds(InRuntimeIds)
{}

static bool InnerSchemasMatches(const FStructSchema& Schema, const TBitArray<>& MatchingSchemas, TSchemaRange<const FStructSchema> Schemas)
{
	// The declared super is only a declaration, no struct was saved as it unless the super member has the same schema
	const uint32 SkipSuper = SkipDeclaredSuperSchema(Schema.Inheritance);
	for (FSchemaId Inner : MakeArrayView(Schema.GetInnerSchemas() + SkipSuper, Schema.NumInnerSchemas - SkipSuper))
	{
		if (!MatchingSchemas[Inner.Idx])
		{
			return false;
		}
	}

	// The skipped supers between the declared super and what was saved. A dynamic super can have been saved as any ancestor.
	if (Schema.Inheritance == ESuper::Used)
	{
		const bool bDynamic = Schema.Footer[0].AsStruct().IsDynamic;
		const FOptionalStructSchemaId Saved = bDynamic ? NoId : ToOptional(FStructSchemaId{Schema.GetInnerSchemas()[SkipSuper]});
		for (FOptionalStructSchemaId It = Schema.GetSuper(); It && It != Saved; It = Schemas[It.Get().Idx].GetSuper())
		{
			if (!MatchingSchemas[It.Get().Idx])
			{
				return false;
			}
		}
	}

	return true;
}

static bool UnmatchOuterSchemas(TBitArray<>& MatchingSchemas, TSchemaRange<const FStructSchema> Schemas)
{
	bool bUnmatched = false;
	for (int32 Idx = 0; const FStructSchema& Schema : Schemas)
	{
		if (MatchingSchemas[Idx] && !InnerSchemasMatches(Schema, MatchingSchemas, Schemas))
		{
			bUnmatched = true;
			MatchingSchemas[Idx] = false;
		}
		++Idx;
	}
	return bUnmatched;
}

bool FBatchUpgrader::MatchSchemas(const IDeclarations& Types, const TBitArray<>& ExclusionFilter)
{
	check(MatchingSchemas.IsEmpty());

	const int32 Num = Batch.NumSchemas;
	const int32 NumStructs = Batch.NumStructSchemas;
	const int32 NumEnums = Num - NumStructs;
	MatchingSchemas.SetNumUninitialized(Num);

	check(ExclusionFilter.Num() == 0 || ExclusionFilter.Num() == Num);

	// Cache all struct declarations
	Declarations.Reserve(NumStructs);
	for (FDeclId Id : FInnerIds({RuntimeIds}).GetDeclIds(NumStructs))
	{
		Declarations.Emplace(Types.Find(Id));
	}

	// Match struct schemas against declarations
	int32 Idx = 0;
	TSchemaRange<const FStructSchema> StructSchemas = GetStructSchemas(Batch);
	for (const FStructSchema& Schema : StructSchemas)
	{
		const FStructDeclaration* Decl = Declarations[Idx];
		MatchingSchemas[Idx] = Decl ? MatchStruct(*Decl, Schema, {RuntimeIds}, Types) : (ExclusionFilter.IsValidIndex(Idx) && ExclusionFilter[Idx]);
		++Idx;
	}

	// Match enum schemas against declarations
	for (const FEnumSchema& Schema : GetEnumSchemas(Batch))
	{
		const FEnumDeclaration* Decl = Types.Find(RuntimeIds[Idx].AsEnum());
		MatchingSchemas[Idx] = Decl ? MatchEnum(*Decl, Schema) : (ExclusionFilter.IsValidIndex(Idx) && ExclusionFilter[Idx]);
		++Idx;
	}

	// Flag outer structs as non-matching when inner structs or enums dont match
	// using a somewhat naive recursive approach that can be optimized	
	if (MatchingSchemas.Contains(false))
	{
		while (UnmatchOuterSchemas(/* in-out */ MatchingSchemas, StructSchemas));

		return false;
	}

	return true;
}

bool FBatchUpgrader::MatchSchemas(const IDeclarations& Types)
{
	return MatchSchemas(Types, TBitArray<>());
}

TArray<FUpgradedInstance> FBatchUpgrader::Upgrade(TConstArrayView<FStructView> Old, FHistory& Upgrades, FScratchAllocator& Scratch)
{
	check(!MatchingSchemas.IsEmpty());
	
	Upgrades.Compile();
	
	FBatchRun Run(Upgrades, Scratch, RuntimeIds);
	Run.CreateTransformations(MatchingSchemas, Batch);

	TArray<FUpgradedInstance> Out;
	Out.Reserve(Old.Num());
	for (FStructView Source : Old)
	{
		Out.Emplace(Run.UpgradeOrRebuild(Source));
	}

	return Out;
}

////////////////////////////////////////////////////////////////////////////////////////////////

inline FStructId FStaticArrayParameter::MakeId() const
{
	check(Extent);
	check(Element.NumRanges == 0); // Static arrays of ranges not yet implemented. Requires specifying ESizeType, perhaps via FParameter::Array().
	return Out.NameStaticArray(Element.InnermostType, Element.InnermostHandle.Id, Extent);
}

FParameter FStaticArrayParameter::Whole() const
{
	return operator""_Struct(Element.Name, Element.NameLen)(MakeId());
}

FParameter FStaticArrayParameter::Members() const
{
	return operator""_Struct(Element.Name, Element.NameLen)(Out.ListNumerals(MakeId(), Extent, Element));
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FType IndexTypename(FLiteralIndexerBase& Ids, FTypename In)
{
	return {Ids.IndexScopeLiteral(In.Scope), FTypenameId(Ids.IndexTypenameLiteral(In.Name))};
}

static FStructId IndexStructId(FLiteralIndexerBase& Ids, FTypename In)
{
	return Ids.IndexStruct(IndexTypename(Ids, In));
}

////////////////////////////////////////////////////////////////////////////////////////////////

struct FMidOp
{
	Op	 					Function;
	uint8					NumOptionalInputs;	// Excluding inner parameters
	uint8					NumRequiredInputs;	// Excluding inner parameters
	uint8					NumOutputs;			// Excluding inner parameters

	int32					NumInputs() const { return NumOptionalInputs + NumRequiredInputs; }
};

struct FMidParam
{
	FParameterId			Name;
	FLooseType				Type;
	uint8					InnerSlice;
	EAccess					Access;
};

struct FInnerSlice
{
	int32 					ItemIdx;
	uint16					NumItems;

	explicit operator bool() { return !!NumItems;}
};

template<typename T>
struct TInnerSlices
{
	uint8 AddSlice(TConstArrayView<T> Slice)
	{
		check(Slice.Num() > 0);
		Slices.Emplace(Items.Num(), IntCastChecked<uint16>(Slice.Num()));
		Items.Append(Slice);
		return IntCastChecked<uint8>(Slices.Num());
	}

	uint8 AddEmptySlice()
	{
		Slices.Emplace(Items.Num(), uint16(0));
		return IntCastChecked<uint8>(Slices.Num());
	}

	TConstArrayView<T> GetSlice(uint8 Handle) const
	{
		FInnerSlice Slice = Slices[Handle - 1];
		check(Slice.ItemIdx + Slice.NumItems <= Items.Num());
		return MakeArrayView(Items.GetData() + Slice.ItemIdx, Slice.NumItems);
	}

	uint16 NumItems(uint8 Handle) const
	{
		return Slices[Handle - 1].NumItems;
	}

	TArray<FInnerSlice, TInlineAllocator<16>>	Slices;			// todo switch to scratch or vanilla allocs
	TArray<T, TInlineAllocator<32>>				Items;			// todo switch to scratch or vanilla allocs
};

struct FMidDecomposedTarget
{
	FDecomposedTarget			Target;
	uint8						InnerSlice;
	uint16						OuterOp = 0;	// Only for nested targets: Op of the outermost struct that extracts or injects
};

// All extractions from and injections into a member with a particular type
struct FMidDecomposition
{
	TArray<FMidDecomposedTarget, TInlineAllocator<1>>	Extractions;
	TArray<FMidDecomposedTarget, TInlineAllocator<1>>	Injections;
};
using FMidDecompositionMap = TMap<FLooseParameter, FMidDecomposition>;

enum class ELinking : uint8 { No, Ongoing, Done };

struct FOps final : IOps
{
	FOps(FDeclId Id, uint16 Ver, FHistory& History, FStructId InRecorder)
	: Owner(Id)
	, Recorder(InRecorder)
	, Version(Ver)
	, Ids(History.Ids)
	, OwnerIndexer(History.LooseIds.Get(Id))
	, InnerIndexers(History.LooseIds)
	{}

	const FDeclId								Owner;
	const FStructId								Recorder;		// Struct whose chronicles recorded this, which can be another than Owner
	const uint16								Version;
	FOptionalVersion							NextVersion;
	FLiteralIndexerBase&						Ids;
	FParameterIndexer&							OwnerIndexer;
	FLooseIndexers&								InnerIndexers;
	TArray<FMidOp, TInlineAllocator<8>>			Ops;			// todo switch to scratch or vanilla allocs
	TArray<FMidParam, TInlineAllocator<32>>		Parameters;		// todo switch to scratch or vanilla allocs
	TInnerSlices<FMidParam>						InnerMembers;
	uint8										EmptySlice = 0;	// Slice of "_StructsNum" inputs, if any
	TInnerSlices<FEnumeratorId>					InnerEnumerators;
	FOptionalDeclId								Redirect;
	int32										NumInputs = 0;
	int32										NumDecomposedInputs = 0;
	int32										NumOptionalInputs = 0;
	int32										NumOutputsFlat = 0;
	int32										NumInjections = 0;

	mutable FMidDecompositionMap				Links;		// Populated during compilation
	mutable ELinking							Linking = ELinking::No;

	// All parameters that decompose the same member share a match
	int32										NumMatches() const				{ return NumInputs - NumDecomposedInputs + CountDecompositions(); }
	int32										NumRecompositions() const		{ return InnerEnumerators.Slices.Num(); }
	int32										NumRecompositionIds() const		{ return InnerEnumerators.Items.Num(); }

	// Number of members that ops extract inner members / enumerators from or inject inner members into
	int32 CountDecompositions() const
	{
		TConstArrayView<FMidParam> Params = Parameters;
		TSet<FLooseParameter, DefaultKeyFuncs<FLooseParameter>, TInlineSetAllocator<16>> Decomps;
		for (FMidOp Op : Ops)
		{
			for (FMidParam In : PopFront(/* in-out */ Params, Op.NumInputs()))
			{
				if (In.InnerSlice)
				{
					Decomps.FindOrAdd({In.Name, In.Type});
				}
			}
			for (FMidParam Out : PopFront(/* in-out */ Params, Op.NumOutputs))
			{
				if (IsInjection(Out.Type))
				{
					Decomps.FindOrAdd({Out.Name, Out.Type});
				}
			}
		}
		return Decomps.Num();
	}

	uint8 IndexEnumerators(FEnumId Id, std::initializer_list<const char*> Enumerators) override
	{
		FEnumeratorIndexer& InnerIndexer = InnerIndexers.Get(Id);

		TArray<FEnumeratorId, TInlineAllocator<64>> Slice;
		for (FAnsiStringView Enumerator : Enumerators)
		{
			Slice.Add(InnerIndexer.Index(Ids.IndexEnumeratorLiteral(Enumerator)));
		}

		return InnerEnumerators.AddSlice(Slice);
	}

	virtual uint8 IndexMembers(FStructId Id, TConstArrayView<FParameter> Members) override
	{
		// opt: reuse slices, special case iota slices

		FParameterIndexer& InnerIndexer = InnerIndexers.Get(FDeclId(Id));
		TArray<FMidParam, TInlineAllocator<64>> Slice;
		Slice.Reserve(Members.Num());
		for (FParameter Member : Members)
		{
			Slice.Add(IndexParameter(Member, InnerIndexer));
		}
		return InnerMembers.AddSlice(Slice);
	}

	virtual FMemberList IndexNumerals(FStructId Id, TConstArrayView<FParameter> Members) override
	{
		FNumeralSequence Names = Ids.IndexMemberNumerals(Members.Num());
		FParameterIndexer& InnerIndexer = InnerIndexers.Get(FDeclId(Id));
		TArray<FMidParam, TInlineAllocator<64>> Slice;
		Slice.Reserve(Members.Num());
		for (int32 Idx = 0; Idx < Members.Num(); ++Idx)
		{
			Slice.Add(IndexParameter(Members[Idx], InnerIndexer.Index(Names[Idx])));
		}

		return {Id, InnerMembers.AddSlice(Slice), EAccess::AllMembers};
	}

	virtual FMemberList IndexNumerals(FStructId Id, uint32 N, FParameter Prototype) override
	{
		TArray<FParameter, TInlineAllocator<64>> Copies;
		Copies.Init(Prototype, N);
		return IndexNumerals(Id, Copies);
	}

	virtual FEnumId NameEnum(FTypename Enum) override
	{
		return Ids.IndexEnum(IndexTypename(Ids, Enum));
	}

	virtual FStructId NameStruct(FTypename Struct) override
	{
		return IndexStructId(Ids, Struct);
	}

	FType IndexInnermost(FInnermostType Type, FOptionalInnerId Id)
	{
		switch (Type.Kind)
		{
		case EInnermostKind::Struct:	return Ids.Resolve(Id.Get().AsStruct());
		case EInnermostKind::Enum:		return Ids.Resolve(Id.Get().AsEnum());
		default:						return Ids.MakeLeafParameter(ArithmeticLeafType(Type.Kind));;
		}
	}

	virtual FStructId NameStaticArray(FInnermostType Element, FOptionalInnerId ElemId, uint32 Extent) override
	{
		FType StaticArray(NoId, FTypenameId(Ids.IndexTypenameLiteral(FStaticArrayTypename::DeclName.data())));
		FType T = IndexInnermost(Element, ElemId);
		FType N(NoId, FTypenameId(Ids.IndexTypenameDecimal(Extent)));
		FType Out = Ids.MakeParametricType(StaticArray, {T, N});
		return Ids.IndexStruct(Out);
	}

	bool IsOpen() const
	{
		return !NextVersion;
	}
	
	virtual void Bump(uint16 Next) override
	{
		check(IsOpen());
		checkf(Next == Version + 1, TEXT("Version %d must be bumped to version %d"), Version, Version + 1);
		NextVersion = Next;
	}

	virtual void Rename(FTypename To, uint16 ToVersion) override
	{
		check(IsOpen());
		Redirect = FDeclId(IndexStructId(Ids, To));
		checkf(Redirect.Get() != Owner, TEXT("A struct can't be renamed to itself, bump its version instead"));
		NextVersion = ToVersion;
	}

	uint32 CountFlat(TConstArrayView<FMidParam> Params) const
	{
		uint32 Out = Params.Num();
		for (FMidParam Param : Params)
		{
			checkf(Param.Access != EAccess::CopySomeMembers, TEXT("_StructsNum and List...ToCopy() are only for inputs"));
			if (Param.InnerSlice && Param.Type.InnermostIsStruct())
			{
				Out += CountFlat(InnerMembers.GetSlice(Param.InnerSlice));
			}
		}
		checkf(Out <= MAX_uint8, TEXT("An op is limited to 255 outputs, including listed members"));
		return Out;
	}

	virtual void Add(TConstArrayView<FParameter> Ins, TConstArrayView<FParameter> Outs, Op Func) override
	{
		check(IsOpen());

		uint8 NumOptionalIns = IntCastChecked<uint8>(Algo::CountIf(Ins, [](FParameter P){ return P.bOptional; }));
		uint8 NumRequiredIns = IntCastChecked<uint8>(Ins.Num() - NumOptionalIns);
		Ops.Emplace(Func, NumOptionalIns, NumRequiredIns, IntCastChecked<uint8>(Outs.Num()));
		IndexParameters(Ins);
		NumInputs += Ins.Num();
		NumDecomposedInputs += static_cast<int32>(Algo::CountIf(MakeArrayView(Parameters).Right(Ins.Num()), [](FMidParam In) { return !!In.InnerSlice; }));
		NumOptionalInputs += NumOptionalIns;
		IndexParameters(Outs);
		NumOutputsFlat += CountFlat(MakeArrayView(Parameters).Right(Outs.Num()));

		for (FMidParam Out : MakeArrayView(Parameters).Right(Outs.Num()))
		{
			NumInjections += IsInjection(Out.Type);
		}
	}

	void IndexParameters(TConstArrayView<FParameter> Params)
	{
		Parameters.AddUninitialized(Params.Num());
		FMidParam* OutIt = Parameters.GetData() + Parameters.Num() - Params.Num();
		for (FParameter Param : Params)
		{
			*OutIt++ = IndexParameter(Param, OwnerIndexer);
		}
	}

	FMidParam IndexParameter(FParameter In, FParameterIndexer& StructIndexer)
	{
		if (In.Name == nullptr)
		{
			checkf(In.NumRanges == 0 && In.InnermostType.Kind == EInnermostKind::Struct && In.InnermostHandle.Id,
				TEXT("SuperStruct must be a single struct of a known type, use SuperStruct(Id) or SuperStruct(Members) instead of SuperStruct.Any()"));
			return IndexParameter(In, StructIndexer.IndexSuper());
		}

		return IndexParameter(In, StructIndexer.Index(Ids.IndexMemberLiteral(FAnsiStringView(In.Name, In.NameLen))));
	}

	FMidParam IndexParameter(FParameter In, FParameterId Name)
	{
		check(In.NumRanges <= MaxRangeNesting);
		check(In.InnermostHandle.Id || In.InnermostHandle.Version == 0);
		checkf(In.InnermostType != InnermostDynamicStruct, TEXT("Dynamic struct parameters, Any(), aren't fully implemented yet"));

		FLooseType Type = { In.bOptional, In.InnermostHandle.Access == EAccess::SomeMembers, In.NumRanges, In.InnermostType, In.InnermostHandle.Version, In.InnermostHandle.Id };

		// Only "_StructsNum" inputs have no member list
		uint8 Slice = In.InnermostHandle.Slice;
		if (In.InnermostType == InnermostDecomposedStruct && !Slice)
		{
			EmptySlice = EmptySlice ? EmptySlice : InnerMembers.AddEmptySlice();
			Slice = EmptySlice;
		}
		return {Name, Type, Slice, In.InnermostHandle.Access};
	}
};

////////////////////////////////////////////////////////////////////////////////////////////////

const FLooseSchema* FSchemaCache::Obtain(FDeclId Id, const IDeclarations& Types, FParameterIndexer& ParamIds)
{
	if (const FLooseSchemaPtr* Out = Cache.Find(Id))
	{
		return Out->Get();
	}
	if (const FStructDeclaration* Struct = Types.Find(Id))
	{
		return Cache.Emplace(Id, CreateTargetSchema(*Struct, Types, ParamIds)).Get();
	}

	// Don't cache missing declarations for now
	return nullptr;
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FEnumeratorId GetInnerName(FEnumeratorId Inner) { return Inner; }
static FParameterId GetInnerName(FMidParam Inner) { return Inner.Name; }

template <typename InnerType>
static bool IsDeclarationOrder(TConstArrayView<InnerType> Order)
{
	uint32 N = 0;
	for (InnerType Inner : Order)
	{
		if (GetInnerName(Inner).Idx != N++)
		{
			return false;
		}

	}
	return true;
}

static TSet<FParameterId> CreateInputOrder(TConstArrayView<FMidParam> Order)
{
	if (IsDeclarationOrder(Order))
	{
		return {};
	}
		
	TSet<FParameterId> Out;
	Out.Reserve(Order.Num());
	for (FMidParam Param : Order)
	{
		Out.Add(Param.Name);
	}
	return Out;
}

static TSet<FEnumeratorId> CreateInputOrder(TConstArrayView<FEnumeratorId> Order)
{
	return IsDeclarationOrder(Order) ? TSet<FEnumeratorId>() : TSet<FEnumeratorId>(Order);
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FLooseSchemaPtr CreateInputSchema(uint16 Version, TConstArrayView<FMidParam> Order)
{
	const uint32 Size = offsetof(FLooseSchema, Members) + Order.Num() * sizeof(FLooseParameter);
	FLooseSchema Header = {Version, IntCastChecked<uint16>(Order.Num())};
	FLooseSchema* Out = new (FMemory::MallocZeroed(Size, alignof(FLooseSchema))) FLooseSchema(Header);

	FLooseParameter* It = Out->Members;
	for (FMidParam Param : Order)
	{
		new (It++) FLooseParameter{Param.Name, Param.Type};
	}

	return FLooseSchemaPtr(Out);
}

////////////////////////////////////////////////////////////////////////////////////////////////

static uint64 CopyFlat(FOutParameter* Dst, TConstArrayView<FMidParam> Params, const FOps& Ops)
{
	FOutParameter* It = Dst;
	for (FMidParam Param : Params)
	{
		FOutParameter& Out = *It++;
		Out = {.Name = Param.Name, .Type = Param.Type};

		if (uint8 Slice = Param.InnerSlice)
		{
			if (Param.Type.InnermostType.Kind == EInnermostKind::Struct)
			{
				TConstArrayView<FMidParam> Inners = Ops.InnerMembers.GetSlice(Slice);
				Out.NumInners = IntCastChecked<uint8>(Inners.Num());
				It += CopyFlat(It, Inners, Ops);
			}
			else
			{
				check(Param.Type.InnermostType.Kind == EInnermostKind::Enum);
				TConstArrayView<FEnumeratorId> Inners = Ops.InnerEnumerators.GetSlice(Slice);
				Out.NumInners = IntCastChecked<uint8>(Inners.Num());
				Out.RecompIdx = Slice - 1;
			}
		}
	}

	return static_cast<uint64>(It - Dst);
}

static const FOutParameter* GetOutputsEnd(const FVersionUpgrades& In)
{
	// Note this code relies on last slice's Idx being set to end index even if Num is 0
	FMiniSlice LastOutputs = In.NumOps ? In.GetOps()[In.NumOps - 1].Outputs : FMiniSlice{0, 0};
	return In.GetOutputs() + LastOutputs.Idx + LastOutputs.Num;
}

using MatchesPerName = TArray<FMemberMatch, TInlineAllocator<1>>;

struct FMidDecompositionRef
{
	FMidDecomposition&	Routes;
	uint16				Idx;
};

// All ops that decompose the same member share a decomposition and a match, which belongs to the first op
// @param MatchIdx where a new decomposition goes among the matches of the name
static FMidDecompositionRef FindOrAddDecomposition(const FOps& Ops, FLooseParameter Member, MatchesPerName& OutMatches, int32 MatchIdx)
{
	const int32 Num = Ops.Links.Num();
	FMidDecomposition& Routes = Ops.Links.FindOrAdd(Member);
	const uint16 Idx = IntCastChecked<uint16>(Ops.Links.FindId(Member).AsInteger());
	if (Ops.Links.Num() > Num)
	{
		OutMatches.EmplaceAt(MatchIdx, FMemberMatch{ClearDecomposed(Member.Type), {.Decomp = Idx}, {}, EMatch::Decomp});
	}
	return {Routes, Idx};
}

inline FMatchIdx ToMatchIdx(int32 OpIdx)
{
	return { .Op = static_cast<uint16>(OpIdx) };
}

static void CompileOps(FVersionUpgrades& Out, const FOps& In)
{
	TArray<MatchesPerName> AllMatches;
	AllMatches.SetNum(In.OwnerIndexer.Num());

	TConstArrayView<FMidParam> Params = In.Parameters;
	FOutParameter* Outputs = const_cast<FOutParameter*>(Out.GetOutputs());
	FOp* OutOps = const_cast<FOp*>(Out.GetOps());
	FLooseParameter* OptionalInputs = const_cast<FLooseParameter*>(Out.GetOptionalInputs());
	uint16* RecompJumps = const_cast<uint16*>(Out.GetRecompJumps());
	FEnumeratorId* RecompIdIt = reinterpret_cast<FEnumeratorId*>(RecompJumps + Out.NumRecompositions);

	uint16 OptionalInputIdx = 0;
	uint32 OutputIdx = 0;
	TConstArrayView<FMidOp> InOps = In.Ops;
	check(InOps.Num() <= 0xFFFF);
	for (int32 OpIdx = 0; OpIdx < InOps.Num(); ++OpIdx)
	{
		const FMidOp Op = InOps[OpIdx];

		// Compile inputs into member matches
		check(Op.NumOptionalInputs + Op.NumRequiredInputs <= 0xFF);
		uint8 InputIdx = 0;
		for (FMidParam Input : PopFront(/* in-out */ Params, Op.NumInputs()))
		{
			// Copy optional input metadata
			if (Input.Type.OptionalParameter)
			{
				OptionalInputs[OptionalInputIdx++] = {Input.Name, Input.Type};
			}
	
			FMatchIdx DestOp = { .Op = static_cast<uint16>(OpIdx) };
			MatchesPerName& NameMatches = AllMatches[Input.Name.Idx];
			if (Input.InnerSlice) // Accessing inner members/enumerators
			{
				// An op reads the members of a member before it reads what remains of it, in whichever order it lists them
				int32 DecompIdx = NameMatches.Num();
				while (DecompIdx > 0 && NameMatches[DecompIdx - 1].What == EMatch::Op && NameMatches[DecompIdx - 1].Dest.Op == OpIdx)
				{
					--DecompIdx;
				}

				// Add decomposition target to be linked
				uint16 NumMembers = Input.Type.InnermostIsStruct() ? In.InnerMembers.NumItems(Input.InnerSlice) : In.InnerEnumerators.NumItems(Input.InnerSlice);
				FDecomposedTarget Target = { DestOp, {.Input = InputIdx}, EMatch::Op, Input.Type.OptionalParameter, Input.Access, NumMembers, FlushAllOps };
				const FMidDecompositionRef Decomp = FindOrAddDecomposition(In, {Input.Name, Input.Type}, /* out */ NameMatches, DecompIdx);
				Decomp.Routes.Extractions.Add(FMidDecomposedTarget{Target, Input.InnerSlice});
			}
			else // Add normal match
			{
				NameMatches.Emplace(FMemberMatch{Input.Type, DestOp, {.Input = InputIdx}, EMatch::Op});	
			}
			++InputIdx;
		}

		// Copy out parameters
		TConstArrayView<FMidParam> OutParams = PopFront(/* in-out */ Params, Op.NumOutputs);
		uint64 NumOutputsFlat = CopyFlat(Outputs + OutputIdx, OutParams, In);
		check(NumOutputsFlat == In.CountFlat(OutParams));

		for (FOutParameter* OutIt = Outputs + OutputIdx; const FMidParam& Output : OutParams)
		{
			MatchesPerName& NameMatches = AllMatches[Output.Name.Idx];
			if (IsInjection(Output.Type))
			{
				FDecomposedTarget Injector = { ToMatchIdx(OpIdx), {}, EMatch::Op, 0, EAccess::SomeMembers, In.InnerMembers.NumItems(Output.InnerSlice), FlushAllOps };
				const FMidDecompositionRef Decomp = FindOrAddDecomposition(In, {Output.Name, Output.Type}, /* out */ NameMatches, NameMatches.Num());
				OutIt->Decomp = Decomp.Idx;
				OutIt->Injector = IntCastChecked<uint8>(Decomp.Routes.Injections.Num());
				Decomp.Routes.Injections.Add(FMidDecomposedTarget{Injector, Output.InnerSlice});
			}

			// Outputs are only given to the matches of later ops
			OutIt->MatchFrom = IntCastChecked<uint8>(NameMatches.Num());
			OutIt += In.CountFlat(MakeArrayView(&Output, 1));
		}

		// Copy FMidOp -> FOp
		OutOps[OpIdx] = {	.Function = Op.Function,
							.Outputs = { OutputIdx, IntCastChecked<uint8>(NumOutputsFlat) }, // OutputIdx needed even if empty
							.NumOptionalInputs = Op.NumOptionalInputs,
							.NumRequiredInputs = Op.NumRequiredInputs,
							.OptionalInputIdx = IntCastChecked<uint16>(OptionalInputIdx - Op.NumOptionalInputs) };

		OutputIdx += static_cast<uint32>(NumOutputsFlat);
	}
	check(OutputIdx == In.NumOutputsFlat);
	check(OptionalInputIdx == Out.NumOptionalInputs);

	// Copy each list of enumerators, wherever outputs use it
	static_assert(sizeof(*RecompJumps) == sizeof(*RecompIdIt), "Jump offset is relative to self and assumes jump offset and FEnumeratorId have same size");
	for (int32 RecompIdx = 0; RecompIdx < Out.NumRecompositions; ++RecompIdx)
	{
		const TConstArrayView<FEnumeratorId> Enumerators = In.InnerEnumerators.GetSlice(IntCastChecked<uint8>(RecompIdx + 1));
		RecompJumps[RecompIdx] = IntCastChecked<uint16>(reinterpret_cast<uint16*>(RecompIdIt) - &RecompJumps[RecompIdx]);
		MemcpyView(RecompIdIt, Enumerators);
		RecompIdIt += Enumerators.Num();
	}
	check(RecompIdIt == reinterpret_cast<FEnumeratorId*>(RecompJumps + Out.NumRecompositions) + In.InnerEnumerators.Items.Num());
	check(Out.GetOutputs() == AlignPtr<FOutParameter>(RecompIdIt));
	check(Out.GetOutputs() + In.NumOutputsFlat == GetOutputsEnd(Out)); // Test GetOutputsEnd()
	
	// Copy matches
	FMiniSlice* NameMatchIt = Out.NameMatches;
	FMemberMatch* Matches = const_cast<FMemberMatch*>(Out.GetMatches());
	uint32 MatchIdx = 0;
	for (const MatchesPerName& NameMatches : AllMatches)
	{
		MemcpyView(Matches + MatchIdx, NameMatches);
		new (NameMatchIt++) FMiniSlice(MatchIdx, NameMatches.Num());
		MatchIdx += NameMatches.Num(); 
	}
	check(MatchIdx == Out.NumMatches);
}

static void CopyOpsWithoutMatches(FVersionUpgrades& New, const FVersionUpgrades& Old)
{
	// Copy ops, decomposition pointers, optional inputs, recomposition jumps and enumerators. New might have more decompositions.
	// Todo: Increase ref-counts or clone internal decompositions
	check(New.NumOps == Old.NumOps && New.NumDecompositions >= Old.NumDecompositions && New.NumOptionalInputs == Old.NumOptionalInputs);
	check(New.NumRecompositions == Old.NumRecompositions && New.NumRecompositionIds == Old.NumRecompositionIds);
	MemcpyView(const_cast<FOp*>(New.GetOps()), ViewOps(Old));
	MemcpyView(const_cast<FDecompositionPtr*>(New.GetDecompositions()), ViewDecompositions(Old));
	MemcpyView(const_cast<FLooseParameter*>(New.GetOptionalInputs()), MakeArrayView(Old.GetOptionalInputs(), Old.NumOptionalInputs));
	// Jumps are relative and enumerators follow the jumps
	MemcpyView(const_cast<uint16*>(New.GetRecompJumps()), MakeArrayView(Old.GetRecompJumps(), Old.NumRecompositions + Old.NumRecompositionIds));

	// Copy outputs, which come after decomp targets
	FMemoryView OldOutputs(Old.GetOutputs(), GetOutputsEnd(Old));
	FMemoryView NewOutputs(New.GetOutputs(), GetOutputsEnd(New));
	check(OldOutputs.GetSize() == NewOutputs.GetSize());
	FMemory::Memcpy(const_cast<FOutParameter*>(New.GetOutputs()), OldOutputs.GetData(), OldOutputs.GetSize());
}

// Offsets depend on padding, which depend on the address. Allocate all versions at the same alignment.
inline constexpr uint32 VersionAlignment = 8;
static_assert(alignof(FOp) <= VersionAlignment && alignof(FDecompositionPtr) <= VersionAlignment && alignof(FVersionUpgrades) <= VersionAlignment);

static uint32 CalculateOutputsOffset(const FVersionUpgrades& In)
{
	check(IsAligned(&In, VersionAlignment));
	const FEnumeratorId* RecompIds = AlignPtr<FEnumeratorId>(In.GetRecompJumps() + In.NumRecompositions);
	// DecompTargets are aligned to Outputs so padding bytes might be placed at EarliestDecompTargets
	const FDecomposedTarget* EarliestDecompTargets = AlignPtr<FDecomposedTarget>(RecompIds + In.NumRecompositionIds);
	const FOutParameter* Outputs = AlignPtr<FOutParameter>(EarliestDecompTargets + In.Split.NumTargets + In.Split.NumInjectors);
	return IntCastChecked<uint32>((const uint8*)Outputs - (uint8*)&In);
}

static void CompileVersion(FVersionUpgrades& Out, const FOps& In)
{
	Out.NumNames = In.OwnerIndexer.Num();
	Out.NumMatches = static_cast<uint32>(In.NumMatches());
	Out.NumOps = IntCastChecked<uint16>(In.Ops.Num());
	Out.NumDecompositions = IntCastChecked<uint16>(In.CountDecompositions());
	Out.NumRecompositions = IntCastChecked<uint16>(In.NumRecompositions());
	Out.NumRecompositionIds = IntCastChecked<uint16>(In.NumRecompositionIds());
	Out.NumOptionalInputs = IntCastChecked<uint16>(In.NumOptionalInputs);
	Out.NumInjections = IntCastChecked<uint16>(In.NumInjections);
	Out.OutputsOffset = CalculateOutputsOffset(Out);

	CompileOps(Out, In);
}

static uint32 CalculateVersionUpgradesSize(const FOps& Ops)
{
	uint64 Out = offsetof(FVersionUpgrades, NameMatches) + Ops.OwnerIndexer.Num() * sizeof(FMiniSlice);
	Out = Align(Out + Ops.NumMatches() * sizeof(FMemberMatch), alignof(FMemberMatch));
	Out = Align(Out + Ops.Ops.Num() * sizeof(FOp), alignof(FOp));
	Out = Align(Out + Ops.CountDecompositions() * sizeof(FDecompositionPtr), alignof(FDecompositionPtr));
	Out = Align(Out + Ops.NumOptionalInputs * sizeof(FLooseParameter), alignof(FLooseParameter));
	Out = Align(Out + Ops.NumRecompositions() * sizeof(uint16), alignof(uint16));
	Out = Align(Out + Ops.NumRecompositionIds() * sizeof(FEnumeratorId), alignof(FEnumeratorId));
	static_assert(alignof(FOutParameter) >= alignof(FDecomposedTarget)); // Unlinked ops have no decomposed targets
	Out = Align(Out + Ops.NumOutputsFlat * sizeof(FOutParameter), alignof(FOutParameter));
	return IntCastChecked<uint32>(Out);
}

void FHistory::CompileStruct(TArrayView<FOpsPtr> AllOps)
{
	const FDeclId Id = FDeclId(AllOps[0]->Owner);
	const uint32 StructSize = sizeof(FStructUpgrades) + AllOps.Num() * sizeof(FVersionUpgrades*);

	uint64 VersionOffset = StructSize;
	TArray<uint32, TInlineAllocator<32>> VersionOffsets;
	for (const FOpsPtr& Ops : AllOps)
	{
		VersionOffset = Align(VersionOffset, VersionAlignment);
		VersionOffsets.Add(IntCastChecked<uint32>(VersionOffset));
		VersionOffset += CalculateVersionUpgradesSize(*Ops);
	}

	const FDebugPrinter Debug(Ids, LooseIds);
	checkf(!CompiledUpgrades.Contains(Id), TEXT("Upgrades of '%s' were recorded after its earlier upgrades were used. Record all versions of a struct before the first upgrade or erase its chronicles first."),
		*Debug.Print(Id));
	for (int32 Idx = 1; Idx < AllOps.Num(); ++Idx)
	{
		const FOps& Prior = *AllOps[Idx - 1];
		checkf(Prior.Version + 1 == AllOps[Idx]->Version, TEXT("Upgrades of '%s' have version %d and %d. Versions must be contiguous and recorded once."),
			*Debug.Print(Id), Prior.Version, AllOps[Idx]->Version);
		checkf(Prior.NextVersion && !Prior.Redirect, TEXT("Version %d of '%s' must end with a bump since version %d exists. Only the last version can be renamed."),
			Prior.Version, *Debug.Print(Id), Prior.Version + 1);
		checkf(Prior.Recorder == AllOps[Idx]->Recorder, TEXT("Versions of '%s' are recorded by the chronicles of both '%s' and '%s'. Record all versions of a struct in one place."),
			*Debug.Print(Id), *Debug.Print(FDeclId(Prior.Recorder)), *Debug.Print(FDeclId(AllOps[Idx]->Recorder)));
	}

	const FOps& Last = *AllOps.Last();
	const bool bRenamed = Last.Redirect && Last.Redirect.Get() != Id;
	FStructUpgrades Header = { .RenamedTo = bRenamed ? Last.Redirect : FOptionalDeclId(), .Recorder = Last.Recorder, .FirstVersion = AllOps[0]->Version, .NumVersions = IntCastChecked<uint16>(AllOps.Num()) };
	Header.FinalVersion = Last.NextVersion ? Last.NextVersion.Get() : Last.Version;
	if (const FStructDeclaration* Declared = Latest.Find(Id))
	{
		checkf(!Last.Redirect, TEXT("'%s' is renamed to '%s' but is still declared"), *Debug.Print(Id), *Debug.Print(Last.Redirect.Get()));
		checkf(Declared->Version == Header.FinalVersion, TEXT("'%s' is declared as version %d but its upgrades end at version %d"),
			*Debug.Print(Id), Declared->Version, Header.FinalVersion);
	}
	// Zeroed memory expected by CompileVersion
	static_assert(alignof(FStructUpgrades) == VersionAlignment);
	FStructUpgrades* Out = new (FMemory::MallocZeroed(IntCastChecked<uint32>(VersionOffset), alignof(FStructUpgrades))) FStructUpgrades(Header);

	for (int32 Idx = 0, Num = AllOps.Num(); Idx < Num; ++Idx)
	{
		FVersionUpgrades* Version = reinterpret_cast<FVersionUpgrades*>(reinterpret_cast<uint8*>(Out) + VersionOffsets[Idx]);
		Out->Versions[Idx] = Version;
		CompileVersion(*Version, *AllOps[Idx]);
	}
	
	CompiledUpgrades.Emplace(Id, Out);
}

static TArrayView<FOpsPtr> GrabOwnerRange(FOpsPtr*& It, FOpsPtr* End)
{
	FOpsPtr* First = It++;
	for (FStructId Owner = (**First).Owner; It != End && (**It).Owner == Owner; ++It);
	return MakeArrayView(First, static_cast<int32>(It - First));
}

// Compiled ops that are being linked. Inner structs are linked before the structs that extract from or inject into them.
struct FPendingOps
{
	TMap<FDeclId, TConstArrayView<FOpsPtr>> Structs; // All versions of a struct, contiguous and sorted

	const FOps* Find(FStructId Id, uint16 Version) const
	{
		const TConstArrayView<FOpsPtr>* Versions = Structs.Find(FDeclId(Id));
		const int32 Idx = Versions ? int32(Version) - int32((*Versions)[0]->Version) : INDEX_NONE;
		return Versions && Versions->IsValidIndex(Idx) ? (*Versions)[Idx].Get() : nullptr;
	}
};

// Chroniclers commit versions in any order. Group the versions of each struct, in the order structs were first committed, and sort them.
void FHistory::SortCommits()
{
	TMap<FDeclId, int32> OwnerOrder;
	for (const FOpsPtr& Ops : CommitQueue)
	{
		OwnerOrder.FindOrAdd(Ops->Owner, OwnerOrder.Num());
	}

	Algo::StableSort(CommitQueue, [&](const FOpsPtr& A, const FOpsPtr& B)
	{
		const int32 OrderA = OwnerOrder.FindChecked(A->Owner);
		const int32 OrderB = OwnerOrder.FindChecked(B->Owner);
		return OrderA != OrderB ? OrderA < OrderB : A->Version < B->Version;
	});
}

// A rename must lead to a version that can be upgraded and following renames must end
void FHistory::CheckRenames(const FPendingOps& Pending) const
{
	// A struct is compiled once, so new renames and the cycles they complete start at a pending struct
	const FDebugPrinter Debug(Ids, LooseIds);
	for (const TPair<FDeclId, TConstArrayView<FOpsPtr>>& Pair : Pending.Structs)
	{
		const FStructUpgrades& Renamed = *CompiledUpgrades.FindChecked(Pair.Key);
		const bool bLeadsSomewhere = !Renamed.RenamedTo || FindStep(GetSteps(*this), Renamed.RenamedTo.Get(), Renamed.FinalVersion).HasValue();
		checkf(bLeadsSomewhere, TEXT("'%s' is renamed to version %d of '%s', which is unknown or isn't among the versions of that struct"),
			*Debug.Print(Pair.Key), Renamed.FinalVersion, *Debug.Print(Renamed.RenamedTo.Get()));

		TArray<FDeclId, TInlineAllocator<8>> Visited = {Pair.Key};
		for (const FStructUpgrades* It = &Renamed; It && It->RenamedTo;)
		{
			const FDeclId To = It->RenamedTo.Get();
			checkf(!Visited.Contains(To), TEXT("Upgrades rename '%s' back to itself"), *Debug.Print(To));
			Visited.Add(To);
			const FStructUpgradesPtr* Next = CompiledUpgrades.Find(To);
			It = Next ? Next->Get() : nullptr;
		}
	}
}

void FHistory::Compile()
{
	SortCommits();
	if (CommitQueue.IsEmpty())
	{
		return;
	}

	FPendingOps Pending;
	for (FOpsPtr* It = CommitQueue.GetData(), *End = GetEnd(CommitQueue); It != End;)
	{
		TArrayView<FOpsPtr> AllVersions = GrabOwnerRange(/* in-out */ It, End);
		CompileStruct(AllVersions);
		Pending.Structs.Emplace(FDeclId(AllVersions[0]->Owner), AllVersions);
	}
	CheckRenames(Pending);

	for (FOpsPtr& Ops : CommitQueue)
	{
		Link(*Ops, Pending);
	}

	CommitQueue.Empty();
	CommitScratch.Reset();
}

////////////////////////////////////////////////////////////////////////////////////////////////

// Erase what the chronicles of a struct recorded, which can include upgrades of other structs, e.g. those renamed into it
void FHistory::Erase(FStructId Owner)
{
	// todo: track inverse link dependencies and drop/disable/whatever compiled upgrades linked against owner

	LatestSchemas.Cache.Remove(FDeclId(Owner));

	for (TMap<FDeclId, FStructUpgradesPtr>::TIterator It(CompiledUpgrades); It; ++It)
	{
		if (It->Value->Recorder == Owner)
		{
			It.RemoveCurrent();
		}
	}

	// Their memory is reused after the next compile, an open chronicler can have uncommitted ops in the same scratch memory
	CommitQueue.RemoveAll([Owner](const FOpsPtr& Ops) { return Ops->Recorder == Owner; });
}

////////////////////////////////////////////////////////////////////////////////////////////////

struct FNamedMatch
{
	FMemberMatch	Match;
	FParameterId	Name;
	uint16			OuterOp = 0;			// Op of the outermost struct that extracts or injects
	uint8			OldIdx = 0;				// Placed before this match of the inner's timeline, after all of them if MAX_uint8
	bool			bExtracts = false;		// The outer op waits for the inner ops that write the member. Set for a new decomposition if its first op extracts.
	bool			bInjects = false;		// The inner reader of the member waits for the outer op
	bool			bNestedAccess = false;	// An outermost op extracts from or injects into a member of the member. Isn't merged, only orders the op.
};

// @return whether a placed new match of a name comes before another one. When placed before the same old match, outermost ops run
//		   in add order and an op reads before it writes. It reads members via a decomposition before it extracts what remains.
static bool ComesFirst(const FNamedMatch& A, const FNamedMatch& B)
{
	static_assert(EMatch::Decomp < EMatch::Extract && EMatch::Extract < EMatch::Inject);
	return	A.OldIdx != B.OldIdx		? A.OldIdx < B.OldIdx :
			A.OuterOp != B.OuterOp		? A.OuterOp < B.OuterOp :
			A.bExtracts != B.bExtracts	? A.bExtracts :
										  A.Match.What < B.Match.What;
}

struct FNestedEnum
{
	uint16				DecompIdx;
	FEnumId				Id;
	FMidDecomposition	Routes;
};

// Plan for linking the upgrades of a struct member with the ops of an outermost struct version that extract from and inject into it.
// PlanLink() makes it, OrderOps() orders its ops and places its matches, Link() turns it into a linked copy of the member's upgrades.
// A member that a lower outer already linked is layered, the plan then adds to that link instead of to the member's own upgrades.
struct FLinkPlan
{
	FLooseParameter									Member;
	const FVersionUpgrades*							Inner = nullptr;		// The member's own upgrades or what a lower outer linked them into
	uint16											DecompIdx = 0;			// Among the decompositions of the outer it's linked into
	uint16											NumDecompositions = 0;	// Including new nested ones
	FDecomposedSplit								Split = {};
	TArray<FDecomposedTarget, TInlineAllocator<4>>	Targets;				// Extraction targets, then injectors. Those of lower outers first.
	TArray<FNamedMatch, TInlineAllocator<8>>		Matches;				// To merge with the inner's matches
	TArray<FLinkPlan>								Nested;					// Members of the member that the outermost ops extract from and inject into
	TArray<FNestedEnum>								NestedEnums;
	TArray<uint16>									FlushOrder;				// Empty unless ordered inner ops must be flushed out of add order

	FDeclId GetId() const		{ return Member.Type.InnermostId.Get().AsStructDeclId(); }
	int32 NumInnerOps() const	{ return Inner ? Inner->NumOps : 0; }
	bool IsLayered() const		{ return Inner && Inner->Split.NumTargets + Inner->Split.NumInjectors > 0; }

	TArrayView<FDecomposedTarget> GetExtractions()				{ return MakeArrayView(Targets).Left(Split.NumTargets); }
	TConstArrayView<FDecomposedTarget> GetExtractions() const	{ return MakeArrayView(Targets).Left(Split.NumTargets); }
	TConstArrayView<FDecomposedTarget> GetInjectors() const		{ return MakeArrayView(Targets).RightChop(Split.NumTargets); }

	// @return the plan for a member that the inner decomposes, if outermost ops extract from or inject into that member
	const FLinkPlan* FindNested(uint16 InnerDecompIdx) const
	{
		return Nested.FindByPredicate([InnerDecompIdx](const FLinkPlan& Plan) { return Plan.DecompIdx == InnerDecompIdx; });
	}
};

inline FMemberMatch MakeDecompMatch(FLooseType Decomposed, uint16 DecompIdx)
{
	return {ClearDecomposed(Decomposed), {.Decomp = DecompIdx}, {}, EMatch::Decomp};
}

// @return index of the decomposition of a member with a type, INDEX_NONE if it isn't decomposed
static int32 FindDecomposition(const FVersionUpgrades& Version, FLooseParameter Member)
{
	if (Member.Name.Idx < Version.NumNames)
	{
		const FLooseType Type = ClearDecomposed(Member.Type);
		for (FMemberMatch Match : ViewTimeline(Version, Member.Name))
		{
			if (Match.What == EMatch::Decomp && Match.Type.Compare(Type))
			{
				return Match.Dest.Decomp;
			}
		}
	}
	return INDEX_NONE;
}

FLinkPlan FHistory::PlanLink(const FPendingOps& Pending, FLooseParameter Member, const FMidDecomposition& Routes, const FOps& Ops, const FVersionUpgrades* Inner, uint16 DecompIdx)
{
	checkf((Inner ? Inner->Split.NumInjectors : 0) + Routes.Injections.Num() <= 64, TEXT("Only 64 ops can inject into the same member"));

	FLinkPlan Out = { .Member = Member, .Inner = Inner, .DecompIdx = DecompIdx };
	const bool bLayered = Out.IsLayered();
	const FDecomposedSplit Old = bLayered && Inner ? Inner->Split : FDecomposedSplit{ .LeaveSome = 1 };

	int32 NumExtracted = Old.TotalMembers;
	int32 NumInjected = Old.TotalInjected;
	uint16 NumDecomps = Inner ? Inner->NumDecompositions : 0;
	bool bLeaveSome = Old.LeaveSome;

	// Members of the member that outermost ops extract from or inject into
	struct FNestedRoutes
	{
		FLooseParameter		Member;
		FMidDecomposition	Routes;
		uint16				DecompIdx;
		int32				MatchIdx;	// INDEX_NONE if the inner or a lower outer already decomposes the member
	};
	TArray<FNestedRoutes, TInlineAllocator<2>> AllNested;
	auto FindOrAddNested = [&](FMidParam Listed, uint16 OuterOp) -> FNestedRoutes&
	{
		const FLooseParameter Key = {Listed.Name, Listed.Type};
		if (FNestedRoutes* Found = AllNested.FindByPredicate([Key](const FNestedRoutes& Nested) { return Nested.Member == Key; }))
		{
			return *Found;
		}

		const int32 Existing = Inner ? FindDecomposition(*Inner, Key) : INDEX_NONE;
		checkf(Existing != INDEX_NONE || NumDecomps < MAX_uint16, TEXT("Too many decomposed members"));
		FNestedRoutes& Nested = AllNested.Add_GetRef({ Key, {}, Existing == INDEX_NONE ? NumDecomps++ : static_cast<uint16>(Existing), INDEX_NONE });
		if (Existing == INDEX_NONE)
		{
			Nested.MatchIdx = Out.Matches.Num();
			Out.Matches.Add({MakeDecompMatch(Listed.Type, Nested.DecompIdx), Listed.Name, OuterOp});
		}
		return Nested;
	};

	// Adds a match that orders an outermost op that extracts from or injects into a member of the member
	auto OrderNested = [&](const FNestedRoutes& Nested, FMidParam Listed, uint16 OuterOp, bool bExtracts)
	{
		Out.Matches.Add({ .Match = MakeDecompMatch(Listed.Type, Nested.DecompIdx), .Name = Listed.Name, .OuterOp = OuterOp, .bExtracts = bExtracts, .bInjects = !bExtracts, .bNestedAccess = true });
		if (Nested.MatchIdx != INDEX_NONE)
		{
			// A new decomposition is placed where the first op to extract or inject wants it
			FNamedMatch& Decomp = Out.Matches[Nested.MatchIdx];
			if (OuterOp < Decomp.OuterOp || (OuterOp == Decomp.OuterOp && bExtracts))
			{
				Decomp.OuterOp = OuterOp;
				Decomp.bExtracts = bExtracts;
			}
		}
	};

	// Generate extract and inner decomposition matches
	Out.Targets.Append(bLayered ? ViewDecompTargets(*Inner) : TConstArrayView<FDecomposedTarget>());
	for (const FMidDecomposedTarget& Part : Routes.Extractions)
	{
		const uint8 TargetIdx = IntCastChecked<uint8>(Out.Targets.Num());
		const uint16 OuterOp = Part.Target.What == EMatch::Op ? Part.Target.Dest.Op : Part.OuterOp;
		for (FMidParam Listed : Ops.InnerMembers.GetSlice(Part.InnerSlice))
		{
			const FMatchIdx Dest = { .Extract = IntCastChecked<uint16>(NumExtracted++) };
			const FPartIdx Forwards = { .Target = TargetIdx };
			if (uint8 InnerSlice = Listed.InnerSlice)
			{
				uint16 NumMembers = Listed.Type.InnermostIsStruct() ? Ops.InnerMembers.NumItems(InnerSlice) : Ops.InnerEnumerators.NumItems(InnerSlice);
				FDecomposedTarget Target = { Dest, Forwards, EMatch::Extract, Listed.Type.OptionalParameter, Listed.Access, NumMembers, FlushAllOps };
				FNestedRoutes& Nested = FindOrAddNested(Listed, OuterOp);
				Nested.Routes.Extractions.Add(FMidDecomposedTarget{Target, InnerSlice, OuterOp});
				OrderNested(Nested, Listed, OuterOp, /* extracts */ true);
			}
			else
			{
				Out.Matches.Add({ .Match = {Listed.Type, Dest, Forwards, EMatch::Extract}, .Name = Listed.Name, .OuterOp = OuterOp, .bExtracts = true });
			}
		}

		bLeaveSome &= Part.Target.Access == EAccess::SomeMembers || Part.Target.Access == EAccess::CopySomeMembers;
		Out.Targets.Add(Part.Target);
	}
	const uint8 NumExtractions = IntCastChecked<uint8>(Out.Targets.Num());

	// Generate marks where injected members enter
	Out.Targets.Append(bLayered ? ViewInjectors(*Inner) : TConstArrayView<FDecomposedTarget>());
	for (const FMidDecomposedTarget& Part : Routes.Injections)
	{
		const uint8 Injector = IntCastChecked<uint8>(Out.Targets.Num() - NumExtractions);
		const uint16 OuterOp = Part.Target.What == EMatch::Op ? Part.Target.Dest.Op : Part.OuterOp;
		for (FMidParam Listed : Ops.InnerMembers.GetSlice(Part.InnerSlice))
		{
			const FMemberMatch Mark = {Listed.Type, {.Inject = IntCastChecked<uint16>(NumInjected++) }, {.Target = Injector}, EMatch::Inject};
			Out.Matches.Add({ .Match = Mark, .Name = Listed.Name, .OuterOp = OuterOp, .bInjects = true });

			// The mark of members that are injected into an inner struct of the inner just forwards them
			if (uint8 InnerSlice = Listed.InnerSlice)
			{
				checkf(IsInjection(Listed.Type), TEXT("Only whole members and members listed with ListSomeMembers() can be injected"));
				FDecomposedTarget Target = { Mark.Dest, {}, EMatch::Inject, 0, EAccess::SomeMembers, Ops.InnerMembers.NumItems(InnerSlice), FlushAllOps };
				FNestedRoutes& Nested = FindOrAddNested(Listed, OuterOp);
				Nested.Routes.Injections.Add(FMidDecomposedTarget{Target, InnerSlice, OuterOp});
				OrderNested(Nested, Listed, OuterOp, /* extracts */ false);
			}
		}

		Out.Targets.Add(Part.Target);
	}

	// Like an op of the member's own struct, an outermost op can't both write a whole member of the member and inject into it
	for (const FNamedMatch& Nested : Out.Matches)
	{
		const bool bAlsoWhole = Nested.bNestedAccess && Nested.bInjects && Out.Matches.ContainsByPredicate([&](const FNamedMatch& Mark)
			{ return Mark.Match.What == EMatch::Inject && Mark.OuterOp == Nested.OuterOp && Mark.Name == Nested.Name && SameChain(GetSteps(*this), Mark.Match.Type, Nested.Match.Type); });
		checkf(!bAlsoWhole, TEXT("An op of '%s' both injects a whole '%s' and injects into it. Inject the members as part of the whole struct."),
			*FDebugPrinter(Ids, LooseIds).Print(Ops.Owner), *FDebugPrinter(Ids, LooseIds).Print(Out.GetId(), Nested.Name));
	}

	Out.Split = {	.TotalMembers = IntCastChecked<uint16>(NumExtracted), .TotalInjected = IntCastChecked<uint16>(NumInjected),
					.NumTargets = NumExtractions, .NumInjectors = IntCastChecked<uint8>(Out.Targets.Num() - NumExtractions),
					.LeaveSome = bLeaveSome, .IsRange = Member.Type.IsRange() };
	Out.NumDecompositions = NumDecomps;

	// Link nested members with their own upgrades or with what the inner or a lower outer already linked them into
	for (FNestedRoutes& Nested : AllNested)
	{
		const FInnerId Id = Nested.Member.Type.InnermostId.Get();
		const bool bExisting = Nested.MatchIdx == INDEX_NONE;
		if (Nested.Member.Type.InnermostIsStruct())
		{
			const FVersionUpgrades* NestedInner = bExisting	? Inner->GetDecompositions()[Nested.DecompIdx].Struct
															: FindLinked(Id.AsStruct(), Nested.Member.Type.InnermostVersion, Pending);
			Out.Nested.Add(PlanLink(Pending, Nested.Member, Nested.Routes, Ops, NestedInner, Nested.DecompIdx));
		}
		else
		{
			checkf(!bExisting, TEXT("Extracting enumerators that the inner struct already extracts isn't implemented yet"));
			Out.NestedEnums.Add({Nested.DecompIdx, Id.AsEnum(), MoveTemp(Nested.Routes)});
		}
	}

	return Out;
}

////////////////////////////////////////////////////////////////////////////////////////////////

static FLooseType GetDispatchedType(FOutParameter Output)
{
	return IsDecomposed(Output.Type.InnermostType) ? ClearDecomposed(Output.Type) : Output.Type;
}

// Visit the version's own ops that a match gives values to, in add order
template<typename VisitType>
void VisitReaders(const FVersionUpgrades& Version, FMemberMatch Match, VisitType&& Visit)
{
	if (Match.What == EMatch::Op)
	{
		Visit(Match.Dest.Op);
	}
	else if (Match.What != EMatch::Decomp)
	{} // Read by an outer
	else if (Match.Type.InnermostIsStruct())
	{
		const FVersionUpgrades& Decomp = *Version.GetDecompositions()[Match.Dest.Decomp].Struct;
		TArray<uint16, TInlineAllocator<8>> Ops;
		for (FDecomposedTarget Target : ViewDecompTargets(Decomp)) // Injecting ops don't read the decomposed value
		{
			if (Target.What == EMatch::Op) // Else forwarded to an outer
			{
				Ops.AddUnique(Target.Dest.Op);
			}
		}
		Ops.Sort();
		for (uint16 Op : Ops)
		{
			Visit(Op);
		}
	}
	else if (const FDecomposedTarget Target = Version.GetDecompositions()[Match.Dest.Decomp].Enum->Target; Target.What == EMatch::Op)
	{
		Visit(Target.Dest.Op);
	}
}

// Visit the top-level outputs of all ops
template<typename VisitType>
void VisitOutputs(const FVersionUpgrades& Version, VisitType&& Visit)
{
	for (uint16 OpIdx = 0; OpIdx < Version.NumOps; ++OpIdx)
	{
		TConstArrayView<FOutParameter> Outputs = ViewOutputs(Version, Version.GetOps()[OpIdx]);
		while (Outputs.Num())
		{
			const FOutParameter& Output = Outputs[0]; // Not a copy, it is updated in place
			(void)PopOutput(/* in-out */ Outputs);
			Visit(OpIdx, Output);
		}
	}
}

static bool Emits(FSteps Steps, const FOutParameter& Output, FParameterId Name, FLooseType Type)
{
	return Output.Name == Name && !IsInjection(Output.Type) && Reaches(Steps, GetDispatchedType(Output), Type);
}

// @return the last op whose output can reach the decomposition of a struct member, i.e. emit the whole struct. NoOp if none.
static uint16 FindLastEmitter(FSteps Steps, const FVersionUpgrades& Outer, FParameterId Name, uint16 DecompIdx)
{
	const uint8 MatchIdx = FindMatch(Outer, Name, EMatch::Decomp, DecompIdx);
	const FLooseType Type = ViewTimeline(Outer, Name)[MatchIdx].Type;
	uint16 Out = NoOp;
	VisitOutputs(Outer, [&](uint16 Op, const FOutParameter& Output)
	{
		if (Emits(Steps, Output, Name, Type) && Output.MatchFrom <= MatchIdx)
		{
			Out = Op;
		}
	});
	return Out;
}

static FString DescribeOp(FDeclId Id, uint16 OpIdx, TConstArrayView<FParameterId> Inputs, TConstArrayView<FParameterId> Outputs, const FDebugPrinter& Debug)
{
	TStringBuilder<256> Out;
	Out << TEXT("op ") << OpIdx << TEXT(" of '") << Debug.Print(Id) << TEXT("' {");
	for (const FParameterId& Input : Inputs)
	{
		Out << (&Input == Inputs.GetData() ? TEXT("") : TEXT(", ")) << Debug.Print(Id, Input);
	}
	Out << TEXT("} -> {");
	for (const FParameterId& Output : Outputs)
	{
		Out << (&Output == Outputs.GetData() ? TEXT("") : TEXT(", ")) << Debug.Print(Id, Output);
	}
	Out << TEXT("}");
	return Out.ToString();
}

// Describe an op of a linked version
static FString DescribeOp(const FVersionUpgrades& Version, FDeclId Id, uint16 OpIdx, const FDebugPrinter& Debug)
{
	TArray<FParameterId, TInlineAllocator<8>> Inputs;
	for (uint32 NameIdx = 0; NameIdx < Version.NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		for (FMemberMatch Match : ViewTimeline(Version, Name))
		{
			VisitReaders(Version, Match, [&](uint16 Op) { if (Op == OpIdx) { Inputs.AddUnique(Name); } });
		}
	}

	TArray<FParameterId, TInlineAllocator<8>> Outputs;
	VisitOutputs(Version, [&](uint16 Op, const FOutParameter& Output) { if (Op == OpIdx) { Outputs.Add(Output.Name); } });

	return DescribeOp(Id, OpIdx, Inputs, Outputs, Debug);
}

// Describe an op of a version that is being linked
static FString DescribeOp(const FOps& Ops, uint16 OpIdx, const FDebugPrinter& Debug)
{
	TConstArrayView<FMidParam> Params = Ops.Parameters;
	for (FMidOp Earlier : MakeArrayView(Ops.Ops).Left(OpIdx))
	{
		(void)PopFront(/* in-out */ Params, Earlier.NumInputs() + Earlier.NumOutputs);
	}

	TArray<FParameterId, TInlineAllocator<8>> Inputs;
	for (FMidParam Input : PopFront(/* in-out */ Params, Ops.Ops[OpIdx].NumInputs()))
	{
		Inputs.Add(Input.Name);
	}

	TArray<FParameterId, TInlineAllocator<8>> Outputs;
	for (FMidParam Output : PopFront(/* in-out */ Params, Ops.Ops[OpIdx].NumOutputs))
	{
		Outputs.Add(Output.Name);
	}

	return DescribeOp(Ops.Owner, OpIdx, Inputs, Outputs, Debug);
}

////////////////////////////////////////////////////////////////////////////////////////////////

// Which ops must run or be flushed before which other ops, among the ops of an outermost struct and all inner structs linked with it
class FLinkedOpOrder
{
public:
	explicit FLinkedOpOrder(int32 NumOps)
	{
		Successors.SetNum(NumOps);
	}

	void Add(int32 Before, int32 After)
	{
		Successors[Before].AddUnique(After);
	}

	bool IsBefore(int32 Before, int32 After) const
	{
		TBitArray<> Visited(false, Successors.Num());
		TArray<int32, TInlineAllocator<32>> Unvisited = {Before};
		Visited[Before] = true;
		while (Unvisited.Num())
		{
			const int32 Op = Unvisited.Pop(EAllowShrinking::No);
			if (Op == After)
			{
				return true;
			}

			for (int32 Successor : Successors[Op])
			{
				if (!Visited[Successor])
				{
					Visited[Successor] = true;
					Unvisited.Add(Successor);
				}
			}
		}
		return false;
	}

	// Sorts ops, low op numbers come first when order allows
	// @return false if ops form a cycle, the sorted ops then exclude the cycle and its successors
	bool Sort(TArray<int32>& Out) const
	{
		const int32 Num = Successors.Num();
		TArray<int32> NumPredecessors;
		NumPredecessors.SetNumZeroed(Num);
		for (const FOpList& List : Successors)
		{
			for (int32 Successor : List)
			{
				++NumPredecessors[Successor];
			}
		}

		Out.Reset(Num);
		TBitArray<> Sorted(false, Num);
		while (Out.Num() < Num)
		{
			int32 Next = 0;
			for (; Next < Num && (Sorted[Next] || NumPredecessors[Next]); ++Next);
			if (Next == Num)
			{
				return false;
			}

			Sorted[Next] = true;
			Out.Add(Next);
			for (int32 Successor : Successors[Next])
			{
				--NumPredecessors[Successor];
			}
		}

		return true;
	}

private:
	using FOpList = TArray<int32, TInlineAllocator<4>>;
	TArray<FOpList> Successors;
};

// Inner ops that read or write the same member must keep their add order since values travel along a name's matches
static void OrderNamesakes(FLinkedOpOrder& Out, const FVersionUpgrades& Inner, int32 FirstInnerOp)
{
	TArray<TArray<uint16, TInlineAllocator<4>>> OpsPerName;
	OpsPerName.SetNum(Inner.NumNames);
	for (uint32 NameIdx = 0; NameIdx < Inner.NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		for (FMemberMatch Match : ViewTimeline(Inner, Name))
		{
			VisitReaders(Inner, Match, [&](uint16 Op) { OpsPerName[NameIdx].AddUnique(Op); });
		}
	}
	VisitOutputs(Inner, [&](uint16 Op, const FOutParameter& Output) { OpsPerName[Output.Name.Idx].AddUnique(Op); });

	for (TArray<uint16, TInlineAllocator<4>>& Ops : OpsPerName)
	{
		Ops.Sort();
		for (int32 Idx = 1; Idx < Ops.Num(); ++Idx)
		{
			Out.Add(FirstInnerOp + Ops[Idx - 1], FirstInnerOp + Ops[Idx]);
		}
	}
}

// The inner or a lower outer injects into some of the inner's own inner structs, without the outermost ops being involved.
// Such inner structs must be ordered and linked anew when the inner is, since their ops now also wait for outermost ops.
static void RelinkInjectedInners(FLinkPlan& Plan)
{
	for (uint32 NameIdx = 0; Plan.Inner && NameIdx < Plan.Inner->NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		for (FMemberMatch Match : ViewTimeline(*Plan.Inner, Name))
		{
			if (Match.What == EMatch::Decomp && Match.Type.InnermostIsStruct())
			{
				const uint16 DecompIdx = Match.Dest.Decomp;
				const FVersionUpgrades& Linked = *Plan.Inner->GetDecompositions()[DecompIdx].Struct;
				if (Linked.Split.NumInjectors && !Plan.FindNested(DecompIdx))
				{
					FLinkPlan& Nested = Plan.Nested.Add_GetRef({ .Member = {Name, MarkDecomposed(Match.Type)}, .Inner = &Linked, .DecompIdx = DecompIdx, .NumDecompositions = Linked.NumDecompositions, .Split = Linked.Split });
					Nested.Targets.Append(ViewAllTargets(Linked));
				}
			}
		}
	}
}

// An inner struct whose ops are ordered together with the ops of its outers
struct FOrderedLink
{
	FLinkPlan*		Plan;
	int32			Outer;		// Among ordered links, INDEX_NONE for members of the outermost struct
	int32			FirstOp;	// First inner op among all ordered ops
};

struct FOrderedLinks
{
	TArray<FOrderedLink>	Links;
	int32					FirstOutermostOp = 0;	// Among all ordered ops

	void Add(FLinkPlan& Plan, int32 Outer = INDEX_NONE)
	{
		const int32 Idx = Links.Add({&Plan, Outer, FirstOutermostOp});
		FirstOutermostOp += Plan.NumInnerOps();
		if (Plan.Split.NumInjectors)
		{
			RelinkInjectedInners(/* in-out */ Plan);
		}
		for (FLinkPlan& Nested : Plan.Nested)
		{
			Add(Nested, Idx);
		}
	}

	static FDecomposedTarget GetInjectorOf(const FLinkPlan& Plan, uint16 InjectIdx)
	{
		uint16 NumSkipped = 0;
		for (FDecomposedTarget Injector : Plan.GetInjectors())
		{
			NumSkipped += Injector.NumMembers;
			if (InjectIdx < NumSkipped)
			{
				return Injector;
			}
		}
		checkNoEntry();
		return {};
	}

	// @return the op that extracts or injects, which belongs to the direct outer or an outer it forwards to
	int32 GetOuterOp(int32 LinkIdx, FDecomposedTarget Target) const
	{
		const FOrderedLink& Inner = Links[LinkIdx];
		if (Target.What == EMatch::Op)
		{
			return (Inner.Outer == INDEX_NONE ? FirstOutermostOp : Links[Inner.Outer].FirstOp) + Target.Dest.Op;
		}

		// The direct outer forwards one of its own extracted or injected members
		const FLinkPlan& Outer = *Links[Inner.Outer].Plan;
		return GetOuterOp(Inner.Outer, Target.What == EMatch::Extract ? Outer.Targets[Target.Part.Target] : GetInjectorOf(Outer, Target.Dest.Inject));
	}

	// @return the ops that read values given to an inner match, they belong to the inner or to outers that read via the inner's targets
	TArray<int32, TInlineAllocator<2>> GetReaders(int32 LinkIdx, FMemberMatch Match) const
	{
		const FOrderedLink& Link = Links[LinkIdx];
		const FVersionUpgrades& Inner = *Link.Plan->Inner;
		TArray<int32, TInlineAllocator<2>> Out;
		if (Match.What == EMatch::Op)
		{
			Out.Add(Link.FirstOp + Match.Dest.Op);
		}
		else if (Match.What == EMatch::Extract)
		{
			Out.Add(GetOuterOp(LinkIdx, Link.Plan->Targets[Match.Part.Target]));
		}
		else if (Match.What == EMatch::Decomp)
		{
			// The ops that extract from the decomposed member: inner ops, lower outers and outermost ops
			const FLinkPlan* Nested = Link.Plan->FindNested(Match.Dest.Decomp);
			for (FDecomposedTarget Target : Nested ? Nested->GetExtractions() : ViewDecompTargets(Inner.GetDecompositions()[Match.Dest.Decomp], Match.Type))
			{
				Out.AddUnique(Target.What == EMatch::Op ? Link.FirstOp + Target.Dest.Op : GetOuterOp(LinkIdx, Link.Plan->Targets[Target.Part.Target]));
			}
		}
		return Out;
	}

	// @return the ops that inject into a member that an inner match decomposes: inner ops, lower outers and outermost ops.
	//		   They don't need the struct that is given to the match, it can arrive after they ran.
	TArray<int32, TInlineAllocator<2>> GetWriters(int32 LinkIdx, FMemberMatch Match) const
	{
		const FOrderedLink& Link = Links[LinkIdx];
		TArray<int32, TInlineAllocator<2>> Out;
		if (Match.What == EMatch::Decomp && Match.Type.InnermostIsStruct())
		{
			const FLinkPlan* Nested = Link.Plan->FindNested(Match.Dest.Decomp);
			for (FDecomposedTarget Injector : Nested ? Nested->GetInjectors() : ViewInjectors(*Link.Plan->Inner->GetDecompositions()[Match.Dest.Decomp].Struct))
			{
				Out.AddUnique(Injector.What == EMatch::Op ? Link.FirstOp + Injector.Dest.Op : GetOuterOp(LinkIdx, GetInjectorOf(*Link.Plan, Injector.Dest.Inject)));
			}
		}
		return Out;
	}
};

// A match that a value of some type can be given to and the ops that read it
struct FMatchReader
{
	uint8								MatchIdx;		// Among the name's matches
	TArray<int32, TInlineAllocator<2>>	Ops;			// Among all ordered ops
	TArray<int32, TInlineAllocator<2>>	Writers;		// Ops that inject into the member that the match decomposes
	bool								bTravelsOn;		// The value, or what remains of it, also reaches the next reader
};

using FMatchReaderArray = TArray<FMatchReader, TInlineAllocator<8>>;

// @return whether something remains of a member that an inner match decomposes, for the matches that follow.
//		   The outermost ops can take all of a member that only had some of its members extracted.
static bool LeavesSome(const FLinkPlan& Plan, FMemberMatch Decomp)
{
	if (Decomp.What != EMatch::Decomp || !Decomp.Type.InnermostIsStruct())
	{
		return false;
	}

	const FLinkPlan* Nested = Plan.FindNested(Decomp.Dest.Decomp);
	return Nested ? Nested->Split.LeaveSome : Plan.Inner->GetDecompositions()[Decomp.Dest.Decomp].Struct->Split.LeaveSome;
}

// Find the matches that a value of a type can be given to, as it is or once it has been upgraded into a later type
static void FindReaders(FMatchReaderArray& Out, FSteps Steps, const FOrderedLinks& Ordered, int32 LinkIdx, FParameterId Name, FLooseType Type)
{
	Out.Reset();
	const FLinkPlan& Plan = *Ordered.Links[LinkIdx].Plan;
	const FVersionUpgrades* Inner = Plan.Inner;
	if (Inner && Name.Idx < Inner->NumNames)
	{
		const TConstArrayView<FMemberMatch> Timeline = ViewTimeline(*Inner, Name);
		for (int32 Idx = 0; Idx < Timeline.Num(); ++Idx)
		{
			const FMemberMatch Match = Timeline[Idx];
			if (Match.What != EMatch::Inject && Reaches(Steps, Type, Match.Type))
			{
				const bool bCopies = Match.What == EMatch::Extract && Plan.Targets[Match.Part.Target].Access == EAccess::CopySomeMembers;
				Out.Add({static_cast<uint8>(Idx), Ordered.GetReaders(LinkIdx, Match), Ordered.GetWriters(LinkIdx, Match), bCopies || LeavesSome(Plan, Match)});
			}
		}
	}
}

// The readers that a value travels to wait for the op that writes it
// @param Readers	the first reader that can receive the value and the readers that follow it
static void OrderReaders(FLinkedOpOrder& Out, TConstArrayView<FMatchReader> Readers, int32 Writer)
{
	for (const FMatchReader& Reader : Readers)
	{
		for (int32 Op : Reader.Ops)
		{
			if (Op != Writer)
			{
				Out.Add(Writer, Op);
			}
		}
		if (!Reader.bTravelsOn)
		{
			break;
		}
	}
}

// An extracting op waits for the inner ops whose output can reach the extraction
// @param MatchUntil	index of the name's match that the extraction precedes or is, MAX_uint8 if it follows all matches.
//					Reached by op outputs that start scanning at or before it and by remains of structs decomposed before it.
static void OrderWriters(FLinkedOpOrder& Out, FSteps Steps, const FOrderedLink& Link, FLooseParameter Extracted, uint8 MatchUntil, int32 OuterOp)
{
	const FVersionUpgrades& Inner = *Link.Plan->Inner;
	VisitOutputs(Inner, [&](uint16 InnerOp, const FOutParameter& Output)
	{
		// What remains of an inner struct is dispatched to the matches that follow its decomposition once all injectors have closed
		const bool bInjects = IsInjection(Output.Type);
		const FLooseType Written = bInjects ? GetRemainsType(Steps, GetDispatchedType(Output)) : GetDispatchedType(Output);
		if (Output.Name == Extracted.Name && Reaches(Steps, Written, Extracted.Type) &&
			(bInjects ? FindMatch(Inner, Extracted.Name, EMatch::Decomp, Output.Decomp) < MatchUntil : Output.MatchFrom <= MatchUntil))
		{
			Out.Add(Link.FirstOp + InnerOp, OuterOp);
		}
	});
}

// Order inner ops and the ops of the outers that a lower outer already linked them with
static void OrderLinked(FLinkedOpOrder& Out, FSteps Steps, const FOrderedLinks& Ordered, int32 LinkIdx)
{
	const FOrderedLink& Link = Ordered.Links[LinkIdx];
	const FVersionUpgrades& Inner = *Link.Plan->Inner;
	FMatchReaderArray Readers;
	for (uint32 NameIdx = 0; NameIdx < Inner.NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		const TConstArrayView<FMemberMatch> Timeline = ViewTimeline(Inner, Name);
		for (int32 Idx = 0; Idx < Timeline.Num(); ++Idx)
		{
			const FMemberMatch Match = Timeline[Idx];
			if (Match.What == EMatch::Extract)
			{
				const int32 OuterOp = Ordered.GetOuterOp(LinkIdx, Link.Plan->Targets[Match.Part.Target]);
				OrderWriters(/* out */ Out, Steps, Link, {Name, Match.Type}, static_cast<uint8>(Idx), OuterOp);
			}
			else if (Match.What == EMatch::Inject)
			{
				const int32 OuterOp = Ordered.GetOuterOp(LinkIdx, Link.Plan->GetInjectors()[Match.Part.Target]);
				FindReaders(/* out */ Readers, Steps, Ordered, LinkIdx, Name, Match.Type);
				const int32 NumEarlier = static_cast<int32>(Algo::CountIf(Readers, [Idx](const FMatchReader& Reader) { return Reader.MatchIdx < Idx; }));
				OrderReaders(/* out */ Out, MakeArrayView(Readers).RightChop(NumEarlier), OuterOp);
			}
			else if (Match.What == EMatch::Decomp)
			{
				// Lower outers extract from and inject into the decomposed member via the inner's own targets.
				// They wait for inner ops that emit the member, and inner readers of what remains of it wait for them.
				const FDecompositionPtr Decomp = Inner.GetDecompositions()[Match.Dest.Decomp];
				for (FDecomposedTarget Target : ViewDecompTargets(Decomp, Match.Type))
				{
					if (Target.What == EMatch::Extract)
					{
						const int32 OuterOp = Ordered.GetOuterOp(LinkIdx, Link.Plan->Targets[Target.Part.Target]);
						OrderWriters(/* out */ Out, Steps, Link, {Name, Match.Type}, static_cast<uint8>(Idx), OuterOp);
					}
				}
				// Later readers only get what remains if something does, as its next type
				for (FDecomposedTarget Injector : LeavesSome(*Link.Plan, Match) ? ViewInjectors(*Decomp.Struct) : TConstArrayView<FDecomposedTarget>())
				{
					if (Injector.What == EMatch::Inject)
					{
						const int32 OuterOp = Ordered.GetOuterOp(LinkIdx, FOrderedLinks::GetInjectorOf(*Link.Plan, Injector.Dest.Inject));
						FindReaders(/* out */ Readers, Steps, Ordered, LinkIdx, Name, GetRemainsType(Steps, Match.Type));
						const int32 NumUntil = static_cast<int32>(Algo::CountIf(Readers, [Idx](const FMatchReader& Reader) { return Reader.MatchIdx <= Idx; }));
						OrderReaders(/* out */ Out, MakeArrayView(Readers).RightChop(NumUntil), OuterOp);
					}
				}
			}
		}
	}
}

// Describe one of the ordered ops
static FString DescribeOp(int32 Op, const FOrderedLinks& Ordered, const FOps& Outermost, const FDebugPrinter& Debug)
{
	if (Op >= Ordered.FirstOutermostOp)
	{
		return DescribeOp(Outermost, static_cast<uint16>(Op - Ordered.FirstOutermostOp), Debug);
	}

	const FOrderedLink& Link = *Algo::FindByPredicate(Ordered.Links, [Op](const FOrderedLink& Link) { return Op >= Link.FirstOp && Op < Link.FirstOp + Link.Plan->NumInnerOps(); });
	return DescribeOp(*Link.Plan->Inner, Link.Plan->GetId(), static_cast<uint16>(Op - Link.FirstOp), Debug);
}

// Decide where on a member's timeline an outermost op extracts or injects and order the op against the ops that
// write what it extracts and read what it injects
static void PlaceAccess(FLinkedOpOrder& Order, FSteps Steps, const FOrderedLinks& Ordered, int32 LinkIdx, FNamedMatch& Match, const FOps& Outermost, const FDebugPrinter& Debug)
{
	const FOrderedLink& Link = Ordered.Links[LinkIdx];
	const FVersionUpgrades* Inner = Link.Plan->Inner;
	const int32 OuterOp = Ordered.FirstOutermostOp + Match.OuterOp;
	const TConstArrayView<FMemberMatch> Timeline = Inner && Match.Name.Idx < Inner->NumNames ? ViewTimeline(*Inner, Match.Name) : TConstArrayView<FMemberMatch>();
	FMatchReaderArray Readers;
	FindReaders(/* out */ Readers, Steps, Ordered, LinkIdx, Match.Name, Match.Match.Type);

	// Find the first reader that follows the access and the last match that writers reach the access via
	int32 Reader = 0;
	uint8 MatchUntil = MAX_uint8;
	const FNamedMatch* Placed = nullptr;
	if (!Match.bNestedAccess)
	{
		// Outermost ops run in add order and an op reads before it writes. The access follows every match that its op reads from,
		// and that an op which its op waits for reads from or injects into. Ahead of the other matches an extraction takes the value
		// before they get it, and an injected value is given to them.
		auto Read = [&](int32 Op) { return Order.IsBefore(Op, OuterOp); };
		auto Wrote = [&](int32 Op) { return Op != OuterOp && Order.IsBefore(Op, OuterOp); };
		for (int32 Idx = 0; Idx < Readers.Num(); ++Idx)
		{
			if (Algo::AnyOf(Readers[Idx].Ops, Read) || Algo::AnyOf(Readers[Idx].Writers, Wrote))
			{
				Reader = Idx + 1;
			}
		}
		MatchUntil = Match.OldIdx = Reader < Readers.Num() ? Readers[Reader].MatchIdx : MAX_uint8;
	}
	else if (Placed = Algo::FindByPredicate(Link.Plan->Matches, [&](const FNamedMatch& New) { return !New.bNestedAccess && New.Name == Match.Name && New.Match.What == EMatch::Decomp && New.Match.Dest.Decomp == Match.Match.Dest.Decomp; }); Placed)
	{
		// The member of the member is accessed via a new decomposition, which the first op to access it has placed
		MatchUntil = Placed->OldIdx;
		Reader = static_cast<int32>(Algo::CountIf(Readers, [MatchUntil](const FMatchReader& Old) { return Old.MatchIdx < MatchUntil; }));
	}
	else
	{
		// The member of the member is accessed via a decomposition of the inner or a lower outer, later readers are given what remains
		for (; Reader < Readers.Num(); ++Reader)
		{
			const FMemberMatch Old = Timeline[Readers[Reader].MatchIdx];
			if (Old.What == EMatch::Decomp && Old.Dest.Decomp == Match.Match.Dest.Decomp)
			{
				MatchUntil = Readers[Reader++].MatchIdx;
				break;
			}
		}
	}

	if (Match.bExtracts && Inner)
	{
		OrderWriters(/* out */ Order, Steps, Link, {Match.Name, Match.Match.Type}, MatchUntil, OuterOp);

		// The extraction also waits for lower outers that inject values it can steal. What a lower outer injects into
		// a member of the member is part of what remains of that member, if anything does.
		for (int32 Idx = 0; Idx < Timeline.Num(); ++Idx)
		{
			const FMemberMatch Old = Timeline[Idx];
			if (Old.What != EMatch::Inject)
			{
				continue;
			}

			const bool bForwards = IsInjection(Old.Type);
			const FLooseType Forwarded = bForwards ? ClearDecomposed(Old.Type) : Old.Type;
			const int32 Source = bForwards ? Timeline.IndexOfByPredicate([&](FMemberMatch Decomp) { return Decomp.What == EMatch::Decomp && Decomp.Type.Compare(Forwarded); }) : Idx;
			const bool bLeaves = Source != INDEX_NONE && Source < MatchUntil && (!bForwards || LeavesSome(*Link.Plan, Timeline[Source]));
			if (bLeaves && Reaches(Steps, bForwards ? GetRemainsType(Steps, Forwarded) : Forwarded, Match.Match.Type))
			{
				Order.Add(Ordered.GetOuterOp(LinkIdx, Link.Plan->GetInjectors()[Old.Part.Target]), OuterOp);
			}
		}
	}

	// The readers that an injected value travels to wait for the op. A member of a member only has remains for them if nothing takes all of it.
	const FLinkPlan* NestedPlan = Match.bNestedAccess ? Link.Plan->FindNested(Match.Match.Dest.Decomp) : nullptr;
	const bool bLeaves = Match.bInjects && (!NestedPlan || NestedPlan->Split.LeaveSome);
	if (bLeaves)
	{
		OrderReaders(/* out */ Order, MakeArrayView(Readers).RightChop(Reader), OuterOp);
	}

	// A lower outer that replaces the member of the member, once what remains of it has travelled on, would discard what this op injects
	if (bLeaves && Match.bNestedAccess)
	{
		const FMatchReader* Taker = Algo::FindByPredicate(MakeArrayView(Readers).RightChop(Reader), [](const FMatchReader& Old) { return !Old.bTravelsOn; });
		for (int32 Idx = Placed ? Placed->OldIdx : MatchUntil + 1, End = Taker ? Taker->MatchIdx : Timeline.Num(); Idx < End; ++Idx)
		{
			const FMemberMatch Old = Timeline[Idx];
			checkf(Old.What != EMatch::Inject || !SameChain(Steps, Old.Type, Match.Match.Type), TEXT("%s injects into a '%s' that %s replaces afterwards. Inject the members as part of the replacing struct."),
				*DescribeOp(OuterOp, Ordered, Outermost, Debug), *Debug.Print(Link.Plan->GetId(), Match.Name),
				*DescribeOp(Ordered.GetOuterOp(LinkIdx, Link.Plan->GetInjectors()[Old.Part.Target]), Ordered, Outermost, Debug));
		}
	}

	// An outermost op that takes what remains of a member that this op injects into must wait for this op. An outermost op that replaces
	// the member waits for the ops that extract from it too. Later ops already wait, an earlier op can't, nor can this op
	// take what remains of what it injects into.
	for (const FNamedMatch& New : Link.Plan->Matches)
	{
		if (New.Name != Match.Name)
		{
			continue;
		}

		// Outermost ops access the member in add order and an op reads before it writes. Like a struct's own ops they must
		// access it as an earlier type first, what becomes of the member could otherwise reach an op that has already run.
		const bool bEarlier = New.OuterOp < Match.OuterOp || (New.OuterOp == Match.OuterOp && New.bExtracts && Match.bInjects);
		checkf(!bEarlier || !CanBecome(Steps, Match.Match.Type, New.Match.Type),
			TEXT("%s accesses '%s' as '%s' after %s accessed it as '%s', which the former is upgraded into. Access the earlier type first."),
			*DescribeOp(Outermost, Match.OuterOp, Debug), *Debug.Print(Link.Plan->GetId(), Match.Name), *Debug.Print(Match.Match.Type.WithoutMetadata()),
			*DescribeOp(Outermost, New.OuterOp, Debug), *Debug.Print(New.Match.Type.WithoutMetadata()));

		const bool bWhole = Match.bNestedAccess && !New.bNestedAccess && SameChain(Steps, New.Match.Type, Match.Match.Type);
		const bool bFollows = bWhole && (Placed ? ComesFirst(*Placed, New) : New.OldIdx > MatchUntil);
		checkf(!bFollows || New.Match.What != EMatch::Extract || !bLeaves || New.OuterOp > Match.OuterOp,
			TEXT("%s takes what remains of a '%s' that %s injects into. Take what remains in a later op."),
			*DescribeOp(Outermost, New.OuterOp, Debug), *Debug.Print(Link.Plan->GetId(), Match.Name), *DescribeOp(Outermost, Match.OuterOp, Debug));
		checkf(!bFollows || New.Match.What != EMatch::Inject || New.OuterOp >= Match.OuterOp,
			TEXT("%s replaces a '%s' that %s extracts from or injects into afterwards. Replace it in a later op or inject the members as part of the struct."),
			*DescribeOp(Outermost, New.OuterOp, Debug), *Debug.Print(Link.Plan->GetId(), Match.Name), *DescribeOp(Outermost, Match.OuterOp, Debug));
	}
}

// Describe the ops that couldn't be sorted because they form or follow a cycle
static FString DescribeUnsorted(TConstArrayView<int32> Sorted, const FOrderedLinks& Ordered, const FOps& Outermost, const FDebugPrinter& Debug)
{
	TBitArray<> IsSorted(false, Ordered.FirstOutermostOp + Outermost.Ops.Num());
	for (int32 Op : Sorted)
	{
		IsSorted[Op] = true;
	}

	TStringBuilder<1024> Out;
	for (int32 Op = IsSorted.Find(false); Op != INDEX_NONE; Op = IsSorted.FindFrom(false, Op + 1))
	{
		Out << TEXT("\n  ") << DescribeOp(Op, Ordered, Outermost, Debug);
	}
	return Out.ToString();
}

// Decide where on the inner member timelines the outermost ops extract and inject, and in what order ops must be flushed.
//
// Outer ops that inject into inner structs make inner ops wait for outer ops, while extractions make outer ops wait
// for inner ops. All ops are sorted into one order that the outer and inner upgraders follow when flushing,
// which guarantees that no op waits on a later op. Inner ops are flushed out of add order when needed.
static void OrderOps(TArrayView<FLinkPlan> Plans, FSteps Steps, const FOps& Outermost, const FDebugPrinter& Debug)
{
	// Number all ops, the ops of inner structs first so they sort before the outermost ops they don't wait for
	FOrderedLinks Ordered;
	for (FLinkPlan& Plan : Plans)
	{
		Ordered.Add(Plan);
	}
	const int32 FirstOutermostOp = Ordered.FirstOutermostOp;
	const int32 NumOps = FirstOutermostOp + Outermost.Ops.Num();

	// Outermost ops run in add order
	FLinkedOpOrder Order(NumOps);
	for (int32 OuterOp = FirstOutermostOp + 1; OuterOp < NumOps; ++OuterOp)
	{
		Order.Add(OuterOp - 1, OuterOp);
	}

	// An outermost op extracts, and places the new decompositions that it accesses first, before it injects
	struct FAccess
	{
		uint16	OuterOp;
		bool	bInjects;
		int32	LinkIdx;
		int32	MatchIdx;
	};
	TArray<FAccess> Accesses;
	for (int32 LinkIdx = 0; LinkIdx < Ordered.Links.Num(); ++LinkIdx)
	{
		const FOrderedLink& Link = Ordered.Links[LinkIdx];
		if (Link.Plan->Inner)
		{
			OrderNamesakes(/* out */ Order, *Link.Plan->Inner, Link.FirstOp);
			if (Link.Plan->IsLayered())
			{
				OrderLinked(/* out */ Order, Steps, Ordered, LinkIdx);
			}
		}

		for (int32 MatchIdx = 0; MatchIdx < Link.Plan->Matches.Num(); ++MatchIdx)
		{
			const FNamedMatch& Match = Link.Plan->Matches[MatchIdx];
			Accesses.Add({Match.OuterOp, Match.bInjects, LinkIdx, MatchIdx});
		}
	}

	// Place extractions and injections in the order outermost ops read and write
	Algo::StableSort(Accesses, [](FAccess A, FAccess B) { return A.OuterOp != B.OuterOp ? A.OuterOp < B.OuterOp : A.bInjects < B.bInjects; });
	auto Place = [&](FAccess Access)
	{
		FNamedMatch& Match = Ordered.Links[Access.LinkIdx].Plan->Matches[Access.MatchIdx];
		const uint8 OldIdx = Match.OldIdx;
		PlaceAccess(/* out */ Order, Steps, Ordered, Access.LinkIdx, /* in-out */ Match, Outermost, Debug);
		return Match.OldIdx != OldIdx;
	};
	for (int32 Idx = 0, Num = Accesses.Num(); Idx < Num;)
	{
		// Everything an op extracts is placed together, regardless of the order it lists members in. Each extraction makes
		// the op wait for inner writers, which can move its other extractions past more readers, never past fewer.
		const uint16 OuterOp = Accesses[Idx].OuterOp;
		int32 EndIdx = Idx;
		for (; EndIdx < Num && Accesses[EndIdx].OuterOp == OuterOp && !Accesses[EndIdx].bInjects; ++EndIdx);
		bool bMoved = false;
		for (int32 Pass = 0; Pass < 2 || bMoved; ++Pass) // The first pass makes the op wait, the second places by that
		{
			bMoved = false;
			for (FAccess Access : MakeArrayView(Accesses).Slice(Idx, EndIdx - Idx))
			{
				bMoved |= Place(Access);
			}
		}

		for (Idx = EndIdx; Idx < Num && Accesses[Idx].OuterOp == OuterOp && Accesses[Idx].bInjects; ++Idx)
		{
			(void)Place(Accesses[Idx]);
		}
	}

	TArray<int32> Sorted;
	const bool bSorted = Order.Sort(/* out */ Sorted);
	checkf(bSorted, TEXT("Upgrade ops of '%s' and the inner structs they inject into wait for each other. ")
		TEXT("Reorder the outer ops, extract or inject other members or use another inner version. Ops in or after the cycle: %s"),
		*Debug.Print(Outermost.Owner), *DescribeUnsorted(Sorted, Ordered, Outermost, Debug));

	// Tell inner upgraders what to flush before outer ops and in what order
	TArray<int32> Ranks;
	Ranks.SetNumUninitialized(NumOps);
	for (int32 Rank = 0; Rank < NumOps; ++Rank)
	{
		Ranks[Sorted[Rank]] = Rank;
	}

	for (int32 LinkIdx = 0; LinkIdx < Ordered.Links.Num(); ++LinkIdx)
	{
		const FOrderedLink& Link = Ordered.Links[LinkIdx];
		TArray<uint16>& FlushOrder = Link.Plan->FlushOrder;
		for (uint16 InnerOp = 0; InnerOp < Link.Plan->NumInnerOps(); ++InnerOp)
		{
			FlushOrder.Add(InnerOp);
		}
		Algo::SortBy(FlushOrder, [&](uint16 InnerOp) { return Ranks[Link.FirstOp + InnerOp]; });

		for (FDecomposedTarget& Target : Link.Plan->GetExtractions())
		{
			const int32 OuterRank = Ranks[Ordered.GetOuterOp(LinkIdx, Target)];
			Target.NumFlushes = IntCastChecked<uint16>(Algo::CountIf(FlushOrder, [&](uint16 InnerOp) { return Ranks[Link.FirstOp + InnerOp] < OuterRank; }));
		}

		if (Algo::IsSorted(FlushOrder))
		{
			FlushOrder.Empty();
		}
	}
}

// Check that outer ops only extract from and inject into an inner struct while it can be upgraded,
// which is after outer ops that emit the whole struct and before outer ops that take what remains of it.
// What remains has the next type and can be decomposed again as that type, which continues the same struct.
static void CheckRoutes(FSteps Steps, const FLinkPlan& Plan, TConstArrayView<FLinkPlan> Plans, const FVersionUpgrades& Outer, const FOps& Ops, const FDebugPrinter& Debug)
{
	check(!Plan.IsLayered()); // Only nested plans are layered. Plan.Inner is the member's own upgrades, so all targets belong to ops of Outer.
	const FParameterId Name = Plan.Member.Name;
	const FLooseType Type = ClearDecomposed(Plan.Member.Type);
	auto Continues = [&](const FLinkPlan& Earlier, const FLinkPlan& Later)
	{
		return &Earlier != &Later && Earlier.Member.Name == Later.Member.Name && Earlier.Split.LeaveSome &&
			Reaches(Steps, GetRemainsType(Steps, ClearDecomposed(Earlier.Member.Type)), ClearDecomposed(Later.Member.Type));
	};

	// Find the ops that extract and inject, also as earlier types, and the first op that takes all or what remains, also as later types
	uint16 FirstRoute = NoOp;
	uint16 LastRoute = 0;
	uint16 FirstTaker = NoOp;
	for (const FLinkPlan& Other : Plans)
	{
		for (FDecomposedTarget Target : &Other == &Plan || Continues(Other, Plan) ? MakeArrayView(Other.Targets) : TConstArrayView<FDecomposedTarget>())
		{
			FirstRoute = FMath::Min(FirstRoute, Target.Dest.Op);
			LastRoute = FMath::Max(LastRoute, Target.Dest.Op);
		}
		// Listing all members takes the struct, and so does extracting from what remains of it as a later type
		const bool bSame = &Other == &Plan;
		for (FDecomposedTarget Target : bSame ? MakeArrayView(Other.Targets) : Continues(Plan, Other) ? Other.GetExtractions() : TConstArrayView<FDecomposedTarget>())
		{
			FirstTaker = !bSame || Target.Access == EAccess::AllMembers ? FMath::Min(FirstTaker, Target.Dest.Op) : FirstTaker;
		}
	}

	const uint8 DecompMatch = FindMatch(Outer, Name, EMatch::Decomp, Plan.DecompIdx);
	const FLooseType RemainsType = GetRemainsType(Steps, Type);
	for (FMemberMatch Match : Plan.Split.LeaveSome ? ViewTimeline(Outer, Name).RightChop(DecompMatch + 1) : TConstArrayView<FMemberMatch>())
	{
		// What remains, if anything, reaches the ops that take the whole member
		if (Match.What == EMatch::Op && Reaches(Steps, RemainsType, Match.Type))
		{
			FirstTaker = FMath::Min(FirstTaker, Match.Dest.Op);
		}
	}

	for (FDecomposedTarget Injector : Plan.GetInjectors())
	{
		checkf(Injector.Dest.Op < FirstTaker, TEXT("%s injects into '%s' after %s takes what remains of it. Reorder the ops or bump the version."),
			*DescribeOp(Ops, Injector.Dest.Op, Debug), *Debug.Print(Ops.Owner, Name), *DescribeOp(Ops, FirstTaker, Debug));
	}

	VisitOutputs(Outer, [&](uint16 Op, const FOutParameter& Output)
	{
		if (Output.Name != Name || IsInjection(Output.Type))
		{}
		else if (!Emits(Steps, Output, Name, Type))
		{
			// Not decomposed here. As a later stage of the same struct it ends up beside what remains.
			checkf(!Plan.Split.LeaveSome || FirstTaker <= Op || !SameChain(Steps, GetDispatchedType(Output), Type),
				TEXT("%s emits a whole '%s' as '%s' while other ops extract from or inject into it as '%s' and no earlier op takes what remains. Inject the members or take what remains first."),
				*DescribeOp(Ops, Op, Debug), *Debug.Print(Ops.Owner, Name), *Debug.Print(GetDispatchedType(Output).WithoutMetadata()), *Debug.Print(Type.WithoutMetadata()));
		}
		else if (Op >= FirstRoute)
		{
			checkf(Op >= LastRoute,
				TEXT("%s emits a whole '%s' between ops that extract from or inject into it. Inject the members, use another member name or bump the version."),
				*DescribeOp(Ops, Op, Debug), *Debug.Print(Ops.Owner, Name));
			checkf(FirstTaker <= Op,
				TEXT("%s emits a whole '%s' while earlier ops extract from or inject into another '%s' that no op takes. Inject the members or take what remains first."),
				*DescribeOp(Ops, Op, Debug), *Debug.Print(Ops.Owner, Name), *Debug.Print(Ops.Owner, Name));
			checkf(!Algo::FindByPredicate(Plan.GetInjectors(), [Op](FDecomposedTarget Injector) { return Injector.Dest.Op == Op; }),
				TEXT("%s both emits a whole '%s' and injects into it. Emit the injected members as part of the whole struct."),
				*DescribeOp(Ops, Op, Debug), *Debug.Print(Ops.Owner, Name));
		}
	});
}

////////////////////////////////////////////////////////////////////////////////////////////////

// @return a struct's own upgrades for a version, if any, after making sure they've been linked with its inner structs
const FVersionUpgrades* FHistory::FindLinked(FStructId Id, uint16 Version, const FPendingOps& Pending)
{
	const FStructUpgradesPtr* AllVersions = CompiledUpgrades.Find(FDeclId(Id));
	const FVersionUpgrades* Out = AllVersions ? FindVersion(**AllVersions, Version) : nullptr;
	if (const FOps* Ops = Out ? Pending.Find(Id, Version) : nullptr)
	{
		Link(*Ops, Pending);
	}
	return Out;
}

void FHistory::CheckTypes(const FOps& Ops, const FVersionUpgrades& Version) const
{
	const FDebugPrinter Debug(Ids, LooseIds);
	auto CheckKnown = [&](FLooseType Type)
	{
		if (Type.InnermostIsStruct() && Type.InnermostId)
		{
			const FStepOrMismatch Step = FindStep(GetSteps(*this), Type);
			checkf(Step.HasValue() || Step.GetError() != EMismatch::Future, TEXT("Upgrades of '%s' name '%s', which is later than the latest version of the struct"),
				*Debug.Print(Ops.Owner), *Debug.Print(Type.WithoutMetadata()));
		}
	};
	for (FMidParam Param : Ops.Parameters)
	{
		CheckKnown(Param.Type);
	}
	for (FMidParam Param : Ops.InnerMembers.Items)
	{
		CheckKnown(Param.Type);
	}
}

// Values only travel forward along the matches of a name, so a member must be accessed as an earlier type first.
// What remains of a member whose members were listed has the next type, so it can't be accessed as the listed type afterwards.
// @param Version is linked with its decomposed members
void FHistory::CheckTypeOrder(FDeclId Id, const FVersionUpgrades& Version) const
{
	const FDebugPrinter Debug(Ids, LooseIds);
	for (uint32 NameIdx = 0; NameIdx < Version.NumNames; ++NameIdx)
	{
		const FParameterId Name = {static_cast<uint16>(NameIdx)};
		const TConstArrayView<FMemberMatch> Timeline = ViewTimeline(Version, Name);
		for (int32 Later = 1; Later < Timeline.Num(); ++Later)
		{
			for (FMemberMatch Earlier : Timeline.Left(Later))
			{
				checkf(!CanBecome(GetSteps(*this), Timeline[Later].Type, Earlier.Type),
					TEXT("Ops access '%s' of '%s' as '%s' before they access it as '%s', which is upgraded into the former. Access the earlier type first."),
					*Debug.Print(Id, Name), *Debug.Print(Id), *Debug.Print(Earlier.Type.WithoutMetadata()), *Debug.Print(Timeline[Later].Type.WithoutMetadata()));

				// An injected whole member is fine, it replaces what remains
				const bool bListed = Earlier.What == EMatch::Decomp && Earlier.Type.InnermostIsStruct() && Timeline[Later].What != EMatch::Inject && Timeline[Later].Type.Compare(Earlier.Type);
				const FLooseType RemainsType = bListed ? GetRemainsType(GetSteps(*this), Earlier.Type) : Earlier.Type;
				checkf(!bListed || RemainsType.Compare(Earlier.Type) || !Version.GetDecompositions()[Earlier.Dest.Decomp].Struct->Split.LeaveSome,
					TEXT("Ops access '%s' of '%s' as '%s' after ops listed its members as that type. What remains of it has been upgraded, access it as '%s'."),
					*Debug.Print(Id, Name), *Debug.Print(Id), *Debug.Print(Earlier.Type.WithoutMetadata()), *Debug.Print(RemainsType.WithoutMetadata()));
			}
		}
	}
}

void FHistory::Link(const FOps& Ops, const FPendingOps& Pending)
{
	if (Ops.Linking == ELinking::Done)
	{
		return;
	}

	const FDebugPrinter Debug(Ids, LooseIds);
	checkf(Ops.Linking == ELinking::No, TEXT("Upgrades of '%s' extract from or inject into a member with the same type, recursive upgrades aren't supported"), *Debug.Print(Ops.Owner));
	Ops.Linking = ELinking::Ongoing;

	FStructUpgrades& CompiledVersions = *CompiledUpgrades.FindChecked(Ops.Owner).Get();
	const FVersionUpgrades& Outer = *GetVersion(CompiledVersions, Ops.Version);
	check(Outer.NumDecompositions == Ops.Links.Num());

	CheckTypes(Ops, Outer);

	TArray<FLinkPlan, TInlineAllocator<4>> StructPlans;
	for (const TPair<FLooseParameter, FMidDecomposition>& Pair : Ops.Links)
	{
		if (Pair.Key.Type.InnermostIsStruct())
		{
			const FStructId Id = Pair.Key.Type.InnermostId.Get().AsStruct();
			const uint16 DecompIdx = IntCastChecked<uint16>(Ops.Links.FindId(Pair.Key).AsInteger());
			StructPlans.Add(PlanLink(Pending, Pair.Key, Pair.Value, Ops, FindLinked(Id, Pair.Key.Type.InnermostVersion, Pending), DecompIdx));
		}
	}

	for (const FLinkPlan& Plan : StructPlans)
	{
		CheckRoutes(GetSteps(*this), Plan, StructPlans, Outer, Ops, Debug);
	}

	if (!StructPlans.IsEmpty())
	{
		OrderOps(StructPlans, GetSteps(*this), Ops, Debug);
	}

	FDecompositionPtr* DecompIt = const_cast<FDecompositionPtr*>(Outer.GetDecompositions());
	const FLinkPlan* StructIt = StructPlans.GetData();
	for (const TPair<FLooseParameter, FMidDecomposition>& Pair : Ops.Links)
	{
		*DecompIt++ = Pair.Key.Type.InnermostIsStruct()	? FDecompositionPtr{ .Struct = Link(*StructIt++, Ops, Outer) }
														: FDecompositionPtr{ .Enum = Link(Pair.Key.Type.InnermostId.Get().AsEnum(), Pair.Value.Extractions, Ops) };
	}

	CheckTypeOrder(Ops.Owner, Outer);
	Ops.Linking = ELinking::Done;
}

// Helps merge/link base upgrade matches with the extract matches and injection marks of the decomposition being linked in
struct FMatchWriter
{
	uint32						NameIdx = 0;
	uint32						MatchIdx = 0;
	TArrayView<FMiniSlice>		NewSlices;
	TArrayView<FMemberMatch>	NewMatches;

	FMatchWriter(FVersionUpgrades& New)
	: NewSlices(New.NameMatches, New.NumNames)
	, NewMatches(const_cast<FMemberMatch*>(New.GetMatches()), New.NumMatches)
	{}

	~FMatchWriter()
	{
		check(MatchIdx == NewMatches.Num());
		check(NameIdx == static_cast<uint32>(NewSlices.Num()));
	}

	// Copy old matches of the names before a name
	void Append(TConstArrayView<FMiniSlice> OldSlices, TConstArrayView<FMemberMatch> OldMatches, uint32 UntilName)
	{
		for (; NameIdx < UntilName; ++NameIdx)
		{
			const FMiniSlice OldSlice = NameIdx < static_cast<uint32>(OldSlices.Num()) ? OldSlices[NameIdx] : FMiniSlice(0, 0);
			NewSlices[NameIdx] = { MatchIdx, OldSlice.Num };
			Push(OldMatches.Slice(OldSlice.Idx, OldSlice.Num));
		}
	}

	// Place new matches among the old matches of a name
	// @param OutPlacements	old match indices that new matches were placed before, sorted
	void Merge(TConstArrayView<FNamedMatch> Namesakes, TConstArrayView<FMemberMatch> Old, TArray<uint8, TInlineAllocator<8>>& OutPlacements)
	{
		check(NameIdx == Namesakes[0].Name.Idx);

		NewSlices[NameIdx++] = { MatchIdx, IntCastChecked<uint8>(Namesakes.Num() + Old.Num()) };

		TArray<const FNamedMatch*, TInlineAllocator<16>> Sorted;
		for (const FNamedMatch& New : Namesakes)
		{
			Sorted.Add(&New);
		}
		Algo::StableSort(Sorted, [](const FNamedMatch* A, const FNamedMatch* B) { return ComesFirst(*A, *B); });

		// Place each new match before the old match that was chosen for it
		int32 OldIdx = 0;
		for (const FNamedMatch* New : Sorted)
		{
			const int32 NextIdx = FMath::Min<int32>(New->OldIdx, Old.Num());
			Push(Old.Slice(OldIdx, NextIdx - OldIdx));
			OldIdx = NextIdx;
			Push(New->Match);
			OutPlacements.Add(IntCastChecked<uint8>(OldIdx));
		}
		Push(Old.Slice(OldIdx, Old.Num() - OldIdx));
	}

	void Push(TConstArrayView<FMemberMatch> Matches)
	{
		for (FMemberMatch Match : Matches)
		{
			Push(Match);
		}
	}

	void Push(FMemberMatch Match)
	{
		NewMatches[MatchIdx++] = Match;
	}
};

static TConstArrayView<FNamedMatch> PopFrontNamesakes(TConstArrayView<FNamedMatch>& Matches)
{
	int32 Num = 1;
	while (Num < Matches.Num() && Matches[Num].Name == Matches[0].Name)
	{
		++Num;
	}
	return PopFront(/* in-out */ Matches, Num);
}

// Per name index, the old match indices that new matches were placed before
using FMatchPlacements = TMap<uint16, TArray<uint8, TInlineAllocator<8>>>;

static void LinkMatches(FVersionUpgrades& New, const FVersionUpgrades* Old, /* sorted by name */ TConstArrayView<FNamedMatch> Routes, FMatchPlacements& OutPlacements)
{
	const TConstArrayView<FMiniSlice> OldSlices = Old ? ViewNameMatches(*Old) : TConstArrayView<FMiniSlice>();
	const TConstArrayView<FMemberMatch> OldMatches = Old ? ViewMatches(*Old) : TConstArrayView<FMemberMatch>();

	FMatchWriter Out(New);
	while (Routes.Num())
	{
		const uint16 Name = Routes[0].Name.Idx;
		Out.Append(OldSlices, OldMatches, Name);
		const FMiniSlice OldSlice = Name < OldSlices.Num() ? OldSlices[Name] : FMiniSlice(0, 0);
		Out.Merge(PopFrontNamesakes(/* in-out */ Routes), OldMatches.Slice(OldSlice.Idx, OldSlice.Num), /* out */ OutPlacements.Add(Name));
	}

	Out.Append(OldSlices, OldMatches, New.NumNames);
}

// Outputs of inner ops must also scan the new matches that were placed before the first old match they scan
static void ShiftMatchFrom(FVersionUpgrades& Version, const FMatchPlacements& Placements)
{
	VisitOutputs(Version, [&](uint16, const FOutParameter& Output)
	{
		if (const TArray<uint8, TInlineAllocator<8>>* Placed = Placements.Find(Output.Name.Idx))
		{
			const int64 NumSkipped = Algo::CountIf(*Placed, [&](uint8 OldIdx) { return OldIdx < Output.MatchFrom; });
			const_cast<FOutParameter&>(Output).MatchFrom = IntCastChecked<uint8>(Output.MatchFrom + NumSkipped);
		}
	});
}

static FVersionUpgrades* NewVersionUpgrades(const FVersionUpgrades& InHeader, uint32 NumOutputs, bool bFlushOrder)
{
	alignas(VersionAlignment) FVersionUpgrades Header = {};
	FMemory::Memcpy(&Header, &InHeader, sizeof(Header));
	Header.OutputsOffset = CalculateOutputsOffset(Header);
	uint64 Size = Header.OutputsOffset + NumOutputs * sizeof(FOutParameter);
	Header.FlushOrderOffset = bFlushOrder ? IntCastChecked<uint32>(Align(Size, alignof(uint16))) : 0;
	Size = bFlushOrder ? Header.FlushOrderOffset + Header.NumOps * sizeof(uint16) : Size;
	return new (FMemory::MallocZeroed(IntCastChecked<uint32>(Size), VersionAlignment)) FVersionUpgrades{Header};
}

// @param Outer		the upgrades that the member's upgrades are linked into and that decompose the member
const FVersionUpgrades* FHistory::Link(const FLinkPlan& Plan, const FOps& Ops, const FVersionUpgrades& Outer)
{
	// Sort matches in name order to ease LinkMatches implementation
	TArray<FNamedMatch> Matches = Plan.Matches.FilterByPredicate([](const FNamedMatch& Match) { return !Match.bNestedAccess; });
	Algo::StableSort(Matches, [](const FNamedMatch& A, const FNamedMatch& B) { return A.Name.Idx < B.Name.Idx; });

	// Allocate and initialize FVersionUpgrades header and body, fuse with existing upgrades if any
	const FVersionUpgrades* Old = Plan.Inner;
	FVersionUpgrades Header = {};
	if (Old)
	{
		FMemory::Memcpy(&Header, Old, sizeof(Header));
	}
	Header.NumNames = FMath::Max(Header.NumNames, LooseIds.Get(Plan.GetId()).Num()); // Outer might have indexed new names
	Header.NumMatches += Matches.Num();
	Header.NumDecompositions = Plan.NumDecompositions;
	Header.Split = Plan.Split;
	Header.Split.LastEmitter = FindLastEmitter(GetSteps(*this), Outer, Plan.Member.Name, Plan.DecompIdx);

	const TConstArrayView<uint16> FlushOrder = Plan.FlushOrder; // The ops were ordered anew, also those that a lower outer ordered
	const uint32 NumOutputs = Old ? IntCastChecked<uint32>(GetOutputsEnd(*Old) - Old->GetOutputs()) : 0;
	FVersionUpgrades* New = NewVersionUpgrades(Header, NumOutputs, FlushOrder.Num() > 0);

	FMatchPlacements Placements;
	LinkMatches(/* out */ *New, Old, Matches, /* out */ Placements);
	if (Old)
	{
		CopyOpsWithoutMatches(/* out */ *New, *Old);
		ShiftMatchFrom(/* in-out */ *New, Placements);
	}

	MemcpyView(const_cast<FDecomposedTarget*>(New->GetDecompTargets()), Plan.Targets);
	if (FlushOrder.Num())
	{
		check(FlushOrder.Num() == New->NumOps);
		MemcpyView(const_cast<uint16*>(New->GetFlushOrder()), FlushOrder);
	}

	// Finally link deeply nested member/enumerator lists, they might replace what a lower outer linked
	FDecompositionPtr* Decomps = const_cast<FDecompositionPtr*>(New->GetDecompositions());
	for (const FLinkPlan& Nested : Plan.Nested)
	{
		Decomps[Nested.DecompIdx] = { .Struct = Link(Nested, Ops, *New) };
	}
	for (const FNestedEnum& Nested : Plan.NestedEnums)
	{
		Decomps[Nested.DecompIdx] = { .Enum = Link(Nested.Id, Nested.Routes.Extractions, Ops) };
	}

	CheckTypeOrder(Plan.GetId(), *New);

	// Todo: Ownership / memory leak
	return New;
}

const FEnumDecomposition* FHistory::Link(FEnumId Id, TConstArrayView<FMidDecomposedTarget> Targets, const FOps& Ops)
{
	checkf(Targets.Num() == 1, TEXT("Decomposing enums into multiple parts not implemented yet"));
	checkf(Targets[0].Target.Access == EAccess::AllMembers, TEXT("ListEnumeratorsToCopy/ListFlagsToCopy/ListSomeFlags not implemented yet"));
	TConstArrayView<FEnumeratorId> Inners = Ops.InnerEnumerators.GetSlice(Targets[0].InnerSlice);
	// Todo: Ownership / memory leak
	return new FEnumDecomposition{ .InputOrder = CreateInputOrder(Inners), .LeaveSome = 0, .NumTargets = 1, .Target = Targets[0].Target };
}

////////////////////////////////////////////////////////////////////////////////////////////////

FHistoryPtr MakeHistory(IDeclarations& Latest, FLiteralIndexerBase& Ids)
{
	return FHistoryPtr(new FHistory{Latest, {}, Ids, Latest});
}

void FHistoryDeleter::operator()(FHistory* Ptr) const
{
	delete Ptr;
}

void EraseChroniclesOf(FHistory& History, FStructId Owner)
{
	History.Erase(Owner);
}

////////////////////////////////////////////////////////////////////////////////////////////////

IOps* FChronicles::CreateVersion(FTypename Struct, uint16 Ver)
{
	FDeclId Id(IndexStructId(History.Ids, Struct));
	return new (History.CommitScratch) FOps(Id, Ver, History, Owner);
}

void FChronicles::CommitVersion(IOps* InOps)
{
	History.CommitQueue.Emplace(static_cast<FOps*>(InOps));
}

}} // namespace Ness::Upgrade