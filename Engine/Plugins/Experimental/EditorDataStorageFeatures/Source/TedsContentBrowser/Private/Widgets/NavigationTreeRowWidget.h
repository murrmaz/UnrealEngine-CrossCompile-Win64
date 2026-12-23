// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CollectionManagerTypes.h"
#include "DataStorage/CommonTypes.h"
#include "DataStorage/Handles.h"
#include "Delegates/Delegate.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Internationalization/Text.h"
#include "Misc/Attribute.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Types/SlateEnums.h"
#include "UObject/ObjectMacros.h"

#include "NavigationTreeRowWidget.generated.h"

class ICollectionContainer;
class SWidget;
struct FSlateBrush;

namespace TedsContentBrowser::Private::Collections
{
	struct FNewCollection;
}

UCLASS()
class UNavigationTreeRowWidgetFactory : public UEditorDataStorageFactory
{
	GENERATED_BODY()

public:
	~UNavigationTreeRowWidgetFactory() override = default;

	/** Returns the widget purpose of the rows in the navigation tree of SNavigableContentView */
	static UE::Editor::DataStorage::IUiProvider::FPurposeID GetWidgetPurpose();

	/** The table of the heading rows of the navigation tree, with FSourcesTreeSectionColumn */
	static const FName SectionTableName;

	/** The table of the collection rows of the navigation tree, with FSourcesTreeCollectionColumn */
	static const FName CollectionTableName;

	virtual void RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage) override;

	virtual void RegisterWidgetPurposes(UE::Editor::DataStorage::IUiProvider& DataStorageUi) const override;

	virtual void RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
		UE::Editor::DataStorage::IUiProvider& DataStorageUi) const override;
};

/** Column added to the widget row of the navigation tree of SNavigableContentView */
USTRUCT(meta = (DisplayName = "Navigation Tree Folder Open"))
struct FNavigationTreeFolderOpenColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	/** Returns true for a row which the tree shows expanded, and for a current folder of the view. In a shared pointer so TEDS can move the column */
	TSharedPtr<const TFunction<bool(UE::Editor::DataStorage::RowHandle)>> IsFolderOpen;

	/** Returns true for a navigable row, which a favorite shows as a folder */
	TSharedPtr<const TFunction<bool(UE::Editor::DataStorage::RowHandle)>> IsNavigable;
};

/** Column added to the widget row of the navigation tree while a drag of collections is over the tree */
USTRUCT(meta = (DisplayName = "Navigation Tree Drop Target"))
struct FNavigationTreeDropTargetColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	/**
	 * The row changed by a drop at the place of the drag: the new parent collection, or the heading whose top level gets the collections.
	 * No row while the drag cannot drop there
	 */
	UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::InvalidRowHandle;
};

/** A heading row of the navigation tree, such as Favorites, above the rows of its section */
USTRUCT(meta = (DisplayName = "Sources Tree Section"))
struct FSourcesTreeSectionColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	/** Returns the heading, with the number of matches while the tree is searched. In a shared pointer so TEDS can move the column */
	TSharedPtr<const TFunction<FText()>> GetTitle;

	/** The icon before the heading */
	FName LeadingIconName;

	/** The icon after the heading, such as the lock of the read-only rows */
	FName IconName;

	/** The place of the row in the tree */
	int32 Order = 0;

	/** Returns the menu of the add button at the end of the heading, or null for a heading with no add button */
	TSharedPtr<const TFunction<TSharedRef<SWidget>()>> MakeAddMenu;

	/** The tooltip of the add button */
	FText AddButtonToolTip;
};

DECLARE_DELEGATE_RetVal(bool, FOnCollectionRenameRequested);
DECLARE_DELEGATE_TwoParams(FOnCollectionNameCommitted, const FText& /*Name*/, ETextCommit::Type /*CommitType*/);

/** A collection row of the navigation tree, or the heading row of a collection container while the tree shows several containers */
USTRUCT(meta = (DisplayName = "Sources Tree Collection"))
struct FSourcesTreeCollectionColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	TSharedPtr<ICollectionContainer> Container;

	/** The name of the collection, or none for the heading row of the container */
	FName Name;

	ECollectionShareType::Type ShareType = ECollectionShareType::CST_All;

	/** The row of the parent collection or of the heading of the container, or no row for a collection right below the Collections heading */
	UE::Editor::DataStorage::RowHandle ParentRow = UE::Editor::DataStorage::InvalidRowHandle;

	/** The place of the row in the order of the collection rows of its tree */
	int32 Order = 0;

	/**
	 * Starts the rename of the collection in its row, bound by the row widget, and returns false when the rename does not start. A shared
	 * pointer, so the binding stays when TEDS moves the column
	 */
	TSharedPtr<FOnCollectionRenameRequested> OnRenameRequested;

	/** Commits the name typed in the row, bound by the tree. A shared pointer, so the binding stays when TEDS moves the column */
	TSharedPtr<FOnCollectionNameCommitted> OnNameCommitted;

	/** The collection which the commit of the name creates, for the row of a collection not created yet, as in SCollectionView */
	TSharedPtr<const TedsContentBrowser::Private::Collections::FNewCollection> NewCollection;

	/** The warning of the revision control status of the collection, empty while the collection is up to date */
	FText StatusWarning;

	/** The color of the icon of the collection */
	FLinearColor Color = FLinearColor::White;
};

namespace TedsContentBrowser::Private
{
	/** The height of a heading row, taller than a folder row to separate the sections. The tree centers its arrow in it */
	inline constexpr float SourcesSectionHeadingHeight = 28.f;

	/**
	 * The icon, the title, the trailing icon and the add button of a heading, for its row and for its copy pinned above or below the
	 * tree
	 */
	TSharedRef<SWidget> MakeSourcesSectionHeading(const FSourcesTreeSectionColumn& Section);

	/**
	 * Returns the border of the given row in the navigation tree of the given widget row: the Onto drop indicator of the row style of
	 * STedsTableViewerRow while the row is the row of FNavigationTreeDropTargetColumn, else no border
	 */
	TAttribute<const FSlateBrush*> MakeDropTargetBorder(UE::Editor::DataStorage::ICoreProvider* DataStorage, UE::Editor::DataStorage::RowHandle TreeWidgetRow,
		UE::Editor::DataStorage::RowHandle Row);

	/**
	 * Returns the collection of a row of the navigation tree. Unset for the heading of a container, a collection not created yet, another
	 * row or a removed row
	 */
	TOptional<FCollectionRef> FindSourcesTreeCollection(const UE::Editor::DataStorage::ICoreProvider& DataStorage, UE::Editor::DataStorage::RowHandle Row);
}

/** The tooltip of a collection row of the navigation tree, in the look of the tooltips of the items of the Content Browser */
USTRUCT()
struct FSourcesTreeCollectionToolTipConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FSourcesTreeCollectionToolTipConstructor();

	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;
};

/**
 * A folder icon and the label of the row. The icon shows open while FNavigationTreeFolderOpenColumn::IsFolderOpen returns true. A
 * heading row shows its heading, a favorite row the icon and the label of its item, and a collection row its collection
 */
USTRUCT()
struct FNavigationTreeRowWidgetConstructor : public FSimpleWidgetConstructor
{
	GENERATED_BODY()

public:
	FNavigationTreeRowWidgetConstructor();

	virtual TSharedPtr<SWidget> CreateWidget(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::IUiProvider* DataStorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments) override;
};
