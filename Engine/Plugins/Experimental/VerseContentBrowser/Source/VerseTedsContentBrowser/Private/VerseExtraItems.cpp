// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseExtraItems.h"

#include "Algo/AnyOf.h"
#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"
#include "AssetRegistry/ARFilter.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Containers/VersePath.h"
#include "ContentBrowserDataUtils.h"
#include "DataStorage/Features.h"
#include "Elements/Columns/TedsTypeInfoColumns.h"
#include "Elements/Columns/TypedElementTypeInfoColumns.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Math/NumericLimits.h"
#include "Misc/PathViews.h"
#include "Misc/StringBuilder.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "TedsAssetDataColumns.h"
#include "TedsVersePathRegistry.h"
#include "Verse/VersePathRegistry.h"
#include "VerseFields/VerseFieldsAPI.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseExtraItems)

const FName UVerseExtraItemsFactory::VirtualModuleTableName(TEXT("Editor_VerseVirtualModuleTable"));
const FName UVerseExtraItemsFactory::AssetTableName(TEXT("Editor_VerseExtraAssetTable"));

void UVerseExtraItemsFactory::RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage)
{
	DataStorage.RegisterTable<FVerseExtraItemColumn, FVerseVirtualModuleTag>(VirtualModuleTableName);
	DataStorage.RegisterTable<FVerseExtraItemColumn, FVerseExtraAssetColumn>(AssetTableName);
}

namespace VerseContentBrowser::Private
{
	static TWeakPtr<FVerseExtraItems> SharedExtraItems;

	static TMap<FString, FString> TestVersePathsByMountName;

	static TFunction<TArray<FSoftObjectPath>()> TestListAssets;

	/** The number of FVerseExtraItems made, which makes the name of the time slice of each unique */
	static int32 NumInstancesMade = 0;

	/**
	 * Returns the Verse path of the parent of VersePath, or the root for a domain. GetParentVersePath lowercases the domain, which the
	 * Path column of a virtual module would show
	 */
	static FStringView GetParentPath(FStringView VersePath)
	{
		int32 Separator = INDEX_NONE;
		return VersePath.FindLastChar(TEXT('/'), Separator) && Separator > 0 ? VersePath.Left(Separator) : TEXTVIEW("/");
	}

	/** Returns the domain of a Verse path, such as Foo.com for /Foo.com/A */
	static FStringView GetVersePathDomain(FStringView VersePath)
	{
		const FStringView Rest = VersePath.TrimStart().RightChop(1);
		int32 Separator = INDEX_NONE;
		return Rest.FindChar(TEXT('/'), Separator) ? Rest.Left(Separator) : Rest;
	}

	/** Returns the last part of a Verse path, which its item shows as its name */
	static FStringView GetVersePathLeafName(FStringView VersePath)
	{
		int32 Separator = INDEX_NONE;
		return VersePath.FindLastChar(TEXT('/'), Separator) ? VersePath.RightChop(Separator + 1) : VersePath;
	}

	/** Returns the name of the asset type of AssetData, as the regular Content Browser shows it, such as Level */
	static FText FindAssetTypeText(const FAssetData& AssetData)
	{
		const UAssetDefinitionRegistry* Registry = UAssetDefinitionRegistry::Get();
		const UAssetDefinition* AssetDefinition = Registry ? Registry->GetAssetDefinitionForAsset(AssetData) : nullptr;
		return AssetDefinition ? AssetDefinition->GetAssetDisplayName() : FText::FromName(AssetData.AssetClassPath.GetAssetName());
	}

	/**
	 * Returns the Verse path of each plugin with content and a Verse path, by the name of its mount point, as FPackageName::GetVersePath
	 * gives a Verse path to each asset of such a plugin
	 */
	static TMap<FName, FString> FindMountVersePaths()
	{
		TMap<FName, FString> VersePaths;
		if (!TestVersePathsByMountName.IsEmpty())
		{
			for (const TPair<FString, FString>& TestMount : TestVersePathsByMountName)
			{
				VersePaths.Add(FName(TestMount.Key), TestMount.Value);
			}
			return VersePaths;
		}
		// A plugin which mounts later comes through OnNewPluginMounted
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPluginsWithContent())
		{
			if (!Plugin->GetVersePath().IsEmpty() && Plugin->IsMounted())
			{
				VersePaths.Add(FName(Plugin->GetName()), Plugin->GetVersePath());
			}
		}
		return VersePaths;
	}

	/** Returns the Verse path of the mount point of PackageName in MountVersePaths, else null */
	static const FString* FindMountVersePath(const TMap<FName, FString>& MountVersePaths, FStringView PackageName)
	{
		// A mount point is an existing name, so the search of the name makes no FName and no FString for each of the many assets
		const FStringView MountNameView = FPathViews::GetMountPointNameFromPath(PackageName);
		const FName MountName(MountNameView.Len(), MountNameView.GetData(), FNAME_Find);
		return MountName.IsNone() ? nullptr : MountVersePaths.Find(MountName);
	}

	/**
	 * Returns true if LinkRow is the value row of a Verse row which is no longer a field. A recompile which changes a field into a class
	 * keeps the row of the field, and the old value row keeps its link to an asset until a registry sync after the old value object is
	 * destroyed. The class does not show that asset. FieldValueOfRelation is the relation of a value row to its field
	 */
	static bool IsStaleFieldValueRow(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RelationTypeHandle FieldValueOfRelation,
		UE::Editor::DataStorage::RowHandle LinkRow)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle FieldRow = Storage.IsValidRelationType(FieldValueOfRelation) ? Storage.GetRelationObject(FieldValueOfRelation, LinkRow) : InvalidRowHandle;
		// A value row with no field row, as before its field links it, keeps the link. So does the value row of a removed field, which the
		// registry sync after the destroy of its object removes
		if (!Storage.IsRowAvailable(FieldRow))
		{
			return false;
		}
		// A row whose kind is not known yet, as during a Verse build, keeps the link
		const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, FieldRow).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
		return Kind != UE::Editor::DataStorage::EVersePathKind::Field && Kind != UE::Editor::DataStorage::EVersePathKind::Undetermined;
	}
} // namespace VerseContentBrowser::Private

TSharedRef<VerseContentBrowser::FVerseExtraItems> VerseContentBrowser::FVerseExtraItems::GetShared(UE::Editor::DataStorage::ICoreProvider& InStorage)
{
	if (const TSharedPtr<FVerseExtraItems> ExtraItems = Private::SharedExtraItems.Pin(); ExtraItems && &ExtraItems->Storage == &InStorage)
	{
		return ExtraItems.ToSharedRef();
	}
	const TSharedRef<FVerseExtraItems> ExtraItems = MakeShared<FVerseExtraItems>(InStorage);
	Private::SharedExtraItems = ExtraItems;
	return ExtraItems;
}

bool VerseContentBrowser::FVerseExtraItems::IsShownAsset(const FAssetData& AssetData)
{
	return !AssetData.IsRedirector() && ContentBrowserDataUtils::IsPrimaryAsset(AssetData);
}

void VerseContentBrowser::FVerseExtraItems::SetSharedForTesting(const TSharedRef<FVerseExtraItems>& ExtraItems)
{
	Private::SharedExtraItems = ExtraItems;
}

void VerseContentBrowser::FVerseExtraItems::SetVerseMountsForTesting(TMap<FString, FString> VersePathsByMountName, TFunction<TArray<FSoftObjectPath>()> ListTestAssets)
{
	Private::TestVersePathsByMountName = MoveTemp(VersePathsByMountName);
	Private::TestListAssets = MoveTemp(ListTestAssets);
}

