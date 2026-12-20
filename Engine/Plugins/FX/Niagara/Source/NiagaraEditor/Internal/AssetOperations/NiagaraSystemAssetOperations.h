// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Delegates/Delegate.h"
#include "Internationalization/Text.h"
#include "Misc/Guid.h"
#include "UObject/NameTypes.h"

#define UE_API NIAGARAEDITOR_API

class UNiagaraEmitter;
class UNiagaraSystem;

struct FNiagaraEmitterHandle;
struct FNiagaraVariable;
struct FNiagaraVariableBase;
struct FNiagaraVariant;

namespace UE::Niagara::AssetOperations
{
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnEmitterRenamed, UNiagaraSystem&, FGuid);
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnEmitterEnabledChanged, UNiagaraSystem&, FGuid);
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnPreEmitterListChange, UNiagaraSystem&);
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnPostEmitterListChange, UNiagaraSystem&);

	/** Broadcasts before a handle array edit so listeners can release pointers and indices into the array. */
	UE_API FOnPreEmitterListChange& OnPreEmitterListChange();

	/**
	 * Broadcasts after a handle is added or removed, before the operation's transaction scope ends.
	 *
	 * A view model caches a raw handle pointer and an index per emitter, both of which the handle array invalidates
	 * when it grows, so a listener has to rebuild those rather than only redraw.
	 */
	FOnPostEmitterListChange& OnPostEmitterListChange();

	/**
	 * Repairs the overview graph, which still holds nodes for emitters that moved or no longer exist, then broadcasts
	 * OnPostEmitterListChange. Every operation below calls it; a caller changing several handles suppresses it per change
	 * and calls this once when the batch is done.
	 */
	UE_API void FinishEmitterListChange(UNiagaraSystem& System);

	/** The overview graph repair of FinishEmitterListChange, for a caller whose own PostEditChange refreshes the editors in place of OnPostEmitterListChange. */
	UE_API void RepairOverviewGraph(UNiagaraSystem& System);

	/** Whether an open editor of the system has scratch pad edits it has not applied, which an edit replacing the scratch pad scripts drops. */
	UE_API bool HasUnappliedScratchPadChanges(UNiagaraSystem& System);

	/** Applies the scratch pad edits of the system's open editors. */
	UE_API void ApplyScratchPadChanges(UNiagaraSystem& System);

	/** Broadcasts after the native rename setter runs, before the operation's transaction scope ends. */
	FOnEmitterRenamed& OnEmitterRenamed();

	/** Broadcasts after an enabled-state change, before the operation's transaction scope ends. */
	FOnEmitterEnabledChanged& OnEmitterEnabledChanged();

	/** False for a system the factory never initialized, whose scripts have no source to compile; the add and copy operations refuse it. */
	bool CanAddEmitters(const UNiagaraSystem& System);

	/**
	 * In placeholder systems, bCreateCopy selects duplication instead of direct insertion.
	 * Returns an invalid guid, with no edit, when CanAddEmitters is false.
	 */
	UE_API FGuid AddEmitter(UNiagaraSystem& System, UNiagaraEmitter& Emitter, FGuid EmitterVersion, bool bCreateCopy = true, bool bShouldTransact = true);

	UE_API void DeleteEmitters(UNiagaraSystem& System, const TSet<FGuid>& EmitterHandleIds, bool bShouldTransact = true);

	/** DeleteEmitters for one emitter, addressed by its handle; the handle is matched to the system's by id. */
	void DeleteEmitter(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, bool bShouldTransact = true);

	/** False with a reason for empty text, text too long to become an FName, a reserved parameter namespace the emitter's own parameters alias to, or an HLSL keyword. Trailing _N numbers are ignored, as adding an emitter drops them. */
	bool ValidateEmitterName(const FString& Name, FText& OutError);
	UE_API bool ValidateEmitterName(FName Name, FText& OutError);

	/** For names picked on the caller's behalf (asset names, copied legacy names): suffixes one ValidateEmitterName refuses instead of failing. */
	FName MakeAllowedEmitterName(FName BaseName);

	/** The handle is matched to the system's by id. Missing handles and unchanged values return false without a transaction or notification. */
	UE_API bool SetEmitterEnabled(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, bool bEnabled, bool bRequestRecompile = true, bool bShouldTransact = true);

	/**
	 * Whether RenameEmitter would give the emitter NewName: ValidateEmitterName must allow it, and it must not clash with another emitter's name. Emitter names are compared
	 * without a trailing _number, so Sparks_2 clashes with Sparks_3.
	 */
	bool CanRenameEmitter(const UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, FName NewName, FText& OutReason);

	/**
	 * Renames an emitter handle, matched to the system's by id, and broadcasts OnEmitterRenamed.
	 * Returns true when the native setter is invoked, even if name sanitization leaves the name unchanged.
	 * Returns false for a missing handle, a case-sensitive match to the requested name before sanitization, or a name CanRenameEmitter refuses.
	 * A name made unique against a reserved one (System001 when System001 is taken) is suffixed as MakeAllowedEmitterName does.
	 */
	UE_API bool RenameEmitter(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, FName NewName, bool bShouldTransact = true);

	/**
	 * Adds a stateless emitter handle, ready to author: a unique name, one spawn info, the default template and a
	 * default sprite renderer. The counterpart to AddEmitter, since an emitter is one kind or the other from the
	 * moment it is added, as it is in the System Overview. Without defaults it has the template only, for callers that build the spawn infos and renderers themselves.
	 * Returns the new handle's id, or an invalid guid if CanAddEmitters is false, the requested name is refused or the handle did not register.
	 */
	UE_API FGuid AddStatelessEmitter(UNiagaraSystem& System, FName RequestedName, bool bShouldTransact = true, bool bWithDefaults = true);

	/**
	 * Duplicates a handle into a target system, preserving its mode. The two systems may be the same.
	 * The source is matched to SourceSystem's handles by id. Returns the new handle's id, or an invalid guid for a missing source handle, a target failing CanAddEmitters, a refused requested name or a duplicate that did not register.
	 * A caller copying several handles passes bFinishListChange false, lets the first copy notify before mutation,
	 * passes bNotifyPreChange false for later copies, then repairs the graph and notifies once when done.
	 */
	FGuid CopyEmitterHandle(UNiagaraSystem& SourceSystem, const FNiagaraEmitterHandle& SourceEmitterHandle, UNiagaraSystem& TargetSystem, FName RequestedName, bool bShouldTransact = true, bool bFinishListChange = true, bool bNotifyPreChange = true);

	/** One handle for CopyEmitterHandles to copy: the system holding it and its id there. */
	struct FEmitterHandleCopySource
	{
		UNiagaraSystem* System = nullptr;
		FGuid EmitterHandleId;
	};

	/**
	 * Copies handles into a target system as the System Overview's duplicate and paste do, so each copy works there: CopyEmitterHandle, then
	 * the copy calls the target's own copies of its source's scratch pads, and gains the User parameters it references from a source other
	 * than the target. A User parameter the target has with the same name and type is shared; one it has under the same name with another
	 * type is added under a unique name, with its source value, and every copy in the batch that references it is pointed at that one.
	 * Returns the new ids in source order, an invalid one for a copy that did not register while the others still land. Returns an empty
	 * array, with no edit, if the target fails CanAddEmitters or any source handle is missing. Repairs the overview graph and broadcasts OnEmitterListChanged once, unless bFinishListChange is false for a caller that has
	 * overview nodes of its own to bind to the copies first. OutRenamedUserParameters, when given, maps each renamed source parameter to the
	 * parameter added for it.
	 */
	TArray<FGuid> CopyEmitterHandles(TConstArrayView<FEmitterHandleCopySource> Sources, UNiagaraSystem& TargetSystem, TMap<FNiagaraVariable, FNiagaraVariable>* OutRenamedUserParameters = nullptr, bool bShouldTransact = true, bool bFinishListChange = true);

	void AddUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, bool bShouldTransact = true);

	bool IsValidUserParameterName(FName Name);
	/** Rejects stored names and collisions between a qualified name and a short User redirect in either direction. */
	bool IsUserParameterNameAvailable(const UNiagaraSystem& System, const FNiagaraVariableBase& Parameter);

	/** Creates a qualified User parameter with its initial value in one transaction. Rejects any existing name. */
	UE_API bool CreateUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, const FNiagaraVariant& InitialValue, bool bShouldTransact = true);

	/** Reads authored defaults, with positions returned as FVector bytes. DI results borrow the system-owned instance; callers needing detached edits must duplicate it. */
	bool GetUserParameterDefaultValue(const UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FNiagaraVariant& OutValue);

	/** Rejects missing parameters and incompatible payloads before mutation. Positions accept FVector or FNiagaraPosition bytes without coordinate rebasing. */
	UE_API bool SetUserParameterDefaultValue(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, const FNiagaraVariant& DefaultValue, bool bShouldTransact = true);

	/** Whether RemoveUserParameter would remove UserParameter: one of System's User parameters, named with or without its User namespace. */
	bool CanRemoveUserParameter(const UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FText& OutReason);

	/**
	 * Removes a User parameter as the parameter panel deletes it: bindings to it are cleared, renderer attribute bindings to it reset, and stack
	 * inputs that read it take its current value. Compilation is caller controlled. False, with nothing changed and OutReason saying why, when refused.
	 */
	UE_API bool RemoveUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FText* OutReason = nullptr, bool bShouldTransact = true);
}

#undef UE_API
