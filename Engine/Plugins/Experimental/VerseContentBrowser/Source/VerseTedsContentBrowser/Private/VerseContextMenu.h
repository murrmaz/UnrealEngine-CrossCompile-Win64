// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"

class FMenuBuilder;
namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser
{
	/**
	 * Adds the entries of the right-click menu of the selected Verse path rows and extra items. Returns false, with no entry added,
	 * when no selected row has a Verse path, such as the root
	 */
	bool FillContextMenu(
		FMenuBuilder& MenuBuilder,
		UE::Editor::DataStorage::ICoreProvider& Storage,
		TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows);

	/** Returns the Verse paths of the classes and interfaces of Rows, or none when no class opener is registered */
	TArray<FString> GetClassPaths(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	/** Opens each of ClassPaths with the class opener registered first, if one is */
	void OpenClassPaths(TConstArrayView<FString> ClassPaths);

	/** Returns the text which Copy Verse Path copies: the Verse path of each row which has one, other than the root, one per line */
	FString GetVersePathsText(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);
} // namespace VerseContentBrowser
