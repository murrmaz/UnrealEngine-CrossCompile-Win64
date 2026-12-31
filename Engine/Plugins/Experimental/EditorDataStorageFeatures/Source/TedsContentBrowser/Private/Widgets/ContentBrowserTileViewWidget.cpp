// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentBrowserTileViewWidget.h"

#include "AssetThumbnail.h"
#include "AssetDefinition.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Elements/Framework/TypedElementAttributeBinding.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "ITedsTableViewer.h"
#include "Rendering/SlateRenderer.h"
#include "TedsAssetDataColumns.h"
#include "TedsAssetDataHelper.h"
#include "TedsAssetDataWidgetColumns.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "Columns/SlateDelegateColumns.h"
#include "ContentBrowserItemWidgetFactory.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentBrowserNewItem.h"
#include "NavigableContentViewPanels.h"
#include "SNavigableContentView.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "Elements/Columns/TypedElementFolderColumns.h"
#include "Elements/Columns/TypedElementHiearchyColumns.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateBrush.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSpacer.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/SBoxPanel.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ContentBrowserTileViewWidget)

#define LOCTEXT_NAMESPACE "ContentBrowserTileViewWidget"

namespace Purpose
{
	static const FLazyName WidgetPurposeNamespace(TEXT("ContentBrowser"));
	static const FLazyName WidgetPurposeName(TEXT("TileLabel"));

	FName GetPurposeNamespace()
	{
		return WidgetPurposeNamespace;
	}

	FName GetPurposeName()
	{
		return WidgetPurposeName;
	}
}

void UContentBrowserTileViewWidgetFactory::RegisterWidgetPurposes(UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage::Queries;
	DataStorageUi.RegisterWidgetPurpose(
		IUiProvider::FPurposeInfo(Purpose::GetPurposeNamespace(), Purpose::GetPurposeName(), NAME_None,
		IUiProvider::EPurposeType::UniqueByName,
		LOCTEXT("ContentBrowserTileViewWidget_PurposeDescription", "Widget that display a Tile in the Content Browser")));

	DataStorageUi.RegisterWidgetPurpose(
		IUiProvider::FPurposeInfo("ContentBrowser", "ItemType", NAME_None,
		IUiProvider::EPurposeType::UniqueByNameAndColumn,
		LOCTEXT("ContentBrowserItemTypeWidget_PurposeDescription", "Widget that displays the item type in a Content Browser tile.")));
}

void UContentBrowserTileViewWidgetFactory::RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage::Queries;
	// No row conditions, because a tile view uses this one widget for each of its rows, and the rows of a content source with
	// a hierarchy have neither FAssetTag nor FFolderTag. The widget picks the asset or the folder layout from the row
	DataStorageUi.RegisterWidgetFactory<FContentBrowserTileViewWidgetConstructor>(
		DataStorageUi.FindPurpose(IUiProvider::FPurposeInfo(Purpose::GetPurposeNamespace(), Purpose::GetPurposeName(), NAME_None).GeneratePurposeID()));
}

FContentBrowserTileViewWidgetConstructor::FContentBrowserTileViewWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FContentBrowserTileViewWidgetConstructor::CreateWidget(UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow, UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;

	if (!DataStorage->IsRowAvailable(TargetRow))
	{
		return SNullWidget::NullWidget;
	}

	TAttribute<bool> IsNavigable = !DataStorage->HasColumns<FAssetTag>(TargetRow);
	const RowHandle ParentWidgetRowHandle = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);
	const FContentSourceViewParamsColumn* ViewParamsColumn = DataStorage->GetColumn<FContentSourceViewParamsColumn>(ParentWidgetRowHandle);
	if (ViewParamsColumn && !ViewParamsColumn->NavigableConditions.IsEmpty())
	{
		// With a hierarchy, the navigable rows are the folders and the other rows are the assets. A content source can turn a row into
		// a folder or out of one while its tile shows, so SNavigableStateContent tests the columns of the row on each frame, as the Name
		// cell does
		IsNavigable = TAttribute<bool>::CreateLambda([DataStorage, TargetRow, NavigableConditions = ViewParamsColumn->NavigableConditions]()
		{
			return DataStorage->MatchesColumns(TargetRow, NavigableConditions);
		});
	}

	constexpr float BorderPadding = 1.f;
	const TSharedRef<SBox> TileItem = SNew(SBox)
		.Padding(FMargin(BorderPadding, BorderPadding, 0.f, 1.f));
	TileItem->SetContent(
		SNew(TedsContentBrowser::Private::SNavigableStateContent)
		.IsNavigable(MoveTemp(IsNavigable))
		.OnMakeContent_Lambda([DataStorage, DataStorageUi, TargetRow, WidgetRow, WeakTileItem = TWeakPtr<SWidget>(TileItem)](bool bIsNavigable)
		{
			// The old content removes its widget rows when it is destroyed, as ConstructWidget puts each widget in an STedsWidget, which
			// removes its row
			return MakeTileContent(DataStorage, DataStorageUi, TargetRow, WidgetRow, /*bIsAsset=*/ !bIsNavigable, WeakTileItem);
		}));
	return TileItem;
}

