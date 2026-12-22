// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlAPITransient.h"

#include "Containers/Map.h"
#include "CoreGlobals.h"
#include "HAL/FileManager.h"
#include "Internationalization/Text.h"
#include "LoreArgs.h"
#include "LoreCoreAPI.h"
#include "LoreEvents.h"
#include "LoreResult.h"
#include "LoreSourceControlAPI.h"
#include "LoreSourceControlCached.h"
#include "LoreSourceControlModule.h"
#include "LoreSourceControlPersonalBranch.h"
#include "LoreTypes.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

#define LOCTEXT_NAMESPACE "LoreSourceControl"

namespace LoreSourceControlAPITransientHelpers
{

static constexpr lore_node_id_t RootNodeId = 0;
static constexpr lore_node_id_t InvalidNodeId = 0xFFFFFFFF;

// Lore's node mode is a flag word whose only flag is executable, which a commit from Windows never sets.
static constexpr uint16 NewNodeMode = 0;

static FLoreGlobalArgs MakeGlobalArgs(const FString& InCorrelationId, const FString& InIdentity)
{
	FLoreGlobalArgs Globals{};
	Globals
		.SetCorrelationId(InCorrelationId)
		.SetIdentity(InIdentity)
		.SetNoGc(true)
		.SetStoreKeepAlive(false)
		.SetStoreKeepAliveSeconds(0);

	return Globals;
}

// Takes over a call's output, returning whether it succeeded.
static bool AppendResult(FLoreResult& InResult, TArray<FString>& OutMessages, TArray<FString>& OutWarnings, TArray<FString>& OutErrors)
{
	OutMessages.Append(MoveTemp(InResult.Messages));
	OutWarnings.Append(MoveTemp(InResult.Warnings));
	OutErrors.Append(MoveTemp(InResult.Errors));

	return InResult.IsSuccess();
}

} // namespace LoreSourceControlAPITransientHelpers

namespace LoreSourceControlAPITransient
{

bool IsEnabled(const FString& InRepositoryRoot)
{
	// Only on build machines.
	if (!GIsBuildMachine)
	{
		return false;
	}

	// Only when running a commandlet.
	if (!IsRunningCommandlet())
	{
		return false;
	}

	// Only outside personal branches, whose check-ins merge them into their parent.
	if (LoreSourceControlPersonalBranch::IsActive(InRepositoryRoot))
	{
		return false;
	}

	// Only when an initial revision exists.
	const FString BranchHeadIdLocal = LoreSourceControlCached::GetBranchHeadIdLocal(InRepositoryRoot);
	if (LoreSourceControlHelpers::IsEmptyOrZeros(BranchHeadIdLocal))
	{
		return false;
	}

	return true;
}

bool RunCheckIn(
	const FString& InRepositoryRoot,
	const FString& InDescription,
	const TArray<FString>& InFiles,
	TArray<FString>& OutMessages,
	TArray<FString>& OutWarnings,
	TArray<FString>& OutErrors,
	FString& OutRevisionId)
{
	using namespace LoreSourceControlAPITransientHelpers;

	const FString CorrelationId = FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);

	// Reads a value from the workspace's repository config.
	const auto ReadConfig = [&CorrelationId, &InRepositoryRoot, &OutMessages, &OutWarnings, &OutErrors](const TCHAR* InKey, FString& OutValue) -> bool
	{
		const auto Handler = [&OutValue](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRepositoryConfigGetEventDataView ConfigEvent = Event.AsRepositoryConfigGet())
			{
				OutValue = ConfigEvent.GetValue().ToString();
			}
		};

		FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, FString());
		Globals.SetRepositoryPath(InRepositoryRoot);

		FLoreRepositoryConfigGetArgs Args{};
		Args.SetKey(InKey);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRepositoryConfigGet(Globals, Args, Callback);
		return AppendResult(Result, OutMessages, OutWarnings, OutErrors);
	};

	// Commit as the provider's user, or as the workspace's configured identity where no login cached one, as on a build machine.
	FString Identity = LoreSourceControlCached::GetUserId();
	if (Identity.IsEmpty() && !ReadConfig(TEXT("identity"), Identity))
	{
		return false;
	}

	if (Identity.IsEmpty())
	{
		OutErrors.Add(LOCTEXT("TransientCheckInNoIdentity", "Cannot check in, there is no logged in user and the workspace has no identity configured.").ToString());
		return false;
	}

	// Read the repository, the workspace branch and revision, and the branch's local latest.
	FLoreRepositoryId Repository;
	FLoreBranchId Branch;
	FLoreHash WorkspaceRevision;
	FLoreHash LocalLatest;
	{
		const auto Handler = [&Repository, &Branch, &WorkspaceRevision, &LocalLatest](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRepositoryStatusRevisionEventDataView RevisionEvent = Event.AsRepositoryStatusRevision())
			{
				Repository = RevisionEvent.GetRepository();
				Branch = RevisionEvent.GetBranch();
				WorkspaceRevision = RevisionEvent.GetRevision();
				LocalLatest = RevisionEvent.GetRevisionLocal();
			}
		};

		FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);
		Globals.SetRepositoryPath(InRepositoryRoot);

		FLoreRepositoryStatusArgs Args{};
		Args.SetRevisionOnly(true);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRepositoryStatus(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	if (Repository.IsZero() || Branch.IsZero() || LocalLatest.IsZero())
	{
		OutErrors.Add(LOCTEXT("TransientCheckInNoBranch", "Cannot check in, the workspace's branch has no revision to build on.").ToString());
		return false;
	}

	// Read the remote the workspace pushes to.
	FString RemoteUrl;
	if (!ReadConfig(TEXT("remote_url"), RemoteUrl))
	{
		return false;
	}

	if (RemoteUrl.IsEmpty())
	{
		OutErrors.Add(LOCTEXT("TransientCheckInNoRemote", "Cannot check in, the workspace has no remote.").ToString());
		return false;
	}

	// Open the workspace's stores, bound to that remote.
	FLoreStore Store;
	{
		const auto Handler = [&Store](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreStorageOpenedEventDataView OpenedEvent = Event.AsStorageOpened())
			{
				Store = FLoreStore(OpenedEvent.GetHandleId());
			}
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		// The workspace's own stores, so the commit moves the same local latest the workspace sees.
		FLoreStorageOpenArgs Args{};
		Args
			.SetRepositoryPath(InRepositoryRoot)
			.SetRemoteUrl(RemoteUrl);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreStorageOpen(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors) || !Store.IsValid())
		{
			return false;
		}
	}

	// Close the stores once done, flushing what was written.
	ON_SCOPE_EXIT
	{
		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreStorageCloseArgs Args{};
		Args.SetHandle(Store);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreStorageClose(Globals, Args, Callback);
		AppendResult(Result, OutMessages, OutWarnings, OutErrors);
	};

	// Load the tree of the branch's local latest to build the revision on.
	FLoreRevisionTree Tree;
	{
		const auto Handler = [&Tree](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRevisionTreeLoadedEventDataView LoadedEvent = Event.AsRevisionTreeLoaded())
			{
				Tree = FLoreRevisionTree(LoadedEvent.GetHandleId());
			}
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		// The local latest rather than the workspace revision: the commit only advances the branch from there.
		FLoreRevisionTreeLoadArgs Args{};
		Args
			.SetStore(Store)
			.SetRepository(Repository)
			.SetRevisionHash(LocalLatest);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeLoad(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors) || !Tree.IsValid())
		{
			return false;
		}
	}

	// Release the tree once done, before the stores close.
	ON_SCOPE_EXIT
	{
		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeCloseArgs Args{};
		Args.SetHandle(Tree);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeClose(Globals, Args, Callback);
		AppendResult(Result, OutMessages, OutWarnings, OutErrors);
	};

	// Finds the node at a repository-relative path, leaving the invalid node where the tree has none.
	const auto ResolvePath = [&CorrelationId, &Identity, &Tree, &Repository, &OutMessages, &OutWarnings, &OutErrors](const FString& InPath, lore_node_id_t& OutNodeId) -> bool
	{
		OutNodeId = InvalidNodeId;

		TOptional<lore_error_code_t> ErrorCode;
		lore_node_id_t NodeId = InvalidNodeId;
		bool bInOtherRepository = false;

		const auto Handler = [&Repository, &ErrorCode, &NodeId, &bInOtherRepository](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRevisionTreeResolvePathCompleteEventDataView ResolveEvent = Event.AsRevisionTreeResolvePathComplete())
			{
				ErrorCode = ResolveEvent.GetErrorCode();
				NodeId = ResolveEvent.GetNodeId();
				bInOtherRepository = ResolveEvent.GetRepository() != Repository;
			}
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeResolvePathArgs Args{};
		Args
			.SetHandle(Tree)
			.SetPath(InPath);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeResolvePath(Globals, Args, Callback);

		// A path the tree lacks fails the call with invalid arguments, which answers the question rather than being an error.
		if (ErrorCode == LORE_ERROR_CODE_INVALID_ARGUMENTS)
		{
			return true;
		}

		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors) || ErrorCode != LORE_ERROR_CODE_NONE)
		{
			return false;
		}

		if (bInOtherRepository)
		{
			OutErrors.Add(FText::Format(LOCTEXT("TransientCheckInLinked", "Cannot check in '{0}', it is in a linked repository."), FText::FromString(InPath)).ToString());
			return false;
		}

		OutNodeId = NodeId;
		return true;
	};

	// Paths in the tree are relative to the repository root.
	FString RootDirectory = InRepositoryRoot;
	if (!RootDirectory.EndsWith(TEXT("/")))
	{
		RootDirectory += TEXT("/");
	}

	// Per file: its tree path, node, file id, mode and size, and whether it is added, modified or deleted.
	const int32 NumFiles = InFiles.Num();

	TArray<FString> RelativePaths;
	TArray<lore_node_id_t> NodeIds;
	TArray<FLoreContext> FileIds;
	TArray<uint16> Modes;
	TArray<int64> Sizes;
	RelativePaths.Reserve(NumFiles);
	NodeIds.Reserve(NumFiles);
	FileIds.Reserve(NumFiles);
	Modes.Reserve(NumFiles);
	Sizes.Reserve(NumFiles);

	TArray<int32> AddIndices;
	TArray<int32> ModifyIndices;
	TArray<int32> DeleteIndices;

	// Sort each file into an add, a modify or a delete by whether it is on disk and in the tree.
	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		const FString& File = InFiles[Index];

		FString RelativePath = File;
		if (!FPaths::IsUnderDirectory(File, InRepositoryRoot) || !FPaths::MakePathRelativeTo(RelativePath, *RootDirectory))
		{
			OutErrors.Add(FText::Format(LOCTEXT("TransientCheckInOutside", "Cannot check in '{0}', it is outside the workspace."), FText::FromString(File)).ToString());
			return false;
		}

		lore_node_id_t NodeId = InvalidNodeId;
		if (!ResolvePath(RelativePath, NodeId))
		{
			return false;
		}

		const int64 Size = IFileManager::Get().FileSize(*File);
		const bool bOnDisk = Size >= 0;

		FLoreContext FileId;
		uint16 Mode = NewNodeMode;
		if (NodeId != InvalidNodeId && bOnDisk)
		{
			// In the tree and on disk: modify it, keeping its file id and mode.
			TOptional<uint32> Kind;

			const auto Handler = [&Kind, &Mode, &FileId](FLoreEventView Event, uint64 UserContext)
			{
				if (FLoreRevisionTreeNodeInfoEventDataView InfoEvent = Event.AsRevisionTreeNodeInfo())
				{
					Kind = InfoEvent.GetKind();
					Mode = InfoEvent.GetMode();
					FileId = InfoEvent.GetFileId();
				}
			};

			const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

			FLoreRevisionTreeNodeInfoArgs Args{};
			Args
				.SetHandle(Tree)
				.SetNodeId(NodeId);

			FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

			FLoreResult Result = LoreCore::LoreRevisionTreeNodeInfo(Globals, Args, Callback);
			if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
			{
				return false;
			}

			if (Kind != static_cast<uint32>(LORE_NODE_TYPE_FILE))
			{
				OutErrors.Add(FText::Format(LOCTEXT("TransientCheckInNotFile", "Cannot check in '{0}', the revision does not have it as a file."), FText::FromString(RelativePath)).ToString());
				return false;
			}

			ModifyIndices.Add(Index);
		}
		else if (NodeId != InvalidNodeId)
		{
			// In the tree but gone from disk: delete it.
			DeleteIndices.Add(Index);
		}
		else if (bOnDisk)
		{
			// On disk but not in the tree: add it under a new file id, as its content is stored before the node exists.
			const FGuid NewFileId = FGuid::NewGuid();
			FileId = FLoreContext(TConstArrayView<uint8>(reinterpret_cast<const uint8*>(&NewFileId), sizeof(FGuid)));

			AddIndices.Add(Index);
		}
		else
		{
			// Neither on disk nor in the tree: nothing to check in.
			OutErrors.Add(FText::Format(LOCTEXT("TransientCheckInMissing", "Cannot check in '{0}', it is neither on disk nor in the revision."), FText::FromString(RelativePath)).ToString());
			return false;
		}

		RelativePaths.Add(MoveTemp(RelativePath));
		NodeIds.Add(NodeId);
		FileIds.Add(FileId);
		Modes.Add(Mode);
		Sizes.Add(Size);
	}

	// Store the content of the added and modified files, locally and on the remote.
	TArray<FLoreAddress> Addresses;
	Addresses.SetNum(NumFiles);
	if (AddIndices.Num() + ModifyIndices.Num() > 0)
	{
		TArray<int32> PutIndices = ModifyIndices;
		PutIndices.Append(AddIndices);

		TArray<FLoreStoragePutFileItem> Items;
		for (int32 Index : PutIndices)
		{
			FLoreStoragePutFileItem& Item = Items.AddDefaulted_GetRef();
			Item
				.SetId(Index)
				.SetPartition(Repository)
				.SetContext(FileIds[Index])
				.SetPath(InFiles[Index])
				.SetRemoteWrite(true);
		}

		const auto Handler = [&Addresses](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreStoragePutItemCompleteEventDataView PutEvent = Event.AsStoragePutItemComplete())
			{
				const int32 Index = StaticCast<int32>(PutEvent.GetId());
				if (Addresses.IsValidIndex(Index))
				{
					Addresses[Index] = PutEvent.GetAddress();
				}
			}
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreStoragePutFileArgs Args{};
		Args
			.SetHandle(Store)
			.SetItems(Items);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreStoragePutFile(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	// Remove the deleted files from the tree.
	if (DeleteIndices.Num() > 0)
	{
		TArray<FLoreRevisionTreeDeleteEntry> Entries;
		for (int32 Index : DeleteIndices)
		{
			FLoreRevisionTreeDeleteEntry& Entry = Entries.AddDefaulted_GetRef();
			Entry
				.SetEntryId(Index)
				.SetNodeId(NodeIds[Index]);
		}

		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeDeleteArgs Args{};
		Args
			.SetHandle(Tree)
			.SetEntries(Entries);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeDelete(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	// Point the modified files at their new content.
	if (ModifyIndices.Num() > 0)
	{
		TArray<FLoreRevisionTreeModifyEntry> Entries;
		for (int32 Index : ModifyIndices)
		{
			FLoreRevisionTreeModifyEntry& Entry = Entries.AddDefaulted_GetRef();
			Entry
				.SetEntryId(Index)
				.SetNodeId(NodeIds[Index])
				.SetMode(Modes[Index])
				.SetSize(StaticCast<uint64>(Sizes[Index]))
				.SetAddress(Addresses[Index]);
		}

		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeModifyArgs Args{};
		Args
			.SetHandle(Tree)
			.SetEntries(Entries);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeModify(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	// Add the new files, with missing directories in the same batch: a new node parents onto the entry that creates its directory.
	if (AddIndices.Num() > 0)
	{
		TArray<FLoreRevisionTreeAddEntry> Entries;
		TMap<FString, lore_node_id_t> ExistingDirectories;
		TMap<FString, int32> NewDirectories;

		for (int32 Index : AddIndices)
		{
			TArray<FString> Components;
			RelativePaths[Index].ParseIntoArray(Components, TEXT("/"));

			lore_node_id_t ParentNodeId = RootNodeId;
			int32 ParentEntryIndex = 0;

			FString DirectoryPath;
			for (int32 Component = 0; Component < Components.Num() - 1; ++Component)
			{
				DirectoryPath = DirectoryPath.IsEmpty() ? Components[Component] : DirectoryPath / Components[Component];

				if (const int32* EntryIndex = NewDirectories.Find(DirectoryPath))
				{
					ParentNodeId = InvalidNodeId;
					ParentEntryIndex = *EntryIndex;
					continue;
				}

				if (const lore_node_id_t* DirectoryNodeId = ExistingDirectories.Find(DirectoryPath))
				{
					ParentNodeId = *DirectoryNodeId;
					continue;
				}

				// Below a new directory everything is new.
				lore_node_id_t DirectoryNodeId = InvalidNodeId;
				if (ParentNodeId != InvalidNodeId && !ResolvePath(DirectoryPath, DirectoryNodeId))
				{
					return false;
				}

				if (DirectoryNodeId != InvalidNodeId)
				{
					ExistingDirectories.Add(DirectoryPath, DirectoryNodeId);
					ParentNodeId = DirectoryNodeId;
					continue;
				}

				FLoreRevisionTreeAddEntry& Entry = Entries.AddDefaulted_GetRef();
				Entry
					.SetEntryId(Entries.Num() - 1)
					.SetParentNodeId(ParentNodeId)
					.SetParentEntryIndex(ParentEntryIndex)
					.SetName(Components[Component])
					.SetKind(LORE_NODE_TYPE_DIRECTORY)
					.SetMode(NewNodeMode);

				NewDirectories.Add(DirectoryPath, Entries.Num() - 1);
				ParentNodeId = InvalidNodeId;
				ParentEntryIndex = Entries.Num() - 1;
			}

			FLoreRevisionTreeAddEntry& Entry = Entries.AddDefaulted_GetRef();
			Entry
				.SetEntryId(Entries.Num() - 1)
				.SetParentNodeId(ParentNodeId)
				.SetParentEntryIndex(ParentEntryIndex)
				.SetName(Components.Last())
				.SetKind(LORE_NODE_TYPE_FILE)
				.SetMode(Modes[Index])
				.SetSize(StaticCast<uint64>(Sizes[Index]))
				.SetAddress(Addresses[Index]);
		}

		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeAddArgs Args{};
		Args
			.SetHandle(Tree)
			.SetEntries(Entries);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeAdd(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	// Set the description, the author and the compatibility version on the revision.
	{
		TArray<FLoreRevisionTreeMetadataSetEntry> Entries;
		Entries.AddDefaulted_GetRef()
			.SetEntryId(Entries.Num() - 1)
			.SetKey(TEXT("message"))
			.SetValue(FLoreMetadata::MakeString(InDescription));

		// A tree commit only credits the user a loaded repository instance resolved, so the author is set here.
		Entries.AddDefaulted_GetRef()
			.SetEntryId(Entries.Num() - 1)
			.SetKey(TEXT("created-by"))
			.SetValue(FLoreMetadata::MakeString(Identity));
		Entries.AddDefaulted_GetRef()
			.SetEntryId(Entries.Num() - 1)
			.SetKey(TEXT("committed-by"))
			.SetValue(FLoreMetadata::MakeString(Identity));

		// Without it the commit lands on the loaded revision's branch, which is the parent branch while the workspace's branch is at its branch point.
		Entries.AddDefaulted_GetRef()
			.SetEntryId(Entries.Num() - 1)
			.SetKey(TEXT("branch"))
			.SetValue(FLoreMetadata::MakeContext(Branch));

		const FString CompatibilityVersion = FLoreSourceControlModule::Get().GetCompatibilityVersion();
		if (!CompatibilityVersion.IsEmpty())
		{
			Entries.AddDefaulted_GetRef()
				.SetEntryId(Entries.Num() - 1)
				.SetKey(ID_Metadata_CompatibilityVersion)
				.SetValue(FLoreMetadata::MakeString(CompatibilityVersion));
		}

		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionTreeMetadataSetArgs Args{};
		Args
			.SetHandle(Tree)
			.SetEntries(Entries);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeMetadataSet(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors))
		{
			return false;
		}
	}

	// Commit the tree, which moves the branch's local latest to the new revision.
	FLoreHash CommittedRevision;
	{
		const auto Handler = [&CommittedRevision](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRevisionTreeCommitCompleteEventDataView CommitEvent = Event.AsRevisionTreeCommitComplete())
			{
				CommittedRevision = CommitEvent.GetRevisionHash();
			}
		};

		// Local only: the push uploads the revision, so one the push fails to publish never reaches the remote.
		FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);
		Globals.SetLocal(true);

		FLoreRevisionTreeCommitArgs Args{};
		Args.SetHandle(Tree);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionTreeCommit(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors) || CommittedRevision.IsZero())
		{
			return false;
		}
	}

	// Publish the revision, or move the local latest back when that fails.
	{
		FLoreHash PushedRevision;
		bool bFastForwardMerged = false;

		const auto Handler = [&PushedRevision, &bFastForwardMerged](FLoreEventView Event, uint64 UserContext)
		{
			if (FLoreRevisionGraphBranchPushedEventDataView PushedEvent = Event.AsRevisionGraphBranchPushed())
			{
				PushedRevision = PushedEvent.GetRevisionHash();
				bFastForwardMerged = PushedEvent.IsFastForwardMerged();
			}
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		// Lets the remote merge onto a branch latest that moved since this workspace synced.
		FLoreRevisionGraphBranchPushArgs Args{};
		Args
			.SetStore(Store)
			.SetRepository(Repository)
			.SetBranch(Branch)
			.SetFastForwardMerge(true);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		FLoreResult Result = LoreCore::LoreRevisionGraphBranchPush(Globals, Args, Callback);
		if (!AppendResult(Result, OutMessages, OutWarnings, OutErrors) || PushedRevision.IsZero())
		{
			// Moves the local latest back, so a later push does not publish the revision this one failed to.
			const auto SyncHandler = [](FLoreEventView Event, uint64 UserContext)
			{
			};

			FLoreRevisionGraphBranchSyncArgs SyncArgs{};
			SyncArgs
				.SetStore(Store)
				.SetRepository(Repository)
				.SetBranch(Branch)
				.SetTarget(FLoreRevisionIdentifier::MakeHash(LocalLatest))
				.SetForce(true)
				.SetExpectedLocalLatest(CommittedRevision);

			FLoreEventCallbackConfig SyncCallback(SyncHandler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

			FLoreResult SyncResult = LoreCore::LoreRevisionGraphBranchSync(Globals, SyncArgs, SyncCallback);
			AppendResult(SyncResult, OutMessages, OutWarnings, OutErrors);

			return false;
		}

		// A push that reports the branch's previous latest published nothing, so the caller must keep the files.
		if (PushedRevision == LocalLatest)
		{
			OutErrors.Add(LOCTEXT("TransientCheckInNotPublished", "Cannot check in, the push published no new revision.").ToString());
			return false;
		}

		if (bFastForwardMerged)
		{
			OutMessages.Add(FText::Format(LOCTEXT("TransientCheckInMerged", "Revision {0} was merged onto the branch's latest by the remote."), FText::FromString(PushedRevision.ToString())).ToString());
		}

		OutRevisionId = PushedRevision.ToString();
	}

	// Move the local latest back to the workspace's revision, leaving the workspace behind the remote as a check-in from elsewhere would.
	// Horde clones a workspace whose local latest is ahead of its revision again instead of cleaning it.
	{
		const auto Handler = [](FLoreEventView Event, uint64 UserContext)
		{
		};

		const FLoreGlobalArgs Globals = MakeGlobalArgs(CorrelationId, Identity);

		FLoreRevisionGraphBranchSyncArgs Args{};
		Args
			.SetStore(Store)
			.SetRepository(Repository)
			.SetBranch(Branch)
			.SetTarget(FLoreRevisionIdentifier::MakeHash(WorkspaceRevision))
			.SetForce(true);

		FLoreEventCallbackConfig Callback(Handler, 0, ELoreFoldChannels::Warnings | ELoreFoldChannels::Errors);

		// Not fatal: the revision is published.
		FLoreResult Result = LoreCore::LoreRevisionGraphBranchSync(Globals, Args, Callback);
		OutMessages.Append(MoveTemp(Result.Messages));
		OutWarnings.Append(MoveTemp(Result.Warnings));
		OutWarnings.Append(MoveTemp(Result.Errors));
	}

	return true;
}

} // namespace LoreSourceControlAPITransient

#undef LOCTEXT_NAMESPACE
