// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlBranchExplorerController.h"
#include "LoreSourceControlPrivateOperations.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlNotification.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ILoreSourceControlSlateModule.h"
#include "Editor.h"
#include "StatusBarSubsystem.h"
#include "LoreSourceControlHandlers.h"
#include "LoreSourceControlCached.h"
#include "LoreSourceControlPersonalBranch.h"
#include "UnsavedAssetsTrackerModule.h"
#include "LoreSourceControlCVars.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlUtils.h"
#include "LoreSourceControlBranchExplorerHistoryController.h"
#include "LoreSourceControlBranchExplorerRevisionDetailsController.h"
#include "LoreSourceControlCompareController.h"
#include "Internationalization/Culture.h"
#include "Misc/MessageDialog.h"
#include "LoreBranchExplorerUserSettings.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SWindow.h"
#include "Styling/AppStyle.h"

DEFINE_LOG_CATEGORY_STATIC(LogLoreBranchExplorer, Log, All);

#define LOCTEXT_NAMESPACE "LoreSourceControlBranchExplorerController"

namespace
{

static FLoreBranchExplorerBranchData BranchDataFromRef(const FLoreSourceControlBranch& InBranch)
{
	FLoreBranchExplorerBranchData BranchData;
	BranchData.Id                    = InBranch.Id;
	BranchData.Name                  = InBranch.Name;
	BranchData.Category              = InBranch.Category;
	BranchData.ParentId              = InBranch.Parent;
	BranchData.HeadLocal             = InBranch.HeadLocal;
	BranchData.HeadRemote            = InBranch.HeadRemote;
	BranchData.BranchPoint           = InBranch.BranchPoint;
	BranchData.CreatedBy.Id          = InBranch.CreatedById;
	BranchData.CreatedBy.DisplayName = InBranch.CreatedBy;
	BranchData.CreatedAt             = InBranch.CreatedAt;
	BranchData.bDeletedLocal         = InBranch.bDeletedLocal;
	BranchData.bDeletedRemote        = InBranch.bDeletedRemote;
	BranchData.Stack.Reserve(InBranch.Stack.Num());
	for (const FLoreSourceControlBranchPoint& BranchPoint : InBranch.Stack)
	{
		BranchData.Stack.Emplace(BranchPoint.Branch);
	}
	return BranchData;
}

static FLoreBranchExplorerBranchData BranchDataFromInfo(const FString& InRepositoryRoot, const TMap<FString, FString>& InBranchInfo)
{
	FLoreBranchExplorerBranchData BranchData;
	BranchData.Id                    = InBranchInfo.FindRef(ELoreBranchInfoKeys::Id);
	BranchData.Name                  = InBranchInfo.FindRef(ELoreBranchInfoKeys::Name);
	BranchData.Category              = InBranchInfo.FindRef(ELoreBranchInfoKeys::Category);
	BranchData.ParentId              = InBranchInfo.FindRef(ELoreBranchInfoKeys::Parent);
	BranchData.HeadLocal             = InBranchInfo.FindRef(ELoreBranchInfoKeys::HeadLocal);
	BranchData.HeadRemote            = InBranchInfo.FindRef(ELoreBranchInfoKeys::HeadRemote);
	BranchData.BranchPoint           = InBranchInfo.FindRef(ELoreBranchInfoKeys::BranchPoint);
	BranchData.CreatedBy.Id          = InBranchInfo.FindRef(ELoreBranchInfoKeys::CreatedById);
	BranchData.CreatedBy.DisplayName = InBranchInfo.FindRef(ELoreBranchInfoKeys::CreatedBy);
	FDateTime::ParseIso8601(*InBranchInfo.FindRef(ELoreBranchInfoKeys::CreatedAt), BranchData.CreatedAt);
	BranchData.bDeletedLocal         = InBranchInfo.FindRef(ELoreBranchInfoKeys::DeletedLocal).ToBool();
	BranchData.bDeletedRemote        = InBranchInfo.FindRef(ELoreBranchInfoKeys::DeletedRemote).ToBool();

	// The branch info leaves out the branch point stack; the ancestors' parents are cached.
	FString AncestorId = BranchData.ParentId;
	while (!AncestorId.IsEmpty() && !BranchData.Stack.Contains(AncestorId))
	{
		BranchData.Stack.Add(AncestorId);
		AncestorId = LoreSourceControlCached::GetBranchParentId(InRepositoryRoot, AncestorId);
	}
	return BranchData;
}

class FArchivedBranchToastNotifier
{
public:
	~FArchivedBranchToastNotifier()
	{
		Hide();
	}

	void Evaluate(const TSharedPtr<FLoreBranchExplorerBranchData>& BranchData)
	{
		check(IsInGameThread());

		const bool bArchived = BranchData.IsValid() && BranchData->bDeletedRemote;
		const FString BranchId = bArchived ? BranchData->Id : FString();

		// Branch identity changed (or became empty / non-archived): retire any stale toast and re-arm.
		if (BranchId != NotifiedBranchId)
		{
			Hide();
			NotifiedBranchId = BranchId;
			bDismissed = false;
		}

		// Show only when the branch is archived, the user hasn't dismissed it, and no toast is up yet.
		if (bArchived && !bDismissed && !Notification.IsValid())
		{
			Show(*BranchData);
		}
	}

private:
	void Show(const FLoreBranchExplorerBranchData& BranchData)
	{
		check(IsInGameThread());

		const FText Message = FText::Format(
			LOCTEXT("ArchivedBranchToast_Message", "The current branch '{0}' has been archived on the server. Committing new changes will restore it."),
			FText::FromString(BranchData.Name)
		);

		FNotificationInfo Info(Message);
		Info.bFireAndForget = false;
		Info.bUseThrobber = false;
		Info.ExpireDuration = 0.0f;
		Info.FadeOutDuration = 0.0f;
		Info.Image = FAppStyle::GetBrush("Icons.WarningWithColor");
		Info.ButtonDetails.Add(FNotificationButtonInfo(
			LOCTEXT("ArchivedBranchToast_Dismiss", "Dismiss"),
			LOCTEXT("ArchivedBranchToast_Dismiss_Tooltip", "Dismiss this notification"),
			FSimpleDelegate::CreateLambda([this]()
			{
				bDismissed = true;
				Hide();
			})));

		Notification = FSlateNotificationManager::Get().AddNotification(Info);

		if (TSharedPtr<SNotificationItem> Pin = Notification.Pin())
		{
			Pin->SetCompletionState(SNotificationItem::CS_Pending);
		}
	}

	void Hide()
	{
		if (TSharedPtr<SNotificationItem> Pin = Notification.Pin())
		{
			Pin->SetCompletionState(SNotificationItem::CS_None);
			Pin->ExpireAndFadeout();
		}
		Notification.Reset();
	}

	TWeakPtr<SNotificationItem> Notification;
	FString NotifiedBranchId;
	bool bDismissed = false;
};

}

class FLoreSourceControlBranchExplorerController : public ILoreSourceControlBranchExplorerController
{
public:
	FLoreSourceControlBranchExplorerController()
		: HistoryController(MakeShared<FLoreSourceControlBranchExplorerHistoryController>(*this, Cache))
		, RevisionDetailsController(MakeShared<FLoreSourceControlBranchExplorerRevisionDetailsController>(*this, Cache))
	{
		// Only ticks when running with a UI.
		if (!IsRunningCommandlet())
		{
			// AddSP doesn't work within a constructor function.
			TickHandle = FTSTicker::GetCoreTicker().AddTicker(
				FTickerDelegate::CreateLambda(
					[this](float)
					{
						Tick();
						return true;
					}), 0.1f
			);
		}
	}

	virtual ~FLoreSourceControlBranchExplorerController()
	{
		UnregisterProjectsHandlers();
		UnregisterBranchHandlers();
		UnregisterCultureHandler();

		FTSTicker::RemoveTicker(TickHandle);
		TickHandle.Reset();
	}

private:
	void RegisterProjectHandlers()
	{
		if (ISourceControlModule* SourceControlModule = ISourceControlModule::GetPtr())
		{
			if (!ProjectsChangedHandle.IsValid())
			{
				ProjectsChangedHandle = SourceControlModule->OnCustomProjectsChanged().AddSP(
					this, &FLoreSourceControlBranchExplorerController::OnProjectsChangedHandler
				);
			}
		}
	}

	void UnregisterProjectsHandlers()
	{
		if (ISourceControlModule* SourceControlModule = ISourceControlModule::GetPtr())
		{
			if (ProjectsChangedHandle.IsValid())
			{
				SourceControlModule->OnCustomProjectsChanged().Remove(ProjectsChangedHandle);
			}

			ProjectsChangedHandle.Reset();
		}
	}

	void RegisterBranchHandlers()
	{
		if (FLoreSourceControlModule* LoreModule = FLoreSourceControlModule::TryGet())
		{
			FLoreSourceControlNotification& Notification = LoreModule->GetNotification();
			if (!BranchCreatedHandle.IsValid())
			{
				BranchCreatedHandle = Notification.OnBranchCreated().AddSP(
					this, &FLoreSourceControlBranchExplorerController::OnBranchCreatedHandler
				);
			}
			if (!BranchDeletedHandle.IsValid())
			{
				BranchDeletedHandle = Notification.OnBranchDeleted().AddSP(
					this, &FLoreSourceControlBranchExplorerController::OnBranchDeletedHandler
				);
			}
			if (!BranchPushedHandle.IsValid())
			{
				BranchPushedHandle = Notification.OnBranchPushed().AddSP(
					this, &FLoreSourceControlBranchExplorerController::OnBranchPushedHandler
				);
			}
		}
	}

	void UnregisterBranchHandlers()
	{
		if (FLoreSourceControlModule* LoreModule = FLoreSourceControlModule::TryGet())
		{
			FLoreSourceControlNotification& Notification = LoreModule->GetNotification();
			if (BranchPushedHandle.IsValid())
			{
				Notification.OnBranchPushed().Remove(BranchPushedHandle);
			}
			if (BranchDeletedHandle.IsValid())
			{
				Notification.OnBranchDeleted().Remove(BranchDeletedHandle);
			}
			if (BranchCreatedHandle.IsValid())
			{
				Notification.OnBranchCreated().Remove(BranchCreatedHandle);
			}

			BranchPushedHandle.Reset();
			BranchDeletedHandle.Reset();
			BranchCreatedHandle.Reset();
		}
	}

	void RegisterCultureHandler()
	{
		if (!OnCultureChangedHandle.IsValid() && FInternationalization::IsAvailable())
		{
			OnCultureChangedHandle = FInternationalization::Get().OnCultureChanged().AddSP(
				this, &FLoreSourceControlBranchExplorerController::OnCultureChangedHandler);
		}
	}

