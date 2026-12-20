// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "HAL/Platform.h"

struct FQueryCounters
{
	uint64 NumRun = 0;
	uint64 NumRevalidated = 0;
	uint64 NumReusedFinished = 0;
	uint64 NumReusedInProgress = 0;
	uint64 NumOpened = 0; // Handles the runs read, each once per run
	uint64 NumCreated = 0; // Handles the runs made, their outputs among them

	FQueryCounters operator+(const FQueryCounters& Other) const
	{
		return FQueryCounters{NumRun + Other.NumRun, NumRevalidated + Other.NumRevalidated, NumReusedFinished + Other.NumReusedFinished, NumReusedInProgress + Other.NumReusedInProgress,
			NumOpened + Other.NumOpened, NumCreated + Other.NumCreated};
	}

	FQueryCounters operator-(const FQueryCounters& Other) const
	{
		return FQueryCounters{NumRun - Other.NumRun, NumRevalidated - Other.NumRevalidated, NumReusedFinished - Other.NumReusedFinished, NumReusedInProgress - Other.NumReusedInProgress,
			NumOpened - Other.NumOpened, NumCreated - Other.NumCreated};
	}
};

// The handle entries of a session that have one thing in common, which Name says
struct FHandleGroupStats
{
	FString Name;

	uint64 NumHandles = 0;
	uint64 NumPending = 0; // Not finalized, or orphaned
	uint64 NumEmpty = 0;
	uint64 NumForwarded = 0;
	uint64 NumWithValue = 0;

	uint64 ValueBytes = 0; // The content of each handle with a value, counted once per handle
	uint64 NumContents = 0; // The contents those handles have between them
	uint64 ContentBytes = 0; // Each of those contents counted once
};

// What a session holds, in bytes
struct FQueryMemoryStats
{
	uint64 NumContents = 0;
	uint64 ContentBytes = 0; // The stored bytes of every content, and the table that finds them

	uint64 NumHandles = 0;
	uint64 HandleBytes = 0; // The handle entries, and the table that finds them
	uint64 NumMetadataEntries = 0; // Of the handle entries: those of metadata
	uint64 NumMetadataWithValue = 0;
	uint64 NumMetadataForwarded = 0;

	uint64 NumRecords = 0;
	uint64 RecordBytes = 0; // The execution records without their lists, and the table that finds them
	uint64 RecordArgumentBytes = 0; // The packed arguments of each record, and the handles among them
	uint64 RecordOpenedBytes = 0; // The handles each record's query opened, linked by handle
	uint64 RecordCreatedBytes = 0; // The handles each record's query made, with their content hashes and forwards

	uint64 NumLiveObjects = 0; // Values loaded from their content. Their size is not counted.
};
