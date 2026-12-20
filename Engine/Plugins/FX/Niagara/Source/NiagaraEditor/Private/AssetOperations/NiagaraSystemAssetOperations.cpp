// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AssetOperations/NiagaraSystemAssetOperations.h"

#include "Algo/AllOf.h"
#include "Editor.h"
#include "Materials/MaterialInterface.h"
#include "Math/Vector.h"
#include "NiagaraCommon.h"
#include "NiagaraConstants.h"
#include "NiagaraDataInterface.h"
#include "NiagaraEditorUtilities.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterEditorData.h"
#include "NiagaraEmitterFactoryNew.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraHlslKeywords.h"
#include "NiagaraSpriteRendererProperties.h"
#include "NiagaraScript.h"
#include "NiagaraScriptMergeManager.h"
#include "NiagaraSystemEditorData.h"
#include "UObject/UObjectGlobals.h"
#include "ViewModels/Stack/NiagaraStackGraphUtilities.h"
#include "NiagaraSystem.h"
#include "NiagaraTypes.h"
#include "NiagaraUserRedirectionParameterStore.h"
#include "NiagaraVariant.h"
#include "ScopedTransaction.h"
#include "String/ParseTokens.h"
#include "Stateless/NiagaraStatelessEmitter.h"
#include "Stateless/NiagaraStatelessEmitterTemplate.h"
#include "ViewModels/NiagaraScratchPadUtilities.h"
#include "ViewModels/NiagaraScratchPadScriptViewModel.h"
#include "ViewModels/NiagaraScratchPadViewModel.h"
#include "ViewModels/NiagaraSystemViewModel.h"

#define LOCTEXT_NAMESPACE "NiagaraSystemAssetOperations"

namespace UE::Niagara::AssetOperations
{
namespace Private
{
	/** The User parameter System stores for UserParameter, named with or without its User namespace; matched exactly, not through the store's redirects. */
	TOptional<FNiagaraVariable> FindStoredUserParameter(const UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter)
	{
		FNiagaraVariableBase UserVariable = UserParameter;
		FNiagaraUserRedirectionParameterStore::MakeUserVariable(UserVariable);
		for (const FNiagaraVariableWithOffset& Stored : System.GetExposedParameters().ReadParameterVariables())
		{
			if (static_cast<const FNiagaraVariableBase&>(Stored) == UserVariable)
			{
				return FNiagaraVariable(Stored);
			}
		}
		return TOptional<FNiagaraVariable>();
	}

	/** Without a template the emitter has no modules at all, and without a renderer it draws nothing. */
	void SetupStatelessEmitter(UNiagaraStatelessEmitter& StatelessEmitter, FName EmitterName, bool bWithDefaults)
	{
		// Matches the handle, which takes the plain name from the standard emitter AddEmitterHandle creates.
		StatelessEmitter.SetUniqueEmitterName(EmitterName.GetPlainNameString());
		if (UClass* TemplateClass = FindObject<UClass>(nullptr, TEXT("/Script/Niagara.NiagaraStatelessEmitterDefault")))
		{
			StatelessEmitter.SetEmitterTemplate(Cast<UNiagaraStatelessEmitterTemplate>(TemplateClass->GetDefaultObject()));
		}
		if (!bWithDefaults)
		{
			return;
		}
		StatelessEmitter.AddSpawnInfo();

		FSoftObjectPath DefaultMaterial(TEXT("Material'/Niagara/DefaultAssets/DefaultSpriteMaterial.DefaultSpriteMaterial'"));
		UNiagaraSpriteRendererProperties* NewRenderer = NewObject<UNiagaraSpriteRendererProperties>(&StatelessEmitter, "Renderer", RF_Transactional);
		NewRenderer->Material = Cast<UMaterialInterface>(DefaultMaterial.TryLoad());
		StatelessEmitter.AddRenderer(NewRenderer, FGuid());
	}

	FNiagaraEmitterHandle* FindHandle(UNiagaraSystem& System, const FGuid& EmitterHandleId)
	{
		return System.GetEmitterHandles().FindByPredicate([&EmitterHandleId](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == EmitterHandleId; });
	}

	/** Each round trip through a plain name string can expose another number, so System_0_0 ends as System. */
	FName StripNameNumbers(const FString& Name)
	{
		FName PlainName(*Name);
		while (PlainName.GetNumber() != NAME_NO_NUMBER_INTERNAL)
		{
			PlainName = FName(*PlainName.GetPlainNameString());
		}
		return PlainName;
	}

