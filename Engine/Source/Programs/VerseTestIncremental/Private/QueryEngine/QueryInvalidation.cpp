// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QueryInvalidation.h"

#include "QueryEngine/QueryCreatedTable.h"
#include "QueryEngine/QueryHandle.h"
#include "QueryEngine/QueryHandleIdentity.h"
#include "QueryEngine/QueryHandleTable.h"
#include "QueryEngine/QueryOpenedTable.h"
#include "QueryEngine/QueryRecordTable.h"
#include "QueryEngine/QueryRegistry.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AssertionMacros.h"

static TAutoConsoleVariable<bool> CVarPedanticInvalidation(
	TEXT("VerseIncremental.PedanticInvalidation"),
	true,
	TEXT("At the start of a build, also work out the state of each query from every query and the handles its result says it opened, and assert that the stale check leaves each in that state."));

// Calls Visit with the index of each slot the query produced: its handles, and the metadata of each.
template <typename TVisit>
static void ForEachProducedSlot(const FExecutionRecord& Record, const FCreatedHandleTable& CreatedHandles, TVisit&& Visit)
{
	for (uint32 Offset = 0; Offset < Record.NumCreated; ++Offset)
	{
		const FHandleIndex Index = CreatedHandles[FCreatedIndex{Record.FirstCreated.Value + Offset}].Handle;
		Visit(Index);
		Visit(Index.GetMetadata());
	}
}

// Calls Visit with the entry of each slot the query produced. Metadata that has none is left out.
template <typename THandleTable, typename TVisit>
static void ForEachProducedEntry(const FExecutionRecord& Record, THandleTable& Handles, const FCreatedHandleTable& CreatedHandles, TVisit&& Visit)
{
	for (uint32 Offset = 0; Offset < Record.NumCreated; ++Offset)
	{
		const FHandleIndex Index = CreatedHandles[FCreatedIndex{Record.FirstCreated.Value + Offset}].Handle;
		auto& Handle = Handles[Index];
		Visit(Handle);
		if (Handle.bHasMetadataEntry)
		{
			Visit(Handles[Index.GetMetadata()]);
		}
	}
}

static void ClearHandles(const FExecutionRecord& Record, FHandleTable& Handles, const FCreatedHandleTable& CreatedHandles)
{
	ForEachProducedEntry(Record, Handles, CreatedHandles, [](FHandleEntry& Handle)
	{
		check(Handle.Object == nullptr);
		Handle.State = EDataItemState::Pending;
		Handle.bDemanded = false;
		Handle.bMetadataDemanded = false;
		Handle.ForwardedTo = FHandleIndex();
	});
}

// True unless the handle has a typed value saved with a schema hash its type no longer has.
static bool IsSavedSchemaCurrent(const FHandleEntry& Handle)
{
	return Handle.State != EDataItemState::Finalized || Handle.Type == nullptr || Handle.ContentHash.IsZero() || Handle.SchemaHash == Handle.Type->GetSchemaHash();
}

// True if every typed value the query produced was saved with the schema hash its type has now.
static bool AreProducedSchemasCurrent(const FExecutionRecord& Record, const FHandleTable& Handles, const FCreatedHandleTable& CreatedHandles)
{
	bool bCurrent = true;
	ForEachProducedEntry(Record, Handles, CreatedHandles, [&bCurrent](const FHandleEntry& Handle)
	{
		if (!IsSavedSchemaCurrent(Handle))
		{
			bCurrent = false;
		}
	});
	return bCurrent;
}

// True if the query's registration has the ReuseResult the result was stamped with.
static bool IsReuseResultCurrent(const FExecutionRecord& Record)
{
	return Record.Registration->GetReuseResult() == Record.Result.ReuseResult;
}

// True if the completed query's result was made with a ReuseResult or a schema hash that is not the one now
static bool IsResultOutOfDate(const FExecutionRecord& Record, const FHandleTable& Handles, const FCreatedHandleTable& CreatedHandles)
{
	return !IsReuseResultCurrent(Record) || !AreProducedSchemasCurrent(Record, Handles, CreatedHandles);
}

