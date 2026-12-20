// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostPins.h"

#include "Components/SkeletalMeshComponent.h"
#include "Ghosts/SequencerGhostManager.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "Ghosts/SequencerGhostTracker.h"
#include "ISequencer.h"
#include "Modules/ModuleManager.h"
#include "SequencerAnimToolsModule.h"
#include "UObject/UnrealType.h"

namespace UE
{
namespace SequencerAnimTools
{
namespace Ghosts
{

namespace GhostPinsPrivate
{

FSequencerGhostManager* GetGhostManager()
{
	const FSequencerAnimToolsModule* Module = FModuleManager::GetModulePtr<FSequencerAnimToolsModule>(TEXT("SequencerAnimTools"));
	return Module ? Module->GetGhostManager() : nullptr;
}

} // namespace GhostPinsPrivate

bool SetGhostsVisible(bool bVisible)
{
	if (!UObjectInitialized())
	{
		return false;
	}

	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	if (Options->bShowGhosts != bVisible)
	{
		Options->bShowGhosts = bVisible;
		FPropertyChangedEvent ChangedEvent(FindFProperty<FProperty>(USequencerGhostToolOptions::StaticClass(), GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts)));
		Options->PostEditChangeProperty(ChangedEvent);
	}

	// The ghost manager turns the option back off when it cannot start.
	return Options->bShowGhosts;
}

bool AreGhostsVisible()
{
	const FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager();
	return Manager && Manager->IsActive();
}

uint32 GetGhostSettingsSerial()
{
	const FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager();
	return Manager ? Manager->GetSettingsSerial() : 0;
}

bool HasPinnedGhosts()
{
	if (const FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager())
	{
		return !Manager->GetPins().IsEmpty();
	}
	return false;
}

bool PinSkeletalMeshGhost(const ISequencer& Sequencer, USkeletalMeshComponent& Component, const FGuid& BindingGuid,
	const TSharedRef<const FSequencerGhostSettings>& InSettings, const TSharedPtr<const FSequencerGhostPoses>& InPoses)
{
	const FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager();
	FSequencerGhostTracker* Tracker = (Manager && Manager->IsActive()) ? Manager->FindTrackerForSequencer(&Sequencer) : nullptr;
	if (!Tracker)
	{
		return false;
	}
	return Tracker->PinSkeletalMesh(&Component, BindingGuid, InSettings, InPoses).IsValid();
}

bool IsPinnedWithSettings(const TSharedRef<const FSequencerGhostSettings>& InSettings)
{
	const FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager();
	if (!Manager)
	{
		return false;
	}
	return Manager->GetPins().ContainsByPredicate([&InSettings](const FSavedGhostPin& Pin)
	{
		return Pin.Settings.Get() == &InSettings.Get();
	});
}

void UnpinGhostsWithSettings(const TSharedRef<const FSequencerGhostSettings>& InSettings)
{
	if (!UObjectInitialized())
	{
		return;
	}
	if (FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager())
	{
		Manager->UnpinSettings(InSettings);
	}
}

void RefreshPinnedGhosts()
{
	if (FSequencerGhostManager* Manager = GhostPinsPrivate::GetGhostManager())
	{
		Manager->MarkTrackersDirty();
	}
}

} // namespace Ghosts
} // namespace SequencerAnimTools
} // namespace UE
