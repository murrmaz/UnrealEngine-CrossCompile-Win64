// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Palettes/PalettePlaceMenu.h"

#include "Algo/Sort.h"
#include "Algo/StableSort.h"
#include "Containers/Set.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Features.h"
#include "DataStorage/MapKey.h"
#include "DataStorage/Queries/Conditions.h"
#include "DataStorage/Scope/EditorDataScope.h"
#include "DataStorage/Scope/EditorDataScopeWidgetMetaData.h"
#include "DragAndDrop/DropOperationInput.h"
#include "DragAndDrop/DropOperationSystem.h"
#include "Editor.h"
#include "Editor/ActorPositioning.h"
#include "Editor/EditorFeatures.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Framework/TypedElementSearcher.h"
#include "Elements/Framework/TypedElementSelectionSet.h"
#include "Elements/Interfaces/TypedElementDataStorageCompatibilityInterface.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "IContentBrowserSingleton.h"
#include "ILevelEditor.h"
#include "LevelEditor.h"
#include "LevelEditorViewport.h"
#include "Modules/ModuleManager.h"
#include "Palettes/ContentSourcePalettes.h"
#include "QueryStack/RowSearchNode.h"
#include "SEditorViewport.h"
#include "ScopedTransaction.h"
#include "Settings/ContentBrowserSettings.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateIconFinder.h"
#include "TedsAssetDataColumns.h"
#include "TedsQueryNode.h"
#include "TedsRowQueryResultsNode.h"
#include "ToolMenus.h"
#include "Widgets/ContentSourceRowTree.h"
#include "Widgets/ContentSourceSearch.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "PalettePlaceMenu"

namespace TedsContentBrowser::Private::Palettes
{
	using UE::Editor::ContentBrowser::IContentSource;
	using UE::Editor::ContentBrowser::FTableViewerInitParams;

	namespace PlaceMenuLocal
	{
		using namespace UE::Editor::DataStorage;

		const FName AddMenuName(TEXT("LevelEditor.LevelEditorToolBar.AddQuickMenu"));
		const FName PalettesSectionName(TEXT("ContentSourcePalettes"));
		const FName PathSearchKey(TEXT("Path"));

		// A menu of a few dozen entries, as the menus of the placement categories
		constexpr int32 MaxMenuItems = 50;

		/** Makes the content source of the bar named ContentSourceName, or null */
		TSharedPtr<IContentSource> MakeContentSource(FName ContentSourceName)
		{
			TSharedPtr<IContentSource> Made;
			IContentBrowserSingleton::Get().ForEachContentSourceFactory([ContentSourceName, &Made](const FName& Name, const IContentBrowserSingleton::FContentSourceFactory& Factory)
			{
				if (!Made && Name == ContentSourceName && Factory.IsBound())
				{
					Made = Factory.Execute();
				}
			});
			return Made;
		}

		/** The content source of a palette, enabled while this lives as while a view shows it, and what its view reads its rows with */
		class FPaletteReader final : public FNoncopyable
		{
		public:
			explicit FPaletteReader(FName InPaletteId)
				: PaletteId(InPaletteId)
				, Storage(GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName))
			{
				Source = MakeContentSource(GetContentSourceName(PaletteId));
				Palette = Source ? FPaletteContentSource::Find(Source.Get()) : nullptr;
				if (!Palette || !Storage)
				{
					return;
				}
				Source->OnContentSourceEnabled();
				Source->GetAssetViewInitParams(Params);
				// A palette names its items by their path in its base content source
				if (!Params.Hierarchy.IsSet() || Params.Hierarchy->NavigableConditions.IsEmpty())
				{
					return;
				}
				Params.Hierarchy->NavigableConditions.Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
				if (Params.QueryDescription.Conditions.IsSet() && !Params.QueryDescription.Conditions->IsCompiled())
				{
					Params.QueryDescription.Conditions->Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
				}
				RootLocation = Storage->LookupMappedRow(Params.Hierarchy->RootLocationDomain, Params.Hierarchy->RootLocationKey);
				FindColumnSearchers();
				bIsValid = Storage->IsRowAssigned(RootLocation) && !NameSearchers.IsEmpty();
			}

