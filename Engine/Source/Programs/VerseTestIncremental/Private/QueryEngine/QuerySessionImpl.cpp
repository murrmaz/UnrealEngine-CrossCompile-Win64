// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QuerySessionImpl.h"

#include "QueryEngine/QueryInvalidation.h"
#include "QueryEngine/QueryRegistry.h"

#include "HAL/IConsoleManager.h"
#include "HAL/UnrealMemory.h"
#include "Logging/LogMacros.h"
#include "Misc/AssertionMacros.h"
#include "Misc/CString.h"
#include "Templates/UnrealTemplate.h"

DEFINE_LOG_CATEGORY_STATIC(LogVerseQuerySession, Display, All);

static TAutoConsoleVariable<bool> CVarPedanticContentHash(
	TEXT("VerseIncremental.PedanticContentHash"),
	false,
	TEXT("When a typed data item is finalized, load its saved blob into a scratch value, save that again, and report an error if the hash differs from the content hash."));

FQuerySession::FQuerySession(IQueryFileSystem& InFileSystem)
	: FileSystem(InFileSystem)
	, Executor(*this)
{
	check(GCurrentQuerySession == nullptr);
	GCurrentQuerySession = this;
}

bool FQuerySession::RegisterQueries()
{
	// Each is started over by the registrar that registers it
	TMap<const FQueryRegistration*, FQueryHash> ReuseResultsBefore;
	ReuseResultsBefore.Reserve(Registrations.Num());
	for (const TPair<FQueryHash, TUniquePtr<FQueryRegistration>>& Registration : Registrations)
	{
		ReuseResultsBefore.Add(Registration.Value.Get(), Registration.Value->GetReuseResult());
	}

	bRegistering = true;
	for (const FQueryRegistrar* Registrar = FQueryRegistrar::GetFirst(); Registrar != nullptr; Registrar = Registrar->Next)
	{
		Registrar->RegisterQueries(*this);
	}
	bRegistering = false;

	for (const TPair<FQueryHash, TUniquePtr<FQueryRegistration>>& Registration : Registrations)
	{
		// Still finalized from the time before: nothing registered it this time
		checkf(!Registration.Value->IsFinalized(), TEXT("Query %hs was registered before and is not any more."), Registration.Value->Name);

		Registration.Value->Finalize();
	}

	for (const TPair<const FQueryRegistration*, FQueryHash>& Before : ReuseResultsBefore)
	{
		if (Before.Key->GetReuseResult() != Before.Value)
		{
			return true;
		}
	}
	return false;
}

bool FQuerySession::UpdateSchemaHashes()
{
	bool bChanged = false;
	for (TPair<const FDataItemType*, FQueryHash>& SchemaHash : SchemaHashes)
	{
		const FQueryHash HashNow = SchemaHash.Key->GetSchemaHash();
		if (HashNow != SchemaHash.Value)
		{
			SchemaHash.Value = HashNow;
			bChanged = true;
		}
	}
	return bChanged;
}

FQueryRegistration* FQuerySession::ReinitializeQueryRegistration(UPTRINT Function, const ANSICHAR* Name)
{
	checkf(bRegistering, TEXT("Query `%hs` was registered outside the function of an FQueryRegistrar."), Name);

	FQueryRegistration* const* Found = RegistrationsByAddress.Find(Function);
	if (Found == nullptr)
	{
		return nullptr;
	}

	FQueryRegistration* Registration = *Found;
	checkf(FCStringAnsi::Strcmp(Registration->Name, Name) == 0, TEXT("Query `%hs` was registered before as `%hs`."), Name, Registration->Name);

	// Not finalized: registered earlier in this same pass
	checkf(Registration->IsFinalized(), TEXT("Query `%hs` was registered twice."), Name);
	Registration->Initialize();
	return Registration;
}

FQueryRegistration& FQuerySession::AddQueryRegistration(TUniquePtr<FQueryRegistration>&& Registration)
{
	checkf(bRegistering, TEXT("Query `%hs` was registered outside the function of an FQueryRegistrar."), Registration->Name);
	checkf(!RegistrationsByAddress.Contains(Registration->Function), TEXT("Query `%hs` was registered twice."), Registration->Name);
	for (const TPair<FQueryHash, TUniquePtr<FQueryRegistration>>& Existing : Registrations)
	{
		checkf(FCStringAnsi::Strcmp(Existing.Value->Name, Registration->Name) != 0, TEXT("Two queries are registered as `%hs`."), Registration->Name);
	}

	RegistrationsByAddress.Add(Registration->Function, Registration.Get());
	const FQueryHash BaseIdentity = Registration->BaseIdentity;
	return *Registrations.Add(BaseIdentity, MoveTemp(Registration));
}

FQueryRegistration& FQuerySession::FindQueryRegistrationByAddress(UPTRINT Function)
{
	FQueryRegistration* const* Registration = RegistrationsByAddress.Find(Function);
	checkf(Registration != nullptr, TEXT("A query function was requested that no FQueryRegistrar registers."));

	return **Registration;
}

FQuerySession::~FQuerySession()
{
	check(GCurrentQuerySession == this);
	GCurrentQuerySession = nullptr;

	DestroyLiveObjects();
}