	void UnregisterCultureHandler()
	{
		if (OnCultureChangedHandle.IsValid())
		{
			if (FInternationalization::IsAvailable())
			{
				FInternationalization::Get().OnCultureChanged().Remove(OnCultureChangedHandle);
			}
			OnCultureChangedHandle.Reset();
		}
	}

	void OnProjectsChangedHandler()
	{
	}

	/**
	 * Whether a branch event concerns a branch this explorer shows. Without remote branches that is the cached branches,
	 * plus the archived branches the user made visible, which the listing drops from the cache.
	 */
	bool IsTrackedBranch(const FString& InRepositoryRoot, const FString& InBranch) const
	{
		if (LoreSourceControlCVars::CVarLoreRevisionControlRemoteBranchesEnable.GetValueOnGameThread())
		{
			return true;
		}
		if (!LoreSourceControlCached::GetBranchId(InRepositoryRoot, InBranch).IsEmpty())
		{
			return true;
		}
		// Visible archived branches belong to the current repository only, and events may name the branch rather than give its id
		if (InRepositoryRoot == CurrentRepositoryRoot)
		{
			for (const TPair<FString, TSharedPtr<FLoreBranchExplorerBranchData>>& Entry : ArchivedBranches)
			{
				if (Entry.Key == InBranch || (Entry.Value.IsValid() && Entry.Value->Name == InBranch))
				{
					return true;
				}
			}
		}
		return false;
	}

	void OnBranchCreatedHandler(const FString& InRepositoryRoot, const FLoreEventBranchCreatedData& InEventData)
	{
		check(IsInGameThread());

		// Without remote branches only cached branches are handled, fetching others would add remote-only branches to the list.
		const bool bRemoteBranchesEnabled = LoreSourceControlCVars::CVarLoreRevisionControlRemoteBranchesEnable.GetValueOnGameThread();
		if (!bRemoteBranchesEnabled && LoreSourceControlCached::GetBranchId(InRepositoryRoot, InEventData.Branch).IsEmpty())
		{
			return;
		}

		// Request created branch info to update the cache, instead of requesting a whole BranchList operation.
		// The operation's Refresh call will broadcast the branch events
		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(InEventData.Branch);
		
		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous);
	}

	void OnBranchDeletedHandler(const FString& InRepositoryRoot, const FLoreEventBranchDeletedData& InEventData)
	{
		check(IsInGameThread());

		// Fetching untracked branches would add remote-only branches to a local-only list.
		if (!IsTrackedBranch(InRepositoryRoot, InEventData.Branch))
		{
			return;
		}

		// Request deleted branch info to update the cache, instead of requesting a whole BranchList operation.
		// The operation's Refresh call will broadcast the branch events
		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(InEventData.Branch);

		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous);
	}

	void OnBranchPushedHandler(const FString& InRepositoryRoot, const FLoreEventBranchPushedData& InEventData)
	{
		check(IsInGameThread());

		// Fetching untracked branches would add remote-only branches to a local-only list.
		if (!IsTrackedBranch(InRepositoryRoot, InEventData.Branch))
		{
			return;
		}

		// Request pushed branch info to update the cache, instead of requesting a whole BranchList operation.
		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(InEventData.Branch);

		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateSPLambda(this,
				[this, InRepositoryRoot = InRepositoryRoot, Revision = InEventData.Revision, UserId = InEventData.UserId](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
				{
					if (InResult != ECommandResult::Succeeded)
					{
						return;
					}
					if (InRepositoryRoot != CurrentRepositoryRoot)
					{
						return;
					}

					TSharedRef<FBranchInfo, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FBranchInfo>(InOperation);

					const TMap<FString, FString>& BranchInfo = Operation->GetBranchInfo();
					if (BranchInfo.IsEmpty())
					{
						return;
					}

					// A delayed push can land after its branch was archived, and would otherwise announce
					// a branch the graph has already been told to remove.
					const bool bDeletedRemote = BranchInfo.FindRef(ELoreBranchInfoKeys::DeletedRemote).ToBool();
					if (bDeletedRemote)
					{
						return;
					}

					// Now that the cache is updated broadcast onwards.
					OnSourceControlBranchPushed.Broadcast(InRepositoryRoot, Operation->GetBranch(), Revision, UserId);
				}
			)
		);
	}

	void OnCultureChangedHandler()
	{
		OnSourceControlCultureChanged.Broadcast(
			FInternationalization::Get().GetCurrentLanguage()->GetName(),
			FInternationalization::Get().GetCurrentLocale()->GetName());
	}

