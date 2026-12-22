// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_TESTS

#include "Math/Vector.h"
#include "NessDrainBinding.h"
#include "NessBindBatch.h"
#include "NessBindEnum.h"
#include "NessBindInstancedStruct.h"
#include "NessBindMap.h"
#include "NessBindOverridableContainer.h"
#include "NessBindStruct.h"
#include "NessBuild.h"
#include "NessBuildSchema.h"
#include "NessDeclare.h"
#include "NessLoad.h"
#include "NessLog.h"
#include "NessMount.h"
#include "NessPropertyBindingFactories.h"
#include "NessSave.h"
#include "NessSaveOverridableInternal.h"
#include "NessSpecify.h"
#include "NessUObjectDynamicIdsInternal.h"
#include "NessUObjectGlobals.h"
#include "NessUObjectStatsInternal.h"
#include "NessVisitMember.h"
#include "NessWrite.h"
#include "Logging/StructuredLog.h"
#include "Serialization/ArchiveSerializedPropertyChain.h"
#include "StructUtils/InstancedStruct.h"
#include "StructUtils/PropertyBag.h"
#include "Templates/Function.h"
#include "Tests/TestHarnessAdapter.h"
#include "UObject/Class.h"
#include "UObject/Interface.h"
#include "UObject/OverriddenPropertySet.h"
#include "UObject/Package.h"
#include "UObject/PropertyOptional.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

namespace Ness::UE
{

// Property bag descriptors dedupe globally, unique member names ensure
// fresh dynamic structs when a test runs twice in one session
static FName MakeUniqueMemberName(const TCHAR* Base)
{
	static int32 Counter = 0;
	return FName(FString::Printf(TEXT("%s_%d"), Base, Counter++));
}

// Returns the bind id of the first struct-kind member
static FBindId GetFirstStructMemberId(FBindId Id)
{
	FMemberVisitor It(GUE.Schemas.GetStruct(Id));
	while (It.HasMore())
	{
		if (It.PeekKind() == EMemberKind::Struct)
		{
			return It.GrabStruct().Id;
		}
		It.SkipMember();
	}
	checkf(false, TEXT("No struct member in '%s'"), *GIds.Debug.Print(Id));
	return Id;
}

// Custom bindings are shared per shape, other bound types could reference the
// same shape as the tested owners. Learn the member id with a probe bind/drop cycle
// and capture any external same-shaped binding to keep assertions balanced.
struct FCustomShapeBaseline
{
	FBindId					MemberId;
	const ICustomBinding*	External;

	explicit FCustomShapeBaseline(const UStruct* Struct)
	: MemberId(ProbeMemberId(Struct))
	, External(GUE.Customs.FindStruct(MemberId))
	{
		CHECK((GUE.Defaults.Find(MemberId) != nullptr) == (External != nullptr));
	}

	static FBindId ProbeMemberId(const UStruct* Struct)
	{
		FBindId Id = BindStruct(Struct);
		FBindId Out = GetFirstStructMemberId(Id);
		DropStruct(Struct);
		return Out;
	}

	bool IsExternalState() const
	{
		return GUE.Customs.FindStruct(MemberId) == External
			&& (GUE.Defaults.Find(MemberId) != nullptr) == (External != nullptr);
	}
};

TEST_CASE_NAMED(FNessUObjectPropertyDuplicationTest, "System::Core::Serialization::Ness::UObject::PropertyDuplication", "[Core][Ness]")
{
	SECTION("DuplicateProperty")
	{
		FPropertyBagPropertyDesc NameDesc(MakeUniqueMemberName(TEXT("Name")), EPropertyBagPropertyType::Name);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({NameDesc});
		FProperty* Source = Bag->FindPropertyByName(NameDesc.Name);

		TUniquePtr<FProperty> Dup = DuplicateProperty(Source);
		CHECK(Dup.IsValid());
		CHECK(Dup.Get() != Source);
		CHECK(Dup->GetClass() == Source->GetClass());
		CHECK(Dup->GetElementSize() == Source->GetElementSize());
		// FField::Duplicate parents the clone to the transient package, not the source's owner
		CHECK(Dup->GetOwnerVariant() != Source->GetOwnerVariant());
	}

	SECTION("InnerStructuralPropertyOwnsAndMatchesSource")
	{
		// FStrProperty needs real construct/destruct - exercises bConstruct/bDestruct, not just Size
		FPropertyBagPropertyDesc StrDesc(MakeUniqueMemberName(TEXT("Str")), EPropertyBagPropertyType::String);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({StrDesc});
		FProperty* Source = Bag->FindPropertyByName(StrDesc.Name);

		TInnerStructuralProperty<EMemberKind::Struct> Inner(Source);
		CHECK(Inner.Property.Get() != Source);
		CHECK(Inner.Size == Source->GetElementSize());
		CHECK(Inner.bConstruct == HasConstructor(Source));
		CHECK(Inner.bDestruct == HasDestructor(Source));

		alignas(FString) uint8 Raw[sizeof(FString)];
		Inner.InitItem(Raw);
		CHECK(reinterpret_cast<FString*>(Raw)->IsEmpty());
		Inner.DestroyItem(Raw);
	}
}

TEST_CASE_NAMED(FNessUObjectSetLifetimeTest, "System::Core::Serialization::Ness::UObject::SetLifetime", "[Core][Ness]")
{
	SECTION("LeafElement")
	{
		// TSet<int64> members in two distinct owner structs share one refcounted set binding
		FPropertyBagPropertyDesc SetDescA(MakeUniqueMemberName(TEXT("SetInt")), EPropertyBagContainerType::Set, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc SetDescB(MakeUniqueMemberName(TEXT("SetInt")), EPropertyBagContainerType::Set, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc PadDescB(MakeUniqueMemberName(TEXT("Pad")), EPropertyBagPropertyType::Int64);
		const UPropertyBag* BagA = UPropertyBag::GetOrCreateFromDescs({SetDescA});
		const UPropertyBag* BagB = UPropertyBag::GetOrCreateFromDescs({SetDescB, PadDescB});

		FCustomShapeBaseline Baseline(BagA);
		CHECK(Baseline.IsExternalState());

		FBindId IdA = BindStruct(BagA);
		CHECK(GetFirstStructMemberId(IdA) == Baseline.MemberId);
		const ICustomBinding* SharedBinding = GUE.Customs.FindStruct(Baseline.MemberId);
		CHECK(SharedBinding != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MemberId) != nullptr);

		// Same-shaped member in another owner reuses the binding
		FBindId IdB = BindStruct(BagB);
		CHECK(GetFirstStructMemberId(IdB) == Baseline.MemberId);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);

		// First owner drop keeps the shared binding alive
		DropStruct(BagA);
		CHECK(GUE.Schemas.FindStruct(IdA) == nullptr);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);
		CHECK(GUE.Defaults.Find(Baseline.MemberId) != nullptr);

		// Last owner drop releases it
		DropStruct(BagB);
		CHECK(Baseline.IsExternalState());

		// Rebinding after full release recreates the binding
		FBindId IdA2 = BindStruct(BagA);
		CHECK(IdA2 == IdA);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MemberId) != nullptr);
		DropStruct(BagA);
		CHECK(Baseline.IsExternalState());
	}

	SECTION("StructElement")
	{
		// TSet<FName> binds a struct-kind element that captures the element FProperty
		FPropertyBagPropertyDesc SetDesc(MakeUniqueMemberName(TEXT("SetName")), EPropertyBagContainerType::Set, EPropertyBagPropertyType::Name);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({SetDesc});

		FCustomShapeBaseline Baseline(Bag);
		CHECK(Baseline.IsExternalState());

		FBindId Id = BindStruct(Bag);
		CHECK(GetFirstStructMemberId(Id) == Baseline.MemberId);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MemberId) != nullptr);

		DropStruct(Bag);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		CHECK(Baseline.IsExternalState());
	}
}

// The pair schema name shares its parameters with the map bind name in both the
// lowered and non-lowered cases, so it can be derived back from the map id
static FBindId DerivePairId(FBindId MapId)
{
	FType MapType = GIds.Indexer.Resolve(MapId);
	TConstArrayView<FType> Params = GIds.Indexer.Resolve(MapType.Name.AsParametric()).GetParameters();
	check(Params.Num() == 2);
	return FBindId{IndexParametricUEStruct(GIds.Scopes.CoreUObject, GIds.Templates.Pair, Params)};
}

// Map bindings and pair schemas are shared per key/value shape, other bound types
// could reference the same shapes as the tested owners. Learn the ids with a probe
// bind/drop cycle and capture any external same-shaped state to keep assertions balanced.
struct FMapShapeBaseline
{
	FBindId					MapId;
	FBindId					PairId;
	const ICustomBinding*	External;
	bool					bExternalPair;

	explicit FMapShapeBaseline(const UStruct* Struct)
	{
		FBindId Id = BindStruct(Struct);
		MapId = GetFirstStructMemberId(Id);
		PairId = DerivePairId(MapId);
		CHECK(GUE.Schemas.FindStruct(PairId) != nullptr);
		DropStruct(Struct);
		External = GUE.Customs.FindStruct(MapId);
		bExternalPair = GUE.Schemas.FindStruct(PairId) != nullptr;
	}

	bool IsExternalState() const
	{
		return GUE.Customs.FindStruct(MapId) == External
			&& (GUE.Defaults.Find(MapId) != nullptr) == (External != nullptr)
			&& (GUE.Schemas.FindStruct(PairId) != nullptr) == bExternalPair;
	}
};

