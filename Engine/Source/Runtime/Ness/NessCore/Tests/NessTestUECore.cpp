// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_TESTS && !defined(PLATFORM_COMPILER_IWYU)

#include "NessBuildSchema.h"
#include "NessCtti.h"
#include "NessIndex.h"
#include "NessInternalBuild.h"
#include "NessInternalDiff.h"
#include "NessInternalFormat.h"
#include "NessInternalParse.h"
#include "NessInternalPrint.h"
#include "NessInternalRead.h"
#include "NessInternalTest.h"
#include "NessDiff.h"
#include "NessLoad.h"
#include "NessMount.h"
#include "NessRead.h"
#include "NessSave.h"
#include "NessVisualize.h"
#include "NessWrite.h"
#include "NessBindMember.h"
#include "NessBindUECore.h"
#include "Algo/Compare.h"
#include "Containers/StringConv.h"
#include "Containers/StringView.h"
#include "Containers/Map.h"
#include "Logging/LogMacros.h"
#include "Math/Transform.h"
#include "Templates/UnrealTemplate.h"
#include "Tests/TestHarnessAdapter.h"

DEFINE_LOG_CATEGORY_STATIC(LogNessUeCoreTests, Log, All);

#if PLATFORM_COMPILER_CLANG
// Use the instantiation that NessBindUECore.cpp exports. In unity builds this file can see NessIdSet.inl, and would
// make a hidden one. The linker then hides the exported one too, and the Linux editor fails to start.
namespace Ness { extern template class NESSCORE_API TIdSet<UE::FSensitiveName>; }
#endif

namespace Ness::Test
{
using Ness::UE::FSensitiveName;

#if NESS_WITH_TEXT
static void RoundtripText(const FBatchIds& BatchIds, TConstArrayView<FStructView> Objects, ESchemaFormat Format);
static void PrintLoadStruct(const FBatchIds& BatchIds, FStructView StructView, int32 LoadIdx);
#else
static void RoundtripText(const FBatchIds&, TConstArrayView<FStructView>, ESchemaFormat) {}
static void PrintLoadStruct(const FBatchIds&, FStructView, int32) {}
#endif // NESS_WITH_TEXT

static TIdIndexer<FSensitiveName>	GNames;
static FDebugIds					GDebug(GNames);
static FEnumDeclarations			GEnums(GDebug);
static FPredeclarations				GPredeclarations;
static FSchemaBindings				GSchemas(GDebug, GPredeclarations);
static FCustomBindingsBottom		GCustoms(GDebug, GPredeclarations);
static FTestDefaultStructs			GDefaults;

struct FIds
{
	static FNameId					IndexName(FAnsiStringView Name)			{ return GNames.MakeName(FName(Name)); }
	static FMemberId				IndexMember(FAnsiStringView Name)		{ return GNames.NameMember(FName(Name)); }
	static FMemberId				IndexNumeral(uint16 Numeral)			{ return GNames.IndexMemberNumeral(Numeral); }
	static FNumeralSequence			IndexNumerals(uint32 N)					{ return GNames.IndexMemberNumerals(N); }
	static FConcreteTypenameId		IndexTypename(FAnsiStringView Name)		{ return GNames.NameType(FName(Name)); }
	static FConcreteTypenameId		IndexDecimal(uint64 Parameter)			{ return GNames.IndexTypenameDecimal(Parameter); }
	static FFlatScopeId				IndexScope(FAnsiStringView Name)		{ return GNames.NameScope(FName(Name)); }
	static FEnumId					IndexEnum(FType Type)					{ return GNames.IndexEnum(Type); }
	static FStructId				IndexStruct(FType Type)					{ return GNames.IndexStruct(Type); }
	template<class Typename>
	static inline FScopeId			GetOuterScope()							{ return NoId; }
	static FFlatScopeId 			IndexNamespace(FAnsiStringView Name)	{ return IndexScope(Name); }
	static FIdIndexerBase&			GetIndexer()							{ return GNames; }
};

////////////////////////////////////////////////////////////////////////////////////////////////

struct FDefaultRuntime
{
	using Ids = FIds;
	template<class T> using CustomBindings = TCustomBind<T>;

	static FEnumDeclarations&		GetEnums()			{ return GEnums; }
	static FPredeclarations&		GetPredeclarations(){ return GPredeclarations; }
	static FSchemaBindings&			GetSchemas()		{ return GSchemas; }
	static FCustomBindings&			GetCustoms()		{ return GCustoms; }
	static IDefaultStructs*			GetDefaults()		{ return &GDefaults; }
	static FTestDefaultStructs*		EditDefaults()		{ return &GDefaults; }
};

////////////////////////////////////////////////////////////////////////////////////////////////

template<typename Enum, EEnumMode Mode>
using TScopedDefaultEnumDeclaration = TScopedEnumDeclaration<Enum, Mode, FDefaultRuntime>;

template<class T>
using TScopedDefaultStructBinding = TScopedStructBinding<T, FDefaultRuntime>;

////////////////////////////////////////////////////////////////////////////////////////////////

struct FNameBinding final : ICustomBinding
{
	const FDualStructId	Id;
	const FMemberId		IdxName;
	TSet<FName>&		Names;

	explicit FNameBinding(TSet<FName>& InNames)
	: Id(IndexStruct<FIds, FName>())
	, IdxName(FIds::IndexMember("Idx"))
	, Names(InNames)
	{}

	FStructDeclarationPtr Declare() const
	{
		return Ness::Declare({Id, NoId, 0, EMemberPresence::RequireAll, {IdxName}, {Specify<int32>()}});
	}

	virtual void SaveCustom(FMemberBuilder& Dst, const void* Src, FBaseline, const FSaveContext& Ctx) const override
	{
		FSetElementId Idx = Names.Add(*static_cast<const FName*>(Src));
		Dst.Add(IdxName, Idx.AsInteger());
	}

	virtual void LoadCustom(void* Dst, FStructLoadView Src, ECustomLoadMethod) const override
	{
		FSetElementId Idx = FSetElementId::FromInteger(FMemberLoader(Src).GrabLeaf().AsS32());
		*static_cast<FName*>(Dst) = Names.Get(Idx);
	}

	virtual bool DiffCustom(const void* StructA, const void* StructB, const FBindContext&) const override
	{
		FName A = *static_cast<const FName*>(StructA);
		FName B = *static_cast<const FName*>(StructB);
		return !A.IsEqual(B, ENameCase::CaseSensitive);
	}
};

////////////////////////////////////////////////////////////////////////////////////////////////

class FBatchSaver
{
public:
	explicit FBatchSaver(const FCustomBindings& CustomBase);
	virtual ~FBatchSaver() {}

	template<class T>
	void						Save(T&& Object);
	template<class T>
	bool						SaveDelta(const T& Object, const T& Default);

	TArray64<uint8>				Write(TArray<FStructId>* OutMemoryIds) const;

	IDefaultStructs*			Defaults = nullptr;

private:
	using IdBuiltStructPair = TPair<FStructId, const FBuiltStruct*>;
	TArray<IdBuiltStructPair>	SavedObjects;
	TSet<FName>					SavedNames;
	FNameBinding				NameBinding;
	FCustomBindingsOverlay		Customs;
	mutable FScratchAllocator	Scratch;
};

FBatchSaver::FBatchSaver(const FCustomBindings& Underlay)
: NameBinding(SavedNames)
, Customs(Underlay)
{
	Customs.BindStruct(UpCast(NameBinding.Id), NameBinding, NameBinding.Declare(), {});
}

template<class T>
void FBatchSaver::Save(T&& Object) 
{
	FDualStructId Id = IndexStruct<FIds, std::remove_reference_t<T>>();
	SavedObjects.Emplace(Id, SaveStruct(&Object, Id, {FBindContext{{GSchemas, Customs}, GNoDynamicIds}, Scratch, Defaults}));
}

template<class T>
bool FBatchSaver::SaveDelta(const T& Object, const T& Default) 
{
	FDualStructId Id = IndexStruct<FIds, std::remove_reference_t<T>>();
	if (const FBuiltStruct* Delta = SaveStructDeltaIfDiff(&Object, FBaseline(&Default), Id, {FBindContext{{GSchemas, Customs}, GNoDynamicIds}, Scratch, Defaults}))
	{
		SavedObjects.Emplace(Id, MoveTemp(Delta));
		return true;
	}
	return false;
}

template<typename ArrayType>
void WriteNumAndArray(TArray64<uint8>& Out, const ArrayType& Items)
{
	WriteInt(Out, IntCastChecked<uint32>(Items.Num()));
	WriteArray(Out, Items);
}

template<typename T>
TConstArrayView<T> GrabNumAndArray(/* in-out */ FByteReader& It)
{
	uint32 Num = It.Grab<uint32>();
	return MakeArrayView(reinterpret_cast<const T*>(It.GrabBytes(Num * sizeof(T))), Num);
}

inline constexpr uint32 Magics[] = { 0xFEEDF00D, 0xABCD1234, 0xDADADAAA, 0x99887766, 0xF0F1F2F3 , 0x00112233};

TArray64<uint8> FBatchSaver::Write(TArray<FStructId>* OutMemoryIds) const
{
	ESchemaFormat Format = OutMemoryIds ? ESchemaFormat::InMemoryNames : ESchemaFormat::StableNames;

	// Build partial schemas
	const FBindDeclarations Types(GEnums, {GSchemas, Customs});
	FSchemasBuilder SchemaBuilders(GNames, Types,  Scratch, Format);
	for (const IdBuiltStructPair& Object : SavedObjects)
	{
		SchemaBuilders.NoteStructAndMembers(Object.Key, *Object.Value);
	}
	FBuiltSchemas Schemas = SchemaBuilders.Build();
	if (OutMemoryIds)
	{
		*OutMemoryIds = ExtractRuntimeIds(Schemas);
	}

	// Filter out declared but unused names and ids
	FWriter Writer(GNames, Types, Schemas, Format);
	TArray<FSensitiveName> UsedNames;
	UsedNames.Reserve(Writer.GetUsedNames().Num());
	for (FNameId Name : Writer.GetUsedNames())
	{
		UsedNames.Add(GNames.ResolveName(Name));
	}
	
	// Write ids. Just copying in-memory FNames, a stable format might use SaveNameBatch().
	TArray64<uint8> Out;
	WriteInt(Out, Magics[0]);
	WriteNumAndArray(Out, TArrayView<const FSensitiveName, int32>(UsedNames));

	// Write schemas
	WriteInt(Out, Magics[1]);
	WriteAlignmentPadding<uint32>(Out);
	TArray64<uint8> Tmp;
	Writer.WriteSchemas(/* Out */ Tmp);
	WriteNumAndArray(Out, TArrayView<const uint8, int64>(Tmp));
	Tmp.Reset();

	// Write objects
	WriteInt(Out, Magics[2]);
	for (const TPair<FStructId, const FBuiltStruct*>& Object : SavedObjects)
	{
		WriteInt(/* out */ Tmp, Magics[3]);
		WriteInt(/* out */ Tmp, Writer.GetWriteId(Object.Key).Get().Idx);
		Writer.WriteMembers(/* out */ Tmp, Object.Key, *Object.Value);
		WriteSkippableSlice(Out, Tmp);
		Tmp.Reset();
	}

	// Write object terminator
	WriteSkippableSlice(Out, TConstArrayView64<uint8>());
	WriteInt(Out, Magics[4]);
	
	// Write names
	WriteNumAndArray(Out, SavedNames.Array());
	WriteInt(Out, Magics[5]);
		
	return Out;
}

////////////////////////////////////////////////////////////////////////////////////////////////

class FStableNameBatchIds final : public FStableBatchIds
{
	TConstArrayView<FSensitiveName> Names;
public:
	FStableNameBatchIds(FSchemaBatchId Batch, TConstArrayView<FSensitiveName> InNames) : FStableBatchIds(Batch), Names(InNames) {}
	using FStableBatchIds::AppendString;

	virtual uint32				NumNames() const override							{ return static_cast<uint32>(Names.Num()); }
	virtual void				AppendString(FUtf8Builder& Out, FNameId Name) const override { Names[Name.Idx].AppendString(Out); }
};

class FTranslationBatchIds final : public FBatchIds
{
	FIdBinding Binding;
public:
	using FBatchIds::Resolve;
	using FBatchIds::AppendString;

	FTranslationBatchIds(FSchemaBatchId Batch, FIdBinding&& InBinding) : FBatchIds(Batch), Binding(InBinding) {}

	virtual uint32				NumNames() const override												{ return GNames.NumNames(); }
	virtual void				AppendString(FUtf8Builder& Out, FNameId Name) const override			{ Ness::AppendString(Out, GNames.ResolveName(Name)); }
	virtual void				AppendString(FUtf8Builder& Out, FTypenameId Typename) const override	{ GNames.AppendString(Out, Typename); }
	virtual void				AppendString(FUtf8Builder& Out, FScopeId Scope) const override			{ GNames.AppendString(Out, Scope); }

	virtual uint32				NumNestedScopes() const override					{ return static_cast<uint32>(Binding.NestedScopes.Num()); }
	virtual uint32				NumParametricTypes() const override					{ return static_cast<uint32>(Binding.ParametricTypes.Num()); }
	virtual FNestedScope		Resolve(FNestedScopeId Id) const override			{ return GNames.Resolve(Binding.Remap(Id)); }
	virtual FParametricTypeView	Resolve(FParametricTypeId Id) const override		{ return GNames.Resolve(Binding.Remap(Id)); }
};

////////////////////////////////////////////////////////////////////////////////////////////////

class FBatchLoader
{
public:
	FBatchLoader(FMemoryView Data, const FCustomBindings& Underlay, TConstArrayView<FStructId> InRuntimeIds)
	: NameBinding(LoadedNames)
	, Customs(Underlay)
	, Format(InRuntimeIds.IsEmpty() ? ESchemaFormat::StableNames : ESchemaFormat::InMemoryNames)
	{
		// Read ids
		FByteReader It(Data);
		CHECK(It.Grab<uint32>() == Magics[0]);
		Names = GrabNumAndArray<FSensitiveName>(It);
		CHECK(Names.IsEmpty() != InRuntimeIds.IsEmpty());
		
		// Read schemas
		CHECK(It.Grab<uint32>() == Magics[1]);
		It.SkipAlignmentPadding<uint32>();
		uint32 SchemasSize = It.Grab<uint32>();
		FMemoryView	SavedSchemasView = It.GrabSlice(SchemasSize);
		SavedSchemas = ValidateSchemas(SavedSchemasView);
		CHECK(It.Grab<uint32>() == Magics[2]);


		FSchemaBatchId Batch;
		TOptional<FIdTranslator> RuntimeIds;
		if (InRuntimeIds.IsEmpty())
		{
			// Bind saved ids to runtime ids, make new schemas with new ids and mount them
			RuntimeIds.Emplace(GNames, Names, *SavedSchemas);
			TranslatedSchemas = CreateTranslatedSchemas(*SavedSchemas, RuntimeIds->Translation);
			Batch = MountReadSchemas(TranslatedSchemas);
		}
		else
		{
			// Mount saved schemas as is
			Batch = MountReadSchemas(SavedSchemas);	

			TArray<FStructId> ExpectedRuntimeIds = IndexStructRuntimeIds(*SavedSchemas, GNames);
			check(EqualItems(ExpectedRuntimeIds, InRuntimeIds));
		}
		
		// Read objects
		while (uint64 NumBytes = It.GrabVarIntU())
		{	
			FByteReader ObjIt(It.GrabSlice(NumBytes));
			CHECK(ObjIt.Grab<uint32>() == Magics[3]);
			FStructSchemaId Schema = { ObjIt.Grab<uint32>() };
			Objects.Add(FStructView::Make({ Schema, Batch }, ObjIt, It.Peek()));
		}
		
		CHECK(It.Grab<uint32>() == Magics[4]);
		CHECK(!Objects.IsEmpty());

		// Read names and bind custom loader
		LoadedNames.Append(GrabNumAndArray<FName>(It));
		Customs.BindStruct(UpCast(NameBinding.Id), NameBinding, NameBinding.Declare(), {});
		CHECK(It.Grab<uint32>() == Magics[5]);

		// Finally create load plans
		TConstArrayView<FStructId> LoadStructIds = RuntimeIds ? RuntimeIds->Translation.GetStructIds(SavedSchemas->NumStructSchemas) : InRuntimeIds;
		Plans = CreateLoadPlans(Batch, {GSchemas, Customs}, LoadStructIds, Format);

		// Create BatchIds for the loading phase
		if (RuntimeIds)
		{
			LoadBatchIds = MakeUnique<FTranslationBatchIds>(Batch, MoveTemp(RuntimeIds->Translation));
		}
		else
		{
			LoadBatchIds = MakeUnique<FMemoryBatchIds>(Batch, GNames);
		}
	}

	~FBatchLoader()
	{
		CHECK(LoadIdx == Objects.Num()); // Test should load all saved objects
		Plans.Reset();
		UnmountReadSchemas(Objects[0].Schema.Batch);
		if (TranslatedSchemas)
		{
			DestroyTranslatedSchemas(TranslatedSchemas);
		}
	}

	void RoundtripText() const
	{
		if (Format == ESchemaFormat::StableNames)
		{
			// Mount and use the saved schemas rather than the translated load schemas
			// in order to verify that text roundtripping creates identical serialized ids.
			FSchemaBatchId Batch = MountReadSchemas(SavedSchemas);
			TArray<FStructView> StableObjects(Objects);
			for (FStructView& Struct : StableObjects)
			{
				Struct.Schema.Batch = Batch;
			}

			FStableNameBatchIds StableBatchIds(Batch, Names);
			Test::RoundtripText(StableBatchIds, StableObjects, Format);
			UnmountReadSchemas(Batch);
		}
		else
		{
			Test::RoundtripText(*LoadBatchIds, Objects, Format);
		}
	}

	template<class T>
	T Load()
	{
		T Out;
		LoadInto(Out);
		return MoveTemp(Out);
	}
	
	template<class T>
	T Load(const T& Original)
	{
		T Out = Original;
		LoadInto(Out);
		return MoveTemp(Out);
	}

	template<class T>
	void LoadInto(T& Out)
	{
		FStructView In = Objects[LoadIdx];
		PrintLoadStruct(*LoadBatchIds, In, LoadIdx);
		LoadStruct(&Out, In.Values, In.Schema.Id, *Plans);
		++LoadIdx;
	}

	// Constructs the type of the next object as if it was saved without members
	template<class T>
	T ConstructMemberless() const
	{
		alignas(T) uint8 Buffer[sizeof(T)];
		ConstructAndLoadStruct(Buffer, FStructView::MakeValues(FMemoryView()), Objects[LoadIdx].Schema.Id, *Plans);
		T* Tmp = reinterpret_cast<T*>(Buffer);
		ON_SCOPE_EXIT { Tmp->~T(); };
		return MoveTemp(*Tmp);
	}

