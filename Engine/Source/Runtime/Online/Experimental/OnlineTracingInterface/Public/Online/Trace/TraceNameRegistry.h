// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/TraceNameCacheWord.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"

#include <atomic>

namespace UE::Online::Trace
{

/** The kinds of text the registry holds, each in a partition of its own, with its own caps. */
enum class ETraceNamePartition : uint8
{
	SpanName,
	EventName,
	AttributeKey,
	ErrorCode,
	ScopeName,
	/** How many partitions there are; not a partition. */
	Count,
};

inline constexpr int32 NumTraceNamePartitions = static_cast<int32>(ETraceNamePartition::Count);

class FTraceNameRegistry;
class FTraceNameRegistryHolder;
class FTraceNameCache;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define them. */
struct FTraceNameIdTestAccess;
struct FTraceNameRegistryTestAccess;
#endif

/** A name's id, typed by partition so one partition's id does not compile where another's belongs; 0 is no id. */
template <ETraceNamePartition InPartition>
class TTraceNameId
{
public:
	static constexpr ETraceNamePartition Partition = InPartition;

	/** No id. */
	constexpr TTraceNameId() = default;

	uint16 GetValue() const
	{
		return Value;
	}

	bool IsValid() const
	{
		return Value != 0;
	}

	bool operator==(const TTraceNameId& Other) const = default;

private:
	friend FTraceNameRegistry;
	friend FTraceNameCache;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTraceNameIdTestAccess;
#endif

	explicit constexpr TTraceNameId(const uint16 InValue)
		: Value(InValue)
	{
	}

	uint16 Value = 0;
};

using FSpanNameId = TTraceNameId<ETraceNamePartition::SpanName>;
using FEventNameId = TTraceNameId<ETraceNamePartition::EventName>;
using FAttributeKeyId = TTraceNameId<ETraceNamePartition::AttributeKey>;
using FErrorCodeId = TTraceNameId<ETraceNamePartition::ErrorCode>;
using FScopeNameId = TTraceNameId<ETraceNamePartition::ScopeName>;

/** How much one partition holds: its entries, and the bytes of their text. */
struct FTraceNamePartitionCaps
{
	int32 MaxEntries = 0;
	int32 MaxBytes = 0;
};

/** One field per partition, fixed when the registry is made. */
struct FTraceNameRegistryConfig
{
	FTraceNamePartitionCaps SpanNames = { 1024, 32 * 1024 };
	FTraceNamePartitionCaps EventNames = { 512, 12 * 1024 };
	FTraceNamePartitionCaps AttributeKeys = { 1024, 32 * 1024 };
	FTraceNamePartitionCaps ErrorCodes = { 512, 12 * 1024 };
	FTraceNamePartitionCaps ScopeNames = { 256, 4 * 1024 };
};

static_assert(sizeof(FTraceNameRegistryConfig) == sizeof(FTraceNamePartitionCaps) * NumTraceNamePartitions, "Every partition needs caps of its own.");

/**
 * The names and keys spans are recorded with, copied once into storage allocated when the registry is made, which
 * never grows. Lookups take no lock and may run on any thread while names are added. Names compare exactly.
 */
class FTraceNameRegistry
{
public:
	/** The name a span is recorded under when its own cannot be registered. */
	static constexpr FAnsiStringView UnregisteredSpanName = ANSITEXTVIEW("unregistered");

	/** The id of UnregisteredSpanName, which every span name partition holds in addition to its cap. */
	static constexpr FSpanNameId UnregisteredSpanNameId = FSpanNameId(1);

	static constexpr int32 MaxNameLength = 1024;

	/** With the span name partition's reserved entry, ids reach 65535; 0 is no id. */
	static constexpr int32 MaxPartitionEntries = 65534;

	static constexpr int32 MaxPartitionBytes = 16 * 1024 * 1024;

	/** Allocates every partition's storage at once; each cap is clamped to 1 and the maximum above. */
	ONLINETRACINGINTERFACE_API explicit FTraceNameRegistry(const FTraceNameRegistryConfig& Config = FTraceNameRegistryConfig());
	ONLINETRACINGINTERFACE_API ~FTraceNameRegistry();