void FQuerySession::DestroyLiveObjects()
{
	for (uint32 Value = 1; Value < Handles.Num(); ++Value)
	{
		FHandleEntry& Handle = Handles[FHandleIndex{Value}];
		if (Handle.Object != nullptr)
		{
			Handle.Type->Destroy(Handle.Object);
			FMemory::Free(Handle.Object);
			Handle.Object = nullptr;
		}
	}
}

void FQuerySession::BeginSession(TConstArrayView<FQueryHash> ChangedExternalQueries)
{
	check(NumChecking == 0 && NumQueued == 0 && !Executor.HasReadyQuery() && Executor.GetNumWaitingQueries() == 0);

	const bool bReuseResultChanged = RegisterQueries();
	const bool bSchemaHashChanged = UpdateSchemaHashes();

	++Revision;

	DestroyLiveObjects();
	InvalidateQueries(ExecutionRecords, Handles, OpenedHandles, CreatedHandles, ChangedExternalQueries, bReuseResultChanged || bSchemaHashChanged);
}

TArray<FExternalQuery> FQuerySession::GetExternalQueries() const
{
	TArray<FExternalQuery> Queries;
	for (const FExecutionRecord* ExternalRecord : ExternalRecords)
	{
		const FExecutionRecord& Record = *ExternalRecord;
		if (Record.State != EQueryExecutionState::Completed)
		{
			continue;
		}

		const FQueryRegistration* Registration = Record.Registration;
		check(Registration != nullptr);

		// It may have been registered again since, as a query that is not external
		if (Registration->GetValidation() == EQueryValidation::External)
		{
			Queries.Add(FExternalQuery{Record.Request.Identity, Record.Request.BaseIdentity, MakeHandleIdentity(Record.Request.Identity, 0), MakeMemoryView(Record.Request.Arguments)});
		}
	}
	return Queries;
}

void FQuerySession::Execute(const TQueryHandleUntyped& Target)
{
	check(!Target.Identity.IsZero());
	DemandHandle(Handles.FindChecked(Target.Identity));

	AdvanceRecords();

	while (Executor.HasReadyQuery())
	{
		FQueryRunOutcome Outcome = Executor.RunNextQuery();

		if (Outcome.bFinished)
		{
			FinishQuery(Outcome);
		}

		AdvanceRecords();
	}

	checkf(NumChecking == 0 && NumQueued == 0 && Executor.GetNumWaitingQueries() == 0, TEXT("%d checked, %d pending and %d suspended queries, and none can go on: each waits for a handle that nothing fills in."), NumChecking, NumQueued, Executor.GetNumWaitingQueries());
	check(GetDataItemState(Target.Identity) == EDataItemState::Finalized);
}

void FQuerySession::FinishQuery(FQueryRunOutcome& Outcome)
{
	const FQueryIndex QueryIndex = Outcome.Query;
	FExecutionRecord& Record = ExecutionRecords[QueryIndex];
	const FQueryRegistration* Registration = Record.Registration;
	check(Registration != nullptr);

	Record.State = EQueryExecutionState::Completed;
	Record.VerifiedAt = Revision;
	++Record.Registration->Counters.NumRun;
	Record.Registration->Counters.NumOpened += static_cast<uint64>(Outcome.OpenedHandles.Num());
	Record.Registration->Counters.NumCreated += static_cast<uint64>(Outcome.CreatedHandles.Num());

	if (Registration->GetValidation() == EQueryValidation::External && !Record.bListedAsExternal)
	{
		Record.bListedAsExternal = true;
		ExternalRecords.Add(&Record);
	}

	// The first is the output, which the record has
	TArray<FHandleIndex, TInlineAllocator<16>> Created;
	Created.Reserve(Outcome.CreatedHandles.Num());
	check(Handles[Record.OutputHandle].Identity == Outcome.CreatedHandles[0]);
	Created.Add(Record.OutputHandle);
	for (int32 Index = 1; Index < Outcome.CreatedHandles.Num(); ++Index)
	{
		Created.Add(Handles.FindChecked(Outcome.CreatedHandles[Index]));
	}

	if (Record.NumCreated != 0)
	{
		TArray<FHandleIndex, TInlineAllocator<16>> OldCreated;
		for (uint32 Offset = 0; Offset < Record.NumCreated; ++Offset)
		{
			OldCreated.Add(CreatedHandles[FCreatedIndex{Record.FirstCreated.Value + Offset}].Handle);
		}
		OrphanHandles(OldCreated, Created);
	}

	const uint32 NumCreated = static_cast<uint32>(Created.Num());
	if (Record.NumCreated != NumCreated)
	{
		CreatedHandles.Remove(Record.FirstCreated, Record.NumCreated);
		Record.FirstCreated = CreatedHandles.Add(NumCreated);
		Record.NumCreated = NumCreated;
	}

	// A query that runs has no result: it was dropped when the query was invalidated, or when its check found a change
	check(Record.Result.NumOpened == 0);

	FQueryResult& Result = Record.Result;
	Result = FQueryResult();
	Result.ReuseResult = Registration->GetReuseResult();

	// A query does not depend on what it made itself
	int32 NumOpened = 0;
	for (const FOpenedHandle Opened : Outcome.OpenedHandles)
	{
		if (Handles[Opened.Handle.GetIndex().GetHandle()].ProducingQuery != QueryIndex)
		{
			Outcome.OpenedHandles[NumOpened] = Opened;
			++NumOpened;
		}
	}
	const TConstArrayView<FOpenedHandle> OpenedByQuery = Outcome.OpenedHandles.Left(NumOpened);

	const auto RecordSlot = [this, Registration](FHandleIndex OwnIndex, uint32 Index, const ANSICHAR* What, FHandleIndex& OutForward, FQueryHash& OutContentHash)
	{
		// The slot's own state: one that was forwarded may not have a value yet.
		const FHandleEntry& OwnHandle = Handles[OwnIndex];
		checkf(OwnHandle.State == EDataItemState::Finalized, TEXT("Query %hs returned without finalizing %hs %u, %s."), Registration->Name, What, Index, *LexToString(OwnHandle.Identity));

		OutForward = OwnHandle.ForwardedTo;
		OutContentHash = OwnHandle.ForwardedTo.IsValid() ? FQueryHash() : OwnHandle.ContentHash;
	};

	for (uint32 Index = 0; Index < NumCreated; ++Index)
	{
		const FHandleIndex OwnIndex = Created[static_cast<int32>(Index)];

		FCreatedEntry& Entry = CreatedHandles[FCreatedIndex{Record.FirstCreated.Value + Index}];
		Entry = FCreatedEntry();
		Entry.Handle = OwnIndex;
		RecordSlot(OwnIndex, Index, "its handle", Entry.Forward, Entry.ContentHash);
		if (Handles[OwnIndex].bHasMetadataEntry)
		{
			RecordSlot(OwnIndex.GetMetadata(), Index, "the metadata of its handle", Entry.MetadataForward, Entry.MetadataContentHash);
		}
	}

	Result.NumOpened = static_cast<uint32>(OpenedByQuery.Num());
	Result.FirstOpened = OpenedHandles.Add(QueryIndex, OpenedByQuery, Handles);
}