TEST_CASE_NAMED(FNessUObjectMapLifetimeTest, "System::Core::Serialization::Ness::UObject::MapLifetime", "[Core][Ness]")
{
	SECTION("LeafKeyValue")
	{
		// TMap<int64,int64> members in two distinct owner structs share one refcounted
		// custom binding and pair schema
		FPropertyBagPropertyDesc MapDescA(MakeUniqueMemberName(TEXT("MapInt")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Int64, nullptr, CPF_Edit, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc MapDescB(MakeUniqueMemberName(TEXT("MapInt")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Int64, nullptr, CPF_Edit, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc PadDescB(MakeUniqueMemberName(TEXT("Pad")), EPropertyBagPropertyType::Int64);
		const UPropertyBag* BagA = UPropertyBag::GetOrCreateFromDescs({MapDescA});
		const UPropertyBag* BagB = UPropertyBag::GetOrCreateFromDescs({MapDescB, PadDescB});

		FMapShapeBaseline Baseline(BagA);
		CHECK(Baseline.IsExternalState());

		FBindId IdA = BindStruct(BagA);
		CHECK(GetFirstStructMemberId(IdA) == Baseline.MapId);
		const ICustomBinding* SharedBinding = GUE.Customs.FindStruct(Baseline.MapId);
		CHECK(SharedBinding != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MapId) != nullptr);
		CHECK(GUE.Schemas.FindStruct(Baseline.PairId) != nullptr);

		// Same-shaped member in another owner reuses the binding and pair schema
		FBindId IdB = BindStruct(BagB);
		CHECK(GetFirstStructMemberId(IdB) == Baseline.MapId);
		CHECK(GUE.Customs.FindStruct(Baseline.MapId) == SharedBinding);

		// First owner drop keeps them alive
		DropStruct(BagA);
		CHECK(GUE.Schemas.FindStruct(IdA) == nullptr);
		CHECK(GUE.Customs.FindStruct(Baseline.MapId) == SharedBinding);
		CHECK(GUE.Defaults.Find(Baseline.MapId) != nullptr);
		CHECK(GUE.Schemas.FindStruct(Baseline.PairId) != nullptr);

		// Last owner drop releases the binding, its defaults and the pair schema
		DropStruct(BagB);
		CHECK(Baseline.IsExternalState());

		// Rebinding after full release recreates them
		FBindId IdA2 = BindStruct(BagA);
		CHECK(IdA2 == IdA);
		CHECK(GUE.Customs.FindStruct(Baseline.MapId) != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MapId) != nullptr);
		CHECK(GUE.Schemas.FindStruct(Baseline.PairId) != nullptr);
		DropStruct(BagA);
		CHECK(Baseline.IsExternalState());
	}

	SECTION("StructValue")
	{
		// TMap<int64,FVector> value binds as struct kind and captures the value FProperty
		FPropertyBagPropertyDesc MapDesc(MakeUniqueMemberName(TEXT("MapVec")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get(), CPF_Edit, EPropertyBagPropertyType::Int64);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({MapDesc});

		FMapShapeBaseline Baseline(Bag);
		CHECK(Baseline.IsExternalState());

		FBindId Id = BindStruct(Bag);
		CHECK(GetFirstStructMemberId(Id) == Baseline.MapId);
		CHECK(GUE.Customs.FindStruct(Baseline.MapId) != nullptr);
		CHECK(GUE.Defaults.Find(Baseline.MapId) != nullptr);

		DropStruct(Bag);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		CHECK(Baseline.IsExternalState());
	}

	SECTION("ArrayValue")
	{
		// TMap<int64,TArray<FVector>> lowers the value: the custom binding declares pair
		// inners and the unbind recursion must release the shared array range binding
		FPropertyBagPropertyDesc MapDesc(MakeUniqueMemberName(TEXT("MapVecArray")), FPropertyBagContainerTypes({EPropertyBagContainerType::Map, EPropertyBagContainerType::Array}), EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get(), CPF_Edit, EPropertyBagPropertyType::Int64);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({MapDesc});

		FMapShapeBaseline Baseline(Bag);
		CHECK(Baseline.IsExternalState());

		FBindId Id = BindStruct(Bag);
		CHECK(GetFirstStructMemberId(Id) == Baseline.MapId);
		CHECK(GUE.Customs.FindStruct(Baseline.MapId) != nullptr);
		CHECK(GUE.Schemas.FindStruct(Baseline.PairId) != nullptr);

		DropStruct(Bag);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		CHECK(Baseline.IsExternalState());
	}

	SECTION("StructValueOwnsDuplicate")
	{
		// Same shape as StructValue: TMap<int64,FVector> value binds as struct kind. Verifies the
		// binding's InnerValue owns a private duplicate of ValueProp rather than borrowing the
		// UPropertyBag's own pointer.
		FPropertyBagPropertyDesc MapDesc(MakeUniqueMemberName(TEXT("MapVecOwns")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get(), CPF_Edit, EPropertyBagPropertyType::Int64);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({MapDesc});
		const FMapProperty* SourceMap = CastFieldChecked<FMapProperty>(Bag->FindPropertyByName(MapDesc.Name));

		FBindId Id = BindStruct(Bag);
		FBindId MapId = GetFirstStructMemberId(Id);
		const auto* Binding = static_cast<const TMapPropertyCustomBinding<EPropertyKind::U64, EPropertyKind::Struct>*>(GUE.Customs.FindStruct(MapId));
		REQUIRE(Binding != nullptr);
		CHECK(Binding->InnerValue.Property.Get() != SourceMap->ValueProp);

		DropStruct(Bag);
	}

	SECTION("OverridableOwnsMapPropertyItself")
	{
		// TOverridableMapBinding separately captures the whole FMapProperty (for FScriptMapHelper /
		// GetKeyProperty()), not just Key/Value - this must be owned too, not just InnerKey/InnerValue.
		FPropertyBagPropertyDesc MapDesc(MakeUniqueMemberName(TEXT("MapVecOverridable")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Struct, TBaseStructure<FVector>::Get(), CPF_Edit | CPF_ExperimentalOverridableLogic, EPropertyBagPropertyType::Int64);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({MapDesc});
		const FMapProperty* SourceMap = CastFieldChecked<FMapProperty>(Bag->FindPropertyByName(MapDesc.Name));

		FBindId Id = BindStruct(Bag);
		FBindId MapId = GetFirstStructMemberId(Id);
		const auto* Binding = static_cast<const TOverridableMapBinding<EPropertyKind::U64, EPropertyKind::Struct>*>(GUE.Customs.FindStruct(MapId));
		REQUIRE(Binding != nullptr);
		CHECK(Binding->MapProperty.Get() != SourceMap);
		CHECK(Binding->InnerValue.Property.Get() != SourceMap->ValueProp);

		DropStruct(Bag);
	}
}

// Property bags can't express TOptional, hand-build a transient owner struct
static UScriptStruct* MakeOptionalOwner(const TCHAR* BaseName, TFunctionRef<FProperty* (FOptionalProperty*)> MakeValueProp)
{
	UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(BaseName));
	FOptionalProperty* Optional = new FOptionalProperty(Struct, MakeUniqueMemberName(TEXT("Opt")));
	Optional->SetValueProperty(MakeValueProp(Optional));
	Struct->AddCppProperty(Optional);
	Struct->StaticLink(/*bRelinkExistingProperties*/ true);
	return Struct;
}


// Returns the outermost binding instance of the first range-kind member
static const IItemRangeBinding* GetFirstRangeBindingInstance(FBindId Id)
{
	FMemberVisitor It(GUE.Schemas.GetStruct(Id));
	while (It.HasMore())
	{
		if (It.PeekKind() == EMemberKind::Range)
		{
			return &It.GrabRange().RangeBindings[0].AsItemBinding();
		}
		It.SkipMember();
	}
	checkf(false, TEXT("No range member in '%s'"), *GIds.Debug.Print(Id));
	return nullptr;
}

TEST_CASE_NAMED(FNessUObjectOptionalLifetimeTest, "System::Core::Serialization::Ness::UObject::OptionalLifetime", "[Core][Ness]")
{
	SECTION("SharedHeapBinding")
	{
		// TOptional<FString> owners share one refcounted heap binding per value shape
		auto MakeStrValue = [](FOptionalProperty* Optional) -> FProperty* { return new FStrProperty(Optional, TEXT("Value")); };
		UScriptStruct* StructA = MakeOptionalOwner(TEXT("OptStrOwnerA"), MakeStrValue);
		UScriptStruct* StructB = MakeOptionalOwner(TEXT("OptStrOwnerB"), MakeStrValue);

		FBindId IdA = BindStruct(StructA);
		const IItemRangeBinding* Shared = GetFirstRangeBindingInstance(IdA);
		CHECK(Shared != nullptr);

		FBindId IdB = BindStruct(StructB);
		CHECK(GetFirstRangeBindingInstance(IdB) == Shared);

		// First owner drop keeps the shared binding alive, rebinding reuses it
		DropStruct(StructA);
		CHECK(GUE.Schemas.FindStruct(IdA) == nullptr);
		CHECK(GetFirstRangeBindingInstance(IdB) == Shared);
		FBindId IdA2 = BindStruct(StructA);
		CHECK(IdA2 == IdA);
		CHECK(GetFirstRangeBindingInstance(IdA2) == Shared);

		// Full release then a fresh cycle rebinds cleanly
		DropStruct(StructA);
		DropStruct(StructB);
		FBindId IdA3 = BindStruct(StructA);
		CHECK(GUE.Schemas.FindStruct(IdA3) != nullptr);
		DropStruct(StructA);
	}

	SECTION("StaticTrivialBinding")
	{
		// TOptional<int32> uses a never-released trivial factory member
		auto MakeIntValue = [](FOptionalProperty* Optional) -> FProperty* { return new FIntProperty(Optional, TEXT("Value")); };
		UScriptStruct* Struct = MakeOptionalOwner(TEXT("OptIntOwner"), MakeIntValue);

		FBindId Id = BindStruct(Struct);
		const IItemRangeBinding* Static = GetFirstRangeBindingInstance(Id);
		DropStruct(Struct);

		// The factory member survives full release, rebinding returns the identical instance
		FBindId Id2 = BindStruct(Struct);
		CHECK(GetFirstRangeBindingInstance(Id2) == Static);
		DropStruct(Struct);
	}

	SECTION("ObjectValueBinding")
	{
		// TOptional<TObjectPtr> has a trailing bool, null is a set value
		auto MakeObjectValue = [](FOptionalProperty* Optional) -> FProperty*
		{
			FObjectProperty* Value = new FObjectProperty(Optional, TEXT("Value"));
			Value->SetPropertyClass(UObject::StaticClass());
			return Value;
		};
		UScriptStruct* Struct = MakeOptionalOwner(TEXT("OptObjOwner"), MakeObjectValue);

		FBindId Id = BindStruct(Struct);
		CHECK(GetFirstRangeBindingInstance(Id) != nullptr);

		DropStruct(Struct);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		FBindId Id2 = BindStruct(Struct);
		DropStruct(Struct);
	}

	SECTION("NonNullableObjectValueBinding")
	{
		// Nullable object pointers have the same value shape as non-nullable ones, but must not share their intrusive binding
		auto MakeNonNullableValue = [](FOptionalProperty* Optional) -> FProperty*
		{
			FObjectProperty* Value = new FObjectProperty(Optional, TEXT("Value"));
			Value->SetPropertyClass(UObject::StaticClass());
			Value->SetPropertyFlags(CPF_NonNullable);
			return Value;
		};
		auto MakeNullableValue = [](FOptionalProperty* Optional) -> FProperty*
		{
			FObjectProperty* Value = new FObjectProperty(Optional, TEXT("Value"));
			Value->SetPropertyClass(UObject::StaticClass());
			return Value;
		};
		UScriptStruct* NonNullable = MakeOptionalOwner(TEXT("OptNonNullableObjOwner"), MakeNonNullableValue);
		UScriptStruct* Nullable = MakeOptionalOwner(TEXT("OptNullableObjOwner"), MakeNullableValue);
		CHECK(NonNullable->GetStructureSize() == sizeof(UObject*));
		CHECK(Nullable->GetStructureSize() == sizeof(TOptional<UObject*>));

		FBindId NonNullableId = BindStruct(NonNullable);
		FBindId NullableId = BindStruct(Nullable);
		const IItemRangeBinding* Intrusive = GetFirstRangeBindingInstance(NonNullableId);
		CHECK(Intrusive->BindName == GIds.Ranges.IntrusiveOptional);
		CHECK(GetFirstRangeBindingInstance(NullableId) != Intrusive);
		CHECK(GetFirstRangeBindingInstance(NullableId)->BindName != GIds.Ranges.IntrusiveOptional);

		// An unset nullable optional keeps its stale pointer, which the intrusive binding would read as set
		TOptional<UObject*> Unset(NonNullable);
		Unset.Reset();
		FSaveRangeContext ReadCtx(&Unset);
		GetFirstRangeBindingInstance(NullableId)->ReadItems(ReadCtx);
		CHECK(ReadCtx.Items.NumTotal == 0);

		DropStruct(Nullable);
		DropStruct(NonNullable);
	}
}

TEST_CASE_NAMED(FNessUObjectInterfaceLifetimeTest, "System::Core::Serialization::Ness::UObject::InterfaceLifetime", "[Core][Ness]")
{
	// TScriptInterface members share one refcounted custom binding per interface class
	auto MakeOwner = [](const TCHAR* BaseName)
	{
		UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(BaseName));
		FInterfaceProperty* Interface = new FInterfaceProperty(Struct, MakeUniqueMemberName(TEXT("Iface")));
		Interface->SetInterfaceClass(UInterface::StaticClass());
		Struct->AddCppProperty(Interface);
		Struct->StaticLink(/*bRelinkExistingProperties*/ true);
		return Struct;
	};
	UScriptStruct* StructA = MakeOwner(TEXT("IfaceOwnerA"));
	UScriptStruct* StructB = MakeOwner(TEXT("IfaceOwnerB"));

	FCustomShapeBaseline Baseline(StructA);
	CHECK(Baseline.IsExternalState());

	FBindId IdA = BindStruct(StructA);
	CHECK(GetFirstStructMemberId(IdA) == Baseline.MemberId);
	const ICustomBinding* SharedBinding = GUE.Customs.FindStruct(Baseline.MemberId);
	CHECK(SharedBinding != nullptr);
	CHECK(GUE.Defaults.Find(Baseline.MemberId) != nullptr);

	// The same interface class in another owner reuses the binding
	FBindId IdB = BindStruct(StructB);
	CHECK(GetFirstStructMemberId(IdB) == Baseline.MemberId);
	CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);

	// First owner drop keeps it alive, last drop releases it
	DropStruct(StructA);
	CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);
	DropStruct(StructB);
	CHECK(Baseline.IsExternalState());

	// Rebinding after full release recreates it
	FBindId IdA2 = BindStruct(StructA);
	CHECK(GUE.Customs.FindStruct(Baseline.MemberId) != nullptr);
	DropStruct(StructA);
	CHECK(Baseline.IsExternalState());
}

TEST_CASE_NAMED(FNessUObjectSparseDelegateLifetimeTest, "System::Core::Serialization::Ness::UObject::SparseDelegateLifetime", "[Core][Ness]")
{
	// The binding only reads the signature's owning class and delegate names, so a
	// hand-built USparseDelegateFunction is enough; no compiled-in one is guaranteed
	// to exist in every target linking this module (e.g. LLT executables)
	USparseDelegateFunction* Signature = NewObject<USparseDelegateFunction>(GetTransientPackage(), MakeUniqueMemberName(TEXT("SparseSignature")));
	Signature->OwningClassName = MakeUniqueMemberName(TEXT("SparseOwnerClass"));
	Signature->DelegateName = MakeUniqueMemberName(TEXT("OnSparse"));

	UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("SparseOwner")));
	FMulticastSparseDelegateProperty* Delegate = new FMulticastSparseDelegateProperty(Struct, MakeUniqueMemberName(TEXT("OnSparse")));
	Delegate->SignatureFunction = Signature;
	Struct->AddCppProperty(Delegate);
	Struct->StaticLink(/*bRelinkExistingProperties*/ true);

	// Bind names are parametric over the unique owner, absolute assertions are safe;
	// rebinding after a drop used to trip the duplicate Customs bind checkf
	FBindId Id = BindStruct(Struct);
	FBindId DelegateId = GetFirstStructMemberId(Id);
	CHECK(GUE.Customs.FindStruct(DelegateId) != nullptr);

	DropStruct(Struct);
	CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
	CHECK(GUE.Customs.FindStruct(DelegateId) == nullptr);

	FBindId Id2 = BindStruct(Struct);
	CHECK(GUE.Customs.FindStruct(DelegateId) != nullptr);
	DropStruct(Struct);
	CHECK(GUE.Customs.FindStruct(DelegateId) == nullptr);
}

