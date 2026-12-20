// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

class UToolMenu;
struct FToolUIAction;

namespace UE
{
namespace SequencerAnimTools
{
namespace GhostMenu
{

/**
 * Adds the "Ghosts" toggle + submenu to the level editor viewport's Transform toolbar menu,
 * next to Motion Paths, following the same external-registration pattern the anim mixer uses
 * for its trails entry. Safe to call once UToolMenus is available (module startup callback).
 */
void RegisterGhostsToolbarEntry();
void UnregisterGhostsToolbarEntry();

/** Fills the Ghosts submenu: Ghost Mode, Pinned, Ghost Render, and Advanced sections. */
void PopulateGhostMenu(UToolMenu* InMenu);

/**
 * The toolbar toggle. Without modifiers, toggles ghosts on/off. While ghosts are visible:
 * SHIFT adds the selection to the pin list, CTRL resets the pin list to the selection,
 * ALT removes the selection from the pin list.
 */
FToolUIAction MakeGhostToggleAction();

} // namespace GhostMenu
} // namespace SequencerAnimTools
} // namespace UE