	/** GetUniqueName can strip a numeric suffix back to a reserved base (System001 to System), so re-check its result. */
	FName MakeUniqueAllowedEmitterName(FName BaseName, const TSet<FName>& ExistingNames)
	{
		const FName UniqueName = FNiagaraUtilities::GetUniqueName(MakeAllowedEmitterName(BaseName), ExistingNames);
		const FName AllowedName = MakeAllowedEmitterName(UniqueName);
		return AllowedName == UniqueName ? UniqueName : FNiagaraUtilities::GetUniqueName(AllowedName, ExistingNames);
	}

	/**
	 * The name also becomes a UObject name under the system, where a stateless emitter or an orphan left by an earlier
	 * delete can still hold it, and AddEmitterHandle dereferences the duplicate without checking it. So the number has
	 * to clear objects as well as handle names, as AddEmitter does for the same reason.
	 */
	FName MakeUniqueHandleName(UNiagaraSystem& System, FName BaseName)
	{
		TSet<FName> ExistingNames;
		for (const FNiagaraEmitterHandle& Handle : System.GetEmitterHandles())
		{
			ExistingNames.Add(Handle.GetName());
		}
		FName UniqueName = MakeUniqueAllowedEmitterName(BaseName, ExistingNames);
		while (FindObjectFast<UObject>(&System, UniqueName))
		{
			UniqueName.SetNumber(UniqueName.GetNumber() + 1);
		}
		return UniqueName;
	}

