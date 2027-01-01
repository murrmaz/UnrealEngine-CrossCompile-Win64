// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseTooltipWidget.h"

#include "VerseAssetUtils.h"
#include "VerseContentBrowserStyle.h"
#include "VerseExtraItems.h"
#include "VersePathKinds.h"
#include "VerseSyntax.h"

#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"
#include "AssetRegistry/AssetData.h"
#include "AutoReimport/AssetSourceFilenameCache.h"
#include "ContentBrowserAssetDataCore.h"
#include "ContentBrowserDataSource.h"
#include "ContentBrowserItemData.h"
#include "EditorFramework/AssetImportData.h"
#include "Experimental/ContentBrowserExtensionUtils.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Misc/Attribute.h"
#include "Misc/Optional.h"
#include "Styling/AppStyle.h"
#include "Styling/StyleColors.h"
#include "TedsVersePathAccess.h"
#include "TedsVersePathRegistry.h"
#include "Styling/SlateIconFinder.h"
#include "Styling/SlateStyleRegistry.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SRowToolTip.h"
#include "Widgets/Text/STextBlock.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseTooltipWidget)

#define LOCTEXT_NAMESPACE "VerseTooltipWidget"

namespace VerseContentBrowser::Private
{
	// The wrap width of the values of the asset tooltip of the Content Browser (FAssetThumbnail::GetDefaultToolTip). WrapTextAt
	// wraps a long path from the first frame, while AutoWrapText wraps it one frame late
	constexpr float TooltipWrapWidth = 700.f;

	static FSlateFontInfo GetEntryFont()
	{
		return FAppStyle::GetFontStyle("ContentBrowser.Tooltip.EntryFont");
	}

	/** Adds a "Key: Value" line, the same as in the default asset tooltip. The line is hidden while the value is empty */
	static void AddInfoLine(const TSharedRef<SVerticalBox>& InfoBox, const FText& Key, const TAttribute<FText>& Value)
	{
		InfoBox->AddSlot()
			.Padding(0.f, 0.f, 0.f, 6.f)
			.AutoHeight()
			[
				SNew(SHorizontalBox)
				.Visibility_Lambda([Value]()
				{
					return Value.Get().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
				})

				+ SHorizontalBox::Slot()
				.AutoWidth()
				.Padding(0.f, 0.f, 4.f, 0.f)
				[
					SNew(STextBlock)
					.Font(GetEntryFont())
					.Text(FText::Format(LOCTEXT("VerseTooltipKeyFormat", "{0}:"), Key))
				]

				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				[
					SNew(STextBlock)
					.Font(GetEntryFont())
					.ColorAndOpacity(FStyleColors::White)
					.Text(Value)
					.WrapTextAt(TooltipWrapWidth)
					.AutoWrapText(true)
					.WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
				]
			];
	}

	/**
	 * Returns the key of a line of engine data, with "Engine" before a key which a Verse reader could take for Verse data, such as
	 * "Engine Path" for the package path of the asset
	 */
	static FText MakeEngineInfoKey(const FText& Key)
	{
		static const TMap<FString, FText> EngineKeys = {
			{ TEXT("Path"), LOCTEXT("EnginePath", "Engine Path") },
			{ TEXT("Asset"), LOCTEXT("EngineAsset", "Engine Asset") },
			{ TEXT("Type"), LOCTEXT("EngineType", "Engine Type") },
			{ TEXT("Class"), LOCTEXT("EngineClass", "Engine Class") } };
		// The source text, so the table also matches in a localized editor
		const FText* EngineKey = EngineKeys.Find(Key.BuildSourceString());
		return EngineKey ? *EngineKey : Key;
	}

	/** A line below the name of the tooltip: a text after its icon. The line is hidden while the text is empty */
	struct FSubtitleLine
	{
		TAttribute<FText> Text;
		TAttribute<const FSlateBrush*> Icon;
		TAttribute<FSlateColor> IconColor;
	};

