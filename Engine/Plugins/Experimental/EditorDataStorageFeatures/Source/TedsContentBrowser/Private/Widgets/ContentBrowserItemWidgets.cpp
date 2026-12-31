// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentBrowserItemWidgets.h"

#include "ContentBrowserItemWidgetFactory.h"
#include "ContentBrowserNewItem.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "Elements/Columns/TypedElementHiearchyColumns.h"
#include "Elements/Columns/TypedElementLabelColumns.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Framework/TypedElementAttributeBinding.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Internationalization/BreakIterator.h"
#include "Misc/ComparisonUtility.h"
#include "Rendering/DrawElements.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateStyleRegistry.h"
#include "Styling/SlateTypes.h"
#include "Styling/StyleColors.h"
#include "TedsAssetDataColumns.h"
#include "TedsAssetDataHelper.h"
#include "TedsAssetDataWidgetColumns.h"
#include "TedsTableViewerUtils.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ContentBrowserItemWidgets)
#include UE_INLINE_GENERATED_CPP_BY_NAME(ContentBrowserItemWidgetFactory)

#define LOCTEXT_NAMESPACE "ContentBrowserItemWidgets"

namespace TedsContentBrowser::Private
{
	// Returns the thumbnail of TargetRow, made by the widget constructor of the "ContentBrowser.Thumbnail" purpose which matches
	// the row best, or null when none matches
	static TSharedPtr<SWidget> CreateThumbnailWidget(
		UE::Editor::DataStorage::ICoreProvider* Storage,
		UE::Editor::DataStorage::IUiProvider* StorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments)
	{
		using namespace UE::Editor::DataStorage;

		// The thumbnail factories match on the columns of the row, as in FContentBrowserListViewNameWidgetConstructor
		TArray<TWeakObjectPtr<const UScriptStruct>> RowColumns;
		Storage->ListColumns(TargetRow, [&RowColumns](const UScriptStruct& ColumnType)
		{
			RowColumns.Emplace(&ColumnType);
			return true;
		});
		IUiProvider::FWidgetConstructorPtr ThumbnailConstructor;
		StorageUi->CreateWidgetConstructors(
			StorageUi->FindPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Thumbnail", NAME_None).GeneratePurposeID()),
			IUiProvider::EMatchApproach::LongestMatch,
			RowColumns,
			Arguments,
			[&ThumbnailConstructor](IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
			{
				ThumbnailConstructor = MoveTemp(Constructor);
				return false;
			});
		if (!ThumbnailConstructor)
		{
			return nullptr;
		}

		const RowHandle ThumbnailRow = Storage->AddRow(Storage->FindTable(TedsAssetDataHelper::TableView::GetWidgetTableName()));
		if (ThumbnailRow == InvalidRowHandle)
		{
			return nullptr;
		}
		const FTableRowParentColumn* ParentColumn = Storage->GetColumn<FTableRowParentColumn>(WidgetRow);
		Storage->ChangeColumns(ThumbnailRow)
			.AddData(
				FTypedElementRowReferenceColumn{ .Row = TargetRow },
				FTableRowParentColumn{ .Parent = ParentColumn ? ParentColumn->Parent : InvalidRowHandle })
			.Commit();
		TableViewerUtils::ForwardRowTooltipTag(*Storage, WidgetRow, ThumbnailRow);
		// The thumbnail finds the thumbnail size of the table viewer through this parent
		Storage->SetParentRow(Storage->FindHierarchyByName(TableViewerUtils::GetWidgetHierarchyName()), ThumbnailRow, WidgetRow);

		TSharedPtr<SWidget> Thumbnail = StorageUi->ConstructWidget(ThumbnailRow, *ThumbnailConstructor, Arguments);
		// A widget removes its row when it goes, so a row with no widget goes now, as IUiProvider::ConstructWidget removes it
		if (!Thumbnail)
		{
			Storage->RemoveRow(ThumbnailRow);
		}
		return Thumbnail;
	}

	// Returns Thumbnail, or the folder or file icon of TargetRow at the small sizes of the table viewer, as SAssetListItem. A null
	// Thumbnail gives the icon at every size
	static TSharedRef<SWidget> MakeIconOrThumbnailWidget(
		UE::Editor::DataStorage::ICoreProvider* Storage,
		UE::Editor::DataStorage::IUiProvider* StorageUi,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		bool bIsNavigable,
		const TSharedPtr<SWidget>& Thumbnail)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle TableViewerRow = TableViewerUtils::GetTableViewerUiRow(Storage, WidgetRow);
		const FContentSourceViewParamsColumn* ViewParamsColumn = Storage->GetColumn<FContentSourceViewParamsColumn>(TableViewerRow);
		// The folder icon of SAssetListItem in the Content Browser style, which is registered with the Content Browser module, in the
		// color of the folder row, else the folder color of the view, as the navigation tree tints it
		const ISlateStyle* ContentBrowserStyle = FSlateStyleRegistry::FindSlateStyle("ContentBrowser");
		const TSharedRef<SWidget> IconImage = bIsNavigable
			? StaticCastSharedRef<SWidget>(SNew(SImage)
				.Image((ContentBrowserStyle ? *ContentBrowserStyle : FAppStyle::Get()).GetBrush("ContentBrowser.ColumnViewFolderIcon"))
				.ColorAndOpacity(FAttributeBinder(TargetRow, Storage).BindData(
					&FSlateColorColumn::Color,
					ViewParamsColumn ? ViewParamsColumn->NavigableRowColor : FSlateColor::UseForeground())))
			: ConstructItemFileIconWidget(*StorageUi, TargetRow);
		const TAttribute<FOptionalSize> IconSize = TAttribute<FOptionalSize>::CreateLambda([Storage, TableViewerRow]()
		{
			const FSizeValueColumn_Experimental* SizeValueColumn = Storage->GetColumn<FSizeValueColumn_Experimental>(TableViewerRow);
			return SizeValueColumn ? FOptionalSize(SizeValueColumn->SizeValue) : FOptionalSize();
		});

		const TSharedRef<SWidget> Icon = SNew(SBox)
			.WidthOverride(IconSize)
			.HeightOverride(IconSize)
			[
				IconImage
			];
		if (!Thumbnail)
		{
			return Icon;
		}

		return SNew(SWidgetSwitcher)
			.WidgetIndex_Lambda([Storage, TableViewerRow, bIsNavigable]()
			{
				const FThumbnailSizeColumn_Experimental* ThumbnailSizeColumn = Storage->GetColumn<FThumbnailSizeColumn_Experimental>(TableViewerRow);
				const EThumbnailSize ThumbnailSize = ThumbnailSizeColumn ? ThumbnailSizeColumn->ThumbnailSize : EThumbnailSize::Medium;
				return ShowsIconInNameCell(bIsNavigable, ThumbnailSize) ? 0 : 1;
			})
			+ SWidgetSwitcher::Slot()
			[
				Icon
			]
			+ SWidgetSwitcher::Slot()
			[
				Thumbnail.ToSharedRef()
			];
	}