public:
	void Tick()
	{
		if (!FLoreSourceControlModule::Get().GetProvider().IsAvailable())
		{
			if (bIsAvailableLore)
			{
				bIsRewound = false;
				bIsAvailableLore = false;
				OnSourceControlUnavailable.Broadcast();

				// Reset.
				RepositoryRoot = FString();

				Branches.Empty();
				PersonalBranchOwners.Empty();
				ArchivedBranches.Empty();
				ViewedBranchId.Empty();

				CurrentRepositoryRoot = FString();
				CurrentBranchId = FString();
				CurrentRevisionId = FString();

				// The repositories may have changed by the time it is back
				Cache.Reset();
				RevisionDetailsController->Reset();
				ResetRevisions();
			}

			// Do nothing if source control is not available yet
			return;
		}
		else
		{
			if (!bIsAvailableLore)
			{
				bIsAvailableLore = true;
				OnSourceControlAvailable.Broadcast();
			}
		}

		const FString SourceControlProjectDir = LoreSourceControlUtils::GetSourceControlProjectDir();
		const FString SourceControlRepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(SourceControlProjectDir);

		const bool bMainRepositoryChanged = (RepositoryRoot != SourceControlRepositoryRoot);
		if (bMainRepositoryChanged)
		{
			RepositoryRoot = SourceControlRepositoryRoot;
			DoRefresh(RepositoryRoot); // Updates CurrentRepositoryRoot.
		}

		RegisterProjectHandlers();
		RegisterBranchHandlers();
		RegisterCultureHandler();
	}

	virtual bool IsAvailableLore() const override
	{
		return bIsAvailableLore;
	}

	virtual bool IsRepositoryRewound(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetLocalRewound(InRepositoryRoot);
	}

	virtual bool IsRepositoryModified(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetLocalFileChanges(InRepositoryRoot) > 0;
	}

	virtual void TickSourceControl() const override
	{
		ISourceControlModule::Get().Tick();
	}

	virtual void Refresh() override
	{
		DoRefresh(CurrentRepositoryRoot);
	}

	void DoRefresh(const FString& InCurrentRepositoryRoot)
	{
		// Captured before the block below overwrites CurrentRepositoryRoot.
		const bool bModuleChanged = CurrentRepositoryRoot != InCurrentRepositoryRoot;

		// Set new project directory.
		if (bModuleChanged)
		{
			SaveSettingsToDisk(CurrentRepositoryRoot);

			Branches.Empty();
			PersonalBranchOwners.Empty();
			ArchivedBranches.Empty();
			ViewedBranchId.Empty();

			CurrentRepositoryRoot = InCurrentRepositoryRoot;
			CurrentBranchId = GetBranchId(CurrentRepositoryRoot);
			CurrentRevisionId = GetRevisionId(CurrentRepositoryRoot);

			ResetRevisions();

			// Adopted as the new repository's baseline so the check below does not report it as a change.
			bIsRewound = LoreSourceControlCached::GetLocalRewound(CurrentRepositoryRoot);

			LoadSettingsFromDisk(CurrentRepositoryRoot);
		}

		// Deliberately looser than HasBranchCommitted: the branch list renders heads, so it should
		// redraw whenever any of them differ, including on first observation.
		auto DoHeadsDiffer = [](const TMap<FString, FString>& InOldHeads, const TMap<FString, FString>& InNewHeads) -> bool
		{
			if (InOldHeads.Num() != InNewHeads.Num())
			{
				return true;
			}
			for (const TPair<FString, FString>& Entry : InNewHeads)
			{
				const FString* OldHead = InOldHeads.Find(Entry.Key);
				if (OldHead == nullptr || *OldHead != Entry.Value)
				{
					return true;
				}
			}
			return false;
		};

		// Grab old state. Must happen before RebuildBranchList, which overwrites Branches in place.
		const FBranchListSnapshot SnapshotOld = CaptureBranchListSnapshot(CurrentBranchId, CurrentRevisionId);

		// Rebuild state.
		RebuildBranchList();

		// Grab new state.
		const FBranchListSnapshot SnapshotNew = CaptureBranchListSnapshot(CurrentBranchId, CurrentRevisionId);

		// Compare old to new state.
		// Broadcast 'branch create' and 'branch delete' events.
		const TSet<FString> BranchesCreated = SnapshotNew.LiveBranchIds.Difference(SnapshotOld.LiveBranchIds);
		const TSet<FString> BranchesDeleted = SnapshotOld.LiveBranchIds.Difference(SnapshotNew.LiveBranchIds);
		if (SnapshotOld.LiveBranchIds.Num() > 0) // Don't broadcast 'Create' on connect / open.
		{
			for (const FString& BranchId : BranchesCreated)
			{
				OnSourceControlBranchCreated.Broadcast(CurrentRepositoryRoot, BranchId);
			}
		}
		if (SnapshotNew.LiveBranchIds.Num() > 0) // Don't broadcast 'Delete' on disconnect / close.
		{
			for (const FString& BranchId : BranchesDeleted)
			{
				OnSourceControlBranchDeleted.Broadcast(CurrentRepositoryRoot, BranchId);
			}
		}

		// Broadcast 'module changed' event.
		if (bModuleChanged)
		{
			OnSourceControlModuleChanged.Broadcast();
		}
		
		// Broadcast 'branch list changed' event.
		const bool bBranchesOrRevisionsChanged = BranchesCreated.Num() > 0 || BranchesDeleted.Num() > 0
			|| DoHeadsDiffer(SnapshotOld.LocalHeads, SnapshotNew.LocalHeads)
			|| DoHeadsDiffer(SnapshotOld.RemoteHeads, SnapshotNew.RemoteHeads);
		if (bBranchesOrRevisionsChanged)
		{
			OnSourceControlBranchListChanged.Broadcast(CurrentRepositoryRoot);
		}

		// Broadcast 'branch switched' event.
		// This is when editor switches branch rather than through user interaction.
		// This event includes the revision so there is no need to send a follow up 'branch synced' event
		if (SnapshotOld.CurrentBranchId != SnapshotNew.CurrentBranchId)
		{
			const FString PreviousViewedBranchId = GetViewedBranchId();
			SetViewedBranch(FString());
			OnSourceControlBranchSwitched.Broadcast(CurrentRepositoryRoot, SnapshotNew.CurrentBranchId, SnapshotNew.CurrentRevisionId);

			// The view falls back to the synced branch, so the graph lets go of the one it was viewing, as on a tree click
			if (PreviousViewedBranchId != GetViewedBranchId())
			{
				OnSourceControlBranchViewed.Broadcast(CurrentRepositoryRoot, GetViewedBranchId());
			}
		}
		// Broadcast 'branch synced' event.
		else if (SnapshotOld.CurrentRevisionId != SnapshotNew.CurrentRevisionId)
		{
			OnSourceControlBranchSynced.Broadcast(CurrentRepositoryRoot, SnapshotNew.CurrentRevisionId);
		}

		// Broadcast 'revision committed' event.
		BroadcastCommittedBranches(SnapshotOld, SnapshotNew);

		// Broadcast 'branch pushed' event for the repository's first push.
		BroadcastFirstPushedBranches(SnapshotOld, SnapshotNew);

		// The viewed branch stays listed while archived, so its history is kept with it
		TSet<FString> BranchesForgotten;
		for (const FString& BranchId : BranchesDeleted)
		{
			if (BranchId != ViewedBranchId)
			{
				Cache.RemoveContext(CurrentRepositoryRoot, BranchId);
				BranchesForgotten.Add(BranchId);
			}
		}
		HistoryController->OnBranchListRefreshed(BranchesForgotten);

		// Check if rewound state changed.
		const bool bNewIsRewound = LoreSourceControlCached::GetLocalRewound(CurrentRepositoryRoot);
		if (bNewIsRewound != bIsRewound)
		{
			bIsRewound = bNewIsRewound;
			OnSourceControlRewoundStateChanged.Broadcast(CurrentRepositoryRoot, bIsRewound);
		}

		// An invalid branch (unknown local branch) retires any stale toast and suppresses new ones.
		ArchivedBranchToast.Evaluate(GetBranchData(GetLocalBranchId(CurrentRepositoryRoot)));
	}

	virtual FString GetUserId() const override
	{
		return LoreSourceControlCached::GetUserId();
	}

	virtual TArray<FString> GetRepositoryRoots() const override
	{
		return LoreSourceControlUtils::GetSourceControlRepositories();
	}

	virtual TArray<TSharedPtr<FLoreBranchExplorerBranchData>> GetBranches() const override 
	{
		TArray<TSharedPtr<FLoreBranchExplorerBranchData>> OutArray;
		Branches.GenerateValueArray(OutArray);
		return OutArray;
	}

	virtual TArray<FString> GetVisibleArchivedBranchIds() const override
	{
		TArray<FString> OutArray;
		ArchivedBranches.GenerateKeyArray(OutArray);
		return OutArray;
	}

	virtual FString GetViewedBranchId() const override
	{
		return !ViewedBranchId.IsEmpty() ? ViewedBranchId : GetLocalBranchId(CurrentRepositoryRoot);
	}

	/** An archived branch is only listed while viewed, so the list changes when one is viewed or let go */
	void SetViewedBranch(const FString& InBranchId)
	{
		const TSharedPtr<FLoreBranchExplorerBranchData> PreviousBranch = GetBranchData(ViewedBranchId);
		ViewedBranchId = InBranchId;

		bool bListChanged = false;
		if (PreviousBranch.IsValid() && PreviousBranch->bDeletedRemote && PreviousBranch->Id != InBranchId)
		{
			ForgetUnlistedBranchHistory(PreviousBranch->Id);
			bListChanged = true;
		}

		const TSharedPtr<FLoreBranchExplorerBranchData> NewBranch = GetBranchData(InBranchId);
		if (NewBranch.IsValid() && NewBranch->bDeletedRemote && NewBranch != PreviousBranch && !ArchivedBranches.Contains(InBranchId))
		{
			bListChanged = true;
		}

		if (bListChanged)
		{
			OnSourceControlBranchListChanged.Broadcast(CurrentRepositoryRoot);
		}
	}

	/** The history of an archived branch that is no longer listed is kept while it is selected or Revision Details show one of its revisions */
	void ForgetUnlistedBranchHistory(const FString& InBranchId)
	{
		if (InBranchId.IsEmpty() || InBranchId == GetViewedBranchId() || InBranchId == SelectedRevisionBranchId)
		{
			return;
		}

		// Dropped from the list by a refresh since it was let go
		const TSharedPtr<FLoreBranchExplorerBranchData> Branch = GetBranchData(InBranchId);
		if (!Branch.IsValid() || (Branch->bDeletedRemote && !ArchivedBranches.Contains(InBranchId)))
		{
			Cache.RemoveContext(CurrentRepositoryRoot, InBranchId);
		}
	}

	/** Only its info tells an archived branch from a gone one; on success the operation refreshes the list with it */
	void RequestViewedBranchInfo()
	{
		if (ViewedBranchInfoRequestId == ViewedBranchId)
		{
			return;
		}
		ViewedBranchInfoRequestId = ViewedBranchId;

		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(ViewedBranchId);

		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ CurrentRepositoryRoot }, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateSPLambda(this,
				[this, InRepositoryRoot = CurrentRepositoryRoot, BranchId = ViewedBranchId](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
				{
					if (ViewedBranchInfoRequestId == BranchId)
					{
						ViewedBranchInfoRequestId.Empty();
					}
					if (InResult == ECommandResult::Succeeded || InRepositoryRoot != CurrentRepositoryRoot || BranchId != ViewedBranchId)
					{
						return;
					}

					SetViewedBranch(FString());
					Refresh();
				}
			)
		);
	}

	virtual TSharedPtr<FLoreBranchExplorerBranchData> GetBranchData(const FString& BranchId) const override
	{
		const TSharedPtr<FLoreBranchExplorerBranchData>* Found = Branches.Find(BranchId);
		if (Found && Found->IsValid())
		{
			return *Found;
		}
		return TSharedPtr<FLoreBranchExplorerBranchData>();
	}

	virtual ELoreSwitchBranchByNameResult SwitchBranchByName(const FString& InBranch) override
	{
		// The explorer's list can lag behind the cache, so what the request adds is told apart from this copy of the cache, taken under its lock
		const TArray<FLoreSourceControlBranchRef> CachedBranches = LoreSourceControlCached::GetBranches(CurrentRepositoryRoot);

		const TSharedPtr<FLoreBranchExplorerBranchData> Branch = FindOrFetchBranchData(InBranch);
		if (!Branch.IsValid())
		{
			return ELoreSwitchBranchByNameResult::NotFound;
		}

		if (SwitchBranch(Branch.ToSharedRef()))
		{
			return ELoreSwitchBranchByNameResult::Switched;
		}

		// Only a remote-only branch that this request added is taken back out; local branches and cached ancestors stay
		const bool bRemoteBranchesEnabled = LoreSourceControlCVars::CVarLoreRevisionControlRemoteBranchesEnable.GetValueOnGameThread();
		const bool bAddedByRequest = !CachedBranches.ContainsByPredicate(
			[&Branch](const FLoreSourceControlBranchRef& InCachedBranch) { return InCachedBranch->Id == Branch->Id; });
		const bool bRemoteOnly = Branch->HeadLocal.IsEmpty();
		if (!bRemoteBranchesEnabled && bAddedByRequest && bRemoteOnly)
		{
			UE_LOGF(LogLoreBranchExplorer, Verbose, "Switch to branch '%ls' did not happen, removing it from the branch list.", *InBranch);

			LoreSourceControlCached::RemoveBranch(CurrentRepositoryRoot, Branch->Id);
			// Rebuilds the list from the cache and tells the graph the branch is gone
			Refresh();
		}
		return ELoreSwitchBranchByNameResult::Failed;
	}

	virtual FString GetLocalRepositoryRoot() const override
	{
		return RepositoryRoot;
	}

	virtual FString GetRepositoryRoot() const override
	{
		return CurrentRepositoryRoot;
	}

	virtual FString GetLocalBranchId(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetLocalBranchId(InRepositoryRoot);
	}

	virtual FString GetBranchId(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetBranchId(InRepositoryRoot);
	}

	virtual FString GetRevisionId(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetCurrentRevisionId(InRepositoryRoot);
	}

	virtual FString GetCurrentLocalRevisionId(const FString& InRepositoryRoot) const override
	{
		return LoreSourceControlCached::GetLocalRevisionId(InRepositoryRoot);
	}

	virtual uint64 GetRevisionNumber(const FString& InRevisionId) const override
	{
		return LoreSourceControlCached::GetRevisionNumber(InRevisionId);
	}

	virtual FText FormatRevisionRef(const FText& InBranchName, uint64 InNumber, bool bInIsArchived) const override
	{
		const FText Number = FText::AsNumber(InNumber, &FNumberFormattingOptions::DefaultNoGrouping());
		return bInIsArchived
			? FText::Format(LOCTEXT("ArchivedRevisionRef", "[Archived] {0}@{1}"), InBranchName, Number)
			: FText::Format(LOCTEXT("RevisionRef", "{0}@{1}"), InBranchName, Number);
	}

	virtual bool IsRewound() const override
	{
		return bIsRewound;
	}

	virtual int32 GetNumConflictsRemaining() const override
	{
		return FLoreSourceControlModule::Get().GetProvider().GetNumConflictsRemaining();
	}

	virtual bool CanSyncToRevision(const FString& InRevisionId, FText* OutErrorMessage /* = nullptr */) const override
	{
		auto NotValid = [&OutErrorMessage](const FText& InErrorMessage) -> bool
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = InErrorMessage;
			}
			return false;
		};

		// Syncing clears the data the conflict resolution relies on
		if (GetNumConflictsRemaining() > 0)
		{
			return NotValid(LOCTEXT("CanSyncToRevisionConflict", "Can't sync while there is a pending conflict."));
		}

		if (!LoreSourceControlHandlers::CanSyncLatest())
		{
			return NotValid(LOCTEXT("CanSyncToRevisionNotAllowed", "Can't sync while the current editor mode has work in progress."));
		}

		// With a personal branch the sync becomes a merge of already merged history, which changes nothing.
		// Without personal branches, saved changes stay as uncommitted files instead.
		if (LoreSourceControlPersonalBranch::IsActive(CurrentRepositoryRoot)
			|| FUnsavedAssetsTrackerModule::Get().GetUnsavedAssetNum() > 0
			|| LoreSourceControlStatus::HasChangesToCheckIn(CurrentRepositoryRoot))
		{
			return NotValid(LOCTEXT("CanSyncToRevisionPendingChanges", "Can't sync while there are pending changes. Commit or revert them first."));
		}

		return true;
	}

	virtual bool SyncToRevision(const FString& InRevisionId) override
	{
		FText ErrorMessage;
		if (!CanSyncToRevision(InRevisionId, &ErrorMessage))
		{
			LoreSourceControlHandlers::DisplaySourceControlOperationNotification(ErrorMessage, SNotificationItem::CS_None);
			return false;
		}

		return LoreSourceControlHandlers::SyncToRevision(InRevisionId);
	}

	virtual void RestoreAsLatest(const FString& InRevisionId) override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			UE_LOGF(LogLoreBranchExplorer, Warning, "Could not restore revision '%ls' as latest: no repository is selected.", *InRevisionId);
			return;
		}

		if (GetNumConflictsRemaining() > 0)
		{
			LoreSourceControlHandlers::DisplaySourceControlOperationNotification(
				LOCTEXT("RestoreAsLatestConflict", "Can't restore as latest while there is a pending conflict."), SNotificationItem::CS_None);
			return;
		}

		// Promotion always targets the revision the local branch is synced to, so a stale view must not
		// restore anything else. Matching it also proves the revision sits on the local branch. The synced
		// revision itself is not comparable: on a personal branch it lives on the personal timeline.
		if (InRevisionId != LoreSourceControlCached::GetLocalRevisionId(CurrentRepositoryRoot))
		{
			UE_LOGF(LogLoreBranchExplorer, Warning,
				"Could not restore revision '%ls' as latest: it is not the local revision '%ls' is synced to.",
				*InRevisionId, *CurrentRepositoryRoot);
			return;
		}

		if (!LoreSourceControlCached::GetLocalRewound(CurrentRepositoryRoot))
		{
			UE_LOGF(LogLoreBranchExplorer, Warning,
				"Could not restore revision '%ls' as latest: '%ls' is not rewound.",
				*InRevisionId, *CurrentRepositoryRoot);
			return;
		}

		if (!LoreSourceControlHandlers::CanRestoreAsLatest())
		{
			UE_LOGF(LogLoreBranchExplorer, Warning, "Could not restore revision '%ls' as latest: restore is not allowed right now.", *InRevisionId);
			return;
		}

		LoreSourceControlHandlers::RestoreAsLatest(CurrentRepositoryRoot);
	}

	virtual FLoreSourceControlAvailable& OnProviderAvailable() override
	{
		return OnSourceControlAvailable;
	}

	virtual FLoreSourceControlUnavailable& OnProviderUnavailable() override
	{
		return OnSourceControlUnavailable;
	}

	virtual FLoreSourceControlModuleChanged& OnModuleChanged() override
	{
		return OnSourceControlModuleChanged;
	}

	virtual FLoreSourceControlBranchListChanged& OnBranchListChanged() override
	{
		return OnSourceControlBranchListChanged;
	}

	virtual FLoreSourceControlBranchViewed& OnBranchViewed() override
	{
		return OnSourceControlBranchViewed;
	}

	virtual FLoreSourceControlBranchSwitched& OnBranchSwitched() override
	{
		return OnSourceControlBranchSwitched;
	}

	virtual FLoreSourceControlBranchSynced& OnBranchSynced() override
	{
		return OnSourceControlBranchSynced;
	}

	virtual FLoreSourceControlBranchCreated& OnBranchCreated() override
	{
		return OnSourceControlBranchCreated;
	}

	virtual FLoreSourceControlBranchDeleted& OnBranchDeleted() override
	{
		return OnSourceControlBranchDeleted;
	}

	virtual FLoreSourceControlBranchCommitted& OnBranchCommitted() override
	{
		return OnSourceControlBranchCommitted;
	}

	virtual FLoreSourceControlBranchPushed& OnBranchPushed() override
	{
		return OnSourceControlBranchPushed;
	}

	virtual FLoreSourceControlCultureChanged& OnCultureChanged() override
	{
		return OnSourceControlCultureChanged;
	}

	virtual FLoreSourceControlRewoundStateChanged& OnRewoundStateChanged() override
	{
		return OnSourceControlRewoundStateChanged;
	}

	virtual void ViewBranch(TSharedRef<FLoreBranchExplorerBranchData> InBranch) override
	{
		SetViewedBranch(InBranch->Id);
		OnSourceControlBranchViewed.Broadcast(CurrentRepositoryRoot, InBranch->Id);
	}

	virtual bool SwitchRepository(const FString& InRepositoryRoot) override
	{
		if (CurrentRepositoryRoot != InRepositoryRoot)
		{
			DoRefresh(InRepositoryRoot);
		}
		return true;
	}

	virtual bool CanSwitchRepository(const FString& InRepositoryRoot) const override
	{
		return true;
	}

	virtual bool SwitchBranch(TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch) override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		// Switch by branch id rather than name: archived branches don't resolve by name, but an id
		// always resolves (branches are never truly deleted, they just stop appearing in lists).
		if (!LoreSourceControlHandlers::BackupAndSwitchBranch(CurrentRepositoryRoot, InTargetBranch->Id))
		{
			return false;
		}

		// Broadcast branch switch event
		CurrentBranchId = GetBranchId(CurrentRepositoryRoot);
		CurrentRevisionId = GetRevisionId(CurrentRepositoryRoot);
		OnSourceControlBranchSwitched.Broadcast(CurrentRepositoryRoot, CurrentBranchId, CurrentRevisionId);
		return true;
	}

	virtual bool CanSwitchBranch(const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		return LoreSourceControlHandlers::CanSwitchBranch(CurrentRepositoryRoot, InTargetBranch->Id, InTargetBranch->IsPersonal(), OutErrorMessage);
	}

	virtual void Invoke(const FString& InCorrelationId, const FString& InMethod, const FString& InArgs, const FOnEvent& InCallback) override
	{
		if (InMethod.StartsWith(TEXT("lore_")))
		{
			auto Operation = ISourceControlOperation::Create<FLoreInvoke>();
			Operation->SetCorrelationId(InCorrelationId);
			Operation->SetMethod(InMethod);
			Operation->SetArgs(InArgs);
			Operation->SetHandler(InCallback);

			ISourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ CurrentRepositoryRoot }, EConcurrency::Asynchronous);
		}
		else if (InMethod == TEXT("editorRevisionSync"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);

			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning, "Could not handle CEF invoke 'editorRevisionSync': could not parse arguments.");
				return;
			}

			const FString RevisionId = JsonObject->HasField(TEXT("revisionId")) ? JsonObject->GetStringField(TEXT("revisionId")) : FString();
			if (RevisionId.IsEmpty())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning, "Could not handle CEF invoke 'editorRevisionSync': invalid arguments.");
				return;
			}

			SyncToRevision(RevisionId);
		}
		else if (InMethod == TEXT("editorRestoreAsLatest"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);

			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorRestoreAsLatest': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			FString RevisionId;
			if (!JsonObject->TryGetStringField(TEXT("revisionId"), RevisionId) || RevisionId.IsEmpty())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorRestoreAsLatest': missing required argument 'revisionId'. Args: %ls",
					*InArgs);
				return;
			}

			RestoreAsLatest(RevisionId);
		}
		else if (InMethod == TEXT("editorSetArchivedBranchVisibility"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorSetArchivedBranchVisibility': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			if (!JsonObject->HasField(TEXT("id")) || !JsonObject->HasField(TEXT("isVisible")))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorSetArchivedBranchVisibility': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			const FString BranchId = JsonObject->GetStringField(TEXT("id"));
			const bool bIsVisible  = JsonObject->GetBoolField(TEXT("isVisible"));

			if (!bIsVisible)
			{
				// Only hide branches that are actually archived (remotely deleted).
				const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = GetBranchData(BranchId);
				if (!BranchData.IsValid() || !BranchData->bDeletedRemote)
				{
					return;
				}

				ArchivedBranches.Remove(BranchId);
				OnSourceControlBranchListChanged.Broadcast(CurrentRepositoryRoot);
			}
			else if (!ArchivedBranches.Contains(BranchId))
			{
				TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
				Operation->SetBranch(BranchId);

				FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ CurrentRepositoryRoot }, EConcurrency::Asynchronous,
					FSourceControlOperationComplete::CreateSPLambda(this,
						[this, InRepositoryRoot = CurrentRepositoryRoot](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
						{
							if (InResult != ECommandResult::Succeeded || InRepositoryRoot != CurrentRepositoryRoot)
							{
								return;
							}

							const TMap<FString, FString>& BranchInfo = StaticCastSharedRef<FBranchInfo>(InOperation)->GetBranchInfo();
							if (BranchInfo.IsEmpty())
							{
								return;
							}

							// Proceed only if the branch info is valid and the branch is actually archived.
							const bool bDeletedRemote = BranchInfo.FindRef(ELoreBranchInfoKeys::DeletedRemote).ToBool();
							if (!bDeletedRemote)
							{
								return;
							}

							TSharedPtr<FLoreBranchExplorerBranchData> Shared = MakeShared<FLoreBranchExplorerBranchData>(
								BranchDataFromInfo(InRepositoryRoot, BranchInfo)
							);

							ArchivedBranches.Add(Shared->Id, Shared);
							Branches.Add(Shared->Id, Shared);
							OnSourceControlBranchListChanged.Broadcast(InRepositoryRoot);
						}
					)
				);
			}
		}
		else if (InMethod == TEXT("editorArchiveBranch"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorArchiveBranch': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			if (!JsonObject->HasField(TEXT("id")))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorArchiveBranch': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			const FString BranchId = JsonObject->GetStringField(TEXT("id"));
			const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = GetBranchData(BranchId);
			if (!BranchData.IsValid())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorArchiveBranch': branch '%ls' not found.",
					*BranchId);
				return;
			}

			ArchiveBranch(BranchData.ToSharedRef());
		}
		else if (InMethod == TEXT("editorUnarchiveBranch"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorUnarchiveBranch': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			if (!JsonObject->HasField(TEXT("id")))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorUnarchiveBranch': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			const FString BranchId = JsonObject->GetStringField(TEXT("id"));
			const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = GetBranchData(BranchId);
			if (!BranchData.IsValid())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorUnarchiveBranch': branch '%ls' not found.",
					*BranchId);
				return;
			}

			UnarchiveBranch(BranchData.ToSharedRef());
		}
		else if (InMethod == TEXT("editorSwitchBranch"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorSwitchBranch': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			const FString BranchId = JsonObject->HasField(TEXT("id")) ? JsonObject->GetStringField(TEXT("id")) : FString();
			if (BranchId.IsEmpty())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorSwitchBranch': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			// The graph is free to send any id, so resolve it here rather than in the shared Can* checks.
			const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = FindOrFetchBranchData(BranchId);
			if (!BranchData.IsValid())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorSwitchBranch': branch '%ls' not found.",
					*BranchId);
				LoreSourceControlHandlers::DisplaySourceControlOperationNotification(
					LOCTEXT("BranchNotFound", "Could not find the target branch."),
					SNotificationItem::CS_Fail);
				return;
			}

			SwitchBranch(BranchData.ToSharedRef());
		}
		else if (InMethod == TEXT("editorMergeBranch"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorMergeBranch': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			const FString BranchId = JsonObject->HasField(TEXT("id")) ? JsonObject->GetStringField(TEXT("id")) : FString();
			if (BranchId.IsEmpty())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorMergeBranch': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			// The graph is free to send any id, so resolve it here rather than in the shared Can* checks.
			const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = FindOrFetchBranchData(BranchId);
			if (!BranchData.IsValid())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorMergeBranch': branch '%ls' not found.",
					*BranchId);
				LoreSourceControlHandlers::DisplaySourceControlOperationNotification(
					LOCTEXT("BranchNotFound", "Could not find the target branch."),
					SNotificationItem::CS_Fail);
				return;
			}

			FText ErrorMessage;
			if (!CanMergeFromBranch(BranchData, &ErrorMessage))
			{
				LoreSourceControlHandlers::DisplaySourceControlOperationNotification(ErrorMessage, SNotificationItem::CS_None);
				return;
			}

			MergeBranch(BranchData.ToSharedRef(), /*bArchiveSourceAfterMerge=*/false);
		}
		else if (InMethod == TEXT("editorRevisionSelected"))
		{
			const TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(InArgs);
			TSharedPtr<FJsonObject> JsonObject;
			if (!FJsonSerializer::Deserialize(JsonReader, JsonObject))
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorRevisionSelected': could not parse arguments. Args: %ls",
					*InArgs);
				return;
			}

			// Both null when the graph cleared its selection; ours is kept for when Revision Details open again
			if (JsonObject->HasTypedField<EJson::Null>(TEXT("branchId")) && JsonObject->HasTypedField<EJson::Null>(TEXT("revisionId")))
			{
				OnSelectedInGraphDelegate.Broadcast(FString(), FString());
				return;
			}

			// Unlike a get, a try leaves a null field empty without logging an error
			FString BranchId;
			JsonObject->TryGetStringField(TEXT("branchId"), BranchId);
			// Empty when the branch itself is selected
			FString RevisionId;
			JsonObject->TryGetStringField(TEXT("revisionId"), RevisionId);
			if (BranchId.IsEmpty())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorRevisionSelected': missing required arguments. Args: %ls",
					*InArgs);
				return;
			}

			// The graph is free to send any id, so resolve it here rather than in the shared Can* checks.
			const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = FindOrFetchBranchData(BranchId);
			if (!BranchData.IsValid())
			{
				UE_LOGF(LogLoreBranchExplorer, Warning,
					"Could not handle CEF invoke 'editorRevisionSelected': branch '%ls' not found.",
					*BranchId);
				LoreSourceControlHandlers::DisplaySourceControlOperationNotification(
					LOCTEXT("BranchNotFound", "Could not find the target branch."),
					SNotificationItem::CS_Fail);
				return;
			}

			SelectInGraph(BranchId, RevisionId);
		}
		else
		{
			UE_LOGF(LogLoreBranchExplorer, Warning, "Could not handle CEF invoke: '%ls'.", *InMethod);
		}
	}

	virtual void DockTabInLayout() override
	{
		FLoreSourceControlModule::Get().RequestBranchExplorerDockedPanelFocus();
		if (UStatusBarSubsystem* StatusBar = GEditor->GetEditorSubsystem<UStatusBarSubsystem>())
		{
			StatusBar->ForceDismissDrawer();
		}
	}

	virtual bool CanCreateBranch(const FString& InRepositoryRoot, FText* OutErrorMessage /* = nullptr */) const override
	{
		return LoreSourceControlHandlers::CanCreateBranch(InRepositoryRoot, OutErrorMessage);
	}

	virtual void CanCreateBranchWithNameAsync(const FString& InRepositoryRoot, const FString& InBranchName, const FOnCanCreateBranch& InCallback) const override
	{
		FText ErrorMessage;
		if (!LoreSourceControlHandlers::CanCreateBranch(InRepositoryRoot, &ErrorMessage))
		{
			InCallback.ExecuteIfBound(false, ErrorMessage);
			return;
		}

		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(InBranchName);
		Operation->SetEnableErrorLogging(false);

		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateSPLambda(this,
				[InCallback](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
				{
					if (InResult == ECommandResult::Succeeded)
					{
						const TMap<FString, FString>& BranchInfo = StaticCastSharedRef<FBranchInfo>(InOperation)->GetBranchInfo();

						const bool bDeletedRemote = !BranchInfo.IsEmpty() && BranchInfo.FindRef(ELoreBranchInfoKeys::DeletedRemote).ToBool();
						const bool bDeletedLocal = !BranchInfo.IsEmpty() && BranchInfo.FindRef(ELoreBranchInfoKeys::DeletedLocal).ToBool();
						if (!bDeletedRemote || !bDeletedLocal)
						{
							const FText ErrorMessage = NSLOCTEXT("LoreSourceControlHandlers", "CanCreateBranchAlreadyExists", "Can't create a branch that already exists.");
							InCallback.ExecuteIfBound(false, ErrorMessage);
							return;
						}
					}

					// If failed, this assumes the branch doesn't yet exist.
					InCallback.ExecuteIfBound(true, FText::GetEmpty());
				}
			)
		);
	}

	virtual bool CreateBranch(const FString& InRepositoryRoot, const FString& InBranchName, const FString& InParentBranchId) override
	{
		if (InRepositoryRoot.IsEmpty())
		{
			return false;
		}

		if (!LoreSourceControlHandlers::BackupLocalChanges(/*bInInteractive*/true))
		{
			return false;
		}

		FScopedSlowTask SlowTaskScoped(1.f, LOCTEXT("CreateBranch", "Creating branch..."));
		SlowTaskScoped.MakeDialog();
		SlowTaskScoped.EnterProgressFrame(1.f);

		const bool bResult = LoreSourceControlHandlers::CreateBranch(InRepositoryRoot, InBranchName, InParentBranchId);

		if (bResult && CurrentRepositoryRoot == InRepositoryRoot)
		{
			Refresh();
		}

		if (bResult && CurrentRepositoryRoot == InRepositoryRoot)
		{
			CurrentBranchId = GetBranchId(CurrentRepositoryRoot);
			CurrentRevisionId = GetRevisionId(CurrentRepositoryRoot);
			OnSourceControlBranchSwitched.Broadcast(CurrentRepositoryRoot, CurrentBranchId, CurrentRevisionId);
		}

		return bResult;
	}

	virtual bool CanCompareToBranch(const TSharedRef<FLoreBranchExplorerBranchData> InBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		if (InBranch->Id == GetBranchId(CurrentRepositoryRoot))
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = LOCTEXT("CanCompareToBranchCurrent", "Can't compare to the branch you are on.");
			}
			return false;
		}

		if (InBranch->HeadLocal.IsEmpty() && InBranch->HeadRemote.IsEmpty())
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = LOCTEXT("CanCompareToBranchEmpty", "Can't compare to this branch because it has no revisions.");
			}
			return false;
		}

		return true;
	}

	virtual void CompareToBranch(const TSharedRef<FLoreBranchExplorerBranchData> InBranch) override
	{
		const FString RevisionId = GetCurrentLocalRevisionId(CurrentRepositoryRoot);
		if (!CanCompareToBranch(InBranch, nullptr) || RevisionId.IsEmpty())
		{
			return;
		}

		// The remote head, as whether the local head is ahead of it or behind it isn't known for another branch, or the local head of a branch that isn't pushed
		const FString& OtherRevisionId = !InBranch->HeadRemote.IsEmpty() ? InBranch->HeadRemote : InBranch->HeadLocal;

		// A revision is shown as 'branch@number'
		const auto MakeRevisionText = [this](const FString& InBranchId, const FString& InRevisionId)
		{
			// Without a known revision number, the start of the revision id is shown instead
			const uint64 RevisionNumber = LoreSourceControlCached::GetRevisionNumber(InRevisionId);
			return FText::Format(LOCTEXT("CompareToBranchRevision", "{0}@{1}"),
				GetBranchDisplayName(CurrentRepositoryRoot, InBranchId),
				RevisionNumber != 0
					? FText::AsNumber(RevisionNumber, &FNumberFormattingOptions::DefaultNoGrouping())
					: FText::FromString(InRevisionId.Left(6) + TEXT("...")));
		};

		// The other branch is shown first, as the left side of a diff, and the window fills in as the revision data arrives
		TSharedRef<SWindow> Window = SNew(SWindow)
			.Title(FText::Format(LOCTEXT("CompareToBranchWindowTitle", "Changes between {0} and {1}"),
				MakeRevisionText(InBranch->Id, OtherRevisionId),
				MakeRevisionText(GetLocalBranchId(CurrentRepositoryRoot), RevisionId)))
			.ClientSize(FVector2f(550.f, 600.f))
			.SupportsMinimize(false)
			[
				ILoreSourceControlSlateModule::Get().MakeCompareWidget(
					LoreSourceControlCompare::Make(CurrentRepositoryRoot, RevisionId, OtherRevisionId)
				).ToSharedRef()
			];

		if (TSharedPtr<SWindow> RootWindow = FGlobalTabmanager::Get()->GetRootWindow())
		{
			FSlateApplication::Get().AddWindowAsNativeChild(Window, RootWindow.ToSharedRef());
		}
		else
		{
			FSlateApplication::Get().AddWindow(Window);
		}
	}

	virtual bool CanMergeBranch(const TSharedPtr<FLoreBranchExplorerBranchData> InMergingBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		// Identify the merge source by id so archived branches (which doesn't resolve by name) work.
		const FString* TargetBranch = InMergingBranch.IsValid() ? &InMergingBranch->Id : nullptr;
		if (TargetBranch == nullptr)
		{
			// Check to see if there is any non-personal, non-archived, non-current branch we can merge from.
			const FString LocalBranchId = GetLocalBranchId(CurrentRepositoryRoot);
			if (TSharedPtr<FLoreBranchExplorerBranchData> LocalBranch = GetBranchData(LocalBranchId))
			{
				auto IsValidMergeSource = [LocalBranchId = LocalBranch->Id]
					(const TPair<FString, TSharedPtr<FLoreBranchExplorerBranchData>>& Pair)
					{
						const bool bIsValid = Pair.Value.IsValid();
						if (!bIsValid)
						{
								return false;
						}

						const bool bIsPersonalBranch = Pair.Value->IsPersonal();
						const bool bIsArchivedBranch = Pair.Value->bDeletedRemote;
						const bool bIsCurrentBranch = (Pair.Value->Id == LocalBranchId);
						if (bIsPersonalBranch || bIsArchivedBranch || bIsCurrentBranch)
						{
								return false;
						}

						return true;
					};

				const bool bHasAnySource = Algo::FindByPredicate(Branches, IsValidMergeSource) != nullptr;
				if (!bHasAnySource)
				{
					if (OutErrorMessage != nullptr)
					{
						*OutErrorMessage = NSLOCTEXT("LoreSourceControlHandlers", "CanMergeBranchNoSource", "Can't find any branch to merge from.");
					}
					return false;
				}
			}
		}

		return LoreSourceControlHandlers::CanMergeBranch(CurrentRepositoryRoot, TargetBranch, OutErrorMessage);
	}

	virtual bool CanMergeFromBranch(const TSharedPtr<FLoreBranchExplorerBranchData> InMergingBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		if (InMergingBranch->IsPersonal())
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = NSLOCTEXT("LoreSourceControlHandlers", "CanMergeBranchPersonal", "Can't merge from this branch because it's a personal backup branch.");
			}
			return false;
		}

		const FString LocalBranchId = GetLocalBranchId(CurrentRepositoryRoot);
		if (TSharedPtr<FLoreBranchExplorerBranchData> LocalBranch = GetBranchData(LocalBranchId))
		{
			const bool bIsDifferentBranch = (LocalBranch->Id != InMergingBranch->Id);
			if (!bIsDifferentBranch)
			{
				if (OutErrorMessage != nullptr)
				{
					*OutErrorMessage = NSLOCTEXT("LoreSourceControlHandlers", "CanMergeBranchSameBranch", "Can't merge to same branch.");
				}
				return false;
			}
		}

		return LoreSourceControlHandlers::CanMergeBranch(CurrentRepositoryRoot, &InMergingBranch->Id, OutErrorMessage);
	}

	virtual bool MergeBranch(const TSharedRef<FLoreBranchExplorerBranchData> InMergingBranch, bool bArchiveSourceAfterMerge /* = false */) override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		FText ErrorMessage;
		if (!CanMergeBranch(InMergingBranch, &ErrorMessage))
		{
			LoreSourceControlHandlers::DisplaySourceControlOperationNotification(ErrorMessage, SNotificationItem::CS_None);
			return false;
		}

		// Back up local changes
		if (!LoreSourceControlHandlers::BackupLocalChanges(/*bInInteractive*/true))
		{
			return false;
		}

		// Perform merge. Merge by id so archived branches (which doesn't resolve by name) work; this
		// covers both the context-menu "Merge from" (which can target archived branches) and the dialog.
		const bool bMerged = LoreSourceControlHandlers::MergeBranch(CurrentRepositoryRoot, InMergingBranch->Id);

		// Archive the source branch only when the merge succeeded
		if (bMerged && bArchiveSourceAfterMerge)
		{
			ArchiveBranchInternal(CurrentRepositoryRoot, InMergingBranch);
		}

		return bMerged;
	}

	virtual bool CanArchiveBranch(const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		if (InTargetBranch->bDeletedLocal && InTargetBranch->bDeletedRemote)
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = LOCTEXT("CanArchiveBranchAlreadyArchived", "Can't archive branch again.");
			}
			return false;
		}

		const FString DefaultBranchId = LoreSourceControlCached::GetBranchDefaultId(CurrentRepositoryRoot);
		const FString DefaultBranchName = LoreSourceControlCached::GetBranchName(CurrentRepositoryRoot, DefaultBranchId);
		if (InTargetBranch->Id == DefaultBranchId)
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = FText::Format(LOCTEXT("CanArchiveBranchMain", "Can't archive branch '{0}'."), FText::FromString(DefaultBranchName));
			}
			return false;
		}

		return LoreSourceControlHandlers::CanArchiveBranch(CurrentRepositoryRoot, InTargetBranch->Id, OutErrorMessage);
	}

	void ArchiveBranchInternal(const FString& InRepositoryRoot, const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch)
	{
		// Drop any stale visibility override so re-archiving hides the branch again.
		ArchivedBranches.Remove(InTargetBranch->Id);

		// The operation's own Refresh diffs the branch out and reports it.
		LoreSourceControlHandlers::ArchiveBranch(InRepositoryRoot, InTargetBranch->Id);
	}

	virtual void ArchiveBranch(const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch) override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return;
		}

		if (LoreSourceControlUtils::CanPromptUser())
		{
			FText Message;
			if (InTargetBranch->IsPersonal())
			{
				Message = FText::Format(
					LOCTEXT("ArchiveBranchPersonal_ConfirmMessage", "Are you sure you want to archive personal branch '{0}'?\n\nAny pending changes saved on this branch will be permanently lost. Personal branches can't be restored after archiving."),
					GetBranchDisplayName(CurrentRepositoryRoot, InTargetBranch->Id));
			}
			else
			{
				TArray<FString> DummyMessages;
				TArray<FString> DummyWarnings;
				TArray<FString> DummyErrors;

				const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(CurrentRepositoryRoot, InTargetBranch->Id);
				const FString BranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(CurrentRepositoryRoot, InTargetBranch->Id);

				const bool bIsPushed = (BranchHeadIdLocal != BranchHeadIdRemote) && (BranchHeadIdLocal != FString())
					? LoreSourceControlHelpers::IsRevisionPushed(CurrentRepositoryRoot, BranchHeadIdLocal, DummyMessages, DummyWarnings, DummyErrors)
					: true;

				if (!bIsPushed)
				{
					Message = FText::Format(
						LOCTEXT("ArchiveBranch_ConfirmUnpushed", "Are you sure you want to archive '{0}'?\n\nThis branch has revisions that have not been pushed yet. They will not be recoverable after archiving. Push the branch first if you want to keep them."),
						GetBranchDisplayName(CurrentRepositoryRoot, InTargetBranch->Id));
				}
				else
				{
					Message = FText::Format(
						LOCTEXT("ArchiveBranch_ConfirmMessage", "Are you sure you want to archive '{0}'?\n\nIf this branch has never been merged, it will not be recoverable after archiving. If it has been merged, you will be able to restore it later if needed."),
						GetBranchDisplayName(CurrentRepositoryRoot, InTargetBranch->Id));
				}
			}

			const FText Title = LOCTEXT("ArchiveBranch_ConfirmTitle", "Archive Branch");
			if (FMessageDialog::Open(EAppMsgType::YesNo, EAppReturnType::No, Message, Title) != EAppReturnType::Yes)
			{
				return;
			}
		}

		ArchiveBranchInternal(CurrentRepositoryRoot, InTargetBranch);
	}

	virtual bool CanUnarchiveBranch(const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch, FText* OutErrorMessage /* = nullptr */) const override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return false;
		}

		if (!InTargetBranch->bDeletedLocal && !InTargetBranch->bDeletedRemote)
		{
			if (OutErrorMessage != nullptr)
			{
				*OutErrorMessage = LOCTEXT("CanUnarchiveBranchNotArchived", "Branch is not archived.");
			}
			return false;
		}
		return LoreSourceControlHandlers::CanUnarchiveBranch(CurrentRepositoryRoot, InTargetBranch->Id, OutErrorMessage);
	}

	virtual void UnarchiveBranch(const TSharedRef<FLoreBranchExplorerBranchData> InTargetBranch) override
	{
		if (CurrentRepositoryRoot.IsEmpty())
		{
			return;
		}

		// Drop any stale visibility override so a later re-archive hides the branch again.
		ArchivedBranches.Remove(InTargetBranch->Id);

		// The operation's own Refresh diffs the branch back in and reports it.
		LoreSourceControlHandlers::UnarchiveBranch(CurrentRepositoryRoot, InTargetBranch->Id);
	}

	virtual FText GetBranchDisplayName(const FString& InRepositoryRoot, const FString& InBranchId) const override
	{
		const FString BranchName = LoreSourceControlCached::GetBranchName(InRepositoryRoot, InBranchId);
		const FString BranchCreatorId = LoreSourceControlCached::GetBranchCreator(InRepositoryRoot, InBranchId);
		const FString BranchCreatorName = FLoreSourceControlModule::Get().GetGuidCache().Get(BranchCreatorId, BranchCreatorId);

		const bool bIsPersonalBranch = (LoreSourceControlCached::GetBranchCategory(InRepositoryRoot, InBranchId) == ID_BranchCategory_Personal);
		if (bIsPersonalBranch)
		{
			return LoreSourceControlUtils::GetPersonalBranchDisplayName(BranchName, BranchCreatorName);
		}
		else
		{
			return FText::FromString(BranchName);
		}
	}

	virtual void SetPersistentExpandedBranchIds(const TArray<FString>& InExpandedBranchIds) override
	{
		ExpandedBranchIds.Add(CurrentRepositoryRoot, InExpandedBranchIds);
		SaveSettingsToDisk(CurrentRepositoryRoot);
	}

	virtual bool GetPersistentExpandedBranchIds(TArray<FString>& OutExpandedBranchIds) const override
	{
		if (ExpandedBranchIds.Contains(CurrentRepositoryRoot))
		{
			OutExpandedBranchIds = ExpandedBranchIds[CurrentRepositoryRoot];
			return true;
		}
		else
		{
			return false;
		}
	}

	virtual TSharedRef<FLoreBranchExplorerFilter> GetViewFilter() override
	{
		if (!ViewFilter.IsValid())
		{
			ViewFilter = MakeShared<FLoreBranchExplorerFilter>();
		}
		return ViewFilter.ToSharedRef();
	}

	virtual TArray<FLoreBranchExplorerUserData> GetPersonalBranchOwners() override
	{
		return PersonalBranchOwners;
	}

	virtual void RequestBranchHistory(const FString& InBranchId) override
	{
		HistoryController->RequestHistory(InBranchId);
	}

	virtual bool RequestNextBranchHistoryPage() override
	{
		return HistoryController->RequestNextPage();
	}

	virtual FString GetBranchHistoryBranchId() const override
	{
		return HistoryController->GetBranchId();
	}

	virtual bool IsBranchHistoryLoading() const override
	{
		return HistoryController->IsLoading();
	}

	virtual FLoreSourceControlBranchExplorerHistoryChanged& OnBranchHistoryChanged() override
	{
		return HistoryController->OnHistoryChanged();
	}

	virtual void SwitchView(ELoreBranchExplorerView InView) override
	{
		if (InView != CurrentView)
		{
			CurrentView = InView;
			OnViewSwitchedDelegate.Broadcast(CurrentView);
		}
	}

	virtual ELoreBranchExplorerView GetCurrentView() const override
	{
		return CurrentView;
	}

	virtual bool IsRevisionDetailsExpanded() const override
	{
		return bIsRevisionDetailsExpanded;
	}

	virtual void SetRevisionDetailsExpanded(bool bInIsExpanded) override
	{
		if (bInIsExpanded != bIsRevisionDetailsExpanded)
		{
			bIsRevisionDetailsExpanded = bInIsExpanded;
			OnRevisionDetailsExpandedChangedDelegate.Broadcast(bIsRevisionDetailsExpanded);
		}
	}

	virtual void ShowRevisionInView(ELoreBranchExplorerView InView, const FString& InBranchId, const FString& InRevisionId) override
	{
		// The history shows the viewed branch, as when picked in the tree
		if (InView == ELoreBranchExplorerView::RevisionHistory && InBranchId != GetViewedBranchId())
		{
			if (const TSharedPtr<FLoreBranchExplorerBranchData> Branch = GetBranchData(InBranchId))
			{
				ViewBranch(Branch.ToSharedRef());
			}
		}

		SwitchView(InView);
		// After viewing the branch, which may select its default revision; a revision already shown keeps the branch it is shown from, as a branch point does
		if (InRevisionId != GetSelectedRevisionId())
		{
			SelectRevision(InBranchId, InRevisionId);
		}
		OnViewRevisionChangedDelegate.Broadcast(InView, InBranchId, InRevisionId);
	}

	virtual void SelectRevision(const FString& InBranchId, const FString& InRevisionId) override
	{
		if (InBranchId != SelectedRevisionBranchId || InRevisionId != SelectedRevisionId)
		{
			const FString PreviousBranchId = SelectedRevisionBranchId;
			SelectedRevisionBranchId = InBranchId;
			SelectedRevisionId = InRevisionId;
			ForgetUnlistedBranchHistory(PreviousBranchId);
			OnSourceControlRevisionSelected.Broadcast(SelectedRevisionBranchId, SelectedRevisionId);
		}
	}

	virtual FString GetSelectedRevisionBranchId() const override
	{
		return SelectedRevisionBranchId;
	}

	virtual FString GetSelectedRevisionId() const override
	{
		return SelectedRevisionId;
	}

	virtual void SelectInGraph(const FString& InBranchId, const FString& InRevisionId) override
	{
		// Viewed without the broadcast, which would focus the graph again on the branch
		SetViewedBranch(InBranchId);
		if (!InRevisionId.IsEmpty())
		{
			SelectRevision(InBranchId, InRevisionId);
		}
		OnSelectedInGraphDelegate.Broadcast(InBranchId, InRevisionId);
	}

	virtual TSharedRef<ILoreSourceControlBranchExplorerRevisionDetailsController> GetRevisionDetailsController() const override
	{
		return RevisionDetailsController;
	}

	virtual FLoreSourceControlBranchExplorerRevisionSelected& OnRevisionSelected() override
	{
		return OnSourceControlRevisionSelected;
	}

	virtual FLoreBranchExplorerViewSwitched& OnViewSwitched() override
	{
		return OnViewSwitchedDelegate;
	}

	virtual FLoreBranchExplorerViewRevisionChanged& OnViewRevisionChanged() override
	{
		return OnViewRevisionChangedDelegate;
	}

	virtual FLoreBranchExplorerSelectedInGraph& OnSelectedInGraph() override
	{
		return OnSelectedInGraphDelegate;
	}

	virtual FLoreBranchExplorerRevisionDetailsExpandedChanged& OnRevisionDetailsExpandedChanged() override
	{
		return OnRevisionDetailsExpandedChangedDelegate;
	}

	/** Drops the shown history and the selection, which belonged to the previous repository; the cache keeps what was loaded for when it is shown again */
	void ResetRevisions()
	{
		HistoryController->Reset();
		SelectRevision(FString(), FString());
	}

	void LoadSettingsFromDisk(const FString& InRepositoryRoot)
	{
		const FString ProjectId = FLoreSourceControlModule::Get().GetLocalProjectId(InRepositoryRoot);
		if (InRepositoryRoot.Len() > 0 && ProjectId.Len() > 0)
		{
			ULoreBranchExplorerUserSettings* Settings = GetMutableDefault<ULoreBranchExplorerUserSettings>();
			Settings->bShowAllPersonalBranches = false;
			Settings->ShownPersonalBranchOwnerIds.Reset();
			Settings->ExpandedBranchIds.Reset();
			Settings->LoadSettings(ProjectId);

			TSharedRef<FLoreBranchExplorerFilter> Filter = GetViewFilter();
			Filter->bShowAllPersonalBranches = Settings->bShowAllPersonalBranches;
			Filter->ShownPersonalBranchOwners.Reset();
			// Populate with ID-only entries; DisplayName filled after branch list processing
			for (const FString& UserId : Settings->ShownPersonalBranchOwnerIds)
			{
				FLoreBranchExplorerUserData Entry;
				Entry.Id = UserId;
				Filter->ShownPersonalBranchOwners.Add(Entry);
			}

			ExpandedBranchIds.Add(InRepositoryRoot, Settings->ExpandedBranchIds);
		}
	}

	void SyncFilterWithBranchList()
	{
		// Fill display names and remote users not in current list
		TSharedRef<FLoreBranchExplorerFilter> Filter = GetViewFilter();
		// Without remote branches the list is partial, so owners missing from it are kept.
		const bool bPrune = LoreSourceControlCVars::CVarLoreRevisionControlRemoteBranchesEnable.GetValueOnGameThread();
		Filter->ShownPersonalBranchOwners.RemoveAll(
			[this, bPrune](FLoreBranchExplorerUserData& Entry)
			{
				const FLoreBranchExplorerUserData* Found = PersonalBranchOwners.FindByPredicate(
					[&Entry](const FLoreBranchExplorerUserData& Owner) { return Owner.Id == Entry.Id; });
				if (Found)
				{
					Entry.DisplayName = Found->DisplayName;
					return false; // Keep
				}
				return bPrune; // Remove: owner no longer in branch list (kept while local-only, the list is partial)
			});
	}

	void SaveSettingsToDisk(const FString& InRepositoryRoot)
	{
		const FString ProjectId = FLoreSourceControlModule::Get().GetLocalProjectId(InRepositoryRoot);
		if (InRepositoryRoot.Len() > 0 && ProjectId.Len() > 0)
		{
			ULoreBranchExplorerUserSettings* Settings = GetMutableDefault<ULoreBranchExplorerUserSettings>();
			const TSharedRef<FLoreBranchExplorerFilter> Filter = GetViewFilter();
			Settings->bShowAllPersonalBranches = Filter->bShowAllPersonalBranches;
			Settings->ShownPersonalBranchOwnerIds.Reset();
			for (const FLoreBranchExplorerUserData& User : Filter->ShownPersonalBranchOwners)
			{
				Settings->ShownPersonalBranchOwnerIds.Add(User.Id);
			}
			if (const TArray<FString>* Ids = ExpandedBranchIds.Find(InRepositoryRoot))
			{
				Settings->ExpandedBranchIds = *Ids;
			}
			else
			{
				Settings->ExpandedBranchIds.Reset();
			}
			Settings->SaveSettings(ProjectId);
		}
	}

