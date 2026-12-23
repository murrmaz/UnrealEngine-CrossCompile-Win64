// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SLoreSourceControlConflictResolution.h"
#include "LoreSourceControlConflictResolution.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Brushes/SlateColorBrush.h"
#include "Widgets/Images/SLayeredImage.h"
#include "Widgets/Images/SThrobber.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSpacer.h"
#include "Widgets/Views/SListView.h"
#include "Widgets/Views/STableRow.h"
#include "Widgets/Views/SExpandableListView.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SThumbnailSmall.h"
#include "Widgets/SThumbnailLarge.h"
#include "SAvatar.h"
#include "Styling/SlateStyleRegistry.h"
#include "Styling/StyleColors.h"
#include "SPrimaryButton.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "SourceControlProviders.h"

#define LOCTEXT_NAMESPACE "SLoreSourceControlConflictResolution"

/** Definitions */
namespace SLoreSourceControlConflictResolutionWidgetDefs
{
	const FName ColumnID_ExpandLabel("Expand");
	const FName ColumnID_AssetLabel("Asset");
	const FName ColumnID_RevisionsLabel("Revisions");

	const FName ColumnID_Key("Key");
	const FName ColumnID_Revision("Revision");

	const int32 Property_MaxLength = 384;
	const float Property_ItemHeight = 21.f;

	const float SparseRow_ItemHeight = 57.f;

	/** The property list column for the revision at the given index */
	inline FName GetColumnIDRevision(int32 Index)
	{
		return FName(ColumnID_Revision, Index + 1);
	}
}

/** Forward declarations */
class SLoreSourceControlConflictResolutionWidget;
class SLoreSourceControlConflictResolutionListRow;
class SLoreSourceControlConflictResolutionPropertyListRow;

/** Delegates */
DECLARE_DELEGATE_TwoParams(FOnRevisionChecked, const TSharedPtr<FLoreSourceControlConflictData>&, int32);

DECLARE_DELEGATE_OneParam(FOnItemAction, const TSharedPtr<FLoreSourceControlConflictData>&);

/** Helper: Struct for holding a 'key' and one value per revision */
struct FKeyValues
{
	FText Key;
	TArray<FText> Values;

	bool bAutoWordWrap = false;
};

bool operator < (const TSharedPtr<FKeyValues>& A, const TSharedPtr<FKeyValues>& B)
{
	return A->Key.CompareTo(B->Key) < 0;
}

/** Widget: ListRow for key / values list view */
class SLoreSourceControlConflictResolutionPropertyListRow : public SMultiColumnTableRow<TSharedPtr<FKeyValues>>
{
public:
	SLATE_BEGIN_ARGS(SLoreSourceControlConflictResolutionPropertyListRow) {}

		SLATE_ARGUMENT(TSharedPtr<FKeyValues>, Item)

	SLATE_END_ARGS()

	/** Construct function for this widget. */
	void Construct(const FArguments& InArgs, const TSharedRef<STableViewBase>& InOwnerTableView)
	{
		Item = InArgs._Item;

		const FSuperRowType::FArguments Args = FSuperRowType::FArguments()
			.Style(FAppStyle::Get(), "TableView.AlternatingRow");

		SMultiColumnTableRow<TSharedPtr<FKeyValues>>::Construct(Args, InOwnerTableView);
	}

	virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& ColumnName) override
	{
		TSharedPtr<SWidget> ItemContentWidget;
		if (ColumnName == SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_Key)
		{
			ItemContentWidget = SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.Padding(FMargin(22.f, 2.f, 2.f, 2.f))
				[
					SNew(SBox)
					.HeightOverride(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight)
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(Item->Key)
						.Font(FCoreStyle::GetDefaultFontStyle("Regular", 8))
					]
				];
		}
		for (int32 Index = 0; Index < Item->Values.Num(); ++Index)
		{
			if (ColumnName != SLoreSourceControlConflictResolutionWidgetDefs::GetColumnIDRevision(Index))
			{
				continue;
			}

			int32 MaxLength = SLoreSourceControlConflictResolutionWidgetDefs::Property_MaxLength;

			FString Text = Item->Values[Index].ToString();
			if (Text.Len() > MaxLength)
			{
				Text = Text.Left(MaxLength - 3) + TEXT("...");
			}

			TSharedRef<SBox> Cell = SNew(SBox)
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(FText::FromString(Text))
					.ToolTipText(Item->Values[Index])
					.AutoWrapText(Item->bAutoWordWrap)
				];

			// The last column fills the remaining width and grows with wrapped text, the others have a fixed height.
			if (Index == Item->Values.Num() - 1)
			{
				Cell->SetMinDesiredHeight(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight);

				ItemContentWidget = SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.Padding(FMargin(2.f))
					[
						Cell
					];
			}
			else
			{
				Cell->SetHeightOverride(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight);

				ItemContentWidget = SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.Padding(FMargin(2.f))
					[
						Cell
					];
			}
		}

		return ItemContentWidget.ToSharedRef();
	}

private:
	/** The item associated with this row. */
	TSharedPtr<FKeyValues> Item;
};

/** Widget: ListRow for main list view */
class SLoreSourceControlConflictResolutionListRow : public STableRow<TSharedPtr<FLoreSourceControlConflictData>>
{
public:
	SLATE_BEGIN_ARGS(SLoreSourceControlConflictResolutionListRow) {}