VerseContentBrowser::FVerseExtraItems::FVerseExtraItems(UE::Editor::DataStorage::ICoreProvider& InStorage)
	: Storage(InStorage)
{
	++Private::NumInstancesMade;
	TimeSliceName = FName(TEXT("VerseContentBrowser_MakeExtraAssetItems"), Private::NumInstancesMade);
}

VerseContentBrowser::FVerseExtraItems::~FVerseExtraItems()
{
	Reset();
}

FString VerseContentBrowser::FVerseExtraItems::FindDomainName(FStringView Domain) const
{
	using namespace UE::Editor::DataStorage;

	const FString DomainKey = NormalizeVersePathForLookup(TEXT("/") + FString(Domain));
	// A plugin which mounts later can have a spelling which comes first, and the path keys must still match the shown virtual module
	if (const RowHandle* DomainRow = VirtualModuleRowsByKey.Find(DomainKey))
	{
		if (const FVerseExtraItemColumn* DomainColumn = Storage.GetColumn<FVerseExtraItemColumn>(*DomainRow))
		{
			return DomainColumn->Name;
		}
	}
	FString Name(Domain);
	bool bIsFound = false;
	for (const TPair<FName, FString>& MountVersePath : MountVersePaths)
	{
		const FStringView MountDomain = Private::GetVersePathDomain(MountVersePath.Value);
		if (NormalizeVersePathForLookup(TEXT("/") + FString(MountDomain)).Equals(DomainKey, ESearchCase::CaseSensitive)
			&& (!bIsFound || MountDomain.Compare(Name, ESearchCase::CaseSensitive) < 0))
		{
			Name = FString(MountDomain);
			bIsFound = true;
		}
	}
	return Name;
}

void VerseContentBrowser::FVerseExtraItems::Build()
{
	// A content source can keep the items after the data storage shuts down, and still ask for them. A content source made while a test
	// runs keeps the items of the test after it, which make no row then, so the views show one set of rows
	const bool bIsSharedOrTest = Private::SharedExtraItems.Pin().Get() == this || !Private::TestVersePathsByMountName.IsEmpty();
	if (bIsBuilt || !IsStorageAlive() || !bIsSharedOrTest)
	{
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("[VerseContentBrowser] FVerseExtraItems::Build");
	bIsBuilt = true;
	bAreLocationRowsStale = true;
	bUsesTestMounts = !Private::TestVersePathsByMountName.IsEmpty();
	MountVersePaths = Private::FindMountVersePaths();
	PluginMountedHandle = IPluginManager::Get().OnNewPluginMounted().AddRaw(this, &FVerseExtraItems::OnPluginMounted);
	PluginEditedHandle = IPluginManager::Get().OnPluginEdited().AddRaw(this, &FVerseExtraItems::OnPluginEdited);
	PluginUnmountedHandle = IPluginManager::Get().OnPluginUnmounted().AddRaw(this, &FVerseExtraItems::OnPluginUnmounted);
	// With no plugin with a Verse path, no asset gets an item, so the observers wait for the first such plugin
	if (!MountVersePaths.IsEmpty())
	{
		StartObserving();
	}
	TArray<FName> PackagePaths;
	for (const TPair<FName, FString>& MountVersePath : MountVersePaths)
	{
		PackagePaths.Add(FName(TEXT("/") + MountVersePath.Key.ToString()));
	}
	ListAssets(MoveTemp(PackagePaths));
}

void VerseContentBrowser::FVerseExtraItems::FinishBuildForTesting()
{
	Build();
	for (UE::Tasks::TTask<TArray<FSoftObjectPath>>& ListTask : ListTasks)
	{
		ListTask.Wait();
	}
	MakeListedAssetItems(TNumericLimits<double>::Max());
}

TArray<UE::Editor::DataStorage::RowHandle> VerseContentBrowser::FVerseExtraItems::FindItems(UE::Editor::DataStorage::RowHandle Location)
{
	using namespace UE::Editor::DataStorage;

	Build();
	// Build makes no item after the data storage shuts down, and the rows of the locations are read from the data storage
	if (!bIsBuilt)
	{
		return {};
	}
	// The view asks for each location of its tree, so the rows of the locations are found once, not a Verse path for each question
	if (bAreLocationRowsStale)
	{
		bAreLocationRowsStale = false;
		// A Verse build can add a module at the path of a virtual module some updates before Refresh, so the virtual module goes now,
		// not a virtual module beside a module of one name until then
		TArray<RowHandle> ChangedRows;
		RemoveReplacedVirtualModules(ChangedRows);
		LocationKeysByRow.Reset();
		for (const TPair<FString, TSet<RowHandle>>& LocationItems : ItemsByLocationKey)
		{
			const RowHandle LocationRow = FindLocationRow(LocationItems.Key);
			if (LocationRow != InvalidRowHandle)
			{
				LocationKeysByRow.Add(LocationRow, LocationItems.Key);
			}
		}
		BroadcastChanges(MoveTemp(ChangedRows));
	}
	const FString* LocationKey = LocationKeysByRow.Find(Location);
	const TSet<RowHandle>* Items = LocationKey ? ItemsByLocationKey.Find(*LocationKey) : nullptr;
	return Items ? Items->Array() : TArray<RowHandle>();
}

TArray<UE::Editor::DataStorage::RowHandle> VerseContentBrowser::FVerseExtraItems::FindItemsByVersePath(FStringView VersePath)
{
	using namespace UE::Editor::DataStorage;

	Build();
	const TSet<RowHandle>* Items = bIsBuilt ? ItemsByLocationKey.Find(NormalizeVersePathForLookup(Private::GetParentPath(VersePath))) : nullptr;
	if (!Items)
	{
		return {};
	}
	// The items of one location differ only by their names, and Verse ignores the case of a domain only
	const FStringView Name = Private::GetVersePathLeafName(VersePath);
	const ESearchCase::Type NameCase = Private::GetParentPath(VersePath) == TEXTVIEW("/") ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
	TArray<RowHandle> NamedItems;
	for (const RowHandle Row : *Items)
	{
		const FVerseExtraItemColumn* ItemColumn = Storage.GetColumn<FVerseExtraItemColumn>(Row);
		if (ItemColumn && Name.Equals(ItemColumn->Name, NameCase))
		{
			NamedItems.Add(Row);
		}
	}
	return NamedItems;
}

bool VerseContentBrowser::FVerseExtraItems::IsMakingItems() const
{
	return HasVersePathRows() && (!ListTasks.IsEmpty() || !ListedAssetPaths.IsEmpty());
}

bool VerseContentBrowser::FVerseExtraItems::HasAssetForItem(FStringView PackagePath, FStringView VersePath) const
{
	return HasAssetForItem(PackagePath, VersePath, FindPendingAssetPaths());
}

bool VerseContentBrowser::FVerseExtraItems::HasAssetForItem(FStringView PackagePath, FStringView VersePath, const TSet<FSoftObjectPath>& PendingAssetPaths) const
{
	using namespace UE::Editor::DataStorage;

	// The package paths of the asset registry compare with no case, and a Verse path with its case, so a folder of another case, such as
	// maps for Maps, is the folder of another Verse path
	const FString VersePathKey = VersePath.IsEmpty() ? FString() : NormalizeVersePathForLookup(VersePath);
	auto IsAtVersePath = [&VersePathKey](const UE::Core::FVersePath& AssetVersePath)
	{
		if (!AssetVersePath.IsValid() || VersePathKey.IsEmpty())
		{
			return AssetVersePath.IsValid();
		}
		const FString AssetKey = NormalizeVersePathForLookup(AssetVersePath.ToString());
		return AssetKey.StartsWith(VersePathKey, ESearchCase::CaseSensitive) && AssetKey.Len() > VersePathKey.Len() && AssetKey[VersePathKey.Len()] == TEXT('/');
	};
	if (bUsesTestMounts)
	{
		// The assets of a test mount point have only their rows
		const TArray<FSoftObjectPath> AssetPaths = Private::TestListAssets ? Private::TestListAssets() : TArray<FSoftObjectPath>();
		return AssetPaths.ContainsByPredicate([this, PackagePath, &PendingAssetPaths, &IsAtVersePath](const FSoftObjectPath& AssetPath)
		{
			TStringBuilder<256> PackageName;
			AssetPath.GetLongPackageFName().ToString(PackageName);
			return FPathViews::IsParentPathOf(PackagePath, PackageName.ToView())
				&& IsAtVersePath(FindAssetVersePath(FindExtraAssetData(Storage.LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(AssetPath)), PendingAssetPaths)));
		});
	}
	const IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	if (!AssetRegistry)
	{
		return false;
	}
	// The asset registry can still find an asset of the folder. A favorite with no row shows nothing, and a folder which loses its key
	// loses its favorite, so the folder keeps its key
	if (AssetRegistry->IsLoadingAssets())
	{
		return true;
	}
	FARFilter Filter;
	Filter.PackagePaths.Add(FName(PackagePath));
	Filter.bRecursivePaths = true;
	bool bIsFound = false;
	AssetRegistry->EnumerateAssets(Filter, [this, &PendingAssetPaths, &IsAtVersePath, &bIsFound](const FAssetData& AssetData)
	{
		const FSoftObjectPath AssetPath = AssetData.GetSoftObjectPath();
		const RowHandle AssetRow = Storage.LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(AssetPath));
		// TEDS adds the asset rows over several frames after the asset registry scan, and some rows get their FAssetTag in a later update.
		// An asset with no such row yet gets its item once its row comes, unless a link waits for it
		const bool bIsRowAvailable = Storage.IsRowAvailable(AssetRow);
		bIsFound = bIsRowAvailable && Storage.HasColumns<FAssetTag>(AssetRow)
			? IsAtVersePath(FindAssetVersePath(FindExtraAssetData(AssetRow, PendingAssetPaths)))
			: IsShownAsset(AssetData) && !PendingAssetPaths.Contains(AssetPath) && IsAtVersePath(FindAssetVersePath(AssetData))
				&& !(bIsRowAvailable && HasVerseDefinitionLink(AssetRow));
		return !bIsFound;
	});
	return bIsFound;
}

