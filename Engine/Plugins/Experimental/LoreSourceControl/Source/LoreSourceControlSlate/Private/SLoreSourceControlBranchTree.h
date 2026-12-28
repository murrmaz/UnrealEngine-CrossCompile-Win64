// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "ILoreSourceControlBranchExplorerController.h"
#include "Input/Events.h"
#include "Input/Reply.h"
#include "Misc/Attribute.h"
#include "Styling/SlateColor.h"
#include "Styling/SlateTypes.h"
#include "Templates/SharedPointer.h"
#include "Types/SlateEnums.h"
#include "Types/SlateStructs.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Views/STreeView.h"

class IMenu;
class SBorder;
class SButton;
class SLoreBranchActionsMenu;
class SMenuAnchor;
class SScrollBox;
class SSearchBox;
struct FLoreBranchAction;

/** The Branch Selector, a "Viewing: <branch>" dropdown holding the branch tree */
class SLoreSourceControlBranchTree : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SLoreSourceControlBranchTree) {}
		SLATE_ARGUMENT(TSharedPtr<ILoreSourceControlBranchExplorerController>, Controller)
		/** The panel holding the Branch Selector, whose right edge the popup stays within */
		SLATE_ARGUMENT(TSharedPtr<SWidget>, Panel)
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	virtual FReply OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent) override;

	/** Rebuild the branch tree, preserving the expansion state. Also driven by local UI changes that have no source control event behind them. */
	void Refresh();
	/** Selects the given branch's row, expanding its ancestors and scrolling it into view */
	void SelectBranch(const TSharedRef<FLoreBranchExplorerBranchData>& InBranch);
	/** Selects the given branch's row as it is, without expanding or scrolling to it */
	void SelectBranchRow(const TSharedRef<FLoreBranchExplorerBranchData>& InBranch);
	/** Expands the ancestors of the given branch and keeps them expanded */
	void ExpandToBranch(const FString& InBranchId);
	void SaveExpandedBranches();
	void RestoreExpandedBranches();

	/** While only local branches are listed, personal branch owners are only partially known, so the filters are disabled */
	static bool IsBranchListLocalOnly();

	/** Archived branches are only listed while the user is on, viewing or chose to show them, or one of their descendants */
	bool ShouldShowBranch(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData) const;

