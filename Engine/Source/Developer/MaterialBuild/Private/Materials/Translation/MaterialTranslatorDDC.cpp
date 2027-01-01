// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "Materials/Translation/MaterialTranslatorDDC.h"

#if WITH_EDITOR

#include "Async/ManualResetEvent.h"
#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "Containers/Queue.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheRecord.h"
#include "DerivedDataRequestOwner.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "MaterialAsyncCacheTracker.h"
#include "MaterialShaderType.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Misc/Optional.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/BufferArchive.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/ShaderKeyGenerator.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "Templates/TypeHash.h"

// A MIR translation record decoded for the running platform, so a translation consuming it does no decoding on the game thread.
struct FDecodedMIRTranslation
{
	FMaterialCompilationOutput CompilationOutput;
	TMap<FString, FString> ShaderStringParameters;
	FShaderCompilerEnvironment Environment;
};

// Changes whenever a global setting the MIR translation DDC key reads may have changed: a console variable value, or what an
// other-platform lookup resolves to, which is how shader platforms other than the running one read theirs.
struct FMIRTranslationKeySettingsGeneration
{
	static FMIRTranslationKeySettingsGeneration GetCurrent()
	{
		FMIRTranslationKeySettingsGeneration Generation;
		Generation.ConsoleVariables = GetConsoleVariableChangeGeneration();
#if ALLOW_OTHER_PLATFORM_CONFIG
		Generation.OtherPlatformConsoleVariables = ConsoleVariablePlatformMapping::GetOtherPlatformCVarGeneration();
#endif
		return Generation;
	}

	bool operator==(const FMIRTranslationKeySettingsGeneration& Other) const
	{
		return ConsoleVariables == Other.ConsoleVariables && OtherPlatformConsoleVariables == Other.OtherPlatformConsoleVariables;
	}

	uint64 ConsoleVariables = 0;
	uint32 OtherPlatformConsoleVariables = 0;
};

// A MIR translation lookup started by BeginMaterialTranslationAsyncLookup, shared by the materials that began caching the same
// shader map. Destroying it cancels the request, which waits for the callback.
struct FMaterialTranslationAsyncLookup
{
	FMaterialTranslationAsyncLookup(const FIoHash& InKeyHash, const FIoHash& InShaderParametersHash, const FMIRTranslationKeySettingsGeneration& InSettingsGeneration)
		: KeyHash(InKeyHash)
		, ShaderParametersHash(InShaderParametersHash)
		, SettingsGeneration(InSettingsGeneration)
	{
	}

	// Cancelling still runs the request's callback, which completes this lookup: do it while Lock and the callbacks are alive.
	~FMaterialTranslationAsyncLookup()
	{
		RequestOwner.Cancel();
	}
	UE_NONCOPYABLE(FMaterialTranslationAsyncLookup);

	// Runs OnComplete once the lookup completed, right away if it already has.
	void AddOnComplete(TUniqueFunction<void()>&& OnComplete)
	{
		{
			FScopeLock ScopeLock(&Lock);
			if (!bCompleted)
			{
				OnCompleteCallbacks.Add(MoveTemp(OnComplete));
				return;
			}
		}
		OnComplete();
	}

	void Complete()
	{
		TArray<TUniqueFunction<void()>, TInlineAllocator<1>> Callbacks;
		{
			FScopeLock ScopeLock(&Lock);
			bCompleted = true;
			Callbacks = MoveTemp(OnCompleteCallbacks);
		}
		for (TUniqueFunction<void()>& Callback : Callbacks)
		{
			Callback();
		}
	}

	// Whether the lookup completed without a record. Another material beginning the same shader map then looks it up again: one of
	// those sharing this lookup may have translated and stored it since.
	bool IsCompletedMiss()
	{
		FScopeLock ScopeLock(&Lock);
		return bCompleted && !Record.IsSet();
	}

	FIoHash KeyHash;
	// The inputs KeyHash was hashed from besides the shader map id, see FindOrComputeMIRTranslationDDCKeyHash.
	FIoHash ShaderParametersHash;
	FMIRTranslationKeySettingsGeneration SettingsGeneration;

	// Set by the DDC callback on a hit. Read on the game thread only after RequestOwner.Wait, which waits for the callback.
	TOptional<UE::DerivedData::FCacheRecord> Record;
	// Record decoded by the callback for the running platform, unless decoding failed. Same access rules as Record.
	TUniquePtr<FDecodedMIRTranslation> Decoded;
	UE::DerivedData::FRequestOwner RequestOwner{ UE::DerivedData::EPriority::Highest };

private:
	FCriticalSection Lock;
	TArray<TUniqueFunction<void()>, TInlineAllocator<1>> OnCompleteCallbacks;
	bool bCompleted = false;
};


