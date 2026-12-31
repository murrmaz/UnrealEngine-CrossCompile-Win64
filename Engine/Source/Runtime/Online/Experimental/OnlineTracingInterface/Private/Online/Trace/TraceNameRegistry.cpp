// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TraceNameRegistry.h"

#include "Algo/AllOf.h"
#include "Async/UniqueLock.h"
#include "Containers/UnrealString.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/UnrealMemory.h"
#include "Hash/xxhash.h"
#include "Logging/StructuredLog.h"
#include "Math/UnrealMathUtility.h"
#include "Templates/AlignmentTemplates.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TraceProvider.h"

#include <atomic>
#include <type_traits>

// FTraceNameRegistry: names and keys it refuses, and caps it cannot apply.
#define UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "NameRegistry", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	/** So no two registries or epochs share one. */
	constinit std::atomic<uint32> GNextRegistryEpoch = 1;

	uint32 TakeRegistryEpoch()
	{
		uint32 Epoch = GNextRegistryEpoch.fetch_add(1, std::memory_order_relaxed);
		// An empty cache holds zero, so the counter skips zero if it ever wraps.
		while (Epoch == 0)
		{
			Epoch = GNextRegistryEpoch.fetch_add(1, std::memory_order_relaxed);
		}
		return Epoch;
	}

	uint64 HashName(const FAnsiStringView Name)
	{
		return FXxHash64::HashBuffer(Name.GetData(), Name.Len()).Hash;
	}

	/** Printable ASCII, as names written as literals are. */
	bool IsRegistrableName(const FAnsiStringView Name)
	{
		return !Name.IsEmpty() && Name.Len() <= FTraceNameRegistry::MaxNameLength
			&& Algo::AllOf(Name, [](const ANSICHAR Char) { return Char >= ' ' && Char <= '~'; });
	}

	/** Each logged once per partition and epoch. */
	enum class ERefusalReason : uint8
	{
		None = 0,
		Entries = 1 << 0,
		Bytes = 1 << 1,
		InvalidName = 1 << 2,
		Reserved = 1 << 3,
	};

	const ANSICHAR* LexToString(const ERefusalReason Reason)
	{
		switch (Reason)
		{
		case ERefusalReason::None:
			return "None";
		case ERefusalReason::Entries:
			return "Entries";
		case ERefusalReason::Bytes:
			return "Bytes";
		case ERefusalReason::InvalidName:
			return "InvalidName";
		case ERefusalReason::Reserved:
			return "Reserved";
		default:
			return "Unknown";
		}
	}

	const ANSICHAR* LexToString(const ETraceNamePartition Partition)
	{
		switch (Partition)
		{
		case ETraceNamePartition::SpanName:
			return "SpanName";
		case ETraceNamePartition::EventName:
			return "EventName";
		case ETraceNamePartition::AttributeKey:
			return "AttributeKey";
		case ETraceNamePartition::ErrorCode:
			return "ErrorCode";
		case ETraceNamePartition::ScopeName:
			return "ScopeName";
		case ETraceNamePartition::Count:
		default:
			return "Unknown";
		}
	}

	const ANSICHAR* LexToString(const EAttributeType Type)
	{
		switch (Type)
		{
		case EAttributeType::Bool:
			return "Bool";
		case EAttributeType::Int64:
			return "Int64";
		case EAttributeType::Double:
			return "Double";
		case EAttributeType::String:
			return "String";
		default:
			return "Unknown";
		}
	}

	const ANSICHAR* LexToString(const EAttributeSensitivity Sensitivity)
	{
		switch (Sensitivity)
		{
		case EAttributeSensitivity::Unclassified:
			return "Unclassified";
		case EAttributeSensitivity::None:
			return "None";
		case EAttributeSensitivity::Pii:
			return "Pii";
		case EAttributeSensitivity::Sensitive:
			return "Sensitive";
		default:
			return "Unknown";
		}
	}

	const ANSICHAR* LexToString(const EAttributeShape Shape)
	{
		switch (Shape)
		{
		case EAttributeShape::Scalar:
			return "Scalar";
		case EAttributeShape::Enumerated:
			return "Enumerated";
		case EAttributeShape::Identifier:
			return "Identifier";
		case EAttributeShape::FreeText:
			return "FreeText";
		default:
			return "Unknown";
		}
	}

	/** Names are printable ASCII, so their text is valid UTF-8 as it is. */
	FUtf8StringView ToUtf8View(const FAnsiStringView Name)
	{
		return FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Name.GetData()), Name.Len());
	}

	FTraceNamePartitionCaps ClampCaps(const FTraceNamePartitionCaps& Caps)
	{
		return FTraceNamePartitionCaps{
			FMath::Clamp(Caps.MaxEntries, 1, FTraceNameRegistry::MaxPartitionEntries),
			FMath::Clamp(Caps.MaxBytes, 1, FTraceNameRegistry::MaxPartitionBytes) };
	}

	void LogClampedCaps(const FTraceNameRegistryConfig& Config)
	{
		const FTraceNamePartitionCaps* const Given[] = { &Config.SpanNames, &Config.EventNames, &Config.AttributeKeys, &Config.ErrorCodes, &Config.ScopeNames };
		static_assert(UE_ARRAY_COUNT(Given) == NumTraceNamePartitions, "Every partition needs caps of its own.");
		for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
		{
			const ETraceNamePartition Kind = static_cast<ETraceNamePartition>(Index);
			const FTraceNamePartitionCaps Used = ClampCaps(*Given[Index]);
			if (Used.MaxEntries != Given[Index]->MaxEntries)
			{
				UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "caps_clamped", "Partition=[{partition}], Cap=[{cap}], Given=[{given}], Used=[{used}]",
					LexToString(Kind), "MaxEntries", Given[Index]->MaxEntries, Used.MaxEntries);
			}
			if (Used.MaxBytes != Given[Index]->MaxBytes)
			{
				UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "caps_clamped", "Partition=[{partition}], Cap=[{cap}], Given=[{given}], Used=[{used}]",
					LexToString(Kind), "MaxBytes", Given[Index]->MaxBytes, Used.MaxBytes);
			}
		}
	}

}