	FTraceNameRegistry(const FTraceNameRegistry&) = delete;
	FTraceNameRegistry& operator=(const FTraceNameRegistry&) = delete;

	/** Made by Configure, or else with the default caps on first use; never freed. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API static FTraceNameRegistry& Get();

	/** Once, before a provider is installed. Once Get or an earlier Configure has made it: false, with one Warning. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API static bool Configure(const FTraceNameRegistryConfig& Config);

	/** Whether Get or Configure has made it, without making it. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API static bool IsMade();

	/** UnregisteredSpanNameId, counting both the refused name and the span, when the name cannot be registered. */
	ONLINETRACINGINTERFACE_API FSpanNameId RegisterSpanName(FAnsiStringView Name);

	/** No id, counted, when it cannot be registered. */
	ONLINETRACINGINTERFACE_API FEventNameId RegisterEventName(FAnsiStringView Name);

	/** No id, counted, when it cannot be registered. */
	ONLINETRACINGINTERFACE_API FErrorCodeId RegisterErrorCode(FAnsiStringView Code);

	/** No id, counted, when it cannot be registered. */
	ONLINETRACINGINTERFACE_API FScopeNameId RegisterScopeName(FAnsiStringView Name);

	/**
	 * No id, counted, when the name is error.type in any case, the partition is full, or the name is registered with
	 * another type, privacy class, shape or byte cap: the first registration wins, and a conflict warns once per name.
	 */
	ONLINETRACINGINTERFACE_API FAttributeKeyId RegisterAttributeKey(const FAttributeKey& Key);

	/** The id Name is registered under in Partition, or no id. Takes no lock. */
	template <ETraceNamePartition Partition>
	TTraceNameId<Partition> Find(const FAnsiStringView Name) const
	{
		return TTraceNameId<Partition>(FindValue(Partition, Name));
	}

	/** Valid until the registry starts a new epoch. Empty for no id; empty and counted past the entries. No lock. */
	template <ETraceNamePartition Partition>
	FAnsiStringView Resolve(const TTraceNameId<Partition> Id) const
	{
		return ResolveValue(Partition, Id.GetValue());
	}

	/** False for no id; false and counted past the entries. Takes no lock. */
	ONLINETRACINGINTERFACE_API bool ResolveAttributeKey(FAttributeKeyId Id, EAttributeType& OutType, EAttributeSensitivity& OutSensitivity) const;

	/** What a key's name was first registered with. */
	struct FAttributeKeyInfo
	{
		EAttributeType Type = EAttributeType::Bool;
		EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
		EAttributeShape Shape = EAttributeShape::Scalar;
		uint16 MaxBytes = 0;
	};

	/** As above, with the key's shape and byte cap too. Takes no lock. */
	ONLINETRACINGINTERFACE_API bool ResolveAttributeKey(FAttributeKeyId Id, FAttributeKeyInfo& OutInfo) const;

	/** Names registered in Partition, not counting UnregisteredSpanName. */
	ONLINETRACINGINTERFACE_API int32 GetNumEntries(ETraceNamePartition Partition) const;

	/** The most names Partition holds, not counting UnregisteredSpanName. */
	ONLINETRACINGINTERFACE_API int32 GetMaxEntries(ETraceNamePartition Partition) const;

	/** The text bytes Partition's names use, not counting UnregisteredSpanName. */
	ONLINETRACINGINTERFACE_API int32 GetNumBytes(ETraceNamePartition Partition) const;

	/** The most text bytes Partition holds, not counting UnregisteredSpanName. */
	ONLINETRACINGINTERFACE_API int32 GetMaxBytes(ETraceNamePartition Partition) const;

	/** Refused names, and writes through a cache holding a refusal; for span names, the refused registrations only. */
	ONLINETRACINGINTERFACE_API uint64 GetNumDropped(ETraceNamePartition Partition) const;

	/** Span names refused, by registration or cache hit; a span really named "unregistered" is not counted. */
	ONLINETRACINGINTERFACE_API uint64 GetNumUnregisteredSpans() const;

	/** Ids refused by Resolve and ResolveAttributeKey because no entry holds them. */
	ONLINETRACINGINTERFACE_API uint64 GetNumRefusedIds() const;