namespace MaterialTranslation
{

static UE::DerivedData::FCacheBucket const GMaterialIRTranslationDDCBucket = UE::DerivedData::FCacheBucket(TEXT("MaterialIRTranslation"));
static UE::DerivedData::FValueId const GMaterialIRCompilationOutputId      = UE::DerivedData::FValueId::FromName("FMaterialIR_CompilationOutput");
static UE::DerivedData::FValueId const GMaterialIRShaderParamsId           = UE::DerivedData::FValueId::FromName("FMaterialIR_ShaderParams");
static UE::DerivedData::FValueId const GMaterialIREnvironmentId            = UE::DerivedData::FValueId::FromName("FMaterialIR_Environment");

static TAutoConsoleVariable<bool> CVarPrefetchTranslationDDC(
	TEXT("r.Material.Translator.PrefetchTranslationDDC"),
	true,
	TEXT("When enabled, bulk recompiles (preview platform switch, quality change) issue every MIR translation DDC lookup up front\n")
	TEXT("as one batched request, instead of blocking on one round trip per material."),
	ECVF_Default);

// Same policy as the legacy translator (HLSLMaterialTranslator.cpp:1200-1208).
bool IsMIRTranslationDDCAllowed(const FMaterial& Material)
{
	static bool const bNoMaterialTranslationDDC = FParse::Param(FCommandLine::Get(), TEXT("nomaterialtranslationddc"));
	return !bNoMaterialTranslationDDC && !Material.IsPreview() && Material.IsPersistent();
}

static FString GetMIRTranslationRequestName(const FMaterial& Material)
{
	const UMaterialInterface* MaterialInterface = Material.GetMaterialInterface();
	return MaterialInterface ? MaterialInterface->GetName() : Material.GetFriendlyName();
}

// The shader map key string plus a MIR-specific suffix. Bumping GMaterialIRTranslationDDCVersion invalidates only
// MIR entries, bumping the legacy MaterialTranslationDDCVersion invalidates both.
static FIoHash ComputeMIRTranslationDDCKeyHash(const FMaterialShaderMapId& ShaderMapId, const FConservativeShaderParameters& ShaderParameters, EShaderPlatform ShaderPlatform)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ComputeMIRTranslationDDCKeyHash);
	TUtf8StringBuilder<2048> MirKeyBuilder;
	MirKeyBuilder << GetMaterialShaderMapKeyString(ShaderMapId, ShaderParameters, ShaderPlatform, false);
	MirKeyBuilder << UTF8TEXTVIEW("_MIR_");
	GMaterialIRTranslationDDCVersion.AppendString(MirKeyBuilder, EGuidFormats::Digits);
	// Translations with the default Substrate translator can produce different results, so they get their own keys. Keys
	// of translations with an installed translator have no suffix.
	if (Private::IsUsingDefaultSubstrateTranslator())
	{
		MirKeyBuilder << UTF8TEXTVIEW("_DefaultSubstrateTranslator");
	}
	return FIoHash::HashBuffer(MakeMemoryView(MirKeyBuilder));
}

// A hash of the shader parameters the MIR translation DDC key is built from, far cheaper than the key itself.
static FIoHash HashShaderParameters(const FConservativeShaderParameters& ShaderParameters)
{
	FCbWriter Writer;
	Writer << static_cast<const FMaterialShaderParametersBase&>(ShaderParameters);
	Writer.BeginArray();
	for (const FName& Tag : ShaderParameters.MaterialShaderTags)
	{
		Writer << Tag;
	}
	Writer.EndArray();
	return Writer.Save().GetRangeHash();
}

