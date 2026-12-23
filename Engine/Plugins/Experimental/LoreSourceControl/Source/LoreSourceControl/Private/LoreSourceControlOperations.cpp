// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlOperations.h"
#include "LoreSourceControlPersonalBranch.h"
#include "LoreSourceControlCached.h"
#include "LoreSourceControlUtils.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlAPITransient.h"
#include "LoreSourceControlBranchExplorerController.h"
#include "LoreSourceControlBranchHistoryController.h"
#include "LoreSourceControlPrivateOperations.h"
#include "LoreSourceControlPublicOperations.h"
#include "LoreSourceControlChangelist.h"
#include "LoreSourceControlMarkers.h"
#include "LoreSourceControlRevision.h"
#include "LoreSourceControlRevisionUtils.h"
#include "LoreSourceControlMetadata.h"
#include "LoreSourceControlCommand.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlSchema.h"
#include "LoreSourceControlState.h"
#include "LoreSourceControlCVars.h"
#include "LoreSourceControlTEDS.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Async/ParallelFor.h"
#include "Containers/Ticker.h"
#include "Engine/Level.h"
#include "FileUtilities/ZipArchiveWriter.h"
#include "Modules/ModuleManager.h"
#include "Misc/App.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageName.h"
#include "Memory/SharedBuffer.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/PathViews.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/FileManager.h"
#include "ISourceControlModule.h"
#include "PlatformHttp.h"
#include "SourceControlOperations.h"
#include "SourceControlProviders.h"
#include "SQLiteDatabase.h"
#include "Tasks/Task.h"

#define LOCTEXT_NAMESPACE "LoreSourceControl"


/// <summary>
/// Compares if InStateB is newer than InStateA.
/// </summary>
/// <param name="InStateA"></param>
/// <param name="InStateB"></param>
/// <returns></returns>
static bool IsStateNewer(const FLoreSourceControlState& InStateA, const FLoreSourceControlState& InStateB)
{
	return InStateB.TimeStamp > InStateA.TimeStamp;
}



/// <summary>
/// Compares if two LoreSourceControlStates are equal.
/// </summary>
/// <param name="InStateA"></param>
/// <param name="InStateB"></param>
/// <returns></returns>
static bool IsStateEqual(const FLoreSourceControlState& InStateA, const FLoreSourceControlState& InStateB)
{
	if (InStateA.State != InStateB.State ||
		InStateA.ConflictState != InStateB.ConflictState ||
		InStateA.ResolveState != InStateB.ResolveState)
	{
		return false;
	}

	if (InStateA.bAtHead != InStateB.bAtHead ||
		InStateA.bLocked != InStateB.bLocked ||
		InStateA.bLockedByOther != InStateB.bLockedByOther ||
		InStateA.bExclusive != InStateB.bExclusive ||
		InStateA.bMergeable != InStateB.bMergeable ||
		InStateA.bMerged != InStateB.bMerged)
	{
		return false;
	}

	if (InStateA.OtherUserLocked != InStateB.OtherUserLocked ||
		InStateA.OtherUserLockedId != InStateB.OtherUserLockedId)
	{
		return false;
	}

	return true;
}



static void UpdateEditorDataStorage(const TArray<FLoreSourceControlState>& InStates)
{
	LoreSourceControlTEDS::UpdateEditorDataStorage(InStates);
}



static void UpdateProviderCaches(const TArray<FLoreSourceControlState>& InStates)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UpdateProviderCaches);

	TArray<FString> ConflictsNone;
	TArray<FString> ConflictsRemaining;
	TArray<FString> ConflictsUpcoming;
	ConflictsNone.Reserve(InStates.Num());
	ConflictsRemaining.Reserve(InStates.Num());
	ConflictsUpcoming.Reserve(InStates.Num());

	TArray<FString> SavesModifications;
	TArray<FString> SavesNoModifications;
	SavesModifications.Reserve(InStates.Num());
	SavesNoModifications.Reserve(InStates.Num());

	for (const auto& InState : InStates)
	{
		if (InState.IsModified() || InState.IsDeleted() || InState.IsAdded())
		{
			SavesModifications.Add(InState.GetFilename());
		}
		else
		{
			SavesNoModifications.Add(InState.GetFilename());
		}

		if (InState.IsConflicted())
		{
			ConflictsRemaining.Add(InState.GetFilename());
			continue;
		}

		if (!InState.IsCurrent())
		{
			if (InState.IsModified() || InState.IsDeleted() || InState.IsAdded() || InState.IsCheckedOut())
			{
				ConflictsUpcoming.Add(InState.GetFilename());
				continue;
			}
		}

		ConflictsNone.Add(InState.GetFilename());
		continue;
	}

	FLoreSourceControlModule::Get().GetProvider().UpdateConflictsCache(
		ConflictsNone, ConflictsRemaining, ConflictsUpcoming
	);

	FLoreSourceControlModule::Get().GetProvider().UpdateSavesCache(
		SavesModifications, SavesNoModifications
	);
}



static bool UpdateCachedStates(const TArray<FLoreSourceControlState>& InStates, bool bClearHistory = false)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UpdateCachedStates);

	bool bUpdated = false;

	if (InStates.Num() > 0)
	{
		FScopedSlowTask SlowTask(1.f, LOCTEXT("UpdateStates", "Updating Revision Control Cache..."));
		SlowTask.ForceRefresh();

		FLoreSourceControlProvider& Provider = FLoreSourceControlModule::Get().GetProvider();

		// InState.bHasLockStatus guards the locked aspect of the state [bLocked, bLockedByOther...]
		// InState.bHasHeadStatus guards bAtHead.
		// Neither is always sent with the raw data. MergedStates is a copy of the merged/cached
		// state to properly reflect those aspects of the state and is passed to downstream consumer.
		//
		TArray<FLoreSourceControlState> MergedStates;
		MergedStates.Reserve(InStates.Num());

		for (const auto& InState : InStates)
		{
			TSharedRef<FLoreSourceControlState, ESPMode::ThreadSafe> State = Provider.GetStateInternal(InState.Filename);
			if (!IsStateEqual(*State, InState) && IsStateNewer(*State, InState))
			{
				State->TimeStamp = InState.TimeStamp;
				State->State = InState.State;
				State->ConflictState = InState.ConflictState;
				State->ResolveState = InState.ResolveState;
				State->bAtHead = (InState.bHasHeadStatus) ? InState.bAtHead : State->bAtHead;
				State->bLocked = (InState.bHasLockStatus) ? InState.bLocked : State->bLocked;
				State->bLockedByOther = (InState.bHasLockStatus) ? InState.bLockedByOther : State->bLockedByOther;
				State->bExclusive = InState.bExclusive;
				State->bMergeable = InState.bMergeable;
				State->bMerged = InState.bMerged;
				State->OtherUserLocked = (InState.bHasLockStatus) ? InState.OtherUserLocked : State->OtherUserLocked;
				State->OtherUserLockedId = (InState.bHasLockStatus) ? InState.OtherUserLockedId : State->OtherUserLockedId;
				State->bHasLockStatus = false; // Should always remain 'false' in cache.
				State->bHasHeadStatus = false; // Should always remain 'false' in cache.
				bUpdated = true;
			}
			if (InState.History.Num() > 0 && InState.History.Num() != State->History.Num())
			{
				State->TimeStamp = InState.TimeStamp;
				State->History = InState.History;
				bUpdated = true;
			}
			if (State->History.Num() > 0 && bClearHistory)
			{
				State->TimeStamp = InState.TimeStamp;
				State->History.Empty();
				bUpdated = true;
			}

			MergedStates.Add(*State);

			// By construction, mergedStates carries the locked and head information, so forcing both flags to true.
			MergedStates.Last().bHasLockStatus = true;
			MergedStates.Last().bHasHeadStatus = true;
		}

		UpdateEditorDataStorage(MergedStates);

		UpdateProviderCaches(MergedStates);
	}

	return bUpdated;
}



static void UpdateAssetRegistry(const TArray<FLoreSourceControlState>& InStates)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UpdateAssetRegistry);

	if (InStates.Num() > 0)
	{
		FScopedSlowTask SlowTask(1.f, LOCTEXT("UpdateAssetRegistry", "Updating Asset Registry..."));
		SlowTask.ForceRefresh();

	#if LORE_ANALYTICS
		const double TimeStarted = FPlatformTime::Seconds();
	#endif

		{
			TArray<FString> FilenamesDeleted;
			TArray<FString> FilenamesOther;
			FilenamesDeleted.Reserve(InStates.Num());
			FilenamesOther.Reserve(InStates.Num());

			for (const FLoreSourceControlState& State : InStates)
			{
				const FString& Filename = State.GetFilename();

				FString PackageName;
				if (FPackageName::TryConvertFilenameToLongPackageName(Filename, PackageName))
				{
					switch (State.State)
					{
					case ELoreState::Unknown:
					case ELoreState::Deleted:
						FilenamesDeleted.Add(Filename);
						break;
					default:
						FilenamesOther.Add(Filename);
						break;
					}
					
				}
			}

			// Rescanning deleted files keeps their folders cached, so collect those folders that are gone from disk, up to the mount point.
			TSet<FString> PackagePathsDeleted;
			if (FilenamesDeleted.Num() > 0)
			{
				// Collect directories.
				TSet<FString> DirectoriesDeleted;
				if (FilenamesDeleted.Num() > 0)
				{
					for (const FString& FilenameDeleted : FilenamesDeleted)
					{
						DirectoriesDeleted.Add(FPaths::GetPath(FilenameDeleted));
					}
				}

				// Walk directory chain upwards, collecting paths that are gone.
				for (const FString& DirectoryDeleted : DirectoriesDeleted)
				{
					FString Directory = DirectoryDeleted;
					while (!FPaths::DirectoryExists(Directory))
					{
						// The trailing slash converts the last segment as a directory, rather than as a filename with an extension to strip.
						FString PackagePath;
						if (!FPackageName::TryConvertFilenameToLongPackageName(Directory / TEXT(""), PackagePath))
						{
							break;
						}

						// A mount point such as '/Game' has no parent path, and is never removed.
						PackagePath.RemoveFromEnd(TEXT("/"));
						if (FPackageName::GetLongPackagePathView(PackagePath).IsEmpty())
						{
							break;
						}

						// The parent paths of a path already collected were collected along with it.
						if (PackagePathsDeleted.Contains(PackagePath))
						{
							break;
						}

						// A deleted directory was found - store its package path.
						PackagePathsDeleted.Add(MoveTemp(PackagePath));

						// Iterate.
						Directory = FPaths::GetPath(Directory);
					}
				}
			}

			if (FAssetRegistryModule* AssetRegistryModule = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
			{
				if (FilenamesDeleted.Num() > 0)
				{
					AssetRegistryModule->Get().ScanModifiedAssetFiles(FilenamesDeleted);
				}
				if (FilenamesOther.Num() > 0)
				{
					AssetRegistryModule->Get().ScanModifiedAssetFiles(FilenamesOther);
				}
				if (PackagePathsDeleted.Num() > 0)
				{
					for (const FString& PackagePath : PackagePathsDeleted)
					{
						AssetRegistryModule->Get().RemovePath(PackagePath);
					}
				}
			}
		}

	#if LORE_ANALYTICS
		const double TimeTaken = FPlatformTime::Seconds() - TimeStarted;
	#endif

	#if LORE_ANALYTICS
		UE_CLOGF(TimeTaken > 1.f, LogSourceControl, Log, "UpdateAssetRegistry on %d file(s) took %.2fs.", InStates.Num(), TimeTaken);
	#endif
	}
}



static TArray<FLoreSourceControlState> FilterIgnoredStates(const TArray<FLoreSourceControlState>& InStates)
{
	TArray<FLoreSourceControlState> FilteredStates;
	FilteredStates.Reserve(InStates.Num());

	for (const auto& InState : InStates)
	{
		if (!InState.IsIgnored())
		{
			FilteredStates.Emplace(InState);
		}
	}

	return FilteredStates;
}



static TArray<FLoreSourceControlState> FilterUnchangedStates(const TArray<FLoreSourceControlState>& InStates)
{
	TArray<FLoreSourceControlState> FilteredStates;
	FilteredStates.Reserve(InStates.Num());

	for (const auto& InState : InStates)
	{
		if (InState.IsAdded() || InState.IsDeleted() || InState.IsModified() || InState.IsConflicted())
		{
			FilteredStates.Emplace(InState);
		}
	}

	return FilteredStates;
}



static TArray<FLoreSourceControlState> CastStates(const TArray<FSourceControlStateRef>& InStates)
{
	TArray<FLoreSourceControlState> CastedStates;
	CastedStates.Reserve(InStates.Num());

	for (const auto& InState : InStates)
	{
		TSharedRef<FLoreSourceControlState, ESPMode::ThreadSafe> State = StaticCastSharedRef<FLoreSourceControlState>(InState);

		CastedStates.Emplace(*State);
	}

	return CastedStates;
}



// Splits a Perforce-style 'File#Revision' or 'File@Revision' into its parts, leaving the outputs untouched for plain paths.
// Lore has no per-file revisions, so both name the file at a revision of the branch, as '@' does in Perforce.
static void ExtractRevisionId(const FString& InFile, FString& OutFile, FString& OutRevision)
{
	int32 IndexHash = INDEX_NONE;
	int32 IndexAt = INDEX_NONE;
	InFile.FindLastChar(TEXT('#'), IndexHash);
	InFile.FindLastChar(TEXT('@'), IndexAt);
	const int32 SeparatorIndex = FMath::Max(IndexHash, IndexAt);
	if (SeparatorIndex == INDEX_NONE || SeparatorIndex == InFile.Len() - 1)
	{
		return;
	}

	const FStringView File = FStringView(InFile).Left(SeparatorIndex);
	const FStringView Revision = FStringView(InFile).RightChop(SeparatorIndex + 1);

	// Lore allows '#' and '@' in names, so only a suffix after a full filename and without a directory is a revision (eg: Foo.uasset#abc123, not Foo#1.uasset, Icon@2x.png or D:/a@b/Foo.uasset).
	int32 DirectorySeparatorIndex = INDEX_NONE;
	if (FPathViews::GetExtension(File).IsEmpty() || Revision.FindChar(TEXT('/'), DirectorySeparatorIndex) || Revision.FindChar(TEXT('\\'), DirectorySeparatorIndex))
	{
		return;
	}

	OutFile = File;
	OutRevision = Revision;
}



static bool ExtractMergeIds(const FString& InRepositoryRoot, FString& OutRevisionIdMine, FString& OutRevisionIdTheirs)
{
	const FString RevisionIdCurrent = LoreSourceControlCached::GetCurrentRevisionId(InRepositoryRoot);
	const FString RevisionIdMerged = LoreSourceControlCached::GetMergedRevisionId(InRepositoryRoot);
	if (RevisionIdCurrent.IsEmpty() || RevisionIdMerged.IsEmpty())
	{
		return false;
	}
	else
	{
		OutRevisionIdMine = RevisionIdCurrent;
		OutRevisionIdTheirs = RevisionIdMerged;
		return true;
	}
}



static void ExtractMergeableFiles(const FString& InRepositoryRoot, const TArray<FString>& InFiles, TArray<FString>& OutBinaryFiles, TArray<FString>& OutMergeableFiles)
{
	OutBinaryFiles.Reserve(InFiles.Num());
	OutMergeableFiles.Reserve(InFiles.Num());

	for (const FString& File : InFiles)
	{
		bool bMergeable = LoreSourceControlHelpers::IsFileMergeable(File);
		if (bMergeable)
		{
			OutMergeableFiles.Emplace(File);
		}
		else
		{
			OutBinaryFiles.Emplace(File);
		}
	}
}



static void ExtractMergeFiledataMergeable(const FString& InRepositoryRoot, const TArray<FString>& InFiles, const FString& InRevisionMine, const FString& InRevisionTheirs, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors)
{
	UE_LOGF(LogSourceControl, Verbose, "Extracting <mergeable> filedata.");

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

	const int32 NumFiles = InFiles.Num();
	TArray<TArray<FString>> PerFileMessages;
	TArray<TArray<FString>> PerFileWarnings;
	TArray<TArray<FString>> PerFileErrors;
	PerFileMessages.SetNum(NumFiles);
	PerFileWarnings.SetNum(NumFiles);
	PerFileErrors.SetNum(NumFiles);

	ParallelFor(NumFiles,
		[&InRepositoryRoot, &InFiles, &InRevisionMine, &InRevisionTheirs, &PlatformFile, &PerFileMessages, &PerFileWarnings, &PerFileErrors] (int32 Index)
		{
			const FString& FileName = InFiles[Index];
			const FString BaseFileDst = LoreSourceControlUtils::GetConflictFilePathBase(FileName);
			const FString MineFileDst = LoreSourceControlUtils::GetConflictFilePathMine(FileName);
			const FString TheirsFileDst = LoreSourceControlUtils::GetConflictFilePathTheirs(FileName);

			if (!FPaths::FileExists(BaseFileDst))
			{
				PlatformFile.CreateDirectoryTree(*FPaths::GetPath(BaseFileDst));

				const FString BaseFileUrc = FileName + TEXT("~base");
				if (FPaths::FileExists(BaseFileUrc))
				{
					if (!PlatformFile.CopyFile(*BaseFileDst, *BaseFileUrc))
					{
						UE_LOGF(LogSourceControl, Warning, "Could not copy <base> filedata for pending merge conflict.");
					}
				}
				else
				{
					// The <base> version need not exist if the file was introduced on both branches separately.
					// In this scenario, we write an empty file in the location so the 3-way merge still works.
					FFileHelper::SaveStringToFile(TEXT(""), *BaseFileDst);
				}
			}
			if (!FPaths::FileExists(MineFileDst))
			{
				PlatformFile.CreateDirectoryTree(*FPaths::GetPath(MineFileDst));

				const FString MineFileUrc = FileName + TEXT("~mine");
				if (FPaths::FileExists(MineFileUrc))
				{
					if (!PlatformFile.CopyFile(*MineFileDst, *MineFileUrc))
					{
						UE_LOGF(LogSourceControl, Warning, "Could not copy <mine> filedata for pending merge conflict.");
					}
				}
				else
				{
					// Even for <automerged> conflicts (which have the <base>/<mine>/<theirs> versions removed from disk), we want to show the 3-way merge to the user, so download the <mine> file ourselves.
					LoreSourceControlAPI::RunFileWriteByPath(InRepositoryRoot, InRevisionMine, FileName, MineFileDst, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index]);
				}
			}
			if (!FPaths::FileExists(TheirsFileDst))
			{
				PlatformFile.CreateDirectoryTree(*FPaths::GetPath(TheirsFileDst));

				const FString TheirsFileUrc = FileName + TEXT("~theirs");
				if (FPaths::FileExists(TheirsFileUrc))
				{
					if (!PlatformFile.CopyFile(*TheirsFileDst, *TheirsFileUrc))
					{
						UE_LOGF(LogSourceControl, Warning, "Could not copy <theirs> filedata for pending merge conflict.");
					}
				}
				else
				{
					// Even for <automerged> conflicts (which have the <base>/<mine>/<theirs> versions removed from disk), we want to show the 3-way merge to the user, so download the <theirs> file ourselves.
					LoreSourceControlAPI::RunFileWriteByPath(InRepositoryRoot, InRevisionTheirs, FileName, TheirsFileDst, PerFileMessages[Index], PerFileWarnings[Index], PerFileErrors[Index]);
				}
			}
		}
	);

	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		OutMessages.Append(MoveTemp(PerFileMessages[Index]));
		OutWarnings.Append(MoveTemp(PerFileWarnings[Index]));
		OutErrors.Append(MoveTemp(PerFileErrors[Index]));
	}
}



static bool ExtractMergeConflictData(const FString& InRepositoryRoot, const TArray<FLoreSourceControlState>& InStates, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ExtractMergeConflictData);

	TArray<FString> Conflicts;
	for (const auto& State : InStates)
	{
		if (State.IsConflicted())
		{
			Conflicts.Add(State.GetFilename());
		}
	}

	if (Conflicts.Num() > 0)
	{
		const double TimeStarted = FPlatformTime::Seconds();

		FString RevisionIdMine;
		FString RevisionIdTheirs;
		if (ExtractMergeIds(InRepositoryRoot, RevisionIdMine, RevisionIdTheirs))
		{
			TArray<FString> BinaryFiles;
			TArray<FString> MergeableFiles;
			ExtractMergeableFiles(InRepositoryRoot, Conflicts, BinaryFiles, MergeableFiles);

			if (MergeableFiles.Num() >  0)
			{
				ExtractMergeFiledataMergeable(InRepositoryRoot, MergeableFiles, RevisionIdMine, RevisionIdTheirs, OutMessages, OutWarnings, OutErrors);

				LoreSourceControlRevisionUtils::ExtractMetadata(InRepositoryRoot, MergeableFiles, RevisionIdMine, LoreSourceControlUtils::GetConflictMetadataPathMine, LoreSourceControlUtils::GetConflictThumbnailPathMine, OutMessages, OutWarnings, OutErrors);
				LoreSourceControlRevisionUtils::ExtractMetadata(InRepositoryRoot, MergeableFiles, RevisionIdTheirs, LoreSourceControlUtils::GetConflictMetadataPathTheirs, LoreSourceControlUtils::GetConflictThumbnailPathTheirs, OutMessages, OutWarnings, OutErrors);
			}
			
			if (BinaryFiles.Num() > 0)
			{
				LoreSourceControlRevisionUtils::ExtractFiledata(InRepositoryRoot, BinaryFiles, RevisionIdMine, LoreSourceControlUtils::GetConflictFilePathMine, OutMessages, OutWarnings, OutErrors);
				LoreSourceControlRevisionUtils::ExtractFiledata(InRepositoryRoot, BinaryFiles, RevisionIdTheirs, LoreSourceControlUtils::GetConflictFilePathTheirs, OutMessages, OutWarnings, OutErrors);

				LoreSourceControlRevisionUtils::ExtractMetadata(InRepositoryRoot, BinaryFiles, RevisionIdMine, LoreSourceControlUtils::GetConflictMetadataPathMine, LoreSourceControlUtils::GetConflictThumbnailPathMine, OutMessages, OutWarnings, OutErrors);
				LoreSourceControlRevisionUtils::ExtractMetadata(InRepositoryRoot, BinaryFiles, RevisionIdTheirs, LoreSourceControlUtils::GetConflictMetadataPathTheirs, LoreSourceControlUtils::GetConflictThumbnailPathTheirs, OutMessages, OutWarnings, OutErrors);
			}
		}
		
		const double TimeTaken = FPlatformTime::Seconds() - TimeStarted;

		UE_CLOGF(TimeTaken > 1.f, LogSourceControl, Log, "ExtractMergeConflictData on %d file(s) took %.2fs.", Conflicts.Num(), TimeTaken);
	}

	return (Conflicts.Num() > 0);
}



static bool ExtractMergeConflictData(const FString& InRepositoryRoot, const TArray<FLoreSourceControlState>& InStates)
{
	// Output of these API calls goes into the void by default as some of them are expected to fail.
	// For example: attempting to write a file on a revision where it's deleted.
	TArray<FString> DummyMessages;
	TArray<FString> DummyWarnings;
	TArray<FString> DummyErrors;

	return ExtractMergeConflictData(InRepositoryRoot, InStates, DummyMessages, DummyWarnings, DummyErrors);
}



static void CleanupMergeConflictData(const FString& InRepositoryRoot)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(CleanupMergeConflictData);

	const FString ConflictMetadataRoot = LoreSourceControlUtils::FindConflictMetadataRoot(InRepositoryRoot);
	if (!ConflictMetadataRoot.IsEmpty())
	{
		IFileManager::Get().DeleteDirectory(*ConflictMetadataRoot, false /*RequireExists*/, true /*Tree*/);
	}

	const FString ConflictThumbnailRoot = LoreSourceControlUtils::FindConflictThumbnailRoot(InRepositoryRoot);
	if (!ConflictThumbnailRoot.IsEmpty())
	{
		IFileManager::Get().DeleteDirectory(*ConflictThumbnailRoot, false /*RequireExists*/, true /*Tree*/);
	}

	const FString ConflictFileRoot = LoreSourceControlUtils::FindConflictFileRoot(InRepositoryRoot);
	if (!ConflictFileRoot.IsEmpty())
	{
		IFileManager::Get().DeleteDirectory(*ConflictFileRoot, false /*RequireExists*/, true /*Tree*/);
	}
}



static TArray<FString> DefaultStatusParameters(const FString& InRepositoryRoot, uint64 InRevisionNumber = 0)
{
	TArray<FString> Parameters;
	Parameters.Add(TEXT("--scan"));

	const FString CurrentRevisionId = LoreSourceControlCached::GetCurrentRevisionId(InRepositoryRoot);
	const uint64  CurrentRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CurrentRevisionId);

	const bool bInitialSnapshotCreated = (CurrentRevisionNumber != InRevisionNumber);
	if (!bInitialSnapshotCreated)
	{
		Parameters.Add(TEXT("--skip-lock-status"));
		Parameters.Add(TEXT("--skip-head-status"));
	}

	// The remote heads are refreshed by branch info, which follows the push notifications, so the status can stay local.
	Parameters.Add(TEXT("--local"));

	return Parameters;
}

/** Refreshes the branch cache from the local store, and from the remote too while remote branches are enabled. */
static TArray<FString> DefaultBranchListParameters()
{
	return LoreSourceControlCVars::CVarLoreRevisionControlRemoteBranchesEnable.GetValueOnAnyThread()
		? TArray<FString>{ TEXT("--update-cache"), TEXT("--local"), TEXT("--remote") }
		: TArray<FString>{ TEXT("--update-cache"), TEXT("--local") };
}

/**
 * Checks that every file of the repository is conflicted, before ResolveMine or ResolveTheirs hand them to Lore, which accepts files that are not.
 * Files already resolved within the merge in progress still count as conflicted until the resolution is completed.
 * Adds an error for each file that is refused.
 * @return True when every file is conflicted.
 */
static bool ValidateFilesConflicted(const FRepositoryInputContext& InContext, FRepositoryOutputContextDefault& OutContext)
{
	if (LoreSourceControlCached::GetMergedRevisionId(InContext.RepositoryRoot).IsEmpty())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("FResolveMineTheirs_NoConflicts", "There are no conflicts to resolve.").ToString());
		return false;
	}

	TArray<FString> Parameters = DefaultStatusParameters(InContext.RepositoryRoot);
	Parameters.Add(TEXT("--skip-lock-status"));

	TArray<FLoreSourceControlState> States;
	if (!LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, States))
	{
		return false;
	}

	bool bAllConflicted = true;
	for (const FLoreSourceControlState& State : States)
	{
		if (State.IsConflicted())
		{
			continue;
		}

		FString RelativePath = State.GetFilename();
		FPaths::MakePathRelativeTo(RelativePath, *InContext.RepositoryRoot);

		OutContext.ErrorMessages.Add(
			FText::Format(LOCTEXT("FResolveMineTheirs_NotConflicted", "'{0}' is not conflicted; there is nothing to resolve."), FText::FromString(RelativePath)).ToString()
		);
		bAllConflicted = false;
	}

	return bAllConflicted;
}

static const FString UrcIgnoreContent = TEXT(R"(
# Exclude files and directories from being tracked.
# https://learn.microsoft.com/en-us/dotnet/core/extensions/file-globbing
Binaries
DerivedDataCache
Intermediate
Saved
.vscode
.vs
.git
**/Desktop.ini
**/*.VC.db
**/*.opensdf
**/*.opendb
**/*.sdf
**/*.sln
**/*.suo
**/*.xcodeproj
**/*.xcworkspace
**/*.code-workspace

# Source Asset Extensions.
# Remove these if you want to have your source assets tracked as well.
**/*.psd
**/*.ai
**/*.indd
**/*.prproj
**/*.aep
**/*.aif
**/*.iff
**/*.m3u
**/*.m4a
**/*.mid
**/*.mp3
**/*.mpa
**/*.ra
**/*.wav
**/*.wma
**/*.ogg
**/*.flac
**/*.jpg
**/*.jpeg
**/*.jpe
**/*.jif
**/*.jfif
**/*.jfi
**/*.jp2
**/*.j2k
**/*.jpf
**/*.jpx
**/*.jpm
**/*.mj2
**/*.jxr
**/*.hdp
**/*.wdp
**/*.gif
**/*.raw
**/*.webp
**/*.apng
# Only ignore png files in Content directory, pngs in other locations like Resources should be included (eg project icon)
**/Content/**/*.png
**/*.mng
**/*.tiff
**/*.tif
**/*.svg
**/*.svgz
**/*.pdf
**/*.xbm
**/*.bmp
**/*.dib
**/*.ico
**/*.3dm
**/*.max
**/*.fbx
**/*.obj
**/*.mtl
**/*.ma
**/*.mb
**/*.blend
**/*.dae
**/*.mx
**/*.abc
**/*.exr
)");

static uint64 MaxErrorsPerOperation = 10;

