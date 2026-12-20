// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "HAL/Platform.h"
#include "ILoreSourceControlBranchExplorerController.h"
#include "Templates/SharedPointer.h"

/** Editor views a file of a revision can be focused in */
enum class ELoreBranchExplorerFocusTarget : uint8
{
	Viewport,
	ContentBrowser,
	ReferenceViewer,
};

/** Loads the revisions of the inspected repository shown in the Revision Details panel, and acts on the files they changed */
class ILoreSourceControlBranchExplorerRevisionDetailsController
{
public:
	virtual ~ILoreSourceControlBranchExplorerRevisionDetailsController() = default;

	/** Broadcasts the details of the given revision, fetching what the given branch has not cached */
	virtual void RequestRevisionDetails(const FString& InBranchId, const FString& InRevisionId) = 0;
	/** The given revision as cached for the given branch, null when not fetched */
	virtual TSharedPtr<FLoreBranchExplorerRevisionData> FindRevision(const FString& InBranchId, const FString& InRevisionId) const = 0;
	virtual bool IsRevisionLoading(const FString& InRevisionId) const = 0;
	virtual bool IsRevisionFilesLoading(const FString& InRevisionId) const = 0;
	virtual FLoreSourceControlBranchExplorerRevisionDetailsChanged& OnRevisionDetailsChanged() = 0;

	/** Whether the file, as it is in the synced revision, can be focused in the given view */
	virtual bool IsFocusable(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) const = 0;
	virtual void Focus(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) = 0;
	/** Syncs the inspected repository to the given revision, then focuses the file only if the sync succeeded */
	virtual void SyncToRevisionAndFocus(const FString& InRevisionId, ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) = 0;

	/** Shows the files changed by the given revision, compared to the given other revision */
	virtual void DiffRevisions(const FLoreBranchExplorerRevisionData& InRevision, const FString& InOtherRevisionId) = 0;
};
