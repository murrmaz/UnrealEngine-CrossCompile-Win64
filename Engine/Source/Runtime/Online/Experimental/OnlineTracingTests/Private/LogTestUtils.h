// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "CoreTypes.h"
#include "Logging/LogCategory.h"
#include "Logging/LogVerbosity.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "UObject/NameTypes.h"

// The tests' benchmark and size output, framed as the module's lines are.
#define UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Benchmark", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace::TestUtils
{

/**
 * Keeps every line logged to GLog that contains a text, after it was made, while it lives. Flush the log again
 * before reading what other threads logged.
 */
class FScopedLogLines final : public FOutputDevice
{
public:
	explicit FScopedLogLines(const TCHAR* const InContaining)
		: Containing(InContaining)
	{
		GLog->AddOutputDevice(this);
		// Drops what this flush delivers: lines from before it was made, and any racing its making.
		GLog->Flush();
		UE::TUniqueLock Lock(Mutex);
		Lines.Empty();
		Verbosities.Empty();
	}

	virtual ~FScopedLogLines() override
	{
		GLog->RemoveOutputDevice(this);
	}

	FScopedLogLines(const FScopedLogLines&) = delete;
	FScopedLogLines& operator=(const FScopedLogLines&) = delete;

	virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		if (FStringView(Text).Contains(Containing, ESearchCase::CaseSensitive))
		{
			UE::TUniqueLock Lock(Mutex);
			Lines.Add(Text);
			Verbosities.Add(static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask));
		}
	}

	/** Flushes the log, then copies every line kept so far; it keeps them, so a later copy holds them too. */
	TArray<FString> CopyLines()
	{
		GLog->Flush();
		UE::TUniqueLock Lock(Mutex);
		return Lines;
	}

	/** As CopyLines, the verbosity each kept line was logged at, in the same order. */
	TArray<ELogVerbosity::Type> CopyVerbosities()
	{
		GLog->Flush();
		UE::TUniqueLock Lock(Mutex);
		return Verbosities;
	}

private:
	const TCHAR* Containing;
	UE::FMutex Mutex;
	TArray<FString> Lines;
	TArray<ELogVerbosity::Type> Verbosities;
};

/**
 * Sets a log category's run-time verbosity while it lives, and restores the one it found. A break-on-log armed on the
 * category is not kept: the engine gives no way to read it.
 */
class FScopedLogVerbosity
{
public:
	FScopedLogVerbosity(FLogCategoryBase& InCategory, const ELogVerbosity::Type Verbosity)
		: Category(InCategory)
		, Previous(InCategory.GetVerbosity())
	{
		// The engine's setter, which the log command calls while other threads log.
		Category.SetVerbosity(Verbosity);
	}

	~FScopedLogVerbosity()
	{
		Category.SetVerbosity(Previous);
	}

	FScopedLogVerbosity(const FScopedLogVerbosity&) = delete;
	FScopedLogVerbosity& operator=(const FScopedLogVerbosity&) = delete;

private:
	FLogCategoryBase& Category;
	const ELogVerbosity::Type Previous;
};

} // UE::Online::Trace::TestUtils