void FQuerySession::CreateDataItem(const FQueryHash& Identity, const FQueryHash& ProducingQuery)
{
	const FQueryIndex ProducingIndex = ExecutionRecords.FindChecked(ProducingQuery);

	const FHandleIndex ExistingIndex = Handles.Find(Identity);
	if (ExistingIndex.IsValid())
	{
		// The query ran before and made this handle then. Invalidation cleared it, or a run that did not make it orphaned it.
		FHandleEntry& Existing = Handles[ExistingIndex];
		check(Existing.ProducingQuery == ProducingIndex && Existing.State != EDataItemState::Finalized);
		Existing.State = EDataItemState::Pending;
		if (Existing.bHasMetadataEntry)
		{
			Handles[ExistingIndex.GetMetadata()].State = EDataItemState::Pending;
		}
		return;
	}

	Handles.Add(Identity, ProducingIndex);
}

FQueryCounters FQuerySession::GetQueryCounters() const
{
	FQueryCounters Total;
	for (const TPair<FQueryHash, TUniquePtr<FQueryRegistration>>& Registration : Registrations)
	{
		Total = Total + Registration.Value->Counters;
	}
	return Total;
}

TArray<FNamedQueryCounters> FQuerySession::GetQueryCountersByName() const
{
	TArray<FNamedQueryCounters> Queries;
	for (const TPair<FQueryHash, TUniquePtr<FQueryRegistration>>& Registration : Registrations)
	{
		const FQueryCounters& Counters = Registration.Value->Counters;
		if (Counters.NumRun != 0 || Counters.NumRevalidated != 0 || Counters.NumReusedFinished != 0 || Counters.NumReusedInProgress != 0)
		{
			Queries.Add(FNamedQueryCounters{Registration.Value->Name, Counters});
		}
	}

	Queries.Sort([](const FNamedQueryCounters& A, const FNamedQueryCounters& B)
	{
		return FCStringAnsi::Strcmp(A.Name, B.Name) < 0;
	});
	return Queries;
}

void FQuerySession::FinalizeDataItem(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type)
{
	check(Type != nullptr);

	const FHandleIndex Index = Handles.FindChecked(Identity);
	FHandleEntry& Handle = GetPendingHandleEntry(Index);

	Handle.Type = Type;
	Handle.SchemaHash = Type->GetSchemaHash();
	SchemaHashes.Add(Type, Handle.SchemaHash);
	FinalizeWithContent(Handle, MoveTemp(Saved));
	CheckContentResaves(Handle, Identity);
	OnHandleBound(Index);
}

void FQuerySession::CheckContentResaves(const FHandleEntry& Handle, const FQueryHash& Identity)
{
	if (!CVarPedanticContentHash.GetValueOnAnyThread())
	{
		return;
	}

	TArray64<uint8> BlobAgain;
	if (!Handle.Type->Resave(MakeMemoryView(Contents.FindChecked(Handle.ContentHash)), BlobAgain))
	{
		UE_LOGF(LogVerseQuerySession, Error, "Handle %ls: the saved value could not be loaded back.", *LexToString(Identity));
		return;
	}

	const FQueryHash HashAgain = FQueryHash::HashBuffer(BlobAgain.GetData(), static_cast<uint64>(BlobAgain.Num()));
	if (HashAgain != Handle.ContentHash)
	{
		UE_LOGF(LogVerseQuerySession, Error, "Handle %ls: the value does not survive a save and load. Content hash %ls, after loading and saving again %ls.",
			*LexToString(Identity), *LexToString(Handle.ContentHash), *LexToString(HashAgain));
	}
}

