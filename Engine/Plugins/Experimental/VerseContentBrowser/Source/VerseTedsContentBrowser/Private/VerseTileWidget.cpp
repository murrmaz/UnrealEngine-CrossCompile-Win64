// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseTileWidget.h"

#include "VerseAssetUtils.h"
#include "VerseContentBrowserStyle.h"
#include "VerseContentSource.h"
#include "VerseExtraItems.h"
#include "VersePathKinds.h"
#include "VerseSyntax.h"

#include "Elements/Framework/TypedElementAttributeBinding.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Internationalization/Text.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Optional.h"
#include "Styling/AppStyle.h"
#include "Styling/ISlateStyle.h"
#include "Styling/SlateColor.h"
#include "Styling/SlateStyleRegistry.h"
#include "Styling/SlateIconFinder.h"
#include "AssetRegistry/AssetData.h"
#include "AssetThumbnail.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "TedsAssetDataColumns.h"
#include "TedsAssetDataHelper.h"
#include "TedsAssetDataWidgetColumns.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "TedsVersePathRegistry.h"
#include "Templates/Function.h"
#include "ThumbnailRendering/ThumbnailManager.h"
#include "UObject/SoftObjectPath.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/STextBlock.h"
#include "VerseVM/VVMVerseClass.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseTileWidget)

namespace VerseContentBrowser::Private
{
	/** The size used by FAssetThumbnailWidgetConstructor when the table viewer row has no size */
	constexpr float DefaultThumbnailSize = 64.f;

	/**
	 * Returns the edge length of the thumbnail, read the same way as FAssetThumbnailWidgetConstructor does:
	 * FSizeValueColumn on the table viewer row, plus the size offset the tile view passes in the metadata
	 */
	static TAttribute<FOptionalSize> MakeThumbnailSizeAttribute(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle SizeRow = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);

