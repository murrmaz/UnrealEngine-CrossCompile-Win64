// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlCompareController.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Async/ParallelFor.h"
#include "Containers/Ticker.h"
#include "Dialogs/Dialogs.h"
#include "HAL/PlatformFileManager.h"
#include "ISourceControlModule.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlPrivateOperations.h"
#include "LoreSourceControlProvider.h"
#include "LoreSourceControlRevisionUtils.h"
#include "LoreSourceControlSchema.h"
#include "LoreSourceControlState.h"
#include "LoreSourceControlTasks.h"
#include "LoreSourceControlUtils.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "SourceControlHelpers.h"
#include "SourceControlOperations.h"

#define LOCTEXT_NAMESPACE "LoreSourceControlCompareController"

class FLoreSourceControlCompareController : public ILoreSourceControlCompareController
{
public:
	FLoreSourceControlCompareController(const FString& InRepositoryRoot, const FString& InRevisionId, const FString& InOtherRevisionId)
		: RepositoryRoot(InRepositoryRoot)
	{
		// The other revision is shown first, as the left side of a diff
		RevisionIds.Add(InOtherRevisionId);
		RevisionIds.Add(InRevisionId);
	}

public:
	virtual void Refresh() override
	{
		// Nothing is broadcast until the files are listed, so the dialog keeps showing its throbber
		if (bFilesListed)
		{
			OnItemsChanged.Broadcast(Items);
			return;
		}
		if (bFilesListing)
		{
			return;
		}

		bFilesListing = true;

		// The FGetChangedFiles operation requires the older revision to be given first, so we need to determine which that is.
		TSharedRef<FCompareRevisions> CompareOperation = ISourceControlOperation::Create<FCompareRevisions>();
		CompareOperation->SetRevisions(RevisionIds[0], RevisionIds[1]);

		FLoreSourceControlModule::Get().GetProvider().Execute(CompareOperation, TArray<FString>{ RepositoryRoot }, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateSP(this, &FLoreSourceControlCompareController::OnHandleCompared)
		);
	}

