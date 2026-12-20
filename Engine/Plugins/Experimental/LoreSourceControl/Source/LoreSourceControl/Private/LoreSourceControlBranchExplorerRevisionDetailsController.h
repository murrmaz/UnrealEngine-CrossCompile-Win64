// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "ILoreSourceControlBranchExplorerController.h"
#include "ILoreSourceControlBranchExplorerRevisionDetailsController.h"
#include "LoreSourceControlBranchExplorerCache.h"
#include "LoreSourceControlSchema.h"

/** Loads the details and the files of the revisions shown in the branch explorer into the context cache of the explorer, and acts on those files */
class FLoreSourceControlBranchExplorerRevisionDetailsController
	: public TSharedFromThis<FLoreSourceControlBranchExplorerRevisionDetailsController>
	, public ILoreSourceControlBranchExplorerRevisionDetailsController
{
public:
	/** The owner is the explorer controller, which also owns the context cache and must outlive it */
	FLoreSourceControlBranchExplorerRevisionDetailsController(ILoreSourceControlBranchExplorerController& InOwner, FLoreSourceControlBranchExplorerCache& InContextCache);

	//~ Begin ILoreSourceControlBranchExplorerRevisionDetailsController interface
	virtual void RequestRevisionDetails(const FString& InBranchId, const FString& InRevisionId) override;
	virtual TSharedPtr<FLoreBranchExplorerRevisionData> FindRevision(const FString& InBranchId, const FString& InRevisionId) const override;
	virtual bool IsRevisionLoading(const FString& InRevisionId) const override;
	virtual bool IsRevisionFilesLoading(const FString& InRevisionId) const override;
	virtual FLoreSourceControlBranchExplorerRevisionDetailsChanged& OnRevisionDetailsChanged() override;
	virtual bool IsFocusable(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) const override;
	virtual void Focus(ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) override;
	virtual void SyncToRevisionAndFocus(const FString& InRevisionId, ELoreBranchExplorerFocusTarget InTarget, const FString& InAbsoluteFilePath) override;
	virtual void DiffRevisions(const FLoreBranchExplorerRevisionData& InRevision, const FString& InOtherRevisionId) override;
	//~ End ILoreSourceControlBranchExplorerRevisionDetailsController interface

	/** Drops the responses of the requests in flight */
	void Reset();

private:
	/** Adds the revision to the context of the given branch, and of any other branch that requested it meanwhile, then fetches its files */
	void FetchRevision(const FString& InRepositoryRoot, const FString& InBranchId, const FString& InRevisionId);
	void FetchFiles(const FString& InRepositoryRoot, const FString& InRevisionId);
	void OnFilesFetched(const FString& InRepositoryRoot, FLoreBranchExplorerRevisionData& InOutRevision, const TArray<FLoreSourceControlAssetRef>& InAssets);
	/** Display name of the asset definition for the given class, the class path when unknown, empty for no class */
	FString GetAssetType(const FString& InAssetClass);

	ILoreSourceControlBranchExplorerController& Owner;
	FLoreSourceControlBranchExplorerCache& ContextCache;
	/** Keyed by repository root and revision, as revision ids repeat across repositories; holds the branches waiting for it */
	TMap<TPair<FString, FString>, TSet<FString>> RevisionsInFlight;
	TSet<TPair<FString, FString>> FilesInFlight;
	TMap<FString, FString> AssetTypes;
	FLoreSourceControlBranchExplorerRevisionDetailsChanged OnDetailsChangedDelegate;
};