namespace LoreSourceControlOperationsUtils
{

void ProcessCheckedOutOther(
	const FString& InRepositoryRoot,
	const TArray<FLoreSourceControlState>& InStates,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	TArray<FString>& OutFiles)
{
	OutFiles.Reserve(InStates.Num());
	for (const FLoreSourceControlState& State : InStates)
	{
		FString Username;
		if (State.IsCheckedOutOther(&Username))
		{
			if (OutErrors.Num() < MaxErrorsPerOperation)
			{
				FString RelativePath = State.GetFilename();
				FPaths::MakePathRelativeTo(RelativePath, *InRepositoryRoot);

				FFormatNamedArguments Args;
				Args.Add(TEXT("File"), FText::FromString(RelativePath));

				FText Error;
				if (Username.Len() > 0)
				{
					Args.Add(TEXT("Owner"), FText::FromString(Username));
					Error = FText::Format(
						LOCTEXT("LoreCannotPromoteFileLockedByOther", "File '{File}' is checked out by {Owner}."), Args
					);
				}
				else
				{
					Error = FText::Format(
						LOCTEXT("LoreCannotPromoteFileLockedByUnknownOther", "File '{File}' is checked out by other user."), Args
					);
				}

				OutErrors.Add(Error.ToString());
			}

			OutFiles.Emplace(State.GetFilename());
		}
	}
}

bool IsRevisionOnRepository(
	const FString& InRepositoryRoot,
	const FString& InRevision,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	FString* OutRevisionId = nullptr)
{
	TArray<FString> Messages;
	TArray<FString> Warnings;
	TArray<FString> Errors;
	FLoreSourceControlSnapshotPtr Revision;
	if (LoreSourceControlAPI::RunRevisionInfo(InRepositoryRoot, InRevision, TArray<FString>(), Messages, Warnings, Errors, Revision))
	{
		if (OutRevisionId)
	{
			*OutRevisionId = Revision->Id;
		}
		OutMessages.Append(Messages);
		OutWarnings.Append(Warnings);
		OutErrors.Append(Errors);
		return true;
	}
	else
	{
		bool bNotFound = false;
		for (const FString& Error : Errors)
		{
			if (Error.Contains(TEXT("Not found")))
			{
				bNotFound = true;
				break;
			}
		}

		if (bNotFound)
		{
			// Return without bubbling up errors.
			return false;
		}
		else
		{
			OutMessages.Append(Messages);
			OutWarnings.Append(Warnings);
			OutErrors.Append(Errors);
			return false;
		}
	}
}

bool IsRevisionOnBranch(
	const FString& InRepositoryRoot,
	const FString& InRevision,
	const FString& InBranchId)
{
	const FString BranchId = InBranchId;
	const FString RevisionBranchId = LoreSourceControlCached::GetBranchIdFromRevision(InRepositoryRoot, InRevision, /*bUpdateCache*/true);
	return BranchId == RevisionBranchId;
}

// Resolves the revision specifier to sync to (eg: an id, '@6' or '<branch>@6') into the id of the revision it names.
// On a personal branch a revision number given without a branch (eg: '6' or '@6') only ever names a revision of the personal branch.
// LoreLib takes it on the current branch, whose numbers continue from its branch point: a number up to the branch point
// names a revision of the parent branch, which has to be asked for with its branch (eg: '<parent branch>@6') or by its id.
// What the named revision allows is then up to IsRevisionSyncable.
bool ResolveSyncRevision(
	const FString& InRepositoryRoot,
	const FString& InRevision,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	FString& OutRevisionId)
{
	const int32 NumErrors = OutErrors.Num();
	const bool bIsFound = IsRevisionOnRepository(InRepositoryRoot, InRevision, OutMessages, OutWarnings, OutErrors, &OutRevisionId);
	if (OutErrors.Num() != NumErrors || !LoreSourceControlPersonalBranch::IsActive(InRepositoryRoot))
	{
		return bIsFound;
	}

	const FString Number = InRevision.RightChop(InRevision.StartsWith(TEXT("@")) ? 1 : 0);
	bool bIsRevisionNumber = Number.Len() > 0 && Number.Len() != 64;
	for (const TCHAR Char : Number)
	{
		bIsRevisionNumber = bIsRevisionNumber && FChar::IsDigit(Char);
	}
	if (!bIsRevisionNumber || (bIsFound && IsRevisionOnBranch(InRepositoryRoot, OutRevisionId, LoreSourceControlCached::GetBranchId(InRepositoryRoot))))
	{
		return bIsFound;
	}

	OutErrors.Add(FText::Format(
		LOCTEXT("SyncRevisionNotOnPersonalBranch", "Cannot sync to revision {0} because your personal branch has no such revision. To sync to a revision of '{1}', use '{1}@{0}'."),
		FText::FromString(Number),
		FText::FromString(LoreSourceControlCached::GetLocalBranchName(InRepositoryRoot))
	).ToString());
	return false;
}

// Whether the revision, given by its id and not by a specifier, can be synced to.
// A personal branch syncs to its own revisions and merges in those of its parent branch. A merge can only take the parent's
// latest revision: bInParentMustBeLatest refuses any other one, giving the reason as an error.
bool IsRevisionSyncable(
	const FString& InRepositoryRoot,
	const FString& InRevision,
	bool bInParentMustBeLatest,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors)
{
	if (LoreSourceControlPersonalBranch::IsActive(InRepositoryRoot))
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InRepositoryRoot);
		const FString ParentBranchId = LoreSourceControlCached::GetBranchParentId(InRepositoryRoot, BranchId);

		const bool bIsOnBranch = LoreSourceControlOperationsUtils::IsRevisionOnBranch(InRepositoryRoot, InRevision, BranchId);
		const bool bIsOnParent = LoreSourceControlOperationsUtils::IsRevisionOnBranch(InRepositoryRoot, InRevision, ParentBranchId);
		if (!bIsOnBranch && !bIsOnParent)
		{
			return false;
		}

		if (bIsOnParent && bInParentMustBeLatest)
		{
			// Ask the server: the remembered latest revision is only kept up to date by push notifications, which an unattended editor does not receive.
			FString ParentHeadLocal;
			FString ParentHeadRemote;
			if (!LoreSourceControlAPI::RunBranchHead(InRepositoryRoot, ParentBranchId, OutMessages, OutWarnings, OutErrors, ParentHeadLocal, ParentHeadRemote))
			{
				OutErrors.Add(LOCTEXT("SyncUnknownLatestOnPersonalBranch", "Cannot sync because the latest revision could not be determined.").ToString());
				return false;
			}
			const FString ParentHeadId = ParentHeadRemote.IsEmpty() ? ParentHeadLocal : ParentHeadRemote;

			if (InRevision != ParentHeadId)
			{
				const uint64 RequestedRevisionNumber = LoreSourceControlCached::GetRevisionNumber(InRevision);
				const uint64 SyncPointRevisionNumber = LoreSourceControlCached::GetRevisionNumber(LoreSourceControlCached::GetBranchSyncPoint(InRepositoryRoot));
				const FText ParentBranchName = FText::FromString(LoreSourceControlCached::GetBranchName(InRepositoryRoot, ParentBranchId));

				FText Error;
				if (SyncPointRevisionNumber > 0 && RequestedRevisionNumber <= SyncPointRevisionNumber)
				{
					// Merging can't rewind.
					Error = FText::Format(
						LOCTEXT("SyncOlderRevisionWithLocalChanges", "Cannot sync to revision {0} because your personal branch already includes revision {1} from '{2}'. Revert or commit your local changes, then sync again."),
						FText::AsNumber(RequestedRevisionNumber),
						FText::AsNumber(SyncPointRevisionNumber),
						ParentBranchName
					);
	}
	else
	{
					// Merging always takes the parent's latest revision.
					Error = FText::Format(
						LOCTEXT("SyncNotLatestRevisionOnPersonalBranch", "Cannot sync to revision {0} because on your personal branch only the latest revision ({1}) from '{2}' can be synced. Revert or commit your local changes, then sync again."),
						FText::AsNumber(RequestedRevisionNumber),
						FText::AsNumber(LoreSourceControlCached::GetRevisionNumber(ParentHeadId)),
						ParentBranchName
					);
				}
				OutErrors.Add(Error.ToString());
				return false;
			}
		}
	}
	else
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InRepositoryRoot);
		const FString BranchPoint = LoreSourceControlCached::GetBranchPoint(InRepositoryRoot, BranchId);

		const bool bIsOnBranch = LoreSourceControlOperationsUtils::IsRevisionOnBranch(InRepositoryRoot, InRevision, BranchId);
		const bool bIsBranchPoint = (BranchPoint == InRevision) && (BranchPoint != FString());
		if (!bIsOnBranch && !bIsBranchPoint)
		{
			return false;
		}
	}

	return true;
}

bool Clone(
	const FString& InRepositoryRoot,
	const FString& InRepositoryUrl,
	bool bInUseSharedStore,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	TSet<FString>& OutAffectedFiles)
{
	TArray<FString> DummyMessages;
	TArray<FString> DummyWarnings;
	TArray<FString> DummyErrors;

	// Safety check.
	if (InRepositoryRoot.IsEmpty())
	{
		return false;
	}

	// Does the project exist?
	if (!LoreSourceControlAPI::RunRepositoryClone(InRepositoryRoot, InRepositoryUrl, TEXT("@1"), FString(), TArray<FString>{ TEXT("--bare") }, DummyMessages, DummyWarnings, DummyErrors, OutAffectedFiles))
	{
		return false;
	}

	if (!LoreSourceControlAPI::RunRepositoryInfo(InRepositoryRoot, TArray<FString>(), DummyMessages, DummyWarnings, DummyErrors))
	{
		return false;
	}

	const FDateTime TimeStarted = FDateTime::UtcNow();

	FString RevisionToClone;
	int32   RevisionToCloneChanges = MAX_int32;

	// Find a marker that specifies the revision, which the remote may not have if it was never pushed.
	FString RevisionMarker;
	if (LoreSourceControlMarkers::Load(InRepositoryRoot, LoreSourceControlCached::GetLocalRepositoryId(InRepositoryRoot), RevisionMarker))
	{
		if (IsRevisionOnRepository(InRepositoryRoot, RevisionMarker, DummyMessages, DummyWarnings, DummyErrors))
		{
			RevisionToClone = RevisionMarker;
		}
	}

	if (RevisionToClone.IsEmpty())
	{
		// Stage and commit the current disk state as a temporary local revision so we can diff remote revisions against it.
		// Fine if any of these fail - it'll end up restoring HEAD revision.
		if (!LoreSourceControlAPI::RunFileStage(InRepositoryRoot, TArray<FString>{ TEXT("--scan") }, TArray<FString>{ TEXT(".") }, DummyMessages, DummyWarnings, DummyErrors, OutAffectedFiles))
		{
			// Not fatal.
		}
		if (!LoreSourceControlAPI::RunRevisionCommit(InRepositoryRoot, TEXT("Temp"), TArray<FString>{ TEXT("--local") }, DummyMessages, DummyWarnings, DummyErrors, OutAffectedFiles))
		{
			// Not fatal.
		}
	}

	// Find a better revision to clone by diff'ing revisions against just committed revision that represents the disk state.
	const FString CurrentRevision = LoreSourceControlCached::GetCurrentRevisionId(InRepositoryRoot);
	if (RevisionToClone.IsEmpty() && CurrentRevision.Len() > 0)
	{
		const int32 BatchSize = 256;

		FScopedSlowTask SlowTask(0.f, LOCTEXT("LoreProjectEncounteredMissingUrc", "Restoring data directory for Revision Control. This can take a while..."));
		SlowTask.Visibility = ESlowTaskVisibility::Important;
		SlowTask.ForceRefresh();
		SlowTask.MakeDialog();

		TArray<int32> RevisionChanges;
		FString       RevisionNext;
		
		bool bDone = false;
		while (!bDone)
		{
			TArray<FLoreSourceControlSnapshotRef> Revisions;
			if (!LoreSourceControlAPI::RunRevisionHistory(InRepositoryRoot, FString(), RevisionNext, BatchSize, 0, TArray<FString>{ TEXT("--remote") }, DummyMessages, DummyWarnings, DummyErrors, Revisions) || Revisions.Num() == 0)
			{
				break;
			}

			for (const FLoreSourceControlSnapshotRef& Revision : Revisions)
			{
				SlowTask.TickProgress();

				const FString& SourceRevision = Revision->Id;
				const FString& TargetRevision = CurrentRevision;

				TArray<FString> Files;
				TArray<FString> Actions;
				if (LoreSourceControlAPI::RunRevisionDiff(InRepositoryRoot, SourceRevision, TargetRevision, TArray<FString>{ TEXT("--raw") }, DummyMessages, DummyWarnings, DummyErrors, Files, Actions))
				{
					// Check if this revision is a better match.
					if (Files.Num() < RevisionToCloneChanges)
					{
						RevisionToClone = Revision->Id;
						RevisionToCloneChanges = Files.Num();
					}
					if (Files.Num() == 0)
					{
						bDone = true;
						break; // Perfect match.
					}

					// Check if we're diverging away from a match.
					RevisionChanges.Add(Files.Num());

					const int32 WindowSize = 20;
					const int32 Num = RevisionChanges.Num();
					if (Num >= WindowSize)
					{
						bool bWindowAscending = true;
						for (int32 Index = 0; Index < WindowSize - 1; ++Index)
						{
							if (RevisionChanges[Num - Index - 1] < RevisionChanges[Num - Index - 2])
							{
								bWindowAscending = false;
								break;
							}
						}

						// Is the window ascending?
						if (bWindowAscending)
						{
							// Is the window not all equal number of changes?
							if (RevisionChanges[Num - 1] > RevisionChanges[Num - WindowSize])
							{
								bDone = true;
								break; // Diverging away.
							}
						}
					}
				}
			}

			// Next batch.
			RevisionNext = Revisions.Last()->ParentIdSelf;
			bDone |= LoreSourceControlHelpers::IsEmptyOrZeros(RevisionNext); // Reached end.
		}
	}

	// Make sure no pending tasks are left running before attempting to delete the data directory.
	// Make sure no pending stores are left open before attempting to delete the data directory.
	LoreSourceControlAPI::RunRepositoryFlush(InRepositoryRoot, TArray<FString>(), DummyMessages, DummyWarnings, DummyErrors);

	const FString DataDirectoryUrc = FPaths::Combine(InRepositoryRoot, TEXT(".urc"));
	const FString DataDirectoryLore = FPaths::Combine(InRepositoryRoot, TEXT(".lore"));

	bool bDeletedDataDirectory = true;
	bDeletedDataDirectory &= FPlatformFileManager::Get().GetPlatformFile().DeleteDirectoryRecursively(*DataDirectoryUrc);
	bDeletedDataDirectory &= FPlatformFileManager::Get().GetPlatformFile().DeleteDirectoryRecursively(*DataDirectoryLore);
	if (!bDeletedDataDirectory)
	{
		UE_LOGF(LogSourceControl, Error, "Failed to restore data directory.");
		return false;
	}

	// Only the final clone goes on the shared store; the probe clone at @1 and its temporary revision would move the branch for every instance on it.
	const TArray<FString> CloneParameters = bInUseSharedStore
		? TArray<FString>{ TEXT("--bare"), TEXT("--shared-store") }
		: TArray<FString>{ TEXT("--bare") };
	if (!LoreSourceControlAPI::RunRepositoryClone(InRepositoryRoot, InRepositoryUrl, RevisionToClone, FString(), CloneParameters, OutMessages, OutWarnings, OutErrors, OutAffectedFiles))
	{
		UE_LOGF(LogSourceControl, Error, "Failed to restore data directory.");
		return false;
	}

	// The clone only brings in the restored branch; its parents can be left without a local head, which causes --local operations to fail.
	if (LoreSourceControlHelpers::CacheMinimalState(InRepositoryRoot, DummyMessages, DummyWarnings, DummyErrors))
	{
		bool bIsParent = false;

		FString BranchId = LoreSourceControlCached::GetBranchId(InRepositoryRoot);
		while (!BranchId.IsEmpty())
		{
			FLoreSourceControlBranchPtr Description;
			if (!LoreSourceControlAPI::RunBranchInfo(InRepositoryRoot, BranchId, DummyMessages, DummyWarnings, DummyErrors, Description))
			{
				UE_LOGF(LogSourceControl, Warning, "Failed to query branch '%ls' after restoring data directory.", *BranchId);
				break;
			}

			if (bIsParent)
			{
				if (Description->HeadLocal.IsEmpty() && !Description->HeadRemote.IsEmpty())
				{
					if (!LoreSourceControlAPI::RunBranchReset(InRepositoryRoot, Description->HeadRemote, Description->Id, DummyMessages, DummyWarnings, DummyErrors))
					{
						UE_LOGF(LogSourceControl, Warning, "Failed to reset branch '%ls' to revision '%ls' after restoring data directory.", *Description->Name, *Description->HeadRemote);
						break;
					}
				}
			}

			BranchId = Description->Parent;
			bIsParent = true;
		}
	}

	LoreSourceControlAPI::RunRepositoryFlush(InRepositoryRoot, TArray<FString>(), DummyMessages, DummyWarnings, DummyErrors);

	FTimespan Taken = FDateTime::UtcNow() - TimeStarted;
	UE_LOGF(LogSourceControl, Log, "Restored data directory to revision '%ls' - took %ls.", *RevisionToClone, *Taken.ToString(TEXT("%m.%s:%f")));
	return true;
}

bool CheckSharedStore(
	const FString& InRepositoryRoot,
	const FString& InRepositoryUrl,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	TSet<FString>& OutAffectedFiles)
{
	const TArray<FString> StoreErrors =
	{
		TEXT("A shared store was supposed to exist"),
		TEXT("anchor branch is missing")
	};

	const FString DataDirectory = FPaths::Combine(InRepositoryRoot, TEXT(".lore"));
	const FString DataDirectoryBackup = FPaths::Combine(InRepositoryRoot, TEXT(".lore.backup"));
	const FString DataDirectoryConfigFile = FPaths::Combine(DataDirectory, TEXT("config.toml"));

	// Check if the repository is on a shared store.
	bool bIsOnSharedStore = false;

	if (FPaths::DirectoryExists(DataDirectory))
	{
		FString Config;
		if (FFileHelper::LoadFileToString(Config, *DataDirectoryConfigFile))
		{
			bIsOnSharedStore |= Config.Replace(TEXT(" "), TEXT("")).Replace(TEXT("\t"), TEXT("")).Contains(TEXT("use_shared_store=true"));
		}
	}

	if (!bIsOnSharedStore)
	{
		return true;
	}

	// Check if the shared store is in good shape.
	TArray<FString> ProbeMessages;
	TArray<FString> ProbeWarnings;
	TArray<FString> ProbeErrors;
	TSet<FString>   ProbeFiles;
	for (int32 Index = 0; Index < 2; ++Index)
	{
		ProbeMessages.Empty();
		ProbeWarnings.Empty();
		ProbeErrors.Empty();
		ProbeFiles.Empty();

		if (LoreSourceControlAPI::RunRepositoryStatusStaged(InRepositoryRoot, ProbeMessages, ProbeWarnings, ProbeErrors, ProbeFiles))
		{
			return true;
		}

		// Ensure nothing is running before the 2nd check.
		TArray<FString> DummyMessages;
		TArray<FString> DummyWarnings;
		TArray<FString> DummyErrors;
		LoreSourceControlAPI::RunRepositoryFlush(InRepositoryRoot, TArray<FString>(), DummyMessages, DummyWarnings, DummyErrors);
	}

	// Check if a shared store error was returned.
	const bool bIsBroken = ProbeErrors.ContainsByPredicate(
		[&StoreErrors](const FString& Error)
		{
			return StoreErrors.ContainsByPredicate([&Error](const FString& StoreError) { return Error.Contains(StoreError); });
		}
	);
	if (!bIsBroken)
	{
		return true;
	}

	// Check if we can rebuild it.
	UE_LOGF(LogSourceControl, Log, "The Lore repository '%ls' cannot open its shared store in '%ls' (%ls).", *InRepositoryRoot, *LoreSourceControlUtils::GetSharedStoreDir(), *FString::Join(ProbeErrors, TEXT(" ")));

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	if (!PlatformFile.DeleteDirectoryRecursively(*DataDirectoryBackup))
	{
		UE_LOGF(LogSourceControl, Error, "Failed to delete the previous data directory backup '%ls'.", *DataDirectoryBackup);
		return false;
	}
	if (!PlatformFile.MoveFile(*DataDirectoryBackup, *DataDirectory))
	{
		UE_LOGF(LogSourceControl, Error, "Failed to back up the data directory '%ls' to '%ls'.", *DataDirectory, *DataDirectoryBackup);
		return false;
	}

	const bool bRebuilt = LoreSourceControlOperationsUtils::Clone(InRepositoryRoot, InRepositoryUrl, /*bUseSharedStore*/true, OutMessages, OutWarnings, OutErrors, OutAffectedFiles);
	if (bRebuilt)
	{
		// Delete backed up data directory.
		PlatformFile.DeleteDirectoryRecursively(*DataDirectoryBackup);
	}
	else
	{
		// Restore backed up data directory.
		TArray<FString> DummyMessages;
		TArray<FString> DummyWarnings;
		TArray<FString> DummyErrors;
		LoreSourceControlAPI::RunRepositoryFlush(InRepositoryRoot, TArray<FString>(), DummyMessages, DummyWarnings, DummyErrors);

		PlatformFile.DeleteDirectoryRecursively(*DataDirectory);
		PlatformFile.MoveFile(*DataDirectory, *DataDirectoryBackup);
	}
	return bRebuilt;
}

} // namespace LoreSourceControlOperationsUtils



FCriticalSection OpLock;

#if LORE_ANALYTICS
const FString ID_Label_Error = TEXT("Error");
const FString ID_Label_Repositories = TEXT("Repositories");
const FString ID_Label_Files_Input = TEXT("Files.Input");
const FString ID_Label_Files_Output = TEXT("Files.Output");
const FString ID_Label_History = TEXT("Label.History");
const FString ID_Label_All = TEXT("Label.All");
#endif

template <typename TOutput>
void FLoreTimedWorker<TOutput>::PreExecute(FLoreSourceControlCommand& InCommand)
{
#if LORE_ANALYTICS
	const FDateTime Start = FDateTime::UtcNow();
#endif

	BuildInputs(InCommand);

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		FRepositoryInputContext& Input = Entry.Key;
		FRepositoryOutputContext& Output = Entry.Value;

		PreExecuteRepository(Input, Output);
	}

#if LORE_ANALYTICS
	const FTimespan Taken = FDateTime::UtcNow() - Start;
	DurationPreExecute = Taken;
#endif
}

template <typename TOutput>
bool FLoreTimedWorker<TOutput>::Execute(FLoreSourceControlCommand& InCommand)
{
	using namespace LoreSourceControlProgress;

	TUniquePtr<FScopeLock> OptionalLock = CanExecuteInParallel() ? nullptr : MakeUnique<FScopeLock>(&OpLock);

	UE_LOGF(LogSourceControl, Verbose, "[%ls] <<<<<<<<<<<<<<", *GetName().ToString());

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		UE_LOGF(LogSourceControl, Verbose, "- %ls: %d file(s)", *FPaths::GetCleanFilename(Entry.Key.RepositoryRoot), Entry.Key.Files.Num());
	}

	UE_LOGF(LogSourceControl, Verbose, "[%ls] ==============", *GetName().ToString());

#if LORE_ANALYTICS
	const FDateTime Start = FDateTime::UtcNow();
#endif

	// The ProgressReceiver is only valid for synchronous SCC operations. Otherwise it's a nullptr.
	TUniquePtr<FScopedProgressFeedback> ProgressFeedback = (InCommand.ProgressReceiver != nullptr) 
		? MakeUnique<FScopedProgressFeedback>(InCommand.ProgressReceiver)
		: nullptr;

	// Prepare parallel execution.
	TArray<FRepositoryInputContext*> Inputs;
	TArray<FRepositoryOutputContext*> Outputs;
	TArray<bool> Results;

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		Inputs.Add(&Entry.Key);
		Outputs.Add(&Entry.Value);
		Results.Add(false);
	}

	const int32 NumRepositories = RepositoryContexts.Num();
	if (NumRepositories == 1)
	{
		// Perform execution on the current thread.
		// This allows for fine grained progress reporting (see: LoreSourceControlProgress).
		Results[0] = ExecuteRepository(*Inputs[0], *Outputs[0]);
	}
	else
	{
		FScopedProgress  Progress(NumRepositories);
		FCriticalSection ProgressLock;

		// Perform execution on parallel threads.
		// This allows for coarse grained progress reporting only for now.
		ParallelFor(NumRepositories,
			[this, &Inputs, &Outputs, &Results, &Progress, &ProgressLock](int32 Index)
			{
				// Execute.
				Results[Index] = ExecuteRepository(*Inputs[Index], *Outputs[Index]);

				// Report that 1 out of N repositories has completed.
				ProgressLock.Lock();
				Progress.EnterDelta(1);
				ProgressLock.Unlock();
			}
		);
	}

	// Gather results.
	int32 NumSucceeded = StaticCast<int32>(Algo::Count(Results, true));
	int32 NumFilesInput = 0;
	int32 NumFilesOutput = 0;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		FRepositoryInputContext& Input = Entry.Key;
		FRepositoryOutputContext& Output = Entry.Value;

		NumFilesInput += Entry.Key.Files.Num();
		NumFilesOutput += Entry.Value.AffectedFiles.Num();

		const bool bRemoteAvailable = LoreSourceControlCached::GetRemoteAvailable(Input.RepositoryRoot);
		const bool bRemoteAuthorized = LoreSourceControlCached::GetRemoteAuthorized(Input.RepositoryRoot);
		if (!bRemoteAvailable)
		{
			Output.bRemoteNotAvailable = true;
		}
		if (!bRemoteAuthorized)
		{
			Output.bRemoteNotAuthorized = true;
		}
	}

#if LORE_ANALYTICS
	const FTimespan Taken = FDateTime::UtcNow() - Start;
	DurationExecute = Taken;
#endif

#if LORE_ANALYTICS
	if (NumRepositories > 0)
	{
		Labels.Emplace(ID_Label_Repositories, NumRepositories);
	}
	if (NumFilesInput > 0)
	{
		Labels.Emplace(ID_Label_Files_Input, NumFilesInput);
	}
	if (NumFilesOutput > 0)
	{
		Labels.Emplace(ID_Label_Files_Output, NumFilesOutput);
	}
#endif

	bool bCommandSuccessful = false;
	if (NumSucceeded == RepositoryContexts.Num())
	{
		// All succeeded.
		bCommandSuccessful = true;
	}
	else if (NumSucceeded > 0 && InCommand.Worker->CanPartiallySucceed())
	{
		// Partially succeeded.
		bCommandSuccessful = true;
	}

#if LORE_ANALYTICS
	UE_LOGF(LogSourceControl, Verbose, "[%ls] >>>>>>>>>>>>>> took %ls %ls", *GetName().ToString(), *Taken.ToString(TEXT("%m.%s:%f")), bCommandSuccessful ? TEXT("") : TEXT("(FAILED)"));
#endif

	return bCommandSuccessful;
}

template <typename TOutput>
bool FLoreTimedWorker<TOutput>::PostExecute(FLoreSourceControlCommand& InCommand)
{
#if LORE_ANALYTICS
	const FDateTime Start = FDateTime::UtcNow();
#endif

	bool bStatesUpdated = false;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		FRepositoryInputContext& Input = Entry.Key;
		FRepositoryOutputContext& Output = Entry.Value;

		bStatesUpdated |= PostExecuteRepository(Input, Output);
	}

	MergeToWorker(InCommand);
	MergeToCommand(InCommand);
	MergeToOperation(InCommand, RepositoryContexts);

#if LORE_ANALYTICS
	const FTimespan Taken = FDateTime::UtcNow() - Start;
	DurationPostExecute = Taken;
#endif

#if LORE_ANALYTICS
	const bool bDebuggerPresent = FPlatformMisc::IsDebuggerPresent();
	if (FEngineAnalytics::IsAvailable() && !bDebuggerPresent)
	{
		const float SecondsPreExecute = static_cast<float>(DurationPreExecute.GetTotalSeconds());
		const float SecondsExecute = static_cast<float>(DurationExecute.GetTotalSeconds());
		const float SecondsPostExecute = static_cast<float>(DurationPostExecute.GetTotalSeconds());
		const float SecondsTotal = SecondsPreExecute + SecondsExecute + SecondsPostExecute;

		TArray<FAnalyticsEventAttribute> Attributes;
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Name"), GetName()));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Result"), InCommand.bCommandSuccessful));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("SourceControlProvider"), SourceControlProviders::GetLoreProviderName()));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Duration.Seconds.PreExecute"), SecondsPreExecute));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Duration.Seconds.Execute"), SecondsExecute));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Duration.Seconds.PostExecute"), SecondsPostExecute));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Duration.Seconds.Total"), SecondsTotal));
		Attributes.Add(FAnalyticsEventAttribute(TEXT("Environment"), FLoreSourceControlModule::Get().GetBackendEnvironment()));
		Attributes.Append(Labels);

		FEngineAnalytics::GetProvider().RecordEvent(
			TEXT("Editor.Usage.SourceControl.Operation"),
			Attributes
		);
	}
#endif

	if (bUpdateBranchExplorer)
	{
		LoreSourceControlBranchExplorerController::Get()->Refresh();
	}
	if (bUpdateBranchHistory)
	{
		LoreSourceControlBranchHistoryController::Get()->Refresh();
	}

	return bStatesUpdated;
}

