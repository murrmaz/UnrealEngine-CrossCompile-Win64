// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NessUObjectLoad.h"

#include "NessBind.h"
#include "NessBindStruct.h"
#include "NessLinker.h"
#include "NessLog.h"
#include "NessMount.h"
#include "NessPropertyBindingFactories.h"
#include "NessRestoreOverridableInternal.h"
#include "NessThreadCheck.h"
#include "NessUObjectGlobals.h"
#include "NessUObjectMetaBindingsInternal.h"
#include "NessUObjectPacketInternal.h"
#include "NessUObjectStatsInternal.h"
#include "NessBindUECore.h"
#include "NessUpgrade.h"
#include "NessVisitSchema.h"
#include "Logging/StructuredLog.h"
#include "Memory/MemoryView.h"
#include "Serialization/MemoryReader.h"
#include "StructUtils/PropertyBag.h"
#include "Templates/TupleFwd.h"
#include "UObject/LinkerLoad.h"
#include "UObject/NameBatchSerialization.h"
#include "UObject/OverridableManager.h"

namespace Ness::UE
{

// FPackageBatchLoader::PlansGeneration once every read schema has a plan and no bind can change the batch
static constexpr uint32 PlansComplete = ~0u;

////////////////////////////////////////////////////////////////////////////////
static bool IsChildOf(FBindId Base, FStructSchemaHandle SchemaHandle, TConstArrayView<FStructId> LoadStructIds, /* in-out */ TMap<FBindId, bool>& Cache)
{
	check(LoadStructIds.IsValidIndex(SchemaHandle.Id.Idx));
	const FBindId BindId{LoadStructIds[SchemaHandle.Id.Idx]};
	if (bool* bCached = Cache.Find(BindId))
	{
		return *bCached;
	}

	const FOptionalStructSchemaHandle OptionalSuper = FSchemaVisitor(SchemaHandle).GetDeclSuper();
	if (!OptionalSuper)
	{
		return Cache.Emplace(BindId, false);
	}

	const FStructSchemaId SuperSchemaId = OptionalSuper.Id.Get();
	check(LoadStructIds.IsValidIndex(SuperSchemaId.Idx));
	const bool bIsChild = FBindId{LoadStructIds[SuperSchemaId.Idx]} == Base || IsChildOf(Base, { SuperSchemaId, SchemaHandle.Batch }, LoadStructIds, Cache);
	return Cache.Emplace(BindId, bIsChild);
}

FUObjectBatch::FUObjectBatch(const FUObjectPacket& Packet, TPair<FSensitiveName, FSensitiveName> RemapNames)
{
	check(Packet.IsValid());

	// Intern saved names
	{
		FByteReader It(Packet.GetNameStream());
		Names = ReadStableNames(It);
	}

	// Remap original/saved names to load/instance runtime names,
	// for now if the package name of the batch itself has been saved (e.g. for a blueprint class scope name),
	// then replace it with its load/instance package name
	if (RemapNames.Key != RemapNames.Value)
	{
		if (FSensitiveName* Name = Algo::Find(Names, FSensitiveName(RemapNames.Key)))
		{
			*Name = FSensitiveName(RemapNames.Value);
		}
	}

	// Validate, translate and mount the saved schemas
	const FSchemaBatch* SavedSchemas = ValidateSchemas(Packet.GetSchemas());
	FIdTranslator RuntimeIds(GIds.Indexer, MakeConstArrayView(Names), *SavedSchemas);
	TranslatedSchemas = CreateTranslatedSchemas(*SavedSchemas, RuntimeIds.Translation);
	MountedBatch = MountReadSchemas(TranslatedSchemas);
	LoadStructIds = RuntimeIds.Translation.GetStructIds(NumStructSchemas(MountedBatch));
}

FUObjectBatch::~FUObjectBatch()
{
	if (TranslatedSchemas)
	{
		UnmountReadSchemas(MountedBatch);
		DestroyTranslatedSchemas(TranslatedSchemas);
	}
}

TArray<FSensitiveName> ReadStableNames(FByteReader& It)
{
	TConstArrayView64<uint8> NameBatch = GrabNumAndArray<uint8>(It);
	TConstArrayView<int32> NameNumbers = GrabNumAndArray<int32>(It);
	FMemoryReaderView Ar(MakeArrayView64(NameBatch.GetData(), NameBatch.Num()));
	TArray<FDisplayNameEntryId> NameEntries = LoadNameBatch(Ar);
	check(NameEntries.Num() == NameNumbers.Num());

	TArray<FSensitiveName> Names;
	Names.Reserve(NameEntries.Num());
	for (int32 Idx = 0, Num = NameEntries.Num(); Idx < Num; ++Idx)
	{
		Names.Emplace(NameEntries[Idx].ToName(static_cast<uint32>(NameNumbers[Idx])));
	}
	return Names;
}

//todo: improved solution to determine native
static bool IsTypeNative(FType Type)
{
	FScopeId Scope = Type.Scope;
	if (Scope != NoId)
	{
		while (!Scope.IsFlat())
		{
			Scope = GIds.Indexer.Resolve(Scope.AsNested()).Outer;
		}
		FSensitiveName Name = GIds.Indexer.ResolveName(Scope.AsFlat().Name);
		if (!Name.ToName().GetPlainNameString().StartsWith("/Script"))
		{
			return false;
		}
	}
	if (Type.Name.IsParametric())
	{
		FParametricTypeView View = GIds.Indexer.Resolve(Type.Name.AsParametric());
		for (FType ParamType : View.GetParameters())
		{
			if (!IsTypeNative(ParamType))
			{
				return false;
			}
		}
	}
	return true;
}

static bool MatchBatchSchemas(const FSchemaBatch& TranslatedSchemas, TConstArrayView<FStructId> LoadStructIds, const FCustomBindings& Customs)
{
	// Index the translated types to runtime ids so custom types (e.g. SoftObjectPtr) resolve.
	TArray<FInnerId> RuntimeIds = IndexAllRuntimeIds(TranslatedSchemas, GIds.Indexer);
	Upgrade::FBatchUpgrader Upgrader(TranslatedSchemas, RuntimeIds, GIds.Indexer);
	FBindDeclarations Declarations(GUE.Enums, {GUE.Schemas, Customs});

	const uint32 NumStructs = static_cast<uint32>(LoadStructIds.Num());
	const uint32 NumSchemas = static_cast<uint32>(RuntimeIds.Num());
	TBitArray<> ExclusionFilter(false, NumSchemas);

	const FStructId LoweredBases[] = { GIds.Structs.ScriptInterface, GIds.Structs.MulticastDelegate };

	for (uint32 Idx = 0; Idx < NumStructs; ++Idx)
	{
		const FType Type = GIds.Indexer.Resolve(LoadStructIds[Idx]);

		// Exclude asset-defined types rooted in a content mount (e.g. /Game, /Engine content, plugin mounts)
		// rather than a C++ module (/Script/...). Those types are bound lazily when their defining asset loads,
		// so they may have no runtime declaration at match time. IsTypeNative also treats a parametric type as
		// non-native if any of its parameters is asset-defined.
		if (!IsTypeNative(Type))
		{
			ExclusionFilter[Idx] = true;
			continue;
		}

		// Parametric struct types (e.g. TPair<K,V> map/set elements) are structurally derived from their type
		// parameters and are synthesized on demand, so nested instantiations have no runtime declaration at
		// match time. IsTypeNative above only rejects instantiations with an asset-defined parameter, so
		// fully-native ones (e.g. TPair<int32,float>) still reach here and must be excluded explicitly.
		if (Type.Name.IsParametric())
		{
			ExclusionFilter[Idx] = true;
			continue;
		}

		// Lowered custom bindings (ScriptInterface, MulticastDelegate) persist under a shared, non-parametric
		// base id that nothing registers a declaration for - the loader resolves each member from its own
		// lowered bind id instead. So the base has no runtime declaration at match time, and the parametric-
		// name check above misses it (the persisted name is the base, not the instantiation).
		bool bIsLoweredBase = false;
		for (FStructId Base : LoweredBases)
		{
			if (LoadStructIds[Idx] == Base)
			{
				bIsLoweredBase = true;
				break;
			}
		}
		if (bIsLoweredBase)
		{
			ExclusionFilter[Idx] = true;
			continue;
		}
	}

	// Enum schemas, follow the struct schemas.
	for (uint32 Idx = NumStructs; Idx < NumSchemas; ++Idx)
	{
		const FType Type = GIds.Indexer.Resolve(RuntimeIds[Idx].AsEnum());

		// Data defined enums (e.g. UserDefinedEnum) may have no runtime declaration at match time.
		if (!IsTypeNative(Type))
		{
			ExclusionFilter[Idx] = true;
		}
	}

	return Upgrader.MatchSchemas(Declarations, ExclusionFilter);
}

FPackageBatchLoader::FPackageBatchLoader(const IPackageBatchResolver& InResolver, const FCustomBindings& InCustoms, FUObjectPacket&& InPacket,
	TPair<FSensitiveName, FSensitiveName> NameRemap)
: Packet(MoveTemp(InPacket))
, Batch(Packet, NameRemap)
, LoadState{InResolver}
, BatchCustoms(InResolver.GetBatchKind(), InCustoms, LoadState)
, Bindings(GUE.Schemas, BatchCustoms.GetOverlay())
{
	// Read objects
	{
		FByteReader It(Packet.GetValueStream());
		while (uint64 NumBytes = It.GrabVarIntU())
		{
			FByteReader ObjIt(It.GrabSlice(NumBytes));
			verify(ObjIt.Grab<uint32>() == FMagics::SliceMarker);
			const FStructSchemaId Id = { ObjIt.Grab<uint32>() };
			Objects.Add(FStructView::Make({ Id, Batch.MountedBatch }, ObjIt, It.Peek()));
		}
	}

	// Read object map and the payload type of each export it maps
	{
		FByteReader It(Packet.GetObjectMapStream());
		ObjectMap = GrabNumAndArray<uint32>(It);
		ObjectPayloadTypes = GrabNumAndArray<EObjectPayloadType>(It);
	}
	check(ObjectMap.Num() >= Objects.Num());
	check(ObjectPayloadTypes.Num() == ObjectMap.Num());
	check(!Objects.IsEmpty());

	// Read default instances, keyed by object index
	{
		FByteReader It(Packet.GetDefaultInstanceStream());
		while (uint64 NumBytes = It.GrabVarIntU())
		{
			FByteReader InstanceIt(It.GrabSlice(NumBytes));
			const int32 ObjectIndex = IntCastChecked<int32>(InstanceIt.Grab<uint32>());
			const FStructSchemaId DefaultInstanceId = { InstanceIt.Grab<uint32>() };
			DefaultInstanceViews.Add(ObjectIndex, FStructView::Make({ DefaultInstanceId, Batch.MountedBatch }, InstanceIt, It.Peek()));
		}
	}

	// Read property bags
	{
		FByteReader It(Packet.GetPropertyBagStream());
		while (uint64 NumBytes = It.GrabVarIntU())
		{
			FByteReader PropertyBagIt(It.GrabSlice(NumBytes));
			const FStructSchemaId Id = { PropertyBagIt.Grab<uint32>() };
			check(FBindId{Batch.LoadStructIds[Id.Idx]} == GIds.Structs.PropertyBagMeta);
			PropertyBagViews.Add(FStructView::Make({ Id, Batch.MountedBatch }, PropertyBagIt, It.Peek()));
		}
	}
}

bool FPackageBatchLoader::MatchSchemas() const
{
	NESS_ASSERT_READING();
	return MatchBatchSchemas(*Batch.TranslatedSchemas, Batch.LoadStructIds, BatchCustoms.GetOverlay());
}

void FPackageBatchLoader::Prepare()
{
	// Todo: loading all identified meta type exports up front requires access to export table information for object creation
	FMetaSchemasArray EnumSchemas;     // debug only
	FMetaSchemasArray StructSchemas;   // debug only
	FMetaSchemasArray PropertySchemas; // actively used in CacheParametricPropertySchemas
	IdentifyMetaTypes(EnumSchemas, StructSchemas, PropertySchemas);
	{
		NESS_WRITE_LOCK(Loader_Prepare);
		CacheParametricPropertySchemas(PropertySchemas);
		SchemaBindPendingDataDefinedTypes();
	}

	// Create load plans
	{
		NESS_READ_LOCK(Loader_Prepare);
		const uint32 Generation = GetSchemaBindGeneration();
		Plans = CreateLoadPlans(Batch.MountedBatch, Bindings, Batch.LoadStructIds, ESchemaFormat::StableNames);
		SnapshotPlans(Generation);
	}

	// Load and bind property bags before any export is loaded
	LoadAndBindPropertyBags();
}

FPackageBatchLoader::~FPackageBatchLoader()
{
	Plans.Reset();
}

static void LogMetaTypes(FAnsiStringView Category, TConstArrayView<FStructSchemaId> Schemas, TConstArrayView<FStructId> LoadStructIds, TConstArrayView<FStructView> Objects)
{
	TMap<uint32, int32> NumObjects;
	for (FStructSchemaId SchemaId : Schemas)
	{
		NumObjects.Add(SchemaId.Idx, 0);
	}
	for (const FStructView& Object : Objects)
	{
		if (int32* Num = NumObjects.Find(Object.Schema.Id.Idx))
		{
			++*Num;
		}
	}

	TStringBuilder<512> Out;
	for (FStructSchemaId SchemaId : Schemas)
	{
		// Skip base schemas that are only present as supers
		const int32 Num = NumObjects[SchemaId.Idx];
		if (!Objects.IsEmpty() && Num == 0)
		{
			continue;
		}

		Out << (Out.Len() ? TEXT(", ") : TEXT("")) << GIds.Debug.Print(LoadStructIds[SchemaId.Idx]);
		if (!Objects.IsEmpty())
		{
			Out << TEXT(':') << Num;
		}
	}

	if (Out.Len())
	{
		UE_LOGFMT(LogNessUObject, Verbose, "Identified {Category} schemas [{Schemas}]", Category, Out.ToView());
	}
}

void FPackageBatchLoader::IdentifyMetaTypes(FMetaSchemasArray& OutEnumSchemas, FMetaSchemasArray& OutStructSchemas, FMetaSchemasArray& OutPropertySchemas)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(IdentifyMetaTypes);