	void SNavigableStateContent::Construct(const FArguments& InArgs)
	{
		IsNavigable = InArgs._IsNavigable;
		OnMakeContent = InArgs._OnMakeContent;
		bShowsNavigableRow = IsNavigable.Get();
		SetCanTick(IsNavigable.IsBound());
		ChildSlot
		[
			OnMakeContent.Execute(bShowsNavigableRow)
		];
	}

	void SNavigableStateContent::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
	{
		SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);

		const bool bIsNavigable = IsNavigable.Get();
		if (bIsNavigable != bShowsNavigableRow)
		{
			bShowsNavigableRow = bIsNavigable;
			ChildSlot
			[
				OnMakeContent.Execute(bShowsNavigableRow)
			];
		}
	}
}

namespace UE::Editor::ContentBrowser
{
	FString MakeItemPathKey(TConstArrayView<FString> FolderNames, FStringView ItemName)
	{
		TStringBuilder<256> PathKey;
		for (const FString& FolderName : FolderNames)
		{
			PathKey << TEXT('/') << FolderName;
		}
		PathKey << TEXT('/') << ItemName;
		return FString(PathKey);
	}

	DataStorage::IUiProvider::FPurposeID GetItemLabelPurpose()
	{
		return DataStorage::IUiProvider::FPurposeInfo("ContentBrowser", "Item", "Label").GeneratePurposeID();
	}