TSharedRef<SWidget> FContentBrowserTileViewWidgetConstructor::MakeTileContent(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	bool bIsAsset,
	const TWeakPtr<SWidget>& TileItem)
{
	using namespace UE::Editor::DataStorage;

	FAttributeBinder WidgetRowBinder(WidgetRow, DataStorage);

	const RowHandle ParentWidgetRowHandle = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);
	
	FAttributeBinder ParentWidgetRowBinder(ParentWidgetRowHandle, DataStorage);

	constexpr float ShadowLeftTopPadding = 3.f;
	constexpr float ShadowRightBotPadding = 4.f;
	constexpr float ThumbnailBorderPadding = 0.f;
	constexpr float NameAreaBoxLeftRightBotPadding = 4.f;
	constexpr float NameAreaBoxTopPadding = 6.f;
	constexpr float ClassNameMaxHeight = 14.f;
	constexpr float FavoriteStarPadding = 4.f;
	const FName ItemShadowBorderName = FName(TEXT("ContentBrowser.AssetTileItem.DropShadow"));
	const FContentSourceViewParamsColumn* ViewParamsColumn = DataStorage->GetColumn<FContentSourceViewParamsColumn>(ParentWidgetRowHandle);

	// The label of the row, from the label purpose, so a content source shows its own names. The name area wraps the name
	// over its lines, and the overlay of a tiny folder shows it on one line. The color reads the tile by a weak pointer, because
	// the tile holds the label
	using TedsContentBrowser::Private::FItemLabelLook;
	const TSharedPtr<SWidget> NameAreaLabel = TedsContentBrowser::Private::ConstructItemLabelWidget(
		*DataStorage,
		*DataStorageUi,
		TargetRow,
		WidgetRow,
		FItemLabelLook{
			.Font = GetThumbnailFont(),
			.OverflowPolicy = ETextOverflowPolicy::MultilineEllipsis,
			.OnGetColor = FOnGetWidgetColorAndOpacity::CreateLambda(
				[DataStorage, TargetRow, WidgetRow, ParentWidgetRowHandle, bIsAsset, WeakTileItem = TileItem]()
				{
					return GetNameAreaTextColor(FTedsTileViewCommonArguments{
						.DataStorage = DataStorage,
						.TargetRow = TargetRow,
						.WidgetRow = WidgetRow,
						.ParentWidgetRowHandle = ParentWidgetRowHandle,
						.bIsAsset = bIsAsset,
						.TileItem = WeakTileItem });
				}) });

	// Create the thumbnail widget through teds
	FTedsTileViewCommonArguments TedsTileViewCommonArguments
	{
		.DataStorage = DataStorage,
		.DataStorageUi = DataStorageUi,
		.TargetRow = TargetRow,
		.WidgetRow = WidgetRow,
		.ParentWidgetRowHandle = ParentWidgetRowHandle,
		.bIsAsset = bIsAsset,
		.ThumbnailWidget = SNullWidget::NullWidget,
		.TileItem = TileItem
	};
	RowHandle OutThumbnailWidgetRowHandle = InvalidRowHandle;
	TSharedPtr<SWidget> ThumbnailWidget = CreateThumbnailWidget(TedsTileViewCommonArguments, OutThumbnailWidgetRowHandle);
	if (!ThumbnailWidget.IsValid())
	{
		ThumbnailWidget = SNullWidget::NullWidget;
	}

	// A tiny folder shows its name on its icon, and so does a tiny asset whose thumbnail has no rendered image
	const FItemGenericThumbnailColumn* GenericThumbnailColumn = OutThumbnailWidgetRowHandle != InvalidRowHandle
		? DataStorage->GetColumn<FItemGenericThumbnailColumn>(OutThumbnailWidgetRowHandle)
		: nullptr;
	TFunction<bool()> IsThumbnailGeneric = GenericThumbnailColumn ? GenericThumbnailColumn->IsGeneric : TFunction<bool()>();
	const TSharedPtr<SWidget> TinyFolderLabel = bIsAsset && !IsThumbnailGeneric
		? TSharedPtr<SWidget>()
		: TedsContentBrowser::Private::ConstructItemLabelWidget(
			*DataStorage,
			*DataStorageUi,
			TargetRow,
			WidgetRow,
			FItemLabelLook{
				.Font = FAppStyle::GetFontStyle("NormalFont"),
				.OnGetColor = FOnGetWidgetColorAndOpacity::CreateLambda([]()
				{
					return FSlateColor(FStyleColors::White);
				}) });

	// Create the item type widget through teds
	RowHandle OutItemTypeWidgetRowHandle = InvalidRowHandle;
	TSharedPtr<SWidget> ItemTypeWidget = CreateItemTypeWidget(TedsTileViewCommonArguments, OutItemTypeWidgetRowHandle);
	if (!ItemTypeWidget.IsValid())
	{
		ItemTypeWidget = SNullWidget::NullWidget;
	}

	// The tile collapses the type line of a folder with the visibility column of its widget row, as SAssetTileItem hides it. A
	// content source which shows the type of its folders sets the column back to visible in its type constructor
	const FWidgetVisibilityColumn_Experimental* ItemTypeVisibilityColumn = OutItemTypeWidgetRowHandle != InvalidRowHandle
		? DataStorage->GetColumn<FWidgetVisibilityColumn_Experimental>(OutItemTypeWidgetRowHandle)
		: nullptr;
	const bool bShowsTypeLine = ItemTypeVisibilityColumn && ItemTypeVisibilityColumn->Visibility.IsVisible();
	const bool bHasAssetLayout = bIsAsset || bShowsTypeLine;
	TedsTileViewCommonArguments.bShowsTypeLine = bShowsTypeLine;

	// The view of a content source with folders keeps the favorites by their path, so a flat view has no star
	const FNavigableContentViewColumn* ViewColumn = DataStorage->GetColumn<FNavigableContentViewColumn>(ParentWidgetRowHandle);
	const TSharedPtr<SNavigableContentView> View = ViewColumn ? ViewColumn->View.Pin() : nullptr;
	TSharedPtr<SWidget> FavoriteStar;
	// Folders only, as items go in palettes
	if (View && View->GetHierarchy().IsSet() && View->CanBeFavorites({ TargetRow }))
	{
		const TWeakPtr<SNavigableContentView> WeakView = View;
		FavoriteStar = TedsContentBrowser::Private::MakeFavoriteStarWidget(
			FContentBrowserTileState{
				.IsTileHovered = [TedsTileViewCommonArguments]()
				{
					return IsTileHovered(TedsTileViewCommonArguments);
				},
				.IsTileSelected = [TedsTileViewCommonArguments]()
				{
					return IsTileSelected(TedsTileViewCommonArguments);
				},
				.IsTileListFocused = [TedsTileViewCommonArguments]()
				{
					return IsTileListFocused(TedsTileViewCommonArguments);
				} },
			TAttribute<bool>::CreateLambda([WeakView, TargetRow]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return PinnedView && PinnedView->IsFavorite(TargetRow);
			}),
			FSimpleDelegate::CreateLambda([WeakView, TargetRow]()
			{
				if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
				{
					PinnedView->ToggleFavorite(TargetRow);
				}
			}));
	}

	TedsTileViewCommonArguments.ThumbnailWidget = ThumbnailWidget;

	return SNew(SBorder)
		.Padding(FMargin(ShadowLeftTopPadding, ShadowLeftTopPadding, ShadowRightBotPadding, ShadowRightBotPadding))
		.BorderImage_Lambda([ItemShadowBorderName, TedsTileViewCommonArguments] ()
		{
			if (TedsTileViewCommonArguments.bIsAsset || TedsTileViewCommonArguments.bShowsTypeLine)
			{
				return FAppStyle::GetBrush(ItemShadowBorderName);
			}
			return GetFolderBackgroundShadowImage(TedsTileViewCommonArguments);
		})
		[
			SNew(SBorder)
			.Padding(ThumbnailBorderPadding)
			.BorderImage_Lambda([TedsTileViewCommonArguments] ()
				{
					if (TedsTileViewCommonArguments.bIsAsset)
					{
						return GetNameAreaBackgroundImage(TedsTileViewCommonArguments);
					}
					return GetFolderBackgroundImage(TedsTileViewCommonArguments);
				})
			[
				SNew(SVerticalBox)

				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(SOverlay)

					//Thumbnail
					+ SOverlay::Slot()
					.Padding(bIsAsset ? 0.f : FMargin(2.f, 2.f, 2.f, 2.f))
					[
						SNew(SBorder)
						.Padding(0.f)
						.BorderImage_Lambda([TedsTileViewCommonArguments] (){ return GetFolderSlotBorder(TedsTileViewCommonArguments); })
						[
							ThumbnailWidget.ToSharedRef()
						]
					]

					// Overlay name for tiny folders
					+ SOverlay::Slot()
					.HAlign(HAlign_Center)
					.VAlign(VAlign_Center)
					.Padding(10.f, 0.f)
					[
						SNew(SBorder)
						.Padding(4.f, 2.f)
						.BorderImage(FAppStyle::GetBrush("ContentBrowser.AssetTileItem.TinyFolderTextBorder"))
						.Visibility(ParentWidgetRowBinder.BindData(&FThumbnailSizeColumn_Experimental::ThumbnailSize,
							[DataStorage, ParentWidgetRowHandle, TargetRow, bIsAsset, IsThumbnailGeneric] (EThumbnailSize InThumbnailSize)
						{
							// The size first, as IsThumbnailGeneric looks up the asset of the row. A tiny tile with a rendered image shows no
							// name, but shows its inline rename
							const bool bShowsName = InThumbnailSize == EThumbnailSize::Tiny && (!bIsAsset || (IsThumbnailGeneric && IsThumbnailGeneric())
								|| TedsContentBrowser::Private::FindInlineRename(*DataStorage, ParentWidgetRowHandle, TargetRow));
							return bShowsName ? EVisibility::Visible : EVisibility::Collapsed;
						}))
						[
							TedsContentBrowser::Private::MakeInlineRenameLabel(DataStorage, ParentWidgetRowHandle, TargetRow,
								TinyFolderLabel ? TinyFolderLabel.ToSharedRef() : SNullWidget::NullWidget,
								ParentWidgetRowBinder.BindData(&FThumbnailSizeColumn_Experimental::ThumbnailSize, [](EThumbnailSize InThumbnailSize)
								{
									return InThumbnailSize == EThumbnailSize::Tiny;
								}))
						]
					]

					// The favorite star is at the top right, because the folder icon fills the left of a folder tile
					+ SOverlay::Slot()
					.HAlign(HAlign_Right)
					.VAlign(VAlign_Top)
					.Padding(FavoriteStarPadding)
					[
						FavoriteStar ? FavoriteStar.ToSharedRef() : SNullWidget::NullWidget
					]
				]

				+ SVerticalBox::Slot()
				.FillHeight(1.f)
				[
					SNew(SBox)
					.Padding(FMargin(NameAreaBoxLeftRightBotPadding, NameAreaBoxTopPadding, NameAreaBoxLeftRightBotPadding, NameAreaBoxLeftRightBotPadding))
					.Visibility(ParentWidgetRowBinder.BindData(&FThumbnailSizeColumn_Experimental::ThumbnailSize, [] (EThumbnailSize InThumbnailSize)
					{
						return InThumbnailSize == EThumbnailSize::Tiny ? EVisibility::Collapsed : EVisibility::Visible;
					}))
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot()
						[
							SNew(SBox)
							.VAlign(VAlign_Top)
							.HeightOverride(GetNameAreaHeight(/*bIsContentSourceView=*/ ViewParamsColumn != nullptr))
							[
								// TODO: an inline editable label again with the rename logic, synced between the AssetData and TEDS
								// (OnBeginTextEdit, OnTextCommitted, OnVerifyTextChanged, IsSelected)
								SNew(SBox)
								.HAlign(bHasAssetLayout ? HAlign_Fill : HAlign_Center)
								[
									TedsContentBrowser::Private::MakeInlineRenameLabel(DataStorage, ParentWidgetRowHandle, TargetRow,
										NameAreaLabel ? NameAreaLabel.ToSharedRef() : SNullWidget::NullWidget,
										ParentWidgetRowBinder.BindData(&FThumbnailSizeColumn_Experimental::ThumbnailSize, [](EThumbnailSize InThumbnailSize)
										{
											return InThumbnailSize != EThumbnailSize::Tiny;
										}))
								]
							]
						]

						+ SVerticalBox::Slot()
						.AutoHeight()
						[
							SNew(SBox)
							.HeightOverride(ClassNameMaxHeight)
							.VAlign(VAlign_Bottom)
							[
								ItemTypeWidget.ToSharedRef()
							]
						]
					]
				]
			]
		];
}