	static TSharedRef<SWidget> MakeHeader(const FString& Name, TConstArrayView<FSubtitleLine> SubtitleLines)
	{
		const TSharedRef<SVerticalBox> Header = SNew(SVerticalBox);

		Header->AddSlot()
			.AutoHeight()
			[
				SNew(STextBlock)
				.Font(GetEntryFont())
				.ColorAndOpacity(FStyleColors::White)
				.Text(FText::FromString(Name))
				.WrapTextAt(TooltipWrapWidth)
				.WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
			];

		// The lines of the name and the type of the asset tooltip of the Content Browser (FAssetThumbnail::GetDefaultToolTip), 6 apart
		for (const FSubtitleLine& Line : SubtitleLines)
		{
			Header->AddSlot()
				.AutoHeight()
				.Padding(0.f, 6.f, 0.f, 0.f)
				[
					SNew(SHorizontalBox)
					.Visibility_Lambda([Text = Line.Text]()
					{
						return Text.Get().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
					})
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(0.f, 0.f, 4.f, 0.f)
					[
						SNew(SImage)
						.Image(Line.Icon)
						.ColorAndOpacity(Line.IconColor)
						.DesiredSizeOverride(FVector2D(16.f, 16.f))
					]
					+ SHorizontalBox::Slot()
					.FillWidth(1.f)
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Font(GetEntryFont())
						.ColorAndOpacity(FStyleColors::Foreground)
						.Text(Line.Text)
					]
				];
		}

		return Header;
	}

	/**
	 * Adds a property for each asset registry tag of the asset which is not hidden, as FAssetSystemContentBrowserInfoProvider::CacheDisplayTags.
	 * The details show the disk size, and hide the other tags until the user shows them
	 */
	static void AddAssetTagProperties(TArray<UE::Editor::ContentBrowser::FItemDetailsProperty>& Properties, const FAssetData& AssetData)
	{
		FContentBrowserItemDataAttributeValues Attributes;
		ContentBrowserAssetData::GetAssetDataAttributes(AssetData, /*InIncludeMetaData=*/ true, Attributes);
		for (const TPair<FName, FContentBrowserItemDataAttributeValue>& Attribute : Attributes)
		{
			const FContentBrowserItemDataAttributeMetaData& MetaData = Attribute.Value.GetMetaData();
			if (MetaData.AttributeType == UObject::FAssetRegistryTag::TT_Hidden)
			{
				continue;
			}
			FText DisplayValue;
			if (Attribute.Value.GetValueType() == EContentBrowserItemDataAttributeValueType::Text)
			{
				DisplayValue = Attribute.Value.GetValueText();
			}
			else
			{
				PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
				DisplayValue = UE::Editor::ContentBrowser::ExtensionUtils::FormatAssetTagValueForDisplay(
					MetaData.AttributeType,
					MetaData.DisplayFlags,
					Attribute.Value.GetValue<FString>(),
					AssetData,
					Attribute.Key);
				PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS
				if (!MetaData.Suffix.IsEmpty())
				{
					DisplayValue = FText::Format(LOCTEXT("TagSuffixFormat", "{0} {1}"), DisplayValue, MetaData.Suffix);
				}
			}
			// The lines built here have ids which start with "Verse.", so no tag of an asset has the id of one of them
			Properties.Add({
				.Id = Attribute.Key,
				.Label = MakeEngineInfoKey(MetaData.DisplayName),
				.Value = DisplayValue,
				.bShownByDefault = Attribute.Key == ContentBrowserItemAttributes::ItemDiskSize });
		}
	}

	/** Adds a property for each source file of the asset, as FAssetSystemContentBrowserInfoProvider::PopulateAssetInfo */
	static void AddSourceFileProperties(TArray<UE::Editor::ContentBrowser::FItemDetailsProperty>& Properties, const FAssetData& AssetData)
	{
		const TOptional<FAssetImportInfo> ImportInfo = FAssetSourceFilenameCache::ExtractAssetImportInfo(AssetData);
		if (!ImportInfo.IsSet())
		{
			return;
		}
		for (int32 Index = 0; Index < ImportInfo->SourceFiles.Num(); ++Index)
		{
			const FAssetImportInfo::FSourceFile& File = ImportInfo->SourceFiles[Index];
			Properties.Add({
				.Id = FName(TEXT("SourceFile"), Index),
				.Label = File.DisplayLabelName.IsEmpty()
					? LOCTEXT("SourceFile", "Source File")
					: FText::Format(LOCTEXT("SourceFileWithLabelFormat", "Source File ({0})"), FText::FromString(File.DisplayLabelName)),
				.Value = FText::FromString(File.RelativeFilename),
				.bShownByDefault = false });
		}
	}

	static TSharedRef<SWidget> MakeSeparator()
	{
		// The color of the tooltip outline, as in the default Content Browser tooltips
		return SNew(SSeparator)
			.Orientation(Orient_Horizontal)
			.Thickness(1.f)
			.ColorAndOpacity(FAppStyle::GetBrush("AssetThumbnail.Tooltip.Border")->OutlineSettings.Color)
			.SeparatorImage(FAppStyle::Get().GetBrush("WhiteBrush"));
	}

	static TSharedPtr<SWidget> MakeTooltip(const TSharedRef<SWidget>& Header, const TSharedRef<SVerticalBox>& InfoBox, bool bIsFolder)
	{
		// The padding of the folder tooltip of the Content Browser (SAssetViewItemToolTip), else the padding of SDocumentationToolTip
		// around the asset tooltip of the Content Browser
		return SNew(SBox)
			.Padding(bIsFolder ? FMargin(12.f, 8.f, 12.f, 2.f) : FMargin(10.5f))
			.MinDesiredWidth(180.f)
			[
				SNew(SVerticalBox)

				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 0.f, 0.f, 6.f)
				[
					Header
				]

				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 0.f, 0.f, 6.f)
				[
					MakeSeparator()
				]

				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					InfoBox
				]
			];
	}
} // namespace VerseContentBrowser::Private

TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> VerseContentBrowser::MakeVerseInfoProperties(
	UE::Editor::DataStorage::ICoreProvider* Storage,
	UE::Editor::DataStorage::RowHandle VersePathRow)
{
	using namespace UE::Editor::DataStorage;

	// An asset with no Verse definition and a virtual module have no Verse data
	if (Storage->HasColumns<FVerseExtraItemColumn>(VersePathRow))
	{
		return {};
	}

	// The values are attributes, because the details panel keeps its lines while its row stays selected, and the row can change:
	// a recompile changes the type of a field, and the access editor changes its specifiers
	TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> Properties;
	const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(*Storage, VersePathRow).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
	if (Kind == UE::Editor::DataStorage::EVersePathKind::Class || Kind == UE::Editor::DataStorage::EVersePathKind::Interface || Kind == UE::Editor::DataStorage::EVersePathKind::Field)
	{
		// The value object of a field, which gives its type, can come after the tooltip opens
		Properties.Add({
			.Id = Kind == UE::Editor::DataStorage::EVersePathKind::Field ? FName(TEXT("Verse.VerseType")) : FName(TEXT("Verse.BaseType")),
			.Label = Kind == UE::Editor::DataStorage::EVersePathKind::Field ? LOCTEXT("VerseType", "Verse Type") : LOCTEXT("BaseType", "Base Type"),
			.Value = TAttribute<FText>::CreateLambda([Storage, VersePathRow]()
			{
				const TValueOrError<FName, UE::UnifiedError::FError> TypeName = GetVersePathName(*Storage, FindVerseTypeRow(*Storage, VersePathRow));
				return TypeName.HasValue() ? FText::FromName(TypeName.GetValue()) : FText::GetEmpty();
			}) });
	}
	Properties.Add({
		.Id = TEXT("Verse.Specifiers"),
		.Label = LOCTEXT("Specifiers", "Specifiers"),
		.Value = TAttribute<FText>::CreateLambda([Storage, VersePathRow]()
		{
			return FText::FromString(MakeVerseSpecifiersText(*Storage, VersePathRow));
		}) });
	return Properties;
}

TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> VerseContentBrowser::MakeEngineInfoProperties(const FAssetData& AssetData)
{
	using namespace VerseContentBrowser::Private;

	// The lines of the asset tooltip of the Content Browser (FAssetSystemContentBrowserInfoProvider::PopulateAssetInfo): the
	// package path, the asset registry tags which are not hidden, and the source files
	TArray<UE::Editor::ContentBrowser::FItemDetailsProperty> Properties;
	Properties.Add({
		.Id = TEXT("Verse.EngineAsset"),
		.Label = MakeEngineInfoKey(LOCTEXT("Asset", "Asset")),
		.Value = FText::FromName(AssetData.AssetName),
		.bShownByDefault = false });
	Properties.Add({
		.Id = TEXT("Verse.EnginePath"),
		.Label = MakeEngineInfoKey(LOCTEXT("PackagePath", "Path")),
		.Value = FText::FromName(AssetData.PackagePath) });
	AddAssetTagProperties(Properties, AssetData);
	AddSourceFileProperties(Properties, AssetData);
	return Properties;
}

void UVerseTooltipWidgetFactory::RegisterWidgetConstructors(
	UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	DataStorageUi.RegisterWidgetFactory<FVerseTooltipWidgetConstructor>(
		DataStorageUi.FindPurpose(SRowToolTip::RowToolTipPurposeID),
		VerseContentBrowser::MakeFolderConditions() || VerseContentBrowser::MakeAssetConditions() || TColumn<FVerseExtraItemColumn>());
}