	virtual void Request(const FString& File) override
	{
		if (RequestedFiles.Contains(File))
		{
			return;
		}
		RequestedFiles.Add(File);

		// The rows generated in the same frame are fetched together
		PendingFiles.Add(File);
		if (PendingFiles.Num() == 1)
		{
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this,
				[this](float)
				{
					for (int32 RevisionIndex = 0; RevisionIndex < RevisionIds.Num(); ++RevisionIndex)
					{
						// A file has no metadata at a revision it is missing from
						TArray<FString> Files;
						for (const TSharedPtr<FLoreSourceControlConflictData>& Item : Items)
						{
							if (PendingFiles.Contains(Item->FileName) && !Item->Revisions[RevisionIndex].bDeleted)
							{
								Files.Add(Item->FileName);
							}
						}
						if (Files.IsEmpty())
						{
							continue;
						}

						// Extracted on a worker thread, and gathered on the game thread unless the dialog was closed meanwhile
						LoreSourceControlTasks::ExecuteDetached(TEXT("LoreSourceControl.Compare.ExtractMetadata"),
							[WeakThis = StaticCastWeakPtr<FLoreSourceControlCompareController>(AsWeak()), RepositoryRoot = RepositoryRoot, RevisionIndex, RevisionId = RevisionIds[RevisionIndex], Files = MoveTemp(Files)]() mutable
							{
								TArray<FString> Messages, Warnings, Errors;
								LoreSourceControlRevisionUtils::ExtractMetadata(RepositoryRoot, Files, RevisionId,
									[&RevisionId](const FString& InFile) { return LoreSourceControlUtils::GetRevisionMetadataPath(InFile, RevisionId); },
									[&RevisionId](const FString& InFile) { return LoreSourceControlUtils::GetRevisionThumbnailPath(InFile, RevisionId); },
									Messages, Warnings, Errors);
								for (const FString& Error : Errors)
								{
									UE_LOGF(LogSourceControl, Error, "%ls", *Error);
								}

								LoreSourceControlTasks::ExecuteOnGameThread(TEXT("LoreSourceControl.Compare.GatherMetadata"),
									[WeakThis = MoveTemp(WeakThis), RevisionIndex, RevisionId = MoveTemp(RevisionId), Files = MoveTemp(Files)]()
									{
										TSharedPtr<FLoreSourceControlCompareController> This = WeakThis.Pin();
										if (!This)
										{
											return;
										}

										// The items are replaced rather than updated, so the dialog regenerates their rows
										for (TSharedPtr<FLoreSourceControlConflictData>& Item : This->Items)
										{
											if (Files.Contains(Item->FileName))
											{
												TSharedPtr<FLoreSourceControlConflictData> Data = MakeShared<FLoreSourceControlConflictData>(*Item);

												const FString MetadataPath = LoreSourceControlUtils::GetRevisionMetadataPath(Item->FileName, RevisionId);
												const FString ThumbnailPath = LoreSourceControlUtils::GetRevisionThumbnailPath(Item->FileName, RevisionId);
												LoreSourceControlRevisionUtils::ExtractRevisionData(Data->Revisions[RevisionIndex], MetadataPath, ThumbnailPath);

												Item = MoveTemp(Data);
											}
										}

										This->OnItemsChanged.Broadcast(This->Items);
									}
								);
							}
						);
					}

					PendingFiles.Empty();
					return false;
				}
			));
		}
	}

	virtual bool Diff(const FString& File) override
	{
		const TSharedPtr<FLoreSourceControlConflictData> Data = ExtractFiles(File);
		return Data.IsValid()
			&& !Data->Revisions.ContainsByPredicate([](const FLoreSourceControlConflictData::FRevision& Revision) { return Revision.bDeleted; })
			&& LoreSourceControlRevisionUtils::Diff(File, Data->Revisions);
	}

	virtual bool DiffVisualStudioCode(const FString& File) override
	{
		if (!FLoreSourceControlModule::Get().OnDiffFile().IsBound())
		{
			return false;
		}

		const TSharedPtr<FLoreSourceControlConflictData> Data = ExtractFiles(File);
		if (!Data.IsValid())
		{
			return false;
		}

		// An empty file stands in for a revision without the file, so the diff shows all of it as added or removed
		for (const FLoreSourceControlConflictData::FRevision& Revision : Data->Revisions)
		{
			if (Revision.bDeleted && !FFileHelper::SaveStringToFile(FString(), *Revision.RevisionFileName))
			{
				return false;
			}
		}

		return FLoreSourceControlModule::Get().OnDiffFile().Execute(
			File, Data->Revisions[0].RevisionFileName, Data->Revisions.Last().RevisionFileName
		);
	}

	virtual bool Apply(const TMap<FString, FString>& InRevisionIds) override
	{
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

		if (InRevisionIds.IsEmpty())
		{
			return true;
		}

		if (LoreSourceControlUtils::CanPromptUser())
		{
			const FText Title = LOCTEXT("Apply_Title", "Apply as Local Changes");
			const FText Message = FText::Format(LOCTEXT("Apply_Message",
				"The checked {0}|plural(one=revision,other=revisions) will replace {0} {0}|plural(one=file,other=files) in your project.\n"
				"They become local changes, which you can commit or revert."), InRevisionIds.Num());

			FSuppressableWarningDialog::FSetupInfo Info(Message, Title, "Compare_Apply_Warning");
			Info.ConfirmText = LOCTEXT("Apply_Confirm", "Apply as Local Changes");
			Info.CancelText = LOCTEXT("Apply_Cancel", "Cancel");

			FSuppressableWarningDialog ApplyConfirm(Info);
			if (ApplyConfirm.ShowModal() == FSuppressableWarningDialog::Cancel)
			{
				return false;
			}
		}

		TArray<FString> Files;
		InRevisionIds.GetKeys(Files);

		// A file is written from its revision and added when missing locally, or deleted when missing from its revision
		TArray<FString> FilesToWrite;
		TArray<FString> FilesToAdd;
		TArray<FString> FilesToDelete;
		for (const TPair<FString, FString>& Pair : InRevisionIds)
		{
			const FString& File = Pair.Key;
			const FString& RevisionId = Pair.Value;

			const TSharedPtr<FLoreSourceControlConflictData>* Data = Items.FindByPredicate([&File](const TSharedPtr<FLoreSourceControlConflictData>& Item) { return Item->FileName == File; });
			if (ensureMsgf(Data, TEXT("Cannot apply %s, it is not compared."), *File))
			{
				const FLoreSourceControlConflictData::FRevision* Revision = (*Data)->Revisions.FindByPredicate([&RevisionId](const FLoreSourceControlConflictData::FRevision& InRevision) { return InRevision.RevisionId == RevisionId; });
				if (ensureMsgf(Revision, TEXT("Cannot apply %s, revision %s is not compared."), *File, *RevisionId))
				{
					if (Revision->bDeleted)
					{
						if (PlatformFile.FileExists(*File))
						{
							FilesToDelete.Add(File);
						}
					}
					else
					{
						if (!PlatformFile.FileExists(*File))
						{
							FilesToAdd.Add(File);
						}
						FilesToWrite.Add(FString::Printf(TEXT("%s#%s"), *File, *RevisionId));
					}
				}
			}
		}

		ISourceControlProvider& Provider = FLoreSourceControlModule::Get().GetProvider();

		// Now apply the operations and reload the packages.
		auto ApplyOperation = [&Provider, &FilesToWrite, &FilesToAdd, &FilesToDelete](const TArray<FString>& InFiles) -> bool
		{
			bool bSucceeded = true;

			if (!FilesToWrite.IsEmpty() && Provider.Execute(ISourceControlOperation::Create<FLoreWrite>(), FilesToWrite) != ECommandResult::Succeeded)
			{
				bSucceeded = false;
			}

			if (!FilesToAdd.IsEmpty() && Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), FilesToAdd) != ECommandResult::Succeeded)
			{
				bSucceeded = false;
			}

			if (!FilesToDelete.IsEmpty() && Provider.Execute(ISourceControlOperation::Create<FDelete>(), FilesToDelete) != ECommandResult::Succeeded)
			{
				bSucceeded = false;
			}

			// The asset registry picks up the assets that were added or removed
			TArray<FString> PackageFiles = InFiles.FilterByPredicate([](const FString& InFile) { return FPackageName::IsPackageFilename(InFile); });
			if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
			{
				AssetRegistryModule->Get().ScanModifiedAssetFiles(PackageFiles);
			}

			return bSucceeded;
		};

		return SourceControlHelpers::ApplyOperationAndReloadPackages(Files, ApplyOperation, /*bReloadWorld=*/true);
	}

	// The compared revisions are not the ones on disk, but focusing the asset on disk still gets to it quickly
	virtual bool FocusViewport(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().FocusViewport(File);
	}

	virtual bool FocusContentBrowser(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().FocusContentBrowser(File);
	}

	virtual bool FocusReferenceViewer(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().FocusReferenceViewer(File);
	}

	virtual bool FocusVisualStudioCode(const FString& File) override
	{
		return false;
	}

	virtual bool IsDiffable(const FString& File) override
	{
		return FPackageName::IsPackageFilename(File) && FModuleManager::Get().IsModuleLoaded("AssetTools");
	}

	// Applying over a file in conflict or merged would replace the result of its resolution or merge
	virtual bool IsAppliable(const FString& File) override
	{
		const TSharedRef<FLoreSourceControlState, ESPMode::ThreadSafe> State = FLoreSourceControlModule::Get().GetProvider().GetStateInternal(File);
		return !State->IsConflicted() && !State->IsMerged();
	}

	virtual bool IsFocusableInViewport(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().IsFocusableInViewport(File);
	}

	virtual bool IsFocusableInContentBrowser(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().IsFocusableInContentBrowser(File);
	}

	virtual bool IsFocusableInReferenceViewer(const FString& File) override
	{
		return FLoreSourceControlModule::Get().GetFocus().IsFocusableInReferenceViewer(File);
	}

