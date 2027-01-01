// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "ContentSources/IContentSource.h"
#include "DragAndDrop/AssetDragDropOp.h"
#include "DragAndDrop/DecoratedDragDropOp.h"
#include "Delegates/Delegate.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/NameTypes.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"
#include "Widgets/NavigableContentViewSettings.h"

#include "ContentSourcePalettes.generated.h"

/** A palette of the user: a saved search of a content source, or items picked from it, shown as an entry of the content sources bar */
USTRUCT()
struct FContentSourcePalette
{
	GENERATED_BODY()

	UPROPERTY()
	FName Id;

	UPROPERTY()
	FString DisplayName;

	/** An AppStyle brush name. None uses the default palette icon */
	UPROPERTY()
	FName Icon;

	/** The content source whose rows the palette lists */
	UPROPERTY()
	FName BaseSource;

	/** The badges of the saved search, such as "component:light_component" */
	UPROPERTY()
	TArray<FString> SearchQueries;

	UPROPERTY()
	FString SearchText;

	/** The pills of the saved search, with their on or off state */
	UPROPERTY()
	TArray<FNavigableContentViewSearchPill> SearchPills;

	/** The picked items, as MakeItemPathKey keys, in the user's order. A palette with picked items, or with no search, lists them and ignores its search */
	UPROPERTY()
	TArray<FString> PathKeys;

	/** A default palette which the user changed, so it stops following its config */
	UPROPERTY()
	bool bEdited = false;
};

USTRUCT()
struct FContentSourcePaletteRecent
{
	GENERATED_BODY()

	/** The latest first */
	UPROPERTY()
	TArray<FString> PathKeys;
};

/** The palettes of the user, in the per-project settings of the user, as the favorites of UNavigableContentViewSettings */
UCLASS(Config = EditorPerProjectUserSettings)
class UContentSourcePaletteSettings : public UObject
{
	GENERATED_BODY()

public:
	static UContentSourcePaletteSettings* Get();

	/** In the order of the bar */
	UPROPERTY(config)
	TArray<FContentSourcePalette> Palettes;

	/** The hidden built-in palettes, by palette id, such as "VerseContentSource.Recent" */
	UPROPERTY(config)
	TArray<FName> HiddenPalettes;

	/** The default palettes given to the user once, so a deleted one stays deleted */
	UPROPERTY(config)
	TArray<FName> SeededDefaults;

	/** The items last dragged out of each content source and dropped, by content source name */
	UPROPERTY(config)
	TMap<FName, FContentSourcePaletteRecent> Recent;

	/** The color of each palette which has one, by palette id, built-in ones too */
	UPROPERTY(config)
	TMap<FName, FLinearColor> PaletteColors;

	/** The icon which the user picked for each palette, built-in ones too, as AppStyle brush names */
	UPROPERTY(config)
	TMap<FName, FName> PaletteIcons;
};

namespace TedsContentBrowser::Private::Palettes
{
	enum class EPaletteKind : uint8
	{
		// A palette of the user, from a search, picked items or both
		Custom,
		// The items last placed from the base content source
		Recent,
	};

	/** What a palette lists, as SNavigableContentView reads it */
	struct FPaletteContents
	{
		EPaletteKind Kind = EPaletteKind::Custom;
		TArray<FString> SearchQueries;
		FString SearchText;
		TArray<FNavigableContentViewSearchPill> SearchPills;
		// The listed path keys, in order, for Recent and a palette of picked items, which ignores its search. Unset for a search
		TOptional<TArray<FString>> PathKeys;
	};

	/** A palette as a content source: the rows of its base content source, which it forwards everything else to */
	class FPaletteContentSource final : public UE::Editor::ContentBrowser::IContentSource
	{
	public:
		FPaletteContentSource(FName InPaletteId, EPaletteKind InKind, TSharedRef<IContentSource> InBaseSource);
		virtual ~FPaletteContentSource() override;

		/** The palette of a content source of the bar, or null */
		static FPaletteContentSource* Find(const IContentSource* ContentSource);

		FName GetPaletteId() const { return PaletteId; }
		EPaletteKind GetKind() const { return Kind; }
		FName GetBaseSourceName() const { return BaseSourceName; }