bool FContentBrowserTileViewWidgetConstructor::IsTileHovered(const FTedsTileViewCommonArguments& InTedsTileViewCommonArguments)
{
	const TSharedPtr<SWidget> TileItem = InTedsTileViewCommonArguments.TileItem.Pin();
	return TileItem && TileItem->IsHovered();
}

bool FContentBrowserTileViewWidgetConstructor::IsTileSelected(const FTedsTileViewCommonArguments& InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return false;
	}
	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);
	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);
	return IsSelected.IsBound() && IsSelected.Execute();
}

TConstArrayView<const UScriptStruct*> FContentBrowserTileViewWidgetConstructor::GetAdditionalColumnsList() const
{
	static UE::Editor::DataStorage::TTypedElementColumnTypeList<FSizeValueColumn_Experimental, FThumbnailSizeColumn_Experimental> Columns;
	return Columns;
}

const FSlateBrush* FContentBrowserTileViewWidgetConstructor::GetFolderBackgroundShadowImage(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FStyleDefaults::GetNoBrush();
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver*/;

	if (bIsSelected || bIsHoveredOrDraggedOver)
	{
		static const FName DropShadowName("ContentBrowser.AssetTileItem.DropShadow");
		return FAppStyle::Get().GetBrush(DropShadowName);
	}

	return FStyleDefaults::GetNoBrush();
}