TEST_CASE_NAMED(FNessUObjectStaticArrayLifetimeTest, "System::Core::Serialization::Ness::UObject::StaticArrayLifetime", "[Core][Ness]")
{
	SECTION("LeafElement")
	{
		// int32 Arr[4] wraps a leaf element in a synthetic per-shape struct schema;
		// only the wrapper schema itself needs releasing
		UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("StaticArrayLeafOwner")));
		FIntProperty* Array = new FIntProperty(Struct, MakeUniqueMemberName(TEXT("Arr")));
		Array->ArrayDim = 4;
		Struct->AddCppProperty(Array);
		Struct->StaticLink(/*bRelinkExistingProperties*/ true);

		FBindId Id = BindStruct(Struct);
		FBindId StaticArrayId = GetFirstStructMemberId(Id);
		CHECK(GUE.Schemas.FindStruct(StaticArrayId) != nullptr);

		DropStruct(Struct);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		CHECK(GUE.Schemas.FindStruct(StaticArrayId) == nullptr);

		// Rebinding after full release recreates the wrapper schema cleanly
		FBindId Id2 = BindStruct(Struct);
		CHECK(GUE.Schemas.FindStruct(GetFirstStructMemberId(Id2)) != nullptr);
		DropStruct(Struct);
	}

	SECTION("SharedCustomBindingElement")
	{
		// TScriptInterface Ifaces[3] wraps a Struct-kind (interface) element in a
		// synthetic per-shape struct; the shared refcounted interface custom binding
		// underneath must also release when the array owner is dropped - it used to leak
		// because the static array unbind path never recursed into the inner member
		// before dropping the wrapper schema (@see CL 58064523 "Ness: unbind static
		// array inner property")
		auto MakeInterfaceProperty = [](UScriptStruct* Struct, const TCHAR* MemberName)
		{
			FInterfaceProperty* Iface = new FInterfaceProperty(Struct, MakeUniqueMemberName(MemberName));
			Iface->SetInterfaceClass(UInterface::StaticClass());
			return Iface;
		};
		auto MakeArrayOwner = [&MakeInterfaceProperty](const TCHAR* BaseName)
		{
			UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(BaseName));
			FInterfaceProperty* Ifaces = MakeInterfaceProperty(Struct, TEXT("Ifaces"));
			Ifaces->ArrayDim = 3;
			Struct->AddCppProperty(Ifaces);
			Struct->StaticLink(/*bRelinkExistingProperties*/ true);
			return Struct;
		};
		UScriptStruct* StructA = MakeArrayOwner(TEXT("StaticArrayIfaceOwnerA"));
		UScriptStruct* StructB = MakeArrayOwner(TEXT("StaticArrayIfaceOwnerB"));

		// Learn the shared interface bind id via a plain (non-array) probe owner: the
		// binding is keyed only by interface class so the id matches the array element,
		// but the probe's own bind/drop cycle doesn't go through the static array unbind
		// path under test, so it can't launder a leak there into the "external" baseline
		UScriptStruct* ProbeOwner = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("StaticArrayIfaceProbeOwner")));
		ProbeOwner->AddCppProperty(MakeInterfaceProperty(ProbeOwner, TEXT("Iface")));
		ProbeOwner->StaticLink(/*bRelinkExistingProperties*/ true);
		FCustomShapeBaseline Baseline(ProbeOwner);
		CHECK(Baseline.IsExternalState());

		FBindId IdA = BindStruct(StructA);
		FBindId StaticArrayIdA = GetFirstStructMemberId(IdA);
		CHECK(GetFirstStructMemberId(StaticArrayIdA) == Baseline.MemberId);
		const ICustomBinding* SharedBinding = GUE.Customs.FindStruct(Baseline.MemberId);
		CHECK(SharedBinding != nullptr);

		// Same-shaped array in another owner reuses the wrapper schema and the binding
		FBindId IdB = BindStruct(StructB);
		FBindId StaticArrayIdB = GetFirstStructMemberId(IdB);
		CHECK(StaticArrayIdB == StaticArrayIdA);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);

		// First owner drop keeps the wrapper schema and the binding alive
		DropStruct(StructA);
		CHECK(GUE.Schemas.FindStruct(IdA) == nullptr);
		CHECK(GUE.Schemas.FindStruct(StaticArrayIdA) != nullptr);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) == SharedBinding);

		// Last owner drop releases the wrapper schema and the binding
		DropStruct(StructB);
		CHECK(GUE.Schemas.FindStruct(StaticArrayIdB) == nullptr);
		CHECK(Baseline.IsExternalState());

		// Rebinding after full release recreates them
		FBindId IdA2 = BindStruct(StructA);
		CHECK(GUE.Customs.FindStruct(Baseline.MemberId) != nullptr);
		DropStruct(StructA);
		CHECK(Baseline.IsExternalState());
	}
}

