// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NavigationTreeRowWidget.h"

#include "ContentBrowserItemWidgetFactory.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentBrowserNewItem.h"
#include "ContentSourceCollections.h"
#include "ContentSourceFavorites.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Framework/TypedElementAttributeBinding.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "ICollectionContainer.h"
#include "ICollectionSource.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateTypes.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SRowToolTip.h"
#include "Widgets/Text/SInlineEditableTextBlock.h"
#include "Widgets/Text/STextBlock.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(NavigationTreeRowWidget)

#define LOCTEXT_NAMESPACE "NavigationTreeRowWidget"

UE::Editor::DataStorage::IUiProvider::FPurposeID UNavigationTreeRowWidgetFactory::GetWidgetPurpose()
{
	using namespace UE::Editor::DataStorage;
	return IUiProvider::FPurposeInfo("ContentBrowser", "NavigationTreeRow", NAME_None).GeneratePurposeID();
}

const FName UNavigationTreeRowWidgetFactory::SectionTableName(TEXT("Editor_SourcesTreeSectionTable"));

const FName UNavigationTreeRowWidgetFactory::CollectionTableName(TEXT("Editor_SourcesTreeCollectionTable"));

void UNavigationTreeRowWidgetFactory::RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage)
{
	DataStorage.RegisterTable(UE::Editor::DataStorage::TTypedElementColumnTypeList<FSourcesTreeSectionColumn>(), SectionTableName);
	DataStorage.RegisterTable(UE::Editor::DataStorage::TTypedElementColumnTypeList<FSourcesTreeCollectionColumn>(), CollectionTableName);
}

void UNavigationTreeRowWidgetFactory::RegisterWidgetPurposes(UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;
	DataStorageUi.RegisterWidgetPurpose(
		IUiProvider::FPurposeInfo("ContentBrowser", "NavigationTreeRow", NAME_None,
			IUiProvider::EPurposeType::UniqueByName,
			LOCTEXT("NavigationTreeRow_PurposeDescription", "Widget that displays a row in the navigation tree of a Content Browser content source")));
}

void UNavigationTreeRowWidgetFactory::RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	// No row conditions, because the navigable rows of a content source can have any columns
	DataStorageUi.RegisterWidgetFactory<FNavigationTreeRowWidgetConstructor>(DataStorageUi.FindPurpose(GetWidgetPurpose()));
	DataStorageUi.RegisterWidgetFactory<FSourcesTreeCollectionToolTipConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::DataStorage::SRowToolTip::RowToolTipPurposeID),
		UE::Editor::DataStorage::Queries::TColumn<FSourcesTreeCollectionColumn>());
}

namespace TedsContentBrowser::Private::NavigationTreeRow
{
	// Returns the collection named in a collection row, also a new collection not created yet
	TOptional<FCollectionRef> FindNamedCollection(const UE::Editor::DataStorage::ICoreProvider& DataStorage, UE::Editor::DataStorage::RowHandle Row)
	{
		const FSourcesTreeCollectionColumn* Collection = DataStorage.IsRowAvailable(Row) ? DataStorage.GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr;
		if (!Collection || !Collection->Container || Collection->Name.IsNone())
		{
			return {};
		}
		return FCollectionRef(Collection->Container, Collection->Name, Collection->ShareType);
	}
}

TOptional<FCollectionRef> TedsContentBrowser::Private::FindSourcesTreeCollection(const UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::RowHandle Row)
{
	const FSourcesTreeCollectionColumn* Collection = DataStorage.IsRowAvailable(Row) ? DataStorage.GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr;
	return Collection && !Collection->NewCollection ? NavigationTreeRow::FindNamedCollection(DataStorage, Row) : TOptional<FCollectionRef>();
}