		SLATE_ARGUMENT(TSharedPtr<SLoreSourceControlConflictResolutionWidget>, ConflictWidget)
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlCompareController>, CompareController);
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlConflictResolutionController>, ConflictController);
		SLATE_ARGUMENT(TSharedPtr<FLoreSourceControlConflictData>, Item)
		SLATE_ATTRIBUTE(bool, IsVisibleSeperator)
		SLATE_ATTRIBUTE(EConflictResolveState, ResolveState)
		SLATE_ATTRIBUTE(int32, CheckedRevisionIndex)
		SLATE_EVENT(FOnRevisionChecked, OnRevisionChecked)
		SLATE_EVENT(FOnItemAction, OnDiff)
		SLATE_EVENT(FOnItemAction, OnFocusViewport)
		SLATE_EVENT(FOnItemAction, OnFocusContentBrowser)
		SLATE_EVENT(FOnItemAction, OnFocusReferenceViewer)

	SLATE_END_ARGS()

	using FTableRowArgs = typename STableRow<TSharedPtr<FLoreSourceControlConflictData>>::FArguments;

	/** Construct function for this widget. */
	void Construct(const FArguments& InArgs, const TSharedRef<STableViewBase>& InOwnerTableView)
	{
		ConflictWidget = InArgs._ConflictWidget;
		ListWidget = InOwnerTableView;
		CompareController = InArgs._CompareController;
		ConflictController = InArgs._ConflictController;
		Item = InArgs._Item;
		ResolveState = InArgs._ResolveState;
		CheckedRevisionIndex = InArgs._CheckedRevisionIndex;
		OnRevisionChecked = InArgs._OnRevisionChecked;
		OnDiff = InArgs._OnDiff;
		OnFocusViewport = InArgs._OnFocusViewport;
		OnFocusContentBrowser = InArgs._OnFocusContentBrowser;
		OnFocusReferenceViewer = InArgs._OnFocusReferenceViewer;

		STableRow<TSharedPtr<FLoreSourceControlConflictData>>::Construct(
			FTableRowArgs()
			.Content()
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot() // 4px separator between mergeable/non-mergeable files.
				.AutoHeight()
				[
					SNew(SBorder)
					.Padding(0.f, 4.f, 0.f, 0.f)
					.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
					.BorderBackgroundColor(FStyleColors::Panel)
					.Visibility_Lambda([IsVisibleSeparator = InArgs._IsVisibleSeperator]() { return IsVisibleSeparator.Get() ? EVisibility::Visible : EVisibility::Collapsed; })
				]
				+ SVerticalBox::Slot() // 1px black line under mergeable/non-mergeable separator.
				.AutoHeight()
				.Padding(0.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.f)
					[
						SNew(SBorder)
						.Padding(0.f)
						.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
						.BorderBackgroundColor(FStyleColors::Black)
						.Visibility_Lambda([IsVisibleSeparator = InArgs._IsVisibleSeperator]() { return IsVisibleSeparator.Get() ? EVisibility::Visible : EVisibility::Collapsed; })
						[
							SNew(SBox)
							.HeightOverride(1.f)
						]
					]
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(4.f)
				[
					SAssignNew(SparseRow, SHorizontalBox)
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(4.f)
				[
					SNew(SBox)
					.Padding(0.f)
					.Visibility_Lambda([this]() { return IsItemExpanded() ? EVisibility::Visible : EVisibility::Collapsed; })
					[
						SAssignNew(ExpandedRow, SHorizontalBox)
					]
				]
				+ SVerticalBox::Slot() // 1px black line under each row.
				.AutoHeight()
				.Padding(0.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.f)
					[
						SNew(SBorder)
						.Padding(0.f)
						.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
						.BorderBackgroundColor(FStyleColors::Black)
						[
							SNew(SBox)
							.HeightOverride(1.f)
						]
					]
				]
			], InOwnerTableView);

		GenerateStyles();
		GenerateSummaryData();
		GenerateModifiedData();
		GenerateSparseRow(InOwnerTableView->GetHeaderRow().ToSharedRef());
		GenerateExpandedRow(InOwnerTableView->GetHeaderRow().ToSharedRef());
	}

	/** Generates styles used by the widgets */
	void GenerateStyles()
	{
		VSCodeButtonStyle = FAppStyle::Get().GetWidgetStyle<FButtonStyle>("Button");
		VSCodeButtonStyle.SetNormalPadding(FMargin(3.f, 3.f, 3.f, 3.f));
		VSCodeButtonStyle.SetPressedPadding(FMargin(3.f, 4.f, 3.f, 2.f));

		ExpandableAreaStyle = FExpandableAreaStyle();
		ExpandableAreaStyle.SetCollapsedImage(FSlateColorBrush(FLinearColor::Transparent));
		ExpandableAreaStyle.SetExpandedImage(FSlateColorBrush(FLinearColor::Transparent));

		ExpandableButtonStyle = FAppStyle::Get().GetWidgetStyle<FButtonStyle>("SimpleButton");
	#if WITH_EDITOR
		ExpandableButtonStyle.SetHovered(*FAppStyle::Get().GetBrush("ProjectBrowser.ProjectTile.DropShadow"));
		ExpandableButtonStyle.SetPressed(*FAppStyle::Get().GetBrush("ProjectBrowser.ProjectTile.DropShadow"));
	#else
		ExpandableButtonStyle.SetHovered(FSlateNoResource());
		ExpandableButtonStyle.SetPressed(FSlateNoResource());
	#endif

		// Read-only rows can't be selected, so they don't highlight
		if (!IsSelectable())
		{
			ExpandableButtonStyle.SetHovered(ExpandableButtonStyle.Normal);
			ExpandableButtonStyle.SetPressed(ExpandableButtonStyle.Normal);
			ExpandableButtonStyle.SetPressedPadding(ExpandableButtonStyle.NormalPadding);
			ExpandableButtonStyle.SetHoveredForeground(ExpandableButtonStyle.NormalForeground);
			ExpandableButtonStyle.SetPressedForeground(ExpandableButtonStyle.NormalForeground);
		}
	}

	/** Generates rows to display in the 'Summary' expandable area. */
	void GenerateSummaryData()
	{
		using FRevision = FLoreSourceControlConflictData::FRevision;

		const auto AddSummaryRow = [this](const FText& Key, TFunctionRef<FText(const FRevision&)> GetValue, bool bAutoWordWrap)
		{
			TSharedRef<FKeyValues> Row = MakeShared<FKeyValues>();
			Row->Key = Key;
			Row->bAutoWordWrap = bAutoWordWrap;
			for (const FRevision& Revision : Item->Revisions)
			{
				Row->Values.Add(GetValue(Revision));
			}
			SummaryData.Add(Row);
		};

		AddSummaryRow(LOCTEXT("Summary_Size", "Size"), [](const FRevision& Revision)
		{
			return Revision.bDeleted == false ? FText::AsMemory(Revision.Size) : FText::GetEmpty();
		}, false);
		AddSummaryRow(LOCTEXT("Summary_Date", "Date"), [](const FRevision& Revision)
		{
			return Revision.bDeleted == false ? FText::AsDateTime(Revision.DateModified) : FText::GetEmpty();
		}, false);
		AddSummaryRow(LOCTEXT("Summary_SnapshotID", "Revision ID"), [](const FRevision& Revision)
		{
			return Revision.RevisionId != FString() && Revision.RevisionSequence != 0 ? FText::FromString(FString::Printf(TEXT("%llu"), Revision.RevisionSequence)) : FText::GetEmpty();
		}, false);
		AddSummaryRow(LOCTEXT("Summary_SnapshotDescription", "Description"), [](const FRevision& Revision)
		{
			return FText::FromString(Revision.RevisionDescription);
		}, /*bAutoWordWrap=*/true);
	}

	/** Generates rows to display in the 'Modified' expandable area. */
	void GenerateModifiedData()
	{
		using FRevision = FLoreSourceControlConflictData::FRevision;

		// If any revision is deleted, there is no point in displaying tag differences.
		if (Item->Revisions.IsEmpty() || Item->Revisions.ContainsByPredicate([](const FRevision& Revision) { return Revision.bDeleted; }))
		{
			return;
		}

		TSet<FString> Keys;
		for (const FRevision& Revision : Item->Revisions)
		{
			for (const TPair<FString, FString>& Entry : Revision.Tags)
			{
				Keys.Add(Entry.Key);
			}
		}

		for (const FString& Key : Keys)
		{
			// Tag missing from at least one revision.
			const bool bMissing = Item->Revisions.ContainsByPredicate([&Key](const FRevision& Revision) { return !Revision.Tags.Contains(Key); });

			// Tag contained in all revisions but different.
			const bool bDifferent = !bMissing && Item->Revisions.ContainsByPredicate([this, &Key](const FRevision& Revision) { return Revision.Tags[Key] != Item->Revisions[0].Tags[Key]; });

			if (bMissing || bDifferent)
			{
				TSharedRef<FKeyValues> Row = MakeShared<FKeyValues>();
				Row->Key = FText::FromString(Key);
				for (const FRevision& Revision : Item->Revisions)
				{
					const FString* Value = Revision.Tags.Find(Key);
					Row->Values.Add(Value ? FText::FromString(*Value) : FText::GetEmpty());
				}
				ModifiedData.Add(Row);
			}
		}

		// Sort the resulting array.
		ModifiedData.Sort();
	}

	virtual void GenerateSparseRow(const TSharedRef<SHeaderRow>& InColumnHeaders)
	{
		SparseRow->ClearChildren();
		const TIndirectArray<SHeaderRow::FColumn>& Columns = InColumnHeaders->GetColumns();
		const int32 NumColumns = Columns.Num();

		for (int32 ColumnIndex = 0; ColumnIndex < NumColumns; ++ColumnIndex)
		{
			const SHeaderRow::FColumn& Column = Columns[ColumnIndex];
			if (InColumnHeaders->ShouldGeneratedColumn(Column.ColumnId))
			{
				TSharedRef< SWidget > CellContents = GenerateWidgetForColumn(Column.ColumnId);
				if (CellContents != SNullWidget::NullWidget)
				{
					CellContents->SetClipping(EWidgetClipping::OnDemand);
				}

				switch (Column.SizeRule)
				{
				case EColumnSizeMode::Fill:
				{
					TAttribute<float> WidthBinding;
					WidthBinding.BindRaw(&Column, &SHeaderRow::FColumn::GetWidth);

					SparseRow->AddSlot()
						.FillWidth(WidthBinding)
						.HAlign(Column.CellHAlignment)
						.VAlign(Column.CellVAlignment)
						[
							CellContents
						];
				}
				break;

				case EColumnSizeMode::Fixed:
				{
					SparseRow->AddSlot()
						.AutoWidth()
						[
							SNew(SBox)
							.WidthOverride(Column.Width.Get())
							.HAlign(Column.CellHAlignment)
							.VAlign(Column.CellVAlignment)
							.Clipping(EWidgetClipping::OnDemand)
							.MinDesiredHeight_Lambda(
								[this]()
								{
									return bExpanded ? 0 : SLoreSourceControlConflictResolutionWidgetDefs::SparseRow_ItemHeight;
								}
							)
							[
								CellContents
							]
						];
				}
				break;

				case EColumnSizeMode::Manual:
				case EColumnSizeMode::FillSized:
				{
					auto GetColumnWidthAsOptionalSize = [&Column]() -> FOptionalSize
					{
						const float DesiredWidth = Column.GetWidth();
						return FOptionalSize(DesiredWidth);
					};

					TAttribute<FOptionalSize> WidthBinding;
					WidthBinding.Bind(TAttribute<FOptionalSize>::FGetter::CreateLambda(GetColumnWidthAsOptionalSize));

					SparseRow->AddSlot()
						.AutoWidth()
						[
							SNew(SBox)
							.WidthOverride(WidthBinding)
							.HAlign(Column.CellHAlignment)
							.VAlign(Column.CellVAlignment)
							.Clipping(EWidgetClipping::OnDemand)
							[
								CellContents
							]
						];
				}
				break;

				default:
					ensure(false);
					break;
				}
			}
		}
	}

	virtual void GenerateExpandedRow(const TSharedRef<SHeaderRow>& InColumnHeaders)
	{
		const auto NormalizeUserId = [](const FString& UserId)
		{
			return UserId.Replace(TEXT("-"), TEXT(""));
		};

		const auto GetUserNameText = [](const FLoreSourceControlConflictData::FRevision& Revision)
		{
			return FText::FromString(Revision.bYours ? FString::Printf(TEXT("(%s) %s"), *LOCTEXT("You", "You").ToString(), *Revision.UserName) : Revision.UserName);
		};

		const int32 NumRevisions = Item->Revisions.Num();

		// The key column plus one column per revision share the width equally.
		const float PropertyColumnFillWidth = 1.f / float(NumRevisions + 1);

		const auto MakePropertyHeaderRow = [this, NumRevisions, PropertyColumnFillWidth]()
		{
			TSharedRef<SHeaderRow> HeaderRow = SNew(SHeaderRow)
				.Visibility(EVisibility::Collapsed)
				+ SHeaderRow::Column(SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_Key)
				.DefaultLabel(FText())
				.FillWidth(PropertyColumnFillWidth);

			for (int32 Index = 0; Index < NumRevisions; ++Index)
			{
				HeaderRow->AddColumn(
					SHeaderRow::Column(SLoreSourceControlConflictResolutionWidgetDefs::GetColumnIDRevision(Index))
					.DefaultLabel(FText::FromString(Item->Revisions[Index].UserName))
					.FillWidth(PropertyColumnFillWidth)
				);
			}

			return HeaderRow;
		};

		TSharedRef<SHorizontalBox> ThumbnailsBox = SNew(SHorizontalBox);

		TSharedRef<SHorizontalBox> SummaryHeaderBox = SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.FillWidth(PropertyColumnFillWidth)
			[
				SNew(SBox)
				.HeightOverride(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight)
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("ExpandableArea_Summary", "Summary"))
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 8))
				]
			];

		for (int32 Index = 0; Index < NumRevisions; ++Index)
		{
			const FLoreSourceControlConflictData::FRevision& Revision = Item->Revisions[Index];

			ThumbnailsBox->AddSlot()
				.AutoWidth()
				.HAlign(HAlign_Left)
				.Padding(Index > 0 ? 4.f : 0.f, 0.f, Index < NumRevisions - 1 ? 4.f : 0.f, 0.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.f)
					[
						SNew(SButton)
						.ContentPadding(FMargin(0.f, 0.f, 2.f, 2.f))
						.ButtonStyle(&ExpandableButtonStyle)
						.OnClicked(this, &SLoreSourceControlConflictResolutionListRow::OnClickedRevision, Index)
						.ToolTipText(GetSelectButtonToolTip(Index))
						.Visibility(this, &SLoreSourceControlConflictResolutionListRow::GetVisibilitySelectButton, Index)
						[
							SNew(SBorder)
							.Padding(4.f)
							.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
							.BorderBackgroundColor(this, &SLoreSourceControlConflictResolutionListRow::GetBackgroundColorExpanded, Index)
							[
								SNew(SThumbnailLarge)
								.UserId(NormalizeUserId(Revision.UserId))
								.UserName(Revision.UserName)
								.AssetClass(Revision.AssetClass)
								.AssetColor(GetAssetColor(Index))
								.ThumbnailPath(Revision.ThumbFileName)
								.DateModified(Revision.DateModified)
								.IsYou(Revision.bYours)
								.IsDeleted(Revision.bDeleted)
								.IsLoaded(this, &SLoreSourceControlConflictResolutionListRow::IsLoaded, Index)
								.IsChecked(this, &SLoreSourceControlConflictResolutionListRow::IsCheckedCheckBoxState, Index)
								.IsEnabledDiff(this, &SLoreSourceControlConflictResolutionListRow::IsEnabledDiff, Index)
								.IsEnabledFocusViewport(this, &SLoreSourceControlConflictResolutionListRow::IsEnabledFocusViewport, Index)
								.IsEnabledFocusContentBrowser(this, &SLoreSourceControlConflictResolutionListRow::IsEnabledFocusContentBrowser, Index)
								.IsEnabledFocusReferenceViewer(this, &SLoreSourceControlConflictResolutionListRow::IsEnabledFocusReferenceViewer, Index)
								.IsVisibleCheckBox(this, &SLoreSourceControlConflictResolutionListRow::IsSelectable)
								.IsVisibleLoadedState(ConflictController.IsValid())
								.IsVisibleDiff(this, &SLoreSourceControlConflictResolutionListRow::IsVisibleActions, Index)
								.IsVisibleFocusViewport(this, &SLoreSourceControlConflictResolutionListRow::IsVisibleActions, Index)
								.IsVisibleFocusContentBrowser(this, &SLoreSourceControlConflictResolutionListRow::IsVisibleActions, Index)
								.IsVisibleFocusReferenceViewer(this, &SLoreSourceControlConflictResolutionListRow::IsVisibleActions, Index)
								.OnClickedDiff(this, &SLoreSourceControlConflictResolutionListRow::OnClickedDiff)
								.OnClickedFocusViewport(this, &SLoreSourceControlConflictResolutionListRow::OnClickedFocusViewport)
								.OnClickedFocusContentBrowser(this, &SLoreSourceControlConflictResolutionListRow::OnClickedFocusContentBrowser)
								.OnClickedFocusReferenceViewer(this, &SLoreSourceControlConflictResolutionListRow::OnClickedFocusReferenceViewer)
								.OnCheckStateChanged(this, &SLoreSourceControlConflictResolutionListRow::OnCheckBoxStateChanged, Index)
							]
						]
					]
				];

			SummaryHeaderBox->AddSlot()
				.FillWidth(PropertyColumnFillWidth)
				[
					SNew(SBox)
					.HeightOverride(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight)
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Text(GetUserNameText(Revision))
						.Font(FCoreStyle::GetDefaultFontStyle("Bold", 8))
					]
				];
		}

		ExpandedRow->ClearChildren();
		const TIndirectArray<SHeaderRow::FColumn>& Columns = InColumnHeaders->GetColumns();
		const int32 NumColumns = Columns.Num();

		// ColumnID_ExpandLabel
		ExpandedRow->AddSlot()
			.AutoWidth()
			[
				SNew(SBox)
				.WidthOverride(Columns[0].Width.Get())
				.HAlign(Columns[0].CellHAlignment)
				.VAlign(Columns[0].CellVAlignment)
				.Clipping(EWidgetClipping::OnDemand)
			];

		// Remaining column spans over 
		//   ColumnID_AssetLabel
		//   ColumnID_RevisionsLabel
		ExpandedRow->AddSlot()
			.FillWidth(1.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 0.f, 0.f, 8.f)
				[
					ThumbnailsBox
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 0.f, 0.f, 2.f)
				[
					SAssignNew(SummaryArea, SExpandableArea)
					.Visibility_Lambda([this]() { return SummaryData.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
					.InitiallyCollapsed(true)
					.AllowAnimatedTransition(false)
					.OnAreaExpansionChanged(this, &SLoreSourceControlConflictResolutionListRow::OnAreaExpansionChanged)
					.HeaderContent()
					[
						SummaryHeaderBox
					]
					.BodyContent()
					[
						SNew(SBox)
						.Padding(0.f, 0.f, 0.f, 0.f)
						[
							SNew(SListView<TSharedPtr<FKeyValues>>)
							.ListItemsSource(&SummaryData)
							.OnGenerateRow(this, &SLoreSourceControlConflictResolutionListRow::GenerateRowForSummaryList)
							.SelectionMode(ESelectionMode::None)
							.ScrollbarVisibility(EVisibility::Collapsed)
							.HeaderRow(MakePropertyHeaderRow())
						]
					]
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 0.f, 0.f, 2.f)
				[
					SAssignNew(ModifiedArea, SExpandableArea)
					.Visibility(EVisibility::Collapsed)
					.InitiallyCollapsed(true)
					.Style(&ExpandableAreaStyle)
					.HeaderContent()
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.FillWidth(1.f)
						.Padding(16.f, 0.f, 0.f, 0.f)
						[
							SNew(SBox)
							.HeightOverride(SLoreSourceControlConflictResolutionWidgetDefs::Property_ItemHeight)
							.VAlign(VAlign_Center)
							[
								SNew(STextBlock)
								.Text(LOCTEXT("ExpandableArea_Modified", "Modified"))
								.Font(FCoreStyle::GetDefaultFontStyle("Bold", 8))
							]
						]
					]
					.BodyContent()
					[
						SNew(SBox)
						.Padding(0.f, 0.f, 0.f, 0.f)
						[
							SNew(SListView<TSharedPtr<FKeyValues>>)
							.ListItemsSource(&ModifiedData)
							.OnGenerateRow(this, &SLoreSourceControlConflictResolutionListRow::GenerateRowForModifiedList)
							.SelectionMode(ESelectionMode::None)
							.ScrollbarVisibility(EVisibility::Collapsed)
							.HeaderRow(MakePropertyHeaderRow())
						]
					]
				]
			];
	}

	/** Overridden from SMultiColumnTableRow.  Generates a widget for this column of the list row. */
	virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& ColumnName) 
	{
		const auto NormalizeUserId = [](const FString& UserId)
		{
			return UserId.Replace(TEXT("-"), TEXT(""));
		};

		TSharedPtr<SWidget> ItemContentWidget;
		if (ColumnName == SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_ExpandLabel)
		{
			ItemContentWidget = SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						SNew(SExpanderArrow, SharedThis(this))
						.ToolTipText(LOCTEXT("Button_Expand_ToolTip", "Expand conflict information."))
						.StyleSet(&FCoreStyle::Get())
						.ShouldDrawWires(false)
						.Visibility_Lambda([this]() { return IsVisibleExpanderArrow() ? EVisibility::Visible : EVisibility::Collapsed; })
					]
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						SNew(SBox)
						.Padding(4.f, 2.f, 0.f, 2.f)
						.Visibility(GetAssetImage() != nullptr ? EVisibility::Visible : EVisibility::Collapsed)
						.WidthOverride(16.f)
						.HeightOverride(16.f)
						[
							SNew(SImage)
							.Image(GetAssetImage())
							.ToolTipText(GetAssetToolTipText())
						]
					]
				];
		}
		else if (ColumnName == SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_AssetLabel)
		{
			ItemContentWidget = SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.VAlign(VAlign_Center)
					.Padding(4.f, 2.f, 0.f, 2.f)
					[
						SNew(STextBlock)
						.Text(GetAssetNameText())
						.ToolTipText(FText::FromString(Item->FileName))
					]
				];
		}
		else if (ColumnName == SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_RevisionsLabel)
		{
			if (Item->bMergeable)
			{
				// When mergeable, show VS Code functionality.
				ItemContentWidget = SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.HAlign(HAlign_Right)
					.Padding(4.f, 2.f)
					[
						SNew(SButton)
						.ButtonStyle(&VSCodeButtonStyle)
						.OnClicked(this, &SLoreSourceControlConflictResolutionListRow::OnClickedVSCode)
						.Content()
						[
							SNew(SHorizontalBox)
							.ToolTipText(this, &SLoreSourceControlConflictResolutionListRow::GetMergeableToolTip)
							+ SHorizontalBox::Slot()
							.AutoWidth()
							.VAlign(VAlign_Center)
							[
								SNew(SVerticalBox)
								+ SVerticalBox::Slot()
								.AutoHeight()
								[
									SNew(SImage)
									.Image(this, &SLoreSourceControlConflictResolutionListRow::GetMergeableImage)
								]
							]
							+ SHorizontalBox::Slot()
							.VAlign(VAlign_Center)
							.Padding(4.f, 2.f, 4.f, 2.f)
							[
								SNew(STextBlock)
								.Text(this, &SLoreSourceControlConflictResolutionListRow::GetMergeableText)
							]
						]
					];
			}
			else
			{
				static FSlateRoundedBoxBrush ButtonBrush(FStyleColors::White, 4.f);

				// When NOT mergeable, show one select button per revision.
				TSharedRef<SHorizontalBox> SelectButtonsBox = SNew(SHorizontalBox);
				SelectButtons.SetNum(Item->Revisions.Num());

				for (int32 Index = 0; Index < Item->Revisions.Num(); ++Index)
				{
					const FLoreSourceControlConflictData::FRevision& Revision = Item->Revisions[Index];

					TSharedRef<SWidget> CheckBoxColumn = SNew(SImage)
						.Image(this, &SLoreSourceControlConflictResolutionListRow::GetCheckBoxImage, Index)
						.Visibility(this, &SLoreSourceControlConflictResolutionListRow::GetVisibilityCheckBox, Index);

					// Another user's revision shows their avatar below the check box, when resolving.
					if (!Revision.bYours && IsInteractive())
					{
						CheckBoxColumn = SNew(SVerticalBox)
							+ SVerticalBox::Slot()
							.AutoHeight()
							.VAlign(VAlign_Top)
							[
								CheckBoxColumn
							]
							+ SVerticalBox::Slot()
							.VAlign(VAlign_Bottom)
							.Padding(0.f, 0.f, 0.f, 2.f)
							[
								SNew(SAvatar)
								.Identifier(NormalizeUserId(Revision.UserId))
								.Description(Revision.UserName)
								.ToolTipText(FText::FromString(Revision.UserName))
							];
					}

					SelectButtonsBox->AddSlot()
						.AutoWidth()
						.Padding(2.f)
						[
							SAssignNew(SelectButtons[Index], SButton)
							.ContentPadding(0.f)
							.ButtonStyle(&FAppStyle::Get().GetWidgetStyle<FButtonStyle>(IsSelectable() ? "SimpleButton" : "NoBorder"))
							.OnClicked(this, &SLoreSourceControlConflictResolutionListRow::OnClickedRevision, Index)
							.ToolTipText(GetSelectButtonToolTip(Index))
							.Visibility_Lambda([this, Index]() { return IsItemExpanded() ? EVisibility::Collapsed : GetVisibilitySelectButton(Index); })
							[
								SNew(SBorder)
								.BorderImage(&ButtonBrush)
								.BorderBackgroundColor(this, &SLoreSourceControlConflictResolutionListRow::GetBackgroundColorSparse, Index)
								.Padding(4.f, 2.f)
								[
									SNew(SHorizontalBox)
									+ SHorizontalBox::Slot()
									.AutoWidth()
									.HAlign(HAlign_Center)
									.VAlign(Revision.bYours || !IsInteractive() ? VAlign_Top : VAlign_Fill)
									.Padding(0.f, 0.f, 2.f, 0.f)
									[
										CheckBoxColumn
									]
									+ SHorizontalBox::Slot()
									.AutoWidth()
									.VAlign(VAlign_Center)
									[
										SNew(SThumbnailSmall)
										.AssetClass(Revision.AssetClass)
										.AssetColor(GetAssetColor(Index))
										.ThumbnailPath(Revision.ThumbFileName)
										.IsDeleted(Revision.bDeleted)
										.IsChecked(this, &SLoreSourceControlConflictResolutionListRow::IsCheckedCheckBoxState, Index)
									]
								]
							]
						];
				}

				ItemContentWidget = SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.f)
					.HAlign(HAlign_Center)
					[
						SelectButtonsBox
					];
			}
		}

		return ItemContentWidget.ToSharedRef();
	}

	TSharedRef<ITableRow> GenerateRowForSummaryList(TSharedPtr<FKeyValues> InItem, const TSharedRef<STableViewBase>& OwnerTable)
	{
		TSharedRef<ITableRow> Row =
			SNew(SLoreSourceControlConflictResolutionPropertyListRow, OwnerTable)
			.Item(InItem);

		return Row;
	}

	TSharedRef<ITableRow> GenerateRowForModifiedList(TSharedPtr<FKeyValues> InItem, const TSharedRef<STableViewBase>& OwnerTable)
	{
		TSharedRef<ITableRow> Row =
			SNew(SLoreSourceControlConflictResolutionPropertyListRow, OwnerTable)
			.Item(InItem);

		return Row;
	}

	virtual void ToggleExpansion() override
	{
		if (IsVisibleExpanderArrow())
		{
			bExpanded = !bExpanded;
		}

		if (TSharedPtr<STableViewBase> ListView = ListWidget.Pin())
		{
			ListView->RequestListRefresh();
		}
	}

	virtual bool IsItemExpanded() const override
	{
		return bExpanded;
	}

	virtual int32 DoesItemHaveChildren() const override
	{
		return 1; /* Simulate children to ensure the SExpanderArrow becomes visible */
	}

