// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QueryContextImpl.h"

#include "QueryEngine/Fiber.h"
#include "QueryEngine/QueryHandleIdentity.h"
#include "QueryEngine/QuerySession.h"

#include "HAL/UnrealMemory.h"
#include "Logging/LogMacros.h"
#include "Misc/AssertionMacros.h"
#include "Templates/UnrealTemplate.h"

DEFINE_LOG_CATEGORY_STATIC(LogVerseQueryContext, Display, All);

// Empties the container. It keeps its memory for the next run, unless it grew past what a run usually needs.
template <typename ContainerType>
static void ResetForNextRun(ContainerType& Container)
{
	const SIZE_T MaxKeptBytes = 16 * 1024;
	if (Container.GetAllocatedSize() > MaxKeptBytes)
	{
		Container.Empty();
	}
	else
	{
		Container.Reset();
	}
}

FQueryContext::FQueryContext(IQuerySession& InSession)
	: Session(InSession)
{
}

void FQueryContext::Reset(const FQueryHash& InQueryIdentity, const FQueryRegistration& InRegistration)
{
	QueryIdentity = InQueryIdentity;
	Registration = &InRegistration;
	NextHandleIndex = 1;
	WaitingOnHandle = FHandleIndex();

	ResetForNextRun(OpenedHandles);
	OpenedHandleIndices.Empty();
	ResetForNextRun(OpenedValues);
	ResetForNextRun(CreatedHandles);
	ResetForNextRun(KeyedHandles);

	CreatedHandles.Add(MakeHandleIdentity(QueryIdentity, 0));
}

const void* FQueryContext::GetQueryData(const FDataItemType* Type)
{
	return Registration->GetData(Type);
}

IQueryFileSystem& FQueryContext::GetFileSystem()
{
	return Session.GetFileSystem();
}

IQuerySession& FQueryContext::GetSession()
{
	return Session;
}

void FQueryContext::NotifyHandleOpened(const FQueryHash& Identity, FHandleIndex Handle, const FDataItemType* ReaderType, bool bReadsContent, const FQueryHash& ContentHash, void* Object)
{
	int32 Index;
	if (const int32* Found = OpenedHandleIndices.Find(Identity))
	{
		Index = *Found;
	}
	else
	{
		Index = OpenedHandles.Add(FOpenedHandle{FHandleIndexAndFlags(Handle)});
		OpenedValues.AddDefaulted_GetRef().ContentHash = ContentHash;
		OpenedHandleIndices.Insert(Identity, Index);
	}

	if (ReaderType != nullptr)
	{
		OpenedValues[Index].Type = ReaderType;
		OpenedValues[Index].Object = Object;
	}

	OpenedHandles[Index].Handle.SetFlag(bReadsContent ? FOpenedHandle::DependsOnContent : FOpenedHandle::DependsOnEmptiness);
}

bool FQueryContext::FindOpenedHandle(const FQueryHash& Identity, const FDataItemType* ReaderType, bool bReadsContent, FDataItemRead& OutRead)
{
	const int32* Index = OpenedHandleIndices.Find(Identity);
	if (Index == nullptr)
	{
		return false;
	}

	// Only the same read again: that one recorded the handle's forwards with it, and checked the type.
	const FOpenedHandle& Opened = OpenedHandles[*Index];
	const FOpenedValue& Value = OpenedValues[*Index];
	const bool bSameDependency = Opened.Handle.HasFlag(bReadsContent ? FOpenedHandle::DependsOnContent : FOpenedHandle::DependsOnEmptiness);
	if (!bSameDependency || (ReaderType != nullptr && ReaderType != Value.Type))
	{
		return false;
	}

	OutRead.State = EDataItemState::Finalized;
	OutRead.Handle = Opened.Handle.GetIndex();
	OutRead.ContentHash = Value.ContentHash;
	OutRead.Object = ReaderType != nullptr ? Value.Object : nullptr;
	return true;
}

void* FQueryContext::FindOpenedObject(const FQueryHash& Identity, const FDataItemType* ReaderType)
{
	const int32* Index = OpenedHandleIndices.Find(Identity);
	if (Index == nullptr)
	{
		return nullptr;
	}

	const FOpenedValue& Value = OpenedValues[*Index];
	return Value.Type == ReaderType && OpenedHandles[*Index].Handle.HasFlag(FOpenedHandle::DependsOnContent) ? Value.Object : nullptr;
}

void FQueryContext::FinalizeHandle(const FQueryHash& Identity, TArray64<uint8>&& Saved, const FDataItemType* Type)
{
	CheckProducesHandle(Identity);
	Session.FinalizeDataItem(Identity, MoveTemp(Saved), Type);
}

void FQueryContext::FinalizeHandleBytes(const FQueryHash& Identity, TArray64<uint8>&& Bytes)
{
	CheckProducesHandle(Identity);
	Session.FinalizeDataItemBytes(Identity, MoveTemp(Bytes));
}

void FQueryContext::FinalizeHandleEmpty(const FQueryHash& Identity)
{
	CheckProducesHandle(Identity);
	Session.FinalizeEmptyDataItem(Identity);
}

void FQueryContext::FinalizeHandleForward(const FQueryHash& Identity, const FQueryHash& Target)
{
	CheckProducesHandle(Identity);
	Session.ForwardDataItem(Identity, Target);
}

FQueryHash FQueryContext::CreateHandleIdentity()
{
	const FQueryHash Identity = MakeHandleIdentity(QueryIdentity, NextHandleIndex);
	Session.CreateDataItem(Identity, QueryIdentity);
	++NextHandleIndex;
	CreatedHandles.Add(Identity);
	return Identity;
}

FQueryHash FQueryContext::CreateKeyedHandleIdentity(const FQueryHash& Key)
{
	const FQueryHash Identity = MakeKeyedHandleIdentity(QueryIdentity, Key);
	checkf(!KeyedHandles.Contains(Identity), TEXT("Query %hs made two handles with one key, %s."), Registration->Name, *LexToString(Identity));
	Session.CreateDataItem(Identity, QueryIdentity);
	KeyedHandles.Add(Identity);
	CreatedHandles.Add(Identity);
	return Identity;
}

void FQueryContext::CheckProducesHandle(const FQueryHash& Identity) const
{
	checkf(Session.GetDataItemProducingQuery(Identity) == QueryIdentity, TEXT("Handle %s was finalized or forwarded by a query that does not produce it."), *LexToString(Identity));
}

void FQueryContext::Suspend(const TQueryHandleUntyped& Handle, FHandleIndex HandleIndex)
{
	check(HandleIndex.IsValid());

	checkf(Session.GetDataItemProducingQuery(Handle.Identity) != QueryIdentity, TEXT("A query read handle %s, which it produces and has not finalized."), *LexToString(Handle.Identity));

	WaitingOnHandle = HandleIndex;
	FFiber::Suspend();
}