namespace TedsContentBrowser::Private::NavigationTreeRow
{
	// Returns the widget of a collection row as SCollectionTreeItem shows it, or the title of the container for a container heading. Each
	// lambda finds the collection again, as a rename changes the column in place
	TSharedRef<SWidget> MakeCollectionRowWidget(UE::Editor::DataStorage::ICoreProvider* DataStorage, UE::Editor::DataStorage::RowHandle Row,
		UE::Editor::DataStorage::RowHandle WidgetRow, const FSourcesTreeCollectionColumn& Collection)
	{
		if (Collection.Name.IsNone())
		{
			return SNew(STextBlock)
				.Text(Collection.Container ? Collection.Container->GetCollectionSource()->GetTitle() : FText::GetEmpty())
				.Font(FAppStyle::GetFontStyle("NormalFont"))
				.ColorAndOpacity(FSlateColor::UseSubduedForeground());
		}
		UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(WidgetRow, DataStorage);
		const TSharedRef<SInlineEditableTextBlock> NameBlock = SNew(SInlineEditableTextBlock)
			.Font(FAppStyle::GetFontStyle("NormalFont"))
			.Text_Lambda([DataStorage, Row]()
			{
				const TOptional<FCollectionRef> CurrentCollection = FindNamedCollection(*DataStorage, Row);
				return CurrentCollection.IsSet() ? FText::FromName(CurrentCollection->Name) : FText::GetEmpty();
			})
			.HighlightText(UE::Editor::DataStorage::TableViewerUtils::GetHighlightTextAttribute(DataStorage, WidgetRow))
			.IsReadOnly_Lambda([DataStorage, Row]()
			{
				const TOptional<FCollectionRef> CurrentCollection = FindNamedCollection(*DataStorage, Row);
				return !CurrentCollection.IsSet() || !Collections::CanChangeCollection(CurrentCollection.GetValue());
			})
			.IsSelected(WidgetRowBinder.BindEvent(&FExternalWidgetExclusiveSelectionColumn::IsSelectedExclusively))
			// A name which differs only by case is the same name, as in SCollectionView
			.OnVerifyTextChanged_Lambda([DataStorage, Row](const FText& NewName, FText& OutError)
			{
				const TOptional<FCollectionRef> CurrentCollection = FindNamedCollection(*DataStorage, Row);
				return !CurrentCollection.IsSet()
					|| NewName.ToString().Equals(CurrentCollection->Name.ToString(), ESearchCase::IgnoreCase)
					|| CurrentCollection->Container->IsValidCollectionName(NewName.ToString(), ECollectionShareType::CST_All, &OutError);
			})
			.OnTextCommitted_Lambda([DataStorage, Row](const FText& NewName, ETextCommit::Type CommitType)
			{
				const FSourcesTreeCollectionColumn* Column = DataStorage->IsRowAvailable(Row) ? DataStorage->GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr;
				if (Column && Column->OnNameCommitted)
				{
					// A copy, as the commit can remove the row and its column
					const TSharedRef<FOnCollectionNameCommitted> OnNameCommitted = Column->OnNameCommitted.ToSharedRef();
					OnNameCommitted->ExecuteIfBound(NewName, CommitType);
				}
			});
		if (Collection.OnRenameRequested)
		{
			// EnterEditingMode does nothing while a widget has the mouse capture
			Collection.OnRenameRequested->BindSPLambda(NameBlock, [WeakNameBlock = TWeakPtr<SInlineEditableTextBlock>(NameBlock)]()
			{
				const TSharedPtr<SInlineEditableTextBlock> PinnedNameBlock = WeakNameBlock.Pin();
				PinnedNameBlock->EnterEditingMode();
				return PinnedNameBlock->IsInEditMode();
			});
		}
		// The tree keeps the status and the color in the column, as GetStatus and GetColor lock the collection container
		auto GetCachedStatusWarning = [DataStorage, Row]()
		{
			const FSourcesTreeCollectionColumn* CurrentCollection = DataStorage->GetColumn<FSourcesTreeCollectionColumn>(Row);
			return CurrentCollection ? CurrentCollection->StatusWarning : FText::GetEmpty();
		};
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			// The same padding as the folder icon of SAssetTreeItem
			.Padding(0.f, 0.f, 2.f, 0.f)
			[
				SNew(SImage)
				.Image(FAppStyle::GetBrush("ContentBrowser.Collections"))
				.DesiredSizeOverride(FVector2D(16.f, 16.f))
				.ColorAndOpacity_Lambda([DataStorage, Row]()
				{
					const FSourcesTreeCollectionColumn* CurrentCollection = DataStorage->GetColumn<FSourcesTreeCollectionColumn>(Row);
					return FSlateColor(CurrentCollection ? CurrentCollection->Color : FLinearColor::White);
				})
			]
			// The name takes the free width, so a long name is cut before the warning icon, as in SAssetTagItem
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			[
				NameBlock
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(4.f, 0.f, 0.f, 0.f)
			[
				SNew(SImage)
				.Image(FAppStyle::GetBrush("Icons.Warning"))
				.ColorAndOpacity(FAppStyle::Get().GetSlateColor("Colors.AccentYellow"))
				.DesiredSizeOverride(FVector2D(16.f, 16.f))
				.ToolTipText_Lambda(GetCachedStatusWarning)
				.Visibility_Lambda([GetCachedStatusWarning]()
				{
					return GetCachedStatusWarning().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
				})
			];
	}

	// Adds a "Key: Value" line in the look of the tooltips of the Content Browser items
	void AddToolTipLine(const TSharedRef<SVerticalBox>& Lines, const FText& Key, const FText& Value)
	{
		Lines->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.Padding(0.f, 0.f, 4.f, 0.f)
				[
					SNew(STextBlock)
					.Font(FAppStyle::GetFontStyle("ContentBrowser.Tooltip.EntryFont"))
					.Text(FText::Format(LOCTEXT("ToolTipKeyFormat", "{0}:"), Key))
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				[
					SNew(STextBlock)
					.Font(FAppStyle::GetFontStyle("ContentBrowser.Tooltip.EntryFont"))
					.ColorAndOpacity(FStyleColors::White)
					.Text(Value)
				]
			];
	}
}

FNavigationTreeRowWidgetConstructor::FNavigationTreeRowWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FNavigationTreeRowWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;