	DataStorage::IUiProvider::FPurposeID GetItemDetailsPurpose()
	{
		return DataStorage::IUiProvider::FPurposeInfo("ContentBrowser", "Item", "Details").GeneratePurposeID();
	}

	DataStorage::IUiProvider::FPurposeID GetItemFileIconPurpose()
	{
		return DataStorage::IUiProvider::FPurposeInfo("ContentBrowser", "Item", "FileIcon").GeneratePurposeID();
	}

	TSharedRef<SWidget> MakeFileIconWidget(TAttribute<FSlateColor> Color)
	{
		// The file icon of SAssetListItem in the Content Browser style, which is registered with the Content Browser module
		const ISlateStyle* ContentBrowserStyle = FSlateStyleRegistry::FindSlateStyle("ContentBrowser");
		return SNew(SImage)
			.Image((ContentBrowserStyle ? *ContentBrowserStyle : FAppStyle::Get()).GetBrush("ContentBrowser.FileImage"))
			.ColorAndOpacity(MoveTemp(Color));
	}

	TSharedRef<STextBlock> MakeItemTextWidget(DataStorage::ICoreProvider* Storage, DataStorage::RowHandle WidgetRow, TAttribute<FText> Text)
	{
		using namespace UE::Editor::DataStorage;

		const FTextOverflowPolicyColumn_Experimental* OverflowPolicyColumn = Storage->GetColumn<FTextOverflowPolicyColumn_Experimental>(WidgetRow);
		const ETextOverflowPolicy OverflowPolicy = OverflowPolicyColumn ? OverflowPolicyColumn->OverflowPolicy : ETextOverflowPolicy::Ellipsis;
		// The name of a tile wraps over its lines, as the name of SAssetTileItem
		const bool bWrapsText = OverflowPolicy == ETextOverflowPolicy::MultilineEllipsis;
		FAttributeBinder WidgetRowBinder(WidgetRow, Storage);
		return SNew(STextBlock)
			.Font(WidgetRowBinder.BindData(&FFontStyleColumn_Experimental::FontInfo, FAppStyle::GetFontStyle("NormalFont")))
			.ColorAndOpacity(WidgetRowBinder.BindEventAttribute(&FOnGetWidgetColorAndOpacityColumn_Experimental::OnGetWidgetColorAndOpacity, FSlateColor::UseForeground()))
			.Visibility(WidgetRowBinder.BindData(&FWidgetVisibilityColumn_Experimental::Visibility, EVisibility::Visible))
			.OverflowPolicy(OverflowPolicy)
			.AutoWrapText(bWrapsText)
			// A name with no camel case break, such as a long Verse identifier, still wraps
			.WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
			.LineBreakPolicy(bWrapsText ? TSharedPtr<IBreakIterator>(FBreakIterator::CreateCamelCaseBreakIterator()) : TSharedPtr<IBreakIterator>())
			.Text(MoveTemp(Text));
	}

	TSharedRef<STextBlock> MakeItemLabelWidget(DataStorage::ICoreProvider* Storage, DataStorage::RowHandle WidgetRow, TAttribute<FText> Label)
	{
		TSharedRef<STextBlock> LabelWidget = MakeItemTextWidget(Storage, WidgetRow, MoveTemp(Label));
		// The search text, as SAssetView highlights it in the names
		LabelWidget->SetHighlightText(DataStorage::TableViewerUtils::GetHighlightTextAttribute(Storage, WidgetRow));
		return LabelWidget;
	}

