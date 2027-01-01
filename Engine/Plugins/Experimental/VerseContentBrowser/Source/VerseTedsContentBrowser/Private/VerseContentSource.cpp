// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseContentSource.h"

#include "VerseAssetUtils.h"
#include "VerseContextMenu.h"
#include "VerseExtraItems.h"
#include "VerseFilterMenu.h"
#include "VerseItemActions.h"
#include "VerseNewFileMenu.h"
#include "VersePathKinds.h"
#include "VerseReadOnlyDomains.h"
#include "VerseSyntax.h"
#include "VerseTileWidget.h"

#include "Algo/AnyOf.h"
#include "Algo/Find.h"
#include "Async/ParallelFor.h"
#include "CollectionManagerTypes.h"
#include "ContentBrowserItemWidgets.h"
#include "Containers/VersePath.h"
#include "ICollectionContainer.h"
#include "DataStorage/MapKey.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeRWLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Entity.h"
#include "UObject/UObjectIterator.h"
#include "VerseVM/VVMVerseClass.h"
#include "AssetDefinition.h"
#include "AssetDefinitionRegistry.h"

#include "DataStorage/Features.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Columns/TedsTypeInfoColumns.h"
#include "Elements/Columns/TypedElementTypeInfoColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateIconFinder.h"
#include "Styling/StyleColors.h"
#include "TedsVersePathAccess.h"
#include "TedsAssetDataColumns.h"
#include "TedsVersePathRegistry.h"
#include "Templates/Tuple.h"
#include "Templates/ValueOrError.h"
#include "Textures/SlateIcon.h"
#include "ToolMenu.h"
#include "ToolMenus.h"
#include "ToolMenuSection.h"
#include "Verse/VersePathRegistry.h"
#include "VerseFields/VerseFieldsAPI.h"

#define LOCTEXT_NAMESPACE "VerseContentSource"

const FName FVerseContentSource::ContentSourceName(TEXT("VerseContentSource"));
TSet<UE::Editor::DataStorage::RowHandle> FVerseContentSource::ReadOnlyDomainRows;
int32 FVerseContentSource::NumEnabledSources = 0;

FName FVerseContentSource::GetName()
{
	return ContentSourceName;
}

FText FVerseContentSource::GetDisplayName()
{
	return LOCTEXT("VerseContentSourceDisplayName", "Verse");
}

FSlateIcon FVerseContentSource::GetIcon()
{
	return FSlateIcon(FAppStyle::GetAppStyleSetName(), "ContentBrowser.TabIcon");
}

FVerseContentSource::FVerseContentSource()
	: Storage(UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName))
{
	if (Storage)
	{
		ExtraItems = VerseContentBrowser::FVerseExtraItems::GetShared(*Storage);
	}
}

FVerseContentSource::~FVerseContentSource()
{
	StopObservingItems();
}

void FVerseContentSource::OnContentSourceEnabled()
{
	// The Verse rows and the assets can change while no view shows the content source
	ResetTypeCaches();
	StartObservingItems();
	if (!bIsCountedAsEnabled)
	{
		bIsCountedAsEnabled = true;
		++NumEnabledSources;
	}
	bAreReadOnlyDomainsStale = true;
	StartItemsChangedTicker();
}

void FVerseContentSource::OnContentSourceDisabled()
{
	StopObservingItems();
}

void FVerseContentSource::StartObservingItems()
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	if (VersePathRegistryUpdatedHandle.IsValid())
	{
		return;
	}
	// A Verse compile changes the Verse rows: their kind, their type and their asset
	VersePathRegistryUpdatedHandle = UE::VersePathRegistry::FVersePathRegistry::Get().OnRegistryUpdated().AddLambda(
		[this](const UE::VersePathRegistry::FRegistryEvents&)
		{
			bAreReadOnlyDomainsStale = true;
			RequestItemsChangedBroadcastForAllItems();
		});
	if (ExtraItems)
	{
		// The extra items share no row with the type filters, so their changes keep the type caches
		ExtraItemsChangedHandle = ExtraItems->OnItemsChanged().AddLambda([this](TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedRows)
		{
			// A virtual module of the root is the domain of its plugins, which tell if it is read-only. A new one is named with the root, and
			// one is named when a plugin below it mounts, changes its Verse path or unmounts
			const auto IsVirtualDomain = [this](UE::Editor::DataStorage::RowHandle Row)
			{
				const FVerseExtraItemColumn* ItemColumn = Storage->GetColumn<FVerseExtraItemColumn>(Row);
				return ItemColumn && Storage->HasColumns<FVerseVirtualModuleTag>(Row) && !ItemColumn->VersePath.RightChop(1).Contains(TEXT("/"));
			};
			if (ChangedRows.IsEmpty()
				|| (Storage && (ChangedRows.Contains(UE::Editor::DataStorage::GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{})) || Algo::AnyOf(ChangedRows, IsVirtualDomain))))
			{
				bAreReadOnlyDomainsStale = true;
			}
			if (ChangedRows.IsEmpty())
			{
				bAreAllItemsChanged = true;
				ChangedItems.Reset();
			}
			else if (!bAreAllItemsChanged)
			{
				ChangedItems.Append(ChangedRows);
			}
			StartItemsChangedTicker();
		});
	}
	// TEDS adds the asset rows over several frames after the asset registry scan, so the observers below see each new asset
	if (Storage)
	{
		auto OnLinkedAssetRowChanged = [this](IQueryContext&, RowHandle Row)
		{
			RequestItemsChangedBroadcastForAsset(Row);
		};
		// A save changes the tags of an asset
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a change of the asset data"),
				FObserver::OnAdd<FUpdatedAssetDataTag>().SetExecutionMode(EExecutionMode::GameThread),
				OnLinkedAssetRowChanged)
			.Compile()));
		// A rename changes the name and the path of an asset, with no FUpdatedAssetDataTag
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a rename of an asset"),
				FObserver::OnAdd<FUpdatedPathTag>().SetExecutionMode(EExecutionMode::GameThread),
				OnLinkedAssetRowChanged)
			.Where()
				.All<FAssetDataColumn_Experimental>()
			.Compile()));
		// A new asset can be the value of a Verse field. A Verse row which links to it later updates the views with the observer
		// of a new link below
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a new asset"),
				FObserver::OnAdd<FAssetTag>().SetExecutionMode(EExecutionMode::GameThread),
				OnLinkedAssetRowChanged)
			.Compile()));
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a removed asset"),
				FObserver::OnRemove<FAssetTag>().SetExecutionMode(EExecutionMode::GameThread),
				// The links of the Verse rows to the asset row are gone on the next tick, so any Verse row can have changed
				[this](IQueryContext&, RowHandle)
				{
					RequestItemsChangedBroadcastForAllItems();
				})
			.Compile()));
		// The link of a Verse row to its asset can come after the asset row, once the Verse type of the asset is known
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a new link to an asset"),
				FObserver::OnRemove<FUnresolvedVerseAssetRelationColumn>().SetExecutionMode(EExecutionMode::GameThread),
				[this](IQueryContext&, RowHandle LinkRow)
				{
					ChangedAssetLinkRows.Add(LinkRow);
					StartItemsChangedTicker();
				})
			.Compile()));
		// A Verse build or a hot reload makes the type info rows again after the Verse rows, and the specifiers of a class, such as
		// concrete, come from its type info row. The type of a field also comes from the type info row of the class of its value, or
		// of a class above it, so any Verse row can have changed. The ticker sends one change for all the type info rows of a build
		AssetObservers.Add(Storage->RegisterQuery(
			Select(
				TEXT("VerseContentBrowser: Update the views on a new type info row of a class"),
				FObserver::OnAdd<FTypeInfoVersePathColumn>().SetExecutionMode(EExecutionMode::GameThread),
				[this](IQueryContext&, RowHandle, const FTypeInfoVersePathColumn& VersePathColumn)
				{
					// A class with no Verse path, such as a native or Blueprint class, has no Verse row
					if (!VersePathColumn.VersePath.IsEmpty())
					{
						RequestItemsChangedBroadcastForAllItems();
					}
				})
			.Where()
				.All<FClassTypeInfoTag>()
			.Compile()));
	}
}