namespace
{

struct FTrackedBinding final : FRefCountedCustomBinding
{
	explicit FTrackedBinding(int32& InNumAlive) : NumAlive(InNumAlive) { ++NumAlive; }
	virtual ~FTrackedBinding() override { --NumAlive; }

	using ICustomBinding::DiffCustom;
	virtual void SaveCustom(FMemberBuilder&, const void*, FBaseline, const FSaveContext&) const override {}
	virtual void LoadCustom(void*, FStructLoadView, ECustomLoadMethod) const override {}
	virtual bool DiffCustom(const void*, const void*, const FBindContext&) const override { return false; }

	int32& NumAlive;
};

// Mounting only stores the pointer, a placeholder is enough to hold the mounted count above zero
struct FScopedFakeMount
{
	FScopedFakeMount() : Batch(MountReadSchemas(reinterpret_cast<const FSchemaBatch*>(&Placeholder))) {}
	~FScopedFakeMount() { Unmount(); }

	FScopedFakeMount(const FScopedFakeMount&) = delete;
	FScopedFakeMount& operator=(const FScopedFakeMount&) = delete;

	void Unmount()
	{
		if (bMounted)
		{
			UnmountReadSchemas(Batch);
			bMounted = false;
		}
	}

	uint8			Placeholder = 0;
	FSchemaBatchId	Batch;
	bool			bMounted = true;
};

} // namespace

TEST_CASE_NAMED(FNessUObjectLoadPlanLifetimeTest, "System::Core::Serialization::Ness::UObject::LoadPlanLifetime", "[Core][Ness]")
{
	if (NumMountedReadSchemas() != 0)
	{
		UE_LOGFMT(LogNessUObject, Warning, "Skipping LoadPlanLifetime, {Num} read schemas are mounted by the host", NumMountedReadSchemas());
		return;
	}

	SECTION("QueueDefersUntilUnmountedAndDrained")
	{
		int32 NumAlive = 0;
		FBindingDrainQueue ExpiredBindings;

		{
			FScopedFakeMount Mount;
			CHECK(NumMountedReadSchemas() >= 1);

			ExpiredBindings.Push(TUniquePtr<FRefCountedCustomBinding>(new FTrackedBinding(NumAlive)));
			CHECK(NumAlive == 1);
			CHECK(ExpiredBindings.Num() == 1);

			// Draining while mounted frees nothing
			ExpiredBindings.Drain();
			CHECK(NumAlive == 1);

			// Unmounting alone frees nothing, the owner of the mount drains
			Mount.Unmount();
			CHECK(NumAlive == 1);
		}

		ExpiredBindings.Drain();
		CHECK(NumAlive == 0);
		CHECK(ExpiredBindings.Num() == 0);

		// Nothing mounted, freed at once
		ExpiredBindings.Push(TUniquePtr<FRefCountedCustomBinding>(new FTrackedBinding(NumAlive)));
		CHECK(NumAlive == 0);
		CHECK(ExpiredBindings.Num() == 0);
	}

	SECTION("FreeDrainsEarlierParkedBindings")
	{
		int32 NumAlive = 0;
		FBindingDrainQueue ExpiredBindings;

		{
			FScopedFakeMount Mount;
			ExpiredBindings.Push(TUniquePtr<FRefCountedCustomBinding>(new FTrackedBinding(NumAlive)));
			CHECK(NumAlive == 1);
		}

		// Unmounted: this free also reclaims what was parked while mounted
		ExpiredBindings.Push(TUniquePtr<FRefCountedCustomBinding>(new FTrackedBinding(NumAlive)));
		CHECK(NumAlive == 0);
		CHECK(ExpiredBindings.Num() == 0);
	}

	SECTION("SetBindingParkedWhileMounted")
	{
		FPropertyBagPropertyDesc SetDescA(MakeUniqueMemberName(TEXT("SetInt")), EPropertyBagContainerType::Set, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc SetDescB(MakeUniqueMemberName(TEXT("SetInt")), EPropertyBagContainerType::Set, EPropertyBagPropertyType::Int64);
		FPropertyBagPropertyDesc PadDescB(MakeUniqueMemberName(TEXT("Pad")), EPropertyBagPropertyType::Int64);
		const UPropertyBag* BagA = UPropertyBag::GetOrCreateFromDescs({SetDescA});
		const UPropertyBag* BagB = UPropertyBag::GetOrCreateFromDescs({SetDescB, PadDescB});

		FCustomShapeBaseline Baseline(BagA);
		CHECK(Baseline.IsExternalState());

		FBindingDrainQueue& ExpiredBindings = GUE.Factories->ExpiredBindings;
		const uint32 NumParkedBefore = ExpiredBindings.Num();
		// An external same-shaped binding keeps the shared one alive, nothing to park
		const uint32 ExpectedParked = Baseline.External ? 0 : 1;

		FBindId IdA = BindStruct(BagA);
		FBindId IdB = BindStruct(BagB);
		const ICustomBinding* Dropped = GUE.Customs.FindStruct(Baseline.MemberId);
		CHECK(Dropped != nullptr);

		{
			FScopedFakeMount Mount;

			// The registry entries go at once, only the destruction is deferred
			DropStruct(BagA);
			DropStruct(BagB);
			CHECK(Baseline.IsExternalState());
			CHECK(ExpiredBindings.Num() == NumParkedBefore + ExpectedParked);

			// A rebind during the mount builds a fresh binding while the parked one still holds its memory
			FBindId IdA2 = BindStruct(BagA);
			const ICustomBinding* Rebound = GUE.Customs.FindStruct(Baseline.MemberId);
			CHECK(Rebound != nullptr);
			if (!Baseline.External)
			{
				CHECK(Rebound != Dropped);
			}
			DropStruct(BagA);
			CHECK(ExpiredBindings.Num() == NumParkedBefore + 2 * ExpectedParked);
		}

		ExpiredBindings.Drain();
		CHECK(ExpiredBindings.Num() == 0);
		CHECK(Baseline.IsExternalState());
	}
}

TEST_CASE_NAMED(FNessUObjectNonTrivialArrayLifetimeTest, "System::Core::Serialization::Ness::UObject::NonTrivialArrayLifetime", "[Core][Ness]")
{
	if (NumMountedReadSchemas() != 0)
	{
		UE_LOGFMT(LogNessUObject, Warning, "Skipping NonTrivialArrayLifetime, {Num} read schemas are mounted by the host", NumMountedReadSchemas());
		return;
	}

	FBindingDrainQueue& ExpiredBindings = GUE.Factories->ExpiredBindings;
	// Flush anything parked by earlier tests so the drained counts below are exact
	ExpiredBindings.Drain();

	// Non trivial array bindings are unique per property and unbound through the member's own
	// range binding, a wrong element would double free or leak the nested ones
	auto CheckDropFreesOncePerRange = [&ExpiredBindings](const UPropertyBag* Bag, uint32 NumRanges)
	{
		FBindId Id = BindStruct(Bag);
		const IItemRangeBinding* Bound = GetFirstRangeBindingInstance(Id);
		CHECK(Bound != nullptr);

		const FUObjectLoadStats& Stats = GetUObjectLoadStats();
		const uint32 NumFreedBefore = Stats.NumFreedBindings.load();
		const uint32 NumParkedStatBefore = Stats.NumParkedBindings.load();
		const uint32 NumDrainedBefore = Stats.NumDrainedBindings.load();
		const uint32 NumParkedBefore = ExpiredBindings.Num();
		FBindId Rebound = FBindId();
		{
			FScopedFakeMount Mount;
			DropStruct(Bag);
			CHECK(GUE.Schemas.FindStruct(Id) == nullptr);

			// Every range binding was handed to the queue and none destroyed while mounted
			CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + NumRanges);
			CHECK(Stats.NumParkedBindings.load() == NumParkedStatBefore + NumRanges);
			CHECK(ExpiredBindings.Num() == NumParkedBefore + NumRanges);

			// A rebind builds fresh bindings while the parked ones still hold their memory
			Rebound = BindStruct(Bag);
			CHECK(Rebound == Id);
			CHECK(GetFirstRangeBindingInstance(Rebound) != Bound);
			DropStruct(Bag);
			CHECK(ExpiredBindings.Num() == NumParkedBefore + 2 * NumRanges);
		}

		ExpiredBindings.Drain();
		CHECK(ExpiredBindings.Num() == 0);
		CHECK(Stats.NumDrainedBindings.load() == NumDrainedBefore + 2 * NumRanges);
	};

	SECTION("SingleRange")
	{
		FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(TEXT("StrArray")), EPropertyBagContainerType::Array, EPropertyBagPropertyType::String);
		CheckDropFreesOncePerRange(UPropertyBag::GetOrCreateFromDescs({Desc}), 1);
	}

	SECTION("NestedRanges")
	{
		FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(TEXT("StrArrayArray")), FPropertyBagContainerTypes({EPropertyBagContainerType::Array, EPropertyBagContainerType::Array}), EPropertyBagPropertyType::String, nullptr);
		CheckDropFreesOncePerRange(UPropertyBag::GetOrCreateFromDescs({Desc}), 2);
	}
}

