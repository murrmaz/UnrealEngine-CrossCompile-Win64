// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AssetRegistry/AssetData.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Styling/SlateColor.h"
#include "VerseContentBrowser.h"

namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser
{
	/**
	 * Returns the TEDS row of the asset shown for a field row, or InvalidRowHandle if it has none. For a caller which
	 * already knows that the row is a field row
	 */
	UE::Editor::DataStorage::RowHandle FindFieldAssetRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle FieldRow);

	/** Returns the Verse path of a Verse path row or of an extra item, else an empty string */
	FString GetItemVersePath(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle Row);

	/** Returns true when Path is Prefix or below it, with no regard to the spaces and the slash at their ends. Verse paths ignore the case of their domain only */
	bool IsAtOrBelowVersePath(FStringView Path, FStringView Prefix);

	/** Returns true when A and B are the same Verse path. The domains compare without case, and the other levels compare with case */
	bool IsSameVersePath(FStringView A, FStringView B);

	/** Returns VersePath without its spaces and its slash at the end, such as /MyGame for "/MyGame/ " */
	FStringView TrimVersePathEnd(FStringView VersePath);

	/** Returns the name of a Verse path row or of an extra item, or an empty string for another row */
	FString GetVersePathNameString(const UE::Editor::DataStorage::ICoreProvider& DataStorage, UE::Editor::DataStorage::RowHandle Row);

	/** Returns true for a domain, a module or a virtual module, which the Verse content source shows with a folder icon */
	bool IsVerseFolder(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle Row);

	/** Opens the asset editor of the asset of each row which has one: the Verse asset of a Verse path row, or the asset of an extra asset */
	void OpenAssetEditorForRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> VersePathRows);

	/** Opens the asset editors of Assets, as the Open of the Content Browser opens them */
	void OpenAssetEditors(TConstArrayView<FAssetData> Assets);

	/** Returns the asset data of the asset of each row which has one, in the order of VersePathRows */
	TArray<FAssetData> FindVerseAssetDataForRows(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		TConstArrayView<UE::Editor::DataStorage::RowHandle> VersePathRows);

	/**
	 * Returns the TEDS row of the asset of a Verse path row or of an extra asset, else InvalidRowHandle. A rename of the asset keeps its
	 * row and updates its asset data
	 */
	UE::Editor::DataStorage::RowHandle FindItemAssetRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle Row);

	/** Returns the asset data of the Verse asset of a Verse path row, or of the asset of an extra item, else empty asset data */
	FAssetData FindVerseAssetData(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/** Returns the color of the asset type of the Verse asset of a Verse path row, or the foreground color if it has none */
	FSlateColor FindVerseAssetColor(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/**
	 * Returns true for a Verse path row which the Verse content source shows: not a function or an alias, a field only with a
	 * Verse asset, and a class unless it is the generated base of the class of an asset
	 */
	bool IsShownVersePathRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/**
	 * Returns the row of the Verse type of a Verse path row. For a class or an interface, the type is its first shown super
	 * class, such as mesh for the class of a static mesh. For a constant or a variable, the type is the first shown class of
	 * its value object, such as texture. InvalidRowHandle for a folder, or for a field with no value object yet
	 */
	UE::Editor::DataStorage::RowHandle FindVerseTypeRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/** Returns the TedsTypeInfo row of the class of the value object of a field row, or InvalidRowHandle for a field with no value yet */
	UE::Editor::DataStorage::RowHandle FindFieldValueTypeInfoRow(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle FieldRow);

	/**
	 * Returns the row of the Verse type of a field whose value has the class of TypeInfoRow, as FindVerseTypeRow. Many fields share a
	 * class, so a caller can keep the result for each type info row
	 */
	UE::Editor::DataStorage::RowHandle FindVerseTypeRowOfTypeInfo(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle TypeInfoRow);

	/**
	 * Returns the name of the Verse type of a Verse path row, else its kind, such as "module" or "constant". An extra asset gives the
	 * name of its asset type, such as Level, and a virtual module is a Folder, as in the Content Browser
	 */
	FText GetVersePathTypeText(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/**
	 * Returns the words of the Verse specifiers of a Verse path row, such as "public" and "abstract": the access level, the abstract
	 * and final flags of the registry, and the concrete, castable, native and final_super flags of the class once it is
	 * loaded
	 */
	TArray<FString> FindVerseSpecifiers(
		UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);
	/**
	 * Returns the Verse specifiers of a Verse path row, as written in Verse, such as "<public> <abstract>", with the modules of a
	 * scoped access, such as "<scoped{/a, /b}>"
	 */
	FString MakeVerseSpecifiersText(
		UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);
} // namespace VerseContentBrowser
