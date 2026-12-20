// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryArguments.h"
#include "QueryEngine/QueryCreatedIndex.h"
#include "QueryEngine/QueryHandle.h"
#include "QueryEngine/QueryHandleIndex.h"
#include "QueryEngine/QueryIndex.h"
#include "QueryEngine/QueryOpenedIndex.h"
#include "QueryEngine/QueryRegistry.h"

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "Containers/UnrealString.h"
#include "HAL/Platform.h"
#include "Memory/MemoryView.h"
#include "Templates/UniquePtr.h"
#include "Templates/Tuple.h"
#include "Templates/UnrealTemplate.h"

#include <tuple>
#include <type_traits>

class IQueryContext;
class IQueryFileSystem;

enum class EDataItemState : uint8
{
	Pending, // Not filled in yet
	Finalized, // Readable. Empty if it was finalized with no value.
	Orphaned, // Its query ran again and did not make it. Reading it asserts.
};

enum class EQueryExecutionState : uint8
{
	NotRequested, // Never asked for
	Requested,    // Asked for, and no handle it produces is demanded. Queued when one is.
	Queued,       // Waiting for its inputs
	Executing,    // Started, running or suspended
	Completed,
	Stale,        // Invalidated, has no result. Runs when a handle it produces is next demanded.
	Suspect,      // Invalidated, kept its result. Checked when a handle it produces is next demanded.
	Checking,     // Was suspect. Reused if every handle it opened has the content hash it saw, queued to run otherwise.
};

// A handle as one walk of its forwards finds it
struct FDataItemRead
{
	// Of the handle at the end of the forwards
	EDataItemState State = EDataItemState::Pending;

	// The handle is forwarded, see IQuerySession::GetDataItemForward
	bool bForwarded = false;

	// The handle that was asked for, not the one at the end of the forwards
	FHandleIndex Handle;

	// Zero if the handle is not finalized, or has no value
	FQueryHash ContentHash;

	// The value, where the read gave the type to read it as. Null if the handle is not finalized, or has no value.
	void* Object = nullptr;
};

struct FQueryRequest
{
	FQueryHash BaseIdentity; // corresponds to FQueryRegistration::BaseIdentity
	FQueryHash Identity; // Hash of the BaseIdentity and its input argument values
	TArray64<uint8> Arguments; // The input arguments, packed (TQueryArgumentPacker)
};

struct FOpenedHandle
{
	// Flags of Handle
	static constexpr uint32 DependsOnEmptiness = 1 << 0; // The query asked whether the handle has a value
	static constexpr uint32 DependsOnContent = 1 << 1; // The query read the value, or its content hash

	FHandleIndexAndFlags Handle;
};

struct FQueryResult
{
	FOpenedIndex FirstOpened; // The first of the handles the query opened, in the FOpenedHandleTable of the session. The others follow it.
	uint32 NumOpened = 0;
	FQueryHash ReuseResult; // FQueryRegistration::GetReuseResult when the query ran
};

struct FExecutionRecord
{
	// Where the record is in the table of its session
	FQueryIndex Index;

	EQueryExecutionState State = EQueryExecutionState::Requested;

	// Revision of the session in which the query last ran, or was last found to have opened nothing that changed
	uint32 VerifiedAt = 0;

	// Of the query's function
	FQueryRegistration* Registration = nullptr;

	// The handle the query's output is read from
	FHandleIndex OutputHandle;

	// Handles passed as direct arguments, except lazy and null ones. All are finalized before the query starts.
	TArray<FHandleIndex> InputHandles;

	FQueryRequest Request;
	FQueryResult Result;

	// The first of the handles the last run made, in the FCreatedHandleTable of the session: its output. The others follow it.
	// Kept when the result is not. What each was bound to is the result's.
	FCreatedIndex FirstCreated;
	uint32 NumCreated = 0;

	// Where the session goes on from when it next looks at the query: those before it need no more looking at.
	// Of a queued query, the index of the first of its inputs that may not be finalized.
	// Of one that is checked, the index of the first handle the old run opened that is still to compare.
	int32 NextDependencyIndex = 0;

	// The one after it in the list it is in, see TQueryList
	FExecutionRecord* Next = nullptr;

	// The session has it among its external queries
	bool bListedAsExternal = false;
};

// A completed query registered as EQueryValidation::External
struct FExternalQuery
{
	FQueryHash Identity;
	FQueryHash BaseIdentity;

	// Of the handle its output is read from
	FQueryHash OutputIdentity;

	// Its packed arguments, see UnpackQueryArguments. Lives as long as the session.
	FMemoryView Arguments;
};

// The counters of one registered query
struct FNamedQueryCounters
{
	const ANSICHAR* Name = nullptr;
	FQueryCounters Counters;
};

class IQuerySession
{
public:
	virtual ~IQuerySession() = default;