const FSlateBrush* FContentBrowserTileViewWidgetConstructor::GetFolderSlotBorder(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FStyleDefaults::GetNoBrush();
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver*/;

	if (bIsSelected || bIsHoveredOrDraggedOver)
	{
		static const FLazyName SelectedOrHovered("ContentBrowser.AssetTileItem.FolderAreaBackground"); // Panel
		return FAppStyle::Get().GetBrush(SelectedOrHovered);
	}

	return FStyleDefaults::GetNoBrush();
}

const FSlateBrush* FContentBrowserTileViewWidgetConstructor::GetNameAreaBackgroundImage(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FStyleDefaults::GetNoBrush();
	}

	if (const FThumbnailSizeColumn_Experimental* ThumbnailSizeColumn = InTedsTileViewCommonArguments.DataStorage->GetColumn<FThumbnailSizeColumn_Experimental>(InTedsTileViewCommonArguments.ParentWidgetRowHandle))
	{
		if (ThumbnailSizeColumn->ThumbnailSize == EThumbnailSize::Tiny)
		{
			return FStyleDefaults::GetNoBrush();
		}
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const static FLazyName SelectedHover = "ContentBrowser.AssetTileItem.AssetContentSelectedHoverBackground";
	const static FLazyName Selected = "ContentBrowser.AssetTileItem.AssetContentSelectedBackground";
	const static FLazyName Hovered = "ContentBrowser.AssetTileItem.AssetContentHoverBackground";
	const static FLazyName Normal = "ContentBrowser.AssetTileItem.AssetContent";

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	// TODO: ThumbnailWidget is the TedsWidget and not the actual Thumbnail widget, need to check the hovered state of the actual thumbnail widget, needed for the ThumbnailEditMode to keep it hovered
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver || (InThumbnailWidget.IsValid() && InThumbnailWidget->IsHovered())*/;
	if (bIsSelected && !IsTileListFocused(InTedsTileViewCommonArguments))
	{
		// The inactive selection color of the "TableView.Row" style, with the shape of AssetContentSelectedBackground
		static const FSlateRoundedBoxBrush SelectedInactive(FStyleColors::SelectInactive, FVector4(4.f, 4.f, 4.f, 4.f));
		return &SelectedInactive;
	}
	else if (bIsSelected && bIsHoveredOrDraggedOver)
	{
		return FAppStyle::Get().GetBrush(SelectedHover);
	}
	else if (bIsSelected)
	{
		return FAppStyle::Get().GetBrush(Selected);
	}
	else if (bIsHoveredOrDraggedOver && InTedsTileViewCommonArguments.bIsAsset)
	{
		return FAppStyle::Get().GetBrush(Hovered);
	}
	else if (InTedsTileViewCommonArguments.bIsAsset)
	{
		return FAppStyle::Get().GetBrush(Normal);
	}
	return FStyleDefaults::GetNoBrush();
}