	if (!DataStorage->IsRowAvailable(TargetRow))
	{
		return SNullWidget::NullWidget;
	}

	const RowHandle TableViewerRow = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);
	// A heading or a collection row shows when a drag of collections would drop on it
	auto AddDropTargetBorder = [DataStorage, TableViewerRow, TargetRow](const TSharedRef<SWidget>& Content) -> TSharedRef<SWidget>
	{
		return SNew(SBorder)
			.BorderImage(TedsContentBrowser::Private::MakeDropTargetBorder(DataStorage, TableViewerRow, TargetRow))
			.Padding(0.f)
			[
				Content
			];
	};

	// The heading of a section, in the look of the headers of the details panel
	if (const FSourcesTreeSectionColumn* Section = DataStorage->GetColumn<FSourcesTreeSectionColumn>(TargetRow))
	{
		return AddDropTargetBorder(SNew(SBox)
			.HeightOverride(TedsContentBrowser::Private::SourcesSectionHeadingHeight)
			.VAlign(VAlign_Center)
			[
				TedsContentBrowser::Private::MakeSourcesSectionHeading(*Section)
			]);
	}

	if (const FSourcesTreeCollectionColumn* Collection = DataStorage->GetColumn<FSourcesTreeCollectionColumn>(TargetRow))
	{
		return AddDropTargetBorder(TedsContentBrowser::Private::NavigationTreeRow::MakeCollectionRowWidget(DataStorage, TargetRow, WidgetRow, *Collection));
	}

	const FContentSourceViewParamsColumn* ViewParamsColumn = DataStorage->GetColumn<FContentSourceViewParamsColumn>(TableViewerRow);
	const FNavigationTreeFolderOpenColumn* FolderOpenColumn = DataStorage->GetColumn<FNavigationTreeFolderOpenColumn>(TableViewerRow);

	// A favorite shows its item: a folder, or the icon of the item
	if (DataStorage->HasColumns<FContentSourceFavoriteColumn>(TargetRow))
	{
		const FTypedElementRowReferenceColumn* Reference = DataStorage->GetColumn<FTypedElementRowReferenceColumn>(TargetRow);
		const RowHandle ItemRow = Reference ? Reference->Row : InvalidRowHandle;
		if (!DataStorage->IsRowAvailable(ItemRow) || !DataStorageUi)
		{
			return SNullWidget::NullWidget;
		}
		const bool bIsNavigable = FolderOpenColumn && FolderOpenColumn->IsNavigable && (*FolderOpenColumn->IsNavigable)(ItemRow);
		const TSharedPtr<SWidget> Label = TedsContentBrowser::Private::ConstructItemLabelWidget(*DataStorage, *DataStorageUi, ItemRow, WidgetRow,
			TedsContentBrowser::Private::FItemLabelLook{ .Font = FAppStyle::GetFontStyle("NormalFont") });
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(0.f, 0.f, 2.f, 0.f)
			[
				SNew(SBox)
				.WidthOverride(16.f)
				.HeightOverride(16.f)
				[
					TedsContentBrowser::Private::ConstructItemIconWidget(*DataStorage, *DataStorageUi, ItemRow, bIsNavigable,
						ViewParamsColumn ? ViewParamsColumn->NavigableRowColor : FSlateColor::UseForeground())
				]
			]
			// The name fills the row, so an inline rename fits the width of the tree
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			[
				TedsContentBrowser::Private::MakeInlineRenameLabel(DataStorage, TableViewerRow, TargetRow, Label ? Label.ToSharedRef() : SNullWidget::NullWidget)
			];
	}

	FAttributeBinder TargetRowBinder(TargetRow, DataStorage);
	const TSharedPtr<const TFunction<bool(RowHandle)>> IsFolderOpen = FolderOpenColumn ? FolderOpenColumn->IsFolderOpen : nullptr;
	const FSlateColor FolderColor = ViewParamsColumn ? ViewParamsColumn->NavigableRowColor : FSlateColor::UseForeground();
	// The root is the All folder of SPathView, with the name which the view gives the root
	TSharedPtr<SWidget> Label;
	if (ViewParamsColumn && TargetRow == ViewParamsColumn->RootRow)
	{
		Label = SNew(STextBlock).Text(ViewParamsColumn->RootDisplayName);
	}
	else if (DataStorageUi)
	{
		Label = TedsContentBrowser::Private::ConstructItemLabelWidget(
			*DataStorage,
			*DataStorageUi,
			TargetRow,
			WidgetRow,
			TedsContentBrowser::Private::FItemLabelLook{
				.Font = FAppStyle::GetFontStyle("NormalFont"),
				.OnGetColor = FOnGetWidgetColorAndOpacity::CreateLambda([DataStorage, TargetRow]()
				{
					return DataStorage->HasColumns<FReadOnlyNavigableRowTag>(TargetRow)
						? FSlateColor::UseSubduedForeground()
						: FSlateColor::UseForeground();
				}) });
	}

	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		// The padding of the folder icon of SAssetTreeItem
		.Padding(0.f, 0.f, 2.f, 0.f)
		[
			SNew(SImage)
			.Image_Lambda([IsFolderOpen, TargetRow]()
			{
				return FAppStyle::GetBrush((IsFolderOpen && (*IsFolderOpen)(TargetRow)) ? "Icons.FolderOpen" : "Icons.FolderClosed");
			})
			.ColorAndOpacity(TargetRowBinder.BindData(&FSlateColorColumn::Color, FolderColor))
		]
		// The name fills the row, so an inline rename fits the width of the tree
		+ SHorizontalBox::Slot()
		.FillWidth(1.f)
		.VAlign(VAlign_Center)
		[
			TedsContentBrowser::Private::MakeInlineRenameLabel(DataStorage, TableViewerRow, TargetRow, Label ? Label.ToSharedRef() : SNullWidget::NullWidget)
		];
}

