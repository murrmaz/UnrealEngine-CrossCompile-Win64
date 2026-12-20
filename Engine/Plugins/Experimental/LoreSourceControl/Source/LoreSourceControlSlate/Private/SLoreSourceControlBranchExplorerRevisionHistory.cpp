// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SLoreSourceControlBranchExplorerRevisionHistory.h"
#include "Brushes/SlateColorBrush.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Containers/StringConv.h"
#include "Containers/StringView.h"
#include "Math/Color.h"
#include "Math/UnrealMathUtility.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "ILoreSourceControlBranchExplorerController.h"
#include "ILoreSourceControlBranchExplorerRevisionDetailsController.h"
#include "LoreSourceControlStyle.h"
#include "Misc/DateTime.h"
#include "Misc/Timespan.h"
#include "RevisionControlStyle/RevisionControlStyle.h"
#include "SAvatar.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/ISlateStyle.h"
#include "Styling/SlateColor.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Images/SThrobber.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SHyperlink.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SOverlay.h"
#include "Widgets/SWidget.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/SHeaderRow.h"
#include "Widgets/Views/STableRow.h"

#define LOCTEXT_NAMESPACE "SLoreSourceControlBranchExplorerRevisionHistory"

namespace BranchExplorerRevisionHistoryDefs
{
	const FName ColumnID_Graph("Graph");
	const FName ColumnID_Revision("Revision");
	const FName ColumnID_Comment("Comment");
	const FName ColumnID_Author("Author");
	const FName ColumnID_Date("Date");

	constexpr float RowHeight = 26.f;

	/** Fraction of the list left to scroll below which the next page is requested */
	constexpr float PaginationThreshold = 0.2f;

	/** Left edge of the 26px box each lane's brushes are centered in */
	constexpr float ParentLaneLeft = 21.f;
	constexpr float LaneLeft = 52.f;

	/** The lane color all personal branches share, in sRGB */
	constexpr FColor PersonalBranchColor(0x40, 0x57, 0x6F);
	/** Greys out archived branches and skipped revisions, in sRGB */
	constexpr FColor DimmedColor(0x57, 0x57, 0x57);

	/** Color hashed from the branch ID, the way SAvatar hashes identities */
	FSlateColor GetBranchColor(const FString& InBranchId)
	{
		uint32 HashValue = 5381;
		using FStringUtf8 = TStringConversion<TStringConvert<FString::ElementType, UTF8CHAR>>;
		const FStringUtf8 IdentifierUtf8 = StringCast<UTF8CHAR>(*InBranchId);
		const FUtf8StringView IdentifierUtf8View(IdentifierUtf8.Get(), IdentifierUtf8.Length());
		for (const UTF8CHAR Byte : IdentifierUtf8View)
		{
			HashValue = ((HashValue << 5) + HashValue) + Byte;
		}
		const uint8 H = ((HashValue >> 0) & 0xFF) ^ ((HashValue >> 8) & 0xFF) ^ ((HashValue >> 16) & 0xFF) ^ ((HashValue >> 24) & 0xFF);
		const uint8 S = 128 + ((HashValue >> 8) & 0x7F);
		const uint8 V = 128 + ((HashValue >> 16) & 0x7F) / 2;
		return FLinearColor::FromSRGBColor(FLinearColor::MakeFromHSV8(H, S, V).QuantizeRound());
	}

	/** Header label at the design's height, as a default label gets a fixed shorter one */
	TSharedRef<SWidget> MakeHeaderLabel(const FText& InLabel)
	{
		return SNew(SBox)
			.HeightOverride(31.f)
			.VAlign(VAlign_Center)
			[
				SNew(STextBlock)
				.TextStyle(FAppStyle::Get(), "NormalText")
				.Text(InLabel)
			];
	}

	/** The branch color in the lanes; personal branches share one */
	FSlateColor GetLaneColor(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData, const FString& InBranchId)
	{
		return InBranchData.IsValid() && InBranchData->IsPersonal()
			? FSlateColor(FLinearColor::FromSRGBColor(PersonalBranchColor))
			: GetBranchColor(InBranchId);
	}

	/** The same day and time the given number of months earlier, on the last day of that month when it is shorter */
	FDateTime SubtractMonths(const FDateTime& InDateTime, int32 InMonths)
	{
		const int32 MonthIndex = InDateTime.GetYear() * 12 + (InDateTime.GetMonth() - 1) - InMonths;
		const int32 Year = MonthIndex / 12;
		const int32 Month = MonthIndex % 12 + 1;
		return FDateTime(Year, Month, FMath::Min(InDateTime.GetDay(), FDateTime::DaysInMonth(Year, Month))) + InDateTime.GetTimeOfDay();
	}

	/** The oldest time the range lists, included: whole local days counted back from the start of today, so Last day is yesterday and today; in UTC like the revision dates, unset for all dates */
	TOptional<FDateTime> GetDateRangeStart(ELoreBranchExplorerDateRange InDateRange, const FDateTime& InToday)
	{
		FDateTime Start;
		switch (InDateRange)
		{
		case ELoreBranchExplorerDateRange::LastDay:
			Start = InToday - FTimespan::FromDays(1);
			break;
		case ELoreBranchExplorerDateRange::Last2Days:
			Start = InToday - FTimespan::FromDays(2);
			break;
		case ELoreBranchExplorerDateRange::Last3Days:
			Start = InToday - FTimespan::FromDays(3);
			break;
		case ELoreBranchExplorerDateRange::LastWeek:
			Start = InToday - FTimespan::FromDays(7);
			break;
		case ELoreBranchExplorerDateRange::Last2Weeks:
			Start = InToday - FTimespan::FromDays(14);
			break;
		case ELoreBranchExplorerDateRange::LastMonth:
			Start = SubtractMonths(InToday, 1);
			break;
		case ELoreBranchExplorerDateRange::Last3Months:
			Start = SubtractMonths(InToday, 3);
			break;
		case ELoreBranchExplorerDateRange::Last6Months:
			Start = SubtractMonths(InToday, 6);
			break;
		case ELoreBranchExplorerDateRange::LastYear:
			Start = SubtractMonths(InToday, 12);
			break;
		case ELoreBranchExplorerDateRange::AllDates:
		default:
			return {};
		}

		return Start - (FDateTime::Now() - FDateTime::UtcNow());
	}
}

/** What the Graph column draws on a row's revision */
enum class ERevisionGraphNode : uint8
{
	Dot,
	Synced,
	/** The revision the branch started from, on the parent lane */
	Start,
	Conflicted,
	CheckInAvailable,
	Rewound,
};

/** How far down the row the parent lane runs */
enum class ERevisionGraphParentLane : uint8
{
	None,
	Full,
	ToCenter,
};

/** What the Graph cell of one row draws */
struct FRevisionGraphRowData
{
	ERevisionGraphNode Node = ERevisionGraphNode::Dot;
	bool bIsSkipped = false;
	/** Set on the revision the branch started from, whose node sits on the parent lane */
	bool bIsStart = false;
	/** Whether the row is the revision the user rewound to, shown even when the node is a higher priority state */
	bool bIsRewound = false;
	/** Rows run newest first, so the newer revision is the row above */
	bool bHasNewer = false;
	bool bIsNewerSkipped = false;
	bool bHasOlder = false;
	bool bIsOlderSkipped = false;
	ERevisionGraphParentLane ParentLane = ERevisionGraphParentLane::None;
	FSlateColor BranchColor = FLinearColor::White;
	FSlateColor ParentColor = FLinearColor::White;
	FText ParentLaneToolTip;
	FText LaneToolTip;
	FText StartToolTip;
};