FSlateFontInfo FContentBrowserTileViewWidgetConstructor::GetThumbnailFont()
{
	const static FLazyName RegularFont("ContentBrowser.AssetTileViewNameFont");
    return FAppStyle::GetFontStyle(RegularFont);
}

FSlateColor FContentBrowserTileViewWidgetConstructor::GetNameAreaTextColor(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FSlateColor::UseForeground();
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	// TODO: ThumbnailWidget is the TedsWidget and not the actual Thumbnail widget, need to check the hovered state of the actual thumbnail widget, needed for the ThumbnailEditMode to keep it hovered
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver || (InThumbnailWidget.IsValid() && InThumbnailWidget->IsHovered())*/;
	if (bIsSelected || bIsHoveredOrDraggedOver)
	{
		return FStyleColors::White;
	}

	return FSlateColor::UseForeground();
}

const FSlateBrush* FContentBrowserTileViewWidgetConstructor::GetAssetThumbnailBorderOverride(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FAppStyle::GetNoBrush();
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	// TODO: ThumbnailWidget is the TedsWidget and not the actual Thumbnail widget, need to check the hovered state of the actual thumbnail widget, needed for the ThumbnailEditMode to keep it hovered
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver || (InThumbnailWidget.IsValid() && InThumbnailWidget->IsHovered())*/;
	if (bIsSelected && !IsTileListFocused(InTedsTileViewCommonArguments))
	{
		// The inactive selection color of the "TableView.Row" style, with the shape of AssetBorderSelectedBackground
		static const FSlateRoundedBoxBrush SelectedInactive(FStyleColors::Transparent, FVector4(4.f, 4.f, 4.f, 4.f), FStyleColors::SelectInactive, 2.f);
		return &SelectedInactive;
	}
	else if (bIsSelected && bIsHoveredOrDraggedOver)
	{
		static const FLazyName SelectedHover("ContentBrowser.AssetTileItem.AssetBorderSelectedHoverBackground");
		return FAppStyle::Get().GetBrush(SelectedHover);
	}
	else if (bIsSelected)
	{
		static const FLazyName Selected("ContentBrowser.AssetTileItem.AssetBorderSelectedBackground");
		return FAppStyle::Get().GetBrush(Selected);
	}
	else if (bIsHoveredOrDraggedOver && InTedsTileViewCommonArguments.bIsAsset)
	{
		static const FLazyName Hovered("ContentBrowser.AssetTileItem.AssetBorderHoverBackground");
		return FAppStyle::Get().GetBrush(Hovered);
	}
	else if (InTedsTileViewCommonArguments.bIsAsset)
	{
		static const FLazyName Normal("AssetThumbnail.AssetBorder");
		return FAppStyle::Get().GetBrush(Normal);
	}

	return FStyleDefaults::GetNoBrush();
}

float FContentBrowserTileViewWidgetConstructor::GetNameAreaHeight(bool bIsContentSourceView)
{
	if (!bIsContentSourceView)
	{
		constexpr float MaxHeightNameArea = 42.f;
		return MaxHeightNameArea;
	}
	// Two lines of the name font, measured as SAssetTileItem::InitializeAssetNameHeights does. The multiline ellipsis of the name
	// ends the second line
	constexpr int32 MaxNameLineCount = 2;
	const TSharedRef<FSlateFontMeasure> FontMeasure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
	return static_cast<float>(MaxNameLineCount * FontMeasure->GetMaxCharacterHeight(GetThumbnailFont()));
}

