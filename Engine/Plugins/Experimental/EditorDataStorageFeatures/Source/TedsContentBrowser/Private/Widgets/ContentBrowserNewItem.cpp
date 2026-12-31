// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentBrowserNewItem.h"

#include "ContentBrowserItemWidgets.h"
#include "Delegates/Delegate.h"
#include "Elements/Columns/TypedElementLabelColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Application/SlateApplication.h"
#include "Styling/AppStyle.h"
#include "TedsAssetDataWidgetColumns.h"
#include "TedsTableViewerUtils.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SNullWidget.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ContentBrowserNewItem)

namespace TedsContentBrowser::Private
{
	bool FNewItem::Verify(const FString& Name, FText& OutError) const
	{
		OutError = FText::GetEmpty();
		return !VerifyName || VerifyName(Name, OutError);
	}

	void FNewItem::Finish(const FString& Name)
	{
		if (!bIsDone)
		{
			bIsDone = true;
			if (Commit)
			{
				Commit(Name);
			}
		}
	}

	void FNewItem::Abandon()
	{
		if (!bIsDone)
		{
			bIsDone = true;
			if (Cancel)
			{
				Cancel();
			}
		}
	}

	TSharedRef<SWidget> MakeNewItemNameWidget(const TSharedRef<FNewItem>& Item)
	{
		// Set once the text box is made, for its own events
		const TSharedRef<TWeakPtr<SEditableTextBox>> TextBoxHolder = MakeShared<TWeakPtr<SEditableTextBox>>();
		const TSharedRef<SEditableTextBox> TextBox = SNew(SEditableTextBox)
			.Text(FText::FromString(Item->CurrentName))
			.SelectAllTextWhenFocused(true)
			.ClearKeyboardFocusOnCommit(false)
			// Before the text, which takes the first Escape to clear its selection
			.OnKeyDownHandler_Lambda([Item](const FGeometry&, const FKeyEvent& KeyEvent)
			{
				if (KeyEvent.GetKey() == EKeys::Escape)
				{
					Item->Abandon();
					return FReply::Handled();
				}
				return FReply::Unhandled();
			})
			.OnTextChanged_Lambda([Item, TextBoxHolder](const FText& Text)
			{
				Item->CurrentName = Text.ToString();
				FText Error;
				Item->Verify(Text.ToString(), Error);
				if (const TSharedPtr<SEditableTextBox> PinnedTextBox = TextBoxHolder->Pin())
				{
					PinnedTextBox->SetError(Error);
				}
			})
			// As the old Content Browser: Enter keeps an invalid name for a fix, a click elsewhere creates a valid one
			.OnTextCommitted_Lambda([Item, TextBoxHolder](const FText& Text, ETextCommit::Type CommitType)
			{
				// A label which gives the inline rename to its other label removes this text box, and the focus then leaves it
				const TSharedPtr<SEditableTextBox> PinnedTextBox = TextBoxHolder->Pin();
				if (Item->bIsDone || (PinnedTextBox && !PinnedTextBox->IsParentValid()))
				{
					return;
				}
				FText Error;
				const bool bIsValid = CommitType != ETextCommit::OnCleared && Item->Verify(Text.ToString(), Error);
				if (bIsValid)
				{
					Item->Finish(Text.ToString());
				}
				else if (CommitType == ETextCommit::OnEnter)
				{
					// The text keeps the focus, as it does not clear it on commit
					if (PinnedTextBox)
					{
						PinnedTextBox->SetError(Error);
					}
				}
				else
				{
					Item->Abandon();
				}
			});
		*TextBoxHolder = TextBox;
		const TWeakPtr<SEditableTextBox> WeakTextBox = TextBox;
		// The row shows a frame after it is added, so the focus waits for the text box to be in a window
		TextBox->RegisterActiveTimer(0.f, FWidgetActiveTimerDelegate::CreateLambda([WeakTextBox, Item, TriesLeft = 30](double, float) mutable
		{
			const TSharedPtr<SEditableTextBox> PinnedTextBox = WeakTextBox.Pin();
			if (!PinnedTextBox || Item->bIsDone || PinnedTextBox->HasKeyboardFocus() || --TriesLeft < 0)
			{
				return EActiveTimerReturnType::Stop;
			}
			FSlateApplication::Get().SetKeyboardFocus(PinnedTextBox, EFocusCause::SetDirectly);
			return PinnedTextBox->HasKeyboardFocus() ? EActiveTimerReturnType::Stop : EActiveTimerReturnType::Continue;
		}));
		return TextBox;
	}