public:
	EVisibility GetVisibilitySelectButton(int32 Index) const
	{
		// Read-only rows keep their children (focus buttons, tooltips) hit-testable, but the select button itself is not.
		return IsSelectable() ? EVisibility::Visible : EVisibility::SelfHitTestInvisible;
	}

	EVisibility GetVisibilityCheckBox(int32 Index) const
	{
		return IsSelectable() ? EVisibility::Visible : EVisibility::Hidden;
	}
	
	bool IsInteractive() const
	{
		return Item->ConflictState != EConflictState::None;
	}

	bool IsSelectable() const
	{
		return ConflictController ? IsInteractive() : CompareController->IsAppliable(Item->FileName);
	}

	bool IsVisibleActions(int32 Index) const
	{
		if (IsInteractive())
		{
			return IsCheckedCheckBoxState(Index);
		}

		// Without any revision on disk, as when comparing revisions, the actions are shown on the last revision
		const bool bAnyLoaded = Item->Revisions.ContainsByPredicate([](const FLoreSourceControlConflictData::FRevision& Revision) { return Revision.bOnDisk; });
		return bAnyLoaded ? IsLoaded(Index) : Index == Item->Revisions.Num() - 1;
	}

	bool IsLoaded(int32 Index) const
	{
		return Item->Revisions[Index].bOnDisk;
	}

	bool IsCheckedCheckBoxState(int32 Index) const
	{
		return CheckedRevisionIndex.Get() == Index;
	}

	bool IsEnabledDiff(int32 Index) const
	{
		const bool bAnyDeleted = Item->Revisions.ContainsByPredicate([](const FLoreSourceControlConflictData::FRevision& Revision) { return Revision.bDeleted; });
		return IsVisibleActions(Index) && CompareController->IsDiffable(Item->FileName) && !bAnyDeleted;
	}

	bool IsEnabledFocusViewport(int32 Index) const
	{
		return IsVisibleActions(Index) && CompareController->IsFocusableInViewport(Item->FileName) && !Item->Revisions[Index].bDeleted;
	}
	
	bool IsEnabledFocusContentBrowser(int32 Index) const
	{
		return IsVisibleActions(Index) && CompareController->IsFocusableInContentBrowser(Item->FileName) && !Item->Revisions[Index].bDeleted;
	}
	
	bool IsEnabledFocusReferenceViewer(int32 Index) const
	{
		return IsVisibleActions(Index) && CompareController->IsFocusableInReferenceViewer(Item->FileName) && !Item->Revisions[Index].bDeleted;
	}

	bool IsVisibleExpanderArrow() const
	{
		return !Item->bMergeable;
	}

	bool IsVisibleCheckMark() const
	{
		if (Item->bMergeable)
		{
			return ResolveState.Get() == EConflictResolveState::Merge || ResolveState.Get() == EConflictResolveState::AutoMerge;
		}
		else
		{
			for (int32 Index = 0; Index < Item->Revisions.Num(); ++Index)
			{
				if (IsCheckedCheckBoxState(Index))
				{
					return true;
				}
			}
			return false;
		}
	}

	bool IsResolved() const
	{
		return (ResolveState.Get() != EConflictResolveState::None);
	}

	void OnCheckBoxStateChanged(ECheckBoxState InCheckBoxState, int32 Index)
	{
		if (!IsSelectable())
		{
			return;
		}

		if (InCheckBoxState == ECheckBoxState::Checked)
		{
			OnRevisionChecked.ExecuteIfBound(Item, Index);
		}
		else if (IsCheckedCheckBoxState(Index))
		{
			OnRevisionChecked.ExecuteIfBound(Item, INDEX_NONE);
		}
	}

	void OnAreaExpansionChanged(bool bIsExpanded)
	{
		ModifiedArea->SetExpanded(bIsExpanded);
		ModifiedArea->SetVisibility(bIsExpanded && !ModifiedData.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed);
	}

	FReply OnClickedRevision(int32 Index)
	{
		OnCheckBoxStateChanged(ECheckBoxState::Checked, Index);
		return FReply::Handled();
	}

	FReply OnClickedDiff()
	{
		OnDiff.ExecuteIfBound(Item);
		return FReply::Handled();
	}

	FReply OnClickedFocusViewport()
	{
		OnFocusViewport.ExecuteIfBound(Item);
		return FReply::Handled();
	}

	FReply OnClickedFocusContentBrowser()
	{
		OnFocusContentBrowser.ExecuteIfBound(Item);
		return FReply::Handled();
	}

	FReply OnClickedFocusReferenceViewer()
	{
		OnFocusReferenceViewer.ExecuteIfBound(Item);
		return FReply::Handled();
	}

	FReply OnClickedVSCode()
	{
		if (Item->bMergeable && !IsInteractive())
		{
			CompareController->DiffVisualStudioCode(Item->FileName);
			return FReply::Handled();
		}

		if (Item->bMergeable)
		{
			if (ResolveState.Get() == EConflictResolveState::Merge)
			{
				CompareController->FocusVisualStudioCode(Item->FileName);
				return FReply::Handled();
			}
			if (ResolveState.Get() == EConflictResolveState::AutoMerge)
			{
				CompareController->FocusVisualStudioCode(Item->FileName);
				return FReply::Handled();
			}

			if (ConflictController)
			{
				ConflictController->MergeVisualStudioCode(Item->FileName);
			}
			return FReply::Handled();
		}

		return FReply::Handled();
	}

	FText GetSelectButtonToolTip(int32 Index) const
	{
		if (!ConflictController)
		{
			return LOCTEXT("ToolTip_Apply", "Check this revision to apply it as local changes.");
		}
		else if (!IsInteractive())
		{
			return FText::GetEmpty();
		}
		else if (Item->Revisions[Index].bYours)
		{
			return LOCTEXT("ToolTip_Mine", "Keep current version.");
		}
		else
		{
			return LOCTEXT("ToolTip_Theirs", "Keep incoming version (just merged or synced).");
		}
	}

	FSlateColor GetAssetColor(int32 Index) const
	{
		const FLoreSourceControlConflictData::FRevision& Revision = Item->Revisions[Index];
		return Revision.bDeleted ? FLinearColor::Transparent : Revision.AssetColor;
	}

	FSlateColor GetBackgroundColorSparse(int32 Index) const
	{
		return IsCheckedCheckBoxState(Index) ? FLinearColor::FromSRGBColor(FColor::FromHex("#263443")) : FStyleColors::Transparent;
	}

	FSlateColor GetBackgroundColorExpanded(int32 Index) const
	{
		return IsCheckedCheckBoxState(Index) ? FLinearColor::FromSRGBColor(FColor::FromHex("#263443")) : FStyleColors::Panel;
	}

	FText GetMergeableText() const
	{
		if (Item->bMergeable && !IsInteractive())
		{
			return LOCTEXT("Mergeable_CompareVSCode", "Compare in VS Code");
		}

		if (Item->bMergeable)
		{
			if (ResolveState.Get() == EConflictResolveState::Merge)
			{
				return LOCTEXT("Mergeable_Resolved", "Resolved");
			}
			if (ResolveState.Get() == EConflictResolveState::AutoMerge)
			{
				return LOCTEXT("Mergeable_AutoResolved", "Auto-resolved");
			}

			return LOCTEXT("Mergeable_ResolveVSCode", "Resolve in VS Code");
		}

		return FText::GetEmpty();
	}

	FText GetMergeableToolTip() const
	{
		if (Item->bMergeable && !IsInteractive())
		{
			return LOCTEXT("Mergeable_CompareVSCode_ToolTip", "Click here to compare the revisions in your source code editor.");
		}

		if (Item->bMergeable)
		{
			if (ResolveState.Get() == EConflictResolveState::Merge)
			{
				return LOCTEXT("Mergeable_Resolved_ToolTip", "You have already resolved this conflict. Click here to review in your source code editor.");
			}
			if (ResolveState.Get() == EConflictResolveState::AutoMerge)
			{
				return LOCTEXT("Mergeable_AutoResolved_ToolTip", "This conflict has been automatically resolved. Click here to review in your source code editor.");
			}

			return LOCTEXT("Mergeable_ResolveVSCode_ToolTip", "You have to resolve this conflict. Click here to do so using your source code editor.");
		}

		return FText::GetEmpty();
	}

	FText GetAssetNameText() const
	{
		FString AssetName = Item->GetAssetName();
		if (!AssetName.IsEmpty())
		{
			return FText::FromString(AssetName);
		}

		const FSlateBrush* AssetImage = GetAssetImage();
		if (AssetImage != nullptr)
		{
			// Extension not needed as we display an asset icon.
			return FText::FromString(FPaths::GetBaseFilename(Item->FileName));
		}
		else
		{
			return FText::FromString(FPaths::GetCleanFilename(Item->FileName));
		}
	}

	FText GetAssetToolTipText() const
	{
		const FString Extension = FPaths::GetExtension(Item->FileName);
		if (Extension == TEXT("verse"))
		{
			return LOCTEXT("Verse", "Verse");
		}
		return FText::GetEmpty();
	}

	const FSlateBrush* GetAssetImage() const
	{
		const FString Extension = FPaths::GetExtension(Item->FileName);
		if (Extension == TEXT("verse"))
		{
			return GetVerseImage();
		}
		return nullptr;
	}

	const FSlateBrush* GetVerseImage() const
	{
		if (const ISlateStyle* SolarisEditorStyle = FSlateStyleRegistry::FindSlateStyle("SolarisEditorStyle"))
		{
			return SolarisEditorStyle->GetBrush("SolarisEditor.VerseIcon");
		}
		else
		{
			return FAppStyle::Get().GetBrush("Icons.C++");
		}
	}

	const FSlateBrush* GetMergeableImage() const
	{
		if (Item->bMergeable)
		{
			if (ResolveState.Get() == EConflictResolveState::Merge)
			{
				return FAppStyle::Get().GetBrush("Icons.Check");
			}
			if (ResolveState.Get() == EConflictResolveState::AutoMerge)
			{
				return FAppStyle::Get().GetBrush("Icons.Check");
			}
		}

		return nullptr;
	}

	const FSlateBrush* GetOpenExternalImage() const
	{
		if (const ISlateStyle* RevisionControlStyle = FSlateStyleRegistry::FindSlateStyle("DefaultRevisionControlStyle"))
		{
			return RevisionControlStyle->GetBrush("RevisionControl.ConflictResolution.OpenExternal");
		}
		return FAppStyle::Get().GetBrush("Icons.CircleArrowUp");
	}

	const FSlateBrush* GetCheckBoxImage(int32 Index) const
	{
		const FCheckBoxStyle& AppStyle_RadioButton = FAppStyle::GetWidgetStyle<FCheckBoxStyle>("RadioButton");

		bool bChecked = IsCheckedCheckBoxState(Index);
		bool bPressed = SelectButtons[Index]->IsPressed();
		bool bHovered = SelectButtons[Index]->IsHovered();

		if (bChecked)
		{
			if (bPressed)
			{
				return &AppStyle_RadioButton.CheckedPressedImage;
			}
			if (bHovered)
			{
				return &AppStyle_RadioButton.CheckedHoveredImage;
			}
			return &AppStyle_RadioButton.CheckedImage;
		}
		else
		{
			if (bPressed)
			{
				return &AppStyle_RadioButton.UncheckedPressedImage;
			}
			if (bHovered)
			{
				return &AppStyle_RadioButton.UncheckedHoveredImage;
			}
			return &AppStyle_RadioButton.UncheckedImage;
		}
	}