template <typename TOutput>
void FLoreTimedWorker<TOutput>::BuildInputs(class FLoreSourceControlCommand& InCommand)
{
	TSet<FString> RepositoryRoots;

	// Provide context on whether the command is executed synchronous (eg: blocking the editor) or not.
	const bool bSynchronous = (InCommand.ProgressReceiver != nullptr);

	// We need to filter on source control locations, because editor could trigger source control operations on files
	// that live in a repository that we're not currently auth'd for. For example, when running editor from source
	// in a Lore repository.
	const TArray<FString>& Locations = LoreSourceControlUtils::GetSourceControlLocations();
	if (Locations.Num() > 0)
	{
		for (const FString& Location : Locations)
		{
			const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(Location);
			if (RepositoryRoot.Len() > 0)
			{
				RepositoryRoots.Emplace(RepositoryRoot);
			}
		}
	}

	// Callers can pass a custom repository root as well.
	const TArray<FString>& Files = InCommand.Files;
	if (Files.Num() > 0)
	{
		for (const FString& File : Files)
		{
			const bool bIsLikelyDirectory = FPaths::GetExtension(File, false).IsEmpty();
			if (bIsLikelyDirectory)
			{
				const FString& Root = LoreSourceControlUtils::FindRepositoryRoot(File);
				if (FPaths::IsSamePath(Root, File))
				{
					RepositoryRoots.Add(Root);
				}
			}
		}
	}

	// Callers that pass in no roots for a Connect assume the main project is included.
	const bool bIsConnect = (InCommand.Operation->GetName() == TEXT("Connect"));
	if (Files.Num() == 0 && bIsConnect)
	{
		const TArray<FSourceControlProjectInfo> CustomProjects = LoreSourceControlUtils::GetSourceControlProjects();
		if (CustomProjects.Num() > 0)
		{
			const FString MainProjectDir = CustomProjects[0].ProjectDirectory;
			const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(MainProjectDir);
			if (RepositoryRoot.Len() > 0)
			{
				RepositoryRoots.Emplace(RepositoryRoot);
			}
			else
			{
				RepositoryRoots.Emplace(MainProjectDir);
			}
		}
	}

	TMap<FString, TSet<FString>> PerRepositoryFilesToSave;
	TMap<FString, TSet<FString>> PerRepositoryFiles;

	if (Files.Num() > 0)
	{
		for (const FString& File : Files)
		{
			const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(File);
			if (RepositoryRoots.Contains(RepositoryRoot))
			{
				PerRepositoryFiles.FindOrAdd(RepositoryRoot).Add(File);
			}
		}
	}

	TArray<FString> FilesToSave = FLoreSourceControlModule::Get().GetProvider().GetCachedSavesUpcoming();
	if (FilesToSave.Num() > 0)
	{
		for (const FString& File : FilesToSave)
		{
			const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(File);
			if (RepositoryRoots.Contains(RepositoryRoot))
			{
				PerRepositoryFilesToSave.FindOrAdd(RepositoryRoot).Add(File);
			}
		}
	}

	// If input files given, queue sub operations on each repository that has an input file in it.
	if (RepositoryContexts.IsEmpty() && Files.Num() > 0)
	{
		for (const TPair<FString, TSet<FString>>& Entry : PerRepositoryFiles)
		{
			const FString& RepositoryRoot = Entry.Key;
			const TSet<FString>& RepositoryFiles = PerRepositoryFiles.FindOrAdd(RepositoryRoot);
			const TSet<FString>& RepositoryFilesToSave = PerRepositoryFilesToSave.FindOrAdd(RepositoryRoot);

			RepositoryContexts.Add(
				FRepositoryInputContext{
					.RepositoryRoot = RepositoryRoot,
					.Files = RepositoryFiles.Array(),
					.FilesToSave = RepositoryFilesToSave.Array(),
					.Operation = InCommand.Operation,
					.bSynchronous = bSynchronous
				}, TOutput()
			);
		}
	}
	
	// If no input files given, queue sub operations on each repository if supported.
	if (RepositoryContexts.IsEmpty() && Files.Num() == 0 && RepositoryRoots.Num() > 0 && InCommand.Worker->CanAutoMultiplexAll())
	{
		for (const FString& RepositoryRoot : RepositoryRoots)
		{
			const TSet<FString>& RepositoryFiles = PerRepositoryFiles.FindOrAdd(RepositoryRoot);
			const TSet<FString>& RepositoryFilesToSave = PerRepositoryFilesToSave.FindOrAdd(RepositoryRoot);
			if (RepositoryRoot.Len() > 0)
			{
				RepositoryContexts.Add(
					FRepositoryInputContext{
						.RepositoryRoot = RepositoryRoot,
						.Files = RepositoryFiles.Array(),
						.FilesToSave = RepositoryFilesToSave.Array(),
						.Operation = InCommand.Operation,
						.bSynchronous = bSynchronous
					}, TOutput()
				);
			}
		}
	}

	// If no contexts created and a single input file is given, queue on that repository if it's a directory.
	// UE architecture performs SCC on files, not directories (due to Perforce legacy reasons), so this should not involve normal SCC operations.
	if (RepositoryContexts.IsEmpty() && Files.Num() == 1)
	{
		const FString RepositoryRoot = Files[0];
		if (FPaths::DirectoryExists(RepositoryRoot))
		{
			RepositoryContexts.Add(
				FRepositoryInputContext{
					.RepositoryRoot = RepositoryRoot,
					.Files = Files,
					.FilesToSave = TArray<FString>(),
					.Operation = InCommand.Operation,
					.bSynchronous = bSynchronous
				}, TOutput()
			);
		}
	}

	// If no contexts created, queue sub operation on at least the default source control project directory.
	if (RepositoryContexts.IsEmpty())
	{
		const FString SourceControlDir = LoreSourceControlUtils::GetSourceControlProjectDir();
		const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(SourceControlDir);
		if (RepositoryRoot.Len() > 0)
		{
			RepositoryContexts.Add(
				FRepositoryInputContext{
					.RepositoryRoot = RepositoryRoot,
					.Files = Files,
					.FilesToSave = TArray<FString>(),
					.Operation = InCommand.Operation,
					.bSynchronous = bSynchronous
				}, TOutput()
			);
		}
		else
		{
			RepositoryContexts.Add(
				FRepositoryInputContext{
					.RepositoryRoot = SourceControlDir,
					.Files = Files,
					.FilesToSave = TArray<FString>(),
					.Operation = InCommand.Operation,
					.bSynchronous = bSynchronous
				}, TOutput()
			);
		}
	}
}

template <typename TOutput>
void FLoreTimedWorker<TOutput>::MergeToWorker(class FLoreSourceControlCommand& InCommand)
{
	for (const TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;

	#if LORE_ANALYTICS
		Labels.Append(Output.Labels);
	#endif
	}
}

template <typename TOutput>
void FLoreTimedWorker<TOutput>::MergeToCommand(class FLoreSourceControlCommand& InCommand)
{
	for (const TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;

		InCommand.InfoMessages.Append(Output.InfoMessages);
		InCommand.WarningMessages.Append(Output.WarningMessages);
		InCommand.ErrorMessages.Append(Output.ErrorMessages);
		InCommand.Tags.Append(Output.Tags);

		InCommand.bCommandCancelled |= Output.bCommandCancelled;
		InCommand.bConflictResolution |= Output.bConflictResolution;
		InCommand.bRemoteNotAvailable |= Output.bRemoteNotAvailable;
		InCommand.bRemoteNotAuthorized |= Output.bRemoteNotAuthorized;
	}

	if (InCommand.Worker->CanPartiallySucceed())
	{
		InCommand.bCommandSuccessful = false;
		for (const TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
		{
			const FRepositoryOutputContext& Output = Entry.Value;

			InCommand.bCommandSuccessful |= Output.bCommandSuccessful;
		}
	}
	else
	{
		InCommand.bCommandSuccessful = true;
		for (const TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : RepositoryContexts)
		{
			const FRepositoryOutputContext& Output = Entry.Value;

			InCommand.bCommandSuccessful &= Output.bCommandSuccessful;
		}
	}
}



FName FLoreConnectWorker::GetName() const
{
	return "Connect";
}

void FLoreConnectWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	// If an upcoming migration will be done and the project is in a state of conflict, the migration
	// will restore any conflicting files into the project directory so the user won't lose any work.
	// This however requires the files to not be locked by the editor, otherwise they cannot be overwritten.

	const bool bIsRepositoryV1 = LoreSourceControlUtils::IsRepositoryV1(InContext.RepositoryRoot);
	if (bIsRepositoryV1)
	{
		const FString ConflictRoot = FPaths::Combine(InContext.RepositoryRoot, TEXT(".urc"), TEXT("conflicts"), TEXT("mine"));

		TArray<FString> ConflictFiles;
		IFileManager::Get().FindFilesRecursive(ConflictFiles, *ConflictRoot, TEXT("*"), /*bFiles=*/ true, /*bDirectories=*/ false, /*bClearInputFiles=*/ false);

		if (ConflictFiles.Num() > 0)
		{
			LoreSourceControlUtils::UnlinkPackages(ConflictFiles);
		}
	}
}