		float ThumbnailSizeOffset = 0.f;
		const FMetaDataEntryView ThumbnailSizeOffsetMetaData = Arguments.FindGeneric(TedsAssetDataHelper::MetaDataNames::GetThumbnailSizeOffsetMetaDataName());
		if (ThumbnailSizeOffsetMetaData.IsSet() && ThumbnailSizeOffsetMetaData.IsType<double>())
		{
			ThumbnailSizeOffset = static_cast<float>(*ThumbnailSizeOffsetMetaData.TryGetExact<double>());
		}
		return FAttributeBinder(SizeRow, DataStorage).BindData(
			&FSizeValueColumn_Experimental::SizeValue,
			[ThumbnailSizeOffset](float InSizeValue)
			{
				const float Size = FMath::IsNearlyZero(InSizeValue) ? DefaultThumbnailSize : InSizeValue;
				return FOptionalSize(Size + ThumbnailSizeOffset);
			});
	}

	static TOptional<bool> FindBoolMetaData(const UE::Editor::DataStorage::FMetaDataView& Arguments, FName Name)
	{
		const UE::Editor::DataStorage::FMetaDataEntryView MetaData = Arguments.FindGeneric(Name);
		if (MetaData.IsSet() && MetaData.IsType<bool>())
		{
			return *MetaData.TryGetExact<bool>();
		}
		return {};
	}

	/**
	 * Returns the thumbnail options, read the same way as FAssetThumbnailWidgetConstructor does: the options the tile
	 * view passes in the metadata, and the generic thumbnail size from FSizeValueColumn on the table viewer row
	 */
	static FAssetThumbnailConfig MakeThumbnailConfig(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments)
	{
		using namespace UE::Editor::DataStorage;
		using namespace TedsAssetDataHelper::MetaDataNames;

		FAssetThumbnailConfig ThumbnailConfig;
		ThumbnailConfig.bAllowFadeIn = FindBoolMetaData(Arguments, GetThumbnailFadeInMetaDataName()).Get(ThumbnailConfig.bAllowFadeIn);
		ThumbnailConfig.bAllowHintText = FindBoolMetaData(Arguments, GetThumbnailHintTextMetaDataName()).Get(ThumbnailConfig.bAllowHintText);
		ThumbnailConfig.bAllowRealTimeOnHovered = FindBoolMetaData(Arguments, GetThumbnailRealTimeOnHoveredMetaDataName()).Get(ThumbnailConfig.bAllowRealTimeOnHovered);
		ThumbnailConfig.AllowAssetStatusThumbnailOverlay = FindBoolMetaData(Arguments, GetThumbnailStatusMetaDataName()).Get(ThumbnailConfig.AllowAssetStatusThumbnailOverlay.Get());

		// The generic thumbnail of an asset with no rendered thumbnail grows with the tile
		FAttributeBinder TableViewerRowBinder(TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow), DataStorage);
		ThumbnailConfig.GenericThumbnailSize = TableViewerRowBinder.BindData(
			&FSizeValueColumn_Experimental::SizeValue,
			[](float InSizeValue)
			{
				return static_cast<int32>(FMath::IsNearlyZero(InSizeValue) ? DefaultThumbnailSize : InSizeValue);
			});
		return ThumbnailConfig;
	}

	/**
	 * Returns the class icon of a class row: the ClassIcon.<name> of its class or of its nearest Verse super, such as the ones of
	 * FVerseContentBrowserStyle, else the Verse class icon. Not up to UObject, whose icon would hide that the class is Verse
	 */
	static const FSlateBrush* FindRowIcon(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		for (const UClass* Class = FindRowClass(Storage, Row); Cast<UVerseClass>(Class); Class = Class->GetSuperClass())
		{
			if (const FSlateBrush* ClassIcon = FSlateIconFinder::FindIcon(FName(TEXT("ClassIcon.") + Class->GetName())).GetOptionalIcon())
			{
				return ClassIcon;
			}
		}
		const ISlateStyle* VerseStyle = FSlateStyleRegistry::FindSlateStyle(FVerseContentBrowserStyle::GetVerseContentBrowserStyleSetName());
		return VerseStyle ? VerseStyle->GetBrush(FVerseContentBrowserStyle::VerseClassThumbnail) : FAppStyle::GetNoBrush();
	}

	/** The size of the image which the thumbnail pool renders for a Verse asset */
	constexpr uint32 ThumbnailResolution = 256;

	/** Returns the widget of AssetThumbnail, the thumbnail of the Verse asset, or the icon of the row when it has no Verse asset */
	static TSharedRef<SWidget> MakeThumbnail(
		const TSharedPtr<FAssetThumbnail>& AssetThumbnail,
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::RowHandle TargetRow,
		UE::Editor::DataStorage::RowHandle WidgetRow,
		const TAttribute<FOptionalSize>& ThumbnailSize,
		const FAssetThumbnailConfig& TileThumbnailConfig)
	{
		using namespace UE::Editor::DataStorage;

		// The tile view border is an outline that follows the hover and the selection state
		FAttributeBinder WidgetRowBinder(WidgetRow, DataStorage);
		TAttribute<const FSlateBrush*> BorderImage = FAppStyle::GetBrush("AssetThumbnail.AssetBorder");
		const bool bHasBorderBrushColumn = DataStorage->HasColumns<FOnGetWidgetSlateBrushColumn_Experimental>(WidgetRow);
		if (bHasBorderBrushColumn)
		{
			BorderImage = WidgetRowBinder.BindEventAttribute(
				&FOnGetWidgetSlateBrushColumn_Experimental::OnGetWidgetSlateBrush,
				FAppStyle::GetNoBrush());
		}

		if (AssetThumbnail)
		{
			FAssetThumbnailConfig ThumbnailConfig = TileThumbnailConfig;
			ThumbnailConfig.bForceGenericThumbnail = false;
			ThumbnailConfig.AllowAssetSpecificThumbnailOverlay = true;
			ThumbnailConfig.ThumbnailLabel = EThumbnailLabel::ClassName;
			ThumbnailConfig.ShowAssetColor = true;
			ThumbnailConfig.ShowAssetBorder = true;
			if (bHasBorderBrushColumn)
			{
				ThumbnailConfig.AssetBorderImageOverride = BorderImage;
			}

			const TSharedRef<SWidget> ThumbnailWidget = AssetThumbnail->MakeThumbnailWidget(ThumbnailConfig);

			// The row already has the tooltip of the table viewer
			if (DataStorage->HasColumns<FTedsTableViewerHasTooltipTag>(WidgetRow))
			{
				ThumbnailWidget->SetToolTip(nullptr);
			}

			return SNew(SBox)
				.WidthOverride(ThumbnailSize)
				.HeightOverride(ThumbnailSize)
				[
					ThumbnailWidget
				];
		}

		const FSlateBrush* IconBrush = FindRowIcon(*DataStorage, TargetRow);

		// The icon fills the tile, so a vector brush is drawn at the tile size. The padding keeps it off the border
		const TAttribute<FMargin> IconPadding = TAttribute<FMargin>::CreateLambda(
			[ThumbnailSize]()
			{
				constexpr float IconPaddingFraction = 0.18f;
				const FOptionalSize Size = ThumbnailSize.Get();
				return FMargin((Size.IsSet() ? Size.Get() : DefaultThumbnailSize) * IconPaddingFraction);
			});

		return SNew(SBox)
			.WidthOverride(ThumbnailSize)
			.HeightOverride(ThumbnailSize)
			[
				SNew(SBorder)
				.Padding(0.f)
				.BorderImage(FAppStyle::GetBrush("ContentBrowser.AssetTileItem.ThumbnailAreaBackground"))
				[
					SNew(SBorder)
					.Padding(IconPadding)
					.BorderImage(BorderImage)
					.HAlign(HAlign_Fill)
					.VAlign(VAlign_Fill)
					[
						SNew(SImage)
						.Image(IconBrush)
					]
				]
			];
	}

	DECLARE_DELEGATE_RetVal_OneParam(TSharedRef<SWidget>, FOnMakeThumbnail, const FAssetData& /*VerseAssetData*/);

	/**
	 * Builds its thumbnail again when the Verse asset of the row changes. A tile built before the asset registry scan
	 * shows the icon until its row gets a Verse asset
	 */
	class SVerseAssetThumbnail : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SVerseAssetThumbnail) {}
			SLATE_ATTRIBUTE(FAssetData, VerseAssetData)
			SLATE_EVENT(FOnMakeThumbnail, OnMakeThumbnail)
		SLATE_END_ARGS()

		void Construct(const FArguments& Arguments)
		{
			VerseAssetData = Arguments._VerseAssetData;
			OnMakeThumbnail = Arguments._OnMakeThumbnail;
			ShownAssetData = VerseAssetData.Get();
			ChildSlot
			[
				OnMakeThumbnail.Execute(ShownAssetData)
			];
		}

		// SWidget
		virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override
		{
			SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);

			// Only a new asset path or class needs a new thumbnail. FAssetThumbnailPool keeps one image for each asset path
			// and size, and refreshes it when the thumbnail changes or the asset loads
			FAssetData CurrentAssetData = VerseAssetData.Get();
			if (CurrentAssetData.GetSoftObjectPath() != ShownAssetData.GetSoftObjectPath()
				|| CurrentAssetData.AssetClassPath != ShownAssetData.AssetClassPath)
			{
				ShownAssetData = MoveTemp(CurrentAssetData);
				ChildSlot
				[
					OnMakeThumbnail.Execute(ShownAssetData)
				];
			}
		}
		// ~SWidget

	private:
		TAttribute<FAssetData> VerseAssetData;
		FOnMakeThumbnail OnMakeThumbnail;
		// The asset data of the current thumbnail
		FAssetData ShownAssetData;
	};
} // namespace VerseContentBrowser::Private