private:

	/** Weak reference to the SLoreSourceControlConflictWarningWidget that owns our list. */
	TWeakPtr<SLoreSourceControlConflictResolutionWidget> ConflictWidget;

	/** The list widget that owns the row */
	TWeakPtr<STableViewBase> ListWidget;

	/** The controller that drives the widget. */
	TSharedPtr<ILoreSourceControlCompareController> CompareController;

	/** The same controller, when the widget resolves conflicts */
	TSharedPtr<ILoreSourceControlConflictResolutionController> ConflictController;

	/** The item associated with this row. */
	TSharedPtr<FLoreSourceControlConflictData> Item;

	/** The handler to call when a revision is checked, or unchecked with INDEX_NONE. */
	FOnRevisionChecked OnRevisionChecked;

	/** The handler to call on any item actions. */
	FOnItemAction OnDiff;
	FOnItemAction OnFocusViewport;
	FOnItemAction OnFocusContentBrowser;
	FOnItemAction OnFocusReferenceViewer;

	/** The widgets associated with this row. */
	TSharedPtr<SHorizontalBox> SparseRow;
	TSharedPtr<SHorizontalBox> ExpandedRow;

	/** The widgets associated with the expandable area's. */
	TSharedPtr<SExpandableArea> SummaryArea;
	TSharedPtr<SExpandableArea> ModifiedArea;

	/** The select button of each revision */
	TArray<TSharedPtr<SButton>> SelectButtons;

	/** The 'summary' data */
	TArray<TSharedPtr<FKeyValues>> SummaryData;

	/** The 'modified' data */
	TArray<TSharedPtr<FKeyValues>> ModifiedData;

	/** The ResolveState */
	TAttribute<EConflictResolveState> ResolveState;

	/** The index of the checked revision, or INDEX_NONE */
	TAttribute<int32> CheckedRevisionIndex;

	/** Styles */
	FButtonStyle ExpandableButtonStyle;
	FButtonStyle VSCodeButtonStyle;
	FExpandableAreaStyle ExpandableAreaStyle;

	/** State booleans */
	bool bExpanded = false;
};