/** What decides the node of every row of the list */
struct FRevisionGraphNodeContext
{
	/** Empty when the user is not on the shown branch */
	FString SyncedRevisionId;
	/** Working state is shown on the local branch, which changes are checked in to, so a personal branch keeps its check */
	bool bShowsWorkingState = false;
	bool bIsRewound = false;
	bool bHasConflicts = false;
	bool bHasChangesToCheckIn = false;
	/** The revision the branch started from, empty for a branch with no parent */
	FString StartRevisionId;
};

static ERevisionGraphNode GetRevisionGraphNode(const FLoreBranchExplorerRevisionData& InItem, const FRevisionGraphNodeContext& InContext)
{
	// The branch point takes priority, as any other state belongs to the branch rather than to the parent it sits on
	if (!InContext.StartRevisionId.IsEmpty() && InItem.Id == InContext.StartRevisionId)
	{
		return ERevisionGraphNode::Start;
	}

	const bool bIsSynced = !InContext.SyncedRevisionId.IsEmpty() && InItem.Id == InContext.SyncedRevisionId;
	if (bIsSynced && InContext.bShowsWorkingState)
	{
		if (InContext.bHasConflicts)
		{
			return ERevisionGraphNode::Conflicted;
		}
		if (InContext.bIsRewound)
		{
			return ERevisionGraphNode::Rewound;
		}
		if (InContext.bHasChangesToCheckIn)
		{
			return ERevisionGraphNode::CheckInAvailable;
		}
	}
	return bIsSynced ? ERevisionGraphNode::Synced : ERevisionGraphNode::Dot;
}

/** Row of the revision history, one widget per column */
class SLoreBranchExplorerRevisionHistoryRow : public SMultiColumnTableRow<TSharedPtr<FLoreBranchExplorerRevisionData>>
{
public:
	SLATE_BEGIN_ARGS(SLoreBranchExplorerRevisionHistoryRow) {}
		SLATE_ARGUMENT(TSharedPtr<FLoreBranchExplorerRevisionData>, Item)
		SLATE_ARGUMENT(FRevisionGraphRowData, Graph)
		SLATE_ARGUMENT(FText, Message)
		SLATE_ARGUMENT(FText, MessageToolTip)
		/** The vertical layout has no Graph column, so the revision cell draws the whole rewound pill */
		SLATE_ARGUMENT(bool, bIsGraphShown)
		SLATE_STYLE_ARGUMENT(FTableRowStyle, Style)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs, const TSharedRef<STableViewBase>& InOwnerTableView)
	{
		Item = InArgs._Item;
		Graph = InArgs._Graph;
		Message = InArgs._Message;
		MessageToolTip = InArgs._MessageToolTip;
		bIsGraphShown = InArgs._bIsGraphShown;

		SMultiColumnTableRow<TSharedPtr<FLoreBranchExplorerRevisionData>>::Construct(
			FSuperRowType::FArguments()
			.Style(InArgs._Style),
			InOwnerTableView);
	}

	virtual TSharedRef<SWidget> GenerateWidgetForColumn(const FName& ColumnName) override
	{
		if (ColumnName == BranchExplorerRevisionHistoryDefs::ColumnID_Graph)
		{
			return MakeGraph();
		}

		TSharedRef<SWidget> ColumnContent = SNullWidget::NullWidget;
		const FSlateColor TextColor = Item->bIsSkipped ? FSlateColor::UseSubduedForeground() : Item->bIsUnpushed ? FSlateColor(FStyleColors::AccentOrange) : FSlateColor::UseForeground();
		FMargin CellPadding(4.f, 0.f);

		if (ColumnName == BranchExplorerRevisionHistoryDefs::ColumnID_Revision)
		{
			ColumnContent = MakeRevisionNumber(TextColor);
			// Continues the rewound pill the graph cell starts
			if (Graph.bIsRewound && bIsGraphShown)
			{
				CellPadding.Left = 0.f;
			}
		}
		else if (ColumnName == BranchExplorerRevisionHistoryDefs::ColumnID_Comment)
		{
			ColumnContent = SNew(STextBlock)
				.Text(Message)
				.ToolTipText(MessageToolTip)
				.ColorAndOpacity(TextColor)
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis);
		}
		else if (ColumnName == BranchExplorerRevisionHistoryDefs::ColumnID_Author)
		{
			ColumnContent = SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(0.f, 2.f, 4.f, 2.f)
				[
					SNew(SAvatar)
					.Identifier(Item->CreatedBy.Id.Replace(TEXT("-"), TEXT("")))
					.Description(Item->CreatedBy.DisplayName)
					.ToolTipText(FText::FromString(Item->CreatedBy.DisplayName))
				]
				+ SHorizontalBox::Slot()
				.VAlign(VAlign_Center)
				.Padding(4.f, 2.f, 0.f, 2.f)
				[
					SNew(STextBlock)
					.Text(FText::FromString(Item->CreatedBy.DisplayName))
					.ColorAndOpacity(TextColor)
					.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
				];
		}
		else if (ColumnName == BranchExplorerRevisionHistoryDefs::ColumnID_Date)
		{
			ColumnContent = SNew(STextBlock)
				.Text(FText::AsDateTime(Item->CreatedAt, EDateTimeStyle::Medium, EDateTimeStyle::Short))
				.ColorAndOpacity(TextColor)
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis);
		}

		return SNew(SBox)
			.MinDesiredHeight(BranchExplorerRevisionHistoryDefs::RowHeight)
			.VAlign(VAlign_Center)
			.Padding(CellPadding)
			[
				ColumnContent
			];
	}