void FVerseContentSource::StopObservingItems()
{
	using namespace UE::Editor::DataStorage;

	UE::VersePathRegistry::FVersePathRegistry::Get().OnRegistryUpdated().Remove(VersePathRegistryUpdatedHandle);
	VersePathRegistryUpdatedHandle.Reset();
	// The data storage can shut down before the content source
	const bool bIsStorageAlive = Storage && GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName) == Storage;
	if (bIsStorageAlive)
	{
		for (const QueryHandle Observer : AssetObservers)
		{
			Storage->UnregisterQuery(Observer);
		}
	}
	AssetObservers.Reset();
	// The tags stay while another Content Browser shows the content source
	if (ExtraItems)
	{
		ExtraItems->OnItemsChanged().Remove(ExtraItemsChangedHandle);
	}
	ExtraItemsChangedHandle.Reset();
	if (bIsCountedAsEnabled)
	{
		bIsCountedAsEnabled = false;
		if (--NumEnabledSources == 0)
		{
			if (bIsStorageAlive)
			{
				VerseContentBrowser::ClearReadOnlyDomains(*Storage, ReadOnlyDomainRows);
			}
			ReadOnlyDomainRows.Reset();
		}
	}
	if (ItemsChangedTicker.IsValid())
	{
		FTSTicker::RemoveTicker(ItemsChangedTicker);
		ItemsChangedTicker.Reset();
	}
	ChangedAssetRows.Reset();
	ChangedAssetLinkRows.Reset();
	ChangedItems.Reset();
	bAreAllItemsChanged = false;
}

void FVerseContentSource::ResetTypeCaches()
{
	{
		FWriteScopeLock WriteLock(*TypeCachesLock);
		TypeRows->Reset();
		TypeInfoTypeRows->Reset();
	}
	bAreLastAssetTypesCurrent = false;
}

void FVerseContentSource::UpdateLastAssetTypes() const
{
	if (!bAreLastAssetTypesCurrent)
	{
		LastAssetTypes = FindVerseAssetTypes();
		bAreLastAssetTypesCurrent = true;
	}
}

void FVerseContentSource::RequestItemsChangedBroadcastForAllItems()
{
	ResetTypeCaches();
	bAreAllItemsChanged = true;
	ChangedItems.Reset();
	StartItemsChangedTicker();
}

void FVerseContentSource::AddChangedItem(UE::Editor::DataStorage::RowHandle VerseRow)
{
	ResetTypeCaches();
	if (!bAreAllItemsChanged)
	{
		ChangedItems.Add(VerseRow);
	}
}

void FVerseContentSource::AddChangedAssetLink(UE::Editor::DataStorage::RowHandle LinkRow)
{
	using namespace UE::Editor::DataStorage;

	if (!Storage || !Storage->IsRowAvailable(LinkRow))
	{
		return;
	}
	// The value row of a field shows its asset in the Verse row of the field
	const RelationTypeHandle FieldValueOfRelation = UE::EntityEditor::VerseFields::FindFieldValueOfRelationType(*Storage);
	const RowHandle FieldRow = Storage->IsValidRelationType(FieldValueOfRelation)
		? Storage->GetRelationObject(FieldValueOfRelation, LinkRow)
		: InvalidRowHandle;
	if (Storage->IsRowAvailable(FieldRow))
	{
		AddChangedItem(FieldRow);
		return;
	}
	// The type info row of a class shows its asset in the Verse row of the class
	const FTypedElementClassTypeInfoColumn* TypeInfo = Storage->GetColumn<FTypedElementClassTypeInfoColumn>(LinkRow);
	const UClass* Class = TypeInfo ? TypeInfo->TypeInfo.Get() : nullptr;
	const RowHandle ClassRow = Class ? UE::Editor::DataStorage::ResolveClassVersePathRow(*Storage, *Class).GetValueOr(FTedsRowHandle{}) : InvalidRowHandle;
	// A class with no Verse row yet has no row in a view to update
	if (!Storage->IsRowAvailable(ClassRow))
	{
		return;
	}
	if (VerseContentBrowser::IsShownVersePathRow(*Storage, ClassRow))
	{
		AddChangedItem(ClassRow);
	}
	else
	{
		// A hidden base class, such as SM_Chair_reflected, gives its asset to the shown classes below it
		ResetTypeCaches();
		bAreAllItemsChanged = true;
		ChangedItems.Reset();
	}
}

void FVerseContentSource::RequestItemsChangedBroadcastForAsset(UE::Editor::DataStorage::RowHandle AssetRow)
{
	ChangedAssetRows.Add(AssetRow);
	StartItemsChangedTicker();
}

void FVerseContentSource::StartItemsChangedTicker()
{
	using namespace UE::Editor::DataStorage;

	if (ItemsChangedTicker.IsValid())
	{
		return;
	}
	ItemsChangedTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float)
	{
		ItemsChangedTicker.Reset();
		if (bAreReadOnlyDomainsStale && Storage)
		{
			bAreReadOnlyDomainsStale = false;
			// The virtual modules of the root are the domains of the plugins with assets and no Verse code
			const RowHandle RootRow = GetVersePathRootRow(*Storage).GetValueOr(FTedsRowHandle{});
			const TArray<RowHandle> ExtraDomainRows = ExtraItems && Storage->IsRowAvailable(RootRow) ? ExtraItems->FindItems(RootRow) : TArray<RowHandle>();
			// The plugins tell the state of the virtual modules of the root only
			const TArray<VerseContentBrowser::FVersePackagePath> Plugins = ExtraDomainRows.IsEmpty() ? TArray<VerseContentBrowser::FVersePackagePath>()
				: VerseContentBrowser::FindVersePluginPaths();
			VerseContentBrowser::UpdateReadOnlyDomains(*Storage, VerseContentBrowser::FindVersePackagePaths(), Plugins, ExtraDomainRows, ReadOnlyDomainRows);
		}
		// The observers of the asset rows run inside the update of the data storage, so the relations are read on the tick after it.
		// A save of an asset with no Verse row, such as an engine asset, changes no view
		const RelationTypeHandle VerseTypeAssetRelation = Storage
			? Storage->FindRelationType(UE::Editor::AssetData::VerseTypeAssetRelationName)
			: InvalidRelationTypeHandle;
		if (Storage && Storage->IsValidRelationType(VerseTypeAssetRelation))
		{
			// The rows with the link to an asset are value rows and type info rows, not the Verse rows of the views
			TArray<RowHandle> LinkRows;
			for (const RowHandle AssetRow : ChangedAssetRows)
			{
				if (Storage->IsRowAvailable(AssetRow))
				{
					LinkRows.Reset();
					Storage->GetRelationSubjects(VerseTypeAssetRelation, AssetRow, LinkRows);
					ChangedAssetLinkRows.Append(LinkRows);
				}
			}
		}
		for (const RowHandle LinkRow : ChangedAssetLinkRows)
		{
			AddChangedAssetLink(LinkRow);
		}
		ChangedAssetRows.Reset();
		ChangedAssetLinkRows.Reset();
		if (bAreAllItemsChanged || !ChangedItems.IsEmpty())
		{
			// An empty array tells the views that any row can have changed
			const TArray<RowHandle> BroadcastItems = bAreAllItemsChanged ? TArray<RowHandle>() : ChangedItems.Array();
			ChangedItems.Reset();
			bAreAllItemsChanged = false;
			OnItemsChanged().Broadcast(BroadcastItems);
		}
		return false;
	}));
}

