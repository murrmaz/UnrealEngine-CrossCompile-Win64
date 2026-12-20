// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialExpressionUMSLDetails.h"

#include "Brushes/SlateRoundedBoxBrush.h"
#include "DetailCategoryBuilder.h"
#include "DetailColumnSizeData.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "DragAndDrop/DecoratedDragDropOp.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/UserDefinedEnum.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "MaterialUMSLEditingLibrary.h"
#include "Materials/MaterialEnumeration.h"
#include "MaterialCache/MaterialCacheVirtualTextureTag.h"
#include "Materials/MaterialExpressionUMSL.h"
#include "Materials/MaterialExpressionUtils.h"
#include "PropertyCustomizationHelpers.h"
#include "RHIShaderPlatform.h"
#include "SceneTypes.h"
#include "ScopedTransaction.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/StyleColors.h"
#include "ThumbnailRendering/ThumbnailManager.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/Colors/SColorBlock.h"
#include "Widgets/Colors/SColorPicker.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/Input/SNumericEntryBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/SInlineEditableTextBlock.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "MaterialExpressionUMSLDetails"

namespace UE::MaterialExpressionUMSLDetails::Private
{

using FParameter = FMaterialExpressionUMSLParameter;

// Whether the list built from A shows B: the same parameters and groups in the same order, and for each parameter the
// fields its card chooses its rows from. The widgets of the rows read the other fields, so a change of those needs no
// rebuild, which would take the focus from the widget being edited.
static bool HaveSameLayout(TConstArrayView<FParameter> A, TConstArrayView<FParameter> B)
{
	if (A.Num() != B.Num())
	{
		return false;
	}
	for (int32 Index = 0; Index < A.Num(); ++Index)
	{
		const FParameter& First = A[Index];
		const FParameter& Second = B[Index];
		const bool bSameLayout = First.Name.IsEqual(Second.Name, ENameCase::CaseSensitive) && First.Group.IsEqual(Second.Group, ENameCase::CaseSensitive)
			&& First.Type == Second.Type && First.bUseCustomPrimitiveData == Second.bUseCustomPrimitiveData
			&& First.ControlType == Second.ControlType && First.Enumeration == Second.Enumeration;
		if (!bSameLayout)
		{
			return false;
		}
	}
	return true;
}

// Returns BaseName, or BaseName followed by the lowest number that makes it a name UMSL can give a new parameter.
static FName MakeUniqueParameterName(const UMaterialExpressionUMSL* UMSL, FName BaseName)
{
	FMaterialExpressionUMSLParameter Parameter;
	Parameter.Name = BaseName;
	for (int32 Suffix = 1; !UMSL->ValidateParameter(Parameter).IsEmpty() && Suffix < MAX_int16; ++Suffix)
	{
		Parameter.Name = FName(*FString::Printf(TEXT("%s%d"), *BaseName.ToString(), Suffix));
	}
	return Parameter.Name;
}

static const FSlateBrush* GetCardBrush(bool bGroupHeader)
{
	static const FSlateRoundedBoxBrush ParameterBrush(FStyleColors::Panel, 4.0f, FStyleColors::Recessed, 1.0f);
	static const FSlateRoundedBoxBrush GroupBrush(FStyleColors::Header, 4.0f, FStyleColors::Recessed, 1.0f);
	return bGroupHeader ? &GroupBrush : &ParameterBrush;
}

// Labels of the channels of vector and texture values.
static const TCHAR* const ChannelLabels[] = { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A") };

// The channel names of the parameter, by channel.
static FText FParameterChannelNames::* const ChannelNameMembers[] = { &FParameterChannelNames::R, &FParameterChannelNames::G, &FParameterChannelNames::B, &FParameterChannelNames::A };

// Whether the value comes from the custom primitive data rather than from material instances.
static bool UsesCustomPrimitiveData(const FParameter& Parameter)
{
	return Parameter.SupportsCustomPrimitiveData() && Parameter.bUseCustomPrimitiveData;
}

// Reads ScalarValue, or component Component of VectorValue when it isn't INDEX_NONE.
static float GetNumber(const FParameter& Parameter, int32 Component)
{
	return Component == INDEX_NONE ? Parameter.ScalarValue : Parameter.VectorValue.Component(Component);
}

static void SetNumber(FParameter& Parameter, int32 Component, float Value)
{
	(Component == INDEX_NONE ? Parameter.ScalarValue : Parameter.VectorValue.Component(Component)) = Value;
}

// Index of the parameter named Name in Parameters, or INDEX_NONE.
static int32 IndexOfParameter(TConstArrayView<FParameter> Parameters, FName Name)
{
	return Parameters.IndexOfByPredicate([Name](const FParameter& Parameter) { return Parameter.Name == Name; });
}

// Indices of the first and last parameters of Group in Parameters, or INDEX_NONE for both if none is in Group.
static void GetGroupBounds(TConstArrayView<FParameter> Parameters, FName Group, int32& OutFirst, int32& OutLast)
{
	OutFirst = Parameters.IndexOfByPredicate([Group](const FParameter& Parameter) { return Parameter.Group == Group; });
	OutLast = OutFirst;
	while (OutLast != INDEX_NONE && OutLast + 1 < Parameters.Num() && Parameters[OutLast + 1].Group == Group)
	{
		++OutLast;
	}
}

// Drags a parameter or a group by its handle. The decorator shows what is dragged and, over a valid target, the
// outcome of dropping there.
class FMaterialExpressionUMSLParameterDragDropOp : public FDecoratedDragDropOp
{
public:
	DRAG_DROP_OPERATOR_TYPE(FMaterialExpressionUMSLParameterDragDropOp, FDecoratedDragDropOp)

	// The expression whose parameter or group is dragged: it only moves within it.
	TWeakObjectPtr<const UMaterialExpressionUMSL> Expression;
	TSharedPtr<FMaterialExpressionUMSLParameterListItem> Item;
	FText Label;

	static TSharedRef<FMaterialExpressionUMSLParameterDragDropOp> New(const UMaterialExpressionUMSL* InExpression, const TSharedPtr<FMaterialExpressionUMSLParameterListItem>& InItem, const FText& InLabel)
	{
		TSharedRef<FMaterialExpressionUMSLParameterDragDropOp> Operation = MakeShared<FMaterialExpressionUMSLParameterDragDropOp>();
		Operation->Expression = InExpression;
		Operation->Item = InItem;
		Operation->Label = InLabel;
		Operation->MouseCursor = EMouseCursor::GrabHandClosed;
		Operation->SetupDefaults();
		Operation->Construct();
		return Operation;
	}

	void SetFeedback(const FText& Text, bool bValid)
	{
		CurrentHoverText = Text;
		CurrentIconBrush = FAppStyle::GetBrush(bValid ? "Graph.ConnectorFeedback.OK" : "Graph.ConnectorFeedback.Error");
	}

	virtual TSharedPtr<SWidget> GetDefaultDecorator() const override
	{
		return SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Left)
			[
				SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("Brushes.Header"))
				.Padding(FMargin(4.0f, 4.0f, 10.0f, 4.0f))
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(0.0f, 0.0f, 6.0f, 0.0f)
					[
						SNew(SImage)
						.Image(FCoreStyle::Get().GetBrush("VerticalBoxDragIndicatorShort"))
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(Label)
						.Font(FAppStyle::GetFontStyle("BoldFont"))
					]
				]
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Left)
			.Padding(0.0f, 2.0f, 0.0f, 0.0f)
			[
				SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("Graph.ConnectorFeedback.Border"))
				.Visibility(this, &FMaterialExpressionUMSLParameterDragDropOp::GetFeedbackVisibility)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(0.0f, 0.0f, 3.0f, 0.0f)
					[
						SNew(SImage)
						.Image(this, &FDecoratedDragDropOp::GetIcon)
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(this, &FDecoratedDragDropOp::GetHoverText)
					]
				]
			];
	}

private:
	EVisibility GetFeedbackVisibility() const
	{
		return CurrentHoverText.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
	}
};

// Dotted grip the user grabs to drag a parameter or a group, like the reorder handle of details panel array rows.
class SMaterialExpressionUMSLParameterDragHandle : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SMaterialExpressionUMSLParameterDragHandle)
		: _bTall(false)
	{}
		/** Whether to draw the long grip, spanning a parameter card, rather than the short one of a group header. */
		SLATE_ARGUMENT(bool, bTall)

		/** Creates the drag and drop operation when the user starts dragging. */
		SLATE_ARGUMENT(TFunction<TSharedRef<FDragDropOperation>()>, CreateOperation)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs)
	{
		CreateOperation = InArgs._CreateOperation;

		SetCursor(EMouseCursor::GrabHand);
		ChildSlot
		[
			SNew(SBox)
			.WidthOverride(16.0f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SImage)
				.Image(FCoreStyle::Get().GetBrush(InArgs._bTall ? "VerticalBoxDragIndicator" : "VerticalBoxDragIndicatorShort"))
			]
		];
	}

	virtual FReply OnMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override
	{
		if (MouseEvent.GetEffectingButton() == EKeys::LeftMouseButton)
		{
			return FReply::Handled().DetectDrag(SharedThis(this), EKeys::LeftMouseButton);
		}
		return FReply::Unhandled();
	}

	virtual FReply OnDragDetected(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override
	{
		return FReply::Handled().BeginDragDrop(CreateOperation());
	}

private:
	TFunction<TSharedRef<FDragDropOperation>()> CreateOperation;
};

// A row of the parameter list accepting drops: the top and bottom quarters target the gaps above and below the row,
// the middle targets the row itself. Paints the drop indicators of Details panel rows.
class SMaterialExpressionUMSLParameterRow : public SCompoundWidget
{
public:
	DECLARE_DELEGATE_RetVal_TwoParams(TOptional<EItemDropZone>, FOnCanAcceptDrop, const FDragDropEvent&, EItemDropZone);
	DECLARE_DELEGATE_RetVal_TwoParams(FReply, FOnAcceptDrop, const FDragDropEvent&, EItemDropZone);