template <>
struct TWidgetTypeTraits<VerseContentBrowser::Private::SVerseAssetThumbnail>
{
	static constexpr bool SupportsInvalidation() { return true; }
};

UE::Editor::DataStorage::IUiProvider::FPurposeID UVerseTileWidgetFactory::GetCellPurpose()
{
	return UE::Editor::DataStorage::IUiProvider::FPurposeInfo("VerseContentBrowser", "Cell", NAME_None).GeneratePurposeID();
}

void UVerseTileWidgetFactory::RegisterWidgetPurposes(UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;

	DataStorageUi.RegisterWidgetPurpose(IUiProvider::FPurposeInfo("VerseContentBrowser", "Cell", NAME_None,
		IUiProvider::EPurposeType::UniqueByNameAndColumn,
		NSLOCTEXT("VerseContentBrowser", "Cell_PurposeDescription", "The cells of the List and the Column views of the Verse content source"),
		IUiProvider::FPurposeInfo("General", "Cell", NAME_None).GeneratePurposeID()));
}

void UVerseTileWidgetFactory::RegisterWidgetConstructors(
	UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	// The extra items are rows of the Verse content source only, so their widgets change no other view
	const FConditions AssetConditions = VerseContentBrowser::MakeAssetConditions() || TColumn<FVerseExtraAssetColumn>();
	const FConditions FolderConditions = VerseContentBrowser::MakeFolderConditions() || TColumn<FVerseVirtualModuleTag>();

	DataStorageUi.RegisterWidgetFactory<FVerseItemLabelWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemLabelPurpose()),
		FolderConditions || AssetConditions);
	DataStorageUi.RegisterWidgetFactory<FVerseItemTypeWidgetConstructor>(
		DataStorageUi.FindPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "ItemType", NAME_None).GeneratePurposeID()),
		FolderConditions || AssetConditions);
	DataStorageUi.RegisterWidgetFactory<FVerseItemFileIconWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemFileIconPurpose()),
		AssetConditions);

	// The cells match the column types of the view, because the table viewer picks one constructor for each column
	const RowHandle CellPurposeRow = DataStorageUi.FindPurpose(GetCellPurpose());
	DataStorageUi.RegisterWidgetFactory<FVerseNameCellWidgetConstructor>(CellPurposeRow, TColumn<FVerseNameColumnDummyTag>());
	DataStorageUi.RegisterWidgetFactory<FVerseTypeCellWidgetConstructor>(CellPurposeRow, TColumn<FVerseTypeColumnDummyTag>());
	DataStorageUi.RegisterWidgetFactory<FVersePathCellWidgetConstructor>(CellPurposeRow, TColumn<FVersePathColumnDummyTag>());

	DataStorageUi.RegisterWidgetFactory<FVerseAssetThumbnailWidgetConstructor>(
		DataStorageUi.FindPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Thumbnail", NAME_None).GeneratePurposeID()),
		AssetConditions);

	DataStorageUi.RegisterWidgetFactory<FVerseFolderThumbnailWidgetConstructor>(
		DataStorageUi.FindPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Thumbnail", NAME_None).GeneratePurposeID()),
		FolderConditions);
}

