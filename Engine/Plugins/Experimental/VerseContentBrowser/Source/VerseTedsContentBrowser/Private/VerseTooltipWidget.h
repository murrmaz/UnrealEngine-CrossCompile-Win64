// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ContentBrowserItemWidgets.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Widgets/SBoxPanel.h"

#include "VerseTooltipWidget.generated.h"

struct FAssetData;

UCLASS()
class UVerseTooltipWidgetFactory final : public UEditorDataStorageFactory
{
	GENERATED_BODY()

public:
	~UVerseTooltipWidgetFactory() override = default;

	// UEditorDataStorageFactory
	virtual void RegisterWidgetConstructors(
		UE::Editor::DataStorage::ICoreProvider& DataStorage,
		UE::Editor::DataStorage::IUiProvider& DataStorageUi) const override;

	// ~UEditorDataStorageFactory
};

USTRUCT()
struct FVerseTooltipWidgetConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FVerseTooltipWidgetConstructor();
	~FVerseTooltipWidgetConstructor() override = default;

	// FSimpleWidgetConstructor
	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;

	// ~FSimpleWidgetConstructor
};

namespace VerseContentBrowser
{
	/**
	 * Returns the properties of the Verse data of a Verse path row: its Verse type or base type, and its specifiers. Returns no property
	 * for an asset with no Verse definition or a virtual module, as these rows have no Verse data
	 */
	TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> MakeVerseInfoProperties(
		UE::Editor::DataStorage::ICoreProvider* Storage,
		UE::Editor::DataStorage::RowHandle VersePathRow);

	/**
	 * Returns the lines of the engine data of an asset, as the asset tooltip of the Content Browser, with "Engine" before a key
	 * which a Verse reader could take for Verse data, such as "Engine Path"
	 */
	TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> MakeEngineInfoProperties(const FAssetData& AssetData);
}