/**
 * Packed into 8 bytes: the name's length, the key's type and class in one word, its shape and byte cap in the other.
 */
struct FTraceNameRegistry::FEntry
{
	// Each word has one spare bit: a fifth shape or attribute type needs a repack.
	static constexpr uint32 LengthBits = 11;
	static_assert(sizeof(uint32) + 2 * sizeof(uint16) == 8, "An entry stays 8 bytes.");
	static constexpr uint32 CapBits = 13;
	static_assert(FTraceNameRegistry::MaxNameLength < (1 << LengthBits) && FAttributeKey::MaxStringBytes < (1 << CapBits), "Lengths and caps fit their bits.");
	static_assert(static_cast<uint32>(EAttributeType::String) < 4 && static_cast<uint32>(EAttributeSensitivity::Sensitive) < 4 && static_cast<uint32>(EAttributeShape::FreeText) < 4,
		"Types, classes and shapes fit two bits each.");

	static FEntry Make(const uint32 InOffset, const int32 Length, const EAttributeType Type, const EAttributeSensitivity Sensitivity, const EAttributeShape Shape, const uint16 MaxBytes)
	{
		FEntry Entry;
		Entry.Offset = InOffset;
		Entry.LengthTypeClass = static_cast<uint16>(Length | (static_cast<uint32>(Type) << LengthBits) | (static_cast<uint32>(Sensitivity) << (LengthBits + 2)));
		Entry.ShapeCap = static_cast<uint16>(MaxBytes | (static_cast<uint32>(Shape) << CapBits));
		return Entry;
	}

	int32 GetLength() const
	{
		return LengthTypeClass & ((1 << LengthBits) - 1);
	}

	EAttributeType GetType() const
	{
		return static_cast<EAttributeType>((LengthTypeClass >> LengthBits) & 3);
	}

	EAttributeSensitivity GetSensitivity() const
	{
		return static_cast<EAttributeSensitivity>((LengthTypeClass >> (LengthBits + 2)) & 3);
	}

	EAttributeShape GetShape() const
	{
		return static_cast<EAttributeShape>(ShapeCap >> CapBits);
	}

	uint16 GetMaxBytes() const
	{
		return static_cast<uint16>(ShapeCap & ((1 << CapBits) - 1));
	}

	uint32 Offset;
	uint16 LengthTypeClass;
	uint16 ShapeCap;
};

/**
 * Carved from the registry's single allocation. NumEntries and an entry's hash slot are stored with release and
 * loaded with acquire, so a reader that sees an id sees its entry and text.
 */