	SLATE_BEGIN_ARGS(SMaterialExpressionUMSLParameterRow)
	{}
		SLATE_DEFAULT_SLOT(FArguments, Content)
		SLATE_ARGUMENT(FMargin, Padding)
		SLATE_EVENT(FOnCanAcceptDrop, OnCanAcceptDrop)
		SLATE_EVENT(FOnAcceptDrop, OnAcceptDrop)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs)
	{
		OnCanAcceptDropDelegate = InArgs._OnCanAcceptDrop;
		OnAcceptDropDelegate = InArgs._OnAcceptDrop;
		Style = &FAppStyle::Get().GetWidgetStyle<FTableRowStyle>("DetailsView.TreeView.TableRow");

		ChildSlot
		.Padding(InArgs._Padding)
		[
			InArgs._Content.Widget
		];
	}

	virtual void OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
	{
		UpdateDropZone(MyGeometry, DragDropEvent);
	}

	virtual FReply OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
	{
		UpdateDropZone(MyGeometry, DragDropEvent);
		return DropZone.IsSet() ? FReply::Handled() : FReply::Unhandled();
	}

	virtual void OnDragLeave(const FDragDropEvent& DragDropEvent) override
	{
		DropZone.Reset();
		if (TSharedPtr<FMaterialExpressionUMSLParameterDragDropOp> Operation = DragDropEvent.GetOperationAs<FMaterialExpressionUMSLParameterDragDropOp>())
		{
			Operation->SetFeedback(FText::GetEmpty(), false);
		}
	}

	virtual FReply OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
	{
		UpdateDropZone(MyGeometry, DragDropEvent);
		const TOptional<EItemDropZone> AcceptedZone = DropZone;
		DropZone.Reset();
		return AcceptedZone.IsSet() && OnAcceptDropDelegate.IsBound() ? OnAcceptDropDelegate.Execute(DragDropEvent, AcceptedZone.GetValue()) : FReply::Unhandled();
	}

	virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect, FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override
	{
		LayerId = SCompoundWidget::OnPaint(Args, AllottedGeometry, MyCullingRect, OutDrawElements, LayerId, InWidgetStyle, bParentEnabled);
		if (DropZone.IsSet())
		{
			const FSlateBrush* Brush = DropZone.GetValue() == EItemDropZone::AboveItem ? &Style->DropIndicator_Above
				: DropZone.GetValue() == EItemDropZone::BelowItem ? &Style->DropIndicator_Below
				: &Style->DropIndicator_Onto;
			FSlateDrawElement::MakeBox(OutDrawElements, ++LayerId, AllottedGeometry.ToPaintGeometry(), Brush, ESlateDrawEffect::None, Brush->GetTint(InWidgetStyle) * InWidgetStyle.GetColorAndOpacityTint());
		}
		return LayerId;
	}

private:
	void UpdateDropZone(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
	{
		const float PointerY = MyGeometry.AbsoluteToLocal(DragDropEvent.GetScreenSpacePosition()).Y;
		const float Height = MyGeometry.GetLocalSize().Y;
		const EItemDropZone Zone = PointerY < Height * 0.25f ? EItemDropZone::AboveItem : PointerY > Height * 0.75f ? EItemDropZone::BelowItem : EItemDropZone::OntoItem;
		DropZone = OnCanAcceptDropDelegate.IsBound() ? OnCanAcceptDropDelegate.Execute(DragDropEvent, Zone) : TOptional<EItemDropZone>();
	}

	FOnCanAcceptDrop OnCanAcceptDropDelegate;
	FOnAcceptDrop OnAcceptDropDelegate;
	const FTableRowStyle* Style = nullptr;
	TOptional<EItemDropZone> DropZone;
};

} // namespace UE::MaterialExpressionUMSLDetails::Private

void SMaterialExpressionUMSLParameters::Construct(const FArguments& InArgs, UMaterialExpressionUMSL* InExpression)
{
	Expression = InExpression;
	FCoreUObjectDelegates::OnObjectPropertyChanged.AddSP(this, &SMaterialExpressionUMSLParameters::OnObjectPropertyChanged);
	ColumnSizeData = MakeShared<FDetailColumnSizeData>();

	ChildSlot
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(4.0f, 4.0f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.FillWidth(1.0f)
			.VAlign(VAlign_Center)
			.Padding(0.0f, 0.0f, 6.0f, 0.0f)
			[
				SNew(SSearchBox)
				.HintText(LOCTEXT("SearchHint", "Search parameters"))
				.OnTextChanged_Lambda([this](const FText& NewText)
				{
					FilterText = NewText.ToString();
					RequestRebuild();
				})
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			[
				SNew(SButton)
				.OnClicked(this, &SMaterialExpressionUMSLParameters::OnAddParameter)
				.ToolTipText(LOCTEXT("AddParameterTooltip", "Adds a parameter. Choose its type afterwards."))
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(0.0f, 0.0f, 4.0f, 0.0f)
					[
						SNew(SImage)
						.Image(FAppStyle::GetBrush("Icons.Plus"))
						.ColorAndOpacity(FSlateColor::UseForeground())
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(LOCTEXT("AddParameter", "Add Parameter"))
					]
				]
			]
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(4.0f, 0.0f, 4.0f, 4.0f)
		[
			SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("RoundedError"))
			.Padding(8.0f, 6.0f)
			.Visibility_Lambda([this]()
			{
				return EditError.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
			})
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Text_Lambda([this]()
				{
					return EditError;
				})
			]
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		.HAlign(HAlign_Center)
		.Padding(0.0f, 16.0f)
		[
			SNew(STextBlock)
			.Text(LOCTEXT("NoParameters", "No parameters yet."))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.Visibility_Lambda([this]()
			{
				return RootItems.IsEmpty() && FilterText.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed;
			})
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			SAssignNew(RowsBox, SVerticalBox)
		]
	];

	Rebuild();
}

void SMaterialExpressionUMSLParameters::RequestRebuild()
{
	if (!bRebuildRequested)
	{
		bRebuildRequested = true;
		RegisterActiveTimer(0.0f, FWidgetActiveTimerDelegate::CreateSP(this, &SMaterialExpressionUMSLParameters::HandleRebuildTimer));
	}
}

EActiveTimerReturnType SMaterialExpressionUMSLParameters::HandleRebuildTimer(double InCurrentTime, float InDeltaTime)
{
	Rebuild();
	return EActiveTimerReturnType::Stop;
}

void SMaterialExpressionUMSLParameters::OnObjectPropertyChanged(UObject* Object, FPropertyChangedEvent& PropertyChangedEvent)
{
	// A rebuild replaces the widget under the cursor or with the focus, which loses the click or the edit: not when e.g.
	// only the code or a value changed.
	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	if (!UMSL || Object != UMSL || UE::MaterialExpressionUMSLDetails::Private::HaveSameLayout(UMSL->Parameters, BuiltParameters))
	{
		return;
	}
	RequestRebuild();
}

void SMaterialExpressionUMSLParameters::Rebuild()
{
	bRebuildRequested = false;
	RootItems.Reset();
	BuiltParameters.Reset();
	RowsBox->ClearChildren();

	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	if (!UMSL)
	{
		return;
	}
	BuiltParameters = UMSL->Parameters;

	TMap<FName, FItemPtr> Groups;
	for (const FMaterialExpressionUMSLParameter& Parameter : UMSL->Parameters)
	{
		if (!FilterText.IsEmpty() && !Parameter.Name.ToString().Contains(FilterText) && !Parameter.Group.ToString().Contains(FilterText))
		{
			continue;
		}

		FItemPtr Item = MakeShared<FMaterialExpressionUMSLParameterListItem>();
		Item->Group = Parameter.Group;
		Item->Parameter = Parameter.Name;
		if (Parameter.Group.IsNone())
		{
			RootItems.Add(Item);
			continue;
		}

		FItemPtr& GroupItem = Groups.FindOrAdd(Parameter.Group);
		if (!GroupItem)
		{
			GroupItem = MakeShared<FMaterialExpressionUMSLParameterListItem>();
			GroupItem->Group = Parameter.Group;
			RootItems.Add(GroupItem);
		}
		GroupItem->Children.Add(Item);
	}

	// Searching shows every match, even in collapsed groups.
	for (const FItemPtr& Item : RootItems)
	{
		RowsBox->AddSlot().AutoHeight()[ MakeRow(Item) ];
		if (Item->IsGroup() && (!FilterText.IsEmpty() || !CollapsedGroups.Contains(Item->Group)))
		{
			for (const FItemPtr& Child : Item->Children)
			{
				RowsBox->AddSlot().AutoHeight()[ MakeRow(Child) ];
			}
		}
	}
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeRow(const FItemPtr& Item)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	return SNew(SMaterialExpressionUMSLParameterRow)
		// Parameters of a group are indented under its header, handle included.
		.Padding(FMargin(!Item->IsGroup() && !Item->Group.IsNone() ? 20.0f : 4.0f, 3.0f, 4.0f, 3.0f))
		.OnCanAcceptDrop_Lambda([this, Item](const FDragDropEvent& DragDropEvent, EItemDropZone DropZone)
		{
			return OnCanAcceptDrop(DragDropEvent, DropZone, Item);
		})
		.OnAcceptDrop_Lambda([this, Item](const FDragDropEvent& DragDropEvent, EItemDropZone DropZone)
		{
			return OnAcceptDrop(DragDropEvent, DropZone, Item);
		})
		[
			Item->IsGroup() ? MakeGroupHeader(Item) : MakeParameterCard(Item)
		];
}