// Returns false when the record is missing any of the values BuildMIRTranslationRecord writes.
static bool DecodeMIRTranslationRecord(
	const UE::DerivedData::FCacheRecord& Record,
	const ITargetPlatform* TargetPlatform,
	FMaterialCompilationOutput& OutCompilationOutput,
	TMap<FString, FString>& OutShaderStringParameters,
	FShaderCompilerEnvironment& OutEnvironment)
{
	FSharedBuffer const CompOutputBuf   = Record.GetValue(GMaterialIRCompilationOutputId).GetData().Decompress();
	FSharedBuffer const ShaderParamsBuf = Record.GetValue(GMaterialIRShaderParamsId).GetData().Decompress();
	FSharedBuffer const EnvBuf          = Record.GetValue(GMaterialIREnvironmentId).GetData().Decompress();

	if (CompOutputBuf.IsNull() || ShaderParamsBuf.IsNull() || EnvBuf.IsNull())
	{
		return false;
	}

	// FMaterialCompilationOutput uses memory-image serialization (matches legacy HLSLMaterialTranslator.cpp:15032-15040).
	FShaderMapPointerTable PointerTable;
	FPlatformTypeLayoutParameters LayoutParams;
	LayoutParams.InitializeForPlatform(TargetPlatform);
	FMemoryReaderView CompOutputReader{ TArrayView<uint8 const>{ (uint8 const*)CompOutputBuf.GetData(), (int32)CompOutputBuf.GetSize() } };
	FMemoryImageObject LoadedContent = FMemoryImageResult::LoadFromArchive(CompOutputReader, StaticGetTypeLayoutDesc<FMaterialCompilationOutput>(), &PointerTable, LayoutParams);
	OutCompilationOutput = *(FMaterialCompilationOutput*)LoadedContent.Object;

	FMemoryReaderView ShaderParamsReader{ TArrayView<uint8 const>{ (uint8 const*)ShaderParamsBuf.GetData(), (int32)ShaderParamsBuf.GetSize() } };
	ShaderParamsReader << OutShaderStringParameters;

	FMemoryReaderView EnvReader{ TArrayView<uint8 const>{ (uint8 const*)EnvBuf.GetData(), (int32)EnvBuf.GetSize() } };
	EnvReader << OutEnvironment;

	return true;
}

static UE::DerivedData::FCacheRecord BuildMIRTranslationRecord(
	const UE::DerivedData::FCacheKey& Key,
	FMaterialCompilationOutput& CompilationOutput,
	TMap<FString, FString>& ShaderStringParameters,
	FShaderCompilerEnvironment& Environment)
{
	using namespace UE::DerivedData;

	FCacheRecordBuilder RecordBuilder{ Key };

	// CompilationOutput: memory-image (matches legacy PushResultsToDDC, HLSLMaterialTranslator.cpp:15059-15074).
	FBufferArchive CompOutputArchive;
	{
		FShaderMapPointerTable PointerTable;
		FMemoryImage MemoryImage;
		MemoryImage.PrevPointerTable = &PointerTable;
		MemoryImage.PointerTable = &PointerTable;
		MemoryImage.TargetLayoutParameters.InitializeForArchive(CompOutputArchive);

		FMemoryImageWriter Writer(MemoryImage);
		Writer.WriteRootObject(&CompilationOutput, StaticGetTypeLayoutDesc<FMaterialCompilationOutput>());

		FMemoryImageResult MemoryImageResult;
		MemoryImage.Flatten(MemoryImageResult, true);
		MemoryImageResult.SaveToArchive(CompOutputArchive);
	}
	// AddValue compresses into its own buffer, so the record outlives the archives.
	RecordBuilder.AddValue(GMaterialIRCompilationOutputId, FSharedBuffer::MakeView(CompOutputArchive.GetData(), CompOutputArchive.Num()));

	FBufferArchive ShaderParamsArchive;
	ShaderParamsArchive << ShaderStringParameters;
	RecordBuilder.AddValue(GMaterialIRShaderParamsId, FSharedBuffer::MakeView(ShaderParamsArchive.GetData(), ShaderParamsArchive.Num()));

	FBufferArchive EnvArchive;
	EnvArchive << Environment;
	RecordBuilder.AddValue(GMaterialIREnvironmentId, FSharedBuffer::MakeView(EnvArchive.GetData(), EnvArchive.Num()));

	return RecordBuilder.Build();
}

// Overlaps the MIR translation DDC lookups of a bulk recompile instead of blocking on one round trip per material.
// Alive on the game thread for the duration of CacheWithMaterialTranslationPrefetch.
struct FMaterialTranslationPrefetchBatch
{
	struct FLookup
	{
		UE::DerivedData::FCacheGetRequest Request;
		TArray<int32, TInlineAllocator<1>> Owners;
		UE::FManualResetEvent Completed;

		// Guarded by Lock. Record is only set by a hit.
		TOptional<UE::DerivedData::FCacheRecord> Record;
		bool bTaken = false;
	};

	explicit FMaterialTranslationPrefetchBatch(int32 NumOwners);
	~FMaterialTranslationPrefetchBatch();