	/** Gives a handle copied from another system the User parameters it references, under a unique name where the target has the name with another type. */
	void CopyReferencedUserParameters(UNiagaraSystem& SourceSystem, UNiagaraSystem& TargetSystem, const FGuid& CopiedHandleId, TMap<FNiagaraVariable, FNiagaraVariable>& RenamedUserParameters)
	{
		const FNiagaraEmitterHandle* CopiedHandle = FindHandle(TargetSystem, CopiedHandleId);
		if (CopiedHandle == nullptr)
		{
			return;
		}

		const FNiagaraUserRedirectionParameterStore& SourceStore = SourceSystem.GetExposedParameters();
		FNiagaraUserRedirectionParameterStore& TargetStore = TargetSystem.GetExposedParameters();
		const TArray<FNiagaraVariable> ReferencedUserParameters = FNiagaraEditorUtilities::UserParameters::GetReferencedUserParametersFromEmitter(*CopiedHandle);
		// Bound stores and listeners read a new parameter's value on the layout change, so add the value before announcing the layout.
		auto AddWithSourceValue = [&SourceStore, &TargetStore](const FNiagaraVariable& SourceParameter, const FNiagaraVariable& TargetParameter)
		{
			{
				FNiagaraParameterStore::FScopedSuppressOnChanged SuppressNotifications(TargetStore);
				TargetStore.AddParameter(TargetParameter, /*bInitialize=*/true, /*bTriggerRebind=*/false);
				SourceStore.CopyParameterData(TargetStore, SourceParameter, TargetParameter);
			}
			TargetStore.TriggerOnLayoutChanged();
		};

		for (const FNiagaraVariable& UserParameter : ReferencedUserParameters)
		{
			// An unresolved reference stays unresolved rather than binding to a parameter with no source value.
			if (TargetStore.FindParameterVariable(UserParameter) != nullptr || SourceStore.FindParameterVariable(UserParameter) == nullptr)
			{
				continue;
			}

			if (TargetStore.FindParameterVariable(UserParameter, /*IgnoreType=*/true) != nullptr)
			{
				const FNiagaraVariable* RenamedUserParameter = RenamedUserParameters.Find(UserParameter);
				if (RenamedUserParameter == nullptr)
				{
					TArray<FNiagaraVariable> ExistingUserParameters;
					TargetStore.GetUserParameters(ExistingUserParameters);
					TSet<FName> ExistingNames;
					for (FNiagaraVariable& ExistingUserParameter : ExistingUserParameters)
					{
						TargetStore.RedirectUserVariable(ExistingUserParameter);
						ExistingNames.Add(ExistingUserParameter.GetName());
					}
					// The copy's other references come across under their own names, so the new name must not take one of them.
					for (const FNiagaraVariable& OtherReference : ReferencedUserParameters)
					{
						ExistingNames.Add(OtherReference.GetName());
					}
					const FNiagaraVariable NewUserParameter(UserParameter.GetType(), FNiagaraUtilities::GetUniqueName(UserParameter.GetName(), ExistingNames));
					AddWithSourceValue(UserParameter, NewUserParameter);
					RenamedUserParameter = &RenamedUserParameters.Add(UserParameter, NewUserParameter);
				}
				FNiagaraEditorUtilities::UserParameters::ReplaceUserParameterReferences(*CopiedHandle, UserParameter, *RenamedUserParameter, false);
			}
			else
			{
				AddWithSourceValue(UserParameter, UserParameter);
			}
		}
	}

} // namespace Private

/**
 * Posting the change alone is not enough: that only redraws, and a view model holds a raw handle pointer and an index
 * that the array invalidates as it grows.
 */
void FinishEmitterListChange(UNiagaraSystem& System)
{
	RepairOverviewGraph(System);
	OnPostEmitterListChange().Broadcast(System);
}

void RepairOverviewGraph(UNiagaraSystem& System)
{
	FNiagaraStackGraphUtilities::RebuildEmitterNodes(System);
	UNiagaraSystemEditorData* SystemEditorData = CastChecked<UNiagaraSystemEditorData>(System.GetEditorData(), ECastCheckedType::NullChecked);
	SystemEditorData->SynchronizeOverviewGraphWithSystem(System);
}

bool HasUnappliedScratchPadChanges(UNiagaraSystem& System)
{
	TArray<TSharedPtr<FNiagaraSystemViewModel>> ViewModels;
	TNiagaraViewModelManager<UNiagaraSystem, FNiagaraSystemViewModel>::GetAllViewModelsForObject(&System, ViewModels);
	return ViewModels.ContainsByPredicate([](const TSharedPtr<FNiagaraSystemViewModel>& ViewModel)
	{
		// Asked of each script, as the scratch pad's aggregate is cached and some graph edits do not clear it.
		return ViewModel.IsValid() && ViewModel->GetScriptScratchPadViewModel() != nullptr && ViewModel->GetScriptScratchPadViewModel()->GetScriptViewModels().ContainsByPredicate([](const TSharedRef<FNiagaraScratchPadScriptViewModel>& ScriptViewModel)
		{
			return ScriptViewModel->HasUnappliedChanges();
		});
	});
}

void ApplyScratchPadChanges(UNiagaraSystem& System)
{
	TArray<TSharedPtr<FNiagaraSystemViewModel>> ViewModels;
	TNiagaraViewModelManager<UNiagaraSystem, FNiagaraSystemViewModel>::GetAllViewModelsForObject(&System, ViewModels);
	for (const TSharedPtr<FNiagaraSystemViewModel>& ViewModel : ViewModels)
	{
		if (ViewModel.IsValid() && ViewModel->GetScriptScratchPadViewModel() != nullptr)
		{
			ViewModel->GetScriptScratchPadViewModel()->ApplyScratchPadChanges();
		}
	}
}

FOnEmitterRenamed& OnEmitterRenamed()
{
	static FOnEmitterRenamed Delegate;
	return Delegate;
}

FOnEmitterEnabledChanged& OnEmitterEnabledChanged()
{
	static FOnEmitterEnabledChanged Delegate;
	return Delegate;
}

FOnPreEmitterListChange& OnPreEmitterListChange()
{
	static FOnPreEmitterListChange Delegate;
	return Delegate;
}

FOnPostEmitterListChange& OnPostEmitterListChange()
{
	static FOnPostEmitterListChange Delegate;
	return Delegate;
}

bool CanAddEmitters(const UNiagaraSystem& System)
{
	const UNiagaraScript* SpawnScript = System.GetSystemSpawnScript();
	const UNiagaraScript* UpdateScript = System.GetSystemUpdateScript();
	return SpawnScript && UpdateScript && SpawnScript->GetLatestSource() && UpdateScript->GetLatestSource();
}

FGuid AddEmitter(UNiagaraSystem& System, UNiagaraEmitter& Emitter, FGuid EmitterVersion, bool bCreateCopy, bool bShouldTransact)
{
	if (!CanAddEmitters(System))
	{
		return FGuid();
	}

	// Capture active components before their instances are torn down for the handle edit.
	FNiagaraSystemUpdateContext UpdateContext(&System, true);
	OnPreEmitterListChange().Broadcast(System);
	FNiagaraEditorUtilities::KillSystemInstances(System);

	const FScopedTransaction AddTransaction(LOCTEXT("AddEmitter", "Add emitter"), bShouldTransact);
	System.Modify();

	TSet<FName> EmitterHandleNames;
	for (const FNiagaraEmitterHandle& EmitterHandle : System.GetEmitterHandles())
	{
		EmitterHandleNames.Add(EmitterHandle.GetName());
	}

	UNiagaraSystemEditorData* SystemEditorData = CastChecked<UNiagaraSystemEditorData>(System.GetEditorData(), ECastCheckedType::NullChecked);
	FNiagaraEmitterHandle EmitterHandle;
	if (SystemEditorData->GetOwningSystemIsPlaceholder() == false)
	{
		// FNiagaraUtilities::GetUniqueName will produce a unique emitter name (i.e. Empty -> Empty001 -> Empty002, etc)
		// but it will not produce a unique number so if that UObject is already taken by another object type we need to find a unique number
		// The number is not important to the stack / emitter name as it's not displayed but is important to avoid colliding between UNiagaraEmitter and UNiagaraStatelessEmitter types
		FName EmitterName = Private::MakeUniqueAllowedEmitterName(Emitter.GetFName(), EmitterHandleNames);
		while (FindObjectFast<UObject>(&System, EmitterName))
		{
			EmitterName.SetNumber(EmitterName.GetNumber() + 1);
		}

		EmitterHandle = System.AddEmitterHandle(Emitter, EmitterName, EmitterVersion);
	}
	else if (bCreateCopy)
	{
		// When editing an emitter asset we add the emitter as a duplicate so that the parent emitter is duplicated, but it's parent emitter
		// information is maintained.
		checkf(System.GetNumEmitters() == 0, TEXT("Can not add multiple emitters to a system being edited in emitter asset mode."));
		FNiagaraEmitterHandle TemporaryEmitterHandle(Emitter, EmitterVersion);
		EmitterHandle = System.DuplicateEmitterHandle(TemporaryEmitterHandle, *Emitter.GetUniqueEmitterName());
	}
	else
	{
		EmitterHandle = FNiagaraEmitterHandle(Emitter, EmitterVersion);
		System.AddEmitterHandleDirect(EmitterHandle);		
	}

	// We only want to use the default view state when actually adding an emitter to a system asset, not when opening up an emitter which adds said emitter to a transient system
	if (SystemEditorData->GetOwningSystemIsPlaceholder() == false)
	{
		FVersionedNiagaraEmitterData* EmitterData = EmitterHandle.GetEmitterData();
		UNiagaraEmitterEditorData* EmitterEditorData = EmitterData ? Cast<UNiagaraEmitterEditorData>(EmitterData->GetEditorData()) : nullptr;
		if (EmitterEditorData)
		{
			EmitterEditorData->SetShowSummaryView(Emitter.GetEmitterData(EmitterVersion)->AddEmitterDefaultViewState == ENiagaraEmitterDefaultSummaryState::Summary ? true : false);
			const TRange<float> SystemRange = SystemEditorData->GetPlaybackRange();
			const TRange<float> EmitterRange = EmitterEditorData->GetPlaybackRange();
			const TRange<float> ExpandedRange(
				FMath::Min(SystemRange.GetLowerBoundValue(), EmitterRange.GetLowerBoundValue()),
				FMath::Max(SystemRange.GetUpperBoundValue(), EmitterRange.GetUpperBoundValue()));
			if (ExpandedRange != SystemRange)
			{
				SystemEditorData->Modify();
				SystemEditorData->SetPlaybackRange(ExpandedRange);
			}
		}
	}
	
	FinishEmitterListChange(System);

	return EmitterHandle.GetId();
}

void DeleteEmitters(UNiagaraSystem& System, const TSet<FGuid>& EmitterHandleIds, bool bShouldTransact)
{
	FNiagaraSystemUpdateContext UpdateContext(&System, true);
	OnPreEmitterListChange().Broadcast(System);
	FNiagaraEditorUtilities::KillSystemInstances(System);

	const FScopedTransaction DeleteTransaction(EmitterHandleIds.Num() == 1 ? LOCTEXT("DeleteEmitter", "Delete emitter") : LOCTEXT("DeleteEmitters", "Delete emitters"), bShouldTransact);

	System.Modify();
	System.RemoveEmitterHandlesById(EmitterHandleIds);

	FNiagaraScriptMergeManager::Get()->ClearMergeAdapterCache();
	FinishEmitterListChange(System);
}

void DeleteEmitter(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, bool bShouldTransact)
{
	DeleteEmitters(System, TSet<FGuid>{ EmitterHandle.GetId() }, bShouldTransact);
}

bool ValidateEmitterName(const FString& Name, FText& OutError)
{
	if (Name.Len() >= NAME_SIZE)
	{
		OutError = FText::Format(LOCTEXT("EmitterNameTooLong", "Emitter names must be shorter than {0} characters."), FText::AsNumber(NAME_SIZE));
		return false;
	}

	// Adding and copying keep only the plain name, so "System_0" lands as System and "None_0" as None.
	const FName EmitterName = Private::StripNameNumbers(Name);
	if (EmitterName.IsNone() || EmitterName.ToString().TrimStartAndEnd().IsEmpty())
	{
		OutError = LOCTEXT("EmitterNameEmpty", "Emitter names can't be empty.");
		return false;
	}

	static const FName ReservedNamespaces[] =
	{
		FNiagaraConstants::ArrayNamespace,
		FName(PARAM_MAP_RAPID_ITERATION_BASE_STR),
		FNiagaraConstants::DataInstanceNamespace,
		FNiagaraConstants::EmitterNamespace,
		FNiagaraConstants::EngineNamespace,
		FNiagaraConstants::InitialNamespace,
		FNiagaraConstants::LocalNamespace,
		FNiagaraConstants::ModuleNamespace,
		FNiagaraConstants::OutputNamespace,
		FNiagaraConstants::OwnerNamespace,
		FNiagaraConstants::ParameterCollectionNamespace,
		FNiagaraConstants::ParticleAttributeNamespace,
		FNiagaraConstants::PreviousNamespace,
		FNiagaraConstants::SharedNamespace,
		FNiagaraConstants::StackContextNamespace,
		FNiagaraConstants::StaticSwitchNamespace,
		FNiagaraConstants::SystemNamespace,
		FNiagaraConstants::TransientNamespace,
		FNiagaraConstants::UserNamespace
	};
	// The handle stores the sanitized name, so check that form too.
	const FName SanitizedName = Private::StripNameNumbers(FNiagaraUtilities::SanitizeNameForObjectsAndPackages(Name));
	for (const FName ReservedNamespace : ReservedNamespaces)
	{
		if (EmitterName == ReservedNamespace || SanitizedName == ReservedNamespace)
		{
			OutError = FText::Format(LOCTEXT("EmitterNameReserved", "\"{0}\" is a reserved parameter namespace; an emitter's own parameters are named after the emitter, so it can't use this name."), FText::FromString(Name));
			return false;
		}
	}

	if (UE::Niagara::Hlsl::IsKeyword(EmitterName.ToString()) || UE::Niagara::Hlsl::IsKeyword(SanitizedName.ToString()))
	{
		OutError = FText::Format(LOCTEXT("EmitterNameHlslKeyword", "\"{0}\" is a reserved HLSL keyword and can't be used as an emitter name."), FText::FromString(Name));
		return false;
	}

	OutError = FText::GetEmpty();
	return true;
}

bool ValidateEmitterName(FName Name, FText& OutError)
{
	return ValidateEmitterName(Name.ToString(), OutError);
}

FName MakeAllowedEmitterName(FName BaseName)
{
	FText Unused;
	if (ValidateEmitterName(BaseName, Unused))
	{
		return BaseName;
	}
	const FString BaseString = BaseName.IsNone() ? FString() : BaseName.ToString().TrimStartAndEnd();
	const FString Suffix(TEXT("_Emitter"));
	return BaseString.IsEmpty() ? FName(TEXT("NewEmitter")) : FName(*(BaseString.Left(NAME_SIZE - 1 - Suffix.Len()) + Suffix));
}

bool SetEmitterEnabled(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, bool bEnabled, bool bRequestRecompile, bool bShouldTransact)
{
	const FGuid EmitterHandleId = EmitterHandle.GetId();
	FNiagaraEmitterHandle* StoredHandle = Private::FindHandle(System, EmitterHandleId);
	if (StoredHandle == nullptr || StoredHandle->GetIsEnabled() == bEnabled)
	{
		return false;
	}
	FScopedTransaction ScopedTransaction(LOCTEXT("SetEmitterEnabled", "Change emitter enabled state"), bShouldTransact);
	System.Modify();
	StoredHandle->SetIsEnabled(bEnabled, System, bRequestRecompile);
	OnEmitterEnabledChanged().Broadcast(System, EmitterHandleId);
	return true;
}

bool CanRenameEmitter(const UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, FName NewName, FText& OutReason)
{
	if (!ValidateEmitterName(NewName, OutReason))
	{
		return false;
	}
	const FNiagaraEmitterHandle* StoredHandle = System.GetEmitterHandles().FindByPredicate([&EmitterHandle](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() == EmitterHandle.GetId(); });
	if (StoredHandle == nullptr)
	{
		OutReason = FText::Format(LOCTEXT("RenameMissingEmitter", "'{0}' has no such emitter."), FText::FromString(System.GetName()));
		return false;
	}
	// Emitter names are unique without their number (GetUniqueName), so Sparks_2 clashes with Sparks_3.
	const FName PlainName(FName(*FNiagaraUtilities::SanitizeNameForObjectsAndPackages(NewName.ToString())), 0);
	const FNiagaraEmitterHandle* Clash = System.GetEmitterHandles().FindByPredicate([StoredHandle, PlainName](const FNiagaraEmitterHandle& Handle) { return Handle.GetId() != StoredHandle->GetId() && FName(Handle.GetName(), 0) == PlainName; });
	if (Clash != nullptr)
	{
		OutReason = FText::Format(LOCTEXT("RenameClash", "'{0}' clashes with the emitter '{1}'. Emitter names must differ by more than a trailing _number."), FText::FromName(NewName), FText::FromName(Clash->GetName()));
		return false;
	}
	return true;
}

bool RenameEmitter(UNiagaraSystem& System, const FNiagaraEmitterHandle& EmitterHandle, FName NewName, bool bShouldTransact)
{
	const FGuid EmitterHandleId = EmitterHandle.GetId();
	FNiagaraEmitterHandle* StoredHandle = Private::FindHandle(System, EmitterHandleId);
	FText Reason;
	if (StoredHandle == nullptr || StoredHandle->GetName().IsEqual(NewName, ENameCase::CaseSensitive) || !CanRenameEmitter(System, *StoredHandle, NewName, Reason))
	{
		return false;
	}

	TSet<FName> OtherEmitterNames;
	for (const FNiagaraEmitterHandle& OtherEmitterHandle : System.GetEmitterHandles())
	{
		if (OtherEmitterHandle.GetId() != EmitterHandleId)
		{
			OtherEmitterNames.Add(OtherEmitterHandle.GetName());
		}
	}

	// The setter makes the sanitized name unique the same way, so an already unique allowed name passes through unchanged.
	const FName SanitizedName(*FNiagaraUtilities::SanitizeNameForObjectsAndPackages(NewName.ToString()));
	const FName AllowedName = Private::MakeUniqueAllowedEmitterName(SanitizedName, OtherEmitterNames);
	FScopedTransaction ScopedTransaction(LOCTEXT("RenameEmitter", "Edit emitter name"), bShouldTransact);
	System.Modify();
	StoredHandle->SetName(AllowedName, System);
	OnEmitterRenamed().Broadcast(System, EmitterHandleId);
	return true;
}

FGuid AddStatelessEmitter(UNiagaraSystem& System, FName RequestedName, bool bShouldTransact, bool bWithDefaults)
{
	FText NameError;
	if (!CanAddEmitters(System) || (!RequestedName.IsNone() && !ValidateEmitterName(RequestedName, NameError)))
	{
		return FGuid();
	}

	OnPreEmitterListChange().Broadcast(System);
	FNiagaraEditorUtilities::KillSystemInstances(System);

	const FName UniqueName = Private::MakeUniqueHandleName(System, RequestedName.IsNone() ? FName("Lightweight") : RequestedName);
	const FScopedTransaction AddTransaction(LOCTEXT("AddLightweightEmitter", "Add lightweight emitter"), bShouldTransact);
	System.Modify();

	// The handle keeps an empty standard emitter alongside the stateless one, as the System Overview's add does.
	UNiagaraEmitter* EmptyEmitter = NewObject<UNiagaraEmitter>(GetTransientPackage());
	UNiagaraEmitterFactoryNew::InitializeEmitter(EmptyEmitter, false);
	EmptyEmitter->SetUniqueEmitterName(UniqueName.ToString());
	EmptyEmitter->SetFlags(RF_Transactional);
	EmptyEmitter->bIsInheritable = false;

	const FGuid AddedEmitterHandleId = System.AddEmitterHandle(*EmptyEmitter, UniqueName, FGuid()).GetId();
	FNiagaraEmitterHandle* AddedHandle = Private::FindHandle(System, AddedEmitterHandleId);
	if (AddedHandle == nullptr)
	{
		return FGuid();
	}

	const FName StatelessObjectName = MakeUniqueObjectName(&System, UNiagaraStatelessEmitter::StaticClass(), *UniqueName.ToString());
	UNiagaraStatelessEmitter* StatelessEmitter = NewObject<UNiagaraStatelessEmitter>(&System, StatelessObjectName, RF_Transactional);
	Private::SetupStatelessEmitter(*StatelessEmitter, UniqueName, bWithDefaults);
	AddedHandle->SetStatelessEmitter(StatelessEmitter);
	AddedHandle->SetEmitterMode(System, ENiagaraEmitterMode::Stateless);

	FinishEmitterListChange(System);
	return AddedEmitterHandleId;
}

FGuid CopyEmitterHandle(UNiagaraSystem& SourceSystem, const FNiagaraEmitterHandle& SourceEmitterHandle, UNiagaraSystem& TargetSystem, FName RequestedName, bool bShouldTransact, bool bFinishListChange, bool bNotifyPreChange)
{
	const FNiagaraEmitterHandle* FoundHandle = Private::FindHandle(SourceSystem, SourceEmitterHandle.GetId());
	FText NameError;
	if (FoundHandle == nullptr || !CanAddEmitters(TargetSystem) || (!RequestedName.IsNone() && !ValidateEmitterName(RequestedName, NameError)))
	{
		return FGuid();
	}
	// Copied because duplicating appends to the handle array, which reallocates under a reference into it.
	const FNiagaraEmitterHandle HandleToDuplicate = *FoundHandle;

	if (bNotifyPreChange)
	{
		OnPreEmitterListChange().Broadcast(TargetSystem);
	}
	FNiagaraEditorUtilities::KillSystemInstances(TargetSystem);
	const FName UniqueName = Private::MakeUniqueHandleName(TargetSystem, RequestedName.IsNone() ? HandleToDuplicate.GetName() : RequestedName);
	const FScopedTransaction CopyTransaction(LOCTEXT("CopyEmitterHandle", "Copy emitter handle"), bShouldTransact);
	TargetSystem.Modify();
	const FGuid NewEmitterHandleId = TargetSystem.DuplicateEmitterHandle(HandleToDuplicate, UniqueName).GetId();

	if (bFinishListChange)
	{
		FinishEmitterListChange(TargetSystem);
	}
	return Private::FindHandle(TargetSystem, NewEmitterHandleId) ? NewEmitterHandleId : FGuid();
}

TArray<FGuid> CopyEmitterHandles(TConstArrayView<FEmitterHandleCopySource> Sources, UNiagaraSystem& TargetSystem, TMap<FNiagaraVariable, FNiagaraVariable>* OutRenamedUserParameters, bool bShouldTransact, bool bFinishListChange)
{
	TArray<FGuid> NewEmitterHandleIds;
	const bool bAllSourcesFound = Algo::AllOf(Sources, [](const FEmitterHandleCopySource& Source) { return Source.System && Private::FindHandle(*Source.System, Source.EmitterHandleId); });
	if (Sources.IsEmpty() || !bAllSourcesFound || !CanAddEmitters(TargetSystem))
	{
		return NewEmitterHandleIds;
	}

	const FScopedTransaction CopyTransaction(Sources.Num() == 1 ? LOCTEXT("CopyEmitterHandle", "Copy emitter handle") : LOCTEXT("CopyEmitterHandles", "Copy emitter handles"), bShouldTransact);
	TargetSystem.Modify();
	TMap<FNiagaraVariable, FNiagaraVariable> RenamedUserParameters;
	bool bEmitterListChangeStarted = false;
	for (const FEmitterHandleCopySource& Source : Sources)
	{
		const FNiagaraEmitterHandle* SourceHandle = Private::FindHandle(*Source.System, Source.EmitterHandleId);
		const FGuid NewEmitterHandleId = SourceHandle != nullptr ? CopyEmitterHandle(*Source.System, *SourceHandle, TargetSystem, NAME_None, false, false, !bEmitterListChangeStarted) : FGuid();
		bEmitterListChangeStarted |= NewEmitterHandleId.IsValid();
		if (const FNiagaraEmitterHandle* CopiedHandle = Private::FindHandle(TargetSystem, NewEmitterHandleId))
		{
			FNiagaraScratchPadUtilities::FixExternalScratchPadScriptsForEmitter(*Source.System, CopiedHandle->GetInstance());
			if (Source.System != &TargetSystem)
			{
				Private::CopyReferencedUserParameters(*Source.System, TargetSystem, NewEmitterHandleId, RenamedUserParameters);
			}
		}
		NewEmitterHandleIds.Add(NewEmitterHandleId);
	}

	if (bFinishListChange)
	{
		FinishEmitterListChange(TargetSystem);
	}
	if (OutRenamedUserParameters)
	{
		*OutRenamedUserParameters = MoveTemp(RenamedUserParameters);
	}
	return NewEmitterHandleIds;
}

void AddUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, bool bShouldTransact)
{
	const FScopedTransaction Transaction(LOCTEXT("AddUserParameter", "Add user parameter"), bShouldTransact);
	System.Modify();
	System.GetExposedParameters().AddParameter(UserParameter);
}