EVisibility FContentBrowserTileViewWidgetConstructor::GetAssetClassLabelVisibility(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	return InTedsTileViewCommonArguments.bIsAsset ? EVisibility::Visible : EVisibility::Collapsed;
}

FSlateColor FContentBrowserTileViewWidgetConstructor::GetAssetClassLabelTextColor(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FStyleColors::Hover2;
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	// TODO: ThumbnailWidget is the TedsWidget and not the actual Thumbnail widget, need to check the hovered state of the actual thumbnail widget, needed for the ThumbnailEditMode to keep it hovered
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver || (InThumbnailWidget.IsValid() && InThumbnailWidget->IsHovered())*/;
	if (bIsSelected || bIsHoveredOrDraggedOver)
	{
		return FStyleColors::White;
	}

	return FStyleColors::Hover2;
}

const FSlateBrush* FContentBrowserTileViewWidgetConstructor::GetFolderBackgroundImage(FTedsTileViewCommonArguments InTedsTileViewCommonArguments)
{
	if (!InTedsTileViewCommonArguments.DataStorage)
	{
		return FStyleDefaults::GetNoBrush();
	}

	UE::Editor::DataStorage::FAttributeBinder WidgetRowBinder(InTedsTileViewCommonArguments.WidgetRow, InTedsTileViewCommonArguments.DataStorage);

	FIsSelected IsSelected = WidgetRowBinder.BindEvent(&FExternalWidgetSelectionColumn::IsSelected);

	const bool bIsSelected = IsSelected.IsBound() ? IsSelected.Execute() : false;
	const bool bIsHoveredOrDraggedOver = IsTileHovered(InTedsTileViewCommonArguments) /*|| bDraggedOver*/;

	if (bIsSelected && !IsTileListFocused(InTedsTileViewCommonArguments))
	{
		// The inactive selection color of the "TableView.Row" style, with the shape of FolderAreaSelectedBackground
		static const FSlateRoundedBoxBrush SelectedInactive(FStyleColors::SelectInactive, 4.f);
		return &SelectedInactive;
	}
	else if (bIsSelected && bIsHoveredOrDraggedOver)
	{
		static const FName SelectedHoverBackground("ContentBrowser.AssetTileItem.FolderAreaSelectedHoverBackground");
		return FAppStyle::Get().GetBrush(SelectedHoverBackground);
	}
	else if (bIsSelected)
	{
		static const FName SelectedBackground("ContentBrowser.AssetTileItem.FolderAreaSelectedBackground");
		return FAppStyle::Get().GetBrush(SelectedBackground);
	}
	else if (bIsHoveredOrDraggedOver)
	{
		static const FName HoveredBackground("ContentBrowser.AssetTileItem.FolderAreaHoveredBackground");
		return FAppStyle::Get().GetBrush(HoveredBackground);
	}
	else if (InTedsTileViewCommonArguments.bShowsTypeLine)
	{
		// The color of the view behind the tiles, so only the shadow outlines the folder, unlike the lighter background of an asset
		static const FName FolderBackground("ContentBrowser.AssetTileItem.FolderAreaBackground");
		return FAppStyle::Get().GetBrush(FolderBackground);
	}

	return FStyleDefaults::GetNoBrush();
}

bool FContentBrowserTileViewWidgetConstructor::IsTileListFocused(const FTedsTileViewCommonArguments& InTedsTileViewCommonArguments)
{
	const FTedsTableViewerReferenceColumn* TableViewerReferenceColumn = InTedsTileViewCommonArguments.DataStorage
		? InTedsTileViewCommonArguments.DataStorage->GetColumn<FTedsTableViewerReferenceColumn>(InTedsTileViewCommonArguments.ParentWidgetRowHandle)
		: nullptr;
	const TSharedPtr<UE::Editor::DataStorage::ITableViewer> TableViewer = TableViewerReferenceColumn ? TableViewerReferenceColumn->TableViewerWeak.Pin() : nullptr;
	const TSharedPtr<SWidget> TileItem = InTedsTileViewCommonArguments.TileItem.Pin();
	const TSharedPtr<SWidget> FocusedWidget = FSlateApplication::Get().GetKeyboardFocusedWidget();
	if (!TableViewer || !TileItem || !FocusedWidget)
	{
		return false;
	}
	// STableRow reads the keyboard focus of its list view, which the table viewer holds and which holds the tiles. A widget with the
	// focus inside a tile, such as a text box, is below the tile, not above it
	const TSharedRef<SWidget> TableViewerWidget = TableViewer->AsWidget();
	for (TSharedPtr<SWidget> Parent = TileItem->GetParentWidget(); Parent && Parent != TableViewerWidget; Parent = Parent->GetParentWidget())
	{
		if (Parent == FocusedWidget)
		{
			return true;
		}
	}
	return false;
}

