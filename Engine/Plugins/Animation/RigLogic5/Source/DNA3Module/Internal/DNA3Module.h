// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "HAL/LowLevelMemTracker.h"
#include "Modules/ModuleInterface.h"

#include <dna3/Fragment.h>
#include <n2io/Filter.h>
#include <n2io/Image.h>
#include <pma/MemoryResource.h>

#include <atomic>
#include <cstddef>

class IDNA3ImageExtension;

DNA3MODULE_API DECLARE_LOG_CATEGORY_EXTERN(LogDNA3, Log, All);

// The memory tracker's tag of DNA3Module's and RL5Module's memory, Animation/RigLogic5: scoped where an allocation
// starts outside the resources, which scope their own, and on no evaluation path.
LLM_DECLARE_TAG_API(Animation_RigLogic5, DNA3MODULE_API);

// What an allocation of DNA3Module and RL5Module is for. The category follows the block's lifetime.
enum class EDNA3MemoryCategory : uint8
{
	// A DNA3 image's DNA and its resident units.
	Image,
	// What a rig holds while it stands: the library's rig, its compilations, plans and reservations.
	Rig,
	// A rig instance's values.
	Instance,
	// Validations, filters, registries and bindings, given back before the call or task that took them ends.
	Scratch,
	Num
};

// FMemory's allocator behind the library's interface, any thread. Under STATS it counts the bytes allocated from it and
// not yet given back, and their peak, exactly. With the memory tracker compiled, each allocation is tagged
// Animation/RigLogic5 on the thread that makes it, and the tracker gives its bytes back to the tag at its free, on any.
class FDNA3MemoryResource final : public pma::MemoryResource
{
public:
	DNA3MODULE_API FDNA3MemoryResource();
	FDNA3MemoryResource(const FDNA3MemoryResource&) = delete;
	FDNA3MemoryResource& operator=(const FDNA3MemoryResource&) = delete;

	DNA3MODULE_API virtual void* allocate(std::size_t Size, std::size_t Alignment) override;
	DNA3MODULE_API virtual void deallocate(void* Pointer, std::size_t Size, std::size_t Alignment) override;

#if STATS
	struct FCount
	{
		uint64 LiveBytes = 0;
		uint64 PeakBytes = 0;
	};
	// Each value as it stands; an allocation on another thread may land between the two loads.
	DNA3MODULE_API FCount GetCount() const;
	// The peak restarts from the live bytes: the start of a span to be measured. A peak an allocation on another thread
	// raises between the reset's load and its store is lost.
	DNA3MODULE_API void ResetPeak();

private:
	// Atomic, as no one owner holds the count: an image's and a rig's blocks are allocated and given back on the game
	// thread, the residency's task and the release pipe's worker.
	std::atomic<uint64> LiveBytes{0};
	std::atomic<uint64> PeakBytes{0};
#endif
};

// The plugin's resources, one per category, ended by their last holder: the module, a test's own, URL5SharedRigs under
// STATS, and each image and rig made with them, which gives its blocks back where its last reference ends, possibly past
// the module's end. Anything else allocating from them gives its blocks back while one of these holds them.
class FDNA3MemoryResources
{
public:
	DNA3MODULE_API FDNA3MemoryResource* Get(EDNA3MemoryCategory Category);

private:
	FDNA3MemoryResource Resources[static_cast<int32>(EDNA3MemoryCategory::Num)];
};

class FDNA3Module : public IModuleInterface
{
public:
	DNA3MODULE_API FDNA3Module();
	// The two places that name the module: fatal where it is not loaded, and null where it is not.
	DNA3MODULE_API static FDNA3Module& Get();
	DNA3MODULE_API static FDNA3Module* GetIfLoaded();
	DNA3MODULE_API virtual void StartupModule() override;
	// Under STATS, at the engine's exit (an abandon is none), logs an error for each category that has not given back
	// every byte, with the number of other holders.
	DNA3MODULE_API virtual void ShutdownModule() override;
	// False: a hot reload abandons the module, its code left loaded, and destroys this object.
	DNA3MODULE_API virtual bool SupportsDynamicReloading() override;
	// Once per asset load, import, editor dialog or conversion; never per frame. A caller that keeps them copies the reference.
	DNA3MODULE_API const TSharedRef<FDNA3MemoryResources>& GetMemoryResources();
	// The one image extension, not owned: a second registration while one stands is refused. Set and cleared at the
	// extending module's start and end, read by the game thread alone, so held with no lock; a cook's Serialize and the
	// class schema, which run on other threads, read neither. Game thread.
	DNA3MODULE_API void RegisterImageExtension(const IDNA3ImageExtension* Extension);
	// Removes Extension if it is the registered one; any other pointer is ignored. Game thread.
	DNA3MODULE_API void UnregisterImageExtension(const IDNA3ImageExtension* Extension);
	// Null where no extension stands. Game thread.
	DNA3MODULE_API const IDNA3ImageExtension* GetImageExtension() const;
	// The unit types an asset stores inline and a streaming load holds ahead of any fetch: the extension's, else DNA3's
	// Required units. Game thread.
	DNA3MODULE_API const n2io::ImageFilter& GetInlineUnits() const;
	// One Error in the module's life, AssetPath's, at the first cook save of a whole image no extension cooks: the cook
	// stores the source images as they are. Game thread.
	DNA3MODULE_API void LogCookWithoutImageExtension(const FString& AssetPath);
	// UE::DNA3Module::WalkSchemaFingerprint's value. Every package the asset writes names it, the cook key and the class
	// schema hold it, and an asset naming another one restores no compiled unit. Any thread, a cook's Serialize among them,
	// with no lock: written once, by the constructor, and never again; Get hands the module to another thread only once it
	// is Ready, behind it.
	uint64 SchemaFingerprint() const
	{
		return Declarations;
	}

private:
	TSharedRef<FDNA3MemoryResources> MemoryResources = MakeShared<FDNA3MemoryResources>();
	const IDNA3ImageExtension* ImageExtension = nullptr;
	bool bCookWithoutImageExtensionLogged = false;
	const n2io::UnitTypeFilter RequiredUnits;
	const uint64 Declarations;
};

namespace UE::DNA3Module
{
	// The fingerprint of the DNA3 unit declarations this build reads (dna3::fingerprint, scope Declaration): the one place
	// the plugin asks the library for it, a walk of the whole schema hashed a character at a time at each call; the module
	// makes it once, and a caller that cannot reach the module makes it here. One value on every 64-bit target: the walk
	// hashes fixed-width leaves' sizes, alignments and encodings, none of which a platform chooses, so a cook for another
	// platform writes the target's own value. Any thread.
	uint64 WalkSchemaFingerprint();

	// A fingerprint names the schema a package was written under; it refuses only a package of the running file version;
	// an older file version is the version rule's to read. False: Stored, a package's, is not FDNA3Module::SchemaFingerprint and
	// FileVersion, an image's, is dna3::FileVersion::latest: bytes laid under declarations changed at that file version,
	// which a changed declaration's version step forbids. An image of any other file version always passes.
	DNA3MODULE_API bool PassesSchemaFingerprintGate(uint64 Stored, dna3::FileVersion FileVersion);
}