TEST_CASE_NAMED(FNessUObjectLargeStaticArrayLifetimeTest, "System::Core::Serialization::Ness::UObject::LargeStaticArrayLifetime", "[Core][Ness]")
{
	if (NumMountedReadSchemas() != 0)
	{
		UE_LOGFMT(LogNessUObject, Warning, "Skipping LargeStaticArrayLifetime, {Num} read schemas are mounted by the host", NumMountedReadSchemas());
		return;
	}

	// Static arrays beyond the max member count bind one range member in their wrapper schema,
	// the range binding is shared per (ArrayDim, ElementSize) across wrapper types
	constexpr int32 LargeDim = FStructDeclaration::MaxMembers + 1;
	auto MakeLargeOwner = [](const TCHAR* BaseName, bool bInt) -> UScriptStruct*
	{
		UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(BaseName));
		FProperty* Array = bInt ? static_cast<FProperty*>(new FIntProperty(Struct, MakeUniqueMemberName(TEXT("Arr"))))
								: static_cast<FProperty*>(new FFloatProperty(Struct, MakeUniqueMemberName(TEXT("Arr"))));
		Array->ArrayDim = LargeDim;
		Struct->AddCppProperty(Array);
		Struct->StaticLink(/*bRelinkExistingProperties*/ true);
		return Struct;
	};

	FBindingDrainQueue& ExpiredBindings = GUE.Factories->ExpiredBindings;
	// Flush anything parked by earlier tests so the freed counts below are exact
	ExpiredBindings.Drain();

	// Two owners share one float[LargeDim] wrapper schema, a third owner's int32[LargeDim]
	// wrapper is a distinct schema sharing the same range binding
	UScriptStruct* FloatOwnerA = MakeLargeOwner(TEXT("LargeFloatOwnerA"), false);
	UScriptStruct* FloatOwnerB = MakeLargeOwner(TEXT("LargeFloatOwnerB"), false);
	UScriptStruct* IntOwner = MakeLargeOwner(TEXT("LargeIntOwner"), true);

	FBindId IdA = BindStruct(FloatOwnerA);
	FBindId FloatWrapperId = GetFirstStructMemberId(IdA);
	const IItemRangeBinding* Shared = GetFirstRangeBindingInstance(FloatWrapperId);
	REQUIRE(Shared != nullptr);

	FBindId IdB = BindStruct(FloatOwnerB);
	CHECK(GetFirstStructMemberId(IdB) == FloatWrapperId);
	CHECK(GetFirstRangeBindingInstance(FloatWrapperId) == Shared);

	FBindId IdInt = BindStruct(IntOwner);
	FBindId IntWrapperId = GetFirstStructMemberId(IdInt);
	CHECK(IntWrapperId != FloatWrapperId);
	CHECK(GetFirstRangeBindingInstance(IntWrapperId) == Shared);

	const FUObjectLoadStats& Stats = GetUObjectLoadStats();
	const uint32 NumFreedBefore = Stats.NumFreedBindings.load();
	{
		// Wrongly released bindings park instead of being destroyed, keeping the test memory safe
		FScopedFakeMount Mount;

		// The float wrapper survives through owner B, the shared range binding must stay alive
		DropStruct(FloatOwnerA);
		CHECK(GUE.Schemas.FindStruct(FloatWrapperId) != nullptr);
		REQUIRE(Stats.NumFreedBindings.load() == NumFreedBefore);

		// The int wrapper dies but the float wrapper still references the range binding
		DropStruct(IntOwner);
		CHECK(GUE.Schemas.FindStruct(IntWrapperId) == nullptr);
		REQUIRE(Stats.NumFreedBindings.load() == NumFreedBefore);

		// The last wrapper dies and releases the range binding
		DropStruct(FloatOwnerB);
		CHECK(GUE.Schemas.FindStruct(FloatWrapperId) == nullptr);
		CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + 1);
	}

	ExpiredBindings.Drain();
	CHECK(ExpiredBindings.Num() == 0);

	// Rebinding after full release recreates the wrapper and the range binding
	FBindId IdA2 = BindStruct(FloatOwnerA);
	CHECK(GetFirstRangeBindingInstance(GetFirstStructMemberId(IdA2)) != nullptr);
	DropStruct(FloatOwnerA);
	CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + 2);
}

