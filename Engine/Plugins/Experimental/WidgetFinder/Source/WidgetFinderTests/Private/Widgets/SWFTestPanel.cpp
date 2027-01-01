// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Widgets/SWFTestPanel.h"
#include "Containers/Array.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Text/ITextDecorator.h"
#include "Framework/Text/RichTextLayoutMarshaller.h"
#include "Math/Color.h"
#include "Rendering/DrawElements.h"
#include "Styling/AppStyle.h"
#include "Types/ISlateMetaData.h"
#include "WFTags.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Images/SLayeredImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/Input/SSpinBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/STableRow.h"

namespace UE::WidgetFinderTests::Private
{
	/** Tagging is a post-construction step, the declarative syntax having no slot for metadata. */
	TSharedRef<SWidget> Tagged(TSharedRef<SWidget> Widget, FName Tag)
	{
		Widget->AddMetadata(MakeShared<FTagMetaData>(Tag));
		return Widget;
	}
}

void SWFTestPanel::Construct(const FArguments& InArgs)
{
	using namespace UE::WidgetFinderTests;
	using namespace UE::WidgetFinderTests::Private;

	ChildSlot
	[
		SAssignNew(Box, SVerticalBox)

		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Tagged(SNew(STextBlock)
				.Text(FText::FromString(TestLabelText)), TestTags::Label)
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Tagged(SAssignNew(Editable, SEditableTextBox)
				.Text(FText::FromString(TestEditableText)), TestTags::Editable)
		]

		// Left aligned, or the slot stretches a 16x16 icon across the whole panel width.
		+ SVerticalBox::Slot()
		.AutoHeight()
		.HAlign(HAlign_Left)
		[
			// One image covers four keys: the SImage extractor emits color, brushname, stylename and
			// stylesetname.
			Tagged(SAssignNew(Image, SImage)
				.Image(FAppStyle::Get().GetBrush(TestBrushStyleKey))
				.ColorAndOpacity(FLinearColor::Red), TestTags::Image)
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			// No text content, so STextBlock stays a single authored widget.
			Tagged(SNew(SButton)
				.ToolTipText(FText::FromString(TestTooltipText)), TestTags::Button)
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Tagged(SAssignNew(CheckBox, SCheckBox)
				.IsChecked(ECheckBoxState::Checked), TestTags::CheckBox)
		]

		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Tagged(SNew(SSpinBox<float>).Value(0.5f).Tag(TestTags::SlateSpinBox), TestTags::SpinBox)
		]

		// Filling, not auto-sized: a list with no height generates no rows.
		+ SVerticalBox::Slot()
		.FillHeight(1.0f)
		[
			Tagged(SAssignNew(ListView, SListView<TSharedPtr<FString>>)
				.ListItemsSource(&Rows)
				.OnGenerateRow(this, &SWFTestPanel::GenerateRow), TestTags::List)
		]

		// Last, so the sibling positions the relationship tests count are unchanged.
		+ SVerticalBox::Slot()
		.AutoHeight()
		.HAlign(HAlign_Left)
		[
			Tagged(SAssignNew(LayeredImage, SLayeredImage)
				.Image(FAppStyle::Get().GetBrush(TestBrushStyleKey)), TestTags::LayeredImage)
		]

		// After the layered image, so its addition shifts no sibling position the relationship tests count.
		+ SVerticalBox::Slot()
		.AutoHeight()
		.HAlign(HAlign_Left)
		[
			SNew(SBox)
			.Tag(TestTags::SlateBox)
			[
				Tagged(SAssignNew(Leaf, SWFTestLeaf).Tag(TestTags::SlateLeaf), TestTags::Leaf)
			]
		]

		// After the leaf, for the same reason.
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			// Rich text, whose markup is in its text and not on screen.
			Tagged(SAssignNew(MultiLineEditable, SMultiLineEditableTextBox)
				.Marshaller(FRichTextLayoutMarshaller::Create(TArray<TSharedRef<ITextDecorator>>(), &FAppStyle::Get())), TestTags::MultiLineEditable)
		]
	];

	// An overlay on the base image, so a brush field returns one key per layer. The brush is irrelevant here.
	LayeredImage->AddLayer(FAppStyle::Get().GetBrush(TestBrushStyleKey));

	// Tagged after the tree is built: the panel is the ignore-tag target, the box the anchor the relationship
	// queries walk from.
	AddMetadata(MakeShared<FTagMetaData>(TestTags::Panel));
	Box->AddMetadata(MakeShared<FTagMetaData>(TestTags::Box));
}

