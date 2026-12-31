// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Misc/Guid.h"
#include "CollectionManagerTypes.h"
#include "Templates/DontCopy.h"
#include "Async/Mutex.h"
#include "Containers/VersePath.h"
#include "Misc/TVariant.h"
#include "UObject/SoftObjectPath.h"

class FTextFilterExpressionEvaluator;
class ITextFilterExpressionContext;

struct ECollectionVersion
{
	enum Type
	{
		_ZeroVersion = 0,

		/** The initial version for collection files */
		Initial,

		/** 
		 * Added GUIDs to collections to allow them to be used as a parent of another collection without relying on their name/share-type combo
		 * Collections that are older than this version must be re-saved before they can be used as a parent for another collection
		 */
		AddedCollectionGuid,

		/** Added Verse paths to static collections, written after the prefix "verse:" */
		AddedVersePaths,

		/** -----<new versions can be added before this line>------------------------------------------------- */
		_AutomaticVersionPlusOne,
		CurrentVersion = _AutomaticVersionPlusOne - 1
	};
};

enum class ECollectionCloneMode : uint8
{
	/** Clone this collection exactly as it is now, preserving its existing GUID data */
	Exact,
	/** Clone this collection, but make sure it gets unique GUIDs */
	Unique,
};

/**
 * The path of an item of a static collection: the object path of an asset or a class, such as "/MyProject/Meshes/Chair.Chair", or the
 * Verse path of an item, such as "/MyProject@example.com/Meshes/Chair"
 */
class FCollectionItemPath
{
public:
	explicit FCollectionItemPath(const FSoftObjectPath& InObjectPath);
	explicit FCollectionItemPath(const UE::Core::FVersePath& InVersePath);

	/** Returns the item path written as Text in a collection file, or unset when Text holds no valid path */
	template <typename CharType>
	static TOptional<FCollectionItemPath> Parse(TStringView<CharType> Text);

	/** Returns the text which a collection file holds for this item path */
	FString ToString() const;

	/** Returns true for an object path which is not null, or a valid Verse path */
	bool IsValid() const;

	/** Returns the object path of this item path, or nullptr for a Verse path */
	const FSoftObjectPath* GetObjectPath() const { return Path.TryGet<FSoftObjectPath>(); }

	/** Returns the Verse path of this item path, or nullptr for an object path */
	const UE::Core::FVersePath* GetVersePath() const { return Path.TryGet<UE::Core::FVersePath>(); }

	/**
	 * Returns the object path of each given item path, or of the asset at its Verse path. Returns a null path for a Verse path with no asset,
	 * and skips each deleted asset and each asset of DeletedObjectPaths. Call on the game thread only
	 */
	static TArray<FSoftObjectPath> ResolveObjectPaths(TConstArrayView<FCollectionItemPath> ItemPaths, const TSet<FSoftObjectPath>& DeletedObjectPaths = {});

	/** Returns the Verse path, or the Verse path of the asset at the object path. Returns unset for an object with no Verse path. Call on the game thread only */
	TOptional<UE::Core::FVersePath> ResolveVersePath() const;

	/** Orders the object paths as FSoftObjectPath::LexicalLess, before the Verse paths */
	bool LexicalLess(const FCollectionItemPath& Other) const;

	bool operator==(const FCollectionItemPath& Other) const;

	friend uint32 GetTypeHash(const FCollectionItemPath& ItemPath);

private:
	/** The text before a Verse path in a collection file, which tells it apart from an object path */
	static constexpr FAnsiStringView VersePathPrefix = ANSITEXTVIEW("verse:");

	TVariant<FSoftObjectPath, UE::Core::FVersePath> Path;
};

template <typename CharType>
TOptional<FCollectionItemPath> FCollectionItemPath::Parse(TStringView<CharType> Text)
{
	if (Text.Left(VersePathPrefix.Len()).Equals(VersePathPrefix))
	{
		UE::Core::FVersePath VersePath;
		if (!UE::Core::FVersePath::TryMake(VersePath, FString(Text.RightChop(VersePathPrefix.Len()))))
		{
			return {};
		}
		return FCollectionItemPath(VersePath);
	}
	const FSoftObjectPath ObjectPath = FSoftObjectPath::ConstructFromStringPath(Text);
	if (ObjectPath.IsNull())
	{
		return {};
	}
	return FCollectionItemPath(ObjectPath);
}

/**
 * A class to represent a collection of assets.
 * Collections are held privately by the collection manager and most thread safety is dealt with by locking at the collection manager level.
 */
class FCollection
{
public:
	FCollection(const FString& InFilename, bool InUseSCC, ECollectionStorageMode::Type InStorageMode);

	/** Clone this collection to a new location */
	TSharedRef<FCollection> Clone(const FString& InFilename, bool InUseSCC, ECollectionCloneMode InCloneMode) const;