TAttribute<const FSlateBrush*> TedsContentBrowser::Private::MakeDropTargetBorder(UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::RowHandle TreeWidgetRow, UE::Editor::DataStorage::RowHandle Row)
{
	// The default row style of STedsTableViewerRow, as the navigation tree gives its rows no style
	const FSlateBrush* DropIndicator = &FAppStyle::Get().GetWidgetStyle<FTableRowStyle>("SceneOutliner.TableViewRow").DropIndicator_Onto;
	UE::Editor::DataStorage::FAttributeBinder TreeBinder(TreeWidgetRow, DataStorage);
	return TreeBinder.BindData(&FNavigationTreeDropTargetColumn::Row, [Row, DropIndicator](const UE::Editor::DataStorage::RowHandle& DropTargetRow)
		{
			return DropTargetRow == Row ? DropIndicator : FAppStyle::GetNoBrush();
		},
		UE::Editor::DataStorage::InvalidRowHandle);
}

TSharedRef<SWidget> TedsContentBrowser::Private::MakeSourcesSectionHeading(const FSourcesTreeSectionColumn& Section)
{
	const TSharedPtr<const TFunction<FText()>> GetTitle = Section.GetTitle;
	// The same add button as the collections header of SContentBrowser
	TSharedRef<SWidget> AddButton = SNullWidget::NullWidget;
	if (Section.MakeAddMenu)
	{
		AddButton = SNew(SComboButton)
			.ComboButtonStyle(&FAppStyle::Get().GetWidgetStyle<FComboButtonStyle>("SimpleComboButton"))
			.HasDownArrow(false)
			.ToolTipText(Section.AddButtonToolTip)
			.OnGetMenuContent_Lambda([MakeAddMenu = Section.MakeAddMenu]() { return (*MakeAddMenu)(); })
			.ButtonContent()
			[
				SNew(SImage)
				.Image(FAppStyle::Get().GetBrush("Icons.PlusCircle"))
				.ColorAndOpacity(FSlateColor::UseForeground())
			];
	}
	auto MakeIcon = [](FName IconName, float Size)
	{
		return SNew(SImage)
			.Visibility(IconName.IsNone() ? EVisibility::Collapsed : EVisibility::Visible)
			.Image(IconName.IsNone() ? nullptr : FAppStyle::GetBrush(IconName))
			.DesiredSizeOverride(FVector2D(Size, Size))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground());
	};
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(0.f, 0.f, Section.LeadingIconName.IsNone() ? 0.f : 6.f, 0.f)
		[
			MakeIcon(Section.LeadingIconName, 16.f)
		]
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		[
			SNew(STextBlock)
			.Text_Lambda([GetTitle]()
			{
				return GetTitle ? (*GetTitle)().ToUpper() : FText::GetEmpty();
			})
			.Font(FAppStyle::GetFontStyle("SmallFontBold"))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
		]
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(4.f, 0.f, 0.f, 0.f)
		[
			MakeIcon(Section.IconName, 12.f)
		]
		+ SHorizontalBox::Slot()
		.FillWidth(1.f)
		[
			SNullWidget::NullWidget
		]
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		[
			AddButton
		];
}