	void OnLookupComplete(UE::DerivedData::FCacheGetResponse&& Response);
	void Dispatch();
	void ForEachOwner(TFunctionRef<void(int32 OwnerIndex)> Visitor);

	// Lookups, LookupIndexByKey and the owner count are fixed once dispatched, so DDC callbacks read them without the lock.
	TArray<TUniquePtr<FLookup>> Lookups;
	TMap<FIoHash, int32> LookupIndexByKey;
	TArray<int32> PendingLookupsPerOwner;
	TQueue<int32, EQueueMode::Mpsc> ReadyOwners;
	FCriticalSection Lock;
	UE::DerivedData::FRequestOwner RequestOwner{ UE::DerivedData::EPriority::Highest };
	FMaterialTranslationPrefetchBatch* PreviousActive = nullptr;
	int32 CurrentOwner = INDEX_NONE;
	bool bDispatched = false;
};

// Set on the game thread for the lifetime of a FMaterialTranslationPrefetchBatch.
static FMaterialTranslationPrefetchBatch* GActiveTranslationPrefetch = nullptr;

FMaterialTranslationPrefetchBatch::FMaterialTranslationPrefetchBatch(int32 NumOwners)
{
	PendingLookupsPerOwner.SetNumZeroed(NumOwners);
	PreviousActive = GActiveTranslationPrefetch;
	GActiveTranslationPrefetch = this;
}

FMaterialTranslationPrefetchBatch::~FMaterialTranslationPrefetchBatch()
{
	GActiveTranslationPrefetch = PreviousActive;

	// Waits for in-flight callbacks, which reference this batch.
	RequestOwner.Cancel();
}

void FMaterialTranslationPrefetchBatch::OnLookupComplete(UE::DerivedData::FCacheGetResponse&& Response)
{
	FLookup& Lookup = *Lookups[(int32)Response.UserData];
	{
		FScopeLock ScopeLock(&Lock);
		if (Response.Status == UE::DerivedData::EStatus::Ok)
		{
			Lookup.Record.Emplace(MoveTemp(Response.Record));
		}

		for (const int32 OwnerIndex : Lookup.Owners)
		{
			if (--PendingLookupsPerOwner[OwnerIndex] == 0)
			{
				ReadyOwners.Enqueue(OwnerIndex);
			}
		}
	}
	Lookup.Completed.Notify();
}

void FMaterialTranslationPrefetchBatch::Dispatch()
{
	bDispatched = true;
	CurrentOwner = INDEX_NONE;

	for (int32 OwnerIndex = 0; OwnerIndex < PendingLookupsPerOwner.Num(); ++OwnerIndex)
	{
		if (PendingLookupsPerOwner[OwnerIndex] == 0)
		{
			ReadyOwners.Enqueue(OwnerIndex);
		}
	}

	if (Lookups.IsEmpty())
	{
		return;
	}

	TArray<UE::DerivedData::FCacheGetRequest> Requests;
	Requests.Reserve(Lookups.Num());
	for (const TUniquePtr<FLookup>& Lookup : Lookups)
	{
		Requests.Add(Lookup->Request);
	}

	UE::DerivedData::GetCache().Get(Requests, RequestOwner, [this](UE::DerivedData::FCacheGetResponse&& Response)
	{
		OnLookupComplete(MoveTemp(Response));
	});
}

void FMaterialTranslationPrefetchBatch::ForEachOwner(TFunctionRef<void(int32 OwnerIndex)> Visitor)
{
	const int32 NumOwners = PendingLookupsPerOwner.Num();
	TBitArray<> Visited(false, NumOwners);
	auto VisitOnce = [&Visited, &Visitor](int32 OwnerIndex)
	{
		if (!Visited[OwnerIndex])
		{
			Visited[OwnerIndex] = true;
			Visitor(OwnerIndex);
		}
	};

	int32 NextInOrder = 0;

	// When nothing has completed, progress in index order rather than idling, the visited owner then blocks on its own lookups.
	for (;;)
	{
		int32 ReadyOwner = INDEX_NONE;
		if (ReadyOwners.Dequeue(ReadyOwner))
		{
			VisitOnce(ReadyOwner);
			continue;
		}

		while (NextInOrder < NumOwners && Visited[NextInOrder])
		{
			++NextInOrder;
		}

		if (NextInOrder == NumOwners)
		{
			break;
		}
		VisitOnce(NextInOrder);
	}
}

static bool IsMaterialTranslationPrefetchEnabled()
{
	// Prefetched lookups are waited on with an event, which cannot run the DDC work inline the way FRequestOwner::Wait can.
	return IsInGameThread() && FPlatformProcess::SupportsMultithreading() && CVarPrefetchTranslationDDC.GetValueOnGameThread();
}