	/**
	 * Keys refused because their name is registered with another type, privacy class, shape or byte cap, and writes
	 * through an FTraceNameCache that holds such a refusal.
	 */
	ONLINETRACINGINTERFACE_API uint64 GetNumKeyConflicts() const;

	/** Unique across registries and epochs; never zero. A provider change leaves it alone. */
	ONLINETRACINGINTERFACE_API uint32 GetEpoch() const;

#if UE_ONLINE_TRACING_TEST_SEAMS
	/**
	 * Empties every partition and count without freeing; older ids are refused or name other text. Only while no other
	 * thread uses the registry and, on the process-wide one, no provider is installed.
	 */
	ONLINETRACINGINTERFACE_API void StartNewEpoch();

	/**
	 * Runs once, on the registering thread, between Register's first search and its room check, then clears itself: it
	 * stands in for another thread registering in that window.
	 */
	using FAfterMissHookForTest = void (*)(FTraceNameRegistry& Registry, ETraceNamePartition Partition, FAnsiStringView Name);
	std::atomic<FAfterMissHookForTest> AfterMissHookForTest = nullptr;
#endif


	/** Allocated once, when made. */
	ONLINETRACINGINTERFACE_API SIZE_T GetAllocatedBytes() const;

	/** What a registry made with Config allocates, without making one. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API static SIZE_T GetAllocatedBytes(const FTraceNameRegistryConfig& Config);

private:
	friend FTraceNameRegistryHolder;
	/** Exported, as the cache's inline code calls them from other modules. */
	friend FTraceNameCache;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTraceNameRegistryTestAccess;
#endif

	/** Counts a span recorded under UnregisteredSpanName. */
	ONLINETRACINGINTERFACE_API void CountUnregisteredSpan();

	/** Counts a write dropped because the id it came with, from a cache, is one Partition refused. */
	ONLINETRACINGINTERFACE_API void CountDropped(ETraceNamePartition Partition);

	/** Counts a write dropped because its key id, from a cache, was refused for a conflicting declaration. */
	ONLINETRACINGINTERFACE_API void CountKeyConflict();

	struct FEntry;
	struct FPartition;
	struct FPartitionLayout;

	/** Selects the constructor that logs nothing, for the holder, which logs the clamped caps once its lock is released. */
	struct FUnloggedTag
	{
	};

	FTraceNameRegistry(const FTraceNameRegistryConfig& Config, FUnloggedTag);

	/** Fills one layout per partition; the bytes of the one allocation, before rounding. */
	static SIZE_T GetLayouts(const FTraceNameRegistryConfig& Config, FPartitionLayout* OutLayouts);

	/** Holds the registry Get returns. */
	static FTraceNameRegistryHolder& GetProcessHolder();

	FPartition& GetPartition(ETraceNamePartition PartitionKind);
	const FPartition& GetPartition(ETraceNamePartition PartitionKind) const;

	/** The entry Id names in Partition; null for no id, and null and counted for an id beyond its entries. */
	const FEntry* FindEntry(const FPartition& Partition, uint16 Id) const;

	/** Type, Sensitivity, Shape and MaxBytes are kept only in the attribute key partition; others take the defaults. */
	uint16 Register(ETraceNamePartition PartitionKind, FAnsiStringView Name, EAttributeType Type = EAttributeType::Bool, EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified,
		EAttributeShape Shape = EAttributeShape::Scalar, uint16 MaxBytes = 0);
	ONLINETRACINGINTERFACE_API uint16 FindValue(ETraceNamePartition PartitionKind, FAnsiStringView Name) const;
	ONLINETRACINGINTERFACE_API FAnsiStringView ResolveValue(ETraceNamePartition PartitionKind, uint16 Value) const;

	/** At the start of the single allocation every partition is carved from. */
	FPartition* Partitions = nullptr;
	bool bProcessWide = false;
	/** Guards adding names and nothing else: a leaf lock, under which nothing is called out. */
	UE::FMutex InsertMutex;
	std::atomic<uint32> Epoch = 0;
	std::atomic<uint64> NumUnregisteredSpans = 0;
	mutable std::atomic<uint64> NumRefusedIds = 0;
	std::atomic<uint64> NumKeyConflicts = 0;
	SIZE_T AllocatedBytes = 0;
};

/** Makes one registry, once, with Configure's caps or the defaults on first Get. Safe on any thread. */
class FTraceNameRegistryHolder
{
public:
	FTraceNameRegistryHolder() = default;

