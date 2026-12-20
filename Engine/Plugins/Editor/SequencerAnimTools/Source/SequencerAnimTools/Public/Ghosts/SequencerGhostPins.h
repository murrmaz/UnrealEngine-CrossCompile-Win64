// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Templates/SharedPointer.h"

class ISequencer;
class USkeletalMeshComponent;
struct FGuid;
struct FSequencerGhostPoses;
struct FSequencerGhostSettings;

namespace UE
{
namespace SequencerAnimTools
{
namespace Ghosts
{

/** Shows or hides ghosts as the viewport Ghosts button does, without pinning the selection. Returns whether ghosts are shown. */
SEQUENCERANIMTOOLS_API bool SetGhostsVisible(bool bVisible);

/** True while ghosts are shown. */
SEQUENCERANIMTOOLS_API bool AreGhostsVisible();

/** Changes whenever a ghost setting changes, so the owner of kept settings can copy the current settings again. */
SEQUENCERANIMTOOLS_API uint32 GetGhostSettingsSerial();

/** True when any ghost is pinned, including the pins kept while ghosts are hidden. */
SEQUENCERANIMTOOLS_API bool HasPinnedGhosts();

/**
 * Pins the ghost of a skeletal mesh component as a new item that keeps InSettings. With InPoses it draws those poses at their frames
 * instead of evaluating the sequence. BindingGuid must resolve to the component or its owner in the sequencer's focused sequence.
 * The caller may change InSettings and InPoses in place, then call RefreshPinnedGhosts; a pose is changed by replacing its bone
 * transform array, not by editing the array. Pins that share InSettings either all have InPoses or none do. Returns false when
 * ghosts are hidden or the component can't be pinned.
 */
SEQUENCERANIMTOOLS_API bool PinSkeletalMeshGhost(const ISequencer& Sequencer, USkeletalMeshComponent& Component, const FGuid& BindingGuid,
	const TSharedRef<const FSequencerGhostSettings>& InSettings, const TSharedPtr<const FSequencerGhostPoses>& InPoses = nullptr);

/** True when a ghost that keeps InSettings is pinned, including the pins kept while ghosts are hidden. */
SEQUENCERANIMTOOLS_API bool IsPinnedWithSettings(const TSharedRef<const FSequencerGhostSettings>& InSettings);

/** Unpins the ghosts that keep InSettings, including the pins kept while ghosts are hidden. */
SEQUENCERANIMTOOLS_API void UnpinGhostsWithSettings(const TSharedRef<const FSequencerGhostSettings>& InSettings);

/** Redraws the pinned ghosts after the owner of their kept settings changed those settings in place. */
SEQUENCERANIMTOOLS_API void RefreshPinnedGhosts();

} // namespace Ghosts
} // namespace SequencerAnimTools
} // namespace UE