		virtual FName GetName() override;
		virtual FText GetDisplayName() override;
		virtual FSlateIcon GetIcon() override;
		virtual void GetAssetViewInitParams(UE::Editor::ContentBrowser::FTableViewerInitParams& OutInitParams) override;
		virtual void OnContentSourceEnabled() override;
		virtual void OnContentSourceDisabled() override;
		virtual bool OnItemDoubleClicked(UE::Editor::DataStorage::RowHandle Row) override;
		virtual bool FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) override;
		virtual bool GetDragAssetData(UE::Editor::DataStorage::RowHandle Row, FAssetData& OutAssetData) const override;
		virtual bool CanRenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString* InNewName, FText* OutError = nullptr) const override;
		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> RenameItem(UE::Editor::DataStorage::RowHandle InRow, const FString& InNewName) const override;
		virtual bool CanDuplicateItem(UE::Editor::DataStorage::RowHandle InRow, const FString* InNewName, FText* OutError = nullptr) const override;
		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkDuplicateItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, TConstArrayView<FString> InNewNames) const override;
		virtual bool CanDeleteItem(UE::Editor::DataStorage::RowHandle InRow, FText* OutError = nullptr) const override;
		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkDeleteItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows) const override;
		virtual bool CanMoveItem(UE::Editor::DataStorage::RowHandle InRow, UE::Editor::DataStorage::RowHandle InTargetLocation, FText* OutError = nullptr) const override;
		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkMoveItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, UE::Editor::DataStorage::RowHandle InTargetLocation) const override;
		virtual bool CanCopyItem(UE::Editor::DataStorage::RowHandle InRow, UE::Editor::DataStorage::RowHandle InTargetLocation, FText* OutError = nullptr) const override;
		virtual TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> BulkCopyItems(TConstArrayView<UE::Editor::DataStorage::RowHandle> InRows, UE::Editor::DataStorage::RowHandle InTargetLocation) const override;
		virtual FName GetSourceBarGroup() const override { return TEXT("Palettes"); }
		virtual TOptional<FLinearColor> GetSourceBarColor() const override;
		virtual bool HasCompactSourceBarButton() const override { return true; }
		virtual TArray<FString> GetQuerySuggestions(FStringView Key) const override;
		virtual TSharedPtr<SWidget> MakeFilterMenu(TFunction<TArray<FString>()> GetSearchBadges, TFunction<void(TConstArrayView<FString> Badges)> SetSearchBadges) const override;
		virtual TOptional<UE::Editor::ContentBrowser::FSearchFilter> MakeSearchFilter(FStringView Key, FStringView Value) const override;

	private:
		FName PaletteId;
		EPaletteKind Kind;
		FName BaseSourceName;
		TSharedRef<IContentSource> BaseSource;
	};

	/** Registers the palettes in the content sources bar, after their base content sources, and extends the menu of the bar */
	void Startup();
	void Shutdown();

	/** The content source name of a palette in the bar */
	FName GetContentSourceName(FName PaletteId);

	/** Returns what the palette lists now, or unset for an unknown palette */
	TOptional<FPaletteContents> GetContents(FName PaletteId);

	/** Returns the saved name of a palette */
	FText GetPaletteName(FName PaletteId);

	/** Broadcasts the id of a palette after what it lists changes */
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnPaletteContentsChanged, FName /*PaletteId*/);
	FOnPaletteContentsChanged& OnPaletteContentsChanged();
	/** The search of a palette's view while it differs from the palette's saved search, for the editor session */
	struct FUnsavedPaletteSearch
	{
		// Every badge, of which InactiveSearchQueries are off
		TArray<FString> SearchQueries;
		TArray<FString> InactiveSearchQueries;
		// The text which filters, which Save keeps, and the text of the box, with an unfinished query
		FString SearchText;
		FString EditedText;
		TArray<FNavigableContentViewSearchPill> SearchPills;
	};
	const FUnsavedPaletteSearch* FindUnsavedSearch(FName PaletteId);
	/** Sets the unsaved search of the palette, or clears it when unset */
	void SetUnsavedSearch(FName PaletteId, TOptional<FUnsavedPaletteSearch> Search);
	/** Whether the unsaved search of the palette can be saved: one with no badge or pill on and no text would list picked items */
	bool CanSaveUnsavedSearch(FName PaletteId);
	/** Makes the unsaved search of the palette its saved search */
	void SaveUnsavedSearch(FName PaletteId);
	/** Drops the unsaved search of the palette, so its view shows the saved search again */
	void RevertUnsavedSearch(FName PaletteId);

	/** Returns true while the bar shows the built-in palette of that kind for BaseSource */
	bool IsBuiltInShown(FName BaseSource, EPaletteKind Kind);

	/** Hides or shows the built-in palette of that kind for BaseSource */
	void SetBuiltInHidden(FName BaseSource, EPaletteKind Kind, bool bHidden);

	/** Registers the palettes of the settings again, such as after the settings were changed directly */
	void SyncWithSettings();

	/** Adds a palette after the others, and returns its id */
	FName CreatePalette(FName BaseSource, const FString& DisplayName, TArray<FString> SearchQueries, FString SearchText, TArray<FString> PathKeys,
		TArray<FNavigableContentViewSearchPill> SearchPills = {});

	/** The custom palettes of BaseSource which list picked items only, which "Add to Palette" offers */
	TArray<FContentSourcePalette> GetPickedPalettes(FName BaseSource);

	void AddToPalette(FName PaletteId, TConstArrayView<FString> PathKeys);

	/**
	 * Moves a custom palette one place up (Direction -1) or down (1) in the bar, past the next custom palette which is in the bar.
	 * Returns false when there is no such palette
	 */
	bool MovePalette(FName PaletteId, int32 Direction);
	bool CanMovePalette(FName PaletteId, int32 Direction);
	void RemoveFromPalette(FName PaletteId, TConstArrayView<FString> PathKeys);

	/** Puts PathKeys first in the Recent palette of BaseSource */
	void AddRecent(FName BaseSource, TConstArrayView<FString> PathKeys);
	void RemoveRecent(FName BaseSource, TConstArrayView<FString> PathKeys);

	/** Moves the picked and recent items at OldPathKey, or below it for a folder key, to NewPathKey, as RenameFavorites */
	void RenamePathKeys(FName BaseSource, FStringView OldPathKey, FStringView NewPathKey);

	/** Returns true for a query of the "path" key, such as "path:/Game" or "not(path:/Game)", which a palette keeps as a badge, not in a pill */
	bool IsPathQuery(FStringView Query);

	/** Asks the user for a name in a modal window. Returns false on cancel */
	bool PromptForName(const FText& Title, const FText& InitialName, FString& OutName);
}