bool IsValidUserParameterName(FName Name)
{
	const FNameBuilder NameBuilder(Name);
	const FStringView Text = NameBuilder.ToView();
	if (!Text.StartsWith(TEXT("User.")) || Text.TrimEnd().Len() != Text.Len())
	{
		return false;
	}

	bool bHasEmptySegment = false;
	UE::String::ParseTokens(Text, TEXT('.'), [&bHasEmptySegment](FStringView Segment) { bHasEmptySegment |= Segment.IsEmpty(); }, UE::String::EParseTokensOptions::Trim);
	return !bHasEmptySegment;
}

bool IsUserParameterNameAvailable(const UNiagaraSystem& System, const FNiagaraVariableBase& Parameter)
{
	const FNiagaraUserRedirectionParameterStore& Store = System.GetExposedParameters();
	if (Store.FindParameterOffset(Parameter, /*IgnoreType=*/true))
	{
		return false;
	}

	// Adding User.User.X would install a redirect under the existing stored name User.X.
	const FNameBuilder Name(Parameter.GetName());
	const FNiagaraVariableBase ShortParameter(Parameter.GetType(), FName(Name.ToView().RightChop(5)));
	return Store.FNiagaraParameterStore::FindParameterOffset(ShortParameter, /*IgnoreType=*/true) == nullptr;
}