FSourcesTreeCollectionToolTipConstructor::FSourcesTreeCollectionToolTipConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FSourcesTreeCollectionToolTipConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace TedsContentBrowser::Private;

	const TOptional<FCollectionRef> Collection = FindSourcesTreeCollection(*DataStorage, TargetRow);
	if (!Collection.IsSet())
	{
		// The heading of a collection container has the column too, and the tooltip opens once a factory matches, so it shows the title. A
		// collection not created yet shows its name
		const FSourcesTreeCollectionColumn* Column = DataStorage->GetColumn<FSourcesTreeCollectionColumn>(TargetRow);
		FText Text = FText::GetEmpty();
		if (Column && Column->NewCollection)
		{
			Text = FText::FromName(Column->Name);
		}
		else if (Column && Column->Container)
		{
			Text = Column->Container->GetCollectionSource()->GetTitle();
		}
		return SNew(STextBlock).Text(Text);
	}
	ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static;
	Collection->Container->GetCollectionStorageMode(Collection->Name, Collection->Type, StorageMode);
	FCollectionStatusInfo StatusInfo;
	const bool bHasStatusInfo = Collection->Container->GetCollectionStatusInfo(Collection->Name, Collection->Type, StatusInfo);
	// The same lines as the tooltip of SCollectionTreeItem, and a line for the status, which SCollectionTreeItem shows as an icon
	const TSharedRef<SVerticalBox> Lines = SNew(SVerticalBox);
	NavigationTreeRow::AddToolTipLine(Lines, LOCTEXT("CollectionShareTypeKey", "Share Type"), ECollectionShareType::ToText(Collection->Type));
	NavigationTreeRow::AddToolTipLine(Lines, LOCTEXT("CollectionStorageModeKey", "Storage Mode"), ECollectionStorageMode::ToText(StorageMode));
	if (StorageMode == ECollectionStorageMode::Static && bHasStatusInfo)
	{
		NavigationTreeRow::AddToolTipLine(Lines, LOCTEXT("CollectionObjectCountKey", "Object Count"), FText::AsNumber(StatusInfo.NumObjects));
	}
	const FText StatusWarning = Collections::GetStatusWarning(Collections::GetStatus(Collection.GetValue()));
	if (!StatusWarning.IsEmpty())
	{
		NavigationTreeRow::AddToolTipLine(Lines, LOCTEXT("CollectionStatusKey", "Status"), StatusWarning);
	}
	// The same padding as the folder tooltip of SAssetViewItemToolTip, as the other tooltips of the navigation tree
	return SNew(SBox)
		.Padding(FMargin(12.f, 8.f, 12.f, 2.f))
		.MinDesiredWidth(180.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(STextBlock)
				.Font(FAppStyle::GetFontStyle("ContentBrowser.Tooltip.EntryFont"))
				.ColorAndOpacity(FStyleColors::White)
				.Text(FText::FromName(Collection->Name))
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				// The color of the outline of the tooltips of the Content Browser
				SNew(SSeparator)
				.Orientation(Orient_Horizontal)
				.Thickness(1.f)
				.ColorAndOpacity(FAppStyle::GetBrush("AssetThumbnail.Tooltip.Border")->OutlineSettings.Color)
				.SeparatorImage(FAppStyle::Get().GetBrush("WhiteBrush"))
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			[
				Lines
			]
		];
}

#undef LOCTEXT_NAMESPACE