bool VerseContentBrowser::FVerseExtraItems::HasAssetForItemAtVersePath(FStringView VersePath) const
{
	using namespace UE::Editor::DataStorage;

	// Several plugins can have one Verse path, and a plugin below VersePath makes the virtual modules above its own Verse path
	const FString VersePathKey = NormalizeVersePathForLookup(VersePath);
	const FString VersePathPrefix = VersePathKey + TEXT("/");
	// The links which wait for their assets are the same for each plugin
	TOptional<TSet<FSoftObjectPath>> PendingAssetPaths;
	for (const TPair<FName, FString>& MountVersePath : MountVersePaths)
	{
		const FString MountKey = NormalizeVersePathForLookup(MountVersePath.Value);
		const bool bIsAtOrBelowMount = VersePathKey.Equals(MountKey, ESearchCase::CaseSensitive)
			|| (VersePathKey.StartsWith(MountKey, ESearchCase::CaseSensitive) && VersePathKey[MountKey.Len()] == TEXT('/'));
		if (!bIsAtOrBelowMount && !MountKey.StartsWith(VersePathPrefix, ESearchCase::CaseSensitive))
		{
			continue;
		}
		TStringBuilder<256> PackagePath;
		PackagePath << TEXT('/') << MountVersePath.Key;
		if (bIsAtOrBelowMount)
		{
			PackagePath << VersePath.RightChop(MountKey.Len());
		}
		if (!PendingAssetPaths.IsSet())
		{
			PendingAssetPaths = FindPendingAssetPaths();
		}
		if (HasAssetForItem(PackagePath.ToView(), VersePath, PendingAssetPaths.GetValue()))
		{
			return true;
		}
	}
	return false;
}

void VerseContentBrowser::FVerseExtraItems::ListAssets(TArray<FName> PackagePaths)
{
	if (PackagePaths.IsEmpty())
	{
		return;
	}
	if (bUsesTestMounts)
	{
		ListedAssetPaths.Append(Private::TestListAssets ? Private::TestListAssets() : TArray<FSoftObjectPath>());
		return;
	}
	IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	if (!AssetRegistry)
	{
		return;
	}
	// The asset registry lists the assets on disk on any thread, and the assets in memory only on the game thread. Build runs at editor
	// start, before any new asset which is not saved yet, and the observer of the new asset rows sees such an asset later. A plugin
	// which gets its Verse path after the start lists a new asset only once it is saved
	ListTasks.Add(UE::Tasks::Launch(UE_SOURCE_LOCATION, [AssetRegistry, PackagePaths = MoveTemp(PackagePaths)]()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[VerseContentBrowser] FVerseExtraItems::ListAssets");
		FARFilter Filter;
		Filter.PackagePaths = PackagePaths;
		Filter.bRecursivePaths = true;
		Filter.bIncludeOnlyOnDiskAssets = true;
		TArray<FSoftObjectPath> AssetPaths;
		AssetRegistry->EnumerateAssets(Filter, [&AssetPaths](const FAssetData& AssetData)
		{
			AssetPaths.Add(AssetData.GetSoftObjectPath());
			return true;
		}, UE::AssetRegistry::EEnumerateAssetsFlags::OnlyOnDiskAssets);
		return AssetPaths;
	}));
}

void VerseContentBrowser::FVerseExtraItems::MakeListedAssetItems(double EndSeconds)
{
	using namespace UE::Editor::DataStorage;

	for (TArray<UE::Tasks::TTask<TArray<FSoftObjectPath>>>::TIterator It = ListTasks.CreateIterator(); It; ++It)
	{
		if (It->IsCompleted())
		{
			ListedAssetPaths.Append(MoveTemp(It->GetResult()));
			It.RemoveCurrent();
		}
	}
	if (!ListedAssetPaths.IsEmpty() && HasVersePathRows())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE_STR("[VerseContentBrowser] FVerseExtraItems::MakeListedAssetItems");
		const RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
		// The query counts in the time of the slice, as EndSeconds is a clock time
		const TSet<FSoftObjectPath> PendingAssetPaths = FindPendingAssetPaths();
		TArray<RowHandle> LinkRows;
		TArray<RowHandle> ChangedRows;
		do
		{
			const FSoftObjectPath AssetPath = ListedAssetPaths.Pop(EAllowShrinking::No);
			const RowHandle AssetRow = Storage.LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(AssetPath));
			// TEDS adds the asset rows over several frames after the asset registry scan, and the observer of the new asset rows sees the
			// rows which come after the list
			if (Storage.IsRowAvailable(AssetRow))
			{
				// The links made later come through the observer of the resolved links
				if (Storage.IsValidRelationType(VerseTypeAssetRelation))
				{
					LinkRows.Reset();
					Storage.GetRelationSubjects(VerseTypeAssetRelation, AssetRow, LinkRows);
					for (const RowHandle LinkRow : LinkRows)
					{
						AssetRowsByLinkRow.Add(LinkRow, AssetRow);
					}
				}
				UpdateAsset(AssetRow, PendingAssetPaths, /*bIsAssetChanged=*/ false, ChangedRows);
			}
		}
		while (!ListedAssetPaths.IsEmpty() && FPlatformTime::Seconds() < EndSeconds);
		BroadcastChanges(MoveTemp(ChangedRows));
	}
}

