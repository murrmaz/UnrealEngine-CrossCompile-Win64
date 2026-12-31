// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DataStorage/CommonTypes.h"
#include "DataStorage/Handles.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Internationalization/Text.h"
#include "Misc/Attribute.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Textures/SlateIcon.h"
#include "UObject/ObjectMacros.h"

#include "ContentBrowserNewItem.generated.h"

class SWidget;

namespace TedsContentBrowser::Private
{
	/** An item which the user names before it is created, as the old Content Browser names a new asset */
	struct FNewItem
	{
		FString DefaultName;

		/** The name as typed so far, first the default name, which a name box made again starts with */
		FString CurrentName;

		FSlateIcon Icon;
		TFunction<bool(const FString& Name, FText& OutError)> VerifyName;
		TFunction<void(const FString& Name)> Commit;
		TFunction<void()> Cancel;

		/** Set by the first Commit or Cancel, which ends the item */
		bool bIsDone = false;

		bool Verify(const FString& Name, FText& OutError) const;
		void Finish(const FString& Name);
		void Abandon();
	};

	/** Returns the text box which names Item, focused with its text selected */
	TSharedRef<SWidget> MakeNewItemNameWidget(const TSharedRef<FNewItem>& Item);

	/** Returns the inline rename of FContentBrowserInlineRenameColumn when that column of TableViewerWidgetRow names Row, else null */
	TSharedPtr<FNewItem> FindInlineRename(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle TableViewerWidgetRow,
		UE::Editor::DataStorage::RowHandle Row);

	/**
	 * Returns Label, which shows the inline rename of FContentBrowserInlineRenameColumn in its place while that column of
	 * TableViewerWidgetRow names Row. A row widget with two labels of Row, of which one is shown, gives each the TakesRename
	 * which is true for the shown one, as one text box takes the rename. Label reads TakesRename when the rename starts and at
	 * each NotifyInlineRenameChanged
	 */
	TSharedRef<SWidget> MakeInlineRenameLabel(UE::Editor::DataStorage::ICoreProvider* Storage, UE::Editor::DataStorage::RowHandle TableViewerWidgetRow,
		UE::Editor::DataStorage::RowHandle Row, const TSharedRef<SWidget>& Label, TAttribute<bool> TakesRename = true);

	/**
	 * Makes each label of MakeInlineRenameLabel read FContentBrowserInlineRenameColumn and its TakesRename again. Call this after each
	 * change of that column, and of a value read by a TakesRename
	 */
	void NotifyInlineRenameChanged();
}

/** The row of an item which the user names before it is created, with FTypedElementLabelColumn */
USTRUCT(meta = (DisplayName = "Content Browser New Item"))
struct FContentBrowserNewItemColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	TSharedPtr<TedsContentBrowser::Private::FNewItem> Item;
};

/** Column added to the widget row of a table viewer while the user renames an item in one of its rows */
USTRUCT(meta = (DisplayName = "Content Browser Inline Rename"))
struct FContentBrowserInlineRenameColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	/** The row of the table viewer with the inline rename of Item in place of its label: an item row or a favorite row */
	UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::InvalidRowHandle;

	/** The row of the item renamed by the inline rename. Equals Row, or the item row of the favorite when Row is a favorite row */
	UE::Editor::DataStorage::RowHandle ItemRow = UE::Editor::DataStorage::InvalidRowHandle;

	TSharedPtr<TedsContentBrowser::Private::FNewItem> Item;
};

UCLASS()
class UContentBrowserNewItemFactory : public UEditorDataStorageFactory
{
	GENERATED_BODY()

public:
	~UContentBrowserNewItemFactory() override = default;

	/** The table of the new item rows */
	static const FName TableName;

	virtual void RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage) override;

	virtual void RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
		UE::Editor::DataStorage::IUiProvider& DataStorageUi) const override;
};

/** The name of a new item, a text box */
USTRUCT()
struct FContentBrowserNewItemLabelWidgetConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FContentBrowserNewItemLabelWidgetConstructor();
	virtual ~FContentBrowserNewItemLabelWidgetConstructor() override = default;

	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;
};

/** The thumbnail of a new item, its icon */
USTRUCT()
struct FContentBrowserNewItemThumbnailWidgetConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FContentBrowserNewItemThumbnailWidgetConstructor();
	virtual ~FContentBrowserNewItemThumbnailWidgetConstructor() override = default;

	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;
};

/** The small icon of a new item, as the List view shows it at its smallest size */
USTRUCT()
struct FContentBrowserNewItemFileIconWidgetConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FContentBrowserNewItemFileIconWidgetConstructor();
	virtual ~FContentBrowserNewItemFileIconWidgetConstructor() override = default;

	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;
};