	TSharedPtr<FNewItem> FindInlineRename(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle TableViewerWidgetRow,
		UE::Editor::DataStorage::RowHandle Row)
	{
		const FContentBrowserInlineRenameColumn* Rename = Storage.IsRowAvailable(TableViewerWidgetRow)
			? Storage.GetColumn<FContentBrowserInlineRenameColumn>(TableViewerWidgetRow)
			: nullptr;
		return Rename && Rename->Row == Row ? Rename->Item : nullptr;
	}

	static FSimpleMulticastDelegate& GetOnInlineRenameChanged()
	{
		static FSimpleMulticastDelegate OnInlineRenameChanged;
		return OnInlineRenameChanged;
	}

	void NotifyInlineRenameChanged()
	{
		GetOnInlineRenameChanged().Broadcast();
	}

	// The label of a row of a table viewer. While the user renames the item of the row, shows the inline rename held by
	// FContentBrowserInlineRenameColumn in place of the label
	class SInlineRenameLabel final : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SInlineRenameLabel) {}
			SLATE_DEFAULT_SLOT(FArguments, Content)
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs, UE::Editor::DataStorage::ICoreProvider* InStorage, UE::Editor::DataStorage::RowHandle InTableViewerWidgetRow,
			UE::Editor::DataStorage::RowHandle InRow, TAttribute<bool> InTakesRename)
		{
			Storage = InStorage;
			TableViewerWidgetRow = InTableViewerWidgetRow;
			Row = InRow;
			TakesRename = MoveTemp(InTakesRename);
			Label = InArgs._Content.Widget;
			ChildSlot
			[
				Label
			];
			// A label made while the inline rename is open, after a scroll, starts with the inline rename
			ShowRename();
			GetOnInlineRenameChanged().AddSP(this, &SInlineRenameLabel::ShowRename);
		}

	private:
		void ShowRename()
		{
			const TSharedPtr<FNewItem> Item = FindInlineRename(*Storage, TableViewerWidgetRow, Row);
			const bool bTakesRename = Item && TakesRename.Get();
			if (Item != ReadItem || bTakesRename != bShowsRename)
			{
				ReadItem = Item;
				bShowsRename = bTakesRename;
				// Each text box of MakeNewItemNameWidget asks for the focus, and a text box which loses the focus ends the rename.
				// A text box made again starts with the name typed so far
				ChildSlot
				[
					bTakesRename ? MakeNewItemNameWidget(Item.ToSharedRef()) : Label
				];
			}
		}

	private:
		UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;
		UE::Editor::DataStorage::RowHandle TableViewerWidgetRow = UE::Editor::DataStorage::InvalidRowHandle;
		UE::Editor::DataStorage::RowHandle Row = UE::Editor::DataStorage::InvalidRowHandle;
		TAttribute<bool> TakesRename;
		TSharedRef<SWidget> Label = SNullWidget::NullWidget;
		/** The inline rename of Row which ShowRename read last */
		TSharedPtr<FNewItem> ReadItem;
		/** True while the text box of ReadItem is in place of Label */
		bool bShowsRename = false;
	};
}

template <>
struct TWidgetTypeTraits<TedsContentBrowser::Private::SInlineRenameLabel>
{
	static constexpr bool SupportsInvalidation()
	{
		return true;
	}
};

namespace TedsContentBrowser::Private
{
	TSharedRef<SWidget> MakeInlineRenameLabel(UE::Editor::DataStorage::ICoreProvider* Storage, UE::Editor::DataStorage::RowHandle TableViewerWidgetRow,
		UE::Editor::DataStorage::RowHandle Row, const TSharedRef<SWidget>& Label, TAttribute<bool> TakesRename)
	{
		return SNew(SInlineRenameLabel, Storage, TableViewerWidgetRow, Row, MoveTemp(TakesRename))
			[
				Label
			];
	}
}

const FName UContentBrowserNewItemFactory::TableName(TEXT("Editor_ContentBrowserNewItemTable"));

void UContentBrowserNewItemFactory::RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage)
{
	DataStorage.RegisterTable(
		UE::Editor::DataStorage::TTypedElementColumnTypeList<FTypedElementLabelColumn, FContentBrowserNewItemColumn>(),
		TableName);
}

