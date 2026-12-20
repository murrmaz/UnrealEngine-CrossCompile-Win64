// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QueryHandleTable.h"

#include "QueryEngine/QueryHandleIdentity.h"

#include "Misc/AssertionMacros.h"

FHandleTable::FHandleTable()
{
	// Value zero is no handle
	Entries.Add();
}

FHandleIndex FHandleTable::Find(const FQueryHash& Identity) const
{
	const FHandleIndex* Index = Indices.Find(GetHandleIdentity(Identity));
	if (Index == nullptr)
	{
		return FHandleIndex();
	}
	return IsMetadataIdentity(Identity) ? Index->GetMetadata() : *Index;
}

FHandleIndex FHandleTable::FindChecked(const FQueryHash& Identity) const
{
	const FHandleIndex Index = Find(Identity);
	checkf(Index.IsValid(), TEXT("Handle %s does not exist."), *LexToString(Identity));
	return Index;
}

uint64 FHandleTable::GetAllocatedSize() const
{
	return static_cast<uint64>(Entries.Num()) * sizeof(FHandleEntry) + ::GetAllocatedSize(Indices);
}

FHandleIndex FHandleTable::Add(const FQueryHash& Identity, FQueryIndex ProducingQuery)
{
	check(!Identity.IsZero() && !IsMetadataIdentity(Identity) && !Indices.Contains(Identity));

	const FHandleIndex Index{static_cast<uint32>(Entries.Add())};
	check(Index.Value < FHandleIndex::MetadataBit);

	FHandleEntry& Entry = Entries[static_cast<int32>(Index.Value)];
	Entry.Identity = Identity;
	Entry.ProducingQuery = ProducingQuery;
	Indices.Insert(Identity, Index);
	return Index;
}

FHandleEntry& FHandleTable::AddMetadataEntry(FHandleIndex MetadataIndex)
{
	check(MetadataIndex.IsMetadata());
	FHandleEntry& Handle = Entries[static_cast<int32>(MetadataIndex.GetHandle().Value)];
	check(!Handle.bHasMetadataEntry);

	const FHandleIndex Slot{static_cast<uint32>(Entries.Add())};
	check(Slot.Value < FHandleIndex::MetadataBit);

	FHandleEntry& Entry = Entries[static_cast<int32>(Slot.Value)];
	Entry.Identity = MakeMetadataIdentity(Handle.Identity);
	Entry.ProducingQuery = Handle.ProducingQuery;
	Entry.State = Handle.State;
	Entry.bDemanded = Handle.bMetadataDemanded;
	Indices.Insert(Entry.Identity, Slot);

	Handle.bHasMetadataEntry = true;
	Handle.bMetadataDemanded = false;
	return Entry;
}

FHandleEntry* FHandleTable::FindEntry(FHandleIndex Index)
{
	return const_cast<FHandleEntry*>(static_cast<const FHandleTable*>(this)->FindEntry(Index));
}

const FHandleEntry* FHandleTable::FindEntry(FHandleIndex Index) const
{
	if (!Index.IsMetadata())
	{
		return &Entries[static_cast<int32>(Index.Value)];
	}
	return Entries[static_cast<int32>(Index.GetHandle().Value)].bHasMetadataEntry ? &GetMetadataEntry(Index) : nullptr;
}

FHandleEntry& FHandleTable::GetMetadataEntry(FHandleIndex MetadataIndex)
{
	return const_cast<FHandleEntry&>(static_cast<const FHandleTable*>(this)->GetMetadataEntry(MetadataIndex));
}

const FHandleEntry& FHandleTable::GetMetadataEntry(FHandleIndex MetadataIndex) const
{
	const FHandleEntry& Handle = Entries[static_cast<int32>(MetadataIndex.GetHandle().Value)];
	checkf(Handle.bHasMetadataEntry, TEXT("The metadata of handle %s has no entry."), *LexToString(Handle.Identity));
	const FHandleIndex* Slot = Indices.Find(MakeMetadataIdentity(Handle.Identity));
	check(Slot != nullptr);
	return Entries[static_cast<int32>(Slot->Value)];
}