void CacheWithMaterialTranslationPrefetch(int32 NumOwners, int32 NumLeadingOwners, TFunctionRef<void(int32 OwnerIndex)> BeginOwner, TFunctionRef<void(int32 OwnerIndex)> FinishOwner)
{
	// Leading owners, or every owner when the prefetch is off, are cached completely one at a time before the rest begin.
	const int32 NumSerialOwners = IsMaterialTranslationPrefetchEnabled() ? FMath::Clamp(NumLeadingOwners, 0, NumOwners) : NumOwners;
	for (int32 OwnerIndex = 0; OwnerIndex < NumSerialOwners; ++OwnerIndex)
	{
		BeginOwner(OwnerIndex);
		FinishOwner(OwnerIndex);
	}

	if (NumSerialOwners == NumOwners)
	{
		return;
	}

	FMaterialTranslationPrefetchBatch Batch(NumOwners - NumSerialOwners);
	for (int32 BatchIndex = 0; BatchIndex < NumOwners - NumSerialOwners; ++BatchIndex)
	{
		Batch.CurrentOwner = BatchIndex;
		BeginOwner(NumSerialOwners + BatchIndex);
	}

	Batch.Dispatch();
	Batch.ForEachOwner([NumSerialOwners, &FinishOwner](int32 BatchIndex)
	{
		FinishOwner(NumSerialOwners + BatchIndex);
	});
}

void QueueMaterialTranslationPrefetch(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId)
{
	FMaterialTranslationPrefetchBatch* const Batch = IsInGameThread() ? GActiveTranslationPrefetch : nullptr;
	if (!Batch || Batch->bDispatched || Batch->CurrentOwner == INDEX_NONE || !ShaderMapId.bUsingNewHLSLGenerator || !IsMIRTranslationDDCAllowed(Material))
	{
		return;
	}

	const FIoHash KeyHash = ComputeMIRTranslationDDCKeyHash(ShaderMapId, FConservativeShaderParameters(&Material), Material.GetShaderPlatform());

	int32& LookupIndex = Batch->LookupIndexByKey.FindOrAdd(KeyHash, INDEX_NONE);
	if (LookupIndex == INDEX_NONE)
	{
		LookupIndex = Batch->Lookups.Num();
		FMaterialTranslationPrefetchBatch::FLookup& NewLookup = *Batch->Lookups.Add_GetRef(MakeUnique<FMaterialTranslationPrefetchBatch::FLookup>());

		NewLookup.Request.Name = GetMIRTranslationRequestName(Material);
		NewLookup.Request.Key = { GMaterialIRTranslationDDCBucket, KeyHash };
		NewLookup.Request.Policy = UE::DerivedData::ECachePolicy::Default;
		NewLookup.Request.UserData = (uint64)LookupIndex;
	}

	FMaterialTranslationPrefetchBatch::FLookup& Lookup = *Batch->Lookups[LookupIndex];
	if (!Lookup.Owners.Contains(Batch->CurrentOwner))
	{
		Lookup.Owners.Add(Batch->CurrentOwner);
		++Batch->PendingLookupsPerOwner[Batch->CurrentOwner];
	}
}

// The lookups by shader map: resources with the same id and platform are the same shader map (see FMaterialShaderMap::FindId),
// so they share one key hash and one request while a material holds it. A completed miss is looked up again. Game thread only.
struct FSharedTranslationLookups
{
	using FKey = TTuple<FMaterialShaderMapId, EShaderPlatform>;

