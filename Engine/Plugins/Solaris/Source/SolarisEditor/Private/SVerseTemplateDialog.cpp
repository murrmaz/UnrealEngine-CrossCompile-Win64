// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SVerseTemplateDialog.h"
#include "ISolarisEditorModule.h"
#include "VerseTemplateDescriptor.h"
#include "SolarisEditorUtils.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Widgets/SWindow.h"
#include "Widgets/SToolTip.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/Layout/SSpacer.h"
#include "Widgets/Views/SListView.h"
#include "Widgets/Views/STableViewBase.h"
#include "Widgets/Views/STableRow.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/Input/SButton.h"
#include "SPrimaryButton.h"
#include "Widgets/Text/STextBlock.h"
#include "Editor.h"
#include "Misc/FileHelper.h"

#define LOCTEXT_NAMESPACE "SVerseTemplateDialog"

namespace VerseTemplateDialog
{
	FString RemoveInvalidCharacters(const FString& Str)
	{
		FString Result;
		Result.Reserve(Str.Len());
		for (TCHAR Char : Str)
		{
			if (FChar::IsAlnum(Char) || Char == TEXT('_'))
			{
				Result += Char;
			}
		}
		return Result;
	}
}

void SVerseTemplateDialog::Construct(const FArguments& InArgs)
{
	ParentWindow = InArgs._ParentWindow;

	GenerateTemplateItems(InArgs._Options.bComponentsOnly);

	Header1 = FTextBlockStyle(FAppStyle::Get().GetWidgetStyle<FTextBlockStyle>("NormalText"))
		.SetFont(FCoreStyle::GetDefaultFontStyle("Bold", 14));

	Header2 = FTextBlockStyle(FAppStyle::Get().GetWidgetStyle<FTextBlockStyle>("NormalText"))
		.SetFont(FCoreStyle::GetDefaultFontStyle("Bold", 11));

	PreviewText = FEditableTextBoxStyle(FAppStyle::Get().GetWidgetStyle<FEditableTextBoxStyle>("NormalEditableTextBox"))
		.SetBackgroundImageReadOnly(
			FSlateRoundedBoxBrush(
				FAppStyle::GetSlateColor("Colors.Recessed"),
				CoreStyleConstants::InputFocusRadius,
				FAppStyle::GetSlateColor("Colors.Recessed"),
				CoreStyleConstants::InputFocusThickness
			)
		)
		.SetTextStyle(FTextBlockStyle(FAppStyle::Get().GetWidgetStyle<FTextBlockStyle>("NormalText")))
		.SetFont(FCoreStyle::GetDefaultFontStyle("Mono", 10))
		.SetReadOnlyForegroundColor(FAppStyle::GetSlateColor("Colors.AccentGray"));

	TSharedPtr<SHorizontalBox> Buttons;

	ChildSlot
	[
		SNew(SBorder)
		.Padding(16.0f)
		.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
		[
			SNew(SVerticalBox)

			+ SVerticalBox::Slot()
			.FillHeight(1.0)
			[
				SNew(SHorizontalBox)

				+ SHorizontalBox::Slot()
				.FillWidth(0.4)
				[
					SNew(SBox)
					.Padding(FMargin(0, 0, 8, 0))
					[
						SNew(SVerticalBox)

						+SVerticalBox::Slot()
						.AutoHeight()
						.Padding(0, 0, 0, 8)
						[
							SNew(STextBlock)
							.TextStyle(&Header1)
							.Text( LOCTEXT( "ChooseTemplate", "Choose a Template" ) )
						]

						+ SVerticalBox::Slot()
						.FillHeight(1.0)
						[
							SAssignNew(TemplateListView, SListView<TSharedPtr<FVerseTemplateItem>>)
							.ListItemsSource(&TemplateItems)
							.SelectionMode(ESelectionMode::Single)
							.ClearSelectionOnClick(false)
							.OnGenerateRow(this, &SVerseTemplateDialog::MakeTemplateItemRow)
							.OnSelectionChanged(this, &SVerseTemplateDialog::OnTemplateSelected)
						]
					]
				]

				+ SHorizontalBox::Slot()
				.FillWidth(0.6)
				[
					SNew(SBox)
					.Padding(FMargin(8, 0, 0, 0))
					[
						SNew(SVerticalBox)
										
						+ SVerticalBox::Slot()
						.AutoHeight()
						.Padding(0, 0, 0, 8)
						[
							SNew(STextBlock)
							.TextStyle(&Header1)
							.Text(LOCTEXT("Preview", "Preview"))
						]
					
						+ SVerticalBox::Slot()
						.FillHeight(1.0)
						[
							SNew(SMultiLineEditableTextBox)
							.Padding(10.0f)
							.Style(&PreviewText)
							.IsReadOnly(true)
							.Text(this, &SVerseTemplateDialog::GetPreviewContent)
							.AutoWrapText(true)
						]
						+ SVerticalBox::Slot()
						.AutoHeight()
						[
							SAssignNew(ConfigurationBox, SBox)
						]
					]
				]
			]

			+ SVerticalBox::Slot()
			.HAlign(HAlign_Right)
			.Padding(0, 10, 0, 0)
			.AutoHeight()
				[
					SAssignNew(Buttons, SHorizontalBox)
				]
		]
	];

	Buttons->AddSlot()
	.VAlign(VAlign_Center)
	.AutoWidth()
	[
		SNew(SPrimaryButton)
			.Text(LOCTEXT("CreateButton", "Create"))
			.OnClicked(this, &SVerseTemplateDialog::OnCreate)
	];

	Buttons->AddSlot()
	.AutoWidth()
	[
		SNew(SSpacer)
			.Size(FVector2D(8.0f, 0.0f))
	];

	if (InArgs._Options.bAllowCreateEmpty)
	{
		Buttons->AddSlot()
			.VAlign(VAlign_Center)
			.AutoWidth()
			[
				SNew(SPrimaryButton)
					.Text(LOCTEXT("CreateEmptyButton", "Create Empty"))
					.OnClicked(this, &SVerseTemplateDialog::OnCreateEmpty)
					.Visibility(InArgs._Options.bAllowCreateEmpty ? EVisibility::Visible : EVisibility::Collapsed)
			];

		Buttons->AddSlot()
			.AutoWidth()
			[
				SNew(SSpacer)
					.Size(FVector2D(8.0f, 0.0f))
			];
	}

	Buttons->AddSlot()
	.VAlign(VAlign_Center)
	.AutoWidth()
	[
		SNew(SButton)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			.ContentPadding(FAppStyle::GetMargin("StandardDialog.ContentPadding"))
			.ButtonStyle(FAppStyle::Get(), "Button")
			.Text(LOCTEXT("CancelButton", "Cancel"))
			.OnClicked(this, &SVerseTemplateDialog::OnCancelClicked)
	];

	// Select the first template as they are priority sorted
	if (TemplateItems.Num() > 0)
	{
		TemplateListView->SetSelection(TemplateItems[0], ESelectInfo::Direct);
	}

	if (ParentWindow.IsValid())
	{
		ParentWindow.Pin().Get()->SetWidgetToFocusOnActivate(TemplateListView);
	}
}

