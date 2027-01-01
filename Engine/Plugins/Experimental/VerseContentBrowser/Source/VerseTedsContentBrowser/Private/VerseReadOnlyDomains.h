// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"

namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser
{
	/** A Verse package: the Verse path of its root module, whether the user can edit its code, and the folder of its root module */
	struct FVersePackagePath
	{
		FString VersePath;
		bool bIsReadOnly = false;
		FString DirPath;

		/** The name of the package or of the plugin, such as MyGame */
		FString Name;
	};

	/**
	 * The packages of the Verse compiler. A package is read-only when the compiler has only its digest (a role other than Source),
	 * or when Epic made it (an API scope)
	 */
	TArray<FVersePackagePath> FindVersePackagePaths();

	/**
	 * The mounted plugins with content and a Verse path, with their content folders. A plugin is read-only when Epic made it (an API scope).
	 * The compiler makes a package of a plugin only once it holds a Verse file, but the assets of the plugin already have Verse paths
	 */
	TArray<FVersePackagePath> FindVersePluginPaths();

	/** The plugins of FindVersePluginPaths which can hold Verse code (CanContainVerse), the only ones which the Verse compiler builds */
	TArray<FVersePackagePath> FindVerseCodePluginPaths();

	/**
	 * Returns the plugins of Plugins with no package of the same folder in Packages, read-only also in a read-only domain of Packages.
	 * The first Verse file of such a plugin goes to its content folder, and the next Verse build makes its package
	 */
	TArray<FVersePackagePath> FindVersePluginsWithNoPackage(TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins);

	/**
	 * Whether Plugin is read-only: Epic made it (an API scope), its package in Packages is read-only, or its domain is read-only by Packages,
	 * as for a plugin of Epic with no Verse scope at /Fortnite.com/Season44_BRLobby
	 */
	bool IsReadOnlyVersePlugin(const FVersePackagePath& Plugin, TConstArrayView<FVersePackagePath> Packages);

	/**
	 * Whether the domain at VersePath is read-only: it has packages at, above or below it, and none of them can be edited. A domain
	 * with no package is not read-only. Verse domains ignore case
	 */
	bool IsReadOnlyVerseDomain(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages);

	/**
	 * Gives FReadOnlyNavigableRowTag to the read-only domains, and removes it from the other domains in InOutTaggedRows. A domain row below the
	 * root is read-only by its Packages, and a virtual module of the root in ExtraDomainRows, which has no package, by its Plugins.
	 * InOutTaggedRows holds the rows which this tagged, so a tag added by others stays. Without a package and a plugin, which is no Verse
	 * compiler, no domain is read-only
	 */
	void UpdateReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<FVersePackagePath> Packages,
		TConstArrayView<FVersePackagePath> Plugins, TConstArrayView<UE::Editor::DataStorage::RowHandle> ExtraDomainRows,
		TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows);

	/** Removes FReadOnlyNavigableRowTag from the rows in InOutTaggedRows and empties it */
	void ClearReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows);
}