void UContentBrowserNewItemFactory::RegisterWidgetConstructors(UE::Editor::DataStorage::ICoreProvider& DataStorage,
	UE::Editor::DataStorage::IUiProvider& DataStorageUi) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	// Two columns, so the longest match picks them over the label constructors which match the label column alone
	DataStorageUi.RegisterWidgetFactory<FContentBrowserNewItemLabelWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemLabelPurpose()),
		TColumn<FContentBrowserNewItemColumn>() && TColumn<FTypedElementLabelColumn>());
	DataStorageUi.RegisterWidgetFactory<FContentBrowserNewItemThumbnailWidgetConstructor>(
		DataStorageUi.FindPurpose(IUiProvider::FPurposeInfo("ContentBrowser", "Thumbnail", NAME_None).GeneratePurposeID()),
		TColumn<FContentBrowserNewItemColumn>() && TColumn<FTypedElementLabelColumn>());
	DataStorageUi.RegisterWidgetFactory<FContentBrowserNewItemFileIconWidgetConstructor>(
		DataStorageUi.FindPurpose(UE::Editor::ContentBrowser::GetItemFileIconPurpose()),
		TColumn<FContentBrowserNewItemColumn>() && TColumn<FTypedElementLabelColumn>());
}

FContentBrowserNewItemLabelWidgetConstructor::FContentBrowserNewItemLabelWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FContentBrowserNewItemLabelWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	const FContentBrowserNewItemColumn* NewItem = DataStorage->GetColumn<FContentBrowserNewItemColumn>(TargetRow);
	return NewItem && NewItem->Item ? TedsContentBrowser::Private::MakeNewItemNameWidget(NewItem->Item.ToSharedRef()) : TSharedPtr<SWidget>();
}

FContentBrowserNewItemThumbnailWidgetConstructor::FContentBrowserNewItemThumbnailWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FContentBrowserNewItemThumbnailWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	using namespace UE::Editor::DataStorage;

	const FContentBrowserNewItemColumn* NewItem = DataStorage->GetColumn<FContentBrowserNewItemColumn>(TargetRow);
	const FSlateBrush* IconBrush = NewItem && NewItem->Item ? NewItem->Item->Icon.GetIcon() : nullptr;
	// A tiny tile shows its name, the name box, on its icon
	DataStorage->AddColumn(WidgetRow, FItemGenericThumbnailColumn{ .IsGeneric = []() { return true; } });

	// The size of the tiles of the table viewer, as the other thumbnails
	const RowHandle TableViewerRow = TableViewerUtils::GetTableViewerUiRow(DataStorage, WidgetRow);
	const TAttribute<FOptionalSize> Size = TAttribute<FOptionalSize>::CreateLambda([DataStorage, TableViewerRow]()
	{
		constexpr float DefaultSize = 64.f;
		const FSizeValueColumn_Experimental* SizeColumn = DataStorage->GetColumn<FSizeValueColumn_Experimental>(TableViewerRow);
		return FOptionalSize(SizeColumn && !FMath::IsNearlyZero(SizeColumn->SizeValue) ? SizeColumn->SizeValue : DefaultSize);
	});
	const TAttribute<FMargin> IconPadding = TAttribute<FMargin>::CreateLambda([Size]()
	{
		constexpr float IconPaddingFraction = 0.18f;
		return FMargin(Size.Get().Get() * IconPaddingFraction);
	});
	return SNew(SBox)
		.WidthOverride(Size)
		.HeightOverride(Size)
		[
			SNew(SBorder)
			.Padding(IconPadding)
			.BorderImage(FAppStyle::GetBrush("ContentBrowser.AssetTileItem.ThumbnailAreaBackground"))
			[
				SNew(SImage)
				.Image(IconBrush)
			]
		];
}

FContentBrowserNewItemFileIconWidgetConstructor::FContentBrowserNewItemFileIconWidgetConstructor()
	: FSimpleWidgetConstructor(StaticStruct())
{
}

TSharedPtr<SWidget> FContentBrowserNewItemFileIconWidgetConstructor::CreateWidget(
	UE::Editor::DataStorage::ICoreProvider* DataStorage,
	UE::Editor::DataStorage::IUiProvider* DataStorageUi,
	UE::Editor::DataStorage::RowHandle TargetRow,
	UE::Editor::DataStorage::RowHandle WidgetRow,
	const UE::Editor::DataStorage::FMetaDataView& Arguments)
{
	const FContentBrowserNewItemColumn* NewItem = DataStorage->GetColumn<FContentBrowserNewItemColumn>(TargetRow);
	return SNew(SImage)
		.Image(NewItem && NewItem->Item ? NewItem->Item->Icon.GetIcon() : nullptr);
}