	const FBatchIds&				GetBatchIds() { return *LoadBatchIds; }

private:
	const FSchemaBatch*				SavedSchemas;
	const FSchemaBatch*				TranslatedSchemas = nullptr;
	TConstArrayView<FSensitiveName>	Names;
	TSet<FName>						LoadedNames;
	FNameBinding					NameBinding;
	TUniquePtr<FBatchIds>			LoadBatchIds;
	FCustomBindingsOverlay			Customs;
	FLoadBatchPtr					Plans;
	TArray<FStructView>				Objects;
	int32							LoadIdx = 0;
	ESchemaFormat					Format;
};

static void Run(void (*Save)(FBatchSaver&), void (*Load)(FBatchLoader&), const FCustomBindings& Customs = GCustoms)
{
	for (ESchemaFormat Format : {ESchemaFormat::StableNames, ESchemaFormat::InMemoryNames})
	{
		TArray64<uint8> Data;
		TArray<FStructId> RuntimeIds;
		{
			FBatchSaver Batch(Customs);
			Save(Batch);
			Data = Batch.Write(Format == ESchemaFormat::InMemoryNames ? &RuntimeIds : nullptr);
		}

		FBatchLoader Batch(MakeMemoryView(Data), Customs, MakeArrayView(RuntimeIds));
		Batch.RoundtripText();
		Load(Batch);
	}
}

//////////////////////////////////////////////////////////////////////////

//struct FNestedStructs
//{
//	FPt Point;
//	FPt StaticPoints[2];
//};
//UE_REFLECT_STRUCT(FNestedStructs, Point, StaticPoints);
//
//struct FLeafRanges
//{
//	TArray<int32> IntArray;
//	TOptional<uint8> MaybeByte;
//	TUniquePtr<float> FloatPtr;
//	TSet<uint16> ShortSet;
//	TSparseArray<bool> SparseBools;
//};
//
//struct FSuper
//{
//	uint16 Pad;
//	bool A;
//};
//UE_REFLECT_STRUCT(FSuper, A);
//
//struct FSub : FSuper
//{
//	bool B;
//	uint32 Pad;
//};
//UE_REFLECT_SUBSTRUCT(FSub, FSuper, B);
//
//
//struct FSubs
//{
//	TArray<FSub> Subs;
//};

struct FInt { int32 X; };
NESS_REFLECT_STRUCT(Ness::Test, FInt, void, X);
static bool operator==(FInt A, FInt B) { return A.X == B.X; }
inline uint32 GetTypeHash(FInt I) { return ::GetTypeHash(I.X); }

// The anchor is the this pointer, some of its "partial"/"extended" members live in a header before it
struct FPartialAnchor
{
	int32 Own = 0;
	bool operator==(const FPartialAnchor&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FPartialAnchor);
struct FPartialMemory
{
	int32			Front = 0;
	TArray<int32>	FrontArray;
	FPartialAnchor	Anchor;
	bool operator==(const FPartialMemory&) const = default;
};

static FPartialMemory LoadPartialMemory(FBatchLoader& Batch, FPartialMemory Out = {})
{
	Batch.LoadInto(Out.Anchor);
	return Out;
}

struct FRecompiled
{
	int32			A = 0;
	int32			B = 0;
	TArray<int32>	C;
	bool operator==(const FRecompiled&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FRecompiled);

static void BindRecompiled(bool bNewLayout)
{
	const FDualStructId Id = IndexStruct<FIds, FRecompiled>();
	FMemberId Names[] = { FIds::IndexMember("A"), FIds::IndexMember("B"), FIds::IndexMember("C") };
	FMemberSpec Specs[3];
	FMemberBinding Members[] = {
		BindMember<int32, FDefaultRuntime>(bNewLayout ? offsetof(FRecompiled, B) : offsetof(FRecompiled, A), Specs[0]),
		BindMember<int32, FDefaultRuntime>(bNewLayout ? offsetof(FRecompiled, A) : offsetof(FRecompiled, B), Specs[1]),
		BindMember<TArray<int32>, FDefaultRuntime>(offsetof(FRecompiled, C), Specs[2]),
	};
	GSchemas.BindStruct(Id, Members, FStructSpec{Id, NoId, 0, EMemberPresence::AllowSparse, Names, Specs});
}

// No inner schemas; the array prevents a memcpy load plan
struct FIntAndArray
{
	int32			Value = 0;
	TArray<int32>	Values;
	bool operator==(const FIntAndArray&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FIntAndArray);

static void BindIntAndArray(FSplitStructId Id)
{
	FMemberId Names[] = { FIds::IndexMember("Value"), FIds::IndexMember("Values") };
	FMemberSpec Specs[2];
	FMemberBinding Members[] = {
		BindMember<int32, FDefaultRuntime>(offsetof(FIntAndArray, Value), Specs[0]),
		BindMember<TArray<int32>, FDefaultRuntime>(offsetof(FIntAndArray, Values), Specs[1]),
	};
	GSchemas.BindStruct(Id.BindId, Members, FStructSpec{Id.DeclId, NoId, 0, EMemberPresence::AllowSparse, Names, Specs});
}

static FStructId IndexSiblingStruct(FAnsiStringView Name)
{
	return FIds::IndexStruct({GNames.Resolve(FStructId(IndexStruct<FIds, FIntAndArray>())).Scope, FTypenameId(FIds::IndexTypename(Name))});
}

struct FLoweredMembers
{
	FIntAndArray			LoweredToDirect;	// Lowered to the FIntAndArray decl, which is also bound as itself
	FIntAndArray			LoweredOnly;		// Lowered to a decl that is never bound as itself
	bool operator==(const FLoweredMembers&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FLoweredMembers);

static void BindLoweredMembers(FSplitStructId LoweredToDirect, FSplitStructId LoweredOnly)
{
	const FDualStructId Id = IndexStruct<FIds, FLoweredMembers>();
	FMemberId Names[] = { FIds::IndexMember("LoweredToDirect"), FIds::IndexMember("LoweredOnly") };
	FMemberSpec Specs[2];
	FMemberBinding Members[] = { FMemberBinding(offsetof(FLoweredMembers, LoweredToDirect)), FMemberBinding(offsetof(FLoweredMembers, LoweredOnly)) };
	Members[0].InnermostType = BindInnerStruct(Members[0].InnermostId, Specs[0], LoweredToDirect);
	Members[1].InnermostType = BindInnerStruct(Members[1].InnermostId, Specs[1], LoweredOnly);
	GSchemas.BindStruct(Id, Members, FStructSpec{Id, NoId, 0, EMemberPresence::AllowSparse, Names, Specs});
}

enum class EFlat1 : int8 { A = -1, B = 3 };
enum class EFlat2 : uint8 { A, B };
enum class EFlag1 : uint8 { A = 2, B = 8, AB = 10 };
enum class EFlag2 : uint8 { A = 1, B = 2, AB = 3 };
NESS_REFLECT_ENUM(Ness::Test, EFlat1, A, B);
NESS_REFLECT_ENUM(Ness::Test, EFlat2, A, B);
NESS_REFLECT_ENUM(Ness::Test, EFlag1, A, B);
NESS_REFLECT_ENUM(Ness::Test, EFlag2, A, B);

struct FEnums
{
	EFlat1 Flat1;
	EFlat2 Flat2;
	EFlag1 Flag1;
	EFlag2 Flag2;

	friend bool operator==(FEnums, FEnums) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FEnums, void, Flat1, Flat2, Flag1, Flag2);

enum EByteFlat : int32 { EByteFlat_A = 1, EByteFlat_B = 3 };
enum EByteFlag : uint8 { EByteFlag_A = 2, EByteFlag_B = 8, EByteFlag_AB = 10 };
NESS_REFLECT_ENUM(Ness::Test, EByteFlat, EByteFlat_A, EByteFlat_B);
NESS_REFLECT_ENUM(Ness::Test, EByteFlag, EByteFlag_A, EByteFlag_B);

struct FEnumAsBytes
{
	// EByteFlat Flat; // Not allowed, EByteFlat would be saved as both 32-bit as itself and 8-bit via TEnumAsByte
	EByteFlag Flag;
	TEnumAsByte<EByteFlat> FlatAsByte;
	TEnumAsByte<EByteFlag> FlagAsByte;
	TArray<TEnumAsByte<EByteFlat>> FlatAsBytes;
	TOptional<TEnumAsByte<EByteFlag>> MaybeFlagAsByte;

	friend bool operator==(const FEnumAsBytes&, const FEnumAsBytes&) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FEnumAsBytes, void, Flag, FlatAsByte, FlagAsByte, FlatAsBytes, MaybeFlagAsByte);

struct FEnumAsByteContainers
{
	TSet<TEnumAsByte<EByteFlag>> AsByteSet;
	TSet<EByteFlag> Set;
	TSet<TEnumAsByte<EByteFlat>> WideAsByteSet;
	TMap<TEnumAsByte<EByteFlag>, TEnumAsByte<EByteFlat>> AsByteMap;
	TMap<EByteFlag, TEnumAsByte<EByteFlat>> Map;
};
NESS_REFLECT_STRUCT(Ness::Test, FEnumAsByteContainers, void, AsByteSet, Set, WideAsByteSet, AsByteMap, Map);

struct FArrayMap { TMap<int, TArray<char>> Map; };
NESS_REFLECT_STRUCT(Ness::Test, FArrayMap, void, Map);
struct FInlineArrayMap { TMap<int, TArray<char, TInlineAllocator<8>>> Map; };
NESS_REFLECT_STRUCT(Ness::Test, FInlineArrayMap, void, Map);

struct FLeafArrays
{
	TArray<bool> Bits;
	TArray<int>	Bobs;

	bool operator==(const FLeafArrays&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FLeafArrays, void, Bits, Bobs);

struct FComplexArrays
{
	TArray<char> Str;
	TArray<EFlat1> Enums;
	TArray<FLeafArrays> Misc;
	TArray<TArray<EFlat1>> Nested;

	bool operator==(const FComplexArrays&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FComplexArrays, void, Str, Enums, Misc, Nested);

struct FNames
{
	FName Name;
	TArray<FName> Names;

	bool operator==(const FNames&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FNames, void, Name, Names);

struct FSensitive
{
	int32 X;
	int32 X_0;
	int32 X_1;
	int32 x;
	int32 x_0;
	int32 x_1;
	bool operator==(const FSensitive&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FSensitive, void, X, X_0, X_1, x, x_0, x_1);

struct FSensitiveReversed
{
	int32 x_1;
	int32 x_0;
	int32 x;
	int32 X_1;
	int32 X_0;
	int32 X;
	bool operator==(const FSensitiveReversed&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FSensitiveReversed, void, x_1, x_0, x, X_1, X_0, X);

struct FStr
{
	FString S;
};
NESS_REFLECT_STRUCT(Ness::Test, FStr, void, S);

struct FNDC
{
	int X = -1;
	explicit FNDC(int I) : X(I) {}
	friend bool operator==(FNDC A, FNDC B) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FNDC, void, X);

struct FNDCBinding : ICustomBinding
{
	using Type = FNDC;
	const FMemberId MemberIds[1];

	template<class Ids>
	FNDCBinding(TCustomSpecifier<Ids, 1>& Spec)
	: MemberIds{Ids::IndexMember("X")}
	{
		Spec.Members[0] = Specify<int32>();
	}

	void Save(FMemberBuilder& Dst, const FNDC& Src, const FNDC*, const FSaveContext&) const
	{
		Dst.Add(MemberIds[0], Src.X);
	}

	void Load(FNDC& Dst, FStructLoadView Src, ECustomLoadMethod Method) const
	{
		int X = FMemberLoader(Src).GrabLeaf().AsS32();
		if (Method == ECustomLoadMethod::Construct)
		{
			new (&Dst) FNDC { X };
		}
		else
		{
			Dst.X = X;
		}
	}

	static bool Diff(FNDC A, FNDC B, const FBindContext&)
	{
		return !(A == B);
	}
};

} namespace Ness {
template<> struct TCustomBind<Test::FNDC> {	using Type = Test::FNDCBinding; };
} namespace Ness::Test {

struct FSets
{
	TSet<char> Leaves;
	TSet<TArray<uint8>> Ranges;
	TSet<FInt> Structs;
	TSet<FString> Strings; // ILeafRangeBinding
};
NESS_REFLECT_STRUCT(Ness::Test, FSets, void, Leaves, Ranges, Structs, Strings);

struct FOptSet
{
	TSet<TOptional<int32>> Opts;
};
NESS_REFLECT_STRUCT(Ness::Test, FOptSet, void, Opts);

struct FStaticArrays
{
	TStaticArray<bool,2> Bools;
	FInt Structs[3];
	bool operator==(const FStaticArrays&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FStaticArrays, void, Bools, Structs);

template<typename T>
bool ContainsElem(const TSet<T>& Set, const T& Elem)
{
	return Set.Contains(Elem);
}

template<typename K, typename V>
bool ContainsElem(const TMap<K,V>& Map, const TPair<K,V>& Elem)
{
	const auto* Value = Map.Find(Elem.Key);
	return Value && *Value == Elem.Value;
}

enum ECompare { Order, Content };

template<ECompare Cmp, typename ContainerType>
inline bool Equals(const ContainerType& A, const ContainerType& B)
{
	if (A.Num() != B.Num())
	{
		return false;
	}

	typename ContainerType::TConstIterator ItB(B);
	for (const auto& ElemA : A)
	{
		if (Cmp == ECompare::Order ? ElemA != *ItB : !ContainsElem(B, ElemA))
		{
			return false;
		}
		++ItB;
	}
	return true;
}
template<ECompare Cmp>
bool Same(const FSets& A, const FSets& B)
{
	return Equals<Cmp>(A.Leaves, B.Leaves) && Equals<Cmp>(A.Ranges, B.Ranges) && Equals<Cmp>(A.Structs, B.Structs) && Equals<Cmp>(A.Strings, B.Strings);
}

struct FMaps
{
	TMap<bool, bool> Leaves;
	TMap<int, TArray<char>> Ranges;
	TMap<FInt, FNDC> Structs;
	TMap<FString, FString> Strings; // ILeafRangeBinding
};
NESS_REFLECT_STRUCT(Ness::Test, FMaps, void, Leaves, Ranges, Structs, Strings);

template<ECompare Cmp>
bool Same(const FMaps& A, const FMaps& B)
{
	return Equals<Cmp>(A.Leaves, B.Leaves) && Equals<Cmp>(A.Ranges, B.Ranges) && Equals<Cmp>(A.Structs, B.Structs) && Equals<Cmp>(A.Strings, B.Strings);
}

struct FIntAlias
{
	int X;
	bool operator==(const FIntAlias&) const = default;
};

struct FSame1
{
	int X = 1;
	bool operator==(const FSame1&) const = default;
};

struct FSame2
{ 
	int Unused;
	int X = 2;
	bool operator==(const FSame2& O) const { return X == O.X; };
};


NESS_REFLECT_STRUCT(Ness::Test, FIntAlias, void, X);
NESS_REFLECT_STRUCT(Ness::Test, FSame1, void, X);
NESS_REFLECT_STRUCT(Ness::Test, FSame2, void, X);

struct FVariants
{
	TVariant<bool, float> BoolFloat;
	TVariant<float, FInt> FloatInt;
	TVariant<FEmptyVariantState, FNDC> NDC;
	TVariant<float, TArray<FInt>> FloatIntArray;
	TVariant<int32, TVariant<int32, FNDC>> IntVariantNDC;
};

NESS_REFLECT_STRUCT(Ness::Test, FVariants, void, BoolFloat, FloatInt, NDC, FloatIntArray, IntVariantNDC);

} namespace Ness {

template <> struct TTypename<Test::FIntAlias>
{
	inline static constexpr std::string_view DeclName = "FInt";
	inline static constexpr std::string_view BindName = "IntAlias";
};
template <> struct TTypename<Test::FSame1>
{
	inline static constexpr std::string_view DeclName = "Same";
	inline static constexpr std::string_view BindName = "Same1";
};
template <> struct TTypename<Test::FSame2>
{
	inline static constexpr std::string_view DeclName = "Same";
	inline static constexpr std::string_view BindName = "Same2";
};

} namespace Ness::Test {

struct FTypeErasure
{
	FSame1 A;
	FSame2 B;
	FIntAlias C;
	TPair<FString, TArray<char8_t>> D;
	TPair<TArray<char>, TArray<char, TInlineAllocator<8>>> E;
	bool operator==(const FTypeErasure&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FTypeErasure, void, A, B, C, D, E); 

//////////////////////////////////////////////////////////////////////////

struct FUniquePtrs
{
	TUniquePtr<bool> Bit;
	TUniquePtr<FInt> Struct;
	TUniquePtr<TUniquePtr<int>> IntPtr;
	TArray<TUniquePtr<double>> Doubles;
};
NESS_REFLECT_STRUCT(Ness::Test, FUniquePtrs, void, Bit, Struct, IntPtr, Doubles);

template<typename T>
bool SameValue(const TUniquePtr<T>& A, const TUniquePtr<T>& B)
{
	return !A == !B && (!A || *A == *B); 
}

static bool operator==(const FUniquePtrs& A, const FUniquePtrs& B) 
{ 
	return	SameValue(A.Bit, B.Bit) &&
			SameValue(A.Struct, B.Struct) &&
			!A.IntPtr == !B.IntPtr && (!A.IntPtr || SameValue(*A.IntPtr, *B.IntPtr)) && 
			Algo::Compare(A.Doubles, B.Doubles, [](auto& X, auto& Y) { return SameValue(X, Y); });
}

template<typename T>
TUniquePtr<T> MakeOne(T&& Value)
{
	return MakeUnique<T>(MoveTemp(Value));
}

template<typename T>
TArray<TUniquePtr<T>> MakeTwo(T&& A, T&& B)
{
	TArray<TUniquePtr<T>> Out;
	Out.Add(MakeOne(MoveTemp(A)));
	Out.Add(MakeOne(MoveTemp(B)));
	return Out;
}

//////////////////////////////////////////////////////////////////////////

struct FNDCIntrusive : FNDC
{
	FNDCIntrusive() : FNDC(-1) {}
	explicit FNDCIntrusive(FIntrusiveUnsetOptionalState) : FNDC(-1) {}
	explicit FNDCIntrusive(int I) : FNDC(I) {}
	friend bool operator==(FNDCIntrusive, FNDCIntrusive) = default;
	bool operator==(FIntrusiveUnsetOptionalState) const { return X == -1;}
};
NESS_REFLECT_STRUCT(Ness::Test, FNDCIntrusive, void, X);

struct FOpts
{
	TOptional<bool> Bit;
	TOptional<FNDC> NDC;
	TOptional<FNDCIntrusive> NDCI;

	friend bool operator==(const FOpts&, const FOpts&) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FOpts, void, Bit, NDC, NDCI);

struct FUniPoint
{
	int32 X = 1;
	int32 Y = 2;
	friend bool operator==(const FUniPoint&, const FUniPoint&) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FUniPoint, void, X, Y);

// Struct items of uni range members and of uni ranges inside another range
struct FUniOpts
{
	TOptional<FUniPoint>			Opt;
	TOptional<TOptional<FUniPoint>>	Nested;
	TArray<TOptional<FUniPoint>>	Opts;

	friend bool operator==(const FUniOpts&, const FUniOpts&) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FUniOpts, void, Opt, Nested, Opts);

struct FUniPtr
{
	TUniquePtr<FUniPoint>			Ptr;
};
NESS_REFLECT_STRUCT(Ness::Test, FUniPtr, void, Ptr);

//////////////////////////////////////////////////////////////////////////

struct FDelta
{
	bool		A = true;
	float		B = 1.0;
	FInt		C = { 2 };
	TArray<int> D;
	FString		E = "!";

	friend bool operator==(const FDelta& A, const FDelta& B) = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FDelta, void, A, B, C, D, E);

struct FDenseDelta
{
	int32 X = 0;
	int32 Y = 0;
	friend bool operator==(const FDenseDelta& A, const FDenseDelta& B) = default;
};

NESS_REFLECT_STRUCT(Ness::Test, FDenseDelta, void, X, Y);

} namespace Ness {
template<> struct TOccupancyOf<Test::FDenseDelta> : FRequireAll {};
} namespace Ness::Test {

//////////////////////////////////////////////////////////////////////////
//
//struct FObject
//{
//	virtual ~FObject() {}
//	char Rtti = '\0';
//	int Id = 0;
//};
//
//struct FObjectReferenceBinding : ICustomBinding
//{
//	using Type = FObject*;
//
//	static TConstArrayView<FMemberId> GetMemberIds()
//	{
//		static FMemberId Ids[] = {Ids::IndexMember("Type"), Ids::IndexMember("Id")};
//		return MakeArrayView(Ids, 2);
//	}
//
//	virtual void SaveStruct(FMemberBuilder& Dst, const void* Src, const void*, const FSaveContext&) const override
//	{
//		if (const FObject* Object = reinterpret_cast<const FObject*>(Src))
//		{
//			Dst.AddLeaf(GetMemberIds()[0], Object->Rtti);
//			Dst.AddLeaf(GetMemberIds()[1], Object->Id);
//		}
//	}
//
//	virtual void LoadStruct(void* Dst, FStructView Src, ECustomLoadMethod, const FLoadBatch&) const override
//	{
//		FMemberReader Members(Src);
//		check(Members.PeekName() == GetMemberIds()[0]);
//		char Rtti = static_cast<char>(Members.GrabLeaf().AsChar8());
//		check(Members.PeekName() == GetMemberIds()[1]);
//		int Id = Members.GrabLeaf().AsS32();
//		check(!Members.HasMore());
//
//	}
//}
//
//NESS_REFLECT_STRUCT(Ness::Test, FObject, void, Rtti, Sibling);
//
//struct FObjectX : public FObject
//{
//	FObjectX() { Rtti = 'x'; }
//	FObject* Sibling = nullptr;
//};
//NESS_REFLECT_STRUCT(Ness::Test, FObjectX, FObject, X);
//
//struct FObjectY : public FObject
//{
//	FObjectY() { Rtti = 'y'; }
//	FObject* Sibling = nullptr;
//};
//NESS_REFLECT_STRUCT(Ness::Test, FObjectY, FObject, X);
//
//struct FOwner
//{
//	TArray<TUniquePtr<FObject>> Objects;
//};
//NESS_REFLECT_STRUCT(Ness::Test, FOwner, void, Objects);

//////////////////////////////////////////////////////////////////////////

template<typename T>
TArray<T> MakeArray(const T* Str)
{
	return TArray<T>(Str, TCString<T>::Strlen(Str));
}

template<int N, typename T>
TArray<T, TInlineAllocator<N>> MakeInlArray(const T* Str)
{
	return TArray<T, TInlineAllocator<N>>(Str, TCString<T>::Strlen(Str));
}

TEST_CASE_NAMED(FNessUeCoreTest, "System::Core::Serialization::Ness::Core", "[Core][Ness][SmokeFilter]")
{
	DbgVis::FIdScope _(GNames, "SensName");

	SECTION("Basic")
	{
		TScopedDefaultStructBinding<FInt> Int;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FInt{1234});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FInt>().X == 1234);
			});
	}
	