void FQuerySession::FinalizeDataItemBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes)
{
	const FHandleIndex Index = Handles.FindChecked(Identity);
	FHandleEntry& Handle = GetPendingHandleEntry(Index);

	FinalizeWithContent(Handle, MoveTemp(Bytes));
	OnHandleBound(Index);
}

void FQuerySession::FinalizeWithContent(FHandleEntry& Handle, TArray64<uint8>&& Bytes)
{
	BindHandle(Handle, FQueryHash::HashBuffer(Bytes.GetData(), static_cast<uint64>(Bytes.Num())), FHandleIndex());

	if (!Contents.Contains(Handle.ContentHash))
	{
		Contents.Add(Handle.ContentHash, MoveTemp(Bytes));
	}
}

void FQuerySession::BindHandle(FHandleEntry& Handle, const FQueryHash& ContentHash, FHandleIndex ForwardedTo)
{
	check(Handle.State == EDataItemState::Pending);

	const bool bForwardChanged = ForwardedTo != Handle.LastForwardedTo;
	if (bForwardChanged || ContentHash != Handle.ContentHash)
	{
		Handle.ChangedAt = Revision;
	}
	if (bForwardChanged || ContentHash.IsZero() != Handle.ContentHash.IsZero())
	{
		Handle.EmptinessChangedAt = Revision;
	}

	Handle.ContentHash = ContentHash;
	Handle.ForwardedTo = ForwardedTo;
	Handle.LastForwardedTo = ForwardedTo;
	Handle.State = EDataItemState::Finalized;
}

void FQuerySession::FinalizeEmptyDataItem(const FQueryHash& Identity)
{
	const FHandleIndex Index = Handles.FindChecked(Identity);
	if (Handles.FindEntry(Index) == nullptr)
	{
		// Metadata that has no entry stays that way: it is bound when its handle is, which comes next.
		checkf(Handles[Index.GetHandle()].State == EDataItemState::Pending, TEXT("The metadata of handle %ls was finalized after the handle."), *LexToString(Identity));
		return;
	}

	FHandleEntry& Handle = GetPendingHandleEntry(Index);

	BindHandle(Handle, FQueryHash(), FHandleIndex());
	OnHandleBound(Index);
}

void FQuerySession::OnHandleBound(FHandleIndex Index)
{
	Executor.NotifyHandleBound(Index);
	if (!Index.IsMetadata())
	{
		// Its metadata is bound with it, if that has no entry
		Executor.NotifyHandleBound(Index.GetMetadata());
	}

	FHandleEntry& Handle = Handles[Index];
	if (Handle.Waiting.IsEmpty())
	{
		return;
	}

	// Those that wait for the metadata go on, whatever the handle is forwarded to. The others look again.
	FHandleEntry& ResolvedHandle = GetForwardedHandleEntry(Handle);
	if (ResolvedHandle.State == EDataItemState::Finalized || Handle.bMetadataWaiting)
	{
		RecordsToAdvance.Append(MoveTemp(Handle.Waiting));
	}
	else
	{
		ResolvedHandle.Waiting.Append(MoveTemp(Handle.Waiting));
	}
	Handle.bMetadataWaiting = false;
}

void FQuerySession::ForwardDataItem(const FQueryHash& Identity, const FQueryHash& Target)
{
	const FHandleIndex Index = Handles.FindChecked(Identity);
	FHandleEntry& Handle = GetPendingHandleEntry(Index);

	const FHandleIndex TargetIndex = Target.IsZero() ? FHandleIndex() : Handles.FindChecked(Target);
	if (TargetIndex.IsValid())
	{
		// A forward leads to an entry
		FindOrAddHandleEntry(TargetIndex);
	}

	for (FHandleIndex Link = TargetIndex; Link.IsValid(); Link = Handles[Link].ForwardedTo)
	{
		checkf(&Handles[Link] != &Handle, TEXT("Handle %ls was forwarded to itself, through %ls."), *LexToString(Identity), *LexToString(Target));
	}

	BindHandle(Handle, FQueryHash(), TargetIndex);

	// Those that asked for this handle did so before it had a forward.
	if (Handle.bDemanded)
	{
		DemandHandle(TargetIndex);
	}

	OnHandleBound(Index);
}

void FQuerySession::DemandDataItem(const FQueryHash& Identity)
{
	DemandHandle(Handles.FindChecked(Identity));
}

void FQuerySession::DemandDataItem(FHandleIndex Handle)
{
	DemandHandle(Handle);
}

FHandleIndex FQuerySession::GetDataItemForward(FHandleIndex Handle)
{
	const FHandleEntry* Entry = Handles.FindEntry(Handle);
	return Entry != nullptr ? Entry->ForwardedTo : FHandleIndex();
}

FQueryHash FQuerySession::GetDataItemIdentity(FHandleIndex Handle)
{
	const FHandleEntry& Entry = Handles[Handle.GetHandle()];
	return Handle.IsMetadata() ? MakeMetadataIdentity(Entry.Identity) : Entry.Identity;
}