void FVerseContentSource::GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams& OutInitParams)
{
	using namespace UE::Editor::DataStorage;

	OutInitParams.CellWidgetPurpose = UVerseTileWidgetFactory::GetCellPurpose();
	OutInitParams.InitialViewMode = EAssetViewType::Tile;
	OutInitParams.bShowViewSettings = true;
	// The Name, Type and Path columns of SAssetView. The List view hides the path. No row has the dummy tags: each gives its column a
	// TEDS column type, which selects its cell constructor
	OutInitParams.ColumnParams = {
		{ .Type = FVerseNameColumnDummyTag::StaticStruct(), .bCanBeHidden = false },
		{ FVerseTypeColumnDummyTag::StaticStruct() },
		{ .Type = FVersePathColumnDummyTag::StaticStruct(), .bHiddenInListView = true } };

	// The extra items are rows of the query too, so the search, the badges and the collections find them
	OutInitParams.QueryDescription = Queries::Select()
		.Where(VerseContentBrowser::MakeFolderConditions() || VerseContentBrowser::MakeAssetConditions() || Queries::TColumn<FVerseExtraItemColumn>())
		.Compile();

	if (Storage)
	{
		if (const TValueOrError<RelationTypeHandle, UE::UnifiedError::FError> ParentRelation = GetVersePathParentRelation(*Storage);
			ParentRelation.HasValue())
		{
			OutInitParams.Hierarchy.Emplace();
			OutInitParams.Hierarchy->NavigationHierarchy = ParentRelation.GetValue();
			OutInitParams.Hierarchy->NavigableConditions = VerseContentBrowser::MakeFolderConditions() || Queries::TColumn<FVerseVirtualModuleTag>();
			OutInitParams.Hierarchy->FindExtraItems = [WeakExtraItems = TWeakPtr<VerseContentBrowser::FVerseExtraItems>(ExtraItems)](RowHandle Location)
			{
				const TSharedPtr<VerseContentBrowser::FVerseExtraItems> PinnedExtraItems = WeakExtraItems.Pin();
				return PinnedExtraItems ? PinnedExtraItems->FindItems(Location) : TArray<RowHandle>();
			};
			Tie(OutInitParams.Hierarchy->RootLocationDomain, OutInitParams.Hierarchy->RootLocationKey) = GetVersePathRootMapping();
			// The domains of the project, then the read-only domains which it depends on
			OutInitParams.Hierarchy->TreeTitle = LOCTEXT("MyModulesHeader", "My Modules");
			OutInitParams.Hierarchy->ReadOnlyTreeTitle = LOCTEXT("DependenciesHeader", "Dependencies");
			OutInitParams.Hierarchy->NavigableRowColor = FStyleColors::AccentBlue;
			OutInitParams.Hierarchy->RootDisplayName = LOCTEXT("DomainsHeader", "Domains");
			OutInitParams.Hierarchy->NavigableRowsDisplayName = LOCTEXT("ModulesName", "Modules");
		}

		// Hides the functions, the aliases, the fields with no Verse asset and the generated bases of the classes of assets
		OutInitParams.ExcludedItems = [Storage = Storage](RowHandle Row)
		{
			return !VerseContentBrowser::IsShownVersePathRow(*Storage, Row);
		};
	}
}

namespace VerseContentBrowser::Private
{
	const FStringView QueryKeys[] = { KindQueryKey, TypeQueryKey, ComponentQueryKey, PathQueryKey, AccessQueryKey, SpecifierQueryKey };

	/** Returns true if Key is one of the query keys, the case ignored */
	bool IsVerseQueryKey(FStringView Key)
	{
		return Algo::AnyOf(QueryKeys, [Key](FStringView QueryKey)
		{
			return Key.Equals(QueryKey, ESearchCase::IgnoreCase);
		});
	}

	/** Returns the class of a class row once it is loaded, else null */
	UClass* FindRowClass(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		using namespace UE::Editor::DataStorage;
		if (GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined) != UE::Editor::DataStorage::EVersePathKind::Class)
		{
			return nullptr;
		}
		const RowHandle TypeInfoRow = GetVersePathTypeInfoRow(Storage, Row).GetValueOr(FTedsRowHandle{});
		const FTypedElementClassTypeInfoColumn* TypeInfo = Storage.IsRowAvailable(TypeInfoRow) ? Storage.GetColumn<FTypedElementClassTypeInfoColumn>(TypeInfoRow) : nullptr;
		return TypeInfo ? const_cast<UClass*>(TypeInfo->TypeInfo.Get()) : nullptr;
	}

	/** The Verse name of a class, as the queries name it */
	FName GetVerseClassName(UE::Editor::DataStorage::ICoreProvider& Storage, const UClass& Class)
	{
		using namespace UE::Editor::DataStorage;
		const RowHandle ClassRow = ResolveClassVersePathRow(Storage, Class).GetValueOr(FTedsRowHandle{});
		const FName Name = Storage.IsRowAvailable(ClassRow) ? GetVersePathName(Storage, ClassRow).GetValueOr(NAME_None) : NAME_None;
		return Name.IsNone() ? Class.GetFName() : Name;
	}

	/** Whether Class is a component class whose Verse name, or the one of a super up to component included, is Name */
	bool IsComponentClassOf(UE::Editor::DataStorage::ICoreProvider& Storage, const UClass* Class, FStringView Name)
	{
		if (!Class || !Class->IsChildOf(verse::component::StaticClass()))
		{
			return false;
		}
		for (; Class; Class = Class->GetSuperClass())
		{
			if (Name.Equals(GetVerseClassName(Storage, *Class).ToString(), ESearchCase::IgnoreCase))
			{
				return true;
			}
			if (Class == verse::component::StaticClass())
			{
				break;
			}
		}
		return false;
	}

	constexpr Syntax::EShownKind QueryKinds[] = {
		Syntax::EShownKind::Module,
		Syntax::EShownKind::Class,
		Syntax::EShownKind::Interface,
		Syntax::EShownKind::Constant,
		Syntax::EShownKind::Variable };

	// Returns the kind of QueryKinds named Value, such as "class", or null
	const Syntax::EShownKind* FindQueryKind(FStringView Value)
	{
		return Algo::FindByPredicate(QueryKinds, [Value](Syntax::EShownKind QueryKind)
		{
			return Value.Equals(Syntax::GetKindWord(QueryKind), ESearchCase::IgnoreCase);
		});
	}
} // namespace VerseContentBrowser::Private

TArray<FString> FVerseContentSource::GetQuerySuggestions(FStringView Key) const
{
	TArray<FString> Suggestions;
	if (!Storage)
	{
		return Suggestions;
	}
	if (Key.IsEmpty())
	{
		for (const FStringView QueryKey : VerseContentBrowser::Private::QueryKeys)
		{
			Suggestions.Add(FString(QueryKey));
		}
		return Suggestions;
	}
	if (Key.Equals(VerseContentBrowser::Private::TypeQueryKey, ESearchCase::IgnoreCase))
	{
		UpdateLastAssetTypes();
	}
	for (const FVerseQueryKey& QueryKey : MakeQueryKeys(Key))
	{
		for (const FVerseQueryValue& QueryValue : QueryKey.Values)
		{
			Suggestions.Add(QueryValue.Value);
		}
	}
	return Suggestions;
}

TSharedPtr<SWidget> FVerseContentSource::MakeFilterMenu(
	TFunction<TArray<FString>()> GetSearchBadges,
	TFunction<void(TConstArrayView<FString> Badges)> SetSearchBadges) const
{
	// A tool menu, so other code can extend the menu by its name
	static const FName FilterMenuName(TEXT("VerseContentBrowser.FilterMenu"));
	UToolMenus* ToolMenus = UToolMenus::Get();
	if (!ToolMenus->IsMenuRegistered(FilterMenuName))
	{
		ToolMenus->RegisterMenu(FilterMenuName);
	}
	UToolMenu* Menu = ToolMenus->GenerateMenu(FilterMenuName, FToolMenuContext());
	const VerseContentBrowser::FFilterMenuBadges Badges{ .Get = MoveTemp(GetSearchBadges), .Set = MoveTemp(SetSearchBadges) };
	FToolMenuSection& Section = Menu->AddSection("VerseFilters");
	UpdateLastAssetTypes();
	for (FVerseQueryKey& QueryKey : MakeQueryKeys())
	{
		QueryKey.Values.StableSort([](const FVerseQueryValue& Left, const FVerseQueryValue& Right)
		{
			return Left.Value.Compare(Right.Value, ESearchCase::IgnoreCase) < 0;
		});
		const FString Key = QueryKey.Key;
		const FText ToolTip = QueryKey.ToolTip;
		VerseContentBrowser::AddFilterSubMenu(
			Section,
			Key,
			ToolTip,
			FNewToolMenuDelegate::CreateLambda([QueryKey = MoveTemp(QueryKey), Badges](UToolMenu* SubMenu)
			{
				FToolMenuSection& SubMenuSection = SubMenu->AddSection(NAME_None);
				for (const FVerseQueryValue& QueryValue : QueryKey.Values)
				{
					VerseContentBrowser::AddFilterMenuEntry(SubMenuSection, Badges, QueryKey.Key, QueryValue.Value, QueryValue.ToolTip, QueryValue.Icon);
				}
			}));
	}
	return ToolMenus->GenerateWidget(Menu);
}