struct FTraceNameRegistry::FPartition
{
	FEntry* Entries = nullptr;
	ANSICHAR* Bytes = nullptr;
	/** Open addressing, linear probing; zero is empty. Never fuller than two thirds. */
	std::atomic<uint16>* Slots = nullptr;
	uint32 SlotMask = 0;
	/** Attribute keys only, so each redeclared name warns once. */
	std::atomic<bool>* ConflictReported = nullptr;
	/** "unregistered" in the span name partition. */
	int32 NumReservedEntries = 0;
	int32 NumReservedBytes = 0;
	/** Reserved entries and bytes included. */
	int32 MaxEntries = 0;
	int32 MaxBytes = 0;
	std::atomic<int32> NumEntries = 0;
	std::atomic<int32> NumBytes = 0;
	std::atomic<uint64> NumDropped = 0;
	/** ERefusalReason bits logged in this epoch. */
	std::atomic<uint8> ReportedReasons = 0;
	/**
	 * Set under the insert lock once a refusal is confirmed there, after every name appended before it, so a thread
	 * that reads them with acquire and then misses a name has seen every entry the partition will ever hold for it.
	 */
	std::atomic<bool> bRefusesEveryNewName = false;
	std::atomic<int32> RefusesNamesFromLength = TNumericLimits<int32>::Max();

	/** Zero, and the probe's first empty slot in OutEmptySlot, when Name is absent; MAX_uint32 if no slot is empty. */
	uint16 FindSlot(const FAnsiStringView Name, const uint64 Hash, uint32& OutEmptySlot) const
	{
		for (uint32 Probe = 0; Probe <= SlotMask; ++Probe)
		{
			const uint32 Slot = (static_cast<uint32>(Hash) + Probe) & SlotMask;
			const uint16 Value = Slots[Slot].load(std::memory_order_acquire);
			if (Value == 0)
			{
				OutEmptySlot = Slot;
				return 0;
			}
			const FEntry& Entry = Entries[Value - 1];
			if (Entry.GetLength() == Name.Len() && FMemory::Memcmp(Bytes + Entry.Offset, Name.GetData(), Name.Len()) == 0)
			{
				return Value;
			}
		}
		OutEmptySlot = MAX_uint32;
		return 0;
	}

	/** Only under the insert lock, or from Reset while no other thread uses the partition. */
	uint16 Append(const FAnsiStringView Name, const EAttributeType Type, const EAttributeSensitivity Sensitivity, const EAttributeShape Shape, const uint16 KeyMaxBytes, const uint32 EmptySlot)
	{
		const int32 Index = NumEntries.load(std::memory_order_relaxed);
		const int32 Offset = NumBytes.load(std::memory_order_relaxed);
		FMemory::Memcpy(Bytes + Offset, Name.GetData(), Name.Len());
		Entries[Index] = FEntry::Make(static_cast<uint32>(Offset), Name.Len(), Type, Sensitivity, Shape, KeyMaxBytes);
		NumBytes.store(Offset + Name.Len(), std::memory_order_relaxed);
		const uint16 Id = static_cast<uint16>(Index + 1);
		NumEntries.store(Index + 1, std::memory_order_release);
		Slots[EmptySlot].store(Id, std::memory_order_release);
		return Id;
	}

	/** Checked before the insert lock and again under it. */
	bool IsFull() const
	{
		return NumEntries.load(std::memory_order_relaxed) >= MaxEntries;
	}

	bool TakeFirstReport(const ERefusalReason Reason)
	{
		const uint8 Bit = static_cast<uint8>(Reason);
		// Read first, so a refusal reported long ago writes no shared line.
		if ((ReportedReasons.load(std::memory_order_relaxed) & Bit) != 0)
		{
			return false;
		}
		return (ReportedReasons.fetch_or(Bit, std::memory_order_relaxed) & Bit) == 0;
	}

	/** Why a new name of Length is refused for good, read before the first search; None while it may still fit. */
	ERefusalReason GetLastingRefusal(const int32 Length) const
	{
		if (bRefusesEveryNewName.load(std::memory_order_acquire))
		{
			return ERefusalReason::Entries;
		}
		return Length >= RefusesNamesFromLength.load(std::memory_order_acquire) ? ERefusalReason::Bytes : ERefusalReason::None;
	}

	/** Under the insert lock, once its search confirmed the refusal: no later name of Length or more ever fits. */
	void NoteLastingRefusal(const ERefusalReason Reason, const int32 Length)
	{
		if (Reason == ERefusalReason::Entries)
		{
			bRefusesEveryNewName.store(true, std::memory_order_release);
		}
		else if (Reason == ERefusalReason::Bytes && Length < RefusesNamesFromLength.load(std::memory_order_relaxed))
		{
			RefusesNamesFromLength.store(Length, std::memory_order_release);
		}
	}