	TMap<FBindId, bool> IsEnum;
	TMap<FBindId, bool> IsStruct;
	TMap<FBindId, bool> IsProperty;

	for (int32 Idx = 0, Num = Batch.LoadStructIds.Num(); Idx < Num; ++Idx)
	{
		const FStructSchemaId SchemaId{ static_cast<uint32>(Idx) };
		const FStructSchemaHandle Schema{ SchemaId, Batch.MountedBatch };
		if (IsChildOf(GIds.Structs.Enum, Schema, Batch.LoadStructIds, IsEnum))
		{
			OutEnumSchemas.Add(SchemaId);
		}
		else if (IsChildOf(GIds.Structs.Struct, Schema, Batch.LoadStructIds, IsStruct))
		{
			OutStructSchemas.Add(SchemaId);
		}
		else if (IsChildOf(GIds.Properties.Property, Schema, Batch.LoadStructIds, IsProperty))
		{
			OutPropertySchemas.Add(SchemaId);
		}
	}

	if (UE_LOG_ACTIVE(LogNessUObject, Verbose))
	{
		LogMetaTypes("Enum", OutEnumSchemas, Batch.LoadStructIds, Objects);
		LogMetaTypes("Struct", OutStructSchemas, Batch.LoadStructIds, Objects);
		LogMetaTypes("Property", OutPropertySchemas, Batch.LoadStructIds, {});
	}
}