FVerseItemLabelWidgetConstructor::FVerseItemLabelWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseItemLabelWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	return UE::Editor::ContentBrowser::MakeItemLabelWidget(
		DataStorage,
		WidgetRow,
		TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return FText::FromString(VerseContentBrowser::GetVersePathNameString(*DataStorage, TargetRow));
		}));
}

FVerseItemTypeWidgetConstructor::FVerseItemTypeWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseItemTypeWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	// The tile viewer hides the type line of a folder with this column, as SAssetTileItem does. A Verse folder is a definition with a
	// type, such as a module, so its tile shows the type. The tile reads the column back, and lays out the folder as an asset
	if (FWidgetVisibilityColumn_Experimental* VisibilityColumn = DataStorage->GetColumn<FWidgetVisibilityColumn_Experimental>(WidgetRow))
	{
		VisibilityColumn->Visibility = EVisibility::Visible;
	}
	// A recompile can change the parent class and keep the row, so the type is an attribute
	return UE::Editor::ContentBrowser::MakeItemTextWidget(
		DataStorage,
		WidgetRow,
		TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return VerseContentBrowser::GetVersePathTypeText(*DataStorage, TargetRow);
		}));
}

FVerseItemFileIconWidgetConstructor::FVerseItemFileIconWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseItemFileIconWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	// The asset registry scan can find the asset of the row while the icon shows, which changes its color
	return UE::Editor::ContentBrowser::MakeFileIconWidget(TAttribute<FSlateColor>::CreateLambda([DataStorage, TargetRow]()
	{
		return VerseContentBrowser::FindVerseAssetColor(*DataStorage, TargetRow);
	}));
}

namespace VerseContentBrowser::Private
{
	static FString ReadNameText(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		return GetVersePathNameString(Storage, Row);
	}

	static FString ReadTypeText(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		return GetVersePathTypeText(Storage, Row).ToString();
	}

	static FString ReadPathText(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		return GetItemVersePath(Storage, Row);
	}

	/** Sorts the rows by their text in one Verse column, with the domains and the modules first by their name */
	class FVerseColumnSorter final : public UE::Editor::ContentBrowser::FNavigableRowsFirstSorter
	{
	public:
		FVerseColumnSorter(const UScriptStruct& ColumnType, FVerseCellWidgetConstructor::FReadCellText InReadCellText)
			: FNavigableRowsFirstSorter(ColumnType.GetFName(), ColumnType.GetDisplayNameText())
			, ReadCellText(MoveTemp(InReadCellText))
		{
		}