	/** Only while no other thread uses it. */
	void Reset()
	{
		for (uint32 Slot = 0; Slot <= SlotMask; ++Slot)
		{
			Slots[Slot].store(0, std::memory_order_relaxed);
		}
		NumEntries.store(0, std::memory_order_relaxed);
		NumBytes.store(0, std::memory_order_relaxed);
		NumDropped.store(0, std::memory_order_relaxed);
		ReportedReasons.store(0, std::memory_order_relaxed);
		bRefusesEveryNewName.store(false, std::memory_order_relaxed);
		RefusesNamesFromLength.store(TNumericLimits<int32>::Max(), std::memory_order_relaxed);
		if (ConflictReported)
		{
			for (int32 Index = 0; Index < MaxEntries; ++Index)
			{
				ConflictReported[Index].store(false, std::memory_order_relaxed);
			}
		}
		if (NumReservedEntries > 0)
		{
			const FAnsiStringView Reserved = FTraceNameRegistry::UnregisteredSpanName;
			uint32 EmptySlot = 0;
			FindSlot(Reserved, HashName(Reserved), EmptySlot);
			verify(Append(Reserved, EAttributeType::Bool, EAttributeSensitivity::Unclassified, EAttributeShape::Scalar, 0, EmptySlot) == FTraceNameRegistry::UnregisteredSpanNameId.GetValue());
		}
	}
};

struct FTraceNameRegistry::FPartitionLayout
{
	SIZE_T Entries;
	SIZE_T Slots;
	SIZE_T ConflictFlags;
	SIZE_T Bytes;
	int32 MaxEntries;
	int32 MaxBytes;
	int32 NumReservedEntries;
	int32 NumReservedBytes;
	uint32 NumSlots;
	bool bHasConflictFlags;
};

SIZE_T FTraceNameRegistry::GetLayouts(const FTraceNameRegistryConfig& Config, FPartitionLayout* const OutLayouts)
{
	const FTraceNamePartitionCaps Caps[] =
	{
		ClampCaps(Config.SpanNames),
		ClampCaps(Config.EventNames),
		ClampCaps(Config.AttributeKeys),
		ClampCaps(Config.ErrorCodes),
		ClampCaps(Config.ScopeNames),
	};
	static_assert(UE_ARRAY_COUNT(Caps) == NumTraceNamePartitions, "Every partition needs caps of its own.");

	// One allocation: the partitions, then each one's entries, hash slots, conflict flags and text.
	SIZE_T Size = sizeof(FPartition) * NumTraceNamePartitions;
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		const ETraceNamePartition Kind = static_cast<ETraceNamePartition>(Index);
		const bool bReserves = Kind == ETraceNamePartition::SpanName;
		FPartitionLayout& Layout = OutLayouts[Index];
		Layout.NumReservedEntries = bReserves ? 1 : 0;
		Layout.NumReservedBytes = bReserves ? UnregisteredSpanName.Len() : 0;
		Layout.bHasConflictFlags = Kind == ETraceNamePartition::AttributeKey;
		Layout.MaxEntries = Caps[Index].MaxEntries + Layout.NumReservedEntries;
		Layout.MaxBytes = Caps[Index].MaxBytes + Layout.NumReservedBytes;
		Layout.NumSlots = FMath::RoundUpToPowerOfTwo(static_cast<uint32>(Layout.MaxEntries + Layout.MaxEntries / 2 + 1));
		Layout.Entries = Align(Size, alignof(FEntry));
		Size = Layout.Entries + sizeof(FEntry) * Layout.MaxEntries;
		Layout.Slots = Align(Size, alignof(std::atomic<uint16>));
		Size = Layout.Slots + sizeof(std::atomic<uint16>) * Layout.NumSlots;
		Layout.ConflictFlags = Size;
		if (Layout.bHasConflictFlags)
		{
			Size += sizeof(std::atomic<bool>) * Layout.MaxEntries;
		}
		Layout.Bytes = Size;
		Size += Layout.MaxBytes;
	}
	return Size;
}

SIZE_T FTraceNameRegistry::GetAllocatedBytes(const FTraceNameRegistryConfig& Config)
{
	FPartitionLayout Layouts[NumTraceNamePartitions];
	// Rounding included, as the pool's and the ring's figures count.
	return FMemory::QuantizeSize(GetLayouts(Config, Layouts), alignof(FPartition));
}

FTraceNameRegistry::FTraceNameRegistry(const FTraceNameRegistryConfig& Config)
	: FTraceNameRegistry(Config, FUnloggedTag())
{
	LogClampedCaps(Config);
}

