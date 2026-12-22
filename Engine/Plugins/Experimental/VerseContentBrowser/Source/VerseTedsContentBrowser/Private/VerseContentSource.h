// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/Ticker.h"
#include "ContentSources/IContentSource.h"
#include "Containers/VersePathFwd.h"
#include "DataStorage/Handles.h"
#include "Delegates/IDelegateInstance.h"
#include "HAL/CriticalSection.h"
#include "UObject/TopLevelAssetPath.h"

namespace UE::Editor::DataStorage { class ICoreProvider; }

namespace VerseContentBrowser::Private
{
	/** Returns the class of a class row once it is loaded, else null */
	UClass* FindRowClass(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row);
}

/** Content source that shows the Verse program in the Content Browser, with Verse modules as folders */
class FVerseContentSource : public UE::Editor::ContentBrowser::IContentSource
{
public:
	/** The name of the content source, and of its factory in IContentBrowserSingleton */
	static const FName ContentSourceName;

	FVerseContentSource();
	virtual ~FVerseContentSource() override;

	/**
	 * Returns the path key under which the views save VersePath: of its folder, else of its item with ItemSuffix after the name. The
	 * domain takes the case of its domain row, as Verse ignores the case of a domain only
	 */
	static FString MakePathKey(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		const UE::Core::FVersePath& VersePath,
		FStringView ItemSuffix,
		bool bIsFolder = false);

	// IContentSource
	virtual FName GetName() override;
	virtual FText GetDisplayName() override;
	virtual FSlateIcon GetIcon() override;
	virtual void GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams& OutInitParams) override;
	virtual void OnContentSourceEnabled() override;
	virtual void OnContentSourceDisabled() override;
	virtual bool OnItemDoubleClicked(UE::Editor::DataStorage::RowHandle Row) override;
	virtual bool FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) override;
	/** VerseContentBrowser.AddNewMenu, with the Create entries of the Verse script templates */
	virtual FName GetAddNewMenuName() const override;
	/** The Verse asset of the row, else the loaded class of a class row */
	virtual bool GetDragAssetData(UE::Editor::DataStorage::RowHandle Row, FAssetData& OutAssetData) const override;
	/** The Verse module of the folder, from the Verse path of its plugin */
	virtual FString GetFolderPathKey(FStringView PackagePath) const override;
	/**
	 * Returns the keys kind, type, component, path, <access> and <specifier>, as in "kind:module", "type:mesh",
	 * "component:light_component", "path:/Verse.org/SceneGraph", "<access>:public" and "<specifier>:abstract", or the values of Key
	 */
	virtual TArray<FString> GetQuerySuggestions(FStringView Key) const override;
	/** Returns a menu with a submenu for each query key, with an entry for each of its values */
	virtual TSharedPtr<SWidget> MakeFilterMenu(
		TFunction<TArray<FString>()> GetSearchBadges,
		TFunction<void(TConstArrayView<FString> Badges)> SetSearchBadges) const override;
	virtual TOptional<UE::Editor::ContentBrowser::FSearchFilter> MakeSearchFilter(FStringView Key, FStringView Value) const override;
	// ~IContentSource