public:
	virtual FDelegateHandle RegisterSourceControlConflictsChanged(const FLoreSourceControlConflictsChanged::FDelegate& SourceControlConflictsChanged) override
	{
		return OnItemsChanged.Add(SourceControlConflictsChanged);
	}

	virtual void UnregisterSourceControlConflictsChanged(FDelegateHandle Handle) override
	{
		OnItemsChanged.Remove(Handle);
	}

private:
	void OnHandleCompared(const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
	{
		TSharedRef<FCompareRevisions> CompareOperation = StaticCastSharedRef<FCompareRevisions>(InOperation);

		if (InResult == ECommandResult::Succeeded)
		{
			const bool bOtherIsNewer = CompareOperation->GetOrder() == FCompareRevisions::EOrder::Newer;

			const FString& RevisionOlder = bOtherIsNewer ? RevisionIds[1] : RevisionIds[0];
			const FString& RevisionNewer = bOtherIsNewer ? RevisionIds[0] : RevisionIds[1];

			TSharedRef<FGetChangedFiles> ChangedOperation = ISourceControlOperation::Create<FGetChangedFiles>();
			ChangedOperation->SetRevisions(RevisionOlder, RevisionNewer);

			FLoreSourceControlModule::Get().GetProvider().Execute(ChangedOperation, TArray<FString>{ RepositoryRoot }, EConcurrency::Asynchronous,
				FSourceControlOperationComplete::CreateSP(this, &FLoreSourceControlCompareController::OnHandleChanged)
			);
		}
		else
		{
			UE_LOGF(LogSourceControl, Warning, "Failed to order revisions '%ls' and '%ls'.", *RevisionIds[0], *RevisionIds[1]);

			bFilesListing = false;
			bFilesListed = true;
			OnItemsChanged.Broadcast(Items);
		}
	}

	void OnHandleChanged(const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
	{
		TSharedRef<FGetChangedFiles> Operation = StaticCastSharedRef<FGetChangedFiles>(InOperation);

		// Build up the items list.
		TArray<TSharedPtr<FLoreSourceControlConflictData>> ChangedItems;
		if (InResult == ECommandResult::Succeeded)
		{
			const bool bOtherIsNewer = Operation->GetBaseRevision() != RevisionIds[0];

			// One item per file, with one revision per compared revision
			const TArray<FGetChangedFiles::FChangedFile>& ChangedFiles = Operation->GetChangedFiles();
			ChangedItems.Reserve(ChangedFiles.Num());
			for (const FGetChangedFiles::FChangedFile& ChangedFile : ChangedFiles)
			{
				TSharedPtr<FLoreSourceControlConflictData> Data = MakeShared<FLoreSourceControlConflictData>();
				Data->FileName = ChangedFile.Filename;
				Data->bMergeable = LoreSourceControlHelpers::IsFileMergeable(Data->FileName);
				Data->Revisions.SetNum(RevisionIds.Num());

				for (int32 Index = 0; Index < RevisionIds.Num(); ++Index)
				{
					FLoreSourceControlConflictData::FRevision& Revision = Data->Revisions[Index];
					Revision.RevisionId = RevisionIds[Index];
					Revision.RevisionFileName = LoreSourceControlUtils::GetRevisionFilePath(Data->FileName, RevisionIds[Index]);
				}

				// An added file has no other revision, a removed one has no current revision, the other way around when diffed from the current revision
				const bool bAdded = ChangedFile.Action == FGetChangedFiles::EAction::Added;
				const bool bDeleted = ChangedFile.Action == FGetChangedFiles::EAction::Deleted;
				Data->Revisions[0].bDeleted = bOtherIsNewer ? bDeleted : bAdded;
				Data->Revisions[1].bDeleted = bOtherIsNewer ? bAdded : bDeleted;

				ChangedItems.Add(MoveTemp(Data));
			}
		}
		else
		{
			UE_LOGF(LogSourceControl, Warning, "Failed to list the files changed between revisions '%ls' and '%ls'.", *RevisionIds[0], *RevisionIds[1]);
		}

		// The asset names are looked up before the items are shown, as the dialog sorts by them, on a worker thread, and gathered on the game thread unless the dialog was closed meanwhile
		LoreSourceControlTasks::ExecuteDetached(TEXT("LoreSourceControl.Compare.GetAssetNames"),
			[WeakThis = StaticCastWeakPtr<FLoreSourceControlCompareController>(AsWeak()), RepositoryRoot = RepositoryRoot, ChangedItems = MoveTemp(ChangedItems)]() mutable
			{
				ParallelFor(ChangedItems.Num(),
					[&RepositoryRoot, &ChangedItems](int32 Index)
					{
						FLoreSourceControlConflictData& Data = *ChangedItems[Index];

						FString RevisionId = Data.Revisions[1].bDeleted ? Data.Revisions[0].RevisionId : Data.Revisions[1].RevisionId;
						FString AssetName;
						FString AssetClass;
						FString MetaJsonAddress;
						FString ThumbnailAddress;

						TArray<FString> Messages;
						TArray<FString> Warnings;
						TArray<FString> Errors;
						if (LoreSourceControlAPI::RunFileMetadataGet(RepositoryRoot, RevisionId, Data.FileName, TArray<FString>(), Messages, Warnings, Errors, AssetName, AssetClass, MetaJsonAddress, ThumbnailAddress))
						{
							for (FLoreSourceControlConflictData::FRevision& Revision : Data.Revisions)
							{
								Revision.AssetName = AssetName;
								Revision.AssetClass = AssetClass;
							}
						}
					}
				);

				LoreSourceControlTasks::ExecuteOnGameThread(TEXT("LoreSourceControl.Compare.GatherAssetNames"),
					[WeakThis = MoveTemp(WeakThis), ChangedItems = MoveTemp(ChangedItems)]() mutable
					{
						if (TSharedPtr<FLoreSourceControlCompareController> This = WeakThis.Pin())
						{
							This->Items = MoveTemp(ChangedItems);
							This->bFilesListing = false;
							This->bFilesListed = true;
							This->OnItemsChanged.Broadcast(This->Items);
						}
					}
				);
			}
		);
	}

	/** Extracts the file at every compared revision that has it, or returns null when it is not compared */
	TSharedPtr<FLoreSourceControlConflictData> ExtractFiles(const FString& File) const
	{
		const TSharedPtr<FLoreSourceControlConflictData>* Data = Items.FindByPredicate([&File](const TSharedPtr<FLoreSourceControlConflictData>& Item) { return Item->FileName == File; });
		if (Data == nullptr)
		{
			return nullptr;
		}

		// Fetched on demand, as most files of a large revision are never diffed
		for (const FLoreSourceControlConflictData::FRevision& Revision : (*Data)->Revisions)
		{
			if (Revision.bDeleted)
			{
				continue;
			}

			const FString& RevisionId = Revision.RevisionId;
			auto GetFilePath = [&RevisionId] (const FString& InFile) { return LoreSourceControlUtils::GetRevisionFilePath(InFile, RevisionId); };

			TArray<FString> Messages;
			TArray<FString> Warnings;
			TArray<FString> Errors;
			LoreSourceControlRevisionUtils::ExtractFiledata(RepositoryRoot, { File }, RevisionId, GetFilePath, Messages, Warnings, Errors);

			for (const FString& Warning : Warnings)
			{
				UE_LOGF(LogSourceControl, Warning, "%ls", *Warning);
			}
			for (const FString& Error : Errors)
			{
				UE_LOGF(LogSourceControl, Error, "%ls", *Error);
			}
		}

		return *Data;
	}

	/** For notifying when the items are changed */
	FLoreSourceControlConflictsChanged OnItemsChanged;

	FString RepositoryRoot;

	/** The compared revisions, in the order of the revisions of each item */
	TArray<FString> RevisionIds;

	/** One per compared file */
	TArray<TSharedPtr<FLoreSourceControlConflictData>> Items;

	/** The files whose metadata was requested, and those waiting to be fetched together */
	TSet<FString> RequestedFiles;
	TArray<FString> PendingFiles;

	/** Flags */
	bool bFilesListing = false;
	bool bFilesListed = false;
};

namespace LoreSourceControlCompare
{

TSharedRef<ILoreSourceControlCompareController> Make(const FString& InRepositoryRoot, const FString& InRevisionId, const FString& InOtherRevisionId)
{
	return MakeShared<FLoreSourceControlCompareController>(InRepositoryRoot, InRevisionId, InOtherRevisionId);
}

}

#undef LOCTEXT_NAMESPACE