	TSharedRef<SWidget> MakeNameCellWidget(
		DataStorage::ICoreProvider* Storage,
		DataStorage::IUiProvider* StorageUi,
		DataStorage::RowHandle TargetRow,
		DataStorage::RowHandle WidgetRow,
		TAttribute<bool> IsNavigable,
		TAttribute<FText> Name)
	{
		// The spacing of the name column of the List view of SAssetView
		constexpr float ColumnLeadingPadding = 8.f;
		constexpr float ThumbnailToTextPadding = 6.f;

		// The thumbnail options of the tiles of the Grid view, in place of the metadata of the cell, which is valid only during its
		// CreateWidget, while SNavigableStateContent makes the thumbnail again later
		DataStorage::FMetaData ThumbnailOptions;
		ThumbnailOptions.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailStatusMetaDataName(), true);
		ThumbnailOptions.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailFadeInMetaDataName(), true);
		ThumbnailOptions.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailHintTextMetaDataName(), false);
		ThumbnailOptions.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailRealTimeOnHoveredMetaDataName(), false);

		TSharedRef<SHorizontalBox> Cell = SNew(SHorizontalBox);
		Cell->AddSlot()
			.AutoWidth()
			.Padding(ColumnLeadingPadding, 0.f, ThumbnailToTextPadding, 0.f)
			.VAlign(VAlign_Center)
			[
				SNew(TedsContentBrowser::Private::SNavigableStateContent)
				.IsNavigable(MoveTemp(IsNavigable))
				.OnMakeContent_Lambda([Storage, StorageUi, TargetRow, WidgetRow, ThumbnailOptions = MoveTemp(ThumbnailOptions)](bool bIsNavigable)
				{
					// Makes the thumbnail also at the sizes which show the icon, so a change of the size shows it at once
					return TedsContentBrowser::Private::MakeIconOrThumbnailWidget(
						Storage,
						StorageUi,
						TargetRow,
						WidgetRow,
						bIsNavigable,
						TedsContentBrowser::Private::CreateThumbnailWidget(
							Storage,
							StorageUi,
							TargetRow,
							WidgetRow,
							DataStorage::FGenericMetaDataView(ThumbnailOptions)));
				})
			];
		TSharedPtr<SWidget> NameWidget;
		if (const FContentBrowserNewItemColumn* NewItem = Storage->GetColumn<FContentBrowserNewItemColumn>(TargetRow); NewItem && NewItem->Item)
		{
			NameWidget = TedsContentBrowser::Private::MakeNewItemNameWidget(NewItem->Item.ToSharedRef());
		}
		else
		{
			const TSharedRef<STextBlock> Text = SNew(STextBlock)
				.Text(MoveTemp(Name))
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis);
			// The search text, as the name of SAssetListItem
			Text->SetHighlightText(DataStorage::TableViewerUtils::GetHighlightTextAttribute(Storage, WidgetRow));
			NameWidget = TedsContentBrowser::Private::MakeInlineRenameLabel(Storage, DataStorage::TableViewerUtils::GetTableViewerUiRow(Storage, WidgetRow),
				TargetRow, Text);
		}
		Cell->AddSlot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			[
				NameWidget.ToSharedRef()
			];
		return Cell;
	}

	TSharedRef<SWidget> MakeTextCellWidget(TAttribute<FText> Text)
	{
		return SNew(STextBlock)
			.Text(MoveTemp(Text))
			.OverflowPolicy(ETextOverflowPolicy::Ellipsis);
	}

	FNavigableRowsFirstSorter::FNavigableRowsFirstSorter(FName InIdentifier, FText InShortName)
		: Identifier(InIdentifier)
		, ShortName(MoveTemp(InShortName))
	{
	}

	FText FNavigableRowsFirstSorter::GetShortName() const
	{
		return ShortName;
	}

	FName FNavigableRowsFirstSorter::GetIdentifier() const
	{
		return Identifier;
	}

	int32 FNavigableRowsFirstSorter::OnCompare(
		const DataStorage::ICoreProvider& Storage,
		DataStorage::RowHandle Left,
		const FContentBrowserSortScratch& LeftScratch,
		DataStorage::RowHandle Right,
		const FContentBrowserSortScratch& RightScratch) const
	{
		if (LeftScratch.bIsNavigable != RightScratch.bIsNavigable)
		{
			return LeftScratch.bIsNavigable ? -1 : 1;
		}

		// A new item, whose columns the content source does not read, sorts by its default name. Only a row without a text reads a column
		auto GetText = [&Storage](DataStorage::RowHandle Row, const FContentBrowserSortScratch& Scratch) -> FStringView
		{
			if (Scratch.Text.IsEmpty() && Storage.HasColumns<FContentBrowserNewItemColumn>(Row))
			{
				const FTypedElementLabelColumn* Label = Storage.GetColumn<FTypedElementLabelColumn>(Row);
				return Label ? FStringView(Label->Label) : FStringView();
			}
			return Scratch.Text;
		};
		const FStringView LeftText = GetText(Left, LeftScratch);
		const FStringView RightText = GetText(Right, RightScratch);

		// Rows without a text sort last
		if (LeftText.IsEmpty() != RightText.IsEmpty())
		{
			return LeftText.IsEmpty() ? 1 : -1;
		}

		// The compare of the names in FAssetViewSortManager, which ignores the case and puts "Item2" before "Item10"
		return UE::ComparisonUtility::CompareWithNumericSuffix(LeftText, RightText);
	}
}