TArray<FVerseContentSource::FVerseQueryKey> FVerseContentSource::MakeQueryKeys(FStringView OnlyKey) const
{
	using namespace VerseContentBrowser;

	if (!Storage)
	{
		return {};
	}
	auto ShouldMakeKey = [OnlyKey](FStringView Key)
	{
		return OnlyKey.IsEmpty() || OnlyKey.Equals(Key, ESearchCase::IgnoreCase);
	};
	TArray<FVerseQueryKey> QueryKeys;

	if (ShouldMakeKey(Private::KindQueryKey))
	{
		FVerseQueryKey& KindKey = QueryKeys.Add_GetRef({
		.Key = FString(Private::KindQueryKey),
		.ToolTip = LOCTEXT("VerseKindsFilterCategoryToolTip", "The kinds of Verse definitions") });
		for (const Syntax::EShownKind Kind : Private::QueryKinds)
		{
			const FString KindWord = Syntax::GetKindWord(Kind);
			KindKey.Values.Add({
				.Value = KindWord,
				.ToolTip = FText::Format(LOCTEXT("VerseKindFilterToolTip", "Show the {0} definitions"), FText::FromString(KindWord)) });
		}
	}

	// One value for each public <final_super> component class, such as light_component: the slots of the components. Any other
	// component class can be typed. Most of the loaded ones are internal or epic_internal, such as the classes of the test suites
	if (ShouldMakeKey(Private::ComponentQueryKey))
	{
		FVerseQueryKey& ComponentKey = QueryKeys.Add_GetRef({
			.Key = FString(Private::ComponentQueryKey),
			.ToolTip = LOCTEXT("VerseComponentFilterCategoryToolTip", "The component classes and their subclasses") });
		TSet<FName> Names;
		for (TObjectIterator<UVerseClass> It; It; ++It)
		{
			if (!It->IsFinalSuper() || !It->IsChildOf(verse::component::StaticClass()) || It->HasAnyClassFlags(CLASS_NewerVersionExists))
			{
				continue;
			}
			const UE::Editor::DataStorage::RowHandle ClassRow = UE::Editor::DataStorage::ResolveClassVersePathRow(*Storage, **It).GetValueOr(FTedsRowHandle{});
			if (!Storage->IsRowAvailable(ClassRow))
			{
				continue;
			}
			const TValueOrError<EVerseAccessLevel, UE::UnifiedError::FError> Access =
				UE::Editor::DataStorage::GetVersePathAccess(*Storage, ClassRow, UE::Editor::DataStorage::EVersePathAccessSetting::Read);
			if (Access.HasValue() && Access.GetValue() == EVerseAccessLevel::Public)
			{
				Names.Add(UE::Editor::DataStorage::GetVersePathName(*Storage, ClassRow).GetValueOr(It->GetFName()));
			}
		}
		for (const FName Name : Names)
		{
			ComponentKey.Values.Add({
				.Value = Name.ToString(),
				.ToolTip = FText::Format(LOCTEXT("VerseComponentFilterToolTip", "Show {0} and its subclasses"), FText::FromName(Name)) });
		}
	}

	// One value for each Verse type of the Verse assets, such as mesh or texture, from the last scan of the Verse assets
	if (ShouldMakeKey(Private::TypeQueryKey))
	{
		FVerseQueryKey& TypeKey = QueryKeys.Add_GetRef({
			.Key = FString(Private::TypeQueryKey),
			.ToolTip = LOCTEXT("VerseTypesFilterCategoryToolTip", "The Verse types of the Verse assets") });
		const TArray<FVerseAssetType>& AssetTypes = LastAssetTypes;
		for (int32 Index = 0; Index < AssetTypes.Num(); ++Index)
		{
			// The filter of a type matches its name, so the types of one name in several modules get one value, with each path in its
			// tooltip
			const FVerseAssetType& AssetType = AssetTypes[Index];
			TArray<FString> VersePaths = { AssetType.VersePath };
			while (AssetTypes.IsValidIndex(Index + 1) && AssetTypes[Index + 1].Name == AssetType.Name)
			{
				++Index;
				VersePaths.Add(AssetTypes[Index].VersePath);
			}
			FVerseQueryValue& TypeValue = TypeKey.Values.Add_GetRef({
				.Value = AssetType.Name.ToString(),
				.ToolTip = FText::Format(
					LOCTEXT("VerseTypeFilterToolTip", "Show the Verse assets of the type {0}"),
					FText::FromString(FString::Join(VersePaths, TEXT(", ")))) });
			// The color and the icon of the first loaded asset class of the type, as the type filters of SAssetFilterBar
			const UClass* AssetClass = nullptr;
			for (const FTopLevelAssetPath& ClassPath : AssetType.AssetClassPaths)
			{
				AssetClass = FindObject<UClass>(ClassPath);
				if (AssetClass)
				{
					break;
				}
			}
			if (AssetClass)
			{
				if (const UAssetDefinition* AssetDefinition = UAssetDefinitionRegistry::Get()->GetAssetDefinitionForClass(AssetClass))
				{
					TypeValue.Color = AssetDefinition->GetAssetColor();
				}
				TypeValue.Icon = FSlateIconFinder::FindIconForClass(AssetClass);
			}
		}
	}

	if (ShouldMakeKey(Private::AccessQueryKey))
	{
		FVerseQueryKey& AccessKey = QueryKeys.Add_GetRef({
			.Key = FString(Private::AccessQueryKey),
			.ToolTip = LOCTEXT("VerseAccessFilterCategoryToolTip", "The access specifiers of the Verse definitions") });
		const UEnum* AccessEnum = StaticEnum<EVerseAccessLevel>();
		// UHT adds a MAX entry after the levels
		for (int32 Index = 0; Index < AccessEnum->NumEnums() - 1; ++Index)
		{
			const FString LevelWord = Syntax::GetAccessLevelWord(static_cast<EVerseAccessLevel>(AccessEnum->GetValueByIndex(Index)));
			AccessKey.Values.Add({
				.Value = LevelWord,
				.ToolTip = FText::Format(LOCTEXT("AccessFilterToolTip", "Show the {0} definitions"), FText::FromString(Syntax::MakeSpecifierText(LevelWord))) });
		}
	}

	if (ShouldMakeKey(Private::SpecifierQueryKey))
	{
		FVerseQueryKey& SpecifierKey = QueryKeys.Add_GetRef({
			.Key = FString(Private::SpecifierQueryKey),
			.ToolTip = LOCTEXT("VerseSpecifierFilterCategoryToolTip", "The specifiers of the Verse definitions") });
		auto AddSpecifier = [&SpecifierKey](const FString& Word)
		{
			SpecifierKey.Values.Add({
				.Value = Word,
				.ToolTip = FText::Format(LOCTEXT("SpecifierFilterToolTip", "Show the {0} definitions"), FText::FromString(Syntax::MakeSpecifierText(Word))) });
		};
		for (const Syntax::FFlagSpecifier& FlagSpecifier : Syntax::FlagSpecifiers)
		{
			AddSpecifier(FString(FlagSpecifier.Word));
		}
		for (const TCHAR* ClassSpecifier : Syntax::ClassSpecifiers)
		{
			AddSpecifier(FString(ClassSpecifier));
		}
		// The access levels are specifiers too, so the specifiers list them as well as the access key
		const UEnum* AccessEnum = StaticEnum<EVerseAccessLevel>();
		// UHT adds a MAX entry after the levels
		for (int32 Index = 0; Index < AccessEnum->NumEnums() - 1; ++Index)
		{
			AddSpecifier(Syntax::GetAccessLevelWord(static_cast<EVerseAccessLevel>(AccessEnum->GetValueByIndex(Index))));
		}
	}
	return QueryKeys;
}