	/** The process-wide holder is never destroyed. */
	ONLINETRACINGINTERFACE_API ~FTraceNameRegistryHolder();

	FTraceNameRegistryHolder(const FTraceNameRegistryHolder&) = delete;
	FTraceNameRegistryHolder& operator=(const FTraceNameRegistryHolder&) = delete;

	/** Once the registry is made: false, with one Warning. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API bool Configure(const FTraceNameRegistryConfig& Config);

	/** The registry, made with the default caps if nothing made it yet. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API FTraceNameRegistry& Get();

	bool IsMade() const
	{
		return Registry.load(std::memory_order_acquire) != nullptr;
	}

private:
	friend FTraceNameRegistry;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTraceNameRegistryTestAccess;
#endif

	enum class EScope : uint8
	{
		Local,
		/** Holds the registry FTraceNameRegistry::Get returns. */
		ProcessWide,
	};

	explicit FTraceNameRegistryHolder(const EScope InScope)
		: bProcessWide(InScope == EScope::ProcessWide)
	{
	}

	/** With Mutex held; logs nothing, so a log handler that calls Get never waits on Mutex. */
	FTraceNameRegistry& Make(const FTraceNameRegistryConfig& Config);

	std::atomic<FTraceNameRegistry*> Registry = nullptr;
	/** Guards making the registry. */
	UE::FMutex Mutex;
	/** Whether this holds the registry FTraceNameRegistry::Get returns. */
	bool bProcessWide = false;
	/** Whether Configure made the registry, rather than Get. */
	bool bConfigured = false;
};

/**
 * One call site's cached id for one literal name or key, tagged with the registry's epoch and the partition. A cache
 * used for two names returns the first one's id; one used for another partition looks the name up again.
 */
class FTraceNameCache
{
public:
	constexpr FTraceNameCache() = default;

	FTraceNameCache(const FTraceNameCache&) = delete;
	FTraceNameCache& operator=(const FTraceNameCache&) = delete;

	/** UnregisteredSpanNameId, counted per span, when the name cannot be registered. */
	FSpanNameId GetSpanName(FTraceNameRegistry& Registry, const FAnsiStringView Name)
	{
		return Get<ETraceNamePartition::SpanName>(Word, &NumMisses, Registry, [&Registry, Name](ERefusal& OutRefusal)
		{
			const FSpanNameId Id = Registry.RegisterSpanName(Name);
			// A span really named "unregistered" was not refused.
			if (Id == FTraceNameRegistry::UnregisteredSpanNameId && !Name.Equals(FTraceNameRegistry::UnregisteredSpanName, ESearchCase::CaseSensitive))
			{
				OutRefusal = ERefusal::UnregisteredSpan;
			}
			return Id;
		});
	}

	/** No id, counted per write, when the name cannot be registered. */
	FEventNameId GetEventName(FTraceNameRegistry& Registry, const FAnsiStringView Name)
	{
		return Get<ETraceNamePartition::EventName>(Word, &NumMisses, Registry, [&Registry, Name](ERefusal& OutRefusal)
		{
			const FEventNameId Id = Registry.RegisterEventName(Name);
			if (!Id.IsValid())
			{
				OutRefusal = ERefusal::Dropped;
			}
			return Id;
		});
	}

	/**
	 * No id, counted per write, when the partition refuses the name or it is registered with another type, privacy
	 * class, shape or byte cap.
	 */
	FAttributeKeyId GetAttributeKey(FTraceNameRegistry& Registry, const FAttributeKey& Key)
	{
		return Get<ETraceNamePartition::AttributeKey>(Word, &NumMisses, Registry, [&Registry, &Key](ERefusal& OutRefusal)
		{
			return RegisterKey(Registry, Key, OutRefusal);
		});
	}