namespace TedsContentBrowser::Private
{
	/** TEDS asset rows for assets which have none, such as classes, which the drop operations read their asset from. Removed with this */
	class FScopedAssetRows final : public FNoncopyable
	{
	public:
		FScopedAssetRows() = default;
		explicit FScopedAssetRows(TConstArrayView<FAssetData> Assets);
		~FScopedAssetRows();

	private:
		TArray<TPair<FSoftObjectPath, UE::Editor::DataStorage::RowHandle>> AddedRows;
	};

	/** The rows of a drag out of a content source view, which a view of the same content source moves or copies on a drop */
	struct FContentSourceDraggedRows
	{
		/** The dragged rows */
		TArray<UE::Editor::DataStorage::RowHandle> Rows;
		/** The path key of each of Rows from SNavigableContentView::GetPathKeysToResolve, which finds the row again after a refresh replaced it */
		TArray<FString> PathKeys;
		/** The names of the dragged locations */
		TArray<FText> LocationNames;
		/** The names of the dragged items which have no asset */
		TArray<FText> ItemNames;
	};

	/**
	 * A drag out of a content source view with at least one asset, which the viewports place. A drop which a target takes puts the items in
	 * the Recent palette. The name differs from the FContentSourceDragDropOp of the Add Content dialog, as DRAG_DROP_OPERATOR_TYPE tells the
	 * types of drag apart by name
	 */
	class FContentSourceAssetDragDropOp final : public FAssetDragDropOp
	{
	public:
		DRAG_DROP_OPERATOR_TYPE(FContentSourceAssetDragDropOp, FAssetDragDropOp)

		/**
		 * @param PathKeys The path keys of the dragged items in BaseSource. A handled drop adds them to Recent
		 * @param DraggedRows The dragged rows of BaseSource, with their path keys and names
		 */
		static TSharedRef<FContentSourceAssetDragDropOp> New(TArray<FAssetData> Assets, FName BaseSource, TArray<FString> PathKeys,
			FContentSourceDraggedRows DraggedRows = {});
		virtual ~FContentSourceAssetDragDropOp() override;

		virtual void OnDrop(bool bDropWasHandled, const FPointerEvent& MouseEvent) override;

		FName GetBaseSource() const
		{
			return BaseSource;
		}

		const FContentSourceDraggedRows& GetDraggedRows() const
		{
			return DraggedRows;
		}

		/** Keeps the dragged items out of Recent after the drop */
		void ClearPathKeys()
		{
			PathKeys.Reset();
		}

	protected:
		// FAssetDragDropOp
		virtual bool HasFolders() const override;
		virtual int32 GetTotalCount() const override;
		virtual FText GetFirstItemText() const override;
		// ~FAssetDragDropOp

	private:
		FName BaseSource;
		TArray<FString> PathKeys;
		FContentSourceDraggedRows DraggedRows;
		// The asset rows added for the drag, for a class with no asset row, which the drop operations of the viewports read
		TUniquePtr<FScopedAssetRows> AddedAssetRows;
	};

	/**
	 * A drag out of a content source view with no asset, such as a drag of locations. It is no FAssetDragDropOp, so the drop targets of
	 * assets do not take it
	 */
	class FContentSourceRowDragDropOp final : public FDecoratedDragDropOp
	{
	public:
		DRAG_DROP_OPERATOR_TYPE(FContentSourceRowDragDropOp, FDecoratedDragDropOp)

		/** @param DraggedRows The dragged rows of BaseSource, with their path keys and names */
		static TSharedRef<FContentSourceRowDragDropOp> New(FName BaseSource, FContentSourceDraggedRows DraggedRows);

		FName GetBaseSource() const
		{
			return BaseSource;
		}

		const FContentSourceDraggedRows& GetDraggedRows() const
		{
			return DraggedRows;
		}

	private:
		FName BaseSource;
		FContentSourceDraggedRows DraggedRows;
	};

	/**
	 * Returns an FContentSourceAssetDragDropOp when Assets holds an asset, else an FContentSourceRowDragDropOp
	 * @param PathKeys The path keys of the dragged items in BaseSource which a handled drop adds to Recent, for a drag with an asset
	 */
	TSharedRef<FDragDropOperation> MakeContentSourceDragDropOp(TArray<FAssetData> Assets, FName BaseSource, TArray<FString> PathKeys,
		FContentSourceDraggedRows DraggedRows);
}