			~FPaletteReader()
			{
				if (Palette)
				{
					Source->OnContentSourceDisabled();
				}
			}

			bool IsValid() const
			{
				return bIsValid;
			}

			FPaletteContentSource& GetPalette() const
			{
				return *Palette;
			}

			/** Returns the tree of the rows, whose walks up read ExtraItemLocations for the extra items of the hierarchy */
			FContentSourceRowTree GetRowTree(const TMap<RowHandle, RowHandle>* ExtraItemLocations) const
			{
				return { .Storage = *Storage, .Hierarchy = *Params.Hierarchy, .RootLocation = RootLocation, .NameSearchers = NameSearchers, .ExtraItemLocations = ExtraItemLocations };
			}

			/** Returns the asset which a drag of Row carries, as the view drags it */
			FAssetData GetDragAssetData(RowHandle Row) const
			{
				FAssetData AssetData;
				if (!Source->GetDragAssetData(Row, AssetData))
				{
					if (const FAssetDataColumn_Experimental* Column = Storage->GetColumn<FAssetDataColumn_Experimental>(Row))
					{
						AssetData = Column->AssetData;
					}
				}
				return AssetData;
			}

			TArray<FPaletteItem> ReadItems(int32 MaxItems, bool& bOutHasMore) const
			{
				bOutHasMore = false;
				const TOptional<FPaletteContents> Contents = GetContents(PaletteId);
				if (!bIsValid || !Contents.IsSet())
				{
					return {};
				}
				// The path key of an extra item reads its location. A picked palette finds the locations on the paths of its items, and the
				// search of a palette can find a row anywhere, so it walks each location below the root, as a view does when it opens
				const TMap<RowHandle, RowHandle> ExtraItemLocations = Contents->PathKeys.IsSet()
					? GetRowTree(nullptr).FindExtraItemLocationsOnPaths(Contents->PathKeys.GetValue())
					: GetRowTree(nullptr).FindExtraItemLocations(RootLocation);
				const FContentSourceRowTree Tree = GetRowTree(&ExtraItemLocations);
				TArray<RowHandle> Rows;
				if (Contents->PathKeys.IsSet())
				{
					// The picked items in the order of the palette, which ignores its search. The key of a picked item also gives each other
					// row of its path, so the rows which the view hides everywhere go, as SNavigableContentView::MakeItemListQueryStack
					Rows = Tree.FindItemsByPathKey(Contents->PathKeys.GetValue());
					Rows.RemoveAll([this, &Tree](RowHandle Row)
					{
						return (Params.ExcludedItems && Params.ExcludedItems(Row))
							|| !Tree.IsShownByQuery(Row, Params.QueryDescription)
							|| Storage->HasColumns<FHideRowFromUITag>(Row);
					});
				}
				else
				{
					Rows = FindSearchedRows(Tree, Contents.GetValue());
				}
				// A folder places nothing
				Rows.RemoveAll([&Tree](RowHandle Row) { return Tree.IsNavigableRow(Row); });

				TArray<FPaletteItem> Items;
				Items.Reserve(FMath::Min(Rows.Num(), MaxItems));
				for (const RowHandle Row : Rows)
				{
					Items.Add({ .Row = Row, .Name = Tree.GetItemName(Row), .PathKey = Tree.GetItemPathKey(Row) });
				}
				if (!Contents->PathKeys.IsSet())
				{
					// The names of a content source can differ by case only, such as Verse identifiers
					Algo::StableSort(Items, [](const FPaletteItem& A, const FPaletteItem& B)
					{
						const int32 Order = A.Name.Compare(B.Name, ESearchCase::IgnoreCase);
						return Order != 0 ? Order < 0 : A.Name.Compare(B.Name, ESearchCase::CaseSensitive) < 0;
					});
				}
				if (Items.Num() > MaxItems)
				{
					Items.SetNum(MaxItems);
					bOutHasMore = true;
				}
				return Items;
			}