	/**
	 * Cached in the key itself, so call sites keep none; each module's copy of a key caches its own. Refusals count as
	 * in GetAttributeKey; misses are not counted.
	 */
	static FAttributeKeyId GetDeclaredKey(FTraceNameRegistry& Registry, const FAttributeKey& Key)
	{
		return Get<ETraceNamePartition::AttributeKey>(Key.CacheWord, nullptr, Registry, [&Registry, &Key](ERefusal& OutRefusal)
		{
			return RegisterKey(Registry, Key, OutRefusal);
		});
	}

	/** Cached in the scope itself; no id, counted per lookup, when refused. Misses are not counted. */
	static FScopeNameId GetScopeName(FTraceNameRegistry& Registry, const FTraceScope& Scope)
	{
		return Get<ETraceNamePartition::ScopeName>(Scope.NameCacheWord, nullptr, Registry, [&Registry, &Scope](ERefusal& OutRefusal)
		{
			const FScopeNameId Id = Registry.RegisterScopeName(Scope.GetName());
			if (!Id.IsValid())
			{
				OutRefusal = ERefusal::Dropped;
			}
			return Id;
		});
	}

	uint32 GetNumMisses() const
	{
		return NumMisses.load(std::memory_order_relaxed);
	}

private:
	/** Why the cached id was refused, so each write through it is counted as its registration was. */
	enum class ERefusal : uint8
	{
		None,
		Dropped,
		KeyConflict,
		UnregisteredSpan,
	};

	/** With why it was refused when it gets no id. */
	static FAttributeKeyId RegisterKey(FTraceNameRegistry& Registry, const FAttributeKey& Key, ERefusal& OutRefusal)
	{
		const FAttributeKeyId Id = Registry.RegisterAttributeKey(Key);
		if (!Id.IsValid())
		{
			// The name is held only when another declaration registered it first.
			OutRefusal = Registry.Find<ETraceNamePartition::AttributeKey>(Key.GetName()).IsValid() ? ERefusal::KeyConflict : ERefusal::Dropped;
		}
		return Id;
	}

	/**
	 * Word's id while the registry's epoch and the partition are the ones it was cached for, else Register's. Release
	 * store and acquire load, so a thread that reads a cached id sees that id's entry.
	 */
	template <ETraceNamePartition Partition, typename RegisterType>
	static TTraceNameId<Partition> Get(const FTraceNameCacheWord& Word, std::atomic<uint32>* const NumMisses, FTraceNameRegistry& Registry, RegisterType&& Register)
	{
		std::atomic<uint64>& Cached = Word.Packed;
		const uint64 Epoch = Registry.GetEpoch();
		const uint64 Tag = (Epoch << 8) | static_cast<uint8>(Partition);
		const uint64 Packed = Cached.load(std::memory_order_acquire);
		if ((Packed >> 24) == Tag)
		{
			const ERefusal Refusal = static_cast<ERefusal>(static_cast<uint8>(Packed >> 16));
			if (Refusal != ERefusal::None)
			{
				CountRefusal(Registry, Partition, Refusal);
			}
			return TTraceNameId<Partition>(static_cast<uint16>(Packed));
		}
		if (NumMisses)
		{
			NumMisses->fetch_add(1, std::memory_order_relaxed);
		}
		ERefusal Refusal = ERefusal::None;
		const TTraceNameId<Partition> Id = Register(Refusal);
		Cached.store((Tag << 24) | (static_cast<uint64>(Refusal) << 16) | Id.GetValue(), std::memory_order_release);
		return Id;
	}

	static void CountRefusal(FTraceNameRegistry& Registry, const ETraceNamePartition Partition, const ERefusal Refusal)
	{
		switch (Refusal)
		{
		case ERefusal::Dropped:
			Registry.CountDropped(Partition);
			break;
		case ERefusal::KeyConflict:
			Registry.CountKeyConflict();
			break;
		case ERefusal::UnregisteredSpan:
			Registry.CountUnregisteredSpan();
			break;
		case ERefusal::None:
		default:
			break;
		}
	}

	/** Epoch, partition, refusal and id in one word, read together. */
	FTraceNameCacheWord Word;
	std::atomic<uint32> NumMisses = 0;
};

} // UE::Online::Trace