FTraceNameRegistry::FTraceNameRegistry(const FTraceNameRegistryConfig& Config, FUnloggedTag)
	: Epoch(TakeRegistryEpoch())
{
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	FPartitionLayout Layouts[NumTraceNamePartitions];
	const SIZE_T Size = GetLayouts(Config, Layouts);
	AllocatedBytes = FMemory::QuantizeSize(Size, alignof(FPartition));
	void* const Storage = FMemory::Malloc(Size, alignof(FPartition));
	// Zeroed, though read only below NumEntries, so a debugger shows no stale bytes.
	FMemory::Memzero(Storage, Size);
	uint8* const Base = static_cast<uint8*>(Storage);
	Partitions = static_cast<FPartition*>(Storage);
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		const FPartitionLayout& Layout = Layouts[Index];
		FPartition* const Partition = new (&Partitions[Index]) FPartition();
		Partition->Entries = reinterpret_cast<FEntry*>(Base + Layout.Entries);
		Partition->Slots = reinterpret_cast<std::atomic<uint16>*>(Base + Layout.Slots);
		for (uint32 Slot = 0; Slot < Layout.NumSlots; ++Slot)
		{
			new (&Partition->Slots[Slot]) std::atomic<uint16>(0);
		}
		Partition->SlotMask = Layout.NumSlots - 1;
		if (Layout.bHasConflictFlags)
		{
			Partition->ConflictReported = reinterpret_cast<std::atomic<bool>*>(Base + Layout.ConflictFlags);
			for (int32 Entry = 0; Entry < Layout.MaxEntries; ++Entry)
			{
				new (&Partition->ConflictReported[Entry]) std::atomic<bool>(false);
			}
		}
		Partition->Bytes = reinterpret_cast<ANSICHAR*>(Base + Layout.Bytes);
		Partition->MaxEntries = Layout.MaxEntries;
		Partition->MaxBytes = Layout.MaxBytes;
		Partition->NumReservedEntries = Layout.NumReservedEntries;
		Partition->NumReservedBytes = Layout.NumReservedBytes;
		Partition->Reset();
	}
}

FTraceNameRegistry::~FTraceNameRegistry()
{
	// Everything placed in the storage is trivially destructible.
	static_assert(std::is_trivially_destructible_v<FPartition> && std::is_trivially_destructible_v<FEntry>);
	FMemory::Free(Partitions);
}

FTraceNameRegistryHolder& FTraceNameRegistry::GetProcessHolder()
{
	// Never destroyed, so a late lookup during shutdown still reads live storage.
	static FTraceNameRegistryHolder* const Holder = []()
	{
		LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
		return new FTraceNameRegistryHolder(FTraceNameRegistryHolder::EScope::ProcessWide);
	}();
	return *Holder;
}

FTraceNameRegistry& FTraceNameRegistry::Get()
{
	return GetProcessHolder().Get();
}

bool FTraceNameRegistry::Configure(const FTraceNameRegistryConfig& Config)
{
	return GetProcessHolder().Configure(Config);
}

bool FTraceNameRegistry::IsMade()
{
	return GetProcessHolder().IsMade();
}

FTraceNameRegistryHolder::~FTraceNameRegistryHolder()
{
	delete Registry.load(std::memory_order_acquire);
}

bool FTraceNameRegistryHolder::Configure(const FTraceNameRegistryConfig& Config)
{
	bool bMade = false;
	bool bMadeByConfigure = false;
	{
		UE::TUniqueLock Lock(Mutex);
		if (Registry.load(std::memory_order_relaxed) == nullptr)
		{
			Make(Config);
			bConfigured = true;
			bMade = true;
		}
		else
		{
			bMadeByConfigure = bConfigured;
		}
	}
	// Logged after the lock, once the registry is published, so a log handler that calls Get finds it.
	if (bMade)
	{
		LogClampedCaps(Config);
		return true;
	}
	UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "caps_not_applied", "MadeBy=[{made_by}]",
		bMadeByConfigure ? "Configure" : "Get");
	return false;
}

FTraceNameRegistry& FTraceNameRegistryHolder::Get()
{
	if (FTraceNameRegistry* const Made = Registry.load(std::memory_order_acquire))
	{
		return *Made;
	}
	UE::TUniqueLock Lock(Mutex);
	if (FTraceNameRegistry* const Made = Registry.load(std::memory_order_relaxed))
	{
		return *Made;
	}
	return Make(FTraceNameRegistryConfig());
}

FTraceNameRegistry& FTraceNameRegistryHolder::Make(const FTraceNameRegistryConfig& Config)
{
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	FTraceNameRegistry* const Made = new FTraceNameRegistry(Config, FTraceNameRegistry::FUnloggedTag());
	Made->bProcessWide = bProcessWide;
	// Release, so a thread that loads the pointer with acquire sees the registry fully made.
	Registry.store(Made, std::memory_order_release);
	return *Made;
}

FTraceNameRegistry::FPartition& FTraceNameRegistry::GetPartition(const ETraceNamePartition PartitionKind)
{
	checkSlow(static_cast<int32>(PartitionKind) < NumTraceNamePartitions);
	return Partitions[static_cast<int32>(PartitionKind)];
}

