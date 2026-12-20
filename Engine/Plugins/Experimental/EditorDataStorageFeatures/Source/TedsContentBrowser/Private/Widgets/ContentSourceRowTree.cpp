// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceRowTree.h"

#include "Algo/AllOf.h"
#include "Algo/Reverse.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentSourceFavorites.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Framework/TypedElementSearcher.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"

namespace TedsContentBrowser::Private
{
	using namespace UE::Editor::DataStorage;

	// The most rows BuildPathFromRoot walks up, far deeper than a real folder tree. A corrupt hierarchy can hold a cycle, and TEDS
	// limits its own walks of a hierarchy for the same reason
	static constexpr int32 MaxRowTreeDepth = 1024;

	FString ReadCellText(const ICoreProvider& Storage, TConstArrayView<TSharedPtr<const FColumnSearcherInterface>> Searchers, RowHandle Row)
	{
		FString Text;
		for (const TSharedPtr<const FColumnSearcherInterface>& Searcher : Searchers)
		{
			Searcher->GetSearchableString(Text, Storage, Row);
			if (!Text.IsEmpty())
			{
				break;
			}
		}
		return Text;
	}

	TArray<RowHandle> FContentSourceRowTree::BuildPathFromRoot(RowHandle Row) const
	{
		TArray<RowHandle> Path;
		for (RowHandle Current = Row;
			Current != InvalidRowHandle && Path.Num() < MaxRowTreeDepth;
			Current = Storage.GetRelationObject(Hierarchy.NavigationHierarchy, Current))
		{
			Path.Add(Current);
			if (Current == RootLocation)
			{
				Algo::Reverse(Path);
				return Path;
			}
		}
		return {};
	}

	bool FContentSourceRowTree::IsNavigableRow(RowHandle Row) const
	{
		return Storage.MatchesColumns(Row, Hierarchy.NavigableConditions);
	}

	TArray<RowHandle> FContentSourceRowTree::GetChildRows(RowHandle Row) const
	{
		TArray<RowHandle> Children;
		if (Storage.IsRowAssigned(Row))
		{
			Storage.GetRelationSubjects(Hierarchy.NavigationHierarchy, Row, Children);
		}
		return Children;
	}

	FString FContentSourceRowTree::GetItemName(RowHandle Row) const
	{
		return ReadCellText(Storage, NameSearchers, Row);
	}

	RowHandle FContentSourceRowTree::FindChildRowByName(RowHandle Row, const FString& Name, EChildRowKind Kind) const
	{
		if (Name.IsEmpty())
		{
			return InvalidRowHandle;
		}
		// Verse names can differ by case only, so a name with the same case is chosen over one in another case
		const TArray<RowHandle> Children = GetChildRows(Row);
		for (const ESearchCase::Type SearchCase : { ESearchCase::CaseSensitive, ESearchCase::IgnoreCase })
		{
			for (const bool bIsFolder : { true, false })
			{
				const bool bTakesKind = bIsFolder ? Kind != EChildRowKind::Item : Kind != EChildRowKind::Folder;
				if (!bTakesKind)
				{
					continue;
				}
				if (const RowHandle* Child = Children.FindByPredicate([this, &Name, SearchCase, bIsFolder](RowHandle Candidate)
					{
						return IsNavigableRow(Candidate) == bIsFolder && GetItemName(Candidate).Equals(Name, SearchCase);
					}))
				{
					return *Child;
				}
			}
		}
		return InvalidRowHandle;
	}

	FString FContentSourceRowTree::GetItemPathKey(RowHandle Row) const
	{
		// Two folders or two items of one path share one key: they show the same name and path, so no saved data tells them apart
		const TArray<RowHandle> Path = Storage.IsRowAssigned(Row) ? BuildPathFromRoot(Row) : TArray<RowHandle>();
		if (Path.Num() < 2)
		{
			return FString();
		}
		TArray<FString> FolderNames;
		FString ItemName;
		for (int32 Index = 1; Index < Path.Num(); ++Index)
		{
			const bool bIsFolder = IsNavigableRow(Path[Index]);
			FString Name = GetItemName(Path[Index]);
			// MakeItemPathKey makes the key of a folder for an empty item name
			if (Name.IsEmpty() || (!bIsFolder && Index < Path.Num() - 1))
			{
				return FString();
			}
			if (bIsFolder)
			{
				FolderNames.Add(MoveTemp(Name));
			}
			else
			{
				ItemName = MoveTemp(Name);
			}
		}
		return UE::Editor::ContentBrowser::MakeItemPathKey(FolderNames, ItemName);
	}

	TArray<RowHandle> FContentSourceRowTree::FindItemsByPathKey(TConstArrayView<FString> Keys) const
	{
		TArray<RowHandle> Rows;
		if (!Storage.IsRowAssigned(RootLocation))
		{
			return Rows;
		}
		for (const FString& Key : Keys)
		{
			bool bIsFolder = false;
			const TArray<FString> Names = Favorites::ParsePathKey(Key, bIsFolder);
			RowHandle Row = Names.IsEmpty() ? InvalidRowHandle : RootLocation;
			for (int32 Index = 0; Index < Names.Num() && Row != InvalidRowHandle; ++Index)
			{
				const bool bIsLast = Index == Names.Num() - 1;
				Row = FindChildRowByName(Row, Names[Index], !bIsLast || bIsFolder ? EChildRowKind::Folder : EChildRowKind::Item);
			}
			// The search of a name also finds a row with another case, which is another item in a content source with case-sensitive names
			if (Row != InvalidRowHandle && GetItemPathKey(Row).Equals(Key, ESearchCase::CaseSensitive))
			{
				Rows.AddUnique(Row);
			}
		}
		return Rows;
	}

	bool FContentSourceRowTree::IsListedInFolder(RowHandle Row) const
	{
		const TArray<RowHandle> Path = Storage.IsRowAssigned(Row) ? BuildPathFromRoot(Row) : TArray<RowHandle>();
		// The first entry of Path is RootLocation, which lists the rows below it as a folder does
		return Path.Num() > 1
			&& !Storage.HasColumns<FHideRowFromUITag>(Row)
			&& Algo::AllOf(MakeArrayView(Path).Slice(1, Path.Num() - 2), [this](RowHandle Folder)
			{
				return IsNavigableRow(Folder) && !Storage.HasColumns<FHideRowFromUITag>(Folder);
			});
	}
}