// Frees the object's name for a new type while it stays alive, like a class retired by Blueprint compilation
// Not for property bags, GetOrCreateFromDescs finds them by name
static void RenameToUniqueName(UObject* Object)
{
	const FName NewName = MakeUniqueObjectName(GetTransientPackage(), Object->GetClass());
	Object->Rename(*NewName.ToString(), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
}

static void SetTransientEnumerators(UEnum* Enum, TConstArrayView<const TCHAR*> Names)
{
	TArray<TPair<FName, int64>> Enumerators;
	for (const TCHAR* Name : Names)
	{
		// Unique enumerator names, enums of the same name can coexist here
		Enumerators.Emplace(MakeUniqueMemberName(*FString::Printf(TEXT("%s::%s"), *Enum->GetName(), Name)), Enumerators.Num());
	}
	Enum->SetEnums(Enumerators, UEnum::ECppForm::EnumClass, UEnum::EUnderlyingType::uint8, EEnumFlags::None, UEnum::EAddMaxKeyIfMissing::Yes);
}

static UEnum* NewTransientEnum(TConstArrayView<const TCHAR*> Names, FName Name = NAME_None)
{
	if (Name.IsNone())
	{
		Name = MakeUniqueObjectName(GetTransientPackage(), UEnum::StaticClass(), TEXT("NessTypeUnregisterEnum"));
	}
	UEnum* Enum = NewObject<UEnum>(GetTransientPackage(), Name);
	SetTransientEnumerators(Enum, Names);
	return Enum;
}

static UScriptStruct* NewTransientStruct(TFunctionRef<FProperty* (UScriptStruct*)> MakeProperty, FName Name = NAME_None)
{
	if (Name.IsNone())
	{
		Name = MakeUniqueObjectName(GetTransientPackage(), UScriptStruct::StaticClass(), TEXT("NessTypeUnregisterStruct"));
	}
	UScriptStruct* Struct = NewObject<UScriptStruct>(GetTransientPackage(), Name);
	Struct->AddCppProperty(MakeProperty(Struct));
	Struct->StaticLink(/*bRelinkExistingProperties*/ true);
	return Struct;
}

static FProperty* MakeIntProperty(UScriptStruct* Owner)
{
	return new FIntProperty(Owner, MakeUniqueMemberName(TEXT("Int")));
}

static FProperty* MakeStrArrayProperty(UScriptStruct* Owner, FName Name)
{
	FArrayProperty* Array = new FArrayProperty(Owner, Name);
	Array->AddCppProperty(new FStrProperty(Array, Name));
	return Array;
}

// Exercises what FNessBindingCapture does when CoreUObject unregisters a type. Calls the drops
// directly since hosts without -ness install no type hook
TEST_CASE_NAMED(FNessUObjectTypeUnregisterTest, "System::Core::Serialization::Ness::UObject::TypeUnregister", "[Core][Ness]")
{
	SECTION("UnregisteredStructDropsBindings")
	{
		FPropertyBagPropertyDesc IntDesc(MakeUniqueMemberName(TEXT("Int")), EPropertyBagPropertyType::Int32);
		FPropertyBagPropertyDesc ArrayDesc(MakeUniqueMemberName(TEXT("StrArray")), EPropertyBagContainerType::Array, EPropertyBagPropertyType::String);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({IntDesc, ArrayDesc});

		const FUObjectLoadStats& Stats = GetUObjectLoadStats();
		FBindId Id = BindStruct(Bag);
		CHECK(FindDynamicStruct(Bag) == FOptionalBindId(Id));
		const uint32 NumFreedBefore = Stats.NumFreedBindings.load();

		DropStruct(Bag);
		CHECK(!FindDynamicStruct(Bag));
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		// The non trivial array binding is unique to its member, unbinding must release it
		CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + 1);

		// PurgeClass then FinishDestroy unregisters a class twice
		DropStruct(Bag);
		CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + 1);
	}

	SECTION("ReusedAddressBindsFresh")
	{
		// A renamed struct models a new type allocated where an unregistered one lived: same pointer, new name
		UScriptStruct* Struct = NewTransientStruct(MakeIntProperty);
		FBindId OldId = BindStruct(Struct);

		DropStruct(Struct);
		RenameToUniqueName(Struct);
		FBindId NewId = BindStruct(Struct);

		CHECK(NewId != OldId);
		CHECK(FindDynamicStruct(Struct) == FOptionalBindId(NewId));
		DropStruct(Struct);
		CHECK(GUE.Schemas.FindStruct(NewId) == nullptr);
	}

	SECTION("NameCollisionDropsLiveOwner")
	{
		// A struct retired under another name keeps its id until a new struct takes its old name
		const FName MemberName = MakeUniqueMemberName(TEXT("StrArray"));
		auto MakeStrArray = [MemberName](UScriptStruct* Owner) { return MakeStrArrayProperty(Owner, MemberName); };
		UScriptStruct* Retired = NewTransientStruct(MakeStrArray);
		const FName Name = Retired->GetFName();
		FBindId Id = BindStruct(Retired);
		RenameToUniqueName(Retired);
		UScriptStruct* Current = NewTransientStruct(MakeStrArray, Name);
		REQUIRE(Current != Retired);

		const FUObjectLoadStats& Stats = GetUObjectLoadStats();
		const uint32 NumFreedBefore = Stats.NumFreedBindings.load();
		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Current}, Bound);

		CHECK(Bound.Num() == 1);
		CHECK(!FindDynamicStruct(Retired));
		CHECK(FindDynamicStruct(Current) == FOptionalBindId(Id));
		// The retired struct's array binding is unique to its property and released through it
		CHECK(Stats.NumFreedBindings.load() == NumFreedBefore + 1);
		DropStruct(Current);
	}

	SECTION("UnregisteredEnumIsRedeclared")
	{
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});
		FEnumId Id = GIds.Indexer.IndexEnum(IndexType(Enum));
		DeclareEnum(Id, Enum);
		CHECK(FindDynamicEnum(Enum) == FOptionalEnumId(Id));
		CHECK(GUE.Enums.Get(Id).GetEnumerators().Num() == 2);

		DropEnum(Enum);
		CHECK(!FindDynamicEnum(Enum));
		CHECK(GUE.Enums.Find(Id) == nullptr);

		// An edited enum declares its new enumerators instead of keeping the stale ones
		SetTransientEnumerators(Enum, {TEXT("A"), TEXT("B"), TEXT("C")});
		CHECK(DeclareEnum(Id, Enum));
		CHECK(GUE.Enums.Get(Id).GetEnumerators().Num() == 3);

		DropEnum(Enum);
		DropEnum(Enum);
		CHECK(GUE.Enums.Find(Id) == nullptr);
		Enum->MarkAsGarbage();
	}

	SECTION("EnumNameCollisionDropsLiveOwner")
	{
		UEnum* Retired = NewTransientEnum({TEXT("A"), TEXT("B")});
		const FName Name = Retired->GetFName();
		const FEnumId Id = DeclareEnum(Retired);
		RenameToUniqueName(Retired);

		UEnum* Current = NewTransientEnum({TEXT("A"), TEXT("B"), TEXT("C")}, Name);
		CHECK(DeclareEnum(Current) == Id);

		CHECK(!FindDynamicEnum(Retired));
		CHECK(FindDynamicEnum(Current) == FOptionalEnumId(Id));
		CHECK(GUE.Enums.Get(Id).GetEnumerators().Num() == 3);

		DropEnum(Current);
		Retired->MarkAsGarbage();
		Current->MarkAsGarbage();
	}

	SECTION("RenamedStructRebindsUnderNewName")
	{
		UScriptStruct* Struct = NewTransientStruct(MakeIntProperty);
		const FBindId OldId = BindStruct(Struct);
		RenameToUniqueName(Struct);

		const FBindId NewId = BindStruct(Struct);
		CHECK(NewId != OldId);
		CHECK(FindDynamicStruct(Struct) == FOptionalBindId(NewId));
		CHECK(GUE.Schemas.FindStruct(OldId) == nullptr);
		CHECK(GUE.Defaults.Find(OldId) == nullptr);
		CHECK(GUE.Schemas.FindStruct(NewId) != nullptr);

		DropStruct(Struct);
	}

	SECTION("RenamedEnumRedeclaresUnderNewName")
	{
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});
		const FEnumId OldId = DeclareEnum(Enum);
		RenameToUniqueName(Enum);

		const FEnumId NewId = DeclareEnum(Enum);
		CHECK(NewId != OldId);
		CHECK(FindDynamicEnum(Enum) == FOptionalEnumId(NewId));
		CHECK(GUE.Enums.Find(OldId) == nullptr);

		DropEnum(Enum);
		Enum->MarkAsGarbage();
	}

	SECTION("OverlappingTypesAreDroppedTogether")
	{
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});
		FPropertyBagPropertyDesc EnumDesc(MakeUniqueMemberName(TEXT("BatchEnum")), EPropertyBagPropertyType::Enum, Enum);
		const UPropertyBag* Leaf = UPropertyBag::GetOrCreateFromDescs({EnumDesc});
		FPropertyBagPropertyDesc RootDesc(MakeUniqueMemberName(TEXT("BatchRoot")), EPropertyBagPropertyType::Struct, Leaf);
		const UPropertyBag* Root = UPropertyBag::GetOrCreateFromDescs({RootDesc});
		const FBindId RootId = BindStruct(Root);
		const FEnumId EnumId = GIds.Indexer.IndexEnum(IndexType(Enum));
		REQUIRE(GUE.Enums.Find(EnumId) != nullptr);

		const UStruct* Structs[] = { Root, Leaf, Root };
		const UEnum* Enums[] = { Enum };
		DropTypes(Structs, Enums);
		CHECK(!FindDynamicStruct(Root));
		CHECK(!FindDynamicStruct(Leaf));
		CHECK(!FindDynamicEnum(Enum));
		CHECK(GUE.Schemas.FindStruct(RootId) == nullptr);
		CHECK(GUE.Enums.Find(EnumId) == nullptr);

		DropTypes(Structs, Enums);
		Enum->MarkAsGarbage();
	}
}

static const UPropertyBag* MakeIntBag(const TCHAR* MemberBase)
{
	FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(MemberBase), EPropertyBagPropertyType::Int32);
	return UPropertyBag::GetOrCreateFromDescs({Desc});
}

static const UPropertyBag* MakeStructBag(const TCHAR* MemberBase, const UScriptStruct* Member)
{
	FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(MemberBase), EPropertyBagPropertyType::Struct, Member);
	return UPropertyBag::GetOrCreateFromDescs({Desc});
}

static FIndexedStruct Canonical(const UStruct* Struct)
{
	return { GIds.Indexer.IndexBindId(IndexType(Struct)), Struct };
}