const FTraceNameRegistry::FPartition& FTraceNameRegistry::GetPartition(const ETraceNamePartition PartitionKind) const
{
	checkSlow(static_cast<int32>(PartitionKind) < NumTraceNamePartitions);
	return Partitions[static_cast<int32>(PartitionKind)];
}

const FTraceNameRegistry::FEntry* FTraceNameRegistry::FindEntry(const FPartition& Partition, const uint16 Id) const
{
	if (Id == 0)
	{
		return nullptr;
	}
	if (Id > Partition.NumEntries.load(std::memory_order_acquire))
	{
		NumRefusedIds.fetch_add(1, std::memory_order_relaxed);
		return nullptr;
	}
	return &Partition.Entries[Id - 1];
}

uint16 FTraceNameRegistry::Register(const ETraceNamePartition PartitionKind, const FAnsiStringView Name, const EAttributeType Type, const EAttributeSensitivity Sensitivity,
	const EAttributeShape Shape, const uint16 MaxBytes)
{
	FPartition& Partition = GetPartition(PartitionKind);
	if (!IsRegistrableName(Name))
	{
		Partition.NumDropped.fetch_add(1, std::memory_order_relaxed);
		if (Partition.TakeFirstReport(ERefusalReason::InvalidName))
		{
			UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "name_refused", "Partition=[{partition}], NameLength=[{name_length}], MaxNameLength=[{max_name_length}], Reason=[{reason}]",
				LexToString(PartitionKind), Name.Len(), MaxNameLength, LexToString(ERefusalReason::InvalidName));
		}
		return 0;
	}
	const uint64 Hash = HashName(Name);
	const ERefusalReason LastingRefusal = Partition.GetLastingRefusal(Name.Len());
	uint32 EmptySlot = 0;
	uint16 Id = Partition.FindSlot(Name, Hash, EmptySlot);
	if (Id != 0)
	{
		return Id;
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	// Consumed with one exchange, so two threads that miss together never both run it.
	if (AfterMissHookForTest.load(std::memory_order_relaxed) != nullptr)
	{
		if (const FAfterMissHookForTest Hook = AfterMissHookForTest.exchange(nullptr, std::memory_order_acq_rel))
		{
			Hook(*this, PartitionKind, Name);
		}
	}
#endif
	bool bNoEmptySlot = false;
	ERefusalReason Reason = ERefusalReason::None;
	// The refusal is decided from a relaxed read, since outside a test's new epoch a partition never empties, then
	// confirmed by a search under the insert lock.
	int32 BytesLeft = Partition.MaxBytes - Partition.NumBytes.load(std::memory_order_relaxed);
	if (Partition.IsFull())
	{
		Reason = ERefusalReason::Entries;
	}
	else if (Name.Len() > BytesLeft)
	{
		Reason = ERefusalReason::Bytes;
	}
	// A refusal confirmed under the lock settles a name it covers without the lock, as the search above saw every
	// entry made before it; Reason, read after it, names what refuses the name now.
	if (Reason != ERefusalReason::None && LastingRefusal == ERefusalReason::None)
	{
		// Another thread may have appended this very name since the first search, taking the last room. Append
		// publishes the count before the slot, so only a search under the insert lock is sure to find it.
		UE::TUniqueLock Lock(InsertMutex);
		Id = Partition.FindSlot(Name, Hash, EmptySlot);
		if (Id != 0)
		{
			return Id;
		}
		Partition.NoteLastingRefusal(Reason, Name.Len());
	}
	else if (Reason == ERefusalReason::None)
	{
		// A leaf lock: only the second search, the room check, the copy and its publication run under it.
		UE::TUniqueLock Lock(InsertMutex);
		Id = Partition.FindSlot(Name, Hash, EmptySlot);
		if (Id == 0)
		{
			BytesLeft = Partition.MaxBytes - Partition.NumBytes.load(std::memory_order_relaxed);
			if (Partition.IsFull())
			{
				Reason = ERefusalReason::Entries;
			}
			else if (Name.Len() > BytesLeft)
			{
				Reason = ERefusalReason::Bytes;
			}
			if (Reason != ERefusalReason::None)
			{
				Partition.NoteLastingRefusal(Reason, Name.Len());
			}
			else
			{
				bNoEmptySlot = EmptySlot == MAX_uint32;
				if (bNoEmptySlot)
				{
					Reason = ERefusalReason::Entries;
				}
				else
				{
					Id = Partition.Append(Name, Type, Sensitivity, Shape, MaxBytes, EmptySlot);
				}
			}
		}
	}
	ensureMsgf(!bNoEmptySlot, TEXT("The trace name registry found no empty slot for a name it had room for; the name is refused."));
	if (Id == 0)
	{
		Partition.NumDropped.fetch_add(1, std::memory_order_relaxed);
		if (Partition.TakeFirstReport(Reason))
		{
			if (Reason == ERefusalReason::Bytes)
			{
				UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "name_longer_than_bytes_left", "Partition=[{partition}], BytesLeft=[{bytes_left}], NameLength=[{name_length}], Reason=[{reason}]",
					LexToString(PartitionKind), BytesLeft, Name.Len(), LexToString(Reason));
			}
			else
			{
				UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "partition_full", "Partition=[{partition}], MaxEntries=[{max_entries}], MaxBytes=[{max_bytes}], Reason=[{reason}]",
					LexToString(PartitionKind), GetMaxEntries(PartitionKind), GetMaxBytes(PartitionKind), LexToString(Reason));
			}
		}
	}
	return Id;
}