	SECTION("Enum")
	{
		TScopedDefaultEnumDeclaration<EFlat1, EEnumMode::Flat> Flat1;
		TScopedDefaultEnumDeclaration<EFlat2, EEnumMode::Flat> Flat2;
		TScopedDefaultEnumDeclaration<EFlag1, EEnumMode::Flag> Flag1;
		TScopedDefaultEnumDeclaration<EFlag2, EEnumMode::Flag> Flag2;
		TScopedDefaultStructBinding<FEnums> Int;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FEnums{EFlat1::A, EFlat2::A, EFlag1::A, EFlag2::A});
				Batch.Save(FEnums{EFlat1::A, EFlat2::A, EFlag1::B, EFlag2::B});
				Batch.Save(FEnums{EFlat1::B, EFlat2::B, EFlag1::A, EFlag2::A});
				Batch.Save(FEnums{EFlat1::B, EFlat2::B, EFlag1::B, EFlag2::B});
				Batch.Save(FEnums{EFlat1::B, EFlat2::B, EFlag1::AB, EFlag2::AB});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FEnums>() == FEnums{EFlat1::A, EFlat2::A, EFlag1::A, EFlag2::A});
				CHECK(Batch.Load<FEnums>() == FEnums{EFlat1::A, EFlat2::A, EFlag1::B, EFlag2::B});
				CHECK(Batch.Load<FEnums>() == FEnums{EFlat1::B, EFlat2::B, EFlag1::A, EFlag2::A});
				CHECK(Batch.Load<FEnums>() == FEnums{EFlat1::B, EFlat2::B, EFlag1::B, EFlag2::B});
				CHECK(Batch.Load<FEnums>() == FEnums{EFlat1::B, EFlat2::B, EFlag1::AB, EFlag2::AB});
			});
	}

	SECTION("TEnumAsByte")
	{
		TScopedDefaultEnumDeclaration<EByteFlat, EEnumMode::Flat> Flat;
		TScopedDefaultEnumDeclaration<EByteFlag, EEnumMode::Flag> Flag;
		TScopedDefaultStructBinding<FEnumAsBytes> EnumAsBytes;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FEnumAsBytes{EByteFlag_A,  EByteFlat_A,  EByteFlag_A,  {}, {}});
				Batch.Save(FEnumAsBytes{EByteFlag_B,  EByteFlat_B,  EByteFlag_B,  {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_B)});
				Batch.Save(FEnumAsBytes{EByteFlag_A,  EByteFlat_A,  EByteFlag_A,  {EByteFlat_B, EByteFlat_A}, {}});
				Batch.Save(FEnumAsBytes{EByteFlag_B,  EByteFlat_B,  EByteFlag_B,  {}, TEnumAsByte<EByteFlag>(EByteFlag_A)});
				Batch.Save(FEnumAsBytes{EByteFlag_AB, EByteFlat_B,  EByteFlag_AB, {EByteFlat_B}, TEnumAsByte<EByteFlag>(EByteFlag_AB)});
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FEnumAsBytes>() == FEnumAsBytes{EByteFlag_A,  EByteFlat_A,  EByteFlag_A,  {}, {}});
				CHECK(Batch.Load<FEnumAsBytes>() == FEnumAsBytes{EByteFlag_B,  EByteFlat_B,  EByteFlag_B,  {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_B)});
				CHECK(Batch.Load<FEnumAsBytes>() == FEnumAsBytes{EByteFlag_A,  EByteFlat_A,  EByteFlag_A,  {EByteFlat_B, EByteFlat_A}, {}});
				CHECK(Batch.Load<FEnumAsBytes>() == FEnumAsBytes{EByteFlag_B,  EByteFlat_B,  EByteFlag_B,  {}, TEnumAsByte<EByteFlag>(EByteFlag_A)});
				CHECK(Batch.Load<FEnumAsBytes>() == FEnumAsBytes{EByteFlag_AB, EByteFlat_B,  EByteFlag_AB, {EByteFlat_B}, TEnumAsByte<EByteFlag>(EByteFlag_AB)});
			});
	}

	SECTION("TEnumAsByteDelta")
	{
		TScopedDefaultEnumDeclaration<EByteFlat, EEnumMode::Flat> Flat;
		TScopedDefaultEnumDeclaration<EByteFlag, EEnumMode::Flag> Flag;
		TScopedDefaultStructBinding<FEnumAsBytes> EnumAsBytes;
		Run([](FBatchSaver& Batch)
			{
				const FEnumAsBytes Base{EByteFlag_A, EByteFlat_A, EByteFlag_A, {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_A)};
				CHECK(!Batch.SaveDelta(Base, Base));

				FEnumAsBytes Member = Base;
				Member.FlatAsByte = EByteFlat_B;
				CHECK(Batch.SaveDelta(Member, Base));

				FEnumAsBytes Range = Base;
				Range.FlatAsBytes = {EByteFlat_A, EByteFlat_B};
				CHECK(Batch.SaveDelta(Range, Base));

				FEnumAsBytes Optional = Base;
				Optional.MaybeFlagAsByte = TEnumAsByte<EByteFlag>(EByteFlag_AB);
				CHECK(Batch.SaveDelta(Optional, Base));
			},
			[](FBatchLoader& Batch)
			{
				const FEnumAsBytes Base{EByteFlag_A, EByteFlat_A, EByteFlag_A, {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_A)};
				CHECK(Batch.Load(Base) == FEnumAsBytes{EByteFlag_A, EByteFlat_B, EByteFlag_A, {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_A)});
				CHECK(Batch.Load(Base) == FEnumAsBytes{EByteFlag_A, EByteFlat_A, EByteFlag_A, {EByteFlat_A, EByteFlat_B}, TEnumAsByte<EByteFlag>(EByteFlag_A)});
				CHECK(Batch.Load(Base) == FEnumAsBytes{EByteFlag_A, EByteFlat_A, EByteFlag_A, {EByteFlat_A}, TEnumAsByte<EByteFlag>(EByteFlag_AB)});
			});
	}