EDataItemState FQuerySession::GetDataItemState(const FQueryHash& Identity)
{
	return GetDataItemState(Handles.FindChecked(Identity));
}

EDataItemState FQuerySession::GetDataItemState(FHandleIndex Handle)
{
	EDataItemState State;
	FindForwardedHandleEntry(Handle, State);
	return State;
}

FQueryIndex FQuerySession::GetDataItemProducingQuery(FHandleIndex Handle)
{
	// Its query makes the metadata of a handle too
	return Handles[Handle.GetHandle()].ProducingQuery;
}

FQueryHash FQuerySession::GetDataItemProducingQuery(const FQueryHash& Identity)
{
	return ExecutionRecords[GetDataItemProducingQuery(Handles.FindChecked(Identity))].Request.Identity;
}

FDataItemRead FQuerySession::ReadDataItem(const FQueryHash& Identity, const FDataItemType* ReaderType)
{
	FDataItemRead Read;
	Read.Handle = Handles.FindChecked(Identity);
	FHandleEntry* Resolved = FindForwardedHandleEntry(Read.Handle, Read.State, &Read.bForwarded);
	if (Resolved == nullptr)
	{
		return Read;
	}
	FHandleEntry& Handle = *Resolved;

	if (Handle.State == EDataItemState::Finalized)
	{
		Read.ContentHash = Handle.ContentHash;
		if (ReaderType != nullptr && !Handle.ContentHash.IsZero())
		{
			Read.Object = GetLiveObject(Handle, Identity, ReaderType);
		}
	}
	return Read;
}

void* FQuerySession::GetLiveObject(FHandleEntry& Handle, const FQueryHash& Identity, const FDataItemType* ReaderType)
{
	// The value is read as the type it was finalized as, or as one of that type's declared bases.
	bool bReadableAsType = false;
	for (const FDataItemType* Type = Handle.Type; Type != nullptr && !bReadableAsType; Type = Type->GetBase())
	{
		bReadableAsType = Type == ReaderType;
	}
	checkf(bReadableAsType, TEXT("Handle %s holds %s and was read as %s."), *LexToString(Identity), Handle.Type != nullptr ? *Handle.Type->GetTypeName() : TEXT("raw bytes"), *ReaderType->GetTypeName());

	if (Handle.Object == nullptr)
	{
		checkf(Handle.SchemaHash == Handle.Type->GetSchemaHash(), TEXT("Handle %s: the value was saved with another schema of %s."), *LexToString(Identity), *Handle.Type->GetTypeName());

		if (Handle.Type->IsPacked())
		{
			// Read where it is. The bytes of a content do not move, and are not a live object to destroy.
			return Contents.FindChecked(Handle.ContentHash).GetData();
		}

		Handle.Object = Handle.Type->Load(MakeMemoryView(Contents.FindChecked(Handle.ContentHash)));
		checkf(Handle.Object != nullptr, TEXT("Handle %s: the saved value could not be loaded."), *LexToString(Identity));
	}
	return Handle.Object;
}

FMemoryView FQuerySession::GetDataItemBytes(const FQueryHash& Identity)
{
	const FHandleEntry* Handle = FindFinalizedHandleEntry(Identity);
	if (Handle == nullptr)
	{
		return FMemoryView();
	}
	checkf(Handle->Type == nullptr, TEXT("Handle %ls holds a typed value, not raw bytes."), *LexToString(Identity));
	return Handle->ContentHash.IsZero() ? FMemoryView() : MakeMemoryView(Contents.FindChecked(Handle->ContentHash));
}

FQueryHash FQuerySession::GetDataItemContentHash(const FQueryHash& Identity)
{
	const FHandleEntry* Handle = FindFinalizedHandleEntry(Identity);
	return Handle != nullptr ? Handle->ContentHash : FQueryHash();
}

FHandleEntry& FQuerySession::FindOrAddHandleEntry(FHandleIndex Index)
{
	if (FHandleEntry* Entry = Handles.FindEntry(Index))
	{
		return *Entry;
	}

	FHandleEntry& Entry = Handles.AddMetadataEntry(Index);
	OpenedHandles.MoveToMetadataEntry(Index, Handles);
	return Entry;
}

FHandleEntry& FQuerySession::GetPendingHandleEntry(FHandleIndex Index)
{
	FHandleEntry& Handle = FindOrAddHandleEntry(Index);
	checkf(Handle.State == EDataItemState::Pending, TEXT("Handle %ls was finalized twice."), *LexToString(Handle.Identity));
	return Handle;
}

void FQuerySession::OrphanHandles(TConstArrayView<FHandleIndex> OldHandles, TConstArrayView<FHandleIndex> NewHandles)
{
	if (OldHandles.IsEmpty())
	{
		return;
	}

	const TSet<FHandleIndex> Kept(NewHandles);
	for (const FHandleIndex OldIndex : OldHandles)
	{
		if (Kept.Contains(OldIndex))
		{
			continue;
		}

		const auto Orphan = [](FHandleEntry& Handle)
		{
			check(Handle.State == EDataItemState::Pending && Handle.Object == nullptr);
			checkf(Handle.Waiting.IsEmpty(), TEXT("A query waits on handle %ls, which is orphaned: the query that made it ran again and did not make it."), *LexToString(Handle.Identity));
			Handle.State = EDataItemState::Orphaned;
			Handle.bDemanded = false;
			Handle.bMetadataDemanded = false;
		};

		FHandleEntry& Old = Handles[OldIndex];
		Orphan(Old);
		if (Old.bHasMetadataEntry)
		{
			Orphan(Handles[OldIndex.GetMetadata()]);
		}
	}
}

