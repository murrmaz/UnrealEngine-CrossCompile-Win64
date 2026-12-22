// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3Module.h"

#include "AutoRTFM.h"
#include "DNA3ImageExtension.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/UnrealMemory.h"
#include "Logging/LogMacros.h"
#include "Misc/AssertionMacros.h"
#include "Modules/ModuleManager.h"

#include <dna3/Filters.h>
#include <dna3/Introspect.h>

DEFINE_LOG_CATEGORY(LogDNA3);

LLM_DEFINE_TAG(Animation_RigLogic5);

#if !STATS
// With STATS 0 the resource is its vtable pointer alone: no counter, member or store is compiled.
static_assert(sizeof(FDNA3MemoryResource) == sizeof(void*), "a resource without STATS holds no counter");
static_assert(sizeof(FDNA3MemoryResources) == sizeof(FDNA3MemoryResource) * static_cast<int32>(EDNA3MemoryCategory::Num), "the resources without STATS are the resources alone");
#endif

FDNA3MemoryResource::FDNA3MemoryResource()
{
}

void* FDNA3MemoryResource::allocate(std::size_t Size, std::size_t Alignment)
{
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	void* const Pointer = FMemory::Malloc(Size, static_cast<uint32>(Alignment));
#if STATS
	// The counts run in the open: inside an AutoRTFM transaction an atomic read-modify-write in the closed ends the
	// process. A transaction that aborts takes its allocation back, a free waits for its commit, and the count follows
	// each; the peak keeps an aborted allocation's bytes.
	UE_AUTORTFM_OPEN
	{
		const uint64 Live = LiveBytes.fetch_add(Size, std::memory_order_relaxed) + Size;
		uint64 Peak = PeakBytes.load(std::memory_order_relaxed);
		while (Peak < Live && !PeakBytes.compare_exchange_weak(Peak, Live, std::memory_order_relaxed))
		{
		}
	};
	UE_AUTORTFM_ONABORT(this, Size)
	{
		LiveBytes.fetch_sub(Size, std::memory_order_relaxed);
	};
#endif
	return Pointer;
}

void FDNA3MemoryResource::deallocate(void* Pointer, std::size_t Size, std::size_t)
{
	FMemory::Free(Pointer);
#if STATS
	UE_AUTORTFM_ONCOMMIT(this, Size)
	{
		LiveBytes.fetch_sub(Size, std::memory_order_relaxed);
	};
#endif
}

#if STATS
FDNA3MemoryResource::FCount FDNA3MemoryResource::GetCount() const
{
	FCount Count;
	Count.LiveBytes = LiveBytes.load(std::memory_order_relaxed);
	Count.PeakBytes = PeakBytes.load(std::memory_order_relaxed);
	return Count;
}

void FDNA3MemoryResource::ResetPeak()
{
	PeakBytes.store(LiveBytes.load(std::memory_order_relaxed), std::memory_order_relaxed);
}
#endif

FDNA3MemoryResource* FDNA3MemoryResources::Get(EDNA3MemoryCategory Category)
{
	check(Category < EDNA3MemoryCategory::Num);
	return &Resources[static_cast<int32>(Category)];
}

FDNA3Module::FDNA3Module()
	: RequiredUnits(dna3::filters::presets::required())
	, Declarations(UE::DNA3Module::WalkSchemaFingerprint())
{
}

// Looked up in the open: the module manager's lock in the closed, inside an AutoRTFM transaction, ends the process. The
// lookup writes nothing.
FDNA3Module& FDNA3Module::Get()
{
	return *AutoRTFM::Open([] { return &FModuleManager::GetModuleChecked<FDNA3Module>(TEXT("DNA3Module")); });
}

FDNA3Module* FDNA3Module::GetIfLoaded()
{
	return AutoRTFM::Open([] { return FModuleManager::GetModulePtr<FDNA3Module>(TEXT("DNA3Module")); });
}

void FDNA3Module::StartupModule()
{
}

void FDNA3Module::ShutdownModule()
{
#if STATS
	if (!IsEngineExitRequested())
	{
		return;
	}
	const int32 NumOtherHolders = MemoryResources.GetSharedReferenceCount() - 1;
	for (int32 Category = 0; Category < static_cast<int32>(EDNA3MemoryCategory::Num); ++Category)
	{
		const uint64 LiveBytes = MemoryResources->Get(static_cast<EDNA3MemoryCategory>(Category))->GetCount().LiveBytes;
		// UE_LOGF_REF: ensureMsgf and UE_LOGF each hold a function-local static record.
		if (LiveBytes != 0u)
		{
			UE_LOGF_REF(LogDNA3, Error, "DNA3 memory category %d holds %llu bytes at the engine's exit, %d other holder(s) of the resources standing", Category, LiveBytes, NumOtherHolders);
		}
	}
#endif
}

bool FDNA3Module::SupportsDynamicReloading()
{
	return false;
}

const TSharedRef<FDNA3MemoryResources>& FDNA3Module::GetMemoryResources()
{
	return MemoryResources;
}

void FDNA3Module::RegisterImageExtension(const IDNA3ImageExtension* Extension)
{
	check(IsInGameThread());
	if (!ensureAlwaysMsgf(Extension != nullptr && ImageExtension == nullptr, TEXT("an image extension is refused: it is null or one is registered already, and the registered one stays")))
	{
		return;
	}
	ImageExtension = Extension;
}

void FDNA3Module::UnregisterImageExtension(const IDNA3ImageExtension* Extension)
{
	check(IsInGameThread());
	if (ImageExtension == Extension)
	{
		ImageExtension = nullptr;
	}
}

const IDNA3ImageExtension* FDNA3Module::GetImageExtension() const
{
	check(IsInGameThread());
	return ImageExtension;
}

void FDNA3Module::LogCookWithoutImageExtension(const FString& AssetPath)
{
	check(IsInGameThread());
	if (bCookWithoutImageExtensionLogged)
	{
		return;
	}
	bCookWithoutImageExtensionLogged = true;
	UE_LOGF_REF(LogDNA3, Error, "%ls: no image extension is registered: the cook stores every DNA3 asset's source image as it is, with no unit an extension adds", *AssetPath);
}

const n2io::ImageFilter& FDNA3Module::GetInlineUnits() const
{
	check(IsInGameThread());
	return ImageExtension != nullptr ? *ImageExtension->GetInlineUnits() : static_cast<const n2io::ImageFilter&>(RequiredUnits);
}

uint64 UE::DNA3Module::WalkSchemaFingerprint()
{
	return dna3::fingerprint(n2io::walk::FingerprintScope::Declaration);
}

bool UE::DNA3Module::PassesSchemaFingerprintGate(uint64 Stored, dna3::FileVersion FileVersion)
{
	return Stored == FDNA3Module::Get().SchemaFingerprint() || FileVersion != dna3::FileVersion::latest;
}

IMPLEMENT_MODULE(FDNA3Module, DNA3Module)