namespace TedsContentBrowser::Private
{
	bool ShowsIconInNameCell(bool bIsNavigable, EThumbnailSize ThumbnailSize)
	{
		return bIsNavigable ? ThumbnailSize < EThumbnailSize::Medium : ThumbnailSize == EThumbnailSize::Tiny;
	}

	TSharedPtr<SWidget> ConstructItemLabelWidget(
		UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::IUiProvider& StorageUi,
		UE::Editor::DataStorage::RowHandle Row,
		UE::Editor::DataStorage::RowHandle ParentWidgetRow,
		const FItemLabelLook& Look)
	{
		using namespace UE::Editor::DataStorage;

		return StorageUi.ConstructWidget(
			StorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemLabelPurpose()),
			IUiProvider::EMatchApproach::LongestMatch,
			Row,
			FMetaDataView(),
			[&Storage, &Look, ParentWidgetRow](const FTypedElementWidgetConstructor&, RowHandle WidgetRow, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
			{
				Storage.ChangeColumns(WidgetRow)
					.AddData(FFontStyleColumn_Experimental{ .FontInfo = Look.Font },
						FTextOverflowPolicyColumn_Experimental{ .OverflowPolicy = Look.OverflowPolicy })
					.Commit();
				if (Look.OnGetColor.IsBound())
				{
					Storage.ChangeColumns(WidgetRow)
						.AddData(FOnGetWidgetColorAndOpacityColumn_Experimental{
							.OnGetWidgetColorAndOpacity = MakeShared<FOnGetWidgetColorAndOpacity>(Look.OnGetColor) })
						.Commit();
				}
				if (Storage.IsRowAvailable(ParentWidgetRow))
				{
					Storage.SetParentRow(Storage.FindHierarchyByName(TableViewerUtils::GetWidgetHierarchyName()), WidgetRow, ParentWidgetRow);
				}
			});
	}