// Makes stale every query that opened a value the query saved with a schema hash its type no longer has.
// A completed one is added to ToSpread. A suspect one loses its result.
static void InvalidateOpenersOfSavedSchemas(const FExecutionRecord& Record, FQueryRecordTable& ExecutionRecords, FHandleTable& Handles, FOpenedHandleTable& OpenedHandles, const FCreatedHandleTable& CreatedHandles, TArray<FExecutionRecord*>& ToSpread)
{
	ForEachProducedEntry(Record, Handles, CreatedHandles, [&ExecutionRecords, &Handles, &OpenedHandles, &ToSpread](const FHandleEntry& Handle)
	{
		if (IsSavedSchemaCurrent(Handle))
		{
			return;
		}

		for (FOpenedIndex Link = Handle.FirstOpener; Link.IsValid();)
		{
			FExecutionRecord& Opener = ExecutionRecords[OpenedHandles[Link].Opener];
			const bool bOpenedValue = OpenedHandles[Link].Handle.GetIndex().IsMetadata() == IsMetadataIdentity(Handle.Identity);

			// Dropping the result of the opener unlinks it.
			Link = OpenedHandles[Link].Next;

			// Among those that opened a handle are those that opened its metadata while that had no entry, and no value.
			if (!bOpenedValue)
			{
				continue;
			}

			if (Opener.State == EQueryExecutionState::Completed)
			{
				Opener.State = EQueryExecutionState::Stale;
				ToSpread.Add(&Opener);
			}
			else if (Opener.State == EQueryExecutionState::Suspect)
			{
				Opener.State = EQueryExecutionState::Stale;
				DropQueryResult(Opener, Handles, OpenedHandles);
			}
		}
	});
}

void DropQueryResult(FExecutionRecord& Record, FHandleTable& Handles, FOpenedHandleTable& OpenedHandles)
{
	OpenedHandles.Remove(Record.Result.FirstOpened, Record.Result.NumOpened, Handles);
	Record.Result = FQueryResult();
}

// The state the stale check has to leave each query in, from every query and the handles its result says it opened.
// Changes nothing.
static TMap<const FExecutionRecord*, EQueryExecutionState> FindStatesFromEveryQuery(const FQueryRecordTable& ExecutionRecords, const FHandleTable& Handles, const FOpenedHandleTable& OpenedHandles, const FCreatedHandleTable& CreatedHandles, TConstArrayView<FQueryHash> ChangedExternalQueries)
{
	const TSet<FQueryHash> ChangedExternal(ChangedExternalQueries);

	TMap<const FExecutionRecord*, EQueryExecutionState> States;

	// Handle to the queries with a result that opened it: the completed and the suspect ones
	TMap<FHandleIndex, TArray<const FExecutionRecord*>> Openers;

	TArray<const FExecutionRecord*> ToSpread;

	for (uint32 Value = 1; Value < ExecutionRecords.Num(); ++Value)
	{
		const FExecutionRecord& Record = ExecutionRecords[FQueryIndex{Value}];
		EQueryExecutionState& State = States.Add(&Record, Record.State);

		for (uint32 Offset = 0; Offset < Record.Result.NumOpened; ++Offset)
		{
			Openers.FindOrAdd(OpenedHandles[FOpenedIndex{Record.Result.FirstOpened.Value + Offset}].Handle.GetIndex()).Add(&Record);
		}

		if (Record.State != EQueryExecutionState::Completed)
		{
			if (Record.State == EQueryExecutionState::Suspect && !IsReuseResultCurrent(Record))
			{
				State = EQueryExecutionState::Stale;
			}
			continue;
		}

		if (ChangedExternal.Contains(Record.Request.Identity) || IsResultOutOfDate(Record, Handles, CreatedHandles))
		{
			State = EQueryExecutionState::Stale;
			ToSpread.Add(&Record);
		}
	}

	// A query that opened a value saved with another schema read it by that schema.
	for (uint32 Value = 1; Value < ExecutionRecords.Num(); ++Value)
	{
		ForEachProducedSlot(ExecutionRecords[FQueryIndex{Value}], CreatedHandles, [&Handles, &Openers, &States, &ToSpread](FHandleIndex Index)
		{
			const TArray<const FExecutionRecord*>* HandleOpeners = Openers.Find(Index);
			const FHandleEntry* Handle = Handles.FindEntry(Index);
			if (HandleOpeners == nullptr || Handle == nullptr || IsSavedSchemaCurrent(*Handle))
			{
				return;
			}

			for (const FExecutionRecord* Opener : *HandleOpeners)
			{
				EQueryExecutionState& State = States.FindChecked(Opener);
				if (State == EQueryExecutionState::Completed)
				{
					ToSpread.Add(Opener);
				}
				if (State == EQueryExecutionState::Completed || State == EQueryExecutionState::Suspect)
				{
					State = EQueryExecutionState::Stale;
				}
			}
		});
	}

	while (!ToSpread.IsEmpty())
	{
		ForEachProducedSlot(*ToSpread.Pop(), CreatedHandles, [&Openers, &States, &ToSpread](FHandleIndex Index)
		{
			const TArray<const FExecutionRecord*>* HandleOpeners = Openers.Find(Index);
			if (HandleOpeners == nullptr)
			{
				return;
			}

			for (const FExecutionRecord* Opener : *HandleOpeners)
			{
				EQueryExecutionState& State = States.FindChecked(Opener);
				if (State == EQueryExecutionState::Completed)
				{
					State = EQueryExecutionState::Suspect;
					ToSpread.Add(Opener);
				}
			}
		});
	}
	return States;
}

