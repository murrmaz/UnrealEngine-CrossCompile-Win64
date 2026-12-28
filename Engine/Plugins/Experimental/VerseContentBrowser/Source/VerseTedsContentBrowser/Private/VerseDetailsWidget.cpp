// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseDetailsWidget.h"

#include "VerseAssetUtils.h"
#include "VerseContentBrowserStyle.h"
#include "VerseExtraItems.h"
#include "VersePathKinds.h"
#include "VerseTooltipWidget.h"

#include "AssetRegistry/AssetData.h"
#include "ContentBrowserItemWidgets.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateStyleRegistry.h"
#include "Styling/StyleColors.h"
#include "TedsVersePathRegistry.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Layout/SBox.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseDetailsWidget)

namespace VerseContentBrowser::Private
{
	// The edge length of the icon in the preview area of a row with no asset
	constexpr float PreviewIconSize = 64.f;

	// Returns the details of a Verse path row or of an extra item: its Verse data, then the engine data of its asset
	static TSharedRef<SWidget> MakeVerseItemDetails(
		UE::Editor::DataStorage::ICoreProvider* DataStorage,
		UE::Editor::DataStorage::RowHandle TargetRow,
		const UE::Editor::DataStorage::FMetaDataView& Arguments)
	{
		using namespace UE::Editor::DataStorage;

		UE::Editor::ContentBrowser::FItemDetails Details;
		Details.Name = TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return FText::FromString(VerseContentBrowser::GetVersePathNameString(*DataStorage, TargetRow));
		});
		Details.Subtitles.Add(TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return VerseContentBrowser::GetVersePathTypeText(*DataStorage, TargetRow);
		}));
		// The Verse path below the type, as the path below the name of an asset in the Content Browser
		Details.Subtitles.Add(TAttribute<FText>::CreateLambda([DataStorage, TargetRow]()
		{
			return FText::FromString(VerseContentBrowser::GetItemVersePath(*DataStorage, TargetRow));
		}));
		Details.Asset = VerseContentBrowser::FindVerseAssetData(*DataStorage, TargetRow);

		const bool bIsFolder = VerseContentBrowser::IsVerseFolder(*DataStorage, TargetRow);
		const ISlateStyle* VerseStyle = FSlateStyleRegistry::FindSlateStyle(FVerseContentBrowserStyle::GetVerseContentBrowserStyleSetName());
		Details.Preview = SNew(SBox)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SImage)
				.Image(bIsFolder
					? FAppStyle::GetBrush("Icons.FolderClosed")
					: VerseStyle ? VerseStyle->GetBrush(FVerseContentBrowserStyle::VerseIcon) : FAppStyle::GetNoBrush())
				.ColorAndOpacity(bIsFolder ? FSlateColor(FStyleColors::AccentBlue) : FSlateColor::UseForeground())
				.DesiredSizeOverride(FVector2D(PreviewIconSize, PreviewIconSize))
			];

		// The lines of each Verse type, by the Verse path of the type, as two modules can each have a type of one name. A row with no
		// type row, such as a module, by its type text. Verse paths are case-sensitive, but two types which differ only in case share
		// their lines, because the layout of the details panel is a preference, not data
		// An extra asset by its asset class, as the details panel of the Content Browser keys an asset, and a virtual module by a fixed
		// name, as their type texts are localized
		FString LayoutType;
		if (DataStorage->HasColumns<FVerseExtraAssetColumn>(TargetRow))
		{
			LayoutType = Details.Asset.AssetClassPath.ToString();
		}
		else if (DataStorage->HasColumns<FVerseVirtualModuleTag>(TargetRow))
		{
			LayoutType = TEXT("VerseVirtualModule");
		}
		else
		{
			const FString TypePath = GetVersePathStringForRow(*DataStorage, VerseContentBrowser::FindVerseTypeRow(*DataStorage, TargetRow)).GetValueOr(FString());
			const FText TypeText = VerseContentBrowser::GetVersePathTypeText(*DataStorage, TargetRow);
			LayoutType = !TypePath.IsEmpty() ? TypePath : TypeText.IsEmpty() ? FString(TEXT("VerseItem")) : TypeText.ToString();
		}
		// An FName holds fewer than NAME_SIZE characters
		Details.LayoutType = FName(LayoutType.Len() < NAME_SIZE ? LayoutType : LayoutType.Right(NAME_SIZE - 1));

		// Opens the asset as a double click does, read-only in a folder which allows no edits
		Details.OnOpen = FSimpleDelegate::CreateLambda([TargetRow]()
		{
			VerseContentBrowser::OpenAssetEditorForRows({ TargetRow });
		});
		Details.Properties = VerseContentBrowser::MakeVerseInfoProperties(DataStorage, TargetRow);
		if (Details.Asset.IsValid())
		{
			Details.Properties.Append(VerseContentBrowser::MakeEngineInfoProperties(Details.Asset));
		}
		return UE::Editor::ContentBrowser::MakeItemDetailsWidget(MoveTemp(Details), Arguments);
	}
}

void UVerseDetailsWidgetFactory::RegisterWidgetConstructors(
	UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	DataStorageUi.RegisterWidgetFactory<FVerseItemDetailsWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemDetailsPurpose()),
		VerseContentBrowser::MakeFolderConditions() || VerseContentBrowser::MakeAssetConditions() || UE::Editor::DataStorage::Queries::TColumn<FVerseExtraItemColumn>());
}

FVerseItemDetailsWidgetConstructor::FVerseItemDetailsWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FVerseItemDetailsWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	// The details panel builds the details again when the Verse content source broadcasts OnItemsChanged with TargetRow or with no
	// row: after a compile, a save or a rename of its asset, or a new link to an asset
	return VerseContentBrowser::Private::MakeVerseItemDetails(DataStorage, TargetRow, Arguments);
}