private:
	/** Lanes and node of the row, layered in a 26px box per lane */
	TSharedRef<SWidget> MakeGraph() const
	{
		using namespace BranchExplorerRevisionHistoryDefs;

		const ISlateStyle& RevisionControlStyle = FRevisionControlStyleManager::Get();
		TSharedRef<SOverlay> Overlay = SNew(SOverlay);
		// The topmost image under the mouse shows its tooltip, so nodes win over lanes; an empty tooltip shows nothing
		const auto AddImage = [&Overlay, &RevisionControlStyle](float InLeft, FName InBrushName, const FSlateColor& InColor, const FText& InToolTip)
			{
				Overlay->AddSlot()
				.HAlign(HAlign_Left)
				.VAlign(VAlign_Center)
				.Padding(InLeft, 0.f, 0.f, 0.f)
				[
					SNew(SImage)
					.Image(RevisionControlStyle.GetBrush(InBrushName))
					.ColorAndOpacity(InColor)
					.ToolTipText(InToolTip)
				];
			};

		const float NodeLeft = Graph.bIsStart ? ParentLaneLeft : LaneLeft;

		if (Graph.bIsRewound)
		{
			// Starts behind the node and runs to the cell edge, where the revision cell continues it
			static const FSlateRoundedBoxBrush RewoundPillLeftBrush(FStyleColors::Warning, FVector4(9.5f, 0.f, 0.f, 9.5f), FVector2f(13.f, 19.f));
			static const FSlateRoundedBoxBrush RewoundPillFillBrush(FStyleColors::Warning, FVector4(0.f, 0.f, 0.f, 0.f), FVector2f(1.f, 19.f));
			Overlay->AddSlot()
			.VAlign(VAlign_Center)
			.Padding(NodeLeft, 0.f, 0.f, 0.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				[
					SNew(SImage)
					.Image(&RewoundPillLeftBrush)
				]
				+ SHorizontalBox::Slot()
				[
					SNew(SImage)
					.Image(&RewoundPillFillBrush)
				]
			];
		}

		if (Graph.ParentLane == ERevisionGraphParentLane::Full)
		{
			AddImage(ParentLaneLeft, "RevisionControl.VerticalLine", Graph.ParentColor, Graph.ParentLaneToolTip);
		}
		else if (Graph.ParentLane == ERevisionGraphParentLane::ToCenter)
		{
			AddImage(ParentLaneLeft, "RevisionControl.TailUp", Graph.ParentColor, Graph.ParentLaneToolTip);
		}

		// The start node joins the lane above through the connector; elsewhere a dot covers the lane while a ring leaves it outside its edge
		if (Graph.bIsStart)
		{
			if (Graph.bHasNewer)
			{
				// Dashed like the lane it joins when a restore skipped the revision above
				const bool bIsDashed = Graph.bIsSkipped || Graph.bIsNewerSkipped;
				AddImage(ParentLaneLeft, bIsDashed ? "RevisionControl.BranchConnectorDashed" : "RevisionControl.BranchConnector", bIsDashed ? FSlateColor(FLinearColor::White) : Graph.BranchColor, Graph.StartToolTip);
			}
		}
		else
		{
			const bool bIsDot = Graph.Node == ERevisionGraphNode::Dot;
			if (Graph.bHasNewer)
			{
				const bool bIsDashed = Graph.bIsSkipped || Graph.bIsNewerSkipped;
				AddImage(LaneLeft, bIsDashed ? "RevisionControl.LaneTopDashed" : (bIsDot ? "RevisionControl.LaneTop" : "RevisionControl.TailUp"), bIsDashed ? FSlateColor(FLinearColor::White) : Graph.BranchColor, Graph.LaneToolTip);
			}
			if (Graph.bHasOlder)
			{
				const bool bIsDashed = Graph.bIsSkipped || Graph.bIsOlderSkipped;
				AddImage(LaneLeft, bIsDashed ? "RevisionControl.LaneBottomDashed" : (bIsDot ? "RevisionControl.LaneBottom" : "RevisionControl.TailDown"), bIsDashed ? FSlateColor(FLinearColor::White) : Graph.BranchColor, Graph.LaneToolTip);
			}
		}

		// A glyph shares its ring's tooltip, as it covers the ring's center
		const FText NodeToolTip = Graph.bIsStart ? Graph.StartToolTip : Graph.LaneToolTip;
		switch (Graph.Node)
		{
		case ERevisionGraphNode::Dot:
			AddImage(NodeLeft, "RevisionControl.Dot", Graph.bIsSkipped ? FSlateColor(FLinearColor::FromSRGBColor(DimmedColor)) : Graph.BranchColor, NodeToolTip);
			break;
		case ERevisionGraphNode::Start:
			AddImage(NodeLeft, "RevisionControl.Circle", Graph.ParentColor, NodeToolTip);
			AddImage(NodeLeft, "RevisionControl.BranchGlyph", FLinearColor::White, NodeToolTip);
			break;
		case ERevisionGraphNode::Synced:
			AddImage(NodeLeft, "RevisionControl.Circle", Graph.BranchColor, NodeToolTip);
			AddImage(NodeLeft, "RevisionControl.CheckGlyph", FLinearColor::White, NodeToolTip);
			break;
		case ERevisionGraphNode::Conflicted:
			AddImage(NodeLeft, "RevisionControl.ConflictedState", FLinearColor::FromSRGBColor(FColor::FromHex("#FFB800")), FText::GetEmpty());
			break;
		case ERevisionGraphNode::CheckInAvailable:
			AddImage(NodeLeft, "RevisionControl.CheckInAvailable", FLinearColor::FromSRGBColor(FColor::FromHex("#13AFF0")), FText::GetEmpty());
			break;
		case ERevisionGraphNode::Rewound:
			AddImage(NodeLeft, "RevisionControl.Rewound", Graph.BranchColor, FText::GetEmpty());
			break;
		}

		return Overlay;
	}

	/** Revision number, closing the rewound pill when the row is rewound */
	TSharedRef<SWidget> MakeRevisionNumber(const FSlateColor& InTextColor) const
	{
		TSharedRef<STextBlock> Number = SNew(STextBlock)
			.Text(FText::FromString(FString::Printf(TEXT("%" INT64_FMT), Item->Number)))
			.ColorAndOpacity(Graph.bIsRewound ? FStyleColors::AccentBlack : InTextColor);

		if (!Graph.bIsRewound)
		{
			return Number;
		}

		static const FSlateRoundedBoxBrush RewoundPillRightBrush(FStyleColors::Warning, FVector4(0.f, 9.5f, 9.5f, 0.f), FVector2f(1.f, 19.f));
		static const FSlateRoundedBoxBrush RewoundPillBrush(FStyleColors::Warning, FVector4(9.5f, 9.5f, 9.5f, 9.5f), FVector2f(1.f, 19.f));
		return SNew(SBox)
			.HAlign(HAlign_Left)
			.HeightOverride(19.f)
			[
				SNew(SBorder)
				.BorderImage(bIsGraphShown ? &RewoundPillRightBrush : &RewoundPillBrush)
				.Padding(bIsGraphShown ? 4.f : 8.f, 0.f, 8.f, 0.f)
				.VAlign(VAlign_Center)
				[
					Number
				]
			];
	}

	TSharedPtr<FLoreBranchExplorerRevisionData> Item;
	FRevisionGraphRowData Graph;
	FText Message;
	FText MessageToolTip;
	bool bIsGraphShown = true;
};

void SLoreSourceControlBranchExplorerRevisionHistory::Construct(const FArguments& InArgs)
{
	Controller = InArgs._Controller;
	check(Controller.IsValid());
	Layout = InArgs._Layout;
	DateRange = Controller->GetViewFilter()->DateRange;
	ApplyDateRange();

	Controller->OnBranchSwitched().AddSP(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnBranchSwitched);
	Controller->OnBranchSynced().AddSP(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnBranchSynced);
	Controller->OnBranchHistoryChanged().AddSP(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnBranchHistoryChanged);
	Controller->OnRewoundStateChanged().AddSP(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnRewoundStateChanged);
	Controller->OnBranchListChanged().AddSP(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnBranchListChanged);

	HeaderColumnStyle = FAppStyle::Get().GetWidgetStyle<FTableColumnHeaderStyle>("TableView.Header.Column");
	HeaderColumnStyle.SetNormalBrush(FSlateColorBrush(FStyleColors::Panel));

	HeaderRowStyle = FAppStyle::Get().GetWidgetStyle<FHeaderRowStyle>("TableView.Header");
	HeaderRowStyle.SetBackgroundBrush(FSlateColorBrush(FStyleColors::Panel));
	HeaderRowStyle.SetColumnStyle(HeaderColumnStyle);
	HeaderRowStyle.SetLastColumnStyle(HeaderColumnStyle);
	// With the 31px labels, makes the 32px header of the design
	HeaderRowStyle.SetHorizontalSeparatorThickness(1.f);

	// One selection color, with or without keyboard focus
	RowStyle = FAppStyle::Get().GetWidgetStyle<FTableRowStyle>("TableView.AlternatingRow");
	RowStyle.SetActiveBrush(FSlateColorBrush(FStyleColors::SelectParent));
	RowStyle.SetActiveHoveredBrush(FSlateColorBrush(FStyleColors::SelectParent));
	RowStyle.SetInactiveBrush(FSlateColorBrush(FStyleColors::SelectParent));
	RowStyle.SetInactiveHoveredBrush(FSlateColorBrush(FStyleColors::SelectParent));

	ChildSlot
	[
		// Matches the list background, so the view keeps it while the throbber replaces the list
		SNew(SBorder)
		.BorderImage(FAppStyle::GetBrush("Brushes.Recessed"))
		.Padding(0.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			[
				MakeArchivedBranchBanner()
			]
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			[
				SNew(SOverlay)
				+ SOverlay::Slot()
				[
					SAssignNew(ListView, SListView<TSharedPtr<FLoreBranchExplorerRevisionData>>)
					.Visibility(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetListVisibility)
					.ListItemsSource(&Items)
					.OnGenerateRow(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnGenerateRow)
					.OnListViewScrolled(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnListViewScrolled)
					.OnSelectionChanged(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnSelectionChanged)
					.OnContextMenuOpening(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnContextMenuOpening)
					.SelectionMode(ESelectionMode::Single)
					.HeaderRow
					(
						SAssignNew(HeaderRow, SHeaderRow)
						.Style(&HeaderRowStyle)
					)
				]
				+ SOverlay::Slot()
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(SThrobber)
					.Visibility(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetThrobberVisibility)
				]
				+ SOverlay::Slot()
				[
					MakeEmptyDateRangeMessage()
				]
			]
		]
	];

	RefreshColumns();
}