	/** Loads content from the SourceFilename into this collection. If false, OutError is a human readable warning depicting the error. */
	bool Load(FText& OutError);
	/** Saves this collection to SourceFilename. If submitting to source control, AdditionalChangelistText will be added to the changelist description. If false, OutError is a human readable warning depicting the error. */
	bool Save(const TArray<FText>& AdditionalChangelistText, FText& OutError, bool bForceCommitToRevisionControl);
	/** Updates this collection to ensure it's the latest version from source control. If false, OutError is a human readable warning depicting the error. */
	bool Update(FText& OutError);
	/** Merge the contents of NewCollection into this collection. Returns true if there were changes to merge, or false if the collections were identical. */
	bool Merge(const FCollection& NewCollection);
	/** Deletes the source file for this collection. If false, OutError is a human readable warning depicting the error. */
	bool DeleteSourceFile(FText& OutError);
	/** Empty this collection */
	void Empty();

	/** Adds a single item to the collection. Static collections only. */
	bool AddItemToCollection(const FCollectionItemPath& ItemPath);
	/** Removes a single item from the collection. Static collections only. */
	bool RemoveItemFromCollection(const FCollectionItemPath& ItemPath);
	/** Gets a list of items in the collection. Static collections only. */
	void GetItemsInCollection(TArray<FCollectionItemPath>& ItemPaths) const;
	/** Returns true when the specified item is in the collection. Static collections only. */
	bool IsItemInCollection(const FCollectionItemPath& ItemPath) const;
	/** Returns true when the specified redirector is in the collection. Static collections only. */
	bool IsRedirectorInCollection(const FSoftObjectPath& ObjectPath) const;

	/** Set the dynamic query text for this collection. Dynamic collections only. */
	bool SetDynamicQueryText(const FString& InQueryText);
	/** Get the dynamic query text for this collection. Dynamic collections only. */
	FString GetDynamicQueryText() const;
	/** 
	 * Prepares an expression evaluator for TestDynamicQuery if it has not yet been created or is out of date.
	 * The collection manager must prevent SetDynamicQueryText from being called between PrepareDynamicQuery and TestDynamicQuery.
	 * Internally locks against concurrent calls to PrepareDynamicQuery from under a shared read lock.
	 */
	void PrepareDynamicQuery();
	/** Tests the dynamic query for against the context provided. Dynamic collections only. Must call PrepareDynamicQuery first. */
	bool TestDynamicQuery(const ITextFilterExpressionContext& InContext) const;

	/** Get the status info for this collection */
	FCollectionStatusInfo GetStatusInfo(bool bIsReadOnly) const;

	/** Does this collection contain unsaved changes? */
	bool IsDirty() const;

	/** Whether the collection has any contents */
	bool IsEmpty() const;

	/** Whether the Collection uses Source Control */
	bool IsUsingSourceControl() const;

	/** Logs the contents of the collection */
	void PrintCollection() const;

	/** Returns the name of the collection */
	FORCEINLINE const FName& GetCollectionName() const { return CollectionName; }

	/** Returns the GUID of the collection */
	FORCEINLINE const FGuid& GetCollectionGuid() const { return CollectionGuid; }

	/** Returns the GUID of the collection we are parented under */
	FORCEINLINE const FGuid& GetParentCollectionGuid() const { return ParentCollectionGuid; }

	/** Set the GUID of the collection we are parented under */
	FORCEINLINE void SetParentCollectionGuid(const FGuid& NewGuid) { ParentCollectionGuid = NewGuid; }

	/** Get whether this collection is auto-generated by something external instead of maintained by users */
	FORCEINLINE bool IsAutoGenerated() const { return bIsAutoGenerated; }

	/** Get the color of the collection (if any) */
	FORCEINLINE TOptional<FLinearColor> GetCollectionColor() const { return CollectionColor; }

	/** Set the color of the collection (if any) */
	FORCEINLINE void SetCollectionColor(const TOptional<FLinearColor>& NewColor) { CollectionColor = NewColor; }

	/** Returns the file version of the collection */
	FORCEINLINE ECollectionVersion::Type GetCollectionVersion() const { return FileVersion; }

	/** Get whether this collection is static or dynamic */
	ECollectionStorageMode::Type GetStorageMode() const { return StorageMode; }

	/** Get the source filename of this collection */
	FORCEINLINE const FString& GetSourceFilename() const { return SourceFilename; }

	/** Gets set of all items for fast iteration */
	FORCEINLINE const TSet<FCollectionItemPath>& GetItemSet() const { return ItemSet; }

	/** Gets the set of the Verse path items, a part of the item set */
	FORCEINLINE const TSet<FCollectionItemPath>& GetVersePathItemSet() const { return VersePathItemSet; }

private:
	/** Generates the header pairs for the collection file. */
	void SaveHeaderPairs(TMap<FString,FString>& OutHeaderPairs) const;