void SMaterialExpressionUMSLParameters::ToggleGroupExpansion(FName Group)
{
	if (CollapsedGroups.Remove(Group) == 0)
	{
		CollapsedGroups.Add(Group);
	}
	RequestRebuild();
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeGroupHeader(const FItemPtr& Item)
{
	const FName GroupName = Item->Group;
	const bool bExpanded = !FilterText.IsEmpty() || !CollapsedGroups.Contains(GroupName);

	return SNew(SBorder)
		.BorderImage(UE::MaterialExpressionUMSLDetails::Private::GetCardBrush(true))
		.Padding(FMargin(2.0f, 0.0f, 8.0f, 0.0f))
		[
			SNew(SBox)
			.MinDesiredHeight(26.0f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					MakeDragHandle(Item, false)
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SButton)
					.ButtonStyle(FAppStyle::Get(), "NoBorder")
					.ContentPadding(0.0f)
					.ClickMethod(EButtonClickMethod::MouseDown)
					.OnClicked_Lambda([this, GroupName]()
					{
						ToggleGroupExpansion(GroupName);
						return FReply::Handled();
					})
					[
						SNew(SImage)
						.Image(FAppStyle::GetBrush(bExpanded ? "TreeArrow_Expanded" : "TreeArrow_Collapsed"))
						.ColorAndOpacity(FSlateColor::UseForeground())
					]
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(2.0f, 0.0f, 4.0f, 0.0f)
				[
					SNew(SImage)
					.Image(FAppStyle::GetBrush(bExpanded ? "Icons.FolderOpen" : "Icons.FolderClosed"))
					.ColorAndOpacity(FSlateColor::UseForeground())
				]
				+ SHorizontalBox::Slot()
				.FillWidth(1.0f)
				.VAlign(VAlign_Center)
				[
					SNew(SInlineEditableTextBlock)
					.Text(FText::FromName(GroupName))
					.Font(IDetailLayoutBuilder::GetDetailFontBold())
					.ToolTipText(LOCTEXT("GroupNameTooltip", "Material instances list the parameters of the group under this name. Double-click to rename the group."))
					.OnTextCommitted_Lambda([this, GroupName](const FText& NewName, ETextCommit::Type CommitType)
					{
						RenameGroup(GroupName, NewName);
					})
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(FText::AsNumber(Item->Children.Num()))
					.Font(IDetailLayoutBuilder::GetDetailFont())
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				]
			]
		];
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeFieldRow(const FText& Label, const FText& ToolTip, const TSharedRef<SWidget>& ValueWidget, const TSharedPtr<SWidget>& TrailingWidget)
{
	TSharedRef<SHorizontalBox> ValueColumn = SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.FillWidth(1.0f)
		.VAlign(VAlign_Center)
		.Padding(FMargin(12.0f, 0.0f, 2.0f, 0.0f))
		[
			ValueWidget
		];
	if (TrailingWidget)
	{
		ValueColumn->AddSlot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(FMargin(0.0f, 0.0f, 2.0f, 0.0f))
		[
			TrailingWidget.ToSharedRef()
		];
	}

	// Mirrors the rows of the Details panel and of the material Parameters overview: 26 pixel rows on grid lines, split
	// in name and value columns that resize together. The card paints the background, so rounded corners aren't covered.
	return SNew(SBox)
		.MinDesiredHeight(26.0f)
		[
			SNew(SSplitter)
			.Style(FAppStyle::Get(), "DetailsView.Splitter")
			.PhysicalSplitterHandleSize(1.0f)
			.HitDetectionSplitterHandleSize(5.0f)
			+ SSplitter::Slot()
			.Value(ColumnSizeData->GetNameColumnWidth())
			.OnSlotResized(ColumnSizeData->GetOnNameColumnResized())
			[
				SNew(SBox)
				.Padding(FMargin(4.0f, 2.0f))
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(Label)
					.ToolTipText(ToolTip)
					.Font(IDetailLayoutBuilder::GetDetailFont())
				]
			]
			+ SSplitter::Slot()
			.Value(ColumnSizeData->GetValueColumnWidth())
			.OnSlotResized(ColumnSizeData->GetOnValueColumnResized())
			[
				ValueColumn
			]
		];
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeParameterCard(const FItemPtr& Item)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	const FName Name = Item->Parameter;
	const FParameter* Parameter = FindParameter(Name);
	if (!Parameter)
	{
		return SNullWidget::NullWidget;
	}

	TSharedRef<SWidget> DeleteButton = SNew(SButton)
		.ButtonStyle(FAppStyle::Get(), "SimpleButton")
		.ContentPadding(0.0f)
		.ToolTipText(LOCTEXT("DeleteParameterTooltip", "Deletes this parameter."))
		.OnClicked(this, &SMaterialExpressionUMSLParameters::OnRemoveParameter, Name)
		[
			SNew(SImage)
			.Image(FAppStyle::GetBrush("Icons.Delete"))
			.ColorAndOpacity(FSlateColor::UseForeground())
		];

	// Rows shows the fields that define the parameter, MoreRows the ones most parameters leave at their defaults, when
	// the card is expanded.
	TSharedRef<SVerticalBox> Rows = SNew(SVerticalBox);
	TSharedRef<SVerticalBox> MoreRows = SNew(SVerticalBox);
	auto AddRow = [&Rows, &MoreRows](const TSharedRef<SWidget>& Row, bool bMore)
	{
		const TSharedRef<SVerticalBox>& Box = bMore ? MoreRows : Rows;
		if (bMore || Box->NumSlots() > 0)
		{
			Box->AddSlot()
			.AutoHeight()
			[
				SNew(SImage)
				.Image(FAppStyle::GetBrush("DetailsView.GridLine"))
				.DesiredSizeOverride(FVector2D(1.0f, 1.0f))
			];
		}
		Box->AddSlot()
		.AutoHeight()
		[
			Row
		];
	};

	// The card is rebuilt when the parameter changes, so its rows can depend on the type and the other fields, like the
	// edit conditions of the details of parameter expressions.
	using EType = EMaterialExpressionUMSLParameterType;
	const FParameter& P = *Parameter;
	auto AddField = [this, &AddRow](const FText& Label, const FText& ToolTip, const TSharedRef<SWidget>& Widget)
	{
		AddRow(MakeFieldRow(Label, ToolTip, Widget), false);
	};
	auto AddMoreField = [this, &AddRow](const FText& Label, const FText& ToolTip, const TSharedRef<SWidget>& Widget)
	{
		AddRow(MakeFieldRow(Label, ToolTip, Widget), true);
	};

	AddRow(MakeFieldRow(LOCTEXT("Name", "Name"), LOCTEXT("NameTooltip", "Name of the material parameter, and identifier the code reads its value by."), MakeNameWidget(Name), DeleteButton), false);
	AddField(LOCTEXT("Type", "Type"), LOCTEXT("TypeTooltip", "Type of the value the code reads."), MakeTypeWidget(Name));
	AddMoreField(LOCTEXT("Description", "Description"), LOCTEXT("DescriptionTooltip", "Description material instances show for the parameter."), MakeTextWidget(Name,
		[](const FParameter& Edited) { return FText::FromString(Edited.Description); },
		[](FParameter& Edited, const FText& Text) { Edited.Description = Text.ToString(); },
		FText::GetEmpty(), true));
	if (P.Type == EType::Bool)
	{
		AddField(LOCTEXT("Static", "Static"), LOCTEXT("StaticTooltip", "Whether the bool is a static switch, resolved when the material compiles, rather than a dynamic one."), MakeBoolWidget(Name, &FParameter::bStatic));
	}

	// The custom primitive data, not material instances, sets the value of a parameter read from it, so its fields show
	// instead of the default value.
	if (UsesCustomPrimitiveData(P))
	{
		const int32 NumFloats = P.Type == EType::Float ? 1 : 4;
		AddField(LOCTEXT("UseCustomPrimitiveData", "Use Custom Primitive Data"), LOCTEXT("UseCustomPrimitiveDataTooltip", "Whether the value is read from the custom primitive data of the primitive, rather than set by material instances."), MakeBoolWidget(Name, &FParameter::bUseCustomPrimitiveData));
		AddField(LOCTEXT("PrimitiveDataIndex", "Primitive Data Index"), LOCTEXT("PrimitiveDataIndexTooltip", "Index of the custom primitive data float the value is read from, followed by the next ones for vectors."), MakeIntWidget(Name,
			[](const FParameter& Edited) { return (int32)Edited.PrimitiveDataIndex; },
			[](FParameter& Edited, int32 Value) { Edited.PrimitiveDataIndex = (uint8)Value; },
			0, FCustomPrimitiveData::NumCustomPrimitiveDataFloats - NumFloats));
	}
	else
	{
		AddField(LOCTEXT("DefaultValue", "Default Value"), LOCTEXT("DefaultValueTooltip", "Value of the parameter in the material, which material instances can override."), MakeDefaultValueWidget(Name));
	}

	switch (P.Type)
	{
		case EType::Font:
			AddMoreField(LOCTEXT("FontPage", "Font Page"), LOCTEXT("FontPageTooltip", "Page of the font the code samples."), MakeIntWidget(Name,
				[](const FParameter& Edited) { return Edited.FontPage; },
				[](FParameter& Edited, int32 Value) { Edited.FontPage = Value; },
				0, MAX_int32));
			break;

		case EType::CurveAtlasRow:
			AddField(LOCTEXT("Atlas", "Atlas"), LOCTEXT("AtlasTooltip", "Curve atlas whose row the parameter selects."), MakeObjectWidget(Name, UCurveLinearColorAtlas::StaticClass(),
				[](const FParameter& Edited) -> UObject* { return Edited.Atlas; },
				[](FParameter& Edited, UObject* Object)
				{
					Edited.Atlas = Cast<UCurveLinearColorAtlas>(Object);
					// A curve not in the new atlas wouldn't select a row of it.
					if (Edited.Atlas && Edited.Curve && !Edited.Atlas->GetGradientCurves().Contains(Edited.Curve))
					{
						Edited.Curve = nullptr;
					}
				}));
			AddField(LOCTEXT("Curve", "Curve"), LOCTEXT("CurveTooltip", "Curve of the atlas whose row is the value of the parameter."), MakeObjectWidget(Name, UCurveLinearColor::StaticClass(),
				[](const FParameter& Edited) -> UObject* { return Edited.Curve; },
				[](FParameter& Edited, UObject* Object) { Edited.Curve = Cast<UCurveLinearColor>(Object); },
				// The asset picker keeps the filter, and may outlive the list.
				[WeakThis = TWeakPtr<SMaterialExpressionUMSLParameters>(SharedThis(this)), Name](const FAssetData& AssetData)
				{
					// Only the curves of the atlas can be chosen.
					const TSharedPtr<SMaterialExpressionUMSLParameters> This = WeakThis.Pin();
					const FParameter* Edited = This ? This->FindParameter(Name) : nullptr;
					return !Edited || !Edited->Atlas || !Edited->Atlas->GetGradientCurves().ContainsByPredicate([&AssetData](const TObjectPtr<UCurveLinearColor>& Curve)
					{
						return Curve && FSoftObjectPath(Curve) == AssetData.GetSoftObjectPath();
					});
				}));
			break;

		default:
			break;
	}

	if (P.IsTexture())
	{
		const UEnum* SamplerTypeEnum = StaticEnum<EMaterialSamplerType>();
		AddField(LOCTEXT("SamplerType", "Sampler Type"), LOCTEXT("SamplerTypeTooltip", "How the code samples the texture, which must suit it: one that doesn't is replaced by the sampler type of the texture."), MakeEnumWidget(Name, SamplerTypeEnum,
			[](const FParameter& Edited) { return (int64)Edited.SamplerType; },
			[](FParameter& Edited, int64 Value) { Edited.SamplerType = (EMaterialSamplerType)Value; },
			[this, Name](int64 Value)
			{
				if (Value == SAMPLERTYPE_MAX)
				{
					return false;
				}

				// The sampler types that suit the texture. Without one, virtual textures take virtual sampler types, like on
				// texture parameter expressions.
				const FParameter* Edited = FindParameter(Name);
				const EMaterialSamplerType SamplerType = (EMaterialSamplerType)Value;
				if (const UTexture* Texture = Edited ? Cast<UTexture>(Edited->ObjectValue.Get()) : nullptr)
				{
					FString SamplerError;
					return MaterialExpressionUtils::VerifySamplerType(GMaxRHIShaderPlatform, nullptr, Texture, SamplerType, SamplerError);
				}
				return IsVirtualSamplerType(SamplerType) == (Edited && Edited->Type == EMaterialExpressionUMSLParameterType::VirtualTexture);
			}));
	}

	if (P.SupportsPrecision())
	{
		AddMoreField(LOCTEXT("Precision", "Precision"), LOCTEXT("PrecisionTooltip", "Precision of the value the code reads. Requires a platform with half precision support."), MakeEnumWidget(Name, StaticEnum<EMaterialExpressionPrecision>(),
			[](const FParameter& Edited) { return (int64)Edited.Precision; },
			[](FParameter& Edited, int64 Value) { Edited.Precision = (EMaterialExpressionPrecision)Value; }));
	}

	// UI: how material instances edit the value.
	if (P.Type == EType::Float && !UsesCustomPrimitiveData(P))
	{
		AddMoreField(LOCTEXT("ControlType", "Control Type"), LOCTEXT("ControlTypeTooltip", "Widget material instances edit the value with."), MakeEnumWidget(Name, StaticEnum<EMaterialScalarParameterControlType>(),
			[](const FParameter& Edited) { return (int64)Edited.ControlType; },
			[](FParameter& Edited, int64 Value) { Edited.ControlType = (EMaterialScalarParameterControlType)Value; }));
		switch (P.ControlType)
		{
			case EMaterialScalarParameterControlType::Numeric:
				AddMoreField(LOCTEXT("SliderMin", "Slider Min"), LOCTEXT("SliderMinTooltip", "Lower bound of the slider material instances edit the value with, used when Slider Max is greater."), MakeFloatFieldWidget(Name, &FParameter::SliderMin));
				AddMoreField(LOCTEXT("SliderMax", "Slider Max"), LOCTEXT("SliderMaxTooltip", "Upper bound of the slider material instances edit the value with, used when greater than Slider Min."), MakeFloatFieldWidget(Name, &FParameter::SliderMax));
				break;

			case EMaterialScalarParameterControlType::Enumeration:
				AddMoreField(LOCTEXT("Enumeration", "Enumeration"), LOCTEXT("EnumerationTooltip", "Enum, or material enumeration provider, whose entries the value takes."), MakeObjectWidget(Name, UObject::StaticClass(),
					[](const FParameter& Edited) { return Edited.Enumeration.Get(); },
					[](FParameter& Edited, UObject* Object)
					{
						// A new enumeration names its enum anew.
						Edited.Enumeration = Object;
						Edited.EnumerationName = FParameter::MakeEnumerationName(Object);
					},
					[](const FAssetData& AssetData)
					{
						const UClass* Class = AssetData.GetClass();
						return !Class || !(Class->IsChildOf(UEnum::StaticClass()) || Class->ImplementsInterface(UMaterialEnumerationProvider::StaticClass()));
					}));
				AddMoreField(LOCTEXT("EnumerationName", "UMSL Name"), LOCTEXT("EnumerationNameTooltip", "Name of the enum the code reads the value as, whose values are the entries of the enumeration, e.g. EWeather in 'Weather == EWeather::Rain'. Made from the name of the enumeration when it is set."), MakeTextWidget(Name,
					[](const FParameter& Edited) { return FText::FromString(Edited.EnumerationName); },
					[](FParameter& Edited, const FText& Text) { Edited.EnumerationName = Text.ToString().TrimStartAndEnd(); },
					FText::FromString(FParameter::MakeEnumerationName(P.Enumeration))));
				break;

			case EMaterialScalarParameterControlType::EnumerationIndex:
				AddMoreField(LOCTEXT("EnumerationIndex", "Enumeration Index"), LOCTEXT("EnumerationIndexTooltip", "Index of the enumeration in the enumeration objects of material instances."), MakeIntWidget(Name,
					[](const FParameter& Edited) { return (int32)Edited.EnumerationIndex; },
					[](FParameter& Edited, int32 Value) { Edited.EnumerationIndex = (uint8)Value; },
					0, MAX_uint8));
				break;
		}
	}

	if (P.SupportsChannelNames())
	{
		const int32 NumChannels = P.IsTexture() ? 4 : P.GetNumFloatComponents();
		for (int32 Channel = 0; Channel < NumChannels; ++Channel)
		{
			FText FParameterChannelNames::* Member = ChannelNameMembers[Channel];
			AddMoreField(FText::Format(LOCTEXT("ChannelName", "{0} Channel Name"), FText::FromString(ChannelLabels[Channel])), LOCTEXT("ChannelNameTooltip", "Name material instances show for the channel, which the code can also read it by, e.g. Color.Hue for Color.r. Letters, digits and underscores, not a swizzle like x or rg."), MakeTextWidget(Name,
				[Member](const FParameter& Edited) { return Edited.ChannelNames.*Member; },
				[Member](FParameter& Edited, const FText& Text) { Edited.ChannelNames.*Member = Text; },
				FText::FromString(ChannelLabels[Channel])));
		}
	}

	if (P.Type == EType::Bool)
	{
		AddMoreField(LOCTEXT("TrueLabel", "True Label"), LOCTEXT("TrueLabelTooltip", "Label material instances show for the true value."), MakeTextWidget(Name,
			[](const FParameter& Edited) { return FText::FromString(Edited.TrueLabel); },
			[](FParameter& Edited, const FText& Text) { Edited.TrueLabel = Text.ToString(); },
			LOCTEXT("TrueHint", "True")));
		AddMoreField(LOCTEXT("FalseLabel", "False Label"), LOCTEXT("FalseLabelTooltip", "Label material instances show for the false value."), MakeTextWidget(Name,
			[](const FParameter& Edited) { return FText::FromString(Edited.FalseLabel); },
			[](FParameter& Edited, const FText& Text) { Edited.FalseLabel = Text.ToString(); },
			LOCTEXT("FalseHint", "False")));
	}

	// When used, the custom primitive data fields show in place of the default value.
	if (P.SupportsCustomPrimitiveData() && !UsesCustomPrimitiveData(P))
	{
		AddMoreField(LOCTEXT("UseCustomPrimitiveData", "Use Custom Primitive Data"), LOCTEXT("UseCustomPrimitiveDataTooltip", "Whether the value is read from the custom primitive data of the primitive, rather than set by material instances."), MakeBoolWidget(Name, &FParameter::bUseCustomPrimitiveData));
	}

	TSharedRef<SVerticalBox> Content = SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Rows
		];
	if (MoreRows->NumSlots() > 0)
	{
		Content->AddSlot()
		.AutoHeight()
		[
			SNew(SBox)
			.Visibility_Lambda([this, Name]()
			{
				return ExpandedParameters.Contains(Name) ? EVisibility::Visible : EVisibility::Collapsed;
			})
			[
				MoreRows
			]
		];
		Content->AddSlot()
		.AutoHeight()
		[
			MakeExpandButton(Name)
		];
	}

	return SNew(SBorder)
		.BorderImage(GetCardBrush(false))
		.Padding(FMargin(2.0f, 2.0f, 4.0f, 2.0f))
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			[
				MakeDragHandle(Item, true)
			]
			+ SHorizontalBox::Slot()
			.FillWidth(1.0f)
			[
				Content
			]
		];
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeExpandButton(FName Name)
{
	// A thin bar with a chevron, like the advanced section of Details panel categories.
	TSharedPtr<SButton> Button;
	SAssignNew(Button, SButton)
		.ButtonStyle(FAppStyle::Get(), "NoBorder")
		.HAlign(HAlign_Center)
		.ContentPadding(FMargin(0.0f, 1.0f))
		.ToolTipText_Lambda([this, Name]()
		{
			return ExpandedParameters.Contains(Name)
				? LOCTEXT("CollapseParameterTooltip", "Hides the other properties of the parameter.")
				: LOCTEXT("ExpandParameterTooltip", "Shows the other properties of the parameter.");
		})
		.OnClicked_Lambda([this, Name]()
		{
			if (ExpandedParameters.Remove(Name) == 0)
			{
				ExpandedParameters.Add(Name);
			}
			return FReply::Handled();
		});

	Button->SetContent(SNew(SImage)
		.Image_Lambda([this, Name, WeakButton = TWeakPtr<SButton>(Button)]()
		{
			const TSharedPtr<SButton> Pinned = WeakButton.Pin();
			const bool bHovered = Pinned && Pinned->IsHovered();
			if (ExpandedParameters.Contains(Name))
			{
				return FAppStyle::GetBrush(bHovered ? "DetailsView.PulldownArrow.Up.Hovered" : "DetailsView.PulldownArrow.Up");
			}
			return FAppStyle::GetBrush(bHovered ? "DetailsView.PulldownArrow.Down.Hovered" : "DetailsView.PulldownArrow.Down");
		}));
	return Button.ToSharedRef();
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeNameWidget(FName Name)
{
	// The box, once made, for its handlers.
	const TSharedRef<TWeakPtr<SEditableTextBox>> WeakTextBox = MakeShared<TWeakPtr<SEditableTextBox>>();
	const TSharedRef<SEditableTextBox> TextBox = SNew(SEditableTextBox)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.Text(FText::FromName(Name))
		.OnVerifyTextChanged_Lambda([this, Name](const FText& NewText, FText& OutError)
		{
			const UMaterialExpressionUMSL* UMSL = Expression.Get();
			const int32 Index = UMSL ? UMSL->FindParameterIndex(Name) : INDEX_NONE;
			if (Index == INDEX_NONE)
			{
				return true;
			}
			FMaterialExpressionUMSLParameter Renamed = UMSL->Parameters[Index];
			Renamed.Name = FName(*NewText.ToString().TrimStartAndEnd());
			OutError = FText::FromString(UMSL->ValidateParameter(Renamed, Index));
			return OutError.IsEmpty();
		})
		.OnTextCommitted_Lambda([this, Name, WeakTextBox](const FText& NewText, ETextCommit::Type CommitType)
		{
			// A rejected name doesn't stay in the box.
			const FName NewName(*NewText.ToString().TrimStartAndEnd());
			const TSharedPtr<SEditableTextBox> PinnedTextBox = WeakTextBox->Pin();
			if (!EditParameter(Name, [NewName](FMaterialExpressionUMSLParameter& Parameter) { Parameter.Name = NewName; }) && PinnedTextBox)
			{
				PinnedTextBox->SetText(FText::FromName(Name));
			}
		});
	*WeakTextBox = TextBox;
	return TextBox;
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeTypeWidget(FName Name)
{
	const UEnum* TypeEnum = StaticEnum<EMaterialExpressionUMSLParameterType>();
	return SNew(SComboButton)
		.ButtonContent()
		[
			SNew(STextBlock)
			.Font(IDetailLayoutBuilder::GetDetailFont())
			.Text_Lambda([this, Name, TypeEnum]()
			{
				const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
				return Parameter ? TypeEnum->GetDisplayNameTextByValue((int64)Parameter->Type) : FText::GetEmpty();
			})
		]
		.OnGetMenuContent_Lambda([this, Name, TypeEnum]()
		{
			FMenuBuilder MenuBuilder(true, nullptr);
			// The last entry is the hidden _MAX value.
			for (int32 Index = 0; Index < TypeEnum->NumEnums() - 1; ++Index)
			{
				const EMaterialExpressionUMSLParameterType NewType = (EMaterialExpressionUMSLParameterType)TypeEnum->GetValueByIndex(Index);
				MenuBuilder.AddMenuEntry(TypeEnum->GetDisplayNameTextByIndex(Index), TypeEnum->GetToolTipTextByIndex(Index), FSlateIcon(), FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name, NewType]()
				{
					EditParameter(Name, [NewType](FMaterialExpressionUMSLParameter& Parameter)
					{
						// An asset of the former type wouldn't be of the new one. The curve of a former curve atlas row
						// is dropped too: no other type shows it, and it may leave its atlas meanwhile.
						if (Parameter.Type != NewType)
						{
							Parameter.Type = NewType;
							Parameter.ObjectValue = nullptr;
							Parameter.Atlas = nullptr;
							Parameter.Curve = nullptr;
						}
					});
				})));
			}
			return MenuBuilder.MakeWidget();
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeBoolWidget(FName Name, bool FMaterialExpressionUMSLParameter::* Member)
{
	return SNew(SCheckBox)
		.IsChecked_Lambda([this, Name, Member]()
		{
			const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
			return Parameter && Parameter->*Member ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		})
		.OnCheckStateChanged_Lambda([this, Name, Member](ECheckBoxState NewState)
		{
			EditParameter(Name, [Member, NewState](FMaterialExpressionUMSLParameter& Parameter) { Parameter.*Member = NewState == ECheckBoxState::Checked; });
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeDefaultValueWidget(FName Name)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;
	using EType = EMaterialExpressionUMSLParameterType;

	const FParameter* Parameter = FindParameter(Name);
	if (!Parameter)
	{
		return SNullWidget::NullWidget;
	}

	const int32 NumComponents = Parameter->GetNumFloatComponents();
	if (NumComponents == 1)
	{
		UObject* Enumeration = Parameter->ControlType == EMaterialScalarParameterControlType::Enumeration ? Parameter->Enumeration.Get() : nullptr;
		return Enumeration ? MakeEnumerationValueWidget(Name, Enumeration) : MakeNumberWidget(Name, INDEX_NONE);
	}
	if (NumComponents > 1)
	{
		TSharedRef<SHorizontalBox> Components = SNew(SHorizontalBox);
		for (int32 Component = 0; Component < NumComponents; ++Component)
		{
			Components->AddSlot()
			.FillWidth(1.0f)
			.Padding(FMargin(0.0f, 0.0f, 2.0f, 0.0f))
			[
				MakeNumberWidget(Name, Component)
			];
		}
		if (NumComponents >= 3)
		{
			Components->AddSlot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(FMargin(2.0f, 0.0f, 0.0f, 0.0f))
			[
				MakeColorWidget(Name)
			];
		}
		return Components;
	}
	if (const int32 NumDoubleComponents = Parameter->GetNumDoubleComponents())
	{
		TSharedRef<SHorizontalBox> Components = SNew(SHorizontalBox);
		for (int32 Component = 0; Component < NumDoubleComponents; ++Component)
		{
			Components->AddSlot()
			.FillWidth(1.0f)
			.Padding(FMargin(0.0f, 0.0f, 2.0f, 0.0f))
			[
				MakeDoubleWidget(Name, Component)
			];
		}
		return Components;
	}

	switch (Parameter->Type)
	{
		case EType::Bool:
			return MakeBoolWidget(Name, &FParameter::bBoolValue);

		case EType::ChannelMask:
			return MakeEnumWidget(Name, StaticEnum<EChannelMaskParameterColor::Type>(),
				[](const FParameter& Edited) { return (int64)Edited.MaskChannel; },
				[](FParameter& Edited, int64 Value) { Edited.MaskChannel = (EChannelMaskParameterColor::Type)Value; });

		case EType::ComponentMask:
		{
			TSharedRef<SHorizontalBox> Components = SNew(SHorizontalBox);
			bool FParameter::* const Members[] = { &FParameter::bComponentMaskR, &FParameter::bComponentMaskG, &FParameter::bComponentMaskB, &FParameter::bComponentMaskA };
			for (int32 Component = 0; Component < UE_ARRAY_COUNT(Members); ++Component)
			{
				Components->AddSlot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(FMargin(0.0f, 0.0f, 8.0f, 0.0f))
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					[
						MakeBoolWidget(Name, Members[Component])
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(FMargin(2.0f, 0.0f, 0.0f, 0.0f))
					[
						SNew(STextBlock)
						.Font(IDetailLayoutBuilder::GetDetailFont())
						.Text(FText::FromString(ChannelLabels[Component]))
					]
				];
			}
			return Components;
		}

		case EType::CurveAtlasRow:
		{
			// The row of the curve, which the atlas and the curve fields choose.
			return SNew(STextBlock)
				.Font(IDetailLayoutBuilder::GetDetailFont())
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text_Lambda([this, Name]()
				{
					const FParameter* Edited = FindParameter(Name);
					int32 Row = INDEX_NONE;
					if (Edited && Edited->Atlas && Edited->Curve && Edited->Atlas->GetEditorCurveIndex(Edited->Curve, Row))
					{
						return FText::Format(LOCTEXT("CurveRow", "Row {0} of the atlas"), Row);
					}
					return LOCTEXT("NoCurveRow", "Choose an atlas and one of its curves");
				});
		}

		default:
			return MakeObjectWidget(Name, Parameter->GetObjectValueClass(),
				[](const FParameter& Edited) { return Edited.ObjectValue.Get(); },
				[](FParameter& Edited, UObject* Object) { Edited.ObjectValue = Object; },
				// The asset picker keeps the filter, and may outlive the list.
				[WeakThis = TWeakPtr<SMaterialExpressionUMSLParameters>(SharedThis(this)), Name](const FAssetData& AssetData)
				{
					// Texture2D and VirtualTexture parameters take textures that stream as virtual textures or not.
					const TSharedPtr<SMaterialExpressionUMSLParameters> This = WeakThis.Pin();
					const FParameter* Edited = This ? This->FindParameter(Name) : nullptr;
					if (!Edited || (Edited->Type != EType::Texture2D && Edited->Type != EType::VirtualTexture))
					{
						return false;
					}
					bool bVirtual = false;
					AssetData.GetTagValue<bool>("VirtualTextureStreaming", bVirtual);
					return Edited->Type == EType::VirtualTexture && !bVirtual;
				});
	}
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeNumberWidget(FName Name, int32 Component)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	// While the user drags the value, it is shown but not applied: applying it would recompile the material each frame.
	TSharedRef<TOptional<float>> DraggedValue = MakeShared<TOptional<float>>();
	static const FLinearColor ComponentColors[] = { FLinearColor::Red, FLinearColor::Green, FLinearColor::Blue, FLinearColor::White };

	return SNew(SNumericEntryBox<float>)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.AllowSpin(true)
		// Unbounded, like material parameter values, but for the slider of a scalar given a range.
		.MinSliderValue_Lambda([this, Name, Component]() -> TOptional<float>
		{
			const FParameter* Parameter = FindParameter(Name);
			return Parameter && Component == INDEX_NONE && Parameter->SliderMax > Parameter->SliderMin ? TOptional<float>(Parameter->SliderMin) : TOptional<float>();
		})
		.MaxSliderValue_Lambda([this, Name, Component]() -> TOptional<float>
		{
			const FParameter* Parameter = FindParameter(Name);
			return Parameter && Component == INDEX_NONE && Parameter->SliderMax > Parameter->SliderMin ? TOptional<float>(Parameter->SliderMax) : TOptional<float>();
		})
		.Value_Lambda([this, Name, Component, DraggedValue]() -> TOptional<float>
		{
			if (DraggedValue->IsSet())
			{
				return DraggedValue.Get();
			}
			const FParameter* Parameter = FindParameter(Name);
			return Parameter ? TOptional<float>(GetNumber(*Parameter, Component)) : TOptional<float>();
		})
		.OnBeginSliderMovement_Lambda([this, Name, Component, DraggedValue]()
		{
			const FParameter* Parameter = FindParameter(Name);
			*DraggedValue = Parameter ? GetNumber(*Parameter, Component) : 0.0f;
		})
		.OnValueChanged_Lambda([this, Name, Component, DraggedValue](float NewValue)
		{
			// A change outside a drag, e.g. of the mouse wheel, isn't committed, so it applies now; one committed has
			// already applied.
			if (DraggedValue->IsSet())
			{
				*DraggedValue = NewValue;
				return;
			}
			const FParameter* Parameter = FindParameter(Name);
			if (Parameter && GetNumber(*Parameter, Component) != NewValue)
			{
				EditParameter(Name, [Component, NewValue](FParameter& Edited) { SetNumber(Edited, Component, NewValue); });
			}
		})
		.OnEndSliderMovement_Lambda([DraggedValue](float NewValue)
		{
			DraggedValue->Reset();
		})
		.OnValueCommitted_Lambda([this, Name, Component, DraggedValue](float NewValue, ETextCommit::Type CommitType)
		{
			DraggedValue->Reset();
			EditParameter(Name, [Component, NewValue](FParameter& Parameter) { SetNumber(Parameter, Component, NewValue); });
		})
		.Label()
		[
			Component == INDEX_NONE ? SNullWidget::NullWidget : SNumericEntryBox<float>::BuildNarrowColorLabel(ComponentColors[Component])
		];
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeColorWidget(FName Name)
{
	return SNew(SColorBlock)
		.Size(FVector2D(26.0f, 16.0f))
		.CornerRadius(FVector4(2.0f, 2.0f, 2.0f, 2.0f))
		.ShowBackgroundForAlpha(true)
		.ToolTipText(LOCTEXT("ColorTooltip", "Click to pick the value as a color."))
		.Color_Lambda([this, Name]()
		{
			const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
			if (!Parameter)
			{
				return FLinearColor::Black;
			}
			FLinearColor Color = Parameter->VectorValue;
			Color.A = Parameter->Type == EMaterialExpressionUMSLParameterType::Float4 ? Color.A : 1.0f;
			return Color;
		})
		.OnMouseButtonDown_Lambda([this, Name](const FGeometry& Geometry, const FPointerEvent& MouseEvent)
		{
			OpenColorPicker(Name);
			return FReply::Handled();
		});
}

void SMaterialExpressionUMSLParameters::OpenColorPicker(FName Name)
{
	const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
	if (!Parameter)
	{
		return;
	}

	// Applied once, when the picker closes, rather than on every change, which would recompile the material each time.
	TSharedRef<TOptional<FLinearColor>> PickedColor = MakeShared<TOptional<FLinearColor>>();
	FColorPickerArgs Args;
	Args.ParentWidget = AsShared();
	Args.bUseAlpha = Parameter->Type == EMaterialExpressionUMSLParameterType::Float4;
	Args.InitialColor = Parameter->VectorValue;
	Args.OnColorCommitted = FOnLinearColorValueChanged::CreateLambda([PickedColor](FLinearColor Color)
	{
		*PickedColor = Color;
	});
	Args.OnColorPickerCancelled = FOnColorPickerCancelled::CreateLambda([PickedColor](FLinearColor OriginalColor)
	{
		PickedColor->Reset();
	});
	Args.OnColorPickerWindowClosed = FOnWindowClosed::CreateLambda([WeakThis = TWeakPtr<SMaterialExpressionUMSLParameters>(SharedThis(this)), WeakExpression = Expression, Name, PickedColor](const TSharedRef<SWindow>& Window)
	{
		if (!PickedColor->IsSet())
		{
			return;
		}
		const FLinearColor Color = PickedColor->GetValue();
		auto SetColor = [Color](FMaterialExpressionUMSLParameter& Edited)
		{
			// float3 parameters keep their alpha, which the picker doesn't show.
			Edited.VectorValue = Edited.Type == EMaterialExpressionUMSLParameterType::Float4 ? Color : FLinearColor(Color.R, Color.G, Color.B, Edited.VectorValue.A);
		};
		if (const TSharedPtr<SMaterialExpressionUMSLParameters> Parameters = WeakThis.Pin())
		{
			Parameters->EditParameter(Name, SetColor);
			return;
		}

		// The panel closed while the picker was open, e.g. as another node got selected: the color still applies.
		UMaterialExpressionUMSL* UMSL = WeakExpression.Get();
		const int32 Index = UMSL ? UMSL->FindParameterIndex(Name) : INDEX_NONE;
		if (Index == INDEX_NONE)
		{
			return;
		}
		FMaterialExpressionUMSLParameter Edited = UMSL->Parameters[Index];
		SetColor(Edited);
		UE::MaterialUMSLEditing::SetParameter(UMSL, Name, Edited);
	});
	::OpenColorPicker(Args);
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeDoubleWidget(FName Name, int32 Component)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	static const FLinearColor ComponentColors[] = { FLinearColor::Red, FLinearColor::Green, FLinearColor::Blue, FLinearColor::White };
	TSharedRef<TOptional<double>> DraggedValue = MakeShared<TOptional<double>>();
	return SNew(SNumericEntryBox<double>)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.AllowSpin(true)
		// Unbounded, like material parameter values.
		.MinSliderValue(TOptional<double>())
		.MaxSliderValue(TOptional<double>())
		.Value_Lambda([this, Name, Component, DraggedValue]() -> TOptional<double>
		{
			if (DraggedValue->IsSet())
			{
				return DraggedValue.Get();
			}
			const FParameter* Parameter = FindParameter(Name);
			return Parameter ? TOptional<double>(Parameter->DoubleVectorValue[Component]) : TOptional<double>();
		})
		.OnBeginSliderMovement_Lambda([this, Name, Component, DraggedValue]()
		{
			const FParameter* Parameter = FindParameter(Name);
			*DraggedValue = Parameter ? Parameter->DoubleVectorValue[Component] : 0.0;
		})
		.OnValueChanged_Lambda([this, Name, Component, DraggedValue](double NewValue)
		{
			// A change outside a drag, e.g. of the mouse wheel, isn't committed, so it applies now; one committed has
			// already applied.
			if (DraggedValue->IsSet())
			{
				*DraggedValue = NewValue;
				return;
			}
			const FParameter* Parameter = FindParameter(Name);
			if (Parameter && Parameter->DoubleVectorValue[Component] != NewValue)
			{
				EditParameter(Name, [Component, NewValue](FParameter& Edited) { Edited.DoubleVectorValue[Component] = NewValue; });
			}
		})
		.OnEndSliderMovement_Lambda([DraggedValue](double NewValue)
		{
			DraggedValue->Reset();
		})
		.OnValueCommitted_Lambda([this, Name, Component, DraggedValue](double NewValue, ETextCommit::Type CommitType)
		{
			DraggedValue->Reset();
			EditParameter(Name, [Component, NewValue](FParameter& Parameter) { Parameter.DoubleVectorValue[Component] = NewValue; });
		})
		.Label()
		[
			SNumericEntryBox<double>::BuildNarrowColorLabel(ComponentColors[Component])
		];
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeFloatFieldWidget(FName Name, float FMaterialExpressionUMSLParameter::* Member)
{
	return SNew(SNumericEntryBox<float>)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.Value_Lambda([this, Name, Member]() -> TOptional<float>
		{
			const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
			return Parameter ? TOptional<float>(Parameter->*Member) : TOptional<float>();
		})
		.OnValueCommitted_Lambda([this, Name, Member](float NewValue, ETextCommit::Type CommitType)
		{
			EditParameter(Name, [Member, NewValue](FMaterialExpressionUMSLParameter& Parameter) { Parameter.*Member = NewValue; });
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeIntWidget(FName Name, TFunction<int32(const FMaterialExpressionUMSLParameter&)> Get, TFunction<void(FMaterialExpressionUMSLParameter&, int32)> Set, int32 Min, int32 Max)
{
	return SNew(SNumericEntryBox<int32>)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.MinValue(Min)
		.MaxValue(Max)
		.Value_Lambda([this, Name, Get]() -> TOptional<int32>
		{
			const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
			return Parameter ? TOptional<int32>(Get(*Parameter)) : TOptional<int32>();
		})
		.OnValueCommitted_Lambda([this, Name, Set, Min, Max](int32 NewValue, ETextCommit::Type CommitType)
		{
			const int32 Clamped = FMath::Clamp(NewValue, Min, Max);
			EditParameter(Name, [&Set, Clamped](FMaterialExpressionUMSLParameter& Parameter) { Set(Parameter, Clamped); });
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeTextWidget(FName Name, TFunction<FText(const FMaterialExpressionUMSLParameter&)> Get, TFunction<void(FMaterialExpressionUMSLParameter&, const FText&)> Set, const FText& HintText, bool bMultiLine)
{
	// Reads the parameter, so the box shows its text again after a rejected edit, and an edit made elsewhere.
	const TAttribute<FText> Text = TAttribute<FText>::CreateLambda([this, Name, Get]()
	{
		const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
		return Parameter ? Get(*Parameter) : FText::GetEmpty();
	});

	// Applies the text. Returns false if it was rejected, for the box to show the text of the parameter again.
	auto Commit = [this, Name, Set](const FText& NewText)
	{
		return EditParameter(Name, [&Set, &NewText](FMaterialExpressionUMSLParameter& Edited) { Set(Edited, NewText); });
	};
	if (bMultiLine)
	{
		const TSharedRef<TWeakPtr<SMultiLineEditableTextBox>> WeakTextBox = MakeShared<TWeakPtr<SMultiLineEditableTextBox>>();
		const TSharedRef<SMultiLineEditableTextBox> TextBox = SNew(SMultiLineEditableTextBox)
			.Font(IDetailLayoutBuilder::GetDetailFont())
			.Text(Text)
			.HintText(HintText)
			.AutoWrapText(true)
			.OnTextCommitted_Lambda([Commit, Text, WeakTextBox](const FText& NewText, ETextCommit::Type CommitType)
			{
				const TSharedPtr<SMultiLineEditableTextBox> PinnedTextBox = WeakTextBox->Pin();
				if (!Commit(NewText) && PinnedTextBox)
				{
					PinnedTextBox->SetText(Text);
				}
			});
		*WeakTextBox = TextBox;
		return TextBox;
	}

	const TSharedRef<TWeakPtr<SEditableTextBox>> WeakTextBox = MakeShared<TWeakPtr<SEditableTextBox>>();
	const TSharedRef<SEditableTextBox> TextBox = SNew(SEditableTextBox)
		.Font(IDetailLayoutBuilder::GetDetailFont())
		.Text(Text)
		.HintText(HintText)
		.OnTextCommitted_Lambda([Commit, Text, WeakTextBox](const FText& NewText, ETextCommit::Type CommitType)
		{
			const TSharedPtr<SEditableTextBox> PinnedTextBox = WeakTextBox->Pin();
			if (!Commit(NewText) && PinnedTextBox)
			{
				PinnedTextBox->SetText(Text);
			}
		});
	*WeakTextBox = TextBox;
	return TextBox;
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeEnumWidget(FName Name, const UEnum* Enum, TFunction<int64(const FMaterialExpressionUMSLParameter&)> Get, TFunction<void(FMaterialExpressionUMSLParameter&, int64)> Set, TFunction<bool(int64)> IsAllowed)
{
	return SNew(SComboButton)
		.ButtonContent()
		[
			SNew(STextBlock)
			.Font(IDetailLayoutBuilder::GetDetailFont())
			.Text_Lambda([this, Name, Enum, Get]()
			{
				const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
				return Parameter ? Enum->GetDisplayNameTextByValue(Get(*Parameter)) : FText::GetEmpty();
			})
		]
		.OnGetMenuContent_Lambda([this, Name, Enum, Set, IsAllowed]()
		{
			FMenuBuilder MenuBuilder(true, nullptr);
			const int32 NumValues = Enum->ContainsExistingMax() ? Enum->NumEnums() - 1 : Enum->NumEnums();
			for (int32 Index = 0; Index < NumValues; ++Index)
			{
				const int64 Value = Enum->GetValueByIndex(Index);
				if (Enum->HasMetaData(TEXT("Hidden"), Index) || (IsAllowed && !IsAllowed(Value)))
				{
					continue;
				}
				MenuBuilder.AddMenuEntry(Enum->GetDisplayNameTextByIndex(Index), Enum->GetToolTipTextByIndex(Index), FSlateIcon(), FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name, Set, Value]()
				{
					EditParameter(Name, [&Set, Value](FMaterialExpressionUMSLParameter& Parameter) { Set(Parameter, Value); });
				})));
			}
			return MenuBuilder.MakeWidget();
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeObjectWidget(FName Name, UClass* Class, TFunction<UObject*(const FMaterialExpressionUMSLParameter&)> Get, TFunction<void(FMaterialExpressionUMSLParameter&, UObject*)> Set, TFunction<bool(const FAssetData&)> ShouldFilter)
{
	return SNew(SObjectPropertyEntryBox)
		.AllowedClass(Class ? Class : UObject::StaticClass())
		.ThumbnailPool(UThumbnailManager::Get().GetSharedThumbnailPool())
		.ObjectPath_Lambda([this, Name, Get]()
		{
			const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
			const UObject* Object = Parameter ? Get(*Parameter) : nullptr;
			return Object ? Object->GetPathName() : FString();
		})
		.OnShouldFilterAsset_Lambda([ShouldFilter](const FAssetData& AssetData)
		{
			return ShouldFilter && ShouldFilter(AssetData);
		})
		.OnObjectChanged_Lambda([this, Name, Set](const FAssetData& AssetData)
		{
			UObject* Object = AssetData.GetAsset();
			EditParameter(Name, [&Set, Object](FMaterialExpressionUMSLParameter& Parameter) { Set(Parameter, Object); });
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeEnumerationValueWidget(FName Name, UObject* Enumeration)
{
	// The entries of the enum, but those hidden and the _MAX of user defined enums, or of the material enumeration provider.
	// Read when shown, as the enumeration may be edited while the card is open.
	auto GetEntries = [WeakEnumeration = TWeakObjectPtr<UObject>(Enumeration)]()
	{
		TArray<TPair<FText, int32>> Entries;
		const UObject* Enumeration = WeakEnumeration.Get();
		if (const UEnum* Enum = Cast<UEnum>(Enumeration))
		{
			const int32 NumEntries = Enum->IsA<UUserDefinedEnum>() ? Enum->NumEnums() - 1 : Enum->NumEnums();
			for (int32 Index = 0; Index < NumEntries; ++Index)
			{
				if (!Enum->HasMetaData(TEXT("Hidden"), Index))
				{
					Entries.Emplace(Enum->GetDisplayNameTextByIndex(Index), (int32)Enum->GetValueByIndex(Index));
				}
			}
		}
		else if (const IMaterialEnumerationProvider* Provider = Cast<IMaterialEnumerationProvider>(Enumeration))
		{
			Provider->ForEachEntry([&Entries](FName EntryName, int32 Value)
			{
				Entries.Emplace(FText::FromName(EntryName), Value);
			});
		}
		return Entries;
	};

	return SNew(SComboButton)
		.ButtonContent()
		[
			SNew(STextBlock)
			.Font(IDetailLayoutBuilder::GetDetailFont())
			.Text_Lambda([this, Name, GetEntries]()
			{
				const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
				if (!Parameter)
				{
					return FText::GetEmpty();
				}
				// A value of no entry, e.g. set before the enumeration, shows as a number rather than as the nearest entry.
				const TArray<TPair<FText, int32>> Entries = GetEntries();
				const TPair<FText, int32>* Entry = Entries.FindByPredicate([Parameter](const TPair<FText, int32>& Candidate) { return (float)Candidate.Value == Parameter->ScalarValue; });
				return Entry ? Entry->Key : FText::AsNumber(Parameter->ScalarValue);
			})
		]
		.OnGetMenuContent_Lambda([this, Name, GetEntries]()
		{
			FMenuBuilder MenuBuilder(true, nullptr);
			for (const TPair<FText, int32>& Entry : GetEntries())
			{
				const float Value = (float)Entry.Value;
				MenuBuilder.AddMenuEntry(Entry.Key, FText::GetEmpty(), FSlateIcon(), FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name, Value]()
				{
					EditParameter(Name, [Value](FMaterialExpressionUMSLParameter& Parameter) { Parameter.ScalarValue = Value; });
				})));
			}
			return MenuBuilder.MakeWidget();
		});
}

TSharedRef<SWidget> SMaterialExpressionUMSLParameters::MakeDragHandle(const FItemPtr& Item, bool bTall)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	const FText Label = FText::FromName(Item->IsGroup() ? Item->Group : Item->Parameter);
	return SNew(SMaterialExpressionUMSLParameterDragHandle)
		.bTall(bTall)
		.ToolTipText(Item->IsGroup()
			? LOCTEXT("DragGroupTooltip", "Drag to reorder the group.")
			: LOCTEXT("DragParameterTooltip", "Drag to reorder, or to move into or out of a group."))
		.CreateOperation([WeakExpression = Expression, Item, Label]() -> TSharedRef<FDragDropOperation>
		{
			return FMaterialExpressionUMSLParameterDragDropOp::New(WeakExpression.Get(), Item, Label);
		});
}

const FMaterialExpressionUMSLParameter* SMaterialExpressionUMSLParameters::FindParameter(FName Name) const
{
	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	const int32 Index = UMSL ? UMSL->FindParameterIndex(Name) : INDEX_NONE;
	return Index != INDEX_NONE ? &UMSL->Parameters[Index] : nullptr;
}

bool SMaterialExpressionUMSLParameters::ShowEditError(const FString& Error)
{
	EditError = FText::FromString(Error);
	return Error.IsEmpty();
}

bool SMaterialExpressionUMSLParameters::EditParameter(FName Name, TFunctionRef<void(FMaterialExpressionUMSLParameter&)> Edit)
{
	UMaterialExpressionUMSL* UMSL = Expression.Get();
	const FMaterialExpressionUMSLParameter* Parameter = FindParameter(Name);
	if (!Parameter)
	{
		return false;
	}

	FMaterialExpressionUMSLParameter Edited = *Parameter;
	Edit(Edited);

	// The struct compares names ignoring their case, which a rename may only change.
	if (FMaterialExpressionUMSLParameter::StaticStruct()->CompareScriptStruct(Parameter, &Edited, PPF_None)
		&& Edited.Name.IsEqual(Parameter->Name, ENameCase::CaseSensitive))
	{
		return true;
	}
	if (!ShowEditError(UE::MaterialUMSLEditing::SetParameter(UMSL, Name, Edited)))
	{
		return false;
	}

	// A renamed parameter keeps its card expanded.
	if (Edited.Name != Name && ExpandedParameters.Remove(Name) > 0)
	{
		ExpandedParameters.Add(Edited.Name);
	}
	return true;
}

TOptional<EItemDropZone> SMaterialExpressionUMSLParameters::OnCanAcceptDrop(const FDragDropEvent& DragDropEvent, EItemDropZone DropZone, FItemPtr TargetItem)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	TSharedPtr<FMaterialExpressionUMSLParameterDragDropOp> Operation = DragDropEvent.GetOperationAs<FMaterialExpressionUMSLParameterDragDropOp>();
	if (!Operation || Operation->Expression != Expression)
	{
		return {};
	}

	// Groups don't nest, so a dragged group only goes above or below the top-level entries.
	if (Operation->Item->IsGroup() && DropZone == EItemDropZone::OntoItem)
	{
		DropZone = EItemDropZone::BelowItem;
	}

	FDropAction Action;
	const bool bAllowed = ComputeDrop(Operation->Item, DropZone, TargetItem, Action);
	Operation->SetFeedback(Action.Description, bAllowed);
	return bAllowed ? TOptional<EItemDropZone>(DropZone) : TOptional<EItemDropZone>();
}

FReply SMaterialExpressionUMSLParameters::OnAcceptDrop(const FDragDropEvent& DragDropEvent, EItemDropZone DropZone, FItemPtr TargetItem)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	UMaterialExpressionUMSL* UMSL = Expression.Get();
	TSharedPtr<FMaterialExpressionUMSLParameterDragDropOp> Operation = DragDropEvent.GetOperationAs<FMaterialExpressionUMSLParameterDragDropOp>();
	FDropAction Action;
	if (!UMSL || !Operation || Operation->Expression != UMSL || !ComputeDrop(Operation->Item, DropZone, TargetItem, Action))
	{
		return FReply::Unhandled();
	}

	const FItemPtr& Dragged = Operation->Item;
	if (Dragged->IsGroup())
	{
		ShowEditError(UE::MaterialUMSLEditing::MoveParameterGroup(UMSL, Dragged->Group, Action.Index));
		return FReply::Handled();
	}

	// The parameters may be gone since the drag started, e.g. by an undo. Copied, as each edit replaces the parameters.
	const FParameter* GroupedParameter = Action.GroupedParameter.IsNone() ? nullptr : FindParameter(Action.GroupedParameter);
	const FParameter* DraggedParameter = FindParameter(Dragged->Parameter);
	if (!DraggedParameter || (!GroupedParameter && !Action.GroupedParameter.IsNone()))
	{
		return FReply::Unhandled();
	}
	const TOptional<FParameter> Grouped = GroupedParameter ? TOptional<FParameter>(*GroupedParameter) : TOptional<FParameter>();
	const FParameter Moved = *DraggedParameter;

	// Both parameters are validated before either changes group: a failed step wouldn't undo those before it.
	auto ValidateGroup = [UMSL, &Action](FParameter Parameter)
	{
		const int32 Index = UMSL->FindParameterIndex(Parameter.Name);
		Parameter.Group = Action.Group;
		return UMSL->ValidateParameter(UMSL->CompleteParameter(Parameter, Index), Index);
	};
	if ((Grouped.IsSet() && !ShowEditError(ValidateGroup(Grouped.GetValue())))
		|| (Action.Group != Dragged->Group && !ShowEditError(ValidateGroup(Moved))))
	{
		return FReply::Handled();
	}

	// A single undoable edit, even when the parameter changes group before it moves. The first step that fails ends it.
	const FScopedTransaction Transaction(LOCTEXT("MoveParameterTransaction", "Move UMSL Parameter"));
	auto SetGroup = [this, UMSL, &Action](FParameter Parameter)
	{
		const FName Name = Parameter.Name;
		Parameter.Group = Action.Group;
		return ShowEditError(UE::MaterialUMSLEditing::SetParameter(UMSL, Name, Parameter));
	};
	const bool bGrouped = (!Grouped.IsSet() || SetGroup(Grouped.GetValue()))
		&& (Action.Group == Dragged->Group || SetGroup(Moved));
	if (bGrouped)
	{
		ShowEditError(UE::MaterialUMSLEditing::MoveParameter(UMSL, Dragged->Parameter, Action.Index));
	}
	return FReply::Handled();
}

bool SMaterialExpressionUMSLParameters::ComputeDrop(const FItemPtr& Dragged, EItemDropZone DropZone, const FItemPtr& Target, FDropAction& OutAction) const
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	if (!UMSL || !Dragged || !Target || Dragged == Target)
	{
		return false;
	}

	// Indices are those of the parameters once the dragged ones are taken out, where they are inserted back.
	TArray<FParameter> Remaining = UMSL->Parameters;
	Remaining.RemoveAll([&Dragged](const FParameter& Parameter)
	{
		return Dragged->IsGroup() ? Parameter.Group == Dragged->Group : Parameter.Name == Dragged->Parameter;
	});

	int32 TargetFirst = INDEX_NONE;
	int32 TargetLast = INDEX_NONE;
	if (Target->IsGroup())
	{
		GetGroupBounds(Remaining, Target->Group, TargetFirst, TargetLast);
	}
	else
	{
		TargetFirst = TargetLast = IndexOfParameter(Remaining, Target->Parameter);
	}
	if (TargetFirst == INDEX_NONE)
	{
		return false;
	}

	if (Dragged->IsGroup())
	{
		if (!Target->IsGroup() && !Target->Group.IsNone())
		{
			OutAction.Description = LOCTEXT("GroupsDontNest", "Groups cannot be placed inside groups");
			return false;
		}
		OutAction.Index = DropZone == EItemDropZone::AboveItem ? TargetFirst : TargetLast + 1;
		OutAction.Description = LOCTEXT("MoveGroupHere", "Move group here");
		return true;
	}

	if (Target->IsGroup())
	{
		// Above the header is before the group; onto it, or below it, is into the group, at its end or its start.
		OutAction.Group = DropZone == EItemDropZone::AboveItem ? FName() : Target->Group;
		OutAction.Index = DropZone == EItemDropZone::AboveItem ? TargetFirst : DropZone == EItemDropZone::OntoItem ? TargetLast + 1 : TargetFirst;
	}
	else
	{
		if (DropZone == EItemDropZone::OntoItem)
		{
			// Onto a parameter of a group joins the group, after it. Onto one without makes a group of both, named
			// like no other group, which its header renames.
			if (Target->Group.IsNone())
			{
				FName NewGroup(TEXT("Group"));
				for (int32 Suffix = 2; UMSL->Parameters.ContainsByPredicate([NewGroup](const FParameter& Parameter) { return Parameter.Group == NewGroup; }); ++Suffix)
				{
					NewGroup = FName(*FString::Printf(TEXT("Group %d"), Suffix));
				}
				OutAction.Group = NewGroup;
				OutAction.GroupedParameter = Target->Parameter;
				OutAction.Index = TargetFirst + 1;
				OutAction.Description = FText::Format(LOCTEXT("MakeGroup", "Make a group with {0}"), FText::FromName(Target->Parameter));
				return true;
			}
			OutAction.Group = Target->Group;
			OutAction.Index = TargetFirst + 1;
		}
		else
		{
			OutAction.Group = Target->Group;
			OutAction.Index = DropZone == EItemDropZone::AboveItem ? TargetFirst : TargetFirst + 1;
		}
	}

	if (OutAction.Group == Dragged->Group)
	{
		OutAction.Description = LOCTEXT("MoveHere", "Move here");
	}
	else if (OutAction.Group.IsNone())
	{
		OutAction.Description = FText::Format(LOCTEXT("MoveOutOfGroup", "Move out of group {0}"), FText::FromName(Dragged->Group));
	}
	else
	{
		OutAction.Description = FText::Format(LOCTEXT("MoveToGroup", "Move to group {0}"), FText::FromName(OutAction.Group));
	}
	return true;
}

void SMaterialExpressionUMSLParameters::RenameGroup(FName OldName, const FText& NewName)
{
	UMaterialExpressionUMSL* UMSL = Expression.Get();
	const FName NewGroup(*NewName.ToString().TrimStartAndEnd());
	if (!UMSL || NewGroup.IsNone() || NewGroup.IsEqual(OldName, ENameCase::CaseSensitive))
	{
		return;
	}

	if (ShowEditError(UE::MaterialUMSLEditing::RenameParameterGroup(UMSL, OldName, NewGroup)) && CollapsedGroups.Remove(OldName) > 0)
	{
		CollapsedGroups.Add(NewGroup);
	}
}

FReply SMaterialExpressionUMSLParameters::OnAddParameter()
{
	if (UMaterialExpressionUMSL* UMSL = Expression.Get())
	{
		FMaterialExpressionUMSLParameter Parameter;
		Parameter.Name = UE::MaterialExpressionUMSLDetails::Private::MakeUniqueParameterName(UMSL, TEXT("NewParameter"));
		ShowEditError(UE::MaterialUMSLEditing::AddParameter(UMSL, Parameter));
	}
	return FReply::Handled();
}

FReply SMaterialExpressionUMSLParameters::OnRemoveParameter(FName Name)
{
	if (UMaterialExpressionUMSL* UMSL = Expression.Get())
	{
		ShowEditError(UE::MaterialUMSLEditing::RemoveParameter(UMSL, Name));
	}
	return FReply::Handled();
}

void SMaterialExpressionUMSLMaterialCacheTags::Construct(const FArguments& InArgs, UMaterialExpressionUMSL* InExpression)
{
	Expression = InExpression;
	FCoreUObjectDelegates::OnObjectPropertyChanged.AddSP(this, &SMaterialExpressionUMSLMaterialCacheTags::OnObjectPropertyChanged);

	ChildSlot
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(4.0f, 4.0f)
		.HAlign(HAlign_Right)
		[
			SNew(SButton)
			.OnClicked(this, &SMaterialExpressionUMSLMaterialCacheTags::OnAddTag)
			.ToolTipText(LOCTEXT("AddMaterialCacheTagTooltip", "Adds a material cache tag, which the code samples caches by its name. Choose its tag asset afterwards."))
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(0.0f, 0.0f, 4.0f, 0.0f)
				[
					SNew(SImage)
					.Image(FAppStyle::GetBrush("Icons.Plus"))
					.ColorAndOpacity(FSlateColor::UseForeground())
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("AddMaterialCacheTag", "Add Tag"))
				]
			]
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(4.0f, 0.0f, 4.0f, 4.0f)
		[
			SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("RoundedError"))
			.Padding(8.0f, 6.0f)
			.Visibility_Lambda([this]()
			{
				return EditError.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible;
			})
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Text_Lambda([this]()
				{
					return EditError;
				})
			]
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		.Padding(4.0f, 0.0f)
		[
			SAssignNew(Cards, SVerticalBox)
		]
	];
	Rebuild();
}

void SMaterialExpressionUMSLMaterialCacheTags::RequestRebuild()
{
	if (!bRebuildRequested)
	{
		bRebuildRequested = true;
		RegisterActiveTimer(0.0f, FWidgetActiveTimerDelegate::CreateSP(this, &SMaterialExpressionUMSLMaterialCacheTags::HandleRebuildTimer));
	}
}

EActiveTimerReturnType SMaterialExpressionUMSLMaterialCacheTags::HandleRebuildTimer(double InCurrentTime, float InDeltaTime)
{
	Rebuild();
	return EActiveTimerReturnType::Stop;
}

void SMaterialExpressionUMSLMaterialCacheTags::OnObjectPropertyChanged(UObject* Object, FPropertyChangedEvent& PropertyChangedEvent)
{
	// A rebuild replaces the widget under the cursor, which loses the click: only when the cards no longer match the tags.
	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	if (!UMSL || Object != UMSL || UMSL->MaterialCacheTags.Num() == NumCards)
	{
		return;
	}
	RequestRebuild();
}

void SMaterialExpressionUMSLMaterialCacheTags::Rebuild()
{
	bRebuildRequested = false;
	Cards->ClearChildren();
	const UMaterialExpressionUMSL* UMSL = Expression.Get();
	NumCards = UMSL ? UMSL->MaterialCacheTags.Num() : 0;
	for (int32 Index = 0; Index < NumCards; ++Index)
	{
		Cards->AddSlot()
		.AutoHeight()
		.Padding(0.0f, 0.0f, 0.0f, 2.0f)
		[
			MakeTagCard(Index)
		];
	}
}

TSharedRef<SWidget> SMaterialExpressionUMSLMaterialCacheTags::MakeTagCard(int32 Index)
{
	using namespace UE::MaterialExpressionUMSLDetails::Private;

	auto FindTag = [this, Index]() -> const FMaterialExpressionUMSLMaterialCacheTag*
	{
		const UMaterialExpressionUMSL* UMSL = Expression.Get();
		return UMSL && UMSL->MaterialCacheTags.IsValidIndex(Index) ? &UMSL->MaterialCacheTags[Index] : nullptr;
	};

	return SNew(SBorder)
		.BorderImage(GetCardBrush(false))
		.Padding(FMargin(6.0f, 4.0f))
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.FillWidth(0.4f)
			.VAlign(VAlign_Center)
			.Padding(0.0f, 0.0f, 6.0f, 0.0f)
			[
				SNew(SEditableTextBox)
				.Font(IDetailLayoutBuilder::GetDetailFont())
				.Text_Lambda([FindTag]()
				{
					const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag();
					return Tag ? FText::FromName(Tag->Name) : FText::GetEmpty();
				})
				.ToolTipText(LOCTEXT("MaterialCacheTagNameTooltip", "The name the code samples the caches of the tag by, e.g. Surface.Sample(UV)."))
				.OnVerifyTextChanged_Lambda([this, Index, FindTag](const FText& NewText, FText& OutError)
				{
					const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag();
					if (!Tag)
					{
						return true;
					}
					FMaterialExpressionUMSLMaterialCacheTag Renamed = *Tag;
					Renamed.Name = FName(*NewText.ToString().TrimStartAndEnd());
					OutError = FText::FromString(Expression->ValidateMaterialCacheTag(Renamed, Index));
					return OutError.IsEmpty();
				})
				.OnTextCommitted_Lambda([this, FindTag](const FText& NewText, ETextCommit::Type CommitType)
				{
					const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag();
					const FName NewName(*NewText.ToString().TrimStartAndEnd());
					if (Tag && !NewName.IsEqual(Tag->Name, ENameCase::CaseSensitive))
					{
						ShowEditError(UE::MaterialUMSLEditing::RenameMaterialCacheTag(Expression.Get(), Tag->Name, NewName));
					}
				})
			]
			+ SHorizontalBox::Slot()
			.FillWidth(0.6f)
			.VAlign(VAlign_Center)
			[
				SNew(SObjectPropertyEntryBox)
				.AllowedClass(UMaterialCacheVirtualTextureTag::StaticClass())
				.ThumbnailPool(UThumbnailManager::Get().GetSharedThumbnailPool())
				.ToolTipText(LOCTEXT("MaterialCacheTagAssetTooltip", "The values the caches hold and how they are packed. None for the default ones, like a Material Cache expression."))
				.ObjectPath_Lambda([FindTag]()
				{
					const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag();
					return Tag && Tag->Tag ? Tag->Tag->GetPathName() : FString();
				})
				.OnObjectChanged_Lambda([this, FindTag](const FAssetData& AssetData)
				{
					const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag();
					if (!Tag)
					{
						return;
					}
					FMaterialExpressionUMSLMaterialCacheTag Edited = *Tag;
					Edited.Tag = Cast<UMaterialCacheVirtualTextureTag>(AssetData.GetAsset());
					ShowEditError(UE::MaterialUMSLEditing::SetMaterialCacheTag(Expression.Get(), Edited));
				})
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(4.0f, 0.0f, 0.0f, 0.0f)
			[
				SNew(SButton)
				.ButtonStyle(FAppStyle::Get(), "SimpleButton")
				.ToolTipText(LOCTEXT("RemoveMaterialCacheTagTooltip", "Removes the material cache tag."))
				.OnClicked_Lambda([this, FindTag]()
				{
					if (const FMaterialExpressionUMSLMaterialCacheTag* Tag = FindTag())
					{
						ShowEditError(UE::MaterialUMSLEditing::RemoveMaterialCacheTag(Expression.Get(), Tag->Name));
					}
					return FReply::Handled();
				})
				[
					SNew(SImage)
					.Image(FAppStyle::GetBrush("Icons.Delete"))
					.ColorAndOpacity(FSlateColor::UseForeground())
				]
			]
		];
}

FReply SMaterialExpressionUMSLMaterialCacheTags::OnAddTag()
{
	UMaterialExpressionUMSL* UMSL = Expression.Get();
	if (!UMSL)
	{
		return FReply::Handled();
	}

	// The first free name of Tag, Tag1, Tag2...
	FMaterialExpressionUMSLMaterialCacheTag NewTag;
	for (int32 Suffix = 0; ; ++Suffix)
	{
		NewTag.Name = FName(Suffix == 0 ? FString(TEXT("Tag")) : FString::Printf(TEXT("Tag%d"), Suffix));
		if (UMSL->FindMaterialCacheTagIndex(NewTag.Name) == INDEX_NONE && UMSL->ValidateMaterialCacheTag(NewTag).IsEmpty())
		{
			break;
		}
	}
	ShowEditError(UE::MaterialUMSLEditing::SetMaterialCacheTag(UMSL, NewTag));
	return FReply::Handled();
}

void SMaterialExpressionUMSLMaterialCacheTags::ShowEditError(const FString& Error)
{
	EditError = FText::FromString(Error);
}

namespace UE::MaterialExpressionUMSLDetails::Private
{

// Adds the material cache tags of UMSL, edited by SMaterialExpressionUMSLMaterialCacheTags, to category
// CategoryName.
static void AddMaterialCacheTagsCategory(IDetailLayoutBuilder& DetailBuilder, FName CategoryName, UMaterialExpressionUMSL* UMSL)
{
	DetailBuilder.EditCategory(CategoryName, LOCTEXT("MaterialCacheTagsCategory", "Material Cache Tags"))
		.AddCustomRow(LOCTEXT("MaterialCacheTagsRowFilter", "Material Cache Tags"))
		.WholeRowContent()
		[
			SNew(SMaterialExpressionUMSLMaterialCacheTags, UMSL)
		];
}

// Adds the parameters of UMSL, edited by SMaterialExpressionUMSLParameters, to category CategoryName.
static void AddParametersCategory(IDetailLayoutBuilder& DetailBuilder, FName CategoryName, UMaterialExpressionUMSL* UMSL)
{
	DetailBuilder.EditCategory(CategoryName, LOCTEXT("ParametersCategory", "Parameters"))
		.AddCustomRow(LOCTEXT("ParametersRowFilter", "Parameters"))
		.WholeRowContent()
		[
			SNew(SMaterialExpressionUMSLParameters, UMSL)
		];
}

} // namespace UE::MaterialExpressionUMSLDetails::Private

TSharedRef<IDetailCustomization> FMaterialExpressionUMSLDetails::MakeInstance()
{
	return MakeShared<FMaterialExpressionUMSLDetails>();
}

void FMaterialExpressionUMSLDetails::CustomizeDetails(IDetailLayoutBuilder& DetailBuilder)
{
	// The code is edited on the node, or in the code tab double-clicking it opens, and the tags as cards, which
	// validate them. Never as raw properties, also when several expressions are selected.
	DetailBuilder.HideProperty(GET_MEMBER_NAME_CHECKED(UMaterialExpressionUMSL, Code));
	DetailBuilder.HideProperty(GET_MEMBER_NAME_CHECKED(UMaterialExpressionUMSL, MaterialCacheTags));

	TArray<TWeakObjectPtr<UObject>> Objects;
	DetailBuilder.GetObjectsBeingCustomized(Objects);
	UMaterialExpressionUMSL* UMSL = Objects.Num() == 1 ? Cast<UMaterialExpressionUMSL>(Objects[0].Get()) : nullptr;
	if (!UMSL)
	{
		return;
	}

	// The tags go in the category of their property.
	UE::MaterialExpressionUMSLDetails::Private::AddParametersCategory(DetailBuilder, TEXT("Parameters"), UMSL);
	UE::MaterialExpressionUMSLDetails::Private::AddMaterialCacheTagsCategory(DetailBuilder, TEXT("Material Cache Tags"), UMSL);
}

#undef LOCTEXT_NAMESPACE