bool VerseContentBrowser::FVerseExtraItems::HasVersePathRows() const
{
	using namespace UE::Editor::DataStorage;

	const RowHandle RootRow = GetVersePathRootRow(Storage).GetValueOr(FTedsRowHandle{});
	return Storage.IsRowAvailable(RootRow) && !GetVersePathChildRows(Storage, RootRow).GetValueOr(TArray<RowHandle>()).IsEmpty();
}

void VerseContentBrowser::FVerseExtraItems::StartObserving()
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	// A Verse build changes the modules, which can replace a virtual module, and the links of the assets to their Verse definitions
	RegistryUpdatedHandle = UE::VersePathRegistry::FVersePathRegistry::Get().OnRegistryUpdated().AddLambda(
		[this](const UE::VersePathRegistry::FRegistryEvents& Events)
		{
			bAreLocationRowsStale = true;
			RequestRefresh();
			for (const TPair<UE::VersePathRegistry::FPathHandle, UE::Core::FStrongVersePath>& RemovedPath : Events.RemovedPaths)
			{
				const FString Key = NormalizeVersePathForLookup(FString(RemovedPath.Value.ToString()));
				bHasLostLocations |= ItemsByLocationKey.Contains(Key) && !VirtualModuleRowsByKey.Contains(Key);
			}
		});
	// TEDS adds the asset rows over several frames after the asset registry scan, so the observers see each new asset. At editor start
	// TEDS adds every asset of the project, and an asset added later also comes with the tags of a rename and of a change of the asset
	// data. Most assets have no Verse path, so the observers keep only the assets which can change an item
	auto OnAssetRowChanged = [this](IQueryContext&, RowHandle AssetRow, const FAssetDataColumn_Experimental& AssetDataColumn)
	{
		if (CanChangeItems(AssetRow, AssetDataColumn.AssetData))
		{
			ChangedAssetRows.Add(AssetRow);
			StartTicker();
		}
	};
	// TEDS adds the rows of the assets on disk after the list of ListAssets is made, so they get their items in the time slices too
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a new asset"),
			FObserver::OnAdd<FAssetTag>().SetExecutionMode(EExecutionMode::GameThread),
			[this](IQueryContext&, RowHandle AssetRow, const FAssetDataColumn_Experimental& AssetDataColumn)
			{
				if (CanChangeItems(AssetRow, AssetDataColumn.AssetData))
				{
					ListedAssetPaths.Add(AssetDataColumn.AssetData.GetSoftObjectPath());
				}
			})
		.Compile()));
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a removed asset"),
			FObserver::OnRemove<FAssetTag>().SetExecutionMode(EExecutionMode::GameThread),
			OnAssetRowChanged)
		.Compile()));
	// A rename changes the name and the path of an asset, with no FUpdatedAssetDataTag
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a rename of an asset"),
			FObserver::OnAdd<FUpdatedPathTag>().SetExecutionMode(EExecutionMode::GameThread),
			OnAssetRowChanged)
		.Compile()));
	// A save changes the asset data, which the tile, the drag and the double-click of its item read
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a change of the asset data"),
			FObserver::OnAdd<FUpdatedAssetDataTag>().SetExecutionMode(EExecutionMode::GameThread),
			OnAssetRowChanged)
		.Compile()));
	// A resolved link gives its asset a Verse definition, which lists the asset in place of its extra item. A request which goes with
	// no link, as when a field loses its asset path, leaves its asset with no link, so the asset of the request is tested again too
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a new link to an asset"),
			FObserver::OnRemove<FUnresolvedVerseAssetRelationColumn>().SetExecutionMode(EExecutionMode::GameThread),
			[this](IQueryContext& Context, RowHandle LinkRow, const FUnresolvedVerseAssetRelationColumn& Request)
			{
				ChangedLinkRows.Add(LinkRow);
				if (const RowHandle AssetRow = Context.LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(Request.AssetPath)); AssetRow != InvalidRowHandle)
				{
					ChangedAssetRows.Add(AssetRow);
				}
				bHaveVerseRowsChanged = true;
				StartTicker();
			})
		.Compile()));
	// The processors add the link requests of the new class rows one update after the class rows
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Delay the update of the extra items on a new link request"),
			FObserver::OnAdd<FUnresolvedVerseAssetRelationColumn>().SetExecutionMode(EExecutionMode::GameThread),
			[this](IQueryContext&, RowHandle)
			{
				bHaveVerseRowsChanged = true;
			})
		.Compile()));
	// A link row which goes, such as the value row of a field which became a class, can take the last link of its asset. A Verse
	// build makes the links again on the next updates of the data storage, so the asset is tested again once the Verse rows stop
	// changing. The type info rows of the Verse asset classes and the value rows of the fields have FVerseAssetTag, and the type info
	// rows of the Blueprint classes have only FClassTypeInfoTag
	auto OnLinkRowRemoved = [this](IQueryContext&, RowHandle LinkRow)
	{
		UE::Editor::DataStorage::RowHandle AssetRow = UE::Editor::DataStorage::InvalidRowHandle;
		if (AssetRowsByLinkRow.RemoveAndCopyValue(LinkRow, AssetRow))
		{
			AssetRowsToRetest.Add(AssetRow);
			RequestRefresh();
		}
	};
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a removed link of a Verse asset class or a field to an asset"),
			FObserver::OnRemove<FVerseAssetTag>().SetExecutionMode(EExecutionMode::GameThread),
			OnLinkRowRemoved)
		.Compile()));
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Update the extra items on a removed link of a class to an asset"),
			FObserver::OnRemove<FClassTypeInfoTag>().SetExecutionMode(EExecutionMode::GameThread),
			OnLinkRowRemoved)
		.Compile()));
	// The type info rows of a Verse build come after the update of the registry, so a waiting refresh waits for the last of them
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Delay the update of the extra items on a new type info row of a class"),
			FObserver::OnAdd<FTypeInfoVersePathColumn>().SetExecutionMode(EExecutionMode::GameThread),
			[this](IQueryContext&, RowHandle)
			{
				bHaveVerseRowsChanged = true;
			})
		.Where()
			.All<FClassTypeInfoTag>()
		.Compile()));
	// The processors give a new class row its relations to its parent classes one update after the class row
	Observers.Add(Storage.RegisterQuery(
		Select(
			TEXT("VerseContentBrowser: Delay the update of the extra items on the parent classes of a class row"),
			FObserver::OnRemove<FTypeInfoRequiresRelationUpdateTag>().SetExecutionMode(EExecutionMode::GameThread),
			[this](IQueryContext&, RowHandle)
			{
				bHaveVerseRowsChanged = true;
			})
		.Where()
			.All<FClassTypeInfoTag>()
		.Compile()));
	// A plugin which registers an asset definition after the items are made changes the type name of its assets
	if (UAssetDefinitionRegistry* AssetDefinitionRegistry = UAssetDefinitionRegistry::Get())
	{
		AssetDefinitionsChangedHandle = AssetDefinitionRegistry->OnAssetDefinitionRegistryVersionChange().AddRaw(this, &FVerseExtraItems::UpdateAssetTypeTexts);
	}
	PendingLinksQuery = Storage.RegisterQuery(Select().ReadOnly<FUnresolvedVerseAssetRelationColumn>().Compile());
	UpdateCompletedHandle = Storage.OnUpdateCompleted().AddRaw(this, &FVerseExtraItems::OnStorageUpdateCompleted);
	// The rows of the data storage change only on the game thread, so the listed assets get their items a few at a time
	Storage.RegisterCooperativeUpdate(TimeSliceName, ICoreProvider::ECooperativeTaskPriority::Medium, [this](FTimespan TimeAllowance)
	{
		MakeListedAssetItems(FPlatformTime::Seconds() + TimeAllowance.GetTotalSeconds());
	});
}

