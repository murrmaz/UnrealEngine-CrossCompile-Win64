// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "DataStorage/Handles.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Templates/SharedPointer.h"

#include "VerseContentBrowserFactory.generated.h"

struct FAssetData;
namespace UE::Editor::ContentBrowser { class IContentSource; }
namespace VerseContentBrowser { class FVerseExtraItems; }

/**
 * Registers the Verse content source, which shows the Verse path rows in the Content Browser. The Verse path registry makes
 * one Verse path row for each Verse definition. The Verse content source shows:
 * - Each domain and module, as a folder
 * - Each class and interface, as an asset, except the generated base of the class of an asset. A Verse struct is a class in the
 *   registry
 * - Each constant or variable with a Verse asset, as an asset
 * - Each asset with a Verse path which no Verse definition links to, except the redirectors and the assets inside other assets, as
 *   an extra item in the module of its parent path, with a virtual module for each part of its path with no module
 * - No other definitions, such as functions
 */
UCLASS()
class UVerseContentBrowserFactory final : public UEditorDataStorageFactory
{
	GENERATED_BODY()

public:
	// UEditorDataStorageFactory
	virtual void PostRegister(UE::Editor::DataStorage::ICoreProvider& DataStorage) override;
	virtual void PreShutdown(UE::Editor::DataStorage::ICoreProvider& DataStorage) override;
	// ~UEditorDataStorageFactory

	/** Unregisters the Verse content source if PostRegister registered it, removes the OnAssetRenamed binding and the extra items */
	void Shutdown();

private:
	TSharedRef<UE::Editor::ContentBrowser::IContentSource> CreateContentSource();

	/** Moves the favorites of a renamed asset, such as an entity prefab, whose Verse path follows its asset path */
	void OnAssetRenamed(const FAssetData& AssetData, const FString& OldObjectPath);

private:
	bool bContentSourceRegistered = false;

	FDelegateHandle AssetRenamedHandle;

	/** The extra items of all the Verse content sources, made from editor start, so the first view shows them with no wait */
	TSharedPtr<VerseContentBrowser::FVerseExtraItems> ExtraItems;
};