FVerseTooltipWidgetConstructor::FVerseTooltipWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseTooltipWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;
	using namespace VerseContentBrowser::Private;

	const FString Name = VerseContentBrowser::GetVersePathNameString(*DataStorage, TargetRow);
	if (Name.IsEmpty())
	{
		return nullptr;
	}

	// The Verse kind of the row, after the folder icon in the folder color of the Verse content source for a folder, else after
	// the Verse icon. An extra asset has no Verse kind, so it shows only its asset type below
	const bool bIsFolder = VerseContentBrowser::IsVerseFolder(*DataStorage, TargetRow);
	TArray<FSubtitleLine> SubtitleLines;
	if (!DataStorage->HasColumns<FVerseExtraAssetColumn>(TargetRow))
	{
		FText Subtitle;
		if (DataStorage->HasColumns<FVerseVirtualModuleTag>(TargetRow))
		{
			// A virtual module has no Verse kind and no access level, so it shows the type text of a module
			Subtitle = VerseContentBrowser::GetVersePathTypeText(*DataStorage, TargetRow);
		}
		else
		{
			Subtitle = VerseContentBrowser::GetVersePathKindText(*DataStorage, TargetRow);
			const TOptional<EVerseAccessLevel> ReadAccess =
				FindVersePathAccess(*DataStorage, TargetRow, EVersePathAccessSetting::Read).GetValueOr(TOptional<EVerseAccessLevel>());
			if (ReadAccess.IsSet())
			{
				const FText AccessLevel = FText::FromString(VerseContentBrowser::Syntax::GetAccessLevelWord(ReadAccess.GetValue()));
				Subtitle = FText::Format(LOCTEXT("AccessLevelAndKindFormat", "{0} {1}"), AccessLevel, Subtitle);
			}
		}
		const ISlateStyle* VerseStyle = FSlateStyleRegistry::FindSlateStyle(FVerseContentBrowserStyle::GetVerseContentBrowserStyleSetName());
		SubtitleLines.Add({
			.Text = Subtitle,
			.Icon = bIsFolder
				? FAppStyle::GetBrush("Icons.FolderClosed")
				: VerseStyle ? VerseStyle->GetBrush(FVerseContentBrowserStyle::VerseIcon) : FAppStyle::GetNoBrush(),
			.IconColor = bIsFolder ? FSlateColor(FStyleColors::AccentBlue) : FSlateColor::UseForeground() });
	}

	// The asset type of the row, after the icon and the color of the asset definition of its asset, as
	// FAssetThumbnail::GetDefaultToolTip, else after the class icon of the asset class. The line is empty while the row has
	// no asset. The values are attributes, because the asset of the row can be linked while the tooltip is open, for example
	// during the asset registry scan
	if (!bIsFolder)
	{
		SubtitleLines.Add({
			.Text = TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
			{
				const FAssetData AssetData = VerseContentBrowser::FindVerseAssetData(*DataStorage, TargetRow);
				if (!AssetData.IsValid())
				{
					return FText::GetEmpty();
				}
				const UAssetDefinitionRegistry* Registry = UAssetDefinitionRegistry::Get();
				const UAssetDefinition* AssetDefinition = Registry ? Registry->GetAssetDefinitionForAsset(AssetData) : nullptr;
				FText AssetTypeName = AssetDefinition ? AssetDefinition->GetAssetDisplayName(AssetData) : FText::FromName(AssetData.AssetClassPath.GetAssetName());
				// GetAssetDisplayName(AssetData) is empty for a Data Asset with no class loaded. The line then shows the name of the
				// asset definition, as the type name of the Content Browser
				if (AssetTypeName.IsEmpty() && AssetDefinition)
				{
					AssetTypeName = AssetDefinition->GetAssetDisplayName();
				}
				return FText::Format(LOCTEXT("EngineTypeFormat", "{0}: {1}"), MakeEngineInfoKey(LOCTEXT("Type", "Type")), AssetTypeName);
			}),
			.Icon = TAttribute<const FSlateBrush*>::CreateLambda([DataStorage, TargetRow]() -> const FSlateBrush*
			{
				const FAssetData AssetData = VerseContentBrowser::FindVerseAssetData(*DataStorage, TargetRow);
				const UAssetDefinitionRegistry* Registry = AssetData.IsValid() ? UAssetDefinitionRegistry::Get() : nullptr;
				if (const UAssetDefinition* AssetDefinition = Registry ? Registry->GetAssetDefinitionForAsset(AssetData) : nullptr)
				{
					const FSlateBrush* DefinitionIcon = AssetDefinition->GetIconBrush(AssetData, AssetData.AssetClassPath.GetAssetName());
					if (DefinitionIcon && DefinitionIcon != FAppStyle::GetDefaultBrush())
					{
						return DefinitionIcon;
					}
				}
				// A class which is not loaded yet shows the generic icon, as in FAssetThumbnail::GetDefaultToolTip, so a tooltip
				// loads no class
				const UClass* AssetClass = AssetData.GetClass();
				return FSlateIconFinder::FindIconBrushForClass(AssetClass ? AssetClass : UClass::StaticClass());
			}),
			.IconColor = TAttribute<FSlateColor>::CreateLambda([DataStorage, TargetRow]()
			{
				return VerseContentBrowser::FindVerseAssetColor(*DataStorage, TargetRow);
			}) });
	}

	// The Verse data first, then the engine data of the asset. A rename can change the Verse path while the tooltip is open
	const TSharedRef<SVerticalBox> InfoBox = SNew(SVerticalBox);
	AddInfoLine(InfoBox, LOCTEXT("VersePath", "Verse Path"), TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
	{
		return FText::FromString(VerseContentBrowser::GetItemVersePath(*DataStorage, TargetRow));
	}));
	for (const UE::Editor::ContentBrowser::FItemDetailsProperty& Property : VerseContentBrowser::MakeVerseInfoProperties(DataStorage, TargetRow))
	{
		AddInfoLine(InfoBox, Property.Label, Property.Value);
	}
	// The engine lines are read once. SRowToolTip builds its content again each time it opens, so an asset linked while the tooltip
	// is open shows at the next hover, as the details panel shows it when it builds again on OnItemsChanged
	const FAssetData AssetData = VerseContentBrowser::FindVerseAssetData(*DataStorage, TargetRow);
	if (AssetData.IsValid())
	{
		InfoBox->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				MakeSeparator()
			];
		for (const UE::Editor::ContentBrowser::FItemDetailsProperty& Property : VerseContentBrowser::MakeEngineInfoProperties(AssetData))
		{
			AddInfoLine(InfoBox, Property.Label, Property.Value);
		}
	}

	return MakeTooltip(MakeHeader(Name, SubtitleLines), InfoBox, bIsFolder);
}

#undef LOCTEXT_NAMESPACE
