// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

namespace UE::MarkingMenus::SequencerMenus
{
	/**
	 * Registers the MainMenuName menu and the shared InterpolationMenuName menu. Each interpolation slot resolves, when the
	 * menu is generated, to the Curve Editor command if the context maps it and to the Sequencer command otherwise.
	 * Call from a UToolMenus startup callback, inside an FToolMenuOwnerScoped for OwnerName, after FSequencerCommands is registered.
	 */
	void RegisterSequencerMarkingMenus();

	/**
	 * Registers the CurveEditorMainMenuName menu, whose Blend Sliders, Tangents and Filters submenu entries open BlendSlidersMenuName,
	 * InterpolationMenuName and CurveEditorFiltersMenuName once the module registers them as the entries' targets, and the
	 * CurveEditorFiltersMenuName menu: the engine's filters in fixed slots and any other filter in Overflow.
	 * Call from a UToolMenus startup callback, inside an FToolMenuOwnerScoped for OwnerName, after FCurveEditorCommands is registered
	 * and FCurveEditorFilterCommands is created.
	 */
	void RegisterSequencerCurveEditorMarkingMenus();

	/**
	 * Registers the BlendSlidersMenuName menu: the TweeningUtils commands, unmapped ones left out when the menu is generated.
	 * Call from a UToolMenus startup callback, inside an FToolMenuOwnerScoped for OwnerName, after FTweeningUtilsCommands is registered.
	 */
	void RegisterBlendSlidersMarkingMenu();
}
