// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryCreatedTable.h"
#include "QueryEngine/QueryExecutor.h"
#include "QueryEngine/QueryHandleIdentity.h"
#include "QueryEngine/QueryHandleTable.h"
#include "QueryEngine/QueryList.h"
#include "QueryEngine/QueryOpenedTable.h"
#include "QueryEngine/QueryRecordTable.h"
#include "QueryEngine/QuerySession.h"

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "HAL/Platform.h"
#include "Templates/UniquePtr.h"

class IQueryFileSystem;

class FQuerySession final : public IQuerySession
{
public:
	explicit FQuerySession(IQueryFileSystem& InFileSystem);
	virtual ~FQuerySession() override;

	FQuerySession(const FQuerySession&) = delete;
	FQuerySession& operator=(const FQuerySession&) = delete;

	virtual void BeginSession(TConstArrayView<FQueryHash> ChangedExternalQueries) override;
	virtual TArray<FExternalQuery> GetExternalQueries() const override;
	virtual void Execute(const TQueryHandleUntyped& Target) override;

	virtual IQueryFileSystem& GetFileSystem() override { return FileSystem; }

	virtual FQueryCounters GetQueryCounters() const override;
	virtual TArray<FNamedQueryCounters> GetQueryCountersByName() const override;
	virtual FQueryMemoryStats GetMemoryStats() const override;
	virtual TArray<FHandleGroupStats> GetHandleStats(bool bByQuery) const override;

	virtual void CreateDataItem(const FQueryHash& Identity, const FQueryHash& ProducingQuery) override;
	virtual void FinalizeDataItem(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type) override;
	virtual void FinalizeDataItemBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes) override;
	virtual void FinalizeEmptyDataItem(const FQueryHash& Identity) override;

	virtual void ForwardDataItem(const FQueryHash& Identity, const FQueryHash& Target) override;
	virtual FHandleIndex GetDataItemForward(FHandleIndex Handle) override;
	virtual FQueryHash GetDataItemIdentity(FHandleIndex Handle) override;
	virtual void DemandDataItem(const FQueryHash& Identity) override;
	virtual void DemandDataItem(FHandleIndex Handle) override;

	virtual EDataItemState GetDataItemState(const FQueryHash& Identity) override;
	virtual EDataItemState GetDataItemState(FHandleIndex Handle) override;
	virtual FQueryHash GetDataItemProducingQuery(const FQueryHash& Identity) override;
	virtual FQueryIndex GetDataItemProducingQuery(FHandleIndex Handle) override;
	virtual FDataItemRead ReadDataItem(const FQueryHash& Identity, const FDataItemType* ReaderType) override;
	virtual FMemoryView GetDataItemBytes(const FQueryHash& Identity) override;
	virtual FQueryHash GetDataItemContentHash(const FQueryHash& Identity) override;

protected:
	virtual FQueryRegistration& AddQueryRegistration(TUniquePtr<FQueryRegistration>&& Registration) override;
	virtual FQueryRegistration* ReinitializeQueryRegistration(UPTRINT Function, const ANSICHAR* Name) override;
	virtual FQueryRegistration& FindQueryRegistrationByAddress(UPTRINT Function) override;
	virtual FQueryHash FindOrAddQuery(FQueryRegistration& Registration, const FQueryHash& Identity, FMemoryView Arguments, TConstArrayView<FQueryHash> InputHandles) override;

