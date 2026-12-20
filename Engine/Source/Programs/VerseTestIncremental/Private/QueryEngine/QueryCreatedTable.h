// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryCreatedIndex.h"
#include "QueryEngine/QueryHandleIndex.h"
#include "QueryEngine/QueryHash.h"

#include "Containers/Array.h"
#include "Containers/ChunkedArray.h"
#include "Containers/Map.h"
#include "HAL/Platform.h"

// A handle that a run of a query made, and what the run bound it and its metadata to
struct FCreatedEntry
{
	FHandleIndex Handle;

	// Handle it was forwarded to. Not valid if it was finalized.
	FHandleIndex Forward;

	// As Forward, of its metadata
	FHandleIndex MetadataForward;

	// Zero if it was forwarded
	FQueryHash ContentHash;

	// As ContentHash, of its metadata. Zero if that had no entry.
	FQueryHash MetadataContentHash;
};

// The handles that the last run of every query of a session made. Those of one query are at consecutive indices, its output first.
class FCreatedHandleTable
{
public:
	FCreatedHandleTable();

	// Makes Num entries. Gives the index of the first, not valid if Num is 0.
	FCreatedIndex Add(uint32 Num);

	// The indices of the Num entries from First on are given out again
	void Remove(FCreatedIndex First, uint32 Num);

	FCreatedEntry& operator[](FCreatedIndex Index) { return Entries[static_cast<int32>(Index.Value)]; }
	const FCreatedEntry& operator[](FCreatedIndex Index) const { return Entries[static_cast<int32>(Index.Value)]; }

	uint64 GetAllocatedSize() const;

private:
	// Only the list of chunks grows
	TChunkedArray<FCreatedEntry, 1 << 20> Entries;

	// By their number of entries, the first index of each run of entries that was removed
	TMap<uint32, TArray<FCreatedIndex>> RemovedRuns;
};
