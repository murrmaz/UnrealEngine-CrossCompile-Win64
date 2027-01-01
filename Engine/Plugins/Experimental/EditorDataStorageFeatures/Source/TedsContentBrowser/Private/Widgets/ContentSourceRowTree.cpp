// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceRowTree.h"

#include "Algo/Reverse.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentSourceFavorites.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Framework/TypedElementSearcher.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Internationalization/LocKeyFuncs.h"

namespace TedsContentBrowser::Private
{
	using namespace UE::Editor::DataStorage;

	// The most rows BuildPathFromRoot walks up, far deeper than a real folder tree. A corrupt hierarchy can hold a cycle, and TEDS
	// limits its own walks of a hierarchy for the same reason
	static constexpr int32 MaxRowTreeDepth = 1024;

	struct FContentSourceRowTree::FChildRowsByName
	{
		/** The children of one kind of one location by name, with its case, in the order of GetChildRows */
		using FNamedChildren = TMap<FString, TArray<RowHandle>, FDefaultSetAllocator, FLocKeyMapFuncs<TArray<RowHandle>>>;

		/** The location children of each location, then the item children of each location */
		TMap<RowHandle, FNamedChildren> LocationChildren;
		TMap<RowHandle, FNamedChildren> ItemChildren;
	};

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
			Current = GetParentRow(Current))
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

	RowHandle FContentSourceRowTree::GetParentRow(RowHandle Row) const
	{
		const RowHandle Parent = Storage.GetRelationObject(Hierarchy.NavigationHierarchy, Row);
		return Parent == InvalidRowHandle && ExtraItemLocations ? ExtraItemLocations->FindRef(Row, InvalidRowHandle) : Parent;
	}

	bool FContentSourceRowTree::IsNavigableRow(RowHandle Row) const
	{
		return Storage.MatchesColumns(Row, Hierarchy.NavigableConditions);
	}

	bool FContentSourceRowTree::IsShownByQuery(RowHandle Row, const FQueryDescription& Query) const
	{
		// Only the conditions are tested, as FFolderRowsNode tests the children of a location
		return IsNavigableRow(Row) || !Query.Conditions.IsSet() || Storage.MatchesColumns(Row, Query.Conditions.GetValue());
	}

	TArray<RowHandle> FContentSourceRowTree::GetChildRows(RowHandle Row) const
	{
		TArray<RowHandle> Children;
		if (Storage.IsRowAssigned(Row))
		{
			Storage.GetRelationSubjects(Hierarchy.NavigationHierarchy, Row, Children);
			if (Hierarchy.FindExtraItems && (Row == RootLocation || IsNavigableRow(Row)))
			{
				Children.Append(Hierarchy.FindExtraItems(Row));
			}
		}
		return Children;
	}

	FString FContentSourceRowTree::GetItemName(RowHandle Row) const
	{
		return ReadCellText(Storage, NameSearchers, Row);
	}

	TArray<RowHandle> FContentSourceRowTree::FindChildRowsByName(TConstArrayView<RowHandle> Rows, const FString& Name, EChildRowKind Kind) const
	{
		TArray<RowHandle> MatchedRows;
		if (Name.IsEmpty())
		{
			return MatchedRows;
		}
		// Two names can differ by case only, and each names its own row, so a name in another case matches only when no child of Rows
		// has the name in the same case
		TArray<RowHandle> Children;
		for (const RowHandle Row : Rows)
		{
			Children.Append(GetChildRows(Row));
		}
		for (const ESearchCase::Type SearchCase : { ESearchCase::CaseSensitive, ESearchCase::IgnoreCase })
		{
			for (const bool bIsFolder : { true, false })
			{
				const bool bTakesKind = bIsFolder ? Kind != EChildRowKind::Item : Kind != EChildRowKind::Folder;
				if (!bTakesKind)
				{
					continue;
				}
				for (const RowHandle Child : Children)
				{
					if (IsNavigableRow(Child) == bIsFolder && GetItemName(Child).Equals(Name, SearchCase))
					{
						MatchedRows.AddUnique(Child);
					}
				}
			}
			if (!MatchedRows.IsEmpty())
			{
				break;
			}
		}
		return MatchedRows;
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
		FChildRowsByName ChildRows;
		// One call can take the path keys of many items
		TSet<RowHandle> AddedRows;
		for (const FString& Key : Keys)
		{
			for (const RowHandle Row : MatchPathKey(Key, Keys.Num() > 1 ? &ChildRows : nullptr).Rows)
			{
				// An extra item which two locations list has the path of one of them only
				if (!GetItemPathKey(Row).Equals(Key, ESearchCase::CaseSensitive))
				{
					continue;
				}
				bool bIsAdded = false;
				AddedRows.Add(Row, &bIsAdded);
				if (!bIsAdded)
				{
					Rows.Add(Row);
				}
			}
		}
		return Rows;
	}

	RowHandle FContentSourceRowTree::PickListedRow(TConstArrayView<RowHandle> Rows, const TFunction<bool(RowHandle)>& ExcludedItems,
		const FQueryDescription& Query) const
	{
		for (const bool bIsExtraItem : { false, true })
		{
			for (const RowHandle Row : Rows)
			{
				const bool bIsListed = IsListedInFolder(Row) && !(ExcludedItems && ExcludedItems(Row)) && IsShownByQuery(Row, Query);
				if (bIsListed && (Storage.GetRelationObject(Hierarchy.NavigationHierarchy, Row) == InvalidRowHandle) == bIsExtraItem)
				{
					return Row;
				}
			}
		}
		return InvalidRowHandle;
	}

	TMap<RowHandle, RowHandle> FContentSourceRowTree::FindExtraItemLocationsOnPaths(TConstArrayView<FString> Keys) const
	{
		TMap<RowHandle, RowHandle> Locations;
		if (!Hierarchy.FindExtraItems)
		{
			return Locations;
		}
		FChildRowsByName ChildRows;
		for (const FString& Key : Keys)
		{
			for (const TPair<RowHandle, RowHandle>& ItemLocation : MatchPathKey(Key, Keys.Num() > 1 ? &ChildRows : nullptr).ExtraItemLocations)
			{
				// An item which two locations list keeps the location found first
				if (!Locations.Contains(ItemLocation.Key))
				{
					Locations.Add(ItemLocation.Key, ItemLocation.Value);
				}
			}
		}
		return Locations;
	}

	FContentSourceRowTree::FPathKeyMatch FContentSourceRowTree::MatchPathKey(const FString& Key, FChildRowsByName* InOutChildRows) const
	{
		FPathKeyMatch Match;
		bool bIsFolder = false;
		const TArray<FString> Names = Favorites::ParsePathKey(Key, bIsFolder);
		if (!Names.IsEmpty())
		{
			Match.Rows.Add(RootLocation);
		}
		// Two rows of one kind with one name in one location share the key, so each name of the key can match several rows
		for (int32 Index = 0; Index < Names.Num(); ++Index)
		{
			const bool bIsLocation = Index < Names.Num() - 1 || bIsFolder;
			TArray<RowHandle> MatchedChildren;
			for (const RowHandle Parent : Match.Rows)
			{
				auto AddMatchedChild = [this, &MatchedChildren, &Match, Parent](RowHandle Child)
				{
					MatchedChildren.AddUnique(Child);
					// GetChildRows lists the extra items after the children, so a row with no parent in the relation is an extra item
					if (Storage.GetRelationObject(Hierarchy.NavigationHierarchy, Child) == InvalidRowHandle && !Match.ExtraItemLocations.Contains(Child))
					{
						Match.ExtraItemLocations.Add(Child, Parent);
					}
				};
				// A walk down one key reads each location once, so it reads the children with no index
				if (!InOutChildRows)
				{
					for (const RowHandle Child : GetChildRows(Parent))
					{
						if (IsNavigableRow(Child) == bIsLocation && GetItemName(Child).Equals(Names[Index], ESearchCase::CaseSensitive))
						{
							AddMatchedChild(Child);
						}
					}
					continue;
				}
				// The keys of one call can share a location of many children, such as the items of one menu. Only the children of the kind of
				// the name get their name read
				TMap<RowHandle, FChildRowsByName::FNamedChildren>& KindChildren = bIsLocation ? InOutChildRows->LocationChildren : InOutChildRows->ItemChildren;
				FChildRowsByName::FNamedChildren* ChildrenByName = KindChildren.Find(Parent);
				if (!ChildrenByName)
				{
					ChildrenByName = &KindChildren.Add(Parent);
					for (const RowHandle Child : GetChildRows(Parent))
					{
						if (IsNavigableRow(Child) == bIsLocation)
						{
							ChildrenByName->FindOrAdd(GetItemName(Child)).Add(Child);
						}
					}
				}
				if (const TArray<RowHandle>* NamedChildren = ChildrenByName->Find(Names[Index]))
				{
					for (const RowHandle Child : *NamedChildren)
					{
						AddMatchedChild(Child);
					}
				}
			}
			Match.Rows = MoveTemp(MatchedChildren);
		}
		return Match;
	}

	bool FContentSourceRowTree::IsListedInFolder(RowHandle Row) const
	{
		TMap<RowHandle, int32> LocationDepths;
		return IsListedInFolder(Row, LocationDepths);
	}

	bool FContentSourceRowTree::IsListedInFolder(RowHandle Row, TMap<RowHandle, int32>& InOutLocationDepths) const
	{
		if (!Storage.IsRowAssigned(Row) || Row == RootLocation || Storage.HasColumns<FHideRowFromUITag>(Row))
		{
			return false;
		}
		// The locations from the parent of Row up to RootLocation, or up to the first location of a known result
		TArray<RowHandle, TInlineAllocator<16>> Locations;
		// The number of rows from the last location of the walk up to RootLocation, or INDEX_NONE when that location lists no row
		int32 Depth = INDEX_NONE;
		for (RowHandle Location = GetParentRow(Row); Location != InvalidRowHandle; Location = GetParentRow(Location))
		{
			// Row and RootLocation are rows of the path too, which BuildPathFromRoot limits to MaxRowTreeDepth rows. A location near the
			// top of a walk which stops here can be close enough to RootLocation, so no result is kept
			if (Locations.Num() + 2 > MaxRowTreeDepth)
			{
				return false;
			}
			if (const int32* KnownDepth = InOutLocationDepths.Find(Location))
			{
				Depth = *KnownDepth;
				break;
			}
			// RootLocation lists the rows below it whatever its columns
			if (Location == RootLocation)
			{
				Depth = 1;
				break;
			}
			Locations.Add(Location);
		}
		for (int32 Index = Locations.Num() - 1; Index >= 0; --Index)
		{
			const bool bIsListed = Depth != INDEX_NONE && IsNavigableRow(Locations[Index]) && !Storage.HasColumns<FHideRowFromUITag>(Locations[Index]);
			Depth = bIsListed ? Depth + 1 : INDEX_NONE;
			InOutLocationDepths.Add(Locations[Index], Depth);
		}
		// A row below a known location can have a path longer than BuildPathFromRoot gives, which gives no path key
		return Depth != INDEX_NONE && Depth + 1 <= MaxRowTreeDepth;
	}

	TMap<RowHandle, RowHandle> FContentSourceRowTree::FindExtraItemLocations(RowHandle Location) const
	{
		TMap<RowHandle, RowHandle> Locations;
		if (!Hierarchy.FindExtraItems || !Storage.IsRowAssigned(Location))
		{
			return Locations;
		}
		TArray<RowHandle> PendingLocations = { Location };
		// A corrupt hierarchy can hold a cycle, which the walk visits once
		TSet<RowHandle> VisitedLocations;
		while (!PendingLocations.IsEmpty())
		{
			const RowHandle PendingLocation = PendingLocations.Pop(EAllowShrinking::No);
			bool bIsAlreadyVisited = false;
			VisitedLocations.Add(PendingLocation, &bIsAlreadyVisited);
			if (bIsAlreadyVisited)
			{
				continue;
			}
			Storage.ForEachRelationSubject(Hierarchy.NavigationHierarchy, PendingLocation, [this, &PendingLocations](RowHandle Child)
			{
				if (IsNavigableRow(Child))
				{
					PendingLocations.Add(Child);
				}
			});
			for (const RowHandle Item : Hierarchy.FindExtraItems(PendingLocation))
			{
				// An item which two locations list keeps the location found first
				if (Storage.IsRowAvailable(Item) && !Locations.Contains(Item))
				{
					Locations.Add(Item, PendingLocation);
					if (IsNavigableRow(Item))
					{
						PendingLocations.Add(Item);
					}
				}
			}
		}
		return Locations;
	}
}