	TSharedRef<SWidget> MakeFavoriteStarWidget(const FContentBrowserTileState& TileState, TAttribute<bool> IsFavorite, FSimpleDelegate OnToggleFavorite)
	{
		const TSharedRef<SImage> StarImage = SNew(SImage);
		const TSharedRef<SButton> StarButton = SNew(SButton)
			.ButtonStyle(&FAppStyle::Get().GetWidgetStyle<FButtonStyle>("NoBorder"))
			.ContentPadding(0.f)
			// The arrow cursor, also on a tile with the grab hand
			.Cursor(EMouseCursor::Default)
			// The table viewer keeps the keyboard focus, which gives the selection of its tiles the active color
			.IsFocusable(false)
			.Visibility_Lambda([IsFavorite, IsTileHovered = TileState.IsTileHovered]()
			{
				return (IsFavorite.Get() || (IsTileHovered && IsTileHovered())) ? EVisibility::Visible : EVisibility::Collapsed;
			})
			.ToolTipText_Lambda([IsFavorite]()
			{
				return IsFavorite.Get()
					? LOCTEXT("RemoveFavoriteToolTip", "Remove from Favorites")
					: LOCTEXT("AddFavoriteToolTip", "Add to Favorites");
			})
			.OnClicked_Lambda([OnToggleFavorite = MoveTemp(OnToggleFavorite)]()
			{
				OnToggleFavorite.ExecuteIfBound();
				return FReply::Handled();
			})
			[
				StarImage
			];

		const TWeakPtr<SButton> WeakStarButton = StarButton;
		StarImage->SetImage(TAttribute<const FSlateBrush*>::CreateLambda([IsFavorite, WeakStarButton]()
		{
			const TSharedPtr<SButton> PinnedStarButton = WeakStarButton.Pin();
			const bool bIsStarHovered = PinnedStarButton && PinnedStarButton->IsHovered();
			return FAppStyle::GetBrush((IsFavorite.Get() || bIsStarHovered) ? "Icons.Star" : "Icons.Star.Outline");
		}));
		// The star of a favorite on a selected tile has the selection color, with a hovered and a pressed shade, and the other stars are
		// white. The unshaded selection color is the inactive one while the list view which holds the tile does not have the keyboard
		// focus, as the border of the tile
		StarImage->SetColorAndOpacity(TAttribute<FSlateColor>::CreateLambda(
			[IsFavorite, WeakStarButton, IsTileSelected = TileState.IsTileSelected, IsTileListFocused = TileState.IsTileListFocused]()
		{
			const TSharedPtr<SButton> PinnedStarButton = WeakStarButton.Pin();
			const bool bIsStarPressed = PinnedStarButton && PinnedStarButton->IsPressed();
			const bool bIsStarHovered = PinnedStarButton && PinnedStarButton->IsHovered();
			if (IsFavorite.Get() && IsTileSelected && IsTileSelected())
			{
				if (bIsStarPressed)
				{
					return FStyleColors::PrimaryPress;
				}
				if (bIsStarHovered)
				{
					return FStyleColors::PrimaryHover;
				}
				return (IsTileListFocused && !IsTileListFocused()) ? FStyleColors::SelectInactive : FStyleColors::Select;
			}
			if (bIsStarPressed)
			{
				constexpr float PressedOpacity = 0.5f;
				return FSlateColor(FStyleColors::White.GetSpecifiedColor().CopyWithNewOpacity(PressedOpacity));
			}
			return FStyleColors::White;
		}));
		return StarButton;
	}

