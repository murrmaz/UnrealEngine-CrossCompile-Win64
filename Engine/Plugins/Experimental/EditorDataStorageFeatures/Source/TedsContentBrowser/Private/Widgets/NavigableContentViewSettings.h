// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Delegates/Delegate.h"
#include "Containers/UnrealString.h"
#include "UObject/NameTypes.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "NavigableContentViewSettings.generated.h"

/** The saved settings of one view type of SNavigableContentView */
USTRUCT()
struct FNavigableContentViewTypeSettings
{
	GENERATED_BODY()

	/** An EThumbnailSize */
	UPROPERTY()
	int32 ThumbnailSize = 0;

	/** The names of the hidden columns of the List or the Column view */
	UPROPERTY()
	TArray<FName> HiddenColumnNames;
};

/** A pill of the search of SNavigableContentView, which the user builds from queries */
USTRUCT()
struct FNavigableContentViewSearchPill
{
	GENERATED_BODY()

	/** Such as "type:mesh" or "not(type:mesh)" */
	UPROPERTY()
	TArray<FString> Queries;

	UPROPERTY()
	bool bIsActive = false;

	bool operator==(const FNavigableContentViewSearchPill& Other) const
	{
		return bIsActive == Other.bIsActive && Queries == Other.Queries;
	}
};

/** The saved settings of one SNavigableContentView */
USTRUCT()
struct FNavigableContentViewSavedSettings
{
	GENERATED_BODY()

	/** The version of these settings when they were saved. The view reads only the settings of the current version */
	static constexpr int32 CurrentVersion = 1;

	/** 0 for settings saved with no version */
	UPROPERTY()
	int32 Version = 0;

	/** An EAssetViewType::Type */
	UPROPERTY()
	int32 ViewType = 0;

	/** The settings of each view type, by EAssetViewType::Type */
	UPROPERTY()
	TMap<int32, FNavigableContentViewTypeSettings> ViewTypes;

	UPROPERTY()
	float ZoomScale = 0.f;

	/** The direction of the Sort button of the Grid view */
	UPROPERTY()
	bool bSortGridDescending = false;

	/** The settings of the Show section of the Settings menu */
	UPROPERTY()
	bool bShowFolders = true;

	UPROPERTY()
	bool bShowFavorites = true;

	/** The section of the read-only rows in the navigation tree */
	UPROPERTY()
	bool bShowDependencies = true;

	UPROPERTY()
	bool bShowCollections = true;

	UPROPERTY()
	bool bShowAllFolder = false;

	/** The sections of the navigation tree, which their headings collapse: the favorites, the tree, the read-only tree and the collections */
	UPROPERTY()
	bool bFavoritesSectionExpanded = true;

	UPROPERTY()
	bool bTreeSectionExpanded = true;

	UPROPERTY()
	bool bReadOnlyTreeSectionExpanded = true;

	UPROPERTY()
	bool bCollectionsSectionExpanded = true;

	/** The toggles of the Sources and Details panels */
	UPROPERTY()
	bool bShowSourcesPanel = true;

	UPROPERTY()
	bool bShowDetailsPanel = false;

	/** The Filter Display of the Settings menu: the vertical layout shows the Filters panel */
	UPROPERTY()
	bool bFiltersVertical = false;

	/** The widths of the Sources and Filters panels, as in SContentBrowser, and the share of the details in their splitter */
	UPROPERTY()
	float SourcesPanelWidth = 230.f;

	UPROPERTY()
	float FiltersPanelWidth = 180.f;

	UPROPERTY()
	float DetailsPanelSize = 0.25f;

	/** The queries of the badges of the search box, in their order, such as "type:mesh" or "not(type:mesh)" */
	UPROPERTY()
	TArray<FString> SearchQueries;

	/** The queries of SearchQueries of the badges which are off */
	UPROPERTY()
	TArray<FString> InactiveSearchQueries;

	/** The pills of the search, in their order, with their on or off state */
	UPROPERTY()
	TArray<FNavigableContentViewSearchPill> SearchPills;

	/** The queries pinned to the Filters panel, such as "type:mesh", in their order */
	UPROPERTY()
	TArray<FString> PinnedQueries;

	/** The paths of the current folders, the current row first, which the next view goes to */
	UPROPERTY()
	TArray<FString> CurrentFolderPaths;
};

/** The lines of the details of one type of item, which the user shows, hides and drags into a new order */
USTRUCT()
struct FItemDetailsLayout
{
	GENERATED_BODY()

	/** The ids of the lines in the order of the user. A line which is not in the order comes after these lines */
	UPROPERTY()
	TArray<FName> Order;

	/** True for a line which the user shows, false for a line which the user hides */
	UPROPERTY()
	TMap<FName, bool> ShownLines;
};

/** The details layouts of one content source */
USTRUCT()
struct FContentSourceDetailsLayouts
{
	GENERATED_BODY()

	/** The lines of the details of each type of item, by the LayoutType of FItemDetails */
	UPROPERTY()
	TMap<FName, FItemDetailsLayout> Layouts;
};

/** The favorites of one content source in the order of the user */
USTRUCT()
struct FNavigableContentViewFavorites
{
	GENERATED_BODY()

	/** The paths of the favorites in the view, with a '/' at the end for a folder */
	UPROPERTY()
	TArray<FString> PathKeys;
};

/** The saved settings of each SNavigableContentView, in the per-project settings of the user, as UContentBrowserFavoriteProjectSettings */
UCLASS(Config = EditorPerProjectUserSettings)
class UNavigableContentViewSettings : public UObject
{
	GENERATED_BODY()

public:
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnDetailsLayoutChanged, FName /* ContentSourceName */, FName /* LayoutType */);
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnFavoritesChanged, FName /* ContentSourceName */);

	/** Returns the class default object, which the engine loads from the per-project settings of the user. A change reaches the file only on SaveConfig */
	static UNavigableContentViewSettings* Get();

	/** The settings of each view, by the SettingsName of the view */
	UPROPERTY(Config)
	TMap<FName, FNavigableContentViewSavedSettings> Views;

	/** The details layouts of each content source, by the name of the content source, for every view */
	UPROPERTY(Config)
	TMap<FName, FContentSourceDetailsLayouts> DetailsLayouts;

	/** Broadcasts the name of the content source and the LayoutType of DetailsLayouts after a change of its lines */
	FOnDetailsLayoutChanged OnDetailsLayoutChanged;

	/** The favorites of each content source, by the name of the content source, for every view */
	UPROPERTY(Config)
	TMap<FName, FNavigableContentViewFavorites> Favorites;

	/** The content sources which took the folder favorites of the Content Browser */
	UPROPERTY(Config)
	TArray<FName> ImportedFolderFavorites;

	/** Broadcasts the name of the content source of Favorites after a change of its favorites or of their order */
	FOnFavoritesChanged OnFavoritesChanged;
};
