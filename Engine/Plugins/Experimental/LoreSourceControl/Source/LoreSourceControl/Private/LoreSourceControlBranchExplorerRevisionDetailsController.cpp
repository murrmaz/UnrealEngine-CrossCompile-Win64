// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlBranchExplorerRevisionDetailsController.h"
#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "ILoreSourceControlSlateModule.h"
#include "LoreSourceControlBranchExplorerUtils.h"
#include "LoreSourceControlCompareController.h"
#include "LoreSourceControlFocus.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlProvider.h"
#include "Misc/Paths.h"
#include "SourceControlOperations.h"
#include "UObject/Class.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogLoreBranchExplorerRevisionDetails, Log, All);

FLoreSourceControlBranchExplorerRevisionDetailsController::FLoreSourceControlBranchExplorerRevisionDetailsController(ILoreSourceControlBranchExplorerController& InOwner, FLoreSourceControlBranchExplorerCache& InContextCache)
	: Owner(InOwner)
	, ContextCache(InContextCache)
{
}

bool FLoreSourceControlBranchExplorerRevisionDetailsController::IsFocusable(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) const
{
	FLoreSourceControlFocus& FocusHelper = FLoreSourceControlModule::Get().GetFocus();
	switch (InTarget)
	{
	case ELoreBranchExplorerFocusTarget::Viewport:
		return FocusHelper.IsFocusableInViewport(InAbsoluteFilePath);
	case ELoreBranchExplorerFocusTarget::ContentBrowser:
		return FocusHelper.IsFocusableInContentBrowser(InAbsoluteFilePath);
	case ELoreBranchExplorerFocusTarget::ReferenceViewer:
		return FocusHelper.IsFocusableInReferenceViewer(InAbsoluteFilePath);
	}

	ensureMsgf(false, TEXT("Unknown focus target %d."), static_cast<int32>(InTarget));
	return false;
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::Focus(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath)
{
	FLoreSourceControlFocus& FocusHelper = FLoreSourceControlModule::Get().GetFocus();
	switch (InTarget)
	{
	case ELoreBranchExplorerFocusTarget::Viewport:
		FocusHelper.FocusViewport(InAbsoluteFilePath);
		break;
	case ELoreBranchExplorerFocusTarget::ContentBrowser:
		FocusHelper.FocusContentBrowser(InAbsoluteFilePath);
		break;
	case ELoreBranchExplorerFocusTarget::ReferenceViewer:
		FocusHelper.FocusReferenceViewer(InAbsoluteFilePath);
		break;
	}
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::SyncToRevisionAndFocus(const FString& InRevisionId, ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath)
{
	if (Owner.SyncToRevision(InRevisionId))
	{
		Focus(InTarget, InAbsoluteFilePath);
	}
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::DiffRevisions(const FLoreBranchExplorerRevisionData& InRevision, const FString& InOtherRevisionId)
{
	const FString RepositoryRoot = Owner.GetRepositoryRoot();
	if (RepositoryRoot.IsEmpty() || InRevision.Id.IsEmpty() || InOtherRevisionId.IsEmpty())
	{
		return;
	}

	// The other revision is shown by number when known, by id otherwise
	const TSharedPtr<FLoreBranchExplorerRevisionData> OtherRevision = ContextCache.FindRevision(RepositoryRoot, InOtherRevisionId);
	const FText OtherRevisionText = OtherRevision.IsValid() ? FText::AsNumber(OtherRevision->Number) : FText::FromString(InOtherRevisionId);

	// The window opens straight away, and fills in as the revision data arrives
	TSharedRef<SWindow> Window = SNew(SWindow)
		.Title(FText::Format(NSLOCTEXT("LoreSourceControl", "CompareWindowTitle", "Changes between Revision {0} and Revision {1}"), OtherRevisionText, FText::AsNumber(InRevision.Number)))
		.ClientSize(FVector2f(550.f, 600.f))
		.SupportsMinimize(false)
		[
			ILoreSourceControlSlateModule::Get().MakeCompareWidget(
				LoreSourceControlCompare::Make(RepositoryRoot, InRevision.Id, InOtherRevisionId)
			).ToSharedRef()
		];

	// A child of the editor window stays on top of it, so it isn't lost behind the editor after focusing an asset
	if (TSharedPtr<SWindow> RootWindow = FGlobalTabmanager::Get()->GetRootWindow())
	{
		FSlateApplication::Get().AddWindowAsNativeChild(Window, RootWindow.ToSharedRef());
	}
	else
	{
		FSlateApplication::Get().AddWindow(Window);
	}
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::RequestRevisionDetails(const FString& InBranchId, const FString& InRevisionId)
{
	const FString RepositoryRoot = Owner.GetRepositoryRoot();
	if (RepositoryRoot.IsEmpty() || InBranchId.IsEmpty() || InRevisionId.IsEmpty())
	{
		return;
	}

	FLoreBranchExplorerBranchContext& Context = ContextCache.FindOrAddContext(RepositoryRoot, InBranchId);
	TSharedPtr<FLoreBranchExplorerRevisionData> Revision = Context.Revisions.FindRef(InRevisionId);
	if (!Revision.IsValid())
	{
		Revision = ContextCache.FindRevision(RepositoryRoot, InRevisionId);
		if (Revision.IsValid())
		{
			Context.Revisions.Add(InRevisionId, Revision);
		}
	}

	if (!Revision.IsValid())
	{
		FetchRevision(RepositoryRoot, InBranchId, InRevisionId);
	}
	else if (!Revision->Files.IsSet())
	{
		FetchFiles(RepositoryRoot, InRevisionId);
	}

	OnDetailsChangedDelegate.Broadcast(InRevisionId);
}

TSharedPtr<FLoreBranchExplorerRevisionData> FLoreSourceControlBranchExplorerRevisionDetailsController::FindRevision(const FString& InBranchId, const FString& InRevisionId) const
{
	const FLoreBranchExplorerBranchContext* Context = ContextCache.FindContext(Owner.GetRepositoryRoot(), InBranchId);
	return Context != nullptr ? Context->Revisions.FindRef(InRevisionId) : nullptr;
}

bool FLoreSourceControlBranchExplorerRevisionDetailsController::IsRevisionLoading(const FString& InRevisionId) const
{
	return RevisionsInFlight.Contains(TPair<FString, FString>(Owner.GetRepositoryRoot(), InRevisionId));
}

bool FLoreSourceControlBranchExplorerRevisionDetailsController::IsRevisionFilesLoading(const FString& InRevisionId) const
{
	return FilesInFlight.Contains(TPair<FString, FString>(Owner.GetRepositoryRoot(), InRevisionId));
}

FLoreSourceControlBranchExplorerRevisionDetailsChanged& FLoreSourceControlBranchExplorerRevisionDetailsController::OnRevisionDetailsChanged()
{
	return OnDetailsChangedDelegate;
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::Reset()
{
	RevisionsInFlight.Empty();
	FilesInFlight.Empty();
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::FetchRevision(const FString& InRepositoryRoot, const FString& InBranchId, const FString& InRevisionId)
{
	const TPair<FString, FString> RequestKey(InRepositoryRoot, InRevisionId);
	if (TSet<FString>* WaitingBranchIds = RevisionsInFlight.Find(RequestKey))
	{
		WaitingBranchIds->Add(InBranchId);
		return;
	}

	TSharedRef<FGetChangelistDetails> Operation = ISourceControlOperation::Create<FGetChangelistDetails>();
	Operation->SetChangelistNumber(InRevisionId);

	RevisionsInFlight.Add(RequestKey, TSet<FString>{ InBranchId });
	FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous,
		FSourceControlOperationComplete::CreateSPLambda(this,
			[this, RequestKey, InRepositoryRoot, InRevisionId](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
			{
				// Dropped when a reset happened since the request
				TSet<FString> WaitingBranchIds;
				if (!RevisionsInFlight.RemoveAndCopyValue(RequestKey, WaitingBranchIds))
				{
					return;
				}

				// Left uncached so the next request tries again
				const TArray<TMap<FString, FString>>& Details = StaticCastSharedRef<FGetChangelistDetails>(InOperation)->GetChangelistDetails();
				if (InResult != ECommandResult::Succeeded || Details.IsEmpty())
				{
					UE_LOGF(LogLoreBranchExplorerRevisionDetails, Warning, "Failed to fetch revision %ls.", *InRevisionId);
					OnDetailsChangedDelegate.Broadcast(InRevisionId);
					return;
				}

				// Gone when their branches were deleted since the request
				TArray<FLoreBranchExplorerBranchContext*> Contexts;
				for (const FString& BranchId : WaitingBranchIds)
				{
					if (FLoreBranchExplorerBranchContext* Context = ContextCache.FindContext(InRepositoryRoot, BranchId))
					{
						Contexts.Add(Context);
					}
				}
				if (Contexts.IsEmpty())
				{
					OnDetailsChangedDelegate.Broadcast(InRevisionId);
					return;
				}

				// A history may have listed it meanwhile
				TSharedPtr<FLoreBranchExplorerRevisionData> Revision = ContextCache.FindRevision(InRepositoryRoot, InRevisionId);
				if (!Revision.IsValid())
				{
					Revision = LoreSourceControlBranchExplorerUtils::MakeRevisionData(Details[0]);
				}
				for (FLoreBranchExplorerBranchContext* Context : Contexts)
				{
					Context->Revisions.Add(InRevisionId, Revision);
				}

				if (!Revision->Files.IsSet())
				{
					FetchFiles(InRepositoryRoot, InRevisionId);
				}
				OnDetailsChangedDelegate.Broadcast(InRevisionId);
			}
		)
	);
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::FetchFiles(const FString& InRepositoryRoot, const FString& InRevisionId)
{
	const TPair<FString, FString> RequestKey(InRepositoryRoot, InRevisionId);
	if (FilesInFlight.Contains(RequestKey))
	{
		return;
	}

	TSharedRef<FLoreGetSnapshotFileList> Operation = ISourceControlOperation::Create<FLoreGetSnapshotFileList>();
	Operation->SetTargetSnapshot(FString(InRevisionId));
	Operation->SetTargetMetadataRequested(true);

	FilesInFlight.Add(RequestKey);
	FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ InRepositoryRoot }, EConcurrency::Asynchronous,
		FSourceControlOperationComplete::CreateSPLambda(this,
			[this, RequestKey, InRepositoryRoot, InRevisionId](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
			{
				// Dropped when a reset happened since the request
				if (FilesInFlight.Remove(RequestKey) == 0)
				{
					return;
				}

				// Left unset so the next request tries again
				if (InResult != ECommandResult::Succeeded)
				{
					UE_LOGF(LogLoreBranchExplorerRevisionDetails, Warning, "Failed to fetch the files of revision %ls.", *InRevisionId);
					OnDetailsChangedDelegate.Broadcast(InRevisionId);
					return;
				}

				// Gone when its contexts were dropped since the request
				if (const TSharedPtr<FLoreBranchExplorerRevisionData> Revision = ContextCache.FindRevision(InRepositoryRoot, InRevisionId))
				{
					OnFilesFetched(InRepositoryRoot, *Revision, StaticCastSharedRef<FLoreGetSnapshotFileList>(InOperation)->GetAssetsList());
				}
				OnDetailsChangedDelegate.Broadcast(InRevisionId);
			}
		)
	);
}

void FLoreSourceControlBranchExplorerRevisionDetailsController::OnFilesFetched(const FString& InRepositoryRoot, FLoreBranchExplorerRevisionData& InOutRevision, const TArray<FLoreSourceControlAssetRef>& InAssets)
{
	TArray<TSharedPtr<FLoreBranchExplorerRevisionFileData>>& Files = InOutRevision.Files.Emplace();
	Files.Reserve(InAssets.Num());

	for (const FLoreSourceControlAssetRef& Asset : InAssets)
	{
		TSharedPtr<FLoreBranchExplorerRevisionFileData> File = MakeShared<FLoreBranchExplorerRevisionFileData>();
		if (Asset->SnapshotState == TEXT("add"))
		{
			File->State = ELoreBranchExplorerFileState::Added;
		}
		else if (Asset->SnapshotState == TEXT("removed"))
		{
			File->State = ELoreBranchExplorerFileState::Removed;
		}
		else if (Asset->SnapshotState == TEXT("modified"))
		{
			File->State = ELoreBranchExplorerFileState::Modified;
		}
		else
		{
			UE_LOGF(LogLoreBranchExplorerRevisionDetails, Warning, "Unknown state '%ls' for file %ls of revision %ls.", *Asset->SnapshotState, *Asset->FilePath, *InOutRevision.Id);
			continue;
		}

		File->Name = Asset->AssetName.IsEmpty() ? FPaths::GetCleanFilename(Asset->FilePath) : Asset->AssetName;
		File->AssetType = GetAssetType(Asset->AssetClass);
		File->RelativeFilePath = Asset->FilePath;
		File->AbsoluteFilePath = FPaths::Combine(InRepositoryRoot, Asset->FilePath);
		Files.Add(MoveTemp(File));
	}

	// Alphabetical whatever the state or type, the path keeps files of the same name in a stable order
	Files.Sort([](const TSharedPtr<FLoreBranchExplorerRevisionFileData>& Lhs, const TSharedPtr<FLoreBranchExplorerRevisionFileData>& Rhs)
	{
		const int32 NameOrder = Lhs->Name.Compare(Rhs->Name, ESearchCase::IgnoreCase);
		// Case-sensitive, so a case-only rename still sorts its two paths the same way every time
		return NameOrder != 0 ? NameOrder < 0 : Lhs->RelativeFilePath.Compare(Rhs->RelativeFilePath, ESearchCase::CaseSensitive) < 0;
	});
}

FString FLoreSourceControlBranchExplorerRevisionDetailsController::GetAssetType(const FString& InAssetClass)
{
	if (const FString* AssetType = AssetTypes.Find(InAssetClass))
	{
		return *AssetType;
	}

	FString AssetType = InAssetClass;
	if (const UClass* AssetClass = FindObject<UClass>(FTopLevelAssetPath(InAssetClass)))
	{
		AssetType = AssetClass->GetName();
		if (const UAssetDefinitionRegistry* AssetDefinitionRegistry = UAssetDefinitionRegistry::Get())
		{
			if (const UAssetDefinition* AssetDefinition = AssetDefinitionRegistry->GetAssetDefinitionForClass(AssetClass))
			{
				AssetType = AssetDefinition->GetAssetDisplayName().ToString();
			}
		}
	}

	AssetTypes.Add(InAssetClass, AssetType);
	return AssetType;
}
