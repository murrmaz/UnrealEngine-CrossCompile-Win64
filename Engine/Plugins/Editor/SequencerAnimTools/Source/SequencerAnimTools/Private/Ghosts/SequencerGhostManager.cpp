// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostManager.h"

#include "AnimationGhostingSettings.h"
#include "Components/SceneComponent.h"
#include "ControlRig.h"
#include "CoreGlobals.h"
#include "Editor.h"
#include "GameFramework/Actor.h"
#include "Ghosts/SequencerGhostInteraction.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "Ghosts/SequencerGhostTracker.h"
#include "ISequencer.h"
#include "LevelEditorSequencerIntegration.h"
#include "Misc/Change.h"
#include "Misc/ITransaction.h"
#include "Modules/ModuleManager.h"
#include "SequencerAnimToolsModule.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UE
{
namespace SequencerAnimTools
{

namespace GhostManagerPrivate
{

FSequencerGhostManager* GetGhostManager()
{
	const FSequencerAnimToolsModule* Module = FModuleManager::GetModulePtr<FSequencerAnimToolsModule>(TEXT("SequencerAnimTools"));
	return Module ? Module->GetGhostManager() : nullptr;
}

bool IsSamePin(const FSavedGhostPin& A, const FSavedGhostPin& B)
{
	return A.Type == B.Type
		&& A.ControlRig == B.ControlRig
		&& A.ControlName == B.ControlName
		&& A.ControlTrack == B.ControlTrack
		&& A.Actor.Component == B.Actor.Component
		&& A.ObjectTrack == B.ObjectTrack
		&& A.BindingGuid == B.BindingGuid
		&& A.Settings == B.Settings
		&& A.Poses == B.Poses;
}

bool AreSamePins(const TArray<FSavedGhostPin>& A, const TArray<FSavedGhostPin>& B)
{
	if (A.Num() != B.Num())
	{
		return false;
	}
	for (const FSavedGhostPin& Pin : A)
	{
		const bool bFound = B.ContainsByPredicate([&Pin](const FSavedGhostPin& Other)
		{
			return IsSamePin(Pin, Other);
		});
		if (!bFound)
		{
			return false;
		}
	}
	return true;
}

// Undo record of a pin change: the pinned items before and after it.
class FGhostPinChange : public FCommandChange
{
public:
	FGhostPinChange(TArray<FSavedGhostPin> InPinsBefore, TArray<FSavedGhostPin> InPinsAfter)
		: PinsBefore(MoveTemp(InPinsBefore))
		, PinsAfter(MoveTemp(InPinsAfter))
	{
	}

	virtual void Apply(UObject* Object) override
	{
		if (FSequencerGhostManager* Manager = GetGhostManager())
		{
			Manager->SetPins(PinsAfter);
		}
	}

	virtual void Revert(UObject* Object) override
	{
		if (FSequencerGhostManager* Manager = GetGhostManager())
		{
			Manager->SetPins(PinsBefore);
		}
	}

	virtual FString ToString() const override
	{
		return TEXT("Ghost Pin Change");
	}

private:
	TArray<FSavedGhostPin> PinsBefore;
	TArray<FSavedGhostPin> PinsAfter;
};

} // namespace GhostManagerPrivate

FScopedGhostPinTransaction::FScopedGhostPinTransaction(const FText& InDescription)
	: Transaction(InDescription)
{
	if (const FSequencerGhostManager* Manager = GhostManagerPrivate::GetGhostManager())
	{
		PinsBefore = Manager->GetPins();
	}
}

FScopedGhostPinTransaction::~FScopedGhostPinTransaction()
{
	const FSequencerGhostManager* Manager = GhostManagerPrivate::GetGhostManager();
	TArray<FSavedGhostPin> PinsAfter = Manager ? Manager->GetPins() : TArray<FSavedGhostPin>();
	if (!GUndo || GhostManagerPrivate::AreSamePins(PinsBefore, PinsAfter))
	{
		Transaction.Cancel();
		return;
	}
	GUndo->StoreUndo(USequencerGhostToolOptions::GetGhostOptions(),
		MakeUnique<GhostManagerPrivate::FGhostPinChange>(MoveTemp(PinsBefore), MoveTemp(PinsAfter)));
}

FSequencerGhostManager::FSequencerGhostManager()
{
	OnGhostOptionChangedHandle = USequencerGhostToolOptions::GetGhostOptions()->OnGhostPropertyChanged.AddRaw(
		this, &FSequencerGhostManager::OnGhostOptionChanged);
	OnDeleteAllPinnedHandle = USequencerGhostToolOptions::GetGhostOptions()->OnDeleteAllPinned.AddRaw(
		this, &FSequencerGhostManager::OnDeleteAllPinned);
	OnRenderSettingChangedHandle = UAnimationGhostingSettings::Get()->OnGhostRenderPropertyChanged.AddRaw(
		this, &FSequencerGhostManager::OnRenderSettingChanged);
	OnObjectsReplacedHandle = FCoreUObjectDelegates::OnObjectsReplaced.AddRaw(this, &FSequencerGhostManager::OnObjectsReplaced);
}

FSequencerGhostManager::~FSequencerGhostManager()
{
	Deactivate();

	FCoreUObjectDelegates::OnObjectsReplaced.Remove(OnObjectsReplacedHandle);
	OnObjectsReplacedHandle.Reset();

	// The options CDOs may already be dead at engine shutdown; only unbind while UObjects live.
	if (UObjectInitialized())
	{
		if (USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions())
		{
			// Turns the toggle off without broadcasting the change.
			Options->bShowGhosts = false;
			Options->OnGhostPropertyChanged.Remove(OnGhostOptionChangedHandle);
			Options->OnDeleteAllPinned.Remove(OnDeleteAllPinnedHandle);
		}
		if (UAnimationGhostingSettings* RenderSettings = UAnimationGhostingSettings::Get())
		{
			RenderSettings->OnGhostRenderPropertyChanged.Remove(OnRenderSettingChangedHandle);
		}
	}
}

void FSequencerGhostManager::Tick(float DeltaTime)
{
	// Rebuilds the trackers when a sequencer focused another sequence, which re-pins that sequence's saved pins.
	bool bSequenceActivated = false;
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		bSequenceActivated |= Tracker->ConsumeSequenceActivated();
	}
	if (bSequenceActivated)
	{
		RebuildTrackers();
	}

	bool bGhostsChanged = false;
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->UpdateIfDirty();
		bGhostsChanged |= Tracker->ConsumeGhostsChanged();
	}

	if (Interaction.IsValid())
	{
		if (bGhostsChanged)
		{
			Interaction->MarkSelectionDirty();
		}
		Interaction->Tick();
	}
}