void VerseContentBrowser::FVerseExtraItems::OnPluginMounted(IPlugin& Plugin)
{
	// The plugin manager can tell of a new mount before IsMounted is true, so the mount state is not read here
	if (!bUsesTestMounts)
	{
		SetMountVersePath(Plugin.GetName(), Plugin.CanContainContent() ? Plugin.GetVersePath() : FString());
	}
}

void VerseContentBrowser::FVerseExtraItems::OnPluginEdited(IPlugin& Plugin)
{
	// The descriptor of a plugin which is not mounted can change too, and its assets have no Verse path
	if (!bUsesTestMounts && Plugin.IsMounted())
	{
		SetMountVersePath(Plugin.GetName(), Plugin.CanContainContent() ? Plugin.GetVersePath() : FString());
	}
}

void VerseContentBrowser::FVerseExtraItems::OnPluginUnmounted(IPlugin& Plugin)
{
	if (!bUsesTestMounts)
	{
		SetMountVersePath(Plugin.GetName(), FString());
	}
}

void VerseContentBrowser::FVerseExtraItems::SetMountForTesting(const FString& MountName, const FString& VersePath)
{
	SetMountVersePath(MountName, VersePath);
}

void VerseContentBrowser::FVerseExtraItems::SetMountVersePath(const FString& MountName, const FString& VersePath)
{
	using namespace UE::Editor::DataStorage;

	const FName MountFName(MountName);
	const FString OldVersePath = MountVersePaths.FindRef(MountFName);
	// A plugin which keeps its Verse path can change its scope, which tells if its domain is read-only
	TArray<RowHandle> DomainRows;
	for (const FString* MountVersePath : { &OldVersePath, &VersePath })
	{
		if (!MountVersePath->IsEmpty())
		{
			const FString DomainKey = NormalizeVersePathForLookup(TEXT("/") + FString(Private::GetVersePathDomain(*MountVersePath)));
			DomainRows.Add(VirtualModuleRowsByKey.FindRef(DomainKey, InvalidRowHandle));
		}
	}
	if (!OldVersePath.Equals(VersePath, ESearchCase::CaseSensitive))
	{
		if (VersePath.IsEmpty())
		{
			MountVersePaths.Remove(MountFName);
		}
		else
		{
			if (Observers.IsEmpty())
			{
				StartObserving();
			}
			MountVersePaths.Add(MountFName, VersePath);
			ListAssets({ FName(TEXT("/") + MountName) });
		}
		// The items of the mount point take the new Verse path on the next frame, as FindExtraAssetData reads the new mount points. A
		// mount point with no Verse path before has no item, and many plugins mount after Build, so their mount skips the walk
		if (!OldVersePath.IsEmpty())
		{
			TStringBuilder<256> PackageName;
			for (const TPair<RowHandle, RowHandle>& AssetItem : ItemRowsByAssetRow)
			{
				if (const FVerseExtraAssetColumn* AssetColumn = Storage.GetColumn<FVerseExtraAssetColumn>(AssetItem.Value))
				{
					PackageName.Reset();
					AssetColumn->AssetData.PackageName.AppendString(PackageName);
					if (FPathViews::GetMountPointNameFromPath(PackageName.ToView()).Equals(MountName, ESearchCase::IgnoreCase))
					{
						ChangedAssetRows.Add(AssetItem.Key);
						StartTicker();
					}
				}
			}
		}
	}
	BroadcastChanges(MoveTemp(DomainRows));
}

bool VerseContentBrowser::FVerseExtraItems::IsStorageAlive() const
{
	return UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName) == &Storage;
}

void VerseContentBrowser::FVerseExtraItems::StopObserving()
{
	using namespace UE::Editor::DataStorage;

	if (RegistryUpdatedHandle.IsValid())
	{
		UE::VersePathRegistry::FVersePathRegistry::Get().OnRegistryUpdated().Remove(RegistryUpdatedHandle);
		RegistryUpdatedHandle.Reset();
	}
	// The registry is gone after its shutdown, with its event
	if (UAssetDefinitionRegistry* AssetDefinitionRegistry = AssetDefinitionsChangedHandle.IsValid() ? UAssetDefinitionRegistry::Get() : nullptr)
	{
		AssetDefinitionRegistry->OnAssetDefinitionRegistryVersionChange().Remove(AssetDefinitionsChangedHandle);
	}
	AssetDefinitionsChangedHandle.Reset();
	if (PluginMountedHandle.IsValid())
	{
		IPluginManager::Get().OnNewPluginMounted().Remove(PluginMountedHandle);
		IPluginManager::Get().OnPluginEdited().Remove(PluginEditedHandle);
		IPluginManager::Get().OnPluginUnmounted().Remove(PluginUnmountedHandle);
		PluginMountedHandle.Reset();
		PluginEditedHandle.Reset();
		PluginUnmountedHandle.Reset();
	}
	if (IsStorageAlive())
	{
		for (const QueryHandle Observer : Observers)
		{
			Storage.UnregisterQuery(Observer);
		}
		if (PendingLinksQuery != InvalidQueryHandle)
		{
			Storage.UnregisterQuery(PendingLinksQuery);
		}
		Storage.OnUpdateCompleted().Remove(UpdateCompletedHandle);
		Storage.UnregisterCooperativeUpdate(TimeSliceName);
	}
	Observers.Reset();
	PendingLinksQuery = InvalidQueryHandle;
	UpdateCompletedHandle.Reset();
	if (ChangesTicker.IsValid())
	{
		FTSTicker::RemoveTicker(ChangesTicker);
		ChangesTicker.Reset();
	}
	// A list reads the asset registry through a pointer, so it ends before the editor can unload the asset registry
	for (UE::Tasks::TTask<TArray<FSoftObjectPath>>& ListTask : ListTasks)
	{
		ListTask.Wait();
	}
	ListTasks.Reset();
}

void VerseContentBrowser::FVerseExtraItems::UpdateAssetTypeTexts(UAssetDefinitionRegistry*)
{
	using namespace UE::Editor::DataStorage;

	// Many assets share a class, so the type name of each class is found once
	TMap<FTopLevelAssetPath, FText> TypeTextsByClassPath;
	TArray<RowHandle> ChangedRows;
	for (const TPair<RowHandle, RowHandle>& AssetItem : ItemRowsByAssetRow)
	{
		FVerseExtraAssetColumn* AssetColumn = Storage.GetColumn<FVerseExtraAssetColumn>(AssetItem.Value);
		if (!AssetColumn)
		{
			continue;
		}
		const FText* FoundTypeText = TypeTextsByClassPath.Find(AssetColumn->AssetData.AssetClassPath);
		const FText TypeText = FoundTypeText
			? *FoundTypeText
			: TypeTextsByClassPath.Add(AssetColumn->AssetData.AssetClassPath, Private::FindAssetTypeText(AssetColumn->AssetData));
		if (!TypeText.ToString().Equals(AssetColumn->TypeText.ToString(), ESearchCase::CaseSensitive))
		{
			AssetColumn->TypeText = TypeText;
			ChangedRows.Add(AssetItem.Value);
		}
	}
	BroadcastChanges(MoveTemp(ChangedRows));
}

void VerseContentBrowser::FVerseExtraItems::RequestRefresh()
{
	bIsRefreshRequested = true;
	bHaveVerseRowsChanged = true;
}