	/**
	 * Asks for the output of a query. The query's parameter after the context is its output handle, the rest are its
	 * inputs and are what is passed here. Returns the handle to read the output from.
	 * Nothing is queued: the query is checked or run once a handle it produces is demanded, see DemandDataItem.
	 * Reading the output demands it.
	 */
	template <typename TOutput, typename... TInputs, typename... TArgs>
	auto RequestQuery(void (*Function)(IQueryContext&, TOutput, TInputs...), TArgs&&... Args)
	{
		static_assert(std::is_base_of_v<FOutputHandleUntyped, std::decay_t<TOutput>>, "A query's parameter after the context must be its output handle.");
		static_assert(sizeof...(TArgs) == sizeof...(TInputs), "Pass one argument per input parameter of the query.");

		FQueryRegistration& Registration = FindQueryRegistrationByAddress(reinterpret_cast<UPTRINT>(Function));

		std::decay_t<TOutput> OutHandle;
		OutHandle.Identity = RequestWithInputs<std::decay_t<TInputs>...>(Registration, ToInput<std::decay_t<TInputs>>(Forward<TArgs>(Args))...);
		return ToReadHandle(OutHandle);
	}

	/**
	 * Call before the requests of a build, with no query in progress. The first call makes the queries known, so none
	 * can be requested or found before it.
	 * Calls the function of every FQueryRegistrar. A query the session has already is the same registration, started
	 * over, so its version and data are what this call gave it; a result made under others is stale.
	 * Destroys every live object; one is loaded again when its handle is read. Then runs the stale check, see InvalidateQueries.
	 * ChangedExternalQueries are the identities of the external queries that would not give the output they have.
	 * The session cannot tell, so the host works them out from GetExternalQueries. The others keep their results.
	 */
	virtual void BeginSession(TConstArrayView<FQueryHash> ChangedExternalQueries) = 0;

	/** Every completed external query. */
	virtual TArray<FExternalQuery> GetExternalQueries() const = 0;

	/**
	 * Resolves Target: checks or runs the query that produces it and whatever that asks for, until nothing is left
	 * to do. Target is finalized when this returns.
	 */
	virtual void Execute(const TQueryHandleUntyped& Target) = 0;

	/**
	 * For the function of an FQueryRegistrar only, which the session calls in BeginSession. Makes the query known
	 * to the session by Name, which no other query has. Chain the setters on what it returns: AddVersion is required.
	 * Every BeginSession must register the same queries, each once.
	 */
	template <typename TOutput, typename... TInputs>
	FQueryRegistration& RegisterQuery(void (*Function)(IQueryContext&, TOutput, TInputs...), const ANSICHAR* Name)
	{
		if (FQueryRegistration* Existing = ReinitializeQueryRegistration(reinterpret_cast<UPTRINT>(Function), Name))
		{
			return *Existing;
		}
		return AddQueryRegistration(MakeUnique<FQueryRegistration>(Function, Name));
	}

	/** Asserts if the function was not registered. */
	template <typename TFunction>
	const FQueryRegistration& FindQueryRegistration(TFunction* Function)
	{
		return FindQueryRegistrationByAddress(reinterpret_cast<UPTRINT>(Function));
	}

	virtual IQueryFileSystem& GetFileSystem() = 0;

	/** Totals since the session was created. */
	virtual FQueryCounters GetQueryCounters() const = 0;

	/** The same for each query that was requested, in order of name. */
	virtual TArray<FNamedQueryCounters> GetQueryCountersByName() const = 0;

	virtual FQueryMemoryStats GetMemoryStats() const = 0;

	/**
	 * The handle entries, grouped by the query that makes them if bByQuery, and otherwise by the type of their value:
	 * those with no value are in groups of their own. Largest ContentBytes first.
	 */
	virtual TArray<FHandleGroupStats> GetHandleStats(bool bByQuery) const = 0;

	/**
	 * Makes a pending slot that the query fills in, and the one of its metadata.
	 * The slots may be left from an earlier run of the query, pending or orphaned.
	 */
	virtual void CreateDataItem(const FQueryHash& Identity, const FQueryHash& ProducingQuery) = 0;

	/** Pending to finalized, with a typed value as Type saves it. The session has no object: a read loads one, unless Type is packed. */
	virtual void FinalizeDataItem(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type) = 0;