bool FLoreConnectWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreConnectWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FConnect, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FConnect>(InContext.Operation);

	if (InContext.RepositoryRoot.IsEmpty())
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("NotEnabled")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreNotEnabled", "There is no Lore repository initialized.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check for the existence of the project directory.
	if (!FPaths::DirectoryExists(*InContext.RepositoryRoot))
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("DirectoryNotFound")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreDirectoryNotFound", "The Lore repository directory cannot be found.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString ProjectId = FLoreSourceControlModule::Get().GetLocalProjectId(InContext.RepositoryRoot);

	const FString BackendOverride = FLoreSourceControlModule::Get().GetBackendServerOverride();
	const FString BackendEnvironment = FLoreSourceControlModule::Get().GetBackendEnvironment();

	// Auth.
	const FString RepositoryRemote = LoreSourceControlHelpers::GetRepositoryRemote(InContext.RepositoryRoot, BackendOverride);
	if (RepositoryRemote.IsEmpty())
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("NoDefaultServer")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreNoDefaultServer", "Could not authenticate with Lore servers because no default Lore server is configured.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString AccessToken = FLoreSourceControlModule::Get().GetEosUserAccessToken();
	if (AccessToken.Len() > 0 && LoreSourceControlHelpers::IsCompatibleEosRemote(RepositoryRemote))
	{
		// Use the supplied EOS AccessToken.
		if (AccessToken == TEXT("INVALID_ACCESS_TOKEN"))
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("NoAccessToken")));
		#endif

			OutContext.ErrorMessages.Add(LOCTEXT("LoreNoAccessToken", "Could not authenticate with Lore servers. Are you logged into the Editor?").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		// Login using the provided EOS token
		if (!LoreSourceControlAPI::RunAuthLoginToken(InContext.RepositoryRoot, RepositoryRemote, AccessToken, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("NoValidToken")));
		#endif

			OutContext.ErrorMessages.Add(LOCTEXT("LoreNoValidToken", "Could not authenticate with Lore servers because the login token could not be validated.").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}
	else
	{
		// Login using interactive login
		if (!LoreSourceControlAPI::RunAuthLoginInteractive(InContext.RepositoryRoot, RepositoryRemote, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("InteractiveAuthFailed")));
		#endif

			OutContext.ErrorMessages.Add(LOCTEXT("LoreInteractiveAuthFailed", "Could not authenticate with Lore servers because the login failed.").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// Auth may succeed without providing a user (e.g. server without auth), in which case an 'identity' is required.
	if (LoreSourceControlCached::GetUserId().IsEmpty() || LoreSourceControlCached::GetUserName().IsEmpty())
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("IdentityMissing")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreIdentityMissing", "Could not determine the user identity. Try setting 'identity' in the repository '.lore/config.toml'.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	bool bIsRepositoryV1 = LoreSourceControlUtils::IsRepositoryV1(InContext.RepositoryRoot);
	bool bIsRepositoryV2 = LoreSourceControlUtils::IsRepositoryV2(InContext.RepositoryRoot);

	const bool bIsProjectIdSupplied = ProjectId.Len() > 0;
	// Some updates are only necessary for initial connect, not for subsequent reconnects (e.g.: token refresh).
	const bool bIsAvailable = FLoreSourceControlModule::Get().GetProvider().IsAvailable();

	// Is there already a Lore repository in this location?
	// If so, migrate it to a Lore repository.
	// If not, continue.
	if (bIsProjectIdSupplied && bIsRepositoryV1)
	{
		FText Error;

		const bool bIsMigrationCompleted = Migrate(InContext, OutContext, Error);
		if (!bIsMigrationCompleted)
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("MigrationAborted")));
		#endif

			UE_LOGF(LogSourceControl, Error, "%ls", *Error.ToString());
			OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreMigrationAborted", "An error has occurred while upgrading your repository to the latest version of Lore. Please report an issue via the Help menu, so that we can best support you. Project: {0}."), FText::FromString(ProjectId)).ToString());

			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		bIsRepositoryV1 = LoreSourceControlUtils::IsRepositoryV1(InContext.RepositoryRoot);
		bIsRepositoryV2 = LoreSourceControlUtils::IsRepositoryV2(InContext.RepositoryRoot);

		check(bIsRepositoryV1 == false);
		check(bIsRepositoryV2 == true);
	}

	// Is there a shared store configured? Check if it's still accessible.
	if (!bIsAvailable && bIsProjectIdSupplied && bIsRepositoryV2)
	{
		const FString ProjectUrl = LoreSourceControlHelpers::GetRepositoryUrl(RepositoryRemote, ProjectId);
		if (!LoreSourceControlOperationsUtils::CheckSharedStore(InContext.RepositoryRoot, ProjectUrl, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectSharedStoreBroken")));
		#endif

			OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreProjectSharedStoreBroken", "The Lore repository could not be rebuilt after its shared store in '{0}' failed to open."), FText::FromString(LoreSourceControlUtils::GetSharedStoreDir())).ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	const TArray<FSourceControlProjectInfo> CustomProjects = LoreSourceControlUtils::GetSourceControlProjects();

	// Is there is no Lore repository in this location, optionally auto create one.
	// This happens for custom projects with a project identifier - for the main project only, which is first in the list.
	const bool bUseAutoCreateRepository = (CustomProjects.Num() > 0) && (CustomProjects[0].ProjectDirectory == InContext.RepositoryRoot);
	const bool bUseSharedStore = LoreSourceControlCVars::CVarLoreRevisionControlSharedStoreEnable.GetValueOnAnyThread();
	if (!bIsAvailable && bIsProjectIdSupplied && !bIsRepositoryV1 && !bIsRepositoryV2 && bUseAutoCreateRepository)
	{
		// First attempt to - bare - clone the project.
		//   When would that apply? 
		//      If the user has previously created and pushed a revision for this project, then disabled Lore and
		//      deleted the .urc subdirectory. If the user re-enables Lore, the head revision state data is used to
		//      represent the local state - even if the data on the user's machine could be much older. 
		//      Any differences will be elligible for check-in by the user.
		// If cloning fails, the project never had Lore enabled previously.
		// Just fall back on just initializing a project with the given project id.

		TArray<FString> DummyMessages;
		TArray<FString> DummyWarnings;
		TArray<FString> DummyErrors;

		const FString ProjectUrl = LoreSourceControlHelpers::GetRepositoryUrl(RepositoryRemote, ProjectId);
		if (!LoreSourceControlOperationsUtils::Clone(InContext.RepositoryRoot, ProjectUrl, bUseSharedStore, DummyMessages, DummyWarnings, DummyErrors, OutContext.AffectedFiles))
		{
			const TArray<FString> CreateParameters = bUseSharedStore
				? TArray<FString>{ TEXT("--shared-store") }
				: TArray<FString>();

			const FString ProjectDescription = FPaths::GetBaseFilename(InContext.RepositoryRoot);
			if (!LoreSourceControlAPI::RunRepositoryCreate(InContext.RepositoryRoot, ProjectUrl, ProjectId, ProjectDescription, CreateParameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
			#if LORE_ANALYTICS
				OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectNotInitialized")));
			#endif

				OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotInitialized", "The Lore repository could not be created.").ToString());
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}

		// Then create a standard ".loreignore" file with common patterns for a typical Blueprint & C++ project.
		const FString LoreIgnorePath = FPaths::Combine(InContext.RepositoryRoot, TEXT(".loreignore"));
		if (!FPaths::FileExists(LoreIgnorePath))
		{
			FFileHelper::SaveStringToFile(UrcIgnoreContent, *LoreIgnorePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		}
	}

	// Make sure the repository exists and can be queried.
	// This also caches the repository id, default branch id and default branch name.
	if (!LoreSourceControlAPI::RunRepositoryInfo(InContext.RepositoryRoot, TArray<FString>{ TEXT("--local") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectInfoError")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectInfoError", "The Lore repository info could not be queried.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Grab any staged files (such as conflicts that need to be displayed in the conflict resolution dialog).
	TSet<FString> StagedFiles;
	if (!LoreSourceControlAPI::RunRepositoryStatusStaged(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, StagedFiles))
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectIdError")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectIdError", "The Lore repository id could not be determined.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!bIsAvailable)
	{
		// The branch list update is necessary so we're aware of branch names.
		LoreSourceControlAPI::RunBranchList(InContext.RepositoryRoot, DefaultBranchListParameters(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}

	const FString MergedRevisionId = LoreSourceControlCached::GetMergedRevisionId(InContext.RepositoryRoot);
	if (!bIsAvailable && MergedRevisionId.Len() > 0)
	{
		// The merged revision update is necessary so we're sure the branch name of the ongoing conflict can be resolved.
		LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, MergedRevisionId, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}

	// Needs to run after RunBranchList.
	LoreSourceControlAPI::RunBranchStatusLite(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles);

	// Some checks are only necessary for initial connect, not for subsequent reconnects (e.g.: token refresh).
	if (!bIsAvailable)
	{
		if (!LoreSourceControlPersonalBranch::Verify(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
		#if LORE_ANALYTICS
			OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectVerifyFailed")));
		#endif

			OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectVerifyFailed", "The Lore repository is not usable right now.").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// Do remote authorization check.
	bool bRemoteAvailable = false;
	bool bRemoteAuthorized = false;
	if (!LoreSourceControlAPI::RunRepositoryStatusRemote(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, bRemoteAvailable, bRemoteAuthorized))
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectRemoteNotKnown")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotAccessible", "The Lore repository could not be accessed.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}
	else if (!bRemoteAvailable)
	{
#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectRemoteNotAvailable")));
#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotAvailable", "The Lore repository could not be accessed because the remote server is not available. Check your network connectivity.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}
	else if (!bRemoteAuthorized)
	{
	#if LORE_ANALYTICS
		OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectRemoteNotAuthorized")));
	#endif

		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotAuthorized", "The Lore repository could not be accessed due to lack of permissions. Check with your administrator.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check if the non-personal branch has a staged state - if so, this prevents the creation of a personal branch.
	// Without a user, connecting leaves the workspace and the remote as they are, rather than unstaging or pushing.
	const FString DefaultBranchId = LoreSourceControlCached::GetBranchDefaultId(InContext.RepositoryRoot);
	const FString DefaultBranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot, DefaultBranchId);
	const FString DefaultBranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, DefaultBranchId);
	if (!LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot) && !FApp::IsUnattended() && !UE::IsRunningUnattendedScript() && !IsRunningCommandlet())
	{
		const bool bHeadLocalEmpty = (DefaultBranchHeadIdLocal == FString());
		if (!bHeadLocalEmpty) // Staged files are expected during project creation.
		{
			const FString& CurrentRevisionId = LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot);
			const FString& StagedRevisionId = LoreSourceControlCached::GetStagedRevisionId(InContext.RepositoryRoot);
			if (StagedRevisionId != CurrentRevisionId && StagedRevisionId != FString())
			{
				if (MergedRevisionId == FString())
				{
					if (StagedFiles.Num() > 0) // Due to the dirty state, there can be a staged revision without there being any staged files.
					{
						if (!LoreSourceControlAPI::RunFileUnstage(InContext.RepositoryRoot, TArray<FString>(), TArray<FString>{ TEXT(".") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
						{
						#if LORE_ANALYTICS
							OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectUnstageFailed")));
						#endif

							OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectUnstageFailed", "The Lore repository contains staged changes that could not be unstaged.").ToString());
							OutContext.bCommandSuccessful = false;
							return OutContext.bCommandSuccessful;
						}
					}
				}
				else
				{
				#if LORE_ANALYTICS
					OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectNotMerged")));
				#endif

					OutContext.WarningMessages.Add(
						LOCTEXT("LoreProjectEncounteredMerged", "The Lore repository contains unexpected merged changes. Aborting...").ToString()
					);

					OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotMerged", "The Lore repository contains unmerged changes.").ToString());
					OutContext.bCommandSuccessful = false;
					return OutContext.bCommandSuccessful;
				}
			}

			const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
			const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot, BranchId);
			const FString BranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchId);
			const uint64 BranchHeadNumberLocal = LoreSourceControlCached::GetRevisionNumber(BranchHeadIdLocal);
			const uint64 BranchHeadNumberRemote = LoreSourceControlCached::GetRevisionNumber(BranchHeadIdRemote);
			if (BranchHeadNumberLocal > BranchHeadNumberRemote && BranchHeadNumberRemote > 0)
			{
				OutContext.WarningMessages.Add(
					LOCTEXT("LoreProjectEncounteredDivergent", "The Lore repository contains unexpected divergent revisions. Pushing...").ToString()
				);

				if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, BranchId, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
				{
				#if LORE_ANALYTICS
					OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_Error, TEXT("ProjectDivergentPushFailed")));
				#endif

					OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectDivergent", "The Lore repository contains divergent revisions.").ToString());
					OutContext.bCommandSuccessful = false;
					return OutContext.bCommandSuccessful;
				}
			}
		}
	}

	if (OutContext.AffectedFiles.Num() > 0 || StagedFiles.Num() > 0)
	{
		OutContext.AffectedFiles.Append(StagedFiles);

		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	// Ensure all conflict metadata still exists in FPaths::ProjectSavedDir.
	if (!bIsAvailable && OutContext.States.Num() > 0)
	{
		ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States);
	}

	if (!bIsAvailable)
	{
		const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);
		const FString Repository = FPaths::GetCleanFilename(InContext.RepositoryRoot);
		const FString RepositoryId = LoreSourceControlCached::GetLocalRepositoryId(InContext.RepositoryRoot);
		const FString Message = LoreSourceControlHelpers::IsCompatibleEosRemote(RepositoryRemote)
			? FText::Format(LOCTEXT("MessageConnected", "Connected to '{0}' ({1}) on '{2}'."), FText::FromString(Repository), FText::FromString(RepositoryId), FText::FromString(BranchName)).ToString()
			: FText::Format(LOCTEXT("MessageConnectedCustom", "Connected to '{0}' ({1}) ({2}) on '{3}'."), FText::FromString(Repository), FText::FromString(RepositoryId), FText::FromString(RepositoryRemote), FText::FromString(BranchName)).ToString();
		OutContext.InfoMessages.Emplace(Message);
	}
	
	if (!bIsAvailable)
	{
		const bool bHasIgnoreFile = 
			FPaths::FileExists(FPaths::Combine(InContext.RepositoryRoot, TEXT(".loreignore"))) || 
			FPaths::FileExists(FPaths::Combine(InContext.RepositoryRoot, TEXT(".urcignore")));
		if (!bHasIgnoreFile)
		{
			const FString Repository = FPaths::GetCleanFilename(InContext.RepositoryRoot);
			const FString Warning = FText::Format(
				LOCTEXT("LoreProjectNoIgnoreFile", "The Lore repository '{0}' has no .loreignore file, so every file in it is tracked, including build output and caches."), FText::FromString(Repository)
			).ToString();
		
			OutContext.WarningMessages.Add(Warning);
		}	
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Ensure(InContext.RepositoryRoot);
	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, TArray<FLoreSourceControlState>()); // In case of CLI operations outside of the editor.

	// After (re)connecting, enable the offline mode warning again so user is informed about accidentally being offline in the future.
	const FString ConfigSection = TEXT("SuppressableDialogs");
	const FString IniSettingName = TEXT("ShowOfflineModeWarning");
	GConfig->SetBool(*ConfigSection, *IniSettingName, /*bShouldSuppressDialog=*/false, GEditorPerProjectIni);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreConnectWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}

void FLoreConnectWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FConnect, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FConnect>(InCommand.Operation);

	TStringBuilder<4096> Builder;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;

		if (!Output.bCommandSuccessful)
		{
			if (Output.ErrorMessages.Num() > 0)
			{
				Builder.Append(Output.ErrorMessages.Last());
				Builder.Append(TEXT("\n"));
			}
		}
	}

	if (Builder.Len() > 0)
	{
		// Remove unnecessary newline.
		Builder.RemoveSuffix(1);
	}
	
	Operation->SetErrorText(FText::FromString(Builder.ToString()));
}

/*
 * We avoid conflicts by ensuring only one instance of the editor is performing the migration process
 * At the start of the migration the user will have a '.urc' folder but not a '.urc.bak' folder
 * Only if _we_ moved the '.urc' folder to the '.urc.bak' folder then we will restore if something goes wrong
 */
class FLockMigration
{
public:
	FLockMigration(const FString& InRepositoryRoot)
		: LockFilename(InRepositoryRoot / TEXT(".urc.lock"))
		, LoreDirectory(InRepositoryRoot / TEXT(".urc"))
		, LoreDirectoryBak(InRepositoryRoot / TEXT(".urc.bak"))
	{
	}

	bool Lock()
	{
		// Lock the migration process.
		LockFile = IFileManager::Get().CreateFileWriter(*LockFilename);
		if (LockFile == nullptr)
		{
			UE_LOGF(LogSourceControl, Warning, "Unable to create upgrade lock file.");
			return false;
		}

		// The .urc.bak folder must not exist
		if (IFileManager::Get().DirectoryExists(*LoreDirectoryBak))
		{
			UE_LOGF(LogSourceControl, Warning, "The '.urc.bak' folder persists from previously failed upgrade.");
			return false;
		}

		// The .urc folder must exist
		if (!IFileManager::Get().DirectoryExists(*LoreDirectory))
		{
			UE_LOGF(LogSourceControl, Warning, "The '.urc' folder is missing.");
			return false;
		}

		// Move the 'urc' folder to the '.urc.bak' folder.
		if (!IFileManager::Get().Move(*LoreDirectoryBak, *LoreDirectory))
		{
			UE_LOGF(LogSourceControl, Warning, "Unable to backup the '.urc' folder to a '.urc.bak' folder.");
			return false;
		}

		// If we fail to migrate then we will restore the 'urc.bak' folder to the '.urc' folder.
		BakAction = EBakAction::ROLLBACK;
		return true;
	}

	void Unlock()
	{
		// Migration was successful so we will keep the new '.urc' folder.
		BakAction = EBakAction::ARCHIVE;
	}

	bool CreateLegacyZip()
	{
		const FString ZipFilename(LoreDirectory / TEXT("legacy.zip"));
		const FString ZipRoot(LoreDirectoryBak / TEXT(""));

		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		IFileHandle* ZipFile = PlatformFile.OpenWrite(*ZipFilename);
		if (!ZipFile)
		{
			return false;
		}

		FZipArchiveWriter ZipWriter(ZipFile);

		TArray<FString> LegacyFiles;
		IFileManager::Get().FindFilesRecursive(LegacyFiles, *LoreDirectoryBak, TEXT("*"), /*bFiles=*/ true, /*bDirectories=*/ false, /*bClearInputFiles=*/ false);

		uint32 Succeeded = 0;
		uint32 Failed = 0;

		for (const FString& File : LegacyFiles)
		{
			TArray<uint8> FileData;
			if (FFileHelper::LoadFileToArray(FileData, *File, FILEREAD_Silent))
			{
				FString RelativePath = File;
				FPaths::MakePathRelativeTo(RelativePath, *ZipRoot);

				ZipWriter.AddFile(*RelativePath, FileData, FDateTime::UtcNow());
				++Succeeded;
			}
			else
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to add '%ls' to zip archive.", *File);
				++Failed;
			}
		}

		return (Succeeded > 0);
	}

	void ApplyBakAction()
	{
		switch (BakAction)
		{
		case EBakAction::ROLLBACK:
		{
			// Rollback the '.urc.bak' folder to the '.urc' folder.
			if (!IFileManager::Get().DeleteDirectory(*LoreDirectory, true, true))
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to delete the 'urc` folder to begin restore.");
				return;
			}

			if (!IFileManager::Get().Move(*LoreDirectory, *LoreDirectoryBak))
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to restore the '.urc.bak' folder to a '.urc' folder.");
				return;
			}
		}
		break;
		case EBakAction::ARCHIVE:
		{
			// Backup the '.urc.bak' folder and delete it.
			if (!CreateLegacyZip())
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to backup the '.urc.bak' folder.");
				return;
			}

			if (!IFileManager::Get().DeleteDirectory(*LoreDirectoryBak, true, true))
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to delete the '.urc.bak' folder.");
				return;
			}
		}
		break;
		}
	}

	~FLockMigration()
	{
		ApplyBakAction();

		if (LockFile != nullptr)
		{
			ensure(LockFile->Close());

			// Dispose of the lock file.
			if (!IFileManager::Get().Delete(*LockFilename))
			{
				UE_LOGF(LogSourceControl, Warning, "Unable to delete the upgrade lock file.");
			}
		}
	}

public:
	FString LockFilename;
	FString LoreDirectory;
	FString LoreDirectoryBak;

private:
	FArchive* LockFile = nullptr;
	enum EBakAction
	{
		NOTHING,	// Do nothing with the '.urc.bak' folder
		ROLLBACK,	// Rollback the '.urc.bak' folder to the '.urc' folder
		ARCHIVE		// Backup the '.urc.bak' folder and delete it
	};
	EBakAction BakAction = EBakAction::NOTHING;
};

/** Read values directly from the Skein sqlite database */
class FDatabaseReader
{
public:
	~FDatabaseReader()
	{
		Database.Close();
	}

	bool OpenDatabase(const FString& InRepositoryRoot)
	{
		const FString DatabaseFilename = InRepositoryRoot / TEXT(".urc.bak") / TEXT("urc.sqlite");
		return Database.Open(*DatabaseFilename, ESQLiteDatabaseOpenMode::ReadOnly);
	}

	#define PREPARE_STATEMENT(VAR)																	\
			(VAR) = Database.PrepareStatement<decltype(VAR)>(ESQLitePreparedStatementFlags::None);	\
			if (!(VAR).IsValid()) { return false; }

	bool GetProjectId(FString& OutProjectId)
	{
		SQLITE_PREPARED_STATEMENT(FGetProjectId, "SELECT Value FROM state WHERE Setting='ProjectId';",
			SQLITE_PREPARED_STATEMENT_COLUMNS(FString),
			SQLITE_PREPARED_STATEMENT_BINDINGS());
		FGetProjectId Statement_GetProjectId;
		PREPARE_STATEMENT(Statement_GetProjectId);
		return Statement_GetProjectId.BindAndExecuteSingle(OutProjectId);
	}

	bool GetSnapshotSequence(FString& OutSnapshotSequence)
	{
		SQLITE_PREPARED_STATEMENT(FGetSnapshotSequence, "SELECT Value FROM state WHERE Setting='SnapshotSequence';",
			SQLITE_PREPARED_STATEMENT_COLUMNS(FString),
			SQLITE_PREPARED_STATEMENT_BINDINGS());
		FGetSnapshotSequence Statement_GetSnapshotSequence;
		PREPARE_STATEMENT(Statement_GetSnapshotSequence);
		return Statement_GetSnapshotSequence.BindAndExecuteSingle(OutSnapshotSequence);
	}

	#undef PREPARE_STATEMENT

private:
	FSQLiteDatabase Database;
};

bool FLoreConnectWorker::Migrate(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext, FText& OutError)
{
	const FString ProjectRoot = InContext.RepositoryRoot;
	const FString ProjectId = FLoreSourceControlModule::Get().GetLocalProjectId(InContext.RepositoryRoot);
	const FString ProjectRemote = LoreSourceControlHelpers::GetRepositoryRemote(ProjectRoot);
	const FString ProjectUrl = LoreSourceControlHelpers::GetRepositoryUrl(ProjectRemote, ProjectId);

	UE_LOGF(LogSourceControl, Display, "URC Upgrade: Starting for '%ls'.", *ProjectId);
	
	// - The project directory will be locally locked to prevent multiple editors opened on the same machine affecting the migration.
	//
	// Backup the '.urc' folder to a '.urc.bak' folder.
	TUniquePtr<FLockMigration> LockMigration = MakeUnique<FLockMigration>(InContext.RepositoryRoot);
	if (!LockMigration->Lock())
	{
		OutError = LOCTEXT("LoreMigrateLock", "Unable to lock project folder. Do you have another editor open?");
		return false;
	}

	UE_LOGF(LogSourceControl, Display, "URC Upgrade: Locked project folder.");

	// - The project directory will be searched for Skein revision control data.
	// 
	// Read the Id and Sequence Number directly from the Skein database.
	FString DatabaseProjectId;
	int64 DatabaseSnapshotSequence;
	{
		FDatabaseReader DatabaseReader;
		if (!DatabaseReader.OpenDatabase(InContext.RepositoryRoot))
		{
			OutError = LOCTEXT("LoreMigrateDatabase", "Database could not be opened.");
			return false;
		}

		if (!DatabaseReader.GetProjectId(DatabaseProjectId))
		{
			OutError = LOCTEXT("LoreMigrateDatabaseId", "Database is missing 'ProjectId'.");
			return false;
		}

		FString DatabaseSnapshotSequenceString;
		if (!DatabaseReader.GetSnapshotSequence(DatabaseSnapshotSequenceString))
		{
			OutError = LOCTEXT("LoreMigrateDatabaseSequence", "Database is missing 'SnapshotSequence'.");
			return false;
		}
		DatabaseSnapshotSequence = FCString::Atoi(*DatabaseSnapshotSequenceString);
	}

	UE_LOGF(LogSourceControl, Display, "URC Upgrade: Found database ProjectId: '%ls'.", *DatabaseProjectId);
	UE_LOGF(LogSourceControl, Display, "URC Upgrade: Found database SnapshotSequence: %" INT64_FMT ".", DatabaseSnapshotSequence);

	// - The ProjectId from the database should match the ProjectId from the ContentService.
	// 
	// If they differ, the Skein data doesn't belong to the project anymore and can be deleted.
	if (ProjectId == DatabaseProjectId)
	{
		// - The project directory will be searched for Lore revision control data.
		//
		// This no longer applies now that a separate `.bak` directory is used.
		// If the editor crashes or is forcefully shutdown, it will leave the project directory in the following state:
		//   - /.urc/
		//   - /.urc.bak/
		//   - /.urc.lock
		// To attempt another migration, the lock file should be deleted, the /.urc (v2) directory should be deleted
		// and the /.urc.bak (v1) directory should be renamed to /.urc again.

		// - The Lore project will be initialized locally.
		//
		// Initialize the Lore project to the required revision number.
		// Perform a "bare" sync which just gets the revision state (Merkle trees), not any file data.
		const FString Revision = FString::Printf(TEXT("@%llu"), DatabaseSnapshotSequence);
		if (!LoreSourceControlAPI::RunRepositoryClone(ProjectRoot, ProjectUrl, Revision, FString(), TArray<FString>{ TEXT("--bare") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutError = LOCTEXT("LoreMigrateClone", "Cannot clone repository.");
			return false;
		}
		else
		{
			// OutContext.States container will contain files in the '.urc.bak' folder, as well as the '.urc.lock' file.
			// Filter those out to avoid polluting the provider cache.

			TArray<FLoreSourceControlState> FilteredStates;
			FilteredStates.Reserve(OutContext.States.Num());

			for (auto& State : OutContext.States)
			{
				const FString& Filename = State.GetFilename();

				if (Filename == LockMigration->LockFilename)
				{
					continue;
				}
				if (FPathViews::IsParentPathOf(LockMigration->LoreDirectoryBak, Filename))
				{
					continue;
				}

				FilteredStates.Add(State);
			}

			Swap(OutContext.States, FilteredStates);
		}

		UE_LOGF(LogSourceControl, Display, "URC Upgrade: Repository cloned.");

		// - The Skein conflict state will be partially preserved.
		//
		// The following Skein files will be copied to the project directory if they exist:	/.urc/conflicts/mine/**/*.
		const FString ConflictRoot = FPaths::Combine(LockMigration->LoreDirectoryBak, TEXT("conflicts"), TEXT("mine"), TEXT(""));

		TArray<FString> ConflictFiles;
		IFileManager::Get().FindFilesRecursive(ConflictFiles, *ConflictRoot, TEXT("*"), /*bFiles=*/ true, /*bDirectories=*/ false, /*bClearInputFiles=*/ false);

		if (ConflictFiles.Num() > 0)
		{
			UE_LOGF(LogSourceControl, Display, "URC Upgrade: Restoring %d conflicted files.", ConflictFiles.Num());

			uint32 Succeeded = 0;

			IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
			for (const FString& ConflictFile : ConflictFiles)
			{
				FString RelativePath = ConflictFile;
				if (FPaths::MakePathRelativeTo(RelativePath, *ConflictRoot))
				{
					const FString SrcFile = ConflictFile;
					const FString DstFile = FPaths::Combine(InContext.RepositoryRoot, RelativePath);
					const FString DstPath = FPaths::GetPath(DstFile);
					const FString BakFile = FPaths::SetExtension(DstFile, TEXT(".bak"));

					if (!FPaths::DirectoryExists(*DstPath))
					{
						if (!PlatformFile.CreateDirectoryTree(*DstPath))
						{
							UE_LOGF(LogSourceControl, Warning, "Unable to restore <mine> for conflict file '%ls' - directory could not be created.", *RelativePath);
							continue;
						}
					}
					if (FPaths::FileExists(*DstFile))
					{
						if (!PlatformFile.MoveFile(*BakFile, *DstFile))
						{
							UE_LOGF(LogSourceControl, Warning, "Unable to restore <mine> for conflict file '%ls' - project file could not be backed up.", *RelativePath);
							continue;
						}
					}
					if (!FPaths::FileExists(*DstFile))
					{
						if (!PlatformFile.CopyFile(*DstFile, *SrcFile))
						{
							UE_LOGF(LogSourceControl, Warning, "Unable to restore <mine> for conflict file '%ls' - conflict file could not be moved.", *RelativePath);
							continue;
						}
					}
					if (FPaths::FileExists(*BakFile))
					{
						if (!PlatformFile.DeleteFile(*BakFile))
						{
							UE_LOGF(LogSourceControl, Warning, "Unable to restore <mine> for conflict file '%ls' - backup file could not be deleted.", *RelativePath);
							continue;
						}
					}

					++Succeeded;
				}
			}

			UE_LOGF(LogSourceControl, Display, "URC Upgrade: Restored %u / %d conflicted files.", Succeeded, ConflictFiles.Num());
		}
	} // ProjectId == DatabaseProjectId

	UE_LOGF(LogSourceControl, Display, "URC Upgrade: Unlocking and archiving.");

	// - The Skein legacy data will be backed up and then deleted.
	// 
	// Backup the Skein legacy data and then delete.
	// Dispose of the lock file used to avoid simultaneous migrations on the same machine.
	LockMigration->Unlock();
	LockMigration.Reset();

	UE_LOGF(LogSourceControl, Display, "URC Upgrade: All done.");

	return true;
}



FName FLoreCheckOutWorker::GetName() const
{
	return "CheckOut";
}

void FLoreCheckOutWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreCheckOutWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreCheckOutWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FCheckOut, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FCheckOut>(InContext.Operation);

	const FString LocalBranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	const FString LocalBranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);

	TArray<ECheckoutState> CheckoutStates;
	if (FLoreSourceControlModule::Get().GetCheckoutStatusCache().CanCheckout(InContext.RepositoryRoot, InContext.Files, &CheckoutStates))
	{
		if (!LoreSourceControlAPI::RunLockFileAcquire(InContext.RepositoryRoot, LocalBranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		if (OutContext.AffectedFiles.Num() > 0)
		{
			TArray<FString> Parameters;
			Parameters.Add(TEXT("--scan"));
			Parameters.Add(TEXT("--skip-lock-status"));

			if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
			{
				LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
			}
			else
			{
				LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
			}

			for (FLoreSourceControlState& State : OutContext.States)
			{
				State.bHasLockStatus = true;
				State.bLocked = true;
				State.bLockedByOther = false;
				State.OtherUserLockedId = FString();
			}
		}

		const FString Message = FText::Format(
			LOCTEXT("MessageCheckOut", "Checked out {0} {0}|plural(one=file,other=files) on '{1}'."), FText::AsNumber(OutContext.AffectedFiles.Num()), FText::FromString(LocalBranchName)
		).ToString();
		OutContext.InfoMessages.Emplace(Message);

		OutContext.bCommandSuccessful = true;
		return OutContext.bCommandSuccessful;
	}
	else if (InContext.Files.Num() > 0)
	{
		// The CheckoutStatusCache indicated that one or more of the given files cannot be checked out.
		// The LoreLib call can be skipped and we can quickly early out with error information.

		int32 NumNotCurrent = 0;
		int32 NumLockedByOther = 0;

		check(CheckoutStates.Num() == InContext.Files.Num());
		for (int32 i = 0; i < InContext.Files.Num(); ++i)
		{
			ECheckoutState State = CheckoutStates[i];
			if (EnumHasAnyFlags(State, ECheckoutState::NotCurrent))
			{
				++NumNotCurrent;
			}
			if (EnumHasAnyFlags(State, ECheckoutState::LockedByOther))
			{
				++NumLockedByOther;
			}
		}

		TMap<FString, FString> LockedBy;
		if (NumNotCurrent == 0)
		{
			if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
			{
				LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
			}
			else
			{
				LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
			}

			for (const FLoreSourceControlState& State : OutContext.States)
			{
				FString Username;
				if (State.IsCheckedOutOther(&Username))
				{
					LockedBy.Add(State.GetFilename(), Username);
				}
			}
		}

		if (NumNotCurrent == 0)
		{
			if (InContext.Files.Num() != 1)
			{
				FFormatNamedArguments Args;
				Args.Add(TEXT("Count"), FText::AsNumber(NumLockedByOther));
				Args.Add(TEXT("Branch"), FText::FromString(LocalBranchName));
				OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCheckoutErrorLockedPluralBranch", "{Count} files are checked out on '{Branch}' by someone else."), Args).ToString());
			}
			else if (FString* Username = LockedBy.Find(InContext.Files[0]))
			{
				FString Filename = InContext.Files[0];
				FPaths::MakePathRelativeTo(Filename, *InContext.RepositoryRoot);

				FFormatNamedArguments Args;
				Args.Add(TEXT("Username"), FText::FromString(*Username));
				Args.Add(TEXT("Filename"), FText::FromString(Filename));
				Args.Add(TEXT("Branch"), FText::FromString(LocalBranchName));
				OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCheckoutErrorLockedUsername", "File '{Filename}' is checked out on '{Branch}' by {Username}."), Args).ToString());
			}
			else
			{
				FString Filename = InContext.Files[0];
				FPaths::MakePathRelativeTo(Filename, *InContext.RepositoryRoot);

				FFormatNamedArguments Args;
				Args.Add(TEXT("Filename"), FText::FromString(Filename));
				Args.Add(TEXT("Branch"), FText::FromString(LocalBranchName));
				OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCheckoutErrorLockedBranch", "File '{Filename}' is checked out on '{Branch}' by someone else."), Args).ToString());
			}

			OutContext.Tags.Add(TEXT("ECheckoutState::LockedByOther"));
		}
		else
		{
			if (InContext.Files.Num() != 1)
			{
				FFormatNamedArguments Args;
				Args.Add(TEXT("Count"), FText::AsNumber(NumNotCurrent));
				OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCheckoutErrorNotCurrentPlural", "{Count} files have a newer revision available."), Args).ToString());
			}
			else
			{
				FString Filename = InContext.Files[0];
				FPaths::MakePathRelativeTo(Filename, *InContext.RepositoryRoot);

				FFormatNamedArguments Args;
				Args.Add(TEXT("Filename"), FText::FromString(Filename));
				OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCheckoutErrorNotCurrent", "File '{Filename}' has a newer revision available."), Args).ToString());
			}

			OutContext.Tags.Add(TEXT("ECheckoutState::NotCurrent"));
		}
	}

	OutContext.bCommandSuccessful = false;
	return OutContext.bCommandSuccessful;
}

bool FLoreCheckOutWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreCheckInWorker::GetName() const
{
	return "CheckIn";
}

void FLoreCheckInWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreCheckInWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreCheckInWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FCheckIn, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FCheckIn>(InContext.Operation);

	if (InContext.Files.Num() == 0)
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;	
	}

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// On check-in, any directory changes also get tracked.
	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		TArray<FString> Parameters;

		TArray<FString> Directories;
		if (LoreSourceControlCached::GetLocalDirectoryChanges(InContext.RepositoryRoot, Directories) > 0)
		{
			if (LoreSourceControlCVars::CVarLoreRevisionControlPruneDirectoriesEnable.GetValueOnAnyThread())
			{
				Parameters.Emplace(TEXT("--prune"));
			}
			if (LoreSourceControlCVars::CVarLoreRevisionControlTrackDirectoriesEnable.GetValueOnAnyThread())
			{
				Parameters.Emplace(TEXT("--track"));
			}
		}
		
		if (LoreSourceControlCVars::CVarLoreRevisionControlForceCheckInEnable.GetValueOnAnyThread())
		{
			Parameters.Emplace(TEXT("--force"));
		}

		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::AutoCommit(InContext.RepositoryRoot, Message.ToString(), Parameters, InContext.Files, Directories, TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// This ensures initial data on the parent branch is pushed otherwise merge_into will fail.
	// Hopefully this happened on project creation already.
	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const FString ParentBranchId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot);
		const FString ParentBranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, ParentBranchId);
		if (ParentBranchHeadIdRemote == FString())
		{
			if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, ParentBranchId, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
	}

	// This ensures all data on the personal branch is pushed.
	// Hopefully this all happened in the background already.
	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		// The force push is done to resolve any divergence issues on the personal branch,
		// making sure the revision the user wants to check in is actually at head.
		if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, TArray<FString>{ TEXT("--force") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// TODO: Once lock checking happens on the server, this can be removed.
	if (!LoreSourceControlAPI::RunRepositoryStatus(InContext.RepositoryRoot, TArray<FString>{ TEXT("--scan") }, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check if any of the files is checked out by another user.
	const bool bAnyLockedByOther = Algo::AnyOf(OutContext.States, [](const FLoreSourceControlState& LoreState) { return LoreState.IsCheckedOutOther(); });
	if (bAnyLockedByOther)
	{
		TArray<FString> CheckedOutFiles;
		LoreSourceControlOperationsUtils::ProcessCheckedOutOther(InContext.RepositoryRoot, OutContext.States, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, CheckedOutFiles);

		OutContext.bConflictResolution = true; // An ACQUIRE conflict.
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	bool bCommitTransient = false;
	bool bCommitSuccessful = false;
	bool bPushSuccessful = false;
	bool bReleaseSuccesful = false;

	FString Branch;
	FString CreatedRevisionId;

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
		const FString BranchParentId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot, BranchId);

		// Create the revision on the parent branch.
		{
			bCommitSuccessful = LoreSourceControlAPI::RunBranchMergeInto(InContext.RepositoryRoot, BranchParentId, Operation->GetDescription().ToString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, CreatedRevisionId);
		}

		// The 'branch merge into' command auto pushes.
		if (bCommitSuccessful)
		{
			bPushSuccessful = true;
		}
		else
		{
			// If not successful, make sure the latest revision is up to date in the cache - we might need to sync before being able to check-in.
			FLoreSourceControlBranchPtr Description;
			if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, BranchParentId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description))
			{
				// Not fatal.
			}
		}

		// Switch to parent branch.
		// This switch should NOT result in any file I/O as our filesystem state is the HEAD revision now.
		if (bPushSuccessful)
		{
			const TArray<FString> Parameters{ TEXT("--force") };
	
			if (!LoreSourceControlAPI::RunBranchSwitch(InContext.RepositoryRoot, BranchParentId, CreatedRevisionId, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}
		}

		// Delete the personal branch now that its changes are checked in.
		if (bPushSuccessful)
		{
			if (!LoreSourceControlAPI::RunBranchArchive(InContext.RepositoryRoot, BranchId, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				// Not fatal.
			}
		}

		Branch = BranchParentId;
	}
	else if (LoreSourceControlAPITransient::IsEnabled(InContext.RepositoryRoot))
	{
		// Commit but leave the workspace on its revision.
		{
			bCommitSuccessful = LoreSourceControlAPITransient::RunCheckIn(InContext.RepositoryRoot, Operation->GetDescription().ToString(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, CreatedRevisionId);
			bCommitTransient = true;
		}

		// The 'transient check in' command auto pushes.
		if (bCommitSuccessful)
		{
			bPushSuccessful = true;
		}

		// Reset the files to the workspace's revision, which leaves the workspace clean.
		if (bPushSuccessful)
		{
			if (!LoreSourceControlAPI::RunFileReset(InContext.RepositoryRoot, TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}
		}

		Branch = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	}
	else
	{
		const FString DefaultBranchId = LoreSourceControlCached::GetBranchDefaultId(InContext.RepositoryRoot);
		const FString DefaultBranchName = LoreSourceControlCached::GetBranchDefaultName(InContext.RepositoryRoot);

		// This codepath exists for the initial revision as a personal branch cannot be created unless there is at least one revision.
		// Prevent accidental commits on non-personal branches beyond the initial revision.
		const FString DefaultBranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot, DefaultBranchId);
		const FString DefaultBranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, DefaultBranchId);
		if (DefaultBranchHeadIdLocal != FString() || DefaultBranchHeadIdRemote != FString())
		{
			const FString Error = LOCTEXT("NoCommit", "Could not create an unexpected revision.").ToString();
			OutContext.ErrorMessages.Add(Error);
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		// Stage all files during project creation.
		const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot, DefaultBranchId);
		const FString BranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, DefaultBranchId);
		if (BranchHeadIdLocal == FString() && BranchHeadIdRemote == FString())
		{
			LoreSourceControlAPI::RunFileStage(InContext.RepositoryRoot, TArray<FString>{ TEXT("--scan") }, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles);
		}

		// File Metadata.
		// Needs to happen after staging the files.
		if (OutContext.AffectedFiles.Num() > 0)
		{
			TArray<FString> DummyMessages;
			TArray<FString> DummyWarnings;
			TArray<FString> DummyErrors;

			TArray<FString> MetaFiles;
			TArray<FString> AssetNames;
			TArray<FString> AssetClasses;
			TArray<FString> MetaJsonPaths;
			TArray<FString> ThumbnailPaths;

			{
				const double TimeStarted = FPlatformTime::Seconds();

				LoreSourceControlMetadata::ExtractMetadata(OutContext.AffectedFiles.Array(), MetaFiles, AssetNames, AssetClasses, MetaJsonPaths, ThumbnailPaths, DummyMessages, DummyWarnings, DummyErrors);

				const double TimeTaken = FPlatformTime::Seconds() - TimeStarted;

				UE_CLOGF(TimeTaken > 1.f, LogSourceControl, Log, "ExtractMetadata on %d file(s) took %.2fs.", OutContext.AffectedFiles.Num(), TimeTaken);
			}

			if (MetaFiles.Num() > 0)
			{
				LoreSourceControlAPI::RunFileMetadataSet(InContext.RepositoryRoot, TArray<FString>(), MetaFiles, AssetNames, AssetClasses, MetaJsonPaths, ThumbnailPaths, DummyMessages, DummyWarnings, DummyErrors);
			}
		}

		// Revision Metadata.
		if (OutContext.AffectedFiles.Num() > 0)
		{
			TArray<FString> Keys;
			TArray<FString> Values;

			const FString& CompatibilityVersion = FLoreSourceControlModule::Get().GetCompatibilityVersion();
			if (CompatibilityVersion.Len() > 0)
			{
				Keys.Emplace(ID_Metadata_CompatibilityVersion);
				Values.Emplace(CompatibilityVersion);
			}

			if (Keys.Num() > 0 && Values.Num() > 0)
			{
				LoreSourceControlAPI::RunRevisionMetadataSet(InContext.RepositoryRoot, TArray<FString>(), Keys, Values, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
			}
		}

		// Create the snapshot.
		if (OutContext.AffectedFiles.Num() > 0)
		{
			bCommitSuccessful = LoreSourceControlAPI::RunRevisionCommit(InContext.RepositoryRoot, Operation->GetDescription().ToString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, CreatedRevisionId);
		}

		// Attempt to push the revision - this is not fatal if it fails.
		if (bCommitSuccessful)
		{
			bPushSuccessful = LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
		}

		Branch = DefaultBranchId;
	}

	// Attempt to release the locks if the push was successful - this is not fatal if it fails.
	if (bPushSuccessful && !Operation->GetKeepCheckedOut())
	{
		const FString UserId = LoreSourceControlCached::GetUserId();

		bReleaseSuccesful = LoreSourceControlAPI::RunLockFileReleaseAll(InContext.RepositoryRoot, Branch, UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles);
	}
	// Attempt to acquire the locks of the files that were added - they couldn't be locked before because they weren't in the Merkle Tree.
	if (bPushSuccessful && Operation->GetKeepCheckedOut())
	{
		TArray<FString> FilesToLock;
		for (const FLoreSourceControlState& State : OutContext.States)
		{
			if (!State.IsCheckedOut() && !State.IsDeleted())
			{
				FilesToLock.Add(State.GetFilename());
			}
		}

		if (FilesToLock.Num() > 0)
		{
			LoreSourceControlAPI::RunLockFileAcquire(InContext.RepositoryRoot, Branch, FilesToLock, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles);
		}
	}
	
	const FString Repository = FPaths::GetCleanFilename(InContext.RepositoryRoot);

	if (bCommitSuccessful)
	{
		const uint64 CreatedRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CreatedRevisionId);

		if (CreatedRevisionNumber != 0)
		{
			if (bPushSuccessful)
			{
				OutContext.SuccessMessage = (
					FText::Format(LOCTEXT("LoreCheckInWithPushSuccessWithSequence", "Created revision {0} for '{1}'"), FText::AsNumber(CreatedRevisionNumber), FText::FromString(Repository))
				);
			}
			else
			{
				OutContext.SuccessMessage = (
					FText::Format(LOCTEXT("LoreCheckInWithoutPushSuccessWithSequence", "Created local revision {0} for '{1}'"), FText::AsNumber(CreatedRevisionNumber), FText::FromString(Repository))
				);
			}
		}
		else if (CreatedRevisionId != FString())
		{
			if (bPushSuccessful)
			{
				OutContext.SuccessMessage = (
					FText::Format(LOCTEXT("LoreCheckInWithPushSuccessWithId", "Created revision '{0}' for '{1}'"), FText::FromString(CreatedRevisionId), FText::FromString(Repository))
				);
			}
			else
			{
				OutContext.SuccessMessage = (
					FText::Format(LOCTEXT("LoreCheckInWithoutPushSuccessWithId", "Created local revision '{0}' for '{1}'"), FText::FromString(CreatedRevisionId), FText::FromString(Repository))
				);
			}
		}
		else
		{
			if (bPushSuccessful)
			{
				OutContext.SuccessMessage = FText::Format(
					LOCTEXT("LoreCheckInWithPushSuccess", "Created revision for '{0}'"), FText::FromString(Repository)
				);
			}
			else
			{
				OutContext.SuccessMessage = FText::Format(
					LOCTEXT("LoreCheckInWithoutPushSuccess", "Created local revision for '{0}'"), FText::FromString(Repository)
				);
			}
		}
	}

	if (bCommitSuccessful && !bCommitTransient)
	{
		LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, false);
	}

	if (bCommitSuccessful && bPushSuccessful && !bCommitTransient)
	{
		LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot, CreatedRevisionId);
	}

	OutContext.AffectedFiles.Append(InContext.Files);
	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot, 1), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
	}
	else
	{
		LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot, 1), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	if (bCommitSuccessful && bPushSuccessful)
	{
		const uint64 CreatedRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CreatedRevisionId);

		const FString Message = FText::Format(
			LOCTEXT("MessageCheckInRemote", "Revision {0} created for '{1}' on '{2}' - {3} {3}|plural(one=file,other=files) submitted."),
				FText::AsNumber(CreatedRevisionNumber),
				FText::FromString(Repository),
				FText::FromString(Branch),
				FText::AsNumber(OutContext.AffectedFiles.Num())
		).ToString();
		OutContext.InfoMessages.Emplace(Message);
	}
	if (bCommitSuccessful && !bPushSuccessful)
	{
		const uint64 CreatedRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CreatedRevisionId);

		const FString Message = FText::Format(
			LOCTEXT("MessageCheckInLocal", "Revision {0} created locally for '{1}' on '{2}' - {3} {3}|plural(one=file,other=files) submitted."),
				FText::AsNumber(CreatedRevisionNumber),
				FText::FromString(Repository),
				FText::FromString(Branch),
				FText::AsNumber(OutContext.AffectedFiles.Num())
		).ToString();
		OutContext.InfoMessages.Emplace(Message);
	}

	OutContext.bCommandSuccessful = bCommitSuccessful;
	return OutContext.bCommandSuccessful;
}

bool FLoreCheckInWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return UpdateCachedStates(OutContext.States, /*bClearHistory*/true);
}

void FLoreCheckInWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FCheckIn, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FCheckIn>(InCommand.Operation);

	TStringBuilder<4096> Builder;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;

		if (!Output.SuccessMessage.IsEmpty())
		{
			Builder.Append(Output.SuccessMessage.ToString());
			Builder.Append(TEXT("\n"));
		}
	}

	if (Builder.Len() > 0)
	{
		// Remove unnecessary newline.
		Builder.RemoveSuffix(1);
	}

	Operation->SetSuccessMessage(FText::FromString(Builder.ToString()));
}



FName FLoreMarkForAddWorker::GetName() const
{
	return "MarkForAdd";
}

void FLoreMarkForAddWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreMarkForAddWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreMarkForAddWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FMarkForAdd, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FMarkForAdd>(InContext.Operation);

	OutContext.AffectedFiles = TSet<FString>(InContext.Files);
	if (OutContext.AffectedFiles.Num() > 0)
	{
		TArray<FString> Parameters;
		Parameters.Add(TEXT("--scan"));
		Parameters.Add(TEXT("--skip-lock-status"));
		Parameters.Add(TEXT("--skip-head-status"));

		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreMarkForAddWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreDeleteWorker::GetName() const
{
	return "Delete";
}

void FLoreDeleteWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bAutoCheckoutEnabled = FLoreSourceControlModule::Get().GetAutoCheckout();
}

