// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostOptions.h"

#include "Algo/Unique.h"
#include "AnimationGhostingSettings.h"

int32 FSequencerGhostSettings::GetEffectiveFrameStep() const
{
	return FMath::Max(1, CustomFrameStep);
}

int32 USequencerGhostToolOptions::GetEffectiveFrameStep() const
{
	return GetCurrentSettings().GetEffectiveFrameStep();
}

FSequencerGhostSettings USequencerGhostToolOptions::GetCurrentSettings()
{
	const USequencerGhostToolOptions* Options = GetGhostOptions();
	const UAnimationGhostingSettings* RenderSettings = UAnimationGhostingSettings::Get();
	FSequencerGhostSettings Settings;
	Settings.bShowGhostsOnSelection = Options->bShowGhostsOnSelection;
	Settings.bAllowGhostPosing = Options->bAllowGhostPosing;
	Settings.GhostTiming = Options->GhostTiming;
	Settings.CustomFrameStep = Options->CustomFrameStep;
	Settings.FramesBefore = Options->GhostFramesBefore;
	Settings.FramesAfter = Options->GhostFramesAfter;
	Settings.CustomFrames = Options->CustomFrames;
	Settings.MaxNumGhosts = Options->MaxNumGhosts;
	Settings.ColorMode = Options->ColorMode;
	Settings.bScreenSpaceExpand = Options->bScreenSpaceExpand;
	Settings.ScreenSpaceExpandPixels = Options->ScreenSpaceExpandPixels;
	Settings.bShowGhostedObject = RenderSettings->bShowGhostedObject;
	Settings.bUseOriginalMaterials = RenderSettings->bUseOriginalMaterials;
	Settings.bShowOutline = RenderSettings->bShowOutline;
	Settings.OutlineWidth = RenderSettings->OutlineWidth;
	Settings.PreColor = RenderSettings->PreColor;
	Settings.PostColor = RenderSettings->PostColor;
	Settings.StartingOpacity = RenderSettings->StartingOpacity;
	Settings.EndOpacity = RenderSettings->EndOpacity;
	Settings.FillOpacity = RenderSettings->FillOpacity;
	return Settings;
}

namespace UE::SequencerAnimTools::GhostOptionsPrivate
{

// Assigns a value and records the property name when the value changes.
template<typename ValueType>
void AssignIfChanged(ValueType& OutTarget, const ValueType& InValue, FName InName, TArray<FName>& OutChanged)
{
	if (!(OutTarget == InValue))
	{
		OutTarget = InValue;
		OutChanged.Add(InName);
	}
}

// The frames sorted and without duplicates.
TArray<int32> MakeSortedUniqueFrames(TConstArrayView<int32> InFrames)
{
	TArray<int32> Frames(InFrames);
	Frames.Sort();
	Frames.SetNum(Algo::Unique(Frames));
	return Frames;
}

} // namespace UE::SequencerAnimTools::GhostOptionsPrivate

void USequencerGhostToolOptions::ApplySettings(const FSequencerGhostSettings& InSettings)
{
	using namespace UE::SequencerAnimTools::GhostOptionsPrivate;

	USequencerGhostToolOptions* Options = GetGhostOptions();
	TArray<FName> ChangedOptions;
	AssignIfChanged(Options->bShowGhostsOnSelection, InSettings.bShowGhostsOnSelection, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhostsOnSelection), ChangedOptions);
	AssignIfChanged(Options->bAllowGhostPosing, InSettings.bAllowGhostPosing, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bAllowGhostPosing), ChangedOptions);
	AssignIfChanged(Options->GhostTiming, InSettings.GhostTiming, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostTiming), ChangedOptions);
	AssignIfChanged(Options->CustomFrameStep, InSettings.CustomFrameStep, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, CustomFrameStep), ChangedOptions);
	AssignIfChanged(Options->GhostFramesBefore, InSettings.FramesBefore, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostFramesBefore), ChangedOptions);
	AssignIfChanged(Options->GhostFramesAfter, InSettings.FramesAfter, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostFramesAfter), ChangedOptions);
	AssignIfChanged(Options->ColorMode, InSettings.ColorMode, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, ColorMode), ChangedOptions);
	AssignIfChanged(Options->MaxNumGhosts, InSettings.MaxNumGhosts, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, MaxNumGhosts), ChangedOptions);
	AssignIfChanged(Options->bScreenSpaceExpand, InSettings.bScreenSpaceExpand, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bScreenSpaceExpand), ChangedOptions);
	AssignIfChanged(Options->ScreenSpaceExpandPixels, FMath::Max(0, InSettings.ScreenSpaceExpandPixels), GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, ScreenSpaceExpandPixels), ChangedOptions);

	// Custom frames are kept sorted and without duplicates.
	const TArray<int32> NewCustomFrames = MakeSortedUniqueFrames(InSettings.CustomFrames);
	AssignIfChanged(Options->CustomFrames, NewCustomFrames, GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, CustomFrames), ChangedOptions);

	UAnimationGhostingSettings* RenderSettings = UAnimationGhostingSettings::Get();
	TArray<FName> ChangedRenderSettings;
	AssignIfChanged(RenderSettings->bShowGhostedObject, InSettings.bShowGhostedObject, GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowGhostedObject), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->bUseOriginalMaterials, InSettings.bUseOriginalMaterials, GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bUseOriginalMaterials), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->bShowOutline, InSettings.bShowOutline, GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, bShowOutline), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->OutlineWidth, static_cast<float>(InSettings.OutlineWidth), GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, OutlineWidth), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->PreColor, InSettings.PreColor, GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PreColor), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->PostColor, InSettings.PostColor, GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, PostColor), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->StartingOpacity, static_cast<float>(InSettings.StartingOpacity), GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, StartingOpacity), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->EndOpacity, static_cast<float>(InSettings.EndOpacity), GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, EndOpacity), ChangedRenderSettings);
	AssignIfChanged(RenderSettings->FillOpacity, static_cast<float>(InSettings.FillOpacity), GET_MEMBER_NAME_CHECKED(UAnimationGhostingSettings, FillOpacity), ChangedRenderSettings);

	// Same notifications as editing each field in the Ghosts menu, with one save per settings object.
	for (const FName& PropertyName : ChangedOptions)
	{
		Options->OnGhostPropertyChanged.Broadcast(PropertyName);
	}
	if (!ChangedOptions.IsEmpty())
	{
		Options->SaveConfig();
	}
	for (const FName& PropertyName : ChangedRenderSettings)
	{
		RenderSettings->OnGhostRenderPropertyChanged.Broadcast(PropertyName);
	}
	if (!ChangedRenderSettings.IsEmpty())
	{
		RenderSettings->SaveConfig();
	}
}