bool SVerseTemplateDialog::Show(const FText& Title, const FVerseTemplateDialogOptions& Options, FVerseTemplateDialogOutput& Output)
{
	TSharedRef<SWindow> DialogWindow = SNew(SWindow)
		.Title(Title)
		.SizingRule(ESizingRule::UserSized)
		.ClientSize(FVector2f(1200.f, 800.f))
		.AutoCenter(EAutoCenter::PreferredWorkArea)
		.SupportsMaximize(false)
		.SupportsMinimize(false);

	TSharedRef<SVerseTemplateDialog> Dialog = SNew(SVerseTemplateDialog)
		.ParentWindow(DialogWindow)
		.Options(Options);

	DialogWindow->SetContent(Dialog);

#if 1 // Flip to debug in non-modal
	GEditor->EditorAddModalWindow(DialogWindow);
#else
	FSlateApplication::Get().AddWindow(DialogWindow);
#endif

	if (!Dialog->bCanceled)
	{
		if (Dialog->bCreateEmpty)
		{
			Output.FileContent.Reset();
		}
		else
		{
			Output.FileContent = MoveTemp(Dialog->TemplateEditedContent);
		}

		Output.BaseFilename.Reset();

		if (Dialog->ReplacementTextBoxes.Num() > 0)
		{
			Output.BaseFilename = Dialog->ReplacementTextBoxes[0]->GetText().ToString();
		}
			
		if (Output.BaseFilename.IsEmpty() && Dialog->CurrentTemplateItem.IsValid())
		{
			Output.BaseFilename = FPaths::GetBaseFilename(Dialog->CurrentTemplateItem->TemplateFilePath);

			// Make sure the suggested file name is a valid package name.
			const TCHAR* InvalidPackageChar = INVALID_LONGPACKAGE_CHARACTERS;
			while (*InvalidPackageChar)
			{
				Output.BaseFilename.ReplaceCharInline(*InvalidPackageChar, TCHAR('_'), ESearchCase::CaseSensitive);
				++InvalidPackageChar;
			}
		}
		else if (!Dialog->CurrentTemplateItem.IsValid())
		{
			Output.BaseFilename = "UnnamedFile";
		}
	}

	return !Dialog->bCanceled;
}