	SECTION("TArray")
	{
		TScopedDefaultStructBinding<FLeafArrays> LeafArrays;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FLeafArrays{{}, {}});
				Batch.Save(FLeafArrays{{false}, {1, 2}});
				Batch.Save(FLeafArrays{{true, false}, {3, 4, 5}});
				Batch.Save(FLeafArrays{{true,true,true,true,true,true,true,true,false,true}});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FLeafArrays>() == FLeafArrays{{}, {}});
				CHECK(Batch.Load<FLeafArrays>() == FLeafArrays{{false}, {1, 2}});
				CHECK(Batch.Load<FLeafArrays>() == FLeafArrays{{true, false}, {3, 4, 5}});
				CHECK(Batch.Load<FLeafArrays>() == FLeafArrays{{true,true,true,true,true,true,true,true,false,true}});
			});
	}

	SECTION("Nesting")
	{
		TScopedDefaultEnumDeclaration<EFlat1, EEnumMode::Flat> Flat1;
		TScopedDefaultStructBinding<FLeafArrays> LeafArrays;
		TScopedDefaultStructBinding<FComplexArrays> ComplexArrays;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FComplexArrays{});
				Batch.Save(FComplexArrays{{'a', 'b'}, {EFlat1::A}, {{}, {{true}, {2}}}, {{EFlat1::B}, {}} });
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FComplexArrays>() == FComplexArrays{});
				CHECK(Batch.Load<FComplexArrays>() == FComplexArrays{{'a', 'b'}, {EFlat1::A}, {{}, {{true}, {2}}}, {{EFlat1::B}, {}} });
			});
	}

	SECTION("TUniquePtr")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FUniquePtrs> UniquePtrs;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FUniquePtrs{});
				Batch.Save(FUniquePtrs{MakeOne(true), MakeOne(FInt{3}), MakeOne(MakeOne(2)), MakeTwo(1.0, 2.0)});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FUniquePtrs>() == FUniquePtrs{});
				CHECK(Batch.Load<FUniquePtrs>() == FUniquePtrs{MakeOne(true), MakeOne(FInt{3}), MakeOne(MakeOne(2)), MakeTwo(1.0, 2.0)});
			});
	}

	SECTION("TOptional")
	{
		TScopedDefaultStructBinding<FNDCIntrusive> NDCI;
		TScopedDefaultStructBinding<FOpts> Opts;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FOpts{});
				Batch.Save(FOpts{{true}, {FNDC{2}}, {FNDCIntrusive{3}}});
				Batch.Save(FOpts{{true}, {FNDC{2}}, {FNDCIntrusive{3}}});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FOpts>() == FOpts{});
				CHECK(Batch.Load<FOpts>() == FOpts{{true}, {FNDC{2}}, {FNDCIntrusive{3}}});
				CHECK(Batch.Load(FOpts{{false}, {FNDC{0}}, {FNDCIntrusive{1}}}) == FOpts{{true}, {FNDC{2}}, {FNDCIntrusive{3}}});
			});
	}

	// Uni range members are saved against the baseline's item and loaded on top of the item that the member holds, like struct members
	SECTION("UniRangeDelta")
	{
		TScopedDefaultStructBinding<FUniPoint> Point;
		TScopedDefaultStructBinding<FUniOpts> Opts;
		TScopedDefaultStructBinding<FUniPtr> Ptr;
		static const FUniPoint DefaultPoint;
		FDefaultRuntime::EditDefaults()->BindStatic(Point.BindId, &DefaultPoint);
		ON_SCOPE_EXIT { FDefaultRuntime::EditDefaults()->Drop(Point.BindId); };

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();

				const FUniPoint A{10, 20};
				const TOptional<FUniPoint> Unset;
				const FUniOpts Base{.Opt = A, .Nested = TOptional<FUniPoint>(A)};
				REQUIRE(!Batch.SaveDelta(Base, Base));

				// Both hold an item, only X is saved
				REQUIRE(Batch.SaveDelta(FUniOpts{.Opt = FUniPoint{44, 20}, .Nested = TOptional<FUniPoint>(FUniPoint{44, 20})}, Base));
				// Baseline lacks an item, the item is saved against the default instance of its type and only X is saved
				REQUIRE(Batch.SaveDelta(FUniOpts{.Opt = FUniPoint{5, 2}, .Nested = TOptional<FUniPoint>(FUniPoint{5, 2})}, FUniOpts{}));
				// Baseline lacks an inner item
				REQUIRE(Batch.SaveDelta(FUniOpts{.Nested = TOptional<FUniPoint>(FUniPoint{5, 2})}, FUniOpts{.Nested = Unset}));
				// Lacks an item that the baseline holds
				REQUIRE(Batch.SaveDelta(FUniOpts{}, Base));
				// Lacks an inner item that the baseline holds
				REQUIRE(Batch.SaveDelta(FUniOpts{.Opt = A, .Nested = Unset}, Base));
				// No baseline, only X is saved
				Batch.Save(FUniOpts{.Opt = FUniPoint{5, 2}});
				// Range items are saved against the default instance, only X is saved
				REQUIRE(Batch.SaveDelta(FUniOpts{.Opts = {FUniPoint{44, 2}}}, FUniOpts{.Opts = {A}}));

				// TUniquePtr with and without baseline item
				REQUIRE(Batch.SaveDelta(FUniPtr{MakeUnique<FUniPoint>(FUniPoint{44, 20})}, FUniPtr{MakeUnique<FUniPoint>(A)}));
				REQUIRE(Batch.SaveDelta(FUniPtr{MakeUnique<FUniPoint>(FUniPoint{5, 2})}, FUniPtr{}));
			},
			[](FBatchLoader& Batch)
			{
				const TOptional<FUniPoint> Unset;
				// The baseline changed Y after saving, members that weren't saved follow it
				const FUniOpts Drifted{.Opt = FUniPoint{10, 50}, .Nested = TOptional<FUniPoint>(FUniPoint{10, 50})};
				const FUniOpts Other{.Opt = FUniPoint{70, 80}, .Nested = TOptional<FUniPoint>(FUniPoint{70, 80}), .Opts = {FUniPoint{70, 80}}};

				CHECK(Batch.Load(Drifted) == FUniOpts{.Opt = FUniPoint{44, 50}, .Nested = TOptional<FUniPoint>(FUniPoint{44, 50})});
				// Y wasn't saved without a baseline item either, it follows the item that Other has gained, like a member of a nested struct
				CHECK(Batch.Load(Other) == FUniOpts{.Opt = FUniPoint{5, 80}, .Nested = TOptional<FUniPoint>(FUniPoint{5, 80}), .Opts = Other.Opts});
				CHECK(Batch.Load(Other) == FUniOpts{.Opt = Other.Opt, .Nested = TOptional<FUniPoint>(FUniPoint{5, 80}), .Opts = Other.Opts});
				CHECK(Batch.Load(Other) == FUniOpts{.Opts = Other.Opts});
				CHECK(Batch.Load(Other) == FUniOpts{.Opt = Other.Opt, .Nested = Unset, .Opts = Other.Opts});
				CHECK(Batch.Load(Other) == FUniOpts{.Opt = FUniPoint{5, 80}});
				CHECK(Batch.Load(Other) == FUniOpts{.Opt = Other.Opt, .Nested = Other.Nested, .Opts = {FUniPoint{44, 2}}});

				FUniPtr DriftedPtr{MakeUnique<FUniPoint>(FUniPoint{10, 50})};
				const FUniPoint* Retained = DriftedPtr.Ptr.Get();
				Batch.LoadInto(DriftedPtr);
				REQUIRE(DriftedPtr.Ptr.Get() == Retained);
				CHECK(*DriftedPtr.Ptr == FUniPoint{44, 50});

				FUniPtr OtherPtr{MakeUnique<FUniPoint>(FUniPoint{70, 80})};
				Batch.LoadInto(OtherPtr);
				REQUIRE(OtherPtr.Ptr.IsValid());
				CHECK(*OtherPtr.Ptr == FUniPoint{5, 80});
			});
	}

	SECTION("FName")
	{
		TScopedDefaultStructBinding<FNames> Names;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FNames{ FName("A"), {FName("Y"), FName("A")} });
				Batch.Save(FNames{ FName("B"), {FName("B_0"), FName("B_1")} });
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FNames>() == FNames{ FName("A"), {FName("Y"), FName("A")}});
				CHECK(Batch.Load<FNames>() == FNames{ FName("B"), {FName("B_0"), FName("B_1")}});
			});
	}

	SECTION("FSensitiveName")
	{
		TScopedDefaultStructBinding<FSensitive> Sensitive;
		TScopedDefaultStructBinding<FSensitiveReversed> Sensitive2;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FSensitive{1, 2, 3, 4, 5, 6});
				Batch.Save(FSensitiveReversed{-1, -2, -3, -4, -5, -6});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FSensitive>() == FSensitive{1, 2, 3, 4, 5, 6});
				CHECK(Batch.Load<FSensitiveReversed>() == FSensitiveReversed{-1, -2, -3, -4, -5, -6});
			});
	}
	
	SECTION("FString")
	{
		TScopedDefaultStructBinding<FStr> Str;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FStr{});
				Batch.Save(FStr{"ABC"});
				if constexpr (sizeof(TCHAR) > 1)
				{
					Batch.Save(FStr{TEXT("\x7FF")});
					Batch.Save(FStr{TEXT("\x3300")});
					Batch.Save(FStr{TEXT("\xFE30")});
					Batch.Save(FStr{TEXT("\xD83D\xDC69")});
				}
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FStr>().S.IsEmpty());
				CHECK(Batch.Load<FStr>().S == "ABC");
				if constexpr (sizeof(TCHAR) > 1)
				{
					CHECK(Batch.Load<FStr>().S == TEXT("\x7FF"));
					CHECK(Batch.Load<FStr>().S == TEXT("\x3300"));
					CHECK(Batch.Load<FStr>().S == TEXT("\xFE30"));
					CHECK(Batch.Load<FStr>().S == TEXT("\xD83D\xDC69"));
				}
			});	
	}

	SECTION("TypeErasure")
	{
		TScopedDefaultStructBinding<FSame1> Same1;
		TScopedDefaultStructBinding<FSame2> Same2;	
		TScopedDefaultStructBinding<FIntAlias> IntAlias;
		TScopedDefaultStructBinding<TPair<FString, TArray<char8_t>>> X;
		TScopedDefaultStructBinding<TPair<TArray<char>, TArray<char, TInlineAllocator<8>>>> Y;
		TScopedDefaultStructBinding<FTypeErasure> TypeErasure;

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FTypeErasure{});
				Batch.Save(FTypeErasure{{10}, {0,20}, {30}, {"a", TArray<char8_t>({u8'b'})}, {MakeArray("c"), MakeInlArray<8>("d")}});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FTypeErasure>() == FTypeErasure{});
				CHECK(Batch.Load<FTypeErasure>() == FTypeErasure{FTypeErasure{{10}, {0,20}, {30}, {"a", TArray<char8_t>({u8'b'})}, {MakeArray("c"), MakeInlArray<8>("d")}}});
			});
	}

	SECTION("TSet")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSets> Sets;
		TScopedDefaultStructBinding<FOptSet> OptSet;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FSets{{'H','i'}, {{uint8(10)}, {}}, {{123}}});
				Batch.Save(FOptSet{{{7}, {}}});
				
				// Test order preservation
				Batch.Save(FSets{{'a','b'}});
				Batch.Save(FSets{{'b','a'}});

				// Test non-compact set
				FSets Sparse = FSets{{'w','z','a','p','?','!'}};
				Sparse.Leaves.Remove('w');
				Sparse.Leaves.Remove('p');
				Sparse.Leaves.Remove('!');
				Batch.Save(Sparse);
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Same<ECompare::Order>(Batch.Load<FSets>(), FSets{{'H','i'}, {{uint8(10)}, {}}, {{123}}}));
				CHECK(Equals<ECompare::Order>(Batch.Load<FOptSet>().Opts, FOptSet{{{7}, {}}}.Opts));
				CHECK(!Same<ECompare::Order>(FSets{{'a','b'}}, FSets{{'b','a'}}));
				CHECK(Same<ECompare::Order>(Batch.Load<FSets>(), FSets{{'a','b'}}));
				CHECK(Same<ECompare::Order>(Batch.Load<FSets>(), FSets{{'b','a'}}));
				CHECK(Same<ECompare::Content>(Batch.Load<FSets>(), FSets{{'z','a','?'}}));
			});
	}

	SECTION("TMap")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FMaps> Maps;
		// Todo: Recursive auto-bind mechanism?
		TScopedDefaultStructBinding<TPair<bool, bool>> BoolBoolPair;
		TScopedDefaultStructBinding<TPair<int, TArray<char>>> IntStringPair;
		TScopedDefaultStructBinding<TPair<FInt, FNDC>> IntNDCPair;
		TScopedDefaultStructBinding<TPair<FString, FString>> StrStrPair;
		
		Run([](FBatchSaver& Batch)
			{
				TPair<FString, FString> abc = {"a", "bc"};
				Batch.Save(FMaps{});
				Batch.Save(FMaps{{{true, true}, {false, false}}, {{5, {'h', 'i'}}}, {{{7}, FNDC{8}}}, {{"a", "bc"}}});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Same<ECompare::Order>(Batch.Load<FMaps>(), FMaps{}));
				CHECK(Same<ECompare::Order>(Batch.Load<FMaps>(), FMaps{{{true, true}, {false, false}}, {{5, {'h', 'i'}}}, {{{7}, FNDC{8}}}, {{"a", "bc"}}}));
			});
	}

	SECTION("Delta")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FDelta> Delta;
		TScopedDefaultStructBinding<FDenseDelta> DenseDelta;
		Run([](FBatchSaver& Batch)
			{
				FDelta Zero = {false, 0, {}, {}, {}};
				CHECK(!Batch.SaveDelta(FInt{123},FInt{123}));
				CHECK(!Batch.SaveDelta(FDelta{},FDelta{}));
				CHECK(!Batch.SaveDelta(Zero, Zero));
				CHECK(!Batch.SaveDelta(FDenseDelta{}, FDenseDelta{}));
				CHECK(!Batch.SaveDelta(FDenseDelta{1, 2}, FDenseDelta{1, 2}));
					
				Batch.SaveDelta({}, Zero);
				Batch.SaveDelta(Zero, {});
				Batch.SaveDelta(FDelta{.B = 123}, {});
				Batch.SaveDelta(FDelta{.C = {321}}, {});
				Batch.SaveDelta(FDelta{.D = {0}}, {});
				Batch.SaveDelta(FDelta{.E = "!!"}, {});
				Batch.SaveDelta(FDenseDelta{.X = 1}, {});
				Batch.SaveDelta(FDenseDelta{.Y = 2}, {});
				Batch.SaveDelta(FDenseDelta{1, 2}, {});
			}, 
			[](FBatchLoader& Batch)
			{
				const FDelta Zero = {false, 0, {}, {}, {}};
				CHECK(Batch.Load(Zero) == FDelta{});
				CHECK(Batch.Load<FDelta>() == Zero);
				CHECK(Batch.Load<FDelta>() == FDelta{.B = 123});
				CHECK(Batch.Load<FDelta>() == FDelta{.C = {321}});
				CHECK(Batch.Load<FDelta>() == FDelta{.D = {0}});
				CHECK(Batch.Load<FDelta>() == FDelta{.E = "!!"});
				CHECK(Batch.Load<FDenseDelta>() == FDenseDelta{.X = 1});
				CHECK(Batch.Load<FDenseDelta>() == FDenseDelta{.Y = 2});
				CHECK(Batch.Load<FDenseDelta>() == FDenseDelta{1, 2});
			});
	}

	SECTION("TSetDelta")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSets> Sets;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FSets{});
				Batch.Save(FSets{{'l'}, {{1}}, {{2}}, {"s"}});
				const FSets Default = {{'a'}, {{1}}, {{1}}, {"a"}};
				CHECK(!Batch.SaveDelta(FSets{}, FSets{}));
				CHECK(Batch.SaveDelta(Default, FSets{}));
				CHECK(Batch.SaveDelta(FSets{}, Default)); // Wipe
				CHECK(!Batch.SaveDelta(Default, Default));
				CHECK(Batch.SaveDelta(FSets{{'a'}, {{0,1,2}}, {{2}}, {}}, Default)); // Mixed changes
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Same<ECompare::Content>(Batch.Load<FSets>(), FSets{}));
				CHECK(Same<ECompare::Content>(Batch.Load<FSets>(), FSets{{'l'}, {{1}}, {{2}}, {"s"}}));
				
				const FSets Default = {{'a'}, {{1}}, {{1}}, {"a"}};
				CHECK(Same<ECompare::Content>(Batch.Load<FSets>(), Default));
				CHECK(Same<ECompare::Content>(Batch.Load(Default), FSets{})); // Wipe
				CHECK(Same<ECompare::Content>(Batch.Load(Default), FSets{{'a'}, {{0,1,2}}, {{2}}, {}})); // Mixed changes
			},
			GCustoms);
	}

	SECTION("TMapDelta")
	{
		TScopedDefaultStructBinding<FInt> Int;
		// Todo: Recursive auto-bind mechanism?
		TScopedDefaultStructBinding<TPair<bool, bool>> BoolBoolPair;
		TScopedDefaultStructBinding<TPair<int, TArray<char>>> IntStringPair;
		TScopedDefaultStructBinding<TPair<FInt, FNDC>> IntNDCPair;
		TScopedDefaultStructBinding<TPair<FString, FString>> StrStrPair;
		TScopedDefaultStructBinding<FMaps> Maps;

		Run([](FBatchSaver& Batch)
			{
				const FMaps Default = {{{true,true}}, {{1, {'a'}}},	{{{2}, FNDC{3}}},	{{"hi", "lo"}}};
				const FMaps Changes = {{},	{{0,{'a'}}, {2,{'a'}}},	{{{2}, FNDC{4}}},	{{"hi", "hi"}}};
				CHECK(!Batch.SaveDelta(FMaps{}, FMaps{}));
				CHECK(Batch.SaveDelta(Default, FMaps{}));
				CHECK(Batch.SaveDelta(FMaps{}, Default)); // Wipe defaults
				CHECK(!Batch.SaveDelta(Default, Default));
				CHECK(Batch.SaveDelta(Changes, Default));
			}, 
			[](FBatchLoader& Batch)
			{
				const FMaps Default = {{{true,true}}, {{1, {'a'}}},	{{{2}, FNDC{3}}},	{{"hi", "lo"}}};
				const FMaps Changes = {{},	{{0,{'a'}}, {2,{'a'}}},	{{{2}, FNDC{4}}},	{{"hi", "hi"}}};
				CHECK(Same<ECompare::Content>(Batch.Load<FMaps>(), Default));
				CHECK(Same<ECompare::Content>(Batch.Load<FMaps>(), FMaps{})); // Wipe defaults
				CHECK(Same<ECompare::Content>(Batch.Load(Default), Changes));
			},
			GCustoms);
	}

	SECTION("TEnumAsByteContainers")
	{
		TScopedDefaultEnumDeclaration<EByteFlat, EEnumMode::Flat> Flat;
		TScopedDefaultEnumDeclaration<EByteFlag, EEnumMode::Flag> Flag;
		TScopedDefaultStructBinding<TPair<TEnumAsByte<EByteFlag>, TEnumAsByte<EByteFlat>>> AsBytePair;
		TScopedDefaultStructBinding<TPair<EByteFlag, TEnumAsByte<EByteFlat>>> Pair;
		TScopedDefaultStructBinding<FEnumAsByteContainers> Containers;

		const FSplitStructId AsByteSet = IndexStruct<FIds, TSet<TEnumAsByte<EByteFlag>>>();
		const FSplitStructId Set = IndexStruct<FIds, TSet<EByteFlag>>();
		CHECK(AsByteSet.BindId != Set.BindId);
		CHECK(AsByteSet.DeclId == Set.DeclId);
		const FSplitStructId WideAsByteSet = IndexStruct<FIds, TSet<TEnumAsByte<EByteFlat>>>();
		CHECK(GCustoms.FindStruct(WideAsByteSet.BindId) != nullptr);
		CHECK(GCustoms.FindStruct(FBindId(WideAsByteSet.DeclId)) == nullptr);
		const FSplitStructId WideAsBytePair = IndexStruct<FIds, TPair<TEnumAsByte<EByteFlat>, uint8>>();
		const FSplitStructId WidePair = IndexStruct<FIds, TPair<EByteFlat, uint8>>();
		CHECK(WideAsBytePair.BindId != WidePair.BindId);

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FEnumAsByteContainers{});
				Batch.Save(FEnumAsByteContainers{{EByteFlag_A, EByteFlag_B}, {EByteFlag_B}, {EByteFlat_B}, {{EByteFlag_A, EByteFlat_B}, {EByteFlag_AB, EByteFlat_A}}, {{EByteFlag_B, EByteFlat_A}}});
			},
			[](FBatchLoader& Batch)
			{
				const FEnumAsByteContainers Empty = Batch.Load<FEnumAsByteContainers>();
				CHECK((Empty.AsByteSet.IsEmpty() && Empty.Set.IsEmpty() && Empty.WideAsByteSet.IsEmpty() && Empty.AsByteMap.IsEmpty() && Empty.Map.IsEmpty()));
				const FEnumAsByteContainers Loaded = Batch.Load<FEnumAsByteContainers>();
				CHECK(Equals<ECompare::Content>(Loaded.AsByteSet, TSet<TEnumAsByte<EByteFlag>>{EByteFlag_A, EByteFlag_B}));
				CHECK(Equals<ECompare::Content>(Loaded.Set, TSet<EByteFlag>{EByteFlag_B}));
				CHECK(Equals<ECompare::Content>(Loaded.WideAsByteSet, TSet<TEnumAsByte<EByteFlat>>{EByteFlat_B}));
				CHECK(Equals<ECompare::Content>(Loaded.AsByteMap, TMap<TEnumAsByte<EByteFlag>, TEnumAsByte<EByteFlat>>{{EByteFlag_A, EByteFlat_B}, {EByteFlag_AB, EByteFlat_A}}));
				CHECK(Equals<ECompare::Content>(Loaded.Map, TMap<EByteFlag, TEnumAsByte<EByteFlat>>{{EByteFlag_B, EByteFlat_A}}));
			},
			GCustoms);
	}

	SECTION("TMapDeltaSharedDeclaration")
	{
		TScopedDefaultStructBinding<TPair<int, TArray<char>>> P1;
		TScopedDefaultStructBinding<TPair<int, TArray<char, TInlineAllocator<8>>>> P2;
		TScopedDefaultStructBinding<FArrayMap> A;
		TScopedDefaultStructBinding<FInlineArrayMap> B;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FArrayMap{{{1, {'a'}}, {3, {'c', 'd'}}}});
				Batch.Save(FInlineArrayMap{{{2, {'b'}}, {4, {}}}});
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Equals<ECompare::Content>(Batch.Load<FArrayMap>().Map, FArrayMap{{{1, {'a'}}, {3, {'c', 'd'}}}}.Map));
				CHECK(Equals<ECompare::Content>(Batch.Load<FInlineArrayMap>().Map, FInlineArrayMap{{{2, {'b'}}, {4, {}}}}.Map));
			}, GCustoms);
	}

	SECTION("Transform")
	{
		TScopedDefaultStructBinding<FVector> Vector;
		TScopedDefaultStructBinding<FQuat> Quat;
		TScopedDefaultStructBinding<FTransform> Transform;

		Run([](FBatchSaver& Batch)
			{
				CHECK(!Batch.SaveDelta(FTransform(),FTransform()));
				CHECK(!Batch.SaveDelta(FTransform(FVector::UnitY()), FTransform(FVector::UnitY())));

				Batch.Save(FTransform());

				// This should only save translation
				Batch.SaveDelta(FTransform(FVector::UnitY()), FTransform());
			}, 
			[](FBatchLoader& Batch)
			{
				// Default-constructed when loaded into unconstructed memory
				CHECK(Batch.ConstructMemberless<FTransform>().Equals(FTransform(), 0.0));

				CHECK(Batch.Load<FTransform>().Equals(FTransform(), 0.0));

				FTransform TranslateY(				FQuat(1, 2, 3, 4), FVector(5, 5, 5), FVector(6, 7, 8));
				Batch.LoadInto(TranslateY);
				CHECK(TranslateY.Equals(FTransform(	FQuat(1, 2, 3, 4), FVector::UnitY(), FVector(6, 7, 8)), 0.0));
			});
	}

	SECTION("Predeclarations")
	{
		// FTransformBinding predeclares vectors and quats, so they can be bound after it and dropped before it
		TScopedDefaultStructBinding<FTransform> Transform;
		const FStructDeclaration& Predeclared = *Transform.VectorDeclaration;
		for (int32 Rebind = 0; Rebind < 2; ++Rebind)
		{
			TScopedDefaultStructBinding<FVector> Vector;
			TScopedDefaultStructBinding<FQuat> Quat;
			CHECK(MatchesWithoutMetadata(GSchemas.GetDeclaration(Vector.BindId), Predeclared));
			CHECK(MatchesWithoutMetadata(GSchemas.GetDeclaration(Quat.BindId), *Transform.QuatDeclaration));

			static const FTransform Saved(FQuat(1, 2, 3, 4), FVector(5, 5, 5), FVector(6, 7, 8));
			Run([](FBatchSaver& Batch)
				{
					Batch.Save(FTransform(Saved));
				},
				[](FBatchLoader& Batch)
				{
					CHECK(Batch.Load<FTransform>().Equals(Saved, 0.0));
				});

			// Saving left no reference to the bound declarations outside the declaration table
			CHECK(GSchemas.GetDeclaration(Vector.BindId).RefCount.load() == 1);
			CHECK(GSchemas.GetDeclaration(Quat.BindId).RefCount.load() == 1);
		}

		// The same struct with other members doesn't match
		const FDeclId VectorId = Predeclared.Id;
		const FMemberId Names[] = {FIds::IndexMember("X"), FIds::IndexMember("Y"), FIds::IndexMember("Z"), FIds::IndexMember("W")};
		const FMemberSpec Doubles[] = {Specify<double>(), Specify<double>(), Specify<double>(), Specify<double>()};
		const FMemberSpec Floats[] = {Specify<float>(), Specify<float>(), Specify<float>()};
		const FStructSpec Spec = {VectorId, NoId, 0, EMemberPresence::RequireAll, MakeArrayView(Names, 3), MakeArrayView(Doubles, 3)};
		CHECK(MatchesWithoutMetadata(Predeclared, *Declare(Spec)));
		CHECK(!MatchesWithoutMetadata(Predeclared, *Declare({VectorId, NoId, 0, EMemberPresence::RequireAll, MakeArrayView(Names, 3), Floats})));
		CHECK(!MatchesWithoutMetadata(Predeclared, *Declare({VectorId, NoId, 0, EMemberPresence::AllowSparse, MakeArrayView(Names, 3), MakeArrayView(Doubles, 3)})));
		CHECK(!MatchesWithoutMetadata(Predeclared, *Declare({VectorId, NoId, 1, EMemberPresence::RequireAll, MakeArrayView(Names, 3), MakeArrayView(Doubles, 3)})));
		CHECK(!MatchesWithoutMetadata(Predeclared, *Declare({VectorId, NoId, 0, EMemberPresence::RequireAll, Names, Doubles})));

		// Bindings that predeclare the same struct share one declaration, which is dropped with the last of them
		CHECK(Predeclared.RefCount.load() == 2);
		{
			const FPredeclaration Other(GPredeclarations, Spec);
			CHECK(&*Other == &Predeclared);
			CHECK(Predeclared.RefCount.load() == 3);
		}
		CHECK(Predeclared.RefCount.load() == 2);

		// Once dropped, a struct can be predeclared with other members
		const FDeclId IntId = GetDeclId(IndexStruct<FIds, FInt>());
		{
			const FPredeclaration Dropped(GPredeclarations, {IntId, NoId, 0, EMemberPresence::RequireAll, MakeArrayView(Names, 3), MakeArrayView(Doubles, 3)});
		}
		const FStructSpec FloatSpec = {IntId, NoId, 0, EMemberPresence::RequireAll, MakeArrayView(Names, 3), Floats};
		const FPredeclaration Other(GPredeclarations, FloatSpec);
		CHECK(MatchesWithoutMetadata(*Other, *Declare(FloatSpec)));
	}

	SECTION("TVariant")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FEmptyVariantState> EmptyVariantState;
		TScopedDefaultStructBinding<TVariant<int32, FNDC>> InnerVariant;
		TScopedDefaultStructBinding<FVariants> Variants;
		Run([](FBatchSaver& Batch)
			{
				FVariants Var1 {
					TVariant<bool, float>{TInPlaceType<bool>(), true},
					TVariant<float, FInt>{TInPlaceType<float>(), 2.2f},
					TVariant<FEmptyVariantState, FNDC>{},
					TVariant<float, TArray<FInt>>{TInPlaceType<float>(), 4.4f},
					TVariant<int32, TVariant<int32, FNDC>>{TInPlaceType<int32>(), 5}
				};
				FVariants Var2 {
					TVariant<bool, float>{TInPlaceType<float>(), 1.1f},
					TVariant<float, FInt>{TInPlaceType<FInt>(), 2},
					TVariant<FEmptyVariantState, FNDC>{TInPlaceType<FNDC>(), 3},
					TVariant<float, TArray<FInt>>{TInPlaceType<TArray<FInt>>(), MakeArrayView({FInt{4}, FInt{5}})},
					TVariant<int32, TVariant<int32, FNDC>>{TInPlaceType<TVariant<int32, FNDC>>(), TVariant<int32, FNDC>{TInPlaceType<FNDC>(), 6}}
				};
				Batch.Save(Var1);
				Batch.Save(Var2);
			}, 
			[](FBatchLoader& Batch)
			{
				FVariants Var1 {
					TVariant<bool, float>{TInPlaceType<bool>(), true},
					TVariant<float, FInt>{TInPlaceType<float>(), 2.2f},
					TVariant<FEmptyVariantState, FNDC>{},
					TVariant<float, TArray<FInt>>{TInPlaceType<float>(), 4.4f},
					TVariant<int32, TVariant<int32, FNDC>>{TInPlaceType<int32>(), 5}
				};
				FVariants Var2 {
					TVariant<bool, float>{TInPlaceType<float>(), 1.1f},
					TVariant<float, FInt>{TInPlaceType<FInt>(), 2},
					TVariant<FEmptyVariantState, FNDC>{TInPlaceType<FNDC>(), 3},
					TVariant<float, TArray<FInt>>{TInPlaceType<TArray<FInt>>(), MakeArrayView({FInt{4}, FInt{5}})},
					TVariant<int32, TVariant<int32, FNDC>>{TInPlaceType<TVariant<int32, FNDC>>(), TVariant<int32, FNDC>{TInPlaceType<FNDC>(), 6}}
				};

				FVariants LoadedVar1 = Batch.Load<FVariants>();
				FVariants LoadedVar2 = Batch.Load<FVariants>();

				CHECK(LoadedVar1.BoolFloat.Get<bool>()				== Var1.BoolFloat.Get<bool>());
				CHECK(LoadedVar1.FloatInt.Get<float>()				== Var1.FloatInt.Get<float>());
				CHECK(LoadedVar1.NDC.IsType<FEmptyVariantState>());
				CHECK(LoadedVar1.FloatIntArray.Get<float>()			== Var1.FloatIntArray.Get<float>());
				CHECK(LoadedVar1.IntVariantNDC.Get<int32>()			== Var1.IntVariantNDC.Get<int32>());

				CHECK(LoadedVar2.BoolFloat.Get<float>()				== Var2.BoolFloat.Get<float>());
				CHECK(LoadedVar2.FloatInt.Get<FInt>()				== Var2.FloatInt.Get<FInt>());
				CHECK(LoadedVar2.NDC.Get<FNDC>()					== Var2.NDC.Get<FNDC>());
				CHECK(LoadedVar2.FloatIntArray.Get<TArray<FInt>>()	== Var2.FloatIntArray.Get<TArray<FInt>>());
				CHECK(LoadedVar2.IntVariantNDC.Get<TVariant<int32,FNDC>>().Get<FNDC>() ==
						    Var2.IntVariantNDC.Get<TVariant<int32,FNDC>>().Get<FNDC>());
			});
	}

	SECTION("StaticArray")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FStaticArrays> StaticArrays;
		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FStaticArrays{{true, false}, {{1},{2},{3}}});
				Batch.Save(FStaticArrays{});
			}, 
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FStaticArrays>() == FStaticArrays{{true, false}, {{1},{2},{3}}});
				CHECK(Batch.Load<FStaticArrays>() == FStaticArrays{});
			});
	}

	SECTION("NegativeOffsets")
	{
		// Bind FPartialAnchor with members at negative offsets, relative to FPartialMemory::Anchor
		const FDualStructId Id = IndexStruct<FIds, FPartialAnchor>();
		const int64 AnchorOffset = offsetof(FPartialMemory, Anchor);
		FMemberId Names[] = { FIds::IndexMember("Front"), FIds::IndexMember("FrontArray"), FIds::IndexMember("Own") };
		FMemberSpec Specs[3];
		FMemberBinding Members[] = {
			BindMember<int32, FDefaultRuntime>(int64(offsetof(FPartialMemory, Front)) - AnchorOffset, Specs[0]),
			BindMember<TArray<int32>, FDefaultRuntime>(int64(offsetof(FPartialMemory, FrontArray)) - AnchorOffset, Specs[1]),
			BindMember<int32, FDefaultRuntime>(offsetof(FPartialAnchor, Own), Specs[2]),
		};
		GSchemas.BindStruct(Id, Members, FStructSpec{Id, NoId, 0, EMemberPresence::AllowSparse, Names, Specs});

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FPartialMemory{-7, {1, 2, 3}, {42}}.Anchor);

				// Only the members that differ from the default, including those in front of the anchor
				FPartialMemory Default = {5, {9}, {1}};
				CHECK(Batch.SaveDelta(FPartialMemory{5, {9, 10}, {1}}.Anchor, Default.Anchor));
				CHECK(!Batch.SaveDelta(Default.Anchor, Default.Anchor));
			},
			[](FBatchLoader& Batch)
			{
				CHECK(LoadPartialMemory(Batch) == FPartialMemory{-7, {1, 2, 3}, {42}});
				CHECK(LoadPartialMemory(Batch, {5, {9}, {1}}) == FPartialMemory{5, {9, 10}, {1}});
			});

		GSchemas.DropStruct(Id);
	}

	// A struct's layout changes while a mounted batch still has plans for it, like a data-defined struct being recompiled.
	SECTION("DroppedSchemaLoadPlan")
	{
		BindRecompiled(/*bNewLayout*/ false);

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FRecompiled{1, 2, {3}});
			},
			[](FBatchLoader& Batch)
			{
				const FDualStructId Id = IndexStruct<FIds, FRecompiled>();
				// Swap offsets in the existing schema binding to make sure load plans don't use it after free
				int32* Offsets = const_cast<int32*>(GSchemas.GetStruct(Id).GetOffsets());
				Swap(Offsets[0], Offsets[1]);
				// Drop and rebind the struct with a new layout without impacting the existing load plans
				GSchemas.DropStruct(Id);
				BindRecompiled(/*bNewLayout*/ true);
				CHECK(Batch.Load<FRecompiled>() == FRecompiled{1, 2, {3}});

				GSchemas.DropStruct(Id);
				BindRecompiled(/*bNewLayout*/ false);
			});

		GSchemas.DropStruct(IndexStruct<FIds, FRecompiled>());
	}

	// A lowered binding must not replace the shared schema's direct load plan.
	SECTION("LoweredBindingPreservesDirectLoadPlan")
	{
		const FDualStructId IntAndArray = IndexStruct<FIds, FIntAndArray>();
		const FSplitStructId LoweredToDirect(FBindId(IndexSiblingStruct("FLoweredIntAndArray")), IntAndArray);
		const FSplitStructId LoweredOnly(FBindId(IndexSiblingStruct("FLoweredOnlyIntAndArray")), FDeclId(IndexSiblingStruct("FLoweredOnlyDecl")));
		BindIntAndArray(IntAndArray);						// FIntAndArray schema gets its own load plan
		BindIntAndArray(LoweredToDirect);					// FIntAndArray schema also gets a mapped load plan
		BindIntAndArray(LoweredOnly);						// FLoweredOnlyDecl schema only gets a mapped load plan and stays unbound
		BindLoweredMembers(LoweredToDirect, LoweredOnly);	// LoweredOnly member second, so FLoweredOnlyDecl is still unbound when FIntAndArray is mapped

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FLoweredMembers{{1, {2}}, {3, {4}}});	// Saves the FLoweredMembers, FIntAndArray and FLoweredOnlyDecl schemas
				Batch.Save(FIntAndArray{5, {6}});					// Reuses the FIntAndArray schema
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FLoweredMembers>() == FLoweredMembers{{1, {2}}, {3, {4}}});	// Loads both members with mapped load plans
				CHECK(Batch.Load<FIntAndArray>() == FIntAndArray{5, {6}});						// Loads with FIntAndArray's own load plan
			});

		GSchemas.DropStruct(IndexStruct<FIds, FLoweredMembers>());
		GSchemas.DropStruct(LoweredOnly.BindId);
		GSchemas.DropStruct(LoweredToDirect.BindId);
		GSchemas.DropStruct(IntAndArray);
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////
// Memberwise bindings, see NessBindMember.h

