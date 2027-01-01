// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingIntegration.h"

#include "CoreGlobals.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TracingIntegrationLog.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingModuleAccess.h"
#include "Online/Trace/TracingResource.h"

namespace UE::Online::Trace
{

void FTracingResource::Set(const TAttributeKey<EAttributeType::String>& Key, FString&& Value)
{
	FEntry Entry;
	Entry.Name = Key.GetName();
	Entry.Sensitivity = Key.GetSensitivity();
	Entry.Shape = Key.GetShape();
	Entry.MaxBytes = Key.GetMaxBytes();
	Entry.Value = MoveTemp(Value);
	Entry.DeclaredKey.Emplace(Key);
	Set(MoveTemp(Entry));
}

void FTracingResource::Set(FEntry&& Entry)
{
	// Case-sensitive, as the registry is: a name that differs only in case is another key.
	FEntry* const Found = Entries.FindByPredicate([&Entry](const FEntry& Each) { return Each.Name.Equals(Entry.Name, ESearchCase::CaseSensitive); });
	if (Found)
	{
		*Found = MoveTemp(Entry);
		return;
	}
	Entries.Add(MoveTemp(Entry));
}

const FString* FTracingResource::Find(const FAnsiStringView Name) const
{
	const FEntry* const Found = Entries.FindByPredicate([Name](const FEntry& Entry) { return Name.Equals(Entry.Name, ESearchCase::CaseSensitive); });
	return Found ? &Found->Value : nullptr;
}

namespace
{
	/**
	 * Null, with one Log line, when not loaded. Off the game thread, null before the module object is read: exit frees
	 * it.
	 */
	FTracingInstaller* FindInstaller(const ANSICHAR* const Call)
	{
		if (!IsInGameThread())
		{
			UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Warning, "call_off_game_thread", "Call=[{call}]", Call);
			return nullptr;
		}
		FTracingInstaller* const Installer = GetModuleTracingInstaller();
		if (!Installer)
		{
			UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "module_not_loaded", "Call=[{call}]", Call);
		}
		return Installer;
	}
}

bool SetTracingResource(const FTracingResource& Resource)
{
	FTracingInstaller* const Installer = FindInstaller("SetTracingResource");
	return Installer && Installer->SetTracingResource(Resource);
}

bool RegisterTracingSchema(const FTracingSchema& Schema)
{
	FTracingInstaller* const Installer = FindInstaller("RegisterTracingSchema");
	return Installer && Installer->RegisterTracingSchema(Schema);
}

FTracingReplayResult FlushTracingFailureReplay(const FTracingReplayFilter& Filter, const int32 MaxBytes)
{
	// The process's entry, never the module object, which engine exit frees while any thread may replay.
	return GetProcessTracingReplayEntry().Flush(Filter, MaxBytes);
}

#if WITH_EDITOR
bool SetPlayInEditorNetMode(const int32 InstanceId, const FAnsiStringView NetMode)
{
	FTracingInstaller* const Installer = FindInstaller("SetPlayInEditorNetMode");
	return Installer && Installer->SetPlayInEditorNetMode(InstanceId, NetMode);
}
#endif

} // UE::Online::Trace
