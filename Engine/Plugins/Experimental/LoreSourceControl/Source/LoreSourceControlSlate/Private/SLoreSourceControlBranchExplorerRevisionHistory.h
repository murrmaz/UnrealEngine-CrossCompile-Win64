// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "Input/Reply.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Misc/Attribute.h"
#include "Misc/DateTime.h"
#include "Misc/Optional.h"
#include "Styling/SlateTypes.h"
#include "Templates/SharedPointer.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Views/SListView.h"

class ILoreSourceControlBranchExplorerController;
class SHeaderRow;
enum class ELoreBranchExplorerDateRange : uint8;
enum class ELoreBranchExplorerLayout : uint8;
struct FLoreBranchExplorerRevisionData;

/** Read-only history of the branch selected in the branch explorer */
class SLoreSourceControlBranchExplorerRevisionHistory : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SLoreSourceControlBranchExplorerRevisionHistory) {}
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlBranchExplorerController>, Controller)
		/** The layout of the Branch Explorer holding the history */
		SLATE_ATTRIBUTE(ELoreBranchExplorerLayout, Layout)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);
	virtual ~SLoreSourceControlBranchExplorerRevisionHistory() override;

	virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override;

	/** Selects the given revision once the given branch is shown, loading its history page by page until it is listed */
	void ShowRevision(const FString& InBranchId, const FString& InRevisionId);
	/** Makes Revision Details show the highlighted row on the next tick, as they don't follow it while the view is hidden */
	void OnShown();
	/** Width from the Date column to the right edge, which Revision Details covers in the vertical layout; unset until those columns are laid out */
	TOptional<float> GetDateColumnToEdgeWidth() const;

	/** The range as the Filter menu names it */
	static FText GetDateRangeLabel(ELoreBranchExplorerDateRange InDateRange);

private:
	bool IsShown() const;
	/** Rebuilds the header for the current layout, as the vertical one drops the Graph column and shortens the revision header */
	void RefreshColumns();
	void SyncDetailsWithSelection();
	TSharedRef<ITableRow> OnGenerateRow(TSharedPtr<FLoreBranchExplorerRevisionData> InItem, const TSharedRef<STableViewBase>& InOwnerTable);
	void OnListViewScrolled(double InScrollOffset);
	void OnSelectionChanged(TSharedPtr<FLoreBranchExplorerRevisionData> InItem, ESelectInfo::Type InSelectInfo);
	TSharedPtr<SWidget> OnContextMenuOpening();

	/** Gets the revision synced on the shown branch, returns false when the user is not on it */
	bool GetSyncedRevision(FString& OutRevisionId) const;
	/** Highlights the synced revision when listed, the latest one otherwise */
	void SelectDefaultRevision();
	/** Selects the pending revision once listed, or no row when the history ends without it */
	void ResolvePendingRevision();
	bool HasPendingRevision() const;

	void OnBranchSwitched(const FString& InRepositoryRoot, const FString& InBranchId, const FString& InRevisionId);
	void OnBranchSynced(const FString& InRepositoryRoot, const FString& InRevisionId);
	void OnRewoundStateChanged(const FString& InRepositoryRoot, bool bInIsRewound);
	void OnBranchListChanged(const FString& InRepositoryRoot);
	void OnBranchHistoryChanged(const FString& InBranchId, const TArray<TSharedPtr<FLoreBranchExplorerRevisionData>>& InRevisions);

	/** The branch shown, owned by the controller; its history is requested once the view is ticked */
	FString GetBranchId() const;

	TSharedRef<SWidget> MakeArchivedBranchBanner();
	FText GetArchivedBranchMessage() const;
	/** The shown branch stays listed while archived, read-only and dimmed */
	bool IsBranchArchived() const;
	bool CanUnarchiveBranch() const;
	void UnarchiveBranch();

	/** Lists the loaded revisions that fall in the date range of the view filter */
	void ApplyDateRange();
	bool IsDateFiltered() const;
	/** Whether the loaded revisions reach past the start of the date range, so later pages add no rows */
	bool IsDateRangeLoaded() const;
	/** Whether pages are still being loaded to find a revision in the date range */
	bool IsSearchingDateRange() const;
	TSharedRef<SWidget> MakeEmptyDateRangeMessage();
	FText GetEmptyDateRangeMessage() const;
	FReply OnResetDateRangeClicked();

	EVisibility GetThrobberVisibility() const;
	EVisibility GetListVisibility() const;
	EVisibility GetEmptyDateRangeMessageVisibility() const;

	TSharedPtr<ILoreSourceControlBranchExplorerController> Controller;
	TAttribute<ELoreBranchExplorerLayout> Layout;

	/** Every revision loaded for the branch, newest first */
	TArray<TSharedPtr<FLoreBranchExplorerRevisionData>> LoadedItems;
	/** Revisions listed, the loaded ones in the date range; must be kept alive for SListView */
	TArray<TSharedPtr<FLoreBranchExplorerRevisionData>> Items;
	/** The range the listed revisions were picked with */
	ELoreBranchExplorerDateRange DateRange{};
	/** The oldest time the date range lists, unset for all dates */
	TOptional<FDateTime> DateRangeStart;
	/** The local day the range start was counted from, it moves on at midnight */
	FDateTime DateRangeDay;
	/** The branch the listed revisions belong to, which may differ from the one the controller holds for another explorer instance */
	FString ItemsBranchId;

	TSharedPtr<SListView<TSharedPtr<FLoreBranchExplorerRevisionData>>> ListView;
	TSharedPtr<SHeaderRow> HeaderRow;
	/** Starts at the left edge of the Date column in the vertical layout, where Revision Details begins */
	TSharedPtr<SWidget> VerticalDateHeader;
	/** Whether the columns were last built for the vertical layout */
	bool bHasVerticalColumns = false;

	FTableColumnHeaderStyle HeaderColumnStyle;
	FHeaderRowStyle HeaderRowStyle;
	FTableRowStyle RowStyle;

	/** Whether the repository has conflicts or changes pending check-in, as of the last tick */
	bool bHasConflicts = false;
	bool bHasChangesToCheckIn = false;

	/** Whether the shown branch and its parent were archived when the rows were built, which dims their lanes */
	bool bIsLaneArchived = false;
	bool bIsParentLaneArchived = false;

	/** Set once the user picks a row, which then stays selected instead of the default one */
	bool bHasUserSelection = false;
	/** The branch the selection belongs to, a newly shown branch starts from the default row */
	FString SelectionBranchId;

	/** The revision to select once listed, empty for none; it takes the place of the default one meanwhile */
	FString PendingRevisionId;
	/** The branch whose history lists the pending revision, which is dropped if another branch is shown */
	FString PendingRevisionBranchId;
	/** The pending revision the history ended without, which Revision Details keep showing with no row highlighted until the user picks one; empty for none */
	FString UnlistedRevisionId;
	bool bIsDetailsSyncPending = false;
	/** The selection in Revision Details when the view was shown */
	FString ShownRevisionBranchId;
	FString ShownRevisionId;

	bool bPageRequestInFlight = false;
	/** Set when the controller declines a page request, cleared on each data change */
	bool bReachedLastRevision = false;
};