void FPackageBatchLoader::CacheParametricPropertySchemas(TConstArrayView<FStructSchemaId> PropertySchemas)
{
	// Only parametric FProperty schemas (e.g. ArrayProperty<BoolProperty>) are bound on demand, the rest at startup
	for (FStructSchemaId SchemaId : PropertySchemas)
	{
		const FStructId Id = Batch.LoadStructIds[SchemaId.Idx];
		if (GIds.Indexer.Resolve(Id).Name.IsParametric() && !GUE.Customs.FindStruct(FBindId{Id}))
		{
			GUE.Factories->Fields.BindFromSchema(FDualStructId(Id));
			NoteSchemaBound();
			GetUObjectLoadStats().NumBoundMetaSchemas.fetch_add(1, std::memory_order_relaxed);
		}
	}
}

void FPackageBatchLoader::LoadAndBindPropertyBags()
{
	if (PropertyBagViews.IsEmpty())
	{
		return;
	}

	TArray<const UStruct*> Bags;
	Bags.Reserve(PropertyBagViews.Num());
	LoadState.PropertyBags.Reserve(PropertyBagViews.Num());
	for (const FStructView& PropertyBagView : PropertyBagViews)
	{
		FPropertyBagMeta Meta;
		NESS_ASSERT_UNLOCKED();
		LoadStruct(&Meta, PropertyBagView.Values, PropertyBagView.Schema.Id, *Plans);
		GetUObjectLoadStats().NumLoadedPropertyBags.fetch_add(1, std::memory_order_relaxed);

		NESS_ASSERT_UNLOCKED();
		const UPropertyBag* PropertyBag = UPropertyBag::GetOrCreateFromDescs(Meta.Descs);
		LoadState.PropertyBags.Add(PropertyBag);
		Bags.Add(PropertyBag);
	}

	NESS_WRITE_LOCK(Loader_PropBags);
	const int32 NumBound = BindStructs(Bags);
	GetUObjectLoadStats().NumBoundMetaSchemas.fetch_add(NumBound, std::memory_order_relaxed);
}