void VerseContentBrowser::FVerseExtraItems::OnStorageUpdateCompleted()
{
	using namespace UE::Editor::DataStorage;

	// A refresh before the first rows of the registry would give each module with assets a virtual module, so it waits for them
	if (!bIsRefreshRequested || !HasVersePathRows())
	{
		return;
	}
	// A Verse build removes the module of a folder with assets, such as a folder of levels after a delete of its last .verse file, some
	// updates before Refresh. The virtual module of the folder takes the place of the module at once, so a view in that folder stays there
	if (bHasLostLocations && bIsBuilt)
	{
		// The registry removes the row of a module with its event, so one update of the virtual modules covers each module of the event
		bHasLostLocations = false;
		TArray<RowHandle> ChangedRows;
		UpdateVirtualModules(ChangedRows);
		BroadcastChanges(MoveTemp(ChangedRows));
	}
	// A Verse build changes its rows over several updates of the data storage, and no event marks its last change. Each step changes
	// a row which an observer sees, so the build is done after an update with no such change. A refresh which runs too early only
	// shows an asset until its link comes, as the observer of the links sees each new link
	if (bHaveVerseRowsChanged)
	{
		bHaveVerseRowsChanged = false;
		return;
	}
	ApplyChanges();
	Refresh();
}

void VerseContentBrowser::FVerseExtraItems::StartTicker()
{
	if (ChangesTicker.IsValid())
	{
		return;
	}
	ChangesTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float)
	{
		const bool bHasVersePathRows = HasVersePathRows();
		if (bHasVersePathRows)
		{
			ChangesTicker.Reset();
			ApplyChanges();
		}
		return !bHasVersePathRows;
	}));
}

void VerseContentBrowser::FVerseExtraItems::ApplyChanges()
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE_STR("[VerseContentBrowser] FVerseExtraItems::ApplyChanges");
	if (!bIsBuilt)
	{
		ChangedAssetRows.Reset();
		ChangedLinkRows.Reset();
		return;
	}
	// The observers run inside the update of the data storage, so the relations are read here, after it
	const RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
	if (Storage.IsValidRelationType(VerseTypeAssetRelation))
	{
		for (const RowHandle LinkRow : ChangedLinkRows)
		{
			const RowHandle AssetRow = Storage.IsRowAvailable(LinkRow) ? Storage.GetRelationObject(VerseTypeAssetRelation, LinkRow) : InvalidRowHandle;
			// A link which moves to another asset, as on a new asset path of a field, leaves its old asset
			const RowHandle OldAssetRow = AssetRowsByLinkRow.FindRef(LinkRow, InvalidRowHandle);
			if (OldAssetRow != AssetRow && OldAssetRow != InvalidRowHandle)
			{
				ChangedAssetRows.Add(OldAssetRow);
			}
			if (AssetRow != InvalidRowHandle)
			{
				AssetRowsByLinkRow.Add(LinkRow, AssetRow);
				ChangedAssetRows.Add(AssetRow);
			}
		}
	}
	ChangedLinkRows.Reset();
	if (ChangedAssetRows.IsEmpty())
	{
		return;
	}
	const TSet<FSoftObjectPath> PendingAssetPaths = FindPendingAssetPaths();
	TArray<RowHandle> ChangedRows;
	for (const RowHandle AssetRow : ChangedAssetRows)
	{
		UpdateAsset(AssetRow, PendingAssetPaths, /*bIsAssetChanged=*/ true, ChangedRows);
	}
	ChangedAssetRows.Reset();
	BroadcastChanges(MoveTemp(ChangedRows));
}

void VerseContentBrowser::FVerseExtraItems::Refresh()
{
	bIsRefreshRequested = false;
	bHasLostLocations = false;
	if (!bIsBuilt)
	{
		return;
	}
	// The registry has the modules of the build, so each location row is found again
	bAreLocationRowsStale = true;
	// A sync of the value of a field can destroy its link to an asset and keep the row, which no observer sees
	const UE::Editor::DataStorage::RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
	if (Storage.IsValidRelationType(VerseTypeAssetRelation))
	{
		const UE::Editor::DataStorage::RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(Storage);
		for (TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>::TIterator It = AssetRowsByLinkRow.CreateIterator(); It; ++It)
		{
			if (!Storage.IsRowAvailable(It.Key()) || Storage.GetRelationObject(VerseTypeAssetRelation, It.Key()) != It.Value())
			{
				AssetRowsToRetest.Add(It.Value());
				It.RemoveCurrent();
			}
			// A stale value row which is a field value again, after a second recompile, keeps its link, and its asset still has the item
			// made while the row was stale
			else if (Private::IsStaleFieldValueRow(Storage, FieldValueOfRelation, It.Key()) || ItemRowsByAssetRow.Contains(It.Value()))
			{
				AssetRowsToRetest.Add(It.Value());
			}
		}
	}
	const TSet<FSoftObjectPath> PendingAssetPaths = FindPendingAssetPaths();
	TArray<UE::Editor::DataStorage::RowHandle> ChangedRows;
	for (const UE::Editor::DataStorage::RowHandle AssetRow : AssetRowsToRetest)
	{
		UpdateAsset(AssetRow, PendingAssetPaths, /*bIsAssetChanged=*/ false, ChangedRows);
	}
	AssetRowsToRetest.Reset();
	UpdateVirtualModules(ChangedRows);
	BroadcastChanges(MoveTemp(ChangedRows));
}

void VerseContentBrowser::FVerseExtraItems::BroadcastChanges(TArray<UE::Editor::DataStorage::RowHandle> ChangedRows)
{
	// A location which lists several changed items is named once
	TSet<UE::Editor::DataStorage::RowHandle> UniqueRows(ChangedRows);
	UniqueRows.Remove(UE::Editor::DataStorage::InvalidRowHandle);
	if (!UniqueRows.IsEmpty())
	{
		bAreLocationRowsStale = true;
		ItemsChangedEvent.Broadcast(UniqueRows.Array());
	}
}

UE::Core::FVersePath VerseContentBrowser::FVerseExtraItems::FindAssetVersePath(const FAssetData& AssetData) const
{
	TStringBuilder<256> PackageName;
	AssetData.PackageName.ToString(PackageName);
	const FString* MountVersePath = Private::FindMountVersePath(MountVersePaths, PackageName.ToView());
	if (!MountVersePath)
	{
		return UE::Core::FVersePath();
	}
	if (!bUsesTestMounts)
	{
		return AssetData.GetVersePath();
	}
	// A test mount point is no plugin, which FPackageName::GetVersePath needs. The same path: the Verse path of the mount point, the
	// folders of the package, and the name of the asset
	const FStringView MountName = FPathViews::GetMountPointNameFromPath(PackageName.ToView());
	const FStringView FolderPath = Private::GetParentPath(PackageName.ToView().RightChop(MountName.Len() + 1));
	TStringBuilder<256> VersePath;
	VersePath << *MountVersePath;
	if (FolderPath != TEXTVIEW("/"))
	{
		VersePath << FolderPath;
	}
	VersePath << TEXT('/');
	AssetData.AssetName.AppendString(VersePath);
	UE::Core::FVersePath Result;
	UE::Core::FVersePath::TryMake(Result, FString(VersePath.ToView()));
	return Result;
}