TOptional<UE::Editor::ContentBrowser::FSearchFilter> FVerseContentSource::MakeSearchFilter(FStringView Key, FStringView Value) const
{
	using namespace VerseContentBrowser::Private;

	if (!IsVerseQueryKey(Key))
	{
		return {};
	}
	UE::Editor::ContentBrowser::FSearchFilter Filter{ .Conditions = MakeQueryConditions(Key, Value) };
	if (!Filter.Conditions.IsSet())
	{
		Filter.PassesFilter = MakeQueryTest(Key, Value);
		// The type test reads TEDS only, and guards its caches
		Filter.bCanTestOnAnyThread = Key.Equals(TypeQueryKey, ESearchCase::IgnoreCase);
		if (!Filter.PassesFilter)
		{
			// An unknown value, such as "kind:struct", still makes a badge, which shows no row
			Filter.PassesFilter = [](UE::Editor::DataStorage::RowHandle) { return false; };
			Filter.bCanTestOnAnyThread = true;
		}
	}
	// The badge has the tooltip and the color of the entry of its value in the filter menu. Only the type key lists the types of
	// the Verse assets
	if (Key.Equals(TypeQueryKey, ESearchCase::IgnoreCase))
	{
		UpdateLastAssetTypes();
	}
	for (const FVerseQueryKey& QueryKey : MakeQueryKeys(Key))
	{
		if (const FVerseQueryValue* QueryValue = QueryKey.Values.FindByPredicate([Value](const FVerseQueryValue& KeyValue)
			{
				return Value.Equals(KeyValue.Value, ESearchCase::IgnoreCase);
			}))
		{
			Filter.ToolTip = QueryValue->ToolTip;
			Filter.Color = QueryValue->Color;
		}
	}
	return Filter;
}

TOptional<UE::Editor::DataStorage::Queries::FConditions> FVerseContentSource::MakeQueryConditions(FStringView Key, FStringView Value) const
{
	using namespace UE::Editor::DataStorage;

	if (!Key.Equals(VerseContentBrowser::Private::KindQueryKey, ESearchCase::IgnoreCase))
	{
		return {};
	}
	const VerseContentBrowser::Syntax::EShownKind* Kind = VerseContentBrowser::Private::FindQueryKind(Value);
	if (!Kind)
	{
		return {};
	}
	switch (*Kind)
	{
	case VerseContentBrowser::Syntax::EShownKind::Module:
		// A virtual module shows as a module of the Verse path of its assets
		return MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Module) || Queries::TColumn<FVerseVirtualModuleTag>();
	case VerseContentBrowser::Syntax::EShownKind::Class:
		return MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Class);
	case VerseContentBrowser::Syntax::EShownKind::Interface:
		return MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Interface);
	default:
		// The Var flag of a field is a private column of the registry, so MakeQueryTest tests the constant and the variable
		return {};
	}
}

TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> FVerseContentSource::MakeQueryTest(FStringView Key, FStringView Value) const
{
	using namespace UE::Editor::DataStorage;
	using namespace VerseContentBrowser;

	if (!Storage)
	{
		return {};
	}
	if (Key.Equals(VerseContentBrowser::Private::KindQueryKey, ESearchCase::IgnoreCase))
	{
		// The Var flag of a field is a private column of the registry, so the constant and the variable use HasVersePathFlag
		const Syntax::EShownKind* Kind = VerseContentBrowser::Private::FindQueryKind(Value);
		if (!Kind || (*Kind != Syntax::EShownKind::Constant && *Kind != Syntax::EShownKind::Variable))
		{
			return {};
		}
		return [Storage = Storage, Kind = *Kind](RowHandle Row)
		{
			return Syntax::FindShownKind(*Storage, Row) == Kind;
		};
	}
	if (Key.Equals(VerseContentBrowser::Private::TypeQueryKey, ESearchCase::IgnoreCase))
	{
		// The type is found by its name, so a query typed before the asset registry scan finds the type once it comes. The test runs on
		// the game thread for each row of the search, so it compares names and keeps the type row of each row in TypeRows until the
		// Verse rows change. FNAME_Find adds no name for a word typed in the search box, so a name which does not exist yet is compared
		// as text
		const FName TypeName(Value, FNAME_Find);
		// The classes whose assets an old search converts to this type, such as StaticMesh for mesh, from the types known now. A class
		// whose type comes later, as after the asset registry scan, matches its extra assets once the badge is made again
		UpdateLastAssetTypes();
		TSet<FTopLevelAssetPath> TypeClassPaths;
		for (const FVerseAssetType& AssetType : LastAssetTypes)
		{
			if (!TypeName.IsNone() && AssetType.Name == TypeName)
			{
				for (const FTopLevelAssetPath& ClassPath : AssetType.AssetClassPaths)
				{
					const FVerseAssetType* ClassType = FindClassAssetType([&ClassPath](const FTopLevelAssetPath& OtherClassPath)
					{
						return OtherClassPath == ClassPath;
					});
					if (ClassType && ClassType->Name == TypeName)
					{
						TypeClassPaths.Add(ClassPath);
					}
				}
			}
		}
		return [Storage = Storage, TypeRows = TypeRows, TypeInfoTypeRows = TypeInfoTypeRows, TypeCachesLock = TypeCachesLock, TypeName, TypeNameText = FString(Value),
			TypeClassPaths = MoveTemp(TypeClassPaths)](RowHandle Row)
		{
			// An asset with no Verse definition has no Verse type. It matches the name of its asset type, which its tile shows, in English
			// so a saved search works in each language. It also matches each type of an old search of its class: Class=World converts to
			// type:World, Class=/Script/Engine.World to type:/Script/Engine.World, and Class=StaticMesh to type:mesh
			if (const FVerseExtraAssetColumn* ExtraAsset = Storage->GetColumn<FVerseExtraAssetColumn>(Row))
			{
				const FTopLevelAssetPath& ClassPath = ExtraAsset->AssetData.AssetClassPath;
				return ExtraAsset->TypeText.ToString().Equals(TypeNameText, ESearchCase::IgnoreCase)
					|| ExtraAsset->TypeText.BuildSourceString().Equals(TypeNameText, ESearchCase::IgnoreCase)
					|| ClassPath.GetAssetName().ToString().Equals(TypeNameText, ESearchCase::IgnoreCase)
					|| ClassPath.ToString().Equals(TypeNameText, ESearchCase::IgnoreCase)
					|| TypeClassPaths.Contains(ClassPath);
			}
			// The caches are read and written under TypeCachesLock, and the walks run with no lock
			auto FindCached = [&TypeCachesLock](const TMap<RowHandle, RowHandle>& Cache, RowHandle Key)
			{
				FReadScopeLock ReadLock(*TypeCachesLock);
				const RowHandle* Known = Cache.Find(Key);
				return Known ? *Known : InvalidRowHandle;
			};
			RowHandle TypeRow = InvalidRowHandle;
			// A known type row can go before the tick which empties TypeRows
			const RowHandle KnownTypeRow = FindCached(*TypeRows, Row);
			if (Storage->IsRowAvailable(KnownTypeRow))
			{
				TypeRow = KnownTypeRow;
			}
			else if (GetVersePathKind(*Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined) == UE::Editor::DataStorage::EVersePathKind::Field)
			{
				// The fields of the assets of one class share its type, which the walk to the type finds through a mapped path, so each
				// type info row is walked once. The field keeps no entry in TypeRows: its value can change to another class. The type is
				// kept, as in TypeRows, once its type row has a type info row, since the Verse row of a class below it can still come
				const RowHandle TypeInfoRow = FindFieldValueTypeInfoRow(*Storage, Row);
				const RowHandle KnownInfoTypeRow = Storage->IsRowAvailable(TypeInfoRow) ? FindCached(*TypeInfoTypeRows, TypeInfoRow) : InvalidRowHandle;
				if (Storage->IsRowAvailable(KnownInfoTypeRow))
				{
					TypeRow = KnownInfoTypeRow;
				}
				else if (Storage->IsRowAvailable(TypeInfoRow))
				{
					TypeRow = FindVerseTypeRowOfTypeInfo(*Storage, TypeInfoRow);
					if (Storage->IsRowAvailable(GetVersePathTypeInfoRow(*Storage, TypeRow).GetValueOr(FTedsRowHandle{})))
					{
						FWriteScopeLock WriteLock(*TypeCachesLock);
						TypeInfoTypeRows->Add(TypeInfoRow, TypeRow);
					}
				}
			}
			else
			{
				TypeRow = FindVerseTypeRow(*Storage, Row);
				// A row is kept in TypeRows only once its type row has a type info row. Before that, the type link can still come. A
				// later asset link can hide the type, and AddChangedAssetLink then resets the type caches
				const RowHandle TypeInfoRow = GetVersePathTypeInfoRow(*Storage, TypeRow).GetValueOr(FTedsRowHandle{});
				if (Storage->IsRowAvailable(TypeRow) && Storage->IsRowAvailable(TypeInfoRow))
				{
					FWriteScopeLock WriteLock(*TypeCachesLock);
					TypeRows->Add(Row, TypeRow);
				}
			}
			if (!Storage->IsRowAvailable(TypeRow))
			{
				return false;
			}
			return TypeName.IsNone()
				? GetVersePathNameString(*Storage, TypeRow).Equals(TypeNameText, ESearchCase::IgnoreCase)
				: GetVersePathName(*Storage, TypeRow).GetValueOr(NAME_None) == TypeName;
		};
	}
	if (Key.Equals(VerseContentBrowser::Private::ComponentQueryKey, ESearchCase::IgnoreCase) && !Value.IsEmpty())
	{
		// Component classes only, not the prefabs which have one, as a building with lamps is no light. The test loads nothing: a class
		// which is not loaded is not matched yet
		return [Storage = Storage, Wanted = FString(Value)](RowHandle Row)
		{
			return VerseContentBrowser::Private::IsComponentClassOf(*Storage, VerseContentBrowser::Private::FindRowClass(*Storage, Row), Wanted);
		};
	}
	if (Key.Equals(VerseContentBrowser::Private::PathQueryKey, ESearchCase::IgnoreCase) && Value.StartsWith(TEXT('/')))
	{
		// The row at the Verse path, or below it: in a module after a '/', or in a class after a '.', as /Mod/my_class.my_field. A
		// domain, as Verse.org, has dots of its own, so a '.' only follows a class, past the first '/'
		FString Prefix = FString(Value).TrimChar(TEXT('/'), nullptr);
		const bool bMayHaveMembers = Prefix.Contains(TEXT("/"));
		return [Storage = Storage, Prefix = MoveTemp(Prefix), bMayHaveMembers](RowHandle Row)
		{
			const FString VersePath = VerseContentBrowser::GetItemVersePath(*Storage, Row).TrimChar(TEXT('/'), nullptr);
			return Prefix.IsEmpty()
				|| (VersePath.StartsWith(Prefix, ESearchCase::IgnoreCase)
					&& (VersePath.Len() == Prefix.Len() || VersePath[Prefix.Len()] == TEXT('/')
						|| (bMayHaveMembers && VersePath[Prefix.Len()] == TEXT('.'))));
		};
	}
	if (Key.Equals(VerseContentBrowser::Private::AccessQueryKey, ESearchCase::IgnoreCase))
	{
		const TOptional<EVerseAccessLevel> Level = Syntax::FindAccessLevel(Value);
		if (!Level.IsSet())
		{
			return {};
		}
		// A domain has no access level, so GetVersePathAccess gives an error for it, which matches no level
		return [Storage = Storage, Level = Level.GetValue()](RowHandle Row)
		{
			const TValueOrError<EVerseAccessLevel, UE::UnifiedError::FError> Access = GetVersePathAccess(*Storage, Row, EVersePathAccessSetting::Read);
			return Access.HasValue() && Access.GetValue() == Level;
		};
	}
	// Any word gives a filter, also a word which the menu does not list, such as a specifier newer than this content source. That
	// filter shows no row until FindVerseSpecifiers gives the word
	if (Key.Equals(VerseContentBrowser::Private::SpecifierQueryKey, ESearchCase::IgnoreCase) && !Value.IsEmpty())
	{
		return [Storage = Storage, Specifier = FString(Value)](RowHandle Row)
		{
			return FindVerseSpecifiers(*Storage, Row).ContainsByPredicate([&Specifier](const FString& RowSpecifier)
			{
				return RowSpecifier.Equals(Specifier, ESearchCase::IgnoreCase);
			});
		};
	}
	return {};
}