ECheckBoxState SWFTestPanel::GetCheckedState() const
{
	return CheckBox->GetCheckedState();
}

void SWFTestPanel::SetCheckedState(ECheckBoxState InState)
{
	CheckBox->SetIsChecked(InState);
}

FText SWFTestPanel::GetEditableText() const
{
	return Editable->GetText();
}

void SWFTestPanel::SetEditableText(TAttribute<FText> InText)
{
	Editable->SetText(MoveTemp(InText));
}

void SWFTestPanel::SetEditableIsPassword(bool bIsPassword)
{
	Editable->SetIsPassword(bIsPassword);
}

void SWFTestPanel::SetMultiLineEditableText(TAttribute<FText> InText)
{
	MultiLineEditable->SetText(MoveTemp(InText));
}

void SWFTestPanel::FocusMultiLineEditableText()
{
	FSlateApplication::Get().SetKeyboardFocus(MultiLineEditable);
}

void SWFTestPanel::FocusEditableText()
{
	FSlateApplication::Get().SetKeyboardFocus(Editable);
}

void SWFTestPanel::FocusEditableText(int32 UserIndex)
{
	FSlateApplication::Get().SetUserFocus(UserIndex, Editable);
}

bool SWFTestPanel::IsEditableTextFocused() const
{
	return Editable->HasKeyboardFocus();
}

void SWFTestPanel::AddRow(const FString& InText)
{
	Rows.Add(MakeShared<FString>(InText));
	ListView->RequestListRefresh();
}

void SWFTestPanel::RemoveLastRow()
{
	if (!Rows.IsEmpty())
	{
		Rows.Pop();
		ListView->RequestListRefresh();
	}
}

void SWFTestPanel::SetIgnoredByFinder(bool bIgnored)
{
	if (bIgnored)
	{
		if (!IgnoreTag.IsValid())
		{
			IgnoreTag = MakeShared<FTagMetaData>(UE::WidgetFinder::IgnoreWidgetTreeTag);
			AddMetadata(IgnoreTag.ToSharedRef());
		}
		return;
	}

	if (IgnoreTag.IsValid())
	{
		RemoveMetaData(IgnoreTag.ToSharedRef());
		IgnoreTag.Reset();
	}
}

const FSlateBrush* SWFTestPanel::GetImageBrush() const
{
	return Image->GetImage();
}

SWidget& SWFTestPanel::GetLeaf() const
{
	return *Leaf;
}

void SWFTestPanel::SetLeafEnabled(bool bEnabled)
{
	Leaf->SetEnabled(bEnabled);
}

void SWFTestPanel::SetLeafVisibility(EVisibility InVisibility)
{
	Leaf->SetVisibility(InVisibility);
}

void SWFTestLeaf::Construct(const FArguments& InArgs)
{
}

int32 SWFTestLeaf::OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect,
	FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const
{
	FSlateDrawElement::MakeBox(OutDrawElements, LayerId, AllottedGeometry.ToPaintGeometry(),
		FAppStyle::Get().GetBrush(TEXT("WhiteBrush")),
		ShouldBeEnabled(bParentEnabled) ? ESlateDrawEffect::None : ESlateDrawEffect::DisabledEffect);
	return LayerId;
}

FVector2D SWFTestLeaf::ComputeDesiredSize(float LayoutScaleMultiplier) const
{
	return FVector2D(16.0, 16.0);
}

TSharedRef<ITableRow> SWFTestPanel::GenerateRow(
	TSharedPtr<FString> Item, const TSharedRef<STableViewBase>& OwnerTable)
{
	using namespace UE::WidgetFinderTests;

	// Tagged on the row itself rather than its text, so tag(WFTestRow) counts rows one for one.
	const TSharedRef<STableRow<TSharedPtr<FString>>> Row =
		SNew(STableRow<TSharedPtr<FString>>, OwnerTable)
		[
			SNew(STextBlock).Text(FText::FromString(*Item))
		];
	Row->AddMetadata(MakeShared<FTagMetaData>(TestTags::Row));
	return Row;
}
