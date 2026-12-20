// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryHandleIndex.h"
#include "QueryEngine/QueryHash.h"
#include "QueryEngine/QueryIndex.h"
#include "QueryEngine/QueryList.h"
#include "QueryEngine/QueryOpenedIndex.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/ChunkedArray.h"
#include "HAL/Platform.h"

struct FHandleEntry
{
	FQueryHash Identity;

	// Finalized once the handle is bound: to a value, to nothing, or to a forward.
	// Whether it can be read is the state at the end of the forwarding chain, see GetDataItemState.
	EDataItemState State = EDataItemState::Pending;

	// See DemandHandle. What it is forwarded to is then asked for too.
	uint8 bDemanded : 1 = 0;

	// Of a handle: its metadata has an entry. Metadata with none is empty, and bound when its handle is.
	uint8 bHasMetadataEntry : 1 = 0;

	// Of a handle whose metadata has no entry: the metadata was asked for, which its entry is told if it gets one
	uint8 bMetadataDemanded : 1 = 0;

	// Of a handle whose metadata has no entry: some of Waiting wait for the metadata
	uint8 bMetadataWaiting : 1 = 0;

	FHandleIndex ForwardedTo; // Handle that has the value instead of this one. Not valid if not forwarded.
	FHandleIndex LastForwardedTo; // What ForwardedTo was when the handle was last finalized
	FQueryIndex ProducingQuery;
	FQueryHash ContentHash; // Zero if it has no value of its own. Of a pending handle, what it was when last finalized.

	// Revision of the session in which the handle was last finalized with another content hash or forward than before
	uint32 ChangedAt = 0;

	// The same, for whether it has a content hash
	uint32 EmptinessChangedAt = 0;

	const FDataItemType* Type = nullptr;
	FQueryHash SchemaHash; // Of Type when the content was saved. Zero if Type is null.
	void* Object = nullptr; // Live object, a cache: loaded from the content when first read. Null if Type is packed, as the content is read in place.

	// The first of the queries that have a result in which they opened the handle, see FOpenedEntry
	FOpenedIndex FirstOpener;

	// Queued and checked queries that go no further until the handle is bound. Only a pending handle that is not forwarded has any.
	TQueryList<FExecutionRecord> Waiting;
};

// The entry of every handle of a session. An entry keeps its index and its address.
class FHandleTable
{
public:
	FHandleTable();

	// Of the identity of a handle or of its metadata. Not valid if the handle has no entry.
	FHandleIndex Find(const FQueryHash& Identity) const;

	// Asserts that the handle has an entry
	FHandleIndex FindChecked(const FQueryHash& Identity) const;

	// Makes a pending entry for the handle. Its metadata has none.
	FHandleIndex Add(const FQueryHash& Identity, FQueryIndex ProducingQuery);

	// Makes the entry of metadata that has none, in the state of its handle
	FHandleEntry& AddMetadataEntry(FHandleIndex MetadataIndex);

	// Null for metadata that has no entry
	FHandleEntry* FindEntry(FHandleIndex Index);
	const FHandleEntry* FindEntry(FHandleIndex Index) const;

	// Asserts that there is an entry
	FHandleEntry& operator[](FHandleIndex Index) { return Index.IsMetadata() ? GetMetadataEntry(Index) : Entries[static_cast<int32>(Index.Value)]; }
	const FHandleEntry& operator[](FHandleIndex Index) const { return Index.IsMetadata() ? GetMetadataEntry(Index) : Entries[static_cast<int32>(Index.Value)]; }

	// One more than the number of entries, those of metadata among them. Each is at a value from 1 on, in no order.
	uint32 Num() const { return static_cast<uint32>(Entries.Num()); }

	// Bytes of the entries and of what finds them
	uint64 GetAllocatedSize() const;

private:
	// Only the list of chunks grows
	TChunkedArray<FHandleEntry, 1 << 20> Entries;

	FHandleEntry& GetMetadataEntry(FHandleIndex MetadataIndex);
	const FHandleEntry& GetMetadataEntry(FHandleIndex MetadataIndex) const;

	// By identity, where the entry is in Entries. That is the index of a handle, and not that of metadata.
	TQueryHashIndexMap<FHandleIndex> Indices;
};