		private:
			/** The items of all the levels which the saved search of the palette lists, as SNavigableContentView::MakeTableViewerQueryStack */
			TArray<RowHandle> FindSearchedRows(const FContentSourceRowTree& Tree, const FPaletteContents& Contents) const
			{
				FContentSourceSearch Search(Source.ToSharedRef(), *Storage);
				Search.SetSearchBadges(Contents.SearchQueries, {});
				TArray<FSearchPillDesc> Pills;
				for (const FNavigableContentViewSearchPill& SavedPill : Contents.SearchPills)
				{
					Pills.Add({ .Queries = SavedPill.Queries, .bIsActive = SavedPill.bIsActive });
				}
				Search.SetSearchPills(Pills);
				Search.CommitSearchText(FText::FromString(Contents.SearchText));

				const FSearchBadgeFilters Filters = Search.MakeSearchBadgeFilters(Params.QueryDescription);
				FQueryDescription Query = Params.QueryDescription;
				if (Filters.QueryConditions.IsSet())
				{
					Query.Conditions = Query.Conditions.IsSet() ? Query.Conditions.GetValue() && Filters.QueryConditions.GetValue() : Filters.QueryConditions.GetValue();
					Query.Conditions->Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
				}
				// A DescendantOf condition would leave out the extra items of the hierarchy, which have no parent in NavigationHierarchy, so
				// IsListedInFolder keeps the rows below RootLocation of a content source with extra items
				if (!Params.Hierarchy->FindExtraItems)
				{
					Query.DescendantOfConditions.Add({ .RelationType = Params.Hierarchy->NavigationHierarchy, .ReferenceRow = RootLocation });
				}
				QueryStack::FRowQueryResultsNode Results(*Storage, MakeShared<QueryStack::FQueryNode>(*Storage, MoveTemp(Query)),
					QueryStack::FRowQueryResultsNode::ESyncActions::None);
				Results.Refresh();

				const FString FilteringText = Search.GetFilteringSearchText();
				const TOptional<FRowTextSearch> TextSearch = FilteringText.IsEmpty()
					? TOptional<FRowTextSearch>()
					: FRowTextSearch(FilteringText, GetDefault<UContentBrowserSettings>()->GetIncludeAssetPaths());
				TArray<RowHandle> Rows;
				// The query can give every row of the content source, and most rows share their location with others
				TMap<RowHandle, int32> LocationDepths;
				for (const RowHandle Row : Results.GetRows())
				{
					const bool bIsListed = (!Params.ExcludedItems || !Params.ExcludedItems(Row))
						&& Tree.IsListedInFolder(Row, LocationDepths)
						&& (!Filters.HasRowFilters() || Filters.PassesFilters(Row))
						&& (!TextSearch.IsSet() || TextSearch->Matches(ReadRowSearchText(Tree, Row, TextSearch.GetValue())));
					if (bIsListed)
					{
						Rows.Add(Row);
					}
				}
				return Rows;
			}