namespace VerseContentBrowser::Private
{
	/** Returns true if the Verse path row Row is a domain or a module */
	static bool IsVerseLocationRow(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		using namespace UE::Editor::DataStorage;

		const UE::Editor::DataStorage::EVersePathKind Kind = GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined);
		return Kind == UE::Editor::DataStorage::EVersePathKind::Domain || Kind == UE::Editor::DataStorage::EVersePathKind::Module;
	}

	/** Returns the Verse path of each of the given rows which a collection can hold. Sets OutError when none of the rows has one */
	TArray<UE::Core::FVersePath> MakeCollectionVersePaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, FText* OutError)
	{
		using namespace UE::Editor::DataStorage;

		// Looked up again, as the data storage can shut down before the content source
		ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
		if (!Storage)
		{
			return {};
		}
		TArray<UE::Core::FVersePath> VersePaths;
		for (const RowHandle Row : Rows)
		{
			// A member of a class, such as /Mod/my_class.my_field, has no FVersePath, as FVersePath allows no '.' after the domain
			UE::Core::FVersePath VersePath;
			if (UE::Core::FVersePath::TryMake(VersePath, VerseContentBrowser::GetItemVersePath(*Storage, Row)))
			{
				VersePaths.Add(MoveTemp(VersePath));
			}
		}
		if (VersePaths.IsEmpty() && !Rows.IsEmpty() && OutError)
		{
			*OutError = LOCTEXT("NoCollectionVersePathError", "A collection cannot hold the selected items. It cannot hold a member of a class.");
		}
		return VersePaths;
	}
} // namespace VerseContentBrowser::Private

