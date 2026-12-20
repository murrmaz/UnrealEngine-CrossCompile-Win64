// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryHash.h"
#include "QueryEngine/QueryIndex.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/ChunkedArray.h"
#include "HAL/Platform.h"

// The execution record of every query of a session. A record keeps its index and its address.
class FQueryRecordTable
{
public:
	FQueryRecordTable();

	// Not valid if the query has no record
	FQueryIndex Find(const FQueryHash& QueryIdentity) const;

	// Asserts that the query has a record
	FQueryIndex FindChecked(const FQueryHash& QueryIdentity) const;

	// Makes the record of a query that has none
	FQueryIndex Add(FQueryRequest&& Request);

	FExecutionRecord& operator[](FQueryIndex Index) { return Records[static_cast<int32>(Index.Value)]; }
	const FExecutionRecord& operator[](FQueryIndex Index) const { return Records[static_cast<int32>(Index.Value)]; }

	// One more than the value of the last index. The first record is at value 1.
	uint32 Num() const { return static_cast<uint32>(Records.Num()); }

	// Adds the number of records and the bytes of each part of them
	void AddMemoryStats(FQueryMemoryStats& Stats) const;

private:
	// Only the list of chunks grows
	TChunkedArray<FExecutionRecord, 1 << 20> Records;

	TQueryHashIndexMap<FQueryIndex> Indices;
};