/** Widget: ConflictResolution */
class SLoreSourceControlConflictResolutionWidget
	: public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SLoreSourceControlConflictResolutionWidget) { }

		SLATE_ARGUMENT(TSharedPtr<SWindow>, Window);
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlCompareController>, CompareController);
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlConflictResolutionController>, ConflictController);

	SLATE_END_ARGS()

public:
	/**
	 * Constructs the widget.
	 *
	 * @param InArgs - Construction arguments.
	 */
	void Construct(const FArguments& InArgs)
	{
		bPendingRefresh = false;
		bPendingConfirm = false;

		CompareController = InArgs._CompareController;
		ConflictController = InArgs._ConflictController;
		ConflictsChangedDelegate = CompareController->RegisterSourceControlConflictsChanged(
			FLoreSourceControlConflictsChanged::FDelegate::CreateSP(this, &SLoreSourceControlConflictResolutionWidget::OnSourceControlConflictsChanged)
		);

		ClearButtonStyle = FAppStyle::Get().GetWidgetStyle<FButtonStyle>("Button");
		ClearButtonStyle.SetNormalPadding(FMargin(3.f, 3.f, 3.f, 3.f));
		ClearButtonStyle.SetPressedPadding(FMargin(3.f, 4.f, 3.f, 2.f));

		ChildSlot
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.Padding(0.f)
			[
				MakeConflictsView()
			]
			+ SVerticalBox::Slot()
			.Padding(0.f)
			[
				MakeConflictsUpcomingView()
			]
			+ SVerticalBox::Slot()
			.Padding(0.f)
			[
				MakeNoConflictsView()
			]
			+ SVerticalBox::Slot()
			.Padding(0.f)
			[
				MakeNoRevisionControlView()
			]
			+ SVerticalBox::Slot()
			.Padding(0.f)
			[
				MakeThrobberView()
			]
		];

		RequestConflicts();
	}

	/** Destructor */
	virtual ~SLoreSourceControlConflictResolutionWidget()
	{
		if (!IsEngineExitRequested())
		{
			CompareController->UnregisterSourceControlConflictsChanged(ConflictsChangedDelegate);
			ConflictsChangedDelegate.Reset();
		}
	}