bool FPackageBatchLoader::ShouldLoadProperties(int32 ObjectIndex) const
{
	// Incomplete exports reach unsupported structs and are left to the regular serializer
	const EObjectPayloadType PayloadType = ObjectPayloadTypes[ObjectIndex];
	return EnumHasAnyFlags(PayloadType, EObjectPayloadType::Properties) && !EnumHasAnyFlags(PayloadType, EObjectPayloadType::Incomplete);
}

void FPackageBatchLoader::LoadObject(UObject* Dst, int32 ObjectIndex)
{
	check(ObjectPayloadTypes[ObjectIndex] == EObjectPayloadType::Full);
	GetUObjectLoadStats().NumLoadedFullExports.fetch_add(1, std::memory_order_relaxed);
	GetUObjectLoadStats().NumLoadedExports.fetch_add(1, std::memory_order_relaxed);

	if (UStruct* Struct = Cast<UStruct>(Dst))
	{
		LoadMetaStruct(Struct, ObjectIndex);
	}
	else if (UEnum* Enum = Cast<UEnum>(Dst))
	{
		LoadMetaEnum(Enum, ObjectIndex);
	}
	else
	{
		RefreshAndLoad(Dst, GetStructView(ObjectIndex));
	}
}

void FPackageBatchLoader::RefreshAndLoad(UObject* Dst, FStructView In)
{
	RefreshLatePlans();

	NESS_ASSERT_UNLOCKED();
	LoadStruct(Dst, In.Values, In.Schema.Id, *Plans);
}