			/** The text of Row which TextSearch tests, as SNavigableContentView::ReadRowSearchText */
			FRowSearchText ReadRowSearchText(const FContentSourceRowTree& Tree, RowHandle Row, const FRowTextSearch& TextSearch) const
			{
				FRowSearchText RowText;
				RowText.Name = Tree.GetItemName(Row);
				const bool bTestsPathKey = !ColumnSearchersByKey.Contains(PathSearchKey) && TextSearch.CanTestColumn(PathSearchKey);
				FString Path;
				if (TextSearch.SearchesPaths() || bTestsPathKey)
				{
					const TArray<RowHandle> RowPath = Tree.BuildPathFromRoot(Row);
					for (int32 Index = 1; Index < RowPath.Num(); ++Index)
					{
						Path += TEXT('/');
						Path += Index == RowPath.Num() - 1 ? RowText.Name : Tree.GetItemName(RowPath[Index]);
					}
				}
				if (TextSearch.SearchesPaths())
				{
					RowText.Path = Path;
				}
				for (const TPair<FName, TArray<TArray<TSharedPtr<const FColumnSearcherInterface>>>>& KeySearchers : ColumnSearchersByKey)
				{
					if (TextSearch.CanTestColumn(KeySearchers.Key))
					{
						for (const TArray<TSharedPtr<const FColumnSearcherInterface>>& Searchers : KeySearchers.Value)
						{
							FString ColumnText = ReadCellText(*Storage, Searchers, Row);
							if (!ColumnText.IsEmpty())
							{
								RowText.ColumnTexts.Emplace(KeySearchers.Key, MoveTemp(ColumnText));
							}
						}
					}
				}
				if (bTestsPathKey)
				{
					RowText.ColumnTexts.Emplace(PathSearchKey, MoveTemp(Path));
				}
				return RowText;
			}

			/** The searchers of the columns, as SNavigableContentView::FindColumnSearchersAndNameSorter */
			void FindColumnSearchers()
			{
				IUiProvider* StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName);
				if (!StorageUi)
				{
					return;
				}
				const TWeakObjectPtr<const UScriptStruct> NameColumn = Params.NameColumn.IsValid() || Params.ColumnParams.IsEmpty()
					? Params.NameColumn
					: Params.ColumnParams[0].Type;
				const RowHandle CellPurposeRow = StorageUi->FindPurpose(Params.CellWidgetPurpose);
				for (const FTableViewerInitParams::FColumnParams& Column : Params.ColumnParams)
				{
					if (!Column.Type.IsValid())
					{
						continue;
					}
					TArray<TWeakObjectPtr<const UScriptStruct>> ColumnTypes = { Column.Type };
					StorageUi->CreateWidgetConstructors(CellPurposeRow, IUiProvider::EMatchApproach::LongestMatch, ColumnTypes, FMetaDataView(),
						[this, StorageUi, &Column, &NameColumn](IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
						{
							TArray<TSharedPtr<const FColumnSearcherInterface>> Searchers = Constructor->ConstructColumnSearchers(Storage, StorageUi, FMetaDataView());
							if (Column.Type == NameColumn)
							{
								NameSearchers = Searchers;
							}
							ColumnSearchersByKey.FindOrAdd(FName(Column.Type->GetDisplayNameText().ToString())).Add(MoveTemp(Searchers));
							return false;
						});
				}
			}

			FName PaletteId;
			ICoreProvider* Storage = nullptr;
			TSharedPtr<IContentSource> Source;
			FPaletteContentSource* Palette = nullptr;
			FTableViewerInitParams Params;
			RowHandle RootLocation = InvalidRowHandle;
			TArray<TSharedPtr<const FColumnSearcherInterface>> NameSearchers;
			// The searchers of each column, by the display name of the column, which a key of the search text names
			TMap<FName, TArray<TArray<TSharedPtr<const FColumnSearcherInterface>>>> ColumnSearchersByKey;
			bool bIsValid = false;
		};

		/** Returns the icon of the class Asset places, or of its nearest super with one, as the Verse tiles show it. Null when none has one */
		const FSlateBrush* FindItemIcon(const FAssetData& Asset)
		{
			// A class asset, such as a UVerseClass, places the class itself: the icon of its own type is the generic class icon
			const UClass* AssetType = Asset.GetClass();
			const UClass* Class = AssetType && AssetType->IsChildOf<UClass>() ? Cast<UClass>(Asset.FastGetAsset(/*bLoad*/ false)) : AssetType;
			for (; Class && Class != UObject::StaticClass(); Class = Class->GetSuperClass())
			{
				if (const FSlateBrush* ClassIcon = FSlateIconFinder::FindIcon(FName(TEXT("ClassIcon.") + Class->GetName())).GetOptionalIcon())
				{
					return ClassIcon;
				}
			}
			return nullptr;
		}