FSequencerGhostTracker* FSequencerGhostManager::FindTrackerForItem(const FGuid& ItemGuid) const
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		if (Tracker->HasItem(ItemGuid))
		{
			return Tracker.Get();
		}
	}
	return nullptr;
}

FGuid FSequencerGhostManager::FindControlItem(const UControlRig* InControlRig, const FName& InControlName) const
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		const FGuid ItemGuid = Tracker->FindControlItem(InControlRig, InControlName);
		if (ItemGuid.IsValid())
		{
			return ItemGuid;
		}
	}
	return FGuid();
}

USequencerGhostInteraction* FSequencerGhostManager::GetInteraction() const
{
	return Interaction.Get();
}

FSequencerGhostTracker* FSequencerGhostManager::FindTrackerForSequencer(const ISequencer* Sequencer) const
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		if (Sequencer && Tracker->GetSequencer().Get() == Sequencer)
		{
			return Tracker.Get();
		}
	}
	return nullptr;
}

void FSequencerGhostManager::SetSelectedGhosts(const TSet<FGhostKey>& SelectedGhosts)
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->SetSelectedGhosts(SelectedGhosts);
	}
}

bool FSequencerGhostManager::AllowsGhostPosing() const
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		if (Tracker->AllowsGhostPosing())
		{
			return true;
		}
	}
	return false;
}

TArray<FSavedGhostPin> FSequencerGhostManager::GetPins() const
{
	TArray<FSavedGhostPin> Pins = SavedPins;
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->SavePinnedItems(Pins);
	}
	return Pins;
}

void FSequencerGhostManager::SetPins(const TArray<FSavedGhostPin>& InPins)
{
	// Unpins every item in the trackers and empties the pinned list and SavedPins.
	USequencerGhostToolOptions::GetGhostOptions()->DeleteAllPinned();

	SavedPins = InPins;
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->RestorePinnedItems(SavedPins);
		Tracker->MarkItemsDirty();
	}
}

void FSequencerGhostManager::UnpinSettings(const TSharedPtr<const FSequencerGhostSettings>& InSettings)
{
	if (!InSettings.IsValid())
	{
		return;
	}

	// DeletePinned broadcasts OnDeletePinned, which unpins the item in its tracker.
	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	for (int32 Index = Options->GetNumPinned() - 1; Index >= 0; --Index)
	{
		const USequencerGhostToolOptions::FPinnedGhost* PinnedGhost = Options->GetPinnedGhost(Index);
		if (PinnedGhost && PinnedGhost->KeptSettings == InSettings)
		{
			Options->DeletePinned(Index);
		}
	}

	SavedPins.RemoveAll([&InSettings](const FSavedGhostPin& Pin)
	{
		return Pin.Settings == InSettings;
	});
}

void FSequencerGhostManager::MarkTrackersDirty()
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->MarkItemsDirty();
		Tracker->MarkFramesDirty();
	}
}

bool FSequencerGhostManager::IsTickable() const
{
	return bActive && Trackers.Num() > 0;
}

TStatId FSequencerGhostManager::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(FSequencerGhostManager, STATGROUP_Tickables);
}

