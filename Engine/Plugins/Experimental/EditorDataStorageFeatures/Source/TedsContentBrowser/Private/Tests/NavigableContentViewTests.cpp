// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Build.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Algo/Compare.h"
#include "CollectionManagerModule.h"
#include "Containers/Array.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Features.h"
#include "DataStorage/MapKey.h"
#include "DragAndDrop/TedsDragDropOp.h"
#include "Elements/Columns/TypedElementFolderColumns.h"
#include "Elements/Columns/TypedElementLabelColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/MultiBox/MultiBox.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "Math/RandomStream.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "ITedsTableViewer.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Input/HittestGrid.h"
#include "Misc/ScopeExit.h"
#include "Styling/AppStyle.h"
#include "TedsQueryStackExecutor.h"
#include "TedsQueryStackInterfaces.h"
#include "TedsRowArrayNode.h"
#include "TedsRowSortNode.h"
#include "ToolMenu.h"
#include "ToolMenus.h"
#include "Algo/AllOf.h"
#include "Columns/SlateDelegateColumns.h"
#include "NavigableContentViewTestWidgets.h"
#include "IContentBrowserSingleton.h"
#include "Palettes/ContentSourcePalettes.h"
#include "Palettes/PalettePlaceMenu.h"
#include "QueryStack/AllLevelQueryResultsNode.h"
#include "QueryStack/RowSearchNode.h"
#include "Settings/ContentBrowserSettings.h"
#include "Widgets/ContentBrowserItemWidgetFactory.h"
#include "Widgets/ContentBrowserNewItem.h"
#include "Widgets/ContentSourceCollections.h"
#include "Widgets/ContentSourceItemEdits.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/NavigationTreeRowWidget.h"
#include "Widgets/ContentSourceFavorites.h"
#include "Widgets/SRowToolTip.h"
#include "Widgets/ContentSourceSearch.h"
#include "Widgets/NavigableContentViewSettings.h"
#include "Widgets/SContentSourceDetailsPanel.h"
#include "Widgets/SContentSourceFilterPopover.h"
#include "Widgets/SContentSourceNavigationTree.h"
#include "Widgets/SContentSourcePillBar.h"
#include "Widgets/SContentSourceSearchBox.h"
#include "Widgets/SContentSourceFiltersPanel.h"
#include "Widgets/SContentSourceSearchPanel.h"
#include "Widgets/SNavigableContentView.h"
#include "Widgets/STedsHierarchyViewer.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/SHeaderRow.h"

namespace TedsContentBrowser::Tests
{
	using namespace UE::Editor::DataStorage;

	/** The kinds of item edit of IContentSource, for FFixtureContentSource::MakeEdit */
	enum class EFixtureEditKind : uint8
	{
		Rename,
		Duplicate,
		Delete,
		Move,
		Copy,
	};

	/** The inputs of one Can function or edit function of IContentSource, for FFixtureContentSource::MakeEdit */
	struct FFixtureEdit
	{
		EFixtureEditKind Kind = EFixtureEditKind::Rename;

		TConstArrayView<RowHandle> Rows;

		/** The names of the edit, in the order of Rows. Empty for CanRenameItem and CanDuplicateItem with no name */
		TConstArrayView<FString> NewNames;

		RowHandle TargetLocation = InvalidRowHandle;
	};

	/**
	 * A content source for the rows of FContentViewFixture, which records the double-clicks and fills the context menu, with the query
	 * keys "food", which matches the label, "kind", which matches the folders by a condition and the items by a test, and "path",
	 * which matches the rows named as the last folder of the path. A collection holds an item by an object path made from its row, as a
	 * content source of assets holds the object path of its asset
	 */
	class FFixtureContentSource final : public UE::Editor::ContentBrowser::IContentSource
	{
	public:
		explicit FFixtureContentSource(const ICoreProvider& InStorage)
			: Storage(InStorage)
		{
		}

		virtual ~FFixtureContentSource() override
		{
			UToolMenus* ToolMenus = UToolMenus::TryGet();
			if (!AddNewMenuName.IsNone() && ToolMenus)
			{
				ToolMenus->RemoveMenu(AddNewMenuName);
			}
		}

		virtual FName GetName() override
		{
			return TEXT("TedsContentBrowser.Tests");
		}

		virtual FText GetDisplayName() override
		{
			return FText::GetEmpty();
		}

		virtual FSlateIcon GetIcon() override
		{
			return FSlateIcon();
		}

		virtual void GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams& OutInitParams) override
		{
			if (MakeInitParams)
			{
				OutInitParams = MakeInitParams();
			}
		}

		// The folders of the package path FolderMount are the folders of the root
		virtual FString GetFolderPathKey(FStringView PackagePath) const override
		{
			return PackagePath.StartsWith(FolderMount) ? TEXT("/") + FString(PackagePath.RightChop(FolderMount.Len())) + TEXT("/") : FString();
		}

		static constexpr FStringView FolderMount = TEXTVIEW("/TedsContentBrowserTests/");

		virtual TArray<FString> GetQuerySuggestions(FStringView Key) const override
		{
			if (Key.IsEmpty())
			{
				// "type" has the name of the Type column, and "<size>" starts with an operator of the search, as the access key of Verse
				return { TEXT("food"), TEXT("kind"), TEXT("type"), TEXT("<size>") };
			}
			if (Key.Equals(TEXT("food")))
			{
				return { TEXT("Apple"), TEXT("Beet"), TEXT("Corn") };
			}
			// The values out of alphabetical order, which the search sorts
			if (Key.Equals(TEXT("kind")))
			{
				return { TEXT("item"), TEXT("folder") };
			}
			if (Key.Equals(TEXT("type")))
			{
				return { TEXT("item") };
			}
			return {};
		}

		virtual TOptional<UE::Editor::ContentBrowser::FSearchFilter> MakeSearchFilter(FStringView Key, FStringView Value) const override
		{
			if (Key.Equals(TEXT("food"), ESearchCase::IgnoreCase))
			{
				return UE::Editor::ContentBrowser::FSearchFilter{
					.PassesFilter = [&Storage = Storage, Label = FString(Value)](RowHandle Row)
					{
						return FContentBrowserItemLabelWidgetConstructor::ReadLabel(Storage, Row).Equals(Label, ESearchCase::IgnoreCase);
					},
					// Reads the label only, so the badges of this key test the rows on worker threads
					.bCanTestOnAnyThread = true,
					.Color = Value.Equals(TEXT("Apple"), ESearchCase::IgnoreCase) ? TOptional<FLinearColor>(FLinearColor::Green) : NullOpt };
			}
			if (Key.Equals(TEXT("path"), ESearchCase::IgnoreCase) && Value.StartsWith(TEXT('/')))
			{
				int32 SlashIndex = INDEX_NONE;
				Value.FindLastChar(TEXT('/'), SlashIndex);
				return UE::Editor::ContentBrowser::FSearchFilter{
					.PassesFilter = [&Storage = Storage, Name = FString(Value.RightChop(SlashIndex + 1))](RowHandle Row)
					{
						return FContentBrowserItemLabelWidgetConstructor::ReadLabel(Storage, Row).Equals(Name, ESearchCase::IgnoreCase);
					} };
			}
			if (Key.Equals(TEXT("kind"), ESearchCase::IgnoreCase) && Value.Equals(TEXT("folder"), ESearchCase::IgnoreCase))
			{
				return UE::Editor::ContentBrowser::FSearchFilter{ .Conditions = Queries::FConditions(Queries::TColumn<FFolderTag>()) };
			}
			if ((Key.Equals(TEXT("kind"), ESearchCase::IgnoreCase) || Key.Equals(TEXT("type"), ESearchCase::IgnoreCase)) && Value.Equals(TEXT("item"), ESearchCase::IgnoreCase))
			{
				return UE::Editor::ContentBrowser::FSearchFilter{ .PassesFilter = [&Storage = Storage](RowHandle Row)
				{
					return !Storage.HasColumns<FFolderTag>(Row);
				} };
			}
			return {};
		}

		virtual TArray<RowHandle> GetRowsInCollection(const FCollectionRef& Collection) const override
		{
			TArray<FSoftObjectPath> ObjectPaths;
			Collection.Container->GetAssetsInCollection(Collection.Name, Collection.Type, ObjectPaths);
			TArray<RowHandle> Rows;
			for (const FSoftObjectPath& ObjectPath : ObjectPaths)
			{
				// A path of another test names no row of this test
				const FString AssetName = ObjectPath.GetAssetName();
				uint64 RowNumber = 0;
				if (!FStringView(ObjectPath.GetLongPackageName()).StartsWith(FolderMount) || !FStringView(AssetName).StartsWith(RowAssetPrefix)
					|| !LexTryParseString(RowNumber, *AssetName.RightChop(RowAssetPrefix.Len())))
				{
					continue;
				}
				const RowHandle Row{ RowNumber };
				if (Storage.IsRowAvailable(Row))
				{
					Rows.Add(Row);
				}
			}
			return Rows;
		}

		virtual bool AddRowsToCollection(const FCollectionRef& Collection, TConstArrayView<RowHandle> Rows, int32* OutNumAdded = nullptr, FText* OutError = nullptr) const override
		{
			return Collection.Container->AddToCollection(Collection.Name, Collection.Type, MakeObjectPaths(Rows), OutNumAdded, OutError);
		}

		virtual bool RemoveRowsFromCollection(const FCollectionRef& Collection, TConstArrayView<RowHandle> Rows, int32* OutNumRemoved = nullptr, FText* OutError = nullptr) const override
		{
			return Collection.Container->RemoveFromCollection(Collection.Name, Collection.Type, MakeObjectPaths(Rows), OutNumRemoved, OutError);
		}

		// An old search of the Content Browser, which a dynamic collection shows as "food:Apple"
		virtual TOptional<FString> GetSearchTextOfCollection(const FCollectionRef& Collection) const override
		{
			FString SavedText;
			Collection.Container->GetDynamicQueryText(Collection.Name, Collection.Type, SavedText);
			return SavedText.Equals(TEXT("Class=RedFruit")) ? TOptional<FString>(TEXT("food:Apple")) : TOptional<FString>();
		}

		virtual bool OnItemDoubleClicked(RowHandle Row) override
		{
			DoubleClickedRows.Add(Row);
			return true;
		}

		virtual bool FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<RowHandle> SelectedRows) override
		{
			MenuRows = TArray<RowHandle>(SelectedRows);
			MenuCommands = MenuBuilder.GetTopCommandList();
			if (!bFillsContextMenu)
			{
				return false;
			}
			MenuBuilder.AddMenuEntry(FText::FromString(TEXT("Open")), FText::GetEmpty(), FSlateIcon(), FUIAction());
			return true;
		}

		// A menu of its own, registered on first use, which records its context in AddNewMenu
		virtual FName GetAddNewMenuName() const override
		{
			if (AddNewMenuName.IsNone())
			{
				static int32 NextMenuId = 0;
				AddNewMenuName = FName(*FString::Printf(TEXT("TedsContentBrowser.Tests.AddNewMenu%d"), NextMenuId++));
				UToolMenu* Menu = UToolMenus::Get()->RegisterMenu(AddNewMenuName);
				Menu->AddDynamicSection("New", FNewToolMenuDelegate::CreateLambda([State = AddNewMenu](UToolMenu* InMenu)
				{
					const UContentSourceAddNewMenuContext* Context = InMenu->FindContext<UContentSourceAddNewMenuContext>();
					State->Folders = Context ? Context->CurrentFolders : TArray<RowHandle>();
					State->BeginNewItem = Context ? Context->BeginNewItem : nullptr;
					++State->NumMenus;
					if (State->bAddsEntry)
					{
						InMenu->AddSection("New").AddMenuEntry("New", FText::FromString(TEXT("New")), FText::GetEmpty(), FSlateIcon(), FUIAction());
					}
				}));
			}
			return AddNewMenuName;
		}

		// What the Add menu records, shared with the menu
		struct FAddNewMenuState
		{
			// The current folders of the last Add menu
			TArray<RowHandle> Folders;

			// The BeginNewItem of the context of the last Add menu
			TFunction<void(UE::Editor::ContentBrowser::FNewItemRequest Request)> BeginNewItem;

			// The number of Add menus generated
			int32 NumMenus = 0;

			// True if the Add menu adds an entry
			bool bAddsEntry = false;
		};
		const TSharedRef<FAddNewMenuState> AddNewMenu = MakeShared<FAddNewMenuState>();

		// The rows of each double-click
		TArray<RowHandle> DoubleClickedRows;

		// The selected rows of the last context menu
		TArray<RowHandle> MenuRows;

		// The commands of the last context menu
		TSharedPtr<const FUICommandList> MenuCommands;

		virtual bool CanRenameItem(RowHandle InRow, const FString* InNewName, FText* OutError = nullptr) const override
		{
			return !!MakeFixtureEdit({ .Kind = EFixtureEditKind::Rename, .Rows = MakeArrayView(&InRow, 1), .NewNames = InNewName ? MakeArrayView(InNewName, 1) : TConstArrayView<FString>() }, OutError);
		}

		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> RenameItem(RowHandle InRow, const FString& InNewName) const override
		{
			return RunFixtureEdit({ .Kind = EFixtureEditKind::Rename, .Rows = MakeArrayView(&InRow, 1), .NewNames = MakeArrayView(&InNewName, 1) });
		}

		virtual bool CanDuplicateItem(RowHandle InRow, const FString* InNewName, FText* OutError = nullptr) const override
		{
			return !!MakeFixtureEdit({ .Kind = EFixtureEditKind::Duplicate, .Rows = MakeArrayView(&InRow, 1), .NewNames = InNewName ? MakeArrayView(InNewName, 1) : TConstArrayView<FString>() }, OutError);
		}

		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkDuplicateItems(TConstArrayView<RowHandle> InRows, TConstArrayView<FString> InNewNames) const override
		{
			return RunFixtureEdit({ .Kind = EFixtureEditKind::Duplicate, .Rows = InRows, .NewNames = InNewNames });
		}

		virtual bool CanDeleteItem(RowHandle InRow, FText* OutError = nullptr) const override
		{
			return !!MakeFixtureEdit({ .Kind = EFixtureEditKind::Delete, .Rows = MakeArrayView(&InRow, 1) }, OutError);
		}

		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkDeleteItems(TConstArrayView<RowHandle> InRows) const override
		{
			return RunFixtureEdit({ .Kind = EFixtureEditKind::Delete, .Rows = InRows });
		}

		virtual bool CanMoveItem(RowHandle InRow, RowHandle InTargetLocation, FText* OutError = nullptr) const override
		{
			return !!MakeFixtureEdit({ .Kind = EFixtureEditKind::Move, .Rows = MakeArrayView(&InRow, 1), .TargetLocation = InTargetLocation }, OutError);
		}

		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkMoveItems(TConstArrayView<RowHandle> InRows, RowHandle InTargetLocation) const override
		{
			return RunFixtureEdit({ .Kind = EFixtureEditKind::Move, .Rows = InRows, .TargetLocation = InTargetLocation });
		}

		virtual bool CanCopyItem(RowHandle InRow, RowHandle InTargetLocation, FText* OutError = nullptr) const override
		{
			return !!MakeFixtureEdit({ .Kind = EFixtureEditKind::Copy, .Rows = MakeArrayView(&InRow, 1), .TargetLocation = InTargetLocation }, OutError);
		}

		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkCopyItems(TConstArrayView<RowHandle> InRows, RowHandle InTargetLocation) const override
		{
			return RunFixtureEdit({ .Kind = EFixtureEditKind::Copy, .Rows = InRows, .TargetLocation = InTargetLocation });
		}

		// True if FillItemContextMenu adds an entry
		bool bFillsContextMenu = false;

		// The edit for each Can function and edit function, which runs the edit. An empty edit refuses, and unset refuses each edit with no reason
		TFunction<TFunction<void()>(const FFixtureEdit& Edit, FText* OutReason)> MakeEdit;

		// The result of each edit, for a test which sets its status. Unset ends an accepted edit Done with no row, and a refused edit Failed
		TSharedPtr<UE::Editor::ContentBrowser::FItemEditResult> NextResult;

		// The parameters of GetAssetViewInitParams, which a view made from a factory of the bar reads. Unset gives none
		TFunction<UE::Editor::ContentBrowser::FTableViewerInitParams()> MakeInitParams;

	private:
		mutable FName AddNewMenuName;

		TFunction<void()> MakeFixtureEdit(const FFixtureEdit& Edit, FText* OutReason = nullptr) const
		{
			return MakeEdit ? MakeEdit(Edit, OutReason) : TFunction<void()>();
		}

		TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> RunFixtureEdit(const FFixtureEdit& Edit) const
		{
			const TFunction<void()> Run = MakeFixtureEdit(Edit);
			if (Run)
			{
				Run();
			}
			if (NextResult)
			{
				return NextResult.ToSharedRef();
			}
			const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> Result = MakeShared<UE::Editor::ContentBrowser::FItemEditResult>();
			if (Run)
			{
				Result->SetDone({});
			}
			else
			{
				Result->SetFailed(FText());
			}
			return Result;
		}

		// The rows of a test live as long as its collections, so an object path names its row, such as "/TedsContentBrowserTests/Row42.Row42"
		static TArray<FSoftObjectPath> MakeObjectPaths(TConstArrayView<RowHandle> Rows)
		{
			TArray<FSoftObjectPath> ObjectPaths;
			for (const RowHandle Row : Rows)
			{
				const FString AssetName = FString(RowAssetPrefix) + LexToString(Row.AsNumber());
				ObjectPaths.Emplace(FString(FolderMount) + AssetName + TEXT(".") + AssetName);
			}
			return ObjectPaths;
		}

		static constexpr FStringView RowAssetPrefix = TEXTVIEW("Row");

		const ICoreProvider& Storage;
	};

	/**
	 * Rows for one test of SNavigableContentView: a root, mapped as the root location, with folders and items below it. The
	 * folders have FFolderTag, which makes them navigable. The destructor removes the rows and the mapping
	 */
	class FContentViewFixture
	{
	public:
		explicit FContentViewFixture(ICoreProvider& InStorage)
			: Storage(InStorage)
			, RootKey(FGuid::NewGuid().ToString())
		{
			// Tables and relation types cannot be unregistered, so repeated runs reuse the ones from the first run
			Table = Storage.FindTable(TableName);
			if (Table == InvalidTableHandle)
			{
				Table = Storage.RegisterTable({ FTypedElementLabelColumn::StaticStruct() }, TableName);
			}
			Relation = Storage.FindRelationType(TestRelationName);
			if (Relation == InvalidRelationTypeHandle)
			{
				Relation = Storage.RegisterRelationType(FRelationRegistrationParams{
					.Name = TestRelationName,
					.Traits = FTedsRelationTraits{
						// A row has one parent, and a parent has many children
						.Subject = { .bExclusive = false },
						.Object = { .bExclusive = true },
						.HierarchyMode = EHierarchyMode::WalkOnly },
					.bEnableSubjectChangedColumn = true });
			}
			Root = AddRow(TEXT(""), InvalidRowHandle, /*bIsFolder=*/ true);
			Storage.MapRow(RootDomain, FMapKey(RootKey), Root);
		}

		~FContentViewFixture()
		{
			Storage.RemoveRowMapping(RootDomain, FMapKey(RootKey));
			for (const RowHandle Row : Rows)
			{
				if (Storage.IsRowAvailable(Row))
				{
					Storage.RemoveRow(Row);
				}
			}
		}

		RowHandle AddFolder(const TCHAR* Label, RowHandle Parent)
		{
			return AddRow(Label, Parent, /*bIsFolder=*/ true);
		}

		RowHandle AddItem(const TCHAR* Label, RowHandle Parent)
		{
			return AddRow(Label, Parent, /*bIsFolder=*/ false);
		}

		// Removes the mapping of the root, as while the root of a content source is not registered yet
		void UnmapRoot()
		{
			Storage.RemoveRowMapping(RootDomain, FMapKey(RootKey));
		}

		// Maps the root again after UnmapRoot, as when the root of a content source is registered
		void MapRoot()
		{
			Storage.MapRow(RootDomain, FMapKey(RootKey), Root);
		}

		RelationTypeHandle GetRelation() const
		{
			return Relation;
		}

		// Moves Row below Parent. Returns false if the relation cannot be made
		bool MoveRow(RowHandle Row, RowHandle Parent)
		{
			Storage.DestroyRelation(Relation, Row, Storage.GetRelationObject(Relation, Row));
			return Storage.CreateRelation(Relation, Row, Parent) != InvalidRowHandle;
		}

		FText GetLabel(RowHandle Row) const
		{
			const FTypedElementLabelColumn* LabelColumn = Storage.GetColumn<FTypedElementLabelColumn>(Row);
			return LabelColumn ? FText::FromString(LabelColumn->Label) : FText::GetEmpty();
		}

		// Returns the hierarchy of the rows of the fixture, as a content source with a hierarchy gives it
		UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams MakeHierarchy() const
		{
			Queries::FConditions NavigableConditions = Queries::TColumn<FFolderTag>();
			NavigableConditions.Compile(Queries::FEditorStorageQueryConditionCompileContext(&Storage));
			UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams Hierarchy;
			Hierarchy.NavigationHierarchy = Relation;
			Hierarchy.NavigableConditions = MoveTemp(NavigableConditions);
			Hierarchy.RootLocationDomain = RootDomain;
			Hierarchy.RootLocationKey = FMapKey(RootKey);
			Hierarchy.TreeTitle = TreeTitle;
			Hierarchy.ReadOnlyTreeTitle = ReadOnlyTreeTitle;
			Hierarchy.FindExtraItems = FindExtraItems;
			return Hierarchy;
		}

		// Returns the query of the views of MakeView with a navigation tree and of MakeInitParams
		FQueryDescription MakeQueryDescription() const
		{
			Queries::FConditions Conditions = Queries::TColumn<FTypedElementLabelColumn>();
			if (bQueryNeedsTestTag)
			{
				Conditions = Conditions && Queries::TColumn<FNavigableContentViewTestTag>();
			}
			return Queries::Select().Where(Conditions).Compile();
		}

		// Returns the parameters of the views of MakeView, as GetAssetViewInitParams of a content source gives them
		UE::Editor::ContentBrowser::FTableViewerInitParams MakeInitParams() const
		{
			UE::Editor::ContentBrowser::FTableViewerInitParams Params;
			Params.QueryDescription = MakeQueryDescription();
			Params.ColumnParams = Columns;
			Params.NameColumn = NameColumn;
			Params.CellWidgetPurpose = GetTestCellPurpose();
			Params.Hierarchy = MakeHierarchy();
			// A copy, as the factory of a content source of the bar can outlive the fixture
			if (!ExcludedRows.IsEmpty())
			{
				Params.ExcludedItems = [ExcludedRows = ExcludedRows](RowHandle Row)
				{
					return ExcludedRows.Contains(Row);
				};
			}
			return Params;
		}

		// Returns a view of the rows of the fixture with a navigation tree, as a content source with a hierarchy builds it
		TSharedRef<SNavigableContentView> MakeView(
			EAssetViewType::Type InitialViewType = EAssetViewType::Tile,
			FName SettingsName = NAME_None,
			TSharedPtr<UE::Editor::ContentBrowser::IContentSource> ContentSource = nullptr) const
		{
			const UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams Hierarchy = MakeHierarchy();

			TFunction<bool(RowHandle)> ExcludedItems;
			if (!HiddenLabels.IsEmpty() || !ExcludedRows.IsEmpty())
			{
				ExcludedItems = [this](RowHandle Row)
				{
					++NumExcludedItemsTests;
					return HiddenLabels.Contains(GetLabel(Row).ToString()) || ExcludedRows.Contains(Row);
				};
			}
			// Without a navigation tree, the query alone limits the rows to those of the fixture
			return SNew(SNavigableContentView)
				.Storage(&Storage)
				.InitialViewType(InitialViewType)
				.ShowViewSettings(true)
				.SettingsName(SettingsName)
				.Columns(Columns)
				.NameColumn(NameColumn)
				.CellWidgetPurpose(GetTestCellPurpose())
				.QueryDescription(bHasNavigationTree
					? MakeQueryDescription()
					: Queries::Select().Where(Queries::TColumn<FNavigableContentViewTestTag>()).Compile())
				.ExcludedItems(MoveTemp(ExcludedItems))
				.Hierarchy(bHasNavigationTree ? TOptional<UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams>(Hierarchy) : NullOpt)
				.ContentSource(ContentSource.IsValid() ? ContentSource.ToSharedRef() : StaticCastSharedRef<UE::Editor::ContentBrowser::IContentSource>(MakeShared<FFixtureContentSource>(Storage)));
		}

		// The columns of the views of MakeView, as those of the Verse content source, unless a test sets them
		TArray<UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams> Columns = {
			{ .Type = FNavigableContentViewTestNameColumnDummyTag::StaticStruct(), .bCanBeHidden = false },
			{ FNavigableContentViewTestTypeColumnDummyTag::StaticStruct() },
			{ .Type = FNavigableContentViewTestPathColumnDummyTag::StaticStruct(), .bHiddenInListView = true } };

		// The NameColumn of the views of MakeView. Unset uses the first column of Columns
		TWeakObjectPtr<const UScriptStruct> NameColumn;

		// The labels of the rows which the views of MakeView never show
		TSet<FString> HiddenLabels;

		// The rows which the views of MakeView and the content sources of MakeInitParams never show
		TSet<RowHandle> ExcludedRows;

		// True if the query of MakeQueryDescription also needs FNavigableContentViewTestTag, so a row without it leaves the query
		bool bQueryNeedsTestTag = false;

		// The number of rows which the ExcludedItems of the views of MakeView tested
		mutable int32 NumExcludedItemsTests = 0;

		// The FindExtraItems of the hierarchy of the views of MakeView
		TFunction<TArray<RowHandle>(RowHandle Location)> FindExtraItems;

		// True if the views of MakeView have a navigation tree, as the Verse content source, and false for a flat view, as Fab
		bool bHasNavigationTree = true;

		// The headings of the navigation tree of the views of MakeView. Empty uses the default titles
		FText TreeTitle;
		FText ReadOnlyTreeTitle;

		ICoreProvider& Storage;
		RowHandle Root = InvalidRowHandle;

	private:
		RowHandle AddRow(const TCHAR* Label, RowHandle Parent, bool bIsFolder)
		{
			const RowHandle Row = Storage.AddRow(Table);
			Storage.ChangeColumns(Row).AddData(FTypedElementLabelColumn{ .Label = Label }).AddZeroed<FNavigableContentViewTestTag>().Commit();
			if (bIsFolder)
			{
				Storage.ChangeColumns(Row).AddZeroed<FFolderTag>().Commit();
			}
			if (Parent != InvalidRowHandle)
			{
				Storage.CreateRelation(Relation, Row, Parent);
			}
			Rows.Add(Row);
			return Row;
		}

		inline static const FName TableName = TEXT("Editor_TedsContentBrowserTestTable");
		inline static const FName RootDomain = TEXT("TedsContentBrowser.Tests");

		TableHandle Table = InvalidTableHandle;
		RelationTypeHandle Relation = InvalidRelationTypeHandle;
		FString RootKey;
		TArray<RowHandle> Rows;
	};

	/**
	 * The collections of the tests, in a folder for each share type below RootFolder. FAutomationTestFramework::ResetTests deletes the
	 * folder of a run which stopped early, at the start of the next test session
	 */
	class FTestCollectionSource final : public ICollectionSource
	{
	public:
		FTestCollectionSource()
			: RootFolder(FPaths::Combine(FPaths::AutomationTransientDir(), TEXT("NavigableContentViewCollections"), FGuid::NewGuid().ToString()))
		{
			for (int32 ShareType = 0; ShareType < ECollectionShareType::CST_All; ++ShareType)
			{
				Folders[ShareType] = FPaths::Combine(RootFolder, ECollectionShareType::ToString(static_cast<ECollectionShareType::Type>(ShareType)));
			}
		}

		const FString& GetRootFolder() const
		{
			return RootFolder;
		}

		virtual FName GetName() const override
		{
			return TEXT("NavigableContentViewTests");
		}

		virtual FText GetTitle() const override
		{
			return FText::FromString(TEXT("Test Collections"));
		}

		virtual const FString& GetCollectionFolder(const ECollectionShareType::Type ShareType) const override
		{
			return Folders[FMath::Clamp(static_cast<int32>(ShareType), 0, ECollectionShareType::CST_All - 1)];
		}

		virtual FString GetEditorPerProjectIni() const override
		{
			return GEditorPerProjectIni;
		}

		virtual FString GetSourceControlStatusHintFilename() const override
		{
			return GetRootFolder();
		}

		virtual TArray<FText> GetSourceControlCheckInDescription(FName CollectionName) const override
		{
			return {};
		}

	private:
		FString RootFolder;
		FString Folders[ECollectionShareType::CST_All];
	};

	/** A collection container of FTestCollectionSource, which the destructor removes with its files */
	struct FTestCollectionContainer
	{
		FTestCollectionContainer()
			: Source(MakeShared<FTestCollectionSource>())
		{
			Container = FCollectionManagerModule::GetModule().Get().AddCollectionContainer(Source);
		}

		~FTestCollectionContainer()
		{
			if (Container)
			{
				FCollectionManagerModule::GetModule().Get().RemoveCollectionContainer(Container.ToSharedRef());
			}
			IFileManager::Get().DeleteDirectory(*Source->GetRootFolder(), /*RequireExists=*/ false, /*Tree=*/ true);
		}

		/** Creates a local collection of the given storage mode and name. Returns it, or an invalid collection when the container fails */
		FCollectionRef CreateCollection(FName Name, ECollectionStorageMode::Type StorageMode) const
		{
			const bool bIsCreated = Container && Container->CreateCollection(Name, ECollectionShareType::CST_Local, StorageMode);
			return FCollectionRef(bIsCreated ? Container : nullptr, Name, ECollectionShareType::CST_Local);
		}

		TSharedRef<FTestCollectionSource> Source;
		TSharedPtr<ICollectionContainer> Container;
	};
} // namespace TedsContentBrowser::Tests

/**
 * Checks SNavigableContentView, the view of a content source in the Content Browser, on rows of a test table. Each test
 * builds its rows in a fixture, and the fixture removes them
 */
BEGIN_DEFINE_SPEC(FNavigableContentViewSpec, "VEI.TedsContentBrowser.NavigableContentView",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;
	UE::Editor::DataStorage::IUiProvider* StorageUi = nullptr;
	TUniquePtr<TedsContentBrowser::Tests::FContentViewFixture> Fixture;

	// The settings name of a test which saves view settings. AfterEach removes them
	FName SavedSettingsName;

	// The search of asset paths of the user, which the tests turn on, and AfterEach puts back
	bool bUserIncludesAssetPaths = true;

	// Returns the current folder of the view, the folder of its breadcrumb, or an invalid row while it has none
	static UE::Editor::DataStorage::RowHandle GetCurrentRow(const SNavigableContentView& View)
	{
		const TArray<UE::Editor::DataStorage::RowHandle>& CurrentFolders = View.GetCurrentFolders();
		return CurrentFolders.IsEmpty() ? UE::Editor::DataStorage::InvalidRowHandle : CurrentFolders[0];
	}

	// Returns true once the table viewer of the view selects Row, within the ticks which the view takes to select a row after a
	// navigation
	static bool IsSelectedAfterTicks(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row)
	{
		for (int32 Tick = 0; Tick < 30; ++Tick)
		{
			FTSTicker::GetCoreTicker().Tick(0.f);
			if (View.TableViewer && View.TableViewer->IsSelected(Row))
			{
				return true;
			}
		}
		return false;
	}

	// Returns true once the table viewer of the view selects each of Rows at the same time, within the ticks of IsSelectedAfterTicks
	static bool AreSelectedAfterTicks(const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		for (int32 Tick = 0; Tick < 30; ++Tick)
		{
			FTSTicker::GetCoreTicker().Tick(0.f);
			if (View.TableViewer && Algo::AllOf(Rows, [&View](UE::Editor::DataStorage::RowHandle Row) { return View.TableViewer->IsSelected(Row); }))
			{
				return true;
			}
		}
		return false;
	}

	int32 CountColumns(UE::Editor::DataStorage::RowHandle Row) const
	{
		int32 Count = 0;
		Storage->ListColumns(Row, [&Count](const UScriptStruct&)
		{
			++Count;
			return true;
		});
		return Count;
	}

	// Tests that the saved favorites of ContentSourceName are Expected, with the case, as two path keys which differ only by case
	// name two rows. TestEqual compares FString values without the case
	void TestSavedFavorites(const TCHAR* What, FName ContentSourceName, const TArray<FString>& Expected)
	{
		const TArray<FString> PathKeys = TedsContentBrowser::Private::Favorites::GetPathKeys(ContentSourceName);
		const bool bAreSame = Algo::Compare(PathKeys, Expected, [](const FString& Left, const FString& Right)
		{
			return Left.Equals(Right, ESearchCase::CaseSensitive);
		});
		TestTrue(FString::Printf(TEXT("%s (saved: %s)"), What, *FString::Join(PathKeys, TEXT(", "))), bAreSame);
	}

	// Tests that Actual is Expected, with the case. TestEqual compares FString values without the case
	void TestEqualStringsSensitive(const TCHAR* What, const TArray<FString>& Actual, const TArray<FString>& Expected)
	{
		const bool bAreSame = Algo::Compare(Actual, Expected, [](const FString& Left, const FString& Right)
		{
			return Left.Equals(Right, ESearchCase::CaseSensitive);
		});
		TestTrue(FString::Printf(TEXT("%s (%s)"), What, *FString::Join(Actual, TEXT(", "))), bAreSame);
	}

	// Returns true if a row with an FFavoriteTag references Row with its FTypedElementRowReferenceColumn, as a query of the favorites
	// by the tag finds them
	bool IsTaggedFavorite(UE::Editor::DataStorage::RowHandle Row) const
	{
		using namespace UE::Editor::DataStorage;

		const QueryHandle Query = Storage->RegisterQuery(Queries::Select().ReadOnly<FTypedElementRowReferenceColumn>().Where().All<FFavoriteTag>().Compile());
		bool bIsTagged = false;
		Storage->RunQuery(Query, Queries::CreateDirectQueryCallbackBinding([&bIsTagged, Row](const IDirectQueryContext& Context, const FTypedElementRowReferenceColumn* References)
		{
			for (const FTypedElementRowReferenceColumn& Reference : MakeArrayView(References, Context.GetRowCount()))
			{
				bIsTagged = bIsTagged || Reference.Row == Row;
			}
		}));
		Storage->UnregisterQuery(Query);
		return bIsTagged;
	}

	// Returns the details panel of View, which the default constructor of the details purpose built
	static TSharedPtr<TedsContentBrowser::Private::SContentSourceDetailsPanel> GetDetailsPanel(const SNavigableContentView& View)
	{
		return StaticCastSharedPtr<TedsContentBrowser::Private::SContentSourceDetailsPanel>(View.DetailsPanel.Pin());
	}

	static TSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel> GetFiltersPanel(const SNavigableContentView& View)
	{
		return StaticCastSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel>(View.FiltersPanel.Pin());
	}

	static TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel> GetSearchPanel(const SNavigableContentView& View)
	{
		return StaticCastSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel>(View.SearchPanel.Pin());
	}

	// Shows or hides the details panel of View, as its toolbar toggle and its Settings menu do
	static void ShowDetailsPanel(SNavigableContentView& View, bool bShow = true)
	{
		View.SetShowSetting(View.bShowDetailsPanel, bShow);
	}

	// Shows the Filters panel of View, or the badges, as the Filter Display of its Settings menu does
	static void ShowFiltersPanel(SNavigableContentView& View, bool bShow = true)
	{
		View.SetFiltersVertical(bShow);
	}

	// Returns true if the slot SlotIndex of Splitter is visible, after a prepass of View, which reads the bound visibilities again
	static bool IsSplitterSlotVisible(SNavigableContentView& View, const TSharedPtr<SSplitter>& Splitter, int32 SlotIndex)
	{
		View.SlatePrepass(1.f);
		return Splitter && Splitter->GetChildren()->GetChildAt(SlotIndex)->GetVisibility().IsVisible();
	}

#if UE_SLATE_WITH_DYNAMIC_INVALIDATION
	// The structural audit of Slate.Invalidation.Audit over the widgets of View: the number of widgets which Slate marks as having an
	// invalid parent, or whose parent is not the widget which holds them, which building an invalidation widget list over is Fatal.
	// Adds the classes which don't opt into invalidation to NotSupportingClasses
	int32 CountInvalidParents(const SNavigableContentView& View, TSet<FName>& NotSupportingClasses)
	{
		View.SupportsInvalidationRecursive(SWidget::EInvalidationStrategy::RecomputeSelf);
		int32 Count = 0;
		TArray<TSharedRef<SWidget>> Queue = { ConstCastSharedRef<SWidget>(View.AsShared()) };
		for (int32 Index = 0; Index < Queue.Num(); ++Index)
		{
			const TSharedRef<SWidget> Widget = Queue[Index];
			if (!Widget->SupportsInvalidation())
			{
				NotSupportingClasses.Add(Widget->GetType());
			}
			if (Widget->Debug_GetCachedInvalidationResult() == SWidget::ECachedInvalidationResult::InvalidParent)
			{
				++Count;
			}
			FChildren* Children = Widget->GetAllChildren();
			for (int32 ChildIndex = 0; Children && ChildIndex < Children->Num(); ++ChildIndex)
			{
				const TSharedRef<SWidget> Child = Children->GetChildAt(ChildIndex);
				if (Child == SNullWidget::NullWidget)
				{
					continue;
				}
				if (Child->GetParentWidget() != Widget)
				{
					AddError(FString::Printf(TEXT("%s is held by %s but its parent is %s"), *Child->GetTypeAsString(), *Widget->GetTypeAsString(),
						Child->GetParentWidget() ? *Child->GetParentWidget()->GetTypeAsString() : TEXT("none")));
					++Count;
				}
				Queue.Add(Child);
			}
		}
		return Count;
	}
#endif

	// Ticks View at Size, which sets the place of its details
	static void TickViewAtSize(SNavigableContentView& View, const FVector2f& Size)
	{
		View.Tick(FGeometry::MakeRoot(Size, FSlateLayoutTransform()), 0.0, 0.f);
	}

	// Returns the texts of the visible text blocks inside Widget, after a prepass, which reads the bound visibilities again
	static TArray<FString> GetVisibleTexts(const TSharedPtr<SWidget>& Widget)
	{
		TArray<FString> Texts;
		if (Widget)
		{
			Widget->SlatePrepass(1.f);
		}
		VisitVisibleWidgets(Widget, [&Texts](const TSharedRef<SWidget>& Child)
		{
			if (Child->GetType() == FName("STextBlock"))
			{
				Texts.Add(StaticCastSharedRef<STextBlock>(Child)->GetText().ToString());
			}
		});
		return Texts;
	}

	// Returns the widget which the details panel of View shows, or null
	static TSharedPtr<SWidget> GetShownDetails(const SNavigableContentView& View)
	{
		const TSharedPtr<TedsContentBrowser::Private::SContentSourceDetailsPanel> Panel = GetDetailsPanel(View);
		FChildren* Children = Panel && Panel->DetailsBox ? Panel->DetailsBox->GetChildren() : nullptr;
		return Children && Children->Num() > 0 ? Children->GetChildAt(0).ToSharedPtr() : TSharedPtr<SWidget>();
	}

	// Ticks Widget and each widget inside it, as a window does before it paints, so a list generates the widgets of its rows
	static void TickWidgetTree(const TSharedRef<SWidget>& Widget, const FGeometry& Geometry)
	{
		Widget->Tick(Geometry, 0.0, 0.f);
		FArrangedChildren ArrangedChildren(EVisibility::All);
		Widget->ArrangeChildren(Geometry, ArrangedChildren);
		for (int32 Index = 0; Index < ArrangedChildren.Num(); ++Index)
		{
			TickWidgetTree(ArrangedChildren[Index].Widget, ArrangedChildren[Index].Geometry);
		}
	}

	// Returns the navigation tree of View, which the default constructor of the navigation tree purpose built, with its rows updated
	static TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> GetUpdatedNavigationTree(const SNavigableContentView& View)
	{
		const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree =
			StaticCastSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree>(View.NavigationTreePanel.Pin());
		if (Tree && Tree->NavigationTreeRows)
		{
			UE::Editor::DataStorage::QueryStack::FExplicitUpdateExecutor("NavigableContentViewTestExecutor", Tree->NavigationTreeRows.ToSharedRef()).Update();
		}
		return Tree;
	}

	// Updates the rows of Tree until IsDone returns true, for at most 5 seconds, as the sort runs on worker threads over several updates.
	// Returns the last result of IsDone
	static bool UpdateTreeUntil(const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree>& Tree, TFunctionRef<bool()> IsDone)
	{
		if (!Tree || !Tree->NavigationTreeRows)
		{
			return false;
		}
		UE::Editor::DataStorage::QueryStack::FExplicitUpdateExecutor Executor("NavigableContentViewTestExecutor", Tree->NavigationTreeRows.ToSharedRef());
		const double StartSeconds = FPlatformTime::Seconds();
		while (!IsDone() && FPlatformTime::Seconds() - StartSeconds < 5.0)
		{
			Executor.Update();
		}
		return IsDone();
	}

	// Updates the rows of Tree until it holds each of Rows. Returns true once it holds them
	static bool UpdateTreeUntilItHolds(const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree>& Tree, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		return UpdateTreeUntil(Tree, [&Tree, Rows]()
		{
			for (const UE::Editor::DataStorage::RowHandle Row : Rows)
			{
				if (!Tree->NavigationTreeRows->GetRows().Contains(Row))
				{
					return false;
				}
			}
			return true;
		});
	}

	// Returns the row which the tree shows as the parent of Row, once every row is expanded, or InvalidRowHandle when the tree does not
	// show Row below another row
	static UE::Editor::DataStorage::RowHandle FindDisplayedParent(const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree>& Tree,
		UE::Editor::DataStorage::RowHandle Row)
	{
		// The tree lists its rows when it generates their widgets, on a tick with a size
		Tree->NavigationTree->ExpandAll();
		const TSharedRef<SWidget> TreeWidget = Tree->NavigationTree->AsWidget();
		const FGeometry Geometry = FGeometry::MakeRoot(FVector2f(400.f, 400.f), FSlateLayoutTransform());
		for (int32 Tick = 0; Tick < 4; ++Tick)
		{
			FTSTicker::GetCoreTicker().Tick(0.f);
			TreeWidget->SlatePrepass(1.f);
			TickWidgetTree(TreeWidget, Geometry);
		}
		TArray<UE::Editor::DataStorage::RowHandle> DisplayedRows;
		TArray<int32> Depths;
		Tree->NavigationTree->ForEachDisplayedRow([&DisplayedRows, &Depths](UE::Editor::DataStorage::RowHandle DisplayedRow, int32 Depth)
		{
			DisplayedRows.Add(DisplayedRow);
			Depths.Add(Depth);
		});
		// The parent is the nearest row above Row with a smaller depth
		const int32 RowIndex = DisplayedRows.IndexOfByKey(Row);
		for (int32 Index = RowIndex - 1; RowIndex != INDEX_NONE && Index >= 0; --Index)
		{
			if (Depths[Index] < Depths[RowIndex])
			{
				return DisplayedRows[Index];
			}
		}
		return UE::Editor::DataStorage::InvalidRowHandle;
	}

	// Returns the texts of the STextBlocks inside Widget, with their colors
	static TMap<FString, FSlateColor> FindTextColors(const TSharedRef<SWidget>& Widget)
	{
		TMap<FString, FSlateColor> TextColors;
		TFunction<void(const TSharedRef<SWidget>&)> FindTexts = [&TextColors, &FindTexts](const TSharedRef<SWidget>& Current)
		{
			if (Current->GetType() == FName("STextBlock"))
			{
				const TSharedRef<STextBlock> TextBlock = StaticCastSharedRef<STextBlock>(Current);
				TextColors.Add(TextBlock->GetText().ToString(), TextBlock->GetColorAndOpacity());
			}
			FChildren* Children = Current->GetChildren();
			for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
			{
				FindTexts(Children->GetChildAt(Index));
			}
		};
		FindTexts(Widget);
		return TextColors;
	}

	// Ticks Tree as a window does, so it makes the widgets of its rows and syncs the expansion of its headings with the view
	static void TickNavigationTree(const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree>& Tree)
	{
		const TSharedRef<SWidget> TreeWidget = Tree->AsShared();
		const FGeometry Geometry = FGeometry::MakeRoot(FVector2f(400.f, 400.f), FSlateLayoutTransform());
		for (int32 Tick = 0; Tick < 4; ++Tick)
		{
			FTSTicker::GetCoreTicker().Tick(0.f);
			TreeWidget->SlatePrepass(1.f);
			TickWidgetTree(TreeWidget, Geometry);
		}
	}

	// Updates the query stack of the view until its search and its name sort end, as UpdateNode of TedsRowSortNodeTests.cpp updates a
	// sort until it ends. The search and the sort run on worker threads over several updates
	// Updates the shown rows once, so a search or a sort can still be running
	void UpdateShownRowsOnce(const SNavigableContentView& View)
	{
		if (View.ShownRows)
		{
			UE::Editor::DataStorage::QueryStack::FExplicitUpdateExecutor Executor("NavigableContentViewTestExecutor", View.ShownRows.ToSharedRef());
			Executor.Update();
		}
	}

	void UpdateShownRows(const SNavigableContentView& View)
	{
		if (!View.ShownRows)
		{
			return;
		}
		UE::Editor::DataStorage::QueryStack::FExplicitUpdateExecutor Executor("NavigableContentViewTestExecutor", View.ShownRows.ToSharedRef());
		const double StartSeconds = FPlatformTime::Seconds();
		do
		{
			Executor.Update();
		}
		while (View.IsSearchingOrSorting() && FPlatformTime::Seconds() - StartSeconds < 5.0);
		if (View.IsSearchingOrSorting())
		{
			AddError(TEXT("The search or the sort of the view did not end within 5 seconds, so the shown rows are partial"));
		}
	}

	// Returns the rows which the table viewer of the view shows, in their order, as of the last UpdateShownRows
	TArray<UE::Editor::DataStorage::RowHandle> GetShownRows(const SNavigableContentView& View) const
	{
		using namespace UE::Editor::DataStorage;
		TArray<RowHandle> ShownRows;
		if (View.ShownRows)
		{
			for (const RowHandle Row : View.ShownRows->GetRows())
			{
				ShownRows.Add(Row);
			}
		}
		return ShownRows;
	}

	// Returns a new settings name for a test which saves view settings, and keeps it in SavedSettingsName for AfterEach. Each run
	// has its own name, so the settings of a run which stopped before AfterEach do not reach the next run
	FName MakeSavedSettingsName()
	{
		SavedSettingsName = FName(*FString::Printf(TEXT("NavigableContentViewTest%s"), *FGuid::NewGuid().ToString()));
		return SavedSettingsName;
	}

	// Returns an array of the settings which a view saved under SettingsName, or an empty array
	TArray<FString> GetSavedArray(FName SettingsName, TArray<FString> FNavigableContentViewSavedSettings::* Setting) const
	{
		const FNavigableContentViewSavedSettings* Saved = UNavigableContentViewSettings::Get()->Views.Find(SettingsName);
		return Saved ? Saved->*Setting : TArray<FString>();
	}

	static TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchBox> GetSearchBox(const SNavigableContentView& View)
	{
		const TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel> SearchPanel = StaticCastSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel>(View.SearchPanel.Pin());
		return SearchPanel ? SearchPanel->SearchBox : nullptr;
	}

	// Returns the queries of the badges which the pill row of View shows
	TArray<FString> GetBadgeQueries(const SNavigableContentView& View)
	{
		const TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel> SearchPanel = GetSearchPanel(View);
		if (!SearchPanel || !SearchPanel->PillBar)
		{
			AddError(TEXT("The view has no pill row"));
			return {};
		}
		TestTrue(TEXT("The search box shows no badge"), SearchPanel->SearchBox->GetBadges().IsEmpty());
		return SearchPanel->ShowsPills() ? SearchPanel->PillBar->ShownBadgeQueries : TArray<FString>();
	}

	// Removes the settings which a view saved under SettingsName
	void RemoveViewSettings(FName SettingsName) const
	{
		UNavigableContentViewSettings* Settings = UNavigableContentViewSettings::Get();
		Settings->Views.Remove(SettingsName);
		Settings->SaveConfig();
	}

	// Returns the header row of the List or the Column view of View
	static TSharedPtr<SHeaderRow> FindHeaderRow(const SNavigableContentView& View)
	{
		TSharedPtr<SHeaderRow> HeaderRow;
		VisitVisibleWidgets(View.TableViewer ? View.TableViewer->AsWidget() : TSharedPtr<SWidget>(), [&HeaderRow](const TSharedRef<SWidget>& Child)
		{
			if (Child->GetType() == FName("SHeaderRow"))
			{
				HeaderRow = StaticCastSharedRef<SHeaderRow>(Child);
			}
		});
		return HeaderRow;
	}

	// Sorts the List or the Column view of View on the column, as a click on its header does. Returns false without the column
	static bool ClickHeader(const SNavigableContentView& View, FName ColumnId, EColumnSortMode::Type Direction)
	{
		const TSharedPtr<SHeaderRow> HeaderRow = FindHeaderRow(View);
		if (!HeaderRow)
		{
			return false;
		}
		for (const SHeaderRow::FColumn& Column : HeaderRow->GetColumns())
		{
			if (Column.ColumnId == ColumnId)
			{
				return Column.OnSortModeChanged.ExecuteIfBound(EColumnSortPriority::Primary, ColumnId, Direction);
			}
		}
		return false;
	}

	// Returns the sorts of the header of the List or the Column view of View, such as "Type Descending", and whether each shows its
	// arrow, as "Type Descending arrow"
	static TArray<FString> GetHeaderSortTexts(const SNavigableContentView& View)
	{
		TArray<FString> Texts;
		const TSharedPtr<SHeaderRow> HeaderRow = FindHeaderRow(View);
		if (!HeaderRow)
		{
			return Texts;
		}
		for (const SHeaderRow::FColumn& Column : HeaderRow->GetColumns())
		{
			const EColumnSortMode::Type Mode = Column.SortMode.Get();
			if (Mode != EColumnSortMode::None)
			{
				// The header shows the arrow of a sort only while the column says it was sorted by the user
				const bool bShowsArrow = Column.IsManuallySorted.IsSet() && Column.IsManuallySorted.Get();
				Texts.Add(FString::Printf(TEXT("%s %s%s"),
					*Column.ColumnId.ToString(),
					Mode == EColumnSortMode::Descending ? TEXT("Descending") : TEXT("Ascending"),
					bShowsArrow ? TEXT(" arrow") : TEXT("")));
			}
		}
		return Texts;
	}

	static void VisitVisibleWidgets(const TSharedPtr<SWidget>& Widget, const TFunctionRef<void(const TSharedRef<SWidget>&)> Callback)
	{
		if (!Widget || !Widget->GetVisibility().IsVisible())
		{
			return;
		}
		Callback(Widget.ToSharedRef());
		FChildren* Children = Widget->GetChildren();
		for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
		{
			VisitVisibleWidgets(Children->GetChildAt(Index), Callback);
		}
	}

END_DEFINE_SPEC(FNavigableContentViewSpec)

// Removes the saved favorites of the content source of the fixture
static void RemoveFixtureFavorites(UE::Editor::DataStorage::ICoreProvider& Storage)
{
	const FName FavoritesName = TedsContentBrowser::Tests::FFixtureContentSource(Storage).GetName();
	TedsContentBrowser::Private::Favorites::RemoveFavorites(Storage, FavoritesName, TedsContentBrowser::Private::Favorites::GetPathKeys(FavoritesName));
	UNavigableContentViewSettings* Settings = UNavigableContentViewSettings::Get();
	if (Settings->ImportedFolderFavorites.Remove(FavoritesName) > 0)
	{
		Settings->SaveConfig();
	}
}

// Registers a factory under SourceName which makes a fixture content source with InitParams. An open bar can make a content source from
// the factory too, so the factory holds no pointer to the fixture of the test
static void RegisterFixtureSourceFactory(FName SourceName, UE::Editor::DataStorage::ICoreProvider* Storage,
	const UE::Editor::ContentBrowser::FTableViewerInitParams& InitParams)
{
	IContentBrowserSingleton::Get().RegisterContentSourceFactory(SourceName, IContentBrowserSingleton::FContentSourceFactory::CreateLambda(
		[Storage, InitParams]() -> TSharedRef<UE::Editor::ContentBrowser::IContentSource>
		{
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> Source = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			Source->MakeInitParams = [InitParams]()
			{
				return InitParams;
			};
			return Source;
		}));
}

void FNavigableContentViewSpec::Define()
{
	using namespace UE::Editor::DataStorage;

	BeforeEach([this]()
	{
		// The tests run in the editor, which always has the data storage
		Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName);
		check(Storage && StorageUi);
		TedsContentBrowser::Tests::RegisterTestWidgetConstructors(*StorageUi);
		// A run which stopped before AfterEach can leave its favorites
		RemoveFixtureFavorites(*Storage);
		Fixture = MakeUnique<TedsContentBrowser::Tests::FContentViewFixture>(*Storage);
		// The searches of the tests match the paths of the folders too
		bUserIncludesAssetPaths = GetDefault<UContentBrowserSettings>()->GetIncludeAssetPaths();
		GetMutableDefault<UContentBrowserSettings>()->SetIncludeAssetPaths(true);
	});

	AfterEach([this]()
	{
		// The favorites which the views of the test saved
		RemoveFixtureFavorites(*Storage);
		Fixture.Reset();
		GetMutableDefault<UContentBrowserSettings>()->SetIncludeAssetPaths(bUserIncludesAssetPaths);
		if (!SavedSettingsName.IsNone())
		{
			RemoveViewSettings(SavedSettingsName);
			SavedSettingsName = NAME_None;
		}
	});

	Describe("ViewTypes", [this]()
	{
		It("ShowsTheColumnsOfTheContentSourceInTheirOrder", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column);
			const TSharedPtr<SHeaderRow> HeaderRow = FindHeaderRow(*View);
			if (!TestNotNull(TEXT("The header row of the Column view"), HeaderRow.Get()))
			{
				return;
			}
			TArray<FName> ColumnNames;
			for (const SHeaderRow::FColumn& Column : HeaderRow->GetColumns())
			{
				ColumnNames.Add(Column.ColumnId);
			}
			TestEqual(TEXT("The columns of the Column view"), ColumnNames, TArray<FName>({ "Name", "Type", "Path" }));
		});

		It("KeepsTheSortOfTheHeadersAcrossTheListAndTheColumnViews", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column);
			TestTrue(TEXT("The Type header of the Column view sorts"), ClickHeader(*View, "Type", EColumnSortMode::Descending));
			TestEqual(TEXT("The sort of the Column view"), GetHeaderSortTexts(*View), TArray<FString>({ TEXT("Type Descending arrow") }));

			// The Content Browser keeps the sort of its list, as its sort manager outlives the list of each view type
			View->SetViewType(EAssetViewType::List);
			TestEqual(TEXT("The sort of the List view, with its arrow"), GetHeaderSortTexts(*View), TArray<FString>({ TEXT("Type Descending arrow") }));
			TestTrue(TEXT("The Name header of the List view sorts"), ClickHeader(*View, "Name", EColumnSortMode::Ascending));
			View->SetViewType(EAssetViewType::Column);
			TestEqual(TEXT("The new sort of the List view in the Column view"), GetHeaderSortTexts(*View), TArray<FString>({ TEXT("Name Ascending arrow") }));

			View->SetViewType(EAssetViewType::Tile);
			View->SetViewType(EAssetViewType::List);
			TestEqual(TEXT("The sort after the Grid view"), GetHeaderSortTexts(*View), TArray<FString>({ TEXT("Name Ascending arrow") }));
		});

		It("ReversesTheGridWithTheDescendingSortOnly", [this]()
		{
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile);
			View->SetSortGridDescending(true);
			UpdateShownRows(*View);
			// As SAssetView, the descending sort reverses the whole order, so the folders go last
			TestEqual(TEXT("The rows of the Grid view in descending order"), GetShownRows(*View), TArray<RowHandle>({ Beet, Apple, Fruits }));

			// The List and the Column views sort by their headers
			View->SetViewType(EAssetViewType::Column);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the Column view by name"), GetShownRows(*View), TArray<RowHandle>({ Fruits, Apple, Beet }));
		});
	});

	Describe("SavedSettings", [this]()
	{
		It("ExpandsTheFoldersOfThePreviousViewInTheTree", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddFolder(TEXT("Red"), Fruits);
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
				if (!TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid() && Tree->NavigationTree.IsValid()))
				{
					return;
				}
				Tree->NavigationTree->SetRowExpansion(Fruits, /*bExpanded=*/ true);
			}

			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> NextTree = GetUpdatedNavigationTree(*NextView);
			if (!TestTrue(TEXT("The next view has a navigation tree"), NextTree.IsValid() && NextTree->NavigationTree.IsValid()))
			{
				return;
			}
			NextTree->OnNavigableRowsChanged();
			TestTrue(TEXT("The next view expands the folder"), NextTree->NavigationTree->IsRowExpanded(Fruits));
		});

		It("KeepsAFolderExpandedBeforeTheTreeMadeItsRow", [this]()
		{
			Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid() && Tree->NavigationTree.IsValid()))
			{
				return;
			}
			// The tree makes the UI row of a row when it generates its widget, on a tick with a size
			const TSharedRef<SWidget> TreeWidget = Tree->NavigationTree->AsWidget();
			const FGeometry Geometry = FGeometry::MakeRoot(FVector2f(400.f, 400.f), FSlateLayoutTransform());
			auto TickTree = [&TreeWidget, &Geometry]()
			{
				for (int32 Tick = 0; Tick < 4; ++Tick)
				{
					FTSTicker::GetCoreTicker().Tick(0.f);
					TreeWidget->SlatePrepass(1.f);
					TickWidgetTree(TreeWidget, Geometry);
				}
			};
			TickTree();

			// A folder which comes later, such as while the content source fills its tree, and which the view expands before the tree
			// shows it, as for the saved expanded folders
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			Fixture->AddFolder(TEXT("Cod"), Fish);
			GetUpdatedNavigationTree(*View);
			Tree->NavigationTree->SetRowExpansion(Fish, /*bExpanded=*/ true);
			TickTree();
			bool bIsDisplayed = false;
			Tree->NavigationTree->ForEachDisplayedRow([Fish, &bIsDisplayed](RowHandle Row, int32)
			{
				bIsDisplayed = bIsDisplayed || Row == Fish;
			});
			TestTrue(TEXT("The tree shows the folder"), bIsDisplayed);
			TestTrue(TEXT("The folder stays expanded once the tree shows it"), Tree->NavigationTree->IsRowExpanded(Fish));
		});

		It("OpensAtTheFoldersOfThePreviousView", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const FName SettingsName = MakeSavedSettingsName();
			Fixture->MakeView(EAssetViewType::Tile, SettingsName)->NavigateToFolders({ Red, Fish });

			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqual(TEXT("The folders of the previous view"), NextView->GetCurrentFolders(), TArray<RowHandle>({ Red, Fish }));
			TestEqual(TEXT("A view with no settings name opens at the root"), GetCurrentRow(*Fixture->MakeView()), Fixture->Root);
		});

		It("Opens at the location above a location of the previous view which is hidden now", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fruits);
			const RowHandle Inner = Fixture->AddFolder(TEXT("Inner"), Hidden);
			const FName SettingsName = MakeSavedSettingsName();
			Fixture->MakeView(EAssetViewType::Tile, SettingsName)->NavigateTo(Inner);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();

			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqual(TEXT("The location above the hidden location"), NextView->GetCurrentFolders(), TArray<RowHandle>({ Fruits }));
		});

		It("Goes to the location of the previous view once the navigation tree lists it again", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fruits);
			const RowHandle Inner = Fixture->AddFolder(TEXT("Inner"), Hidden);
			const FName SettingsName = MakeSavedSettingsName();
			Fixture->MakeView(EAssetViewType::Tile, SettingsName)->NavigateTo(Inner);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*NextView);
			if (!TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid()))
			{
				return;
			}

			Storage->ChangeColumns(Hidden).Remove<FHideRowFromUITag>().Commit();
			Tree->OnNavigableRowsChanged();
			TestEqual(TEXT("The location of the previous view"), NextView->GetCurrentFolders(), TArray<RowHandle>({ Inner }));
		});

		It("LoadsTheSavedViewTypeAndThumbnailSizes", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				View->SetThumbnailSize(EThumbnailSize::Small);
				View->ZoomThumbnails(1, /*bIsShiftDown=*/ false);
				View->SetViewType(EAssetViewType::List);
				View->SetThumbnailSize(EThumbnailSize::XLarge);
			}

			const TSharedRef<SNavigableContentView> RestoredView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqual(TEXT("The saved view type"), RestoredView->GetViewType(), EAssetViewType::List);
			TestEqual(TEXT("The saved size of List"), RestoredView->GetThumbnailSize(), EThumbnailSize::XLarge);
			RestoredView->SetViewType(EAssetViewType::Tile);
			TestEqual(TEXT("The saved size of Grid"), RestoredView->GetThumbnailSize(), EThumbnailSize::Small);
			TestEqual(TEXT("The saved zoom of Grid"), RestoredView->GetThumbnailSizeValue(), 80.f + 0.4f * 16.f, 0.01f);

			const TSharedRef<SNavigableContentView> UnsavedView = Fixture->MakeView(EAssetViewType::Tile);
			TestEqual(TEXT("A view without a settings name keeps its initial view type"), UnsavedView->GetViewType(), EAssetViewType::Tile);
		});

		It("IgnoresTheSettingsOfAnotherVersion", [this]()
		{
			// Settings with no version, or from a newer editor, which this view cannot read
			const FName SettingsName = MakeSavedSettingsName();
			FNavigableContentViewSavedSettings Saved;
			Saved.Version = FNavigableContentViewSavedSettings::CurrentVersion + 1;
			Saved.ViewType = EAssetViewType::List;
			UNavigableContentViewSettings::Get()->Views.Add(SettingsName, Saved);
			TestEqual(TEXT("The initial view type"), Fixture->MakeView(EAssetViewType::Tile, SettingsName)->GetViewType(), EAssetViewType::Tile);

			// The view saves its own settings over them
			Saved.Version = 0;
			UNavigableContentViewSettings::Get()->Views.Add(SettingsName, Saved);
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				TestEqual(TEXT("The initial view type for settings with no version"), View->GetViewType(), EAssetViewType::Tile);
				View->SetViewType(EAssetViewType::Column);
			}
			const FNavigableContentViewSavedSettings* NewSaved = UNavigableContentViewSettings::Get()->Views.Find(SettingsName);
			TestTrue(TEXT("The settings of the current version"), NewSaved && NewSaved->Version == FNavigableContentViewSavedSettings::CurrentVersion);
		});

		It("KeepsTheSearchTextForTheNextViewOfTheSession", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				View->Search->SetSearchText(FText::FromString(TEXT("apple")));
			}
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqualSensitive(TEXT("The search text of the last view"), NextView->Search->GetSearchText().ToString(), FString(TEXT("apple")));
			const TSharedRef<SNavigableContentView> UnsavedView = Fixture->MakeView(EAssetViewType::Tile);
			TestTrue(TEXT("No search text for a view without a settings name"), UnsavedView->Search->GetSearchText().IsEmpty());
		});
	});

	Describe("Names", [this]()
	{
		It("ShowsTheReadOnlyFoldersInTheirOwnSectionWithSubduedNames", [this]()
		{
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Seed = Fixture->AddFolder(TEXT("Seed"), Apple);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const RowHandle Corn = Fixture->AddFolder(TEXT("Corn"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet, Corn })))
			{
				return;
			}
			TestTrue(TEXT("The read-only folder in the read-only section"), Tree->GetSection(Apple) == ESourcesSection::ReadOnlyTree);
			TestTrue(TEXT("The folder in it in the read-only section"), Tree->GetSection(Seed) == ESourcesSection::ReadOnlyTree);
			TestTrue(TEXT("The other folders in the first section"), Tree->GetSection(Beet) == ESourcesSection::Tree && Tree->GetSection(Corn) == ESourcesSection::Tree);
			Tree->OnNavigableRowsChanged();
			TestTrue(TEXT("Both headings show"), UpdateTreeUntilItHolds(Tree, { Tree->SectionRows[static_cast<int32>(ESourcesSection::Tree)],
				Tree->SectionRows[static_cast<int32>(ESourcesSection::ReadOnlyTree)] }));

			// The tree makes the widget of a row on a tick with a size
			TickNavigationTree(Tree);
			const TMap<FString, FSlateColor> LabelColors = FindTextColors(Tree->AsShared());
			TestTrue(TEXT("The heading of the read-only folders"), LabelColors.Contains(TEXT("READ-ONLY")));
			TestTrue(TEXT("The heading of the other folders"), LabelColors.Contains(TEXT("FOLDERS")));
			const FSlateColor* AppleColor = LabelColors.Find(TEXT("Apple"));
			const FSlateColor* BeetColor = LabelColors.Find(TEXT("Beet"));
			TestTrue(TEXT("The tree shows the labels"), AppleColor && BeetColor);
			if (!AppleColor || !BeetColor)
			{
				return;
			}
			TestTrue(TEXT("The read-only folder in the subdued foreground"), *AppleColor == FSlateColor::UseSubduedForeground());
			TestTrue(TEXT("The other folder in the foreground"), *BeetColor == FSlateColor::UseForeground());
		});

		It("SelectsTheFoldersOfEverySectionInOneTree", [this]()
		{
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Seed = Fixture->AddFolder(TEXT("Seed"), Apple);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet })))
			{
				return;
			}
			auto GetSelection = [&Tree]()
			{
				TArray<RowHandle> Selection;
				Tree->NavigationTree->ForEachSelectedRow([&Selection](RowHandle Row) { Selection.Add(Row); });
				return Selection;
			};
			View->NavigateToFolders({ Seed });
			TestEqual(TEXT("The read-only folder is selected"), GetSelection(), TArray<RowHandle>({ Seed }));
			View->NavigateToFolders({ Beet });
			TestEqual(TEXT("The other folder replaces it"), GetSelection(), TArray<RowHandle>({ Beet }));
			View->NavigateToFolders({ Seed, Beet });
			TestEqual(TEXT("Folders of both sections"), GetSelection().Num(), 2);
		});

		It("ShowsAHeadingForEachSectionWithItsTitleAndIcons", [this]()
		{
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			Fixture->TreeTitle = FText::FromString(TEXT("Mine"));
			Fixture->ReadOnlyTreeTitle = FText::FromString(TEXT("Theirs"));
			Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid() && Tree->NavigationTreeRows.IsValid()))
			{
				return;
			}
			struct FExpectedHeading
			{
				ESourcesSection Section;
				const TCHAR* Title;
				FName LeadingIconName;
				FName IconName;
			};
			const FExpectedHeading ExpectedHeadings[] = {
				{ ESourcesSection::Favorites, TEXT("Favorites"), FName("Icons.Star"), NAME_None },
				{ ESourcesSection::Tree, TEXT("Mine"), FName("Icons.Package"), NAME_None },
				{ ESourcesSection::ReadOnlyTree, TEXT("Theirs"), FName("Icons.Link"), FName("Icons.Lock") } };
			int32 LastOrder = -1;
			for (const FExpectedHeading& Expected : ExpectedHeadings)
			{
				const FSourcesTreeSectionColumn* Heading = Storage->GetColumn<FSourcesTreeSectionColumn>(Tree->SectionRows[static_cast<int32>(Expected.Section)]);
				if (!Heading || !Heading->GetTitle.IsValid())
				{
					AddError(FString::Printf(TEXT("No heading row for %s"), Expected.Title));
					return;
				}
				TestEqualSensitive(TEXT("The title of the heading"), (*Heading->GetTitle)().ToString(), FString(Expected.Title));
				TestEqual(FString::Printf(TEXT("The icon before %s"), Expected.Title), Heading->LeadingIconName, Expected.LeadingIconName);
				TestEqual(FString::Printf(TEXT("The icon after %s"), Expected.Title), Heading->IconName, Expected.IconName);
				TestTrue(FString::Printf(TEXT("%s after the heading above it"), Expected.Title), Heading->Order > LastOrder);
				LastOrder = Heading->Order;
			}

			// A read-only row which comes later has its heading at once
			const TArray<RowHandle> Headings({ Tree->SectionRows[0], Tree->SectionRows[1], Tree->SectionRows[2] });
			auto GetFirstRows = [&Tree, &Headings]()
			{
				return TArray<RowHandle>(TConstArrayView<RowHandle>(Tree->NavigationTreeRows->GetRows()).Left(Headings.Num()));
			};
			TestTrue(TEXT("Every heading first, in their order, with no read-only row"), UpdateTreeUntil(Tree, [&GetFirstRows, &Headings]()
			{
				return GetFirstRows() == Headings;
			}));
			TickNavigationTree(Tree);
			const TMap<FString, FSlateColor> Texts = FindTextColors(Tree->AsShared());
			TestTrue(TEXT("The headings show their titles in capitals"), Texts.Contains(TEXT("FAVORITES")) && Texts.Contains(TEXT("MINE")) && Texts.Contains(TEXT("THEIRS")));
		});

		It("CentersTheArrowOfEachTallerHeadingOnItsTitle", [this]()
		{
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the folders"), UpdateTreeUntilItHolds(Tree, { Apple })))
			{
				return;
			}
			TickNavigationTree(Tree);
			// The arranged geometry of the arrows and of the texts of the rows
			TArray<FGeometry> Arrows;
			TMap<FString, FGeometry> Texts;
			TFunction<void(const TSharedRef<SWidget>&, const FGeometry&)> Arrange = [&](const TSharedRef<SWidget>& Widget, const FGeometry& Geometry)
			{
				if (Widget->GetType() == FName("SExpanderArrow"))
				{
					Arrows.Add(Geometry);
				}
				else if (Widget->GetType() == FName("STextBlock"))
				{
					Texts.Add(StaticCastSharedRef<STextBlock>(Widget)->GetText().ToString(), Geometry);
				}
				FArrangedChildren Children(EVisibility::Visible);
				Widget->ArrangeChildren(Geometry, Children);
				for (int32 Index = 0; Index < Children.Num(); ++Index)
				{
					Arrange(Children[Index].Widget, Children[Index].Geometry);
				}
			};
			Arrange(Tree->NavigationTree->AsWidget(), FGeometry::MakeRoot(FVector2f(400.f, 400.f), FSlateLayoutTransform()));
			// The arrow of a row fills the height of the row and centers its image
			auto FindArrow = [&Arrows](const FGeometry& Text) -> const FGeometry*
			{
				const float TextCenter = Text.GetAbsolutePosition().Y + Text.GetLocalSize().Y / 2.f;
				return Arrows.FindByPredicate([TextCenter](const FGeometry& Arrow)
				{
					return Arrow.GetAbsolutePosition().Y <= TextCenter && TextCenter <= Arrow.GetAbsolutePosition().Y + Arrow.GetLocalSize().Y;
				});
			};
			const FGeometry* FolderText = Texts.Find(TEXT("Beet"));
			const FGeometry* FolderArrow = FolderText ? FindArrow(*FolderText) : nullptr;
			for (const TCHAR* Title : { TEXT("FAVORITES"), TEXT("FOLDERS"), TEXT("READ-ONLY") })
			{
				const FGeometry* Text = Texts.Find(Title);
				const FGeometry* Arrow = Text ? FindArrow(*Text) : nullptr;
				if (!Text || !Arrow)
				{
					AddError(FString::Printf(TEXT("%s has no arrow"), Title));
					continue;
				}
				AddInfo(FString::Printf(TEXT("%s: row %.1f high at %.1f, title %.1f high at %.1f"), Title, Arrow->GetLocalSize().Y, Arrow->GetAbsolutePosition().Y,
					Text->GetLocalSize().Y, Text->GetAbsolutePosition().Y));
				TestTrue(FString::Printf(TEXT("%s is as tall as the other headings"), Title),
					FMath::IsNearlyEqual(Arrow->GetLocalSize().Y, TedsContentBrowser::Private::SourcesSectionHeadingHeight, 1.f));
				TestTrue(FString::Printf(TEXT("%s is taller than a folder"), Title), FolderArrow && Arrow->GetLocalSize().Y > FolderArrow->GetLocalSize().Y + 4.f);
				TestTrue(FString::Printf(TEXT("The arrow of %s is centered on its title"), Title), FMath::IsNearlyEqual(
					Arrow->GetAbsolutePosition().Y + Arrow->GetLocalSize().Y / 2.f, Text->GetAbsolutePosition().Y + Text->GetLocalSize().Y / 2.f, 1.f));
			}
		});

		It("TogglesTheFavoritesAndDependenciesSettingsAfterTheSearch", [this]()
		{
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Seed = Fixture->AddFolder(TEXT("Seed"), Apple);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			const FName SettingsName = MakeSavedSettingsName();
			// A visible collection container shows the Collections heading
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			View->ToggleFavorite(Beet);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestEqual(TEXT("A favorite row"), View->GetFavoriteEntryRows().Num(), 1))
			{
				return;
			}
			const RowHandle Favorite = View->GetFavoriteEntryRows()[0];
			if (!TestTrue(TEXT("The tree shows every row"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet, Favorite })))
			{
				return;
			}
			// The toggles after the search of the tree
			TArray<TSharedRef<SWidget>> Widgets;
			TFunction<void(const TSharedRef<SWidget>&)> FindWidgets = [&Widgets, &FindWidgets](const TSharedRef<SWidget>& Widget)
			{
				if (Widget->GetType() == FName("SCheckBox") || Widget->GetType() == FName("SSearchBox"))
				{
					Widgets.Add(Widget);
					return;
				}
				FChildren* Children = Widget->GetChildren();
				for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
				{
					FindWidgets(Children->GetChildAt(Index));
				}
			};
			FindWidgets(Tree->AsShared());
			if (!TestEqual(TEXT("The search, then the Favorites, Dependencies and Collections toggles"), Widgets.Num(), 4)
				|| !TestTrue(TEXT("The search first"), Widgets[0]->GetType() == FName("SSearchBox")))
			{
				return;
			}
			const TSharedRef<SCheckBox> FavoritesToggle = StaticCastSharedRef<SCheckBox>(Widgets[1]);
			const TSharedRef<SCheckBox> DependenciesToggle = StaticCastSharedRef<SCheckBox>(Widgets[2]);
			const TSharedRef<SCheckBox> CollectionsToggle = StaticCastSharedRef<SCheckBox>(Widgets[3]);
			auto HoldsRow = [&Tree](RowHandle Row)
			{
				return Tree->NavigationTreeRows->GetRows().Contains(Row);
			};

			DependenciesToggle->ToggleCheckedState();
			TestFalse(TEXT("The toggle sets the Dependencies setting"), View->ShowsDependencies());
			// The setting makes the tree again, whose rows come over several updates
			TestTrue(TEXT("The other folder and the favorite stay"), UpdateTreeUntilItHolds(Tree, { Beet, Favorite }));
			TestTrue(TEXT("No read-only folder or folder in it"), !HoldsRow(Apple) && !HoldsRow(Seed));
			TestFalse(TEXT("No heading of the read-only section"), HoldsRow(Tree->SectionRows[static_cast<int32>(SNavigableContentView::ESourcesSection::ReadOnlyTree)]));

			FavoritesToggle->ToggleCheckedState();
			TestFalse(TEXT("The toggle sets the Favorites setting"), View->ShowsFavorites());
			TestTrue(TEXT("No favorite once hidden"), UpdateTreeUntil(Tree, [&HoldsRow, Favorite]() { return !HoldsRow(Favorite); }));

			View->SetShowsDependencies(true);
			TestEqual(TEXT("The setting checks the toggle"), DependenciesToggle->GetCheckedState(), ECheckBoxState::Checked);
			TestTrue(TEXT("The read-only section shows again"), UpdateTreeUntilItHolds(Tree,
				{ Apple, Seed, Beet, Tree->SectionRows[static_cast<int32>(SNavigableContentView::ESourcesSection::ReadOnlyTree)] }));

			const RowHandle CollectionsHeading = Tree->SectionRows[static_cast<int32>(SNavigableContentView::ESourcesSection::Collections)];
			TestTrue(TEXT("A heading of the collections"), UpdateTreeUntil(Tree, [&HoldsRow, CollectionsHeading]() { return HoldsRow(CollectionsHeading); }));
			CollectionsToggle->ToggleCheckedState();
			TestFalse(TEXT("The toggle sets the Collections setting"), View->ShowsCollections());
			TestTrue(TEXT("No heading of the collections once hidden"), UpdateTreeUntil(Tree, [&HoldsRow, CollectionsHeading]() { return !HoldsRow(CollectionsHeading); }));

			// The next view of the settings name hides the favorites and the collections
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestTrue(TEXT("The next view keeps the settings"), !NextView->ShowsFavorites() && NextView->ShowsDependencies() && !NextView->ShowsCollections());
		});

		It("TogglesASectionWithAClickOnItsHeadingAndSavesIt", [this]()
		{
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
				if (!TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Apple, Beet })))
				{
					return;
				}
				const RowHandle Heading = Tree->SectionRows[static_cast<int32>(ESourcesSection::ReadOnlyTree)];
				Tree->OnNavigableRowsChanged();
				TickNavigationTree(Tree);
				TestTrue(TEXT("The heading starts expanded"), Tree->NavigationTree->IsRowExpanded(Heading));

				const RowHandle CurrentRow = GetCurrentRow(*View);
				Tree->NavigationTree->SetSelection(Heading, true, ESelectInfo::OnMouseClick);
				TestFalse(TEXT("A click collapses the section"), Tree->NavigationTree->IsRowExpanded(Heading));
				TestFalse(TEXT("The heading does not stay selected"), Tree->NavigationTree->IsSelected(Heading));
				TestEqual(TEXT("The click goes to no folder"), GetCurrentRow(*View), CurrentRow);
				TickNavigationTree(Tree);
				TestFalse(TEXT("The view keeps the collapse"), View->IsSourcesSectionExpanded(ESourcesSection::ReadOnlyTree));
				TestTrue(TEXT("The other section stays expanded"), View->IsSourcesSectionExpanded(ESourcesSection::Tree));
			}
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestFalse(TEXT("The next view collapses the section"), NextView->IsSourcesSectionExpanded(ESourcesSection::ReadOnlyTree));
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> NextTree = GetUpdatedNavigationTree(*NextView);
			if (!TestTrue(TEXT("The next tree shows every folder"), UpdateTreeUntilItHolds(NextTree, { Apple, Beet })))
			{
				return;
			}
			NextTree->OnNavigableRowsChanged();
			TickNavigationTree(NextTree);
			TestFalse(TEXT("The next tree shows the section collapsed"),
				NextTree->NavigationTree->IsRowExpanded(NextTree->SectionRows[static_cast<int32>(ESourcesSection::ReadOnlyTree)]));
			TestTrue(TEXT("The next tree shows the other section expanded"),
				NextTree->NavigationTree->IsRowExpanded(NextTree->SectionRows[static_cast<int32>(ESourcesSection::Tree)]));
		});

		It("SearchesEverySectionOfTheTreeAndCountsTheMatchesOfEach", [this]()
		{
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Seed = Fixture->AddFolder(TEXT("AppleSeed"), Apple);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const RowHandle Leaf = Fixture->AddFolder(TEXT("Leaf"), Beet);
			const RowHandle Pine = Fixture->AddFolder(TEXT("Pineapple"), Beet);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->ToggleFavorite(Leaf);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestEqual(TEXT("A favorite row"), View->GetFavoriteEntryRows().Num(), 1)
				|| !TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet, Leaf, Pine })))
			{
				return;
			}
			const bool bWasBeetExpanded = Tree->NavigationTree->IsRowExpanded(Beet);
			TestEqual(TEXT("No count with no search"), Tree->GetSectionTitle(ESourcesSection::Tree).ToString(), FString(TEXT("Folders")));

			Tree->SetSearchText(TEXT("apple"));
			const TSharedPtr<QueryStack::IRowNode> Rows = Tree->NavigationTreeRows;
			if (!TestTrue(TEXT("The matches and their parents"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet, Pine })))
			{
				return;
			}
			Tree->OnNavigableRowsChanged();
			TestFalse(TEXT("No folder which does not match"), Rows->GetRows().Contains(Leaf));
			TestFalse(TEXT("No favorite which does not match"), Rows->GetRows().Contains(View->GetFavoriteEntryRows()[0]));
			TestTrue(TEXT("The parent of a match is open"), Tree->NavigationTree->IsRowExpanded(Beet));
			TestEqual(TEXT("The matches of the read-only section"), Tree->GetSectionTitle(ESourcesSection::ReadOnlyTree).ToString(), FString(TEXT("Read-Only (2)")));
			TestEqual(TEXT("The matches of the first section"), Tree->GetSectionTitle(ESourcesSection::Tree).ToString(), FString(TEXT("Folders (1)")));
			TestEqual(TEXT("No match in the favorites"), Tree->GetSectionTitle(ESourcesSection::Favorites).ToString(), FString(TEXT("Favorites (0)")));

			Tree->SetSearchText(TEXT("Leaf"));
			TestTrue(TEXT("The favorite which matches"), UpdateTreeUntilItHolds(Tree, { View->GetFavoriteEntryRows()[0], Leaf }));
			Tree->OnNavigableRowsChanged();
			TestEqual(TEXT("The match in the favorites"), Tree->GetSectionTitle(ESourcesSection::Favorites).ToString(), FString(TEXT("Favorites (1)")));

			Tree->SetSearchText(FString());
			TestTrue(TEXT("Every folder after the search"), UpdateTreeUntilItHolds(Tree, { Apple, Seed, Beet, Leaf, Pine }));
			TestEqual(TEXT("The folder opened by the search closes again"), Tree->NavigationTree->IsRowExpanded(Beet), bWasBeetExpanded);
		});

		It("SearchesTheEndOfThePathsForATextWithASlash", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle FruitApple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const RowHandle BeetApple = Fixture->AddFolder(TEXT("Apple"), Beet);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Fruits, FruitApple, Beet, BeetApple })))
			{
				return;
			}
			Tree->SetSearchText(TEXT("beet/app"));
			TestTrue(TEXT("The folder at the end of the path, with its parent"), UpdateTreeUntilItHolds(Tree, { Beet, BeetApple }));
			TestFalse(TEXT("Not the folder of the same name elsewhere"), Tree->NavigationTreeRows->GetRows().Contains(FruitApple));
		});

		It("Leaves the current location when the content source removes it while the Dependencies setting hides it", [this]()
		{
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			Storage->AddColumn<FReadOnlyNavigableRowTag>(Beet);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows every folder"), UpdateTreeUntilItHolds(Tree, { Apple, Beet })))
			{
				return;
			}
			View->NavigateTo(Beet);
			View->SetShowsDependencies(false);
			// The model of the tree updates its rows on the core ticker, and refreshes the tree in the same tick, so the refresh of the
			// hidden setting ends before the removal
			auto TickUntil = [](TFunctionRef<bool()> IsDone)
			{
				const double StartSeconds = FPlatformTime::Seconds();
				while (!IsDone() && FPlatformTime::Seconds() - StartSeconds < 5.0)
				{
					FTSTicker::GetCoreTicker().Tick(0.f);
				}
				return IsDone();
			};
			const bool bHidesBeet = TickUntil([&Tree, Apple, Beet]()
			{
				return Tree->NavigationTreeRows->GetRows().Contains(Apple) && !Tree->NavigationTreeRows->GetRows().Contains(Beet);
			});
			if (!TestTrue(TEXT("The setting hides the current location"), bHidesBeet) || !TestEqual(TEXT("The view is in Beet"), View->GetCurrentFolders(), TArray<RowHandle>({ Beet })))
			{
				return;
			}

			Storage->RemoveRow(Beet);
			TickUntil([&View, this]() { return View->GetCurrentFolders() == TArray<RowHandle>({ Fixture->Root }); });
			TestEqual(TEXT("The view goes to the location above the removed one"), View->GetCurrentFolders(), TArray<RowHandle>({ Fixture->Root }));
		});

		It("SortsTheTreeAgainOnlyWhenItsRowsChange", [this]()
		{
			Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			Fixture->AddFolder(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid() && Tree->NavigationTreeRows.IsValid()))
			{
				return;
			}
			QueryStack::FExplicitUpdateExecutor Executor("NavigableContentViewTestExecutor", Tree->NavigationTreeRows.ToSharedRef());
			for (int32 Update = 0; Update < 4; ++Update)
			{
				Executor.Update();
			}
			const QueryStack::IRowNode::RevisionId SortedRevision = Tree->NavigationTreeRows->GetRevision();

			// New folders outside the root add rows to the tables of the query, so it runs again, and give the tree no new row
			const RowHandle Outside = Fixture->AddFolder(TEXT("Outside"), InvalidRowHandle);
			Fixture->AddFolder(TEXT("Stray"), Outside);
			for (int32 Update = 0; Update < 4; ++Update)
			{
				Executor.Update();
			}
			TestEqual(TEXT("The same revision for the same rows"), Tree->NavigationTreeRows->GetRevision(), SortedRevision);

			const RowHandle Corn = Fixture->AddFolder(TEXT("Corn"), Fixture->Root);
			for (int32 Update = 0; Update < 4; ++Update)
			{
				Executor.Update();
			}
			TestNotEqual(TEXT("A new revision for a new row"), Tree->NavigationTreeRows->GetRevision(), SortedRevision);
			bool bHasCorn = false;
			for (const RowHandle Row : Tree->NavigationTreeRows->GetRows())
			{
				bHasCorn |= Row == Corn;
			}
			TestTrue(TEXT("The new row in the tree"), bHasCorn);
		});

		It("SortsTheFoldersFirstThenTheNamesWithTheirNumbers", [this]()
		{
			const RowHandle Item10 = Fixture->AddItem(TEXT("Item10"), Fixture->Root);
			const RowHandle Item2 = Fixture->AddItem(TEXT("item2"), Fixture->Root);
			const RowHandle Zoo = Fixture->AddFolder(TEXT("Zoo"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			UpdateShownRows(*View);
			// The compare of FAssetViewSortManager, which ignores the case and puts "Item2" before "Item10"
			TestEqual(TEXT("The rows by name"), GetShownRows(*View), TArray<RowHandle>({ Zoo, Item2, Item10 }));
		});

		It("SortsAgainOnlyWhenTheRowsChange", [this]()
		{
			// The query gives its rows a new revision on each update, which would start the sort again on each update
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			UpdateShownRows(*View);
			const QueryStack::IRowNode::RevisionId SortedRevision = View->ShownRows->GetRevision();
			QueryStack::FExplicitUpdateExecutor("NavigableContentViewTestExecutor", View->ShownRows.ToSharedRef()).Update();
			TestFalse(TEXT("No sort runs for the same rows"), View->IsSearchingOrSorting());
			TestEqual(TEXT("The same revision for the same rows"), View->ShownRows->GetRevision(), SortedRevision);
			const RowHandle Corn = Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			UpdateShownRows(*View);
			TestEqual(TEXT("A new row sorts again"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet, Corn }));
		});

		It("SortsTheGridByNameWithoutANavigationTree", [this]()
		{
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->bHasNavigationTree = false;
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile);
			// The root is a folder with an empty name, so it comes first
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows by name"), GetShownRows(*View), TArray<RowHandle>({ Fixture->Root, Apple, Beet }));
		});

		It("NamesTheRowsWithTheFirstColumnUnlessANameColumnIsSet", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->Columns = {
				{ FNavigableContentViewTestTypeColumnDummyTag::StaticStruct() },
				{ FNavigableContentViewTestNameColumnDummyTag::StaticStruct() } };
			TestEqualSensitive(TEXT("The name from the first column"), Fixture->MakeView()->GetItemName(Apple), FString(TEXT("item")));
			Fixture->NameColumn = FNavigableContentViewTestNameColumnDummyTag::StaticStruct();
			TestEqualSensitive(TEXT("The name from NameColumn"), Fixture->MakeView()->GetItemName(Apple), FString(TEXT("Apple")));
		});

		It("NamesTheBreadcrumbsAndTheRootAll", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqualSensitive(TEXT("The crumb of a folder"), View->GetCrumbLabel(Fruits).ToString(), FString(TEXT("Fruits")));
			TestEqualSensitive(TEXT("The crumb of the root"), View->GetCrumbLabel(Fixture->Root).ToString(), FString(TEXT("All")));
		});

		It("BuildsThePathFromTheNames", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Seed = Fixture->AddItem(TEXT("Seed"), Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			TestEqualSensitive(TEXT("The path of the root"), View->GetItemPath(Fixture->Root), FString(TEXT("/")));
			TestEqualSensitive(TEXT("The path of a folder"), View->GetItemPath(Fruits), FString(TEXT("/Fruits")));
			TestEqualSensitive(TEXT("The path of an item"), View->GetItemPath(Apple), FString(TEXT("/Fruits/Apple")));
			TestTrue(TEXT("No path for a row inside an item, which the view does not show"), View->GetItemPath(Seed).IsEmpty());
			TestTrue(TEXT("No path for a row outside the tree"), View->GetItemPath(InvalidRowHandle).IsEmpty());
		});

		It("GivesTheLabelOfARowFromTheLabelPurpose", [this]()
		{
			// The tiles and the navigation tree show this label
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedPtr<SWidget> Label = TedsContentBrowser::Private::ConstructItemLabelWidget(
				*Storage,
				*StorageUi,
				Apple,
				InvalidRowHandle,
				TedsContentBrowser::Private::FItemLabelLook{ .Font = FAppStyle::GetFontStyle("NormalFont") });
			// TEDS can wrap the widget of a constructor, so the text block is the label or one of its descendants
			TSharedPtr<STextBlock> TextBlock;
			TFunction<void(const TSharedPtr<SWidget>&)> FindTextBlock = [&TextBlock, &FindTextBlock](const TSharedPtr<SWidget>& Widget)
			{
				if (!Widget || TextBlock)
				{
					return;
				}
				if (Widget->GetType() == FName("STextBlock"))
				{
					TextBlock = StaticCastSharedPtr<STextBlock>(Widget);
					return;
				}
				FChildren* Children = Widget->GetChildren();
				for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
				{
					FindTextBlock(Children->GetChildAt(Index));
				}
			};
			FindTextBlock(Label);
			if (!TestTrue(FString::Printf(TEXT("The label shows a text block (label widget: %s)"), Label ? *Label->GetTypeAsString() : TEXT("none")), TextBlock.IsValid()))
			{
				return;
			}
			TestEqualSensitive(TEXT("The label"), TextBlock->GetText().ToString(), FString(TEXT("Apple")));
		});
	});

	Describe("Search", [this]()
	{
		It("ShowsTheSavedSearchOfAPaletteAndKeepsItsChangesUntilSavedOrReverted", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Banana = Fixture->AddItem(TEXT("Banana"), Fixture->Root);
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Fruit"), {}, TEXT("apple"), {});
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			TestEqual(TEXT("The saved text is the search"), View->Search->GetFilteringSearchText(), FString(TEXT("apple")));
			TestEqual(TEXT("The rows of the saved search"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			TestNull(TEXT("Nothing unsaved"), FindUnsavedSearch(Id));

			View->Search->SetSearchText(FText::FromString(TEXT("banana")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The changed search replaces the saved one"), GetShownRows(*View), TArray<RowHandle>({ Banana }));
			const FUnsavedPaletteSearch* Unsaved = FindUnsavedSearch(Id);
			TestTrue(TEXT("Unsaved"), Unsaved && Unsaved->SearchText == TEXT("banana"));
			TestTrue(TEXT("The name shows the change"), Palette->GetDisplayName().ToString().EndsWith(TEXT("*")));

			RevertUnsavedSearch(Id);
			TestEqual(TEXT("Reverted to the saved text"), View->Search->GetFilteringSearchText(), FString(TEXT("apple")));
			TestNull(TEXT("Nothing unsaved after the revert"), FindUnsavedSearch(Id));

			View->Search->SetSearchText(FText::FromString(TEXT("banana")));
			SaveUnsavedSearch(Id);
			TestEqual(TEXT("Saved"), GetContents(Id)->SearchText, FString(TEXT("banana")));
			TestNull(TEXT("Nothing unsaved after the save"), FindUnsavedSearch(Id));
			TestEqual(TEXT("The view keeps the saved search"), View->Search->GetFilteringSearchText(), FString(TEXT("banana")));
			View->Search->SetSearchText(FText::FromString(TEXT("apple")));
			TestNotNull(TEXT("Back to the old text is a change"), FindUnsavedSearch(Id));
			View->Search->SetSearchText(FText::FromString(TEXT("banana")));
			TestNull(TEXT("Back to the saved text is no change"), FindUnsavedSearch(Id));
		});

		It("Lists the items of every level which match the search of a palette with no picked item", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fixture->Root);
			Fixture->AddItem(TEXT("Banana"), Fruits);
			// A location with a name which matches the search. A search of items leaves it out
			Fixture->AddFolder(TEXT("Apricots"), Fixture->Root);
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Fruit"), {}, TEXT("ap"), {});
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of all the levels which match the saved word, with no location"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));
		});

		It("Lists the extra items which match the search of a palette with no picked item", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Apricot](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Apricot }) : TArray<RowHandle>();
			};
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Fruit"), {}, TEXT("ap"), {});
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			TestEqual(TEXT("The child and the extra item which match the saved word"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));
		});

		It("ShowsThePillsOfAPaletteAndSavesTheirChanges", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			FNavigableContentViewSearchPill ApplePill;
			ApplePill.Queries = { TEXT("food:Apple"), TEXT("not(food:Corn)") };
			ApplePill.bIsActive = true;
			FNavigableContentViewSearchPill BeetPill;
			BeetPill.Queries = { TEXT("food:Beet") };
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Food"), {}, FString(), {}, { ApplePill, BeetPill });
			ON_SCOPE_EXIT
			{
				RevertUnsavedSearch(Id);
			};
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			const TConstArrayView<TedsContentBrowser::Private::FSearchPill> Pills = View->Search->GetSearchPills();
			if (!TestEqual(TEXT("A pill for each saved pill"), Pills.Num(), 2))
			{
				return;
			}
			TestEqual(TEXT("The queries of a pill stay in one pill"), Pills[0].GetQueryTexts(), ApplePill.Queries);
			TestTrue(TEXT("The saved state of each pill"), Pills[0].bIsActive && !Pills[1].bIsActive);
			TestTrue(TEXT("No badge"), View->Search->GetSearchBadges().IsEmpty());
			TestEqual(TEXT("The rows of the pill which is on"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			TestNull(TEXT("Nothing unsaved"), FindUnsavedSearch(Id));

			const int32 BeetPillId = Pills[1].Id;
			View->Search->ToggleSearchPill(BeetPillId);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of both pills"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));
			TestNotNull(TEXT("Turning a pill on is a change"), FindUnsavedSearch(Id));
			TestTrue(TEXT("A search with a pill on can be saved"), CanSaveUnsavedSearch(Id));

			RevertUnsavedSearch(Id);
			TestFalse(TEXT("Reverted to the saved state"), View->Search->GetSearchPills()[1].bIsActive);

			View->Search->ToggleSearchPill(View->Search->GetSearchPills()[1].Id);
			SaveUnsavedSearch(Id);
			const TOptional<FPaletteContents> Contents = GetContents(Id);
			TestTrue(TEXT("Saved with both pills on"), Contents.IsSet() && Contents->SearchPills.Num() == 2
				&& Contents->SearchPills[0].bIsActive && Contents->SearchPills[1].bIsActive);
			TestNull(TEXT("Nothing unsaved after the save"), FindUnsavedSearch(Id));

			for (const TedsContentBrowser::Private::FSearchPill& Pill : TArray<TedsContentBrowser::Private::FSearchPill>(View->Search->GetSearchPills()))
			{
				View->Search->ToggleSearchPill(Pill.Id);
			}
			TestFalse(TEXT("A search with no pill on is not saved, as it would list picked items"), CanSaveUnsavedSearch(Id));
		});

		It("SavesTheCurrentFolderAsAPathBadgeOfANewPalette", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple") }));
			TestEqualStringsSensitive(TEXT("At the root, no path"), View->GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false), TArray<FString>());

			View->NavigateTo(Fruits);
			TestEqualStringsSensitive(TEXT("The current location is a path badge"), View->GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false), TArray<FString>({ TEXT("path:/Fruits") }));

			View->NavigateToFolders({ Fixture->Root, Fruits });
			TestEqualStringsSensitive(TEXT("With the root among the current locations, no path"), View->GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false), TArray<FString>());

			View->NavigateTo(Fruits);
			View->Search->AddSearchBadge(TEXT("not(path:/Elsewhere)"));
			TestEqualStringsSensitive(TEXT("A path which hides its rows keeps the current location"), View->GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false),
				TArray<FString>({ TEXT("not(path:/Elsewhere)"), TEXT("path:/Fruits") }));
			View->Search->RemoveSearchBadge(0);

			View->Search->AddSearchBadge(TEXT("path:/Elsewhere"));
			TestEqualStringsSensitive(TEXT("A path badge of the search replaces the current location"), View->GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false),
				TArray<FString>({ TEXT("path:/Elsewhere") }));
		});

		It("TestsARowAgainWhenTheContentSourceChangesIt", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->Search->SetSearchText(FText::FromString(TEXT("Apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The row which matches the search"), GetShownRows(*View), TArray<RowHandle>({ Apple }));

			// A rename in place, for which TEDS sends no event, so the content source sends OnItemsChanged
			Storage->GetColumn<FTypedElementLabelColumn>(Pear)->Label = TEXT("Apple_Green");
			ContentSource->OnItemsChanged().Broadcast({ Pear });
			UpdateShownRows(*View);
			TestEqual(TEXT("The renamed row, which matches the search now"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));

			Storage->GetColumn<FTypedElementLabelColumn>(Apple)->Label = TEXT("Peach");
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			UpdateShownRows(*View);
			TestEqual(TEXT("The renamed row which no longer matches leaves"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
		});

		It("FiltersTheRowsOfAllTheLevelsAgainOnlyWhenTheyChange", [this]()
		{
			Fixture->HiddenLabels.Add(TEXT("Beet"));
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Fixture->AddItem(TEXT("Beet"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("e")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows below the folder, without the excluded one"), GetShownRows(*View), TArray<RowHandle>({ Apple }));

			// The query of all the levels runs again only at its refresh interval, which the updates can reach on a slow machine
			const int32 NumTests = Fixture->NumExcludedItemsTests;
			const double StartSeconds = FPlatformTime::Seconds();
			UpdateShownRows(*View);
			UpdateShownRows(*View);
			if (FPlatformTime::Seconds() - StartSeconds < TedsContentBrowser::Private::FAllLevelQueryResultsNode::RefreshIntervalSeconds)
			{
				TestEqual(TEXT("The rows tested by ExcludedItems after the updates with no change"), Fixture->NumExcludedItemsTests, NumTests);
			}

			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fruits);
			UpdateShownRows(*View);
			TestTrue(TEXT("A new row is filtered"), Fixture->NumExcludedItemsTests > NumTests);
			TestEqual(TEXT("The rows with the new one"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));
		});

		It("HidesARowOfAllTheLevelsWhichGetsTheHiddenTag", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows which match"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));

			Storage->AddColumn<FHideRowFromUITag>(Apple);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows without the hidden one"), GetShownRows(*View), TArray<RowHandle>({ Apricot }));
		});

		It("ExcludesARowOfAllTheLevelsWhenTheContentSourceChangesIt", [this]()
		{
			Fixture->HiddenLabels.Add(TEXT("Beet"));
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows which match"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));

			// ExcludedItems changes with no change of the rows
			Fixture->HiddenLabels.Add(TEXT("Apple"));
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows without the excluded one"), GetShownRows(*View), TArray<RowHandle>({ Apricot }));
		});

		It("ListsARowWhichMovesBelowTheCurrentFolderWhenTheContentSourceChangesIt", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Veggies);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->NavigateTo(Fruits);
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows below the current folder"), GetShownRows(*View), TArray<RowHandle>({ Apricot }));

			// A move keeps the table of the row
			if (!TestTrue(TEXT("The row moves"), Fixture->MoveRow(Apple, Fruits)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows with the moved one"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));
		});

		It("ListsARowWhichMovesBelowTheCurrentFolderWithNoEvent", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Veggies);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			if (!TestTrue(TEXT("The row moves"), Fixture->MoveRow(Apple, Fruits)))
			{
				return;
			}
			// The query of all the levels runs again within its refresh interval
			const double EndSeconds = FPlatformTime::Seconds() + 4.0 * TedsContentBrowser::Private::FAllLevelQueryResultsNode::RefreshIntervalSeconds;
			do
			{
				FPlatformProcess::Sleep(0.05f);
				UpdateShownRows(*View);
			}
			while (GetShownRows(*View).Num() < 2 && FPlatformTime::Seconds() < EndSeconds);
			TestEqual(TEXT("The rows with the moved one"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));
		});

		It("RefinesTheLastSearchWhenItsWordGetsLonger", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			Fixture->AddItem(TEXT("Banana"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the first word"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));

			View->Search->SetSearchText(FText::FromString(TEXT("apr")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The search which refines the last one"), View->SearchChain.Num(), 2);
			TestEqual(TEXT("The rows of the longer word"), GetShownRows(*View), TArray<RowHandle>({ Apricot }));

			// A new row reaches the refined search through the last one
			const RowHandle Apron = Fixture->AddItem(TEXT("Apron"), Fruits);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows with the new one"), GetShownRows(*View), TArray<RowHandle>({ Apricot, Apron }));
		});

		It("RefinesTheLastSearchWithAnotherWord", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle RedApple = Fixture->AddItem(TEXT("Red_Apple"), Fruits);
			Fixture->AddItem(TEXT("Red_Beet"), Fruits);
			Fixture->AddItem(TEXT("Green_Apple"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("red")));
			UpdateShownRows(*View);
			View->Search->SetSearchText(FText::FromString(TEXT("red apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The search which refines the last one"), View->SearchChain.Num(), 2);
			TestEqual(TEXT("The rows of both words"), GetShownRows(*View), TArray<RowHandle>({ RedApple }));
		});

		It("SearchesAllTheRowsForAWiderTextOrAnOperator", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const RowHandle Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("apr")));
			UpdateShownRows(*View);
			View->Search->SetSearchText(FText::FromString(TEXT("ap")));
			UpdateShownRows(*View);
			TestEqual(TEXT("A wider text searches again"), View->SearchChain.Num(), 1);
			TestEqual(TEXT("The rows of the wider text"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));

			View->Search->SetSearchText(FText::FromString(TEXT("ap OR banana")));
			UpdateShownRows(*View);
			TestEqual(TEXT("An operator searches again"), View->SearchChain.Num(), 1);
			TestEqual(TEXT("The rows of either word"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot, Banana }));
		});

		It("MatchesEachWordInTheNameOrInThePathOfTheFolder", [this]()
		{
			// A search of words reads the words of each folder once, which must match as the search of the whole path
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle RedApple = Fixture->AddItem(TEXT("Red_Apple"), Fruits);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Red_Beet"), Veggies);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TArray<TPair<const TCHAR*, TArray<RowHandle>>> Cases = {
				{ TEXT("fruits apple"), { RedApple } },
				{ TEXT("apple fruits"), { RedApple } },
				{ TEXT("red"), { RedApple, Beet } },
				{ TEXT("veg red"), { Beet } },
				{ TEXT("fruits beet"), {} },
				{ TEXT("its/Red"), { RedApple } },
				{ TEXT("RED APPLE"), { RedApple } } };
			for (const TPair<const TCHAR*, TArray<RowHandle>>& Case : Cases)
			{
				View->Search->SetSearchText(FText::FromString(Case.Key));
				UpdateShownRows(*View);
				TestEqual(FString::Printf(TEXT("The rows of \"%s\""), Case.Key), GetShownRows(*View), Case.Value);
			}
		});

		It("MatchesAsTheTextFilterForAnchorsNumbersAndTabs", [this]()
		{
			// The text filter reads "..." as an anchor, a number at the start of a word as a word of its own, and breaks at spaces only,
			// so these are no plain words for the search of the words of the folders
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle AppleTree = Fixture->AddItem(TEXT("AppleTree"), Fruits);
			Fixture->AddItem(TEXT("Tree_Apple"), Fruits);
			const RowHandle Abc123 = Fixture->AddItem(TEXT("Abc_123"), Fruits);
			Fixture->AddItem(TEXT("Red_Apple"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TArray<TPair<const TCHAR*, TArray<RowHandle>>> Cases = {
				{ TEXT("apple..."), { AppleTree } },
				{ TEXT("123abc"), { Abc123 } },
				{ TEXT("red	apple"), {} } };
			for (const TPair<const TCHAR*, TArray<RowHandle>>& Case : Cases)
			{
				View->Search->SetSearchText(FText::FromString(Case.Key));
				UpdateShownRows(*View);
				TestEqual(FString::Printf(TEXT("The rows of \"%s\""), Case.Key), GetShownRows(*View), Case.Value);
			}
		});

		It("MatchesEveryWordInTheCurrentFolderOnly", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle RedApple = Fixture->AddItem(TEXT("Apple_Red"), Fruits);
			Fixture->AddItem(TEXT("Apple_Green"), Fruits);
			Fixture->AddItem(TEXT("Red_Apple_Outside"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);

			View->Search->SetSearchText(FText::FromString(TEXT("red apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the current folder with both words"), GetShownRows(*View), TArray<RowHandle>({ RedApple }));
		});

		It("ListsTheRowsOfTheFoldersBelowAndNoRowInsideAnItem", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Red);
			Fixture->AddItem(TEXT("Apple_Seed"), Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);

			View->Search->SetSearchText(FText::FromString(TEXT("apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The item of a folder below, not the row inside it"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("MatchesTheKeysOfTheContentBrowserSearch", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->Search->SetSearchText(FText::FromString(TEXT("Type=folder")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of a type"), GetShownRows(*View), TArray<RowHandle>({ Fruits }));
			View->Search->SetSearchText(FText::FromString(TEXT("Name=Apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The row of a name"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			View->Search->SetSearchText(FText::FromString(TEXT("Path=/Fruits/Pear")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The row of a path"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
			View->Search->SetSearchText(FText::FromString(TEXT("Type=item AND -Pear")));
			UpdateShownRows(*View);
			TestEqual(TEXT("A key with a word left out"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			View->Search->SetSearchText(FText::FromString(TEXT("Size=1")));
			UpdateShownRows(*View);
			TestTrue(TEXT("No row for a key which names no column"), GetShownRows(*View).IsEmpty());
		});

		It("Goes to the location above a hidden location instead of into it", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fruits);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();
			const RowHandle Inner = Fixture->AddFolder(TEXT("Inner"), Hidden);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->NavigateTo(Hidden);
			TestEqual(TEXT("The location above the hidden location"), View->GetCurrentFolders(), TArray<RowHandle>({ Fruits }));
			View->NavigateTo(Inner);
			TestEqual(TEXT("The location above the hidden location of the path"), View->GetCurrentFolders(), TArray<RowHandle>({ Fruits }));
		});

		It("Goes to the location above a hidden location of a typed path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fruits);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->AddFolder(TEXT("Inner"), Hidden);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->NavigateToPath(TEXT("/Fruits/Hidden/Inner"));
			TestEqual(TEXT("The location above the hidden location of the path"), View->GetCurrentFolders(), TArray<RowHandle>({ Fruits }));
			View->NavigateTo(Fixture->Root);
			View->NavigateToPath(TEXT("/Fruits/Missing"));
			TestEqual(TEXT("No navigation for a path with no row"), View->GetCurrentFolders(), TArray<RowHandle>({ Fixture->Root }));
		});

		It("Leaves the current location once the content source hides it", [this]()
		{
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->NavigateTo(Red);
			TestEqual(TEXT("The location before it is hidden"), View->GetCurrentFolders(), TArray<RowHandle>({ Red }));

			Storage->ChangeColumns(Fruits).AddZeroed<FHideRowFromUITag>().Commit();
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			TestEqual(TEXT("The root, above the hidden location of the path"), View->GetCurrentFolders(), TArray<RowHandle>({ Fixture->Root }));
		});

		It("MatchesAWholeFolderNameOfThePath", [this]()
		{
			// A word with "+" matches a whole name, as "+Props" finds the items of the folder Props in SAssetView
			const TedsContentBrowser::Private::FRowSearchText RowText{ .Name = TEXT("Chair"), .Path = TEXT("/Props/Chair") };
			TestTrue(TEXT("A folder name of the path"), TedsContentBrowser::Private::FRowTextSearch(TEXT("+Props"), /*bInSearchesPaths=*/ true).Matches(RowText));
			TestFalse(TEXT("A part of a folder name"), TedsContentBrowser::Private::FRowTextSearch(TEXT("+Prop"), /*bInSearchesPaths=*/ true).Matches(RowText));
			TestFalse(TEXT("No folder name without the search of the paths"), TedsContentBrowser::Private::FRowTextSearch(TEXT("+Props"), /*bInSearchesPaths=*/ false).Matches(RowText));
		});

		It("SearchesNoRowOutsideTheRoot", [this]()
		{
			// The search of all the levels from the root has no DescendantOf condition, so the rows of the query outside the root leave
			// in the filter of the listed rows
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Outside = Fixture->AddFolder(TEXT("Outside"), InvalidRowHandle);
			Fixture->AddItem(TEXT("Apple_Outside"), Outside);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The row below the root only"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("KeepsTheLastRowsUntilTheNewSearchEnds", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			UpdateShownRows(*View);
			// A changed search shows the rows of the last one, not an empty list, until the new search and its sort end. A search which
			// reads its rows on worker threads can end in its first update
			View->Search->SetSearchText(FText::FromString(TEXT("Pear")));
			const TArray<RowHandle> StartRows = GetShownRows(*View);
			TestTrue(TEXT("The last rows, or the rows of the ended search, while the search starts"),
				StartRows == TArray<RowHandle>({ Apple, Pear }) || StartRows == TArray<RowHandle>({ Pear }));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the new search once it ends"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
		});

		It("SearchesManyRowsOnWorkerThreadsWhileTheyChange", [this]()
		{
			// Enough rows for the search to read and test them on worker threads, which share the paths of the folders. Each round
			// renames and moves rows, then the rows which the view shows must be those of a search from scratch
			constexpr int32 NumFolders = 200;
			constexpr int32 NumItemsPerFolder = 100;
			TArray<RowHandle> Folders;
			TArray<RowHandle> Items;
			for (int32 FolderIndex = 0; FolderIndex < NumFolders; ++FolderIndex)
			{
				Folders.Add(Fixture->AddFolder(*FString::Printf(TEXT("Folder_%d"), FolderIndex), Fixture->Root));
				for (int32 ItemIndex = 0; ItemIndex < NumItemsPerFolder; ++ItemIndex)
				{
					Items.Add(Fixture->AddItem(*FString::Printf(TEXT("Item_%d_%d"), FolderIndex, ItemIndex), Folders.Last()));
				}
			}
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			UpdateShownRows(*View);

			auto Rename = [this](RowHandle Row, const FString& Label)
			{
				Storage->GetColumn<FTypedElementLabelColumn>(Row)->Label = Label;
			};
			// The items which the view shows, and those which match Matches by their name or the name of their folder
			auto GetShownItems = [this, &View]()
			{
				TSet<RowHandle> Shown;
				for (const RowHandle Row : GetShownRows(*View))
				{
					if (!Storage->HasColumns<FFolderTag>(Row))
					{
						Shown.Add(Row);
					}
				}
				return Shown;
			};
			auto FindMatchingItems = [this, &Items](TFunctionRef<bool(const FString& Name, const FString& FolderName)> Matches)
			{
				TSet<RowHandle> Matching;
				for (const RowHandle Item : Items)
				{
					const FString FolderName = Fixture->GetLabel(Storage->GetRelationObject(Fixture->GetRelation(), Item)).ToString();
					if (Matches(Fixture->GetLabel(Item).ToString(), FolderName))
					{
						Matching.Add(Item);
					}
				}
				return Matching;
			};
			auto MatchesZ = [](const TCHAR* Word)
			{
				return [Word](const FString& Name, const FString& FolderName)
				{
					return Name.Contains(Word) || FolderName.Contains(Word);
				};
			};

			FRandomStream Random(1234);
			auto ChangeRows = [&](int32 Round)
			{
				TArray<RowHandle> Changed;
				for (int32 Index = 0; Index < 300; ++Index)
				{
					const RowHandle Item = Items[Random.RandHelper(Items.Num())];
					const int32 Kind = Random.RandHelper(3);
					Rename(Item, Kind == 0 ? FString::Printf(TEXT("zz_%d_%d"), Round, Index)
						: Kind == 1 ? FString(TEXT("Apple"))
						: FString::Printf(TEXT("Item_r%d_%d"), Round, Index));
					Changed.Add(Item);
				}
				for (int32 Index = 0; Index < 20; ++Index)
				{
					const RowHandle Item = Items[Random.RandHelper(Items.Num())];
					Fixture->MoveRow(Item, Folders[Random.RandHelper(Folders.Num())]);
					Changed.Add(Item);
				}
				// A renamed folder changes the path of every row below it
				for (int32 Index = 0; Index < 5; ++Index)
				{
					const RowHandle Folder = Folders[Random.RandHelper(Folders.Num())];
					Rename(Folder, Random.RandHelper(2) == 0 ? FString::Printf(TEXT("Folder_zz_%d_%d"), Round, Index) : FString::Printf(TEXT("Folder_r%d_%d"), Round, Index));
					Changed.Add(Folder);
				}
				ContentSource->OnItemsChanged().Broadcast(Changed);
			};

			for (int32 Round = 0; Round < 6; ++Round)
			{
				// A search, then one which refines it, then a badge alone, which tests the rows on worker threads too
				// The rows change while the search of z and the badge can still run, and once the search of zz ends
				View->Search->SetSearchText(FText::FromString(TEXT("z")));
				UpdateShownRowsOnce(*View);
				ChangeRows(Round * 3);
				UpdateShownRows(*View);
				const TSet<RowHandle> ShownZ = GetShownItems();
				const TSet<RowHandle> MatchingZ = FindMatchingItems(MatchesZ(TEXT("z")));
				TestEqual(FString::Printf(TEXT("Round %d: the shown rows of z which do not match"), Round), ShownZ.Difference(MatchingZ).Num(), 0);
				TestEqual(FString::Printf(TEXT("Round %d: the matching rows of z which are not shown"), Round), MatchingZ.Difference(ShownZ).Num(), 0);

				View->Search->SetSearchText(FText::FromString(TEXT("zz")));
				UpdateShownRows(*View);
				ChangeRows(Round * 3 + 1);
				UpdateShownRows(*View);
				const TSet<RowHandle> ShownZz = GetShownItems();
				const TSet<RowHandle> MatchingZz = FindMatchingItems(MatchesZ(TEXT("zz")));
				TestEqual(FString::Printf(TEXT("Round %d: the shown rows of zz which do not match"), Round), ShownZz.Difference(MatchingZz).Num(), 0);
				TestEqual(FString::Printf(TEXT("Round %d: the matching rows of zz which are not shown"), Round), MatchingZz.Difference(ShownZz).Num(), 0);

				View->Search->SetSearchText(FText::GetEmpty());
				View->Search->AddSearchBadge(TEXT("food:Apple"));
				UpdateShownRowsOnce(*View);
				ChangeRows(Round * 3 + 2);
				UpdateShownRows(*View);
				const TSet<RowHandle> ShownApples = GetShownItems();
				const TSet<RowHandle> Apples = FindMatchingItems([](const FString& Name, const FString&) { return Name.Equals(TEXT("Apple"), ESearchCase::IgnoreCase); });
				TestEqual(FString::Printf(TEXT("Round %d: the shown rows of the badge which do not pass it"), Round), ShownApples.Difference(Apples).Num(), 0);
				TestEqual(FString::Printf(TEXT("Round %d: the rows which pass the badge and are not shown"), Round), Apples.Difference(ShownApples).Num(), 0);
				View->Search->RemoveSearchBadge(0);
			}
		});
	});

	Describe("SearchBadges", [this]()
	{
		It("KeepsTheBadgesWhichDoNotFitOnOneLineInTheOverflowButton", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchBox> SearchBox = GetSearchBox(*View);
			if (!TestValid(TEXT("The view has a search box"), SearchBox))
			{
				return;
			}
			SearchBox->SlatePrepass(1.f);
			const float EmptyWidth = SearchBox->GetDesiredSize().X;
			TArray<TedsContentBrowser::Private::FSearchBoxBadge> Badges;
			for (const TCHAR* Query : { TEXT("food:Apple"), TEXT("food:Beet"), TEXT("food:Corn"), TEXT("food:Durian"), TEXT("food:Eggplant") })
			{
				Badges.Add({ .Query = Query, .bIsActive = true });
			}
			SearchBox->SetBadges(MoveTemp(Badges));
			SearchBox->SlatePrepass(1.f);
			TestEqual(TEXT("The badges don't widen the search box"), SearchBox->GetDesiredSize().X, EmptyWidth);

			TickWidgetTree(SearchBox.ToSharedRef(), FGeometry::MakeRoot(FVector2f(2000.f, 24.f), FSlateLayoutTransform()));
			TestEqual(TEXT("Every badge fits on a wide line"), SearchBox->GetNumHiddenBadges(), 0);

			TickWidgetTree(SearchBox.ToSharedRef(), FGeometry::MakeRoot(FVector2f(250.f, 24.f), FSlateLayoutTransform()));
			const int32 NumHidden = SearchBox->GetNumHiddenBadges();
			TestTrue(TEXT("Some badges don't fit on a narrow line"), NumHidden > 0 && NumHidden <= 5);
			TestTrue(TEXT("The overflow button shows their number"), GetVisibleTexts(SearchBox).Contains(FString::Printf(TEXT("+%d"), NumHidden)));
		});

		It("KeepsThePillRowAsTallAsItsPills", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel> SearchPanel = GetSearchPanel(*View);
			if (!TestTrue(TEXT("The view has a pill row"), SearchPanel && SearchPanel->PillBar && SearchPanel->PillBar->PillWrapBox))
			{
				return;
			}
			// The geometry of the pill row after frames of the search panel at Width: tick, prepass, then paint, which records the sizes
			// that the toolbar reads to wrap its sections
			auto LayOut = [&SearchPanel](float Width)
			{
				for (int32 Frame = 0; Frame < 8; ++Frame)
				{
					const FVector2f Size(Width, FMath::Max(SearchPanel->GetDesiredSize().Y, 1.f));
					const FGeometry Geometry = FGeometry::MakeRoot(Size, FSlateLayoutTransform());
					TickWidgetTree(SearchPanel.ToSharedRef(), Geometry);
					SearchPanel->SlatePrepass(1.f);
					const TSharedRef<SWindow> Window = SNew(SWindow).ClientSize(Size);
					FSlateWindowElementList Elements(Window);
					FHittestGrid HittestGrid;
					const FPaintArgs Args(nullptr, HittestGrid, FVector2f::ZeroVector, FPlatformTime::Seconds(), 0.f);
					SearchPanel->Paint(Args, Geometry, FSlateRect(FVector2f::ZeroVector, Size), Elements, 0, FWidgetStyle(), true);
				}
				return TOptional<FGeometry>(SearchPanel->PillBar->GetTickSpaceGeometry());
			};
			const TArray<float> Widths = { 880.f, 2000.f, 500.f, 880.f, 1100.f, 1200.f, 1300.f, 1400.f, 1500.f, 1600.f, 1700.f, 1800.f };
			// The widths of the search box and of its buttons, which gain the Save button with a search
			auto GetSearchWidths = [&SearchPanel]()
			{
				return FVector2f(SearchPanel->SearchBox->GetTickSpaceGeometry().GetLocalSize().X, SearchPanel->SearchButtons->GetTickSpaceGeometry().GetLocalSize().X);
			};
			TMap<float, FVector2f> SearchWidths;
			for (const float Width : Widths)
			{
				LayOut(Width);
				SearchWidths.Add(Width, GetSearchWidths());
			}
			// The pills come one at a time in a view already laid out, as the filter menu adds them
			LayOut(880.f);
			for (const TCHAR* Query : { TEXT("food:Apple"), TEXT("food:Beet"), TEXT("food:Corn"), TEXT("food:Durian"), TEXT("food:Eggplant"),
				TEXT("kind:item"), TEXT("kind:folder"), TEXT("not(food:Fig)"), TEXT("not(food:Grape)"), TEXT("food:Huckleberry") })
			{
				View->Search->AddSearchBadge(Query);
				LayOut(880.f);
			}
			for (const float Width : Widths)
			{
				const TOptional<FGeometry> PillRow = LayOut(Width);
				// At its maximum width the search box keeps it, or else gives the Save button its width only
				const FVector2f Before = SearchWidths[Width];
				const FVector2f After = GetSearchWidths();
				const bool bWasAtMaxWidth = Before.X + 4.f >= 640.f;
				TestTrue(FString::Printf(TEXT("%.0f px: the search box keeps its width, %.0f, with pills %.0f"), Width, Before.X, After.X),
					bWasAtMaxWidth ? FMath::IsNearlyEqual(After.X, Before.X, 1.f) : FMath::IsNearlyEqual(After.X + After.Y, Before.X + Before.Y, 1.f));
				if (!TestTrue(FString::Printf(TEXT("%.0f px: the pill row shows"), Width), PillRow.IsSet()))
				{
					continue;
				}
				const float PillsHeight = SearchPanel->PillBar->PillWrapBox->GetDesiredSize().Y;
				AddInfo(FString::Printf(TEXT("%.0f px: pill row %.0f x %.0f (%s, one line %.0f), pills %.0f high, panel %.0f high"), Width,
					PillRow->GetLocalSize().X, PillRow->GetLocalSize().Y, SearchPanel->bPillsInline ? TEXT("inline") : TEXT("below"),
					SearchPanel->PillBar->GetOneLineWidth(), PillsHeight, SearchPanel->GetDesiredSize().Y));
				TestTrue(FString::Printf(TEXT("%.0f px: the pill row is as tall as its pills"), Width), FMath::IsNearlyEqual(PillRow->GetLocalSize().Y, PillsHeight, 1.f));
				if (SearchPanel->bPillsInline)
				{
					TestTrue(FString::Printf(TEXT("%.0f px: the pills on the search line keep one line"), Width),
						PillRow->GetLocalSize().X + 1.f >= SearchPanel->PillBar->GetOneLineWidth());
					TestTrue(FString::Printf(TEXT("%.0f px: the pills stay inside the panel"), Width),
						PillRow->GetAbsolutePosition().X + PillRow->GetLocalSize().X <= Width + 1.f);
				}
				TestTrue(FString::Printf(TEXT("%.0f px: the panel is no taller than the search line and the pills"), Width),
					SearchPanel->GetDesiredSize().Y <= SearchPanel->SearchBox->GetDesiredSize().Y + PillsHeight + 16.f);
			}
		});

		It("ShowsTheRowsWhichPassOneBadgeOfEachKey", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Corn = Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the root with no badge"), GetShownRows(*View), TArray<RowHandle>({ Fruits, Beet, Corn }));

			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("food:Beet"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of one badge of the key or the other, from every level"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			View->Search->AddSearchBadge(TEXT("kind:folder"));
			UpdateShownRows(*View);
			TestTrue(TEXT("No row passes a badge of each key"), GetShownRows(*View).IsEmpty());
		});

		It("ReplacesTheBadgesWhichAreOnAndKeepsTheBadgesWhichAreOff", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("food:Beet"));
			View->Search->AddSearchBadge(TEXT("kind:item"));
			View->Search->ToggleSearchBadge(1);
			TestEqual(TEXT("The badges which are on"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));

			// The filter menu of a content source sets the badges which are on, as GetActiveSearchBadgeQueries gives them
			View->Search->SetActiveSearchBadges(TArray<FString>({ TEXT("not(food:Apple)"), TEXT("food:Corn") }));
			TestEqual(TEXT("A changed badge keeps its place, a badge which is off stays, and a new badge comes last"), View->Search->GetSearchBadgeQueries(),
				TArray<FString>({ TEXT("not(food:Apple)"), TEXT("food:Beet"), TEXT("food:Corn") }));
			TestTrue(TEXT("The badge which is off stays off"), View->Search->GetSearchBadges().IsValidIndex(1) && !View->Search->GetSearchBadges()[1].bIsActive);

			View->Search->SetActiveSearchBadges(TArray<FString>({ TEXT("food:Beet") }));
			TestEqual(TEXT("A query of a badge which is off turns the badge on"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("food:Beet") }));
		});

		It("HidesTheRowsOfANotBadgeInTheCurrentFolderOnly", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Corn = Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			// A badge which only hides rows keeps the rows of the current folder
			View->Search->AddSearchBadge(TEXT("not(food:Beet)"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the root without Beet"), GetShownRows(*View), TArray<RowHandle>({ Fruits, Corn }));

			// A badge which shows rows lists the rows of every level, and the hiding badge applies to them
			View->Search->AddSearchBadge(TEXT("kind:item"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of every level without Beet"), GetShownRows(*View), TArray<RowHandle>({ Apple, Corn }));
		});

		It("ShowsTheRowsOfTheBadgesWhichAreOnOnly", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("not(food:Beet)"));
			View->Search->ToggleSearchBadge(0);
			UpdateShownRows(*View);
			TestEqual(TEXT("A hiding badge which is on keeps the rows of the current folder"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			View->Search->ToggleSearchBadge(1);
			UpdateShownRows(*View);
			TestEqual(TEXT("No badge is on"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			// A typed query of a badge which is off turns the badge on
			View->Search->SetSearchText(FText::FromString(TEXT("food:apple ")));
			TestTrue(TEXT("The typed badge is on"), View->Search->GetSearchBadges().IsValidIndex(0) && View->Search->GetSearchBadges()[0].bIsActive);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the typed badge"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("TurnsABadgeIntoANotBadgeWhenTheNotQueryIsTyped", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->SetSearchText(FText::FromString(TEXT("not(food:Apple) ")));
			TestEqual(TEXT("The badge which hides its rows"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Apple)") }));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows without Apple"), GetShownRows(*View), TArray<RowHandle>({ Beet }));
		});

		It("ShowsEachEqualSignAsAColonAndEachNotEqualSignAsANotBadge", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food=Apple food==Beet kind!=folder food!:Corn ")));
			TestEqual(TEXT("The badges of the signs of the Content Browser"), GetBadgeQueries(*View),
				TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet"), TEXT("not(kind:folder)"), TEXT("not(food:Corn)") }));
			View->Search->SetSearchText(FText::FromString(TEXT("not(kind!=folder) ")));
			TestEqual(TEXT("The badge of a not query with a not equal sign"), GetBadgeQueries(*View),
				TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet"), TEXT("kind:folder"), TEXT("not(food:Corn)") }));
		});

		It("Reads the + mark of a value as a match of the whole value", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food=+Apple ")));
			TestEqualStringsSensitive(TEXT("The badge of the whole value"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple") }));
		});

		It("Reads the - mark of a value as a test for a different value", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food=-Beet ")));
			TestEqualStringsSensitive(TEXT("The badge which hides the rows of the value"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Beet)") }));
		});

		It("Keeps a badge value which starts with a plus through its saved query", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The first plus marks the whole value, so the value is +Apple
			View->Search->AddSearchBadge(TEXT("food:++Apple"));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchBadges(View->Search->GetSearchBadgeQueries(), {});
			TestEqualStringsSensitive(TEXT("The saved query shows the same badge"), GetBadgeQueries(*OtherView), TArray<FString>({ TEXT("food:++Apple") }));
		});

		It("Keeps a badge value with the ... mark of a part through its saved query", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The plus marks the whole value, so the value is Apple...
			View->Search->SetSearchText(FText::FromString(TEXT("food:+Apple... ")));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchBadges(View->Search->GetSearchBadgeQueries(), {});
			TestEqualStringsSensitive(TEXT("The saved query shows the same badge"), GetBadgeQueries(*OtherView), TArray<FString>({ TEXT("food:+Apple...") }));
		});

		It("Keeps a value which starts with two minus marks in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:--Beet ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food:--Beet ")));
		});

		It("Keeps a value with the ... mark of a part in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food=App... ")));
			TestTrue(TEXT("No badge for a part of a value"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The part of a value stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food=App... ")));
		});

		It("Makes a badge of a query with an equal sign only for a value which the content source makes a filter of", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("Type=item ")));
			TestEqualStringsSensitive(TEXT("The badge of the query key for an equal sign"), GetBadgeQueries(*View), TArray<FString>({ TEXT("type:item") }));
			View->Search->SetSearchBadges({}, {});
			View->Search->SetSearchText(FText::FromString(TEXT("Type=folder ")));
			TestTrue(TEXT("No badge for a value which the content source makes no filter of"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The test of the Type column stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("Type=folder ")));
		});

		It("KeepsAQueryOfNoKeyAsSearchText", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("color:red ")));
			TestEqual(TEXT("A query of no key of the content source stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("color:red ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
		});

		It("KeepsAQueryInQuotesAsSearchText", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("\"red kind:item apple\" food:Beet ")));
			TestEqual(TEXT("The badge of the query after the quotes"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Beet") }));
			TestEqual(TEXT("The query in quotes stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("\"red kind:item apple\" ")));
		});

		It("KeepsAQueryInParenthesesAsSearchText", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(apple OR kind:item OR beet) not(food:Corn) ")));
			TestEqual(TEXT("Only the badge outside the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Corn)") }));
			TestEqual(TEXT("The group stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("(apple OR kind:item OR beet) ")));
		});

		It("Makes a badge of a query in brackets on either side of an OR", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("apple OR (kind:item) ")));
			TestEqualStringsSensitive(TEXT("The badge of the query after the OR"), GetBadgeQueries(*View), TArray<FString>({ TEXT("kind:item") }));
			TestEqualSensitive(TEXT("The word before the OR stays"), View->Search->GetSearchText().ToString().TrimStartAndEnd(), FString(TEXT("apple")));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(TEXT("(kind:item) OR apple ")));
			TestEqualStringsSensitive(TEXT("The badge of the query before the OR"), GetBadgeQueries(*OtherView), TArray<FString>({ TEXT("kind:item") }));
			TestEqualSensitive(TEXT("The word after the OR stays"), OtherView->Search->GetSearchText().ToString().TrimStartAndEnd(), FString(TEXT("apple")));
		});

		It("Keeps a group joined by OR after a NOT in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("NOT (food:Apple OR food:Beet) ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The NOT and the group stay in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("NOT (food:Apple OR food:Beet) ")));
		});

		It("Makes a badge of each query in brackets joined by AND", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food=Apple ) AND (kind:'item') ")));
			TestEqualStringsSensitive(TEXT("A badge for the query in the brackets and for the quoted value"), GetBadgeQueries(*View),
				TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
			TestTrue(TEXT("The brackets and the AND go with the badges"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Makes a badge of each query of one key in a group joined by OR", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(apple) AND (food:'Apple' OR food:'Beet') ")));
			TestEqualStringsSensitive(TEXT("A badge for each query of the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));
			TestEqualSensitive(TEXT("The group and the AND go with the badges"), View->Search->GetSearchText().ToString().TrimStartAndEnd(), FString(TEXT("(apple)")));
		});

		It("Saves the badges of one key of a dynamic collection as one group joined by OR", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:Apple kind:item food:Beet not(food:Corn) ")));
			const FString Query = View->MakeDynamicCollectionQuery();
			TestEqualSensitive(TEXT("The badges of one key in one group"), Query, FString(TEXT("(food:Apple OR food:Beet) kind:item not(food:Corn)")));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(Query + TEXT(" ")));
			TestEqualStringsSensitive(TEXT("The saved search shows the same badges"), GetBadgeQueries(*OtherView),
				TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet"), TEXT("kind:item"), TEXT("not(food:Corn)") }));
		});

		It("Saves a badge value with a space in quotes", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"Red Apple\" ")));
			const FString Query = View->MakeDynamicCollectionQuery();
			TestEqualSensitive(TEXT("The value in quotes"), Query, FString(TEXT("food:\"Red Apple\"")));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(Query + TEXT(" ")));
			const TArray<FString> Badges = GetBadgeQueries(*OtherView);
			if (TestEqual(TEXT("One badge"), Badges.Num(), 1))
			{
				TestEqualSensitive(TEXT("The saved search shows the badge of the whole value"), Badges[0], FString(TEXT("food:Red Apple")));
			}
		});

		It("Saves the badge values of a group with a bracket in quotes", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Red Apple"));
			View->Search->AddSearchBadge(TEXT("food:Apple(1)"));
			const FString Query = View->MakeDynamicCollectionQuery();
			TestEqualSensitive(TEXT("The values in quotes"), Query, FString(TEXT("(food:\"Red Apple\" OR food:\"Apple(1)\")")));
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(Query + TEXT(" ")));
			TestEqualStringsSensitive(TEXT("The saved search shows the same badges"), GetBadgeQueries(*OtherView), TArray<FString>({ TEXT("food:Red Apple"), TEXT("food:Apple(1)") }));
		});

		It("Saves badge values with a quote or a starting plus as the same badges", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Bob's"));
			// The first plus marks the whole value, so the value is +Apple
			View->Search->AddSearchBadge(TEXT("food:++Apple"));
			const FString Query = View->MakeDynamicCollectionQuery();
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(Query + TEXT(" ")));
			TestEqualStringsSensitive(TEXT("The saved search shows the same badges"), GetBadgeQueries(*OtherView), GetBadgeQueries(*View));
			TestTrue(TEXT("No search text"), OtherView->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Saves badge values with an operator of the search, or with a space and a mark, as the same badges", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Salt|Pepper"));
			View->Search->AddSearchBadge(TEXT("food:Salt&Pepper"));
			// The first plus marks the whole value, so the values are +Red Apple and Red Apple...
			View->Search->AddSearchBadge(TEXT("food:++Red Apple"));
			View->Search->AddSearchBadge(TEXT("food:+Red Apple..."));
			const FString Query = View->MakeDynamicCollectionQuery();
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(Query + TEXT(" ")));
			TestEqualStringsSensitive(TEXT("The saved search shows the same badges"), GetBadgeQueries(*OtherView), GetBadgeQueries(*View));
			TestTrue(TEXT("No search text"), OtherView->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Makes a badge of each query of one key in a group joined by ||", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:Apple || food:Beet) ")));
			TestEqualStringsSensitive(TEXT("A badge for each query of the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));
		});

		It("Keeps a group of queries of two keys in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:Apple OR kind:item) ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The group stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("(food:Apple OR kind:item) ")));
		});

		It("Keeps a group joined by OR with a query for a different value in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:Apple OR food!=Beet) ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The group stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("(food:Apple OR food!=Beet) ")));
		});

		It("Makes a badge of each quoted value with a space or a bracket inside brackets", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:\"Red Apple\" OR food:\"Apple(1)\") ")));
			TestEqualStringsSensitive(TEXT("A badge for each quoted value of the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Red Apple"), TEXT("food:Apple(1)") }));
			TestTrue(TEXT("The group goes with the badges"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			OtherView->Search->SetSearchText(FText::FromString(TEXT("(food:\"Red Apple\" ) ")));
			TestEqualStringsSensitive(TEXT("A badge for the quoted value in brackets"), GetBadgeQueries(*OtherView), TArray<FString>({ TEXT("food:Red Apple") }));
			TestTrue(TEXT("The brackets go with the badge"), OtherView->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Reads an escaped quote in a quoted value as a quote", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"A\\\"B\" ")));
			const TArray<FString> Badges = GetBadgeQueries(*View);
			if (TestEqual(TEXT("One badge"), Badges.Num(), 1))
			{
				TestEqualSensitive(TEXT("The badge value holds the quote without its backslash"), Badges[0], FString(TEXT("food:A\"B")));
			}
		});

		It("Makes a badge which hides its rows of a quoted value in a not", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("not(food:'Apple') ")));
			TestEqualStringsSensitive(TEXT("The badge which hides the rows of the value"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Apple)") }));
			TestTrue(TEXT("No search text"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Keeps a value which starts with a quoted minus in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"-Beet\" ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food:\"-Beet\" ")));
		});

		It("Keeps a value with quotes around a part of it in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:'Ap'ple ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food:'Ap'ple ")));
		});

		It("Keeps a quoted value with the + mark and the ... mark in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:+'Apple'... ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food:+'Apple'... ")));
		});

		It("Keeps a quoted value after the sign !== in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food!=='Apple' ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food!=='Apple' ")));
		});

		It("Keeps a value in brackets which starts with a quoted minus in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:\"-Beet\") ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("(food:\"-Beet\") ")));
		});

		It("Makes a badge of a quoted value with the ... mark of a part", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"Apple...\" ")));
			TestEqualStringsSensitive(TEXT("The badge of the value Apple..."), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:+Apple...") }));
		});

		It("Makes a badge of a quoted value which starts with a plus", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"+Apple\" ")));
			TestEqualStringsSensitive(TEXT("The badge of the value +Apple"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:++Apple") }));
		});

		It("Makes a badge of a quoted value with an operator of the search", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:\"Salt|Pepper\" ")));
			TestEqualStringsSensitive(TEXT("The badge of the value Salt|Pepper"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Salt|Pepper") }));
		});

		It("Keeps a query with an operator of the search out of quotes in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:Apple||kind:item ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			TestEqualSensitive(TEXT("The word stays in the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("food:Apple||kind:item ")));
		});

		It("Makes a badge which hides its rows of a quoted value after the - mark", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:-\"Red Apple\" ")));
			TestEqualStringsSensitive(TEXT("The badge which hides the rows of the value"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Red Apple)") }));
		});

		It("Makes a badge of a quoted value with brackets inside brackets", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:\"Apple(1)\") ")));
			TestEqualStringsSensitive(TEXT("The badge of the value Apple(1)"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple(1)") }));
			TestTrue(TEXT("The brackets go with the badge"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Makes a badge of a query in brackets with spaces inside the brackets", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("( food:Apple ) ")));
			TestEqualStringsSensitive(TEXT("The badge of the query"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple") }));
			TestTrue(TEXT("The brackets go with the badge"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Keeps a query in brackets with a bracket inside in the search text with or without a space before the closing bracket", [this]()
		{
			for (const TCHAR* Text : { TEXT("(not(food:Apple)) "), TEXT("(not(food:Apple) ) ") })
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
				View->Search->SetSearchText(FText::FromString(Text));
				TestTrue(FString::Printf(TEXT("No badge for %s"), Text), GetBadgeQueries(*View).IsEmpty());
				TestEqualSensitive(FString::Printf(TEXT("The search text of %s"), Text), View->Search->GetSearchText().ToString(), FString(Text));
			}
		});

		It("Makes a badge of each query of one key in a group with spaces inside the brackets", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("( food:Apple OR food:Beet ) ")));
			TestEqualStringsSensitive(TEXT("A badge for each query of the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));
			TestTrue(TEXT("The group goes with the badges"), View->Search->GetSearchText().ToString().TrimStartAndEnd().IsEmpty());
		});

		It("Makes a badge of each query of a group with a quoted value which ends with a backslash and a space", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The evaluator reads a backslash before a space as a part of the value, so the quote after the space closes the value
			View->Search->SetSearchText(FText::FromString(TEXT("(food:\"Apple\\ \" OR food:Beet) ")));
			TestEqualStringsSensitive(TEXT("A badge for each query of the group"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple\\ "), TEXT("food:Beet") }));
		});

		It("Keeps two bracketed queries joined with no space in the search text", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("(food:Apple)OR(food:Beet) ")));
			TestTrue(TEXT("No badge"), GetBadgeQueries(*View).IsEmpty());
			View->Search->SetSearchText(FText::FromString(TEXT("(food:Apple OR food:Beet)AND(kind:item) ")));
			TestTrue(TEXT("No badge of a group joined to a query with no space"), GetBadgeQueries(*View).IsEmpty());
		});

		It("KeepsTheSpacesOfTheSearchTextAndDropsTheOperatorOfABadge", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("\"red  apple\" food:Beet OR kind:item ")));
			TestEqual(TEXT("The badges of both queries"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Beet"), TEXT("kind:item") }));
			TestEqual(TEXT("The quoted text keeps its two spaces, and the OR before a badge goes"),
				View->Search->GetSearchText().ToString(),
				FString(TEXT("\"red  apple\" ")));
			View->Search->SetSearchText(FText::FromString(TEXT("apple | kind:item ")));
			TestEqual(TEXT("The | before a badge goes, as the OR does"), View->Search->GetSearchText().ToString(), FString(TEXT("apple ")));
			View->Search->SetSearchText(FText::FromString(TEXT("apple or food:Beet ")));
			TestEqual(TEXT("A lower case or is a word of the search text"), View->Search->GetSearchText().ToString(), FString(TEXT("apple or ")));
		});

		It("MakesAHidingBadgeOfANotBeforeAQuery", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("apple NOT food:Beet ")));
			TestEqual(TEXT("The badge hides the rows of its query"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Beet)") }));
			TestEqual(TEXT("The NOT leaves with the query"), View->Search->GetSearchText().ToString(), FString(TEXT("apple ")));
		});

		It("ShowsNoErrorForATextBeforeAnOperatorAndAQueryBeingTyped", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("apple AND kind:")));
			TestTrue(TEXT("The search text has no error while the query is typed"), View->Search->GetSearchError().IsEmpty());
		});

		It("Filters by a word after the first NAME_SIZE characters of the search text", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// Each word "e" matches both items, so only the last word leaves Beet out
			FString Words;
			while (Words.Len() < NAME_SIZE)
			{
				Words += TEXT("e ");
			}
			View->Search->CommitSearchText(FText::FromString(Words + TEXT("Apple")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The item of the last word"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			TestTrue(TEXT("No error"), View->Search->GetSearchError().IsEmpty());
		});

		It("Refuses a search text longer than the length limit of the search", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			FString Words;
			while (Words.Len() <= TedsContentBrowser::Private::FRowTextSearch::MaxSearchLength)
			{
				Words += TEXT("e ");
			}
			View->Search->CommitSearchText(FText::FromString(Words));
			UpdateShownRows(*View);
			TestEqual(TEXT("No row"), GetShownRows(*View), TArray<RowHandle>());
			TestFalse(TEXT("The error of the long search"), View->Search->GetSearchError().IsEmpty());
		});

		It("Refuses a search text with a word of NAME_SIZE characters", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->CommitSearchText(FText::FromString(TEXT("Apple OR ") + FString::ChrN(NAME_SIZE, TEXT('a')) + TEXT("=Rock")));
			UpdateShownRows(*View);
			TestEqual(TEXT("No row"), GetShownRows(*View), TArray<RowHandle>());
			TestFalse(TEXT("The error of the long word"), View->Search->GetSearchError().IsEmpty());
		});

		It("Refuses a search text with a quoted key of NAME_SIZE characters with spaces", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The evaluator makes an FName of the quoted key, spaces included
			FString QuotedKey = TEXT("\"");
			while (QuotedKey.Len() <= NAME_SIZE)
			{
				QuotedKey += TEXT("a ");
			}
			View->Search->CommitSearchText(FText::FromString(TEXT("Apple OR ") + QuotedKey + TEXT("\"=Rock")));
			UpdateShownRows(*View);
			TestEqual(TEXT("No row"), GetShownRows(*View), TArray<RowHandle>());
			TestFalse(TEXT("The error of the long key"), View->Search->GetSearchError().IsEmpty());
		});

		It("Refuses a search text with brackets deeper than 32 brackets", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->CommitSearchText(FText::FromString(FString::ChrN(33, TEXT('(')) + TEXT("Apple") + FString::ChrN(33, TEXT(')'))));
			UpdateShownRows(*View);
			TestEqual(TEXT("No row"), GetShownRows(*View), TArray<RowHandle>());
			TestFalse(TEXT("The error of the deep brackets"), View->Search->GetSearchError().IsEmpty());
		});

		It("Lists the rows of a search text which an edit brings back within the limits of the search", [this]()
		{
			const FString Name = TEXT("ApplePieWithCreamAndSugarOnTop01");
			const RowHandle Pie = Fixture->AddItem(*Name, Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// Each word of the long text is in the words of the shorter text, so the shorter text reads as a narrower search
			FString LongText;
			while (LongText.Len() + Name.Len() + 1 <= TedsContentBrowser::Private::FRowTextSearch::MaxSearchLength)
			{
				LongText += Name + TEXT(" ");
			}
			LongText += FString::ChrN(TedsContentBrowser::Private::FRowTextSearch::MaxSearchLength + 1 - LongText.Len(), TEXT(' '));
			View->Search->CommitSearchText(FText::FromString(LongText));
			UpdateShownRows(*View);
			if (!TestEqual(TEXT("No row past the limit"), GetShownRows(*View), TArray<RowHandle>()))
			{
				return;
			}

			View->Search->CommitSearchText(FText::FromString(LongText.LeftChop(1)));
			UpdateShownRows(*View);
			TestEqual(TEXT("The item of the words"), GetShownRows(*View), TArray<RowHandle>({ Pie }));
		});

		It("Saves no search past the limits of the search as a dynamic collection", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->CommitSearchText(FText::FromString(TEXT("Apple OR ") + FString::ChrN(NAME_SIZE, TEXT('a')) + TEXT("=Rock")));
			TestEqualSensitive(TEXT("No search to save"), View->MakeDynamicCollectionQuery(), FString());
		});

		It("SavesTheBadgesAndShowsThemInTheNextView", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				View->Search->AddSearchBadge(TEXT("food:Apple"));
				View->Search->AddSearchBadge(TEXT("not(kind:folder)"));
				TestEqual(TEXT("The saved badges"), GetSavedArray(SettingsName, &FNavigableContentViewSavedSettings::SearchQueries),
					TArray<FString>({ TEXT("food:Apple"), TEXT("not(kind:folder)") }));
			}
			// A saved query of a key which the content source no longer has is dropped
			UNavigableContentViewSettings::Get()->Views.FindChecked(SettingsName).SearchQueries.Add(TEXT("color:red"));
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqual(TEXT("The badges of the next view"), GetBadgeQueries(*NextView), TArray<FString>({ TEXT("food:Apple"), TEXT("not(kind:folder)") }));
			UpdateShownRows(*NextView);
			TestEqual(TEXT("The rows of the badges of the next view"), GetShownRows(*NextView), TArray<RowHandle>({ Apple }));
		});

		It("SavesWhichBadgesAreOffAndShowsThemOffInTheNextView", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				View->Search->AddSearchBadge(TEXT("food:Apple"));
				View->Search->AddSearchBadge(TEXT("food:Beet"));
				View->Search->ToggleSearchBadge(1);
				TestEqual(TEXT("All the saved badges"), GetSavedArray(SettingsName, &FNavigableContentViewSavedSettings::SearchQueries),
					TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));
				TestEqual(TEXT("The saved badges which are off"), GetSavedArray(SettingsName, &FNavigableContentViewSavedSettings::InactiveSearchQueries),
					TArray<FString>({ TEXT("food:Beet") }));
			}
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			const TConstArrayView<TedsContentBrowser::Private::FSearchBadgeQuery> Badges = NextView->Search->GetSearchBadges();
			if (TestEqual(TEXT("The badges of the next view"), Badges.Num(), 2))
			{
				TestTrue(TEXT("The first badge is on"), Badges[0].bIsActive);
				TestFalse(TEXT("The second badge is off"), Badges[1].bIsActive);
			}
			TestEqual(TEXT("The pill row shows both badges"), GetBadgeQueries(*NextView), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));
			UpdateShownRows(*NextView);
			TestEqual(TEXT("The rows of the badge which is on"), GetShownRows(*NextView), TArray<RowHandle>({ Apple }));

			// With no InactiveSearchQueries, each badge is on
			UNavigableContentViewSettings::Get()->Views.FindChecked(SettingsName).InactiveSearchQueries.Reset();
			const TSharedRef<SNavigableContentView> OlderSettingsView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			UpdateShownRows(*OlderSettingsView);
			TestEqual(TEXT("The rows of both badges"), GetShownRows(*OlderSettingsView), TArray<RowHandle>({ Apple, Beet }));
		});
	});

	Describe("SearchPills", [this]()
	{
		It("AddsTheCheckedValuesOfTheBuilderAsAPillOnDoneOnly", [this]()
		{
			using TedsContentBrowser::Private::SContentSourceFilterPopover;
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			{
				const TSharedRef<SContentSourceFilterPopover> Builder = StaticCastSharedRef<SContentSourceFilterPopover>(
					TedsContentBrowser::Private::MakePillBuilder(View->Search.ToSharedRef(), TEXT("food")));
				TestEqual(TEXT("The values of the initial key"), Builder->GetShownValues(), TArray<FString>({ TEXT("Apple"), TEXT("Beet"), TEXT("Corn") }));
				Builder->ToggleValue(TEXT("food"), TEXT("Apple"), /*bExcludes*/ false);
				TestTrue(TEXT("A checked value adds no badge"), View->Search->GetSearchBadges().IsEmpty());
			}
			TestTrue(TEXT("A builder dismissed without Done adds no pill"), View->Search->GetSearchPills().IsEmpty());
			{
				const TSharedRef<SContentSourceFilterPopover> Builder = StaticCastSharedRef<SContentSourceFilterPopover>(
					TedsContentBrowser::Private::MakePillBuilder(View->Search.ToSharedRef(), FString()));
				Builder->Close();
			}
			TestTrue(TEXT("Done with no value checked adds no pill"), View->Search->GetSearchPills().IsEmpty());
			{
				const TSharedRef<SContentSourceFilterPopover> Builder = StaticCastSharedRef<SContentSourceFilterPopover>(
					TedsContentBrowser::Private::MakePillBuilder(View->Search.ToSharedRef(), FString()));
				Builder->ToggleValue(TEXT("food"), TEXT("Apple"), /*bExcludes*/ false);
				Builder->ToggleValue(TEXT("kind"), TEXT("item"), /*bExcludes*/ false);
				Builder->Close();
			}
			const TConstArrayView<TedsContentBrowser::Private::FSearchPill> Pills = View->Search->GetSearchPills();
			if (TestEqual(TEXT("Done adds one pill"), Pills.Num(), 1))
			{
				TestTrue(TEXT("The new pill is on"), Pills[0].bIsActive);
				TestEqual(TEXT("The checked values"), Pills[0].GetQueryTexts(), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
			}
			TestTrue(TEXT("The pill adds no badge"), View->Search->GetSearchBadges().IsEmpty());
		});

		It("ExcludesAValueWithAltClick", [this]()
		{
			using TedsContentBrowser::Private::SContentSourceFilterPopover;
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedRef<SContentSourceFilterPopover> Builder = StaticCastSharedRef<SContentSourceFilterPopover>(
				TedsContentBrowser::Private::MakePillBuilder(View->Search.ToSharedRef(), TEXT("food")));
			Builder->ToggleValue(TEXT("food"), TEXT("Beet"), /*bExcludes*/ true);
			TestTrue(TEXT("Alt+click excludes the value"), Builder->GetValueSign(TEXT("food"), TEXT("Beet")) == TOptional<bool>(true));
			Builder->ToggleValue(TEXT("food"), TEXT("Beet"), /*bExcludes*/ true);
			TestFalse(TEXT("A second Alt+click turns it off"), Builder->GetValueSign(TEXT("food"), TEXT("Beet")).IsSet());
			Builder->ToggleValue(TEXT("food"), TEXT("Apple"), /*bExcludes*/ false);
			Builder->ToggleValue(TEXT("food"), TEXT("Apple"), /*bExcludes*/ true);
			TestTrue(TEXT("Alt+click on a shown value excludes it"), Builder->GetValueSign(TEXT("food"), TEXT("Apple")) == TOptional<bool>(true));
			TestTrue(TEXT("An excluded value shows no check mark"), Builder->GetValueState(TEXT("food"), TEXT("Apple")) == ECheckBoxState::Unchecked);
			Builder->Close();

			const TConstArrayView<TedsContentBrowser::Private::FSearchPill> Pills = View->Search->GetSearchPills();
			if (TestEqual(TEXT("Done adds one pill"), Pills.Num(), 1))
			{
				TestEqual(TEXT("The pill hides the excluded value"), Pills[0].GetQueryTexts(), TArray<FString>({ TEXT("not(food:Apple)") }));
				TestEqual(TEXT("The label of an excluded value"), Pills[0].Name, FString(TEXT("food:not Apple")));
			}
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the current folder without Apple"), GetShownRows(*View), TArray<RowHandle>({ Beet }));
		});

		It("TogglesAPillAndShowsOnlyOnePill", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const int32 ApplePill = View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple") }));
			const int32 BeetPill = View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Beet") }));
			TestEqual(TEXT("No pill for queries which the content source doesn't know"), View->Search->AddSearchPill(TArray<FString>({ TEXT("color:red") })), INDEX_NONE);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of either active pill"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			View->Search->ToggleSearchPill(BeetPill);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the pill which is on"), GetShownRows(*View), TArray<RowHandle>({ Apple }));

			View->Search->ToggleSearchPill(BeetPill);
			View->Search->ShowOnlySearchPill(BeetPill);
			TestFalse(TEXT("Show only turns the other pill off"), View->Search->FindSearchPill(ApplePill)->bIsActive);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the only pill"), GetShownRows(*View), TArray<RowHandle>({ Beet }));

			View->Search->RemoveSearchPill(BeetPill);
			TestEqual(TEXT("One pill is left"), View->Search->GetSearchPills().Num(), 1);
		});

		It("CombinesTheActivePillsWithTheTypedBadges", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			Fixture->AddItem(TEXT("Corn"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple") }));
			View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Beet") }));
			View->Search->SetSearchText(FText::FromString(TEXT("not(food:Beet) ")));
			TestEqual(TEXT("The typed query is a badge"), GetBadgeQueries(*View), TArray<FString>({ TEXT("not(food:Beet)") }));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of a pill which the badges also show"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("LabelsAPillInVerseSyntax", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("Kind, specifier, type, then other keys"),
				View->Search->MakeSearchPillName(TArray<FString>({ TEXT("food:Apple"), TEXT("type:item"), TEXT("<size>:big"), TEXT("kind:item"), TEXT("food:Beet"), TEXT("not(food:Corn)") })),
				FString(TEXT("item<big> item food:Apple|Beet|not Corn")));
			TestEqual(TEXT("The types of two keys"), View->Search->MakeSearchPillName(TArray<FString>({ TEXT("type:mesh"), TEXT("asset:texture") })),
				FString(TEXT("mesh&texture")));
			TestEqual(TEXT("A path as it is"), View->Search->MakeSearchPillName(TArray<FString>({ TEXT("path:/Game"), TEXT("kind:class") })),
				FString(TEXT("class /Game")));

			const int32 PillId = View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
			const TedsContentBrowser::Private::FSearchPill* Pill = View->Search->FindSearchPill(PillId);
			if (TestNotNull(TEXT("The pill"), Pill))
			{
				TestEqual(TEXT("The pill takes the generated label"), Pill->Name, FString(TEXT("item food:Apple")));
			}
			View->Search->EditSearchPill(PillId, TArray<FString>({ TEXT("food:Beet") }));
			Pill = View->Search->FindSearchPill(PillId);
			if (TestNotNull(TEXT("The edited pill"), Pill))
			{
				TestEqual(TEXT("An edit makes the label again"), Pill->Name, FString(TEXT("food:Beet")));
			}
		});

		It("SavesThePillsAndLoadsThemInTheNextView", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
				const int32 HidingPill = View->Search->AddSearchPill(TArray<FString>({ TEXT("not(food:Beet)") }));
				View->Search->ToggleSearchPill(HidingPill);
				const FNavigableContentViewSavedSettings* Saved = UNavigableContentViewSettings::Get()->Views.Find(SettingsName);
				if (TestNotNull(TEXT("The saved settings"), Saved) && TestEqual(TEXT("The saved pills"), Saved->SearchPills.Num(), 2))
				{
					TestEqual(TEXT("The queries of the first pill"), Saved->SearchPills[0].Queries, TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
					TestTrue(TEXT("The first pill is on"), Saved->SearchPills[0].bIsActive);
					TestFalse(TEXT("The second pill is off"), Saved->SearchPills[1].bIsActive);
				}
			}
			// A saved pill of a key which the content source no longer has is dropped
			FNavigableContentViewSearchPill& UnknownPill = UNavigableContentViewSettings::Get()->Views.FindChecked(SettingsName).SearchPills.AddDefaulted_GetRef();
			UnknownPill.Queries = { TEXT("color:red") };
			UnknownPill.bIsActive = true;
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			const TConstArrayView<TedsContentBrowser::Private::FSearchPill> Pills = NextView->Search->GetSearchPills();
			if (TestEqual(TEXT("The pills of the next view"), Pills.Num(), 2))
			{
				TestEqual(TEXT("The first pill"), Pills[0].GetQueryTexts(), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
				TestTrue(TEXT("The first pill is on"), Pills[0].bIsActive);
				TestEqual(TEXT("The second pill"), Pills[1].GetQueryTexts(), TArray<FString>({ TEXT("not(food:Beet)") }));
				TestFalse(TEXT("The second pill is off"), Pills[1].bIsActive);
				TestEqual(TEXT("The label comes from the queries"), Pills[0].Name, FString(TEXT("item food:Apple")));
			}
		});

		It("ShowsThePillsInTheSearchRowOrInTheFiltersPanel", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceSearchPanel> SearchPanel = GetSearchPanel(*View);
			if (!TestTrue(TEXT("The view has a search panel"), SearchPanel.IsValid()))
			{
				return;
			}
			TestFalse(TEXT("No pill to show"), SearchPanel->ShowsPills());
			View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Apple") }));
			TestTrue(TEXT("The search row shows the pill"), SearchPanel->ShowsPills());
			ShowFiltersPanel(*View);
			TestFalse(TEXT("The Filters panel shows the pill instead"), SearchPanel->ShowsPills());
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel> FiltersPanel = GetFiltersPanel(*View);
			if (TestTrue(TEXT("The view has a Filters panel"), FiltersPanel.IsValid()))
			{
				TestTrue(TEXT("The Filters panel shows the label of the pill"), GetVisibleTexts(FiltersPanel).Contains(TEXT("food:Apple")));
			}
		});
	});

	Describe("FiltersPanel", [this]()
	{
		It("ShowsTheFiltersInThePanelInsteadOfAsBadges", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("kind:item"));
			TestFalse(TEXT("The Filters panel is hidden by default"), View->ShowsFiltersPanel());
			TestEqual(TEXT("The badges while the panel is hidden"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));

			ShowFiltersPanel(*View);
			TestTrue(TEXT("The Filters panel shows"), View->ShowsFiltersPanel());
			TestTrue(TEXT("No badge while the panel shows the filters"), GetBadgeQueries(*View).IsEmpty());
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel> FiltersPanel = GetFiltersPanel(*View);
			if (TestTrue(TEXT("The view has a Filters panel"), FiltersPanel.IsValid()))
			{
				TestEqual(TEXT("The filters of the panel"), FiltersPanel->GetFilterQueries(), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
			}

			ShowFiltersPanel(*View, false);
			TestEqual(TEXT("The badges come back with the panel hidden"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
		});

		It("ShowsTheBadgesWhichAreOffInThePillRow", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("food:Beet"));
			View->Search->AddSearchBadge(TEXT("kind:item"));
			View->Search->ToggleSearchBadge(0);
			TestEqual(TEXT("Every badge, the one which is off included"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet"), TEXT("kind:item") }));
			View->Search->RemoveSearchBadge(1);
			TestEqual(TEXT("The badge removed leaves the row"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple"), TEXT("kind:item") }));
		});

		It("ListsThePinnedFiltersThenTheOtherBadges", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			ShowFiltersPanel(*View);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel> FiltersPanel = GetFiltersPanel(*View);
			if (!TestTrue(TEXT("The view has a Filters panel"), FiltersPanel.IsValid()))
			{
				return;
			}
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->PinFilter(TEXT("not(kind:item)"));
			TestEqual(TEXT("The pinned query has no not()"), TArray<FString>(View->GetPinnedQueries()), TArray<FString>({ TEXT("kind:item") }));
			TestEqual(TEXT("The pinned filter first, then the other badge"), FiltersPanel->GetFilterQueries(), TArray<FString>({ TEXT("kind:item"), TEXT("food:Apple") }));
			TestEqual(TEXT("Pinning doesn't turn the filter on"), View->Search->GetSearchBadgeQueries(), TArray<FString>({ TEXT("food:Apple") }));

			FiltersPanel->ToggleFilter(TEXT("kind:item"));
			FiltersPanel->ToggleFilter(TEXT("food:Apple"));
			TestEqual(TEXT("A click turns the pinned filter on"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("kind:item") }));
			TestEqual(TEXT("A filter turned off stays in the panel"), FiltersPanel->GetFilterQueries(), TArray<FString>({ TEXT("kind:item"), TEXT("food:Apple") }));

			View->UnpinFilter(TEXT("kind:item"));
			TestTrue(TEXT("Nothing is pinned"), View->GetPinnedQueries().IsEmpty());
			TestEqual(TEXT("Unpinning removes the badge"), FiltersPanel->GetFilterQueries(), TArray<FString>({ TEXT("food:Apple") }));
		});

		It("PinsAndUnpinsFromTheFilterMenu", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("food:Beet"));
			View->Search->ToggleSearchBadge(0);
			// The queries which the filter menu gives on a click of an entry
			View->SetPinnedFiltersFromMenu(TArray<FString>({ TEXT("food:Beet"), TEXT("kind:item") }));
			TestEqual(TEXT("The newly pinned filters are on"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("food:Beet"), TEXT("kind:item") }));
			// A second click of a checked entry gives its hiding query
			View->SetPinnedFiltersFromMenu(TArray<FString>({ TEXT("not(food:Beet)"), TEXT("kind:item") }));
			TestEqual(TEXT("The hiding query unpins"), TArray<FString>(View->GetPinnedQueries()), TArray<FString>({ TEXT("kind:item") }));
			TestEqual(TEXT("An unpinned filter leaves the search"), View->Search->GetSearchBadgeQueries(), TArray<FString>({ TEXT("kind:item") }));
		});

		It("ShowsOnlyOneFilterAndInvertsAFilter", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			ShowFiltersPanel(*View);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceFiltersPanel> FiltersPanel = GetFiltersPanel(*View);
			if (!TestTrue(TEXT("The view has a Filters panel"), FiltersPanel.IsValid()))
			{
				return;
			}
			View->Search->AddSearchBadge(TEXT("food:Apple"));
			View->Search->AddSearchBadge(TEXT("food:Beet"));
			View->PinFilter(TEXT("kind:item"));
			const auto IsPillOn = [&View](int32 PillId)
			{
				const TedsContentBrowser::Private::FSearchPill* Pill = View->Search->FindSearchPill(PillId);
				return Pill && Pill->bIsActive;
			};
			const auto TurnOnPill = [&View, &IsPillOn](int32 PillId)
			{
				if (!IsPillOn(PillId))
				{
					View->Search->ToggleSearchPill(PillId);
				}
			};
			const int32 PillId = View->Search->AddSearchPill(TArray<FString>({ TEXT("food:Seed") }));
			TurnOnPill(PillId);
			FiltersPanel->ShowOnlyFilter(TEXT("kind:item"));
			TestFalse(TEXT("Showing only a filter turns the pills off"), IsPillOn(PillId));
			TestEqual(TEXT("Only this filter is on"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("kind:item") }));
			TestEqual(TEXT("The others stay off"), View->Search->GetInactiveSearchBadgeQueries(), TArray<FString>({ TEXT("food:Apple"), TEXT("food:Beet") }));

			FiltersPanel->InvertFilter(TEXT("food:Apple"));
			TestEqual(TEXT("Inverting turns the filter on, hiding its items"), View->Search->GetActiveSearchBadgeQueries(), TArray<FString>({ TEXT("not(food:Apple)"), TEXT("kind:item") }));
			TurnOnPill(PillId);
			FiltersPanel->TurnOffAllFilters();
			TestTrue(TEXT("Every filter is off"), View->Search->GetActiveSearchBadgeQueries().IsEmpty());
			TestFalse(TEXT("Every pill is off"), IsPillOn(PillId));
		});

		It("KeepsTheSavedFolderOfAViewMadeBeforeItsRoot", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			FNavigableContentViewSavedSettings& Saved = UNavigableContentViewSettings::Get()->Views.FindOrAdd(SettingsName);
			Saved.Version = FNavigableContentViewSavedSettings::CurrentVersion;
			Saved.CurrentFolderPaths = { TEXT("Fruits") };
			Saved.bFiltersVertical = true;
			Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestEqual(TEXT("Building the panels saves no settings"), UNavigableContentViewSettings::Get()->Views.FindChecked(SettingsName).CurrentFolderPaths,
				TArray<FString>({ TEXT("Fruits") }));
		});

		It("SavesThePinnedFiltersAndThePanels", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				TestTrue(TEXT("The Sources panel shows by default"), View->ShowsSourcesPanel());
				TestTrue(TEXT("The sections of the Sources panel are expanded by default"),
					View->IsSourcesSectionExpanded(SNavigableContentView::ESourcesSection::Favorites)
					&& View->IsSourcesSectionExpanded(SNavigableContentView::ESourcesSection::Tree)
					&& View->IsSourcesSectionExpanded(SNavigableContentView::ESourcesSection::ReadOnlyTree));
				View->ToggleSourcesPanel();
				View->ToggleSourcesSection(SNavigableContentView::ESourcesSection::Favorites);
				ShowFiltersPanel(*View);
				View->PinFilter(TEXT("kind:item"));
			}
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestTrue(TEXT("The next view shows the Filters panel"), NextView->ShowsFiltersPanel());
			TestFalse(TEXT("The next view hides the Sources panel"), NextView->ShowsSourcesPanel());
			TestFalse(TEXT("The next view collapses the favorites"), NextView->IsSourcesSectionExpanded(SNavigableContentView::ESourcesSection::Favorites));
			TestTrue(TEXT("The next view keeps the folders expanded"), NextView->IsSourcesSectionExpanded(SNavigableContentView::ESourcesSection::Tree));
			TestEqual(TEXT("The pinned filters of the next view"), TArray<FString>(NextView->GetPinnedQueries()), TArray<FString>({ TEXT("kind:item") }));
		});
	});

	Describe("Panels", [this]()
	{
#if UE_SLATE_WITH_DYNAMIC_INVALIDATION
		It("KeepsOneParentForEachWidgetInEachLayoutOfThePanels", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TSet<FName> NotSupportingClasses;
			auto Audit = [this, &View, &NotSupportingClasses](const TCHAR* State)
			{
				TestEqual(FString::Printf(TEXT("No widget with an invalid parent: %s"), State), CountInvalidParents(*View, NotSupportingClasses), 0);
			};
			Audit(TEXT("the Sources panel"));
			ShowFiltersPanel(*View);
			Audit(TEXT("the Sources and Filters panels"));
			ShowDetailsPanel(*View);
			Audit(TEXT("the details right of the items"));
			TickViewAtSize(*View, FVector2f(400.f, 900.f));
			TestTrue(TEXT("The details are below the items"), View->DetailsSplitter->GetOrientation() == Orient_Vertical);
			Audit(TEXT("the details below the items"));
			TickViewAtSize(*View, FVector2f(2000.f, 900.f));
			Audit(TEXT("the details back right of the items"));
			View->ToggleSourcesPanel();
			ShowFiltersPanel(*View, false);
			ShowDetailsPanel(*View, false);
			Audit(TEXT("no panel"));
			NotSupportingClasses.Sort(FNameLexicalLess());
			AddInfo(FString::Printf(TEXT("Widget classes which don't opt into invalidation: %s"),
				*FString::JoinBy(NotSupportingClasses, TEXT(", "), [](FName Name) { return Name.ToString(); })));
		});
#endif

		It("IsDestroyedWithItsLastReference", [this]()
		{
			TWeakPtr<SNavigableContentView> WeakView;
			TWeakPtr<SWidget> WeakPanelsSplitter;
			TWeakPtr<SWidget> WeakDetailsSplitter;
			TWeakPtr<SWidget> WeakContentPanel;
			TWeakPtr<SWidget> WeakFiltersPanel;
			TWeakPtr<SWidget> WeakDetailsPanel;
			TWeakPtr<SWidget> WeakNavigationTreePanel;
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
				ShowFiltersPanel(*View);
				WeakView = View;
				WeakPanelsSplitter = View->PanelsSplitter;
				WeakDetailsSplitter = View->DetailsSplitter;
				WeakContentPanel = View->ContentPanelWidget;
				WeakFiltersPanel = View->FiltersPanel;
				WeakDetailsPanel = View->DetailsPanel;
				WeakNavigationTreePanel = View->NavigationTreePanel;
			}
			TestFalse(TEXT("The view is destroyed"), WeakView.IsValid());
			TestFalse(TEXT("The splitter of the panels is destroyed"), WeakPanelsSplitter.IsValid());
			TestFalse(TEXT("The splitter of the details is destroyed"), WeakDetailsSplitter.IsValid());
			TestFalse(TEXT("The content panel is destroyed"), WeakContentPanel.IsValid());
			TestFalse(TEXT("The Filters panel is destroyed"), WeakFiltersPanel.IsValid());
			TestFalse(TEXT("The details panel is destroyed"), WeakDetailsPanel.IsValid());
			TestFalse(TEXT("The navigation tree is destroyed"), WeakNavigationTreePanel.IsValid());
		});

		It("KeepsTheWidthOfTheSourcesPanelAsTheViewWidens", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			if (!TestTrue(TEXT("The Sources panel shows"), View->ShowsSourcesPanel() && View->PanelsSplitter.IsValid()))
			{
				return;
			}
			// The widths of the Sources panel and of the items after a frame of the splitter at Width
			const TSharedRef<SSplitter> Splitter = View->PanelsSplitter.ToSharedRef();
			auto LayOut = [&Splitter](float Width)
			{
				const FGeometry Geometry = FGeometry::MakeRoot(FVector2f(Width, 300.f), FSlateLayoutTransform());
				TickWidgetTree(Splitter, Geometry);
				Splitter->SlatePrepass(1.f);
				FArrangedChildren Arranged(EVisibility::All);
				Splitter->ArrangeChildren(Geometry, Arranged);
				return Arranged.Num() == 3 ? FVector2f(Arranged[0].Geometry.GetLocalSize().X, Arranged[2].Geometry.GetLocalSize().X) : FVector2f::ZeroVector;
			};
			// As in SContentBrowser, the Sources panel keeps its width and the items take the rest
			for (float Width = 300.f; Width <= 1600.f; Width += 10.f)
			{
				const FVector2f Widths = LayOut(Width);
				if (!TestTrue(FString::Printf(TEXT("At %.0f wide, the Sources panel keeps its width (%.1f) and the items take the rest (%.1f)"), Width, Widths.X, Widths.Y),
					FMath::IsNearlyEqual(Widths.X, View->SourcesPanelWidth, 1.f) && FMath::IsNearlyEqual(Widths.Y, Width - View->SourcesPanelWidth - 2.f, 1.f)))
				{
					break;
				}
			}
		});

		It("HidesAndShowsTheSourcesAndTheDetailsWithTheirTogglesAndSavesThem", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				TestTrue(TEXT("The Sources panel shows by default"), View->ShowsSourcesPanel());
				TestTrue(TEXT("The Sources slot is visible by default"), IsSplitterSlotVisible(*View, View->PanelsSplitter, 0));
				TestFalse(TEXT("The details are hidden by default"), View->ShowsDetailsPanel());
				TestFalse(TEXT("The details slot is collapsed by default"), IsSplitterSlotVisible(*View, View->DetailsSplitter, 1));

				View->ToggleSourcesPanel();
				View->ToggleDetailsPanel();
				TestFalse(TEXT("The toggle hides the Sources panel"), View->ShowsSourcesPanel());
				TestFalse(TEXT("The Sources slot is collapsed"), IsSplitterSlotVisible(*View, View->PanelsSplitter, 0));
				TestTrue(TEXT("The toggle shows the details"), View->ShowsDetailsPanel());
				TestTrue(TEXT("The details slot is visible"), IsSplitterSlotVisible(*View, View->DetailsSplitter, 1));
				TestTrue(TEXT("The items stay visible"), IsSplitterSlotVisible(*View, View->PanelsSplitter, 2));
			}
			const TSharedRef<SNavigableContentView> NextView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestFalse(TEXT("The next view hides the Sources panel"), NextView->ShowsSourcesPanel());
			TestTrue(TEXT("The next view shows the details"), NextView->ShowsDetailsPanel());

			NextView->ToggleSourcesPanel();
			NextView->ToggleDetailsPanel();
			TestTrue(TEXT("The toggle shows the Sources panel again"), NextView->ShowsSourcesPanel() && IsSplitterSlotVisible(*NextView, NextView->PanelsSplitter, 0));
			TestFalse(TEXT("The toggle hides the details again"), NextView->ShowsDetailsPanel() || IsSplitterSlotVisible(*NextView, NextView->DetailsSplitter, 1));
			const TSharedRef<SNavigableContentView> LastView = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
			TestTrue(TEXT("The last view shows the Sources panel"), LastView->ShowsSourcesPanel());
			TestFalse(TEXT("The last view hides the details"), LastView->ShowsDetailsPanel());
		});

		It("PutsTheDetailsBelowTheItemsOfAViewTooNarrowForBoth", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			ShowDetailsPanel(*View);
			const TSharedPtr<SWidget> DetailsPanel = View->DetailsPanel.Pin();
			if (!TestTrue(TEXT("The view has a details panel"), DetailsPanel.IsValid()))
			{
				return;
			}
			// The prepass reads the bound slot attributes and the desired size of the details again
			View->SlatePrepass(1.f);
			const float DetailsMinWidth = View->GetDetailsMinWidth();
			TestTrue(TEXT("The details are at least 250 wide"), DetailsMinWidth >= 250.f);
			// The Sources panel keeps its width beside the details
			const float BothWidth = DetailsMinWidth + 300.f + View->SourcesPanelWidth;
			TestTrue(TEXT("The details are right of the items"), View->DetailsSplitter->GetOrientation() == Orient_Horizontal);
			TestEqual(TEXT("Right of the items, the details keep their width"), View->DetailsSplitter->SlotAt(1).GetMinSize(), DetailsMinWidth);

			TickViewAtSize(*View, FVector2f(BothWidth + 10.f, 300.f));
			TestTrue(TEXT("A view wide enough for both keeps the details on the right, however short"), View->DetailsSplitter->GetOrientation() == Orient_Horizontal);
			TickViewAtSize(*View, FVector2f(BothWidth - 10.f, 2000.f));
			TestTrue(TEXT("A view too narrow for both puts the details below the items"), View->DetailsSplitter->GetOrientation() == Orient_Vertical);
			View->SlatePrepass(1.f);
			TestEqual(TEXT("Below the items, the details keep their height"), View->DetailsSplitter->SlotAt(1).GetMinSize(), 160.f);
			TestTrue(TEXT("The Sources panel stays"), View->ShowsSourcesPanel());
			TestTrue(TEXT("The details panel still shows"), View->ShowsDetailsPanel());
			TestTrue(TEXT("The splitter keeps the panel"), View->DetailsPanel.Pin() == DetailsPanel && DetailsPanel->GetParentWidget().IsValid());

			// The width which the Sources panel took goes to the items
			View->ToggleSourcesPanel();
			TickViewAtSize(*View, FVector2f(BothWidth - 10.f, 2000.f));
			TestTrue(TEXT("With no Sources panel, the details are right of the items again"), View->DetailsSplitter->GetOrientation() == Orient_Horizontal);
			TestTrue(TEXT("The details panel still shows"), View->ShowsDetailsPanel());
		});
	});

	Describe("Navigation", [this]()
	{
		It("ShowsTheRowsOfEachSelectedFolder", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const RowHandle Cod = Fixture->AddItem(TEXT("Cod"), Fish);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->NavigateToFolders({ Fruits, Fish });
			UpdateShownRows(*View);
			TestEqual(TEXT("The breadcrumb folder"), GetCurrentRow(*View), Fruits);
			TestEqual(TEXT("The rows of both folders"), GetShownRows(*View), TArray<RowHandle>({ Apple, Cod }));
			TestEqual(TEXT("The current folders stay first, in their order"), View->KeepCurrentFoldersFirst({ Fixture->Root, Fish, Fruits }),
				TArray<RowHandle>({ Fruits, Fish, Fixture->Root }));
		});

		It("ListsTheChildrenOfTheCurrentFolderAsTheyMove", [this]()
		{
			// The current folder lists its children with no relation condition, and reads them again on each update
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Veggies);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			TestEqual(TEXT("The children of the current folder"), GetShownRows(*View), TArray<RowHandle>({ Apricot }));

			if (!TestTrue(TEXT("The row moves in"), Fixture->MoveRow(Apple, Fruits)))
			{
				return;
			}
			UpdateShownRows(*View);
			TestEqual(TEXT("The children with the moved one"), GetShownRows(*View), TArray<RowHandle>({ Apple, Apricot }));

			if (!TestTrue(TEXT("The row moves out"), Fixture->MoveRow(Apricot, Veggies)))
			{
				return;
			}
			UpdateShownRows(*View);
			TestEqual(TEXT("The children without the moved one"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("HidesTheFoldersWithTheFoldersSetting", [this]()
		{
			Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->SetShowSetting(View->bShowFolders, false);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items only"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("BrowsesToAnItemAndClearsTheSearchWhichHidesIt", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->GetSearch()->CommitSearchText(FText::FromString(TEXT("Beet")));

			View->BrowseToRows({ Apple });
			UpdateShownRows(*View);
			TestEqual(TEXT("The folder of the item"), GetCurrentRow(*View), Fruits);
			TestTrue(TEXT("No search text"), View->GetSearch()->GetSearchText().IsEmpty());
			TestTrue(TEXT("The item is selected"), IsSelectedAfterTicks(*View, Apple));
		});

		It("ShowsNoRowWhileTheRootIsNotMapped", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->UnmapRoot();
			Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			UpdateShownRows(*View);
			TestEqual(TEXT("The shown rows"), GetShownRows(*View).Num(), 0);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (TestTrue(TEXT("The view has a navigation tree"), Tree.IsValid() && Tree->NavigationTreeRows.IsValid()))
			{
				TestEqual(TEXT("The rows of the navigation tree"), Tree->NavigationTreeRows->GetRows().Num(), 0);
			}
		});

		It("Lists no row whose path is longer than the depth limit", [this]()
		{
			// BuildPathFromRoot gives at most 1024 rows: the root, the locations and the row
			RowHandle Location = Fixture->Root;
			for (int32 Depth = 0; Depth < 1022; ++Depth)
			{
				Location = Fixture->AddFolder(TEXT("Level"), Location);
			}
			const RowHandle DeepestItem = Fixture->AddItem(TEXT("Item"), Location);
			const RowHandle TooDeepItem = Fixture->AddItem(TEXT("Item"), Fixture->AddFolder(TEXT("Level"), Location));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The path of the deepest item"), View->BuildPathFromRoot(DeepestItem).Num(), 1024);
			TestTrue(TEXT("The deepest item is listed"), View->IsListedInFolder(DeepestItem));
			TestEqual(TEXT("No path for an item below the depth limit"), View->BuildPathFromRoot(TooDeepItem).Num(), 0);
			TestFalse(TEXT("No item below the depth limit is listed"), View->IsListedInFolder(TooDeepItem));
			// The walk of the item below the limit reads the locations kept by the walk of the deepest item
			TMap<RowHandle, int32> LocationDepths;
			const TedsContentBrowser::Private::FContentSourceRowTree RowTree = View->GetRowTree();
			TestTrue(TEXT("The deepest item is listed by a walk which keeps its locations"), RowTree.IsListedInFolder(DeepestItem, LocationDepths));
			TestFalse(TEXT("No item below the depth limit is listed by a walk which reads them"), RowTree.IsListedInFolder(TooDeepItem, LocationDepths));
		});
	});

	// The extra items of these tests, such as Pear and the location Exotic, have no parent in the hierarchy
	Describe("ExtraItems", [this]()
	{
		It("Lists the extra items of a location beside its children", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear, Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			TestEqual(TEXT("The child and the extra items, with the location first"), GetShownRows(*View), TArray<RowHandle>({ Exotic, Apple, Pear }));

			View->NavigateTo(Exotic);
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item of an extra location"), GetShownRows(*View), TArray<RowHandle>({ Kiwi }));
		});

		It("Builds the path of an extra item through its locations", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The path of an extra item"), View->BuildPathFromRoot(Kiwi), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic, Kiwi }));
		});

		It("Browses to an extra item in its location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->BrowseToRows({ Kiwi });
			UpdateShownRows(*View);
			TestEqual(TEXT("The location of the extra item"), GetCurrentRow(*View), Exotic);
			TestTrue(TEXT("The extra item is selected"), IsSelectedAfterTicks(*View, Kiwi));
		});

		It("Finds an extra item and an extra location again by their path keys", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TArray<FString> PathKeys = View->GetFavoritePathKeys({ Exotic, Kiwi });
			// A favorite finds its rows again by their path keys
			if (TestEqual(TEXT("A path key for the extra location and for the extra item"), PathKeys.Num(), 2))
			{
				TestEqual(TEXT("The rows of the path keys"), View->FindItemsByPathKey(PathKeys), TArray<RowHandle>({ Exotic, Kiwi }));
			}
		});

		It("Lets an extra location be a favorite", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The extra location can be a favorite"), View->CanBeFavorites({ Exotic }));
		});

		It("Finds an item by its path key below an extra location which shares the name of a child location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraExotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : Location == ExtraExotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The view lists the child location before the extra location of the same name
			TestEqual(TEXT("The child location comes first"), View->GetChildRows(Fruits), TArray<RowHandle>({ ChildExotic, ExtraExotic }));
			const TArray<FString> PathKeys = View->GetFavoritePathKeys({ Kiwi });
			if (TestEqual(TEXT("A path key for the item"), PathKeys.Num(), 1))
			{
				TestEqual(TEXT("The item of the path key"), View->FindItemsByPathKey(PathKeys), TArray<RowHandle>({ Kiwi }));
			}
		});

		It("Finds both items of a path key which a child and an extra item of one name share", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TArray<FString> PathKeys = View->GetFavoritePathKeys({ ExtraKiwi });
			if (TestEqual(TEXT("A path key for the extra item"), PathKeys.Num(), 1))
			{
				TestEqual(TEXT("Both items of the path key"), View->FindItemsByPathKey(PathKeys), TArray<RowHandle>({ Kiwi, ExtraKiwi }));
			}
		});

		It("Browses to an extra item which a search matches", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("Pear")));
			UpdateShownRows(*View);
			View->BrowseToRows({ Pear });
			UpdateShownRows(*View);
			TestFalse(TEXT("The search which matches the extra item stays"), View->Search->GetSearchText().IsEmpty());
			TestEqual(TEXT("The location of the extra item"), GetCurrentRow(*View), Fruits);
			TestTrue(TEXT("The extra item is selected"), IsSelectedAfterTicks(*View, Pear));
		});

		It("Browses to an extra item which a badge shows", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// A badge which shows its rows lists all the levels, as a search
			View->Search->AddSearchBadge(TEXT("food:Pear"));
			UpdateShownRows(*View);
			View->BrowseToRows({ Pear });
			UpdateShownRows(*View);
			TestTrue(TEXT("The badge which shows the extra item stays on"), View->Search->HasShowingSearchBadge());
			TestTrue(TEXT("The extra item is selected"), IsSelectedAfterTicks(*View, Pear));
		});

		It("Hides an extra item which a badge hides", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear, Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			View->Search->AddSearchBadge(TEXT("not(food:Pear)"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows of the location and the extra items without Pear"), GetShownRows(*View), TArray<RowHandle>({ Apple, Kiwi }));
		});

		It("Shows an extra location in the tree below the location which lists it", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear, Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (TestTrue(TEXT("The tree shows the extra location"), UpdateTreeUntilItHolds(Tree, { Fruits, Exotic })))
			{
				TestEqual(TEXT("The tree shows the extra location below the location which lists it"), FindDisplayedParent(Tree, Exotic), Fruits);
			}
		});

		It("Shows no extra item which is not a location in the tree", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear, Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			// The tree shows the extra location once it holds the extra rows, so it would show the item by then too
			if (TestTrue(TEXT("The tree shows the extra location"), UpdateTreeUntilItHolds(Tree, { Fruits, Exotic })))
			{
				TestFalse(TEXT("The tree shows no extra item which is not a location"), Tree->NavigationTreeRows->GetRows().Contains(Pear));
			}
		});

		It("Shows the locations below an extra location in the tree", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			// A location with a parent in the hierarchy, below a location with none
			const RowHandle Mango = Fixture->AddFolder(TEXT("Mango"), Exotic);
			Fixture->FindExtraItems = [Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (TestTrue(TEXT("The tree shows the location below the extra location"), UpdateTreeUntilItHolds(Tree, { Fruits, Exotic, Mango })))
			{
				TestEqual(TEXT("The tree shows the location below the extra location which holds it"), FindDisplayedParent(Tree, Mango), Exotic);
			}
		});

		It("Asks for the extra items again after OnItemsChanged", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Pear }));
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			TestEqual(TEXT("The first extra item"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));

			FruitsExtraItems->Add(Exotic);
			ContentSource->OnItemsChanged().Broadcast({});
			UpdateShownRows(*View);
			TestEqual(TEXT("The new extra location"), GetShownRows(*View), TArray<RowHandle>({ Exotic, Apple, Pear }));
			TestEqual(TEXT("The path of the new extra location"), View->BuildPathFromRoot(Exotic), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic }));

			FruitsExtraItems->Reset();
			ContentSource->OnItemsChanged().Broadcast({});
			UpdateShownRows(*View);
			TestEqual(TEXT("No extra item"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
			TestEqual(TEXT("No path of a removed extra item"), View->BuildPathFromRoot(Exotic).Num(), 0);
		});

		It("Asks again only the locations which OnItemsChanged names", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			// A location which no change names
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>();
			const TSharedRef<TArray<RowHandle>> AskedLocations = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems, AskedLocations](RowHandle Location)
			{
				AskedLocations->Add(Location);
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);

			// A change of an item, such as a save, names no location, so the view keeps the locations of the extra items
			FruitsExtraItems->Add(Exotic);
			AskedLocations->Reset();
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			TestEqual(TEXT("No location asked for the change of an item"), AskedLocations->Num(), 0);
			TestEqual(TEXT("No path before the change of its location"), View->BuildPathFromRoot(Exotic).Num(), 0);

			// The breadcrumb of the current location, the root, asks for the child locations of the root again, as Fruits is one of them
			ContentSource->OnItemsChanged().Broadcast({ Exotic, Fruits });
			TestTrue(TEXT("Only the changed locations and the root are asked"), Algo::AllOf(*AskedLocations, [this, Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits || Location == Exotic || Location == Fixture->Root;
			}));
			TestFalse(TEXT("A location which no change names is not asked"), AskedLocations->Contains(Veggies));
			TestEqual(TEXT("The path after the change of its location"), View->BuildPathFromRoot(Exotic), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic }));
		});

		It("Lists the extra items which match a search of a location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			View->Search->SetSearchText(FText::FromString(TEXT("e")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The child and the extra item which match the search"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));

			View->Search->SetSearchText(FText::GetEmpty());
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item after the search"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));
		});

		It("Finds an extra item of an extra location in a search of the root", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("Kiwi")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item"), GetShownRows(*View), TArray<RowHandle>({ Kiwi }));
		});

		It("Finds an extra item by the name of its extra location in a search of the paths", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			// The tests search the paths too, so the word Exotic matches the path of the extra item, and not the path of the other Kiwi
			View->Search->SetSearchText(FText::FromString(TEXT("Exotic Kiwi")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item in the extra location"), GetShownRows(*View), TArray<RowHandle>({ Kiwi }));
		});

		It("Finds no extra item of another location in a search of a location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			// A child of another location, which the query of the root holds too
			Fixture->AddItem(TEXT("Peach"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const RowHandle Leek = Fixture->AddItem(TEXT("Leek"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Veggies, Pear, Leek](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : Location == Veggies ? TArray<RowHandle>({ Leek }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Veggies);
			View->Search->SetSearchText(FText::FromString(TEXT("e")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item of the current location only"), GetShownRows(*View), TArray<RowHandle>({ Leek }));

			// A longer text tests only the rows of the last search
			View->Search->SetSearchText(FText::FromString(TEXT("ee")));
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item after a longer text"), GetShownRows(*View), TArray<RowHandle>({ Leek }));
		});

		It("Keeps the rows of a location in the list until a search of the location tests the rows below it", [this]()
		{
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Leek = Fixture->AddItem(TEXT("Leek"), InvalidRowHandle);
			Fixture->FindExtraItems = [Veggies, Leek](RowHandle Location)
			{
				return Location == Veggies ? TArray<RowHandle>({ Leek }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Veggies);
			UpdateShownRows(*View);
			if (!TestEqual(TEXT("The extra item before the search"), GetShownRows(*View), TArray<RowHandle>({ Leek })))
			{
				return;
			}
			// The filter of the rows below the location tests no row in the first update of the search
			View->Search->SetSearchText(FText::FromString(TEXT("e")));
			UpdateShownRowsOnce(*View);
			TestEqual(TEXT("The rows of the list after the first update of the search"), GetShownRows(*View), TArray<RowHandle>({ Leek }));
		});

		It("Keeps the extra items of the list until OnItemsChanged", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Pear }));
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			if (!TestEqual(TEXT("The extra item"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear })))
			{
				return;
			}
			// The path of a row of the list comes from the last OnItemsChanged, so the list waits for it too
			FruitsExtraItems->Reset();
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item before OnItemsChanged"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));
		});

		It("Gives no path key to a kept extra item whose path key a child item shares once the content source stops giving it", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle ExtraApple = Fixture->AddItem(TEXT("Apple"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ ExtraApple }));
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			FruitsExtraItems->Reset();
			UpdateShownRows(*View);
			if (!TestEqualSensitive(TEXT("The view keeps the path key of the extra item until OnItemsChanged"), View->GetItemPathKey(ExtraApple), View->GetItemPathKey(Apple))
				|| !TestFalse(TEXT("A path key for the child item"), View->GetItemPathKey(Apple).IsEmpty()))
			{
				return;
			}
			TestEqualStringsSensitive(TEXT("No path key for the extra item, which the view keeps until OnItemsChanged"), View->GetPathKeysToResolve({ ExtraApple }),
				TArray<FString>({ FString() }));
		});

		It("Hides an extra item which the query of the content source leaves out", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			// The query of the views of MakeView selects the rows with a label
			Storage->ChangeColumns(Pear).Remove<FTypedElementLabelColumn>().Commit();
			if (!TestFalse(TEXT("The extra item has no label"), Storage->HasColumns<FTypedElementLabelColumn>(Pear)))
			{
				return;
			}
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			UpdateShownRows(*View);
			TestEqual(TEXT("The child only"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("Keeps the location of an item which two locations list after a change of one of them", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Tomato = Fixture->AddItem(TEXT("Tomato"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Veggies, Tomato](RowHandle Location)
			{
				return Location == Fruits || Location == Veggies ? TArray<RowHandle>({ Tomato }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TArray<RowHandle> Path = View->BuildPathFromRoot(Tomato);
			if (!TestEqual(TEXT("A path through one of the locations"), Path.Num(), 3))
			{
				return;
			}
			// The other location lists the item too
			const RowHandle OtherLocation = Path[1] == Fruits ? Veggies : Fruits;
			ContentSource->OnItemsChanged().Broadcast({ OtherLocation });
			TestEqual(TEXT("The path after a change of the other location"), View->BuildPathFromRoot(Tomato), Path);
		});

		It("Drops the extra items of a location which the content source removed", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The path of the extra location"), View->BuildPathFromRoot(Exotic), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic })))
			{
				return;
			}
			Storage->RemoveRow(Fruits);
			if (!TestFalse(TEXT("The location is removed"), Storage->IsRowAssigned(Fruits)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Fruits, Fixture->Root });
			TestEqual(TEXT("No path of the extra location"), View->BuildPathFromRoot(Exotic).Num(), 0);
			TestEqual(TEXT("No path of the item below it"), View->BuildPathFromRoot(Kiwi).Num(), 0);
		});

		It("Drops the extra items of a location which moves out of the root", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Outside = Fixture->AddFolder(TEXT("Outside"), InvalidRowHandle);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The path of the extra item"), View->BuildPathFromRoot(Pear), TArray<RowHandle>({ Fixture->Root, Fruits, Pear })))
			{
				return;
			}
			if (!TestTrue(TEXT("The location moves"), Fixture->MoveRow(Fruits, Outside)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			TestFalse(TEXT("No location of the extra item"), View->GetExtraItemLocations().Contains(Pear));
		});

		It("Goes to a typed path below an extra location which shares the name of a child location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraExotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : Location == ExtraExotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The item of the typed path"), View->FindListedItemsByPath(TEXT("/Fruits/Exotic/Kiwi")), TArray<RowHandle>({ Kiwi }));
		});

		It("Drops a removed extra item which OnItemsChanged names", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Pear }));
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The path of the extra item"), View->BuildPathFromRoot(Pear).Num(), 3))
			{
				return;
			}
			FruitsExtraItems->Reset();
			Storage->RemoveRow(Pear);
			ContentSource->OnItemsChanged().Broadcast({ Pear });
			TestFalse(TEXT("No location of the removed item"), View->GetExtraItemLocations().Contains(Pear));
		});

		It("Drops the extra items below a location which stops being navigable", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Citrus = Fixture->AddFolder(TEXT("Citrus"), Fruits);
			const RowHandle Lime = Fixture->AddItem(TEXT("Lime"), InvalidRowHandle);
			Fixture->FindExtraItems = [Citrus, Lime](RowHandle Location)
			{
				return Location == Citrus ? TArray<RowHandle>({ Lime }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The path of the extra item"), View->BuildPathFromRoot(Lime), TArray<RowHandle>({ Fixture->Root, Fruits, Citrus, Lime })))
			{
				return;
			}
			Storage->ChangeColumns(Fruits).Remove<FFolderTag>().Commit();
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			TestFalse(TEXT("No location of the extra item below the location"), View->GetExtraItemLocations().Contains(Lime));
		});

		It("Drops the extra items below a location of the relation below an extra location which its location stops listing", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Mango = Fixture->AddFolder(TEXT("Mango"), Exotic);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Exotic }));
			Fixture->FindExtraItems = [Fruits, Mango, Kiwi, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : Location == Mango ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The path of the extra item"), View->BuildPathFromRoot(Kiwi), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic, Mango, Kiwi })))
			{
				return;
			}
			FruitsExtraItems->Reset();
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			TestFalse(TEXT("No location of the extra item"), View->GetExtraItemLocations().Contains(Kiwi));
		});

		It("Shows an extra location in the tree below its new location after it moves", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const TSharedRef<RowHandle> ExoticLocation = MakeShared<RowHandle>(Fruits);
			Fixture->FindExtraItems = [Exotic, ExoticLocation](RowHandle Location)
			{
				return Location == *ExoticLocation ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the extra location"), UpdateTreeUntilItHolds(Tree, { Fruits, Veggies, Exotic }))
				|| !TestEqual(TEXT("The first parent"), FindDisplayedParent(Tree, Exotic), Fruits))
			{
				return;
			}
			*ExoticLocation = Veggies;
			ContentSource->OnItemsChanged().Broadcast({ Fruits, Veggies });
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> NewTree = GetUpdatedNavigationTree(*View);
			UpdateTreeUntilItHolds(NewTree, { Fruits, Veggies, Exotic });
			TestEqual(TEXT("The new parent"), FindDisplayedParent(NewTree, Exotic), Veggies);
		});

		It("Moves an extra location in the tree when it joins the hierarchy below another parent", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Exotic }));
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the extra location"), UpdateTreeUntilItHolds(Tree, { Fruits, Veggies, Exotic }))
				|| !TestEqual(TEXT("The first parent"), FindDisplayedParent(Tree, Exotic), Fruits))
			{
				return;
			}
			FruitsExtraItems->Reset();
			if (!TestTrue(TEXT("The location moves into the relation"), Fixture->MoveRow(Exotic, Veggies)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Exotic, Fruits, Veggies });
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> NewTree = GetUpdatedNavigationTree(*View);
			UpdateTreeUntilItHolds(NewTree, { Fruits, Veggies, Exotic });
			TestEqual(TEXT("The parent in the relation"), FindDisplayedParent(NewTree, Exotic), Veggies);
		});

		It("Moves a location in the tree when it leaves the hierarchy for the extra items of another location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), Veggies);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Fruits, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the location"), UpdateTreeUntilItHolds(Tree, { Fruits, Veggies, Exotic }))
				|| !TestEqual(TEXT("The parent in the relation"), FindDisplayedParent(Tree, Exotic), Veggies))
			{
				return;
			}
			Storage->DestroyRelation(Fixture->GetRelation(), Exotic, Veggies);
			FruitsExtraItems->Add(Exotic);
			ContentSource->OnItemsChanged().Broadcast({ Exotic, Fruits, Veggies });
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> NewTree = GetUpdatedNavigationTree(*View);
			UpdateTreeUntilItHolds(NewTree, { Fruits, Veggies, Exotic });
			TestEqual(TEXT("The location which lists the extra location"), FindDisplayedParent(NewTree, Exotic), Fruits);
		});

		It("Finds a location by its new name in the search of the tree after a rename in place", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the locations"), UpdateTreeUntilItHolds(Tree, { Fruits, Beet, Exotic })))
			{
				return;
			}
			Tree->SetSearchText(TEXT("Pear"));
			const bool bHidesBoth = UpdateTreeUntil(Tree, [&Tree, Beet, Exotic]()
			{
				return !Tree->NavigationTreeRows->GetRows().Contains(Beet) && !Tree->NavigationTreeRows->GetRows().Contains(Exotic);
			});
			if (!TestTrue(TEXT("No location which does not match"), bHidesBoth))
			{
				return;
			}
			// A rename in place keeps the row and its table, for a child and for an extra location
			Storage->GetColumn<FTypedElementLabelColumn>(Beet)->Label = TEXT("Pear Tree");
			Storage->GetColumn<FTypedElementLabelColumn>(Exotic)->Label = TEXT("Pear");
			ContentSource->OnItemsChanged().Broadcast({ Beet, Exotic });
			TestTrue(TEXT("The renamed locations match the search"), UpdateTreeUntilItHolds(Tree, { Fruits, Beet, Exotic }));
		});

		It("Shows the heading of the other locations once the root lists a read-only extra location which Dependencies hides", [this]()
		{
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Storage->ChangeColumns(Exotic).AddZeroed<FReadOnlyNavigableRowTag>().Commit();
			const TSharedRef<TArray<RowHandle>> RootExtraItems = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Root = Fixture->Root, RootExtraItems](RowHandle Location)
			{
				return Location == Root ? *RootExtraItems : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->SetShowsDependencies(false);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the location"), UpdateTreeUntilItHolds(Tree, { Beet })))
			{
				return;
			}
			// With no title and no read-only location, the tree shows no heading of the other locations
			const RowHandle TreeHeading = Tree->SectionRows[static_cast<int32>(ESourcesSection::Tree)];
			if (!TestFalse(TEXT("No heading of the other locations"), Tree->NavigationTreeRows->GetRows().Contains(TreeHeading)))
			{
				return;
			}
			RootExtraItems->Add(Exotic);
			ContentSource->OnItemsChanged().Broadcast({ Fixture->Root });
			TestTrue(TEXT("The heading of the other locations"), UpdateTreeUntilItHolds(Tree, { Beet, TreeHeading }));
		});

		It("Shows an extra item in the tree once it becomes a location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddItem(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the location"), UpdateTreeUntilItHolds(Tree, { Fruits })))
			{
				return;
			}
			Storage->ChangeColumns(Exotic).AddZeroed<FFolderTag>().Commit();
			ContentSource->OnItemsChanged().Broadcast({ Exotic });
			TestTrue(TEXT("The tree shows the new location"), UpdateTreeUntilItHolds(Tree, { Fruits, Exotic }));
		});

		It("Moves an extra item which OnItemsChanged names with its new location only", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Tomato = Fixture->AddItem(TEXT("Tomato"), InvalidRowHandle);
			const TSharedRef<RowHandle> TomatoLocation = MakeShared<RowHandle>(Fruits);
			Fixture->FindExtraItems = [Tomato, TomatoLocation](RowHandle Location)
			{
				return Location == *TomatoLocation ? TArray<RowHandle>({ Tomato }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The first path"), View->BuildPathFromRoot(Tomato), TArray<RowHandle>({ Fixture->Root, Fruits, Tomato })))
			{
				return;
			}
			*TomatoLocation = Veggies;
			ContentSource->OnItemsChanged().Broadcast({ Tomato, Veggies });
			TestEqual(TEXT("The path in the new location"), View->BuildPathFromRoot(Tomato), TArray<RowHandle>({ Fixture->Root, Veggies, Tomato }));
		});

		It("Asks only the location of a changed extra item", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> AskedLocations = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Fruits, Pear, AskedLocations](RowHandle Location)
			{
				AskedLocations->Add(Location);
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			// A save of an item names the item only
			AskedLocations->Reset();
			ContentSource->OnItemsChanged().Broadcast({ Pear });
			TestEqual(TEXT("The location of the item only"), *AskedLocations, TArray<RowHandle>({ Fruits }));
			TestEqual(TEXT("The path of the item"), View->BuildPathFromRoot(Pear), TArray<RowHandle>({ Fixture->Root, Fruits, Pear }));
		});

		It("Drops the extra items of a location after an ancestor of its new path moves out of the root", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Outside = Fixture->AddFolder(TEXT("Outside"), InvalidRowHandle);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			// The location moves with its extra item, so the record of the item stays as it is
			if (!TestTrue(TEXT("The location moves"), Fixture->MoveRow(Fruits, Veggies)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			if (!TestEqual(TEXT("The path through the new parent"), View->BuildPathFromRoot(Pear), TArray<RowHandle>({ Fixture->Root, Veggies, Fruits, Pear }))
				|| !TestTrue(TEXT("The new parent moves out"), Fixture->MoveRow(Veggies, Outside)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Veggies });
			TestFalse(TEXT("No location of the extra item"), View->GetExtraItemLocations().Contains(Pear));
		});

		It("Keeps the extra items of an extra location which moves into the relation", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			// An extra item of Veggies makes the view ask Veggies alone, with no walk below it
			const RowHandle Carrot = Fixture->AddItem(TEXT("Carrot"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> FruitsExtraItems = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Exotic }));
			Fixture->FindExtraItems = [Fruits, Veggies, Exotic, Kiwi, Carrot, FruitsExtraItems](RowHandle Location)
			{
				return Location == Fruits ? *FruitsExtraItems
					: Location == Veggies ? TArray<RowHandle>({ Carrot })
					: Location == Exotic ? TArray<RowHandle>({ Kiwi })
					: TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The first path"), View->BuildPathFromRoot(Kiwi), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic, Kiwi })))
			{
				return;
			}
			FruitsExtraItems->Reset();
			if (!TestTrue(TEXT("The location moves into the relation"), Fixture->MoveRow(Exotic, Veggies)))
			{
				return;
			}
			ContentSource->OnItemsChanged().Broadcast({ Exotic, Fruits, Veggies });
			TestEqual(TEXT("The path through the new parent"), View->BuildPathFromRoot(Kiwi), TArray<RowHandle>({ Fixture->Root, Veggies, Exotic, Kiwi }));
		});

		It("Asks no location which the content source removed", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			const TSharedRef<TArray<RowHandle>> AskedLocations = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi, AskedLocations](RowHandle Location)
			{
				AskedLocations->Add(Location);
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			if (!TestEqual(TEXT("The first path"), View->BuildPathFromRoot(Kiwi), TArray<RowHandle>({ Fixture->Root, Fruits, Exotic, Kiwi })))
			{
				return;
			}
			Storage->RemoveRow(Exotic);
			AskedLocations->Reset();
			ContentSource->OnItemsChanged().Broadcast({ Kiwi });
			TestFalse(TEXT("The removed location is not asked"), AskedLocations->Contains(Exotic));
			TestFalse(TEXT("No location of the item of the removed location"), View->GetExtraItemLocations().Contains(Kiwi));
		});

		It("Goes to a typed path with the case of the path below the second of two locations of one name", [this]()
		{
			const RowHandle ChildParent = Fixture->AddFolder(TEXT("Parent"), Fixture->Root);
			Fixture->AddFolder(TEXT("leaf"), ChildParent);
			const RowHandle ExtraParent = Fixture->AddFolder(TEXT("Parent"), InvalidRowHandle);
			const RowHandle Leaf = Fixture->AddFolder(TEXT("Leaf"), ExtraParent);
			Fixture->FindExtraItems = [Root = Fixture->Root, ExtraParent](RowHandle Location)
			{
				return Location == Root ? TArray<RowHandle>({ ExtraParent }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The location of the same case"), View->FindLocationByPath(TEXT("/Parent/Leaf")), Leaf);
		});

		It("Finds the listed row of a typed path when a hidden row shares it", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle HiddenKiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Storage->ChangeColumns(HiddenKiwi).AddZeroed<FHideRowFromUITag>().Commit();
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The row of the typed path"), View->FindListedItemsByPath(TEXT("/Fruits/Kiwi")), TArray<RowHandle>({ ExtraKiwi }));
		});

		It("Finds no row of a typed path which only a hidden row has, not even a listed row of another case", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle HiddenKiwi = Fixture->AddItem(TEXT("kiwi"), Fruits);
			Storage->ChangeColumns(HiddenKiwi).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->AddItem(TEXT("Kiwi"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("No row of the typed case"), View->FindListedItemsByPath(TEXT("/Fruits/kiwi")).IsEmpty());
		});

		It("Finds both items of a typed path which a child item and an extra item share", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TArray<RowHandle> Items = View->FindListedItemsByPath(TEXT("/Fruits/Kiwi"));
			Items.Sort();
			TArray<RowHandle> ExpectedItems({ Kiwi, ExtraKiwi });
			ExpectedItems.Sort();
			TestEqual(TEXT("Both items of the path"), Items, ExpectedItems);
		});

		It("Finds the extra location of a typed path before a child item which shares it", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle ExoticItem = Fixture->AddItem(TEXT("Exotic"), Fruits);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The location of the typed path"), View->FindLocationByPath(TEXT("/Fruits/Exotic")), ExtraExotic);
			TestEqual(TEXT("The item of the typed path"), View->FindListedItemsByPath(TEXT("/Fruits/Exotic")), TArray<RowHandle>({ ExoticItem }));
		});

		It("Goes to the shown row of a typed path which an excluded child and an extra item share", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->ExcludedRows.Add(Fixture->AddItem(TEXT("Kiwi"), Fruits));
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The row of the typed path"), View->FindListedItemsByPath(TEXT("/Fruits/Kiwi")), TArray<RowHandle>({ ExtraKiwi }));
		});

		It("Goes to the shown row of a typed path which a child out of the query and an extra item share", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->bQueryNeedsTestTag = true;
			const RowHandle OutOfQueryKiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Storage->ChangeColumns(OutOfQueryKiwi).Remove<FNavigableContentViewTestTag>().Commit();
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The row of the typed path"), View->FindListedItemsByPath(TEXT("/Fruits/Kiwi")), TArray<RowHandle>({ ExtraKiwi }));
		});

		It("Lists the items of each location of one path, and the tree shows one of them with the children of both", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle Mango = Fixture->AddItem(TEXT("Mango"), ChildExotic);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), ExtraExotic);
			const RowHandle Leaf = Fixture->AddFolder(TEXT("Leaf"), ExtraExotic);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(ChildExotic);
			UpdateShownRows(*View);
			const TArray<RowHandle> ShownRows = GetShownRows(*View);
			TestTrue(TEXT("The items of both locations"), ShownRows.Contains(Mango) && ShownRows.Contains(Kiwi));
			TestEqual(TEXT("The child location of the path first, for the breadcrumb"), GetCurrentRow(*View), ChildExotic);
			TestEqual(TEXT("The child locations of both locations"), View->GetChildLocations(ChildExotic), TArray<RowHandle>({ Leaf }));

			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the child location and the child location of the extra location"), UpdateTreeUntilItHolds(Tree, { ChildExotic, Leaf })))
			{
				return;
			}
			TestFalse(TEXT("The tree shows no row of the extra location of the same path"), Tree->NavigationTreeRows->GetRows().Contains(ExtraExotic));
			TestEqual(TEXT("The extra location shows as the child location"), Tree->MergedLocations->ShownLocations.FindRef(ExtraExotic), ChildExotic);
		});

		It("Shows one row for the child locations of one name of two locations of one path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ChildLeaf = Fixture->AddFolder(TEXT("Leaf"), ChildExotic);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle ExtraLeaf = Fixture->AddFolder(TEXT("Leaf"), ExtraExotic);
			const RowHandle Seed = Fixture->AddFolder(TEXT("Seed"), ExtraLeaf);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the child locations and the child location of the second Leaf"), UpdateTreeUntilItHolds(Tree, { ChildExotic, ChildLeaf, Seed })))
			{
				return;
			}
			TestFalse(TEXT("The tree shows no row of the second Leaf"), Tree->NavigationTreeRows->GetRows().Contains(ExtraLeaf));
			TestEqual(TEXT("The second Leaf shows as the first"), Tree->MergedLocations->ShownLocations.FindRef(ExtraLeaf), ChildLeaf);
		});

		It("Shows a merged extra location again once the child location of its path is renamed", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the child location"), UpdateTreeUntilItHolds(Tree, { ChildExotic }))
				|| !TestTrue(TEXT("The extra location merges"), Tree->MergedLocations->ShownLocations.Contains(ExtraExotic)))
			{
				return;
			}
			Storage->GetColumn<FTypedElementLabelColumn>(ChildExotic)->Label = TEXT("Pear");
			ContentSource->OnItemsChanged().Broadcast({ ChildExotic });
			TestTrue(TEXT("The tree shows both locations"), UpdateTreeUntilItHolds(Tree, { ChildExotic, ExtraExotic }));
			TestTrue(TEXT("No merged location"), Tree->MergedLocations->ShownLocations.IsEmpty());
		});

		It("Shows an extra location below the root apart from a read-only child location of its name", [this]()
		{
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fixture->Root);
			Storage->ChangeColumns(ChildExotic).AddZeroed<FReadOnlyNavigableRowTag>().Commit();
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Leaf = Fixture->AddFolder(TEXT("Leaf"), ExtraExotic);
			Fixture->FindExtraItems = [Root = Fixture->Root, ExtraExotic](RowHandle Location)
			{
				return Location == Root ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetShowsDependencies(false);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			TestTrue(TEXT("The tree shows the extra location and its child location while Dependencies hides the read-only section"),
				UpdateTreeUntilItHolds(Tree, { ExtraExotic, Leaf }));
			TestTrue(TEXT("No merged location"), Tree->MergedLocations->ShownLocations.IsEmpty());
		});

		It("Selects in the tree the shown row of the current locations of one path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows the child location"), UpdateTreeUntilItHolds(Tree, { ChildExotic })))
			{
				return;
			}
			View->NavigateToFolders({ ExtraExotic, ChildExotic });
			TArray<RowHandle> Selection;
			Tree->NavigationTree->ForEachSelectedRow([&Selection](RowHandle Row) { Selection.Add(Row); });
			TestEqual(TEXT("The shown row only"), Selection, TArray<RowHandle>({ ChildExotic }));
		});

		It("Opens the breadcrumb of the current location when a child location shares its path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(ExtraExotic);
			TestEqual(TEXT("The row of the breadcrumb of the extra location"), View->FindCrumbRow(TEXT("/Fruits/Exotic")), ExtraExotic);
			View->NavigateTo(ChildExotic);
			TestEqual(TEXT("The row of the breadcrumb of the child location"), View->FindCrumbRow(TEXT("/Fruits/Exotic")), ChildExotic);
		});

		It("Leaves out of a picked palette the rows which the view hides and which share the path key of a picked item", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->ExcludedRows.Add(Fixture->AddItem(TEXT("Kiwi"), Fruits));
			const RowHandle HiddenKiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Storage->ChangeColumns(HiddenKiwi).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->bQueryNeedsTestTag = true;
			const RowHandle OutOfQueryKiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			Storage->ChangeColumns(OutOfQueryKiwi).Remove<FNavigableContentViewTestTag>().Commit();
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, ExtraKiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraKiwi }) : TArray<RowHandle>();
			};
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			const FString PathKey = Fixture->MakeView()->GetItemPathKey(ExtraKiwi);
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Picked"), {}, FString(), { PathKey });
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			TestEqual(TEXT("The picked item"), GetShownRows(*View), TArray<RowHandle>({ ExtraKiwi }));
		});

		It("Gives one child location of each path, a child before an extra location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Local = Fixture->AddFolder(TEXT("Local"), Fruits);
			// A second child location of the same name, which leads to the same path
			Fixture->AddFolder(TEXT("Local"), Fruits);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fruits);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->ExcludedRows.Add(Fixture->AddFolder(TEXT("Excluded"), Fruits));
			// A location whose only child locations are hidden or excluded
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			Storage->ChangeColumns(Fixture->AddFolder(TEXT("Hidden"), Veggies)).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->ExcludedRows.Add(Fixture->AddFolder(TEXT("Excluded"), Veggies));
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestEqual(TEXT("The first child location of each path, with no hidden or excluded location"), View->GetChildLocations(Fruits), TArray<RowHandle>({ ChildExotic, Local }));
			TestTrue(TEXT("No child location of a location with only hidden and excluded child locations"), View->GetChildLocations(Veggies).IsEmpty());
		});

		It("Lists every item of a picked path key of a palette, and no location", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			const RowHandle OtherKiwi = Fixture->AddItem(TEXT("Kiwi"), Fruits);
			const RowHandle KiwiLocation = Fixture->AddFolder(TEXT("Kiwi"), Fruits);
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
			};
			const TSharedRef<SNavigableContentView> SourceView = Fixture->MakeView();
			const FName Id = CreatePalette(TEXT("NavigableContentViewTestSource"), TEXT("Picked"), {}, FString(),
				{ SourceView->GetItemPathKey(Kiwi), SourceView->GetItemPathKey(KiwiLocation) });
			const TSharedRef<FPaletteContentSource> Palette = MakeShared<FPaletteContentSource>(Id, EPaletteKind::Custom,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, Palette);
			UpdateShownRows(*View);
			TArray<RowHandle> ShownRows = GetShownRows(*View);
			ShownRows.Sort();
			TArray<RowHandle> ExpectedRows({ Kiwi, OtherKiwi });
			ExpectedRows.Sort();
			TestEqual(TEXT("Both items of the path key, with no location"), ShownRows, ExpectedRows);
		});

		It("Goes to the location of a typed path first, else selects each item of the path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle KiwiLocation = Fixture->AddFolder(TEXT("Kiwi"), Fruits);
			Fixture->AddItem(TEXT("Kiwi"), Fruits);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Leek = Fixture->AddItem(TEXT("Leek"), Veggies);
			const RowHandle OtherLeek = Fixture->AddItem(TEXT("Leek"), Veggies);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->NavigateToPath(TEXT("/Fruits/Kiwi"));
			TestEqual(TEXT("The location of the path, not the item"), GetCurrentRow(*View), KiwiLocation);

			View->NavigateToPath(TEXT("/Veggies/Leek/"));
			TestEqual(TEXT("No item for a path with a final '/'"), GetCurrentRow(*View), KiwiLocation);

			View->NavigateToPath(TEXT("/Veggies/Leek"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The location of the items of the path"), GetCurrentRow(*View), Veggies);
			TestTrue(TEXT("Each item of the path is selected"), AreSelectedAfterTicks(*View, { Leek, OtherLeek }));
		});

		It("Goes to each location of the items of a typed path, a child and an extra location of one name", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ChildKiwi = Fixture->AddItem(TEXT("Kiwi"), ChildExotic);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle ExtraKiwi = Fixture->AddItem(TEXT("Kiwi"), ExtraExotic);
			Fixture->FindExtraItems = [Fruits, ExtraExotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateToPath(TEXT("/Fruits/Exotic/Kiwi"));
			UpdateShownRows(*View);
			TArray<RowHandle> CurrentFolders = View->GetCurrentFolders();
			CurrentFolders.Sort();
			TArray<RowHandle> ExpectedFolders({ ChildExotic, ExtraExotic });
			ExpectedFolders.Sort();
			TestEqual(TEXT("Both locations of the path"), CurrentFolders, ExpectedFolders);
			TestTrue(TEXT("Each item of the path is selected"), AreSelectedAfterTicks(*View, { ChildKiwi, ExtraKiwi }));
		});

		It("Goes to the item of a typed path with its case before a location of another case", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle LowerApple = Fixture->AddItem(TEXT("apple"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateToPath(TEXT("/Fruits/apple"));
			UpdateShownRows(*View);
			TestEqual(TEXT("The location of the item"), GetCurrentRow(*View), Fruits);
			TestTrue(TEXT("The item of the same case is selected"), IsSelectedAfterTicks(*View, LowerApple));
		});

		It("Goes to no location of a row which the content source excludes", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle Leek = Fixture->AddItem(TEXT("Leek"), Veggies);
			Fixture->ExcludedRows.Add(Leek);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateToFolders({ Fruits });
			View->BrowseToRows({ Leek });
			TestEqual(TEXT("The view stays in its location"), View->GetCurrentFolders(), TArray<RowHandle>({ Fruits }));
		});

		It("Stays in a moved extra location when a child location takes its old path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			const RowHandle ChildExotic = Fixture->AddFolder(TEXT("Exotic"), Fruits);
			const RowHandle ExtraExotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const TSharedRef<RowHandle> ExoticLocation = MakeShared<RowHandle>(Fruits);
			Fixture->FindExtraItems = [ExtraExotic, ExoticLocation](RowHandle Location)
			{
				return Location == *ExoticLocation ? TArray<RowHandle>({ ExtraExotic }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			// The tree shows the child location in place of the extra location of its path
			if (!TestTrue(TEXT("The tree shows the locations"), UpdateTreeUntilItHolds(Tree, { Fruits, Veggies, ChildExotic })))
			{
				return;
			}
			View->NavigateTo(ExtraExotic);
			*ExoticLocation = Veggies;
			ContentSource->OnItemsChanged().Broadcast({ ExtraExotic, Fruits, Veggies });
			TestEqual(TEXT("The current location"), GetCurrentRow(*View), ExtraExotic);
		});

		It("Finds the extra items once the root is mapped", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			Fixture->UnmapRoot();
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			Fixture->MapRoot();
			// The view maps its root on a tick
			TickViewAtSize(*View, FVector2f(400.f, 900.f));
			TestEqual(TEXT("The path of the extra item"), View->BuildPathFromRoot(Pear), TArray<RowHandle>({ Fixture->Root, Fruits, Pear }));
		});

		It("Lists the extra items of a palette in the level editor Add menu", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Apricot = Fixture->AddItem(TEXT("Apricot"), InvalidRowHandle);
			Fixture->AddItem(TEXT("Banana"), Fruits);
			const RowHandle Veggies = Fixture->AddFolder(TEXT("Veggies"), Fixture->Root);
			// Children of Fruits with the path key of the extra item, which the view hides
			Fixture->ExcludedRows.Add(Fixture->AddItem(TEXT("Apricot"), Fruits));
			const RowHandle HiddenApricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			Storage->ChangeColumns(HiddenApricot).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->bQueryNeedsTestTag = true;
			const RowHandle OutOfQueryApricot = Fixture->AddItem(TEXT("Apricot"), Fruits);
			Storage->ChangeColumns(OutOfQueryApricot).Remove<FNavigableContentViewTestTag>().Commit();
			const TSharedRef<TArray<RowHandle>> AskedLocations = MakeShared<TArray<RowHandle>>();
			Fixture->FindExtraItems = [Fruits, Apricot, AskedLocations](RowHandle Location)
			{
				AskedLocations->Add(Location);
				return Location == Fruits ? TArray<RowHandle>({ Apricot }) : TArray<RowHandle>();
			};
			const FName SourceName(TEXT("NavigableContentViewTestSource"));
			RegisterFixtureSourceFactory(SourceName, Storage, Fixture->MakeInitParams());
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
				IContentBrowserSingleton::Get().UnregisterContentSourceFactory(SourceName);
			};
			auto GetRows = [](TConstArrayView<FPaletteItem> Items)
			{
				TArray<RowHandle> Rows;
				for (const FPaletteItem& Item : Items)
				{
					Rows.Add(Item.Row);
				}
				return Rows;
			};
			bool bHasMore = false;
			const TArray<FPaletteItem> SearchItems = GetPaletteItems(CreatePalette(SourceName, TEXT("Fruit"), {}, TEXT("ap"), {}), 100, bHasMore);
			if (!TestEqual(TEXT("The child and the extra item which match the saved word"), GetRows(SearchItems), TArray<RowHandle>({ Apple, Apricot })))
			{
				return;
			}
			const FName PickedId = CreatePalette(SourceName, TEXT("Picked"), {}, FString(), { SearchItems[1].PathKey });
			AskedLocations->Reset();
			const TArray<FPaletteItem> PickedItems = GetPaletteItems(PickedId, 100, bHasMore);
			TestEqual(TEXT("The picked extra item, without the hidden rows of its path key"), GetRows(PickedItems), TArray<RowHandle>({ Apricot }));
			TestFalse(TEXT("No location off the path of the picked item is asked"), AskedLocations->Contains(Veggies));

			// A shown child of Fruits with the path key of the extra item
			Fixture->AddItem(TEXT("Apricot"), Fruits);
			UToolMenu* Menu = NewObject<UToolMenu>();
			FillPaletteMenu(Menu, CreatePalette(SourceName, TEXT("Apricots"), {}, TEXT("apricot"), {}));
			const FToolMenuSection* Section = Menu->FindSection(TEXT("PaletteItems"));
			if (!Section)
			{
				AddError(TEXT("The menu has no section of the palette items"));
				return;
			}
			if (TestEqual(TEXT("The menu entries of the two items of one path key"), Section->Blocks.Num(), 2))
			{
				TestEqual(TEXT("The name of the first entry, which a hidden entry of the menu editing keeps"), Section->Blocks[0].Name, FName(SearchItems[1].PathKey));
			}
		});

		It("Drags the current row of the path of an entry of the Add menu", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const FName SourceName(TEXT("NavigableContentViewTestSource"));
			RegisterFixtureSourceFactory(SourceName, Storage, Fixture->MakeInitParams());
			const TArray<FContentSourcePalette> SavedPalettes = UContentSourcePaletteSettings::Get()->Palettes;
			ON_SCOPE_EXIT
			{
				UContentSourcePaletteSettings::Get()->Palettes = SavedPalettes;
				UContentSourcePaletteSettings::Get()->SaveConfig();
				SyncWithSettings();
				IContentBrowserSingleton::Get().UnregisterContentSourceFactory(SourceName);
			};
			UToolMenu* Menu = NewObject<UToolMenu>();
			FillPaletteMenu(Menu, CreatePalette(SourceName, TEXT("Apples"), {}, TEXT("apple"), {}));
			const FToolMenuSection* Section = Menu->FindSection(TEXT("PaletteItems"));
			if (!TestNotNull(TEXT("The section of the palette items"), Section) || !TestEqual(TEXT("One entry"), Section->Blocks.Num(), 1)
				|| !TestTrue(TEXT("The entry of the item, not the entry of no item"), Section->Blocks[0].MakeCustomWidget.IsBound()))
			{
				return;
			}
			const TSharedRef<SWidget> Entry = Section->Blocks[0].MakeCustomWidget.Execute(FToolMenuContext(), FToolMenuCustomWidgetContext());
			// A view moves or copies the rows of the drag on a drop, as "Takes a drag of its items over a location" checks
			auto GetDraggedRows = [&Entry]()
			{
				const TSharedPtr<FDragDropOperation> Operation = Entry->OnDragDetected(FGeometry(), FPointerEvent()).GetDragDropContent();
				return Operation && Operation->IsOfType<TedsContentBrowser::Private::FContentSourceRowDragDropOp>()
					? StaticCastSharedPtr<TedsContentBrowser::Private::FContentSourceRowDragDropOp>(Operation)->GetDraggedRows().Rows : TArray<RowHandle>();
			};
			TestEqual(TEXT("A drag of the entry of an item with no asset carries the row of the item"), GetDraggedRows(), TArray<RowHandle>({ Apple }));
			// The Size Map and the other drop targets of assets take each FAssetDragDropOp, even one with no asset
			const TSharedPtr<FDragDropOperation> RowOperation = Entry->OnDragDetected(FGeometry(), FPointerEvent()).GetDragDropContent();
			TestTrue(TEXT("A drag of the entry of an item with no asset is no asset drag"), RowOperation && !RowOperation->IsOfType<FAssetDragDropOp>());

			// As a refresh of the content source which replaces its rows while the menu is open
			Storage->RemoveRow(Apple);
			const RowHandle NewApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			TestEqual(TEXT("After a refresh, the drag carries the new row of the path of the item"), GetDraggedRows(), TArray<RowHandle>({ NewApple }));

			// As a refresh which also hides the location of the item, below which the search of the palette lists no row
			Storage->RemoveRow(NewApple);
			Storage->ChangeColumns(Fruits).AddZeroed<FHideRowFromUITag>().Commit();
			Fixture->AddItem(TEXT("Apple"), Fruits);
			TestTrue(TEXT("After a refresh which hides the location of the item, the drag carries no row"), GetDraggedRows().IsEmpty());
		});

		It("Makes an asset drag for a drag with an asset, which the viewports place", [this]()
		{
			const TSharedRef<FDragDropOperation> Operation = TedsContentBrowser::Private::MakeContentSourceDragDropOp({ FAssetData(UObject::StaticClass()) },
				TEXT("NavigableContentViewTestSource"), {}, {});
			TestTrue(TEXT("A drag with an asset is an FContentSourceAssetDragDropOp"), Operation->IsOfType<TedsContentBrowser::Private::FContentSourceAssetDragDropOp>());
		});
	});

	Describe("PaletteEntryNames", [this]()
	{
		It("Names each entry of the Add menu once, whatever the order of the items", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			auto MakeItem = [](const TCHAR* Name, const TCHAR* PathKey)
			{
				return FPaletteItem{ .Name = Name, .PathKey = PathKey };
			};
			// Two items with no name and no path key, whose key gives NAME_None with any number
			const TArray<FName> UnnamedNames = MakePaletteEntryNames({ MakeItem(TEXT(""), TEXT("")), MakeItem(TEXT(""), TEXT("")) });
			if (TestEqual(TEXT("A name for each item with no name"), UnnamedNames.Num(), 2))
			{
				TestTrue(TEXT("Two names, none of them None"), !UnnamedNames[0].IsNone() && !UnnamedNames[1].IsNone() && UnnamedNames[0] != UnnamedNames[1]);
			}

			// FName reads "/Fruits/Kiwi_0" as "/Fruits/Kiwi" with a number, the name of a second "/Fruits/Kiwi"
			const TArray<FName> NumberedNames = MakePaletteEntryNames({ MakeItem(TEXT("Kiwi"), TEXT("/Fruits/Kiwi")), MakeItem(TEXT("Kiwi"), TEXT("/Fruits/Kiwi")),
				MakeItem(TEXT("Kiwi_0"), TEXT("/Fruits/Kiwi_0")) });
			if (TestEqual(TEXT("A name for each item of a shared path key"), NumberedNames.Num(), 3))
			{
				TestEqual(TEXT("The first item of the shared key keeps its key"), NumberedNames[0], FName(TEXT("/Fruits/Kiwi")));
				TestEqual(TEXT("The item of the key with a number keeps its key"), NumberedNames[2], FName(TEXT("/Fruits/Kiwi_0")));
				TestTrue(TEXT("The second item of the shared key takes another name"), NumberedNames[1] != NumberedNames[0] && NumberedNames[1] != NumberedNames[2]);
			}

			// FName ignores case, so the two keys share a name, which goes to the same item in both orders
			const FPaletteItem UpperKiwi = MakeItem(TEXT("Kiwi"), TEXT("/Fruits/Kiwi"));
			const FPaletteItem LowerKiwi = MakeItem(TEXT("kiwi"), TEXT("/Fruits/kiwi"));
			const TArray<FName> FirstOrderNames = MakePaletteEntryNames({ UpperKiwi, LowerKiwi });
			const TArray<FName> SecondOrderNames = MakePaletteEntryNames({ LowerKiwi, UpperKiwi });
			if (TestEqual(TEXT("A name for each item of the first order"), FirstOrderNames.Num(), 2) && TestEqual(TEXT("A name for each item of the second order"), SecondOrderNames.Num(), 2))
			{
				TestTrue(TEXT("The two items of a key in two cases take two names"), FirstOrderNames[0] != FirstOrderNames[1]);
				TestEqual(TEXT("The item of the upper case key keeps its name in another order"), SecondOrderNames[1], FirstOrderNames[0]);
				TestEqual(TEXT("The item of the lower case key keeps its name in another order"), SecondOrderNames[0], FirstOrderNames[1]);
			}
		});

		It("Names the second entry of a path key apart from a key which ends in a number", [this]()
		{
			using namespace TedsContentBrowser::Private::Palettes;
			const FPaletteItem Kiwi{ .Name = TEXT("Kiwi"), .PathKey = TEXT("/Fruits/Kiwi") };
			// FName(TEXT("/Fruits/Kiwi"), 1) is the name of the key "/Fruits/Kiwi_0", whose saved customization stays when the menu
			// does not list its item
			const TArray<FName> Names = MakePaletteEntryNames({ Kiwi, Kiwi });
			if (TestEqual(TEXT("A name for each item of the shared path key"), Names.Num(), 2))
			{
				TestEqual(TEXT("The name of the second item"), Names[1], FName(TEXT("/Fruits/Kiwi|1")));
			}
		});
	});

	Describe("Paths", [this]()
	{
		It("GoesToATypedPath", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Fixture->AddItem(TEXT("Seed"), Apple);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->NavigateToPath(TEXT("/Fruits"));
			TestEqual(TEXT("The row after a folder path"), GetCurrentRow(*View), Fruits);

			View->NavigateToPath(TEXT("/"));
			TestEqual(TEXT("The row after the root path"), GetCurrentRow(*View), Fixture->Root);

			View->NavigateToPath(TEXT("/Fruits/"));
			TestEqual(TEXT("The row after a folder path with a final '/'"), GetCurrentRow(*View), Fruits);

			View->NavigateToPath(TEXT("/"));
			TestEqual(TEXT("The row after the root path"), GetCurrentRow(*View), Fixture->Root);

			View->NavigateToPath(TEXT("/Fruits/Apple"));
			TestEqual(TEXT("The row after an item path is the folder of the item"), GetCurrentRow(*View), Fruits);

			View->NavigateToPath(TEXT("/"));
			View->NavigateToPath(TEXT("/Fruits/Apple/Seed"));
			TestEqual(TEXT("The row after a path below an item stays, as the view shows no row inside an item"), GetCurrentRow(*View), Fixture->Root);

			View->NavigateToPath(TEXT("/Fruits"));
			View->NavigateToPath(TEXT("/Missing"));
			TestEqual(TEXT("The row after a path with no row stays"), GetCurrentRow(*View), Fruits);
		});

		It("FindsARowByTheLabelsOfItsPath", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle LowerFruits = Fixture->AddFolder(TEXT("fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Fixture->AddItem(TEXT("Seed"), Apple);
			const RowHandle DottedFolder = Fixture->AddFolder(TEXT("Verse.org"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			TestEqual(TEXT("The root"), View->FindLocationByPath(TEXT("/")), Fixture->Root);
			TestTrue(TEXT("No row inside an item"), View->FindListedItemsByPath(TEXT("/Fruits/Apple/Seed")).IsEmpty());
			TestEqual(TEXT("A folder with a '.' in its label"), View->FindLocationByPath(TEXT("/Verse.org")), DottedFolder);
			TestEqual(TEXT("No row for an empty label"), View->FindLocationByPath(TEXT("/Fruits//Apple")), RowHandle(InvalidRowHandle));
			TestEqual(TEXT("An item"), View->FindListedItemsByPath(TEXT("/Fruits/Apple")), TArray<RowHandle>({ Apple }));
			TestEqual(TEXT("A label in another case"), View->FindListedItemsByPath(TEXT("/Fruits/APPLE")), TArray<RowHandle>({ Apple }));

			const RowHandle AppleFolder = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle Core = Fixture->AddItem(TEXT("Core"), AppleFolder);
			TestEqual(TEXT("The folder of a label which an item also has, before a '/'"), View->FindListedItemsByPath(TEXT("/Fruits/Apple/Core")), TArray<RowHandle>({ Core }));
			TestEqual(TEXT("The folder of a label which an item also has, at the end, as a breadcrumb names a folder"), View->FindLocationByPath(TEXT("/Fruits/Apple")), AppleFolder);
			TestEqual(TEXT("The label with the same case"), View->FindLocationByPath(TEXT("/fruits")), LowerFruits);
			TestEqual(TEXT("No row for a missing label"), View->FindLocationByPath(TEXT("/Fruits/Pear")), RowHandle(InvalidRowHandle));
			TestEqual(TEXT("No row for a text which is not a path"), View->FindLocationByPath(TEXT("Fruits")), RowHandle(InvalidRowHandle));
		});
	});

	Describe("Favorites", [this]()
	{
		It("Reads a saved favorite with no final '/' as the location of its path", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TedsContentBrowser::Private::Favorites::SetPathKeys(ContentSource->GetName(), { TEXT("/Fruits") });
			// The view updates its favorites on the next tick
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestEqual(TEXT("The location of the path is the favorite, not the item"), View->GetFavoriteRows(), TArray<RowHandle>({ Fruits }));
			TestSavedFavorites(TEXT("The favorite is saved as a location"), ContentSource->GetName(), { TEXT("/Fruits/") });
		});

		It("ListsTheFavoritesOfItsRows", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			const RowHandle Green = Fixture->AddFolder(TEXT("Green"), Fruits);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Red);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const int32 GreenColumnCount = CountColumns(Green);
			View->ToggleFavorite(Red);
			View->ToggleFavorite(Apple);
			View->ToggleFavorite(Green);
			TestEqual(TEXT("The favorites in the order of the clicks, with no item"), View->GetFavoriteRows(), TArray<RowHandle>({ Red, Green }));
			const TArray<RowHandle> Entries = View->GetFavoriteEntryRows();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestEqual(TEXT("A favorite row for each favorite"), Entries.Num(), 2) || !TestTrue(TEXT("The tree shows the favorites"), UpdateTreeUntilItHolds(Tree, Entries)))
			{
				return;
			}
			TestTrue(TEXT("The favorites under their heading"), Tree->GetSection(Entries[0]) == SNavigableContentView::ESourcesSection::Favorites
				&& Tree->GetSection(Entries[1]) == SNavigableContentView::ESourcesSection::Favorites);
			TestTrue(TEXT("The Favorites heading shows"), Tree->NavigationTreeRows->GetRows().Contains(Tree->SectionRows[static_cast<int32>(SNavigableContentView::ESourcesSection::Favorites)]));
			TestEqual(TEXT("The favorite adds no column to its row"), CountColumns(Green), GreenColumnCount);
			TestTrue(TEXT("A query of the favorites by the tag finds the favorite"), IsTaggedFavorite(Green));

			Tree->NavigationTree->SetSelection(Entries[0], true, ESelectInfo::OnMouseClick);
			TestEqual(TEXT("The row after a click on a favorite folder"), GetCurrentRow(*View), Red);
			TestTrue(TEXT("The favorite stays selected in place of its folder"), Tree->NavigationTree->IsSelected(Entries[0]) && !Tree->NavigationTree->IsSelected(Red));

			View->ToggleFavorite(Red);
			View->ToggleFavorite(Green);
			TestTrue(TEXT("No favorite after a second click on each"), View->GetFavoriteRows().IsEmpty());
			TestFalse(TEXT("No tag after the removal"), IsTaggedFavorite(Green));
		});

		It("GivesAFavoriteTheToolTipOfItsItem", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->ToggleFavorite(Fruits);
			if (!TestEqual(TEXT("A favorite row"), View->GetFavoriteEntryRows().Num(), 1))
			{
				return;
			}
			// The favorite row has none of the columns of its item, so the tooltip factory of the favorites matches it
			bool bMatchesFavoriteToolTip = false;
			StorageUi->CreateWidgetConstructors(StorageUi->FindPurpose(UE::Editor::DataStorage::SRowToolTip::RowToolTipPurposeID),
				UE::Editor::DataStorage::IUiProvider::EMatchApproach::LongestMatch, View->GetFavoriteEntryRows()[0],
				FGenericMetaDataView(UE::Editor::DataStorage::FMetaData()),
				[&bMatchesFavoriteToolTip](UE::Editor::DataStorage::IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
				{
					bMatchesFavoriteToolTip |= Constructor && Constructor->GetTypeInfo() == FContentSourceFavoriteToolTipWidgetConstructor::StaticStruct();
					return true;
				});
			TestTrue(TEXT("The favorite has the tooltip of the favorites"), bMatchesFavoriteToolTip);
		});

		It("SharesTheFavoritesWithEachViewOfTheContentSource", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView();
			View->ToggleFavorite(Fruits);
			TestEqual(TEXT("The other view lists the new favorite"), OtherView->GetFavoriteRows(), TArray<RowHandle>({ Fruits }));
			View->ToggleFavorite(Fixture->Root);
			TestEqual(TEXT("The root cannot be a favorite"), View->GetFavoriteRows(), TArray<RowHandle>({ Fruits }));
		});

		It("KeepsTheFavoriteOfARenamedRowAtItsPlace", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddFolder(TEXT("Pear"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->ToggleFavorite(Apple);
			View->ToggleFavorite(Pear);

			Storage->GetColumn<FTypedElementLabelColumn>(Apple)->Label = TEXT("Quince");
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			// The view updates its favorites on the next tick
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestSavedFavorites(TEXT("The renamed favorite keeps its place"), ContentSource->GetName(),
				{ TEXT("/Fruits/Quince/"), TEXT("/Fruits/Pear/") });
			TestEqual(TEXT("The renamed row is still a favorite"), View->GetFavoriteRows(), TArray<RowHandle>({ Apple, Pear }));
		});

		It("MovesAFavoriteAboveOrBelowAnother", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddFolder(TEXT("Pear"), Fruits);
			const RowHandle Plum = Fixture->AddFolder(TEXT("Plum"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->ToggleFavorite(Apple);
			View->ToggleFavorite(Pear);
			View->ToggleFavorite(Plum);

			View->MoveFavorite(Apple, Plum, /*bBelow=*/ true);
			TestEqual(TEXT("The first favorite below the last"), View->GetFavoriteRows(), TArray<RowHandle>({ Pear, Plum, Apple }));
			View->MoveFavorite(Apple, Pear, /*bBelow=*/ false);
			TestEqual(TEXT("The last favorite above the first"), View->GetFavoriteRows(), TArray<RowHandle>({ Apple, Pear, Plum }));
		});

		It("TakesTheFolderFavoritesOfTheContentBrowserOnce", [this]()
		{
			namespace Favorites = TedsContentBrowser::Private::Favorites;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddFolder(TEXT("Beets"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const FString Mount(TedsContentBrowser::Tests::FFixtureContentSource::FolderMount);

			Favorites::ImportFolderFavorites(*ContentSource, { TEXT("/Game/Maps") });
			TestSavedFavorites(TEXT("No favorite for a folder the content source does not show"), ContentSource->GetName(), {});
			Favorites::ImportFolderFavorites(*ContentSource, { TEXT("/Game/Maps"), Mount + TEXT("Fruits") });
			TestSavedFavorites(TEXT("The folder the content source shows, after an import with none"), ContentSource->GetName(),
				{ TEXT("/Fruits/") });
			Favorites::ImportFolderFavorites(*ContentSource, { Mount + TEXT("Beets") });
			TestSavedFavorites(TEXT("No second import"), ContentSource->GetName(), { TEXT("/Fruits/") });

			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TestEqual(TEXT("The view lists the imported favorite"), View->GetFavoriteRows(), TArray<RowHandle>({ Fruits }));
		});

		It("MovesTheFavoritesOfARenamedPath", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddFolder(TEXT("Pear"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->ToggleFavorite(Fruits);
			View->ToggleFavorite(Apple);
			View->ToggleFavorite(Pear);

			// As a rename of an asset, which gives its item a new row at the new path
			UE::Editor::ContentBrowser::RenameFavorites(*Storage, ContentSource->GetName(), TEXT("/Fruits/"), TEXT("/Food/"));
			TestSavedFavorites(TEXT("The folder and the rows below it move, each at its place"), ContentSource->GetName(),
				{ TEXT("/Food/"), TEXT("/Food/Apple/"), TEXT("/Food/Pear/") });
		});

		It("GivesAFavoriteTheNewRowOfItsPath", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->ToggleFavorite(Apple);

			// As a compile which replaces the rows of the content source
			Storage->RemoveRow(Apple);
			ContentSource->OnItemsChanged().Broadcast({});
			// The view updates its favorites on the next tick
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestTrue(TEXT("No favorite while the row of its path is gone"), View->GetFavoriteRows().IsEmpty());
			TestFalse(TEXT("No tag while the row of its path is gone"), IsTaggedFavorite(Apple));
			TestSavedFavorites(TEXT("The favorite stays saved"), ContentSource->GetName(),
				{ TEXT("/Fruits/Apple/") });

			const RowHandle NewApple = Fixture->AddFolder(TEXT("Apple"), Fruits);
			ContentSource->OnItemsChanged().Broadcast({});
			// The view updates its favorites on the next tick
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestEqual(TEXT("The new row of the path is the favorite"), View->GetFavoriteRows(), TArray<RowHandle>({ NewApple }));
			TestTrue(TEXT("The favorite of the new row has the tag"), IsTaggedFavorite(NewApple));
		});
	});

	Describe("BackAndForward", [this]()
	{
		It("GoesBackAndForwardThroughTheVisitedFolders", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestFalse(TEXT("No back at the start"), View->CanGoBack());

			View->NavigateTo(Fruits);
			View->NavigateTo(Red);
			View->GoBack();
			TestEqual(TEXT("The row after one back"), GetCurrentRow(*View), Fruits);
			View->GoBack();
			TestEqual(TEXT("The row after two backs"), GetCurrentRow(*View), Fixture->Root);
			TestFalse(TEXT("No back at the first row"), View->CanGoBack());

			View->GoForward();
			TestEqual(TEXT("The row after a forward"), GetCurrentRow(*View), Fruits);

			View->NavigateTo(Fish);
			TestFalse(TEXT("A new row is the last entry"), View->CanGoForward());
			View->GoBack();
			TestEqual(TEXT("The row after a back from the new row"), GetCurrentRow(*View), Fruits);
		});

		It("SkipsARemovedFolder", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			View->NavigateTo(Fish);
			Storage->RemoveRow(Fruits);

			View->GoBack();
			TestEqual(TEXT("The row after a back over a removed row"), GetCurrentRow(*View), Fixture->Root);
		});

		It("OffersNoBackToTheShownFolderAfterTheCurrentFolderIsRemoved", [this]()
		{
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fish);
			Storage->RemoveRow(Fish);
			View->OnNavigableRowsChanged();

			TestEqual(TEXT("The view goes to the root"), GetCurrentRow(*View), Fixture->Root);
			TestFalse(TEXT("No back to the root which is shown"), View->CanGoBack());
		});

		It("FollowsTheNewRowsOfTheFoldersAtTheSamePaths", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);
			View->NavigateTo(Fish);
			// A compile replaces the rows of the Verse paths, with a new row at the same path
			Storage->RemoveRow(Fish);
			const RowHandle NewFish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			Storage->RemoveRow(Fruits);
			const RowHandle NewFruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			View->OnNavigableRowsChanged();
			TestEqual(TEXT("The view stays in the folder at the path of its replaced row"), GetCurrentRow(*View), NewFish);

			View->GoBack();
			TestEqual(TEXT("The row after a back to a replaced row"), GetCurrentRow(*View), NewFruits);
		});

		It("GoesBackToAFolderRenamedInPlace", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Fish = Fixture->AddFolder(TEXT("Fish"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			View->NavigateTo(Fruits);
			View->NavigateTo(Fish);

			Storage->GetColumn<FTypedElementLabelColumn>(Fruits)->Label = TEXT("Food");
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			View->OnNavigableRowsChanged();

			View->GoBack();
			TestEqual(TEXT("The row after a back is the renamed folder, not the new folder at its old path"), GetCurrentRow(*View), Fruits);
		});
	});

	Describe("Details", [this]()
	{
		It("ShowsTheSelectedRowsElseTheCurrentFolderOnceThePanelShows", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fruits);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceDetailsPanel> Panel = GetDetailsPanel(*View);
			if (!Panel)
			{
				AddError(TEXT("The view has no details panel"));
				return;
			}
			View->NavigateToFolders({ Fruits });
			TestFalse(TEXT("The details panel is hidden by default"), View->ShowsDetailsPanel());
			TestTrue(TEXT("A hidden panel builds no details"), Panel->DetailsRows.IsEmpty());

			ShowDetailsPanel(*View);
			TestEqual(TEXT("The current folder with no selection"), Panel->DetailsRows, TArray<RowHandle>({ Fruits }));
			TestTrue(TEXT("The name of the folder"), GetVisibleTexts(GetShownDetails(*View)).Contains(TEXT("Fruits")));

			UpdateShownRows(*View);
			View->SelectRowsOnNextTick({ Apple });
			TestTrue(TEXT("The item is selected"), IsSelectedAfterTicks(*View, Apple));
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestEqual(TEXT("The selected item"), Panel->DetailsRows, TArray<RowHandle>({ Apple }));
			TestTrue(TEXT("The name of the item"), GetVisibleTexts(GetShownDetails(*View)).Contains(TEXT("Apple")));

			View->SelectRowsOnNextTick({ Apple, Beet });
			TestTrue(TEXT("Both items are selected"), IsSelectedAfterTicks(*View, Beet));
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestEqual(TEXT("The summary of both items"), Panel->DetailsRows.Num(), 2);

			View->ClearSelection();
			TestEqual(TEXT("The current folder again"), Panel->DetailsRows, TArray<RowHandle>({ Fruits }));

			ShowDetailsPanel(*View, false);
			TestTrue(TEXT("A hidden panel keeps no details"), Panel->DetailsRows.IsEmpty());
			TestFalse(TEXT("A hidden panel keeps no name"), GetVisibleTexts(GetShownDetails(*View)).Contains(TEXT("Fruits")));
			ShowDetailsPanel(*View);
			TestEqual(TEXT("The details again once the panel shows"), Panel->DetailsRows, TArray<RowHandle>({ Fruits }));
		});

		It("ShowsNoDetailsForTheRootWithNoSelection", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			ShowDetailsPanel(*View);
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceDetailsPanel> Panel = GetDetailsPanel(*View);
			if (!Panel)
			{
				AddError(TEXT("The view has no details panel"));
				return;
			}
			UpdateShownRows(*View);
			TestEqual(TEXT("The root as the details row"), Panel->DetailsRows, TArray<RowHandle>({ Fixture->Root }));
			const TArray<FString> Texts = GetVisibleTexts(GetShownDetails(*View));
			TestTrue(TEXT("The root, which has no details constructor, shows no details"), Texts.Contains(TEXT("Select an item to see its details")));
			TestFalse(TEXT("No summary of the rows inside the root"), Texts.Contains(TEXT("Apple")));
		});

		It("BuildsTheDetailsAgainWhenTheContentSourceChangesTheirRow", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			ShowDetailsPanel(*View);
			UpdateShownRows(*View);
			View->SelectRowsOnNextTick({ Apple });
			TestTrue(TEXT("The item is selected"), IsSelectedAfterTicks(*View, Apple));
			FTSTicker::GetCoreTicker().Tick(0.f);
			const TSharedPtr<SWidget> Details = GetShownDetails(*View);

			ContentSource->OnItemsChanged().Broadcast({ Beet });
			TestTrue(TEXT("Another changed row keeps the details"), GetShownDetails(*View) == Details);
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			TestTrue(TEXT("A change of the shown row builds new details"), GetShownDetails(*View) != Details);
		});

		It("GivesTheTextOfEachColumnButTheNameColumn", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column);
			TArray<FName> Ids;
			for (const SNavigableContentView::FColumnText& ColumnText : View->GetColumnTexts(Apple))
			{
				Ids.Add(ColumnText.Id);
			}
			TestEqual(TEXT("The Type and the Path columns, in their order"), Ids, TArray<FName>({
				FName(FNavigableContentViewTestTypeColumnDummyTag::StaticStruct()->GetPathName()),
				FName(FNavigableContentViewTestPathColumnDummyTag::StaticStruct()->GetPathName()) }));
		});

		It("SavesTheDetailsPanel", [this]()
		{
			const FName SettingsName = MakeSavedSettingsName();
			{
				const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, SettingsName);
				ShowDetailsPanel(*View);
			}
			TestTrue(TEXT("The next view shows the panel"), Fixture->MakeView(EAssetViewType::Tile, SettingsName)->ShowsDetailsPanel());
		});

		It("KeepsHalfTheHeightOfShortDetailsForTheLinesUnderThePreview", [this]()
		{
			using namespace UE::Editor::ContentBrowser;

			FItemDetails ItemDetails;
			ItemDetails.Name = FText::FromString(TEXT("Apple"));
			ItemDetails.Properties.Add({ .Id = TEXT("Size"), .Label = FText::FromString(TEXT("Size")), .Value = FText::FromString(TEXT("Small")) });
			const TSharedRef<SWidget> Details = MakeItemDetailsWidget(MoveTemp(ItemDetails), FGenericMetaDataView(UE::Editor::DataStorage::FMetaData()));
			Details->SlatePrepass(1.f);
			auto ArrangeAt = [&Details](const FVector2f& Size)
			{
				FArrangedChildren Arranged(EVisibility::Visible);
				Details->ArrangeChildren(FGeometry::MakeRoot(Size, FSlateLayoutTransform()), Arranged);
				return Arranged;
			};

			const FArrangedChildren Tall = ArrangeAt(FVector2f(300.f, 800.f));
			if (TestTrue(TEXT("The preview and the lines"), Tall.Num() >= 2))
			{
				TestEqual(TEXT("The full preview"), Tall[0].Geometry.GetLocalSize().Y, 256.f);
				TestEqual(TEXT("The lines are below the preview"), Tall[1].Geometry.Position.Y, 256.f + 8.f);
			}
			// Short and wide, as details below the items
			const FArrangedChildren Short = ArrangeAt(FVector2f(900.f, 200.f));
			if (TestTrue(TEXT("The preview and the lines of short details"), Short.Num() >= 2))
			{
				TestEqual(TEXT("The preview takes half the height of short details"), Short[0].Geometry.GetLocalSize().Y, 100.f);
				TestEqual(TEXT("The lines stay below the preview"), Short[1].Geometry.Position, FVector2f(0.f, 108.f));
			}
		});

		It("ShowsTheLinesWhichTheLayoutOfTheirTypeShowsForEachContentSource", [this]()
		{
			using namespace UE::Editor::ContentBrowser;

			const FName ContentSourceName(*FString::Printf(TEXT("NavigableContentViewTest%s"), *FGuid::NewGuid().ToString()));
			const FName OtherContentSourceName(*FString::Printf(TEXT("NavigableContentViewTest%s"), *FGuid::NewGuid().ToString()));
			auto MakeDetails = [](FName InContentSourceName, FName LayoutType)
			{
				FItemDetails Details;
				Details.Name = FText::FromString(TEXT("Apple"));
				Details.LayoutType = LayoutType;
				Details.Properties.Add({ .Id = TEXT("Size"), .Label = FText::FromString(TEXT("Size")), .Value = FText::FromString(TEXT("Small")) });
				Details.Properties.Add({ .Id = TEXT("Color"), .Label = FText::FromString(TEXT("Color")), .Value = FText::FromString(TEXT("Red")), .bShownByDefault = false });
				Details.Properties.Add({ .Id = TEXT("Taste"), .Label = FText::FromString(TEXT("Taste")), .Value = FText::GetEmpty() });
				UE::Editor::DataStorage::FMetaData Arguments;
				Arguments.AddOrSetMutableData(TedsContentBrowser::Private::ItemDetailsContentSourceArgument, InContentSourceName.ToString());
				return MakeItemDetailsWidget(MoveTemp(Details), FGenericMetaDataView(Arguments));
			};
			const TSharedRef<SWidget> Details = MakeDetails(ContentSourceName, TEXT("Fruit"));
			// Another type in other case, which shares the lines, and the same type of another content source, which does not
			const TSharedRef<SWidget> OtherCaseDetails = MakeDetails(ContentSourceName, TEXT("fruit"));
			const TSharedRef<SWidget> OtherSourceDetails = MakeDetails(OtherContentSourceName, TEXT("Fruit"));
			TArray<FString> Texts = GetVisibleTexts(Details);
			TestTrue(TEXT("A line shown by default"), Texts.Contains(TEXT("Size")));
			TestFalse(TEXT("A line hidden by default"), Texts.Contains(TEXT("Color")));
			TestFalse(TEXT("A line with no value"), Texts.Contains(TEXT("Taste")));

			UNavigableContentViewSettings* Settings = UNavigableContentViewSettings::Get();
			FItemDetailsLayout& Layout = Settings->DetailsLayouts.FindOrAdd(ContentSourceName).Layouts.FindOrAdd(TEXT("Fruit"));
			Layout.ShownLines = { { TEXT("Size"), false }, { TEXT("Color"), true } };
			Settings->OnDetailsLayoutChanged.Broadcast(ContentSourceName, TEXT("Fruit"));
			for (const TSharedRef<SWidget>& Changed : { Details, OtherCaseDetails })
			{
				Texts = GetVisibleTexts(Changed);
				TestFalse(TEXT("A line which the layout hides"), Texts.Contains(TEXT("Size")));
				TestTrue(TEXT("A line which the layout shows"), Texts.Contains(TEXT("Color")));
			}
			Texts = GetVisibleTexts(OtherSourceDetails);
			TestTrue(TEXT("The lines of another content source stay"), Texts.Contains(TEXT("Size")) && !Texts.Contains(TEXT("Color")));
			Settings->DetailsLayouts.Remove(ContentSourceName);
		});
	});

	Describe("Collections", [this]()
	{
		It("Lists the items of a static collection", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fruits);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The items are added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Apple, Pear }));
			View->NavigateTo(Fruits);

			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of the collection"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));
			TestTrue(TEXT("No current location"), View->GetCurrentFolders().IsEmpty());

			TestTrue(TEXT("The item is removed from the collection"), View->GetContentSource()->RemoveRowsFromCollection(Collection, { Pear }));
			UpdateShownRows(*View);
			TestEqual(TEXT("A removed line leaves the view"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("Lists an extra item of a static collection", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The items are added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Apple, Pear }));

			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("The child and the extra item of the collection"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));
		});

		It("Hides an extra item of an open static collection once the content source removes its location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Exotic, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : Location == Exotic ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TestTrue(TEXT("The item is added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Kiwi }));
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			if (!TestEqual(TEXT("The extra item of the collection"), GetShownRows(*View), TArray<RowHandle>({ Kiwi })))
			{
				return;
			}
			Storage->RemoveRow(Exotic);
			ContentSource->OnItemsChanged().Broadcast({ Exotic });
			UpdateShownRows(*View);
			TestTrue(TEXT("No item of the removed location"), GetShownRows(*View).IsEmpty());
		});

		It("Hides a child of an extra location of an open static collection once the content source removes the location", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Exotic = Fixture->AddFolder(TEXT("Exotic"), InvalidRowHandle);
			const RowHandle Kiwi = Fixture->AddItem(TEXT("Kiwi"), Exotic);
			Fixture->FindExtraItems = [Fruits, Exotic](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Exotic }) : TArray<RowHandle>();
			};
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TestTrue(TEXT("The item is added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Kiwi }));
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			if (!TestEqual(TEXT("The child of the extra location"), GetShownRows(*View), TArray<RowHandle>({ Kiwi })))
			{
				return;
			}
			Storage->RemoveRow(Exotic);
			ContentSource->OnItemsChanged().Broadcast({ Exotic });
			UpdateShownRows(*View);
			TestTrue(TEXT("No child of the removed location"), GetShownRows(*View).IsEmpty());
		});

		It("Lists the extra items which match the search of a dynamic collection", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), InvalidRowHandle);
			Fixture->FindExtraItems = [Fruits, Pear](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ Pear }) : TArray<RowHandle>();
			};
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Pears"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("food=Pear")));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->NavigateTo(Fruits);

			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("The extra item which matches the search"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
		});

		It("Hides an item of a static collection which its location does not list", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Hidden = Fixture->AddFolder(TEXT("Hidden"), Fixture->Root);
			Storage->ChangeColumns(Hidden).AddZeroed<FHideRowFromUITag>().Commit();
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Hidden);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The items are added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Apple, Pear }));
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("No item of a hidden folder"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("Hides an item of an open static collection once its location becomes hidden", [this]()
		{
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TestTrue(TEXT("The items are added to the collection"), ContentSource->AddRowsToCollection(Collection, { Apple, Pear }));
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of the collection"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));

			Storage->ChangeColumns(Fruits).AddZeroed<FHideRowFromUITag>().Commit();
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			UpdateShownRows(*View);
			TestEqual(TEXT("No item of the hidden location"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
		});

		It("Hides an item of an open static collection once a location above it stops being navigable", [this]()
		{
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->AddFolder(TEXT("Red"), Fruits));
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			TestTrue(TEXT("The items are added to the collection"), ContentSource->AddRowsToCollection(Collection, { Apple, Pear }));
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of the collection"), GetShownRows(*View), TArray<RowHandle>({ Apple, Pear }));

			Storage->ChangeColumns(Fruits).Remove<FFolderTag>().Commit();
			ContentSource->OnItemsChanged().Broadcast({ Fruits });
			UpdateShownRows(*View);
			TestEqual(TEXT("No item below the location which is no longer navigable"), GetShownRows(*View), TArray<RowHandle>({ Pear }));
		});

		It("Hides an item of a static collection which the query of the content source does not match", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The items are added to the collection"), View->GetContentSource()->AddRowsToCollection(Collection, { Apple, Pear }));
			// The query of a view with a navigation tree matches the rows with a label
			Storage->ChangeColumns(Pear).Remove<FTypedElementLabelColumn>().Commit();
			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqual(TEXT("No item which the query does not match"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("Lists the items of the child collections of a static collection with the folders hidden", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const RowHandle Pear = Fixture->AddItem(TEXT("Pear"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Food = Collections.CreateCollection(TEXT("Food"), ECollectionStorageMode::Static);
			const FCollectionRef Fruits = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			const FCollectionRef Pears = Collections.CreateCollection(TEXT("Pears"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collections are created"), Food.IsValid() && Fruits.IsValid() && Pears.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("Fruits is a child of Food"), Collections.Container->ReparentCollection(Fruits.Name, Fruits.Type, Food.Name, Food.Type));
			TestTrue(TEXT("Pears is a child of Fruits"), Collections.Container->ReparentCollection(Pears.Name, Pears.Type, Fruits.Name, Fruits.Type));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			TestTrue(TEXT("The items are added to Food"), View->GetContentSource()->AddRowsToCollection(Food, { Beet }));
			TestTrue(TEXT("The items are added to Fruits"), View->GetContentSource()->AddRowsToCollection(Fruits, { Apple }));
			TestTrue(TEXT("The items are added to Pears"), View->GetContentSource()->AddRowsToCollection(Pears, { Apple, Pear }));
			View->SetActiveCollection(Food);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of the collection itself while the folders show"), GetShownRows(*View), TArray<RowHandle>({ Beet }));

			View->SetShowSetting(View->bShowFolders, false);
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of the collection and of its children at every level, each once"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet, Pear }));

			TestTrue(TEXT("The item is removed from Pears"), View->GetContentSource()->RemoveRowsFromCollection(Pears, { Pear }));
			UpdateShownRows(*View);
			TestEqual(TEXT("An item removed from a child collection leaves the view"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			TestTrue(TEXT("The items are added to Pears"), View->GetContentSource()->AddRowsToCollection(Pears, { Pear }));
			UpdateShownRows(*View);
			TestEqual(TEXT("An item added to a child collection shows"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet, Pear }));
			TestTrue(TEXT("Pears is deleted"), Collections.Container->DestroyCollection(Pears.Name, Pears.Type));
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of a deleted child collection leave the view"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			TestTrue(TEXT("Fruits moves to the top level"), Collections.Container->ReparentCollection(Fruits.Name, Fruits.Type, NAME_None, ECollectionShareType::CST_All));
			UpdateShownRows(*View);
			TestEqual(TEXT("The items of a child collection which moves out leave the view"), GetShownRows(*View), TArray<RowHandle>({ Beet }));
		});

		It("Shows the search of a dynamic collection in place of the search of the user while it is open", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Apples"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("food=Apple")));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->AddSearchBadge(TEXT("kind:folder"));
			View->Search->SetSearchText(FText::FromString(TEXT("beet")));

			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqualStringsSensitive(TEXT("The badge of the search of the collection"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple") }));
			TestTrue(TEXT("No search text of the user"), View->Search->GetSearchText().IsEmpty());
			TestEqual(TEXT("The item of all the levels which matches the search"), GetShownRows(*View), TArray<RowHandle>({ Apple }));

			View->NavigateTo(Fixture->Root);
			TestEqualStringsSensitive(TEXT("The badge of the user is back"), GetBadgeQueries(*View), TArray<FString>({ TEXT("kind:folder") }));
			TestEqualSensitive(TEXT("The search text of the user is back"), View->Search->GetSearchText().ToString(), FString(TEXT("beet")));
		});

		It("Puts the search which the content source gives for a dynamic collection in the search", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("RedFruits"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("Class=RedFruit")));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();

			View->SetActiveCollection(Collection);
			UpdateShownRows(*View);
			TestEqualStringsSensitive(TEXT("The badge of the search of the content source"), GetBadgeQueries(*View), TArray<FString>({ TEXT("food:Apple") }));
			TestEqual(TEXT("The item which matches the search"), GetShownRows(*View), TArray<RowHandle>({ Apple }));
		});

		It("Keeps the search which the user edits in a dynamic collection when the collection changes its color", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("RedFruits"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid()))
			{
				return;
			}
			TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("Class=RedFruit")));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetActiveCollection(Collection);
			View->Search->SetSearchBadges({ TEXT("food:Beet") }, {});

			TestTrue(TEXT("The color is set"), Collection.Container->SetCollectionColor(Collection.Name, Collection.Type, FLinearColor::Red));
			const TArray<FString> Badges = GetBadgeQueries(*View);
			if (TestEqual(TEXT("One badge"), Badges.Num(), 1))
			{
				TestEqualSensitive(TEXT("The badge of the user stays"), Badges[0], FString(TEXT("food:Beet")));
			}
		});

		It("Creates a dynamic collection with the search of the view", [this]()
		{
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			if (!TestTrue(TEXT("The container is added"), Collections.Container.IsValid()))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->Search->SetSearchText(FText::FromString(TEXT("food:Apple kind:item ")));
			const TOptional<FCollectionRef> Collection = TedsContentBrowser::Private::Collections::CreateCollection({ .Container = Collections.Container,
				.ShareType = ECollectionShareType::CST_Local, .StorageMode = ECollectionStorageMode::Dynamic, .DynamicQuery = View->MakeDynamicCollectionQuery() },
				TEXT("Fruits"));
			if (!TestTrue(TEXT("The collection is created"), Collection.IsSet()))
			{
				return;
			}
			ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static;
			TestTrue(TEXT("A dynamic collection"), Collection->Container->GetCollectionStorageMode(Collection->Name, Collection->Type, StorageMode)
				&& StorageMode == ECollectionStorageMode::Dynamic);
			FString SavedQuery;
			TestTrue(TEXT("The search is read"), Collection->Container->GetDynamicQueryText(Collection->Name, Collection->Type, SavedQuery));
			TestEqualSensitive(TEXT("The saved search of the view"), SavedQuery, FString(TEXT("food:Apple kind:item")));
		});

		It("Refuses a move of a collection below its own child collection", [this]()
		{
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Fruits = Collections.CreateCollection(TEXT("Fruits"), ECollectionStorageMode::Static);
			const FCollectionRef Apples = Collections.CreateCollection(TEXT("Apples"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collections are created"), Fruits.IsValid() && Apples.IsValid())
				|| !TestTrue(TEXT("Apples is a child of Fruits"), Collections.Container->ReparentCollection(Apples.Name, Apples.Type, Fruits.Name, Fruits.Type)))
			{
				return;
			}
			const TOptional<FText> Error = TedsContentBrowser::Private::Collections::GetReparentError(Fruits, *Collections.Container, FCollectionNameType(Apples.Name, Apples.Type));
			TestTrue(TEXT("The move below the child collection is refused"), Error.IsSet());
		});

		It("Keeps a pinned filter on in a dynamic collection", [this]()
		{
			Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("Apples"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid())
				|| !TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("food=Apple"))))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetPinnedFilters({ TEXT("kind:item") });

			View->SetActiveCollection(Collection);
			const int32 PinnedBadgeIndex = View->Search->FindSearchBadge(TEXT("kind:item"));
			if (TestTrue(TEXT("The badge of the pinned filter stays"), View->Search->GetSearchBadges().IsValidIndex(PinnedBadgeIndex)))
			{
				TestTrue(TEXT("The pinned filter stays on"), View->Search->GetSearchBadges()[PinnedBadgeIndex].bIsActive);
			}
			TestTrue(TEXT("The badge of the search of the collection"), View->Search->FindSearchBadge(TEXT("food:Apple")) != INDEX_NONE);
		});

		It("Leaves a pinned filter out of the search of a new dynamic collection", [this]()
		{
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetPinnedFilters({ TEXT("kind:item") });
			View->Search->SetSearchText(FText::FromString(TEXT("food:Apple ")));
			const int32 PinnedBadgeIndex = View->Search->FindSearchBadge(TEXT("kind:item"));
			if (!TestTrue(TEXT("The pinned filter is on"), View->Search->GetSearchBadges().IsValidIndex(PinnedBadgeIndex) && View->Search->GetSearchBadges()[PinnedBadgeIndex].bIsActive))
			{
				return;
			}
			TestEqualSensitive(TEXT("The search to save"), View->MakeDynamicCollectionQuery(), FString(TEXT("food:Apple")));
		});

		It("Keeps a query of a dynamic collection which a pinned filter also holds in the search to save", [this]()
		{
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("AppleItems"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid())
				|| !TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("food:Apple kind:item"))))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetPinnedFilters({ TEXT("kind:item"), TEXT("food:Beet") });

			View->SetActiveCollection(Collection);
			TestEqualSensitive(TEXT("The search to save"), View->MakeDynamicCollectionQuery(), FString(TEXT("food:Apple kind:item")));
		});

		It("Keeps the badge of a query of a dynamic collection when the user unpins the same filter", [this]()
		{
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Collection = Collections.CreateCollection(TEXT("AppleItems"), ECollectionStorageMode::Dynamic);
			if (!TestTrue(TEXT("The collection is created"), Collection.IsValid())
				|| !TestTrue(TEXT("The search is saved"), Collection.Container->SetDynamicQueryText(Collection.Name, Collection.Type, TEXT("food:Apple kind:item"))))
			{
				return;
			}
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			View->SetPinnedFilters({ TEXT("kind:item") });
			View->SetActiveCollection(Collection);
			if (!TestTrue(TEXT("The badge of the collection query is on"), View->Search->FindSearchBadge(TEXT("kind:item")) != INDEX_NONE))
			{
				return;
			}

			View->UnpinFilter(TEXT("kind:item"));
			const int32 BadgeIndex = View->Search->FindSearchBadge(TEXT("kind:item"));
			TestTrue(TEXT("The badge of the collection query stays on"), View->Search->GetSearchBadges().IsValidIndex(BadgeIndex) && View->Search->GetSearchBadges()[BadgeIndex].bIsActive);
		});

		It("Saves the current location in the search of a new dynamic collection when a path filter is pinned", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Red = Fixture->AddFolder(TEXT("Red"), Fruits);
			Fixture->AddItem(TEXT("Apple"), Red);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None,
				MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage));
			View->NavigateTo(Red);
			View->SetPinnedFilters({ TEXT("path:/Fruits") });
			const int32 PinnedBadgeIndex = View->Search->FindSearchBadge(TEXT("path:/Fruits"));
			if (!TestTrue(TEXT("The pinned filter is on"), View->Search->GetSearchBadges().IsValidIndex(PinnedBadgeIndex) && View->Search->GetSearchBadges()[PinnedBadgeIndex].bIsActive))
			{
				return;
			}
			TestEqualSensitive(TEXT("The search to save"), View->MakeDynamicCollectionQuery(), FString(TEXT("path:/Fruits/Red")));
		});
	});

	Describe("ContentSource", [this]()
	{
		It("TellsItsPanelsWhenTheContentSourceChangesItsItems", [this]()
		{
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			TArray<RowHandle> BroadcastRows;
			View->OnItemsChanged.AddLambda([&BroadcastRows](TConstArrayView<RowHandle> ChangedItems)
			{
				BroadcastRows.Append(ChangedItems);
			});
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			TestEqual(TEXT("The changed rows of the view"), BroadcastRows, TArray<RowHandle>({ Apple }));
		});

		It("SortsARowAgainWhenTheContentSourceRenamesItInPlace", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Beet = Fixture->AddItem(TEXT("Beet"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			UpdateShownRows(*View);
			TestEqual(TEXT("The rows by name"), GetShownRows(*View), TArray<RowHandle>({ Apple, Beet }));

			// A rename in place, for which TEDS sends no event, so the content source sends OnItemsChanged
			Storage->GetColumn<FTypedElementLabelColumn>(Apple)->Label = TEXT("Corn");
			ContentSource->OnItemsChanged().Broadcast({ Apple });
			UpdateShownRows(*View);
			TestEqual(TEXT("The renamed row at its new place"), GetShownRows(*View), TArray<RowHandle>({ Beet, Apple }));
		});

		It("HidesTheExcludedItemsOfTheContentSource", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Fixture->AddItem(TEXT("Hidden"), Fruits);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			Fixture->AddItem(TEXT("Hidden"), Fixture->Root);
			Fixture->HiddenLabels.Add(TEXT("Hidden"));
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile);
			UpdateShownRows(*View);
			TestEqual(TEXT("The shown rows"), GetShownRows(*View), TArray<RowHandle>({ Fruits, Apple }));
		});

		It("OpensAnItemAndGoesIntoAFolderOnADoubleClick", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Tile, NAME_None, ContentSource);
			const FWidgetDoubleClickedColumn* DoubleClicked = Storage->GetColumn<FWidgetDoubleClickedColumn>(View->TableViewer->GetWidgetRowHandle());
			if (!DoubleClicked || !DoubleClicked->OnMouseButtonDoubleClick)
			{
				AddError(TEXT("The table viewer handles no double-click"));
				return;
			}
			DoubleClicked->OnMouseButtonDoubleClick->Execute(FTedsRowHandle{ Apple });
			TestEqual(TEXT("The content source opens the item"), ContentSource->DoubleClickedRows, TArray<RowHandle>({ Apple }));
			DoubleClicked->OnMouseButtonDoubleClick->Execute(FTedsRowHandle{ Fruits });
			TestEqual(TEXT("The view goes into the folder"), GetCurrentRow(*View), Fruits);
			TestEqual(TEXT("The content source opens no folder"), ContentSource->DoubleClickedRows.Num(), 1);
		});

		It("TellsItsPanelsOnceAPendingSelectionIsMade", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			int32 SelectionChanges = 0;
			View->OnSelectionChanged.AddLambda([&SelectionChanges]()
			{
				++SelectionChanges;
			});
			UpdateShownRows(*View);
			View->SelectRowsOnNextTick({ Apple });
			TestTrue(TEXT("The row is selected"), IsSelectedAfterTicks(*View, Apple));
			FTSTicker::GetCoreTicker().Tick(0.f);
			TestTrue(TEXT("The panels learn the selection"), SelectionChanges > 0);
		});

		It("ShowsTheContextMenuWhichTheContentSourceFills", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			// The root can be no favorite, so it has no Favorites entry either
			TestFalse(TEXT("No menu for the root while the content source adds no entry"), View->MakeItemContextMenu({ Fixture->Root }).IsValid());
			TestTrue(TEXT("The Favorites entry of a folder"), View->MakeItemContextMenu({ Fruits }).IsValid());
			TestTrue(TEXT("A folder can be a favorite"), View->CanBeFavorites({ Fruits }));
			TestFalse(TEXT("An item goes in a palette, not the favorites"), View->CanBeFavorites({ Apple }));
			TestFalse(TEXT("Nor a selection with an item"), View->CanBeFavorites({ Fruits, Apple }));
			TestEqual(TEXT("The content source gets the selected rows"), ContentSource->MenuRows, TArray<RowHandle>({ Fruits }));
			ContentSource->bFillsContextMenu = true;
			TestTrue(TEXT("A menu with the entries of the content source"), View->MakeItemContextMenu({ Apple }).IsValid());
		});

		It("ShowsTheAddMenuOfTheCurrentFoldersWhenNothingIsSelected", [this]()
		{
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			UpdateShownRows(*View);
			ContentSource->bFillsContextMenu = true;

			TestFalse(TEXT("No menu while the content source adds nothing"), View->MakeItemContextMenu({}).IsValid());
			TestEqual(TEXT("The content source gets the current folders"), ContentSource->AddNewMenu->Folders, View->GetCurrentFolders());
			TestTrue(TEXT("Not the item menu"), ContentSource->MenuRows.IsEmpty());

			ContentSource->AddNewMenu->bAddsEntry = true;
			TestTrue(TEXT("The Add menu of the content source"), View->MakeItemContextMenu({}).IsValid());
			TestTrue(TEXT("MakeAddNewMenu, which the Add button opens, gives it too"), View->MakeAddNewMenu().IsValid());

			const int32 NumAddNewMenus = ContentSource->AddNewMenu->NumMenus;
			View->MakeItemContextMenu({ Apple });
			TestEqual(TEXT("A selection shows the item menu, not the Add menu"), ContentSource->AddNewMenu->NumMenus, NumAddNewMenus);
		});

		It("ShowsANewItemInNameOrderUntilItIsNamedOrCancelled", [this]()
		{
			using UE::Editor::ContentBrowser::FNewItemRequest;
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			const RowHandle Zucchini = Fixture->AddItem(TEXT("Zucchini"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			UpdateShownRows(*View);
			ContentSource->AddNewMenu->bAddsEntry = true;

			TestTrue(TEXT("One folder has its Add menu"), View->MakeItemContextMenu({ Fruits }).IsValid());
			TestEqual(TEXT("For that folder"), ContentSource->AddNewMenu->Folders, TArray<RowHandle>({ Fruits }));
			const int32 NumAddNewMenus = ContentSource->AddNewMenu->NumMenus;
			View->MakeItemContextMenu({ Fruits, Apple });
			TestEqual(TEXT("Not two rows"), ContentSource->AddNewMenu->NumMenus, NumAddNewMenus);

			const TSharedRef<TArray<FString>> CreatedNames = MakeShared<TArray<FString>>();
			auto MakeRequest = [CreatedNames]()
			{
				FNewItemRequest Request;
				Request.DefaultName = TEXT("new_item");
				Request.VerifyName = [](const FString& Name, FText& OutError)
				{
					OutError = Name == TEXT("bad") ? FText::FromString(TEXT("Bad")) : FText::GetEmpty();
					return OutError.IsEmpty();
				};
				Request.Create = [CreatedNames](const FString& Name)
				{
					CreatedNames->Add(Name);
				};
				return Request;
			};
			auto GetItem = [this](RowHandle Row)
			{
				const FContentBrowserNewItemColumn* Column = Storage->GetColumn<FContentBrowserNewItemColumn>(Row);
				return Column ? Column->Item : TSharedPtr<TedsContentBrowser::Private::FNewItem>();
			};

			// The entries of the folder menu begin the item in that folder
			if (!TestTrue(TEXT("The menu can begin a new item"), (bool)ContentSource->AddNewMenu->BeginNewItem))
			{
				return;
			}
			ContentSource->AddNewMenu->BeginNewItem(MakeRequest());
			TestEqual(TEXT("The view goes into the folder"), GetCurrentRow(*View), Fruits);
			const RowHandle NewRow = View->GetNewItemRow();
			if (!TestTrue(TEXT("A new item row"), Storage->IsRowAvailable(NewRow)))
			{
				return;
			}
			UpdateShownRows(*View);
			TestEqual(TEXT("Shown where its default name sorts, among the rows of the folder"), GetShownRows(*View), TArray<RowHandle>({ Banana, NewRow, Zucchini }));
			TestFalse(TEXT("With no menu"), View->MakeItemContextMenu({ NewRow }).IsValid());
			TestEqual(TEXT("Labelled with the default name"), FContentBrowserItemLabelWidgetConstructor::ReadLabel(*Storage, NewRow), FString(TEXT("new_item")));

			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = GetItem(NewRow);
			if (!TestTrue(TEXT("The row holds the item"), Item.IsValid()))
			{
				return;
			}
			FText Error;
			TestFalse(TEXT("The content source checks the name"), Item->Verify(TEXT("bad"), Error));
			Item->Finish(TEXT("apple_pie"));
			Item->Finish(TEXT("twice"));
			TestEqual(TEXT("A name creates the item once"), *CreatedNames, TArray<FString>({ TEXT("apple_pie") }));
			TestEqual(TEXT("And removes the row"), View->GetNewItemRow(), InvalidRowHandle);
			UpdateShownRows(*View);
			TestFalse(TEXT("Which the view no longer shows"), GetShownRows(*View).Contains(NewRow));

			View->BeginNewItem(MakeRequest());
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> CancelledItem = GetItem(View->GetNewItemRow());
			TestTrue(TEXT("Another item"), CancelledItem.IsValid());
			if (CancelledItem)
			{
				CancelledItem->Abandon();
			}
			TestEqual(TEXT("A cancel removes the row"), View->GetNewItemRow(), InvalidRowHandle);

			View->BeginNewItem(MakeRequest());
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> MovedItem = GetItem(View->GetNewItemRow());
			TestTrue(TEXT("A third item"), MovedItem.IsValid());
			View->NavigateToPath(TEXT("/"));
			TestEqual(TEXT("A change of folder removes the row"), View->GetNewItemRow(), InvalidRowHandle);
			if (MovedItem)
			{
				MovedItem->Finish(TEXT("late"));
			}
			TestEqual(TEXT("Which then creates nothing"), *CreatedNames, TArray<FString>({ TEXT("apple_pie") }));
		});

		It("Keeps the order of the statuses of an item edit result", [this]()
		{
			using UE::Editor::ContentBrowser::EItemEditStatus;
			using UE::Editor::ContentBrowser::FItemEditResult;
			const RowHandle Row = Fixture->AddItem(TEXT("Apple"), Fixture->Root);
			TArray<EItemEditStatus> Statuses;
			{
				FItemEditResult Result;
				Result.OnStatusChanged().AddLambda([&Statuses](const FItemEditResult& Changed) { Statuses.Add(Changed.GetStatus()); });
				Result.SetRowChangeFailed(INVTEXT("Failed change of the rows"));
				Result.SetSourceChanged();
				TestTrue(TEXT("A status before the current one is ignored"), Result.GetStatus() == EItemEditStatus::RowChangeFailed);
				Result.SetDone({ Row });
				Result.SetFailed(INVTEXT("Late"));
				Result.SetCancelled();
				TestTrue(TEXT("An ended edit keeps its status"), Result.GetStatus() == EItemEditStatus::Done);
				TestEqual(TEXT("And its rows"), TArray<RowHandle>(Result.GetRows()), TArray<RowHandle>({ Row }));
			}
			TestTrue(TEXT("Each change broadcasts once"), Statuses == TArray<EItemEditStatus>({ EItemEditStatus::RowChangeFailed, EItemEditStatus::Done }));

			FItemEditResult PartialResult;
			TestFalse(TEXT("A new edit has changed no data"), PartialResult.HasChangedSource());
			PartialResult.SetSourceChanged();
			PartialResult.SetFailed(INVTEXT("Failed after a change of data"));
			TestTrue(TEXT("A failed edit keeps that it changed data"), PartialResult.HasChangedSource());

			Statuses.Reset();
			TSharedPtr<FItemEditResult> DroppedResult = MakeShared<FItemEditResult>();
			DroppedResult->OnStatusChanged().AddLambda([&Statuses](const FItemEditResult& Changed) { Statuses.Add(Changed.GetStatus()); });
			DroppedResult->SetSourceChanged();
			DroppedResult.Reset();
			TestTrue(TEXT("A result dropped before its edit ends broadcasts Failed"), Statuses == TArray<EItemEditStatus>({ EItemEditStatus::SourceChanged, EItemEditStatus::Failed }));
		});

		// Apple, Banana and Zucchini in Fruits, in a view of a content source which renames an item to any name but Bad
		struct FRenameSetup
		{
			RowHandle Apple = InvalidRowHandle;
			RowHandle Banana = InvalidRowHandle;
			RowHandle Zucchini = InvalidRowHandle;
			TSharedPtr<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource;
			TSharedPtr<SNavigableContentView> View;
			TSharedRef<TArray<FString>> Renames = MakeShared<TArray<FString>>();
			// The rows of each rename which runs
			TSharedRef<TArray<RowHandle>> RenamedRows = MakeShared<TArray<RowHandle>>();
		};
		auto SetUpRename = [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			FRenameSetup Setup;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Setup.Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Setup.Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			Setup.Zucchini = Fixture->AddItem(TEXT("Zucchini"), Fruits);
			Setup.ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			Setup.View = Fixture->MakeView(EAssetViewType::Column, NAME_None, Setup.ContentSource.ToSharedRef());
			Setup.View->NavigateToFolders({ Fruits });
			UpdateShownRows(*Setup.View);
			Setup.ContentSource->MakeEdit = [Renames = Setup.Renames, RenamedRows = Setup.RenamedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Rename || Edit.NewNames.Contains(TEXT("Bad")))
				{
					if (OutReason)
					{
						*OutReason = INVTEXT("Refused");
					}
					return {};
				}
				return [Renames, RenamedRows, Name = FString::Join(Edit.NewNames, TEXT(",")), Rows = TArray<RowHandle>(Edit.Rows)]()
				{
					Renames->Add(Name);
					RenamedRows->Append(Rows);
				};
			};
			return Setup;
		};
		// The inline rename of the item list, held by the widget row of its table viewer
		auto GetInlineRename = [this](const SNavigableContentView& View) -> const FContentBrowserInlineRenameColumn*
		{
			return View.TableViewer ? Storage->GetColumn<FContentBrowserInlineRenameColumn>(View.TableViewer->GetWidgetRowHandle()) : nullptr;
		};

		It("RenamesAnItemInItsPlaceThroughTheContentSource", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			if (!TestTrue(TEXT("An inline rename"), Rename && Rename->Item.IsValid()))
			{
				return;
			}
			CA_ASSUME(Rename != nullptr);
			TestEqual(TEXT("On the row of the item"), Rename->Row, Setup.Banana);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename->Item;
			UpdateShownRows(*Setup.View);
			TestEqual(TEXT("The item keeps its place"), GetShownRows(*Setup.View), TArray<RowHandle>({ Setup.Apple, Setup.Banana, Setup.Zucchini }));
			TestEqualSensitive(TEXT("With the name of the item"), Item->DefaultName, FString(TEXT("Banana")));
			Item->Finish(TEXT("Berry"));
			if (TestEqual(TEXT("A valid name renames one item"), Setup.Renames->Num(), 1))
			{
				TestEqualSensitive(TEXT("To the name of the inline rename"), (*Setup.Renames)[0], FString(TEXT("Berry")));
			}
			TestEqual(TEXT("The item of the inline rename"), *Setup.RenamedRows, TArray<RowHandle>({ Setup.Banana }));
			TestNull(TEXT("And ends the inline rename"), GetInlineRename(*Setup.View));
		});

		It("ChecksTheNameOfARenameThroughTheContentSource", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename ? Rename->Item : nullptr;
			if (!TestTrue(TEXT("An inline rename"), Item.IsValid()))
			{
				return;
			}
			FText Error;
			TestFalse(TEXT("The content source checks the name"), Item->Verify(TEXT("Bad"), Error));
			TestEqualSensitive(TEXT("With its reason"), Error.ToString(), FString(TEXT("Refused")));
		});

		It("SelectsTheItemAgainAfterACancelOfItsRename", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename ? Rename->Item : nullptr;
			if (!TestTrue(TEXT("An inline rename"), Item.IsValid()))
			{
				return;
			}
			Item->Abandon();
			UpdateShownRows(*Setup.View);
			TestTrue(TEXT("A cancel selects the item again"), IsSelectedAfterTicks(*Setup.View, Setup.Banana));
			TestTrue(TEXT("And renames nothing"), Setup.Renames->IsEmpty());
		});

		It("EndsTheRenameOfAnItemWhichARefreshRemoves", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Zucchini);
			if (!TestNotNull(TEXT("An inline rename"), GetInlineRename(*Setup.View)))
			{
				return;
			}
			Storage->RemoveRow(Setup.Zucchini);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestNull(TEXT("A refresh which removes the item ends its rename"), GetInlineRename(*Setup.View));
		});

		It("Ends the inline rename of an item which a search hides", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			if (!TestTrue(TEXT("An inline rename"), Rename && Rename->Item.IsValid()))
			{
				return;
			}
			CA_ASSUME(Rename != nullptr);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename->Item;
			Setup.View->GetSearch()->CommitSearchText(FText::FromString(TEXT("Apple")));
			UpdateShownRows(*Setup.View);
			TestNull(TEXT("A search which hides the item ends its rename"), GetInlineRename(*Setup.View));
			Item->Finish(TEXT("Berry"));
			TestTrue(TEXT("And renames nothing"), Setup.Renames->IsEmpty());
		});

		It("Opens no inline rename of an item which a search hides", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->GetSearch()->CommitSearchText(FText::FromString(TEXT("Apple")));
			UpdateShownRows(*Setup.View);
			Setup.View->BeginRenameItem(Setup.Banana);
			TestNull(TEXT("No inline rename"), GetInlineRename(*Setup.View));
		});

		It("Moves the inline rename to the other label of the row when the label which takes it changes", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			if (!TestTrue(TEXT("An inline rename"), Rename && Rename->Item.IsValid()))
			{
				return;
			}
			CA_ASSUME(Rename != nullptr);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename->Item;
			Item->CurrentName = TEXT("Ber");
			// The two labels of one tile, as the name area and the overlay of the Tiny size
			const TSharedRef<bool> bFirstTakesRename = MakeShared<bool>(true);
			const RowHandle WidgetRow = Setup.View->TableViewer->GetWidgetRowHandle();
			const TSharedRef<SWidget> FirstLabel = TedsContentBrowser::Private::MakeInlineRenameLabel(Storage, WidgetRow, Setup.Banana, SNew(STextBlock),
				TAttribute<bool>::CreateLambda([bFirstTakesRename]() { return *bFirstTakesRename; }));
			const TSharedRef<SWidget> SecondLabel = TedsContentBrowser::Private::MakeInlineRenameLabel(Storage, WidgetRow, Setup.Banana, SNew(STextBlock),
				TAttribute<bool>::CreateLambda([bFirstTakesRename]() { return !*bFirstTakesRename; }));
			auto GetTextBox = [](const TSharedRef<SWidget>& Label) -> TSharedPtr<SEditableTextBox>
			{
				const TSharedRef<SWidget> Child = Label->GetChildren()->GetChildAt(0);
				return Child->GetType() == FName("SEditableTextBox") ? StaticCastSharedRef<SEditableTextBox>(Child) : TSharedPtr<SEditableTextBox>();
			};
			const TSharedPtr<SEditableTextBox> FirstTextBox = GetTextBox(FirstLabel);
			TestTrue(TEXT("The first label takes the inline rename"), FirstTextBox.IsValid() && !GetTextBox(SecondLabel).IsValid());
			*bFirstTakesRename = false;
			TedsContentBrowser::Private::NotifyInlineRenameChanged();
			const TSharedPtr<SEditableTextBox> TextBox = GetTextBox(SecondLabel);
			TestTrue(TEXT("The second label takes it after a change"), TextBox.IsValid() && !GetTextBox(FirstLabel).IsValid());
			TestEqualSensitive(TEXT("With the name typed so far"), TextBox ? TextBox->GetText().ToString() : FString(), FString(TEXT("Ber")));
			// The text box of the second label takes the focus from the text box of the first label
			TSharedPtr<SWidget> FirstText;
			VisitVisibleWidgets(FirstTextBox, [&FirstText](const TSharedRef<SWidget>& Child)
			{
				if (Child->GetType() == FName("SEditableText"))
				{
					FirstText = Child;
				}
			});
			if (TestTrue(TEXT("The first label had a text"), FirstText.IsValid()))
			{
				FirstText->OnFocusLost(FFocusEvent(EFocusCause::SetDirectly, /*InUserIndex=*/ 0));
			}
			TestFalse(TEXT("And the inline rename goes on"), Item->bIsDone);
			TestTrue(TEXT("With no rename"), Setup.Renames->IsEmpty());
		});

		It("Renames the location of a favorite of the navigation tree through the content source", [this, SetUpRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			const RowHandle Berries = Fixture->AddFolder(TEXT("Berries"), Setup.View->GetParentRow(Setup.Banana));
			Setup.View->ToggleFavorite(Berries);
			const TArray<RowHandle> Entries = Setup.View->GetFavoriteEntryRows();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*Setup.View);
			if (!TestEqual(TEXT("A favorite row"), Entries.Num(), 1) || !TestTrue(TEXT("The tree shows the favorite"), UpdateTreeUntilItHolds(Tree, Entries)))
			{
				return;
			}
			Tree->NavigationTree->SetSelection(Entries[0], true, ESelectInfo::OnMouseClick);
			Tree->BeginItemRename(Berries);
			const FContentBrowserInlineRenameColumn* Rename = Storage->GetColumn<FContentBrowserInlineRenameColumn>(Tree->NavigationTree->GetWidgetRowHandle());
			if (!TestTrue(TEXT("An inline rename"), Rename && Rename->Item.IsValid()))
			{
				return;
			}
			CA_ASSUME(Rename != nullptr);
			TestEqual(TEXT("On the favorite row"), Rename->Row, Entries[0]);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename->Item;
			TestEqualSensitive(TEXT("With the name of the location"), Item->DefaultName, FString(TEXT("Berries")));
			Item->Finish(TEXT("Grapes"));
			if (TestEqual(TEXT("A valid name renames one location"), Setup.Renames->Num(), 1))
			{
				TestEqualSensitive(TEXT("To the name of the inline rename"), (*Setup.Renames)[0], FString(TEXT("Grapes")));
			}
			TestEqual(TEXT("The location of the favorite, not the favorite row"), *Setup.RenamedRows, TArray<RowHandle>({ Berries }));
			TestFalse(TEXT("And removes the inline rename"), Storage->HasColumns<FContentBrowserInlineRenameColumn>(Tree->NavigationTree->GetWidgetRowHandle()));
		});

		It("Selects the renamed item once the rename is done", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.ContentSource->NextResult = MakeShared<UE::Editor::ContentBrowser::FItemEditResult>();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename ? Rename->Item : nullptr;
			if (!TestTrue(TEXT("An inline rename"), Item.IsValid()))
			{
				return;
			}
			Item->Finish(TEXT("Berry"));
			// The content source lists the renamed item at a new row, as after a refresh
			const RowHandle Berry = Fixture->AddItem(TEXT("Berry"), Setup.View->GetParentRow(Setup.Apple));
			UpdateShownRows(*Setup.View);
			TestFalse(TEXT("The view selects nothing while the rename goes on"), IsSelectedAfterTicks(*Setup.View, Berry));
			TestTrue(TEXT("No other row either"), Setup.View->GetSelectedRows().IsEmpty());
			Setup.ContentSource->NextResult->SetDone({ Berry });
			UpdateShownRows(*Setup.View);
			TestTrue(TEXT("And selects the renamed item once the rename is done"), IsSelectedAfterTicks(*Setup.View, Berry));
		});

		It("Stays in the collection which the user opens while a rename goes on", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			const TedsContentBrowser::Tests::FTestCollectionContainer Collections;
			const FCollectionRef Reds = Collections.CreateCollection(TEXT("Reds"), ECollectionStorageMode::Static);
			const FCollectionRef Yellows = Collections.CreateCollection(TEXT("Yellows"), ECollectionStorageMode::Static);
			if (!TestTrue(TEXT("The collections are created"), Reds.IsValid() && Yellows.IsValid())
				|| !TestTrue(TEXT("The items are added to the collections"), Setup.ContentSource->AddRowsToCollection(Reds, { Setup.Apple, Setup.Banana })
					&& Setup.ContentSource->AddRowsToCollection(Yellows, { Setup.Banana })))
			{
				return;
			}
			Setup.View->SetActiveCollection(Reds);
			UpdateShownRows(*Setup.View);
			Setup.ContentSource->NextResult = MakeShared<UE::Editor::ContentBrowser::FItemEditResult>();
			Setup.View->BeginRenameItem(Setup.Banana);
			const FContentBrowserInlineRenameColumn* Rename = GetInlineRename(*Setup.View);
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> Item = Rename ? Rename->Item : nullptr;
			if (!TestTrue(TEXT("An inline rename"), Item.IsValid()))
			{
				return;
			}
			Item->Finish(TEXT("Berry"));
			Setup.View->SetActiveCollection(Yellows);
			UpdateShownRows(*Setup.View);
			Setup.ContentSource->NextResult->SetDone({ Setup.Banana });
			UpdateShownRows(*Setup.View);
			TestTrue(TEXT("The view stays in the collection of the user"), Setup.View->GetActiveCollection().IsSet() && Setup.View->GetActiveCollection().GetValue() == Yellows);
			TestFalse(TEXT("And selects no row of the rename"), IsSelectedAfterTicks(*Setup.View, Setup.Banana));
		});

		It("OpensNoInlineRenameWhenTheContentSourceHasNoRename", [this, SetUpRename, GetInlineRename]()
		{
			const FRenameSetup Setup = SetUpRename();
			Setup.ContentSource->MakeEdit = nullptr;
			Setup.View->BeginRenameItem(Setup.Apple);
			TestNull(TEXT("No inline rename"), GetInlineRename(*Setup.View));
		});

		// Apple, Banana and Cherry07 in Fruits, with the commands of the view on the rows in Rows. The content source takes Apple1 and Cherry08
		// as names in use. It refuses a Duplicate with one of those names, and a Delete of Cherry07
		struct FCommandsSetup
		{
			RowHandle Apple = InvalidRowHandle;
			RowHandle Banana = InvalidRowHandle;
			RowHandle Cherry = InvalidRowHandle;
			TSharedPtr<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource;
			TSharedPtr<SNavigableContentView> View;
			TSharedRef<TArray<FString>> Edits = MakeShared<TArray<FString>>();
			// The rows of each edit which runs
			TSharedRef<TArray<RowHandle>> EditedRows = MakeShared<TArray<RowHandle>>();
			TSharedRef<TArray<RowHandle>> Rows = MakeShared<TArray<RowHandle>>();
			TSharedRef<TArray<RowHandle>> RenamedRows = MakeShared<TArray<RowHandle>>();
			TSharedPtr<FUICommandList> Commands;
		};
		auto SetUpCommands = [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			FCommandsSetup Setup;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Setup.Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Setup.Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			Setup.Cherry = Fixture->AddItem(TEXT("Cherry07"), Fruits);
			Setup.ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			Setup.View = Fixture->MakeView(EAssetViewType::Column, NAME_None, Setup.ContentSource.ToSharedRef());
			Setup.ContentSource->MakeEdit = [Edits = Setup.Edits, EditedRows = Setup.EditedRows, Cherry = Setup.Cherry](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				const bool bIsTaken = Edit.NewNames.Contains(TEXT("Apple1")) || Edit.NewNames.Contains(TEXT("Cherry08"));
				if ((Edit.Kind == EFixtureEditKind::Duplicate && bIsTaken) || (Edit.Kind == EFixtureEditKind::Delete && Edit.Rows.Contains(Cherry)))
				{
					if (OutReason)
					{
						*OutReason = INVTEXT("Refused");
					}
					return {};
				}
				const FString Text = Edit.Kind == EFixtureEditKind::Delete ? FString::Printf(TEXT("Delete %d"), Edit.Rows.Num())
					: (Edit.Kind == EFixtureEditKind::Duplicate ? TEXT("Duplicate ") + FString::Join(Edit.NewNames, TEXT(",")) : TEXT("Rename"));
				return [Edits, EditedRows, Text, Rows = TArray<RowHandle>(Edit.Rows)]()
				{
					Edits->Add(Text);
					EditedRows->Append(Rows);
				};
			};
			Setup.Commands = TedsContentBrowser::Private::MakeItemEditCommands(Setup.View.ToSharedRef(),
				[Rows = Setup.Rows]() { return *Rows; },
				[RenamedRows = Setup.RenamedRows](RowHandle Row) { RenamedRows->Add(Row); });
			return Setup;
		};

		It("FindsTheFreeNameOfACopy", [this, SetUpCommands]()
		{
			using TedsContentBrowser::Tests::FFixtureEdit;
			const FCommandsSetup Setup = SetUpCommands();
			TestEqualSensitive(TEXT("A copy takes the name of the item with its number plus one"), TedsContentBrowser::Private::FindDuplicateName(*Setup.View, Setup.Cherry), FString(TEXT("Cherry09")));
			TestEqualSensitive(TEXT("Or 1, past the names which the content source refuses"), TedsContentBrowser::Private::FindDuplicateName(*Setup.View, Setup.Apple), FString(TEXT("Apple2")));
			Setup.ContentSource->MakeEdit = [](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()> { return {}; };
			TestTrue(TEXT("No name when the content source refuses each name"), TedsContentBrowser::Private::FindDuplicateName(*Setup.View, Setup.Cherry).IsEmpty());
		});

		It("RenamesOneRowThroughItsCommand", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Rename = FGenericCommands::Get().Rename.ToSharedRef();
			*Setup.Rows = { Setup.Apple, Setup.Banana };
			TestFalse(TEXT("Rename asks for one row only"), Setup.Commands->CanExecuteAction(Rename));
			*Setup.Rows = { Setup.Apple };
			Setup.Commands->ExecuteAction(Rename);
			TestEqual(TEXT("Rename names its one row"), *Setup.RenamedRows, TArray<RowHandle>({ Setup.Apple }));
		});

		It("CopiesEachRowThroughItsDuplicateCommand", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Duplicate = FGenericCommands::Get().Duplicate.ToSharedRef();
			*Setup.Rows = { Setup.Apple, Setup.Banana };
			TestTrue(TEXT("Duplicate is on when the content source accepts each row"), Setup.Commands->CanExecuteAction(Duplicate));
			Setup.Commands->ExecuteAction(Duplicate);
			if (TestEqual(TEXT("And copies the rows in one edit"), Setup.Edits->Num(), 1))
			{
				TestEqualSensitive(TEXT("Each with a free name, in the order of the rows"), (*Setup.Edits)[0], FString(TEXT("Duplicate Apple2,Banana1")));
			}
			TestEqual(TEXT("Of both rows"), *Setup.EditedRows, TArray<RowHandle>({ Setup.Apple, Setup.Banana }));
		});

		It("Duplicates the rows which the content source accepts when it refuses another row", [this, SetUpCommands]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Duplicate = FGenericCommands::Get().Duplicate.ToSharedRef();
			Setup.ContentSource->MakeEdit = [EditedRows = Setup.EditedRows, Banana = Setup.Banana](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Duplicate || Edit.Rows.Contains(Banana))
				{
					return {};
				}
				return [EditedRows, Rows = TArray<RowHandle>(Edit.Rows)]() { EditedRows->Append(Rows); };
			};
			*Setup.Rows = { Setup.Banana };
			TestFalse(TEXT("Duplicate is off when the content source refuses each row"), Setup.Commands->CanExecuteAction(Duplicate));
			*Setup.Rows = { Setup.Apple, Setup.Banana, Setup.Cherry };
			TestTrue(TEXT("Duplicate is on when the content source accepts one of the rows"), Setup.Commands->CanExecuteAction(Duplicate));
			Setup.Commands->ExecuteAction(Duplicate);
			TestEqual(TEXT("And copies the rows which the content source accepts"), *Setup.EditedRows, TArray<RowHandle>({ Setup.Apple, Setup.Cherry }));
		});

		It("OpensTheInlineRenameOfTheCopyOfOneRow", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			*Setup.Rows = { Setup.Banana };
			Setup.Commands->ExecuteAction(FGenericCommands::Get().Duplicate.ToSharedRef());
			const FContentBrowserNewItemColumn* CopyColumn = Storage->GetColumn<FContentBrowserNewItemColumn>(Setup.View->GetNewItemRow());
			const TSharedPtr<TedsContentBrowser::Private::FNewItem> CopyItem = CopyColumn ? CopyColumn->Item : nullptr;
			if (TestTrue(TEXT("Duplicate of one row starts the inline rename of the copy"), CopyItem.IsValid()))
			{
				TestEqualSensitive(TEXT("With the free name"), CopyItem->DefaultName, FString(TEXT("Banana1")));
				CopyItem->Abandon();
			}
			TestTrue(TEXT("And copies nothing yet"), Setup.Edits->IsEmpty());
		});

		It("DeletesTheRowsWhichTheContentSourceTakes", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Delete = FGenericCommands::Get().Delete.ToSharedRef();
			*Setup.Rows = { Setup.Cherry };
			TestFalse(TEXT("Delete runs only when the content source can delete one of the rows"), Setup.Commands->CanExecuteAction(Delete));
			*Setup.Rows = { Setup.Apple, Setup.Banana, Setup.Cherry };
			TestTrue(TEXT("Delete runs when the content source can delete one of the rows"), Setup.Commands->CanExecuteAction(Delete));
			Setup.Commands->ExecuteAction(Delete);
			TestEqual(TEXT("Delete deletes in one edit"), *Setup.Edits, TArray<FString>({ TEXT("Delete 2") }));
			TestEqual(TEXT("The rows which the content source can delete"), *Setup.EditedRows, TArray<RowHandle>({ Setup.Apple, Setup.Banana }));
		});

		It("Edits the items of an open menu at their new rows after a refresh", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Delete = FGenericCommands::Get().Delete.ToSharedRef();
			Setup.View->MakeItemContextMenu({ Setup.Apple });
			const TSharedPtr<const FUICommandList> MenuCommands = Setup.ContentSource->MenuCommands;
			if (!TestTrue(TEXT("The menu has its commands"), MenuCommands.IsValid()))
			{
				return;
			}
			// A refresh of the content source replaces the row of the item with a new row of the same name
			const RowHandle Fruits = Setup.View->GetParentRow(Setup.Apple);
			Storage->RemoveRow(Setup.Apple);
			const RowHandle NewApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			MenuCommands->ExecuteAction(Delete);
			TestEqual(TEXT("Delete edits the new row of the item"), *Setup.EditedRows, TArray<RowHandle>({ NewApple }));

			Storage->RemoveRow(NewApple);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestFalse(TEXT("And no row once the item is gone"), MenuCommands->CanExecuteAction(Delete));
		});

		It("Pastes the copied rows into the current location", [this, SetUpCommands]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const FCommandsSetup Setup = SetUpCommands();
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			// The target location of each copy which runs, and the rows of those copies
			const TSharedRef<TArray<RowHandle>> CopyTargets = MakeShared<TArray<RowHandle>>();
			const TSharedRef<TArray<RowHandle>> CopiedRows = MakeShared<TArray<RowHandle>>();
			Setup.ContentSource->MakeEdit = [CopyTargets, CopiedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Copy)
				{
					return {};
				}
				return [CopyTargets, CopiedRows, TargetLocation = Edit.TargetLocation, Rows = TArray<RowHandle>(Edit.Rows)]()
				{
					CopyTargets->Add(TargetLocation);
					CopiedRows->Append(Rows);
				};
			};
			*Setup.Rows = { Setup.Apple, Setup.Banana };
			const TSharedRef<const FUICommandInfo> Copy = FGenericCommands::Get().Copy.ToSharedRef();
			const TSharedRef<const FUICommandInfo> Paste = FGenericCommands::Get().Paste.ToSharedRef();
			// FUICommandList::CanExecuteAction is true for a command with no action, so the test also asks if the command has one
			TestTrue(TEXT("Copy runs on the rows"), Setup.Commands->IsActionMapped(Copy) && Setup.Commands->CanExecuteAction(Copy));
			// The Copy command puts the text of MakeItemPathsText on the clipboard, and the Paste command gives the text of the clipboard to
			// PasteItemPaths. The test calls the two functions without the clipboard, as the clipboard of the machine can be locked or in use
			const FString PathsText = TedsContentBrowser::Private::MakeItemPathsText(*Setup.View, *Setup.Rows);
			TArray<FString> Paths;
			PathsText.ParseIntoArrayLines(Paths);
			TestEqualStringsSensitive(TEXT("Copy gives the path of each row"), Paths, TArray<FString>({ TEXT("/Fruits/Apple"), TEXT("/Fruits/Banana") }));

			Setup.View->NavigateTo(Vegetables);
			TestTrue(TEXT("Paste runs in the current location"), Setup.Commands->IsActionMapped(Paste) && Setup.Commands->CanExecuteAction(Paste));
			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, PathsText);
			TestEqual(TEXT("Paste copies the rows once, into the current location"), *CopyTargets, TArray<RowHandle>({ Vegetables }));
			TestEqual(TEXT("The rows of the paths"), *CopiedRows, TArray<RowHandle>({ Setup.Apple, Setup.Banana }));

			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, TEXT("not a path"));
			TestEqual(TEXT("A text with no path of a row pastes nothing"), CopyTargets->Num(), 1);
		});

		// Makes the content source of Setup run each copy, and returns the rows of the copies which run
		auto RecordCopies = [](const FCommandsSetup& Setup)
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const TSharedRef<TArray<RowHandle>> CopiedRows = MakeShared<TArray<RowHandle>>();
			Setup.ContentSource->MakeEdit = [CopiedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Copy)
				{
					return {};
				}
				return [CopiedRows, Rows = TArray<RowHandle>(Edit.Rows)]()
				{
					CopiedRows->Append(Rows);
				};
			};
			return CopiedRows;
		};

		It("Copies the path of a location with a final '/', and pastes only the items", [this, SetUpCommands, RecordCopies]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const RowHandle Fruits = Setup.View->GetParentRow(Setup.Apple);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const TSharedRef<TArray<RowHandle>> CopiedRows = RecordCopies(Setup);
			const FString PathsText = TedsContentBrowser::Private::MakeItemPathsText(*Setup.View, { Fruits, Setup.Apple });
			TArray<FString> Paths;
			PathsText.ParseIntoArrayLines(Paths);
			TestEqualStringsSensitive(TEXT("Copy gives the path of the location with a final '/'"), Paths, TArray<FString>({ TEXT("/Fruits/"), TEXT("/Fruits/Apple") }));

			Setup.View->NavigateTo(Vegetables);
			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, PathsText);
			TestEqual(TEXT("Paste copies the item, not the location"), *CopiedRows, TArray<RowHandle>({ Setup.Apple }));
		});

		It("Pastes the items of one path only when the copied text has the path once for each of them", [this, SetUpCommands, RecordCopies]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const RowHandle OtherApple = Fixture->AddItem(TEXT("Apple"), Setup.View->GetParentRow(Setup.Apple));
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const TSharedRef<TArray<RowHandle>> CopiedRows = RecordCopies(Setup);
			Setup.View->NavigateTo(Vegetables);
			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, TEXT("/Fruits/Apple"));
			TestTrue(TEXT("No copy when the text has the path of two items once"), CopiedRows->IsEmpty());

			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, TedsContentBrowser::Private::MakeItemPathsText(*Setup.View, { Setup.Apple, OtherApple }));
			TArray<RowHandle> SortedCopiedRows = *CopiedRows;
			SortedCopiedRows.Sort();
			TArray<RowHandle> ExpectedRows({ Setup.Apple, OtherApple });
			ExpectedRows.Sort();
			TestEqual(TEXT("Both items when the text has the path twice"), SortedCopiedRows, ExpectedRows);

			CopiedRows->Reset();
			Storage->RemoveRow(OtherApple);
			TedsContentBrowser::Private::PasteItemPaths(*Setup.View, TEXT("/Fruits/Apple") LINE_TERMINATOR TEXT("/Fruits/Apple"));
			TestTrue(TEXT("No copy when the text has the path twice and one item has it"), CopiedRows->IsEmpty());
		});

		It("Edits the items of an open menu which share a path key only while the menu has a row for each", [this, SetUpCommands]()
		{
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Delete = FGenericCommands::Get().Delete.ToSharedRef();
			const RowHandle Fruits = Setup.View->GetParentRow(Setup.Apple);
			const RowHandle OtherApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Setup.View->MakeItemContextMenu({ Setup.Apple, OtherApple });
			const TSharedPtr<const FUICommandList> MenuCommands = Setup.ContentSource->MenuCommands;
			if (!TestTrue(TEXT("The menu has its commands"), MenuCommands.IsValid()))
			{
				return;
			}
			// A refresh of the content source replaces the rows of both items with new rows of the same name
			Storage->RemoveRow(Setup.Apple);
			Storage->RemoveRow(OtherApple);
			const RowHandle NewApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle OtherNewApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestTrue(TEXT("Delete runs on the new rows"), MenuCommands->CanExecuteAction(Delete));
			MenuCommands->ExecuteAction(Delete);
			TArray<RowHandle> EditedRows = *Setup.EditedRows;
			EditedRows.Sort();
			TArray<RowHandle> ExpectedRows({ NewApple, OtherNewApple });
			ExpectedRows.Sort();
			TestEqual(TEXT("Delete edits the new rows of both items"), EditedRows, ExpectedRows);

			Setup.View->MakeItemContextMenu({ NewApple });
			const TSharedPtr<const FUICommandList> OneRowMenuCommands = Setup.ContentSource->MenuCommands;
			if (!TestTrue(TEXT("The second menu has its commands"), OneRowMenuCommands.IsValid()))
			{
				return;
			}
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestTrue(TEXT("Delete runs on the row of the item while the row stays"), OneRowMenuCommands->CanExecuteAction(Delete));
			Storage->RemoveRow(NewApple);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestFalse(TEXT("No row once the item is gone while another item of its path key stays, as the path key cannot tell the two items apart"),
				OneRowMenuCommands->CanExecuteAction(Delete));

			// A menu of the one item of a path key, which gets a second item after the menu opens
			const RowHandle Cherry = Fixture->AddItem(TEXT("Cherry"), Fruits);
			Setup.View->MakeItemContextMenu({ Cherry });
			const TSharedPtr<const FUICommandList> CherryMenuCommands = Setup.ContentSource->MenuCommands;
			if (!TestTrue(TEXT("The menu of the cherry has its commands"), CherryMenuCommands.IsValid()))
			{
				return;
			}
			Storage->RemoveRow(Cherry);
			Fixture->AddItem(TEXT("Cherry"), Fruits);
			Fixture->AddItem(TEXT("Cherry"), Fruits);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestFalse(TEXT("No row once the path key has more items than the menu"), CherryMenuCommands->CanExecuteAction(Delete));

			// A menu of two of the three items of the path key, which loses one of them
			Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle ThirdApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TArray<RowHandle> MenuApples = Setup.View->FindListedItemsByPath(TEXT("/Fruits/Apple")).FilterByPredicate([ThirdApple](RowHandle Row)
			{
				return Row != ThirdApple;
			});
			if (!TestEqual(TEXT("Two items of the path besides the third"), MenuApples.Num(), 2))
			{
				return;
			}
			const RowHandle LostApple = MenuApples[1];
			Setup.View->MakeItemContextMenu(MenuApples);
			const TSharedPtr<const FUICommandList> TwoOfThreeMenuCommands = Setup.ContentSource->MenuCommands;
			if (!TestTrue(TEXT("The third menu has its commands"), TwoOfThreeMenuCommands.IsValid()))
			{
				return;
			}
			Storage->RemoveRow(LostApple);
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestFalse(TEXT("No row once one row of the path key is gone while another stays, as the third item was not in the menu"),
				TwoOfThreeMenuCommands->CanExecuteAction(Delete));
		});

		It("AsksTheContentSourceAgainOnAKeyAMenuOrAChangeOfItsItems", [this, SetUpCommands]()
		{
			using TedsContentBrowser::Tests::FFixtureEdit;
			const FCommandsSetup Setup = SetUpCommands();
			const TSharedRef<const FUICommandInfo> Delete = FGenericCommands::Get().Delete.ToSharedRef();
			*Setup.Rows = { Setup.Apple };
			TestTrue(TEXT("Delete runs on the row"), Setup.Commands->CanExecuteAction(Delete));
			const TFunction<TFunction<void()>(const FFixtureEdit&, FText*)> MakeEdit = Setup.ContentSource->MakeEdit;
			Setup.ContentSource->MakeEdit = nullptr;
			TestTrue(TEXT("The commands keep the answer for the same rows, as an open menu asks on each frame"), Setup.Commands->CanExecuteAction(Delete));
			Setup.View->AskItemEditsAgain();
			TestFalse(TEXT("Until the view asks again, as on a key or a menu"), Setup.Commands->CanExecuteAction(Delete));
			Setup.ContentSource->MakeEdit = MakeEdit;
			Setup.ContentSource->OnItemsChanged().Broadcast({});
			TestTrue(TEXT("Or until the items change"), Setup.Commands->CanExecuteAction(Delete));
		});

		It("RunsTheItemKeysOnlyWhenTheItemListHasTheFocus", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::List, NAME_None, ContentSource);
			const TSharedRef<TArray<EFixtureEditKind>> Edits = MakeShared<TArray<EFixtureEditKind>>();
			ContentSource->MakeEdit = [Edits](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				return [Edits, Kind = Edit.Kind]() { Edits->Add(Kind); };
			};
			View->NavigateToFolders({ Fruits });
			UpdateShownRows(*View);
			View->SelectRowsOnNextTick({ Apple });
			if (!TestTrue(TEXT("The item is selected"), IsSelectedAfterTicks(*View, Apple)))
			{
				return;
			}
			// Returns the first widget in Widget which takes the keyboard focus. The search skips Excluded and its children
			TFunction<TSharedPtr<SWidget>(const TSharedRef<SWidget>&, const SWidget*)> FindFocusable = [&FindFocusable](const TSharedRef<SWidget>& Widget,
				const SWidget* Excluded) -> TSharedPtr<SWidget>
			{
				if (&Widget.Get() == Excluded)
				{
					return nullptr;
				}
				if (Widget->SupportsKeyboardFocus())
				{
					return Widget;
				}
				FChildren* Children = Widget->GetChildren();
				for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
				{
					if (TSharedPtr<SWidget> Found = FindFocusable(Children->GetChildAt(Index), Excluded))
					{
						return Found;
					}
				}
				return nullptr;
			};
			const TSharedPtr<SWidget> ItemList = FindFocusable(View->TableViewer->AsWidget(), nullptr);
			const TSharedPtr<SWidget> OtherWidget = FindFocusable(View, &View->TableViewer->AsWidget().Get());
			if (!TestTrue(TEXT("The item list takes the keyboard focus"), ItemList.IsValid()) || !TestTrue(TEXT("And a widget outside it"), OtherWidget.IsValid()))
			{
				return;
			}
			const TSharedRef<SWindow> Window = SNew(SWindow).ClientSize(FVector2f(800.f, 600.f))
			[
				View
			];
			FSlateApplication::Get().AddWindow(Window);
			ON_SCOPE_EXIT
			{
				FSlateApplication::Get().ClearKeyboardFocus();
				Window->RequestDestroyWindow();
			};
			// The key press of the shortcut of Command, as the user set it in the editor preferences
			auto MakeShortcutKeyEvent = [](const TSharedPtr<FUICommandInfo>& Command)
			{
				const TSharedRef<const FInputChord> Chord = Command->GetFirstValidChord();
				const FModifierKeysState Modifiers(Chord->bShift, false, Chord->bCtrl, false, Chord->bAlt, false, Chord->bCmd, false, false);
				return FKeyEvent(Chord->Key, Modifiers, 0, false, 0, 0);
			};
			// The test sends Rename and not Delete outside the item list, because a text box takes Delete before the view gets it
			FSlateApplication::Get().SetKeyboardFocus(OtherWidget, EFocusCause::SetDirectly);
			const FKeyEvent RenameKey = MakeShortcutKeyEvent(FGenericCommands::Get().Rename);
			FSlateApplication::Get().ProcessKeyDownEvent(RenameKey);
			// Each key press gets its release, so no input processor keeps the key as held after the test
			FSlateApplication::Get().ProcessKeyUpEvent(RenameKey);
			TestFalse(TEXT("Rename renames no item while the focus is outside the item list"), Storage->HasColumns<FContentBrowserInlineRenameColumn>(View->TableViewer->GetWidgetRowHandle()));

			const FKeyEvent DeleteKey = MakeShortcutKeyEvent(FGenericCommands::Get().Delete);

			FSlateApplication::Get().SetKeyboardFocus(ItemList, EFocusCause::SetDirectly);
			if (!TestTrue(TEXT("The item list has the focus"), View->TableViewer->AsWidget()->HasFocusedDescendants() || ItemList->HasKeyboardFocus()))
			{
				return;
			}
			FSlateApplication::Get().ProcessKeyDownEvent(DeleteKey);
			FSlateApplication::Get().ProcessKeyUpEvent(DeleteKey);
			TestEqual(TEXT("Delete edits the selected item when the item list has the focus"), *Edits, TArray<EFixtureEditKind>({ EFixtureEditKind::Delete }));
		});

		It("Takes a drag of its items over a location", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> Operation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { Apple, Banana } });
			const FDragDropEvent Event(FPointerEvent(), Operation);
			TedsContentBrowser::Private::FItemDropTarget DropTarget;

			ContentSource->MakeEdit = [](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				return Edit.Kind == EFixtureEditKind::Move ? TFunction<void()>([]() {}) : TFunction<void()>();
			};
			// The test checks which drags the view takes, and not the text of the drag, as "Moves or copies the dropped items from the menu of
			// the drop" checks which edit the drop runs
			TestTrue(TEXT("A drag of the items over a location where they can move is a drop of the view"),
				DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestFalse(TEXT("A drag over an item is no drop of the view"), DropTarget.DragOver(*View, Event, [Banana]() { return Banana; }).IsEventHandled());

			ContentSource->MakeEdit = [](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (OutReason)
				{
					*OutReason = INVTEXT("Refused");
				}
				return {};
			};
			TestTrue(TEXT("A drag over a location which refuses the items with a reason is a drop of the view, which shows the reason"),
				DropTarget.DragOver(*View, Event, [Fruits]() { return Fruits; }).IsEventHandled());
			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestFalse(TEXT("With no menu on a drop"), TedsContentBrowser::Private::AddMoveCopyEntries(MenuBuilder, *View, { Apple, Banana }, Fruits));
			// A content source with no move and no copy gives no reason, and the drag keeps its own text, such as for a drop in a viewport
			ContentSource->MakeEdit = nullptr;
			TestFalse(TEXT("A drag over a location which refuses the items with no reason is no drop of the view"),
				DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());

			// The content source moves the items, so only the content source of the drag refuses it
			ContentSource->MakeEdit = [](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				return Edit.Kind == EFixtureEditKind::Move ? TFunction<void()>([]() {}) : TFunction<void()>();
			};
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> OtherOperation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				TEXT("Other"), { .Rows = { Apple } });
			TestFalse(TEXT("A drag of another content source is no drop of the view"),
				DropTarget.DragOver(*View, FDragDropEvent(FPointerEvent(), OtherOperation), [Vegetables]() { return Vegetables; }).IsEventHandled());
		});

		It("Finds the dragged rows again when a refresh replaces them during the drag", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			// The rows which the content source is asked to move
			const TSharedRef<TArray<RowHandle>> AskedRows = MakeShared<TArray<RowHandle>>();
			ContentSource->MakeEdit = [AskedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				AskedRows->Append(Edit.Rows);
				return []() {};
			};
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> Operation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { Apple }, .PathKeys = { View->GetItemPathKey(Apple) } });
			const FDragDropEvent Event(FPointerEvent(), Operation);
			TedsContentBrowser::Private::FItemDropTarget DropTarget;
			TestTrue(TEXT("The drag is a drop of the view"), DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());

			// As a refresh of the content source, with no OnItemsChanged
			Storage->RemoveRow(Apple);
			const RowHandle NewApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			AskedRows->Reset();
			TestTrue(TEXT("The drag stays a drop of the view after a refresh which replaces the dragged row"),
				DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the new row of the dragged item"), *AskedRows, TArray<RowHandle>({ NewApple }));

			// A drag of the List view or of the navigation tree carries no path key. Slate sends OnDragEnter first to the view which starts the
			// drag, and the view reads the path keys of the rows then
			UE::Editor::DataStorage::FRowHandleArray ListRows;
			ListRows.Add(NewApple);
			const FDragDropEvent ListEvent(FPointerEvent(), UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(ListRows)));
			SWidget& ViewWidget = *View;
			ViewWidget.OnDragEnter(FGeometry(), ListEvent);
			TedsContentBrowser::Private::FItemDropTarget ListDropTarget;
			TestTrue(TEXT("A drag of the List view is a drop of the view"), ListDropTarget.DragOver(*View, ListEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			Storage->RemoveRow(NewApple);
			const RowHandle NewerApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			AskedRows->Reset();
			TestTrue(TEXT("The drag of the List view stays a drop of the view after a refresh which replaces the dragged row"),
				ListDropTarget.DragOver(*View, ListEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the new row of the item dragged from the List view"), *AskedRows, TArray<RowHandle>({ NewerApple }));

			// The navigation tree is another drop target of the view, which the drag can enter only after the refresh
			Storage->RemoveRow(NewerApple);
			const RowHandle NewestApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			AskedRows->Reset();
			TedsContentBrowser::Private::FItemDropTarget TreeDropTarget;
			TestTrue(TEXT("The drag of the List view is a drop of another target of the view which it enters after a refresh"),
				TreeDropTarget.DragOver(*View, ListEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the new row of the item dragged from the List view, from the path keys which the view read"), *AskedRows,
				TArray<RowHandle>({ NewestApple }));

			// A refresh can replace the row of a drag of the List view before the drag enters a drop target
			UE::Editor::DataStorage::FRowHandleArray StartRows;
			StartRows.Add(NewestApple);
			const FDragDropEvent StartEvent(FPointerEvent(), UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(StartRows)));
			ViewWidget.OnDragEnter(FGeometry(), StartEvent);
			Storage->RemoveRow(NewestApple);
			const RowHandle LastApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			AskedRows->Reset();
			const TSharedRef<SNavigableContentView> OtherView = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			TedsContentBrowser::Private::FItemDropTarget OtherViewDropTarget;
			TestTrue(TEXT("The drag of the List view is a drop of another view which it enters after a refresh"),
				OtherViewDropTarget.DragOver(*OtherView, StartEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the new row of the item dragged from the List view, from the path keys of the view which starts the drag"), *AskedRows,
				TArray<RowHandle>({ LastApple }));

			// As a drag which started before a rename of Cherry to Apple
			const RowHandle Cherry = Fixture->AddItem(TEXT("Cherry"), Fruits);
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> RenamedOperation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { LastApple }, .PathKeys = { View->GetItemPathKey(Cherry) } });
			TedsContentBrowser::Private::FItemDropTarget RenamedDropTarget;
			TestFalse(TEXT("A drag of a row which has another path key than the drag is no drop of the view, as the menu of the drop refuses it"),
				RenamedDropTarget.DragOver(*View, FDragDropEvent(FPointerEvent(), RenamedOperation), [Vegetables]() { return Vegetables; }).IsEventHandled());
		});

		It("Drops no other item of a shared path key when a refresh removes the dragged item during the drag", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle OtherApple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			// The rows which the content source is asked to move
			const TSharedRef<TArray<RowHandle>> AskedRows = MakeShared<TArray<RowHandle>>();
			ContentSource->MakeEdit = [AskedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				AskedRows->Append(Edit.Rows);
				return []() {};
			};
			TestEqualStringsSensitive(TEXT("No path key for an item whose path key another item shares"), View->GetPathKeysToResolve({ Apple }), TArray<FString>({ FString() }));
			TestEqualStringsSensitive(TEXT("The path key of each item when the rows hold every item of the path key"), View->GetPathKeysToResolve({ Apple, OtherApple }),
				TArray<FString>({ View->GetItemPathKey(Apple), View->GetItemPathKey(OtherApple) }));

			// A drag of the List view carries no path key, and the view reads the path keys of the rows on OnDragEnter
			UE::Editor::DataStorage::FRowHandleArray ListRows;
			ListRows.Add(Apple);
			const FDragDropEvent ListEvent(FPointerEvent(), UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(ListRows)));
			SWidget& ViewWidget = *View;
			ViewWidget.OnDragEnter(FGeometry(), ListEvent);
			TedsContentBrowser::Private::FItemDropTarget DropTarget;
			TestTrue(TEXT("The drag is a drop of the view"), DropTarget.DragOver(*View, ListEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the dragged item"), *AskedRows, TArray<RowHandle>({ Apple }));

			// As a refresh of the content source which removes the dragged item and keeps the other item of its path key
			Storage->RemoveRow(Apple);
			AskedRows->Reset();
			TestFalse(TEXT("The drag is no drop of the view once the dragged item is gone"),
				DropTarget.DragOver(*View, ListEvent, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestTrue(TEXT("The content source is never asked to move the other item of the path key"), AskedRows->IsEmpty());
		});

		It("Finds again two replaced extra items whose path keys differ only by case", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			// The rows of the two extra items which the content source gives for Fruits
			const TSharedRef<TArray<RowHandle>> Kiwis = MakeShared<TArray<RowHandle>>(TArray<RowHandle>({ Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle),
				Fixture->AddItem(TEXT("kiwi"), InvalidRowHandle) }));
			Fixture->FindExtraItems = [Fruits, Kiwis](RowHandle Location)
			{
				return Location == Fruits ? *Kiwis : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			const TArray<RowHandle> OldKiwis = *Kiwis;
			const TArray<FString> PathKeys = { View->GetItemPathKey(OldKiwis[0]), View->GetItemPathKey(OldKiwis[1]) };
			if (!TestTrue(TEXT("The two extra items have path keys which differ only by case"), !PathKeys[0].IsEmpty()
				&& PathKeys[0].Equals(PathKeys[1], ESearchCase::IgnoreCase) && !PathKeys[0].Equals(PathKeys[1], ESearchCase::CaseSensitive)))
			{
				return;
			}

			// As a refresh of the content source, which sends OnItemsChanged later
			Storage->RemoveRow(OldKiwis[0]);
			Storage->RemoveRow(OldKiwis[1]);
			*Kiwis = { Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle), Fixture->AddItem(TEXT("kiwi"), InvalidRowHandle) };
			TestEqual(TEXT("ResolveRows gives the new row of each extra item"), View->ResolveRows(OldKiwis, PathKeys), *Kiwis);
		});

		It("Finds again a replaced row below an extra location when the refresh also replaced the location of the extra location", [this]()
		{
			const TSharedRef<RowHandle> Fruits = MakeShared<RowHandle>(Fixture->AddFolder(TEXT("Fruits"), Fixture->Root));
			// The extra location which the content source gives for Fruits, and its child
			const RowHandle Kiwi = Fixture->AddFolder(TEXT("Kiwi"), InvalidRowHandle);
			const RowHandle Seed = Fixture->AddItem(TEXT("Seed"), Kiwi);
			Fixture->FindExtraItems = [Fruits, Kiwi](RowHandle Location)
			{
				return Location == *Fruits ? TArray<RowHandle>({ Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			const FString SeedPathKey = View->GetItemPathKey(Seed);
			if (!TestFalse(TEXT("The child of the extra location has a path key"), SeedPathKey.IsEmpty()))
			{
				return;
			}

			// As a refresh of the content source which replaces Fruits and the child of the extra location, and sends OnItemsChanged later
			Storage->RemoveRow(*Fruits);
			*Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			Storage->RemoveRow(Seed);
			const RowHandle NewSeed = Fixture->AddItem(TEXT("Seed"), Kiwi);
			TestEqual(TEXT("ResolveRows gives the new row of the child, below the new row of the location of the extra location"),
				View->ResolveRows({ Seed }, { SeedPathKey }), TArray<RowHandle>({ NewSeed }));
		});

		It("Finds a dragged extra item again when the content source replaces it before OnItemsChanged", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			// The row of the extra item which the content source gives for Fruits
			const TSharedRef<RowHandle> Kiwi = MakeShared<RowHandle>(Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle));
			Fixture->FindExtraItems = [Fruits, Kiwi](RowHandle Location)
			{
				return Location == Fruits ? TArray<RowHandle>({ *Kiwi }) : TArray<RowHandle>();
			};
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			// The rows which the content source is asked to move
			const TSharedRef<TArray<RowHandle>> AskedRows = MakeShared<TArray<RowHandle>>();
			ContentSource->MakeEdit = [AskedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				AskedRows->Append(Edit.Rows);
				return []() {};
			};
			const FString KiwiPathKey = View->GetItemPathKey(*Kiwi);
			if (!TestFalse(TEXT("The extra item has a path key"), KiwiPathKey.IsEmpty()))
			{
				return;
			}
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> Operation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { *Kiwi }, .PathKeys = { KiwiPathKey } });
			const FDragDropEvent Event(FPointerEvent(), Operation);
			TedsContentBrowser::Private::FItemDropTarget DropTarget;
			TestTrue(TEXT("The drag of the extra item is a drop of the view"), DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());

			// As a refresh of the content source, which sends OnItemsChanged later
			const RowHandle OldKiwi = *Kiwi;
			Storage->RemoveRow(OldKiwi);
			*Kiwi = Fixture->AddItem(TEXT("Kiwi"), InvalidRowHandle);
			AskedRows->Reset();
			TestTrue(TEXT("The drag stays a drop of the view before the view knows the new row of the extra item"),
				DropTarget.DragOver(*View, Event, [Vegetables]() { return Vegetables; }).IsEventHandled());
			TestEqual(TEXT("Of the new row of the extra item"), *AskedRows, TArray<RowHandle>({ *Kiwi }));
			TestEqual(TEXT("ResolveRows gives the new row of the extra item, as the menus read it"), View->ResolveRows({ OldKiwi }, { KiwiPathKey }), TArray<RowHandle>({ *Kiwi }));
			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("The menu of the drop finds the new row of the extra item from the path key of the drag"),
				TedsContentBrowser::Private::AddMoveCopyEntries(MenuBuilder, *View, { OldKiwi }, Vegetables, { KiwiPathKey }));
		});

		It("Moves or copies the dropped items from the menu of the drop", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const RowHandle Banana = Fixture->AddItem(TEXT("Banana"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			// The rows and the target location of each move which runs
			const TSharedRef<TArray<RowHandle>> MovedRows = MakeShared<TArray<RowHandle>>();
			const TSharedRef<TArray<RowHandle>> MoveTargets = MakeShared<TArray<RowHandle>>();
			// The content source moves any rows and copies none
			auto MoveAnyRows = [MovedRows, MoveTargets](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				return [MovedRows, MoveTargets, Rows = TArray<RowHandle>(Edit.Rows), TargetLocation = Edit.TargetLocation]()
				{
					MovedRows->Append(Rows);
					MoveTargets->Add(TargetLocation);
				};
			};
			ContentSource->MakeEdit = MoveAnyRows;
			// Returns the action of the entry of MenuBuilder under the extension hook Name, else null
			auto FindEntryAction = [](FMenuBuilder& MenuBuilder, FName Name) -> const FUIAction*
			{
				for (const TSharedRef<const FMultiBlock>& Block : MenuBuilder.GetMultiBox()->GetBlocks())
				{
					if (Block->GetExtensionHook() == Name)
					{
						return &Block->GetDirectActions();
					}
				}
				return nullptr;
			};

			FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("A drop of items which can move has a menu"), TedsContentBrowser::Private::AddMoveCopyEntries(MenuBuilder, *View, { Apple, Banana }, Vegetables));
			const FUIAction* MoveHere = FindEntryAction(MenuBuilder, "MoveHere");
			const FUIAction* CopyHere = FindEntryAction(MenuBuilder, "CopyHere");
			if (!TestTrue(TEXT("With Move Here"), MoveHere != nullptr) || !TestTrue(TEXT("And Copy Here"), CopyHere != nullptr))
			{
				return;
			}
			CA_ASSUME(MoveHere != nullptr);
			CA_ASSUME(CopyHere != nullptr);
			TestTrue(TEXT("Move Here runs"), MoveHere->CanExecute());
			TestFalse(TEXT("Copy Here does not, as the content source copies no rows"), CopyHere->CanExecute());
			MoveHere->Execute();
			TestEqual(TEXT("Move Here moves the dropped rows"), *MovedRows, TArray<RowHandle>({ Apple, Banana }));
			TestEqual(TEXT("Into the target location"), *MoveTargets, TArray<RowHandle>({ Vegetables }));

			MovedRows->Reset();
			ContentSource->MakeEdit = [MovedRows, Banana](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move || Edit.Rows.Contains(Banana))
				{
					return {};
				}
				return [MovedRows, Rows = TArray<RowHandle>(Edit.Rows)]() { MovedRows->Append(Rows); };
			};
			MoveHere->Execute();
			TestEqual(TEXT("Move Here moves the items which the content source can move when it runs"), *MovedRows, TArray<RowHandle>({ Apple }));

			MovedRows->Reset();
			ContentSource->MakeEdit = MoveAnyRows;
			// A refresh of the content source replaces the row of an item with a new row of the same name while the menu is open
			Storage->RemoveRow(Banana);
			const RowHandle NewBanana = Fixture->AddItem(TEXT("Banana"), Fruits);
			ContentSource->OnItemsChanged().Broadcast({});
			MoveHere->Execute();
			TestEqual(TEXT("Move Here moves the new row of an item after a refresh"), *MovedRows, TArray<RowHandle>({ Apple, NewBanana }));

			MovedRows->Reset();
			ContentSource->MakeEdit = nullptr;
			MoveHere->Execute();
			TestTrue(TEXT("Move Here moves nothing once the content source refuses the move, as the items can change while the menu is open"), MovedRows->IsEmpty());
			FMenuBuilder RefusedMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestFalse(TEXT("A drop of items which can neither move nor copy has no menu"),
				TedsContentBrowser::Private::AddMoveCopyEntries(RefusedMenuBuilder, *View, { Apple, NewBanana }, Vegetables));
			TestTrue(TEXT("Nor any entry"), RefusedMenuBuilder.GetMultiBox()->GetBlocks().IsEmpty());

			// The target location can be one of the dropped rows, and the content source decides if it takes the move
			ContentSource->MakeEdit = MoveAnyRows;
			MovedRows->Reset();
			MoveTargets->Reset();
			FMenuBuilder SelfMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TedsContentBrowser::Private::AddMoveCopyEntries(SelfMenuBuilder, *View, { Vegetables, Apple }, Vegetables);
			if (const FUIAction* SelfMoveHere = FindEntryAction(SelfMenuBuilder, "MoveHere"))
			{
				SelfMoveHere->Execute();
			}
			TestEqual(TEXT("A drop on a dropped location moves into that location"), *MoveTargets, TArray<RowHandle>({ Vegetables }));
			TestEqual(TEXT("With that location among the moved items"), *MovedRows, TArray<RowHandle>({ Vegetables, Apple }));

			// The content source copies and moves any rows, so a Copy Here which ran a move would show in MovedRows
			MovedRows->Reset();
			const TSharedRef<TArray<RowHandle>> CopiedRows = MakeShared<TArray<RowHandle>>();
			const TSharedRef<TArray<RowHandle>> CopyTargets = MakeShared<TArray<RowHandle>>();
			ContentSource->MakeEdit = [MoveAnyRows, CopiedRows, CopyTargets](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Copy)
				{
					return MoveAnyRows(Edit, OutReason);
				}
				return [CopiedRows, CopyTargets, Rows = TArray<RowHandle>(Edit.Rows), TargetLocation = Edit.TargetLocation]()
				{
					CopiedRows->Append(Rows);
					CopyTargets->Add(TargetLocation);
				};
			};
			FMenuBuilder CopyMenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
			TestTrue(TEXT("A drop of items which can copy has a menu"), TedsContentBrowser::Private::AddMoveCopyEntries(CopyMenuBuilder, *View, { Apple, NewBanana }, Vegetables));
			const FUIAction* CopyMenuCopyHere = FindEntryAction(CopyMenuBuilder, "CopyHere");
			if (!TestTrue(TEXT("With Copy Here"), CopyMenuCopyHere != nullptr))
			{
				return;
			}
			CA_ASSUME(CopyMenuCopyHere != nullptr);
			TestTrue(TEXT("Copy Here runs"), CopyMenuCopyHere->CanExecute());
			CopyMenuCopyHere->Execute();
			TestEqual(TEXT("Copy Here copies the dropped rows"), *CopiedRows, TArray<RowHandle>({ Apple, NewBanana }));
			TestEqual(TEXT("Into the target location"), *CopyTargets, TArray<RowHandle>({ Vegetables }));
			TestTrue(TEXT("Copy Here moves no row"), MovedRows->IsEmpty());
		});

		It("Takes a drag of a favorite of the navigation tree or of a location as a drop of its location", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::Column, NAME_None, ContentSource);
			const TSharedRef<TArray<RowHandle>> MovedRows = MakeShared<TArray<RowHandle>>();
			// The content source moves any rows and copies none
			ContentSource->MakeEdit = [MovedRows](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				*MovedRows = TArray<RowHandle>(Edit.Rows);
				return []() {};
			};
			TedsContentBrowser::Private::FItemDropTarget DropTarget;
			auto MakeTreeDrag = [](RowHandle Row)
			{
				UE::Editor::DataStorage::FRowHandleArray Rows;
				Rows.Add(Row);
				return UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(Rows));
			};
			auto DragOverVegetables = [&DropTarget, &View, Vegetables](const TSharedRef<FDragDropOperation>& Operation)
			{
				return DropTarget.DragOver(*View, FDragDropEvent(FPointerEvent(), Operation), [Vegetables]() { return Vegetables; }).IsEventHandled();
			};

			// The navigation tree drags a favorite as its favorite row
			const RowHandle Favorite = Fixture->AddItem(TEXT("Fruits"), InvalidRowHandle);
			Storage->ChangeColumns(Favorite)
				.AddData(FContentSourceFavoriteColumn{ .ContentSourceName = ContentSource->GetName() })
				.AddData(FTypedElementRowReferenceColumn{ .Row = Fruits })
				.Commit();
			TestTrue(TEXT("A drag of a favorite of the tree is a drop of the view"), DragOverVegetables(MakeTreeDrag(Favorite)));
			TestEqual(TEXT("Of the location of the favorite"), *MovedRows, TArray<RowHandle>({ Fruits }));

			const RowHandle Unlisted = Fixture->AddItem(TEXT("Loose"), InvalidRowHandle);
			TestFalse(TEXT("A row which no location of the view lists is no drop of the view"), DragOverVegetables(MakeTreeDrag(Unlisted)));

			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> LocationOperation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { Fruits }, .LocationNames = { INVTEXT("Fruits") } });
			TestTrue(TEXT("A drag of a location alone from the item list is a drop of the view"), DragOverVegetables(LocationOperation));
		});

		It("Leaves out of a drag of the navigation tree the selected locations which the search of the tree hides", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Beet = Fixture->AddFolder(TEXT("Beet"), Fixture->Root);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView();
			const TSharedPtr<TedsContentBrowser::Private::SContentSourceNavigationTree> Tree = GetUpdatedNavigationTree(*View);
			if (!TestTrue(TEXT("The tree shows every location"), UpdateTreeUntilItHolds(Tree, { Fruits, Beet })))
			{
				return;
			}
			Tree->SetSearchText(TEXT("Fruits"));
			if (!TestTrue(TEXT("The search hides a location"), UpdateTreeUntil(Tree, [&Tree, Beet]() { return !Tree->NavigationTreeRows->GetRows().Contains(Beet); })))
			{
				return;
			}
			Tree->NavigationTree->SetSelection(Fruits, /*bSelected=*/ true, ESelectInfo::Direct);
			Tree->NavigationTree->SetSelection(Beet, /*bSelected=*/ true, ESelectInfo::Direct);
			// A drag of the tree holds each selected row, as STedsTableViewerRow starts it
			UE::Editor::DataStorage::FRowHandleArray SelectedRows;
			Tree->NavigationTree->ForEachSelectedRow([&SelectedRows](RowHandle Row)
			{
				SelectedRows.Add(Row);
			});
			if (!TestEqual(TEXT("The tree keeps the selection of the location which its search hides"), SelectedRows.Num(), 2))
			{
				return;
			}
			// The drop of the collections of the tree reads the same rows, as it prepares its rows before the tree leaves them out of the drag
			TestEqual(TEXT("The tree finds the selected location which its search hides"), Tree->FindSelectedRowsHiddenBySearch().Array(), TArray<RowHandle>({ Beet }));
			const TSharedRef<UE::Editor::DataStorage::Widgets::FTedsDragDropOp> TreeOperation = UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(SelectedRows));
			Tree->RemoveRowsHiddenBySearch(*TreeOperation);
			TestEqual(TEXT("The drag of the tree holds one location"), TreeOperation->GetRows().Num(), 1);
			TestTrue(TEXT("The location which the tree shows"), TreeOperation->GetRows().Contains(Fruits));

			// A press in the tree can start no drag, and the next drag can come from another widget, such as the item list
			UE::Editor::DataStorage::FRowHandleArray OtherRows;
			OtherRows.Add(Beet);
			const TSharedRef<UE::Editor::DataStorage::Widgets::FTedsDragDropOp> OtherOperation = UE::Editor::DataStorage::Widgets::FTedsDragDropOp::New(MoveTemp(OtherRows));
			Tree->RemoveRowsHiddenBySearch(*OtherOperation);
			TestEqual(TEXT("A drag of other rows than the selection of the tree keeps its rows"), OtherOperation->GetRows().Num(), 1);
		});

		It("Drops on the current location when the drag is over the item list and not over a location", [this]()
		{
			using TedsContentBrowser::Tests::EFixtureEditKind;
			using TedsContentBrowser::Tests::FFixtureEdit;
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::List, NAME_None, ContentSource);
			// The target location of each move which the content source is asked about
			const TSharedRef<TArray<RowHandle>> AskedTargets = MakeShared<TArray<RowHandle>>();
			ContentSource->MakeEdit = [AskedTargets](const FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				if (Edit.Kind != EFixtureEditKind::Move)
				{
					return {};
				}
				AskedTargets->AddUnique(Edit.TargetLocation);
				return []() {};
			};
			View->NavigateToFolders({ Vegetables });
			UpdateShownRows(*View);
			const TSharedRef<SWindow> Window = SNew(SWindow).ClientSize(FVector2f(800.f, 600.f))
			[
				View
			];
			FSlateApplication::Get().AddWindow(Window);
			ON_SCOPE_EXIT
			{
				Window->RequestDestroyWindow();
			};
			Window->SlatePrepass(1.f);
			FWidgetPath ItemListPath;
			if (!TestTrue(TEXT("The item list is in the window"), FSlateApplication::Get().GeneratePathToWidgetUnchecked(View->TableViewer->AsWidget(), ItemListPath)))
			{
				return;
			}
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> Operation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { Apple } });
			FDragDropEvent ItemListEvent(FPointerEvent(), Operation);
			ItemListEvent.SetEventPath(ItemListPath);
			TestTrue(TEXT("A drag over the empty item list is a drop of the view"), View->OnDragOver(FGeometry(), ItemListEvent).IsEventHandled());
			TestEqual(TEXT("On the current location"), *AskedTargets, TArray<RowHandle>({ Vegetables }));
			View->OnDragLeave(ItemListEvent);

			AskedTargets->Reset();
			const TSharedPtr<SHeaderRow> HeaderRow = FindHeaderRow(*View);
			FWidgetPath HeaderPath;
			if (!TestTrue(TEXT("The column header of the item list is in the window"),
				HeaderRow && FSlateApplication::Get().GeneratePathToWidgetUnchecked(HeaderRow.ToSharedRef(), HeaderPath)))
			{
				return;
			}
			FDragDropEvent HeaderEvent(FPointerEvent(), Operation);
			HeaderEvent.SetEventPath(HeaderPath);
			TestFalse(TEXT("A drag over the column header of the item list is no drop of the view"), View->OnDragOver(FGeometry(), HeaderEvent).IsEventHandled());
			TestTrue(TEXT("And asks about no location over the column header"), AskedTargets->IsEmpty());
			View->OnDragLeave(HeaderEvent);

			AskedTargets->Reset();
			FWidgetPath ViewPath;
			FSlateApplication::Get().GeneratePathToWidgetUnchecked(View, ViewPath);
			FDragDropEvent ViewEvent(FPointerEvent(), Operation);
			ViewEvent.SetEventPath(ViewPath);
			TestFalse(TEXT("A drag over another part of the view, such as its panels, is no drop of the view"), View->OnDragOver(FGeometry(), ViewEvent).IsEventHandled());
			TestTrue(TEXT("And asks about no location"), AskedTargets->IsEmpty());
		});

		It("Opens no menu for a release over another widget than the last drag over the view", [this]()
		{
			const RowHandle Fruits = Fixture->AddFolder(TEXT("Fruits"), Fixture->Root);
			const RowHandle Vegetables = Fixture->AddFolder(TEXT("Vegetables"), Fixture->Root);
			const RowHandle Apple = Fixture->AddItem(TEXT("Apple"), Fruits);
			const TSharedRef<TedsContentBrowser::Tests::FFixtureContentSource> ContentSource = MakeShared<TedsContentBrowser::Tests::FFixtureContentSource>(*Storage);
			const TSharedRef<SNavigableContentView> View = Fixture->MakeView(EAssetViewType::List, NAME_None, ContentSource);
			// Each move can run, so a release over the item list opens the menu of Move Here and Copy Here
			ContentSource->MakeEdit = [](const TedsContentBrowser::Tests::FFixtureEdit& Edit, FText* OutReason) -> TFunction<void()>
			{
				return Edit.Kind == TedsContentBrowser::Tests::EFixtureEditKind::Move ? TFunction<void()>([]() {}) : TFunction<void()>();
			};
			View->NavigateToFolders({ Vegetables });
			UpdateShownRows(*View);
			const TSharedRef<SWindow> Window = SNew(SWindow).ClientSize(FVector2f(800.f, 600.f))
			[
				View
			];
			FSlateApplication::Get().AddWindow(Window);
			ON_SCOPE_EXIT
			{
				Window->RequestDestroyWindow();
			};
			Window->SlatePrepass(1.f);
			FWidgetPath ItemListPath;
			FWidgetPath ViewPath;
			if (!TestTrue(TEXT("The item list is in the window"), FSlateApplication::Get().GeneratePathToWidgetUnchecked(View->TableViewer->AsWidget(), ItemListPath))
				|| !TestTrue(TEXT("The view is in the window"), FSlateApplication::Get().GeneratePathToWidgetUnchecked(View, ViewPath)))
			{
				return;
			}
			const TSharedRef<TedsContentBrowser::Private::FContentSourceRowDragDropOp> Operation = TedsContentBrowser::Private::FContentSourceRowDragDropOp::New(
				View->GetFavoritesSourceName(), { .Rows = { Apple } });
			FDragDropEvent ItemListEvent(FPointerEvent(), Operation);
			ItemListEvent.SetEventPath(ItemListPath);
			if (!TestTrue(TEXT("A drag over the empty item list is a drop of the view"), View->OnDragOver(FGeometry(), ItemListEvent).IsEventHandled()))
			{
				return;
			}
			// A refresh can put another widget under a cursor which does not move, and the release then comes with no DragOver over that widget
			FDragDropEvent ViewEvent(FPointerEvent(), Operation);
			ViewEvent.SetEventPath(ViewPath);
			TestFalse(TEXT("The release is no drop of the view"), View->OnDrop(FGeometry(), ViewEvent).IsEventHandled());
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