	// GetTypeHash(FMaterialShaderMapId) only hashes part of the base material id, so the permutations and instances of one base
	// material would all collide and compare their full ids.
	struct FKeyFuncs : TDefaultMapKeyFuncs<FKey, TWeakPtr<FMaterialTranslationAsyncLookup>, false>
	{
		static uint32 GetKeyHash(const FKey& Key)
		{
			const FMaterialShaderMapId& ShaderMapId = Key.Get<0>();
			uint32 Hash = HashCombineFast(GetTypeHash(ShaderMapId.BaseMaterialId), GetTypeHash(static_cast<int32>(Key.Get<1>())));
			Hash = HashCombineFast(Hash, GetTypeHash(static_cast<int32>(ShaderMapId.QualityLevel)));
			Hash = HashCombineFast(Hash, GetTypeHash(static_cast<int32>(ShaderMapId.FeatureLevel)));
			Hash = HashCombineFast(Hash, GetTypeHash(static_cast<int32>(ShaderMapId.Usage)));
			Hash = HashCombineFast(Hash, GetTypeHash(ShaderMapId.BasePropertyOverridesHash));
			for (const FStaticSwitchParameter& Parameter : ShaderMapId.GetStaticSwitchParameters())
			{
				Hash = HashCombineFast(Hash, GetTypeHash(Parameter.ParameterInfo.Name));
				Hash = HashCombineFast(Hash, GetTypeHash(Parameter.Value));
			}
			for (const FStaticComponentMaskParameter& Parameter : ShaderMapId.GetStaticComponentMaskParameters())
			{
				Hash = HashCombineFast(Hash, GetTypeHash(Parameter.ParameterInfo.Name));
				Hash = HashCombineFast(Hash, GetTypeHash((Parameter.R ? 1u : 0u) | (Parameter.G ? 2u : 0u) | (Parameter.B ? 4u : 0u) | (Parameter.A ? 8u : 0u)));
			}
			for (const FStaticTerrainLayerWeightParameter& Parameter : ShaderMapId.GetTerrainLayerWeightParameters())
			{
				Hash = HashCombineFast(Hash, GetTypeHash(Parameter.LayerName));
				Hash = HashCombineFast(Hash, GetTypeHash(Parameter.WeightmapIndex));
			}
			return Hash;
		}
	};

	TMap<FKey, TWeakPtr<FMaterialTranslationAsyncLookup>, FDefaultSetAllocator, FKeyFuncs> Lookups;
	int32 NextPruneNum = 64;

	TSharedPtr<FMaterialTranslationAsyncLookup> Find(const FKey& Key) const
	{
		const TWeakPtr<FMaterialTranslationAsyncLookup>* Found = Lookups.Find(Key);
		return Found ? Found->Pin() : nullptr;
	}

	void Add(const FKey& Key, const TSharedPtr<FMaterialTranslationAsyncLookup>& Lookup)
	{
		// Lookups are destroyed by their materials, not here; drop the expired entries before the map grows.
		if (Lookups.Num() >= NextPruneNum)
		{
			for (decltype(Lookups)::TIterator It = Lookups.CreateIterator(); It; ++It)
			{
				if (!It->Value.IsValid())
				{
					It.RemoveCurrent();
				}
			}
			NextPruneNum = FMath::Max(64, 2 * Lookups.Num());
		}
		Lookups.Add(Key, Lookup);
	}
};

static FSharedTranslationLookups& GetSharedTranslationLookups()
{
	static FSharedTranslationLookups SharedLookups;
	return SharedLookups;
}

TSharedPtr<FMaterialTranslationAsyncLookup> BeginMaterialTranslationAsyncLookup(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId, TUniqueFunction<void()>&& OnComplete)
{
	using namespace UE::DerivedData;

	check(IsInGameThread());
	if (!ShaderMapId.bUsingNewHLSLGenerator || !IsMIRTranslationDDCAllowed(Material) || !FPlatformProcess::SupportsMultithreading())
	{
		return nullptr;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(BeginMaterialTranslationAsyncLookup);

	FSharedTranslationLookups& SharedLookups = GetSharedTranslationLookups();
	FSharedTranslationLookups::FKey SharedKey(ShaderMapId, Material.GetShaderPlatform());
	TSharedPtr<FMaterialTranslationAsyncLookup> SharedLookup = SharedLookups.Find(SharedKey);
	if (SharedLookup && !SharedLookup->IsCompletedMiss())
	{
		SharedLookup->AddOnComplete(MoveTemp(OnComplete));
		return SharedLookup;
	}

	// Read before hashing: a setting that changes while the key is built makes the key stale, and its reuse must then fail.
	const FMIRTranslationKeySettingsGeneration SettingsGeneration = FMIRTranslationKeySettingsGeneration::GetCurrent();
	const FConservativeShaderParameters ShaderParameters(&Material);
	const FIoHash KeyHash = ComputeMIRTranslationDDCKeyHash(ShaderMapId, ShaderParameters, Material.GetShaderPlatform());
	TSharedPtr<FMaterialTranslationAsyncLookup> LookupPtr = MakeShared<FMaterialTranslationAsyncLookup>(KeyHash, HashShaderParameters(ShaderParameters),
		SettingsGeneration);
	FMaterialTranslationAsyncLookup& Lookup = *LookupPtr;
	Lookup.AddOnComplete(MoveTemp(OnComplete));
	SharedLookups.Add(SharedKey, LookupPtr);

	FCacheGetRequest Request;
	Request.Name = GetMIRTranslationRequestName(Material);
	Request.Key = { GMaterialIRTranslationDDCBucket, KeyHash };
	Request.Policy = ECachePolicy::Default;

	// The lookup outlives the callback: destroying it cancels the request, which waits for the callback.
	GetCache().Get({ Request }, Lookup.RequestOwner, [&Lookup](FCacheGetResponse&& Response)
	{
		if (Response.Status == EStatus::Ok)
		{
			// Decoded here, off the game thread, for the running platform translations on load are for. The record is kept for the
			// rare consumer that translates for another target platform.
			TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_DecodeAsync);
			TUniquePtr<FDecodedMIRTranslation> Decoded = MakeUnique<FDecodedMIRTranslation>();
			if (DecodeMIRTranslationRecord(Response.Record, nullptr, Decoded->CompilationOutput, Decoded->ShaderStringParameters, Decoded->Environment))
			{
				Lookup.Decoded = MoveTemp(Decoded);
			}
			Lookup.Record.Emplace(MoveTemp(Response.Record));
		}
		Lookup.Complete();
	});
	return LookupPtr;
}