private:
	/** The state DoRefresh diffs: captured once before RebuildBranchList and once after. */
	struct FBranchListSnapshot
	{
		FString CurrentBranchId;
		FString CurrentRevisionId;
		/** Archived branches are left out, so a remote archive or restore of one reaches the create / delete diff. */
		TSet<FString> LiveBranchIds;
		/** Archived branches are kept in, so restoring one reads as a branch coming back rather than a first commit. */
		TSet<FString> KnownBranchIds;
		TMap<FString, FString> LocalHeads;
		TMap<FString, FString> RemoteHeads;
	};

	/** Reads Branches as it stands, so the caller decides which side of RebuildBranchList it lands on. */
	FBranchListSnapshot CaptureBranchListSnapshot(const FString& InCurrentBranchId, const FString& InCurrentRevisionId) const
	{
		FBranchListSnapshot Snapshot;
		Snapshot.CurrentBranchId = InCurrentBranchId;
		Snapshot.CurrentRevisionId = InCurrentRevisionId;

		for (const TPair<FString, TSharedPtr<FLoreBranchExplorerBranchData>>& Entry : Branches)
		{
			const TSharedPtr<FLoreBranchExplorerBranchData>& Branch = Entry.Value;

			// Revealing an archived branch only affects display, so it must not decide whether the branch
			// counts as existing - otherwise a remote archive or restore of it never reaches the diff.
			const bool bIsLiveBranch = !Branch->bDeletedRemote;

			// An archived branch's cached heads are frozen at reveal time, so only compare heads for
			// live branches - plus the one we are synced to, which can be committed to and restored.
			const bool bTrackHeads = bIsLiveBranch || (Branch->Id == InCurrentBranchId);

			if (bIsLiveBranch)
			{
				Snapshot.LiveBranchIds.Emplace(Branch->Id);
			}

			Snapshot.KnownBranchIds.Emplace(Entry.Key);

			if (bTrackHeads)
			{
				Snapshot.LocalHeads.Add(Branch->Id, Branch->HeadLocal);
				Snapshot.RemoteHeads.Add(Branch->Id, Branch->HeadRemote);
			}
		}

		return Snapshot;
	}

	/** Reads Branches, which RebuildBranchList just refreshed, so it lines up with the new heads. */
	FString GetBranchPoint(const FString& InBranchId) const
	{
		const TSharedPtr<FLoreBranchExplorerBranchData> BranchData = GetBranchData(InBranchId);
		return BranchData.IsValid() ? BranchData->BranchPoint : FString();
	}

	/** Doubles as the reconciliation path for a push whose notification never arrived. */
	void BroadcastCommittedBranches(const FBranchListSnapshot& InSnapshotOld, const FBranchListSnapshot& InSnapshotNew)
	{
		// Keyed by branch so a head that merely became known can be told apart from one that moved:
		// only the latter is a commit.
		auto HasBranchCommitted = [](const TMap<FString, FString>& InOldHeads, const FString& InBranchId, const FString& InNewHead) -> bool
		{
			const FString* OldHead = InOldHeads.Find(InBranchId);
			return OldHead != nullptr && !OldHead->IsEmpty() && !InNewHead.IsEmpty() && *OldHead != InNewHead;
		};

		// Creating a branch and committing to it can land in the same refresh, leaving no earlier head for
		// HasBranchCommitted to see move. Creating one without committing leaves its head on the branch
		// point, so that is what separates the two cases.
		auto HasBranchFirstCommit = [](const TSet<FString>& InOldKnownBranchIds, const FString& InBranchId, const FString& InNewHead, const FString& InBranchPoint) -> bool
		{
			return !InNewHead.IsEmpty() && InNewHead != InBranchPoint && !InOldKnownBranchIds.Contains(InBranchId);
		};

		// A known branch at revision 0 has both heads empty, unlike one whose local head is just not known yet.
		auto HasLeftRevisionZero = [&InSnapshotOld](const FString& InBranchId, const FString& InNewHead) -> bool
		{
			const FString* OldHeadLocal = InSnapshotOld.LocalHeads.Find(InBranchId);
			const FString* OldHeadRemote = InSnapshotOld.RemoteHeads.Find(InBranchId);
			return OldHeadLocal != nullptr && OldHeadLocal->IsEmpty()
				&& OldHeadRemote != nullptr && OldHeadRemote->IsEmpty()
				&& !InNewHead.IsEmpty();
		};

		for (const TPair<FString, FString>& LocalHead : InSnapshotNew.LocalHeads)
		{
			// On connect and open every branch is unknown, so skip the check there rather than report a
			// first commit for the whole list.
			const bool bIsFirstCommit = InSnapshotOld.LiveBranchIds.Num() > 0
				&& HasBranchFirstCommit(InSnapshotOld.KnownBranchIds, LocalHead.Key, LocalHead.Value, GetBranchPoint(LocalHead.Key));

			const bool bHasCommitted = HasBranchCommitted(InSnapshotOld.LocalHeads, LocalHead.Key, LocalHead.Value)
				|| HasLeftRevisionZero(LocalHead.Key, LocalHead.Value);

			if (bIsFirstCommit || bHasCommitted)
			{
				OnSourceControlBranchCommitted.Broadcast(CurrentRepositoryRoot, LocalHead.Key, LocalHead.Value);
			}
		}
	}

	/** The repository's first push lands before push notifications can be subscribed to, so only the heads reveal it. */
	void BroadcastFirstPushedBranches(const FBranchListSnapshot& InSnapshotOld, const FBranchListSnapshot& InSnapshotNew)
	{
		for (const TPair<FString, FString>& RemoteHead : InSnapshotNew.RemoteHeads)
		{
			// Only a root branch has no remote head until the repository's first push
			const FString* OldHeadRemote = InSnapshotOld.RemoteHeads.Find(RemoteHead.Key);
			const bool bIsFirstPush = OldHeadRemote != nullptr && OldHeadRemote->IsEmpty()
				&& !RemoteHead.Value.IsEmpty()
				&& GetBranchPoint(RemoteHead.Key).IsEmpty();

			if (bIsFirstPush)
			{
				OnSourceControlBranchPushed.Broadcast(CurrentRepositoryRoot, RemoteHead.Key, RemoteHead.Value, LoreSourceControlCached::GetUserId());
			}
		}
	}

	/**
	 * Archived branches stay out of the branch list until the user makes them visible, and branches created elsewhere
	 * may not be listed yet, so fall back to a synchronous BranchInfo when the id or name misses the cache.
	 * Blocks the game thread; user-driven calls only.
	 */
	TSharedPtr<FLoreBranchExplorerBranchData> FindOrFetchBranchData(const FString& InBranchId)
	{
		if (TSharedPtr<FLoreBranchExplorerBranchData> BranchData = GetBranchData(InBranchId))
		{
			return BranchData;
		}

		for (const TPair<FString, TSharedPtr<FLoreBranchExplorerBranchData>>& Entry : Branches)
		{
			// Archived branches keep their name after it is reused, so a name only matches a live branch
			if (Entry.Value.IsValid() && Entry.Value->Name == InBranchId && !Entry.Value->bDeletedRemote)
			{
				return Entry.Value;
			}
		}

		UE_LOGF(LogLoreBranchExplorer, Verbose, "Branch '%ls' is not cached, requesting its info.", *InBranchId);

		TSharedRef<FBranchInfo> Operation = ISourceControlOperation::Create<FBranchInfo>();
		Operation->SetBranch(InBranchId);

		if (FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ CurrentRepositoryRoot }) != ECommandResult::Succeeded)
		{
			return TSharedPtr<FLoreBranchExplorerBranchData>();
		}

		// The request accepts an id or a name, but the branch list is keyed by id
		return GetBranchData(Operation->GetBranchInfo().FindRef(ELoreBranchInfoKeys::Id));
	}

	void RebuildBranchList()
	{
		// The list never returns archived branches, so the selected one is carried over from the last rebuild
		const TSharedPtr<FLoreBranchExplorerBranchData> PreviousViewedBranch = GetBranchData(ViewedBranchId);

		Branches.Empty();
		PersonalBranchOwners.Empty();

		if (CurrentRepositoryRoot.Len() > 0)
		{
			// Add archived branches first so active branches overwrite them if IDs ever collide.
			for (const TPair<FString, TSharedPtr<FLoreBranchExplorerBranchData>>& Entry : ArchivedBranches)
			{
				Branches.Add(Entry.Key, Entry.Value);
			}

			CurrentBranchId = GetBranchId(CurrentRepositoryRoot);
			CurrentRevisionId = GetRevisionId(CurrentRepositoryRoot);

			const FString CurrentUserId = LoreSourceControlCached::GetUserId();

			TArray<FLoreSourceControlBranchRef> CachedBranchList = LoreSourceControlCached::GetBranches(CurrentRepositoryRoot);

			for (const FLoreSourceControlBranchRef& CachedBranchRef : CachedBranchList)
			{
				FLoreBranchExplorerBranchData BranchData = BranchDataFromRef(*CachedBranchRef);

				// If a branch is restored by someone else, restart its visibility
				if (!BranchData.bDeletedRemote)
				{
					ArchivedBranches.Remove(BranchData.Id);
				}

				Branches.Add(BranchData.Id, MakeShared<FLoreBranchExplorerBranchData>(BranchData));

				if (BranchData.IsPersonal() && BranchData.CreatedBy.Id != CurrentUserId)
				{
					PersonalBranchOwners.AddUnique(BranchData.CreatedBy);
				}
			}

			if (PreviousViewedBranch.IsValid() && !Branches.Contains(ViewedBranchId))
			{
				Branches.Add(ViewedBranchId, PreviousViewedBranch);
				if (!PreviousViewedBranch->bDeletedRemote)
				{
					RequestViewedBranchInfo();
				}
			}
		}

		Algo::SortBy(PersonalBranchOwners, [](const FLoreBranchExplorerUserData& Data) { return Data.DisplayName; });
		SyncFilterWithBranchList();
	}

