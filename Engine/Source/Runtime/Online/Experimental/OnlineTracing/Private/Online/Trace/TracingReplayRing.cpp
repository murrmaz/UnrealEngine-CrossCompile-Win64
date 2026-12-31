// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingArrayBytes.h"

#include "Async/UniqueLock.h"
#include "Math/UnrealMathUtility.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingProvider.h"

#include <atomic>

namespace UE::Online::Trace
{

int32 FTracingReplayRing::GetNumBuckets(const int32 InNumEntries)
{
	return FMath::Max(1, InNumEntries / 4);
}

int32 FTracingReplayRing::GetNumScopeLists(const FTracingBootConfig& Boot)
{
	// The no-id value included, and one for any id past them.
	return Boot.Registry.ScopeNames.MaxEntries + 2;
}

int32 FTracingReplayRing::GetNumProtectedTraces(const int32 InNumEntries)
{
	return FMath::Max(1, InNumEntries / 8);
}

SIZE_T FTracingReplayRing::GetBytesForEntries(const FTracingBootConfig& Boot, const int32 InNumEntries)
{
	if (InNumEntries <= 0)
	{
		return 0;
	}
	// As the constructor allocates, rounded as FMemory::QuantizeSize rounds.
	return GetTracingArrayBytes<uint8>(InNumEntries * FPackedSpanLayout(Boot).GetEntryBytes()) + GetTracingArrayBytes<FEntryMeta>(InNumEntries)
		+ GetTracingArrayBytes<FList>(GetNumBuckets(InNumEntries)) + GetTracingArrayBytes<FProtectedTrace>(GetNumProtectedTraces(InNumEntries))
		+ GetTracingArrayBytes<FTraceId>(GetNumProtectedTraces(InNumEntries)) + GetTracingArrayBytes<FList>(GetNumScopeLists(Boot));
}

int32 FTracingReplayRing::GetNumEntries(const FTracingBootConfig& Boot)
{
	const SIZE_T Bytes = static_cast<SIZE_T>(FMath::Clamp(Boot.ReplayBufferBytes, FTracingBootConfig::ReplayBufferBytesRange.Min, FTracingBootConfig::ReplayBufferBytesRange.Max));
	int32 Count = static_cast<int32>(Bytes / (FPackedSpanLayout(Boot).GetEntryBytes() + sizeof(FEntryMeta)));
	while (Count > 0 && GetBytesForEntries(Boot, Count) > Bytes)
	{
		--Count;
	}
	// A smaller ring cannot keep a failing root with the rest of its trace.
	return Count >= MinEntries ? Count : 0;
}

SIZE_T FTracingReplayRing::GetBytes(const FTracingBootConfig& Boot)
{
	return GetBytesForEntries(Boot, GetNumEntries(Boot));
}

FTracingReplayRing::FTracingReplayRing(const FTracingBootConfig& Boot, FTracingCounters& InCounters, TFunction<void(FTracingNetModeTable&)>&& InCopyNetModes)
	: Layout(Boot)
	, NumEntries(GetNumEntries(Boot))
	, MaxProtectedEntries(GetNumEntries(Boot) / 2)
	, DepthPerScope(FMath::Clamp(Boot.ReplayDepthPerScope, FTracingBootConfig::ReplayDepthPerScopeRange.Min, FTracingBootConfig::ReplayDepthPerScopeRange.Max))
	, Counters(InCounters)
	, CopyNetModes(MoveTemp(InCopyNetModes))
{
	// Allocated once: an insert and an eviction allocate nothing.
	Entries.SetNumZeroed(NumEntries * Layout.GetEntryBytes());
	Meta.SetNum(NumEntries);
	ScopeLists.SetNum(GetNumScopeLists(Boot));
	Buckets.SetNum(GetNumBuckets(NumEntries));
	Protected.SetNum(GetNumProtectedTraces(NumEntries));
	Released.SetNum(GetNumProtectedTraces(NumEntries));
	for (int32 Index = 0; Index < NumEntries; ++Index)
	{
		PushBack(FreeList, Index, OwnerLink);
	}
}

SIZE_T FTracingReplayRing::GetBytes() const
{
	return GetTracingAllocatedBytes(Entries) + GetTracingAllocatedBytes(Meta) + GetTracingAllocatedBytes(ScopeLists) + GetTracingAllocatedBytes(Buckets)
		+ GetTracingAllocatedBytes(Protected) + GetTracingAllocatedBytes(Released);
}

uint64 FTracingReplayRing::GetBucketHash(const FTraceId& TraceId)
{
	// The id's last eight bytes, its random part even when an upstream id was padded.
	uint64 Hash = 0;
	FMemory::Memcpy(&Hash, TraceId.GetBytes().GetData() + FTraceId::NumBytes - sizeof(Hash), sizeof(Hash));
	return Hash;
}

int32 FTracingReplayRing::GetScopeIndex(const FScopeNameId Scope) const
{
	return FMath::Min(static_cast<int32>(Scope.GetValue()), ScopeLists.Num() - 1);
}

void FTracingReplayRing::PushBack(FList& List, const int32 Index, const ELink Link)
{
	FEntryMeta& Entry = Meta[Index];
	Entry.Prev[Link] = List.Tail;
	Entry.Next[Link] = INDEX_NONE;
	if (List.Tail != INDEX_NONE)
	{
		Meta[List.Tail].Next[Link] = Index;
	}
	else
	{
		List.Head = Index;
	}
	List.Tail = Index;
	++List.Num;
}

void FTracingReplayRing::PushFront(FList& List, const int32 Index, const ELink Link)
{
	FEntryMeta& Entry = Meta[Index];
	Entry.Prev[Link] = INDEX_NONE;
	Entry.Next[Link] = List.Head;
	if (List.Head != INDEX_NONE)
	{
		Meta[List.Head].Prev[Link] = Index;
	}
	else
	{
		List.Tail = Index;
	}
	List.Head = Index;
	++List.Num;
}

void FTracingReplayRing::Unlink(FList& List, const int32 Index, const ELink Link)
{
	FEntryMeta& Entry = Meta[Index];
	const int32 Prev = Entry.Prev[Link];
	const int32 Next = Entry.Next[Link];
	if (Prev != INDEX_NONE)
	{
		Meta[Prev].Next[Link] = Next;
	}
	else
	{
		List.Head = Next;
	}
	if (Next != INDEX_NONE)
	{
		Meta[Next].Prev[Link] = Prev;
	}
	else
	{
		List.Tail = Prev;
	}
	Entry.Prev[Link] = INDEX_NONE;
	Entry.Next[Link] = INDEX_NONE;
	--List.Num;
}

void FTracingReplayRing::ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots)
{
	// The net mode table once per batch, and only when a span started under a play-in-editor instance.
	FTracingNetModeCache NetModes(CopyNetModes);
	for (const FSpanSnapshot& Snapshot : Snapshots)
	{
		FTracingNetModeName NetMode;
		const bool bHasNetMode = NetModes.Find(Snapshot.PlayInEditorId, NetMode);
		bool bInvariantHeld = true;
		{
			UE::TUniqueLock Lock(Mutex);
			bInvariantHeld = InsertLocked(Snapshot, bHasNetMode ? &NetMode : nullptr);
		}
		// Outside the ring's lock, since an ensure logs and allocates.
		ensureMsgf(bInvariantHeld, TEXT("Every entry of failure replay's ring was protected; the oldest protected trace went."));
	}
}

