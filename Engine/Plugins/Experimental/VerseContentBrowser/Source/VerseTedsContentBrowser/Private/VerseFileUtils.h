// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Templates/Function.h"
#include "VerseReadOnlyDomains.h"

namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser
{
	/**
	 * Returns the full path of the folder of the module at VersePath: the folder of a root of FolderRoots with the longest Verse path at or
	 * above VersePath, joined with the rest of VersePath. Of the roots with that Verse path, the first one with the folder wins, and a root
	 * with no folder is skipped. Empty when no root holds VersePath, or when DirectoryExists finds no such folder, as for a module defined
	 * in a Verse file
	 */
	FString FindModuleFolder(FStringView VersePath, TConstArrayView<FVersePackagePath> FolderRoots, TFunctionRef<bool(const FString& Directory)> DirectoryExists);

	/** What finds an item on disk: the row of its asset, or the Verse path of its folder. Both are empty for an item with neither */
	struct FVerseItemDiskSource
	{
		/** The name of the item */
		FString Name;

		/** The TEDS row of the asset of the item, which a rename of the asset keeps */
		UE::Editor::DataStorage::RowHandle AssetRow = UE::Editor::DataStorage::InvalidRowHandle;

		/** The Verse path of a domain, a module or a virtual module */
		FString FolderVersePath;

		bool bIsVirtualModule = false;
	};

	/** Returns what finds the item of Row on disk. A class, an interface, a function or a field with no asset gets an empty source */
	FVerseItemDiskSource MakeItemDiskSource(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row);

	/**
	 * Returns the full path on disk of Source: the package file of its asset, the folder of a domain or a module in Packages, or the folder
	 * of a virtual module in Plugins. Empty for an empty source, for a cooked asset, and for a file or a folder which does not exist
	 */
	FString FindPathOnDisk(const UE::Editor::DataStorage::ICoreProvider& Storage, const FVerseItemDiskSource& Source,
		TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins);
} // namespace VerseContentBrowser