// Test stand-ins for the member macros that list members as tag types
#define NESS_TEST_BEGIN_MEMBERS(S, SaveState, LoadState) \
	using this_t = S; \
	using FDiffScope = TDiffScope<this_t>; \
	using FSaveScope = TSaveScope<this_t, SaveState>; \
	using FLoadScope = TLoadScope<this_t, LoadState>; \
	using FRuntime = FDefaultRuntime; \
	static constexpr uint64 kBaseCount = __COUNTER__ + 1;

#define NESS_TEST_INDEX_MEMBER(M) \
	static M MemberAt(TMemberIndex<__COUNTER__ - kBaseCount>);

#define NESS_TEST_MEMBER(M) \
	struct M : TRegularMember<decltype(this_t::M), FRuntime> \
	{ \
		static constexpr char Name_[] = #M; \
		static constexpr auto Pointer_ = &this_t::M; \
		static constexpr uint8 Metadata_ = 0; \
	}; \
	NESS_TEST_INDEX_MEMBER(M)

#define NESS_TEST_RETYPED_MEMBER(M, T) \
	struct M : TRegularMember<T, FRuntime> \
	{ \
		static constexpr char Name_[] = #M; \
		static constexpr auto Pointer_ = &this_t::M; \
		static constexpr uint8 Metadata_ = 0; \
	}; \
	NESS_TEST_INDEX_MEMBER(M)

#define NESS_TEST_CUSTOM_MEMBER(M, ...) \
	struct M : TSpecialMember<__VA_ARGS__> \
	{ \
		static constexpr char Name_[] = #M; \
		static constexpr auto Pointer_ = &this_t::M; \
		static constexpr uint8 Metadata_ = 0; \
	}; \
	NESS_TEST_INDEX_MEMBER(M)

#define NESS_TEST_SYNTHETIC_MEMBER(M, ...) \
	struct M : TSpecialMember<__VA_ARGS__> \
	{ \
		static constexpr char Name_[] = #M; \
		static constexpr uint8 Metadata_ = 0; \
	}; \
	NESS_TEST_INDEX_MEMBER(M)

#define NESS_TEST_SUPER_MEMBER(SuperType) \
	struct Super_ : TSuperMember<SuperType, FRuntime> {}; \
	NESS_TEST_INDEX_MEMBER(Super_)

#define NESS_TEST_END_MEMBERS() \
	static constexpr uint16 kMemberCount = __COUNTER__ - kBaseCount; \
	template <uint16 I> using TMemberAt = decltype(MemberAt(TMemberIndex<I>{}));

template<class T>
using TDefaultRange = TMemberSpec<T, ESizeType::S32>;

// Binds a TDenseMemberwiseBinding or TSparseMemberwiseBinding for the duration of a test
template<class Binding>
struct TScopedMemberwiseBinding
{
	static constexpr bool					bSparse = Binding::Occupancy == EMemberPresence::AllowSparse;

	FSplitStructId							Id;
	TCustomSpecifier<FIds, Binding::NumNamed>		Spec{GPredeclarations};
	Binding									Instance;
	const typename Binding::Type			Default{}; // Only bound by sparse bindings

	TScopedMemberwiseBinding()
	: Id(IndexStruct<FIds, typename Binding::Type>())
	, Instance(Spec)
	{
		FStructSpec Decl = {	Id.DeclId,
								Spec.Super,
								Spec.Version,
								Binding::Occupancy,
								MakeArrayView(Instance.MemberIds.data(),
								Binding::NumNamed),
								MakeArrayView(Spec.Members.data(), Binding::NumNamed),
								Private::GetMemberMetadata<typename Binding::SerializerType>() };
		GCustoms.BindStruct(Id.BindId, Instance, Decl, Spec.LoweredInners);

		// Sparse bindings always register a default instance, like BindMemberwise() and reflected types do
		if constexpr (bSparse)
		{
			GDefaults.BindStatic(Id.BindId, &Default);
		}
	}

	~TScopedMemberwiseBinding()
	{
		if constexpr (bSparse)
		{
			GDefaults.Drop(Id.BindId);
		}
		GCustoms.DropStruct(Id.BindId);
	}
};

struct FMemberwise
{
	// Plain members
	int32						Int = 0;
	EFlat1						Enum = EFlat1::A;
	FInt						Struct = {0};
	TArray<int32>				Ints;
	TArray<FInt>				Structs;
	TArray<TArray<int32>>		NestedInts;
	int32						Fixed[3] = {};	// Saved as a struct with members 0, 1 and 2

	// Retyped member, saved as EFlat2
	uint8						RawEnum = 0;

	// Custom members
	int32						Biased = 0;		// Saved as Biased + 1
	TUniquePtr<FInt>			Unique;			// Saved as FInt, never null
	TArray<TUniquePtr<FInt>>	Uniques;		// Saved as FInt range
	TArray<int32>				Halves;			// Saved as range of doubled values
	TArray<bool>				Bits;			// Saved and loaded as is, bulk copied

	// Only saved via synthetic members
	int32						Width = 0;		// Saved as number of items in each row of Rows
	TArray<int32>				Grid;			// Saved as Rows, a nested range
	FInt						Dynamic = {0};	// Saved as dynamic struct
	TArray<FInt>				Dynamics;		// Saved as dynamic struct range

	// Never saved, set when loading from synthetic Sum member
	int32						Checksum = 0;

	bool operator==(const FMemberwise& O) const
	{
		auto SameUniques = [](const TArray<TUniquePtr<FInt>>& A, const TArray<TUniquePtr<FInt>>& B)
		{
			return Algo::Compare(A, B, [](const TUniquePtr<FInt>& X, const TUniquePtr<FInt>& Y) { return *X == *Y; });
		};

		return	Int == O.Int && Enum == O.Enum && Struct == O.Struct &&
				Ints == O.Ints && Structs == O.Structs && NestedInts == O.NestedInts && Algo::Compare(Fixed, O.Fixed) && RawEnum == O.RawEnum &&
				Biased == O.Biased && *Unique == *O.Unique && SameUniques(Uniques, O.Uniques) && Halves == O.Halves &&
				Bits == O.Bits &&
				Width == O.Width && Grid == O.Grid && Dynamic == O.Dynamic && Dynamics == O.Dynamics && Checksum == O.Checksum;
	}
};
NESS_NAME_STRUCT(Ness::Test, FMemberwise);

static FMemberwise MakeEmptyMemberwise()
{
	FMemberwise Out;
	Out.Unique = MakeUnique<FInt>(FInt{0});
	return Out;
}

static FMemberwise MakeFullMemberwise()
{
	FMemberwise Out;
	Out.Int = -5;
	Out.Enum = EFlat1::B;
	Out.Struct = {7};
	Out.Ints = {1, 2, 3};
	Out.Structs = {{4}, {5}};
	Out.NestedInts = {{}, {6}, {7, 8}};
	Out.Fixed[0] = 19;
	Out.Fixed[2] = 20;
	Out.RawEnum = static_cast<uint8>(EFlat2::B);
	Out.Biased = 100;
	Out.Unique = MakeUnique<FInt>(FInt{9});
	Out.Uniques.Add(MakeUnique<FInt>(FInt{10}));
	Out.Uniques.Add(MakeUnique<FInt>(FInt{11}));
	Out.Halves = {12, 13, 14};
	Out.Bits = {true, false, true, true, false, false, true, false, true};
	Out.Width = 2;
	Out.Grid = {1, 2, 3, 4, 5, 6};
	Out.Dynamic = {15};
	Out.Dynamics = {{16}, {17}, {18}};
	Out.Checksum = Out.Int + Out.Biased;
	return Out;
}

struct FMemberwiseSerializer
{
	struct FSaveState { int32 NumBiasedSaved = -1; };
	struct FLoadState { int32 Sum = 0; bool bPrepared = false; };

NESS_TEST_BEGIN_MEMBERS(FMemberwise, FSaveState, FLoadState)
	NESS_TEST_MEMBER(Int)
	NESS_TEST_MEMBER(Enum)
	NESS_TEST_MEMBER(Struct)
	NESS_TEST_MEMBER(Ints)
	NESS_TEST_MEMBER(Structs)
	NESS_TEST_MEMBER(NestedInts)
	NESS_TEST_MEMBER(Fixed)
	NESS_TEST_RETYPED_MEMBER(RawEnum, EFlat2)
	NESS_TEST_CUSTOM_MEMBER(Biased, int32)
	NESS_TEST_CUSTOM_MEMBER(Unique, FInt)
	NESS_TEST_CUSTOM_MEMBER(Uniques, TDefaultRange<FInt>)
	NESS_TEST_CUSTOM_MEMBER(Halves, TDefaultRange<int32>)
	NESS_TEST_CUSTOM_MEMBER(Bits, TDefaultRange<bool>)
	NESS_TEST_SYNTHETIC_MEMBER(Rows, TMemberSpec<int32, ESizeType::S32, ESizeType::S32>)
	NESS_TEST_SYNTHETIC_MEMBER(DynamicStruct, FDynamicStruct)
	NESS_TEST_SYNTHETIC_MEMBER(DynamicStructs, TDefaultRange<FDynamicStruct>)
	NESS_TEST_SYNTHETIC_MEMBER(Sum, int32)
NESS_TEST_END_MEMBERS()

