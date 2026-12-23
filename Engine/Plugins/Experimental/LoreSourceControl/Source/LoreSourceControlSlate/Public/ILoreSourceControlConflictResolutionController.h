// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Delegates/Delegate.h"

/** The conflict state for the asset */
enum class EConflictState : uint8
{
	None,
	Conflict,
	Resolved
};

/** The resolve state for the asset */
enum class EConflictResolveState : uint8
{
	None,
	Mine,
	Theirs,
	Base,
	Merge,
	AutoMerge
};

/** The result information for an operation */
enum class EConflictOperationResult : uint8
{
	Failed,
	Succeeded,
	Cancelled,
};

/** The data associated with each conflict */
struct FLoreSourceControlConflictData
{
	/** The absolute filename of the file in conflict */
	FString FileName;

	struct FRevision
	{
		/** The absolute filename of this revision's copy of the file */
		FString RevisionFileName;

		/** The absolute filename of the thumbnail of the file in conflict */
		FString ThumbFileName;

		/** The user our work is in conflict with (for example: John Doe) */
		FString UserName;
		/** The user identifier our work is in conflict with (for example: a GUID) **/
		FString UserId;

		/** The (beautified) asset name of the file */
		FString AssetName;
		/** The asset class (material, texture) of the file */
		FString AssetClass;
		/** The asset class color taken from the AssetDefinition of the file */
		FLinearColor AssetColor = FLinearColor::Transparent;

		/** The revision id of the asset */
		FString RevisionId;
		/** The revision sequence of the asset */
		uint64  RevisionSequence = 0;
		/** The revision description */
		FString RevisionDescription;
		/** The revision branch id it was created on */
		FString RevisionBranchId;
		/** The revision branch name it was created on */
		FString RevisionBranchName;

		/** The modified date of the asset */
		FDateTime DateModified;

		/** The size of the asset */
		int64 Size = 0;

		/** The tags associated with the file */
		TMap<FString, FString> Tags;

		/** The flags */
		bool bDeleted = false;
		bool bYours = false;
		bool bOnDisk = false;
	};

	/** The revision information, one entry per displayed column */
	TArray<FRevision> Revisions;

	/** The current ConflictState */
	EConflictState ConflictState = EConflictState::None;

	/** The current ResolveState */
	EConflictResolveState ResolveState = EConflictResolveState::None;

	/** The flags */
	bool bMergeable = false;

	/** Helper functions */
	const FString& GetAssetName() const
	{
		for (const FRevision& Revision : Revisions)
		{
			if (!Revision.bDeleted)
			{
				return Revision.AssetName;
			}
		}

		static const FString EmptyName;
		return EmptyName;
	}
};

DECLARE_MULTICAST_DELEGATE_OneParam(FLoreSourceControlConflictsChanged, const TArray<TSharedPtr<FLoreSourceControlConflictData>>&);

DECLARE_DELEGATE_OneParam(FLoreSourceControlConflictsOperationCompleted, EConflictOperationResult);

/** Shows the revisions of a set of files side by side */
class ILoreSourceControlCompareController : public TSharedFromThis<ILoreSourceControlCompareController>
{
public:
	virtual ~ILoreSourceControlCompareController() = default;

public:
	/** Requests the current list of files. */
	virtual void Refresh() = 0;

	/** Requests the revision data (metadata, thumbnails) of the given file, if it is not available yet */
	virtual void Request(const FString& File) = 0;

	/** Diffs the given file using the diff utils */
	virtual bool Diff(const FString& File) = 0;

	/** Diffs the given file in Visual Studio Code */
	virtual bool DiffVisualStudioCode(const FString& File) = 0;

	/** Applies the given revision of each file to the project as local changes, after asking for confirmation. */
	/** Note: this is a blocking operation! */
	/** Note: this can trigger a world reload! */
	virtual bool Apply(const TMap<FString, FString>& InRevisionIds) = 0;

	/** Focuses the given file in the view port */
	virtual bool FocusViewport(const FString& File) = 0;

	/** Focuses the given file in the content browser. */
	virtual bool FocusContentBrowser(const FString& File) = 0;

	/** Focuses the given file in the reference viewer. */
	virtual bool FocusReferenceViewer(const FString& File) = 0;

	/** Focuses the given file in Visual Studio Code. */
	virtual bool FocusVisualStudioCode(const FString& File) = 0;

	/** Flags */
	virtual bool IsDiffable(const FString& File) = 0;
	virtual bool IsAppliable(const FString& File) = 0;
	virtual bool IsFocusableInViewport(const FString& File) = 0;
	virtual bool IsFocusableInContentBrowser(const FString& File) = 0;
	virtual bool IsFocusableInReferenceViewer(const FString& File) = 0;

public:
	/** Register a listener */
	virtual FDelegateHandle RegisterSourceControlConflictsChanged(const FLoreSourceControlConflictsChanged::FDelegate& SourceControlConflictsChanged) = 0;

	/** Unregister a listener */
	virtual void UnregisterSourceControlConflictsChanged(FDelegateHandle Handle) = 0;
};

/** Shows the files in conflict side by side, and resolves them */
class ILoreSourceControlConflictResolutionController : public ILoreSourceControlCompareController
{
public:
	/** Requests that conflicts be resolved in their current state. */
	virtual void Confirm(const FLoreSourceControlConflictsOperationCompleted& InOperationCompleteDelegate = FLoreSourceControlConflictsOperationCompleted()) = 0;

	/** Requests that the given files are resolved with the given versions. */
	/** Note: this is a blocking operation! */
	/** Note: this can trigger a world reload! */
	virtual bool Resolve(const TArray<FString>& InFilesMine, const TArray<FString>& InFilesTheirs, bool bInteractive = true) = 0;

	/** Merges the given file in Visual Studio Code's 3-way merge view. */
	virtual bool MergeVisualStudioCode(const FString& File) = 0;

	/** Shows the modal asking for confirmation of the 'Resolve Conflicts' action. */
	virtual bool ShowConfirmModal() = 0;

	/** Getters */
	virtual int32 GetNumConflictsUpcoming() = 0;
};