// Data-defined dependencies discovered while binding a struct are bound by the same pass
TEST_CASE_NAMED(FNessUObjectBindQueueTest, "System::Core::Serialization::Ness::UObject::BindQueue", "[Core][Ness]")
{
	SECTION("TransitiveDependencies")
	{
		const UPropertyBag* Leaf = MakeIntBag(TEXT("Leaf"));
		const UPropertyBag* Mid = MakeStructBag(TEXT("Mid"), Leaf);
		const UPropertyBag* Root = MakeStructBag(TEXT("Root"), Mid);

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Root}, Bound);
		REQUIRE(Bound.Num() == 3);
		CHECK(Bound[0] == Canonical(Root));
		CHECK(Bound[1] == Canonical(Mid));
		CHECK(Bound[2] == Canonical(Leaf));

		// Schemas are bound by the pass, defaults are bound by the caller under the returned ids
		for (FIndexedStruct BoundStruct : Bound)
		{
			CHECK(FindDynamicStruct(BoundStruct.Struct) == FOptionalBindId(BoundStruct.Id));
			CHECK(GUE.Schemas.FindStruct(BoundStruct.Id) != nullptr);
			CHECK(GUE.Defaults.Find(BoundStruct.Id) == nullptr);
			BindStructDefaults({ BoundStruct });
			CHECK(GUE.Defaults.Find(BoundStruct.Id) != nullptr);
		}

		for (FIndexedStruct BoundStruct : Bound)
		{
			DropStruct(BoundStruct.Struct);
			CHECK(GUE.Schemas.FindStruct(BoundStruct.Id) == nullptr);
			CHECK(GUE.Defaults.Find(BoundStruct.Id) == nullptr);
		}
	}

	SECTION("SharedDependencyBoundOnce")
	{
		const UPropertyBag* Leaf = MakeIntBag(TEXT("SharedLeaf"));
		const UPropertyBag* RootA = MakeStructBag(TEXT("SharedRootA"), Leaf);
		const UPropertyBag* RootB = MakeStructBag(TEXT("SharedRootB"), Leaf);

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({RootA, RootB}, Bound);
		CHECK(Bound.Num() == 3);
		CHECK(Bound.Contains(Canonical(RootA)));
		CHECK(Bound.Contains(Canonical(RootB)));
		CHECK(Bound.Contains(Canonical(Leaf)));

		DropStruct(RootA);
		DropStruct(RootB);
		DropStruct(Leaf);
	}

	SECTION("BoundDependencyIsNotRevisited")
	{
		const UPropertyBag* Leaf = MakeIntBag(TEXT("BoundLeaf"));
		const UPropertyBag* Root = MakeStructBag(TEXT("BoundRoot"), Leaf);
		FBindId LeafId = BindStruct(Leaf);

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Root}, Bound);
		REQUIRE(Bound.Num() == 1);
		CHECK(Bound[0] == Canonical(Root));
		CHECK(FindDynamicStruct(Leaf) == FOptionalBindId(LeafId));

		DropStruct(Root);
		DropStruct(Leaf);
	}

	SECTION("DuplicateRequestsBindOnce")
	{
		const UPropertyBag* Bag = MakeIntBag(TEXT("Duplicate"));

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Bag, Bag}, Bound);
		CHECK(Bound.Num() == 1);

		DropStruct(Bag);
	}

	SECTION("RepeatedBindsAreIdempotent")
	{
		const UPropertyBag* Bag = MakeIntBag(TEXT("Repeated"));
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});

		const FBindId Id = BindStruct(Bag);
		const FSchemaBinding* Schema = GUE.Schemas.FindStruct(Id);
		REQUIRE(Schema != nullptr);
		CHECK(GUE.Defaults.Find(Id) != nullptr);
		CHECK(BindStruct(Bag) == Id);
		CHECK(GUE.Schemas.FindStruct(Id) == Schema);

		const FEnumId EnumId = DeclareEnum(Enum);
		CHECK(GUE.Enums.Find(EnumId) != nullptr);
		CHECK(DeclareEnum(Enum) == EnumId);

		DropStruct(Bag);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		DropEnum(Enum);
		Enum->MarkAsGarbage();
	}

	SECTION("SparseSuperIsBound")
	{
		UScriptStruct* Base = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("SparseBase")));
		Base->AddCppProperty(new FIntProperty(Base, MakeUniqueMemberName(TEXT("BaseInt"))));
		Base->StaticLink(/*bRelinkExistingProperties*/ true);
		UScriptStruct* Derived = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("SparseDerived")));
		Derived->SetSuperStruct(Base);
		Derived->AddCppProperty(new FIntProperty(Derived, MakeUniqueMemberName(TEXT("DerivedInt"))));
		Derived->StaticLink(/*bRelinkExistingProperties*/ true);

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Derived}, Bound);
		REQUIRE(Bound.Num() == 2);
		CHECK(Bound[0] == Canonical(Derived));
		CHECK(Bound[1] == Canonical(Base));
		CHECK(GUE.Schemas.GetDeclaration(Bound[0].Id).Super == FOptionalDeclId(LowerCast(Bound[1].Id)));

		DropStruct(Derived);
		DropStruct(Base);
	}

	SECTION("EnumInContainerIsDeclared")
	{
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});
		FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(TEXT("Enums")), EPropertyBagContainerType::Array, EPropertyBagPropertyType::Enum, Enum);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({Desc});
		const FEnumId EnumId = GIds.Indexer.IndexEnum(IndexType(Enum));
		CHECK(GUE.Enums.Find(EnumId) == nullptr);

		FBindId Id = BindStruct(Bag);
		REQUIRE(FindDynamicEnum(Enum) == FOptionalEnumId(EnumId));
		CHECK(GUE.Enums.Get(EnumId).GetEnumerators().Num() == 2);

		DropStruct(Bag);
		DropEnum(Enum);
		CHECK(GUE.Schemas.FindStruct(Id) == nullptr);
		CHECK(GUE.Enums.Find(EnumId) == nullptr);
	}

	SECTION("DependenciesInMapKeyAndValueAreBound")
	{
		UEnum* Enum = NewTransientEnum({TEXT("A"), TEXT("B")});
		const UPropertyBag* Leaf = MakeIntBag(TEXT("MapLeaf"));
		FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(TEXT("Map")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Struct, Leaf, CPF_Edit, EPropertyBagPropertyType::Enum, Enum);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({Desc});
		const FEnumId EnumId = GIds.Indexer.IndexEnum(IndexType(Enum));

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Bag}, Bound);
		CHECK(Bound.Num() == 2);
		CHECK(Bound.Contains(Canonical(Bag)));
		CHECK(Bound.Contains(Canonical(Leaf)));
		CHECK(FindDynamicEnum(Enum) == FOptionalEnumId(EnumId));

		DropStruct(Bag);
		DropStruct(Leaf);
		DropEnum(Enum);
		Enum->MarkAsGarbage();
	}

	SECTION("DependencyInOptionalValueIsBound")
	{
		UPropertyBag* Leaf = const_cast<UPropertyBag*>(MakeIntBag(TEXT("OptLeaf")));
		auto MakeStructValue = [Leaf](FOptionalProperty* Optional) -> FProperty*
		{
			FStructProperty* Value = new FStructProperty(Optional, TEXT("Value"));
			Value->Struct = Leaf;
			return Value;
		};
		UScriptStruct* Owner = MakeOptionalOwner(TEXT("OptStructOwner"), MakeStructValue);

		TArray<FIndexedStruct> Bound;
		BindStructSchemas({Owner}, Bound);
		CHECK(Bound.Num() == 2);
		CHECK(Bound.Contains(Canonical(Owner)));
		CHECK(Bound.Contains(Canonical(Leaf)));

		DropStruct(Owner);
		DropStruct(Leaf);
	}
}

// Saves a struct and loads it on top of Dst
static void Roundtrip(FBindId Id, void* Dst, TFunctionRef<FBuiltStruct* (const FSaveContext&)> Save, const FCustomBindings& Customs = GUE.Customs)
{
	FScratchAllocator Scratch;
	const FBindings Bindings(GUE.Schemas, Customs);
	const FSaveContext Ctx{FBindContext{Bindings, GetUEDynamicIds()}, Scratch, &GUE.Defaults};
	const FBuiltStruct* Built = Save(Ctx);

	const FBindDeclarations Types(GUE.Enums, Bindings);
	FSchemasBuilder SchemaBuilders(GIds.Indexer, Types, Scratch, ESchemaFormat::InMemoryNames);
	SchemaBuilders.NoteStructAndMembers(Id, *Built);
	FBuiltSchemas Schemas = SchemaBuilders.Build();
	TArray<FStructId> RuntimeIds = ExtractRuntimeIds(Schemas);

	FWriter Writer(GIds.Indexer, Types, Schemas, ESchemaFormat::InMemoryNames);
	TArray64<uint8> SchemaData;
	TArray64<uint8> Values;
	Writer.WriteSchemas(/* out */ SchemaData);
	Writer.WriteMembers(/* out */ Values, Id, *Built);

	FSchemaBatchId Batch = MountReadSchemas(ValidateSchemas(MakeMemoryView(SchemaData)));
	FLoadBatchPtr Plans = CreateLoadPlans(Batch, Bindings, RuntimeIds, ESchemaFormat::InMemoryNames);
	LoadStruct(Dst, FStructView::MakeValues(MakeMemoryView(Values)), Writer.GetWriteId(Id).Get(), *Plans);
	Plans.Reset();
	UnmountReadSchemas(Batch);
}

TEST_CASE_NAMED(FNessUObjectMapDeltaTest, "System::Core::Serialization::Ness::UObject::MapDelta", "[Core][Ness]")
{
	SECTION("ExistingKeyGetsDefaultValue")
	{
		// TMap<int64, FLeaf> where FLeaf is a sparse struct with a single int32
		const UPropertyBag* Leaf = MakeIntBag(TEXT("MapDeltaLeaf"));
		FPropertyBagPropertyDesc Desc(MakeUniqueMemberName(TEXT("MapDelta")), EPropertyBagContainerType::Map, EPropertyBagPropertyType::Struct, Leaf, CPF_Edit, EPropertyBagPropertyType::Int64);
		const UPropertyBag* Bag = UPropertyBag::GetOrCreateFromDescs({Desc});
		const FMapProperty* Map = CastFieldChecked<FMapProperty>(Bag->FindPropertyByName(Desc.Name));

		auto Num = [Map](FStructOnScope& Owner)
		{
			return FScriptMapHelper(Map, Map->ContainerPtrToValuePtr<void>(Owner.GetStructMemory())).Num();
		};
		auto Value = [Map](FStructOnScope& Owner, int64 Key) -> int32&
		{
			FScriptMapHelper Helper(Map, Map->ContainerPtrToValuePtr<void>(Owner.GetStructMemory()));
			return *static_cast<int32*>(Helper.FindOrAdd(&Key));
		};

		// The value of key 1 changes from 5 to the type default, which is saved without members
		FStructOnScope Base(Bag), Src(Bag), Dst(Bag);
		Value(Base, 1) = 5;
		Value(Src, 1) = 0;
		Value(Src, 2) = 7;
		Bag->CopyScriptStruct(Dst.GetStructMemory(), Base.GetStructMemory());

		FBindId Id = BindStruct(Bag);
		Roundtrip(Id, Dst.GetStructMemory(), [&](const FSaveContext& Ctx) { return SaveStructDelta(Src.GetStructMemory(), FBaseline(Base.GetStructMemory()), Id, Ctx); });
		DropStruct(Bag);
		DropStruct(Leaf);

		CHECK(Num(Dst) == 2);
		CHECK(Value(Dst, 1) == 0);
		CHECK(Value(Dst, 2) == 7);
		CHECK(Num(Dst) == 2); // Value() adds a missing key
	}
}