	protected:
		virtual void OnCacheScratch(
			const UE::Editor::DataStorage::ICoreProvider& Storage,
			UE::Editor::DataStorage::RowHandle Row,
			FContentBrowserSortScratch& OutScratch) const override
		{
			OutScratch.bIsNavigable = IsVerseFolder(Storage, Row);
			OutScratch.Text = OutScratch.bIsNavigable ? ReadNameText(Storage, Row) : ReadCellText(Storage, Row);
		}

	private:
		FVerseCellWidgetConstructor::FReadCellText ReadCellText;
	};

	/** Gives the search the text of a row in one Verse column */
	class FVerseColumnSearcher final : public UE::Editor::DataStorage::FColumnSearcherInterface
	{
	public:
		explicit FVerseColumnSearcher(FVerseCellWidgetConstructor::FReadCellText InReadCellText)
			: ReadCellText(MoveTemp(InReadCellText))
		{
		}

		virtual void GetSearchableString(
			FString& SearchableString,
			const UE::Editor::DataStorage::ICoreProvider& Storage,
			UE::Editor::DataStorage::RowHandle Row) const override
		{
			SearchableString = ReadCellText(Storage, Row);
		}

	private:
		FVerseCellWidgetConstructor::FReadCellText ReadCellText;
	};
} // namespace VerseContentBrowser::Private

FVerseCellWidgetConstructor::FVerseCellWidgetConstructor()
	: FVerseCellWidgetConstructor(StaticStruct(), FVerseNameColumnDummyTag::StaticStruct(), &VerseContentBrowser::Private::ReadNameText)
{
}

FVerseCellWidgetConstructor::FVerseCellWidgetConstructor(const UScriptStruct* InTypeInfo, const UScriptStruct* InColumnType, FReadCellText InReadCellText)
	: FSimpleWidgetConstructor(InTypeInfo)
	, ColumnType(InColumnType)
	, ReadCellText(MoveTemp(InReadCellText))
{
}

TAttribute<FText> FVerseCellWidgetConstructor::MakeCellText(UE::Editor::DataStorage::ICoreProvider* DataStorage, UE::Editor::DataStorage::RowHandle TargetRow) const
{
	// The text can change while its row stays, such as the type of a class after a recompile
	return TAttribute<FText>::CreateLambda([ReadCellText = ReadCellText, DataStorage, TargetRow]()
	{
		return FText::FromString(ReadCellText(*DataStorage, TargetRow));
	});
}

TSharedPtr<SWidget> FVerseCellWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	return UE::Editor::ContentBrowser::MakeTextCellWidget(MakeCellText(DataStorage, TargetRow));
}

const UE::Editor::DataStorage::Queries::FConditions* FVerseCellWidgetConstructor::GetQueryConditions(const UE::Editor::DataStorage::ICoreProvider* Storage) const
{
	return nullptr;
}

TArray<TSharedPtr<const UE::Editor::DataStorage::FColumnSorterInterface>> FVerseCellWidgetConstructor::ConstructColumnSorters(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	return { MakeShared<VerseContentBrowser::Private::FVerseColumnSorter>(*ColumnType, ReadCellText) };
}

TArray<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>> FVerseCellWidgetConstructor::ConstructColumnSearchers(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	return { MakeShared<VerseContentBrowser::Private::FVerseColumnSearcher>(ReadCellText) };
}

FVerseNameCellWidgetConstructor::FVerseNameCellWidgetConstructor()
	: FVerseCellWidgetConstructor(StaticStruct(), FVerseNameColumnDummyTag::StaticStruct(), &VerseContentBrowser::Private::ReadNameText)
{
}

TSharedPtr<SWidget> FVerseNameCellWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	return UE::Editor::ContentBrowser::MakeNameCellWidget(
		DataStorage,
		DataStorageUi,
		TargetRow,
		WidgetRow,
		// A compile can turn a Verse path row into a folder or out of one while its row stays
		TAttribute<bool>::CreateLambda([DataStorage, TargetRow]()
		{
			return VerseContentBrowser::IsVerseFolder(*DataStorage, TargetRow);
		}),
		MakeCellText(DataStorage, TargetRow));
}

FVerseTypeCellWidgetConstructor::FVerseTypeCellWidgetConstructor()
	: FVerseCellWidgetConstructor(StaticStruct(), FVerseTypeColumnDummyTag::StaticStruct(), &VerseContentBrowser::Private::ReadTypeText)
{
}

FVersePathCellWidgetConstructor::FVersePathCellWidgetConstructor()
	: FVerseCellWidgetConstructor(StaticStruct(), FVersePathColumnDummyTag::StaticStruct(), &VerseContentBrowser::Private::ReadPathText)
{
}