TSharedPtr<SWidget> FContentBrowserTileViewWidgetConstructor::CreateThumbnailWidget(FTedsTileViewCommonArguments InTedsTileViewCommonArguments, UE::Editor::DataStorage::RowHandle& OutThumbnailWidgetRowHandle)
{
	using namespace UE::Editor::DataStorage;

	IUiProvider::FWidgetConstructorPtr OutThumbnailWidgetConstructorPtr;

	auto AssignThumbnailWidgetToColumn = [&OutThumbnailWidgetConstructorPtr] (IUiProvider::FWidgetConstructorPtr WidgetConstructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
	{
		OutThumbnailWidgetConstructorPtr = WidgetConstructor;
		return false;
	};
	
	UE::Editor::DataStorage::FMetaData ThumbnailMeta;
	ThumbnailMeta.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailStatusMetaDataName(), true);
	ThumbnailMeta.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailFadeInMetaDataName(), true);
	ThumbnailMeta.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailHintTextMetaDataName(), false);
	// TODO: use our own OnMouseEnter/Leave for setting the realtime flag, also check CB Setting
	ThumbnailMeta.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailRealTimeOnHoveredMetaDataName(), false);

	// Folder has more padding since this widget has to emulate the border that AssetThumbnails has
	if (!InTedsTileViewCommonArguments.bIsAsset)
	{
		ThumbnailMeta.AddOrSetMutableData(TedsAssetDataHelper::MetaDataNames::GetThumbnailSizeOffsetMetaDataName(), -4.f);
	}
	const FGenericMetaDataView ThumbnailMetaView = FGenericMetaDataView(ThumbnailMeta);

	// List all columns on the row so the thumbnail widget can be override based on longest match on the current row
	TArray<TWeakObjectPtr<const UScriptStruct>> ThumbnailColumns;
	InTedsTileViewCommonArguments.DataStorage->ListColumns(InTedsTileViewCommonArguments.TargetRow, [&ThumbnailColumns](const UScriptStruct& ColumnType)
		{
			ThumbnailColumns.Emplace(&ColumnType);
			return true;
		});
	const IUiProvider::FPurposeID ThumbnailPurposeID = IUiProvider::FPurposeInfo("ContentBrowser", "Thumbnail", NAME_None).GeneratePurposeID();
	const RowHandle ThumbnailPurposeRowHandle = InTedsTileViewCommonArguments.DataStorageUi->FindPurpose(ThumbnailPurposeID);
	
	InTedsTileViewCommonArguments.DataStorageUi->CreateWidgetConstructors(ThumbnailPurposeRowHandle, IUiProvider::EMatchApproach::LongestMatch,
		ThumbnailColumns, ThumbnailMetaView, AssignThumbnailWidgetToColumn);

	TSharedPtr<SWidget> ThumbnailWidget = SNullWidget::NullWidget;
	if (OutThumbnailWidgetConstructorPtr)
	{
		OutThumbnailWidgetRowHandle = InTedsTileViewCommonArguments.DataStorage->AddRow(InTedsTileViewCommonArguments.DataStorage->FindTable(TedsAssetDataHelper::TableView::GetWidgetTableName()));
		if (OutThumbnailWidgetRowHandle != InvalidRowHandle)
		{
			// Referenced Data Row
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutThumbnailWidgetRowHandle, FTypedElementRowReferenceColumn{ .Row = InTedsTileViewCommonArguments.TargetRow });

			// Parent widget row
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutThumbnailWidgetRowHandle, FTableRowParentColumn{ .Parent = InTedsTileViewCommonArguments.ParentWidgetRowHandle });

			// Parent the thumbnail to WidgetRow so the tile size can be found
			const FHierarchyHandle WidgetHierarchy = InTedsTileViewCommonArguments.DataStorage->FindHierarchyByName(TableViewerUtils::GetWidgetHierarchyName());
			if (InTedsTileViewCommonArguments.DataStorage->IsValidHierarchyHandle(WidgetHierarchy))
			{
				InTedsTileViewCommonArguments.DataStorage->SetParentRow(WidgetHierarchy, OutThumbnailWidgetRowHandle, InTedsTileViewCommonArguments.WidgetRow);
			}

			// Padding
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutThumbnailWidgetRowHandle, FWidgetPaddingColumn_Experimental{ .Padding = InTedsTileViewCommonArguments.bIsAsset ? FMargin(0.f) : FMargin(5.f) });

			// TODO: this need to be updated when the widget is Selected/Hovered/Dragged or keep it the same if the ThumbnailWidget is kept hovered
			// Used to override the Thumbnail border image
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutThumbnailWidgetRowHandle, FOnGetWidgetSlateBrushColumn_Experimental
			{
				.OnGetWidgetSlateBrush = MakeShared<FOnGetWidgetSlateBrush>(FOnGetWidgetSlateBrush::CreateLambda([InTedsTileViewCommonArguments] () { return GetAssetThumbnailBorderOverride(InTedsTileViewCommonArguments); }))
			});

			// Used to decide on the actual Thumbnail size
			if (FSizeValueColumn_Experimental* TileItemSizeColumn = InTedsTileViewCommonArguments.DataStorage->GetColumn<FSizeValueColumn_Experimental>(InTedsTileViewCommonArguments.WidgetRow))
			{
				InTedsTileViewCommonArguments.DataStorage->AddColumn(OutThumbnailWidgetRowHandle, FSizeValueColumn_Experimental{ .SizeValue = TileItemSizeColumn->SizeValue });
			}

			UE::Editor::DataStorage::TableViewerUtils::ForwardRowTooltipTag(*InTedsTileViewCommonArguments.DataStorage,
				InTedsTileViewCommonArguments.WidgetRow, OutThumbnailWidgetRowHandle);

			ThumbnailWidget = InTedsTileViewCommonArguments.DataStorageUi->ConstructWidget(OutThumbnailWidgetRowHandle, *OutThumbnailWidgetConstructorPtr, ThumbnailMetaView);
		}
	}

	return ThumbnailWidget;
}