bool CreateUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, const FNiagaraVariant& InitialValue, bool bShouldTransact)
{
	if (!IsValidUserParameterName(UserParameter.GetName()) || !InitialValue.IsValidParameterValue(UserParameter.GetType()))
	{
		return false;
	}
	if (!IsUserParameterNameAvailable(System, UserParameter))
	{
		return false;
	}
	if (UserParameter.IsDataInterface() && UserParameter.GetType().GetClass()->HasAnyClassFlags(CLASS_Abstract))
	{
		return false;
	}

	// Cancelling a nested transaction would also discard the caller's undo record.
	const bool bOwnsTransaction = bShouldTransact && GEditor && !GEditor->IsTransactionActive();
	FScopedTransaction Transaction(LOCTEXT("CreateUserParameter", "Create user parameter"), bOwnsTransaction);
	System.Modify();
	FNiagaraUserRedirectionParameterStore& Store = System.GetExposedParameters();
	{
		// Publish the new layout only after bound stores and listeners can read the authored value.
		FNiagaraParameterStore::FScopedSuppressOnChanged SuppressNotifications(Store);
		if (!Store.AddParameter(UserParameter, /*bInitialize=*/true, /*bTriggerRebind=*/false))
		{
			Transaction.Cancel();
			return false;
		}
		if (!SetUserParameterDefaultValue(System, UserParameter, InitialValue, false))
		{
			Store.RemoveParameter(UserParameter);
			Transaction.Cancel();
			return false;
		}
	}
	Store.TriggerOnLayoutChanged();
	return true;
}