TArray<FVerseContentSource::FVerseAssetType> FVerseContentSource::FindVerseAssetTypes() const
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE_STR("[VerseContentBrowser] FindVerseAssetTypes");
	if (!Storage)
	{
		return {};
	}
	TArray<RowHandle> AssetRows;
	const QueryHandle AssetRowsQuery = Storage->RegisterQuery(Queries::Select().Where(VerseContentBrowser::MakeAssetConditions()).Compile());
	Storage->RunQuery(AssetRowsQuery, Queries::CreateDirectQueryCallbackBinding([&AssetRows](const IDirectQueryContext& Context, const RowHandle* Rows)
	{
		AssetRows.Append(Rows, Context.GetRowCount());
	}));
	Storage->UnregisterQuery(AssetRowsQuery);

	// A project has millions of Verse assets and a few hundred asset classes. The rows are read on worker threads, which only read
	// TEDS, and the walk to the type of a field, which reads a mapped path, runs once for each type info row
	struct FRowType
	{
		FTopLevelAssetPath AssetClassPath;
		RowHandle TypeInfoRow = InvalidRowHandle;
		RowHandle TypeRow = InvalidRowHandle;
	};
	TArray<FRowType> RowTypes;
	RowTypes.SetNum(AssetRows.Num());
	ParallelFor(TEXT("VerseAssetTypes"), AssetRows.Num(), 1024, [this, &AssetRows, &RowTypes](int32 Index)
	{
		const RowHandle Row = AssetRows[Index];
		const RowHandle AssetRow = VerseContentBrowser::FindVerseAssetRow(*Storage, Row);
		const FAssetDataColumn_Experimental* AssetDataColumn = Storage->IsRowAvailable(AssetRow) ? Storage->GetColumn<FAssetDataColumn_Experimental>(AssetRow) : nullptr;
		if (!AssetDataColumn || !AssetDataColumn->AssetData.IsValid())
		{
			return;
		}
		FRowType& RowType = RowTypes[Index];
		RowType.AssetClassPath = AssetDataColumn->AssetData.AssetClassPath;
		if (GetVersePathKind(*Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined) == UE::Editor::DataStorage::EVersePathKind::Field)
		{
			RowType.TypeInfoRow = VerseContentBrowser::FindFieldValueTypeInfoRow(*Storage, Row);
		}
		else
		{
			RowType.TypeRow = VerseContentBrowser::FindVerseTypeRow(*Storage, Row);
		}
	});

	TMap<RowHandle, FVerseAssetType> AssetTypes;
	TMap<RowHandle, RowHandle> TypeInfoTypeRowCache;
	for (const FRowType& RowType : RowTypes)
	{
		if (RowType.AssetClassPath.IsNull())
		{
			continue;
		}
		RowHandle TypeRow = RowType.TypeRow;
		if (RowType.TypeInfoRow != InvalidRowHandle)
		{
			if (const RowHandle* Known = TypeInfoTypeRowCache.Find(RowType.TypeInfoRow))
			{
				TypeRow = *Known;
			}
			else
			{
				TypeRow = TypeInfoTypeRowCache.Add(RowType.TypeInfoRow, VerseContentBrowser::FindVerseTypeRowOfTypeInfo(*Storage, RowType.TypeInfoRow));
			}
		}
		if (!Storage->IsRowAvailable(TypeRow))
		{
			continue;
		}
		const bool bIsAssetValue = RowType.TypeInfoRow != InvalidRowHandle;
		FVerseAssetType* AssetType = AssetTypes.Find(TypeRow);
		if (!AssetType)
		{
			AssetType = &AssetTypes.Add(TypeRow, FVerseAssetType{
				.Name = GetVersePathName(*Storage, TypeRow).GetValueOr(NAME_None),
				.VersePath = GetVersePathStringForRow(*Storage, TypeRow).GetValueOr(FString()),
				.AssetClassPaths = { RowType.AssetClassPath },
				.AssetValueClassPaths = bIsAssetValue ? TArray<FTopLevelAssetPath>({ RowType.AssetClassPath }) : TArray<FTopLevelAssetPath>() });
			continue;
		}
		AssetType->AssetClassPaths.AddUnique(RowType.AssetClassPath);
		if (bIsAssetValue)
		{
			AssetType->AssetValueClassPaths.AddUnique(RowType.AssetClassPath);
		}
	}
	TArray<FVerseAssetType> SortedAssetTypes;
	AssetTypes.GenerateValueArray(SortedAssetTypes);
	for (FVerseAssetType& AssetType : SortedAssetTypes)
	{
		const auto ComparePaths = [](const FTopLevelAssetPath& Left, const FTopLevelAssetPath& Right)
		{
			return Left.Compare(Right) < 0;
		};
		AssetType.AssetClassPaths.Sort(ComparePaths);
		AssetType.AssetValueClassPaths.Sort(ComparePaths);
	}
	SortedAssetTypes.Sort([](const FVerseAssetType& Left, const FVerseAssetType& Right)
	{
		const int32 NameOrder = Left.Name.Compare(Right.Name);
		return NameOrder != 0 ? NameOrder < 0 : Left.VersePath < Right.VersePath;
	});
	return SortedAssetTypes;
}

const FVerseContentSource::FVerseAssetType* FVerseContentSource::FindClassAssetType(TFunctionRef<bool(const FTopLevelAssetPath&)> MatchesClass) const
{
	const FVerseAssetType* ClassType = nullptr;
	bool bIsAssetValueType = false;
	for (const FVerseAssetType& AssetType : LastAssetTypes)
	{
		// The assets of the class itself must be values of the type, as the type of another class can have asset values too
		const bool bHasAssetValuesOfClass = AssetType.AssetValueClassPaths.ContainsByPredicate(MatchesClass);
		if (AssetType.AssetClassPaths.ContainsByPredicate(MatchesClass) && (!ClassType || (bHasAssetValuesOfClass && !bIsAssetValueType)))
		{
			ClassType = &AssetType;
			bIsAssetValueType = bHasAssetValuesOfClass;
		}
	}
	return ClassType;
}

bool FVerseContentSource::OnItemDoubleClicked(UE::Editor::DataStorage::RowHandle Row)
{
	UE::Editor::DataStorage::ICoreProvider* CurrentStorage =
		UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
	if (!CurrentStorage || !CurrentStorage->IsRowAssigned(Row))
	{
		return true;
	}
	if (VerseContentBrowser::FindVerseAssetData(*CurrentStorage, Row).IsValid())
	{
		VerseContentBrowser::OpenAssetEditorForRows({ Row });
	}
	else
	{
		VerseContentBrowser::OpenClassPaths(VerseContentBrowser::GetClassPaths(*CurrentStorage, { Row }));
	}
	return true;
}

bool FVerseContentSource::FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows)
{
	// Looked up again, as the data storage can shut down before the content source
	UE::Editor::DataStorage::ICoreProvider* CurrentStorage =
		UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
	return CurrentStorage && VerseContentBrowser::FillContextMenu(MenuBuilder, *CurrentStorage, SelectedRows);
}

VerseContentBrowser::FVerseEditRun FVerseContentSource::MakeEdit(const VerseContentBrowser::FVerseEdit& Edit, FText* OutError) const
{
	// Looked up again, as the data storage can shut down before the content source
	const UE::Editor::DataStorage::ICoreProvider* CurrentStorage =
		UE::Editor::DataStorage::GetDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
	if (!CurrentStorage)
	{
		if (OutError)
		{
			*OutError = FText::Format(LOCTEXT("NoDataStorage", "Cannot {0} items while the editor shuts down."), VerseContentBrowser::GetVerseEditVerb(Edit.Kind));
		}
		return VerseContentBrowser::FVerseEditRun();
	}
	return VerseContentBrowser::MakeVerseItemEdit(*CurrentStorage, Edit, OutError);
}

TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FVerseContentSource::RunEdit(const VerseContentBrowser::FVerseEdit& Edit) const
{
	const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> Result = MakeShared<UE::Editor::ContentBrowser::FItemEditResult>();
	FText Reason;
	if (const VerseContentBrowser::FVerseEditRun Run = MakeEdit(Edit, &Reason))
	{
		Run(Result);
	}
	else
	{
		Result->SetFailed(MoveTemp(Reason));
	}
	return Result;
}

bool FVerseContentSource::CanRenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString* InNewName, FText* OutError) const
{
	// The inline rename checks each new name as the user types it, after a check of the item with no name. The checks of the item read the
	// .verse files and the declarations on disk, so a name check reads only the folders of the item and of the new name, and RenameItem
	// checks the item again
	if (!InNewName)
	{
		return static_cast<bool>(MakeEdit({ .Kind = VerseContentBrowser::EVerseEditKind::Rename, .Rows = MakeArrayView(&InRow, 1) }, OutError));
	}
	const UE::Editor::DataStorage::ICoreProvider* CurrentStorage =
		UE::Editor::DataStorage::GetDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
	TOptional<FText> Error = CurrentStorage ? VerseContentBrowser::FindRenameNameError(*CurrentStorage, InRow, *InNewName)
		: TOptional<FText>(FText::Format(LOCTEXT("NoDataStorage", "Cannot {0} items while the editor shuts down."), VerseContentBrowser::GetVerseEditVerb(VerseContentBrowser::EVerseEditKind::Rename)));
	if (Error.IsSet() && OutError)
	{
		*OutError = MoveTemp(*Error);
	}
	return !Error.IsSet();
}

TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FVerseContentSource::RenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString& InNewName) const
{
	return RunEdit({ .Kind = VerseContentBrowser::EVerseEditKind::Rename, .Rows = MakeArrayView(&InRow, 1), .NewName = InNewName });
}

bool FVerseContentSource::CanDeleteItem(UE::Editor::DataStorage::RowHandle InRow, FText* OutError) const
{
	// The full check of the delete gives the reason of a refused row, as the view deletes the rows which pass and shows the reason of each
	// other row, as the old Content Browser does. The checks keep their reads for the frame, such as the sources, the unsaved edits, the
	// links above the packages and the declaration files, so the rows of one view read them once. The check of a module folder reads the
	// .verse files below it once, as each file can hold an unsaved edit which stops the delete
	return static_cast<bool>(MakeEdit({ .Kind = VerseContentBrowser::EVerseEditKind::Delete, .Rows = MakeArrayView(&InRow, 1) }, OutError));
}

TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> FVerseContentSource::BulkDeleteItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows) const
{
	return RunEdit({ .Kind = VerseContentBrowser::EVerseEditKind::Delete, .Rows = InRows });
}