void InvalidateQueries(FQueryRecordTable& ExecutionRecords, FHandleTable& Handles, FOpenedHandleTable& OpenedHandles, const FCreatedHandleTable& CreatedHandles, TConstArrayView<FQueryHash> ChangedExternalQueries, bool bCheckEveryQuery)
{
	const bool bPedantic = CVarPedanticInvalidation.GetValueOnAnyThread();

	TMap<const FExecutionRecord*, EQueryExecutionState> ExpectedStates;
	if (bPedantic)
	{
		ExpectedStates = FindStatesFromEveryQuery(ExecutionRecords, Handles, OpenedHandles, CreatedHandles, ChangedExternalQueries);
	}

	// Invalidated queries whose openers are still to be marked
	TArray<FExecutionRecord*> ToSpread;

	for (const FQueryHash& Identity : ChangedExternalQueries)
	{
		// A query left stale or suspect by an earlier build is already cleared, and so is everything that opened it.
		const FQueryIndex QueryIndex = ExecutionRecords.Find(Identity);
		if (QueryIndex.IsValid() && ExecutionRecords[QueryIndex].State == EQueryExecutionState::Completed)
		{
			ExecutionRecords[QueryIndex].State = EQueryExecutionState::Stale;
			ToSpread.Add(&ExecutionRecords[QueryIndex]);
		}
	}

	if (bCheckEveryQuery)
	{
		for (uint32 Value = 1; Value < ExecutionRecords.Num(); ++Value)
		{
			FExecutionRecord& Record = ExecutionRecords[FQueryIndex{Value}];

			if (Record.State == EQueryExecutionState::Completed)
			{
				if (IsResultOutOfDate(Record, Handles, CreatedHandles))
				{
					Record.State = EQueryExecutionState::Stale;
					ToSpread.Add(&Record);
					InvalidateOpenersOfSavedSchemas(Record, ExecutionRecords, Handles, OpenedHandles, CreatedHandles, ToSpread);
				}
			}
			else if (Record.State == EQueryExecutionState::Suspect && !IsReuseResultCurrent(Record))
			{
				// A suspect one kept its result, which must not be reused either.
				Record.State = EQueryExecutionState::Stale;
				DropQueryResult(Record, Handles, OpenedHandles);
			}
		}
	}

	while (!ToSpread.IsEmpty())
	{
		FExecutionRecord& Record = *ToSpread.Pop();

		ForEachProducedEntry(Record, Handles, CreatedHandles, [&ExecutionRecords, &OpenedHandles, &ToSpread](const FHandleEntry& Handle)
		{
			for (FOpenedIndex Link = Handle.FirstOpener; Link.IsValid(); Link = OpenedHandles[Link].Next)
			{
				FExecutionRecord& Opener = ExecutionRecords[OpenedHandles[Link].Opener];
				if (Opener.State == EQueryExecutionState::Completed)
				{
					Opener.State = EQueryExecutionState::Suspect;
					ToSpread.Add(&Opener);
				}
			}
		});

		ClearHandles(Record, Handles, CreatedHandles);

		// Only a suspect query keeps its result, to compare against.
		if (Record.State == EQueryExecutionState::Stale)
		{
			DropQueryResult(Record, Handles, OpenedHandles);
		}
	}

	if (bPedantic)
	{
		for (const TPair<const FExecutionRecord*, EQueryExecutionState>& Expected : ExpectedStates)
		{
			checkf(Expected.Key->State == Expected.Value, TEXT("The stale check left query %ls in state %d. A check of every query gives state %d."),
				*LexToString(Expected.Key->Request.Identity), static_cast<int32>(Expected.Key->State), static_cast<int32>(Expected.Value));
		}
	}
}
