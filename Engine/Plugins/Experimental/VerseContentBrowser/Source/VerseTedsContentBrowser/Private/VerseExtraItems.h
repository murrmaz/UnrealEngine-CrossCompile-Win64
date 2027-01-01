// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AssetRegistry/AssetData.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "Containers/VersePathFwd.h"
#include "DataStorage/CommonTypes.h"
#include "DataStorage/Handles.h"
#include "Delegates/Delegate.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Internationalization/Text.h"
#include "Misc/Crc.h"
#include "Misc/Optional.h"
#include "Tasks/Task.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/SoftObjectPath.h"

#include "VerseExtraItems.generated.h"

class IPlugin;
class UAssetDefinitionRegistry;
namespace UE::Editor::DataStorage { class ICoreProvider; }

/**
 * An extra item: a row which the Verse content source lists at a Verse path with no Verse definition. An extra item is an extra asset,
 * such as the level /domain.com/Game/Maps/Arena of a plugin with the Verse path /domain.com/Game, or a virtual module of the path of an
 * extra asset, such as Maps when no Verse module /domain.com/Game/Maps exists
 */
USTRUCT(meta = (DisplayName = "Verse extra item"))
struct FVerseExtraItemColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	/** The last part of VersePath, which the item shows as its name */
	UPROPERTY()
	FString Name;

	/** The Verse path of the asset, or of the virtual module */
	UPROPERTY()
	FString VersePath;
};

/** Marks a virtual module: an extra item at the Verse path of a module with no Verse definition */
USTRUCT(meta = (DisplayName = "Verse virtual module"))
struct FVerseVirtualModuleTag final : public FEditorDataStorageTag
{
	GENERATED_BODY()
};

/** The asset of an extra asset: an extra item for an asset with a Verse path and no Verse definition */
USTRUCT(meta = (DisplayName = "Verse extra asset"))
struct FVerseExtraAssetColumn final : public FEditorDataStorageColumn
{
	GENERATED_BODY()

	UPROPERTY()
	FAssetData AssetData;

	/** The TEDS row of the asset, which a rename of the asset keeps */
	UE::Editor::DataStorage::RowHandle AssetRow = UE::Editor::DataStorage::InvalidRowHandle;

	/** The name of the asset type, such as Level, kept in the row as the sort of the Type column reads it on worker threads */
	UPROPERTY()
	FText TypeText;
};

/** Registers the tables of the extra items */
UCLASS()
class UVerseExtraItemsFactory final : public UEditorDataStorageFactory
{
	GENERATED_BODY()

public:
	static const FName VirtualModuleTableName;
	static const FName AssetTableName;

	// UEditorDataStorageFactory
	virtual void RegisterTables(UE::Editor::DataStorage::ICoreProvider& DataStorage) override;
	// ~UEditorDataStorageFactory
};