private:
	/** Constructs the conflicts view, visible when there are unresolved conflicts */
	TSharedRef<SWidget> MakeConflictsView()
	{
		return SNew(SVerticalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetConflictsViewVisibility)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Fill)
			.VAlign(VAlign_Center)
			.Padding(4.f, 0.f)
			[
				MakeHeaderBar()
			]
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Fill)
			.VAlign(VAlign_Top)
			.Padding(4.f, 0.f)
			[
				MakeContentPanel()
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Fill)
			.VAlign(VAlign_Center)
			.Padding(4.f, 0.f)
			[
				MakeFooterBar()
			];
	}

	/** Constructs the conflicts upcoming view, visible when there are upcoming conflicts */
	TSharedRef<SWidget> MakeConflictsUpcomingView()
	{
		return SNew(SVerticalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetConflictsUpcomingViewVisibility)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot()
					.HAlign(HAlign_Center)
					.Padding(4.f, 4.f)
					[
						SNew(SImage)
						.Image(FAppStyle::Get().GetBrush("Icons.WarningWithColor.Large"))
					]
					+ SVerticalBox::Slot()
					.HAlign(HAlign_Center)
					.VAlign(VAlign_Center)
					.Padding(4.f, 4.f)
					.AutoHeight()
					[
						SNew(STextBlock)
						.Text(LOCTEXT("ConflictsUpcoming", "Some of your local changes conflict with later revisions on the project. Sync or Commit to review and address these issues."))
						.WrapTextAt(300.f)
					]
				]
			];
	}

	/** Constructs the empty view, visible when there are no conflicts */
	TSharedRef<SWidget> MakeNoConflictsView()
	{
		return SNew(SVerticalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetNoConflictsViewVisibility)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("NoConflicts", "Nothing to see here..."))
				]
			];
	}

	/** Constructs the empty view, visible when there is no revision control */
	TSharedRef<SWidget> MakeNoRevisionControlView()
	{
		return SNew(SVerticalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetNoRevisionControlViewVisibility)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(LOCTEXT("NoRevisionControl", "Connect to Lore."))
				]
			];
	}

	/** Constructs the throbber view, when an operation is busy */
	TSharedRef<SWidget> MakeThrobberView()
	{
		return SNew(SVerticalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetThrobberViewVisibility)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(SThrobber)
				]
			];
	}

	/** Constructs the header bar of the conflicts view */
	TSharedRef<SWidget> MakeHeaderBar()
	{
	#if WITH_EDITOR
		const FSlateBrush* Icon = FAppStyle::Get().GetBrush("MaterialEditor.CameraHome");
	#else
		const FSlateBrush* Icon = FAppStyle::Get().GetBrush("Icons.cylinder");
	#endif

		return SNew(SHorizontalBox)
			.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetConflictControlsVisibility)
			+ SHorizontalBox::Slot()
			.Padding(4.f, 4.f)
			[
				SNew(STextBlock)
				.Text(this, &SLoreSourceControlConflictResolutionWidget::GetHeaderBarText)
				.Margin(4.f)
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.HAlign(HAlign_Right)
			.VAlign(VAlign_Center)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(SButton)
						.Text(LOCTEXT("Header_AllMine", "All Current"))
						.ToolTipText_Lambda([this]() {
							if (const FLoreSourceControlConflictData::FRevision* IncomingRevision = FindIncomingRevision())
							{
								const uint64 RevisionNumberIncoming = IncomingRevision->RevisionSequence;
								if (RevisionNumberIncoming > 0)
								{
									const FString BranchName = IncomingRevision->RevisionBranchName;
									return FText::Format(
										LOCTEXT("Header_AllMine_ToolTip", "The changes in revision {0} on '{1}' will be ignored in favor of your local conflicting changes."),
										{ RevisionNumberIncoming, FText::FromString(BranchName)}
									);
								}
							}
							return FText::GetEmpty();
						})
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedAllMine)
						.IsEnabled(this, &SLoreSourceControlConflictResolutionWidget::IsEnabledAllMine)
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.Padding(4.f, 0.f)
					[
						SNew(SButton)
							.Text(LOCTEXT("Header_AllTheirs", "All Incoming"))
							.ToolTipText_Lambda([this]() {
								if (const FLoreSourceControlConflictData::FRevision* IncomingRevision = FindIncomingRevision())
								{
									const uint64 RevisionNumberIncoming = IncomingRevision->RevisionSequence;
									if (RevisionNumberIncoming > 0)
									{
										const FString BranchName = IncomingRevision->RevisionBranchName;
										return FText::Format(
											LOCTEXT("Header_AllTheirs_ToolTip", "The changes in revision {0} on '{1}' will overwrite your local conflicting changes."),
											{ RevisionNumberIncoming, FText::FromString(BranchName) }
										);
									}
								}
								return FText::GetEmpty();
							})
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedAllTheirs)
						.IsEnabled(this, &SLoreSourceControlConflictResolutionWidget::IsEnabledAllTheirs)
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.Padding(4.f, 0.f)
					[
						SNew(SButton)
						.ButtonStyle(&ClearButtonStyle)
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedClear)
						.IsEnabled(this, &SLoreSourceControlConflictResolutionWidget::IsEnabledClear)
						.ToolTipText(LOCTEXT("Header_Clear_ToolTip", "Reset your selection(s)."))
						.Content()
						[
							SNew(SImage)
							.Image(GetClearAllImage())
						]
					]
				]
			];
	}

	/** Constructs the list view of the conflicts view */
	TSharedRef<SWidget> MakeContentPanel()
	{
		TSharedPtr<SHeaderRow> ListViewHeaderRow;
		ListViewHeaderRow = SNew(SHeaderRow);
		ListViewHeaderRow->SetVisibility(EVisibility::Collapsed);

		ListViewHeaderRow->AddColumn(
			SHeaderRow::Column(SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_ExpandLabel)
			.DefaultLabel(FText())
			.FixedWidth(14.f)
		);

		ListViewHeaderRow->AddColumn(
			SHeaderRow::Column(SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_AssetLabel)
			.DefaultLabel(LOCTEXT("ColumnLabel_Asset", "Asset"))
			.FillWidth(0.5f)
		);

		ListViewHeaderRow->AddColumn(
			SHeaderRow::Column(SLoreSourceControlConflictResolutionWidgetDefs::ColumnID_RevisionsLabel)
			.DefaultLabel(ConflictController ? LOCTEXT("ColumnLabel_MineTheirs", "Mine / Theirs") : LOCTEXT("ColumnLabel_OtherSelected", "Other / Selected"))
			.FixedWidth(215)
			.HAlignCell(HAlign_Right)
		);

		return SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.Padding(0.f)
			[
				SNew(SBorder)
				.Padding(0.f)
				.Visibility_Lambda([this]() -> EVisibility
				{
					return Items.Num() > 0 ? EVisibility::Visible : EVisibility::Collapsed;
				})
				[
					SNew(SBorder)
					.Padding(0.f)
					[
						SAssignNew(ListView, SExpandableListView<TSharedPtr<FLoreSourceControlConflictData>>)
						.ListItemsSource(&Items)
						.OnGenerateRow(this, &SLoreSourceControlConflictResolutionWidget::OnGenerateRowForList)
						.HeaderRow(ListViewHeaderRow)
						.SelectionMode(ESelectionMode::None)
					]
				]
			];
	}

	/** Constructs the footer of the conflicts view */
	TSharedRef<SWidget> MakeFooterBar()
	{
		if (!ConflictController)
		{
			return SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
				.BorderBackgroundColor(FStyleColors::Panel)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.0f)
					.HAlign(HAlign_Left)
					.VAlign(VAlign_Center)
					.Padding(4.f)
					[
						SNew(STextBlock)
						.Text_Lambda([this]()
						{
							return FText::Format(LOCTEXT("FooterBar_Selected", "{0} Selected"), ApplyRevisions.Num());
						})
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.HAlign(HAlign_Right)
					.VAlign(VAlign_Center)
					.Padding(4.f)
					[
						SNew(SPrimaryButton)
						.Text(LOCTEXT("Button_Apply", "Apply as Local Changes"))
						.ToolTipText_Lambda([this]()
						{
							return ApplyRevisions.IsEmpty()
								? LOCTEXT("Button_Apply_ToolTip_None", "Check a revision of a file to apply it as local changes.")
								: LOCTEXT("Button_Apply_ToolTip", "Writes the checked revisions into your project as local changes, which you can commit or revert.");
						})
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedApply)
						.IsEnabled_Lambda([this]() { return !ApplyRevisions.IsEmpty(); })
					]
				];
		}
		else
		{
			return SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
				.BorderBackgroundColor(FStyleColors::Panel)
				.Visibility(this, &SLoreSourceControlConflictResolutionWidget::GetConflictControlsVisibility)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.FillWidth(1.0f)
					.HAlign(HAlign_Left)
					.VAlign(VAlign_Center)
					.Padding(4.f)
					[
						SNew(STextBlock)
						.Text(this, &SLoreSourceControlConflictResolutionWidget::GetFooterBarConflictsText)
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.HAlign(HAlign_Right)
					.VAlign(VAlign_Center)
					.Padding(4.f)
					[
						SNew(SPrimaryButton)
						.Text(this, &SLoreSourceControlConflictResolutionWidget::GetReloadLevelText)
						.ToolTipText(this, &SLoreSourceControlConflictResolutionWidget::GetReloadLevelToolTip)
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedReloadLevel)
						.IsEnabled(this, &SLoreSourceControlConflictResolutionWidget::IsEnabledReloadLevel)
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.HAlign(HAlign_Right)
					.VAlign(VAlign_Center)
					.Padding(4.f)
					[
						SNew(SPrimaryButton)
						.Icon(FCoreStyle::Get().GetBrush("Icons.Check"))
						.Text(this, &SLoreSourceControlConflictResolutionWidget::GetResolveConflictsText)
						.ToolTipText(this, &SLoreSourceControlConflictResolutionWidget::GetResolveConflictsToolTip)
						.OnClicked(this, &SLoreSourceControlConflictResolutionWidget::OnClickedResolveConflicts)
						.IsEnabled(this, &SLoreSourceControlConflictResolutionWidget::IsEnabledResolveConflicts)
					]
				];
		}
	}

public:
	/** Public event handlers */
	void OnRevisionChecked(const TSharedPtr<FLoreSourceControlConflictData>& InItem, int32 InRevisionIndex)
	{
		if (ConflictController)
		{
			const EConflictResolveState ResolveState = InRevisionIndex == INDEX_NONE
				? EConflictResolveState::None
				: (InItem->Revisions[InRevisionIndex].bYours ? EConflictResolveState::Mine : EConflictResolveState::Theirs);
			Selections.Add(InItem->FileName, ResolveState);
		}
		else
		{
			// Without a header to clear the selection, checking the checked revision of a compared file again unchecks it
			const int32* ApplyRevision = ApplyRevisions.Find(InItem->FileName);
			if (InRevisionIndex == INDEX_NONE || (ApplyRevision && *ApplyRevision == InRevisionIndex))
			{
				ApplyRevisions.Remove(InItem->FileName);
			}
			else
			{
				ApplyRevisions.Add(InItem->FileName, InRevisionIndex);
			}
		}
	}

	void OnDiff(const TSharedPtr<FLoreSourceControlConflictData>& InItem)
	{
		CompareController->Diff(InItem->FileName);
	}

	void OnFocusViewport(const TSharedPtr<FLoreSourceControlConflictData>& InItem)
	{
		ApplySelectionsIfChanged(InItem);

		CompareController->FocusViewport(InItem->FileName);
	}

	void OnFocusContentBrowser(const TSharedPtr<FLoreSourceControlConflictData>& InItem)
	{
		ApplySelectionsIfChanged(InItem);

		CompareController->FocusContentBrowser(InItem->FileName);
	}

	void OnFocusReferenceViewer(const TSharedPtr<FLoreSourceControlConflictData>& InItem)
	{
		ApplySelectionsIfChanged(InItem);

		CompareController->FocusReferenceViewer(InItem->FileName);
	}