bool FLoreDeleteWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreDeleteWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FDelete, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FDelete>(InContext.Operation);

	// Ensure the lock is still held by user.
	// When deleting an asset/actor, the action is first applied in-memory, accompanied by a checkout SCC operation.
	// When saving a delete, that is followed by:
	// - a revert SCC operation (which releases the lock) .
	// - a delete SCC operation (which needs to re-acquire the lock).
	// This odd sequence of events is due to the way Perforce works - it cannot delete a file that's currently checked out.
	if (bAutoCheckoutEnabled)
	{
		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
		if (!LoreSourceControlAPI::RunLockFileAcquire(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// Ensure all given files are successfully deleted.
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	for (const FString& File : InContext.Files)
	{
		if (PlatformFile.FileExists(*File) && !PlatformFile.DeleteFile(*File))
		{
			FString Filename = File;
			FPaths::MakePathRelativeTo(Filename, *InContext.RepositoryRoot);

			FFormatNamedArguments Args;
			Args.Add(TEXT("Filename"), FText::FromString(Filename));
			OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCannotDeleteExistingFile", "Could not delete file '{Filename}'."), Args).ToString());
			
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	OutContext.AffectedFiles = TSet<FString>(InContext.Files);
	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	const FString Message = FText::Format(
		LOCTEXT("MessageDelete", "Deleted {0} {0}|plural(one=file,other=files)."), FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreDeleteWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreRevertWorker::GetName() const
{
	return "Revert";
}

void FLoreRevertWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreRevertWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreRevertWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FRevert, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FRevert>(InContext.Operation);

#if LORE_ANALYTICS
	OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_All, Operation->IsRevertAll()));
#endif

	const bool bIsRevertAll = Operation->IsRevertAll();		// If doing a revert all, everything is reverted.
	const bool bIsSoftRevert = Operation->IsSoftRevert(); 	// If doing a soft revert, merely the lock is released.

	if (!bIsSoftRevert)
	{
		if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
		{
			const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
			if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
	}

	const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);
	const FString UserId = LoreSourceControlCached::GetUserId();

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		if (bIsRevertAll)
		{
			TSet<FString> LocalFileChanges;
			LoreSourceControlCached::GetLocalFileChanges(InContext.RepositoryRoot, LocalFileChanges);

			TSet<FString> PendingChanges;
			PendingChanges.Append(InContext.Files);
			PendingChanges.Append(InContext.FilesToSave);
			PendingChanges.Append(MoveTemp(LocalFileChanges));

			if (!LoreSourceControlPersonalBranch::RevertAll(InContext.RepositoryRoot, PendingChanges.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			if (!LoreSourceControlAPI::RunLockFileReleaseAll(InContext.RepositoryRoot, BranchId, UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}

			CleanupMergeConflictData(InContext.RepositoryRoot);
		}
		else if (bIsSoftRevert)
		{
			if (!LoreSourceControlAPI::RunLockFileReleaseOwn(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
		else
		{
			if (!LoreSourceControlAPI::RunFileResetToLastMerged(InContext.RepositoryRoot, BranchId, TArray<FString>{ TEXT("--theirs") }, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
			
			// TODO:
			// This commit might not be possible because of pending conflicts. This is not fatal.
			// However, for the time being the file will be reported as 'modified', not 'unchanged', even though it's the same hash as the parent branch.
			// The reason is that urc_branch_diff() doesn't take the local filesystem into account yet.
			if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				const FText& Message = LoreSourceControlTexts::GetAutoSaveRevertMessage();
				if (!LoreSourceControlPersonalBranch::AutoCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.Files, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
				{
					OutContext.bCommandSuccessful = false;
					return OutContext.bCommandSuccessful;
				}
			}

			if (!LoreSourceControlAPI::RunLockFileReleaseOwn(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}
		}
	}
	else
	{
		if (bIsRevertAll)
		{
			// There shouldn't be any file changes to revert, as we would have been on a personal branch.
			// However, there could be file locks that need to be released.
			if (!LoreSourceControlAPI::RunLockFileReleaseAll(InContext.RepositoryRoot, BranchId, UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}

			CleanupMergeConflictData(InContext.RepositoryRoot);
		}
		else if (bIsSoftRevert)
		{
			if (!LoreSourceControlAPI::RunLockFileReleaseOwn(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
		else
		{
			if (!LoreSourceControlAPI::RunFileUnstage(InContext.RepositoryRoot, TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			if (!LoreSourceControlAPI::RunFileReset(InContext.RepositoryRoot, TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			if (!LoreSourceControlAPI::RunLockFileReleaseOwn(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				// Not fatal.
			}
		}
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	const FString Message = FText::Format(
		LOCTEXT("MessageRevert", "Reverted {0} {0}|plural(one=file,other=files)."), FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreRevertWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateAssetRegistry(OutContext.States);
	
	return UpdateCachedStates(OutContext.States);
}



FName FLoreRevertUnchangedWorker::GetName() const
{
	return "RevertUnchanged";
}

void FLoreRevertUnchangedWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreRevertUnchangedWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreRevertUnchangedWorker::Execute);

	check(InContext.Operation->GetName() == GetName());

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);

	// An empty file list queries all locks in the repository.
	TSet<FString> LockedByYou;
	if (!LoreSourceControlAPI::RunLockFileStatusOwn(InContext.RepositoryRoot, BranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockedByYou))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	TArray<FString> UnchangedFiles;
	if (LockedByYou.Num() > 0)
	{
		TArray<FString> Parameters;
		Parameters.Add(TEXT("--scan"));
		Parameters.Add(TEXT("--skip-lock-status"));
		Parameters.Add(TEXT("--skip-head-status"));

		TArray<FLoreSourceControlState> LockedStates;
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			if (!LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, Parameters, LockedByYou.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockedStates))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
		else
		{
			if (!LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, LockedByYou.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockedStates))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}

		// Every state came via LockedByYou, so lock status is implied.
		for (const FLoreSourceControlState& State : LockedStates)
		{
			if (!State.IsModified() && !State.IsMerged())
			{
				UnchangedFiles.Add(State.GetFilename());
			}
		}
	}

	if (UnchangedFiles.Num() > 0)
	{
		if (!LoreSourceControlAPI::RunLockFileReleaseOwn(InContext.RepositoryRoot, BranchId, UnchangedFiles, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	const FString Message = FText::Format(
		LOCTEXT("MessageRevertUnchanged", "Reverted {0} unchanged {0}|plural(one=file,other=files)."), FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreRevertUnchangedWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreCopyWorker::GetName() const
{
	return "Copy";
}

void FLoreCopyWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreCopyWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreCopyWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FCopy, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FCopy>(InContext.Operation);

	// The editor already implements the Move as a 'Modified' + 'Add' since it replaces the old file with a redirector.
	// There will be no history preserved by Lore of this relationship.

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreCopyWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreSyncPreviewWorker::GetName() const
{
	return "SyncPreview";
}

void FLoreSyncPreviewWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreSyncPreviewWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreSyncPreviewWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FSyncPreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FSyncPreview>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
	{
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	FString Revision;
	if (Operation->IsHeadRevisionFlagSet())
	{
		// If no revision is explicitly given, the LoreLib will use head.
	}
	else
	{
		Revision = Operation->GetRevision();
	}

	const bool bIsLatestRevision = Revision.IsEmpty();
	if (bIsLatestRevision)
	{
		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);

		// CacheMinimalState just refreshed the remote head, also that of a personal branch's parent; only query when it is unknown.
		Revision = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchId);
		if (Revision.IsEmpty())
		{
			FLoreSourceControlBranchPtr Description;
			if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, BranchId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			Revision = Description->HeadRemote;
		}
	}

	FString RevisionId;
	if (!LoreSourceControlOperationsUtils::ResolveSyncRevision(InContext.RepositoryRoot, Revision, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionId))
	{
		// A revision that is not found fails without a reason, unless ResolveSyncRevision gave one.
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// The given revision may be any specifier LoreLib resolves (eg: '@6' or '<branch>@6'); continue with its id.
	Revision = RevisionId;

	// When the latest revision is the one to sync to, it was just asked from the server.
	const int32 NumErrors = OutContext.ErrorMessages.Num();
	if (!LoreSourceControlOperationsUtils::IsRevisionSyncable(InContext.RepositoryRoot, Revision, /*bInParentMustBeLatest*/!bIsLatestRevision, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		// Only fall back to the generic warning when no specific reason was given.
		if (OutContext.ErrorMessages.Num() == NumErrors)
	{
		const FString Warning = LOCTEXT("NoSyncPreview", "Could not perform an unexpected sync preview.").ToString();
		OutContext.WarningMessages.Add(Warning);
		}
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	TArray<FString> Files;
	TArray<uint64> Sizes;

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
		if (LoreSourceControlOperationsUtils::IsRevisionOnBranch(InContext.RepositoryRoot, Revision, BranchId))
		{
			if (!LoreSourceControlAPI::RunRevisionSynchronizePreview(InContext.RepositoryRoot, Revision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, Sizes))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
		else
		{
			const FString ParentBranchId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot, BranchId);
			if (!LoreSourceControlAPI::RunBranchMergeStartPreview(InContext.RepositoryRoot, ParentBranchId, Revision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, Sizes))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
	}
	else
	{
		if (!LoreSourceControlAPI::RunRevisionSynchronizePreview(InContext.RepositoryRoot, Revision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, Sizes))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	uint64 TransferSize = 0;
	for (uint64& Size : Sizes)
	{
		TransferSize += Size;
	}

	OutContext.AffectedFiles.Append(Files);

	OutContext.TransferSize = StaticCast<int64>(TransferSize);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreSyncPreviewWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreSyncPreviewWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FSyncPreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FSyncPreview>(InCommand.Operation);

	TArray<FString> AffectedFiles;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;
		AffectedFiles.Append(Output.AffectedFiles.Array());
	}
	Operation->SetAffectedFiles(MoveTemp(AffectedFiles));

	int64 TransferSize = 0;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;
		TransferSize += Output.TransferSize;
	}
	Operation->SetTransferSize(TransferSize);
}



FName FLoreSyncWorker::GetName() const
{
	return "Sync";
}

void FLoreSyncWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	// Grab all files not currently at head.
	TArray<FSourceControlStateRef> SCCStates = FLoreSourceControlModule::Get().GetProvider().GetCachedStateByPredicate(
		[&RepositoryRoot = InContext.RepositoryRoot](const FSourceControlStateRef& InState)
		{
			const bool bIsRelevant = !InState->IsCurrent();
			return bIsRelevant && FPathViews::IsParentPathOf(RepositoryRoot, InState->GetFilename());
		}
	);

	// Convert to Lore source control states.
	OutContext.States = CastStates(SCCStates);
}

bool FLoreSyncWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreSyncWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FSync, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FSync>(InContext.Operation);

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
	{
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const uint64 RevisionNumberCurrent = LoreSourceControlCached::GetRevisionNumber(
			LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot)
		);
		const uint64 RevisionNumberHeadLocal = LoreSourceControlCached::GetRevisionNumber(
			LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot)
		);
		const uint64 RevisionNumberHeadRemote = LoreSourceControlCached::GetRevisionNumber(
			LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot)
		);

		// When loading an older backup on the personal branch, make sure it's backed up so we can restore over it if the user starts making changes.
		if (RevisionNumberCurrent == RevisionNumberHeadLocal && RevisionNumberHeadRemote < RevisionNumberHeadLocal)
		{
			if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				// Not fatal.
			}
		}
	}

	TArray<FString> Parameters;
	if (Operation->IsForced())
	{
		Parameters.Add(TEXT("--force"));
		Parameters.Add(TEXT("--reset"));
	}

	FString Revision;
	if (Operation->IsHeadRevisionFlagSet())
	{
		// If no revision is explicitly given, the LoreLib will use head.
	}
	else if (Operation->IsLastSyncedFlagSet())
	{
		Revision = LoreSourceControlCached::GetLocalRevisionId(InContext.RepositoryRoot);
	}
	else
	{
		Revision = Operation->GetRevision();
	}

	// Make sure no stale conflict data remains.
	CleanupMergeConflictData(InContext.RepositoryRoot);

	// Determine the remote head revision.
	FString HeadRevisionId;

	// Determine the incoming revision.
	const bool bIsLatestRevision = Revision.IsEmpty();
	if (bIsLatestRevision)
	{
		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);

		// The sync preview before it refreshed the remote head, also that of a personal branch's parent; only query when it is unknown.
		Revision = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchId);
		if (Revision.IsEmpty())
		{
			FString RevisionLocal;
			FString RevisionRemote;
			if (!LoreSourceControlAPI::RunBranchHead(InContext.RepositoryRoot, BranchId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionLocal, RevisionRemote))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
			Revision = RevisionRemote.IsEmpty() ? RevisionLocal : RevisionRemote;
		}
		ensureMsgf(Revision != FString(), TEXT("This should not happen."));

		HeadRevisionId = Revision;
	}
	else
	{
		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);

		HeadRevisionId = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchId);
	}

	FString RevisionId;
	if (!LoreSourceControlOperationsUtils::ResolveSyncRevision(InContext.RepositoryRoot, Revision, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionId))
	{
		// A revision that is not found fails without a reason, unless ResolveSyncRevision gave one.
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// The given revision may be any specifier LoreLib resolves (eg: '@6' or '<branch>@6'); continue with its id.
	Revision = RevisionId;

	// When the latest revision is the one to sync to, it was just asked from the server.
	// A sync to the last synced revision keeps merging in the parent's latest revision, as it did before.
	const bool bParentMustBeLatest = !bIsLatestRevision && !Operation->IsLastSyncedFlagSet();
	const int32 NumErrors = OutContext.ErrorMessages.Num();
	if (!LoreSourceControlOperationsUtils::IsRevisionSyncable(InContext.RepositoryRoot, Revision, bParentMustBeLatest, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		// Only fall back to the generic warning when no specific reason was given.
		if (OutContext.ErrorMessages.Num() == NumErrors)
	{
		const FString Warning = LOCTEXT("NoSync", "Could not perform an unexpected sync.").ToString();
		OutContext.WarningMessages.Add(Warning);
		}
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// If the revision has compatibility metadata attached, ensure our editor can handle it.
	if (!LoreSourceControlHelpers::IsCompatibleRevision(InContext.RepositoryRoot, Revision, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	FString SyncedRevisionId;	// Sync on default or personal branch.
	FString MergedRevisionId;	// Sync (merge) on personal branch.
	FString StagedRevisionId;	// Sync (merge) on personal branch.
	FString CreatedRevisionId;	// Sync (merge) on personal branch.
	bool bSyncedPersonalRevision = false;	// Sync to a revision of the personal branch itself.

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
		if (LoreSourceControlOperationsUtils::IsRevisionOnBranch(InContext.RepositoryRoot, Revision, BranchId))
		{
			if (!LoreSourceControlAPI::RunRevisionSynchronize(InContext.RepositoryRoot, Revision, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, SyncedRevisionId))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
			bSyncedPersonalRevision = true;
		}
		else
		{
			const FString BranchToMergeId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot, BranchId);
			const FString BranchToMergeName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, BranchToMergeId);
			const FText Message = LoreSourceControlTexts::GetAutoSaveMergeMessage(BranchToMergeName); // This automatically commits the merge state if no conflicts are encountered.
			if (!LoreSourceControlAPI::RunBranchMergeStart(InContext.RepositoryRoot, BranchToMergeId, Revision, Message.ToString(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, MergedRevisionId, StagedRevisionId, CreatedRevisionId))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}
	}
	else
	{
		if (!LoreSourceControlAPI::RunRevisionSynchronize(InContext.RepositoryRoot, Revision, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, SyncedRevisionId))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, /*bRewound*/false);
		LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot, SyncedRevisionId);
	}
	else
	{
		LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, SyncedRevisionId != HeadRevisionId && SyncedRevisionId != FString());
		LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot, SyncedRevisionId);
	}

	if (OutContext.States.Num() > 0)
	{
		for (const FLoreSourceControlState& State : OutContext.States)
		{
			OutContext.AffectedFiles.Add(State.GetFilename());
		}
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	if (UE_GET_LOG_VERBOSITY(LogSourceControl) >= ELogVerbosity::Verbose)
	{
		OutContext.bConflictResolution = ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}
	else
	{
		OutContext.bConflictResolution = ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States);
	}

	if (OutContext.bConflictResolution)
	{
		const TSet<FString> PreserveMineExtensions = { TEXT("uproject"), TEXT("uefnproject"), TEXT("uplugin"), TEXT("uref") };

		// UCS-14920
		// 
		// After syncing, the editor may attempt to reload the world and/or project.
		// If this happens, it requires these files to not have conflict markers.
		// Ideally, we'd be able to instruct LoreLib to treat these files as binary, resulting in mine/theirs behavior.
		// However, that's not possible right now and LoreLib will treat any textual file as mergeable and will insert
		// conflict markers if necessary.
		//
		// As a workaround, we will preserve these files as the 'mine' version, which is the LoreLib default for
		// binary files (e.g.: keep the user version in-tact to avoid data loss).
		//
		// The file will still show up in the Conflict Resolution dialog where the user can choose between mine/theirs.
		//
		// Once we can instruct LoreLib to treat these files as binary, the workaround below can be removed.

		TArray<FString> PreserveMineFiles;
		for (const FLoreSourceControlState& State : OutContext.States)
		{
			if (State.IsConflicted())
			{
				const FString Extension = FPaths::GetExtension(State.GetFilename(), /*bIncludeDot=*/false);
				if (PreserveMineExtensions.Contains(Extension))
				{
					PreserveMineFiles.Add(State.GetFilename());
				}
			}
		}

		if (PreserveMineFiles.Num() > 0)
		{
			IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
			for (const FString& File : PreserveMineFiles)
			{
				const FString& SourceFile = LoreSourceControlUtils::GetConflictFilePathMine(File);
				if (FPaths::FileExists(SourceFile))
				{
					PlatformFile.CopyFile(*File, *SourceFile);
				}
			}
		}
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	// Determine message to display.
	FText FormatText;
	if (OutContext.bConflictResolution)
	{
		FormatText = LOCTEXT("MessageSyncMergeConflict", "Revision {0} retrieved on '{1}' - {2} {2}|plural(one=file,other=files) updated - awaiting conflict resolution.");
	}
	else if (StagedRevisionId.Len() > 0 && CreatedRevisionId.Len() == 0)
	{
		FormatText = LOCTEXT("MessageSyncMerge", "Revision {0} retrieved on '{1}' - {2} {2}|plural(one=file,other=files) updated - awaiting merge.");
	}
	else if (bSyncedPersonalRevision)
	{
		// The revision is one of the personal branch, whose numbers continue from its branch point: the name of the parent branch ({1}) does not apply.
		FormatText = LOCTEXT("MessageSyncPersonal", "Revision {0} retrieved on your personal branch - {2} {2}|plural(one=file,other=files) updated.");
	}
	else
	{
		FormatText = LOCTEXT("MessageSync", "Revision {0} retrieved on '{1}' - {2} {2}|plural(one=file,other=files) updated.");
	}

	// A merge reports the parent revision it took.
	const uint64 RevisionNumber = LoreSourceControlCached::GetRevisionNumber(MergedRevisionId.IsEmpty() ? Revision : MergedRevisionId);
	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);

	// The merge takes the parent's latest revision, which can be newer than the one that was asked for.
	if (!MergedRevisionId.IsEmpty() && MergedRevisionId != Revision && !Operation->IsHeadRevisionFlagSet() && !Operation->IsLastSyncedFlagSet())
	{
		OutContext.InfoMessages.Emplace(FText::Format(
			LOCTEXT("MessageSyncNewerRevision", "Revision {0} is no longer the latest on '{1}': revision {2} was retrieved instead."),
			FText::AsNumber(LoreSourceControlCached::GetRevisionNumber(Revision)),
			FText::FromString(BranchName),
			FText::AsNumber(RevisionNumber)
		).ToString());
	}

	const FString Message = FText::Format(
		FormatText,
		FText::AsNumber(RevisionNumber),
		FText::FromString(BranchName),
		FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreSyncWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateAssetRegistry(OutContext.States);
	UpdateCachedStates(OutContext.States, /*bClearHistory*/true);

	return true;
}



FName FLoreUpdateStatusWorker::GetName() const
{
	return "UpdateStatus";
}

void FLoreUpdateStatusWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreUpdateStatusWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreUpdateStatusWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FUpdateStatus, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FUpdateStatus>(InContext.Operation);

#if LORE_ANALYTICS
	OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_All, Operation->ShouldCheckAllFiles()));
	OutContext.Labels.Emplace(FAnalyticsEventAttribute(ID_Label_History, Operation->ShouldUpdateHistory()));
#endif

	TSet<FString> InputFiles(InContext.Files);

	TSet<FString> RequestedDirectories;
	TSet<FString> RequestedFiles;

	const bool bCheckAllFiles = Operation->ShouldCheckAllFiles();
	if (bCheckAllFiles)
	{
		// Checking all files scans every file below the requested directories, or the whole repository when none (or the root) is requested.
		for (const FString& File : InputFiles)
		{
			if (Operation->IsDirectoryPath(File))
			{
				if (FPaths::IsSamePath(File, InContext.RepositoryRoot))
				{
					RequestedDirectories.Reset();
					break;
				}
				RequestedDirectories.Add(File);
			}
		}
		if (RequestedDirectories.IsEmpty())
		{
			RequestedDirectories.Add(InContext.RepositoryRoot);
		}
	}
	else
	{
		RequestedDirectories.Reserve(InputFiles.Num());
		RequestedFiles.Reserve(InputFiles.Num());

		for (const FString& File : InputFiles)
		{
			if (Operation->IsDirectoryPath(File))
			{
				RequestedDirectories.Add(File);
			}
			else
			{
				RequestedFiles.Add(File);
			}
		}
	}

	// Opened files are the staged ones; request them explicitly so they get scanned.
	if (Operation->ShouldGetOpenedOnly())
	{
		// All staged files.
		{
			TSet<FString> StagedFiles;
			if (!LoreSourceControlAPI::RunRepositoryStatusStaged(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, StagedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			RequestedFiles.Append(StagedFiles);
		}

		// All changed files on the personal branch.
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			const FString BranchPoint = LoreSourceControlCached::GetBranchPoint(InContext.RepositoryRoot);
			const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot);

			TArray<FString> BranchFiles;
			TArray<FString> BranchActions;
			if (!LoreSourceControlAPI::RunRevisionDiff(InContext.RepositoryRoot, BranchPoint, BranchHeadIdLocal, TArray<FString>{ TEXT("--raw") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BranchFiles, BranchActions))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			RequestedFiles.Append(BranchFiles);
		}

		// All files locked by the user.
		{
			const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);

			TSet<FString> LockedByYou;
			if (!LoreSourceControlAPI::RunLockFileStatusOwn(InContext.RepositoryRoot, BranchId, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockedByYou))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			RequestedFiles.Append(LockedByYou);
		}
	}

	// Avoid unintentional repository wide status scan.
	if (!bCheckAllFiles && RequestedDirectories.IsEmpty() && RequestedFiles.IsEmpty())
	{
		OutContext.bCommandSuccessful = true;
		return OutContext.bCommandSuccessful;
	}

	// If updating a directory, explicitly add all known modified files in that directory to the list of input files.
	// This is to ensure an FSourceControlState is returned for them.
	const bool bCheckChangedFilesUnderDirectory = (RequestedDirectories.Num() > 0);
	if (bCheckChangedFilesUnderDirectory)
	{
		TSet<FString> LocalFileChanges(InContext.FilesToSave); // Uncommitted saved files are not reported by the unscanned directory status.
		if (LoreSourceControlCached::GetLocalFileChanges(InContext.RepositoryRoot, LocalFileChanges) > 0)
		{
			RequestedFiles.Reserve(RequestedFiles.Num() + LocalFileChanges.Num());

			for (const FString& File : LocalFileChanges)
			{
				for (const FString& Directory : RequestedDirectories)
				{
					if (FPathViews::IsParentPathOf(Directory, File))
					{
						RequestedFiles.Add(File);
						break;
					}
				}
			}
		}
	}


	TArray<FString> Parameters = DefaultStatusParameters(InContext.RepositoryRoot);

	// If merely the modified state needs to be updated, the lock state doesn't have to be queried.
	if (Operation->ShouldUpdateModifiedState())
	{
		Parameters.Add(TEXT("--skip-lock-status"));
	}

	// Directories are not scanned, as that would walk every file below them; only their staged and dirty files are reported.
	// Checking all files is an explicit request for a scan of the whole repository, so it does scan.
	// Files, including the known modified files below the requested directories, are scanned.
	TArray<FString> ParametersForFiles = Parameters;
	TArray<FString> ParametersForDirectories = Parameters;

	TArray<FLoreSourceControlState> FileStatesFromDirectories;
	TArray<FLoreSourceControlState> FileStates;

	bool bDirectoriesSuccessful = true;
	bool bFilesSuccessful = true;
	
	if (!bCheckAllFiles)
	{
		ParametersForDirectories.Remove(TEXT("--scan"));
	}

	const bool bDoDirectoryStatus = RequestedDirectories.Num() > 0;
	const bool bDoFileStatus = RequestedFiles.Num() > 0;

	TArray<FString> DirectoryMessages, DirectoryWarnings, DirectoryErrors;
	TArray<FString> FileMessages, FileWarnings, FileErrors;

	TArray<UE::Tasks::TTask<bool>> Tasks;

	// The unscanned directory status is a read in Lore, so it runs alongside the scanning file status.
	UE::Tasks::TTask<bool> DirectoryTask;
	if (bDoDirectoryStatus)
	{
		DirectoryTask = UE::Tasks::Launch(
			UE_SOURCE_LOCATION,
			[&InContext, &ParametersForDirectories, &RequestedDirectories, &DirectoryMessages, &DirectoryWarnings, &DirectoryErrors, &FileStatesFromDirectories]()
			{
				if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
				{
					return LoreSourceControlAPI::RunBranchStatus(InContext.RepositoryRoot, ParametersForDirectories, RequestedDirectories.Array(), DirectoryMessages, DirectoryWarnings, DirectoryErrors, FileStatesFromDirectories);
				}
				else
				{
					return LoreSourceControlAPI::RunRepositoryStatus(InContext.RepositoryRoot, ParametersForDirectories, RequestedDirectories.Array(), DirectoryMessages, DirectoryWarnings, DirectoryErrors, FileStatesFromDirectories);
				}
			},
			LowLevelTasks::ETaskPriority::Normal
		);
		Tasks.Add(DirectoryTask);
	}

	UE::Tasks::TTask<bool> FileTask;
	if (bDoFileStatus)
	{
		FileTask = UE::Tasks::Launch(
			UE_SOURCE_LOCATION,
			[&InContext, &ParametersForFiles, &RequestedFiles, &FileMessages, &FileWarnings, &FileErrors, &FileStates]()
			{
				if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
				{
					return LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, ParametersForFiles, RequestedFiles.Array(), FileMessages, FileWarnings, FileErrors, FileStates);
				}
				else
				{
					return LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, ParametersForFiles, RequestedFiles.Array(), FileMessages, FileWarnings, FileErrors, FileStates);
				}
			},
			LowLevelTasks::ETaskPriority::Normal
		);
		Tasks.Add(FileTask);
	}

	UE::Tasks::Wait(Tasks);

	if (bDoDirectoryStatus)
	{
		bDirectoriesSuccessful = DirectoryTask.GetResult();

		OutContext.InfoMessages.Append(MoveTemp(DirectoryMessages));
		OutContext.WarningMessages.Append(MoveTemp(DirectoryWarnings));
		OutContext.ErrorMessages.Append(MoveTemp(DirectoryErrors));
	}

	if (bDoFileStatus)
	{
		bFilesSuccessful = FileTask.GetResult();

		OutContext.InfoMessages.Append(MoveTemp(FileMessages));
		OutContext.WarningMessages.Append(MoveTemp(FileWarnings));
		OutContext.ErrorMessages.Append(MoveTemp(FileErrors));
	}

	OutContext.bCommandSuccessful = bDirectoriesSuccessful && bFilesSuccessful;

	// A file reported by both queries keeps its scanned state.
	{
		TSet<FString> ScannedFiles;
		ScannedFiles.Reserve(FileStates.Num());
		for (const FLoreSourceControlState& State : FileStates)
		{
			ScannedFiles.Add(State.GetFilename());
		}

		// Add files.
		OutContext.States = MoveTemp(FileStates);
		
		// Add files gathered via directories.
		for (FLoreSourceControlState& State : FileStatesFromDirectories)
		{
			if (!ScannedFiles.Contains(State.GetFilename()))
			{
				OutContext.States.Emplace(MoveTemp(State));
			}
		}
	}

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		if (!LoreSourceControlPersonalBranch::Verify(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (Operation->ShouldUpdateHistory())
	{
		FString Revision;
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
			const FString BranchParentId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot, BranchId);
			const FString BranchParentHeadId = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchParentId);

			// Start at the head of the parent branch.
			Revision = BranchParentHeadId;
		}
		else
		{
			// Start at the head.
			Revision = FString();
		}

		const int32 NumStates = OutContext.States.Num();
		TArray<TArray<FString>> PerStateMessages;
		TArray<TArray<FString>> PerStateWarnings;
		TArray<TArray<FString>> PerStateErrors;
		PerStateMessages.SetNum(NumStates);
		PerStateWarnings.SetNum(NumStates);
		PerStateErrors.SetNum(NumStates);

		ParallelFor(NumStates,
			[&InContext, &OutContext, &Revision, &PerStateMessages, &PerStateWarnings, &PerStateErrors](int32 Index)
			{
				if (OutContext.States[Index].IsSourceControlled() && !OutContext.States[Index].IsAdded())
				{
					LoreSourceControlAPI::RunFileHistory(InContext.RepositoryRoot, Revision, OutContext.States[Index].GetFilename(), MAX_uint32, MAX_uint32, PerStateMessages[Index], PerStateWarnings[Index], PerStateErrors[Index], OutContext.States[Index].History);
				}
				else if (OutContext.States[Index].IsUnknown())
				{
					// A file whose delete was checked in is unknown but has history; a file that never existed has none, which isn't an error.
					// The search for it is capped, as it would otherwise walk the whole branch history.
					TArray<FString> DummyMessages;
					TArray<FString> DummyWarnings;
					TArray<FString> DummyErrors;
					LoreSourceControlAPI::RunFileHistory(InContext.RepositoryRoot, Revision, OutContext.States[Index].GetFilename(), MAX_uint32, 10, DummyMessages, DummyWarnings, DummyErrors, OutContext.States[Index].History);
				}
			}
		);

		for (int32 Index = 0; Index < NumStates; ++Index)
		{
			OutContext.InfoMessages.Append(MoveTemp(PerStateMessages[Index]));
			OutContext.WarningMessages.Append(MoveTemp(PerStateWarnings[Index]));
			OutContext.ErrorMessages.Append(MoveTemp(PerStateErrors[Index]));
		}
	}

	if (UE_GET_LOG_VERBOSITY(LogSourceControl) >= ELogVerbosity::Verbose)
	{
		ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}
	else
	{
		ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States);
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	return OutContext.bCommandSuccessful;
}

bool FLoreUpdateStatusWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreGetSubmittedChangelistsWorker::GetName() const
{
	return "GetSubmittedChangelists";
}

void FLoreGetSubmittedChangelistsWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetSubmittedChangelistsWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetSubmittedChangelistsWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FGetSubmittedChangelists, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FGetSubmittedChangelists>(InContext.Operation);

	TArray<FLoreSourceControlSnapshotRef>& Revisions = OutContext.Revisions;

	FString Branch = Operation->GetBranch().IsEmpty() ? LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot) : Operation->GetBranch();

	FString RevisionOffset;
	Operation->ShouldUsePaginationRevisionOffset(RevisionOffset);

	int32 PaginationOffset = 0;
	Operation->ShouldUsePaginationOffset(PaginationOffset);

	int32 PaginationLimit = 0;
	Operation->ShouldUsePaginationLimit(PaginationLimit);

	FDateTime DateFrom = FDateTime::MinValue();
	Operation->ShouldFilterByDateFrom(DateFrom);

	FDateTime DateTo = FDateTime::MaxValue();
	Operation->ShouldFilterByDateTo(DateTo);

	// Update branch heads.
	FLoreSourceControlBranchPtr Description;
	LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, Branch, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description);

	const FString BranchHeadIdLocal = Description.IsValid() ? Description->HeadLocal : LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot, Branch);
	const FString BranchHeadIdRemote = Description.IsValid() ? Description->HeadRemote : LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, Branch);

	const FString RequestBranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot, Branch);
	const FString CurrentBranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);

	bool bUseLocal = false;

	if (RequestBranchId == CurrentBranchId)
	{
		// Current branch with unpushed revisions lists its local revisions, even when divergent so the local revisions can be synced to.
		// A branch that was never pushed isn't reported as ahead.
		const bool bLocalAhead = LoreSourceControlCached::GetLocalAhead(InContext.RepositoryRoot);
		const bool bNeverPushed = BranchHeadIdRemote.IsEmpty();
		bUseLocal = bLocalAhead || bNeverPushed;
	}
	else
	{
		// Another branch is being queried.
		// - Use local if it was never pushed by anyone.
		if (BranchHeadIdRemote.IsEmpty())
		{
			bUseLocal = true;
		}
		// - Use local if its local head was never pushed.
		else if (BranchHeadIdRemote != BranchHeadIdLocal && !BranchHeadIdLocal.IsEmpty())
		{
			const bool bLocalHeadPushed = LoreSourceControlHelpers::IsRevisionPushed(InContext.RepositoryRoot, BranchHeadIdLocal, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
			bUseLocal = !bLocalHeadPushed;
		}
	}

	if (RevisionOffset.Len() > 0)
	{
		Branch.Empty();
	}
	else if (PaginationOffset > 0)
	{
		RevisionOffset = FString::Printf(TEXT("%s@%d"), *Branch, PaginationOffset);
		Branch.Empty();
	}

	const uint64 Date = (DateFrom != FDateTime::MaxValue() && DateFrom != FDateTime::MinValue()) ? DateFrom.ToUnixTimestamp() * 1000 : 0;
	if (BranchHeadIdRemote != FString() && !bUseLocal)
	{
		// Avoid querying the cache if we have a date filter.
		// Filtered requests end up contacting the server until we reach 
		// - the branching point or
		// - the initial commit.
		// with a date filter set on moderately sized projects won't happen
		// so limit cache checking when there is no date filter.
		if (DateFrom == FDateTime::MinValue())
		{
			Revisions = LoreSourceControlCached::GetRevisions(InContext.RepositoryRoot, RevisionOffset.IsEmpty() ? BranchHeadIdRemote : RevisionOffset);
		}

		if (Revisions.Num() > 0 && LoreSourceControlHelpers::IsEmptyOrZeros(Revisions.Last()->ParentIdSelf))
		{
			// Found complete cached results.
			OutContext.bCommandSuccessful = true;
		}
		else
		{
			Revisions.Empty();

			const TArray<FString> Parameters = { TEXT("--remote") };
			OutContext.bCommandSuccessful = LoreSourceControlAPI::RunRevisionHistory(InContext.RepositoryRoot, Branch, RevisionOffset, PaginationLimit, Date, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Revisions);
		}
	}
	else
	{
		if (DateFrom == FDateTime::MinValue())
		{
			Revisions = LoreSourceControlCached::GetRevisions(InContext.RepositoryRoot, RevisionOffset.IsEmpty() ? BranchHeadIdLocal : RevisionOffset);
		}

		if (Revisions.Num() > 0 && LoreSourceControlHelpers::IsEmptyOrZeros(Revisions.Last()->ParentIdSelf))
		{
			// Found complete cached results.
			OutContext.bCommandSuccessful = true;
		}
		else
		{
			Revisions.Empty();

			const TArray<FString> Parameters = { TEXT("--local") };
			OutContext.bCommandSuccessful = LoreSourceControlAPI::RunRevisionHistory(InContext.RepositoryRoot, Branch, RevisionOffset, PaginationLimit, Date, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Revisions);
		}
	}

	if (Revisions.Num() > PaginationLimit && PaginationLimit > 0)
	{
		Revisions.SetNum(PaginationLimit);
	}

	if (Revisions.Num() > 0)
	{
		// The `PromotedFromSequence` field is used by Skein and by Lore snapshots created using the MigrationCLI.
		// The `PromotedFromId` field is used by Lore.
		// The editor expects `PromotedFromSequence` for now, so resolve the ids to revision numbers.

		for (FLoreSourceControlSnapshotRef& Revision : Revisions)
		{
			if (Revision->PromotedFromId.Len() > 0)
			{
				Revision->PromotedFromSequence = LoreSourceControlCached::GetRevisionNumber(Revision->PromotedFromId);
			}
		}
	}

	if (Revisions.Num() > 0)
	{
		// The `bIsSkipped` field was set by the server on Skein whenever a revision got restored.
		// However, this is not possible in Lore since revision data is immutable. Determine the flag value dynamically instead. 
	
		int64 PromotedFrom = 0;

		for (FLoreSourceControlSnapshotRef& Revision : Revisions)
		{
			if (PromotedFrom > 0)
			{
				if (Revision->Sequence == PromotedFrom)
				{
					// Encountered the revision that got restored.
					// Stop marking 'bIsSkipped' as 'true'.
					PromotedFrom = 0;
				}
				else
				{
					// Anything in between got skipped.
					Revision->bIsSkipped = true;
				}
			}

			if (PromotedFrom == 0)
			{
				if (Revision->PromotedFromSequence > 0)
				{
					// Encountered a revision that's the result of a restore.
					// Start marking 'bIsSkipped' as 'true'.
					PromotedFrom = Revision->PromotedFromSequence;
				}
			}
		}
	}

	if (Revisions.Num() > 0)
	{
		const FString UserId = LoreSourceControlCached::GetUserId();

		const bool bOwned = Operation->ShouldFilterByOwned();

		TArray<FLoreSourceControlSnapshotRef> FilteredRevisions;
		FilteredRevisions.Reserve(Revisions.Num());

		for (FLoreSourceControlSnapshotRef& Revision : Revisions)
		{
			if (DateFrom != FDateTime::MinValue())
			{
				if (Revision->CreatedAt < DateFrom)
				{
					continue;
				}
			}
			if (DateTo != FDateTime::MaxValue())
			{
				if (Revision->CreatedAt > DateTo)
				{
					continue;
				}
			}
			if (bOwned)
			{
				if (UserId.IsEmpty())
				{
					continue;
				}
				if (UserId != Revision->CreatedById && UserId != Revision->CommittedById)
				{
					continue;
				}
			}

			FilteredRevisions.Emplace(Revision);
		}

		Swap(Revisions, FilteredRevisions);
	}

	// A local history lists its unpushed revisions first, down to the first one the remote has.
	if (Revisions.Num() > 0)
	{
		// The `bIsUnpushed` field is not returned by the server but needs to be calculated.

		int64 PushedRevisionNumber = bUseLocal ? 0 : MAX_int64;

		if (bUseLocal)
		{
			// When viewing a local list, look for the first revision that exists on the remote.
			// This operation becomes potentially expensive if the user never pushed for a long period of time!
			for (FLoreSourceControlSnapshotRef& Revision : Revisions)
			{
				TArray<FString> DummyMessages;
				TArray<FString> DummyWarnings;
				TArray<FString> DummyErrors;
				if (LoreSourceControlHelpers::IsRevisionPushed(InContext.RepositoryRoot, Revision->Id, DummyMessages, DummyWarnings, DummyErrors) || !DummyErrors.IsEmpty())
				{
					PushedRevisionNumber = Revision->Sequence;
					break;
				}
			}
		}

		// Update the flag on all revisions (cache correctness).
		for (FLoreSourceControlSnapshotRef& Revision : Revisions)
		{
			Revision->bIsUnpushed = (Revision->Sequence > PushedRevisionNumber);
		}
	}

	return OutContext.bCommandSuccessful;
}

bool FLoreGetSubmittedChangelistsWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetSubmittedChangelistsWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetSubmittedChangelists, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetSubmittedChangelists>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;

		for (const FLoreSourceControlSnapshotRef& Revision : Output.Revisions)
		{
			TSharedPtr<ISourceControlChangelist> Changelist = MakeShared<FLoreSourceControlChangelist>(Revision.Get());

			Operation->AddSubmittedChangelist(Changelist.ToSharedRef());
		}
	}
}



FName FLoreGetChangelistDetailsWorker::GetName() const
{
	return "GetChangelistDetails";
}

void FLoreGetChangelistDetailsWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetChangelistDetailsWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetChangelistDetailsWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FGetChangelistDetails, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FGetChangelistDetails>(InContext.Operation);

	FLoreSourceControlSnapshotPtr Revision;
	if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, Operation->GetChangelistNumber(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Revision))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString BranchName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, Revision->BranchId);

	TArray<TMap<FString, FString>> Details;
	Details.Add(TMap<FString, FString>());
	Details[0].Add(TEXT("id"), Revision->Id);
	Details[0].Add(TEXT("branch_id"), Revision->BranchId);
	Details[0].Add(TEXT("branch_name"), BranchName);
	Details[0].Add(TEXT("message"), Revision->Message);
	Details[0].Add(TEXT("created_by"), Revision->CreatedBy);
	Details[0].Add(TEXT("created_by_id"), Revision->CreatedById);
	Details[0].Add(TEXT("committed_by"), Revision->CommittedBy);
	Details[0].Add(TEXT("committed_by_id"), Revision->CommittedById);
	Details[0].Add(TEXT("merged_by"), Revision->MergedBy);
	Details[0].Add(TEXT("merged_by_id"), Revision->MergedById);
	Details[0].Add(TEXT("created_at"), Revision->CreatedAt.ToString());
	Details[0].Add(TEXT("sequence"), FString::Printf(TEXT("%llu"), Revision->Sequence));
	Details[0].Add(TEXT("size"), FString::Printf(TEXT("%llu"), Revision->Size));
	Details[0].Add(TEXT("is_skipped"), Revision->bIsSkipped ? TEXT("True") : TEXT("False"));
	Details[0].Add(TEXT("promoted_from_sequence"), FString::Printf(TEXT("%lld"), Revision->PromotedFromSequence));

	OutContext.ChangelistDetails = MoveTemp(Details);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetChangelistDetailsWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetChangelistDetailsWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetChangelistDetails, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetChangelistDetails>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;
		Operation->SetChangelistDetails(MoveTemp(Output.ChangelistDetails));
	}
}



FName FLoreGetChangedFilesWorker::GetName() const
{
	return "GetChangedFiles";
}

void FLoreGetChangedFilesWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetChangedFilesWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetChangedFilesWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FGetChangedFiles, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FGetChangedFiles>(InContext.Operation);

	const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(InContext.RepositoryRoot);
	if (!FPaths::IsSamePath(RepositoryRoot, InContext.RepositoryRoot))
	{
		OutContext.bCommandSuccessful = true;
		return OutContext.bCommandSuccessful;
	}

	const FString& BaseRevision = Operation->GetBaseRevision();
	const FString& TargetRevision = Operation->GetTargetRevision();

	FLoreSourceControlSnapshotPtr BaseInfo;
	if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, BaseRevision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BaseInfo))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	FLoreSourceControlSnapshotPtr TargetInfo;
	if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, TargetRevision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, TargetInfo))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (BaseInfo->Id == TargetInfo->Id)
	{
		OutContext.bCommandSuccessful = true;
		return OutContext.bCommandSuccessful;
	}

	// Sequences are conclusive within a branch; across branches only the creation time orders revisions.
	const bool bIsBaseNewer = (BaseInfo->BranchId == TargetInfo->BranchId) ? (BaseInfo->Sequence > TargetInfo->Sequence) : (BaseInfo->CreatedAt > TargetInfo->CreatedAt);
	if (bIsBaseNewer)
	{
		OutContext.ErrorMessages.Add(
			FText::Format(LOCTEXT("LoreGetChangedFilesBaseNotOlder", "Base revision '{0}' is not older than target revision '{1}'."), FText::FromString(BaseRevision), FText::FromString(TargetRevision)).ToString()
		);
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Not --raw: it drops entries whose content hash is unchanged, which includes pure moves.
	TArray<FString> Files;
	TArray<FString> Actions;
	TArray<FString> FilesFrom;
	if (!LoreSourceControlAPI::RunRevisionDiff(InContext.RepositoryRoot, BaseInfo->Id, TargetInfo->Id, TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, FilesFrom, Actions))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const auto AddChangedFile = [&OutContext](const FString& InFile, FGetChangedFiles::EAction InAction)
	{
		FGetChangedFiles::FChangedFile& ChangedFile = OutContext.ChangedFiles.AddDefaulted_GetRef();
		ChangedFile.Filename = InFile;
		ChangedFile.Action = InAction;

		FPaths::NormalizeFilename(ChangedFile.Filename);
	};

	for (int32 Index = 0; Index < Files.Num(); ++Index)
	{
		const FString& Action = Actions[Index];
		if (Action == TEXT("add") || Action == TEXT("copy"))
		{
			AddChangedFile(Files[Index], FGetChangedFiles::EAction::Added);
		}
		else if (Action == TEXT("delete"))
		{
			AddChangedFile(Files[Index], FGetChangedFiles::EAction::Deleted);
		}
		else if (Action == TEXT("move"))
		{
			AddChangedFile(FilesFrom[Index], FGetChangedFiles::EAction::Deleted);
			AddChangedFile(Files[Index], FGetChangedFiles::EAction::Added);
		}
		else
		{
			AddChangedFile(Files[Index], FGetChangedFiles::EAction::Modified);
		}
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetChangedFilesWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetChangedFilesWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetChangedFiles, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetChangedFiles>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;
		Operation->InternalSetChangedFiles(MoveTemp(Output.ChangedFiles));
	}
}



FName FLoreGetWorkspaceRevisionWorker::GetName() const
{
	return "GetWorkspaceRevision";
}

void FLoreGetWorkspaceRevisionWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetWorkspaceRevisionWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetWorkspaceRevisionWorker::Execute);

	check(InContext.Operation->GetName() == GetName());

	const FString RepositoryRoot = LoreSourceControlUtils::FindRepositoryRoot(InContext.RepositoryRoot);
	if (!FPaths::IsSamePath(RepositoryRoot, InContext.RepositoryRoot))
	{
		OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreWorkspaceRevisionNotARepository", "'{0}' is not a repository."), FText::FromString(InContext.RepositoryRoot)).ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	OutContext.Revision = LoreSourceControlCached::GetLocalRevisionId(InContext.RepositoryRoot);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetWorkspaceRevisionWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetWorkspaceRevisionWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetWorkspaceRevision, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetWorkspaceRevision>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;
		Operation->InternalSetRevision(MoveTemp(Output.Revision));
	}
}



FName FLoreCompareRevisionsWorker::GetName() const
{
	return "CompareRevisions";
}

void FLoreCompareRevisionsWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreCompareRevisionsWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreCompareRevisionsWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FCompareRevisions, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FCompareRevisions>(InContext.Operation);

	// Revision strings are passed on as-is, so any specifier LoreLib resolves works (eg: '@6' on the current branch, or '<branch>@6').
	FLoreSourceControlSnapshotPtr Info;
	if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, Operation->GetRevision(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Info))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	FLoreSourceControlSnapshotPtr OtherInfo;
	if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, Operation->GetOtherRevision(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OtherInfo))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (Info->Id == OtherInfo->Id)
	{
		OutContext.Order = FCompareRevisions::EOrder::Same;
	}
	else if (Info->BranchId == OtherInfo->BranchId)
	{
		// Sequences are conclusive within a branch.
		OutContext.Order = Info->Sequence < OtherInfo->Sequence ? FCompareRevisions::EOrder::Older : FCompareRevisions::EOrder::Newer;
	}
	else if (Info->CreatedAt != OtherInfo->CreatedAt)
	{
		// Across branches only the creation time orders revisions.
		OutContext.Order = Info->CreatedAt < OtherInfo->CreatedAt ? FCompareRevisions::EOrder::Older : FCompareRevisions::EOrder::Newer;
	}
	else
	{
		OutContext.Order = FCompareRevisions::EOrder::Same;
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreCompareRevisionsWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreCompareRevisionsWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FCompareRevisions, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FCompareRevisions>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;
		Operation->InternalSetOrder(Output.Order);
	}
}



FName FLoreWhereWorker::GetName() const
{
	return "Where";
}

void FLoreWhereWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreWhereWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreWhereWorker::Execute);

	check(InContext.Operation->GetName() == GetName());

	int32 NumFailed = 0;
	int32 NumSucceeded = 0;
	for (const FString& File : InContext.Files)
	{
		FStringView RelativePath;
		if (!FPathViews::TryMakeChildPathRelativeTo(File, InContext.RepositoryRoot, RelativePath) || RelativePath.IsEmpty())
		{
			OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreWhereNotInRepository", "'{0}' is not in the repository at '{1}'."), FText::FromString(File), FText::FromString(InContext.RepositoryRoot)).ToString());
			++NumFailed;
		}
		else
		{
			// The remote path is the local one, so callers that pass it back (eg: to FUpdateStatus for a deleted file) reach the same file.
			FWhere::FileInfo& FileInfo = OutContext.Files.AddDefaulted_GetRef();
			FileInfo.LocalPath = File;
			FileInfo.RemotePath = File;
			++NumSucceeded;
		}
	}

	OutContext.bCommandSuccessful = (NumFailed == 0) && (NumSucceeded > 0);
	return OutContext.bCommandSuccessful;
}

bool FLoreWhereWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreWhereWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FWhere, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FWhere>(InCommand.Operation);

	// Count input files.
	int32 NumContextFiles = 0;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		NumContextFiles += Entry.Key.Files.Num();
	}

	// Collect output files.
	TArray<FWhere::FileInfo> Files;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		Files.Append(MoveTemp(Entry.Value.Files));
	}
	Operation->SetFiles(MoveTemp(Files));

	// Output error if we missed any.
	const int32 NumMissingFiles = TSet<FString>(InCommand.Files).Num() - NumContextFiles;
	if (NumMissingFiles > 0)
	{
		InCommand.ErrorMessages.Add(FText::Format(LOCTEXT("LoreWhereNotInAnyRepository", "{0} file(s) are not in a repository."), FText::AsNumber(NumMissingFiles)).ToString());
		InCommand.bCommandSuccessful = false;
	}
}



FName FLoreCloneWorker::GetName() const
{
	return "Clone";
}

void FLoreCloneWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreCloneWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreCloneWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FLoreClone, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLoreClone>(InContext.Operation);

	if (InContext.Files.Num() != 1)
	{
		const FString Error = LOCTEXT("LoreNoSingleRoot", "Could not clone repository because of an unexpected number of input files.").ToString();
		OutContext.ErrorMessages.Add(Error);
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	FString RepositoryRoot = InContext.Files[0];
	FPaths::NormalizeDirectoryName(RepositoryRoot);

	const FString BackendOverride = FLoreSourceControlModule::Get().GetBackendServerOverride();
	const FString BackendEnvironment = FLoreSourceControlModule::Get().GetBackendEnvironment();

	TArray<FString> RepositoryUrls;

	// If an explicit project URL is given, attempt to fetch from that location.
	const FString RepositoryUrlGiven = Operation->GetProjectUrl();
	if (RepositoryUrlGiven.Len() > 0)
	{
		if (LoreSourceControlHelpers::IsCompatibleEosRemote(RepositoryUrlGiven))
		{
			// Downloads from EOS endpoints are always considered secure.
			RepositoryUrls.Emplace(RepositoryUrlGiven);
		}
		else if (BackendOverride.Len() > 0 && FPlatformHttp::GetUrlDomain(RepositoryUrlGiven) == FPlatformHttp::GetUrlDomain(BackendOverride))
		{
			// Downloads from other endpoints are only considered secure if it matches the environment override.
			RepositoryUrls.Emplace(RepositoryUrlGiven);
		}
		else
		{
			OutContext.ErrorMessages.Add(
				FText::Format(LOCTEXT("LoreNoValidEndpoint", "Could not download from Lore server '{0}' as it is not a valid endpoint for your environment."), FText::FromString(RepositoryUrlGiven)).ToString()
			);
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}
	else
	{
		// Otherwise, attempt from a possible environment override and the default backend.
		const FString RepositoryRemoteOverride = LoreSourceControlHelpers::GetRepositoryRemote(RepositoryRoot, BackendOverride);
		const FString RepositoryRemoteDefault = LoreSourceControlHelpers::GetRepositoryRemote(RepositoryRoot);
		
		if (!RepositoryRemoteOverride.IsEmpty())
		{
			RepositoryUrls.AddUnique(LoreSourceControlHelpers::GetRepositoryUrl(RepositoryRemoteOverride, Operation->GetProjectId()));
		}
		if (!RepositoryRemoteDefault.IsEmpty())
		{
			RepositoryUrls.AddUnique(LoreSourceControlHelpers::GetRepositoryUrl(RepositoryRemoteDefault, Operation->GetProjectId()));
		}
	}

	bool bSuccess = false;
	for (const FString& RepositoryUrl : RepositoryUrls)
	{
		// Auth.
		const FString AccessToken = FLoreSourceControlModule::Get().GetEosUserAccessToken();
		if (AccessToken.Len() > 0 && LoreSourceControlHelpers::IsCompatibleEosRemote(RepositoryUrl))
		{
			if (AccessToken == TEXT("INVALID_ACCESS_TOKEN"))
			{
				const FString Error = LOCTEXT("LoreNoAccessToken", "Could not authenticate with Lore servers. Are you logged into the Editor?").ToString();
				OutContext.ErrorMessages.Add(Error);
				continue;
			}

			if (!LoreSourceControlAPI::RunAuthLoginToken(RepositoryRoot, RepositoryUrl, AccessToken, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				const FString Error = LOCTEXT("LoreNoValidToken", "Could not authenticate with Lore servers because the login token could not be validated.").ToString();
				OutContext.ErrorMessages.Add(Error);
				continue;
			}
		}
		else
		{
			if (!LoreSourceControlAPI::RunAuthLoginInteractive(RepositoryRoot, RepositoryUrl, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				OutContext.ErrorMessages.Add(LOCTEXT("LoreInteractiveAuthFailed", "Could not authenticate with Lore servers because the login failed.").ToString());
				continue;
			}
		}

		const bool bIsBare = Operation->IsBare();
		const bool bIsSharedStore = !Operation->IsTemporary() && LoreSourceControlCVars::CVarLoreRevisionControlSharedStoreEnable.GetValueOnAnyThread();

		TArray<FString> Parameters;
		if (bIsBare)
		{
			Parameters.Emplace(TEXT("--bare"));
		}
		if (bIsSharedStore)
		{
			Parameters.Emplace(TEXT("--shared-store"));
		}
		if (!LoreSourceControlAPI::RunRepositoryClone(RepositoryRoot, RepositoryUrl, Operation->GetRevision(), Operation->GetView(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			continue;
		}

		// Success.
		bSuccess = true;
		break;
	}

	if (!bSuccess)
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunRepositoryInfo(RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunBranchList(RepositoryRoot, DefaultBranchListParameters(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunRepositoryMinimalState(RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunRepositoryFlush(RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		// Not fatal.
	}

	const bool bIsTemporaryClone = FPaths::IsUnderDirectory(RepositoryRoot, FPlatformProcess::UserTempDir());
	if (!bIsTemporaryClone)
	{
		const FString RepositoryId = LoreSourceControlCached::GetLocalRepositoryId(RepositoryRoot);
		const FString Message = FText::Format(
			LOCTEXT("MessageClone", "Repository '{0}' cloned."), FText::FromString(RepositoryId)
		).ToString();
		OutContext.InfoMessages.Emplace(Message);
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreCloneWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
	TSharedRef<const FLoreClone, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLoreClone>(InContext.Operation);

	if (!OutContext.bCommandSuccessful)
	{
		const FString RepositoryRoot = (InContext.Files.Num() == 1) ? InContext.Files[0] : FString();
		if (RepositoryRoot.Len() > 0)
		{
			// Cleanup directory.
			const FString DataDirectoryUrc = FPaths::Combine(RepositoryRoot, TEXT(".urc"));
			IFileManager::Get().DeleteDirectory(*DataDirectoryUrc, false /*RequireExists*/, true /*Tree*/);

			const FString DataDirectoryLore = FPaths::Combine(RepositoryRoot, TEXT(".lore"));
			IFileManager::Get().DeleteDirectory(*DataDirectoryLore, false /*RequireExists*/, true /*Tree*/);

			// Cleanup repository root cache, scoped so other open projects keep theirs.
			LoreSourceControlUtils::Reset(RepositoryRoot);
		}
	}

	return true;
}



FName FLorePrepareWorker::GetName() const
{
	return "Prepare";
}

void FLorePrepareWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLorePrepareWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLorePrepareWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FLorePrepare, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLorePrepare>(InContext.Operation);

	if (InContext.RepositoryRoot.IsEmpty())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("LoreNotEnabled", "There is no Lore repository initialized.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check for the existence of the project directory.
	if (!FPaths::DirectoryExists(*InContext.RepositoryRoot))
	{
		OutContext.ErrorMessages.Add(LOCTEXT("LoreDirectoryNotFound", "The Lore repository directory cannot be found.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Auth.
	const FString RepositoryRemote = LoreSourceControlHelpers::GetRepositoryRemote(InContext.RepositoryRoot);
	if (RepositoryRemote.IsEmpty())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("LoreNoDefaultServer", "Could not authenticate with Lore servers because no default Lore server is configured.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString AccessToken = FLoreSourceControlModule::Get().GetEosUserAccessToken();
	if (AccessToken.Len() > 0 && LoreSourceControlHelpers::IsCompatibleEosRemote(RepositoryRemote))
	{
		if (AccessToken == TEXT("INVALID_ACCESS_TOKEN"))
		{
			OutContext.ErrorMessages.Add(LOCTEXT("LoreNoAccessToken", "Could not authenticate with Lore servers. Are you logged into the Editor?").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		if (!LoreSourceControlAPI::RunAuthLoginToken(InContext.RepositoryRoot, RepositoryRemote, AccessToken, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.ErrorMessages.Add(LOCTEXT("LoreNoValidToken", "Could not authenticate with Lore servers because the login token could not be validated.").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}
	else
	{
		if (!LoreSourceControlAPI::RunAuthLoginInteractive(InContext.RepositoryRoot, RepositoryRemote, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.ErrorMessages.Add(LOCTEXT("LoreInteractiveAuthFailed", "Could not authenticate with Lore servers because the login failed.").ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.ErrorMessages.Add(LOCTEXT("LoreProjectNotAccessible", "The Lore repository could not be accessed.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Resolve the target branch id and target revision id.
	const FString RepositoryId = LoreSourceControlCached::GetLocalRepositoryId(InContext.RepositoryRoot);
	const FString TargetBranch = Operation->GetBranch();
	const FString TargetRevision = Operation->GetRevision();

	FString TargetBranchId;
	FString TargetRevisionId;
	if (TargetBranch.Len() > 0 && TargetRevision.Len() > 0)
	{
		FLoreSourceControlBranchPtr BranchDescription;
		if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, TargetBranch, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BranchDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		FLoreSourceControlSnapshotPtr RevisionDescription;
		if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, TargetRevision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		TargetBranchId = BranchDescription->Id;
		TargetRevisionId = RevisionDescription->Id;
	}
	else if (TargetBranch.Len() > 0)
	{
		FLoreSourceControlBranchPtr BranchDescription;
		if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, TargetBranch, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BranchDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		TargetBranchId = BranchDescription->Id;
		TargetRevisionId = BranchDescription->HeadRemote;
	}
	else if (TargetRevision.Len() > 0)
	{
		FLoreSourceControlSnapshotPtr RevisionDescription;
		if (!LoreSourceControlAPI::RunRevisionInfo(InContext.RepositoryRoot, TargetRevision, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		TargetBranchId = RevisionDescription->BranchId;
		TargetRevisionId = RevisionDescription->Id;
	}
	else
	{
		if (!LoreSourceControlAPI::RunRepositoryInfo(InContext.RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		const FString DefaultBranchId = LoreSourceControlCached::GetBranchDefaultId(InContext.RepositoryRoot);

		FLoreSourceControlBranchPtr BranchDescription;
		if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, DefaultBranchId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BranchDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		TargetBranchId = BranchDescription->Id;
		TargetRevisionId = BranchDescription->HeadRemote;
	}

	// If the revision has compatibility metadata attached, ensure our editor can handle it.
	if (!LoreSourceControlHelpers::IsCompatibleRevision(InContext.RepositoryRoot, TargetRevisionId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check if we're at the correct branch / revision already.
	FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
	FString RevisionId = LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot);

	// Save any pending work to a personal branch. Delay this as long as possible.
	const bool bIsReset = Operation->IsReset();
	const bool bIsOnTargetBranch = (TargetBranchId == BranchId);
	const bool bIsOnTargetRevision = (TargetRevisionId == RevisionId);
	const bool bIsBackupRequired = !bIsOnTargetBranch || !bIsOnTargetRevision;
	if (!bIsReset && bIsBackupRequired)
	{
		const TArray<FString> LocationsUnderRoot = LoreSourceControlUtils::GetSourceControlLocationsUnderRoot(InContext.RepositoryRoot);
		if (LocationsUnderRoot.Num() > 0)
		{
			if (!LoreSourceControlAPI::RunRepositoryStatusLite(InContext.RepositoryRoot, LocationsUnderRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}

		if (OutContext.AffectedFiles.Num() > 0)
		{
			if (!LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
			if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), OutContext.AffectedFiles.Array(), TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			// Update current branch / revision now that a commit happened.
			BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
			RevisionId = LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot);
		}
	}

	// Query the target branch information.
	FLoreSourceControlBranchPtr TargetBranchDescription;
	if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, TargetBranchId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, TargetBranchDescription))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Prepare the target state using `--reset` in case of a bare clone.
	const TArray<FString> Parameters = bIsReset
		? TArray<FString>{ TEXT("--force"), TEXT("--reset") }
		: TArray<FString>{ TEXT("--force") };

	FString Message;
	if (TargetBranchDescription->Category == ID_BranchCategory_Personal)
	{
		if (TargetBranchDescription->CreatedById != LoreSourceControlCached::GetUserId() || TargetBranchDescription->bDeletedRemote)
		{
			// A personal branch of another user, or an archived one, cannot be committed to, so mirror it onto a personal branch of our own.
			if (!LoreSourceControlPersonalBranch::Mirror(InContext.RepositoryRoot, TargetBranchId, TargetRevisionId, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			Message = FText::Format(
				LOCTEXT("MessagePrepareMirrorPersonal", "Prepared '{0}' - mirrored personal branch at revision '{1}'."),
				FText::FromString(RepositoryId),
				FText::FromString(TargetRevisionId)
			).ToString();
		}
		else
		{
			// A personal branch that you own can be re-used.
			if (!LoreSourceControlPersonalBranch::Switch(InContext.RepositoryRoot, TargetBranchId, TargetRevisionId, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			Message = FText::Format(
				LOCTEXT("MessagePrepareSwitchPersonal", "Prepared '{0}' - switched to personal branch '{1}' at revision '{2}'."),
				FText::FromString(RepositoryId),
				FText::FromString(TargetBranchDescription->Name),
				FText::FromString(TargetRevisionId)
			).ToString();
		}
	}
	else if (BranchId != TargetBranchId)
	{
		// Switch to the correct branch at the correct revision.
		if (!LoreSourceControlAPI::RunBranchSwitch(InContext.RepositoryRoot, TargetBranchId, TargetRevisionId, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		Message = FText::Format(
			LOCTEXT("MessagePrepareSwitch", "Prepared '{0}' - switched to branch '{1}' at revision '{2}'."),
			FText::FromString(RepositoryId),
			FText::FromString(TargetBranchDescription->Name),
			FText::FromString(TargetRevisionId)
		).ToString();
	}
	else if (RevisionId != TargetRevisionId)
	{
		// Sync to the correct revision.
		FString SyncedRevisionId;
		if (!LoreSourceControlAPI::RunRevisionSynchronize(InContext.RepositoryRoot, TargetRevisionId, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, SyncedRevisionId))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		Message = FText::Format(
			LOCTEXT("MessagePrepareSync", "Prepared '{0}' - synced on branch '{1}' to revision '{2}'."),
			FText::FromString(RepositoryId),
			FText::FromString(TargetBranchDescription->Name),
			FText::FromString(TargetRevisionId)
		).ToString();
	}
	else if (bIsReset)
	{
		// Reset to the correct revision in case of a bare clone.
		if (!LoreSourceControlAPI::RunFileReset(InContext.RepositoryRoot, Parameters, TArray<FString>{ TEXT(".") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		Message = FText::Format(
			LOCTEXT("MessagePrepareReset", "Prepared '{0}' - reset on branch '{1}' to revision '{2}'."),
			FText::FromString(RepositoryId),
			FText::FromString(TargetBranchDescription->Name),
			FText::FromString(TargetRevisionId)
		).ToString();
	}
	else
	{
		Message = FText::Format(
			LOCTEXT("MessagePrepare", "Prepared '{0}' - remained at branch '{1}' on revision '{2}'."),
			FText::FromString(RepositoryId),
			FText::FromString(TargetBranchDescription->Name),
			FText::FromString(TargetRevisionId)
		).ToString();
	}

	LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, false);

	OutContext.InfoMessages.Emplace(Message);
	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLorePrepareWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
	return false;
}



FName FLoreGetFileListWorker::GetName() const
{
	return "GetFileList";
}

void FLoreGetFileListWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetFileListWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetFileListWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FGetFileList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FGetFileList>(InContext.Operation);

	if (Operation->GetIncludeDeleted())
	{
		OutContext.WarningMessages.Add(
			LOCTEXT("LoreGetFileListIncludeDeleted", "Deleted files cannot be included, a revision tree holds only the files that exist at its revision.").ToString()
		);
	}

	// The latest of the workspace's branch on the server, as a depot query sees it.
	FString RevisionLocal;
	FString RevisionRemote;
	if (!LoreSourceControlAPI::RunBranchHead(InContext.RepositoryRoot, LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionLocal, RevisionRemote))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}
	const FString Revision = RevisionRemote.IsEmpty() ? RevisionLocal : RevisionRemote;

	TSet<FString> Files;
	if (Operation->GetMethodUsed() == FGetFileList::FolderSearch)
	{
		if (!LoreSourceControlAPI::RunRevisionTreeWalk(InContext.RepositoryRoot, Revision, InContext.Files, TArray<FString>{ TEXT("--remote") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files))
		{
	OutContext.bCommandSuccessful = false;
	return OutContext.bCommandSuccessful;
		}
	}
	if (Operation->GetMethodUsed() == FGetFileList::FileRegexSearch)
	{
		if (!LoreSourceControlAPI::RunRevisionTreeFind(InContext.RepositoryRoot, Revision, InContext.Files, TArray<FString>{ TEXT("--remote") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	OutContext.Files = Files.Array();

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetFileListWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetFileListWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetFileList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetFileList>(InCommand.Operation);

	TArray<FString> Files;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		Files.Append(MoveTemp(Entry.Value.Files));
	}
	Operation->SetFilesList(MoveTemp(Files));
}

FName FLoreResolveMineWorker::GetName() const
{
	return "ResolveMine";
}

void FLoreResolveMineWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	LoreSourceControlUtils::UnlinkPackages(InContext.Files);
}

bool FLoreResolveMineWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreResolveMineWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FResolveMine, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FResolveMine>(InContext.Operation);

	if (!ValidateFilesConflicted(InContext, OutContext))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunBranchMergeResolveMine(InContext.RepositoryRoot, /*InParameters=*/ TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreResolveMineWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	UpdateAssetRegistry(OutContext.States);

	return UpdateCachedStates(OutContext.States);
}



FName FLoreGetFileWorker::GetName() const
{
	return "GetFile";
}

void FLoreGetFileWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetFileWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetFileWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FGetFile, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FGetFile>(InContext.Operation);

	// A single path is handed back on the operation, so a batch of files would have nowhere to report its results.
	if (InContext.Files.Num() > 1)
	{
		OutContext.ErrorMessages.Add(LOCTEXT("FGetFile_TooManyFiles", "Retrieving a revision of a file expects a single file.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (Operation->IsShelve())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("FGetFile_ShelveUnsupported", "Retrieving a revision of a file from a shelve is not supported by Lore.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString FilePath = InContext.Files.IsEmpty() ? Operation->GetDepotFilePath() : InContext.Files[0];
	const FString& Revision = Operation->GetChangelistNumber();
	if (FilePath.IsEmpty() || Revision.IsEmpty())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("FGetFile_MissingArguments", "Retrieving a revision of a file requires both a file and a revision.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// The path is hashed in so same-named files in different folders cannot land on the same scratch file.
	const FString TempFilePath = FPaths::ConvertRelativePathToFull(FString::Printf(TEXT("%stemp-%s-%08x-%s"),
		*FPaths::DiffDir(),
		*FPaths::MakeValidFileName(Revision).Left(16),
		FCrc::StrCrc32<TCHAR>(*FilePath),
		*FPaths::GetCleanFilename(FilePath)));

	// The content of a revision never changes, so a scratch file written for it earlier still holds.
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	if (!PlatformFile.FileExists(*TempFilePath) || PlatformFile.FileSize(*TempFilePath) == 0)
	{
		PlatformFile.CreateDirectoryTree(*FPaths::GetPath(TempFilePath));

		const bool bWritten = LoreSourceControlAPI::RunFileWriteByPath(
			InContext.RepositoryRoot,
			Revision,
			FilePath,
			TempFilePath,
			OutContext.InfoMessages,
			OutContext.WarningMessages,
			OutContext.ErrorMessages);

		if (!bWritten || !PlatformFile.FileExists(*TempFilePath))
		{
			FFormatNamedArguments Args;
			Args.Add(TEXT("Filename"), FText::FromString(FPaths::GetCleanFilename(FilePath)));
			Args.Add(TEXT("Revision"), FText::FromString(Revision));
			OutContext.ErrorMessages.Add(FText::Format(
				LOCTEXT("FGetFile_WriteFailed", "Failed to retrieve '{Filename}' at revision '{Revision}'."),
				Args).ToString());
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	OutContext.PackageFilename = TempFilePath;
	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetFileWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetFileWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FGetFile, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FGetFile>(InCommand.Operation);

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		if (!Entry.Value.PackageFilename.IsEmpty())
		{
			Operation->SetOutPackageFilename(Entry.Value.PackageFilename);
		}
	}
}




FName FLoreResolveTheirsWorker::GetName() const
{
	return "ResolveTheirs";
}

void FLoreResolveTheirsWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	LoreSourceControlUtils::UnlinkPackages(InContext.Files);
}

bool FLoreResolveTheirsWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreResolveTheirsWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FResolveTheirs, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FResolveTheirs>(InContext.Operation);

	if (!ValidateFilesConflicted(InContext, OutContext))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunBranchMergeResolveTheirs(InContext.RepositoryRoot, /*InParameters=*/ TArray<FString>(), InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreResolveTheirsWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	UpdateAssetRegistry(OutContext.States);

	return UpdateCachedStates(OutContext.States);
}


FName FLoreResolveWorker::GetName() const
{
	return "Resolve";
}

void FLoreResolveWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreResolveWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreResolveWorker::Execute);

	check(InContext.Operation->GetName() == GetName());

	if (LoreSourceControlCached::GetMergedRevisionId(InContext.RepositoryRoot).IsEmpty())
	{
		OutContext.ErrorMessages.Add(LOCTEXT("FResolve_NoMerge", "There are no conflicts to resolve: no merge is in progress.").ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	TArray<FString> Parameters = DefaultStatusParameters(InContext.RepositoryRoot);
	Parameters.Add(TEXT("--skip-lock-status"));

	TArray<FString> FilesMergeable;
	for (const FString& Filename : InContext.Files)
	{
		if (LoreSourceControlHelpers::IsFileMergeable(Filename))
		{
			FilesMergeable.Add(Filename);
		}
		else
		{
			FString RelativePath = Filename;
			FPaths::MakePathRelativeTo(RelativePath, *InContext.RepositoryRoot);

			OutContext.ErrorMessages.Add(
				FText::Format(LOCTEXT("FResolve_NotMergeable", "'{0}' is not mergeable; resolve it with Resolve Mine or Resolve Theirs."), FText::FromString(RelativePath)).ToString()
			);
		}
	}

	TArray<FString> FilesToMarkResolved;
	TArray<FString> FilesToMarkConflicted;

	if (FilesMergeable.Num() > 0)
	{
		TArray<FLoreSourceControlState> States;
		if (LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, FilesMergeable, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, States))
		{
			for (const FLoreSourceControlState& State : States)
			{
				const FString& Filename = State.GetFilename();

				const bool bIsConflictedOnState = State.IsConflicted() && !State.IsResolved();
				const bool bIsConflictedOnDisk = LoreSourceControlUtils::IsConflictRemaining(Filename);
				if (bIsConflictedOnState && !bIsConflictedOnDisk)
				{
					FilesToMarkResolved.Emplace(Filename);
				}
				if (!bIsConflictedOnState && bIsConflictedOnDisk)
				{
					FilesToMarkConflicted.Emplace(Filename);
				}
			}
		}
	}

	TSet<FString> DummyFiles;
	if (FilesToMarkResolved.Num() > 0)
	{
		if (LoreSourceControlAPI::RunBranchMergeResolve(InContext.RepositoryRoot, TArray<FString>(), FilesToMarkResolved, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, DummyFiles))
		{
			for (const FString& Filename : FilesToMarkResolved)
			{
				FString RelativePath = Filename;
				FPaths::MakePathRelativeTo(RelativePath, *InContext.RepositoryRoot);

				OutContext.InfoMessages.Add(
					FText::Format(LOCTEXT("FResolve_Resolved", "Resolved '{0}' because it no longer has conflict markers."), FText::FromString(RelativePath)).ToString()
				);
			}
		}
	}
	if (FilesToMarkConflicted.Num() > 0)
	{
		if (LoreSourceControlAPI::RunBranchMergeUnresolve(InContext.RepositoryRoot, TArray<FString>(), FilesToMarkConflicted, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, DummyFiles))
		{
			for (const FString& Filename : FilesToMarkConflicted)
			{
				FString RelativePath = Filename;
				FPaths::MakePathRelativeTo(RelativePath, *InContext.RepositoryRoot);

				OutContext.InfoMessages.Add(
					FText::Format(LOCTEXT("FResolve_Unresolved", "Unresolved '{0}' because it has conflict markers."), FText::FromString(RelativePath)).ToString()
				);
			}
		}
	}

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, Parameters, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
	}
	else
	{
		LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
	}

	OutContext.bCommandSuccessful = OutContext.ErrorMessages.IsEmpty();
	return OutContext.bCommandSuccessful;
}

bool FLoreResolveWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreResolveCompleteWorker::GetName() const
{
	return "ResolveComplete";
}

void FLoreResolveCompleteWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreResolveCompleteWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreResolveCompleteWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FResolveComplete, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FResolveComplete>(InContext.Operation);

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		if (!LoreSourceControlAPI::RunRepositoryStatusStaged(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		const FString MergedRevision = LoreSourceControlCached::GetMergedRevisionId(InContext.RepositoryRoot);
		const FString MergedBranchName = LoreSourceControlCached::GetBranchNameFromRevision(InContext.RepositoryRoot, MergedRevision, /*bUpdateCache*/true);
		const FText Message = LoreSourceControlTexts::GetAutoSaveMergeResolvedMessage(MergedBranchName);
		if (!LoreSourceControlPersonalBranch::AutoCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), OutContext.AffectedFiles.Array(), TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		CleanupMergeConflictData(InContext.RepositoryRoot);
	}
	else
	{
		// A conflict on a non-personal branch?
		const FString Error = LOCTEXT("LoreNoConclude", "Could not conclude conflict in current state.\nTo resolve this, please use 'Revert All'.").ToString();
		OutContext.ErrorMessages.Add(Error);
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	// Files that were resolved using the <theirs> version will become 'Unchanged' and their locks can be released.
	if (OutContext.States.Num() > 0)
	{
		TSet<FString> FilesToRelease;
		FilesToRelease.Reserve(OutContext.States.Num());

		for (const FLoreSourceControlState& State : OutContext.States)
		{
			const bool bIsCheckedOut = State.IsCheckedOut();
			const bool bIsUnchanged = !State.IsUnknown() && !State.IsModified() && !State.IsAdded() && !State.IsDeleted() && !State.IsConflicted();
			if (bIsCheckedOut && bIsUnchanged)
			{
				FilesToRelease.Emplace(State.GetFilename());
			}
		}

		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
		const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);

		TSet<FString> LockAffectedFiles;
		if (LoreSourceControlAPI::RunLockFileRelease(InContext.RepositoryRoot, BranchId, FilesToRelease.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockAffectedFiles))
		{
			for (FLoreSourceControlState& State : OutContext.States)
			{
				if (FilesToRelease.Contains(State.GetFilename()))
				{
					State.bLocked = false;
					State.bHasLockStatus = true;
				}
			}

			OutContext.AffectedFiles.Append(LockAffectedFiles);
		}
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);
	const FString Message = FText::Format(
		LOCTEXT("MessageConclude", "Conflict resolved on '{0}'."), FText::FromString(BranchName)
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreResolveCompleteWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return UpdateCachedStates(OutContext.States);
}

FName FLoreGetSnapshotFileListWorker::GetName() const
{
	return "GetSnapshotFileList";
}

void FLoreGetSnapshotFileListWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreGetSnapshotFileListWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreGetSnapshotFileListWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FLoreGetSnapshotFileList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLoreGetSnapshotFileList>(InContext.Operation);

	TArray<FString> Parameters;
	if (Operation->GetTargetMetadataRequested())
	{
		Parameters.Add(TEXT("--metadata"));
	}

	TArray<FLoreSourceControlAssetRef> Assets;
	if (!LoreSourceControlAPI::RunRevisionInfoDelta(InContext.RepositoryRoot, Operation->GetTargetSnapshot(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Assets))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	OutContext.AssetsList = MoveTemp(Assets);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreGetSnapshotFileListWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreGetSnapshotFileListWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FLoreGetSnapshotFileList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FLoreGetSnapshotFileList>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;
		Operation->SetAssetsList(MoveTemp(Output.AssetsList));
	}
}



FName FLoreRestoreWorker::GetName() const
{
	return "Restore";
}

void FLoreRestoreWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreRestoreWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreRestoreWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FRestore, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FRestore>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Don't restore over unknown revisions.
	const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	const FString BranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot, BranchId);

	FLoreSourceControlBranchPtr BranchDescription;
	if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, BranchId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, BranchDescription))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}
	if (BranchHeadIdRemote != BranchDescription->HeadRemote)
	{
		OutContext.Tags.Add(TEXT("HttpStatusCode.NotAtLatest"));
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
	{
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	FString BranchToRestore;
	FString BranchToMerge;

	// Switch away from the personal branch to its parent branch.
	const bool bSwitchParentSucceeded = OptionalSwitchToParentBranch(InContext, OutContext, BranchToRestore, BranchToMerge);
	if (!bSwitchParentSucceeded)
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Get files affected by a potential restore.
	const bool bPreviewSucceeded = LoreSourceControlAPI::RunRevisionRestorePreview(InContext.RepositoryRoot, Operation->GetDescription(), TArray<FString>{ TEXT("--force") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles);
	if (!bPreviewSucceeded)
	{
		OptionalSwitchToPersonalBranch(InContext, OutContext, BranchToRestore, BranchToMerge);

		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Check repository status to get full state information on restore's affected files.
	const bool bStatusSucceeded = OutContext.AffectedFiles.IsEmpty() || LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
	if (!bStatusSucceeded)
	{
		OptionalSwitchToPersonalBranch(InContext, OutContext, BranchToRestore, BranchToMerge);

		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Abort restore if any file is locked by another user.
	const bool bAnyLockedByOther = Algo::AnyOf(OutContext.States, [](const FLoreSourceControlState& LoreState) { return LoreState.IsCheckedOutOther(); });
	if (bAnyLockedByOther)
	{
		OptionalSwitchToPersonalBranch(InContext, OutContext, BranchToRestore, BranchToMerge);

		TArray<FString> CheckedOutFiles;
		LoreSourceControlOperationsUtils::ProcessCheckedOutOther(InContext.RepositoryRoot, OutContext.States, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, CheckedOutFiles);
		OutContext.CheckedOutFiles = CheckedOutFiles;

		OutContext.Tags.Add(TEXT("HttpStatusCode.Conflict"));
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString CurrentRevisionId = LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot);
	const uint64  CurrentRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CurrentRevisionId);

	// Create the revision.
	if (!LoreSourceControlAPI::RunRevisionRestore(InContext.RepositoryRoot, Operation->GetDescription(), TArray<FString>{ TEXT("--force") }, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
	{
		OptionalSwitchToPersonalBranch(InContext, OutContext, BranchToRestore, BranchToMerge);

		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString CreatedRevisionId = LoreSourceControlCached::GetCurrentRevisionId(InContext.RepositoryRoot);
	const uint64  CreatedRevisionNumber = LoreSourceControlCached::GetRevisionNumber(CreatedRevisionId);

	if (!OptionalSwitchToPersonalBranch(InContext, OutContext, BranchToRestore, BranchToMerge, /*bMerge=*/true))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, false);
	LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot, CreatedRevisionId);

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);
	const FString Message = FText::Format(
		LOCTEXT("MessagePromote", "Revision {0} created on '{1}' - by restoring revision {2}."),
				FText::AsNumber(CreatedRevisionNumber),
				FText::FromString(BranchName),
				FText::AsNumber(CurrentRevisionNumber)
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreRestoreWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateAssetRegistry(OutContext.States);
	UpdateCachedStates(OutContext.States, /*bClearHistory*/true);

	return true;
}

void FLoreRestoreWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FRestore, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FRestore>(InCommand.Operation);

	TArray<FString> CheckedOutFiles;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;
		CheckedOutFiles.Append(Output.CheckedOutFiles);
	}
	Operation->SetCheckedOut(MoveTemp(CheckedOutFiles));
}

bool FLoreRestoreWorker::OptionalSwitchToParentBranch(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext, FString& OutBranchToRestore, FString& OutBranchToMerge)
{
	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		const FString BranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
		const FString BranchPoint = LoreSourceControlCached::GetBranchPoint(InContext.RepositoryRoot, BranchId);
		const FString BranchParentId = LoreSourceControlCached::GetBranchParentId(InContext.RepositoryRoot, BranchId);

		const TArray<FString> Parameters{ TEXT("--force") };

		if (!LoreSourceControlAPI::RunBranchSwitchPreview(InContext.RepositoryRoot, BranchParentId, BranchPoint, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}

		if (OutContext.AffectedFiles.Num() > 0)
		{
			LoreSourceControlUtils::UnlinkPackagesOnMainThread(OutContext.AffectedFiles.Array());
		}

		if (!LoreSourceControlAPI::RunBranchSwitch(InContext.RepositoryRoot, BranchParentId, BranchPoint, Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}

		OutBranchToRestore = BranchId;
		OutBranchToMerge = BranchParentId;
	}

	return true;
}

bool FLoreRestoreWorker::OptionalSwitchToPersonalBranch(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext, const FString& InBranchToRestore, const FString& InBranchToMerge, bool bMerge /* = false */)
{
	// Switch to the personal branch.
	if (InBranchToRestore.Len() > 0)
	{
		const TArray<FString> Parameters{ TEXT("--force") };
	
		if (!LoreSourceControlAPI::RunBranchSwitch(InContext.RepositoryRoot, InBranchToRestore, FString(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}
	}

	// Make sure files that will be affected by the merge from parent branch are writable.
	if (InBranchToMerge.Len() > 0 && bMerge)
	{
		TArray<FString> Files;
		TArray<uint64>  Sizes;

		if (!LoreSourceControlAPI::RunBranchMergeStartPreview(InContext.RepositoryRoot, InBranchToMerge, FString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, Sizes))
		{
			return false;
		}

		if (Files.Num() > 0)
		{
			LoreSourceControlUtils::UnlinkPackagesOnMainThread(Files);
		}
	}

	// Merge in the branch.
	if (InBranchToMerge.Len() > 0 && bMerge)
	{
		const FString BranchToMergeId = InBranchToMerge;
		const FString BranchToMergeName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, BranchToMergeId);
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMergeMessage(BranchToMergeName);
		if (!LoreSourceControlAPI::RunBranchMergeStart(InContext.RepositoryRoot, InBranchToMerge, FString(), Message.ToString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}
	}

	// Update file status.
	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	// Gather conflicts.
	TArray<FString> Conflicts;
	if (OutContext.States.Num() > 0)
	{
		for (const auto& State : OutContext.States)
		{
			if (State.IsConflicted())
			{
				Conflicts.Add(State.GetFilename());
			}
		}
	}

	// If conflicts, resolve conflicts using 'mine'.
	if (Conflicts.Num() > 0)
	{
		if (!LoreSourceControlAPI::RunBranchMergeResolveMine(InContext.RepositoryRoot, /*InParameters=*/ TArray<FString>(), Conflicts, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}

		const FString BranchMergedId = InBranchToMerge;
		const FString BranchMergedName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, BranchMergedId);
		const FText Message = LoreSourceControlTexts::GetAutoSaveMergeResolvedMessage(BranchMergedName);
		if (!LoreSourceControlPersonalBranch::AutoCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), Conflicts, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			return false;
		}
	}

	// If conflicts, update file status again now that they're resolved.
	if (Conflicts.Num() > 0)
	{
		OutContext.States.Empty();

		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	return true;
}



FName FLoreUnlockWorker::GetName() const
{
	return "Unlock";
}

void FLoreUnlockWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreUnlockWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreUnlockWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FLoreUnlock, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLoreUnlock>(InContext.Operation);

	const FString LocalBranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	const FString LocalBranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);

	if (Operation->IsUnlockAll())
	{
		// Who locked these input files?
		TMap<FString, FString> LockedBy;
		if (!LoreSourceControlAPI::RunLockFileStatus(InContext.RepositoryRoot, LocalBranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockedBy))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		// Gather the users.
		TSet<FString> UserIds;
		for (const TPair<FString, FString>& Entry : LockedBy)
		{
			const FString& UserId = Entry.Value;
			if (!UserId.IsEmpty())
			{
				UserIds.Add(Entry.Value);
			}
		}

		// Release all locks from these users on current branch.
		for (const FString& UserId : UserIds)
		{
			// Release locks on the current branch.
			if (!LoreSourceControlAPI::RunLockFileReleaseAll(InContext.RepositoryRoot, LocalBranchId, UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}
		}

		// Release all locks from these users on other branches.
		for (const FString& UserId : UserIds)
		{
			// Query for all their remaining locks.
			TArray<FLoreSourceControlLock> Locks;
			if (!LoreSourceControlAPI::RunLockFileQuery(InContext.RepositoryRoot, FString(), UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Locks))
			{
				// Not fatal.
			}

			// Still anything locked?
			if (Locks.Num() > 0)
			{
				// Collect unique branches.
				TSet<FString> Branches;
				for (const FLoreSourceControlLock& Lock : Locks)
				{
					Branches.Add(Lock.Branch);
				}

				// Release all locks on those branches as well for this user.
				for (const FString& BranchId : Branches)
				{
					if (!LoreSourceControlAPI::RunLockFileReleaseAll(InContext.RepositoryRoot, BranchId, UserId, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
					{
						// Not fatal.
					}
				}
			}
		}
	}
	else
	{
		if (!LoreSourceControlAPI::RunLockFileRelease(InContext.RepositoryRoot, LocalBranchId, InContext.Files, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	const FString Message = FText::Format(
		LOCTEXT("MessageUnlock", "Unlocked {0} {0}|plural(one=file,other=files)."), FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreUnlockWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



FName FLoreSaveWorker::GetName() const
{
	return "Save";
}

void FLoreSaveWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreSaveWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreSaveWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FSave, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FSave>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		TSet<FString> CombinedFiles;
		CombinedFiles.Append(InContext.Files);
		CombinedFiles.Append(InContext.FilesToSave);

		const TArray<FString> Parameters = InContext.bSynchronous
			? TArray<FString>()
			: TArray<FString>{ TEXT("--async") };
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), Parameters, CombinedFiles.Array(), TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		if (!LoreSourceControlAPI::RunBranchStatusLite(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			// Not fatal.
		}
	}

	// If the save operation is synchronous, it's interpreted as the editor requesting a save to remote revision control, implying a branch push.
	if (InContext.bSynchronous)
	{
		const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InContext.RepositoryRoot);
		const FString BranchHeadIdRemote = LoreSourceControlCached::GetBranchHeadIdRemote(InContext.RepositoryRoot);
		const uint64 BranchHeadNumberLocal = LoreSourceControlCached::GetRevisionNumber(BranchHeadIdLocal);
		const uint64 BranchHeadNumberRemote = LoreSourceControlCached::GetRevisionNumber(BranchHeadIdRemote);
		if (BranchHeadNumberLocal > BranchHeadNumberRemote)
		{
			if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, FString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
			{
				OutContext.bCommandSuccessful = false;
				return OutContext.bCommandSuccessful;
			}

			if (OutContext.AffectedFiles.Num())
			{
				const FString Repository = FPaths::GetCleanFilename(InContext.RepositoryRoot);
				const FString Message = FText::Format(
					LOCTEXT("MessageSave", "Backed up {0} {0}|plural(one=file,other=files) for '{1}'."), FText::AsNumber(OutContext.AffectedFiles.Num()), FText::FromString(Repository)
				).ToString();
				OutContext.InfoMessages.Emplace(Message);
			}
		}
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreSaveWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}



FName FLoreBranchPushWorker::GetName() const
{
	return "BranchPush";
}

void FLoreBranchPushWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchPushWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchPushWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchPush, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchPush>(InContext.Operation);

	const FString& Branch = Operation->GetBranch();
	if (Branch.IsEmpty())
	{
		OutContext.bCommandSuccessful = LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}
	else
	{
		// The branch might have been deleted so first make sure the branch still exists by query-ing its info.

		TArray<FString> DummyMessages;
		TArray<FString> DummyWarnings;
		TArray<FString> DummyErrors;

		FLoreSourceControlBranchPtr BranchDescription;
		if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, Branch, DummyMessages, DummyWarnings, DummyErrors, BranchDescription))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		if (BranchDescription->bDeletedRemote)
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		OutContext.bCommandSuccessful = LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, Branch, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}

	if (OutContext.bCommandSuccessful)
	{
		const FString CurrentBranchId = LoreSourceControlCached::GetBranchId(InContext.RepositoryRoot);
		const FString CurrentBranchName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, CurrentBranchId);
		if (Branch.IsEmpty() || Branch == CurrentBranchId || Branch == CurrentBranchName)
		{
			LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot);
		}
	}

	return OutContext.bCommandSuccessful;
}

bool FLoreBranchPushWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}



FName FLoreBranchDeleteWorker::GetName() const
{
	return "BranchDelete";
}

void FLoreBranchDeleteWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchDeleteWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchDeleteWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchDelete, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchDelete>(InContext.Operation);

	const FString& Branch = Operation->GetBranch();

	if (!LoreSourceControlAPI::RunBranchArchive(InContext.RepositoryRoot, Branch, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString Message = FText::Format(
		LOCTEXT("MessageBranchArchive", "Archived '{0}'."), FText::FromString(Branch)
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchDeleteWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}



FName FLoreBranchRestoreWorker::GetName() const
{
	return "BranchRestore";
}

void FLoreBranchRestoreWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchRestoreWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchRestoreWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchRestore, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchRestore>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	FLoreSourceControlBranchPtr Description;
	if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, Operation->GetBranch(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Restore branch remote if it was ever pushed.
	if (Description->HeadRemote != FString())
	{
		if (!LoreSourceControlAPI::RunBranchReset(InContext.RepositoryRoot, Description->HeadRemote, Description->Id, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}

		if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, Description->Id, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// Restore branch local.
	if (Description->HeadLocal != FString() && Description->HeadLocal != Description->HeadRemote)
	{
		if (!LoreSourceControlAPI::RunBranchReset(InContext.RepositoryRoot, Description->HeadLocal, Description->Id, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}
	else if (Description->HeadRemote != FString())
	{
		// Already set above.
	}
	else
	{
		if (!LoreSourceControlAPI::RunBranchReset(InContext.RepositoryRoot, Description->BranchPoint, Description->Id, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// Cache new archive remote / local state information.
	if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, Operation->GetBranch(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString Message = FText::Format(
		LOCTEXT("MessageBranchUnarchive", "Unarchived '{0}'."), FText::FromString(Description->Name)
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchRestoreWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}



FName FLoreInvokeWorker::GetName() const
{
	return "Invoke";
}

void FLoreInvokeWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	const FString Method = StaticCastSharedRef<const FLoreInvoke>(InContext.Operation)->GetMethod();

	bCanExecuteInParallel =
		Method == TEXT("lore_revision_history") ||
		Method == TEXT("lore_revision_info") ||
		Method == TEXT("lore_branch_info") ||
		Method == TEXT("lore_repository_info") ||
		Method == TEXT("lore_auth_user_info") ||
		Method == TEXT("lore_auth_local_user_info");
}

bool FLoreInvokeWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreInvokeWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FLoreInvoke, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FLoreInvoke>(InContext.Operation);

	const FString& CorrelationId = Operation->GetCorrelationId();
	const FString& Method = Operation->GetMethod();
	const FString& Args = Operation->GetArgs();
	const FLoreInvoke::FOnEvent& Handler = Operation->GetHandler();

	if (!LoreSourceControlAPI::RunInvoke(InContext.RepositoryRoot, CorrelationId, Method, Args, Handler, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreInvokeWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}



FName FLoreBranchListWorker::GetName() const
{
	return "BranchList";
}

void FLoreBranchListWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchListWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchListWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchList>(InContext.Operation);

	if (!LoreSourceControlAPI::RunBranchList(InContext.RepositoryRoot, DefaultBranchListParameters(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// RunBranchList refreshes the cache, so it now holds the listed branches.
	const TArray<FLoreSourceControlBranchRef> Branches = LoreSourceControlCached::GetBranches(InContext.RepositoryRoot);
	for (const FLoreSourceControlBranchRef& Branch : Branches)
	{
		OutContext.Branches.Add(Branch->Id, Branch->Name);
	}

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchListWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}

void FLoreBranchListWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FBranchList, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FBranchList>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		Operation->SetBranches(MoveTemp(Entry.Value.Branches));
	}
}



FName FLoreBranchInfoWorker::GetName() const
{
	return "BranchInfo";
}

void FLoreBranchInfoWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchInfoWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchInfoWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchInfo, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchInfo>(InContext.Operation);

	FLoreSourceControlBranchPtr Description;
	if (!LoreSourceControlAPI::RunBranchInfo(InContext.RepositoryRoot, Operation->GetBranch(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Description))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	OutContext.BranchInfo = Description;

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchInfoWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	return false;
}

void FLoreBranchInfoWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FBranchInfo, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FBranchInfo>(InCommand.Operation);

	ensureMsgf(InContexts.Num() == 1, TEXT("This SCC operation expects a single repository."));

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;

		TMap<FString, FString> BranchInfo;
		if (const FLoreSourceControlBranchPtr& Branch = Output.BranchInfo)
		{
			BranchInfo.Add(ELoreBranchInfoKeys::Id, Branch->Id);
			BranchInfo.Add(ELoreBranchInfoKeys::Name, Branch->Name);
			BranchInfo.Add(ELoreBranchInfoKeys::Category, Branch->Category);
			BranchInfo.Add(ELoreBranchInfoKeys::Parent, Branch->Parent);
			BranchInfo.Add(ELoreBranchInfoKeys::HeadLocal, Branch->HeadLocal);
			BranchInfo.Add(ELoreBranchInfoKeys::HeadRemote, Branch->HeadRemote);
			BranchInfo.Add(ELoreBranchInfoKeys::BranchPoint, Branch->BranchPoint);
			BranchInfo.Add(ELoreBranchInfoKeys::CreatedById, Branch->CreatedById);
			BranchInfo.Add(ELoreBranchInfoKeys::CreatedBy, Branch->CreatedBy);
			BranchInfo.Add(ELoreBranchInfoKeys::CreatedAt, Branch->CreatedAt.ToIso8601());
			BranchInfo.Add(ELoreBranchInfoKeys::DeletedLocal, LexToString(Branch->bDeletedLocal));
			BranchInfo.Add(ELoreBranchInfoKeys::DeletedRemote, LexToString(Branch->bDeletedRemote));
		}
		Operation->SetBranchInfo(MoveTemp(BranchInfo));
	}
}



FName FLoreBranchCreateWorker::GetName() const
{
	return "BranchCreate";
}

void FLoreBranchCreateWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	// Collect files whose state needs to be updated as a result of the branch create, even when not affected by the branch create.
	TArray<FSourceControlStateRef> SCCStates = FLoreSourceControlModule::Get().GetProvider().GetCachedStateByPredicate(
		[&RepositoryRoot = InContext.RepositoryRoot](const FSourceControlStateRef& InState)
		{
			const bool bIsRelevant = !InState->IsCurrent() || InState->IsCheckedOut() || InState->IsCheckedOutOther();
			return bIsRelevant && FPathViews::IsParentPathOf(RepositoryRoot, InState->GetFilename());
		}
	);

	for (const FSourceControlStateRef& State : SCCStates)
	{
		OutContext.AffectedFiles.Add(State->GetFilename());
	}
}

bool FLoreBranchCreateWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchCreateWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchCreate, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchCreate>(InContext.Operation);

	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		FFormatNamedArguments Args;
		Args.Add(TEXT("Branch"), FText::FromString(*Operation->GetBranchName()));
		OutContext.ErrorMessages.Add(FText::Format(LOCTEXT("LoreCreateBranchErrorPendingChanges", "Can't create branch '{Branch}' because there are pending changes. To solve this, Commit or Revert these changes."), Args).ToString());
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunBranchCreate(InContext.RepositoryRoot, Operation->GetBranchName(), FString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (!LoreSourceControlAPI::RunBranchPush(InContext.RepositoryRoot, TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		// Not fatal.
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, TArray<FString>{ TEXT("--scan") }, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, TArray<FString>{ TEXT("--scan") }, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, false);
	LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot);

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchCreateWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateCachedStates(OutContext.States);

	return true;
}



FName FLoreBranchSwitchWorker::GetName() const
{
	return "BranchSwitch";
}

void FLoreBranchSwitchWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	// Collect files whose state needs to be updated as a result of the branch switch, even when not affected by the branch switch.
	TArray<FSourceControlStateRef> SCCStates = FLoreSourceControlModule::Get().GetProvider().GetCachedStateByPredicate(
		[&RepositoryRoot = InContext.RepositoryRoot](const FSourceControlStateRef& InState)
		{
			const bool bIsRelevant = !InState->IsCurrent() || InState->IsCheckedOut() || InState->IsCheckedOutOther();
			return bIsRelevant && FPathViews::IsParentPathOf(RepositoryRoot, InState->GetFilename());
		}
	);

	for (const FSourceControlStateRef& State : SCCStates)
	{
		OutContext.AffectedFiles.Add(State->GetFilename());
	}
}

bool FLoreBranchSwitchWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchSwitchWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchSwitch, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchSwitch>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
	{
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// If the revision has compatibility metadata attached, ensure our editor can handle it.
	if (!LoreSourceControlHelpers::IsCompatibleRevision(InContext.RepositoryRoot, Operation->GetRevision(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Switch to the given branch at the revision.
	{
		const TArray<FString> Parameters{ TEXT("--force") };

		if (!LoreSourceControlAPI::RunBranchSwitch(InContext.RepositoryRoot, Operation->GetBranch(), Operation->GetRevision(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	// This queries all locks on the branch.
	TArray<FLoreSourceControlLock> Locks;
	{
		const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
		if (!LoreSourceControlAPI::RunLockFileQuery(InContext.RepositoryRoot, BranchId, FString(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Locks))
		{
			// Not fatal.
		}
	}

	// This collects all changes made on a personal branch and adds them to affected files.
	if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
	{
		if (!LoreSourceControlAPI::RunBranchStatusLite(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			// Not fatal.
		}
	}

	// This queries the state of the affected files, but skips the lock status update as it's expensive if a large number of files were affected by the switch.
	TArray<FString> LockedFiles;
	Algo::Transform(Locks, LockedFiles, [](const FLoreSourceControlLock& Lock) { return Lock.AbsolutePath; });

	TSet<FString> Files;
	Files.Reserve(OutContext.AffectedFiles.Num() + LockedFiles.Num());
	Files.Append(OutContext.AffectedFiles);
	Files.Append(LockedFiles);

	if (Files.Num() > 0)
	{
		TArray<FString> Parameters;
		Parameters.Add(TEXT("--scan"));
		Parameters.Add(TEXT("--skip-lock-status"));

		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchStatus(InContext.RepositoryRoot, Parameters, Files.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryStatus(InContext.RepositoryRoot, Parameters, Files.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	// This applies the lock information on the states.
	LoreSourceControlHelpers::CacheLockState(InContext.RepositoryRoot, Locks, OutContext.States);

	LoreSourceControlCached::SetLocalRewound(InContext.RepositoryRoot, false);
	LoreSourceControlCached::SetLocalMarker(InContext.RepositoryRoot);

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);
	const FString Message = FText::Format(
		LOCTEXT("MessageSwitch", "Switched to '{0}'."), FText::FromString(BranchName)
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchSwitchWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateAssetRegistry(OutContext.States);
	UpdateCachedStates(OutContext.States, /*bClearHistory*/true);

	return true;
}



FName FLoreBranchSwitchPreviewWorker::GetName() const
{
	return "BranchSwitchPreview";
}

void FLoreBranchSwitchPreviewWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchSwitchPreviewWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchSwitchPreviewWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchSwitchPreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchSwitchPreview>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	if (LoreSourceControlPersonalBranch::IsCommitAllowed(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages) && InContext.FilesToSave.Num() > 0)
	{
		const FText& Message = LoreSourceControlTexts::GetAutoSaveMessage();
		if (!LoreSourceControlPersonalBranch::OptionalCommit(InContext.RepositoryRoot, Message.ToString(), TArray<FString>(), InContext.FilesToSave, TArray<FString>(), TArray<FString>(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	const TArray<FString> Parameters{ TEXT("--force") };

	if (!LoreSourceControlAPI::RunBranchSwitchPreview(InContext.RepositoryRoot, Operation->GetBranch(), Operation->GetRevision(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}


	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchSwitchPreviewWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreBranchSwitchPreviewWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FBranchSwitchPreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FBranchSwitchPreview>(InCommand.Operation);

	TArray<FString> AffectedFiles;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;
		AffectedFiles.Append(Output.AffectedFiles.Array());
	}

	Operation->SetAffectedFiles(MoveTemp(AffectedFiles));
}



FName FLoreBranchMergeWorker::GetName() const
{
	return "BranchMerge";
}

void FLoreBranchMergeWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchMergeWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchMergeWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchMerge, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchMerge>(InContext.Operation);

	if (!LoreSourceControlHelpers::CacheMinimalState(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	const FString BranchId = LoreSourceControlCached::GetLocalBranchId(InContext.RepositoryRoot);
	const FString BranchName = LoreSourceControlCached::GetLocalBranchName(InContext.RepositoryRoot);

	FString MergedRevisionId;
	FString StagedRevisionId;
	FString CreatedRevisionId;

	// Determine the incoming revision.
	FString Revision = Operation->GetRevision();
	if (Revision.IsEmpty())
	{
		FString RevisionLocal;
		FString RevisionRemote;
		if (!LoreSourceControlAPI::RunBranchHead(InContext.RepositoryRoot, Operation->GetBranch(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, RevisionLocal, RevisionRemote))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
		Revision = RevisionRemote.IsEmpty() ? RevisionLocal : RevisionRemote;
		ensureMsgf(Revision != FString(), TEXT("This should not happen."));
	}

	// If the revision has compatibility metadata attached, ensure our editor can handle it.
	if (!LoreSourceControlHelpers::IsCompatibleRevision(InContext.RepositoryRoot, Revision, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// We'll merge in a personal branch instead of the receiving branch, so create it if there isn't already one.
	if (!LoreSourceControlPersonalBranch::Ensure(InContext.RepositoryRoot, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	// Merge into the personal branch that serves as an integration branch.
	{
		const FString BranchToMergeId = Operation->GetBranch();
		const FString BranchToMergeName = LoreSourceControlCached::GetBranchName(InContext.RepositoryRoot, BranchToMergeId);
		const FText Message = LoreSourceControlTexts::GetAutoSaveMergeMessage(BranchToMergeName);
		if (!LoreSourceControlAPI::RunBranchMergeStart(InContext.RepositoryRoot, Operation->GetBranch(), Revision, Message.ToString(), TArray<FString>(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.AffectedFiles, MergedRevisionId, StagedRevisionId, CreatedRevisionId))
		{
			OutContext.bCommandSuccessful = false;
			return OutContext.bCommandSuccessful;
		}
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot, 1), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, DefaultStatusParameters(InContext.RepositoryRoot, 1), OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}

		// Lock incoming files because these are our local changes now.
		TArray<FString> FilesToLock;
		for (const FLoreSourceControlState& State : OutContext.States)
		{
			if (State.CanCheckout())
			{
				FilesToLock.Add(State.GetFilename());
			}
		}

		if (FilesToLock.Num() > 0)
		{
			TSet<FString> LockAffectedFiles;
			if (LoreSourceControlAPI::RunLockFileAcquire(InContext.RepositoryRoot, BranchId, FilesToLock, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, LockAffectedFiles))
			{
				for (FLoreSourceControlState& State : OutContext.States)
				{
					if (LockAffectedFiles.Contains(State.GetFilename()))
					{
						State.bHasLockStatus = true;
						State.bLocked = true;
						State.bLockedByOther = false;
						State.OtherUserLockedId = FString();
					}
				}

				OutContext.AffectedFiles.Append(LockAffectedFiles);
			}
		}
	}

	if (UE_GET_LOG_VERBOSITY(LogSourceControl) >= ELogVerbosity::Verbose)
	{
		OutContext.bConflictResolution = ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages);
	}
	else
	{
		OutContext.bConflictResolution = ExtractMergeConflictData(InContext.RepositoryRoot, OutContext.States);
	}

	if (OutContext.bConflictResolution)
	{
		const TSet<FString> PreserveMineExtensions = { TEXT("uproject"), TEXT("uefnproject"), TEXT("uplugin"), TEXT("uref") };

		// UCS-14920
		// 
		// After syncing, the editor may attempt to reload the world and/or project.
		// If this happens, it requires these files to not have conflict markers.
		// Ideally, we'd be able to instruct LoreLib to treat these files as binary, resulting in mine/theirs behavior.
		// However, that's not possible right now and LoreLib will treat any textual file as mergeable and will insert
		// conflict markers if necessary.
		//
		// As a workaround, we will preserve these files as the 'mine' version, which is the LoreLib default for
		// binary files (e.g.: keep the user version in-tact to avoid data loss).
		//
		// The file will still show up in the Conflict Resolution dialog where the user can choose between mine/theirs.
		//
		// Once we can instruct LoreLib to treat these files as binary, the workaround below can be removed.

		TArray<FString> PreserveMineFiles;
		for (const FLoreSourceControlState& State : OutContext.States)
		{
			if (State.IsConflicted())
			{
				const FString Extension = FPaths::GetExtension(State.GetFilename(), /*bIncludeDot=*/false);
				if (PreserveMineExtensions.Contains(Extension))
				{
					PreserveMineFiles.Add(State.GetFilename());
				}
			}
		}

		if (PreserveMineFiles.Num() > 0)
		{
			IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
			for (const FString& File : PreserveMineFiles)
			{
				const FString& SourceFile = LoreSourceControlUtils::GetConflictFilePathMine(File);
				if (FPaths::FileExists(SourceFile))
				{
					PlatformFile.CopyFile(*File, *SourceFile);
				}
			}
		}
	}

	FLoreSourceControlModule::Get().GetCheckoutStatusCache().Invalidate(InContext.RepositoryRoot, OutContext.States);

	// Determine message to display.
	FText FormatText;
	if (OutContext.bConflictResolution)
	{
		FormatText = LOCTEXT("MessageMergeConflict", "Merged '{0}' to '{1}' - {2} {2}|plural(one=file,other=files) updated - awaiting conflict resolution.");
	}
	else
	{
		FormatText = LOCTEXT("MessageMerge", "Merged '{0}' to '{1}' - {2} {2}|plural(one=file,other=files) updated.");
	}

	const FString Message = FText::Format(
		FormatText,
		FText::FromString(Operation->GetBranch()),
		FText::FromString(BranchName),
		FText::AsNumber(OutContext.AffectedFiles.Num())
	).ToString();
	OutContext.InfoMessages.Emplace(Message);

	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchMergeWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	bUpdateBranchExplorer = true;

	UpdateAssetRegistry(OutContext.States);
	UpdateCachedStates(OutContext.States);

	return true;
}



FName FLoreBranchMergePreviewWorker::GetName() const
{
	return "BranchMergePreview";
}

void FLoreBranchMergePreviewWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreBranchMergePreviewWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreBranchMergePreviewWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FBranchMergePreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FBranchMergePreview>(InContext.Operation);

	TArray<uint64> Sizes;
	TArray<FString> Files;
	TArray<FString> Parameters = { "--force" };
	if (!LoreSourceControlAPI::RunBranchMergeStartPreview(InContext.RepositoryRoot, Operation->GetBranch(), FString(), Parameters, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, Files, Sizes))
	{
		OutContext.bCommandSuccessful = false;
		return OutContext.bCommandSuccessful;
	}

	OutContext.AffectedFiles.Append(Files);


	OutContext.bCommandSuccessful = true;
	return OutContext.bCommandSuccessful;
}

bool FLoreBranchMergePreviewWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreBranchMergePreviewWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FBranchMergePreview, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FBranchMergePreview>(InCommand.Operation);

	TArray<FString> AffectedFiles;
	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		const FRepositoryOutputContext& Output = Entry.Value;
		AffectedFiles.Append(Output.AffectedFiles.Array());
	}

	Operation->SetAffectedFiles(MoveTemp(AffectedFiles));
}



FName FLoreDownloadFileWorker::GetName() const
{
	return "DownloadFile";
}

void FLoreDownloadFileWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreDownloadFileWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreDownloadFileWorker::Execute);

	check(InContext.Operation->GetName() == GetName());
	TSharedRef<const FDownloadFile, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<const FDownloadFile>(InContext.Operation);

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

	auto MakeRelativeToRoot = [](const FString& InPath, const FString& InRoot) -> FString
		{
			FString Result = InPath;
			if (!InRoot.IsEmpty())
			{
				FPaths::MakePathRelativeTo(Result, *InRoot);
			}
			return Result;
		};

	const FString TargetDirectory = Operation->GetTargetDirectory();
	const FString RevisionLatest = LoreSourceControlCached::GetLatestRevisionId(InContext.RepositoryRoot);
	const FString RevisionLocal = LoreSourceControlCached::GetLocalRevisionId(InContext.RepositoryRoot);

	const int32 NumFiles = InContext.Files.Num();
	TArray<TArray<FString>> PerFileMessages;
	TArray<TArray<FString>> PerFileWarnings;
	TArray<TArray<FString>> PerFileErrors;
	TArray<FSharedBuffer> PerFileDownloads;
	PerFileMessages.SetNum(NumFiles);
	PerFileWarnings.SetNum(NumFiles);
	PerFileErrors.SetNum(NumFiles);
	PerFileDownloads.SetNum(NumFiles);

	TAtomic<bool> bAnyFailed = false;

	ParallelFor(NumFiles,
		[&InContext, &RevisionLatest, &RevisionLocal, &TargetDirectory, &PlatformFile, &MakeRelativeToRoot, &PerFileMessages, &PerFileWarnings, &PerFileErrors, &PerFileDownloads, &bAnyFailed] (int32 Index)
		{
			const FString& FilePath = InContext.Files[Index];
			const FString BaseFilename = FPaths::GetBaseFilename(FilePath);
			const FString TempFilePath = FPaths::CreateTempFilename(*FPaths::ProjectSavedDir(), *BaseFilename.Left(32));

			// FilePath stays as given, revision suffix included, since callers find the result by it as they do with Perforce.
			FString RepositoryFilePath = FilePath;
			FString FileRevision = RevisionLatest;
			ExtractRevisionId(FilePath, RepositoryFilePath, FileRevision);

			// Perforce's keywords for the latest revision and the one the workspace is synced to.
			if (FileRevision.Equals(TEXT("head"), ESearchCase::IgnoreCase))
			{
				FileRevision = RevisionLatest;
			}
			else if (FileRevision.Equals(TEXT("have"), ESearchCase::IgnoreCase))
			{
				FileRevision = RevisionLocal;
			}

			const bool bWritten = LoreSourceControlAPI::RunFileWriteByPath(
				InContext.RepositoryRoot,
				FileRevision,
				RepositoryFilePath,
				TempFilePath,
				PerFileMessages[Index],
				PerFileWarnings[Index],
				PerFileErrors[Index]);
			const bool bFileExists = PlatformFile.FileExists(*TempFilePath);

			if (bWritten && bFileExists)
			{
				if (TargetDirectory.IsEmpty())
				{
					TArray<uint8> Bytes;
					if (FFileHelper::LoadFileToArray(Bytes, *TempFilePath))
					{
						PerFileDownloads[Index] = FSharedBuffer::Clone(Bytes.GetData(), Bytes.Num());
					}
					else
					{
						FFormatNamedArguments Args;
						Args.Add(TEXT("Filename"), FText::FromString(MakeRelativeToRoot(FilePath, InContext.RepositoryRoot)));
						Args.Add(TEXT("TempFile"), FText::FromString(MakeRelativeToRoot(TempFilePath, InContext.RepositoryRoot)));
						PerFileErrors[Index].Add(FText::Format(
							LOCTEXT("FDownloadFile_TempFileReadFailed", "Could not download '{Filename}' because the temporary file '{TempFile}' could not be read back."),
							Args).ToString());
						bAnyFailed = true;
					}

					PlatformFile.DeleteFile(*TempFilePath);
				}
				else
				{
					const FString DestFilePath = TargetDirectory / FPaths::GetCleanFilename(FilePath);
					if (!PlatformFile.MoveFile(*DestFilePath, *TempFilePath))
					{
						FFormatNamedArguments Args;
						Args.Add(TEXT("DestFile"), FText::FromString(MakeRelativeToRoot(DestFilePath, InContext.RepositoryRoot)));
						Args.Add(TEXT("TempFile"), FText::FromString(MakeRelativeToRoot(TempFilePath, InContext.RepositoryRoot)));
						PerFileErrors[Index].Add(FText::Format(
							LOCTEXT("FDownloadFile_TempFileMoveFailed", "Failed to move '{TempFile}' to '{DestFile}'."),
							Args).ToString());
						bAnyFailed = true;
					}
				}
			}
			else
			{
				FFormatNamedArguments Args;
				Args.Add(TEXT("Filename"), FText::FromString(MakeRelativeToRoot(FilePath, InContext.RepositoryRoot)));
				Args.Add(TEXT("TempFile"), FText::FromString(MakeRelativeToRoot(TempFilePath, InContext.RepositoryRoot)));
				PerFileErrors[Index].Add(FText::Format(
					LOCTEXT("FDownloadFile_TempFileDownloadFailed", "Failed to download '{Filename}' to '{TempFile}'."),
					Args).ToString());
				bAnyFailed = true;
			}
		}
	);

	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		OutContext.InfoMessages.Append(MoveTemp(PerFileMessages[Index]));
		OutContext.WarningMessages.Append(MoveTemp(PerFileWarnings[Index]));
		OutContext.ErrorMessages.Append(MoveTemp(PerFileErrors[Index]));

		if (!PerFileDownloads[Index].IsNull())
		{
			OutContext.FileData.Add(InContext.Files[Index], MoveTemp(PerFileDownloads[Index]));
		}
	}

	OutContext.bCommandSuccessful = !bAnyFailed;
	return OutContext.bCommandSuccessful;
}

bool FLoreDownloadFileWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return false;
}

void FLoreDownloadFileWorker::MergeToOperation(class FLoreSourceControlCommand& InCommand, FRepositoryContextMap& InContexts)
{
	TSharedRef<FDownloadFile, ESPMode::ThreadSafe> Operation = StaticCastSharedRef<FDownloadFile>(InCommand.Operation);

	for (TPair<FRepositoryInputContext, FRepositoryOutputContext>& Entry : InContexts)
	{
		FRepositoryOutputContext& Output = Entry.Value;

		for (TPair<FString, FSharedBuffer>& File : Output.FileData)
		{
			Operation->__Internal_AddFileData(File.Key, MoveTemp(File.Value));
		}
	}
}



FName FLoreWriteWorker::GetName() const
{
	return "Write";
}

void FLoreWriteWorker::PreExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());
}

bool FLoreWriteWorker::ExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FLoreWriteWorker::Execute);

	check(InContext.Operation->GetName() == GetName());

	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();

	int32 NumFailed = 0;
	int32 NumSucceeded = 0;

	for (const FString& FileWithRevision : InContext.Files)
	{
		FString File = FileWithRevision;
		FString Revision;
		ExtractRevisionId(FileWithRevision, File, Revision);

		// A file written back may be missing its folder too.
		PlatformFile.CreateDirectoryTree(*FPaths::GetPath(File));

		// Without a revision, the file is written as of the workspace revision.
		if (LoreSourceControlAPI::RunFileWriteByPath(InContext.RepositoryRoot, Revision, File, File, OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages))
		{
			++NumSucceeded;
		}
		else
		{
			++NumFailed;
		}

		OutContext.AffectedFiles.Add(File);
	}

	if (OutContext.AffectedFiles.Num() > 0)
	{
		TArray<FString> Parameters;
		Parameters.Add(TEXT("--scan"));
		Parameters.Add(TEXT("--skip-lock-status"));
		Parameters.Add(TEXT("--skip-head-status"));

		if (LoreSourceControlPersonalBranch::IsActive(InContext.RepositoryRoot))
		{
			LoreSourceControlAPI::RunBranchFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
		else
		{
			LoreSourceControlAPI::RunRepositoryFileStatus(InContext.RepositoryRoot, Parameters, OutContext.AffectedFiles.Array(), OutContext.InfoMessages, OutContext.WarningMessages, OutContext.ErrorMessages, OutContext.States);
		}
	}

	OutContext.bCommandSuccessful = (NumFailed == 0) && (NumSucceeded > 0);
	return OutContext.bCommandSuccessful;
}

bool FLoreWriteWorker::PostExecuteRepository(const FRepositoryInputContext& InContext, FRepositoryOutputContext& OutContext)
{
	check(IsInGameThread());

	return UpdateCachedStates(OutContext.States);
}



template class FLoreTimedWorker<struct FRepositoryOutputContextBranchInfo>;
template class FLoreTimedWorker<struct FRepositoryOutputContextBranchList>;
template class FLoreTimedWorker<struct FRepositoryOutputContextCheckIn>;
template class FLoreTimedWorker<struct FRepositoryOutputContextCompareRevisions>;
template class FLoreTimedWorker<struct FRepositoryOutputContextDefault>;
template class FLoreTimedWorker<struct FRepositoryOutputContextDownloadFile>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetChangedFiles>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetChangelistDetails>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetFile>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetFileList>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetSnapshotFileList>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetSubmittedChangelists>;
template class FLoreTimedWorker<struct FRepositoryOutputContextGetWorkspaceRevision>;
template class FLoreTimedWorker<struct FRepositoryOutputContextRestore>;
template class FLoreTimedWorker<struct FRepositoryOutputContextSyncPreview>;
template class FLoreTimedWorker<struct FRepositoryOutputContextWhere>;
template class FLoreTimedWorker<struct FRepositoryOutputContextWithStates>;

#undef LOCTEXT_NAMESPACE
