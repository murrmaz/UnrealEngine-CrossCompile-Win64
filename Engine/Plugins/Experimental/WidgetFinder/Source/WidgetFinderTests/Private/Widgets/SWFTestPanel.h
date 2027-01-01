// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Misc/Attribute.h"
#include "Styling/SlateTypes.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/Views/SListView.h"

class FTagMetaData;
class SCheckBox;
class SEditableTextBox;
class SImage;
class SLayeredImage;
class SMultiLineEditableTextBox;
class SVerticalBox;
struct FSlateBrush;

namespace UE::WidgetFinderTests
{
	/** Queries select by tag rather than by type or position, so a test survives the panel being re-laid out. */
	namespace TestTags
	{
		inline const FName Panel(TEXT("WFTestPanel"));
		inline const FName Box(TEXT("WFTestBox"));
		inline const FName Label(TEXT("WFTestLabel"));
		inline const FName Editable(TEXT("WFTestEditable"));
		inline const FName MultiLineEditable(TEXT("WFTestMultiLineEditable"));
		inline const FName Image(TEXT("WFTestImage"));
		inline const FName LayeredImage(TEXT("WFTestLayeredImage"));
		inline const FName Button(TEXT("WFTestButton"));
		inline const FName CheckBox(TEXT("WFTestCheckBox"));
		inline const FName SpinBox(TEXT("WFTestSpinBox"));
		inline const FName List(TEXT("WFTestList"));
		inline const FName Leaf(TEXT("WFTestLeaf"));

		/** Set with the .Tag() argument: on the box around the leaf, which has no other tag, and on the leaf. */
		inline const FName SlateBox(TEXT("WFTestSlateBox"));
		inline const FName SlateLeaf(TEXT("WFTestSlateLeaf"));

		/** Set with the .Tag() argument on the spin box, differing from its other tag by case only. */
		inline const FName SlateSpinBox(TEXT("WFTESTSPINBOX"));

		/** On each generated list row, so a wait can observe rows appearing and disappearing. */
		inline const FName Row(TEXT("WFTestRow"));
	}

	/** Window the tests host the panel in, and what every query scopes to. */
	inline const TCHAR* TestWindowTitle = TEXT("WidgetFinderTestWindow");

	/** Starting text of the label and the editable box, matched by text(). */
	inline const TCHAR* TestLabelText = TEXT("WFTestLabelText");
	inline const TCHAR* TestEditableText = TEXT("WFTestEditableText");

	/** Tooltip on the button, matched by tooltiptext(). */
	inline const TCHAR* TestTooltipText = TEXT("WFTestTooltipText");

	/** Style key the image's brush comes from, matched verbatim by stylename(). */
	inline const TCHAR* TestBrushStyleKey = TEXT("Icons.Search");
}

/**
 * A bare leaf that paints a box. Unlike the stock widgets, several of which override EnabledState to invalidate
 * (SButton, and in some streams SCompoundWidget, SPanel, SImage and STextBlock), it keeps SWidget's
 * EInvalidateWidgetReason::None, so SetEnabled on it sends no invalidation in any stream.
 */
class SWFTestLeaf : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SWFTestLeaf) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect,
		FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override;

protected:
	virtual FVector2D ComputeDesiredSize(float LayoutScaleMultiplier) const override;
};

/**
 * One widget of each searchable kind, individually tagged. No type appears twice, so one tag identifies one
 * widget, the generated list rows excepted.
 */
class SWFTestPanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SWFTestPanel) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	/** Focuses the editable box, so focused(true) has exactly one widget to find. */
	void FocusEditableText();

	/** Focuses the editable box for one Slate user, leaving the focus of the others. */
	void FocusEditableText(int32 UserIndex);

	ECheckBoxState GetCheckedState() const;

	/** SCheckBox::SetIsChecked on the check box, as code does, with no click. */
	void SetCheckedState(ECheckBoxState InState);

	FText GetEditableText() const;

	/** SEditableTextBox::SetText on the editable box, to bind its text. */
	void SetEditableText(TAttribute<FText> InText);

	/** SEditableTextBox::SetIsPassword on the editable box. */
	void SetEditableIsPassword(bool bIsPassword);

	/** SMultiLineEditableTextBox::SetText on the multi-line box, to bind its text. */
	void SetMultiLineEditableText(TAttribute<FText> InText);

	void FocusMultiLineEditableText();

	bool IsEditableTextFocused() const;

	/** Appends a row, which reaches the store as a tagged widget once generated. */
	void AddRow(const FString& InText);

	void RemoveLastRow();

	/** Adds or removes the finder's opt-out tag, excluding the panel and its subtree from the store. */
	void SetIgnoredByFinder(bool bIgnored);

	/** The image's brush, so a test derives its brushname expectation rather than hardcoding one. */
	const FSlateBrush* GetImageBrush() const;

	/** The leaf, to change what the panel has no function for. */
	SWidget& GetLeaf() const;

	/** SWidget::SetEnabled on the leaf, which sends no invalidation, unlike a visibility change. */
	void SetLeafEnabled(bool bEnabled);

	/** Hidden keeps the leaf laid out but stops it painting. */
	void SetLeafVisibility(EVisibility InVisibility);

private:
	TSharedRef<ITableRow> GenerateRow(TSharedPtr<FString> Item, const TSharedRef<STableViewBase>& OwnerTable);

	TSharedPtr<SVerticalBox> Box;
	TSharedPtr<SEditableTextBox> Editable;
	TSharedPtr<SMultiLineEditableTextBox> MultiLineEditable;
	TSharedPtr<SImage> Image;
	TSharedPtr<SWFTestLeaf> Leaf;
	TSharedPtr<SLayeredImage> LayeredImage;
	TSharedPtr<SCheckBox> CheckBox;
	TSharedPtr<SListView<TSharedPtr<FString>>> ListView;
	TArray<TSharedPtr<FString>> Rows;

	/** Held so SetIgnoredByFinder can hand the same instance back to SWidget::RemoveMetaData. */
	TSharedPtr<FTagMetaData> IgnoreTag;
};