void FSequencerGhostManager::OnGhostOptionChanged(FName PropertyName)
{
	++SettingsSerial;
	if (PropertyName == GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts))
	{
		if (USequencerGhostToolOptions::GetGhostOptions()->bShowGhosts)
		{
			Activate();
		}
		else
		{
			Deactivate();
		}
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bAllowGhostPosing))
	{
		if (Interaction.IsValid() && !AllowsGhostPosing())
		{
			Interaction->ClearSelection();
		}
	}
}

void FSequencerGhostManager::OnRenderSettingChanged(FName PropertyName)
{
	++SettingsSerial;

	// The subsystem refreshes material parameters itself; trackers compose their ghosts again for the show and
	// original material toggles and for the before and after colors.
	const bool bComposeChanged =
		PropertyName == GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowGhostedObject)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowOutline)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bUseOriginalMaterials)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PreColor)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PostColor);
	if (bActive && bComposeChanged)
	{
		for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
		{
			Tracker->MarkFramesDirty();
		}
	}
}

void FSequencerGhostManager::Activate()
{
	if (bActive)
	{
		return;
	}
	bActive = true;

	OnSequencersChangedHandle = FLevelEditorSequencerIntegration::Get().GetOnSequencersChanged().AddRaw(
		this, &FSequencerGhostManager::RebuildTrackers);

	Interaction.Reset(NewObject<USequencerGhostInteraction>(GetTransientPackage()));
	Interaction->Initialize(this);

	RebuildTrackers();
}

void FSequencerGhostManager::Deactivate()
{
	if (!bActive)
	{
		return;
	}
	bActive = false;

	FLevelEditorSequencerIntegration::Get().GetOnSequencersChanged().Remove(OnSequencersChangedHandle);
	OnSequencersChangedHandle.Reset();

	if (Interaction.IsValid())
	{
		if (UObjectInitialized())
		{
			Interaction->Shutdown();
		}
		Interaction.Reset();
	}

	SaveTrackerPins();
	Trackers.Reset();

	if (UObjectInitialized())
	{
		// The pinned list refers to the destroyed trackers' items; SavedPins re-pins them on the next activation.
		if (USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions())
		{
			Options->ResetPinnedItems();
		}
	}
}

void FSequencerGhostManager::RebuildTrackers()
{
	// The ghost selection refers to the trackers being replaced.
	if (Interaction.IsValid())
	{
		Interaction->ClearSelection();
	}
	SaveTrackerPins();
	Trackers.Reset();

	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	// The pinned list is rebuilt from SavedPins by the new trackers.
	Options->ResetPinnedItems();

	for (const TWeakPtr<ISequencer>& WeakSequencer : FLevelEditorSequencerIntegration::Get().GetSequencers())
	{
		if (WeakSequencer.IsValid())
		{
			TUniquePtr<FSequencerGhostTracker>& Tracker = Trackers.Add_GetRef(MakeUnique<FSequencerGhostTracker>(WeakSequencer));
			Tracker->RestorePinnedItems(SavedPins);
		}
	}

	if (Trackers.Num() == 0)
	{
		// No sequencer to ghost; turn the toggle back off. Direct assignment avoids re-entering
		// OnGhostOptionChanged through PostEditChangeProperty.
		Options->bShowGhosts = false;
		Deactivate();
	}
}

void FSequencerGhostManager::SaveTrackerPins()
{
	for (const TUniquePtr<FSequencerGhostTracker>& Tracker : Trackers)
	{
		Tracker->SavePinnedItems(SavedPins);
	}

	// Drop pins whose rig or component no longer exists.
	SavedPins.RemoveAll([](const FSavedGhostPin& Pin)
	{
		return Pin.Type == FSavedGhostPin::EType::Control ? !Pin.ControlRig.IsValid() : !Pin.Actor.Component.IsValid();
	});
}

void FSequencerGhostManager::OnDeleteAllPinned()
{
	SavedPins.Reset();
}

void FSequencerGhostManager::OnObjectsReplaced(const TMap<UObject*, UObject*>& ReplacementMap)
{
	for (FSavedGhostPin& Pin : SavedPins)
	{
		const UObject* OldControlRig = Pin.ControlRig.GetEvenIfUnreachable();
		if (UObject* const* Replacement = OldControlRig ? ReplacementMap.Find(OldControlRig) : nullptr)
		{
			Pin.ControlRig = Cast<UControlRig>(*Replacement);
		}
		const UObject* OldComponent = Pin.Actor.Component.GetEvenIfUnreachable();
		if (UObject* const* Replacement = OldComponent ? ReplacementMap.Find(OldComponent) : nullptr)
		{
			Pin.Actor.Component = Cast<USceneComponent>(*Replacement);
		}
		const UObject* OldActor = Pin.Actor.Actor.GetEvenIfUnreachable();
		if (UObject* const* Replacement = OldActor ? ReplacementMap.Find(OldActor) : nullptr)
		{
			Pin.Actor.Actor = Cast<AActor>(*Replacement);
		}
	}
}

} // namespace SequencerAnimTools
} // namespace UE