FHandleEntry* FQuerySession::FindForwardedHandleEntry(FHandleIndex Index, EDataItemState& OutState, bool* bOutForwarded)
{
	FHandleEntry* First = Handles.FindEntry(Index);
	if (First == nullptr)
	{
		const FHandleEntry& Handle = Handles[Index.GetHandle()];
		checkf(Handle.State != EDataItemState::Orphaned, TEXT("Handle %ls is orphaned: the query that made it ran again and did not make it."), *LexToString(Handle.Identity));
		if (bOutForwarded != nullptr)
		{
			*bOutForwarded = false;
		}
		OutState = Handle.State;
		return nullptr;
	}

	FHandleEntry& Resolved = GetForwardedHandleEntry(*First, bOutForwarded);
	OutState = Resolved.State;
	return &Resolved;
}

void FQuerySession::WaitForHandle(FExecutionRecord& Record, FHandleIndex Index, FHandleEntry* Resolved)
{
	if (Resolved != nullptr)
	{
		Resolved->Waiting.Add(Record);
		return;
	}

	FHandleEntry& Handle = Handles[Index.GetHandle()];
	Handle.Waiting.Add(Record);
	Handle.bMetadataWaiting = true;
}

FHandleEntry& FQuerySession::GetForwardedHandleEntry(FHandleEntry& First, bool* bOutForwarded)
{
	if (bOutForwarded != nullptr)
	{
		*bOutForwarded = First.ForwardedTo.IsValid();
	}

	FHandleEntry* Handle = &First;
	while (true)
	{
		checkf(Handle->State != EDataItemState::Orphaned, TEXT("Handle %ls is orphaned: the query that made it ran again and did not make it."), *LexToString(Handle->Identity));
		if (!Handle->ForwardedTo.IsValid())
		{
			return *Handle;
		}
		Handle = &Handles[Handle->ForwardedTo];
	}
}

FHandleEntry* FQuerySession::FindFinalizedHandleEntry(const FQueryHash& Identity)
{
	EDataItemState State;
	FHandleEntry* Handle = FindForwardedHandleEntry(Handles.FindChecked(Identity), State);
	checkf(State == EDataItemState::Finalized, TEXT("Handle %ls was read before it was finalized."), *LexToString(Identity));
	return Handle;
}

TArray<FHandleGroupStats> FQuerySession::GetHandleStats(bool bByQuery) const
{
	struct FGroup
	{
		FHandleGroupStats Stats;
		TSet<FQueryHash> Contents;
	};
	TMap<FString, FGroup> Groups;

	for (uint32 Value = 1; Value < Handles.Num(); ++Value)
	{
		const FHandleEntry& Handle = Handles[FHandleIndex{Value}];
		const bool bFinalized = Handle.State == EDataItemState::Finalized;
		const bool bForwarded = bFinalized && Handle.ForwardedTo.IsValid();
		const bool bHasValue = bFinalized && !bForwarded && !Handle.ContentHash.IsZero();

		FString Name;
		if (bByQuery)
		{
			Name = Handle.ProducingQuery.IsValid() ? FString(ANSI_TO_TCHAR(ExecutionRecords[Handle.ProducingQuery].Registration->Name)) : FString(TEXT("(no query)"));
		}
		else if (!bFinalized)
		{
			Name = TEXT("(not finalized)");
		}
		else if (bForwarded)
		{
			Name = TEXT("(forwarded)");
		}
		else if (!bHasValue)
		{
			Name = TEXT("(empty)");
		}
		else
		{
			Name = Handle.Type != nullptr ? Handle.Type->GetTypeName() : FString(TEXT("(raw bytes)"));
		}
		if (IsMetadataIdentity(Handle.Identity))
		{
			Name += TEXT(", metadata");
		}

		FGroup& Group = Groups.FindOrAdd(Name);
		FHandleGroupStats& Stats = Group.Stats;
		++Stats.NumHandles;
		Stats.NumPending += bFinalized ? 0 : 1;
		Stats.NumForwarded += bForwarded ? 1 : 0;
		Stats.NumEmpty += bFinalized && !bForwarded && !bHasValue ? 1 : 0;
		if (bHasValue)
		{
			const uint64 Size = static_cast<uint64>(Contents.FindChecked(Handle.ContentHash).Num());
			++Stats.NumWithValue;
			Stats.ValueBytes += Size;
			if (!Group.Contents.Contains(Handle.ContentHash))
			{
				Group.Contents.Add(Handle.ContentHash);
				++Stats.NumContents;
				Stats.ContentBytes += Size;
			}
		}
	}

	TArray<FHandleGroupStats> Result;
	for (TPair<FString, FGroup>& Group : Groups)
	{
		Group.Value.Stats.Name = Group.Key;
		Result.Add(MoveTemp(Group.Value.Stats));
	}
	Result.Sort([](const FHandleGroupStats& A, const FHandleGroupStats& B)
	{
		if (A.ContentBytes != B.ContentBytes)
		{
			return A.ContentBytes > B.ContentBytes;
		}
		return A.NumHandles != B.NumHandles ? A.NumHandles > B.NumHandles : A.Name < B.Name;
	});
	return Result;
}