void SVerseTemplateDialog::GenerateTemplateItems(bool bComponentsOnly)
{
	TemplateItems.Reset();
	for (FVerseTemplateItem& Template : FSolarisEditorUtils::GetAvailableVerseTemplates(bComponentsOnly))
	{
		TemplateItems.Add(MakeShared<FVerseTemplateItem>(MoveTemp(Template)));
	}
}

TSharedRef<ITableRow> SVerseTemplateDialog::MakeTemplateItemRow(TSharedPtr<FVerseTemplateItem> TemplateItem, const TSharedRef<STableViewBase>& OwnerTable)
{
	if (!ensure(TemplateItem.IsValid()))
	{
		return SNew(STableRow<TSharedPtr<FVerseTemplateItem>>, OwnerTable);
	}

	const int32 MinItemHeight = 50;
	const int32 DescriptionIndent = 20;

	return
		SNew(STableRow<TSharedPtr<FVerseTemplateItem>>, OwnerTable)
		// @note The tooltip kinda gets in the way and showing the template file path might not be relevant enough
		//.ToolTip(SNew(SToolTip).Text(FText::FromString(TemplateItem->TemplateFilePath)))
		[
			SNew(SBox).MinDesiredHeight(static_cast<float>(MinItemHeight))
			.Padding(10.0f)
			[
				SNew(SVerticalBox)

				+SVerticalBox::Slot()
				.Padding(0.0f)
				.AutoHeight()
				[
					SNew(STextBlock)
					.TextStyle(&Header2)
					.AutoWrapText(true)
					.Text(FText::FromString(TemplateItem->Descriptor.Title))
				]

				+ SVerticalBox::Slot()
				.FillHeight(1.f)
				.Padding(DescriptionIndent, 8, 0, 4)
				[
					SNew(STextBlock)
					.AutoWrapText(true)
					.Text(FText::FromString(TemplateItem->Descriptor.Description))
				]
			]
		];
}

void SVerseTemplateDialog::OnTemplateSelected(TSharedPtr<FVerseTemplateItem> TemplateItem, ESelectInfo::Type SelectInfo)
{
	if (CurrentTemplateItem == TemplateItem)
	{
		return;
	}
	
	CurrentTemplateItem = TemplateItem;

	SetupTemplateContent();

	BuildConfigUI();
}

void SVerseTemplateDialog::SetupTemplateContent()
{
	TemplateOriginalContent.Reset();
	TemplateEditedContent.Reset();

	if (CurrentTemplateItem)
	{
		AllocateReplacementGuids(CurrentTemplateItem->Descriptor.Replacements.Num());

		if (FFileHelper::LoadFileToString(TemplateOriginalContent, *CurrentTemplateItem->TemplateFilePath))
		{
			TemplateEditedContent = TemplateOriginalContent;

			if (ensure(CurrentTemplateItem->Descriptor.Replacements.Num() <= ReplacementGuids.Num()))
			{
				for (int32 Idx = 0; Idx < CurrentTemplateItem->Descriptor.Replacements.Num(); ++Idx)
				{
					TemplateOriginalContent.ReplaceInline(*CurrentTemplateItem->Descriptor.Replacements[Idx].Token, *ReplacementGuids[Idx], ESearchCase::CaseSensitive);
				}
			}
		}
	}
}