SLoreSourceControlBranchExplorerRevisionHistory::~SLoreSourceControlBranchExplorerRevisionHistory()
{
	if (!IsEngineExitRequested())
	{
		Controller->OnBranchSwitched().RemoveAll(this);
		Controller->OnBranchSynced().RemoveAll(this);
		Controller->OnBranchHistoryChanged().RemoveAll(this);
		Controller->OnRewoundStateChanged().RemoveAll(this);
		Controller->OnBranchListChanged().RemoveAll(this);
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
{
	SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);

	// The rows are rebuilt too, as they draw the rewound pill differently without the Graph column
	if ((Layout.Get() == ELoreBranchExplorerLayout::Vertical) != bHasVerticalColumns)
	{
		RefreshColumns();
		ListView->RebuildList();
	}

	// Polled as the filter is shared by every explorer instance and no event reports its changes; the range also moves on at midnight
	const ELoreBranchExplorerDateRange NewDateRange = Controller->GetViewFilter()->DateRange;
	if (NewDateRange != DateRange || (IsDateFiltered() && FDateTime::Today() != DateRangeDay))
	{
		DateRange = NewDateRange;
		ApplyDateRange();
		ListView->RebuildList();
		ListView->ScrollToTop();

		// Looked for again, as the new range may list it
		if (!UnlistedRevisionId.IsEmpty())
		{
			const FString RevisionId = MoveTemp(UnlistedRevisionId);
			ShowRevision(SelectionBranchId, RevisionId);
		}

		// The highlighted row stays while listed, otherwise the default one takes its place, unless a pending or unlisted revision holds it
		const TArray<TSharedPtr<FLoreBranchExplorerRevisionData>> SelectedItems = ListView->GetSelectedItems();
		if (!HasPendingRevision() && UnlistedRevisionId.IsEmpty() && (SelectedItems.IsEmpty() || !Items.Contains(SelectedItems[0])))
		{
			bHasUserSelection = false;
			if (Items.IsEmpty())
			{
				ListView->ClearSelection();
				if (IsShown())
				{
					Controller->SelectRevision(FString(), FString());
				}
			}
			else
			{
				SelectDefaultRevision();
			}
		}
	}

	// Polled as no event reports conflicts or pending changes, the rows are rebuilt so the local revision's node follows
	const bool bNewHasConflicts = Controller->GetNumConflictsRemaining() > 0;
	const bool bNewHasChangesToCheckIn = Controller->IsRepositoryModified(Controller->GetRepositoryRoot());
	if (bNewHasConflicts != bHasConflicts || bNewHasChangesToCheckIn != bHasChangesToCheckIn)
	{
		bHasConflicts = bNewHasConflicts;
		bHasChangesToCheckIn = bNewHasChangesToCheckIn;
		ListView->RebuildList();
	}

	// Done here as only a history on screen ticks; dropped if another explorer instance sharing the controller changed the selection first
	if (bIsDetailsSyncPending)
	{
		bIsDetailsSyncPending = false;
		if (Controller->GetSelectedRevisionBranchId() == ShownRevisionBranchId && Controller->GetSelectedRevisionId() == ShownRevisionId)
		{
			SyncDetailsWithSelection();
		}
	}

	// Requested here so nothing is fetched while the view is not shown; also when another explorer instance requested it before this one existed
	const FString BranchId = GetBranchId();
	if (!BranchId.IsEmpty() && (BranchId != Controller->GetBranchHistoryBranchId() || BranchId != ItemsBranchId))
	{
		Controller->RequestBranchHistory(BranchId);
		return;
	}

	if (HasPendingRevision())
	{
		ResolvePendingRevision();
	}

	if (bPageRequestInFlight
		|| bReachedLastRevision
		|| Controller->IsBranchHistoryLoading()
		|| LoadedItems.IsEmpty())
	{
		return;
	}

	// The scroll event needs a scrollbar, so pages are requested here until the list can scroll, or until the pending revision is listed; it is outdated until the list builds the new rows
	if (!HasPendingRevision() && (ListView->IsPendingRefresh() || ListView->IsScrollbarNeeded() || IsDateRangeLoaded()))
	{
		return;
	}

	bPageRequestInFlight = Controller->RequestNextBranchHistoryPage();
	bReachedLastRevision = !bPageRequestInFlight;
	if (bReachedLastRevision && HasPendingRevision())
	{
		ResolvePendingRevision();
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::ShowRevision(const FString& InBranchId, const FString& InRevisionId)
{
	PendingRevisionBranchId = InBranchId;
	PendingRevisionId = InRevisionId;
	UnlistedRevisionId.Empty();
	ResolvePendingRevision();
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnShown()
{
	bIsDetailsSyncPending = true;
	ShownRevisionBranchId = Controller->GetSelectedRevisionBranchId();
	ShownRevisionId = Controller->GetSelectedRevisionId();
}

void SLoreSourceControlBranchExplorerRevisionHistory::SyncDetailsWithSelection()
{
	// Drops a pending revision of a branch no longer selected, which would leave no row highlighted
	if (HasPendingRevision())
	{
		ResolvePendingRevision();
	}

	// The rows of another branch are replaced, and the default row selected, once the history of this one is requested
	if (HasPendingRevision() || !UnlistedRevisionId.IsEmpty() || GetBranchId() != ItemsBranchId)
	{
		return;
	}

	// No rows yet leaves Revision Details as they are, the first page selects the default one
	if (Items.IsEmpty())
	{
		return;
	}

	// The list keeps a row it no longer has until it refreshes
	const TArray<TSharedPtr<FLoreBranchExplorerRevisionData>> SelectedItems = ListView->GetSelectedItems();
	if (!SelectedItems.IsEmpty() && Items.Contains(SelectedItems[0]))
	{
		Controller->SelectRevision(GetBranchId(), SelectedItems[0]->Id);
	}
	else
	{
		SelectDefaultRevision();
	}
}

TOptional<float> SLoreSourceControlBranchExplorerRevisionHistory::GetDateColumnToEdgeWidth() const
{
	// A header just rebuilt has no geometry until it is painted once
	if (!VerticalDateHeader.IsValid() || VerticalDateHeader->GetCachedGeometry().GetLocalSize().X <= 0.f)
	{
		return {};
	}

	const FGeometry& Geometry = GetCachedGeometry();
	const float DateColumnLeft = Geometry.AbsoluteToLocal(VerticalDateHeader->GetCachedGeometry().GetAbsolutePosition()).X;
	return Geometry.GetLocalSize().X - DateColumnLeft;
}

bool SLoreSourceControlBranchExplorerRevisionHistory::IsShown() const
{
	return Controller->GetCurrentView() == ELoreBranchExplorerView::RevisionHistory;
}

void SLoreSourceControlBranchExplorerRevisionHistory::RefreshColumns()
{
	using namespace BranchExplorerRevisionHistoryDefs;

	bHasVerticalColumns = Layout.Get() == ELoreBranchExplorerLayout::Vertical;

	HeaderRow->ClearColumns();
	// The vertical layout is too narrow for the lanes
	if (!bHasVerticalColumns)
	{
		HeaderRow->AddColumn(SHeaderRow::Column(ColumnID_Graph)
			.FixedWidth(121.f)
			.HeaderContent()
			[
				MakeHeaderLabel(LOCTEXT("ColumnLabel_Graph", "Graph"))
			]);
	}

	HeaderRow->AddColumn(SHeaderRow::Column(ColumnID_Revision)
		.FixedWidth(100.f)
		.HeaderContentPadding(bHasVerticalColumns ? TOptional<FMargin>(FMargin(8.f, 0.f)) : TOptional<FMargin>())
		.HeaderContent()
		[
			MakeHeaderLabel(bHasVerticalColumns ? LOCTEXT("ColumnLabel_RevisionShort", "Rev.") : LOCTEXT("ColumnLabel_Revision", "Revision No."))
		]);

	HeaderRow->AddColumn(SHeaderRow::Column(ColumnID_Comment)
		.FillWidth(1.f)
		.HeaderContent()
		[
			MakeHeaderLabel(LOCTEXT("ColumnLabel_Comment", "Comment"))
		]);

	// Rows keep fixed widths that the header squeezes, so these fill with Comment to stay aligned down to the table's 500px minimum
	const float DateFillWidth = bHasVerticalColumns ? 0.5f : 0.57f;
	const float AuthorFillWidth = bHasVerticalColumns ? 0.5f : 0.54f;

	// In the vertical layout the header carries no padding, so its content starts where the column does; the label keeps the rows' 4px inset
	VerticalDateHeader.Reset();
	TSharedRef<SWidget> DateHeaderLabel = MakeHeaderLabel(LOCTEXT("ColumnLabel_Date", "Date"));
	if (bHasVerticalColumns)
	{
		DateHeaderLabel = SAssignNew(VerticalDateHeader, SBox)
			.Padding(4.f, 0.f)
			[
				DateHeaderLabel
			];
	}

	HeaderRow->AddColumn(SHeaderRow::Column(ColumnID_Date)
		.FillWidth(DateFillWidth)
		.HeaderContentPadding(bHasVerticalColumns ? TOptional<FMargin>(FMargin(0.f)) : TOptional<FMargin>())
		.HeaderContent()
		[
			DateHeaderLabel
		]);

	HeaderRow->AddColumn(SHeaderRow::Column(ColumnID_Author)
		.FillWidth(AuthorFillWidth)
		.HeaderContent()
		[
			MakeHeaderLabel(LOCTEXT("ColumnLabel_Author", "Author"))
		]);
}

TSharedRef<ITableRow> SLoreSourceControlBranchExplorerRevisionHistory::OnGenerateRow(TSharedPtr<FLoreBranchExplorerRevisionData> InItem, const TSharedRef<STableViewBase>& InOwnerTable)
{
	using namespace BranchExplorerRevisionHistoryDefs;

	const FString RepositoryRoot = Controller->GetRepositoryRoot();
	const FString BranchId = GetBranchId();
	const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = Controller->GetBranchData(BranchId);
	const bool bHasParent = BranchData.IsValid() && BranchData->HasParent();
	const bool bIsBranchPoint = BranchData.IsValid() && InItem->Id == BranchData->BranchPoint;

	FRevisionGraphNodeContext NodeContext;
	if (GetSyncedRevision(NodeContext.SyncedRevisionId))
	{
		NodeContext.bShowsWorkingState = BranchId == Controller->GetLocalBranchId(RepositoryRoot);
		NodeContext.bIsRewound = Controller->IsRewound();
	}
	NodeContext.bHasConflicts = bHasConflicts;
	NodeContext.bHasChangesToCheckIn = bHasChangesToCheckIn;
	if (bHasParent)
	{
		NodeContext.StartRevisionId = BranchData->BranchPoint;
	}

	FRevisionGraphRowData Graph;
	Graph.Node = GetRevisionGraphNode(*InItem, NodeContext);
	Graph.bIsSkipped = InItem->bIsSkipped;
	Graph.bIsStart = InItem->Id == NodeContext.StartRevisionId;
	// Like the node, the rewound pill gives way to the branch point
	Graph.bIsRewound = !Graph.bIsStart && NodeContext.bShowsWorkingState && NodeContext.bIsRewound && InItem->Id == NodeContext.SyncedRevisionId;

	// Rows run newest first, so the neighbors in the list are the adjacent revisions
	const int32 ItemIndex = Items.Find(InItem);
	Graph.bHasNewer = ItemIndex > 0;
	Graph.bIsNewerSkipped = Graph.bHasNewer && Items[ItemIndex - 1]->bIsSkipped;
	// Older revisions may not be loaded yet; the lane ends at revision 1, or at the start of a child branch
	Graph.bHasOlder = !Graph.bIsStart && InItem->Number != 1;
	Graph.bIsOlderSkipped = ItemIndex != INDEX_NONE && Items.IsValidIndex(ItemIndex + 1) && Items[ItemIndex + 1]->bIsSkipped;

	const bool bIsArchived = BranchData.IsValid() && BranchData->bDeletedRemote;
	bIsLaneArchived = bIsArchived;
	bIsParentLaneArchived = false;
	Graph.BranchColor = bIsArchived ? FSlateColor(FLinearColor::FromSRGBColor(DimmedColor)) : GetLaneColor(BranchData, BranchId);

	const FText BranchName = Controller->GetBranchDisplayName(RepositoryRoot, BranchId);
	Graph.LaneToolTip = bHasParent ? FText::Format(LOCTEXT("ChildBranchToolTip", "Child branch: {0}"), BranchName) : BranchName;
	if (bHasParent)
	{
		// Until the start row is loaded, the parent lane runs on past the last row
		const int32 StartIndex = Items.IndexOfByPredicate([&NodeContext](const TSharedPtr<FLoreBranchExplorerRevisionData>& InOther)
			{
				return InOther->Id == NodeContext.StartRevisionId;
			});
		if (StartIndex == INDEX_NONE || ItemIndex < StartIndex)
		{
			Graph.ParentLane = ERevisionGraphParentLane::Full;
		}
		else if (ItemIndex == StartIndex)
		{
			Graph.ParentLane = ERevisionGraphParentLane::ToCenter;
		}

		const TSharedPtr<FLoreBranchExplorerBranchData> ParentData = Controller->GetBranchData(BranchData->ParentId);
		const FText ParentName = Controller->GetBranchDisplayName(RepositoryRoot, BranchData->ParentId);
		const bool bIsParentArchived = ParentData.IsValid() && ParentData->bDeletedRemote;
		bIsParentLaneArchived = bIsParentArchived;
		Graph.ParentColor = bIsParentArchived ? FSlateColor(FLinearColor::FromSRGBColor(DimmedColor)) : GetLaneColor(ParentData, BranchData->ParentId);
		Graph.ParentLaneToolTip = FText::Format(LOCTEXT("ParentBranchToolTip", "Parent branch: {0}"), ParentName);
		if (Graph.bIsStart)
		{
			Graph.StartToolTip = FText::Format(
				LOCTEXT("StartToolTip", "{0}\nBranched from: {1}"),
				Controller->FormatRevisionRef(BranchName, static_cast<uint64>(InItem->Number), bIsArchived),
				Controller->FormatRevisionRef(ParentName, static_cast<uint64>(InItem->Number), bIsParentArchived));
		}
	}

	FText Message;
	FText MessageToolTip = FText::FromString(InItem->Message);
	if (bIsBranchPoint && !BranchData->IsPersonal())
	{
		Message = FText::Format(
			LOCTEXT("BranchPointMessage", "{0} branched from '{1}' revision {2}"),
			FText::FromString(BranchData->CreatedBy.DisplayName),
			Controller->GetBranchDisplayName(RepositoryRoot, BranchData->ParentId),
			InItem->Number);
		MessageToolTip = Message;
	}
	else
	{
		// Rows are one line high, so multi-line messages are flattened
		FString SingleLineMessage = InItem->Message;
		SingleLineMessage.ReplaceInline(TEXT("\r\n"), TEXT(" "));
		SingleLineMessage.ReplaceInline(TEXT("\n"), TEXT(" "));
		Message = FText::FromString(SingleLineMessage);
	}

	return SNew(SLoreBranchExplorerRevisionHistoryRow, InOwnerTable)
		.Item(InItem)
		.Graph(Graph)
		.Message(Message)
		.MessageToolTip(MessageToolTip)
		.bIsGraphShown(!bHasVerticalColumns)
		.Style(&RowStyle);
}

bool SLoreSourceControlBranchExplorerRevisionHistory::GetSyncedRevision(FString& OutRevisionId) const
{
	const FString RepositoryRoot = Controller->GetRepositoryRoot();
	const FString BranchId = GetBranchId();
	// On a personal branch both it and its parent count as current, each synced to its own revision
	if (BranchId == Controller->GetBranchId(RepositoryRoot))
	{
		OutRevisionId = Controller->GetRevisionId(RepositoryRoot);
		return true;
	}
	if (BranchId == Controller->GetLocalBranchId(RepositoryRoot))
	{
		OutRevisionId = Controller->GetCurrentLocalRevisionId(RepositoryRoot);
		return true;
	}
	return false;
}

void SLoreSourceControlBranchExplorerRevisionHistory::SelectDefaultRevision()
{
	if (Items.IsEmpty())
	{
		return;
	}

	FString SyncedRevisionId;
	GetSyncedRevision(SyncedRevisionId);

	const TSharedPtr<FLoreBranchExplorerRevisionData>* SyncedItem = Items.FindByPredicate([&SyncedRevisionId](const TSharedPtr<FLoreBranchExplorerRevisionData>& InItem)
	{
		return InItem->Id == SyncedRevisionId;
	});
	ListView->SetSelection(SyncedItem != nullptr ? *SyncedItem : Items[0], ESelectInfo::Direct);
}

void SLoreSourceControlBranchExplorerRevisionHistory::ResolvePendingRevision()
{
	// If the viewed branch has changed, abort
	if (PendingRevisionBranchId != GetBranchId())
	{
		PendingRevisionId.Empty();
		return;
	}

	// If the target branch's history isn't listed yet, skip
	if (PendingRevisionBranchId != ItemsBranchId)
	{
		return;
	}

	const TSharedPtr<FLoreBranchExplorerRevisionData>* PendingItem = Items.FindByPredicate([this](const TSharedPtr<FLoreBranchExplorerRevisionData>& InItem)
	{
		return InItem->Id == PendingRevisionId;
	});
	// An empty history that is not loading failed to load its first page; a revision not listed once the date range is loaded is out of it
	const bool bIsHistoryOver = bReachedLastRevision
		|| (LoadedItems.IsEmpty() && !Controller->IsBranchHistoryLoading())
		|| IsDateRangeLoaded()
		|| LoadedItems.ContainsByPredicate([this](const TSharedPtr<FLoreBranchExplorerRevisionData>& InItem) { return InItem->Id == PendingRevisionId; });
	if (PendingItem == nullptr && !bIsHistoryOver)
	{
		return;
	}

	SelectionBranchId = PendingRevisionBranchId;
	bHasUserSelection = true;

	// If we finished loading all revisions and don't find it, select nothing; the revision details keep showing it
	if (PendingItem == nullptr)
	{
		UnlistedRevisionId = MoveTemp(PendingRevisionId);
		ListView->ClearSelection();
		return;
	}

	PendingRevisionId.Empty();
	ListView->SetSelection(*PendingItem, ESelectInfo::Direct);
	ListView->RequestScrollIntoView(*PendingItem);
}

bool SLoreSourceControlBranchExplorerRevisionHistory::HasPendingRevision() const
{
	return !PendingRevisionId.IsEmpty();
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnSelectionChanged(TSharedPtr<FLoreBranchExplorerRevisionData> InItem, ESelectInfo::Type InSelectInfo)
{
	// One row is always highlighted, so clearing the selection brings back the default one, unless the pending revision was not listed
	if (!InItem.IsValid())
	{
		if (UnlistedRevisionId.IsEmpty())
		{
			bHasUserSelection = false;
			SelectDefaultRevision();
		}
		return;
	}

	UnlistedRevisionId.Empty();
	if (InSelectInfo != ESelectInfo::Direct)
	{
		bHasUserSelection = true;
	}
	// Revision Details show what the other view selected until this one is shown
	if (IsShown())
	{
		Controller->SelectRevision(GetBranchId(), InItem->Id);
	}
}

TSharedPtr<SWidget> SLoreSourceControlBranchExplorerRevisionHistory::OnContextMenuOpening()
{
	if (ListView->GetNumItemsSelected() != 1)
	{
		return nullptr;
	}

	const TSharedPtr<FLoreBranchExplorerRevisionData> Revision = ListView->GetSelectedItems()[0];

	FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/true, nullptr);

	MenuBuilder.AddMenuEntry(
		NSLOCTEXT("SourceControl.HistoryWindow.Menu", "DiffAgainstPrev", "Diff Against Previous Revision"),
		NSLOCTEXT("SourceControl.HistoryWindow.Menu", "DiffAgainstPrevTooltip", "See changes between this revision and the previous one."),
		FSlateIcon(FAppStyle::GetAppStyleSetName(), "SourceControl.Actions.Diff"),
		FUIAction(
			FExecuteAction::CreateSPLambda(this, [this, Revision]()
			{
				Controller->GetRevisionDetailsController()->DiffRevisions(*Revision, Revision->ParentIdSelf);
			}),
			FCanExecuteAction::CreateSPLambda(this, [this, Revision]()
			{
				const TSharedPtr<FLoreBranchExplorerRevisionData> Details = Controller->GetRevisionDetailsController()->FindRevision(GetBranchId(), Revision->Id);

				const bool bNoParent = Revision->ParentIdSelf.IsEmpty();
				const bool bNoChanges = Details.IsValid() && Details->Files.IsSet() && Details->Files->IsEmpty();

				return !bNoParent && !bNoChanges;
			})
		)
	);

	return MenuBuilder.MakeWidget();
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnListViewScrolled(double InScrollOffset)
{
	if (!bPageRequestInFlight && !IsDateRangeLoaded() && ListView->GetScrollDistanceRemaining().Y < BranchExplorerRevisionHistoryDefs::PaginationThreshold)
	{
		bPageRequestInFlight = Controller->RequestNextBranchHistoryPage();
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnBranchSwitched(const FString& InRepositoryRoot, const FString& InBranchId, const FString& InRevisionId)
{
	// The local branch may be unchanged, as when switching from a personal branch to its parent, so no new history resets the selection
	ListView->RebuildList();
	if (!bHasUserSelection && !HasPendingRevision())
	{
		SelectDefaultRevision();
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnBranchSynced(const FString& InRepositoryRoot, const FString& InRevisionId)
{
	ListView->RebuildList();
	if (!bHasUserSelection && !HasPendingRevision())
	{
		SelectDefaultRevision();
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnRewoundStateChanged(const FString& InRepositoryRoot, bool bInIsRewound)
{
	ListView->RebuildList();
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnBranchListChanged(const FString& InRepositoryRoot)
{
	// Archiving or unarchiving either branch the lanes draw changes their color, which is set when a row is built
	const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = Controller->GetBranchData(GetBranchId());
	const TSharedPtr<FLoreBranchExplorerBranchData> ParentData = BranchData.IsValid() && BranchData->HasParent() ? Controller->GetBranchData(BranchData->ParentId) : nullptr;
	const bool bNewIsLaneArchived = BranchData.IsValid() && BranchData->bDeletedRemote;
	const bool bNewIsParentLaneArchived = ParentData.IsValid() && ParentData->bDeletedRemote;
	if (!Items.IsEmpty() && (bNewIsLaneArchived != bIsLaneArchived || bNewIsParentLaneArchived != bIsParentLaneArchived))
	{
		ListView->RebuildList();
	}
}

TSharedRef<SWidget> SLoreSourceControlBranchExplorerRevisionHistory::MakeArchivedBranchBanner()
{
	return SNew(SBorder)
		.BorderImage(FAppStyle::Get().GetBrush("WhiteBrush"))
		.BorderBackgroundColor(FStyleColors::AccentBlue)
		.HAlign(HAlign_Center)
		.Padding(4.f, 2.f)
		.Clipping(EWidgetClipping::ClipToBounds)
		.Visibility_Lambda([this]() { return IsBranchArchived() ? EVisibility::Visible : EVisibility::Collapsed; })
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			[
				SNew(SImage)
				.Image(FRevisionControlStyleManager::Get().GetBrush("RevisionControl.BranchExplorer.Archive"))
				.DesiredSizeOverride(FVector2D(CoreStyleConstants::Icon16x16))
				.ColorAndOpacity(FStyleColors::Black)
			]
			// Fills rather than sizing to content, so a narrow view shortens the message instead of pushing the link out
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			.Padding(8.f, 0.f, 0.f, 0.f)
			[
				SNew(STextBlock)
				.Text(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetArchivedBranchMessage)
				.ToolTipText(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetArchivedBranchMessage)
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
				.ColorAndOpacity(FStyleColors::Black)
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(8.f, 0.f, 0.f, 0.f)
			[
				SNew(SHyperlink)
				.Style(&FLoreSourceControlBranchHistoryStyle::Get().GetWidgetStyle<FHyperlinkStyle>("DarkHyperlink"))
				.Text(LOCTEXT("ArchivedBranchBannerUnarchive", "Unarchive Branch"))
				.OnNavigate(this, &SLoreSourceControlBranchExplorerRevisionHistory::UnarchiveBranch)
				.Visibility_Lambda([this]() { return CanUnarchiveBranch() ? EVisibility::Visible : EVisibility::Collapsed; })
			]
		];
}

FString SLoreSourceControlBranchExplorerRevisionHistory::GetBranchId() const
{
	return Controller->GetViewedBranchId();
}

FText SLoreSourceControlBranchExplorerRevisionHistory::GetArchivedBranchMessage() const
{
	return FText::Format(
		LOCTEXT("ArchivedBranchBanner", "{0} branch has been archived."),
		Controller->GetBranchDisplayName(Controller->GetRepositoryRoot(), GetBranchId()));
}

bool SLoreSourceControlBranchExplorerRevisionHistory::IsBranchArchived() const
{
	const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = Controller->GetBranchData(GetBranchId());
	return BranchData.IsValid() && BranchData->bDeletedRemote;
}

bool SLoreSourceControlBranchExplorerRevisionHistory::CanUnarchiveBranch() const
{
	const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = Controller->GetBranchData(GetBranchId());
	return BranchData.IsValid() && Controller->CanUnarchiveBranch(BranchData.ToSharedRef());
}

void SLoreSourceControlBranchExplorerRevisionHistory::UnarchiveBranch()
{
	if (const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = Controller->GetBranchData(GetBranchId()))
	{
		Controller->UnarchiveBranch(BranchData.ToSharedRef());
	}
}

EVisibility SLoreSourceControlBranchExplorerRevisionHistory::GetThrobberVisibility() const
{
	return Controller->IsBranchHistoryLoading() || HasPendingRevision() || IsSearchingDateRange() ? EVisibility::Visible : EVisibility::Collapsed;
}

EVisibility SLoreSourceControlBranchExplorerRevisionHistory::GetListVisibility() const
{
	return Controller->IsBranchHistoryLoading() || HasPendingRevision() || IsSearchingDateRange() ? EVisibility::Collapsed : EVisibility::Visible;
}

EVisibility SLoreSourceControlBranchExplorerRevisionHistory::GetEmptyDateRangeMessageVisibility() const
{
	// A history with no revision loaded failed to load, which is not an empty range; clicks outside the button reach the header below
	return IsDateFiltered() && Items.IsEmpty() && !LoadedItems.IsEmpty() && GetListVisibility() == EVisibility::Visible ? EVisibility::SelfHitTestInvisible : EVisibility::Collapsed;
}

FText SLoreSourceControlBranchExplorerRevisionHistory::GetDateRangeLabel(ELoreBranchExplorerDateRange InDateRange)
{
	switch (InDateRange)
	{
	case ELoreBranchExplorerDateRange::LastDay:
		return LOCTEXT("DateRange_LastDay", "Last day");
	case ELoreBranchExplorerDateRange::Last2Days:
		return LOCTEXT("DateRange_Last2Days", "Last 2 days");
	case ELoreBranchExplorerDateRange::Last3Days:
		return LOCTEXT("DateRange_Last3Days", "Last 3 days");
	case ELoreBranchExplorerDateRange::LastWeek:
		return LOCTEXT("DateRange_LastWeek", "Last week");
	case ELoreBranchExplorerDateRange::Last2Weeks:
		return LOCTEXT("DateRange_Last2Weeks", "Last 2 weeks");
	case ELoreBranchExplorerDateRange::LastMonth:
		return LOCTEXT("DateRange_LastMonth", "Last month");
	case ELoreBranchExplorerDateRange::Last3Months:
		return LOCTEXT("DateRange_Last3Months", "Last 3 months");
	case ELoreBranchExplorerDateRange::Last6Months:
		return LOCTEXT("DateRange_Last6Months", "Last 6 months");
	case ELoreBranchExplorerDateRange::LastYear:
		return LOCTEXT("DateRange_LastYear", "Last year");
	case ELoreBranchExplorerDateRange::AllDates:
	default:
		return LOCTEXT("DateRange_AllDates", "All dates");
	}
}

void SLoreSourceControlBranchExplorerRevisionHistory::ApplyDateRange()
{
	DateRangeDay = FDateTime::Today();
	DateRangeStart = BranchExplorerRevisionHistoryDefs::GetDateRangeStart(DateRange, DateRangeDay);
	if (!DateRangeStart.IsSet())
	{
		Items = LoadedItems;
		return;
	}

	const FDateTime Start = DateRangeStart.GetValue();
	Items = LoadedItems.FilterByPredicate([&Start](const TSharedPtr<FLoreBranchExplorerRevisionData>& InItem)
		{
			return InItem->CreatedAt >= Start;
		});
}

bool SLoreSourceControlBranchExplorerRevisionHistory::IsDateFiltered() const
{
	return DateRangeStart.IsSet();
}

bool SLoreSourceControlBranchExplorerRevisionHistory::IsDateRangeLoaded() const
{
	// Revisions come newest first, so one older than the range means every later page is too
	return DateRangeStart.IsSet() && !LoadedItems.IsEmpty() && LoadedItems.Last()->CreatedAt < DateRangeStart.GetValue();
}

bool SLoreSourceControlBranchExplorerRevisionHistory::IsSearchingDateRange() const
{
	return IsDateFiltered() && Items.IsEmpty() && !LoadedItems.IsEmpty() && !IsDateRangeLoaded() && !bReachedLastRevision;
}

TSharedRef<SWidget> SLoreSourceControlBranchExplorerRevisionHistory::MakeEmptyDateRangeMessage()
{
	// Fills the uncovered width and centers its rows there, as centering the box itself would shift it by the whole right padding
	return SNew(SBox)
		.Visibility(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetEmptyDateRangeMessageVisibility)
		.VAlign(VAlign_Top)
		.Padding_Lambda([this]()
			{
				// 32 below the header row; open Revision Details overlay the columns from Date on in the vertical layout
				const bool bIsCovered = Layout.Get() == ELoreBranchExplorerLayout::Vertical && Controller->IsRevisionDetailsExpanded();
				return FMargin(0.f, 64.f, bIsCovered ? GetDateColumnToEdgeWidth().Get(0.f) : 0.f, 0.f);
			})
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Center)
			[
				SNew(STextBlock)
				.Text(this, &SLoreSourceControlBranchExplorerRevisionHistory::GetEmptyDateRangeMessage)
				.ColorAndOpacity(FStyleColors::Hover2)
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Center)
			.Padding(0.f, 8.f, 0.f, 0.f)
			[
				SNew(SButton)
				.ButtonStyle(FAppStyle::Get(), "SecondaryButton")
				.Text(LOCTEXT("ResetFilters_Label", "Reset filters"))
				.OnClicked(this, &SLoreSourceControlBranchExplorerRevisionHistory::OnResetDateRangeClicked)
			]
		];
}

FText SLoreSourceControlBranchExplorerRevisionHistory::GetEmptyDateRangeMessage() const
{
	switch (DateRange)
	{
	case ELoreBranchExplorerDateRange::LastDay:
		return LOCTEXT("NoRevisions_LastDay", "No revisions in the last day");
	case ELoreBranchExplorerDateRange::Last2Days:
		return LOCTEXT("NoRevisions_Last2Days", "No revisions in the last 2 days");
	case ELoreBranchExplorerDateRange::Last3Days:
		return LOCTEXT("NoRevisions_Last3Days", "No revisions in the last 3 days");
	case ELoreBranchExplorerDateRange::LastWeek:
		return LOCTEXT("NoRevisions_LastWeek", "No revisions in the last week");
	case ELoreBranchExplorerDateRange::Last2Weeks:
		return LOCTEXT("NoRevisions_Last2Weeks", "No revisions in the last 2 weeks");
	case ELoreBranchExplorerDateRange::LastMonth:
		return LOCTEXT("NoRevisions_LastMonth", "No revisions in the last month");
	case ELoreBranchExplorerDateRange::Last3Months:
		return LOCTEXT("NoRevisions_Last3Months", "No revisions in the last 3 months");
	case ELoreBranchExplorerDateRange::Last6Months:
		return LOCTEXT("NoRevisions_Last6Months", "No revisions in the last 6 months");
	case ELoreBranchExplorerDateRange::LastYear:
		return LOCTEXT("NoRevisions_LastYear", "No revisions in the last year");
	case ELoreBranchExplorerDateRange::AllDates:
	default:
		return FText::GetEmpty();
	}
}

FReply SLoreSourceControlBranchExplorerRevisionHistory::OnResetDateRangeClicked()
{
	// The list follows on the next tick, like every explorer sharing the filter
	Controller->GetViewFilter()->DateRange = ELoreBranchExplorerDateRange::AllDates;
	return FReply::Handled();
}

void SLoreSourceControlBranchExplorerRevisionHistory::OnBranchHistoryChanged(const FString& InBranchId, const TArray<TSharedPtr<FLoreBranchExplorerRevisionData>>& InRevisions)
{
	if (InBranchId != GetBranchId())
	{
		return;
	}

	LoadedItems = InRevisions;
	ApplyDateRange();
	ItemsBranchId = InBranchId;
	// A branch whose history is still loading, or has no revision in the date range, has none to show, unless one was asked for
	const bool bKeepsUnlistedRevision = !UnlistedRevisionId.IsEmpty() && InBranchId == SelectionBranchId;
	if (Items.IsEmpty() && !HasPendingRevision() && !bKeepsUnlistedRevision && IsShown())
	{
		Controller->SelectRevision(FString(), FString());
	}

	bPageRequestInFlight = false;
	bReachedLastRevision = false;
	// Cached revisions would keep their rows, whose graph cell may be outdated
	ListView->RebuildList();

	// The default follows the synced revision as pages load in, until the user picks another one in this branch
	const TArray<TSharedPtr<FLoreBranchExplorerRevisionData>> SelectedItems = ListView->GetSelectedItems();
	const bool bIsSelectionLost = UnlistedRevisionId.IsEmpty() && (SelectedItems.IsEmpty() || !Items.Contains(SelectedItems[0]));
	if (InBranchId != SelectionBranchId || bIsSelectionLost)
	{
		SelectionBranchId = InBranchId;
		bHasUserSelection = false;
		UnlistedRevisionId.Empty();
	}

	// A revision opened while the history was refreshing is judged against the cached one, so the refresh may list it
	const TSharedPtr<FLoreBranchExplorerRevisionData>* UnlistedItem = UnlistedRevisionId.IsEmpty()
		? nullptr
		: Items.FindByPredicate([this](const TSharedPtr<FLoreBranchExplorerRevisionData>& InItem) { return InItem->Id == UnlistedRevisionId; });
	if (HasPendingRevision())
	{
		ResolvePendingRevision();
	}
	else if (UnlistedItem != nullptr)
	{
		ListView->SetSelection(*UnlistedItem, ESelectInfo::Direct);
		ListView->RequestScrollIntoView(*UnlistedItem);
	}
	else if (!bHasUserSelection)
	{
		SelectDefaultRevision();
	}
}

#undef LOCTEXT_NAMESPACE