	/** Pending to finalized, with raw bytes. */
	virtual void FinalizeDataItemBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes) = 0;

	/** Pending to finalized, with no value. */
	virtual void FinalizeEmptyDataItem(const FQueryHash& Identity) = 0;

	/**
	 * Pending to finalized, with a forward: the slot gets no value, and reads of it go to Target. Target may be pending or forwarded itself.
	 * The accessors below, except the producing query, read the slot at the end of the forwarding chain.
	 */
	virtual void ForwardDataItem(const FQueryHash& Identity, const FQueryHash& Target) = 0;

	/** The slot this one was forwarded to, not valid if it was not forwarded. */
	virtual FHandleIndex GetDataItemForward(FHandleIndex Handle) = 0;

	virtual FQueryHash GetDataItemIdentity(FHandleIndex Handle) = 0;

	/**
	 * The slot is going to be read: the query that fills it in is queued, to run or to be checked, unless it is
	 * already, and so is the one of each slot it is forwarded to, now or later. Waits for nothing.
	 */
	virtual void DemandDataItem(const FQueryHash& Identity) = 0;
	virtual void DemandDataItem(FHandleIndex Handle) = 0;

	virtual EDataItemState GetDataItemState(const FQueryHash& Identity) = 0;
	virtual EDataItemState GetDataItemState(FHandleIndex Handle) = 0;

	/** Identity of the query that fills the handle in. */
	virtual FQueryHash GetDataItemProducingQuery(const FQueryHash& Identity) = 0;

	/** The same, as where the session has the query's execution record. */
	virtual FQueryIndex GetDataItemProducingQuery(FHandleIndex Handle) = 0;

	/**
	 * What a read of the slot needs, with one lookup of each slot in its forwarding chain.
	 * ReaderType is the type the value is read as, null to not read it. It must be the type the slot was finalized as, or a declared base of it.
	 */
	virtual FDataItemRead ReadDataItem(const FQueryHash& Identity, const FDataItemType* ReaderType) = 0;

	/** The slot must be finalized and hold raw bytes, not a typed value. No bytes if it is empty. */
	virtual FMemoryView GetDataItemBytes(const FQueryHash& Identity) = 0;

	/** The slot must be finalized. Zero if it is empty. */
	virtual FQueryHash GetDataItemContentHash(const FQueryHash& Identity) = 0;

protected:
	virtual FQueryRegistration& AddQueryRegistration(TUniquePtr<FQueryRegistration>&& Registration) = 0;

	/** The registration of the function from an earlier BeginSession, initialized again. Null if there is none. */
	virtual FQueryRegistration* ReinitializeQueryRegistration(UPTRINT Function, const ANSICHAR* Name) = 0;
	virtual FQueryRegistration& FindQueryRegistrationByAddress(UPTRINT Function) = 0;

	/**
	 * The query of a request, which is one of Registration. Makes its execution record and the slot of its output if it
	 * has none. A request that finds a query asked for before, and not invalidated since, is counted.
	 * Returns the identity of the handle its output is read from.
	 */
	virtual FQueryHash FindOrAddQuery(FQueryRegistration& Registration, const FQueryHash& Identity, FMemoryView Arguments, TConstArrayView<FQueryHash> InputHandles) = 0;

private:
	using FQueryInputHandles = TArray<FQueryHash, TInlineAllocator<8>>;

	// The argument of an input of type TInput, from where the caller has it. One of another type is converted, as
	// passing it to the query would.
	template <typename TInput, typename TArg>
	static decltype(auto) ToInput(TArg&& Argument)
	{
		if constexpr (std::is_same_v<std::decay_t<TArg>, TInput>)
		{
			return static_cast<const TInput&>(Argument);
		}
		else
		{
			return TInput(Forward<TArg>(Argument));
		}
	}

	// Lays the arguments out, which gives the size of the request's bytes, then writes them there once.
	// The identity is the hash of those bytes.
	template <typename... TInputs>
	FQueryHash RequestWithInputs(FQueryRegistration& Registration, const TInputs&... Arguments)
	{
		FQueryInputHandles InputHandles;
		(NoteInputHandle(InputHandles, Arguments), ...);

		const std::tuple<TQueryArgumentLayout<TInputs>...> Layouts(Arguments...);

		const uint64 ArgumentsOffset = sizeof(FQueryHash::ByteArray);
		uint64 Size = ArgumentsOffset;
		std::apply([&](const auto&... Layout) { ((Size = Layout.GetEnd(Size)), ...); }, Layouts);

		FQueryRequestBytes Bytes(Size);
		FMemory::Memcpy(Bytes.GetData(), Registration.BaseIdentity.GetBytes(), ArgumentsOffset);

		uint64 Offset = ArgumentsOffset;
		std::apply([&](const auto&... Layout) { ((Offset = Layout.Write(Bytes.GetData(), Offset)), ...); }, Layouts);
		check(Offset == Size);

		const FQueryHash Identity = FQueryHash::HashBuffer(Bytes.GetData(), Size);
		return FindOrAddQuery(Registration, Identity, FMemoryView(Bytes.GetData() + ArgumentsOffset, Size - ArgumentsOffset), InputHandles);
	}

	// A handle passed directly as an argument must be filled in before the query runs, unless it is lazy or null.
	template <typename TArgument>
	static void NoteInputHandle(FQueryInputHandles& InputHandles, const TArgument& Argument)
	{
		if constexpr (std::is_base_of_v<TQueryHandleUntyped, TArgument> && !TIsLazyQueryHandle<TArgument>)
		{
			if (!Argument.Identity.IsZero())
			{
				InputHandles.Add(Argument.Identity);
			}
		}
	}
};