namespace VerseContentBrowser
{
	/** Broadcasts the extra items and the locations which changed, or no row when any of them can have changed */
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnExtraItemsChanged, TConstArrayView<UE::Editor::DataStorage::RowHandle> /*ChangedRows*/);

	/**
	 * Compares the lookup keys of NormalizeVersePathForLookup with their case, as Verse compares Verse paths: the key has the domain in
	 * lowercase and the rest of the path as written, so /domain.com/Maps and /domain.com/maps are two modules
	 */
	template <typename ValueType>
	struct TVersePathKeyFuncs : TDefaultMapKeyFuncs<FString, ValueType, /*bInAllowDuplicateKeys*/ false>
	{
		static bool Matches(const FString& A, const FString& B)
		{
			return A.Equals(B, ESearchCase::CaseSensitive);
		}

		static uint32 GetKeyHash(const FString& Key)
		{
			return FCrc::StrCrc32(*Key);
		}
	};

	/**
	 * The items which the Verse content source lists beside the Verse definitions: each asset with a Verse path which no Verse
	 * definition links to, except the redirectors and the assets inside other assets, as a row of its own, in the module of its
	 * parent path, and a virtual module row for each part of its Verse path with no module. Build starts to make the rows, then the
	 * rows follow the changes of the assets, of the plugins and of the Verse definitions until Reset. Call on the game thread
	 */
	class FVerseExtraItems
	{
	public:
		/** Returns the extra items which all the Verse content sources share, made on the first call while none is alive */
		static TSharedRef<FVerseExtraItems> GetShared(UE::Editor::DataStorage::ICoreProvider& InStorage);

		/** Makes GetShared return ExtraItems, so a test gets items of its test mount points while the open views keep their items */
		static void SetSharedForTesting(const TSharedRef<FVerseExtraItems>& ExtraItems);

		/**
		 * Replaces the plugins with a Verse path with test mount points, each with its Verse path, by mount point name, and the asset
		 * registry list of their assets with ListTestAssets, as the assets of a test mount point are not on disk, for the items which
		 * Build makes after this call. An empty map uses the plugins again
		 */
		static void SetVerseMountsForTesting(TMap<FString, FString> VersePathsByMountName, TFunction<TArray<FSoftObjectPath>()> ListTestAssets);

		/** Returns false for an asset which the regular Content Browser hides too: a redirector, or an asset inside another asset */
		static bool IsShownAsset(const FAssetData& AssetData);

		explicit FVerseExtraItems(UE::Editor::DataStorage::ICoreProvider& InStorage);
		~FVerseExtraItems();

		FVerseExtraItems(const FVerseExtraItems&) = delete;
		FVerseExtraItems& operator=(const FVerseExtraItems&) = delete;

		/**
		 * Starts to make the extra items if they are not made yet: lists the assets of the plugins with a Verse path on a worker thread,
		 * then makes their rows in the time slices of the data storage, and broadcasts OnItemsChanged for each slice. Makes nothing for
		 * items which are not the items of GetShared, unless test mount points are set
		 */
		void Build();

		/** Makes all the items which Build started at once, as a test needs them before it reads them */
		void FinishBuildForTesting();

		/**
		 * Sets the Verse path of a test mount point, as a plugin which mounts, changes its Verse path or unmounts after Build does. An
		 * empty Verse path removes the mount point
		 */
		void SetMountForTesting(const FString& MountName, const FString& VersePath);

		/** Returns the extra items of Location: a domain, a module, a virtual module or the root of the Verse paths. Calls Build */
		TArray<UE::Editor::DataStorage::RowHandle> FindItems(UE::Editor::DataStorage::RowHandle Location);

		/** Returns the extra items at VersePath: an asset and a virtual module can share one. Calls Build */
		TArray<UE::Editor::DataStorage::RowHandle> FindItemsByVersePath(FStringView VersePath);

		/**
		 * Returns true when a Verse definition links to the asset of AssetData, or waits to link to it, so its edit changes the Verse program.
		 * Also returns true when the asset has no TEDS row yet, before Build, or while the rows of a Verse build change, as the link is then
		 * unknown
		 */
		bool MayHaveVerseDefinition(const FAssetData& AssetData) const;

		/**
		 * Returns true while the items of the listed assets are made, over several frames after the editor start, a plugin mount or a new
		 * asset. Returns false before the first domain rows of the registry, as no item is made before them
		 */
		bool IsMakingItems() const;

		/**
		 * Returns true if PackagePath, such as /MyPlugin/Maps, or a folder below it holds an asset which can get an extra item: an asset
		 * which is not a redirector, not inside another asset, and not linked to a Verse definition. With a VersePath, such as
		 * /MyGame/Maps, the asset counts only when its item is below that Verse path, with its case
		 */
		bool HasAssetForItem(FStringView PackagePath, FStringView VersePath = FStringView()) const;

		/**
		 * Returns true if a plugin holds an asset which can get an extra item at VersePath, such as /MyGame/Maps, or below it, as
		 * HasAssetForItem tests the folder of each plugin at VersePath
		 */
		bool HasAssetForItemAtVersePath(FStringView VersePath) const;

		/**
		 * Returns the name of the virtual module of Domain: the name of the shown virtual module, else the first of the spellings of the
		 * plugins in case-sensitive order, such as Foo.com for the plugins /Foo.com/A and /foo.com/B, so each editor start gives the same
		 * name. Returns Domain when no plugin has it
		 */
		FString FindDomainName(FStringView Domain) const;

		/**
		 * Applies the changes of the assets and of their links seen since the last call, as the ticker does on the next frame, and
		 * broadcasts OnItemsChanged when an item changed
		 */
		void ApplyChanges();

		/**
		 * Tests again each asset whose link to a Verse definition went, and makes or removes the virtual modules of the new or the
		 * removed modules, as the first update of the data storage with no change of the Verse rows does after a Verse build.
		 * Broadcasts OnItemsChanged when an item changed
		 */
		void Refresh();

		/**
		 * Removes the rows of the extra items and stops following the changes. The next call of FindItems makes them again.
		 * Broadcasts OnItemsChanged with no row when the rows existed
		 */
		void Reset();

		FOnExtraItemsChanged& OnItemsChanged()
		{
			return ItemsChangedEvent;
		}

	private:
		/** Registers the observers of the asset rows, of their links to Verse definitions and of the Verse builds */
		void StartObserving();

		/** Removes the observers of StartObserving, the time slice and the ticker, and waits for the lists of ListAssets */
		void StopObserving();

		/** Starts a list of the assets below PackagePaths, such as /MyPlugin, on a worker thread, as the asset registry has them on disk */
		void ListAssets(TArray<FName> PackagePaths);

		/**
		 * Takes the results of the finished lists of ListAssets, then makes the items of the listed assets until EndSeconds of
		 * FPlatformTime::Seconds
		 */
		void MakeListedAssetItems(double EndSeconds);

		/** Sets the Verse path of the mount point of Plugin, which mounted */
		void OnPluginMounted(IPlugin& Plugin);

		/** Sets the Verse path of the mount point of Plugin, which changed its descriptor, if Plugin is mounted */
		void OnPluginEdited(IPlugin& Plugin);

		/** Removes the mount point of Plugin, whose assets lose their Verse path */
		void OnPluginUnmounted(IPlugin& Plugin);

		/**
		 * Sets the Verse path of the mount point MountName, such as MyPlugin, or removes the mount point for an empty Verse path. The
		 * items of its assets move to the new Verse path or go, and its assets are listed again. Broadcasts OnItemsChanged with the
		 * virtual module of its domain, as the plugins tell if that domain is read-only
		 */
		void SetMountVersePath(const FString& MountName, const FString& VersePath);

		/** Returns true until the data storage of the items shuts down, which can happen before the content sources go */
		bool IsStorageAlive() const;

		/**
		 * Returns true once the Verse path registry has its first domain rows. The items wait for them: the registry makes its root at
		 * once, then writes its first rows on a later tick with no OnRegistryUpdated, and before them each module with assets would get
		 * a virtual module. A package which registers later gets its virtual modules replaced on the refresh after its update. A registry
		 * with no domain row gets no extra item
		 */
		bool HasVersePathRows() const;

		/** Calls Refresh after the first update of the data storage with no change of the Verse rows, as after a Verse build */
		void RequestRefresh();

		/** Gives each extra asset the type name of its asset definition again, and broadcasts OnItemsChanged with the changed items */
		void UpdateAssetTypeTexts(UAssetDefinitionRegistry* AssetDefinitionRegistry);

		/** Calls Refresh when a refresh waits and no Verse row changed in this update */
		void OnStorageUpdateCompleted();

		/** Broadcasts OnItemsChanged with ChangedRows, once each, when it holds a row */
		void BroadcastChanges(TArray<UE::Editor::DataStorage::RowHandle> ChangedRows);

		/** Starts the ticker which calls ApplyChanges on the next frame with the rows of the Verse path registry */
		void StartTicker();

		/** Returns the Verse path of an asset of a plugin with a Verse path, else an invalid Verse path */
		UE::Core::FVersePath FindAssetVersePath(const FAssetData& AssetData) const;

		/**
		 * Adds, moves, updates or removes the extra item of AssetRow. PendingAssetPaths holds the assets of the links which are not
		 * resolved yet. bIsAssetChanged tells a change of the asset data, such as a save, which its item takes. Adds each changed
		 * item and location to OutChangedRows
		 */
		void UpdateAsset(UE::Editor::DataStorage::RowHandle AssetRow, const TSet<FSoftObjectPath>& PendingAssetPaths, bool bIsAssetChanged,
			TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Returns the asset data of AssetRow if it needs an extra item, else empty asset data */
		FAssetData FindExtraAssetData(UE::Editor::DataStorage::RowHandle AssetRow, const TSet<FSoftObjectPath>& PendingAssetPaths) const;

		/** Returns true if a Verse definition links to AssetRow, by a link which is not the stale value row of a field */
		bool HasVerseDefinitionLink(UE::Editor::DataStorage::RowHandle AssetRow) const;

		/** Returns true if AssetRow has an extra item, or if AssetData is in a plugin with a Verse path, so a change of the asset can change an item */
		bool CanChangeItems(UE::Editor::DataStorage::RowHandle AssetRow, const FAssetData& AssetData) const;

		/** Adds an extra item for the asset of AssetRow at VersePath, with the virtual modules above it */
		UE::Editor::DataStorage::RowHandle AddAssetItem(UE::Editor::DataStorage::RowHandle AssetRow, const FAssetData& AssetData, const FString& VersePath,
			TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Lists Item in the location of ParentPath, and makes the virtual module of ParentPath if ParentPath has no location yet */
		void AddItemToParent(UE::Editor::DataStorage::RowHandle Item, FStringView ParentPath, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Makes the virtual module of ModulePath, and lists it in the location above it */
		void AddVirtualModule(FStringView ModulePath, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Removes Item from its location, then removes each virtual module above it which lists nothing after that */
		void RemoveItem(UE::Editor::DataStorage::RowHandle Item, TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Makes a virtual module for each parent path with items and no module, and removes each virtual module which a real module replaced */
		void UpdateVirtualModules(TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Removes each virtual module at the Verse path of a module of the registry. Its items stay under their Verse path */
		void RemoveReplacedVirtualModules(TArray<UE::Editor::DataStorage::RowHandle>& OutChangedRows);

		/** Returns the domain or the module of the Verse path registry at ParentKey, the root for "/", else InvalidRowHandle */
		UE::Editor::DataStorage::RowHandle FindVerseLocationRow(const FString& ParentKey) const;

		/** Returns the row which lists the items of ParentKey: its virtual module, else FindVerseLocationRow */
		UE::Editor::DataStorage::RowHandle FindLocationRow(const FString& ParentKey) const;

		/** Returns the assets of the links to Verse definitions which are not resolved yet */
		TSet<FSoftObjectPath> FindPendingAssetPaths() const;

		/** Returns true when a link to a Verse definition which is not resolved yet names the asset at AssetPath */
		bool IsLinkPending(const FSoftObjectPath& AssetPath) const;

		/** HasAssetForItem with PendingAssetPaths from FindPendingAssetPaths */
		bool HasAssetForItem(FStringView PackagePath, FStringView VersePath, const TSet<FSoftObjectPath>& PendingAssetPaths) const;

		UE::Editor::DataStorage::ICoreProvider& Storage;

		/** The extra items of each location, by the lookup key of the Verse path of the location */
		TMap<FString, TSet<UE::Editor::DataStorage::RowHandle>, FDefaultSetAllocator, TVersePathKeyFuncs<TSet<UE::Editor::DataStorage::RowHandle>>> ItemsByLocationKey;

		/** The virtual module rows, by the lookup key of their Verse path */
		TMap<FString, UE::Editor::DataStorage::RowHandle, FDefaultSetAllocator, TVersePathKeyFuncs<UE::Editor::DataStorage::RowHandle>> VirtualModuleRowsByKey;

		/** The extra item of each asset row which has one */
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ItemRowsByAssetRow;

		/** The lookup key of the location row of each key of ItemsByLocationKey, made again by FindItems when bAreLocationRowsStale */
		TMap<UE::Editor::DataStorage::RowHandle, FString> LocationKeysByRow;

		/** The asset row of each row with a link to an asset: the value row of a field or the type info row of a class */
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> AssetRowsByLinkRow;

		/** The asset rows whose link went, which Refresh tests again once the Verse rows stop changing */
		TSet<UE::Editor::DataStorage::RowHandle> AssetRowsToRetest;

		/** The Verse path of each plugin with content and a Verse path, by the name of its mount point */
		TMap<FName, FString> MountVersePaths;

		/** The lists of ListAssets which run on a worker thread */
		TArray<UE::Tasks::TTask<TArray<FSoftObjectPath>>> ListTasks;

		/** The assets of the finished lists and of the new asset rows, which MakeListedAssetItems did not reach yet */
		TArray<FSoftObjectPath> ListedAssetPaths;

		/** The asset rows and the link rows which changed since the last ApplyChanges */
		TSet<UE::Editor::DataStorage::RowHandle> ChangedAssetRows;
		TSet<UE::Editor::DataStorage::RowHandle> ChangedLinkRows;

		TArray<UE::Editor::DataStorage::QueryHandle> Observers;
		UE::Editor::DataStorage::QueryHandle PendingLinksQuery = UE::Editor::DataStorage::InvalidQueryHandle;
		FDelegateHandle UpdateCompletedHandle;
		FDelegateHandle PluginMountedHandle;
		FDelegateHandle PluginEditedHandle;
		FDelegateHandle PluginUnmountedHandle;
		FDelegateHandle RegistryUpdatedHandle;
		FDelegateHandle AssetDefinitionsChangedHandle;
		FTSTicker::FDelegateHandle ChangesTicker;

		/** The name of the time slice of the data storage which calls MakeListedAssetItems, unique for each instance */
		FName TimeSliceName;
		FOnExtraItemsChanged ItemsChangedEvent;

		/** True from a Verse build until Refresh */
		bool bIsRefreshRequested = false;

		/** True if a Verse row changed in the current update of the data storage */
		bool bHaveVerseRowsChanged = false;

		/** True from a Verse build which removed the module of a key of ItemsByLocationKey until the next update of the virtual modules */
		bool bHasLostLocations = false;

		/** True if Build took the test mount points of SetVerseMountsForTesting, which the plugins do not change */
		bool bUsesTestMounts = false;

		bool bIsBuilt = false;
		bool bAreLocationRowsStale = true;
	};
} // namespace VerseContentBrowser