bool IsMaterialTranslationAsyncLookupComplete(const FMaterialTranslationAsyncLookup& Lookup)
{
	return Lookup.RequestOwner.Poll();
}


// Takes the asynchronous lookup of Material when it was for KeyHash, waiting for it to complete. OutDecoded is its record decoded for
// the running platform, when the lookup decoded it.
static bool TakeAsyncTranslationLookup(const FMaterial& Material, const FIoHash& KeyHash, TOptional<UE::DerivedData::FCacheRecord>& OutRecord,
	TUniquePtr<FDecodedMIRTranslation>& OutDecoded)
{
	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	const FMaterialTranslationAsyncLookup* Found = Tracker.FindTranslationLookup(Material);
	if (!Found || Found->KeyHash != KeyHash)
	{
		return false;
	}

	TSharedPtr<FMaterialTranslationAsyncLookup> Lookup = Tracker.TakeTranslationLookup(Material);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_WaitAsync);
		Lookup->RequestOwner.Wait();
	}

	// Copied, not moved, while another resource shares the lookup: it can still translate, e.g. after its attempt is rejected.
	OutRecord = Lookup->Record;
	if (Lookup->Decoded)
	{
		OutDecoded = Lookup.IsUnique() ? MoveTemp(Lookup->Decoded) : MakeUnique<FDecodedMIRTranslation>(*Lookup->Decoded);
	}
	return true;
}

enum class EPrefetchedTranslationLookup : uint8
{
	NotPrefetched,
	Hit,
	Miss,
};

// Takes the active batch's lookup for KeyHash, waiting for it to complete.
static EPrefetchedTranslationLookup TakePrefetchedTranslationLookup(const FIoHash& KeyHash, TOptional<UE::DerivedData::FCacheRecord>& OutRecord)
{
	FMaterialTranslationPrefetchBatch* const Batch = IsInGameThread() ? GActiveTranslationPrefetch : nullptr;
	const int32* LookupIndex = (Batch && Batch->bDispatched) ? Batch->LookupIndexByKey.Find(KeyHash) : nullptr;
	if (!LookupIndex)
	{
		return EPrefetchedTranslationLookup::NotPrefetched;
	}

	FMaterialTranslationPrefetchBatch::FLookup& Lookup = *Batch->Lookups[*LookupIndex];
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_WaitPrefetch);
		Lookup.Completed.Wait();
	}

	FScopeLock ScopeLock(&Batch->Lock);

	// Shader maps are registered by id, so a second resource with the same key is normally served by FindId before translating.
	if (Lookup.bTaken)
	{
		return EPrefetchedTranslationLookup::NotPrefetched;
	}
	Lookup.bTaken = true;

	if (!Lookup.Record.IsSet())
	{
		return EPrefetchedTranslationLookup::Miss;
	}

	OutRecord = MoveTemp(Lookup.Record);
	Lookup.Record.Reset();
	return EPrefetchedTranslationLookup::Hit;
}