FName FVerseContentSource::GetAddNewMenuName() const
{
	return VerseContentBrowser::RegisterAddNewMenu();
}

bool FVerseContentSource::GetDragAssetData(UE::Editor::DataStorage::RowHandle Row, FAssetData& OutAssetData) const
{
	// Looked up again, as the data storage can shut down before the content source
	UE::Editor::DataStorage::ICoreProvider* CurrentStorage =
		UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName);
	if (!CurrentStorage || !CurrentStorage->IsRowAvailable(Row))
	{
		return false;
	}
	// A prefab, a reflected asset or an extra asset drags its asset. A native class, such as spot_light_component, drags the class, which the drop
	// operations of the viewports place as an entity or a component
	OutAssetData = VerseContentBrowser::FindVerseAssetData(*CurrentStorage, Row);
	if (!OutAssetData.IsValid())
	{
		if (UClass* Class = VerseContentBrowser::Private::FindRowClass(*CurrentStorage, Row))
		{
			OutAssetData = FAssetData(Class);
		}
	}
	return true;
}

FString FVerseContentSource::MakePathKey(
	const UE::Editor::DataStorage::ICoreProvider& Storage,
	const VerseContentBrowser::FVerseExtraItems* ExtraItems,
	const UE::Core::FVersePath& VersePath,
	FStringView ItemSuffix,
	bool bIsFolder)
{
	using namespace UE::Editor::DataStorage;

	TArray<FString> FolderNames;
	VersePath.ToString().ParseIntoArray(FolderNames, TEXT("/"));
	if (FolderNames.Num() < (bIsFolder ? 1 : 2))
	{
		return FString();
	}
	const RowHandle DomainRow = Storage.LookupMappedRow(GetVersePathRootMapping().Key, FMapKey(NormalizeVersePathForLookup(TEXT("/") + FolderNames[0])));
	const FString DomainName = Storage.IsRowAvailable(DomainRow) ? VerseContentBrowser::GetVersePathNameString(Storage, DomainRow) : FString();
	if (!DomainName.IsEmpty())
	{
		FolderNames[0] = DomainName;
	}
	else if (ExtraItems)
	{
		FolderNames[0] = ExtraItems->FindDomainName(FolderNames[0]);
	}
	if (bIsFolder)
	{
		// An empty item name makes the key of a folder
		return UE::Editor::ContentBrowser::MakeItemPathKey(FolderNames, FStringView());
	}
	FString ItemName = FolderNames.Pop();
	ItemName.Append(ItemSuffix);
	return UE::Editor::ContentBrowser::MakeItemPathKey(FolderNames, ItemName);
}

FString FVerseContentSource::GetFolderPathKey(FStringView PackagePath) const
{
	using namespace UE::Editor::DataStorage;

	// Looked up again, as the data storage can shut down before the content source
	ICoreProvider* CurrentStorage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
	const UE::Core::FVersePath VersePath = FPackageName::LongPackagePathToVersePath(PackagePath);
	if (!CurrentStorage || !VersePath.IsValid())
	{
		return FString();
	}
	// Only a folder with a Verse module, once the registry has it, or with a virtual module, so its key spells the domain as its domain row.
	// A class can have the Verse path of a folder with no module, so only a domain or a module row counts, as in
	// FVerseExtraItems::FindVerseLocationRow
	RowHandle ModuleRow = ResolveVersePathRow(*CurrentStorage, VersePath.ToString()).GetValueOr(FTedsRowHandle{});
	if (CurrentStorage->IsRowAvailable(ModuleRow) && !VerseContentBrowser::Private::IsVerseLocationRow(*CurrentStorage, ModuleRow))
	{
		ModuleRow = InvalidRowHandle;
	}
	if (!CurrentStorage->IsRowAvailable(ModuleRow) && ExtraItems)
	{
		for (const RowHandle ExtraRow : ExtraItems->FindItemsByVersePath(VersePath.ToString()))
		{
			if (CurrentStorage->IsRowAvailable(ExtraRow) && CurrentStorage->HasColumns<FVerseVirtualModuleTag>(ExtraRow))
			{
				ModuleRow = ExtraRow;
			}
		}
	}
	// The import of the favorites ends at its first call with a key, and the virtual modules come over several frames after the editor
	// start, so a folder with an asset which can get an item keeps its key while the extra items are made. Before the first domain rows
	// of the registry, no folder has a module row and the extra items make nothing, so each key is empty and the import runs again at
	// the next view. The assets of each plugin at the Verse path count, as each of them can make the virtual module. MakePathKey spells a
	// domain with no row as the plugins spell it
	const bool bCanGetVirtualModule = !CurrentStorage->IsRowAvailable(ModuleRow) && ExtraItems && ExtraItems->IsMakingItems()
		&& ExtraItems->HasAssetForItemAtVersePath(VersePath.ToString());
	return CurrentStorage->IsRowAvailable(ModuleRow) || bCanGetVirtualModule
		? MakePathKey(*CurrentStorage, ExtraItems.Get(), VersePath, FStringView(), /*bIsFolder=*/ true)
		: FString();
}

TArray<UE::Editor::DataStorage::RowHandle> FVerseContentSource::GetRowsInCollection(const FCollectionRef& Collection) const
{
	using namespace UE::Editor::DataStorage;

	// Looked up again, as the data storage can shut down before the content source
	ICoreProvider* CurrentStorage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
	// The Verse paths hold the Verse path of the asset of each object path line, as the old Content Browser saves
	TArray<UE::Core::FVersePath> VersePaths;
	if (!CurrentStorage || !Collection.Container || !Collection.Container->GetVersePathsInCollection(Collection.Name, Collection.Type, VersePaths))
	{
		return {};
	}
	// A collection holds items, so a domain, a module or a virtual module at a saved Verse path is left out. Known limitation: a Verse
	// path which two items share, such as a class and a level with no Verse definition, gives both, as the collection saves no more than
	// the Verse path of the added item
	TArray<RowHandle> Rows;
	Rows.Reserve(VersePaths.Num());
	for (const UE::Core::FVersePath& VersePath : VersePaths)
	{
		const RowHandle Row = ResolveVersePathRow(*CurrentStorage, VersePath.ToString()).GetValueOr(FTedsRowHandle{});
		if (CurrentStorage->IsRowAvailable(Row) && !VerseContentBrowser::Private::IsVerseLocationRow(*CurrentStorage, Row))
		{
			Rows.Add(Row);
		}
		// An asset with no Verse definition, such as a level, is an extra item at its Verse path
		for (const RowHandle ExtraRow : ExtraItems ? ExtraItems->FindItemsByVersePath(VersePath.ToString()) : TArray<RowHandle>())
		{
			if (CurrentStorage->IsRowAvailable(ExtraRow) && !CurrentStorage->HasColumns<FVerseVirtualModuleTag>(ExtraRow))
			{
				Rows.Add(ExtraRow);
			}
		}
	}
	return Rows;
}

bool FVerseContentSource::AddRowsToCollection(const FCollectionRef& Collection, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, int32* OutNumAdded, FText* OutError) const
{
	const TArray<UE::Core::FVersePath> VersePaths = VerseContentBrowser::Private::MakeCollectionVersePaths(Rows, OutError);
	return !VersePaths.IsEmpty() && Collection.Container && Collection.Container->AddToCollection(Collection.Name, Collection.Type, VersePaths, OutNumAdded, OutError);
}

bool FVerseContentSource::RemoveRowsFromCollection(const FCollectionRef& Collection, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, int32* OutNumRemoved, FText* OutError) const
{
	const TArray<UE::Core::FVersePath> VersePaths = VerseContentBrowser::Private::MakeCollectionVersePaths(Rows, OutError);
	return !VersePaths.IsEmpty() && Collection.Container && Collection.Container->RemoveFromCollection(Collection.Name, Collection.Type, VersePaths, OutNumRemoved, OutError);
}

TOptional<FString> FVerseContentSource::GetSearchTextOfCollection(const FCollectionRef& Collection) const
{
	FString SavedText;
	if (!Collection.Container || !Collection.Container->GetDynamicQueryText(Collection.Name, Collection.Type, SavedText))
	{
		return {};
	}
	return ConvertContentBrowserSearch(SavedText);
}

#undef LOCTEXT_NAMESPACE