private:
	/** Whether Lore is available */
	bool bIsAvailableLore = false;
	/** Whether we are in Rewound state or not */
	bool bIsRewound = false;
	/** Branch collection */
	TMap<FString, TSharedPtr<FLoreBranchExplorerBranchData>> Branches;
	/** Archived branches the user has chosen to keep visible; re-injected into Branches on every rebuild */
	TMap<FString, TSharedPtr<FLoreBranchExplorerBranchData>> ArchivedBranches;
	/** Branch viewed in the Branch Explorer, empty for the local branch; listed even once archived, which the graph is never told about */
	FString ViewedBranchId;
	/** The viewed branch whose info is being requested, to tell whether it was archived or is gone */
	FString ViewedBranchInfoRequestId;
	/** For each project, which branches are expanded in the branch tree? */
	TMap<FString, TArray<FString>> ExpandedBranchIds;
	FString CurrentRepositoryRoot;
	FString CurrentBranchId;
	FString CurrentRevisionId;
	/** Delegates we broadcast */
	FLoreSourceControlAvailable OnSourceControlAvailable;
	FLoreSourceControlUnavailable OnSourceControlUnavailable;
	FLoreSourceControlModuleChanged OnSourceControlModuleChanged;
	FLoreSourceControlBranchListChanged OnSourceControlBranchListChanged;
	FLoreSourceControlBranchViewed OnSourceControlBranchViewed;
	FLoreSourceControlBranchSwitched OnSourceControlBranchSwitched;
	FLoreSourceControlBranchSynced OnSourceControlBranchSynced;
	FLoreSourceControlBranchCreated OnSourceControlBranchCreated;
	FLoreSourceControlBranchDeleted OnSourceControlBranchDeleted;
	FLoreSourceControlBranchCommitted OnSourceControlBranchCommitted;
	FLoreSourceControlBranchPushed OnSourceControlBranchPushed;
	FLoreSourceControlCultureChanged OnSourceControlCultureChanged;
	FLoreSourceControlRewoundStateChanged OnSourceControlRewoundStateChanged;
	FLoreSourceControlBranchExplorerRevisionSelected OnSourceControlRevisionSelected;
	FLoreBranchExplorerViewSwitched OnViewSwitchedDelegate;
	FLoreBranchExplorerViewRevisionChanged OnViewRevisionChangedDelegate;
	FLoreBranchExplorerSelectedInGraph OnSelectedInGraphDelegate;
	FLoreBranchExplorerRevisionDetailsExpandedChanged OnRevisionDetailsExpandedChangedDelegate;
	/** Delegate we listen */
	FTSTicker::FDelegateHandle TickHandle;
	FDelegateHandle ProjectsChangedHandle;
	FDelegateHandle BranchCreatedHandle;
	FDelegateHandle BranchDeletedHandle;
	FDelegateHandle BranchPushedHandle;
	FDelegateHandle OnCultureChangedHandle;
	/** The main repository root */
	FString RepositoryRoot;
	/** The filter state of the branch explorer */
	TSharedPtr<FLoreBranchExplorerFilter> ViewFilter;
	/** Cache of Lore users taken from collected branches, used for filtering */
	TArray<FLoreBranchExplorerUserData> PersonalBranchOwners;
	/** Drives the persistent toast shown when the currently-synced branch is remotely archived */
	FArchivedBranchToastNotifier ArchivedBranchToast;
	/** What was loaded of every repository shown, filled by the history and revision details controllers */
	FLoreSourceControlBranchExplorerCache Cache;
	TSharedRef<FLoreSourceControlBranchExplorerHistoryController> HistoryController;
	TSharedRef<FLoreSourceControlBranchExplorerRevisionDetailsController> RevisionDetailsController;
	ELoreBranchExplorerView CurrentView = ELoreBranchExplorerView::RevisionHistory;
	/** Open along Revision History, the view shown first */
	bool bIsRevisionDetailsExpanded = true;
	FString SelectedRevisionBranchId;
	FString SelectedRevisionId;
};

TSharedRef<ILoreSourceControlBranchExplorerController> LoreSourceControlBranchExplorerController::Get()
{
	static TSharedPtr<ILoreSourceControlBranchExplorerController> Controller = MakeShared<FLoreSourceControlBranchExplorerController>();
	return Controller.ToSharedRef();
}

#undef LOCTEXT_NAMESPACE