FIoHash FindOrComputeMIRTranslationDDCKeyHash(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FindOrComputeMIRTranslationDDCKeyHash);

	// The key is built from ShaderMapId, Material's shader parameters and global settings, which are console variables, read directly
	// or through other-platform config. The key the lookup of Material hashed is reused while all three are unchanged, even if the lookup
	// is shared from another material. The lookup was begun for ShaderMapId if it is the one shared for it.
	const FConservativeShaderParameters ShaderParameters(&Material);
	if (const FMaterialTranslationAsyncLookup* Lookup = FMaterialAsyncCacheTracker::Get().FindTranslationLookup(Material))
	{
		if (Lookup->SettingsGeneration == FMIRTranslationKeySettingsGeneration::GetCurrent()
			&& GetSharedTranslationLookups().Find(FSharedTranslationLookups::FKey(ShaderMapId, Material.GetShaderPlatform())).Get() == Lookup
			&& Lookup->ShaderParametersHash == HashShaderParameters(ShaderParameters))
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(ReuseMIRTranslationDDCKeyHash);
			return Lookup->KeyHash;
		}
	}

	// Otherwise rebuilt. A lookup for a different key is then not taken, and GetMIRTranslationFromDDC falls back to a blocking request.
	return ComputeMIRTranslationDDCKeyHash(ShaderMapId, ShaderParameters, Material.GetShaderPlatform());
}

bool GetMIRTranslationFromDDC(
	const FIoHash& KeyHash,
	const FMaterial& Material,
	const ITargetPlatform* TargetPlatform,
	FMaterialCompilationOutput& OutCompilationOutput,
	TMap<FString, FString>& OutShaderStringParameters,
	FShaderCompilerEnvironment& OutEnvironment,
	bool& bOutPrefetched,
	double& OutDeserializeSeconds)
{
	using namespace UE::DerivedData;

	OutDeserializeSeconds = 0.0;

	TOptional<FCacheRecord> Record;
	TUniquePtr<FDecodedMIRTranslation> Decoded;
	bOutPrefetched = TakeAsyncTranslationLookup(Material, KeyHash, Record, Decoded)
		|| TakePrefetchedTranslationLookup(KeyHash, Record) != EPrefetchedTranslationLookup::NotPrefetched;
	if (Decoded && !TargetPlatform)
	{
		// The lookup already decoded the record.
		TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_TakeDecoded);
		const double TakeStart = FPlatformTime::Seconds();
		OutCompilationOutput = MoveTemp(Decoded->CompilationOutput);
		OutShaderStringParameters = MoveTemp(Decoded->ShaderStringParameters);
		OutEnvironment = MoveTemp(Decoded->Environment);
		OutDeserializeSeconds = FPlatformTime::Seconds() - TakeStart;
		return true;
	}
	if (!bOutPrefetched)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_Get);
		FRequestOwner RequestOwner{ EPriority::Highest };
		FCacheGetRequest Request;
		Request.Name = GetMIRTranslationRequestName(Material);
		Request.Key = { GMaterialIRTranslationDDCBucket, KeyHash };
		Request.Policy = ECachePolicy::Default;

		GetCache().Get(
			{ Request },
			RequestOwner,
			[&Record](FCacheGetResponse&& Response)
			{
				if (Response.Status == EStatus::Ok)
				{
					Record.Emplace(MoveTemp(Response.Record));
				}
			});

		TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_WaitGet);
		RequestOwner.Wait();
	}

	if (!Record.IsSet())
	{
		return false;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(MIRTranslationDDC_Decode);
	const double DeserializeStart = FPlatformTime::Seconds();
	const bool bDecoded = DecodeMIRTranslationRecord(Record.GetValue(), TargetPlatform, OutCompilationOutput, OutShaderStringParameters, OutEnvironment);
	OutDeserializeSeconds = FPlatformTime::Seconds() - DeserializeStart;
	return bDecoded;
}

void PutMIRTranslationToDDC(
	const FIoHash& KeyHash,
	const FMaterial& Material,
	FMaterialCompilationOutput& CompilationOutput,
	TMap<FString, FString>& ShaderStringParameters,
	FShaderCompilerEnvironment& Environment)
{
	using namespace UE::DerivedData;

	// Rejection is sticky for the active attempt: skipping this write also makes MaterialTranslation::TranslateMaterial fail after returning.
	if (!Material.ValidateCacheAttempt())
	{
		return;
	}

	FRequestOwner PushOwner{ EPriority::Normal };
	FCachePutRequest PutRequest{
		UE::FSharedString(GetMIRTranslationRequestName(Material)),
		BuildMIRTranslationRecord(FCacheKey{ GMaterialIRTranslationDDCBucket, KeyHash }, CompilationOutput, ShaderStringParameters, Environment),
		ECachePolicy::Default };
	GetCache().Put({ PutRequest }, PushOwner);
	PushOwner.KeepAlive();
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