	/** 
	  * Processes header pairs from the top of a collection file.
	  *
	  * @param InHeaderPairs The header pairs found at the start of a collection file
	  * @return true if the header was valid and loaded properly
	  */
	bool LoadHeaderPairs(const TMap<FString,FString>& InHeaderPairs);

	template <typename CharType>
	bool ParseCollection(TStringView<CharType> FullFileContentsString, FText& OutError);

	/** Merges the assets from the specified collection with this collection */
	bool MergeWithCollection(const FCollection& Other);
	/** Adds the given item, with the given hash of the item, to ItemSet, and to VersePathItemSet for a Verse path. Returns false when ItemSet holds it already */
	bool AddToItemSets(const FCollectionItemPath& ItemPath, uint32 ItemHash);
	/** Removes the given item from ItemSet and VersePathItemSet. Returns false when ItemSet does not hold it */
	bool RemoveFromItemSets(const FCollectionItemPath& ItemPath);
	/** Gets the item differences between item set A (base) and B (new) */
	static void GetItemDifferences(const TSet<FCollectionItemPath>& BaseSet, const TSet<FCollectionItemPath>& NewSet, TArray<FCollectionItemPath>& ItemsAdded, TArray<FCollectionItemPath>& ItemsRemoved);
	/** Gets the item differences between what we have in memory, and what we loaded from disk. Static collections only. */
	void GetItemDifferencesFromDisk(TArray<FCollectionItemPath>& ItemsAdded, TArray<FCollectionItemPath>& ItemsRemoved) const;
	/** Checks the shared collection out from source control so it may be saved. If false, OutError is a human readable warning depicting the error. */
	bool CheckoutCollection(FText& OutError);
	/** Checks the shared collection in to source control after it is saved. In addition to the normal text, AdditionalChangelistText will be added to the checkin description. If false, OutError is a human readable warning depicting the error. */
	bool CheckinCollection(const TArray<FText>& AdditionalChangelistText, FText& OutError);
	/** Reverts the collection in the event that the save was not successful. If false, OutError is a human readable warning depicting the error.*/
	bool RevertCollection(FText& OutError);
	/** Marks the source file for delete in source control. If false, OutError is a human readable warning depicting the error. */
	bool DeleteFromSourceControl(FText& OutError);

private:
	/** Snapshot data for a collection. Used to take snapshots and provide a diff message */
	struct FCollectionSnapshot
	{
		void TakeSnapshot(const FCollection& InCollection)
		{
			ParentCollectionGuid = InCollection.ParentCollectionGuid;
			CollectionColor = InCollection.CollectionColor;
			ItemSet = InCollection.ItemSet;
			DynamicQueryText = InCollection.DynamicQueryText;
		}

		/** The GUID of the collection we are parented under */
		FGuid ParentCollectionGuid;

		/** The color of the collection (if set) */
		TOptional<FLinearColor> CollectionColor;

		/** The set of items in the collection. Static collections only. */
		TSet<FCollectionItemPath> ItemSet;

		/** The dynamic query string for this collection. Dynamic collections only. */
		FString DynamicQueryText;
	};

	/** The name of the collection */
	FName CollectionName;

	/** The GUID of the collection */
	FGuid CollectionGuid;

	/** The GUID of the collection we are parented under */
	FGuid ParentCollectionGuid;

	/** The color of the collection (if any) */
	TOptional<FLinearColor> CollectionColor;

	/** Source control is used if true */
	bool bUseSCC;

	/** Indicates if the collection has changes in memory that weren't saved to disk. */
	bool bChangedSinceLastDiskSnapshot = false;

	/** Indicates if the collection is auto-generated by something external instead of maintained by users */
	bool bIsAutoGenerated = false;

	/** The filename used to load this collection. Empty if it is new or never loaded from disk. */
	FString SourceFilename;

	/** The set of items in the collection. Static collections only. */
	TSet<FCollectionItemPath> ItemSet;

	/** The Verse path items of ItemSet */
	TSet<FCollectionItemPath> VersePathItemSet;

	/** The dynamic query string for this collection. Dynamic collections only. */
	FString DynamicQueryText;

	/** Lock preventing concurrent instantiation of DynamicQueryExpressionEvaluatorPtr */
	TDontCopy<UE::FMutex> DynamicQueryExpressionEvaluatorLock;

	/** Expression evaluator that can be used test against the compiled DynamicQueryText */
	TSharedPtr<FTextFilterExpressionEvaluator> DynamicQueryExpressionEvaluatorPtr;

	/** The file version for this collection */
	ECollectionVersion::Type FileVersion;

	/** How does this collection store its objects? (static or dynamic) */
	ECollectionStorageMode::Type StorageMode;

	/** The state of the collection the last time it was loaded from or saved to disk. */
	FCollectionSnapshot DiskSnapshot;
};

inline bool FCollection::IsUsingSourceControl() const
{
	return bUseSCC;
}