	TSharedRef<SWidget> ConstructItemFileIconWidget(
		UE::Editor::DataStorage::IUiProvider& StorageUi,
		UE::Editor::DataStorage::RowHandle Row)
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SWidget> FileIcon = StorageUi.ConstructWidget(
			StorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemFileIconPurpose()),
			IUiProvider::EMatchApproach::LongestMatch,
			Row,
			FMetaDataView());
		return FileIcon ? FileIcon.ToSharedRef() : UE::Editor::ContentBrowser::MakeFileIconWidget(FSlateColor::UseForeground());
	}

	TSharedRef<SWidget> ConstructItemIconWidget(
		UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::IUiProvider& StorageUi,
		UE::Editor::DataStorage::RowHandle Row,
		bool bIsNavigable,
		const FSlateColor& NavigableRowColor)
	{
		if (bIsNavigable)
		{
			return SNew(SImage)
				.Image(FAppStyle::GetBrush("Icons.FolderClosed"))
				.ColorAndOpacity(UE::Editor::DataStorage::FAttributeBinder(Row, &Storage).BindData(&FSlateColorColumn::Color, NavigableRowColor));
		}
		return ConstructItemFileIconWidget(StorageUi, Row);
	}

	int32 PaintDropLine(
		const FGeometry& Geometry,
		FSlateWindowElementList& OutDrawElements,
		int32 LayerId,
		const FWidgetStyle& WidgetStyle,
		bool bBelow)
	{
		constexpr float LineThickness = 2.f;
		const FVector2f Size = Geometry.GetLocalSize();
		const FTableRowStyle& RowStyle = FAppStyle::Get().GetWidgetStyle<FTableRowStyle>("TableView.Row");
		const FSlateBrush* LineBrush = FAppStyle::GetBrush("WhiteBrush");
		FSlateDrawElement::MakeBox(
			OutDrawElements,
			LayerId + 1,
			Geometry.ToPaintGeometry(FVector2f(Size.X, LineThickness), FSlateLayoutTransform(FVector2f(0.f, bBelow ? Size.Y - LineThickness : 0.f))),
			LineBrush,
			ESlateDrawEffect::None,
			RowStyle.DropIndicator_Above.GetTint(WidgetStyle) * WidgetStyle.GetColorAndOpacityTint());
		return LayerId + 1;
	}
}

void UContentBrowserItemWidgetFactory::RegisterWidgetPurposes(UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;

	DataStorageUi.RegisterWidgetPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Item", "Label",
		IUiProvider::EPurposeType::UniqueByNameAndColumn,
		LOCTEXT("ItemLabel_PurposeDescription", "The label of an item in the view of a content source")));
	DataStorageUi.RegisterWidgetPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Item", "Details",
		IUiProvider::EPurposeType::UniqueByNameAndColumn,
		LOCTEXT("ItemDetails_PurposeDescription", "The details panel of the selected item in the view of a content source")));
	DataStorageUi.RegisterWidgetPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Item", "FileIcon",
		IUiProvider::EPurposeType::UniqueByNameAndColumn,
		LOCTEXT("ItemFileIcon_PurposeDescription", "The file icon of an item which is not a folder in the view of a content source")));
}

void UContentBrowserItemWidgetFactory::RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage::Queries;

	// The rows which ReadLabel reads. A constructor with no conditions fails to register, because the purpose is UniqueByNameAndColumn
	DataStorageUi.RegisterWidgetFactory<FContentBrowserItemLabelWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemLabelPurpose()),
		TColumn<FTypedElementLabelColumn>() || TColumn<FAssetNameColumn>());
}

FContentBrowserItemLabelWidgetConstructor::FContentBrowserItemLabelWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

FString FContentBrowserItemLabelWidgetConstructor::ReadLabel(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
{
	if (const FTypedElementLabelColumn* LabelColumn = Storage.GetColumn<FTypedElementLabelColumn>(Row))
	{
		return LabelColumn->Label;
	}
	const FAssetNameColumn* AssetName = Storage.GetColumn<FAssetNameColumn>(Row);
	return AssetName ? TedsAssetDataHelper::RemoveSlashFromStart(AssetName->Name.ToString()) : FString();
}

TSharedPtr<SWidget> FContentBrowserItemLabelWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	// A label can change while its row stays, such as after a rename
	return UE::Editor::ContentBrowser::MakeItemLabelWidget(
		DataStorage,
		WidgetRow,
		TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return FText::FromString(ReadLabel(*DataStorage, TargetRow));
		}));
}

#undef LOCTEXT_NAMESPACE