TSharedPtr<SWidget> FContentBrowserTileViewWidgetConstructor::CreateItemTypeWidget(FTedsTileViewCommonArguments InTedsTileViewCommonArguments, UE::Editor::DataStorage::RowHandle& OutItemTypeWidgetRowHandle)
{
	using namespace UE::Editor::DataStorage;

	IUiProvider::FWidgetConstructorPtr OutItemTypeWidgetConstructorPtr;

	auto AssignItemTypeWidgetToColumn = [&OutItemTypeWidgetConstructorPtr] (IUiProvider::FWidgetConstructorPtr WidgetConstructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
	{
		OutItemTypeWidgetConstructorPtr = MoveTemp(WidgetConstructor);;
		return false;
	};

	TArray<TWeakObjectPtr<const UScriptStruct>> ItemTypeColumns;
	InTedsTileViewCommonArguments.DataStorage->ListColumns(InTedsTileViewCommonArguments.TargetRow, [&ItemTypeColumns](const UScriptStruct& ColumnType)
		{
			ItemTypeColumns.Emplace(&ColumnType);
			return true;
		});

	const IUiProvider::FPurposeID ItemTypePurposeID = IUiProvider::FPurposeInfo("ContentBrowser", "ItemType", NAME_None).GeneratePurposeID();
	const RowHandle ItemTypePurposeRowHandle = InTedsTileViewCommonArguments.DataStorageUi->FindPurpose(ItemTypePurposeID);
	InTedsTileViewCommonArguments.DataStorageUi->CreateWidgetConstructors(ItemTypePurposeRowHandle, IUiProvider::EMatchApproach::LongestMatch, ItemTypeColumns, FMetaDataView(), AssignItemTypeWidgetToColumn);

	TSharedPtr<SWidget> ItemTypeWidget = SNullWidget::NullWidget;
	if (OutItemTypeWidgetConstructorPtr)
	{
		OutItemTypeWidgetRowHandle = InTedsTileViewCommonArguments.DataStorage->AddRow(InTedsTileViewCommonArguments.DataStorage->FindTable(TedsAssetDataHelper::TableView::GetWidgetTableName()));
		if (OutItemTypeWidgetRowHandle != InvalidRowHandle)
		{
			// Referenced Data Row
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutItemTypeWidgetRowHandle, FTypedElementRowReferenceColumn{ .Row = InTedsTileViewCommonArguments.TargetRow });

			// Adding the FontStyle to use
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutItemTypeWidgetRowHandle, FFontStyleColumn_Experimental{ .FontInfo = FAppStyle::GetFontStyle("ContentBrowser.AssetTileViewClassNameFont") });

			// Adding the visibility to use
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutItemTypeWidgetRowHandle, FWidgetVisibilityColumn_Experimental{ .Visibility = GetAssetClassLabelVisibility(InTedsTileViewCommonArguments) });

			// Adding the OverflowPolicy to use
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutItemTypeWidgetRowHandle, FTextOverflowPolicyColumn_Experimental{ .OverflowPolicy = ETextOverflowPolicy::Ellipsis });

			// TODO: this need to be updated when the widget is Selected/Hovered/Dragged or keep it the same if the ThumbnailWidget is kept hovered
			// Adding the ColorAndOpacity to use
			InTedsTileViewCommonArguments.DataStorage->AddColumn(OutItemTypeWidgetRowHandle, FOnGetWidgetColorAndOpacityColumn_Experimental
				{
					.OnGetWidgetColorAndOpacity = MakeShared<FOnGetWidgetColorAndOpacity>(FOnGetWidgetColorAndOpacity::CreateLambda([InTedsTileViewCommonArguments] { return GetAssetClassLabelTextColor(InTedsTileViewCommonArguments); }))
				});

			UE::Editor::DataStorage::TableViewerUtils::ForwardRowTooltipTag(*InTedsTileViewCommonArguments.DataStorage,
				InTedsTileViewCommonArguments.WidgetRow, OutItemTypeWidgetRowHandle);

			ItemTypeWidget = InTedsTileViewCommonArguments.DataStorageUi->ConstructWidget(OutItemTypeWidgetRowHandle, *OutItemTypeWidgetConstructorPtr, FMetaDataView());
		}
	}
	return ItemTypeWidget;
}

#undef LOCTEXT_NAMESPACE
