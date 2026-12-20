// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "UObject/NameTypes.h"

namespace TedsContentBrowser::Private::Palettes
{
	/** An item of a palette, as its view lists it */
	struct FPaletteItem
	{
		UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::InvalidRowHandle;
		FString Name;
		FString PathKey;
	};

	/**
	 * Returns the items of a palette of the content sources bar with its saved search, in the order of its view, at most MaxItems.
	 * bOutHasMore tells whether the palette lists more
	 */
	TArray<FPaletteItem> GetPaletteItems(FName PaletteId, int32 MaxItems, bool& bOutHasMore);

	/** Without actor authoring, adds the palettes of the content sources bar to the +Add menu of the level editor, in place of the placement categories */
	void RegisterPlaceMenu();
	void UnregisterPlaceMenu();
}
