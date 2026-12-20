// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryHash.h"

#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Templates/UniquePtr.h"

struct FDataItemType;
struct FExecutionRecord;
class FCreatedHandleTable;
class FHandleTable;
class FOpenedHandleTable;
class FQueryRecordTable;

// Removes the handles the query opened from OpenedHandles, and empties its result
void DropQueryResult(FExecutionRecord& Record, FHandleTable& Handles, FOpenedHandleTable& OpenedHandles);

/**
 * The stale check, run at the start of a build. Runs no query.
 * Every completed query in ChangedExternalQueries becomes stale and loses its result.
 * So does every query whose result was stamped with a ReuseResult that its registration does not have.
 * So does every completed query that produced a typed value saved with a schema hash its type no longer has, and
 * every query that opened the handle of that value.
 * Every completed query that opened a handle of a stale or suspect query becomes suspect, and keeps its result.
 * The handles of both are set back to pending.
 *
 * Only the queries in ChangedExternalQueries and those that opened a handle of an invalidated query are looked at,
 * unless bCheckEveryQuery: pass it when a ReuseResult or a schema hash may not be what a result was made with.
 * With VerseIncremental.PedanticInvalidation, asserts that the states are those a check of every query gives.
 */
void InvalidateQueries(FQueryRecordTable& ExecutionRecords, FHandleTable& Handles, FOpenedHandleTable& OpenedHandles, const FCreatedHandleTable& CreatedHandles, TConstArrayView<FQueryHash> ChangedExternalQueries, bool bCheckEveryQuery);