FSpanNameId FTraceNameRegistry::RegisterSpanName(const FAnsiStringView Name)
{
	const uint16 Id = Register(ETraceNamePartition::SpanName, Name);
	if (Id != 0)
	{
		return FSpanNameId(Id);
	}
	CountUnregisteredSpan();
	return UnregisteredSpanNameId;
}

FEventNameId FTraceNameRegistry::RegisterEventName(const FAnsiStringView Name)
{
	return FEventNameId(Register(ETraceNamePartition::EventName, Name));
}

FErrorCodeId FTraceNameRegistry::RegisterErrorCode(const FAnsiStringView Code)
{
	return FErrorCodeId(Register(ETraceNamePartition::ErrorCode, Code));
}

FScopeNameId FTraceNameRegistry::RegisterScopeName(const FAnsiStringView Name)
{
	return FScopeNameId(Register(ETraceNamePartition::ScopeName, Name));
}

FAttributeKeyId FTraceNameRegistry::RegisterAttributeKey(const FAttributeKey& Key)
{
	// The exporter writes a span's error code as error.type: a key of that name, in any case, would read as it.
	if (Private::IsReservedAttributeKeyName(Key.GetName().GetData(), Key.GetName().Len()))
	{
		FPartition& Reserving = GetPartition(ETraceNamePartition::AttributeKey);
		Reserving.NumDropped.fetch_add(1, std::memory_order_relaxed);
		if (Reserving.TakeFirstReport(ERefusalReason::Reserved))
		{
			UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "reserved_key_refused", "Key=[{key}], Reason=[{reason}]",
				ToUtf8View(Key.GetName()), LexToString(ERefusalReason::Reserved));
		}
		return FAttributeKeyId();
	}

	const uint16 Id = Register(ETraceNamePartition::AttributeKey, Key.GetName(), Key.GetType(), Key.GetSensitivity(), Key.GetShape(), Key.GetMaxBytes());
	if (Id == 0)
	{
		return FAttributeKeyId();
	}
	FPartition& Partition = GetPartition(ETraceNamePartition::AttributeKey);
	const FEntry& Entry = Partition.Entries[Id - 1];
	if (Entry.GetType() == Key.GetType() && Entry.GetSensitivity() == Key.GetSensitivity() && Entry.GetShape() == Key.GetShape() && Entry.GetMaxBytes() == Key.GetMaxBytes())
	{
		return FAttributeKeyId(Id);
	}
	// Values under one name must share one type, class, shape and cap, so the later declaration loses.
	NumKeyConflicts.fetch_add(1, std::memory_order_relaxed);
	if (!Partition.ConflictReported[Id - 1].exchange(true, std::memory_order_relaxed))
	{
		UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT(Warning, "key_redeclaration_refused", "Kept=[{kept}], Key=[{key}], Type=[{type}], Sensitivity=[{sensitivity}], Shape=[{shape}], MaxBytes=[{max_bytes}], RegisteredType=[{registered_type}], RegisteredSensitivity=[{registered_sensitivity}], RegisteredShape=[{registered_shape}], RegisteredMaxBytes=[{registered_max_bytes}]",
			"Registered", ToUtf8View(Key.GetName()), LexToString(Key.GetType()), LexToString(Key.GetSensitivity()), LexToString(Key.GetShape()), Key.GetMaxBytes(), LexToString(Entry.GetType()),
			LexToString(Entry.GetSensitivity()), LexToString(Entry.GetShape()), Entry.GetMaxBytes());
	}
	return FAttributeKeyId();
}

uint16 FTraceNameRegistry::FindValue(const ETraceNamePartition PartitionKind, const FAnsiStringView Name) const
{
	uint32 EmptySlot = 0;
	return GetPartition(PartitionKind).FindSlot(Name, HashName(Name), EmptySlot);
}