FVerseAssetThumbnailWidgetConstructor::FVerseAssetThumbnailWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseAssetThumbnailWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;
	using namespace VerseContentBrowser::Private;

	const TAttribute<FOptionalSize> ThumbnailSize = MakeThumbnailSizeAttribute(DataStorage, WidgetRow, Arguments);
	const FAssetThumbnailConfig TileThumbnailConfig = MakeThumbnailConfig(DataStorage, WidgetRow, Arguments);

	// The thumbnail shows an icon while the pool has no rendered image of its asset, such as for a row with no Verse asset or a level
	// saved with no thumbnail, so a tiny tile shows its name
	const TSharedRef<TSharedPtr<FAssetThumbnail>> ShownThumbnail = MakeShared<TSharedPtr<FAssetThumbnail>>();
	DataStorage->ChangeColumns(WidgetRow).AddData(FItemGenericThumbnailColumn{ .IsGeneric = [ShownThumbnail]()
	{
		const TSharedPtr<FAssetThumbnailPool> Pool = UThumbnailManager::Get().GetSharedThumbnailPool();
		// The name goes when the rendered image starts to fade in over the icon. IsRendered stays true when a new render fails after an
		// earlier success, so that rare tile shows its icon with no name. A tile with a fading image and a tile with a failed new render
		// both hide the name, as the old Content Browser does for each tiny asset
		return !ShownThumbnail->IsValid() || !Pool || !Pool->IsRendered(*ShownThumbnail);
	} }).Commit();

	return SNew(SVerseAssetThumbnail)
		.VerseAssetData_Lambda([DataStorage, TargetRow]()
		{
			return VerseContentBrowser::FindVerseAssetData(*DataStorage, TargetRow);
		})
		.OnMakeThumbnail_Lambda([DataStorage, TargetRow, WidgetRow, ThumbnailSize, TileThumbnailConfig, ShownThumbnail](const FAssetData& VerseAssetData)
		{
			*ShownThumbnail = VerseAssetData.IsValid()
				? MakeShared<FAssetThumbnail>(VerseAssetData, ThumbnailResolution, ThumbnailResolution, UThumbnailManager::Get().GetSharedThumbnailPool())
				: TSharedPtr<FAssetThumbnail>();
			return MakeThumbnail(*ShownThumbnail, DataStorage, TargetRow, WidgetRow, ThumbnailSize, TileThumbnailConfig);
		});
}

FVerseFolderThumbnailWidgetConstructor::FVerseFolderThumbnailWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseFolderThumbnailWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;
	using namespace VerseContentBrowser::Private;

	// The default folder thumbnail reads the padding from the table viewer row, not from the thumbnail row
	const RowHandle TableViewerRow = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);
	FAttributeBinder TableViewerRowBinder(TableViewerRow, DataStorage);
	const TAttribute<FMargin> Padding = TableViewerRowBinder.BindData(&FWidgetPaddingColumn_Experimental::Padding, FMargin(0.f));

	// The same icon and shadow as the default thumbnail of a normal folder, with the folder color of the Verse content source
	const FSlateBrush* FolderImage = FAppStyle::GetBrush(FName(TEXT("ContentBrowser.ListViewFolderIcon")));
	const FSlateBrush* ShadowFolderImage = FAppStyle::GetBrush(FName(TEXT("ContentBrowser.FolderItem.DropShadow")));
	const FContentSourceViewParamsColumn* ViewParamsColumn = DataStorage->GetColumn<FContentSourceViewParamsColumn>(TableViewerRow);
	const FSlateColor FolderColor = ViewParamsColumn ? ViewParamsColumn->NavigableRowColor : FSlateColor::UseForeground();
	const TAttribute<FOptionalSize> ThumbnailSize = MakeThumbnailSizeAttribute(DataStorage, WidgetRow, Arguments);

	return SNew(SBox)
		.Padding(Padding)
		[
			SNew(SBox)
			.WidthOverride(ThumbnailSize)
			.HeightOverride(ThumbnailSize)
			[
				SNew(SBorder)
				.BorderImage(ShadowFolderImage)
				.Padding(FMargin(0.f, 0.f, 2.0f, 2.0f))
				[
					SNew(SImage)
					.Image(FolderImage)
					.ColorAndOpacity(FolderColor)
				]
			]
		];
}
