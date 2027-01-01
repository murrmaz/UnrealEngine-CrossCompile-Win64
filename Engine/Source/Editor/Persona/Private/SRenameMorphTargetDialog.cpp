// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SRenameMorphTargetDialog.h"

#include "Engine/SkeletalMesh.h"
#include "Framework/Application/SlateApplication.h"
#include "SkeletalMeshBuildData.h"
#include "Styling/AppStyle.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SGridPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/SWindow.h"

#define LOCTEXT_NAMESPACE "RenameMorphTarget"

void SRenameMorphTargetDialog::Construct(const FArguments& InArgs)
{
	check(InArgs._SkeletalMesh);
	check(!InArgs._MorphTargetName.IsNone());

	SkeletalMesh = InArgs._SkeletalMesh;
	MorphTargetName = InArgs._MorphTargetName;

	ChildSlot
	[
		SNew(SBox)
		.Padding(InArgs._Padding)
		[
			SNew(SGridPanel)
			.FillColumn(1, 1.0)

			// Current name display
			+ SGridPanel::Slot(0, 0)
			.Padding(2)
			.VAlign(VAlign_Center)
			.HAlign(HAlign_Left)
			[
				SNew(STextBlock)
				.Font(FAppStyle::GetFontStyle( TEXT("PropertyWindow.NormalFont")))
				.Text(LOCTEXT("CurrentName", "Current Name:"))
			]

			+ SGridPanel::Slot(1, 0)
			.Padding(2)
			.VAlign(VAlign_Center)
			.HAlign(HAlign_Fill)
			[
				SNew(STextBlock)
				.Font(FAppStyle::GetFontStyle( TEXT("PropertyWindow.NormalFont")))
				.Text(FText::FromName(MorphTargetName))
			]
			
			// New name controls
			+ SGridPanel::Slot(0, 1)
			.Padding(2)
			.VAlign(VAlign_Center)
			.HAlign(HAlign_Left)
			[
				SNew(STextBlock )
				.Font(FAppStyle::GetFontStyle( TEXT("PropertyWindow.NormalFont")))
				.Text(LOCTEXT("NewName", "New Name:"))
			]

			+ SGridPanel::Slot(1, 1)
			.Padding(2)
			.VAlign(VAlign_Center)
			.HAlign(HAlign_Fill)
			[
				SAssignNew(NewMorphTargetNameTextBox, SEditableTextBox)
				.Font(FAppStyle::GetFontStyle( TEXT("PropertyWindow.NormalFont")))
				.Text(FText::FromName(MorphTargetName))
				.MaximumLength(NAME_SIZE-1)
				.OnVerifyTextChanged(this, &SRenameMorphTargetDialog::OnVerifyNameChanged)
				.OnTextCommitted(this, &SRenameMorphTargetDialog::OnRenameTextCommitted)
			]

			// Dialog controls
			+ SGridPanel::Slot(0, 2)
			.ColumnSpan(2)
			.HAlign(HAlign_Right)
			.Padding(FMargin(0, 16))
			[
				SNew(SHorizontalBox)

				// Rename
				+SHorizontalBox::Slot()
				.AutoWidth()
				.Padding(0, 0, 8.0f, 0)
				[
					SNew(SButton)
					.IsFocusable(false)
					.OnClicked(this, &SRenameMorphTargetDialog::OnRenameClicked)
					[
						SNew(STextBlock)
						.Text(LOCTEXT("RenameMorphTargetButtonText", "Rename"))
					]
				]

				// Cancel
				+SHorizontalBox::Slot()
				.AutoWidth()
				[
					SNew(SButton)
					.IsFocusable(false)
					.OnClicked(this, & SRenameMorphTargetDialog::OnCancelClicked)
					[
						SNew(STextBlock)
						.Text(LOCTEXT("CancelRenameButtonText", "Cancel"))
					]
				]
			]
		]
	];
}

bool SRenameMorphTargetDialog::OnVerifyNameChanged(const FText& InText, FText& OutErrorMessage)
{
	const FString NewMorphTargetNameString = InText.ToString();
	if (NewMorphTargetNameString.Equals(MorphTargetName.ToString()))
	{
		return true;
	}

	const FName NewMorphName(*NewMorphTargetNameString);
	if (NewMorphName.IsNone())
	{
		OutErrorMessage = LOCTEXT("VerifyBadName", "Bad name");
		return false;
	}

	if (NewMorphTargetNameString.Contains(TEXT(";")))
	{
		OutErrorMessage = LOCTEXT("VerifySemicolonName", "Morph target name cannot contain ';'");
		return false;
	}

	if (SkeletalMesh->FindMorphTargetIndex(NewMorphName) != INDEX_NONE)
	{
		OutErrorMessage = LOCTEXT("VerifyDuplicateName", "Morph target already exists");
		return false;
	}

	return true;
}

void SRenameMorphTargetDialog::RenameAndClose()
{
	const FText NewNameText = NewMorphTargetNameTextBox->GetText();
	const FString NewMorphTargetName = NewNameText.ToString();
	if (NewMorphTargetName.Equals(MorphTargetName.ToString()))
	{
		CloseContainingWindow();
		return;
	}

	FText ErrorMessage;
	if (!OnVerifyNameChanged(NewNameText, ErrorMessage))
	{
		NewMorphTargetNameTextBox->SetError(ErrorMessage);
		return;
	}

	const FName NewMorphAttributeName(*NewMorphTargetName);
	if (!SkeletalMesh->GetPartial<FSkeletalMeshBuildData>().RenameMorphTarget(MorphTargetName, NewMorphAttributeName))
	{
		NewMorphTargetNameTextBox->SetError(LOCTEXT("VerifyBadName", "Bad name"));
		return;
	}

	CloseContainingWindow();
}

void SRenameMorphTargetDialog::OnRenameTextCommitted(const FText& InText, ETextCommit::Type InCommitType)
{
	if (InCommitType == ETextCommit::OnEnter)
	{
		RenameAndClose();
	}
}

FReply SRenameMorphTargetDialog::OnRenameClicked()
{
	RenameAndClose();

	return FReply::Handled();
}

FReply SRenameMorphTargetDialog::OnCancelClicked()
{
	CloseContainingWindow();

	return FReply::Handled();
}

void SRenameMorphTargetDialog::CloseContainingWindow()
{
	TSharedPtr<SWindow> CurrentWindow = FSlateApplication::Get().FindWidgetWindow( AsShared() );

	if (CurrentWindow.IsValid())
	{
		CurrentWindow->RequestDestroyWindow();
	}
}

#undef LOCTEXT_NAMESPACE
