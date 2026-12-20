// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/Fiber.h"
#include "QueryEngine/QueryHandleIndex.h"
#include "QueryEngine/QueryIndex.h"
#include "QueryEngine/QueryList.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "HAL/Platform.h"
#include "Templates/UniquePtr.h"

struct FDataItemType;
struct FExecutingQuery;
class FQueryRegistration;

// What a turn of a query's fiber came back with
struct FQueryRunOutcome
{
	FQueryIndex Query;

	// False if the query suspended on a handle
	bool bFinished = false;

	// Of a query that finished: the handles it made, in order, its output first. In its execution, until the next query starts.
	TConstArrayView<FQueryHash> CreatedHandles;

	// Of a query that finished: the handles it read, each once, in the order it first read them. In its execution, until the next query starts.
	TArrayView<FOpenedHandle> OpenedHandles;
};

/**
 * Runs the queries, each on a fiber, and has which of them are ready for a turn and which wait on a handle.
 * The session tells it of each query that can start and of each handle that is bound, and is told what each turn came back with.
 */
class FQueryExecutor
{
public:
	explicit FQueryExecutor(IQuerySession& InSession);
	~FQueryExecutor();

	FQueryExecutor(const FQueryExecutor&) = delete;
	FQueryExecutor& operator=(const FQueryExecutor&) = delete;

	// Readies an execution for the first turn of the record's query
	void Start(const FExecutionRecord& Record, const FQueryRegistration& Registration);

	// The handle was finalized or forwarded. The queries that wait on it are ready for a turn, unless it was forwarded
	// to a handle that is pending, which they then wait on.
	void NotifyHandleBound(FHandleIndex Handle);

	bool HasReadyQuery() const { return !Ready.IsEmpty(); }

	// Gives a turn to the query at the front of the ready ones. The execution of a query that finished is idle after.
	FQueryRunOutcome RunNextQuery();

	int32 GetNumWaitingQueries() const { return NumWaiting; }

private:
	// The handle at the end of the forwards from the given one
	FHandleIndex ResolveForwards(FHandleIndex Handle) const;

	IQuerySession& Session;

	// Every execution: those of the queries that started and have not finished, and the idle ones
	TArray<TUniquePtr<FExecutingQuery>> Executions;

	// Those of queries that finished. The next query that starts takes the one that finished last, with its fiber and context.
	TQueryList<FExecutingQuery> Idle;

	// Run from the front, depth first: a query that just started, or was just woken, is next
	TQueryList<FExecutingQuery> Ready;

	// By a pending handle that no forward leaves: the queries suspended until it is bound
	TMap<FHandleIndex, TQueryList<FExecutingQuery>> Waiting;

	// Number of executions in the lists of Waiting
	int32 NumWaiting = 0;
};