bool GetUserParameterDefaultValue(const UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FNiagaraVariant& OutValue)
{
	return System.GetExposedParameters().GetParameterValue(UserParameter, OutValue);
}

bool SetUserParameterDefaultValue(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, const FNiagaraVariant& DefaultValue, bool bShouldTransact)
{
	FNiagaraUserRedirectionParameterStore& Store = System.GetExposedParameters();
	const int32 ParameterOffset = Store.IndexOf(UserParameter);
	if (ParameterOffset == INDEX_NONE || !DefaultValue.IsValidParameterValue(UserParameter.GetType()))
	{
		return false;
	}
	UNiagaraDataInterface* Destination = UserParameter.IsDataInterface() ? Store.GetDataInterface(ParameterOffset) : nullptr;
	if (UserParameter.IsDataInterface() && (Destination == nullptr || Destination->GetClass() != UserParameter.GetType().GetClass()))
	{
		return false;
	}

	FScopedTransaction Transaction(LOCTEXT("SetUserParameterDefaultValue", "Set user parameter default"), bShouldTransact);
	System.Modify();
	if (Destination)
	{
		Destination->Modify();
	}
	return Store.SetParameterValue(UserParameter, DefaultValue);
}

bool CanRemoveUserParameter(const UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FText& OutReason)
{
	if (!Private::FindStoredUserParameter(System, UserParameter).IsSet())
	{
		OutReason = FText::Format(LOCTEXT("NoSuchUserParameter", "{0} is not a User parameter of the system."), FText::FromName(UserParameter.GetName()));
		return false;
	}
	return true;
}

bool RemoveUserParameter(UNiagaraSystem& System, const FNiagaraVariableBase& UserParameter, FText* OutReason, bool bShouldTransact)
{
	FText Reason;
	if (!CanRemoveUserParameter(System, UserParameter, Reason))
	{
		if (OutReason != nullptr)
		{
			*OutReason = Reason;
		}
		return false;
	}
	// A copy: UserParameter can be an entry of the store, which the removal invalidates.
	const FNiagaraVariable Stored = Private::FindStoredUserParameter(System, UserParameter).GetValue();
	const FScopedTransaction Transaction(LOCTEXT("DeleteParameter", "Delete parameter"), bShouldTransact);
	System.Modify();
	FNiagaraEditorUtilities::UserParameters::DeleteUserParameterReferences(System, Stored, false);
	System.GetExposedParameters().RemoveParameter(Stored);
	System.HandleVariableRemoved(Stored, true);
	return true;
}

} // namespace UE::Niagara::AssetOperations

#undef LOCTEXT_NAMESPACE