private:
	/** Texts */

	FText GetHeaderBarText() const
	{
		const FText& RevisionText = GetRevisionTextIncomingExtended();
		return FText::Format(LOCTEXT("Header_Bar_Text", "Conflicts with {0}"), RevisionText);
	}

	FText GetFooterBarConflictsText() const
	{
		int32 NumRemaining = GetNumRemaining();
		return FText::Format(LOCTEXT("FooterBar_Conflicts", "{0} {0}|plural(one=Conflict,other=Conflicts) Remaining"), NumRemaining);
	}

	FText GetResolveConflictsText() const
	{
		int32 NumInConflict = GetNumInConflict();
		return FText::Format(LOCTEXT("Button_ResolveConflicts", "Resolve {0}|plural(one=Conflict,other=Conflicts)"), NumInConflict);
	}

	FText GetResolveConflictsToolTip() const
	{
		return LOCTEXT("Button_ResolveConflicts_ToolTip", "Conclude conflict resolution using your selected choice(s).");
	}

	FText GetReloadLevelText() const
	{
		return LOCTEXT("Button_ReloadLevel", "Reload level to preview");
	}

	FText GetReloadLevelToolTip() const
	{
		return LOCTEXT("Button_ReloadLevel_ToolTip", "Reloads the level to apply your selection(s) in the viewport.");
	}

	/** The incoming revision of the conflicts, which all come from the same merge or sync */
	const FLoreSourceControlConflictData::FRevision* FindIncomingRevision() const
	{
		return (Items.Num() > 0) ? Items[0]->Revisions.FindByPredicate([](const FLoreSourceControlConflictData::FRevision& Revision) { return !Revision.bYours; }) : nullptr;
	}

	FText GetRevisionTextIncoming() const
	{
		if (const FLoreSourceControlConflictData::FRevision* IncomingRevision = FindIncomingRevision())
		{
			uint64 RevisionNumber = IncomingRevision->RevisionSequence;
			if (RevisionNumber != 0)
			{
				return FText::Format(LOCTEXT("Revision_Text", "{0}"), RevisionNumber);
			}
		}
		return FText::FromString(TEXT("?"));
	}

	FText GetRevisionTextIncomingExtended() const
	{
		if (const FLoreSourceControlConflictData::FRevision* IncomingRevision = FindIncomingRevision())
		{
			const uint64 RevisionNumber = IncomingRevision->RevisionSequence;
			if (RevisionNumber != 0)
			{
				const FString BranchName = IncomingRevision->RevisionBranchName;
				return FText::Format(LOCTEXT("Revision_Text_Extended", "{0}@{1}"), { FText::FromString(BranchName), RevisionNumber });
			}
		}
		return LOCTEXT("Revision_Text_Extended_Unknown", "Revision ?");
	}

private:
	/** Visibility */

	EVisibility GetConflictsViewVisibility() const
	{
		int32 NumConflicted = GetNumConflicted();
		return (NumConflicted > 0) && !bPendingRefresh && !bPendingConfirm && IsAvailableLoreSourceControl()
			? EVisibility::Visible
			: EVisibility::Collapsed;
	}

	EVisibility GetConflictsUpcomingViewVisibility() const
	{
		int32 NumConflicted = GetNumConflicted();
		int32 NumUpcoming = ConflictController ? ConflictController->GetNumConflictsUpcoming() : 0;
		return (NumConflicted <= 0) && (NumUpcoming > 0) && !bPendingRefresh && !bPendingConfirm && IsAvailableLoreSourceControl()
			? EVisibility::Visible
			: EVisibility::Collapsed;
	}

	EVisibility GetNoConflictsViewVisibility() const
	{
		int32 NumConflicted = GetNumConflicted();
		int32 NumUpcoming = ConflictController ? ConflictController->GetNumConflictsUpcoming() : 0;
		return (NumConflicted <= 0) && (NumUpcoming <= 0) && !bPendingRefresh && !bPendingConfirm && IsAvailableLoreSourceControl()
			? EVisibility::Visible
			: EVisibility::Collapsed;
	}

	EVisibility GetNoRevisionControlViewVisibility() const
	{
		return IsAvailableLoreSourceControl()
			? EVisibility::Collapsed
			: EVisibility::Visible;
	}

	EVisibility GetThrobberViewVisibility() const
	{
		return bPendingRefresh || bPendingConfirm
			? EVisibility::Visible
			: EVisibility::Collapsed;
	}

	/** The header and footer bars are hidden when every item is read-only */
	EVisibility GetConflictControlsVisibility() const
	{
		const bool bAnyInConflict = Items.ContainsByPredicate([](const TSharedPtr<FLoreSourceControlConflictData>& Item) { return Item->ConflictState != EConflictState::None; });
		return bAnyInConflict
			? EVisibility::Visible
			: EVisibility::Collapsed;
	}

private:
	/** Property accessors */

	int32 GetNumConflicted() const
	{
		return Items.Num();
	}

	int32 GetNumInConflict() const
	{
		int32 NumInConflict = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			if (ConflictStates[Item->FileName] != EConflictState::None)
			{
				++NumInConflict;
			}
		}

		return NumInConflict;
	}

	int32 GetNumRemaining() const
	{
		return GetNumInConflict() - GetNumResolved();
	}

	int32 GetNumMergeable() const
	{
		int32 NumMergeable = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			if (Item->bMergeable)
			{
				++NumMergeable;
			}
		}

		return NumMergeable;
	}

	int32 GetNumResolved() const
	{
		int32 NumResolved = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			EConflictResolveState ResolveState = Selections[Item->FileName];
			const bool bInConflict = ConflictStates[Item->FileName] != EConflictState::None;
			if (ResolveState != EConflictResolveState::None && bInConflict)
			{
				++NumResolved;
			}
		}

		return NumResolved;
	}

	int32 GetNumSelected() const
	{
		int32 NumSelected = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			EConflictResolveState ResolveState = Selections[Item->FileName];
			if (ResolveState == EConflictResolveState::Mine || ResolveState == EConflictResolveState::Theirs)
			{
				const bool bMergeable = Mergeable[Item->FileName];
				const bool bInConflict = ConflictStates[Item->FileName] != EConflictState::None;
				if (!bMergeable && bInConflict)
				{
					++NumSelected;
				}
			}
		}

		return NumSelected;
	}

	int32 GetNumMine() const
	{
		int32 NumMine = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			EConflictResolveState ResolveState = Selections[Item->FileName];
			if (ResolveState == EConflictResolveState::Mine)
			{
				++NumMine;
			}
		}

		return NumMine;
	}

	int32 GetNumTheirs() const
	{
		int32 NumTheirs = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			EConflictResolveState ResolveState = Selections[Item->FileName];
			if (ResolveState == EConflictResolveState::Theirs)
			{
				++NumTheirs;
			}
		}

		return NumTheirs;
	}

	int32 GetNumChangesToReload() const
	{
		int32 NumChangesToReload = 0;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			if (!Item->bMergeable)
			{
				EConflictResolveState OldState = Item->ResolveState;
				EConflictResolveState NewState = Selections[Item->FileName];

				if (OldState == EConflictResolveState::None && NewState == EConflictResolveState::Theirs)
				{
					++NumChangesToReload;
				}
				if (OldState == EConflictResolveState::Mine && NewState == EConflictResolveState::Theirs)
				{
					++NumChangesToReload;
				}
				if (OldState == EConflictResolveState::Theirs && NewState == EConflictResolveState::Mine)
				{
					++NumChangesToReload;
				}
			}
		}

		return NumChangesToReload;
	}