	using FUniques = TArray<TUniquePtr<FInt>>;

	// Custom leaf
	static bool Diff(Biased, int32 A, int32 B, FDiffScope&)								{ return A != B; }
	static void Save(Biased, TOut<int32> Out, int32 In, FSaveScope& Op)					{ Out = In + 1; ++Op.State.NumBiasedSaved; }
	static void Load(Biased, int32& Out, TIn<int32> In, FLoadScope&)					{ Out = In - 1; }

	// Custom struct
	static bool Diff(Unique, const TUniquePtr<FInt>& A, const TUniquePtr<FInt>& B, FDiffScope&)		{ return !(*A == *B); }
	static void Save(Unique, TOut<FInt> Out, const TUniquePtr<FInt>& In, FSaveScope&)				{ Out.SaveFull(*In); }
	static void Load(Unique, TUniquePtr<FInt>& Out, TIn<FInt> In, FLoadScope&)						{ Out = MakeUnique<FInt>(In.Load()); }

	// Custom struct range, saved and loaded with projections
	static bool Diff(Uniques, const FUniques& A, const FUniques& B, FDiffScope&)
	{
		return !Algo::Compare(A, B, [](const TUniquePtr<FInt>& X, const TUniquePtr<FInt>& Y) { return *X == *Y; });
	}
	static void Save(Uniques, TOutRange<FInt> Out, const FUniques& In, FSaveScope&)
	{
		Out.SaveAllFull(In, [](const TUniquePtr<FInt>& Ptr) -> const FInt& { return *Ptr; });
	}
	static void Load(Uniques, FUniques& Out, TInRange<FInt> In, FLoadScope&)
	{
		In.LoadAll(Out, [](TIn<FInt> Item) { return MakeUnique<FInt>(Item.Load()); });
	}

	// Custom leaf range, saved by filling in allocated items
	static bool Diff(Halves, const TArray<int32>& A, const TArray<int32>& B, FDiffScope&)	{ return A != B; }
	static void Save(Halves, TOutRange<int32> Out, const TArray<int32>& In, FSaveScope&)
	{
		auto Items = Out.New(In.Num());
		uint64 Idx = 0;
		for (int32 Half : In)
		{
			Items[Idx++] = Half * 2;
		}
	}
	static void Load(Halves, TArray<int32>& Out, TInRange<int32> In, FLoadScope&)
	{
		In.LoadAll(Out, [](int32 Doubled) { return Doubled / 2; });
	}

	// Custom leaf range, saved and loaded as is
	static bool Diff(Bits, const TArray<bool>& A, const TArray<bool>& B, FDiffScope&)		{ return A != B; }
	static void Save(Bits, TOutRange<bool> Out, const TArray<bool>& In, FSaveScope&)		{ Out.SaveAll(In); }
	static void Load(Bits, TArray<bool>& Out, TInRange<bool> In, FLoadScope&)				{ In.LoadAll(Out); }

	// Synthetic nested range
	static bool Diff(Rows, FDiffScope& Op)
	{
		return Op.A.Width != Op.B.Width || Op.A.Grid != Op.B.Grid;
	}
	static void Save(Rows, TOutRange<int32, 2> Out, FSaveScope& Op)
	{
		const int32 Width = Op.Src.Width;
		const int32 NumRows = Width ? Op.Src.Grid.Num() / Width : 0;
		TFiller<int32, 2> Filler(Out.New(NumRows));
		for (int32 Row = 0; Row < NumRows; ++Row)
		{
			Filler.AddRange().SaveAll(MakeArrayView(Op.Src.Grid.GetData() + Row * Width, Width));
		}
	}
	static void Load(Rows, TInRange<int32, 2> In, FLoadScope& Op)
	{
		Op.Dst.Width = 0;
		Op.Dst.Grid.Reset();
		for (TInRange<int32> Row : In)
		{
			Op.Dst.Width = static_cast<int32>(Row.Num());
			for (int32 Value : Row)
			{
				Op.Dst.Grid.Add(Value);
			}
		}
	}

	// Synthetic dynamic struct
	static bool Diff(DynamicStruct, FDiffScope& Op)										{ return !(Op.A.Dynamic == Op.B.Dynamic); }
	static void Save(DynamicStruct, TOut<FDynamicStruct> Out, FSaveScope& Op)			{ Out.SaveFull(&Op.Src.Dynamic, IndexStruct<FIds, FInt>()); }
	static void Load(DynamicStruct, TIn<FDynamicStruct> In, FLoadScope& Op)				{ In.Load(&Op.Dst.Dynamic); }

	// Synthetic dynamic struct range, loaded into items that are created up front
	static bool Diff(DynamicStructs, FDiffScope& Op)									{ return Op.A.Dynamics != Op.B.Dynamics; }
	static void Save(DynamicStructs, TOutRange<FDynamicStruct> Out, FSaveScope& Op)
	{
		Out.SaveAllFull(Op.Src.Dynamics, IndexStruct<FIds, FInt>(), [](const FInt& Item) -> const void* { return &Item; });
	}
	static void Load(DynamicStructs, TInRange<FDynamicStruct> In, FLoadScope& Op)
	{
		Op.Dst.Dynamics.SetNum(static_cast<int32>(In.Num()));
		In.LoadInto(Op.Dst.Dynamics, [](FInt& Item) -> void* { return &Item; });
	}

	// Synthetic leaf that passes state from load to FinishLoad
	static bool Diff(Sum, FDiffScope& Op)												{ return Op.A.Int + Op.A.Biased != Op.B.Int + Op.B.Biased; }
	static void Save(Sum, TOut<int32> Out, FSaveScope& Op)								{ Out = Op.Src.Int + Op.Src.Biased; }
	static void Load(Sum, TIn<int32> In, FLoadScope& Op)								{ Op.State.Sum = In; }

	static FSaveState PrepareSave(const this_t&, const FSaveContext&)					{ return {.NumBiasedSaved = 0}; }
	static void FinishSave(FSaveScope& Op)												{ CHECK(Op.State.NumBiasedSaved == 1); }
	static FLoadState PrepareLoad(this_t&)												{ return {.bPrepared = true}; }
	static void FinishLoad(FLoadScope& Op)												{ CHECK(Op.State.bPrepared); Op.Dst.Checksum = Op.State.Sum; }
};

struct FSparseBase
{
	int32 A = 1;
	int32 B = 2;
	bool operator==(const FSparseBase&) const = default;
};
NESS_REFLECT_STRUCT(Ness::Test, FSparseBase, void, A, B);

struct FSparseDerived : FSparseBase
{
	int32			C = 3;
	FInt			D = {4};
	TArray<int32>	E;
	int32			F = 6;	// Custom, saved as F + 1
	bool operator==(const FSparseDerived&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FSparseDerived);

struct FSparseDerivedSerializer
{
NESS_TEST_BEGIN_MEMBERS(FSparseDerived, FNoState, FNoState)
	NESS_TEST_SUPER_MEMBER(FSparseBase)
	NESS_TEST_MEMBER(C)
	NESS_TEST_MEMBER(D)
	NESS_TEST_MEMBER(E)
	NESS_TEST_CUSTOM_MEMBER(F, int32)
NESS_TEST_END_MEMBERS()

	static bool Diff(F, int32 A, int32 B, FDiffScope&)									{ return A != B; }
	static void Save(F, TOut<int32> Out, int32 In, FSaveScope&)							{ Out = In + 1; }
	static void Load(F, int32& Out, TIn<int32> In, FLoadScope&)							{ Out = In - 1; }
};

// Has a memberwise-bound super that in turn has a schema-bound super
struct FSparseTop : FSparseDerived
{
	int32 G = 7;
	bool operator==(const FSparseTop&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FSparseTop);

struct FSparseTopSerializer
{
NESS_TEST_BEGIN_MEMBERS(FSparseTop, FNoState, FNoState)
	NESS_TEST_SUPER_MEMBER(FSparseDerived)
	NESS_TEST_MEMBER(G)
NESS_TEST_END_MEMBERS()
};

#define NESS_TEST_FLAGGED_MEMBER(M, METADATA) \
	struct M : TRegularMember<decltype(this_t::M), FRuntime> \
	{ \
		static constexpr char Name_[] = #M; \
		static constexpr auto Pointer_ = &this_t::M; \
		static constexpr uint8 Metadata_ = METADATA; \
	}; \
	NESS_TEST_INDEX_MEMBER(M)

struct FFlaggedSparse
{
	int32 A = 0;
	int32 B = 0;
	int32 C = 0;
};
NESS_NAME_STRUCT(Ness::Test, FFlaggedSparse);

struct FFlaggedDense
{
	int32 A = 0;
	int32 B = 0;
};
NESS_NAME_STRUCT(Ness::Test, FFlaggedDense);

struct FUnflaggedSparse
{
	int32 A = 0;
	int32 B = 0;
};
NESS_NAME_STRUCT(Ness::Test, FUnflaggedSparse);

struct FFlaggedSparseSerializer
{
NESS_TEST_BEGIN_MEMBERS(FFlaggedSparse, FNoState, FNoState)
	NESS_TEST_FLAGGED_MEMBER(A, 0)
	NESS_TEST_FLAGGED_MEMBER(B, 1)
	NESS_TEST_FLAGGED_MEMBER(C, 2)
NESS_TEST_END_MEMBERS()
};

struct FFlaggedDenseSerializer
{
NESS_TEST_BEGIN_MEMBERS(FFlaggedDense, FNoState, FNoState)
	NESS_TEST_FLAGGED_MEMBER(A, 0)
	NESS_TEST_FLAGGED_MEMBER(B, 1)
NESS_TEST_END_MEMBERS()
};

struct FUnflaggedSparseSerializer
{
NESS_TEST_BEGIN_MEMBERS(FUnflaggedSparse, FNoState, FNoState)
	NESS_TEST_FLAGGED_MEMBER(A, 0)
	NESS_TEST_FLAGGED_MEMBER(B, 0)
NESS_TEST_END_MEMBERS()
};

#undef NESS_TEST_FLAGGED_MEMBER

template<class Binding>
static TArray<uint8> GetDeclaredMetadata()
{
	TOptional<Binding> Instance;
	const FBindId Id = BindMemberwise<Binding, FDefaultRuntime, false>(Instance);
	const FStructDeclaration* Declaration = GCustoms.FindDeclaration(Id);
	check(Declaration);
	const TConstArrayView<uint8> Metadata = Declaration->GetMetadata<uint8>();
	TArray<uint8> Out(Metadata.GetData(), Metadata.Num());
	GCustoms.DropStruct(Id);
	return Out;
}

static FSparseTop MakeSparseTop(int32 A, int32 C, int32 G)
{
	FSparseTop Out;
	Out.A = A;
	Out.C = C;
	Out.G = G;
	return Out;
}

// Dense struct, i.e. all its members are saved whenever it is saved
struct FDensePoint
{
	int32 X = 0;
	int32 Y = 0;
	bool operator==(const FDensePoint&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FDensePoint);

struct FDensePointSerializer
{
NESS_TEST_BEGIN_MEMBERS(FDensePoint, FNoState, FNoState)
	NESS_TEST_MEMBER(X)
	NESS_TEST_MEMBER(Y)
NESS_TEST_END_MEMBERS()
};

// Sparse struct with a dense struct member
struct FPointHolder
{
	FDensePoint	Point;
	int32		Int = 0;
	bool operator==(const FPointHolder&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FPointHolder);

struct FPointHolderSerializer
{
NESS_TEST_BEGIN_MEMBERS(FPointHolder, FNoState, FNoState)
	NESS_TEST_MEMBER(Point)
	NESS_TEST_MEMBER(Int)
NESS_TEST_END_MEMBERS()

	// Counts the instances that were loaded
	inline static int32 NumLoaded = 0;
	static void FinishLoad(FLoadScope&) { ++NumLoaded; }
};

// Uni range members of a memberwise binding are saved and loaded like those of schema-bound structs
struct FUniHolder
{
	TOptional<FUniPoint>			Opt;
	TOptional<TOptional<FUniPoint>>	Nested;
	bool operator==(const FUniHolder&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FUniHolder);

struct FUniHolderSerializer
{
NESS_TEST_BEGIN_MEMBERS(FUniHolder, FNoState, FNoState)
	NESS_TEST_MEMBER(Opt)
	NESS_TEST_MEMBER(Nested)
NESS_TEST_END_MEMBERS()
};

// Lacks a default constructor, new instances are made by FNoDefaultCtorSerializer::ConstructDefault()
struct FNoDefaultCtor
{
	int32 X;
	int32 Y;
	explicit FNoDefaultCtor(int32 InX, int32 InY = 2) : X(InX), Y(InY) {}
	bool operator==(const FNoDefaultCtor&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FNoDefaultCtor);

struct FNoDefaultCtorSerializer
{
NESS_TEST_BEGIN_MEMBERS(FNoDefaultCtor, FNoState, FNoState)
	NESS_TEST_MEMBER(X)
	NESS_TEST_MEMBER(Y)
NESS_TEST_END_MEMBERS()

	static void ConstructDefault(void* Dst) { ::new (Dst) FNoDefaultCtor(1); }

	// Counts the instances that were loaded
	inline static int32 NumLoaded = 0;
	static void FinishLoad(FLoadScope&) { ++NumLoaded; }
};

// Ranges of sparse custom-bound structs. An item that equals the default instance of its type is saved without members.
struct FMemberlessItems
{
	TArray<FPointHolder>	Items;
	TArray<FNoDefaultCtor>	Unconstructed;
	bool operator==(const FMemberlessItems&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FMemberlessItems);

struct FMemberlessItemsSerializer
{
NESS_TEST_BEGIN_MEMBERS(FMemberlessItems, FNoState, FNoState)
	NESS_TEST_MEMBER(Items)
	NESS_TEST_MEMBER(Unconstructed)
NESS_TEST_END_MEMBERS()
};

// Dense struct with a sparse custom-bound member, which is saved without members when it equals the baseline's
struct FDenseOuter
{
	FPointHolder	Holder;
	int32			Int = 0;
	bool operator==(const FDenseOuter&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FDenseOuter);

struct FDenseOuterSerializer
{
NESS_TEST_BEGIN_MEMBERS(FDenseOuter, FNoState, FNoState)
	NESS_TEST_MEMBER(Holder)
	NESS_TEST_MEMBER(Int)
NESS_TEST_END_MEMBERS()
};

// Dense struct with a uni range of sparse custom-bound structs, whose item is saved without members when it equals the baseline's
struct FDenseOptHolder
{
	TOptional<FPointHolder>	Opt;
	int32					Int = 0;
	bool operator==(const FDenseOptHolder&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FDenseOptHolder);

struct FDenseOptHolderSerializer
{
NESS_TEST_BEGIN_MEMBERS(FDenseOptHolder, FNoState, FNoState)
	NESS_TEST_MEMBER(Opt)
	NESS_TEST_MEMBER(Int)
NESS_TEST_END_MEMBERS()
};

// Pairs that lack a default constructor, since FNDC does, whose elements are constructed when loaded
struct FMemberlessPairs
{
	TArray<TPair<FNDC, FPointHolder>> Pairs;
	bool operator==(const FMemberlessPairs&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FMemberlessPairs);

struct FMemberlessPairsSerializer
{
NESS_TEST_BEGIN_MEMBERS(FMemberlessPairs, FNoState, FNoState)
	NESS_TEST_MEMBER(Pairs)
NESS_TEST_END_MEMBERS()
};

// Dense struct whose constructor changes a sparse member from the default instance of its type
struct FDenseSlot
{
	FPointHolder Holder{{0, 0}, 7};
	bool operator==(const FDenseSlot&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FDenseSlot);

struct FDenseSlotSerializer
{
NESS_TEST_BEGIN_MEMBERS(FDenseSlot, FNoState, FNoState)
	NESS_TEST_MEMBER(Holder)
NESS_TEST_END_MEMBERS()
};

struct FDenseSlots
{
	TArray<FDenseSlot> Slots;
	TArray<FDenseSlot> DeltaSlots;
	bool operator==(const FDenseSlots&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FDenseSlots);

struct FDenseSlotsSerializer
{
NESS_TEST_BEGIN_MEMBERS(FDenseSlots, FNoState, FNoState)
	NESS_TEST_MEMBER(Slots)
	NESS_TEST_CUSTOM_MEMBER(DeltaSlots, TDefaultRange<FDenseSlot>)
NESS_TEST_END_MEMBERS()

	static bool Diff(DeltaSlots, const TArray<FDenseSlot>& A, const TArray<FDenseSlot>& B, FDiffScope&)	{ return A != B; }
	static void Save(DeltaSlots, TOutRange<FDenseSlot> Out, const TArray<FDenseSlot>& In, FSaveScope&)	{ Out.SaveAllDelta(In); }
	static void Load(DeltaSlots, TArray<FDenseSlot>& Out, TInRange<FDenseSlot> In, FLoadScope&)			{ In.LoadAll(Out); }
};

struct FDenseSlotMap
{
	TMap<int32, FDenseSlot> Map;
};
NESS_REFLECT_STRUCT(Ness::Test, FDenseSlotMap, void, Map);

// Sparse struct that can be a set element
struct FSparseKey
{
	int32 Int = 0;
	bool operator==(const FSparseKey&) const = default;
	friend uint32 GetTypeHash(FSparseKey Key) { return ::GetTypeHash(Key.Int); }
};
NESS_NAME_STRUCT(Ness::Test, FSparseKey);

struct FSparseKeySerializer
{
NESS_TEST_BEGIN_MEMBERS(FSparseKey, FNoState, FNoState)
	NESS_TEST_MEMBER(Int)
NESS_TEST_END_MEMBERS()

	// Counts the instances that were loaded
	inline static int32 NumLoaded = 0;
	static void FinishLoad(FLoadScope&) { ++NumLoaded; }
};

struct FSparseKeys
{
	TSet<FSparseKey> Keys;
};
NESS_REFLECT_STRUCT(Ness::Test, FSparseKeys, void, Keys);

struct FSparseKeyMap
{
	TMap<FSparseKey, FPointHolder> Map;
};
NESS_REFLECT_STRUCT(Ness::Test, FSparseKeyMap, void, Map);

// Only has a super, i.e. zero named members
struct FSuperOnly : FSparseBase
{
	bool operator==(const FSuperOnly&) const = default;
};
NESS_NAME_STRUCT(Ness::Test, FSuperOnly);

struct FSuperOnlySerializer
{
NESS_TEST_BEGIN_MEMBERS(FSuperOnly, FNoState, FNoState)
	NESS_TEST_SUPER_MEMBER(FSparseBase)
NESS_TEST_END_MEMBERS()
};

// Saves a range of sparse structs that are delta-saved from the context default, if any
struct FSparseItems
{
	TArray<FSparseBase> Items;
};
NESS_NAME_STRUCT(Ness::Test, FSparseItems);

struct FSparseItemsSerializer
{
NESS_TEST_BEGIN_MEMBERS(FSparseItems, FNoState, FNoState)
	NESS_TEST_CUSTOM_MEMBER(Items, TDefaultRange<FSparseBase>)
NESS_TEST_END_MEMBERS()