private:
	/** A value of a query key, such as "mesh" for the key "type", which the filter menu and the suggestions list */
	struct FVerseQueryValue
	{
		FString Value;

		/** The tooltip of the entry of the filter menu and of the badge */
		FText ToolTip;

		/** The color of the badge. Unset uses the grey of the view */
		TOptional<FLinearColor> Color;

		/** The icon of the entry of the filter menu */
		FSlateIcon Icon;
	};

	/** A query key, such as "type", which the filter menu lists as a submenu */
	struct FVerseQueryKey
	{
		FString Key;

		FText ToolTip;

		TArray<FVerseQueryValue> Values;
	};

	/** Returns the query keys with their values, or only the key OnlyKey when it is not empty */
	TArray<FVerseQueryKey> MakeQueryKeys(FStringView OnlyKey = FStringView()) const;

	/** Returns the query conditions of the rows which match Key with Value, or unset for a query which MakeQueryTest tests */
	TOptional<UE::Editor::DataStorage::Queries::FConditions> MakeQueryConditions(FStringView Key, FStringView Value) const;

	/**
	 * Returns the test of the rows which match Key with Value, or an unset test for a key or a value which the content source does not
	 * know, or which MakeQueryConditions gives
	 */
	TFunction<bool(UE::Editor::DataStorage::RowHandle Row)> MakeQueryTest(FStringView Key, FStringView Value) const;

	struct FVerseAssetType
	{
		FName Name;
		FString VersePath;
		/** The engine class of an asset of the type, for the color and the icon of its filter: the first loaded one by path */
		FTopLevelAssetPath AssetClassPath;
	};

	/** Returns the Verse types of the Verse assets, sorted by name, then by Verse path */
	TArray<FVerseAssetType> FindVerseAssetTypes() const;

	/**
	 * Binds OnRegistryUpdated of the Verse path registry, and registers the observers of the asset, link and type info rows, which
	 * update the views. Does nothing if they are registered
	 */
	void StartObservingItems();

	void StopObservingItems();

	/** Empties TypeRows, and broadcasts OnItemsChanged for every Verse row on the next tick, once for all the changes of a frame */
	void RequestItemsChangedBroadcastForAllItems();

	/** Broadcasts OnItemsChanged on the next tick for each Verse row which links to AssetRow then, as the views show no other asset */
	void RequestItemsChangedBroadcastForAsset(UE::Editor::DataStorage::RowHandle AssetRow);

	/** Empties TypeRows, and adds VerseRow to ChangedItems */
	void AddChangedItem(UE::Editor::DataStorage::RowHandle VerseRow);

	/**
	 * Adds the Verse row which shows the asset of LinkRow to ChangedItems. LinkRow is a row with a link to an asset: the value row of
	 * a field or the type info row of a class
	 */
	void AddChangedAssetLink(UE::Editor::DataStorage::RowHandle LinkRow);

	/** Starts ItemsChangedTicker, which broadcasts OnItemsChanged for the requests of the frame */
	void StartItemsChangedTicker();

	/** Empties TypeRows, and marks LastAssetTypes as old */
	void ResetTypeCaches();

	/** Scans the Verse assets for LastAssetTypes, unless no Verse row changed since the last scan */
	void UpdateLastAssetTypes() const;

	/**
	 * The Verse types of the Verse assets from the last scan of UpdateLastAssetTypes. A badge of the type key takes its tooltip and
	 * color from them
	 */
	mutable TArray<FVerseAssetType> LastAssetTypes;

	/** True while LastAssetTypes holds the types of the Verse assets now, until a request of an OnItemsChanged broadcast */
	mutable bool bAreLastAssetTypesCurrent = false;

	/** Null when the data storage is not available */
	UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;

	/** The observers of the asset rows and of the type info rows, which request an OnItemsChanged broadcast */
	TArray<UE::Editor::DataStorage::QueryHandle> AssetObservers;

	FDelegateHandle VersePathRegistryUpdatedHandle;

	FTSTicker::FDelegateHandle ItemsChangedTicker;

	/** The Verse rows which ItemsChangedTicker broadcasts with OnItemsChanged. Unused while bAreAllItemsChanged is true */
	TSet<UE::Editor::DataStorage::RowHandle> ChangedItems;

	/** True if ItemsChangedTicker broadcasts OnItemsChanged with no row, for a change which can change any row */
	bool bAreAllItemsChanged = false;

	/** The asset rows of RequestItemsChangedBroadcastForAsset, which ItemsChangedTicker checks for a link to a Verse row */
	TSet<UE::Editor::DataStorage::RowHandle> ChangedAssetRows;

	/** The rows with a new link to an asset, which ItemsChangedTicker gives to AddChangedAssetLink */
	TSet<UE::Editor::DataStorage::RowHandle> ChangedAssetLinkRows;

	/** The Verse type row of each row which a type filter tested, until the Verse rows or the assets change */
	TSharedRef<TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>> TypeRows
		= MakeShared<TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>>();

	/** Guards TypeRows and TypeInfoTypeRows, which the type filter writes on worker threads */
	TSharedRef<FRWLock> TypeCachesLock = MakeShared<FRWLock>();

	/** The type row of the fields whose values have the class of each type info row, which FindVerseTypeRowOfTypeInfo gives */
	TSharedRef<TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>> TypeInfoTypeRows
		= MakeShared<TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>>();

	/** The domains which UpdateReadOnlyDomains tagged as read-only, shared by the content sources of all the Content Browsers */
	static TSet<UE::Editor::DataStorage::RowHandle> ReadOnlyDomainRows;

	/** The enabled content sources, so the last one stopped removes the tags */
	static int32 NumEnabledSources;

	/** True while this counts in NumEnabledSources */
	bool bIsCountedAsEnabled = false;

	/** True when ItemsChangedTicker must find the read-only domains again, after a Verse compile */
	bool bAreReadOnlyDomainsStale = false;
};
