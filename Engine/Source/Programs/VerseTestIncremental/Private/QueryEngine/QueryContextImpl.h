// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "QueryEngine/QueryContext.h"

#include "Containers/Array.h"
#include "Containers/Set.h"

class FQueryContext final : public IQueryContext
{
public:
	explicit FQueryContext(IQuerySession& InSession);
	FQueryContext(const FQueryContext&) = delete;
	FQueryContext& operator=(const FQueryContext&) = delete;

	// Makes it the context of a run of the query, with nothing of the run before
	void Reset(const FQueryHash& InQueryIdentity, const FQueryRegistration& InRegistration);

	virtual IQueryFileSystem& GetFileSystem() override;

	virtual IQuerySession& GetSession() override;

	virtual void NotifyHandleOpened(const FQueryHash& Identity, FHandleIndex Handle, const FDataItemType* ReaderType, bool bReadsContent, const FQueryHash& ContentHash, void* Object) override;
	virtual bool FindOpenedHandle(const FQueryHash& Identity, const FDataItemType* ReaderType, bool bReadsContent, FDataItemRead& OutRead) override;
	virtual void* FindOpenedObject(const FQueryHash& Identity, const FDataItemType* ReaderType) override;

	virtual void FinalizeHandle(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type) override;
	virtual void FinalizeHandleBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes) override;
	virtual void FinalizeHandleEmpty(const FQueryHash& Identity) override;
	virtual void FinalizeHandleForward(const FQueryHash& Identity, const FQueryHash& Target) override;

	virtual void Suspend(const TQueryHandleUntyped& Handle, FHandleIndex HandleIndex) override;

	// Handles the query read, each once, in the order it first read them
	TArray<FOpenedHandle> OpenedHandles;

	// The value of a handle the query read
	struct FOpenedValue
	{
		// Type the query last read the value as, null if it has not read it as one
		const FDataItemType* Type = nullptr;

		// The value as Type, null if the handle is empty
		void* Object = nullptr;

		// Zero if the handle is empty
		FQueryHash ContentHash;
	};

	// The value of each handle of OpenedHandles, at the same index, while the query runs
	TArray<FOpenedValue> OpenedValues;

	// Handle the query suspended on, not valid if none
	FHandleIndex WaitingOnHandle;

	// Handles the query made, in order. The first is its output.
	TArray<FQueryHash> CreatedHandles;

protected:
	virtual const void* GetQueryData(const FDataItemType* Type) override;
	virtual FQueryHash CreateHandleIdentity() override;
	virtual FQueryHash CreateKeyedHandleIdentity(const FQueryHash& Key) override;

private:
	// Asserts that the handle is one the query produces
	void CheckProducesHandle(const FQueryHash& Identity) const;

	// Where each handle is in OpenedHandles, while the query runs
	TQueryHashIndexMap<int32> OpenedHandleIndices;

	IQuerySession& Session;

	// Identity of the query that runs in the context
	FQueryHash QueryIdentity;

	const FQueryRegistration* Registration = nullptr;

	// Index of the next handle made without a key. 0 is the output.
	uint32 NextHandleIndex = 1;

	// Those of CreatedHandles made with a key
	TSet<FQueryHash> KeyedHandles;
};