FQueryMemoryStats FQuerySession::GetMemoryStats() const
{
	FQueryMemoryStats Stats;

	Stats.NumContents = static_cast<uint64>(Contents.Num());
	Stats.ContentBytes = Contents.GetAllocatedSize();
	for (const TPair<FQueryHash, TArray64<uint8>>& Content : Contents)
	{
		Stats.ContentBytes += Content.Value.GetAllocatedSize();
	}

	Stats.NumHandles = Handles.Num() - 1;
	Stats.HandleBytes = Handles.GetAllocatedSize();
	for (uint32 Value = 1; Value < Handles.Num(); ++Value)
	{
		const FHandleEntry& Handle = Handles[FHandleIndex{Value}];
		if (Handle.Object != nullptr)
		{
			++Stats.NumLiveObjects;
		}

		if (IsMetadataIdentity(Handle.Identity))
		{
			const bool bFinalized = Handle.State == EDataItemState::Finalized;
			++Stats.NumMetadataEntries;
			Stats.NumMetadataWithValue += bFinalized && !Handle.ForwardedTo.IsValid() && !Handle.ContentHash.IsZero() ? 1 : 0;
			Stats.NumMetadataForwarded += bFinalized && Handle.ForwardedTo.IsValid() ? 1 : 0;
		}
	}

	ExecutionRecords.AddMemoryStats(Stats);
	Stats.RecordCreatedBytes += CreatedHandles.GetAllocatedSize();
	Stats.RecordOpenedBytes = OpenedHandles.GetAllocatedSize();
	return Stats;
}

FQueryHash FQuerySession::FindOrAddQuery(FQueryRegistration& Registration, const FQueryHash& Identity, FMemoryView Arguments, TConstArrayView<FQueryHash> InputHandles)
{
	const FQueryIndex ExistingIndex = ExecutionRecords.Find(Identity);
	if (ExistingIndex.IsValid())
	{
		const FExecutionRecord& Existing = ExecutionRecords[ExistingIndex];
		switch (Existing.State)
		{
		case EQueryExecutionState::Stale:
		case EQueryExecutionState::Suspect:
			break;
		case EQueryExecutionState::Completed:
			++Registration.Counters.NumReusedFinished;
			break;
		case EQueryExecutionState::Requested:
		case EQueryExecutionState::Queued:
		case EQueryExecutionState::Checking:
		case EQueryExecutionState::Executing:
			++Registration.Counters.NumReusedInProgress;
			break;
		case EQueryExecutionState::NotRequested:
			checkNoEntry();
			break;
		}
		return Handles[Existing.OutputHandle].Identity;
	}

	// Only a new query keeps the bytes of its request
	FQueryRequest Query;
	Query.Identity = Identity;
	Query.BaseIdentity = Registration.BaseIdentity;
	Query.Arguments.SetNumUninitialized(static_cast<int64>(Arguments.GetSize()));
	FMemory::Memcpy(Query.Arguments.GetData(), Arguments.GetData(), Arguments.GetSize());

	const FQueryHash OutputIdentity = MakeHandleIdentity(Identity, 0);
	const FQueryIndex QueryIndex = ExecutionRecords.Add(MoveTemp(Query));

	FExecutionRecord& Record = ExecutionRecords[QueryIndex];
	Record.Registration = &Registration;
	Record.OutputHandle = Handles.Add(OutputIdentity, QueryIndex);

	Record.InputHandles.Reserve(InputHandles.Num());
	for (const FQueryHash& InputIdentity : InputHandles)
	{
		Record.InputHandles.Add(Handles.FindChecked(InputIdentity));
	}

	return OutputIdentity;
}

void FQuerySession::DemandQuery(FQueryIndex QueryIndex)
{
	FExecutionRecord& Record = ExecutionRecords[QueryIndex];
	switch (Record.State)
	{
	case EQueryExecutionState::Requested:
	case EQueryExecutionState::Stale:
		QueueToRun(Record);
		break;
	case EQueryExecutionState::Suspect:
		Record.State = EQueryExecutionState::Checking;
		Record.NextDependencyIndex = 0;
		++NumChecking;
		RecordsToAdvance.Add(Record);
		break;
	case EQueryExecutionState::NotRequested:
	case EQueryExecutionState::Queued:
	case EQueryExecutionState::Executing:
	case EQueryExecutionState::Completed:
	case EQueryExecutionState::Checking:
		break;
	}
}

void FQuerySession::QueueToRun(FExecutionRecord& Record)
{
	Record.State = EQueryExecutionState::Queued;
	Record.NextDependencyIndex = 0;
	++NumQueued;
	RecordsToAdvance.Add(Record);

	for (const FHandleIndex Input : Record.InputHandles)
	{
		DemandHandle(Input);
	}
}