private:
	// Calls the function of every FQueryRegistrar, then finalizes every registration. Can be called again.
	// True if a query the session had already has another ReuseResult than before.
	bool RegisterQueries();

	// True if a type in SchemaHashes has another schema hash than the one there, which is then replaced
	bool UpdateSchemaHashes();

	// Demands the query that produces the handle, and the same for each handle it forwards to.
	// Each is marked as demanded, so that a forward it gets later is followed when it is made.
	void DemandHandle(FHandleIndex Index);

	// A query that was only requested, or is stale, is queued to run. A suspect one is queued to be checked.
	void DemandQuery(FQueryIndex QueryIndex);

	// Queues the query to run, and demands its input handles.
	void QueueToRun(FExecutionRecord& Record);

	// Puts what a finished run came back with into the query's record: the handles it made with what they are bound to,
	// and the handles it opened. The handles of its last run that it did not make again are orphaned.
	void FinishQuery(FQueryRunOutcome& Outcome);

	// Moves each of RecordsToAdvance as far as it can go, until there is none
	void AdvanceRecords();

	// Starts the queued query if each of its inputs is finalized. If not, it waits on the first that is not.
	void AdvanceQueuedQuery(FExecutionRecord& Record);

	// Requests each handle the old run of the suspect query opened, in order. The query waits on one that is not
	// finalized yet. If every one has the content hash the old run saw, the query's handles are bound to the content
	// hashes of the old result and it is completed without running. At the first that differs the query is queued to run.
	void AdvanceSuspectCheck(FExecutionRecord& Record);

	// The handle was finalized or forwarded. What waits on it goes on, unless it was forwarded to a handle that is
	// pending, which they then wait on.
	void OnHandleBound(FHandleIndex Index);

	void DestroyLiveObjects();

	// The entry of the handle. Metadata that has none gets one, with those that opened it.
	FHandleEntry& FindOrAddHandleEntry(FHandleIndex Index);

	// As FindOrAddHandleEntry, and asserts that the handle is pending
	FHandleEntry& GetPendingHandleEntry(FHandleIndex Index);

	// Pending to orphaned, for each of OldHandles that is not in NewHandles, and its metadata.
	// Asserts that no queued or checked query waits on one: what led it there should have run again first.
	void OrphanHandles(TConstArrayView<FHandleIndex> OldHandles, TConstArrayView<FHandleIndex> NewHandles);

	// The entry at the end of the forwarding chain. Asserts that none on the way is orphaned.
	// bOutForwarded: the handle is not that entry
	FHandleEntry& GetForwardedHandleEntry(FHandleEntry& First, bool* bOutForwarded = nullptr);

	// As GetForwardedHandleEntry, with the state of that entry.
	// Null for metadata that has no entry: OutState is then the state of its handle, and the metadata is empty.
	FHandleEntry* FindForwardedHandleEntry(FHandleIndex Index, EDataItemState& OutState, bool* bOutForwarded = nullptr);

	// Record goes no further until Index is bound. Resolved is what FindForwardedHandleEntry gave for it.
	void WaitForHandle(FExecutionRecord& Record, FHandleIndex Index, FHandleEntry* Resolved);

	// The value of a finalized entry that has one, loaded if it is not live. That of a packed type is its content.
	// Identity is for the messages.
	void* GetLiveObject(FHandleEntry& Handle, const FQueryHash& Identity, const FDataItemType* ReaderType);

	// As FindForwardedHandleEntry, and asserts that it is finalized
	FHandleEntry* FindFinalizedHandleEntry(const FQueryHash& Identity);

	// With CVarPedanticContentHash, logs an error unless the content of the typed entry saves again to the same bytes
	void CheckContentResaves(const FHandleEntry& Handle, const FQueryHash& Identity);

	// Pending to finalized. Bytes go to Contents unless their hash is already there.
	void FinalizeWithContent(FHandleEntry& Handle, TArray64<uint8>&& Bytes);

	// Finalizes a pending handle, and stamps it with the revision if it is not bound to what it was before
	void BindHandle(FHandleEntry& Handle, const FQueryHash& ContentHash, FHandleIndex ForwardedTo);

	IQueryFileSystem& FileSystem;

	// By base identity: every registered query
	TMap<FQueryHash, TUniquePtr<FQueryRegistration>> Registrations;

	// By the address of the query function
	TMap<UPTRINT, FQueryRegistration*> RegistrationsByAddress;

	// True while the functions of the registrars run
	bool bRegistering = false;

	FQueryRecordTable ExecutionRecords;

	// Each query that completed a run while it was registered as external, in the order they first did
	TArray<FExecutionRecord*> ExternalRecords;
	FHandleTable Handles;
	FOpenedHandleTable OpenedHandles;
	FCreatedHandleTable CreatedHandles;
	TMap<FQueryHash, TArray64<uint8>> Contents;

	// Counts the calls of BeginSession
	uint32 Revision = 0;

	// Each type a handle was finalized with, and its schema hash at the time
	TMap<const FDataItemType*, FQueryHash> SchemaHashes;

	FQueryExecutor Executor;

	// Queued and checked queries to look at: new ones, and those that waited on a handle that is now finalized
	TQueryList<FExecutionRecord> RecordsToAdvance;

	// Number of queries that are queued, and that are checked
	int32 NumQueued = 0;
	int32 NumChecking = 0;
};