void FPackageBatchLoader::SnapshotPlans(uint32 Generation)
{
	checkf(Generation != PlansComplete, TEXT("Schema bind generation reached the PlansComplete sentinel"));

	// Updates only fill unbound slots, so once every read schema has a plan no bind can change this batch.
	// Mapped slots only exist for bound read plans and are not scanned.
	for (int32 Idx = 0; Idx < Batch.LoadStructIds.Num(); ++Idx)
	{
		if (!HasLoadPlan({ static_cast<uint32>(Idx) }, *Plans))
		{
			PlansGeneration = Generation;
			return;
		}
	}
	PlansGeneration = PlansComplete;
}

void FPackageBatchLoader::RefreshLatePlans()
{
	NESS_ASSERT_UNLOCKED();
	if (PlansGeneration == PlansComplete)
	{
		return;
	}

	if (HasPendingDataDefinedTypes())
	{
		NESS_WRITE_LOCK(Loader_LateBind);
		SchemaBindPendingDataDefinedTypes();
	}

	const uint32 Generation = GetSchemaBindGeneration();
	if (Generation == PlansGeneration)
	{
		return;
	}

	NESS_READ_LOCK(Loader_RefreshLatePlans);
	UpdateLoadPlans(*Plans, Bindings, Batch.LoadStructIds);
	GetUObjectLoadStats().NumUpdatedLoadPlans.fetch_add(1, std::memory_order_relaxed);
	SnapshotPlans(Generation);
}

