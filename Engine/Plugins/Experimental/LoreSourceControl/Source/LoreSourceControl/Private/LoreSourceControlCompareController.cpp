// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlCompareController.h"
#include "Containers/Ticker.h"
#include "ISourceControlModule.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlProvider.h"
#include "LoreSourceControlRevisionUtils.h"
#include "LoreSourceControlSchema.h"
#include "LoreSourceControlTasks.h"
#include "LoreSourceControlUtils.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "SourceControlOperations.h"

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

		TSharedRef<FLoreGetSnapshotFileList> Operation = ISourceControlOperation::Create<FLoreGetSnapshotFileList>();
		Operation->SetTargetSnapshot(FString(RevisionIds.Last()));
		Operation->SetTargetMetadataRequested(true);

		bFilesListing = true;
		FLoreSourceControlModule::Get().GetProvider().Execute(Operation, TArray<FString>{ RepositoryRoot }, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateSPLambda(this,
				[this](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
				{
					bFilesListing = false;
					bFilesListed = true;

					if (InResult == ECommandResult::Succeeded)
					{
						// One item per file, with one revision per compared revision, before their metadata is fetched
						const TArray<FLoreSourceControlAssetRef>& Assets = StaticCastSharedRef<FLoreGetSnapshotFileList>(InOperation)->GetAssetsList();
						Items.Reserve(Assets.Num());
						for (const FLoreSourceControlAssetRef& Asset : Assets)
						{
							TSharedPtr<FLoreSourceControlConflictData> Data = MakeShared<FLoreSourceControlConflictData>();
							Data->FileName = FPaths::Combine(RepositoryRoot, Asset->FilePath);
							Data->bMergeable = LoreSourceControlHelpers::IsFileMergeable(Data->FileName);
							Data->Revisions.SetNum(RevisionIds.Num());

							for (int32 Index = 0; Index < RevisionIds.Num(); ++Index)
							{
								FLoreSourceControlConflictData::FRevision& Revision = Data->Revisions[Index];
								Revision.RevisionId = RevisionIds[Index];
								Revision.RevisionFileName = LoreSourceControlUtils::GetRevisionFilePath(Data->FileName, RevisionIds[Index]);
								Revision.AssetName = Asset->AssetName;
								Revision.AssetClass = Asset->AssetClass;
							}

							// An added file has no other revision, a removed one has no current revision
							Data->Revisions[0].bDeleted = Asset->SnapshotState == TEXT("add");
							Data->Revisions.Last().bDeleted = Asset->SnapshotState == TEXT("removed");

							Items.Add(MoveTemp(Data));
						}
					}
					else
					{
						UE_LOGF(LogSourceControl, Warning, "Failed to list the files of revision %ls.", *RevisionIds.Last());
					}

					OnItemsChanged.Broadcast(Items);
				}
			)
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
		return Data.IsValid() && LoreSourceControlRevisionUtils::Diff(File, Data->Revisions);
	}

	virtual bool DiffVisualStudioCode(const FString& File) override
	{
		if (!FLoreSourceControlModule::Get().OnDiffFile().IsBound())
		{
			return false;
		}

		const TSharedPtr<FLoreSourceControlConflictData> Data = ExtractFiles(File);
		return Data.IsValid() && FLoreSourceControlModule::Get().OnDiffFile().Execute(
			File, Data->Revisions[0].RevisionFileName, Data->Revisions.Last().RevisionFileName
		);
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
	/** Extracts the file at every compared revision, or returns null when it is missing from any of them */
	TSharedPtr<FLoreSourceControlConflictData> ExtractFiles(const FString& File) const
	{
		const TSharedPtr<FLoreSourceControlConflictData>* Data = Items.FindByPredicate([&File](const TSharedPtr<FLoreSourceControlConflictData>& Item) { return Item->FileName == File; });
		if (Data == nullptr || (*Data)->Revisions.ContainsByPredicate([](const FLoreSourceControlConflictData::FRevision& Revision) { return Revision.bDeleted; }))
		{
			return nullptr;
		}

		// Fetched on demand, as most files of a large revision are never diffed
		for (const FString& RevisionId : RevisionIds)
		{
			auto GetFilePath = [&RevisionId] (const FString& InFile) { return LoreSourceControlUtils::GetRevisionFilePath(InFile, RevisionId); };

			TArray<FString> Messages;
			TArray<FString> Warnings;
			TArray<FString> Errors;
			LoreSourceControlRevisionUtils::ExtractFiledata(RepositoryRoot, { File }, RevisionId, GetFilePath, Messages, Warnings, Errors);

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

	/** One per file changed by the revision */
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
