// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "SearchProviderFactory.h"
#include "TedsColumnsSearchNode.h"
#include "TedsQueryStackExecutor.h"
#include "UObject/NameTypes.h"

#include "TedsQueryStackSearchProviderFactory.generated.h"


UCLASS()
class UTedsQueryStackSearchProviderFactory final : public UUniversalSearchProviderFactory
{
	GENERATED_BODY()

public:
	virtual ~UTedsQueryStackSearchProviderFactory() override = default;

	virtual void Initialize() override;
	virtual void BeginDestroy() override;

	virtual void GetGroups(TArray<UE::UniversalSearch::FGroupDescription>& Groups) override;

protected:
	virtual void Search(TSharedPtr<UE::UniversalSearch::FSearchResults> Results, TConstArrayView<FName> Groups, FStringView Text) override;
	/** Stops the search for Results, if it's the active one, so its nodes stop refreshing. */
	virtual void ClearSearch(TSharedPtr<UE::UniversalSearch::FSearchResults> Results) override;

private:
	void OnSearchUpdate(const TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode>& Parent);
	/** Copies the searched groups' rows and search state from the search node if it changed since the last copy. */
	void SyncGroups();
	/** Runs one search that matches nothing while no search runs, so the first real search doesn't match its queries to every table. */
	void WarmUp();
	void OnUpdate();
	void ReleaseDataStorage();
	/** Adds a row for each of the project's Verse functions whose name contains Text, read from the Verse path registry. */
	void SearchVerseFunctions(FStringView Text);
	void RemoveVerseFunctionRows();

	/** Entities, and actors when actor authoring is enabled. */
	FName ActorsEntitiesGroupName = TEXT("UniSearch::ActorsEntities");
	FName PrefabsGroupName = TEXT("UniSearch::Prefabs");
	/** Verse types backed by an asset, then assets without a Verse type. */
	FName AssetsGroupName = TEXT("UniSearch::Assets");
	/** Verse types declared only in code, Verse fields, then the project's Verse functions. */
	FName VerseGroupName = TEXT("UniSearch::Verse");
	/**
	 * Rows for the functions the last search found. The registry sync makes no rows for functions, so these live until the next search:
	 * not only until ClearSearch, as the palette clears its search when it closes, before the action picked on a result runs.
	 */
	TArray<UE::Editor::DataStorage::RowHandle> VerseFunctionRows;

	/** One search over every group, with a query per name column; SyncGroups splits the matches by group. */
	TSharedPtr<UE::Editor::DataStorage::QueryStack::FColumnsSearchNode> SearchNode;
	TSharedPtr<UE::Editor::DataStorage::QueryStack::FCooperativeExecutor> Executor;
	/** The matches a partition takes, which SyncGroups filters for its group. */
	enum class EPartitionRows : uint8
	{
		ActorsEntities,
		PrefabAssets,
		AssetBackedVerseTypes,
		CodeVerseTypes,
		VerseFields,
		AssetsWithoutVerseType,
	};
	struct FGroupPartition
	{
		/** A match is in the partition if it has any of these columns and none of NoneOf. */
		TArray<const UScriptStruct*> AnyOf;
		TArray<const UScriptStruct*> NoneOf;
		EPartitionRows Rows;
	};
	/** A group's partitions, in the order its rows are listed. */
	TMap<FName, TArray<FGroupPartition>> GroupPartitions;
	bool bWarmedUp = false;
	
	// The following variables are only set when a search is active.
	struct FActiveSearch
	{
		TSharedPtr<UE::UniversalSearch::FSearchResults> Results; // Stores the results of the search. Only set if there's an active search.
		using GroupsMap = TMap<FName, bool>;
		GroupsMap Groups;
		/** The search node revision the groups' results were last copied at. */
		TOptional<UE::Editor::DataStorage::QueryStack::INode::RevisionId> CopiedRevision;
		bool CompletionReported = false;
	};
	FActiveSearch ActiveSearch;
};