private:
	/** Event handlers */

	void OnSourceControlConflictsChanged(const TArray<TSharedPtr<FLoreSourceControlConflictData>>& InItems)
	{
		check(IsInGameThread());

		Items = InItems;

		if (Items.Num() > 0)
		{
			for (TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
			{
				Mergeable.Add(Item->FileName, Item->bMergeable);
				ConflictStates.Add(Item->FileName, Item->ConflictState);

				if (Item->bMergeable)
				{
					// For mergeable files, the ResolveState is updated externally.
					Selections.Add(Item->FileName, Item->ResolveState);
				}
				else
				{
					// For non-mergeable files, the user selection in the UI should be preserved.
					if (!Selections.Contains(Item->FileName))
					{
						Selections.Add(Item->FileName, Item->ResolveState);
					}
				}
			}
		}
		else
		{
			Mergeable.Empty();
			ConflictStates.Empty();
			Selections.Empty();
		}

		RequestSort();

		bPendingRefresh = false;
	}

	TSharedRef<ITableRow> OnGenerateRowForList(TSharedPtr<FLoreSourceControlConflictData> InItem, const TSharedRef<STableViewBase>& OwnerTable)
	{
		TSharedRef<ITableRow> Row =
			SNew(SLoreSourceControlConflictResolutionListRow, OwnerTable)
			.ConflictWidget(SharedThis(this))
			.CompareController(CompareController)
			.ConflictController(ConflictController)
			.Item(InItem)
			.IsVisibleSeperator_Lambda(
				[this, InItem]()
				{
					return ItemWithSeparator == InItem;
				}
			)
			.OnRevisionChecked(this, &SLoreSourceControlConflictResolutionWidget::OnRevisionChecked)
			.OnDiff(this, &SLoreSourceControlConflictResolutionWidget::OnDiff)
			.OnFocusViewport(this, &SLoreSourceControlConflictResolutionWidget::OnFocusViewport)
			.OnFocusContentBrowser(this, &SLoreSourceControlConflictResolutionWidget::OnFocusContentBrowser)
			.OnFocusReferenceViewer(this, &SLoreSourceControlConflictResolutionWidget::OnFocusReferenceViewer)
			.ResolveState_Lambda(
				[this, InItem]
				{
					if (EConflictResolveState* ResolveState = Selections.Find(InItem->FileName))
					{
						return *ResolveState;
					}
					else
					{
						return EConflictResolveState::None;
					}
				}
			)
			.CheckedRevisionIndex_Lambda(
				[this, InItem]() -> int32
				{
					if (ConflictController)
					{
						const EConflictResolveState* ResolveState = Selections.Find(InItem->FileName);
						if (ResolveState == nullptr || (*ResolveState != EConflictResolveState::Mine && *ResolveState != EConflictResolveState::Theirs))
						{
							return INDEX_NONE;
						}

						const bool bYours = *ResolveState == EConflictResolveState::Mine;
						return InItem->Revisions.IndexOfByPredicate([bYours](const FLoreSourceControlConflictData::FRevision& Revision) { return Revision.bYours == bYours; });
					}
					else
					{
						const int32* RevisionIndex = ApplyRevisions.Find(InItem->FileName);
						return RevisionIndex ? *RevisionIndex : INDEX_NONE;
					}
				}
			);

		// Rows ask for their data only once shown, as a large list is mostly never scrolled to
		CompareController->Request(InItem->FileName);

		return Row;
	}

	FReply OnClickedResolveConflicts()
	{
		if (!ConflictController)
		{
			return FReply::Handled();
		}

		bool bConfirmNeeded = (GetNumTheirs() > 0);
		if (!bConfirmNeeded || ConflictController->ShowConfirmModal())
		{
			TArray<FString> Changes;
			if (ApplySelections(Changes, false))
			{
				bPendingConfirm = true;

				ConflictController->Confirm(
					FLoreSourceControlConflictsOperationCompleted::CreateSP(this, &SLoreSourceControlConflictResolutionWidget::OnCompleteResolveConflicts)
				);
			}
		}

		return FReply::Handled();
	}

	FReply OnClickedApply()
	{
		TMap<FString, FString> RevisionIds;
		for (const TPair<FString, int32>& Pair : ApplyRevisions)
		{
			const TSharedPtr<FLoreSourceControlConflictData>* Item = Items.FindByPredicate([&Pair](const TSharedPtr<FLoreSourceControlConflictData>& InItem) { return InItem->FileName == Pair.Key; });
			if (Item && CompareController->IsAppliable(Pair.Key))
			{
				RevisionIds.Add(Pair.Key, (*Item)->Revisions[Pair.Value].RevisionId);
			}
		}

		if (CompareController->Apply(RevisionIds))
		{
			ApplyRevisions.Empty();
		}

		return FReply::Handled();
	}

	FReply OnClickedReloadLevel()
	{
		TArray<FString> Changes;
		ApplySelections(Changes, true);

		return FReply::Handled();
	}

	FReply OnClickedAllMine()
	{
		for (TPair<FString, EConflictResolveState>& Pair : Selections)
		{
			const bool bMergeable = Mergeable[Pair.Key];
			const bool bInConflict = ConflictStates[Pair.Key] != EConflictState::None;
			if (!bMergeable && bInConflict) // 'All Mine' doesn't apply to mergeable or read-only files.
			{
				Pair.Value = EConflictResolveState::Mine;
			}
		}

		return FReply::Handled();
	}

	FReply OnClickedAllTheirs()
	{
		for (TPair<FString, EConflictResolveState>& Pair : Selections)
		{
			const bool bMergeable = Mergeable[Pair.Key];
			const bool bInConflict = ConflictStates[Pair.Key] != EConflictState::None;
			if (!bMergeable && bInConflict) // 'All Theirs' doesn't apply to mergeable or read-only files.
			{
				Pair.Value = EConflictResolveState::Theirs;
			}
		}

		return FReply::Handled();
	}

	FReply OnClickedClear()
	{
		for (TPair<FString, EConflictResolveState>& Pair : Selections)
		{
			const bool bMergeable = Mergeable[Pair.Key];
			const bool bInConflict = ConflictStates[Pair.Key] != EConflictState::None;
			if (!bMergeable && bInConflict) // 'Clear' doesn't apply to mergeable or read-only files.
			{
				Pair.Value = EConflictResolveState::None;
			}
		}

		return FReply::Handled();
	}

private:
	/** Completion delegates */

	void OnCompleteResolveConflicts(EConflictOperationResult Result)
	{
		if (Result == EConflictOperationResult::Succeeded)
		{
			CompareController->Refresh();
		}

		bPendingConfirm = false;
	}

private:
	/** Enabled / disabled delegates */

	bool IsEnabledResolveConflicts() const
	{
		int32 NumInConflict = GetNumInConflict();
		int32 NumResolved = GetNumResolved();
		return (NumInConflict == NumResolved);
	}

	bool IsEnabledReloadLevel() const
	{
		int32 NumChangesToReload = GetNumChangesToReload();
		return (NumChangesToReload > 0);
	}

	bool IsEnabledAllMine() const
	{
		int32 NumConflicted = GetNumConflicted();
		int32 NumMergeable = GetNumMergeable();
		return (NumConflicted > 0 && NumConflicted > NumMergeable);
	}

	bool IsEnabledAllTheirs() const
	{
		int32 NumConflicted = GetNumConflicted();
		int32 NumMergeable = GetNumMergeable();
		return (NumConflicted > 0 && NumConflicted > NumMergeable);
	}

	bool IsEnabledClear() const
	{
		int32 NumSelected = GetNumSelected();
		return (NumSelected > 0);
	}

	/** Availability */

	bool IsAvailableLoreSourceControl() const
	{
	#if WITH_EDITOR
		return
			ISourceControlModule::Get().IsEnabled() &&
			ISourceControlModule::Get().GetProvider().IsAvailable() &&
			ISourceControlModule::Get().GetProvider().GetName() == SourceControlProviders::GetLoreProviderName();
	#else
		return true;
	#endif
	}

private:
	/** Requests */

	void RequestConflicts()
	{
		if (!bPendingRefresh)
		{
			bPendingRefresh = true;

			CompareController->Refresh();
		}
	}

	void RequestSort()
	{
		SortTree();

		ListView->RequestListRefresh();
	}

	/** Sorting */

	void SortTree()
	{
		// Sort the tree ascending alphabetically.
		// But sort mergeable items to the bottom.

		Items.Sort([](const TSharedPtr<FLoreSourceControlConflictData>& A, const TSharedPtr<FLoreSourceControlConflictData>& B)
			{
				const bool bIsMergeableA = A->bMergeable;
				const bool bIsMergeableB = B->bMergeable;
				if (bIsMergeableA != bIsMergeableB)
				{
					if (bIsMergeableA)
					{
						return false;
					}
					else /* bIsMergeableB */
					{
						return true;
					}
				}
				else if (bIsMergeableA && bIsMergeableB)
				{
					const FString FileNameA = FPaths::GetCleanFilename(A->FileName);
					const FString FileNameB = FPaths::GetCleanFilename(B->FileName);

					return FileNameA < FileNameB;
				}
				else
				{
					const FString& AssetNameA = A->GetAssetName();
					const FString& AssetNameB = B->GetAssetName();

					return AssetNameA < AssetNameB;
				}
			}
		);

		// The first mergeable item should display a separator item.

		TSharedPtr<FLoreSourceControlConflictData>* MergeableItem = Items.FindByPredicate(
			[](const TSharedPtr<FLoreSourceControlConflictData>& Item)
			{
				return Item->bMergeable;
			}
		);

		if (MergeableItem != nullptr && *MergeableItem != Items[0])
		{
			ItemWithSeparator = *MergeableItem;
		}
		else
		{
			ItemWithSeparator.Reset();
		}
	}

private:
	/** Icons */

	const FSlateBrush* GetClearAllImage() const
	{
		if (const ISlateStyle* EditorStyle = FSlateStyleRegistry::FindSlateStyle("DefaultRevisionControlStyle"))
		{
			return EditorStyle->GetBrush("RevisionControl.ConflictResolution.Clear");
		}
		return FAppStyle::Get().GetBrush("Icons.ArrowLeft");
	}

private:
	/** Utility */

	bool ApplySelectionsIfChanged(const TSharedPtr<FLoreSourceControlConflictData>& InItem)
	{
		EConflictResolveState OldState = InItem->ResolveState;
		EConflictResolveState NewState = Selections[InItem->FileName];
		if (OldState != NewState)
		{
			TArray<FString> Changes;
			return ApplySelections(Changes, true);
		}

		return true;
	}

	bool ApplySelections(TArray<FString>& OutChanges, bool bInteractive)
	{
		TArray<FString> ResolveMine;
		TArray<FString> ResolveTheirs;

		for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
		{
			EConflictResolveState OldState = Item->ResolveState;
			EConflictResolveState NewState = Selections[Item->FileName];

			if (OldState != NewState)
			{
				if (NewState == EConflictResolveState::Mine)
				{
					ResolveMine.Add(Item->FileName);
				}
				if (NewState == EConflictResolveState::Theirs)
				{
					ResolveTheirs.Add(Item->FileName);
				}
			}
		}

		if (ConflictController && ConflictController->Resolve(ResolveMine, ResolveTheirs, bInteractive))
		{
			OutChanges.Append(ResolveMine);
			OutChanges.Append(ResolveTheirs);
			return true;
		}

		return false;
	}

private:

	/** The input/output controller */
	TSharedPtr<ILoreSourceControlCompareController> CompareController;

	/** The same controller, when the widget resolves conflicts */
	TSharedPtr<ILoreSourceControlConflictResolutionController> ConflictController;

	/** The objects to display in the List View */
	TArray<TSharedPtr<FLoreSourceControlConflictData>> Items;

	/** The object to display with a separator in the List View */
	TSharedPtr<FLoreSourceControlConflictData> ItemWithSeparator;

	/** The ResolveState for each object in the List View */
	TMap<FString, EConflictResolveState> Selections;

	/** The index of the revision to apply for each compared file, for the files checked */
	TMap<FString, int32> ApplyRevisions;

	/** The Mergeable flag for each object in the List View */
	TMap<FString, bool> Mergeable;

	/** The ConflictState for each object in the List View */
	TMap<FString, EConflictState> ConflictStates;

	/** ListBox for displaying conflicting items */
	TSharedPtr<SExpandableListView<TSharedPtr<FLoreSourceControlConflictData>>> ListView;

	/** Styles */
	FButtonStyle ClearButtonStyle;

	/** Handles */
	FDelegateHandle ConflictsChangedDelegate;

	/** Whether currently waiting for data to arrive */
	bool bPendingRefresh;

	/** Whether currently waiting for confirm action to complete */
	bool bPendingConfirm;

}; // class SLoreSourceControlConflictResolutionWidget

/** Factory method */
TSharedRef<SWidget> MakeLoreSourceControlConflictResolution(const TSharedPtr<ILoreSourceControlConflictResolutionController>& Controller)
{
	return SNew(SLoreSourceControlConflictResolutionWidget)
		.CompareController(Controller)
		.ConflictController(Controller);
}

/** Factory method */
TSharedRef<SWidget> MakeLoreSourceControlCompare(const TSharedPtr<ILoreSourceControlCompareController>& Controller)
{
	return SNew(SLoreSourceControlConflictResolutionWidget)
		.CompareController(Controller);
}

#undef LOCTEXT_NAMESPACE