	static bool Diff(Items, const TArray<FSparseBase>& A, const TArray<FSparseBase>& B, FDiffScope&)	{ return A != B; }
	static void Save(Items, TOutRange<FSparseBase> Out, const TArray<FSparseBase>& In, FSaveScope&)		{ Out.SaveAllDelta(In); }
	static void Load(Items, TArray<FSparseBase>& Out, TInRange<FSparseBase> In, FLoadScope&)			{ In.LoadAll(Out); }
};

static FSparseDerived MakeSparse(int32 A, int32 B, int32 C, int32 D, TArray<int32> E, int32 F)
{
	FSparseDerived Out;
	Out.A = A;
	Out.B = B;
	Out.C = C;
	Out.D = {D};
	Out.E = MoveTemp(E);
	Out.F = F;
	return Out;
}

static bool HasDiffNamed(const FDiffContext& Ctx, FAnsiStringView Name)
{
	const FOptionalMemberId Id = FIds::IndexMember(Name);
	return Ctx.Diffs.ContainsByPredicate([Id](const FDiffNode& Node) { return Node.Name == Id; });
}

TEST_CASE_NAMED(FNessMemberwiseTest, "System::Core::Serialization::Ness::Memberwise", "[Core][Ness][SmokeFilter]")
{
	DbgVis::FIdScope _(GNames, "SensName");

	SECTION("MemberwiseDense")
	{
		TScopedDefaultEnumDeclaration<EFlat1, EEnumMode::Flat> Flat1;
		TScopedDefaultEnumDeclaration<EFlat2, EEnumMode::Flat> Flat2;
		TScopedDefaultStructBinding<FInt> Int;
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FMemberwiseSerializer>> Memberwise;

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(MakeEmptyMemberwise());
				Batch.Save(MakeFullMemberwise());
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FMemberwise>() == MakeEmptyMemberwise());
				CHECK(Batch.Load<FMemberwise>() == MakeFullMemberwise());
			});
	}

	SECTION("MemberwiseDenseDiff")
	{
		TScopedDefaultEnumDeclaration<EFlat1, EEnumMode::Flat> Flat1;
		TScopedDefaultEnumDeclaration<EFlat2, EEnumMode::Flat> Flat2;
		TScopedDefaultStructBinding<FInt> Int;
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FMemberwiseSerializer>> Memberwise;
		const FBindId Id = Memberwise.Id.BindId;
		const FBindContext BindCtx{{GSchemas, GCustoms}, GNoDynamicIds};

		const FMemberwise Full = MakeFullMemberwise();
		CHECK(!DiffStructs(&Full, &Full, Id, BindCtx));

		// Different kinds of members are diffed
		auto DiffsFull = [&](void (*Change)(FMemberwise&))
		{
			FMemberwise Changed = MakeFullMemberwise();
			Change(Changed);
			return DiffStructs(&Full, &Changed, Id, BindCtx);
		};
		CHECK(DiffsFull([](FMemberwise& X) { X.Struct.X++; }));
		CHECK(DiffsFull([](FMemberwise& X) { X.NestedInts[2][1]++; }));
		CHECK(DiffsFull([](FMemberwise& X) { X.RawEnum = 0; }));
		CHECK(DiffsFull([](FMemberwise& X) { X.Uniques[0]->X++; }));
		CHECK(DiffsFull([](FMemberwise& X) { X.Grid[5]++; }));
		CHECK(DiffsFull([](FMemberwise& X) { X.Dynamics[2].X++; }));
		CHECK(!DiffsFull([](FMemberwise& X) { X.Checksum++; })); // Not a member

		// Tracking diffs stop at the first diffing member by default or gather all of them
		FMemberwise Changed = MakeFullMemberwise();
		Changed.Int++;			// Also changes synthetic Sum
		Changed.Ints.Add(0);
		Changed.Struct.X++;
		Changed.Unique->X++;
		Changed.Grid[0]++;		// Synthetic range diffs aren't tracked

		FDiffContext FirstCtx{BindCtx};
		CHECK(DiffStructs(&Full, &Changed, Id, FirstCtx));
		CHECK(HasDiffNamed(FirstCtx, "Int"));
		CHECK(!HasDiffNamed(FirstCtx, "Struct"));
		CHECK(!HasDiffNamed(FirstCtx, "Ints"));

		FDiffContext AllCtx{BindCtx};
		AllCtx.GatherMode = EDiffGather::All;
		CHECK(DiffStructs(&Full, &Changed, Id, AllCtx));
		CHECK(HasDiffNamed(AllCtx, "Int"));
		CHECK(HasDiffNamed(AllCtx, "Struct"));
		CHECK(HasDiffNamed(AllCtx, "Ints"));
		CHECK(HasDiffNamed(AllCtx, "Unique"));
		CHECK(HasDiffNamed(AllCtx, "Sum"));
		CHECK(!HasDiffNamed(AllCtx, "Rows"));
		CHECK(!HasDiffNamed(AllCtx, "Enum"));
	}

	SECTION("MemberwiseSparse")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSparseBase> Base;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseDerivedSerializer>> Derived;

		Run([](FBatchSaver& Batch)
			{
				const FSparseDerived Default;
				CHECK(!Batch.SaveDelta(Default, Default));

				// Without a baseline everything is saved, including super
				Batch.Save(MakeSparse(10, 20, 30, 40, {50}, 60));

				// Only the super, the custom member or a regular member differs from the baseline
				CHECK(Batch.SaveDelta(MakeSparse(1, 9, 3, 4, {}, 6), Default));
				CHECK(Batch.SaveDelta(MakeSparse(1, 2, 3, 4, {}, 9), Default));
				CHECK(Batch.SaveDelta(MakeSparse(1, 2, 9, 4, {}, 6), Default));
			},
			[](FBatchLoader& Batch)
			{
				const FSparseDerived Default;
				CHECK(Batch.Load<FSparseDerived>() == MakeSparse(10, 20, 30, 40, {50}, 60));

				CHECK(Batch.Load(Default) == MakeSparse(1, 9, 3, 4, {}, 6));
				CHECK(Batch.Load(Default) == MakeSparse(1, 2, 3, 4, {}, 9));

				// Loading into something else than the baseline only overwrites the saved member
				CHECK(Batch.Load(MakeSparse(-1, -2, -3, -4, {-5}, -6)) == MakeSparse(-1, -2, 9, -4, {-5}, -6));
			});
	}

	SECTION("MemberwiseSuperChain")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSparseBase> Base;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseDerivedSerializer>> Derived;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseTopSerializer>> Top;

		Run([](FBatchSaver& Batch)
			{
				const FSparseTop Default;
				CHECK(!Batch.SaveDelta(Default, Default));

				// Without a baseline everything is saved, including both supers
				Batch.Save(MakeSparseTop(10, 30, 70));

				// Only the super's super differs, the unchanged super in between is skipped
				CHECK(Batch.SaveDelta(MakeSparseTop(9, 3, 7), Default));
				// Only the named member differs, both supers are omitted
				CHECK(Batch.SaveDelta(MakeSparseTop(1, 3, 9), Default));
			},
			[](FBatchLoader& Batch)
			{
				const FSparseTop Default;
				CHECK(Batch.Load<FSparseTop>() == MakeSparseTop(10, 30, 70));
				CHECK(Batch.Load(Default) == MakeSparseTop(9, 3, 7));
				CHECK(Batch.Load(Default) == MakeSparseTop(1, 3, 9));
			});
	}

	SECTION("MemberwiseSuperOnly")
	{
		TScopedDefaultStructBinding<FSparseBase> Base;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSuperOnlySerializer>> SuperOnly;

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FSuperOnly{{7, 8}});
				CHECK(!Batch.SaveDelta(FSuperOnly{}, FSuperOnly{}));
				CHECK(Batch.SaveDelta(FSuperOnly{{1, 9}}, FSuperOnly{}));
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FSuperOnly>() == FSuperOnly{{7, 8}});
				CHECK(Batch.Load(FSuperOnly{}) == FSuperOnly{{1, 9}});
			});
	}

	SECTION("BindMemberwise")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSparseBase> Base;

		// What struct registrations do once static init is over
		TOptional<TSparseMemberwiseBinding<FSparseDerivedSerializer>> Derived;
		TOptional<TDenseMemberwiseBinding<FSparseItemsSerializer>> Items;
		const FBindId DerivedId = BindMemberwise<TSparseMemberwiseBinding<FSparseDerivedSerializer>, FDefaultRuntime, true>(Derived);
		const FBindId ItemsId = BindMemberwise<TDenseMemberwiseBinding<FSparseItemsSerializer>, FDefaultRuntime, true>(Items);
		CHECK(Derived.IsSet());
		CHECK(Items.IsSet());

		// A default-constructed FSparseDerived isn't all zeroes and is kept as default instance
		const void* DerivedDefault = FDefaultRuntime::GetDefaults()->Find(DerivedId);
		REQUIRE(DerivedDefault);
		CHECK(*static_cast<const FSparseDerived*>(DerivedDefault) == FSparseDerived());

		// An empty array is all zeroes
		const void* ItemsDefault = FDefaultRuntime::GetDefaults()->Find(ItemsId);
		REQUIRE(ItemsDefault);
		CHECK(FMemory::MemIsZero(ItemsDefault, sizeof(FSparseItems)));

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(MakeSparse(10, 20, 30, 40, {50}, 60));
				Batch.Save(FSparseItems{{{5, 6}}});
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FSparseDerived>() == MakeSparse(10, 20, 30, 40, {50}, 60));
				CHECK(Batch.Load<FSparseItems>().Items == TArray<FSparseBase>{{5, 6}});
			});

		FDefaultRuntime::EditDefaults()->Drop(ItemsId);
		FDefaultRuntime::EditDefaults()->Drop(DerivedId);
		GCustoms.DropStruct(ItemsId);
		GCustoms.DropStruct(DerivedId);
	}

	SECTION("MemberwiseMetadata")
	{
		const uint8 ExpectedSparse[] = { 0, 1, 2 };
		const uint8 ExpectedDense[] = { 0, 1 };
		CHECK(Algo::Compare(GetDeclaredMetadata<TSparseMemberwiseBinding<FFlaggedSparseSerializer>>(), ExpectedSparse));
		CHECK(Algo::Compare(GetDeclaredMetadata<TDenseMemberwiseBinding<FFlaggedDenseSerializer>>(), ExpectedDense));
		CHECK(GetDeclaredMetadata<TSparseMemberwiseBinding<FUnflaggedSparseSerializer>>().IsEmpty());
	}

	SECTION("MemberwiseRangeItemDefaults")
	{
		TScopedDefaultStructBinding<FSparseBase> Base;
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FSparseItemsSerializer>> Items;

		// Differs from a default-constructed FSparseBase {1,2} to reveal which members were saved
		static const FSparseBase ItemDefault = {1, 99};
		FDefaultRuntime::EditDefaults()->BindStatic(Base.BindId, &ItemDefault);

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FSparseItems{{{5, 99}, {1, 99}, {7, 8}}});
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(FSparseItems{{{5, 99}, {1, 99}, {7, 8}}});
				Batch.Save(FSparseItems{});
			},
			[](FBatchLoader& Batch)
			{
				// Without context defaults all item members are saved
				CHECK(Batch.Load<FSparseItems>().Items == TArray<FSparseBase>{{5, 99}, {1, 99}, {7, 8}});

				// With context defaults only item members that differ from the default are saved
				CHECK(Batch.Load<FSparseItems>().Items == TArray<FSparseBase>{{5, 2}, {1, 2}, {7, 8}});
				CHECK(Batch.Load<FSparseItems>().Items.IsEmpty());
			});

		FDefaultRuntime::EditDefaults()->Drop(Base.BindId);
	}

	SECTION("MemberwiseSparseDefault")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;

		Run([](FBatchSaver& Batch)
			{
				Batch.Save(FPointHolder{{0, 0}, 6});
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(FPointHolder{{0, 0}, 6});
				Batch.Save(FPointHolder{{4, 0}, 0});
			},
			[](FBatchLoader& Batch)
			{
				// Without context defaults and baseline all members are saved
				CHECK(Batch.Load(FPointHolder{{-1, -2}, -3}) == FPointHolder{{0, 0}, 6});

				// With context defaults only members that differ from the registered default instance are saved
				CHECK(Batch.Load(FPointHolder{{-1, -2}, -3}) == FPointHolder{{-1, -2}, 6});
				CHECK(Batch.Load(FPointHolder{{-1, -2}, -3}) == FPointHolder{{4, 0}, -3});
			});
	}

	// A sparse custom-bound struct that equals what it is saved from is saved without members and isn't loaded
	SECTION("MemberwiseMemberless")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FMemberlessItemsSerializer>> Items;
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDenseOuterSerializer>> Outer;

		// Both the default instance and items that weren't saved are made by ConstructDefault()
		TOptional<TSparseMemberwiseBinding<FNoDefaultCtorSerializer>> NoDefaultCtor;
		const FBindId NoDefaultCtorId = BindMemberwise<TSparseMemberwiseBinding<FNoDefaultCtorSerializer>, FDefaultRuntime, true>(NoDefaultCtor);
		ON_SCOPE_EXIT
		{
			FDefaultRuntime::EditDefaults()->Drop(NoDefaultCtorId);
			GCustoms.DropStruct(NoDefaultCtorId);
		};

		static const auto MakeItems = []()
		{
			// Every other item equals the default instance of its type
			FMemberlessItems Out;
			Out.Items = {FPointHolder{{0, 0}, 5}, FPointHolder{}, FPointHolder{{3, 4}, 0}, FPointHolder{}};
			Out.Unconstructed.Emplace(7, 8);
			Out.Unconstructed.Emplace(1);
			Out.Unconstructed.Emplace(1, 9);
			Out.Unconstructed.Emplace(1, 2);
			return Out;
		};

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(MakeItems());

				// The holder equals the baseline's, a dense struct saves it anyway
				const FDenseOuter Base{{{1, 2}, 3}, 4};
				REQUIRE(Batch.SaveDelta(FDenseOuter{Base.Holder, 5}, Base));
			},
			[](FBatchLoader& Batch)
			{
				// Only the two items of each range that differ from the default instance were saved and are loaded
				const int32 NumHoldersBefore = FPointHolderSerializer::NumLoaded;
				const int32 NumNoDefaultCtorsBefore = FNoDefaultCtorSerializer::NumLoaded;
				CHECK(Batch.Load<FMemberlessItems>() == MakeItems());
				CHECK(FPointHolderSerializer::NumLoaded - NumHoldersBefore == 2);
				CHECK(FNoDefaultCtorSerializer::NumLoaded - NumNoDefaultCtorsBefore == 2);

				// The baseline changed the holder after saving, a struct that wasn't saved follows it
				const FDenseOuter Drifted{{{6, 7}, 8}, 9};
				const int32 NumHoldersBeforeOuter = FPointHolderSerializer::NumLoaded;
				CHECK(Batch.Load(Drifted) == FDenseOuter{Drifted.Holder, 5});
				CHECK(FPointHolderSerializer::NumLoaded == NumHoldersBeforeOuter);
			});
	}

	// The item of a uni range that equals the baseline's item is saved without members and the retained item isn't loaded
	SECTION("MemberwiseMemberlessUniItem")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDenseOptHolderSerializer>> OptHolder;

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();

				// A dense struct saves the optional even though its item equals the baseline's
				const FDenseOptHolder Base{FPointHolder{{1, 2}, 3}, 4};
				REQUIRE(Batch.SaveDelta(FDenseOptHolder{Base.Opt, 5}, Base));
				// Only Int of the item differs
				REQUIRE(Batch.SaveDelta(FDenseOptHolder{FPointHolder{{1, 2}, 30}, 4}, Base));
			},
			[](FBatchLoader& Batch)
			{
				// The baseline changed the item after saving, an item that wasn't saved follows it
				const FDenseOptHolder Drifted{FPointHolder{{6, 7}, 8}, 9};
				const int32 NumHoldersBefore = FPointHolderSerializer::NumLoaded;
				CHECK(Batch.Load(Drifted) == FDenseOptHolder{Drifted.Opt, 5});
				CHECK(FPointHolderSerializer::NumLoaded == NumHoldersBefore);

				CHECK(Batch.Load(Drifted) == FDenseOptHolder{FPointHolder{{6, 7}, 30}, 4});
				CHECK(FPointHolderSerializer::NumLoaded == NumHoldersBefore + 1);
			});
	}

	// A pair that lacks a default constructor constructs its elements when loaded.
	// A default-constructible element that was saved without members is constructed and isn't loaded.
	SECTION("MemberwiseMemberlessPairElements")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;
		BindCustomStructOnce<FNDC, FNDCBinding, FDefaultRuntime>(); // Other test cases bind it once too
		TScopedDefaultStructBinding<TPair<FNDC, FPointHolder>> Pair;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FMemberlessPairsSerializer>> Pairs;

		static const auto MakePairs = []()
		{
			// The holder of the first pair equals the default instance of its type
			FMemberlessPairs Out;
			Out.Pairs.Emplace(FNDC(1), FPointHolder{});
			Out.Pairs.Emplace(FNDC(7), FPointHolder{{3, 4}, 5});
			return Out;
		};

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(MakePairs());
			},
			[](FBatchLoader& Batch)
			{
				// Only the holder that differs from the default instance was saved and is loaded
				const int32 NumHoldersBefore = FPointHolderSerializer::NumLoaded;
				CHECK(Batch.Load<FMemberlessPairs>() == MakePairs());
				CHECK(FPointHolderSerializer::NumLoaded - NumHoldersBefore == 1);
			});
	}

	// A dense range item or map value is saved from the default instance of its type, like a sparse one
	SECTION("MemberwiseDenseItems")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FDenseSlotsSerializer>> Slots;

		TOptional<TDenseMemberwiseBinding<FDenseSlotSerializer>> Slot;
		const FBindId SlotId = BindMemberwise<TDenseMemberwiseBinding<FDenseSlotSerializer>, FDefaultRuntime, true>(Slot);
		ON_SCOPE_EXIT
		{
			FDefaultRuntime::EditDefaults()->Drop(SlotId);
			GCustoms.DropStruct(SlotId);
		};
		TScopedDefaultStructBinding<TPair<int32, FDenseSlot>> Pair;
		TScopedDefaultStructBinding<FDenseSlotMap> Map;

		static const auto MakeSlots = []()
		{
			// The holder of the first slot equals the default instance of its type but not the holder of a new slot
			TArray<FDenseSlot> Slots = {FDenseSlot{FPointHolder{}}, FDenseSlot{}, FDenseSlot{{{3, 4}, 5}}};
			return FDenseSlots{Slots, Slots};
		};

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(MakeSlots());
				Batch.Save(FDenseSlotMap{{{1, MakeSlots().Slots[0]}}});
			},
			[](FBatchLoader& Batch)
			{
				CHECK(Batch.Load<FDenseSlots>() == MakeSlots());
				CHECK(Batch.Load<FDenseSlotMap>().Map.FindRef(1) == MakeSlots().Slots[0]);
			});
	}

	// Set elements and removed keys are never delta-saved
	SECTION("TSetDeltaSparseKeys")
	{
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseKeySerializer>> Key;
		TScopedDefaultStructBinding<FSparseKeys> Keys;

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(FSparseKeys{{FSparseKey{}, FSparseKey{5}}});
				CHECK(Batch.SaveDelta(FSparseKeys{{FSparseKey{5}}}, FSparseKeys{{FSparseKey{}, FSparseKey{5}}}));
			},
			[](FBatchLoader& Batch)
			{
				const int32 NumBefore = FSparseKeySerializer::NumLoaded;
				CHECK(Equals<ECompare::Content>(Batch.Load<FSparseKeys>().Keys, TSet<FSparseKey>{FSparseKey{}, FSparseKey{5}}));
				CHECK(FSparseKeySerializer::NumLoaded - NumBefore == 2);

				// Removes the key that equals the default instance
				CHECK(Equals<ECompare::Content>(Batch.Load(FSparseKeys{{FSparseKey{}, FSparseKey{5}}}).Keys, TSet<FSparseKey>{FSparseKey{5}}));
				CHECK(FSparseKeySerializer::NumLoaded - NumBefore == 3);
			});
	}

	// Map keys are never delta-saved, values are saved from the default instance of their type
	SECTION("TMapDeltaSparseKeys")
	{
		TScopedMemberwiseBinding<TDenseMemberwiseBinding<FDensePointSerializer>> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FPointHolderSerializer>> Holder;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseKeySerializer>> Key;
		TScopedDefaultStructBinding<TPair<FSparseKey, FPointHolder>> Pair;
		TScopedDefaultStructBinding<FSparseKeyMap> Map;

		Run([](FBatchSaver& Batch)
			{
				// The first key and its value equal the default instances of their types
				Batch.Defaults = FDefaultRuntime::GetDefaults();
				Batch.Save(FSparseKeyMap{{{FSparseKey{}, FPointHolder{}}, {FSparseKey{5}, FPointHolder{{3, 4}, 5}}}});
				CHECK(Batch.SaveDelta(FSparseKeyMap{{{FSparseKey{}, FPointHolder{}}, {FSparseKey{5}, FPointHolder{}}}}, FSparseKeyMap{{{FSparseKey{5}, FPointHolder{}}}}));
			},
			[](FBatchLoader& Batch)
			{
				const int32 NumKeysBefore = FSparseKeySerializer::NumLoaded;
				const int32 NumValuesBefore = FPointHolderSerializer::NumLoaded;
				using FMap = TMap<FSparseKey, FPointHolder>;
				CHECK(Batch.Load<FSparseKeyMap>().Map.OrderIndependentCompareEqual(FMap{{FSparseKey{}, FPointHolder{}}, {FSparseKey{5}, FPointHolder{{3, 4}, 5}}}));
				CHECK(FSparseKeySerializer::NumLoaded - NumKeysBefore == 2);
				CHECK(FPointHolderSerializer::NumLoaded - NumValuesBefore == 1);

				// Inserts the pair whose key and value equal the default instances
				CHECK(Batch.Load(FSparseKeyMap{{{FSparseKey{5}, FPointHolder{}}}}).Map.OrderIndependentCompareEqual(FMap{{FSparseKey{}, FPointHolder{}}, {FSparseKey{5}, FPointHolder{}}}));
				CHECK(FSparseKeySerializer::NumLoaded - NumKeysBefore == 3);
				CHECK(FPointHolderSerializer::NumLoaded - NumValuesBefore == 1);
			});
	}

	// Mirrors the schema-bound UniRangeDelta test
	SECTION("MemberwiseUniRangeDelta")
	{
		TScopedDefaultStructBinding<FUniPoint> Point;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FUniHolderSerializer>> Holder;
		static const FUniPoint DefaultPoint;
		FDefaultRuntime::EditDefaults()->BindStatic(Point.BindId, &DefaultPoint);
		ON_SCOPE_EXIT { FDefaultRuntime::EditDefaults()->Drop(Point.BindId); };

		Run([](FBatchSaver& Batch)
			{
				Batch.Defaults = FDefaultRuntime::GetDefaults();

				const FUniPoint A{10, 20};
				const FUniHolder Base{.Opt = A, .Nested = TOptional<FUniPoint>(A)};
				REQUIRE(!Batch.SaveDelta(Base, Base));

				// Both hold an item, only X is saved
				REQUIRE(Batch.SaveDelta(FUniHolder{.Opt = FUniPoint{44, 20}, .Nested = TOptional<FUniPoint>(FUniPoint{44, 20})}, Base));
				// Baseline lacks an item, the item is saved against the default instance of its type and only X is saved
				REQUIRE(Batch.SaveDelta(FUniHolder{.Opt = FUniPoint{5, 2}, .Nested = TOptional<FUniPoint>(FUniPoint{5, 2})}, FUniHolder{}));
				// Lacks an item that the baseline holds
				REQUIRE(Batch.SaveDelta(FUniHolder{}, Base));
				// No baseline, saved against the default instance of the holder which lacks items
				Batch.Save(FUniHolder{.Opt = FUniPoint{5, 2}});
			},
			[](FBatchLoader& Batch)
			{
				// The baseline changed Y after saving, members that weren't saved follow it
				const FUniHolder Drifted{.Opt = FUniPoint{10, 50}, .Nested = TOptional<FUniPoint>(FUniPoint{10, 50})};
				const FUniHolder Other{.Opt = FUniPoint{70, 80}, .Nested = TOptional<FUniPoint>(FUniPoint{70, 80})};

				CHECK(Batch.Load(Drifted) == FUniHolder{.Opt = FUniPoint{44, 50}, .Nested = TOptional<FUniPoint>(FUniPoint{44, 50})});
				// Y wasn't saved without a baseline item either, it follows the item that Other has gained, like a member of a nested struct
				CHECK(Batch.Load(Other) == FUniHolder{.Opt = FUniPoint{5, 80}, .Nested = TOptional<FUniPoint>(FUniPoint{5, 80})});
				CHECK(Batch.Load(Other) == FUniHolder{});
				CHECK(Batch.Load(Other) == FUniHolder{.Opt = FUniPoint{5, 80}, .Nested = Other.Nested});
			});
	}

	SECTION("MemberwiseSparseDiff")
	{
		TScopedDefaultStructBinding<FInt> Int;
		TScopedDefaultStructBinding<FSparseBase> Base;
		TScopedMemberwiseBinding<TSparseMemberwiseBinding<FSparseDerivedSerializer>> Derived;
		const FBindId Id = Derived.Id.BindId;
		const FBindContext BindCtx{{GSchemas, GCustoms}, GNoDynamicIds};

		const FSparseDerived Default;
		const FSparseDerived SuperChanged = MakeSparse(1, 9, 3, 4, {}, 6);
		const FSparseDerived CustomChanged = MakeSparse(1, 2, 3, 4, {}, 9);
		CHECK(!DiffStructs(&Default, &Default, Id, BindCtx));
		CHECK(DiffStructs(&Default, &SuperChanged, Id, BindCtx));
		CHECK(DiffStructs(&Default, &CustomChanged, Id, BindCtx));

		FDiffContext SuperCtx{BindCtx};
		CHECK(DiffStructs(&Default, &SuperChanged, Id, SuperCtx));
		CHECK(HasDiffNamed(SuperCtx, "B"));
		CHECK(!HasDiffNamed(SuperCtx, "F"));

		FDiffContext CustomCtx{BindCtx};
		CHECK(DiffStructs(&Default, &CustomChanged, Id, CustomCtx));
		CHECK(HasDiffNamed(CustomCtx, "F"));
		CHECK(!HasDiffNamed(CustomCtx, "B"));
	}
}