bool FTracingReplayRing::InsertLocked(const FSpanSnapshot& Snapshot, const FTracingNetModeName* const NetMode)
{
	if (NumEntries == 0)
	{
		return true;
	}
	const bool bLocalRoot = !Snapshot.ParentSpanId.IsValid() || EnumHasAnyFlags(Snapshot.RecordFlags, ESpanRecordFlags::RemoteParent);
	const bool bFailed = Snapshot.Status == ESpanStatus::Error;
	const bool bWatched = EnumHasAnyFlags(Snapshot.RecordFlags, ESpanRecordFlags::Watched);
	const uint64 TraceHash = GetBucketHash(Snapshot.TraceId);
	uint16 Slot = FindProtectedLocked(Snapshot.TraceId);
	bool bRoot = false;
	bool bReleasedByHeldRoot = false;
	bool bInvariantHeld = true;
	if (bLocalRoot && bFailed)
	{
		// A failing local root fails its trace for good, released or not.
		RemoveReleasedLocked(Snapshot.TraceId);
		if (Slot != NotProtected)
		{
			// Spans of the trace held unprotected before it was protected are kept too.
			Protected[Slot].Protection = EProtection::Failed;
			ProtectHeldLocked(Slot);
		}
		else if (MaxProtectedEntries > 0)
		{
			Slot = AddProtectedLocked(Snapshot.TraceId, EProtection::Failed);
			ProtectHeldLocked(Slot);
		}
		bRoot = Slot != NotProtected;
	}
	else if (bLocalRoot)
	{
		// Any local root ending Ok releases the trace, watched or not, so a watched child that drains later opens no
		// protection; a later failing root protects it again.
		if (Slot != NotProtected && Protected[Slot].Protection == EProtection::Open)
		{
			ReleaseProtectedLocked(Slot);
			Slot = NotProtected;
			AddReleasedLocked(Snapshot.TraceId);
		}
		else if (Slot == NotProtected)
		{
			AddReleasedLocked(Snapshot.TraceId);
		}
	}
	else if (Slot == NotProtected && bWatched && MaxProtectedEntries > 0)
	{
		if (IsTraceReleasedLocked(Snapshot.TraceId))
		{
			// Checked after the trim and eviction below, which may push out the held root the release rests on.
			bReleasedByHeldRoot = true;
		}
		else
		{
			Slot = AddProtectedLocked(Snapshot.TraceId, EProtection::Open);
		}
	}

	if (Slot != NotProtected && !MakeProtectedRoomLocked(Slot))
	{
		// Nothing else can make room.
		if (Protected[Slot].Entries.Num == 0)
		{
			Protected[Slot] = FProtectedTrace();
			--NumProtectedTraces;
		}
		Slot = NotProtected;
		bRoot = false;
	}
	const int32 ScopeIndex = GetScopeIndex(Snapshot.Scope);
	if (Slot == NotProtected)
	{
		// One busy scope cannot push out another's spans.
		TrimScopeLocked(ScopeIndex, DepthPerScope - 1);
	}
	if (FreeList.Num == 0)
	{
		if (EvictionList.Head != INDEX_NONE)
		{
			EvictEntryLocked(EvictionList.Head);
		}
		else
		{
			// Half the ring at most is protected, so a full ring always holds an unprotected entry.
			bInvariantHeld = false;
			uint16 Oldest = FindOldestProtectedLocked(NotProtected, EProtection::Open);
			Oldest = Oldest != NotProtected ? Oldest : FindOldestProtectedLocked(NotProtected, EProtection::Failed);
			if (Oldest == NotProtected)
			{
				return false;
			}
			EvictTraceLocked(Oldest);
			if (Oldest == Slot)
			{
				Slot = NotProtected;
				bRoot = false;
			}
		}
	}
	if (bReleasedByHeldRoot && !IsTraceReleasedLocked(Snapshot.TraceId))
	{
		// This insert pushed out the held root the release rested on, so the trace is listed.
		AddReleasedLocked(Snapshot.TraceId);
	}
	if (FreeList.Num == 0)
	{
		return bInvariantHeld;
	}

	// A free entry is all zeros, so no byte of an older span remains.
	const int32 Index = FreeList.Head;
	Unlink(FreeList, Index, OwnerLink);
	Layout.Pack(Snapshot, NetMode, EPackedSpanFlags::None, GetEntry(Index));
	FEntryMeta& Entry = Meta[Index];
	Entry.Sequence = NextSequence++;
	Entry.TraceHash = TraceHash;
	Entry.Scope = Snapshot.Scope;
	Entry.ProtectedSlot = Slot;
	PushFront(GetBucket(TraceHash), Index, BucketLink);
	if (Slot != NotProtected)
	{
		PushBack(Protected[Slot].Entries, Index, OwnerLink);
		Entry.bFailedRoot = bRoot;
		NumProtectedEntries.store(NumProtectedEntries.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	}
	else
	{
		PushBack(ScopeLists[ScopeIndex], Index, OwnerLink);
		PushBack(EvictionList, Index, EvictionLink);
	}
	NumHeld.store(NumHeld.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	Counters.AddDrain(ETracingDrainCounter::RingInserted);
	return bInvariantHeld;
}

uint16 FTracingReplayRing::FindProtectedLocked(const FTraceId& TraceId) const
{
	if (NumProtectedTraces == 0)
	{
		return NotProtected;
	}
	const int32 Slot = Protected.IndexOfByPredicate([&TraceId](const FProtectedTrace& Trace) { return Trace.Protection != EProtection::Free && Trace.TraceId == TraceId; });
	return Slot == INDEX_NONE ? NotProtected : static_cast<uint16>(Slot);
}

uint16 FTracingReplayRing::AddProtectedLocked(const FTraceId& TraceId, const EProtection Protection)
{
	int32 Free = Protected.IndexOfByPredicate([](const FProtectedTrace& Trace) { return Trace.Protection == EProtection::Free; });
	if (Free == INDEX_NONE)
	{
		uint16 Oldest = FindOldestProtectedLocked(NotProtected, EProtection::Open);
		Oldest = Oldest != NotProtected ? Oldest : FindOldestProtectedLocked(NotProtected, EProtection::Failed);
		EvictTraceLocked(Oldest);
		Free = Oldest;
	}
	FProtectedTrace& Trace = Protected[Free];
	Trace = FProtectedTrace();
	Trace.TraceId = TraceId;
	Trace.Protection = Protection;
	++NumProtectedTraces;
	return static_cast<uint16>(Free);
}

void FTracingReplayRing::ProtectHeldLocked(const uint16 Slot)
{
	FProtectedTrace& Trace = Protected[Slot];
	const uint64 Hash = GetBucketHash(Trace.TraceId);
	// Short of the room its failing root takes next; its bucket lists the newest first.
	const int32 Room = MaxProtectedEntries - 1;
	int32 Index = GetBucket(Hash).Head;
	while (Index != INDEX_NONE && Trace.Entries.Num < Room)
	{
		FEntryMeta& Entry = Meta[Index];
		const int32 Next = Entry.Next[BucketLink];
		if (Entry.ProtectedSlot == NotProtected && Entry.TraceHash == Hash && FPackedSpanLayout::GetHeader(GetEntry(Index)).TraceId == Trace.TraceId)
		{
			Unlink(ScopeLists[GetScopeIndex(Entry.Scope)], Index, OwnerLink);
			Unlink(EvictionList, Index, EvictionLink);
			Entry.ProtectedSlot = Slot;
			PushFront(Trace.Entries, Index, OwnerLink);
			NumProtectedEntries.store(NumProtectedEntries.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		}
		Index = Next;
	}
}

bool FTracingReplayRing::MakeProtectedRoomLocked(const uint16 Slot)
{
	while (NumProtectedEntries.load(std::memory_order_relaxed) + 1 > MaxProtectedEntries)
	{
		uint16 Oldest = FindOldestProtectedLocked(Slot, EProtection::Open);
		// A failed trace goes only once no open one is left, and an open trace growing here is one.
		if (Oldest == NotProtected && Protected[Slot].Protection != EProtection::Open)
		{
			Oldest = FindOldestProtectedLocked(Slot, EProtection::Failed);
		}
		if (Oldest != NotProtected)
		{
			EvictTraceLocked(Oldest);
			continue;
		}
		// The only protected trace keeps every failing root, then its newest entries.
		int32 Given = Protected[Slot].Entries.Head;
		while (Given != INDEX_NONE && Meta[Given].bFailedRoot)
		{
			Given = Meta[Given].Next[OwnerLink];
		}
		if (Given == INDEX_NONE)
		{
			return false;
		}
		const int32 ScopeIndex = GetScopeIndex(Meta[Given].Scope);
		UnprotectEntryLocked(Given);
		TrimScopeLocked(ScopeIndex, DepthPerScope);
	}
	return true;
}

void FTracingReplayRing::UnprotectEntryLocked(const int32 Index)
{
	FEntryMeta& Entry = Meta[Index];
	FProtectedTrace& Trace = Protected[Entry.ProtectedSlot];
	Unlink(Trace.Entries, Index, OwnerLink);
	Entry.bFailedRoot = false;
	Entry.ProtectedSlot = NotProtected;
	PushBack(ScopeLists[GetScopeIndex(Entry.Scope)], Index, OwnerLink);
	PushBack(EvictionList, Index, EvictionLink);
	NumProtectedEntries.store(NumProtectedEntries.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

void FTracingReplayRing::TrimScopeLocked(const int32 ScopeIndex, const int32 Depth)
{
	FList& List = ScopeLists[ScopeIndex];
	while (List.Num > FMath::Max(0, Depth))
	{
		EvictEntryLocked(List.Head);
	}
}

void FTracingReplayRing::ReleaseProtectedLocked(const uint16 Slot)
{
	// They count against their scopes' depth at once.
	FProtectedTrace& Trace = Protected[Slot];
	while (Trace.Entries.Head != INDEX_NONE)
	{
		const int32 Index = Trace.Entries.Head;
		const int32 ScopeIndex = GetScopeIndex(Meta[Index].Scope);
		UnprotectEntryLocked(Index);
		TrimScopeLocked(ScopeIndex, DepthPerScope);
	}
	Trace = FProtectedTrace();
	--NumProtectedTraces;
}

uint16 FTracingReplayRing::FindOldestProtectedLocked(const uint16 Except, const EProtection Protection) const
{
	uint16 Oldest = NotProtected;
	uint64 OldestSequence = 0;
	for (int32 Slot = 0; Slot < Protected.Num(); ++Slot)
	{
		const FProtectedTrace& Trace = Protected[Slot];
		if (Slot == Except || Trace.Protection != Protection)
		{
			continue;
		}
		// A trace that holds nothing yet goes first.
		const uint64 Sequence = Trace.Entries.Head != INDEX_NONE ? Meta[Trace.Entries.Head].Sequence : 0;
		if (Oldest == NotProtected || Sequence < OldestSequence)
		{
			Oldest = static_cast<uint16>(Slot);
			OldestSequence = Sequence;
		}
	}
	return Oldest;
}

void FTracingReplayRing::EvictTraceLocked(const uint16 Slot)
{
	FProtectedTrace& Trace = Protected[Slot];
	while (Trace.Entries.Head != INDEX_NONE)
	{
		EvictEntryLocked(Trace.Entries.Head);
	}
	if (Trace.Protection != EProtection::Free)
	{
		Trace = FProtectedTrace();
		--NumProtectedTraces;
	}
}

void FTracingReplayRing::EvictEntryLocked(const int32 Index)
{
	FEntryMeta& Entry = Meta[Index];
	if (Entry.ProtectedSlot != NotProtected)
	{
		FProtectedTrace& Trace = Protected[Entry.ProtectedSlot];
		Unlink(Trace.Entries, Index, OwnerLink);
		NumProtectedEntries.store(NumProtectedEntries.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
		Counters.AddDrain(ETracingDrainCounter::RingEvictedProtected);
	}
	else
	{
		Unlink(ScopeLists[GetScopeIndex(Entry.Scope)], Index, OwnerLink);
		Unlink(EvictionList, Index, EvictionLink);
		Counters.AddDrain(ETracingDrainCounter::RingEvicted);
	}
	Unlink(GetBucket(Entry.TraceHash), Index, BucketLink);
	// Its values may hold personal data.
	FMemory::Memzero(GetEntry(Index), Layout.GetEntryBytes());
	Entry = FEntryMeta();
	PushBack(FreeList, Index, OwnerLink);
	NumHeld.store(NumHeld.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

bool FTracingReplayRing::IsReleased(const FTraceId& TraceId) const
{
	UE::TUniqueLock Lock(Mutex);
	return IsTraceReleasedLocked(TraceId);
}

bool FTracingReplayRing::IsTraceReleasedLocked(const FTraceId& TraceId) const
{
	// A failing root the ring still holds outweighs any release, held or listed. The list holds few traces, so it may
	// have forgotten one whose released root the ring still holds.
	bool bSucceeded = false;
	const uint64 TraceHash = GetBucketHash(TraceId);
	for (int32 Index = GetBucket(TraceHash).Head; Index != INDEX_NONE; Index = Meta[Index].Next[BucketLink])
	{
		if (Meta[Index].TraceHash != TraceHash)
		{
			continue;
		}
		const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(GetEntry(Index));
		if (Header.TraceId == TraceId && Header.IsLocalRoot())
		{
			if (Header.Status == ESpanStatus::Error)
			{
				return false;
			}
			bSucceeded = true;
		}
	}
	return bSucceeded || IsReleasedLocked(TraceId);
}

bool FTracingReplayRing::IsReleasedLocked(const FTraceId& TraceId) const
{
	return MakeArrayView(Released.GetData(), NumReleased).Contains(TraceId);
}

void FTracingReplayRing::AddReleasedLocked(const FTraceId& TraceId)
{
	if (!TraceId.IsValid() || IsReleasedLocked(TraceId))
	{
		return;
	}
	if (NumReleased == Released.Num())
	{
		FMemory::Memmove(Released.GetData(), Released.GetData() + 1, (NumReleased - 1) * sizeof(FTraceId));
		--NumReleased;
	}
	Released[NumReleased++] = TraceId;
}

void FTracingReplayRing::RemoveReleasedLocked(const FTraceId& TraceId)
{
	const int32 Index = MakeArrayView(Released.GetData(), NumReleased).Find(TraceId);
	if (Index != INDEX_NONE)
	{
		FMemory::Memmove(Released.GetData() + Index, Released.GetData() + Index + 1, (NumReleased - Index - 1) * sizeof(FTraceId));
		Released[--NumReleased] = FTraceId();
	}
}

bool FTracingReplayRing::IsSelectedLocked(const int32 Index, const TConstArrayView<FTraceId> TraceIds) const
{
	return TraceIds.IsEmpty() || TraceIds.Contains(FPackedSpanLayout::GetHeader(GetEntry(Index)).TraceId);
}

template <typename VisitType>
void FTracingReplayRing::ForEachSelectedLocked(const ERingSelection Selection, VisitType&& Visit) const
{
	if (Selection == ERingSelection::All)
	{
		for (int32 Index = EvictionList.Head; Index != INDEX_NONE; Index = Meta[Index].Next[EvictionLink])
		{
			Visit(Index);
		}
	}
	for (const FProtectedTrace& Trace : Protected)
	{
		for (int32 Index = Trace.Entries.Head; Index != INDEX_NONE; Index = Meta[Index].Next[OwnerLink])
		{
			Visit(Index);
		}
	}
}

int32 FTracingReplayRing::CopyEntries(const ERingSelection Selection, const TConstArrayView<FTraceId> TraceIds, TArray<uint8>& Out) const
{
	const int32 EntryBytes = Layout.GetEntryBytes();
	int32 NumCopied = 0;
	UE::TUniqueLock Lock(Mutex);
	ForEachSelectedLocked(Selection, [this, TraceIds, EntryBytes, &Out, &NumCopied](const int32 Index)
	{
		if (Out.Max() - Out.Num() < EntryBytes || !IsSelectedLocked(Index, TraceIds))
		{
			return;
		}
		const int32 At = Out.AddUninitialized(EntryBytes);
		FMemory::Memcpy(Out.GetData() + At, GetEntry(Index), EntryBytes);
		++NumCopied;
	});
	return NumCopied;
}

#if UE_ONLINE_TRACING_TEST_SEAMS
void FTracingReplayRing::CollectEntries(const ERingSelection Selection, const TConstArrayView<FTraceId> TraceIds, TArray<FRingEntryRef>& Out) const
{
	Out.Reserve(Out.Num() + NumEntries);
	UE::TUniqueLock Lock(Mutex);
	ForEachSelectedLocked(Selection, [this, TraceIds, &Out](const int32 Index)
	{
		if (!IsSelectedLocked(Index, TraceIds))
		{
			return;
		}
		const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(GetEntry(Index));
		FRingEntryRef& Ref = Out.AddDefaulted_GetRef();
		Ref.Index = Index;
		Ref.Sequence = Meta[Index].Sequence;
		Ref.TraceId = Header.TraceId;
		Ref.StartUnixNanoseconds = Header.StartUnixNanoseconds;
		Ref.EndUnixNanoseconds = Header.EndUnixNanoseconds;
	});
}

bool FTracingReplayRing::CopyEntry(const FRingEntryRef& Ref, uint8* const Out) const
{
	UE::TUniqueLock Lock(Mutex);
	// A free entry's sequence is 0, so a default Ref matches no entry.
	if (Ref.Sequence == 0 || Ref.Index < 0 || Ref.Index >= NumEntries || Meta[Ref.Index].Sequence != Ref.Sequence)
	{
		return false;
	}
	FMemory::Memcpy(Out, GetEntry(Ref.Index), Layout.GetEntryBytes());
	return true;
}
#endif

void FTracingReplayRing::Clear()
{
	UE::TUniqueLock Lock(Mutex);
	FMemory::Memzero(Entries.GetData(), Entries.Num());
	FreeList = FList();
	EvictionList = FList();
	for (FList& List : ScopeLists)
	{
		List = FList();
	}
	for (FList& List : Buckets)
	{
		List = FList();
	}
	for (int32 Index = 0; Index < NumEntries; ++Index)
	{
		Meta[Index] = FEntryMeta();
		PushBack(FreeList, Index, OwnerLink);
	}
	for (FProtectedTrace& Trace : Protected)
	{
		Trace = FProtectedTrace();
	}
	FMemory::Memzero(Released.GetData(), Released.Num() * sizeof(FTraceId));
	NumReleased = 0;
	NumProtectedTraces = 0;
	NumHeld.store(0, std::memory_order_relaxed);
	NumProtectedEntries.store(0, std::memory_order_relaxed);
}
} // UE::Online::Trace