void SVerseTemplateDialog::BuildConfigUI()
{
	ReplacementTextBoxes.Reset();

	if (CurrentTemplateItem && CurrentTemplateItem->Descriptor.Replacements.Num() > 0)
	{
		TSharedPtr<SVerticalBox> ReplacementTitlesBox;
		TSharedPtr<SVerticalBox> ReplacementsBox;

		ConfigurationBox->SetContent(
			SNew(SVerticalBox)

			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0, 20, 0, 0)
			[
				SNew(STextBlock)
				.TextStyle(&Header1)
				.Text(LOCTEXT("Configure", "Configure"))
			]
			
			+ SVerticalBox::Slot()
			.Padding(0, 0, 0, 16)
			[
				SNew(SHorizontalBox)

				+ SHorizontalBox::Slot()
				.AutoWidth()
				.Padding(8, 8, 4, 8)
				[
					SAssignNew(ReplacementTitlesBox, SVerticalBox)
				]
				
				+ SHorizontalBox::Slot()
				.Padding(4, 8, 8, 8)
				[
					SAssignNew(ReplacementsBox, SVerticalBox)
				]
			]
		);

		int32 ReplacementIdx = 0;
		for (const FVerseTemplateReplacement& Replacement : CurrentTemplateItem->Descriptor.Replacements)
		{
			TSharedPtr<SEditableTextBox>& ReplacementTextBox = ReplacementTextBoxes.Emplace_GetRef();

			ReplacementTitlesBox->AddSlot()
				.Padding(0, 4)
				.VAlign(EVerticalAlignment::VAlign_Center)
				[
					SNew(STextBlock)
					.TextStyle(&Header2)
					.Text(FText::FromString(Replacement.Title))
				];

			ReplacementsBox->AddSlot()
				.Padding(0, 4)
				[
					SAssignNew(ReplacementTextBox, SEditableTextBox)
					.Font(FCoreStyle::GetDefaultFontStyle("Mono", 11))
					.Text(FText::FromString(Replacement.Token))
					.OnTextChanged(FOnTextChanged::CreateLambda([this, ReplacementIdx](const FText& Value)
					{
						OnReplacementChanged(ReplacementIdx, Value.ToString());
					}))
					.OnTextCommitted(FOnTextCommitted::CreateLambda([this, ReplacementIdx](const FText& Value, ETextCommit::Type CommitType)
					{
						OnReplacementCommitted(ReplacementIdx, Value.ToString());
					}))
				];

			++ReplacementIdx;
		}
	}
	else
	{
		ConfigurationBox->SetContent(SNullWidget::NullWidget);
	}	
}

void SVerseTemplateDialog::OnReplacementChanged(int32 ReplacementIdx, const FString& Value)
{
	const FString SanitizedValue = VerseTemplateDialog::RemoveInvalidCharacters(Value);
	if (SanitizedValue.Len() < Value.Len())
	{
		ReplacementTextBoxes[ReplacementIdx]->SetText(FText::FromString(SanitizedValue));
		// Bail out as we're going to get called again
		return;
	}

	ApplyReplacements();
}

void SVerseTemplateDialog::OnReplacementCommitted(int32 ReplacementIdx, const FString& Value)
{
	// Reset default token value if the text box is emptied
	if (Value.IsEmpty()
		&& ensure(ReplacementIdx < ReplacementTextBoxes.Num()
			&& ensure(CurrentTemplateItem)
			&& ensure(ReplacementIdx < CurrentTemplateItem->Descriptor.Replacements.Num())))
	{
		ReplacementTextBoxes[ReplacementIdx]->SetText(FText::FromString(CurrentTemplateItem->Descriptor.Replacements[ReplacementIdx].Token));
	}
}

void SVerseTemplateDialog::ApplyReplacements()
{
	if (!ensure(CurrentTemplateItem) || !ensure(CurrentTemplateItem->Descriptor.Replacements.Num() == ReplacementTextBoxes.Num()))
	{
		return;
	}

	TemplateEditedContent = TemplateOriginalContent;

	if (ensure(ReplacementTextBoxes.Num() <= ReplacementGuids.Num()))
	{
		for (int32 Idx = 0; Idx < ReplacementTextBoxes.Num(); ++Idx)
		{
			if (ensure(ReplacementTextBoxes[Idx]))
			{
				TemplateEditedContent.ReplaceInline(*ReplacementGuids[Idx], *ReplacementTextBoxes[Idx]->GetText().ToString(), ESearchCase::CaseSensitive);
			}
		}
	}
}

void SVerseTemplateDialog::AllocateReplacementGuids(int32 Size)
{
	if (ReplacementGuids.Num() < Size)
	{
		int32 Count = Size - ReplacementGuids.Num();
		while (Count--)
		{
			ReplacementGuids.Add(FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensInBraces));
		}
	}
}

FText SVerseTemplateDialog::GetPreviewContent() const
{
	return FText::FromString(TemplateEditedContent);
}

FReply SVerseTemplateDialog::OnCreate()
{
	bCanceled = false;
	if (ParentWindow.IsValid())
	{
		ParentWindow.Pin()->RequestDestroyWindow();
	}
	return FReply::Handled();
}

FReply SVerseTemplateDialog::OnCreateEmpty()
{
	bCreateEmpty = true;
	bCanceled = false;
	if (ParentWindow.IsValid())
	{
		ParentWindow.Pin()->RequestDestroyWindow();
	}
	return FReply::Handled();
}

FReply SVerseTemplateDialog::OnCancelClicked()
{
	if (ParentWindow.IsValid())
	{
		ParentWindow.Pin()->RequestDestroyWindow();
	}
	return FReply::Handled();
}

#undef LOCTEXT_NAMESPACE