FAssetData VerseContentBrowser::FVerseExtraItems::FindExtraAssetData(UE::Editor::DataStorage::RowHandle AssetRow, const TSet<FSoftObjectPath>& PendingAssetPaths) const
{
	using namespace UE::Editor::DataStorage;

	const FAssetDataColumn_Experimental* AssetDataColumn = Storage.IsRowAvailable(AssetRow) && Storage.HasColumns<FAssetTag>(AssetRow)
		? Storage.GetColumn<FAssetDataColumn_Experimental>(AssetRow)
		: nullptr;
	if (!AssetDataColumn)
	{
		return FAssetData();
	}
	// Most assets of a project have no Verse path, so this cheap test goes first
	TStringBuilder<256> PackageName;
	AssetDataColumn->AssetData.PackageName.ToString(PackageName);
	if (!Private::FindMountVersePath(MountVersePaths, PackageName.ToView()))
	{
		return FAssetData();
	}
	if (!IsShownAsset(AssetDataColumn->AssetData))
	{
		return FAssetData();
	}
	// The Verse definition of a linked asset lists it already. A link which waits for its asset row links it on the next update of
	// the data storage, so the asset gets no item for that frame
	if (PendingAssetPaths.Contains(AssetDataColumn->AssetData.GetSoftObjectPath()))
	{
		return FAssetData();
	}
	// A Verse definition with no link to this asset can have its Verse path. The asset still gets its item, as each asset with a Verse
	// path shows, and a collection or a palette which names that path lists both rows
	return HasVerseDefinitionLink(AssetRow) ? FAssetData() : AssetDataColumn->AssetData;
}

bool VerseContentBrowser::FVerseExtraItems::MayHaveVerseDefinition(const FAssetData& AssetData) const
{
	using namespace UE::Editor::DataStorage;

	// A link which waits for its asset row, as after a Verse build, is a link too. Before Build, no query lists such links. A Verse build
	// makes its links over several updates of the data storage, after it removes the old ones, so an asset can have no link for some updates
	const FSoftObjectPath AssetPath = AssetData.GetSoftObjectPath();
	const RowHandle AssetRow = Storage.LookupMappedRow(UE::Editor::AssetData::MappingDomain, FMapKeyView(AssetPath));
	return !Storage.IsRowAvailable(AssetRow) || PendingLinksQuery == InvalidQueryHandle || bIsRefreshRequested || HasVerseDefinitionLink(AssetRow) || IsLinkPending(AssetPath);
}

bool VerseContentBrowser::FVerseExtraItems::IsLinkPending(const FSoftObjectPath& AssetPath) const
{
	using namespace UE::Editor::DataStorage;

	// Each call reads the link requests again, with no cache: a request can change its asset in place, which no observer sees, and the
	// requests wait only for the asset rows of a Verse build, so the list is short
	bool bIsPending = false;
	Storage.RunQuery(PendingLinksQuery, Queries::CreateDirectQueryCallbackBinding(
		[&AssetPath, &bIsPending](const IDirectQueryContext& Context, const FUnresolvedVerseAssetRelationColumn* PendingLinks)
		{
			bIsPending = bIsPending || Algo::AnyOf(MakeArrayView(PendingLinks, Context.GetRowCount()), [&AssetPath](const FUnresolvedVerseAssetRelationColumn& PendingLink)
			{
				return PendingLink.AssetPath == AssetPath;
			});
		}));
	return bIsPending;
}

bool VerseContentBrowser::FVerseExtraItems::HasVerseDefinitionLink(UE::Editor::DataStorage::RowHandle AssetRow) const
{
	using namespace UE::Editor::DataStorage;

	const RelationTypeHandle VerseTypeAssetRelation = Storage.FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName);
	if (!Storage.IsValidRelationType(VerseTypeAssetRelation))
	{
		return false;
	}
	TArray<RowHandle> LinkRows;
	Storage.GetRelationSubjects(VerseTypeAssetRelation, AssetRow, LinkRows);
	const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(Storage);
	return LinkRows.ContainsByPredicate([this, FieldValueOfRelation](RowHandle LinkRow) { return !Private::IsStaleFieldValueRow(Storage, FieldValueOfRelation, LinkRow); });
}

bool VerseContentBrowser::FVerseExtraItems::CanChangeItems(UE::Editor::DataStorage::RowHandle AssetRow, const FAssetData& AssetData) const
{
	if (ItemRowsByAssetRow.Contains(AssetRow))
	{
		return true;
	}
	TStringBuilder<256> PackageName;
	AssetData.PackageName.ToString(PackageName);
	return Private::FindMountVersePath(MountVersePaths, PackageName.ToView()) != nullptr;
}

