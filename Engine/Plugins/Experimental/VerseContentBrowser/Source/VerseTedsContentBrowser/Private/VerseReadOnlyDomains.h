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
	};

	/**
	 * The packages of the Verse compiler. A package is read-only when the compiler has only its digest (a role other than Source),
	 * or when Epic made it (an API scope)
	 */
	TArray<FVersePackagePath> FindVersePackagePaths();

	/**
	 * Whether the domain at VersePath is read-only: it has packages at, above or below it, and none of them can be edited. A domain
	 * with no package is not read-only. Verse paths ignore case
	 */
	bool IsReadOnlyVerseDomain(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages);

	/**
	 * Gives FReadOnlyNavigableRowTag to the read-only domains, the rows below the root, and removes it from the others in
	 * InOutTaggedRows. InOutTaggedRows holds the rows which this tagged, so a tag added by others stays. Without a package, which
	 * is no Verse compiler, no domain is read-only
	 */
	void UpdateReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<FVersePackagePath> Packages,
		TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows);

	/** Removes FReadOnlyNavigableRowTag from the rows in InOutTaggedRows and empties it */
	void ClearReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows);
}