void FQuerySession::DemandHandle(FHandleIndex Index)
{
	FHandleIndex NextLink;
	for (FHandleIndex Link = Index; Link.IsValid(); Link = NextLink)
	{
		FHandleEntry* Entry = Handles.FindEntry(Link);
		if (Entry == nullptr)
		{
			// Metadata that has no entry: the query of its handle binds it
			FHandleEntry& Owner = Handles[Link.GetHandle()];
			Owner.bMetadataDemanded = true;
			DemandQuery(Owner.ProducingQuery);
			break;
		}

		FHandleEntry& Handle = *Entry;
		Handle.bDemanded = true;
		NextLink = Handle.ForwardedTo;

		DemandQuery(Handle.ProducingQuery);
	}
}

void FQuerySession::AdvanceRecords()
{
	while (!RecordsToAdvance.IsEmpty())
	{
		FExecutionRecord& Record = RecordsToAdvance.RemoveFirst();
		switch (Record.State)
		{
		case EQueryExecutionState::Queued:
			AdvanceQueuedQuery(Record);
			break;
		case EQueryExecutionState::Checking:
			AdvanceSuspectCheck(Record);
			break;
		case EQueryExecutionState::NotRequested:
		case EQueryExecutionState::Requested:
		case EQueryExecutionState::Executing:
		case EQueryExecutionState::Completed:
		case EQueryExecutionState::Stale:
		case EQueryExecutionState::Suspect:
			checkNoEntry();
			break;
		}
	}
}

void FQuerySession::AdvanceQueuedQuery(FExecutionRecord& Record)
{
	const TArray<FHandleIndex>& Inputs = Record.InputHandles;
	for (; Record.NextDependencyIndex < Inputs.Num(); ++Record.NextDependencyIndex)
	{
		const FHandleIndex Input = Inputs[Record.NextDependencyIndex];
		EDataItemState State;
		FHandleEntry* Handle = FindForwardedHandleEntry(Input, State);
		if (State != EDataItemState::Finalized)
		{
			WaitForHandle(Record, Input, Handle);
			return;
		}
	}

	const FQueryRegistration* Registration = Record.Registration;
	check(Registration != nullptr);

	Record.State = EQueryExecutionState::Executing;
	--NumQueued;
	Executor.Start(Record, *Registration);
}

void FQuerySession::AdvanceSuspectCheck(FExecutionRecord& Record)
{
	const FQueryResult& Result = Record.Result;

	bool bChanged = false;
	for (; Record.NextDependencyIndex < static_cast<int32>(Result.NumOpened) && !bChanged; ++Record.NextDependencyIndex)
	{
		const FOpenedEntry& Opened = OpenedHandles[FOpenedIndex{Result.FirstOpened.Value + static_cast<uint32>(Record.NextDependencyIndex)}];
		const FHandleIndex OpenedIndex = Opened.Handle.GetIndex();

		// Requesting the handle can queue other queries, and other checks
		DemandHandle(OpenedIndex);

		EDataItemState State;
		FHandleEntry* Resolved = FindForwardedHandleEntry(OpenedIndex, State);
		if (State != EDataItemState::Finalized)
		{
			WaitForHandle(Record, OpenedIndex, Resolved);
			return;
		}

		// Metadata that has no entry never had one: it is empty, as it was when the query opened it.
		if (Resolved == nullptr)
		{
			continue;
		}

		// Its own entry says whether it is forwarded as it was, the one at the end of the forwards has the value.
		const FHandleEntry& OwnHandle = Handles[OpenedIndex];
		const FHandleEntry& Handle = *Resolved;
		const bool bContentChanged = Opened.Handle.HasFlag(FOpenedHandle::DependsOnContent) && (OwnHandle.ChangedAt > Record.VerifiedAt || Handle.ChangedAt > Record.VerifiedAt);
		const bool bEmptinessChanged = Opened.Handle.HasFlag(FOpenedHandle::DependsOnEmptiness) && (OwnHandle.EmptinessChangedAt > Record.VerifiedAt || Handle.EmptinessChangedAt > Record.VerifiedAt);
		bChanged = bContentChanged || bEmptinessChanged;
	}

	--NumChecking;

	if (bChanged)
	{
		DropQueryResult(Record, Handles, OpenedHandles);
		QueueToRun(Record);
		return;
	}

	// Nothing is loaded: the handles are bound to content that is already stored, or forwarded as they were.
	const auto BindSlot = [this](FHandleIndex Index, const FQueryHash& ContentHash, FHandleIndex ForwardedTo)
	{
		FHandleEntry& Handle = Handles[Index];
		BindHandle(Handle, ContentHash, ForwardedTo);

		// Those that asked for this handle did so before it had a forward.
		if (Handle.bDemanded)
		{
			DemandHandle(ForwardedTo);
		}

		OnHandleBound(Index);
	};

	for (uint32 Offset = 0; Offset < Record.NumCreated; ++Offset)
	{
		const FCreatedEntry Created = CreatedHandles[FCreatedIndex{Record.FirstCreated.Value + Offset}];

		// The metadata first. If it got its entry after the run, it was empty.
		if (Handles[Created.Handle].bHasMetadataEntry)
		{
			BindSlot(Created.Handle.GetMetadata(), Created.MetadataContentHash, Created.MetadataForward);
		}
		BindSlot(Created.Handle, Created.ContentHash, Created.Forward);
	}

	Record.State = EQueryExecutionState::Completed;
	Record.VerifiedAt = Revision;
	++Record.Registration->Counters.NumRevalidated;
}