FAnsiStringView FTraceNameRegistry::ResolveValue(const ETraceNamePartition PartitionKind, const uint16 Id) const
{
	const FPartition& Partition = GetPartition(PartitionKind);
	const FEntry* const Entry = FindEntry(Partition, Id);
	return Entry ? FAnsiStringView(Partition.Bytes + Entry->Offset, Entry->GetLength()) : FAnsiStringView();
}

bool FTraceNameRegistry::ResolveAttributeKey(const FAttributeKeyId Id, EAttributeType& OutType, EAttributeSensitivity& OutSensitivity) const
{
	const FEntry* const Entry = FindEntry(GetPartition(ETraceNamePartition::AttributeKey), Id.GetValue());
	if (!Entry)
	{
		return false;
	}
	OutType = Entry->GetType();
	OutSensitivity = Entry->GetSensitivity();
	return true;
}

bool FTraceNameRegistry::ResolveAttributeKey(const FAttributeKeyId Id, FAttributeKeyInfo& OutInfo) const
{
	const FEntry* const Entry = FindEntry(GetPartition(ETraceNamePartition::AttributeKey), Id.GetValue());
	if (!Entry)
	{
		return false;
	}
	OutInfo.Type = Entry->GetType();
	OutInfo.Sensitivity = Entry->GetSensitivity();
	OutInfo.Shape = Entry->GetShape();
	OutInfo.MaxBytes = Entry->GetMaxBytes();
	return true;
}

int32 FTraceNameRegistry::GetNumEntries(const ETraceNamePartition PartitionKind) const
{
	const FPartition& Partition = GetPartition(PartitionKind);
	return Partition.NumEntries.load(std::memory_order_relaxed) - Partition.NumReservedEntries;
}

int32 FTraceNameRegistry::GetMaxEntries(const ETraceNamePartition PartitionKind) const
{
	const FPartition& Partition = GetPartition(PartitionKind);
	return Partition.MaxEntries - Partition.NumReservedEntries;
}

int32 FTraceNameRegistry::GetNumBytes(const ETraceNamePartition PartitionKind) const
{
	const FPartition& Partition = GetPartition(PartitionKind);
	return Partition.NumBytes.load(std::memory_order_relaxed) - Partition.NumReservedBytes;
}

int32 FTraceNameRegistry::GetMaxBytes(const ETraceNamePartition PartitionKind) const
{
	const FPartition& Partition = GetPartition(PartitionKind);
	return Partition.MaxBytes - Partition.NumReservedBytes;
}

uint64 FTraceNameRegistry::GetNumDropped(const ETraceNamePartition PartitionKind) const
{
	return GetPartition(PartitionKind).NumDropped.load(std::memory_order_relaxed);
}

uint64 FTraceNameRegistry::GetNumUnregisteredSpans() const
{
	return NumUnregisteredSpans.load(std::memory_order_relaxed);
}

uint64 FTraceNameRegistry::GetNumRefusedIds() const
{
	return NumRefusedIds.load(std::memory_order_relaxed);
}

uint64 FTraceNameRegistry::GetNumKeyConflicts() const
{
	return NumKeyConflicts.load(std::memory_order_relaxed);
}

uint32 FTraceNameRegistry::GetEpoch() const
{
	return Epoch.load(std::memory_order_relaxed);
}

#if UE_ONLINE_TRACING_TEST_SEAMS
void FTraceNameRegistry::StartNewEpoch()
{
	// A provider may hold ids from the process-wide registry, which name other text once it is emptied.
	checkf(!bProcessWide || GetTraceProvider() == nullptr, TEXT("The process-wide trace name registry starts a new epoch only while no trace provider is installed."));
	UE::TUniqueLock Lock(InsertMutex);
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		Partitions[Index].Reset();
	}
	NumUnregisteredSpans.store(0, std::memory_order_relaxed);
	NumRefusedIds.store(0, std::memory_order_relaxed);
	NumKeyConflicts.store(0, std::memory_order_relaxed);
	Epoch.store(TakeRegistryEpoch(), std::memory_order_relaxed);
}
#endif

void FTraceNameRegistry::CountUnregisteredSpan()
{
	NumUnregisteredSpans.fetch_add(1, std::memory_order_relaxed);
}

void FTraceNameRegistry::CountDropped(const ETraceNamePartition PartitionKind)
{
	GetPartition(PartitionKind).NumDropped.fetch_add(1, std::memory_order_relaxed);
}

void FTraceNameRegistry::CountKeyConflict()
{
	NumKeyConflicts.fetch_add(1, std::memory_order_relaxed);
}

SIZE_T FTraceNameRegistry::GetAllocatedBytes() const
{
	return AllocatedBytes;
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_NAMEREGISTRY_LOGFMT
