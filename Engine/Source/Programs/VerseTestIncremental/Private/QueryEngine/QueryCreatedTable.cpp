// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "QueryEngine/QueryCreatedTable.h"

#include "Misc/AssertionMacros.h"

FCreatedHandleTable::FCreatedHandleTable()
{
	// The index that is not valid
	Entries.Add();
}

FCreatedIndex FCreatedHandleTable::Add(uint32 Num)
{
	if (Num == 0)
	{
		return FCreatedIndex();
	}

	TArray<FCreatedIndex>* Removed = RemovedRuns.Find(Num);
	if (Removed != nullptr && !Removed->IsEmpty())
	{
		return Removed->Pop();
	}
	return FCreatedIndex{static_cast<uint32>(Entries.Add(static_cast<int32>(Num)))};
}

void FCreatedHandleTable::Remove(FCreatedIndex First, uint32 Num)
{
	if (Num == 0)
	{
		return;
	}

	check(First.IsValid());
	RemovedRuns.FindOrAdd(Num).Add(First);
}

uint64 FCreatedHandleTable::GetAllocatedSize() const
{
	uint64 Size = static_cast<uint64>(Entries.Num()) * sizeof(FCreatedEntry) + RemovedRuns.GetAllocatedSize();
	for (const TPair<uint32, TArray<FCreatedIndex>>& Removed : RemovedRuns)
	{
		Size += Removed.Value.GetAllocatedSize();
	}
	return Size;
}