bool FPackageBatchLoader::LoadProperties(UObject* Dst, int32 ObjectIndex)
{
	if (!ShouldLoadProperties(ObjectIndex))
	{
		const EObjectPayloadType PayloadType = ObjectPayloadTypes[ObjectIndex];
		if (EnumHasAnyFlags(PayloadType, EObjectPayloadType::Incomplete))
		{
			GetUObjectLoadStats().NumIncompleteExports.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			check(PayloadType == EObjectPayloadType::None);
			GetUObjectLoadStats().NumSkippedExports.fetch_add(1, std::memory_order_relaxed);
		}
		return false;
	}

	FStructView In = GetStructView(ObjectIndex);

	GetUObjectLoadStats().NumLoadedExports.fetch_add(1, std::memory_order_relaxed);
	if (FOverriddenPropertySet* Overrides = FOverridableManager::Get().GetOverriddenProperties(Dst))
	{
		FScopeRestoreOverrides RestoreScope(Overrides);
		RefreshAndLoad(Dst, In);
		NESS_READ_LOCK(Loader_Properties);
		RestoreObjectOverrides(Dst, ObjectIndex, *Overrides);
	}
	else
	{
		RefreshAndLoad(Dst, In);
	}

	return true;
}

// The legacy FByteProperty, FEnumProperty and FStructProperty serialize functions preload the enums and structs they reference,
// so that all of them are loaded before Link() that will also preload all children (i.e. UFunctions) before actually linking the struct.
// Todo: Replace these runtime dependencies with dependencies from data.
static void PreloadChildProperties(UStruct* Struct)
{
	TArray<UObject*> Dependencies;
	for (FField* Field = Struct->ChildProperties; Field; Field = Field->Next)
	{
		Field->GetPreloadDependencies(Dependencies);
	}

	for (UObject* Dependency : Dependencies)
	{
		if (FLinkerLoad* Linker = Dependency ? Dependency->GetLinker() : nullptr)
		{
			Linker->Preload(Dependency);
		}
	}
}

void FPackageBatchLoader::LoadMetaEnum(UEnum* Enum, int32 ObjectIndex)
{
	RefreshAndLoad(Enum, GetStructView(ObjectIndex));

	{
		NESS_WRITE_LOCK(Loader_PreloadChild);
		SchemaBindPendingDataDefinedTypes();
	}
}

void FPackageBatchLoader::LoadMetaStruct(UStruct* Struct, int32 ObjectIndex)
{
	RefreshAndLoad(Struct, GetStructView(ObjectIndex));

	NESS_ASSERT_UNLOCKED();
	PreloadChildProperties(Struct);

	// Explicitly call Link for all types immediately after loading all named and type-declared meta properties
	if (FLinkerLoad* Linker = Struct->GetLinker())
	{
		Struct->Link(*Linker, true);
	}
	else
	{
		Struct->StaticLink(true);
	}

	if (Struct->HasAnyCastFlags(CASTCLASS_UFunction))
	{
		return;
	}

	// The default instance loads through the schema just bound. Its default is only built before a save, see DispatchDefaultBinds
	{
		NESS_WRITE_LOCK(Loader_MetaStruct);
		SchemaBindPendingDataDefinedTypes();
	}

	LoadDefaultInstance(Struct, ObjectIndex);
}

void FPackageBatchLoader::LoadDefaultInstance(UStruct* Struct, int32 ObjectIndex)
{
	const FStructView* DefaultInstanceView = GetDefaultInstanceView(ObjectIndex);
	if (!DefaultInstanceView)
	{
		return;
	}

	RefreshAndLoad(Struct, *DefaultInstanceView);
}

void FPackageBatchLoader::RestoreObjectOverrides(UObject* Object, int32 ObjectIndex, FOverriddenPropertySet& Overrides)
{
	NESS_ASSERT_READING();
	FStructView StructView = GetStructView(ObjectIndex);

	FRestoreContext Ctx{ FDefaultRuntime::MakeBindContext(), MakeConstArrayView(Batch.LoadStructIds) };

	RestoreStructOverrides(Object->GetClass(), StructView, Overrides, Ctx);
}

FStructView FPackageBatchLoader::GetStructView(int32 ObjectIndex) const
{
	check(ObjectIndex < ObjectMap.Num());
	uint32 Index = ObjectMap[ObjectIndex];

	check(int32(Index) < Objects.Num());
	return Objects[Index];
}

const FStructView* FPackageBatchLoader::GetDefaultInstanceView(int32 ObjectIndex) const
{
	check(ObjectIndex < ObjectMap.Num());
	return DefaultInstanceViews.Find(static_cast<int32>(ObjectMap[ObjectIndex]));
}

} // namespace Ness::UE