void USequencerGhostToolOptions::ResetSettingsToDefaults()
{
	ApplySettings(FSequencerGhostSettings());
}

void USequencerGhostToolOptions::NotifyPropertyChanged(FName PropertyName)
{
	OnGhostPropertyChanged.Broadcast(PropertyName);
	SaveConfig();
}

void USequencerGhostToolOptions::SetCustomFrames(TConstArrayView<int32> InFrames)
{
	TArray<int32> NewFrames = UE::SequencerAnimTools::GhostOptionsPrivate::MakeSortedUniqueFrames(InFrames);
	if (NewFrames != CustomFrames)
	{
		CustomFrames = MoveTemp(NewFrames);
		NotifyPropertyChanged(GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, CustomFrames));
	}
}

void USequencerGhostToolOptions::AddCustomFrame(int32 InFrame)
{
	TArray<int32> NewFrames = CustomFrames;
	NewFrames.Add(InFrame);
	SetCustomFrames(NewFrames);
}

void USequencerGhostToolOptions::RemoveCustomFrame(int32 InFrame)
{
	TArray<int32> NewFrames = CustomFrames;
	NewFrames.Remove(InFrame);
	SetCustomFrames(NewFrames);
}

void USequencerGhostToolOptions::ClearCustomFrames()
{
	SetCustomFrames(TConstArrayView<int32>());
}

void USequencerGhostToolOptions::SetGhostTiming(EGhostTiming InTiming)
{
	if (GhostTiming != InTiming)
	{
		GhostTiming = InTiming;
		NotifyPropertyChanged(GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, GhostTiming));
	}
}

int32 USequencerGhostToolOptions::GetNumPinned() const
{
	return PinnedGhosts.Num();
}

USequencerGhostToolOptions::FPinnedGhost* USequencerGhostToolOptions::GetPinnedGhost(int32 Index)
{
	return PinnedGhosts.IsValidIndex(Index) ? &PinnedGhosts[Index] : nullptr;
}

int32 USequencerGhostToolOptions::GetIndexFromGuid(const FGuid& InGuid) const
{
	return PinnedGhosts.IndexOfByKey(InGuid);
}

void USequencerGhostToolOptions::PinSelection()
{
	OnPinSelection.Broadcast(nullptr, false);
}

void USequencerGhostToolOptions::PinSelectionWithCurrentSettings()
{
	OnPinSelection.Broadcast(MakeShared<const FSequencerGhostSettings>(GetCurrentSettings()), false);
}

void USequencerGhostToolOptions::PinSelectionWithCurrentPose()
{
	OnPinSelection.Broadcast(MakeShared<const FSequencerGhostSettings>(GetCurrentSettings()), true);
}

void USequencerGhostToolOptions::UnPinSelection()
{
	OnUnPinSelection.Broadcast();
}

void USequencerGhostToolOptions::AddPinned(const FPinnedGhost& InPinnedGhost)
{
	if (GetIndexFromGuid(InPinnedGhost.GhostGuid) == INDEX_NONE)
	{
		PinnedGhosts.Add(InPinnedGhost);
	}
}

void USequencerGhostToolOptions::DeletePinned(int32 Index)
{
	if (PinnedGhosts.IsValidIndex(Index))
	{
		const FGuid Guid = PinnedGhosts[Index].GhostGuid;
		PinnedGhosts.RemoveAt(Index);
		OnDeletePinned.Broadcast(Guid);
	}
}

void USequencerGhostToolOptions::DeletePinnedByGuid(const FGuid& InGuid)
{
	DeletePinned(GetIndexFromGuid(InGuid));
}

void USequencerGhostToolOptions::DeleteAllPinned()
{
	PinnedGhosts.Reset();
	OnDeleteAllPinned.Broadcast();
}

void USequencerGhostToolOptions::ResetPinnedItems()
{
	PinnedGhosts.Reset();
}