void VerseContentBrowser::FVerseExtraItems::UpdateAsset(UE::Editor::DataStorage::RowHandle AssetRow, const TSet<FSoftObjectPath>& PendingAssetPaths,
	bool bIsAssetChanged, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	const FAssetData AssetData = FindExtraAssetData(AssetRow, PendingAssetPaths);
	const UE::Core::FVersePath VersePath = AssetData.IsValid() ? FindAssetVersePath(AssetData) : UE::Core::FVersePath();
	const RowHandle OldItem = ItemRowsByAssetRow.FindRef(AssetRow, InvalidRowHandle);
	const FVerseExtraItemColumn* OldItemColumn = Storage.GetColumn<FVerseExtraItemColumn>(OldItem);
	// A rename which changes only the case gives a new item, so the item shows the new name
	if (OldItemColumn && VersePath.IsValid() && OldItemColumn->VersePath.Equals(VersePath.ToString(), ESearchCase::CaseSensitive))
	{
		// A save keeps the item, so its selection stays. Its tile and its type read the new asset data
		if (FVerseExtraAssetColumn* AssetColumn = Storage.GetColumn<FVerseExtraAssetColumn>(OldItem); AssetColumn && bIsAssetChanged)
		{
			AssetColumn->AssetData = AssetData;
			AssetColumn->TypeText = Private::FindAssetTypeText(AssetData);
			OutChangedRows.Add(OldItem);
		}
		return;
	}
	if (!OldItemColumn && !VersePath.IsValid())
	{
		ItemRowsByAssetRow.Remove(AssetRow);
		return;
	}
	// The new item goes in first, so a rename which keeps the parent path keeps its virtual module
	if (VersePath.IsValid())
	{
		ItemRowsByAssetRow.Add(AssetRow, AddAssetItem(AssetRow, AssetData, VersePath.ToString(), OutChangedRows));
	}
	else
	{
		ItemRowsByAssetRow.Remove(AssetRow);
	}
	if (OldItemColumn)
	{
		RemoveItem(OldItem, OutChangedRows);
	}
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FVerseExtraItems::AddAssetItem(UE::Editor::DataStorage::RowHandle AssetRow, const FAssetData& AssetData,
	const FString& VersePath, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	const RowHandle Item = Storage.AddRow(Storage.FindTable(UVerseExtraItemsFactory::AssetTableName));
	if (FVerseExtraItemColumn* ItemColumn = Storage.GetColumn<FVerseExtraItemColumn>(Item))
	{
		ItemColumn->Name = FString(Private::GetVersePathLeafName(VersePath));
		ItemColumn->VersePath = VersePath;
	}
	if (FVerseExtraAssetColumn* AssetColumn = Storage.GetColumn<FVerseExtraAssetColumn>(Item))
	{
		AssetColumn->AssetData = AssetData;
		AssetColumn->AssetRow = AssetRow;
		AssetColumn->TypeText = Private::FindAssetTypeText(AssetData);
	}
	AddItemToParent(Item, Private::GetParentPath(VersePath), OutChangedRows);
	return Item;
}

void VerseContentBrowser::FVerseExtraItems::AddItemToParent(UE::Editor::DataStorage::RowHandle Item, FStringView ParentPath,
	TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	const FString ParentKey = NormalizeVersePathForLookup(ParentPath);
	ItemsByLocationKey.FindOrAdd(ParentKey).Add(Item);
	// The root lists the domains, so it is never a virtual module
	if (ParentPath != TEXTVIEW("/") && !VirtualModuleRowsByKey.Contains(ParentKey) && FindVerseLocationRow(ParentKey) == InvalidRowHandle)
	{
		AddVirtualModule(ParentPath, OutChangedRows);
	}
	OutChangedRows.Add(Item);
	OutChangedRows.Add(FindLocationRow(ParentKey));
}

void VerseContentBrowser::FVerseExtraItems::AddVirtualModule(FStringView ModulePath, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	// A domain takes the same name at each editor start, not the spelling of the first asset which the build reaches
	const bool bIsDomain = Private::GetParentPath(ModulePath) == TEXTVIEW("/");
	const FString Name = bIsDomain ? FindDomainName(Private::GetVersePathLeafName(ModulePath)) : FString(Private::GetVersePathLeafName(ModulePath));
	const RowHandle VirtualModule = Storage.AddRow(Storage.FindTable(UVerseExtraItemsFactory::VirtualModuleTableName));
	if (FVerseExtraItemColumn* ModuleColumn = Storage.GetColumn<FVerseExtraItemColumn>(VirtualModule))
	{
		ModuleColumn->Name = Name;
		ModuleColumn->VersePath = bIsDomain ? TEXT("/") + Name : FString(ModulePath);
	}
	VirtualModuleRowsByKey.Add(NormalizeVersePathForLookup(ModulePath), VirtualModule);
	AddItemToParent(VirtualModule, Private::GetParentPath(ModulePath), OutChangedRows);
}

void VerseContentBrowser::FVerseExtraItems::RemoveItem(UE::Editor::DataStorage::RowHandle Item, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	const FVerseExtraItemColumn* ItemColumn = Storage.GetColumn<FVerseExtraItemColumn>(Item);
	const FString ParentKey = ItemColumn ? NormalizeVersePathForLookup(Private::GetParentPath(ItemColumn->VersePath)) : FString();
	OutChangedRows.Add(Item);
	OutChangedRows.Add(FindLocationRow(ParentKey));
	Storage.RemoveRow(Item);
	TSet<RowHandle>* Items = ItemsByLocationKey.Find(ParentKey);
	if (!Items)
	{
		return;
	}
	Items->Remove(Item);
	if (!Items->IsEmpty())
	{
		return;
	}
	ItemsByLocationKey.Remove(ParentKey);
	RowHandle VirtualModule = InvalidRowHandle;
	if (VirtualModuleRowsByKey.RemoveAndCopyValue(ParentKey, VirtualModule))
	{
		RemoveItem(VirtualModule, OutChangedRows);
	}
}

void VerseContentBrowser::FVerseExtraItems::UpdateVirtualModules(TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	TArray<FString> ParentKeys;
	ItemsByLocationKey.GetKeys(ParentKeys);
	for (const FString& ParentKey : ParentKeys)
	{
		const TSet<RowHandle>* Items = ItemsByLocationKey.Find(ParentKey);
		const FVerseExtraItemColumn* FirstItemColumn = Items && !Items->IsEmpty() ? Storage.GetColumn<FVerseExtraItemColumn>(*Items->CreateConstIterator()) : nullptr;
		// The root lists the domains, so it is never a virtual module
		if (!FirstItemColumn || ParentKey == TEXT("/"))
		{
			continue;
		}
		if (!VirtualModuleRowsByKey.Contains(ParentKey) && FindVerseLocationRow(ParentKey) == InvalidRowHandle)
		{
			// A copy, as AddVirtualModule adds rows to the table of FirstItemColumn
			const FString ModulePath(Private::GetParentPath(FirstItemColumn->VersePath));
			AddVirtualModule(ModulePath, OutChangedRows);
		}
	}
	RemoveReplacedVirtualModules(OutChangedRows);
}

void VerseContentBrowser::FVerseExtraItems::RemoveReplacedVirtualModules(TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows)
{
	using namespace UE::Editor::DataStorage;

	// The keys first, as RemoveItem can remove the empty virtual modules above
	TArray<FString> ReplacedKeys;
	for (const TPair<FString, RowHandle>& VirtualModule : VirtualModuleRowsByKey)
	{
		if (FindVerseLocationRow(VirtualModule.Key) != InvalidRowHandle)
		{
			ReplacedKeys.Add(VirtualModule.Key);
		}
	}
	for (const FString& ParentKey : ReplacedKeys)
	{
		RowHandle VirtualModule = InvalidRowHandle;
		if (VirtualModuleRowsByKey.RemoveAndCopyValue(ParentKey, VirtualModule))
		{
			RemoveItem(VirtualModule, OutChangedRows);
			OutChangedRows.Add(FindLocationRow(ParentKey));
		}
	}
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FVerseExtraItems::FindVerseLocationRow(const FString& ParentKey) const
{
	using namespace UE::Editor::DataStorage;

	if (ParentKey == TEXT("/"))
	{
		return GetVersePathRootRow(Storage).GetValueOr(FTedsRowHandle{});
	}
	// ResolveVersePathRow only reads the rows, but takes a mutable storage
	const RowHandle Row = ResolveVersePathRow(const_cast<ICoreProvider&>(Storage), ParentKey).GetValueOr(FTedsRowHandle{});
	if (!Storage.IsRowAvailable(Row))
	{
		return InvalidRowHandle;
	}
	const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
	return Kind == UE::Editor::DataStorage::EVersePathKind::Domain || Kind == UE::Editor::DataStorage::EVersePathKind::Module ? Row : InvalidRowHandle;
}

UE::Editor::DataStorage::RowHandle VerseContentBrowser::FVerseExtraItems::FindLocationRow(const FString& ParentKey) const
{
	const UE::Editor::DataStorage::RowHandle VirtualModule = VirtualModuleRowsByKey.FindRef(ParentKey, UE::Editor::DataStorage::InvalidRowHandle);
	return VirtualModule != UE::Editor::DataStorage::InvalidRowHandle ? VirtualModule : FindVerseLocationRow(ParentKey);
}

TSet<FSoftObjectPath> VerseContentBrowser::FVerseExtraItems::FindPendingAssetPaths() const
{
	using namespace UE::Editor::DataStorage;

	TSet<FSoftObjectPath> AssetPaths;
	Storage.RunQuery(PendingLinksQuery, Queries::CreateDirectQueryCallbackBinding(
		[&AssetPaths](const IDirectQueryContext& Context, const FUnresolvedVerseAssetRelationColumn* PendingLinks)
		{
			for (const FUnresolvedVerseAssetRelationColumn& PendingLink : MakeArrayView(PendingLinks, Context.GetRowCount()))
			{
				AssetPaths.Add(PendingLink.AssetPath);
			}
		}));
	return AssetPaths;
}

void VerseContentBrowser::FVerseExtraItems::Reset()
{
	using namespace UE::Editor::DataStorage;

	StopObserving();
	const bool bWasBuilt = bIsBuilt;
	if (IsStorageAlive())
	{
		TArray<RowHandle> Rows;
		ItemRowsByAssetRow.GenerateValueArray(Rows);
		for (const TPair<FString, RowHandle>& VirtualModule : VirtualModuleRowsByKey)
		{
			Rows.Add(VirtualModule.Value);
		}
		Storage.BatchRemoveRows(Rows);
	}
	ItemsByLocationKey.Reset();
	VirtualModuleRowsByKey.Reset();
	ItemRowsByAssetRow.Reset();
	LocationKeysByRow.Reset();
	AssetRowsByLinkRow.Reset();
	AssetRowsToRetest.Reset();
	MountVersePaths.Reset();
	ListedAssetPaths.Reset();
	ChangedAssetRows.Reset();
	ChangedLinkRows.Reset();
	bIsRefreshRequested = false;
	bHaveVerseRowsChanged = false;
	bHasLostLocations = false;
	bUsesTestMounts = false;
	bIsBuilt = false;
	bAreLocationRowsStale = true;
	// The views list the removed rows until they ask again
	if (bWasBuilt)
	{
		ItemsChangedEvent.Broadcast({});
	}
}