// Saves struct pointers by address, which lets instanced structs roundtrip in memory
struct FStructPtrBatch
{
	template<typename T> struct Tag {};

	static FSoleMemberSpec Spec(Tag<TObjectPtr<const UScriptStruct>>, FDeclId Id)
	{
		return {Id, GIds.Members.Id, Specify<uint64>()};
	}

	static void Save(FMemberBuilder& Out, TObjectPtr<const UScriptStruct> In, const FSaveContext&)
	{
		Out.Add(GIds.Members.Id, reinterpret_cast<const uint64&>(In));
	}

	static constexpr void Plan(Tag<TObjectPtr<const UScriptStruct>>, FMemcpyLoadPlan& Out)
	{
		Out.Size = sizeof(TObjectPtr<const UScriptStruct>);
	}
};

TEST_CASE_NAMED(FNessUObjectOverrideDeltaTest, "System::Core::Serialization::Ness::UObject::OverrideDelta", "[Core][Ness]")
{
	SECTION("DenseStructMemberGetsDefaultValue")
	{
		// A class with an atomic struct, which has a sparse struct member with a single int32
		UScriptStruct* Leaf = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideLeaf")));
		FIntProperty* X = new FIntProperty(Leaf, TEXT("X"));
		Leaf->AddCppProperty(X);
		Leaf->StaticLink(/*bRelinkExistingProperties*/ true);

		UScriptStruct* Atomic = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideAtomic")));
		Atomic->StructFlags = EStructFlags(Atomic->StructFlags | STRUCT_Atomic);
		FStructProperty* AtomicLeaf = new FStructProperty(Atomic, TEXT("Leaf"));
		AtomicLeaf->Struct = Leaf;
		Atomic->AddCppProperty(AtomicLeaf);
		Atomic->StaticLink(/*bRelinkExistingProperties*/ true);

		UClass* Class = NewObject<UClass>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideClass")), RF_Transient);
		Class->SetSuperStruct(UObject::StaticClass());
		FStructProperty* ClassAtomic = new FStructProperty(Class, TEXT("Atomic"));
		ClassAtomic->Struct = Atomic;
		Class->AddCppProperty(ClassAtomic);
		Class->Bind();
		Class->StaticLink(/*bRelinkExistingProperties*/ true);
		Class->AssembleReferenceTokenStream();

		auto Value = [=](UObject* Object) -> int32&
		{
			void* Struct = ClassAtomic->ContainerPtrToValuePtr<void>(Object);
			return *X->ContainerPtrToValuePtr<int32>(AtomicLeaf->ContainerPtrToValuePtr<void>(Struct));
		};

		// The instance replaces the atomic struct and its leaf changes from 5 to the type default
		UObject* Arch = NewObject<UObject>(GetTransientPackage(), Class);
		UObject* Src = NewObject<UObject>(GetTransientPackage(), Class);
		UObject* Dst = NewObject<UObject>(GetTransientPackage(), Class);
		Value(Arch) = 5;
		Value(Src) = 0;
		Value(Dst) = 5;

		FOverriddenPropertySet Overrides(Src);
		FArchiveSerializedPropertyChain Chain;
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &Chain, ClassAtomic);

		FBindId Id = BindStruct(Class);
		Roundtrip(Id, Dst, [&](const FSaveContext& Ctx) { return SaveStructOverrides(Overrides, FBaseline(Arch), Id, Ctx); });
		DropStruct(Class);
		DropStruct(Atomic);
		DropStruct(Leaf);

		CHECK(Value(Dst) == 0);
	}

	SECTION("ReplacedInstancedStructGetsDefaultValue")
	{
		// A class with an instanced struct, which holds a sparse struct with a single int32
		UScriptStruct* Leaf = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideLeaf")));
		FIntProperty* X = new FIntProperty(Leaf, TEXT("X"));
		Leaf->AddCppProperty(X);
		Leaf->StaticLink(/*bRelinkExistingProperties*/ true);

		UClass* Class = NewObject<UClass>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideClass")), RF_Transient);
		Class->SetSuperStruct(UObject::StaticClass());
		FStructProperty* ClassInstanced = new FStructProperty(Class, TEXT("Instanced"));
		ClassInstanced->Struct = TBaseStructure<FInstancedStruct>::Get();
		Class->AddCppProperty(ClassInstanced);
		Class->Bind();
		Class->StaticLink(/*bRelinkExistingProperties*/ true);
		Class->AssembleReferenceTokenStream();

		auto Value = [=](UObject* Object) -> int32&
		{
			FInstancedStruct* Instanced = ClassInstanced->ContainerPtrToValuePtr<FInstancedStruct>(Object);
			if (!Instanced->IsValid())
			{
				Instanced->InitializeAs(Leaf);
			}
			return *X->ContainerPtrToValuePtr<int32>(Instanced->GetMutableMemory());
		};

		// The instance replaces the instanced struct and its leaf changes from 5 to the type default
		UObject* Arch = NewObject<UObject>(GetTransientPackage(), Class);
		UObject* Src = NewObject<UObject>(GetTransientPackage(), Class);
		UObject* Dst = NewObject<UObject>(GetTransientPackage(), Class);
		Value(Arch) = 5;
		Value(Src) = 0;
		Value(Dst) = 5;

		FOverriddenPropertySet Overrides(Src);
		FArchiveSerializedPropertyChain Chain;
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &Chain, ClassInstanced);

		// Already bound when Ness is enabled
		TOptional<TScopedStructBinding<FInstancedStruct, FDefaultRuntime>> InstancedStruct;
		if (!GUE.Customs.FindStruct(GIds.Structs.InstancedStruct))
		{
			InstancedStruct.Emplace(GIds.Structs.InstancedStruct);
		}
		TCustomPropertyBindings<FStructPtrBatch> Customs(GUE.Customs);
		FBindId Id = BindStruct(Class);
		BindStruct(Leaf);
		Roundtrip(Id, Dst, [&](const FSaveContext& Ctx) { return SaveStructOverrides(Overrides, FBaseline(Arch), Id, Ctx); }, Customs.Overlay);
		DropStruct(Class);
		DropStruct(Leaf);

		CHECK(ClassInstanced->ContainerPtrToValuePtr<FInstancedStruct>(Dst)->IsValid()); // Value() makes a missing instance
		CHECK(Value(Dst) == 0);
	}

	SECTION("OptionalValueMemberNamedAfterOptional")
	{
		// A class with an optional struct, which has a member that is named like the optional and its value property
		UScriptStruct* Inner = NewObject<UScriptStruct>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideInner")));
		FIntProperty* Members[] = {new FIntProperty(Inner, TEXT("Opt")), new FIntProperty(Inner, TEXT("X")), new FIntProperty(Inner, TEXT("Y"))};
		for (FIntProperty* Member : Members)
		{
			Inner->AddCppProperty(Member);
		}
		Inner->StaticLink(/*bRelinkExistingProperties*/ true);

		UClass* Class = NewObject<UClass>(GetTransientPackage(), MakeUniqueMemberName(TEXT("OverrideOptionalClass")), RF_Transient);
		Class->SetSuperStruct(UObject::StaticClass());
		FOptionalProperty* Optional = new FOptionalProperty(Class, TEXT("Opt"));
		FStructProperty* OptionalValue = new FStructProperty(Optional, TEXT("Opt"));
		OptionalValue->Struct = Inner;
		Optional->SetValueProperty(OptionalValue);
		Class->AddCppProperty(Optional);
		Class->Bind();
		Class->StaticLink(/*bRelinkExistingProperties*/ true);
		Class->AssembleReferenceTokenStream();

		auto NewObjectWith = [=](int32 Opt, int32 X, int32 Y)
		{
			UObject* Object = NewObject<UObject>(GetTransientPackage(), Class);
			void* Value = Optional->MarkSetAndGetInitializedValuePointerToReplace(Optional->ContainerPtrToValuePtr<void>(Object));
			const int32 Values[] = {Opt, X, Y};
			for (int32 Idx = 0; Idx < 3; ++Idx)
			{
				*Members[Idx]->ContainerPtrToValuePtr<int32>(Value) = Values[Idx];
			}
			return Object;
		};

		// The archetype changed Y after the instance was saved
		UObject* Arch = NewObjectWith(1, 2, 3);
		UObject* Src = NewObjectWith(10, 20, 3);
		UObject* Dst = NewObjectWith(1, 2, 30);

		// The override path skips the value property, so the overridden members are nodes of the optional
		FOverriddenPropertySet Overrides(Src);
		FArchiveSerializedPropertyChain Chain;
		Chain.PushProperty(Optional, /*bIsEditorOnlyProperty*/ false);
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &Chain, Members[0]);
		Overrides.RestoreOverriddenPropertyOperation(EOverriddenPropertyOperation::Replace, &Chain, Members[1]);

		FBindId Id = BindStruct(Class);
		Roundtrip(Id, Dst, [&](const FSaveContext& Ctx) { return SaveStructOverrides(Overrides, FBaseline(Arch), Id, Ctx); });
		DropStruct(Class);
		DropStruct(Inner);

		const void* Value = Optional->GetValuePointerForReadIfSet(Optional->ContainerPtrToValuePtr<void>(Dst));
		REQUIRE(Value);
		CHECK(*Members[0]->ContainerPtrToValuePtr<int32>(Value) == 10);
		CHECK(*Members[1]->ContainerPtrToValuePtr<int32>(Value) == 20);
		CHECK(*Members[2]->ContainerPtrToValuePtr<int32>(Value) == 30);
	}
}

} // namespace Ness::UE

#endif // WITH_TESTS