struct FInterlacedHost
{
	int32 A = 0;
	int32 B = 0;
	int32 C = 0;
};
NESS_NAME_STRUCT(Ness::Test, FInterlacedHost);

struct FWideMetadata
{
	uint64 Lo;
	uint64 Hi;
	bool operator==(const FWideMetadata&) const = default;
};

struct FInterlacedResult
{
	FStructDeclarationPtr Declaration;
	uint16 SchemaEnds[3];
	int32 NumLoweredInners;
};

template<typename T>
static FInterlacedResult DeclareInterlacedHost(TConstArrayView<T> SchemaMetadata, TConstArrayView<T> OwnMetadata = {})
{
	const FDualStructId Id = IndexStruct<FIds, FInterlacedHost>();
	FMemberId Names[] = { FIds::IndexMember("A"), FIds::IndexMember("B"), FIds::IndexMember("C") };
	FMemberSpec Specs[3];
	FMemberBinding Members[] = {
		BindMember<int32, FDefaultRuntime>(offsetof(FInterlacedHost, A), Specs[0]),
		BindMember<int32, FDefaultRuntime>(offsetof(FInterlacedHost, B), Specs[1]),
		BindMember<int32, FDefaultRuntime>(offsetof(FInterlacedHost, C), Specs[2]),
	};
	const FMemberMetadataSpec Metadata = SchemaMetadata.IsEmpty() ? FMemberMetadataSpec() : MakeMemberMetadata(SchemaMetadata);
	GSchemas.BindStruct(Id, Members, FStructSpec{Id, NoId, 0, EMemberPresence::AllowSparse, Names, Specs, Metadata});

	const FStructDeclaration* SchemaDecl = nullptr;
	const FSchemaBinding* Schema = GSchemas.FindStruct(Id, SchemaDecl);
	check(Schema && SchemaDecl);

	FMemberId OwnNames[] = { FIds::IndexMember("X"), FIds::IndexMember("Y"), FIds::IndexMember("Z") };
	FMemberSpec OwnSpecs[3];
	for (FMemberSpec& Spec : OwnSpecs)
	{
		(void)BindMember<int32, FDefaultRuntime>(0, Spec);
	}
	const FInterlacedSection Sections[] = { {offsetof(FInterlacedHost, B), 1}, {offsetof(FInterlacedHost, C), 1}, {PlaceLast, 1} };

	FInterlacedResult Out;
	InnerStructArray LoweredInners;
	Out.Declaration = DeclareInterlaced(*Schema, *SchemaDecl, {OwnNames, OwnSpecs, {}, Sections, MakeMemberMetadata(OwnMetadata)}, Out.SchemaEnds, LoweredInners, GDebug);
	Out.NumLoweredInners = LoweredInners.Num();

	GSchemas.DropStruct(Id);
	return Out;
}

TEST_CASE_NAMED(FNessInterlacedTest, "System::Core::Serialization::Ness::Interlaced", "[Core][Ness][SmokeFilter]")
{
	DbgVis::FIdScope _(GNames, "SensName");

	const FMemberId ExpectedOrder[] = { FIds::IndexMember("A"), FIds::IndexMember("X"), FIds::IndexMember("B"), FIds::IndexMember("Y"), FIds::IndexMember("C"), FIds::IndexMember("Z") };
	const uint16 ExpectedSchemaEnds[] = { 1, 2, 3 };
	auto GetEnd = [](const FStructDeclarationPtr& Decl)
	{
		return reinterpret_cast<const uint8*>(Decl.GetReference()) + Decl->CalculateSize();
	};
	auto CheckLayout = [&](const FInterlacedResult& Result)
	{
		REQUIRE(Result.Declaration);
		CHECK(Result.Declaration->Occupancy == EMemberPresence::AllowSparse);
		CHECK(Algo::Compare(Result.Declaration->GetMemberOrder(), ExpectedOrder));
		CHECK(Algo::Compare(Result.SchemaEnds, ExpectedSchemaEnds));
		CHECK(Result.NumLoweredInners == 0);
	};

	SECTION("NoMetadata")
	{
		const FInterlacedResult Result = DeclareInterlacedHost<uint8>({});
		CheckLayout(Result);
		CHECK(!Result.Declaration->HasMetadata());
		CHECK(Result.Declaration->GetMetadata<uint8>().IsEmpty());
		CHECK(reinterpret_cast<const uint8*>(Result.Declaration->GetInnerRangeTypes() + Result.Declaration->NumInnerRanges) == GetEnd(Result.Declaration));
	}

	SECTION("Metadata16")
	{
		const uint16 SchemaMetadata[] = { 0x1111, 0x2222, 0x3333 };
		const uint16 Expected[] = { 0x1111, 0, 0x2222, 0, 0x3333, 0 };
		const FInterlacedResult Result = DeclareInterlacedHost(MakeConstArrayView(SchemaMetadata));
		CheckLayout(Result);
		CHECK(Result.Declaration->HasMetadata());
		CHECK(Result.Declaration->MemberMetadataSize == 2);
		CHECK(Result.Declaration->MemberMetadataAlignment == ELeafWidth::B16);
		CHECK(IsAligned(Result.Declaration->GetMetadata<uint16>().GetData(), alignof(uint16)));
		CHECK(Algo::Compare(Result.Declaration->GetMetadata<uint16>(), Expected));
		CHECK(reinterpret_cast<const uint8*>(Result.Declaration->GetMetadata<uint16>().end()) == GetEnd(Result.Declaration));
	}

	SECTION("Metadata128")
	{
		const FWideMetadata SchemaMetadata[] = { {1, 2}, {3, 4}, {0xFEEDF00D, 0xABCD1234} };
		const FWideMetadata Expected[] = { {1, 2}, {0, 0}, {3, 4}, {0, 0}, {0xFEEDF00D, 0xABCD1234}, {0, 0} };
		const FInterlacedResult Result = DeclareInterlacedHost(MakeConstArrayView(SchemaMetadata));
		CheckLayout(Result);
		CHECK(Result.Declaration->HasMetadata());
		CHECK(Result.Declaration->MemberMetadataSize == 16);
		CHECK(Result.Declaration->MemberMetadataAlignment == ELeafWidth::B64);
		CHECK(IsAligned(Result.Declaration->GetMetadata<FWideMetadata>().GetData(), alignof(FWideMetadata)));
		CHECK(Algo::Compare(Result.Declaration->GetMetadata<FWideMetadata>(), Expected));
		CHECK(reinterpret_cast<const uint8*>(Result.Declaration->GetMetadata<FWideMetadata>().end()) == GetEnd(Result.Declaration));
	}

	SECTION("OwnMetadata")
	{
		const uint8 OwnMetadata[] = { 7, 8, 9 };
		const uint8 Expected[] = { 0, 7, 0, 8, 0, 9 };
		const FInterlacedResult Result = DeclareInterlacedHost<uint8>({}, OwnMetadata);
		CheckLayout(Result);
		CHECK(Result.Declaration->MemberMetadataSize == 1);
		CHECK(Algo::Compare(Result.Declaration->GetMetadata<uint8>(), Expected));
	}

	SECTION("SchemaAndOwnMetadata")
	{
		const uint16 SchemaMetadata[] = { 0x1111, 0x2222, 0x3333 };
		const uint16 OwnMetadata[] = { 7, 8, 9 };
		const uint16 Expected[] = { 0x1111, 7, 0x2222, 8, 0x3333, 9 };
		const FInterlacedResult Result = DeclareInterlacedHost<uint16>(SchemaMetadata, OwnMetadata);
		CheckLayout(Result);
		CHECK(Algo::Compare(Result.Declaration->GetMetadata<uint16>(), Expected));
	}
}

#undef NESS_TEST_BEGIN_MEMBERS
#undef NESS_TEST_INDEX_MEMBER
#undef NESS_TEST_MEMBER
#undef NESS_TEST_RETYPED_MEMBER
#undef NESS_TEST_CUSTOM_MEMBER
#undef NESS_TEST_SYNTHETIC_MEMBER
#undef NESS_TEST_SUPER_MEMBER
#undef NESS_TEST_END_MEMBERS

} // namespace Ness::Test

#if NESS_WITH_TEXT

namespace Ness::Test
{

static void RoundtripText(const FBatchIds& BatchIds, TConstArrayView<FStructView> Objects, ESchemaFormat Format)
{
	// Print yaml
	TUtf8StringBuilder<4096> Yaml;
	PrintYamlBatch(Yaml, BatchIds, Objects);
	FUtf8StringView YamlView = Yaml.ToView();

	// Log yaml
	auto Wide = StringCast<TCHAR>(YamlView.GetData(), YamlView.Len());
	UE_LOGF(LogNessUeCoreTests, Verbose, "Schemas with %ls:\n%.*ls",
		Format == ESchemaFormat::InMemoryNames ? TEXT("InMemoryNames") : TEXT("StableNames"),
		Wide.Length(), Wide.Get());

	// Parse yaml
	TArray64<uint8> Data;
	TArray<FStructView> ParsedObjects;
	FSchemaBatchId ParsedBatch = ParseYamlBatch(Data, ParsedObjects, YamlView);

	if (Format == ESchemaFormat::StableNames)
	{
		// Diff schemas
		CHECK_FALSE(DiffSchemas(BatchIds.GetBatchId(), ParsedBatch));

		// Diff objects
		CHECK(Objects.Num() == ParsedObjects.Num());
		const int32 NumObjects = FMath::Min(Objects.Num(), ParsedObjects.Num());
		for (int32 I = 0; I < NumObjects; ++I)
		{
			FStructView In = Objects[I];
			FStructView Parsed = ParsedObjects[I];
			FReadDiffPath DiffPath;
			if (DiffStruct(In, Parsed, DiffPath))
			{
				TUtf8StringBuilder<256> Diff;
				PrintDiff(Diff, BatchIds, DiffPath);
				FAIL_CHECK(FString::Printf(TEXT("Diff in '%s' in Objects[%d]"), *Print(Diff.ToString()), I));
			}
		}
	}

	// Unmount parsed schemas
	UnmountReadSchemas(ParsedBatch);
}

static void PrintLoadStruct(const FBatchIds& BatchIds, FStructView StructView, int32 LoadIdx)
{
	TUtf8StringBuilder<4096> YamlString;
	{
		FYamlBuilderPtr YamlBuilder = MakeYamlBuilder(YamlString);
		FBatchPrinter Printer(*YamlBuilder, BatchIds);
		Printer.PrintObjects({StructView});
	}
	FUtf8StringView YamlView = YamlString.ToView();
	auto Wide = StringCast<TCHAR>(YamlView.GetData(), YamlView.Len());
	UE_LOGF(LogNessUeCoreTests, Verbose, "LoadStruct %d:\n%.*ls", LoadIdx, Wide.Length(), Wide.Get());
}

} // namespace Ness::Test

#endif // NESS_WITH_TEXT

#endif // WITH_TESTS