		/** Places Asset in the current level at the last click in a viewport, through the drop operations, as a drop of it in the viewport */
		bool PlaceAsset(const FAssetData& Asset)
		{
			using namespace UE::Editor::DataStorage::Operations;

			ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
			const ICompatibilityProvider* Compatibility = GetDataStorageFeature<ICompatibilityProvider>(CompatibilityFeatureName);
			UDropOperationSystem* DropSystem = Storage ? Storage->FindFactory<UDropOperationSystem>() : nullptr;
			FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor"));
			const TSharedPtr<ILevelEditor> LevelEditor = LevelEditorModule ? LevelEditorModule->GetFirstLevelEditor() : nullptr;
			const UWorld* World = GCurrentLevelEditingViewportClient ? GCurrentLevelEditingViewportClient->GetWorld() : nullptr;
			const ULevel* Level = World ? World->GetCurrentLevel() : nullptr;
			if (!Compatibility || !DropSystem || !LevelEditor || !Level || !Asset.IsValid())
			{
				return false;
			}
			const FScopedAssetRows AssetRows(MakeArrayView(&Asset, 1));
			const RowHandle SourceRow = Storage->LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(FMapKey(Asset.GetSoftObjectPath())));
			if (SourceRow == InvalidRowHandle)
			{
				return false;
			}
			// The scope of a drop in the viewport, or of its level editor
			const TSharedPtr<SEditorViewport> ViewportWidget = GCurrentLevelEditingViewportClient->GetEditorViewportWidget();
			const RowHandle ViewportScope = ViewportWidget ? GetWidgetScopeRow(*ViewportWidget) : InvalidRowHandle;
			const Scope::FPushScopeGuard ScopeGuard(ViewportScope != InvalidRowHandle ? ViewportScope : LevelEditor->GetEditingScopeRow(), Scope::EPushScope::OnlyIfValid);
			FRowHandleArray InputRows;
			if (!DropSystem->CreateInputRows(InputRows, FRowHandleArrayView(&SourceRow, 1, FRowHandleArrayView::EFlags::IsUnique),
				Compatibility->FindRowWithCompatibleObjectExplicit(Level), /*bAddDescription*/ false))
			{
				return false;
			}
			const FTransform Transform = FActorPositioning::GetSnappedSurfaceAlignedTransform(
				FSnappedPositioningData(GCurrentLevelEditingViewportClient, GEditor->ClickLocation, GEditor->ClickPlane));
			for (const RowHandle InputRow : InputRows.GetRows())
			{
				Storage->AddColumn(InputRow, FDropTransformColumn{ .Value = Transform });
			}
			int32 NumPlaced = 0;
			{
				FScopedTransaction Transaction(FText::Format(LOCTEXT("PlacePaletteItem", "Place {0}"), FText::FromName(Asset.AssetName)));
				NumPlaced = DropSystem->Apply(InputRows.GetRows());
				TArray<FTypedElementHandle> Placed;
				for (const RowHandle InputRow : InputRows.GetRows())
				{
					if (const FDropTypedElementResultColumn* Column = Storage->GetColumn<FDropTypedElementResultColumn>(InputRow))
					{
						Placed.Append(Column->Elements);
					}
				}
				if (NumPlaced == 0)
				{
					Transaction.Cancel();
				}
				else if (UTypedElementSelectionSet* SelectionSet = LevelEditor->GetMutableElementSelectionSet())
				{
					SelectionSet->SetSelection(Placed, FTypedElementSelectionOptions());
				}
			}
			DropSystem->RemoveInputRows(InputRows.GetRows());
			return NumPlaced > 0;
		}

		/** An item of a palette in the +Add menu: a click places it, a drag carries it as a drag out of the palette's view */
		class SPaletteMenuEntry final : public SCompoundWidget
		{
		public:
			SLATE_BEGIN_ARGS(SPaletteMenuEntry) {}
				SLATE_ARGUMENT(FText, Label)
				SLATE_ARGUMENT(FText, ToolTipText)
				SLATE_ARGUMENT(const FSlateBrush*, Icon)
				SLATE_ARGUMENT(FAssetData, Asset)
				SLATE_ARGUMENT(FName, BaseSource)
				SLATE_ARGUMENT(FString, PathKey)
			SLATE_END_ARGS()

			void Construct(const FArguments& InArgs)
			{
				Asset = InArgs._Asset;
				BaseSource = InArgs._BaseSource;
				PathKey = InArgs._PathKey;
				Style = &FAppStyle::Get().GetWidgetStyle<FButtonStyle>("Menu.Button");
				const float MenuIconSize = FAppStyle::Get().GetFloat("Menu.MenuIconSize");
				// The layout of an entry of the menus of the placement categories
				ChildSlot
				[
					SNew(SBorder)
					.BorderImage(this, &SPaletteMenuEntry::GetBorder)
					.Cursor(EMouseCursor::GrabHand)
					.ToolTipText(InArgs._ToolTipText)
					.Padding(FMargin(10.f, 3.f, 5.f, 3.f))
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.Padding(14.f, 0.f, 10.f, 0.f)
						.AutoWidth()
						.VAlign(VAlign_Center)
						[
							SNew(SBox)
							.WidthOverride(MenuIconSize)
							.HeightOverride(MenuIconSize)
							[
								SNew(SImage)
								.Image(InArgs._Icon)
								.ColorAndOpacity(FSlateColor::UseSubduedForeground())
							]
						]
						+ SHorizontalBox::Slot()
						.FillWidth(1.f)
						.VAlign(VAlign_Center)
						[
							SNew(STextBlock)
							.ColorAndOpacity(FSlateColor::UseForeground())
							.Text(InArgs._Label)
						]
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.VAlign(VAlign_Center)
						[
							SNew(SImage)
							.ColorAndOpacity(FSlateColor::UseSubduedForeground())
							.Image(FAppStyle::Get().GetBrush("Icons.DragHandle"))
						]
					]
				];
			}

			virtual FReply OnMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override
			{
				if (MouseEvent.GetEffectingButton() != EKeys::LeftMouseButton)
				{
					return FReply::Unhandled();
				}
				bIsPressed = true;
				return FReply::Handled().DetectDrag(SharedThis(this), EKeys::LeftMouseButton);
			}

			virtual FReply OnMouseButtonUp(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override
			{
				if (MouseEvent.GetEffectingButton() != EKeys::LeftMouseButton || !bIsPressed)
				{
					return FReply::Unhandled();
				}
				bIsPressed = false;
				if (PlaceAsset(Asset) && !PathKey.IsEmpty())
				{
					AddRecent(BaseSource, { PathKey });
				}
				// Ctrl keeps the menu open to place more, as in the menus of the placement categories
				if (!MouseEvent.IsControlDown())
				{
					FSlateApplication::Get().DismissAllMenus();
				}
				return FReply::Handled();
			}

			virtual FReply OnDragDetected(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override
			{
				bIsPressed = false;
				if (!Asset.IsValid())
				{
					return FReply::Unhandled();
				}
				TArray<FString> PathKeys;
				if (!PathKey.IsEmpty())
				{
					PathKeys.Add(PathKey);
				}
				return FReply::Handled().BeginDragDrop(FContentSourceDragDropOp::New({ Asset }, BaseSource, MoveTemp(PathKeys)));
			}

			virtual FSlateColor GetForegroundColor() const override
			{
				if (bIsPressed)
				{
					return Style->PressedForeground;
				}
				return IsHovered() ? Style->HoveredForeground : Style->NormalForeground;
			}

			virtual void OnMouseLeave(const FPointerEvent& MouseEvent) override
			{
				SCompoundWidget::OnMouseLeave(MouseEvent);
				bIsPressed = false;
			}

		private:
			const FSlateBrush* GetBorder() const
			{
				if (bIsPressed)
				{
					return &Style->Pressed;
				}
				return IsHovered() ? &Style->Hovered : &Style->Normal;
			}

			FAssetData Asset;
			FName BaseSource;
			FString PathKey;
			const FButtonStyle* Style = nullptr;
			bool bIsPressed = false;
		};

		void AddPaletteSubMenus(FToolMenuSection& Section)
		{
			// The palettes in the order of the bar
			TArray<FName> PaletteSourceNames;
			IContentBrowserSingleton::Get().ForEachContentSourceFactory([&PaletteSourceNames](const FName& Name, const IContentBrowserSingleton::FContentSourceFactory&)
			{
				PaletteSourceNames.Add(Name);
			});
			for (const FName SourceName : PaletteSourceNames)
			{
				const TSharedPtr<IContentSource> Source = MakeContentSource(SourceName);
				const FPaletteContentSource* Palette = Source ? FPaletteContentSource::Find(Source.Get()) : nullptr;
				if (!Palette)
				{
					continue;
				}
				const FName PaletteId = Palette->GetPaletteId();
				Section.AddSubMenu(SourceName, GetPaletteName(PaletteId), FText(),
					FNewToolMenuDelegate::CreateLambda([PaletteId](UToolMenu* SubMenu)
					{
						FillPaletteMenu(SubMenu, PaletteId);
					}),
					/*bInOpenSubMenuOnClick*/ false, Source->GetIcon());
			}
		}
	}

	TArray<FName> MakePaletteEntryNames(TConstArrayView<FPaletteItem> Items)
	{
		// FName ignores case, so two keys which differ by case only share a name. The order by the case-sensitive key, then by the name,
		// gives the name of the key to the same item whatever the order of Items. Two items of one key and one name keep the order of
		// Items, as the menu shows them with the same text
		TArray<int32> NamingOrder;
		for (int32 Index = 0; Index < Items.Num(); ++Index)
		{
			NamingOrder.Add(Index);
		}
		auto GetKey = [Items](int32 Index) -> const FString&
		{
			return Items[Index].PathKey.IsEmpty() ? Items[Index].Name : Items[Index].PathKey;
		};
		Algo::StableSort(NamingOrder, [Items, &GetKey](int32 A, int32 B)
		{
			const int32 KeyOrder = GetKey(A).Compare(GetKey(B), ESearchCase::CaseSensitive);
			return KeyOrder != 0 ? KeyOrder < 0 : Items[A].Name.Compare(Items[B].Name, ESearchCase::CaseSensitive) < 0;
		});
		// An entry replaces the entry of the same name, so each name is unique. The first item of each key takes the name of its key
		// before any item takes a number, so a numbered name, such as "Cube|1" for a second "Cube", never takes the name of another key
		TArray<FName> EntryNames;
		EntryNames.SetNum(Items.Num());
		TSet<FName> UsedNames;
		for (const int32 Index : NamingOrder)
		{
			const FName KeyName(GetKey(Index));
			bool bIsAlreadyUsed = false;
			UsedNames.Add(KeyName, &bIsAlreadyUsed);
			// An empty key gives NAME_None, which no number changes, so it takes a number in the loop below
			if (!bIsAlreadyUsed && !KeyName.IsNone())
			{
				EntryNames[Index] = KeyName;
			}
		}
		for (const int32 Index : NamingOrder)
		{
			if (!EntryNames[Index].IsNone())
			{
				continue;
			}
			const FString& Key = GetKey(Index);
			const TCHAR* BaseName = Key.IsEmpty() ? TEXT("PaletteItem") : *Key;
			// A key such as "Cube_0", which the menu does not list now, can keep a saved customization, and FName(TEXT("Cube"), 1) is that
			// name. "Cube|1" names another key only when a name of that key holds '|', which a package path cannot hold
			// (INVALID_LONGPACKAGE_CHARACTERS)
			FName EntryName;
			for (int32 Number = 1; EntryName.IsNone() || UsedNames.Contains(EntryName); ++Number)
			{
				EntryName = FName(FString::Printf(TEXT("%s|%d"), BaseName, Number));
			}
			UsedNames.Add(EntryName);
			EntryNames[Index] = EntryName;
		}
		return EntryNames;
	}

	void FillPaletteMenu(UToolMenu* Menu, FName PaletteId)
	{
		using namespace PlaceMenuLocal;

		const FPaletteReader Reader(PaletteId);
		bool bHasMore = false;
		const TArray<FPaletteItem> Items = Reader.ReadItems(MaxMenuItems, bHasMore);
		FToolMenuSection& Section = Menu->AddSection(TEXT("PaletteItems"));
		const FSlateBrush* PaletteIcon = Reader.IsValid() ? Reader.GetPalette().GetIcon().GetIcon() : nullptr;
		const FName BaseSource = Reader.IsValid() ? Reader.GetPalette().GetBaseSourceName() : NAME_None;
		const TArray<FName> EntryNames = MakePaletteEntryNames(Items);
		for (int32 Index = 0; Index < Items.Num(); ++Index)
		{
			const FPaletteItem& Item = Items[Index];
			const FAssetData Asset = Reader.GetDragAssetData(Item.Row);
			const FSlateBrush* Icon = FindItemIcon(Asset);
			const FString& Key = Item.PathKey.IsEmpty() ? Item.Name : Item.PathKey;
			Section.AddEntry(FToolMenuEntry::InitWidget(EntryNames[Index],
				SNew(SPaletteMenuEntry)
				.Label(FText::FromString(Item.Name))
				.ToolTipText(FText::Format(LOCTEXT("PaletteItemToolTip", "{0}\nClick to place in the current level, or drag into a viewport."),
					FText::FromString(Key)))
				.Icon(Icon ? Icon : PaletteIcon)
				.Asset(Asset)
				.BaseSource(BaseSource)
				.PathKey(Item.PathKey),
				FText(), /*bNoIndent*/ true, /*bSearchable*/ true));
		}
		if (Items.IsEmpty())
		{
			Section.AddMenuEntry(TEXT("NoPaletteItems"), LOCTEXT("NoPaletteItems", "No items"), FText(), FSlateIcon(),
				FUIAction(FExecuteAction(), FCanExecuteAction::CreateLambda([]() { return false; })));
		}
		else if (bHasMore)
		{
			Section.AddMenuEntry(TEXT("MorePaletteItems"),
				FText::Format(LOCTEXT("MorePaletteItems", "The first {0} items: the Content Browser lists them all"), FText::AsNumber(MaxMenuItems)),
				FText(), FSlateIcon(), FUIAction(FExecuteAction(), FCanExecuteAction::CreateLambda([]() { return false; })));
		}
	}

	TArray<FPaletteItem> GetPaletteItems(FName PaletteId, int32 MaxItems, bool& bOutHasMore)
	{
		return PlaceMenuLocal::FPaletteReader(PaletteId).ReadItems(MaxItems, bOutHasMore);
	}

	void RegisterPlaceMenu()
	{
		using namespace PlaceMenuLocal;

		// Without actor authoring, the palettes take the place of the placement categories
		if (UE::Editor::Features::IsActorAuthoringEnabled())
		{
			return;
		}
		UToolMenu* Menu = UToolMenus::Get()->ExtendMenu(AddMenuName);
		FToolMenuSection& Section = Menu->AddSection(PalettesSectionName, LOCTEXT("PalettesSection", "Place"), FToolMenuInsert(NAME_None, EToolMenuInsertType::First));
		Section.AddDynamicEntry(TEXT("Palettes"), FNewToolMenuSectionDelegate::CreateStatic(&AddPaletteSubMenus));
	}

	void UnregisterPlaceMenu()
	{
		if (UToolMenus* ToolMenus = UToolMenus::TryGet())
		{
			if (UToolMenu* Menu = ToolMenus->FindMenu(PlaceMenuLocal::AddMenuName))
			{
				Menu->RemoveSection(PlaceMenuLocal::PalettesSectionName);
			}
		}
	}
}

#undef LOCTEXT_NAMESPACE