private:
	bool IsBranchSelectorOpen() const;
	/** Viewport width of the tree, so short content still fills the panel instead of the scroll box shrinking it */
	FOptionalSize GetBranchTreeViewportWidth() const;
	/** The tree cannot scroll itself here, so keyboard navigation has to move the scroll box instead */
	void OnBranchTreeSelectionChanged(TSharedPtr<FLoreBranchExplorerBranchData> InBranchData, ESelectInfo::Type InSelectInfo);

	TSharedRef<SWidget> MakeBranchTree();
	/** "Viewing: <branch>", opening the branch tree to pick the branch to view */
	TSharedRef<SWidget> MakeBranchSelector();
	/** Green on the personal branch in use, orange on a branch holding the user's personal backups */
	TSharedRef<SWidget> MakeBackupDot(const TAttribute<TSharedPtr<FLoreBranchExplorerBranchData>>& InBranch);
	TSharedPtr<FLoreBranchExplorerBranchData> GetViewedBranch() const;
	FText GetViewedBranchLabel();
	/** Below the field, aligned to its right edge where the wider popup would run past the panel's */
	EMenuPlacement GetBranchSelectorPlacement() const;
	FReply OnBranchSelectorClicked();
	FReply OpenBranchSelector();
	void OnBranchSelectorOpenChanged(bool bInIsOpen);

	bool IsSearchingBranches() const;
	FText GetBranchSearchHighlightText() const;
	void OnBranchSearchTextChanged(const FText& InText);
	/** While only local branches are listed, the switch button switches to the typed branch, reaching ones the list doesn't hold */
	FReply OnSwitchToTypedBranchInSelectorClicked();
	FReply OnBranchSearchKeyDown(const FGeometry& InGeometry, const FKeyEvent& InKeyEvent);
	/** Typing on a row starts a new search with that character */
	FReply OnBranchSelectorKeyChar(const FGeometry& InGeometry, const FCharacterEvent& InCharacterEvent);
	/** Adds the branch to the search's shown branches when it or a branch under it matches, returning whether it did */
	bool CollectBranchSearchMatches(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranch);

	/** Name with an archived suffix, backup dot, the viewed or synced icon, then the chevron opening the branch's actions */
	TSharedRef<ITableRow> GenerateBranchRow(TSharedPtr<FLoreBranchExplorerBranchData> BranchData, const TSharedRef<STableViewBase>& OwningWidget);
	/** Other users' personal branches are read-only in the tree */
	bool IsBranchRowEnabled(const TSharedPtr<FLoreBranchExplorerBranchData>& BranchData) const;
	FText GetBranchRowToolTip(const TSharedPtr<FLoreBranchExplorerBranchData>& BranchData) const;

	bool HasPersonalBranch(const TSharedPtr<FLoreBranchExplorerBranchData>& BranchData);
	bool IsCurrentLocalBranch(const TSharedPtr<FLoreBranchExplorerBranchData>& BranchData);
	bool IsCurrentPersonalBranch(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData);
	bool ShouldShowPersonalBranch(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData) const;
	bool HasChildBranches(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranch) const;
	void GenerateChildItems(TSharedPtr<FLoreBranchExplorerBranchData> BranchData, TArray<TSharedPtr<FLoreBranchExplorerBranchData>>& BranchChildren);
	void SortChildItems(TArray<TSharedPtr<FLoreBranchExplorerBranchData>>& UnorderedChildren);

	void OnBranchTreeClick(TSharedPtr<FLoreBranchExplorerBranchData> SelectedBranch);
	void OnBranchTreeExpansionChanged(TSharedPtr<FLoreBranchExplorerBranchData> InItem, bool bInExpanded);
	FReply OnBranchTreeKeyDown(const FGeometry& InGeometry, const FKeyEvent& InKeyEvent);

	void OnBranchActionsButtonHovered(TSharedPtr<FLoreBranchExplorerBranchData> InBranch);
	FReply OnBranchActionsButtonClicked(TSharedPtr<FLoreBranchExplorerBranchData> InBranch);
	FReply OnBranchRowMouseMove(const FGeometry& InGeometry, const FPointerEvent& InMouseEvent, TSharedPtr<FLoreBranchExplorerBranchData> InBranch);
	/** Opens the branch's actions beside the Branch Selector, closing another row's, and returns them */
	TSharedPtr<SLoreBranchActionsMenu> OpenBranchActions(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranch);
	void CloseBranchActions();
	void OnBranchActionsDismissed(TSharedRef<IMenu> InMenu);
	FReply OnBranchActionsBack();
	static FReply FocusFirstBranchAction(const TSharedPtr<SLoreBranchActionsMenu>& InMenu);
	/** Preview, Switch, Merge from, Compare, and Archive or Unarchive; the owner can archive a personal branch they are not on */
	TArray<FLoreBranchAction> MakeBranchActions(const TSharedRef<FLoreBranchExplorerBranchData>& InBranch);

	void RefreshBranchItems();
	/** Expands the ancestors of the given branch, returns whether any was collapsed */
	bool ExpandBranch(const FString& InBranchId);
	TArray<FString> GetExpandedBranchIds() const;
	void ExpandBranches(const TArray<FString>& BranchIds);
	/** Rows of newly expanded branches only exist once the tree refreshes */
	EActiveTimerReturnType ScrollSelectedBranchIntoView(double InCurrentTime, float InDeltaTime);

	FText GetBranchDisplayName(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData);
	FSlateColor GetBranchNameColor(const TSharedPtr<FLoreBranchExplorerBranchData>& InBranchData);

	TSharedPtr<ILoreSourceControlBranchExplorerController> Controller;
	/** Weak, as the panel holds the Branch Selector */
	TWeakPtr<SWidget> Panel;
	/** If true it is currently updating the tree view */
	bool bIsUpdatingTreeView = false;

	TSharedPtr<STreeView<TSharedPtr<FLoreBranchExplorerBranchData>>> BranchTreeView;
	/** The "Viewing: <branch>" dropdown, holding the tree */
	TSharedPtr<SMenuAnchor> BranchSelector;
	TSharedPtr<SButton> BranchSelectorButton;
	/** The Branch Selector's popup, beside which a row's actions open */
	TSharedPtr<SBorder> BranchSelectorPopup;
	TSharedPtr<SSearchBox> BranchSearchBox;
	/** Trimmed, empty when not searching */
	FString BranchSearchText;
	/** Branches whose name holds the search, and their ancestors */
	TSet<FString> BranchSearchShownIds;
	/** The open row actions, and the branch they act on */
	TWeakPtr<IMenu> BranchActionsMenu;
	TWeakPtr<SLoreBranchActionsMenu> BranchActionsMenuContent;
	FString BranchActionsBranchId;
	FTableRowStyle BranchRowStyle;
	/** Scrolls the tree horizontally when a deep hierarchy grows wider than the panel */
	TSharedPtr<SScrollBox> BranchTreeScrollBox;
	/** Scrolls the tree vertically, which the tree no longer does on its own */
	TSharedPtr<SScrollBox> BranchTreeVerticalScrollBox;

	/** List of all branches */
	TArray<TSharedPtr<FLoreBranchExplorerBranchData>> Branches;
	/** List of parent branches only, must be kept alive for STreeView */
	TArray<TSharedPtr<FLoreBranchExplorerBranchData>> ParentBranchListItems;
	/** Parent-to-children relationship map */
	TMap<FString, TArray<TSharedPtr<FLoreBranchExplorerBranchData>>> BranchParentToChildrenMap;
};
