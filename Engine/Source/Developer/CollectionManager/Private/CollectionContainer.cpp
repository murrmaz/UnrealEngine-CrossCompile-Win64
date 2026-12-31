// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CollectionContainer.h"

#include "Algo/AnyOf.h"
#include "Algo/Sort.h"
#include "Algo/Unique.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Containers/Ticker.h"
#include "CollectionManager.h"
#include "CollectionManagerLog.h"
#include "CollectionManagerModule.h"
#include "ICollectionSource.h"
#include "FileCache.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/ScopeRWLock.h"
#include "Async/ParallelFor.h"
#include "Misc/CommandLine.h"
#include "Tasks/Task.h"
#include "VerseVM/VVMVerseClass.h"

#define LOCTEXT_NAMESPACE "CollectionManager"

FCollectionRecursiveRwLock::FThreadLockDepths::FThreadLockDepths(void* TlsSlotValue)
{
	ThreadReadDepth = static_cast<HalfUPtrInt>(reinterpret_cast<UPTRINT>(TlsSlotValue));
	ThreadWriteDepth = static_cast<HalfUPtrInt>(reinterpret_cast<UPTRINT>(TlsSlotValue) >> (sizeof(HalfUPtrInt) * 8));
}

void* FCollectionRecursiveRwLock::FThreadLockDepths::GetTlsSlotValue()
{
	UPTRINT ValueOut = static_cast<UPTRINT>(ThreadReadDepth) | (static_cast<UPTRINT>(ThreadWriteDepth) << (sizeof(HalfUPtrInt) * 8));
	return reinterpret_cast<void*>(ValueOut);
}

FCollectionRecursiveRwLock::FCollectionRecursiveRwLock()
{
	TlsSlot = FPlatformTLS::AllocTlsSlot();

	check(FPlatformTLS::IsValidTlsSlot(TlsSlot));
}

FCollectionRecursiveRwLock::~FCollectionRecursiveRwLock()
{
	check(FPlatformTLS::IsValidTlsSlot(TlsSlot));

	FPlatformTLS::FreeTlsSlot(TlsSlot);
}

void FCollectionRecursiveRwLock::ReadLock()
{
	FThreadLockDepths LockDepths(FPlatformTLS::GetTlsValue(TlsSlot));
	LockDepths.ThreadReadDepth++;
	FPlatformTLS::SetTlsValue(TlsSlot, LockDepths.GetTlsSlotValue());

	if (LockDepths.ThreadReadDepth + LockDepths.ThreadWriteDepth == 1)
	{
		RwLock.ReadLock();
	}
}

void FCollectionRecursiveRwLock::WriteLock()
{
	// Some collection operations under write lock may cause Slate to tick if they show a dialog (e.g. FSlowTask),
	// which in turn may enter back into the collection container to retrieve data to update the UI.
	// Since this is difficult to avoid, we use a recursive read/write lock similar to the FPhysicsRwLock implementation.
	FThreadLockDepths LockDepths(FPlatformTLS::GetTlsValue(TlsSlot));
	LockDepths.ThreadWriteDepth++;
	FPlatformTLS::SetTlsValue(TlsSlot, LockDepths.GetTlsSlotValue());

	// If we have a read lock, we can't reuse it as a write lock without releasing it first.
	// Call PromoteInterruptible to do so.
	// If this situation arises because a thread with a read lock reenters and calls a high level function that requires
	// a write lock, then we need to reconsider this solution (we'll likely need to lift all the slow tasks and source
	// control operations out of the locks to prevent reentry altogether).
	checkf(LockDepths.ThreadReadDepth == 0, TEXT("Attempting to acquire a write lock on a collection container when the same thread already holds a read lock higher up the call stack."));

	if (LockDepths.ThreadReadDepth + LockDepths.ThreadWriteDepth == 1)
	{
		RwLock.WriteLock();
	}
}

void FCollectionRecursiveRwLock::ReadUnlock()
{
	FThreadLockDepths LockDepths(FPlatformTLS::GetTlsValue(TlsSlot));
	LockDepths.ThreadReadDepth--;
	FPlatformTLS::SetTlsValue(TlsSlot, LockDepths.GetTlsSlotValue());

	if (LockDepths.ThreadWriteDepth + LockDepths.ThreadReadDepth == 0)
	{
		RwLock.ReadUnlock();
	}
}

void FCollectionRecursiveRwLock::WriteUnlock()
{
	FThreadLockDepths LockDepths(FPlatformTLS::GetTlsValue(TlsSlot));
	LockDepths.ThreadWriteDepth--;
	FPlatformTLS::SetTlsValue(TlsSlot, LockDepths.GetTlsSlotValue());

	if (LockDepths.ThreadWriteDepth + LockDepths.ThreadReadDepth == 0)
	{
		RwLock.WriteUnlock();
	}
}

bool FCollectionRecursiveRwLock::PromoteInterruptible()
{
	FThreadLockDepths LockDepths(FPlatformTLS::GetTlsValue(TlsSlot));

	if (LockDepths.ThreadWriteDepth > 0 && LockDepths.ThreadReadDepth == 0)
	{
		// Already promoted.
		return true;
	}

	// Expecting this to be called from a thread with a read lock.
	checkf(LockDepths.ThreadReadDepth > 0, TEXT("Attempting to promote a read lock to a write lock on a collection container when the thread isn't holding a read lock."));

	// We cannot promote if we're not the topmost holder of the lock on this thread since we need to release the read lock and there might be another
	// thread trying to enter write lock.
	// 
	// Any code directly calling PromoteInterruptible is expecting to be pre-empted and will reconfirm its invariants and reacquire any pointers which may have been invalidated.
	// 
	// If there is another scope higher up on this thread holding a read lock, it is not expecting to be pre-empted and will not be prepared for its invariants to be broken or
	// its pointers to be invalidated.
	if (LockDepths.ThreadWriteDepth == 0 && LockDepths.ThreadReadDepth == 1)
	{
		LockDepths.ThreadWriteDepth = 1;
		LockDepths.ThreadReadDepth = 0;
		FPlatformTLS::SetTlsValue(TlsSlot, LockDepths.GetTlsSlotValue());

		RwLock.ReadUnlock();
		RwLock.WriteLock();
		return true;
	}

	return false;
}

// Base class for lock hierarchy. When used as a function parameter it means the called must hold at least a read lock
class FCollectionScopeLock
{
protected:
	UE_NODISCARD_CTOR explicit FCollectionScopeLock(FCollectionRecursiveRwLock& InLockObject, bool InWriteLock)
	: LockObject(InLockObject)
	, bWriteLock(InWriteLock)
	{
		if (InWriteLock)
		{
			LockObject.WriteLock();
		}
		else
		{
			LockObject.ReadLock();
		}
	}
	
	// Promote the lock from read to write, possibly being interrupted by another writer in between.
	// Returns false if the lock cannot be promoted, which can happen if the thread already holds a read
	// lock then reenters and tries to promote to a write lock.
	[[nodiscard]] bool PromoteInterruptible()
	{
		if (bWriteLock)
		{
			// Already promoted.
			return true;
		}

		if (LockObject.PromoteInterruptible())
		{
			bWriteLock = true;
		}

		return bWriteLock;
	}
	
	~FCollectionScopeLock()
	{
		if(bWriteLock)
		{
			LockObject.WriteUnlock();
		}
		else
		{
			LockObject.ReadUnlock();
		}
	}

	// Used for assertions to confirm that the correct kind of lock has been taken
	bool IsWriteLock()
	{
		return bWriteLock;
	}
	
private:
	UE_NONCOPYABLE(FCollectionScopeLock);
	FCollectionRecursiveRwLock& LockObject;
	bool bWriteLock = false;
};

// Scoped lock type used to hold lock and to tag methods which should at least hold a read lock 
class FCollectionScopeLock_Read : public FCollectionScopeLock
{
public:
	UE_NODISCARD_CTOR explicit FCollectionScopeLock_Read(FCollectionRecursiveRwLock& InLockObject)
	: FCollectionScopeLock(InLockObject, false)
	{
	}
};

// A lock on the collection container which begins in a read only state and can be promoted into a write lock with potential interruption in between 
class FCollectionScopeLock_RW : public FCollectionScopeLock
{
public:
	UE_NODISCARD_CTOR explicit FCollectionScopeLock_RW(FCollectionRecursiveRwLock& InLockObject, bool bWrite = false)
	: FCollectionScopeLock(InLockObject, bWrite)
	{
	}
	
	// Promoted the lock from read to write, possibly being interrupted by another writer in between
	using FCollectionScopeLock::PromoteInterruptible;
	// Used for assertions to confirm that the correct kind of lock has been taken
	using FCollectionScopeLock::IsWriteLock;
};

// Write lock on the collection container
class FCollectionScopeLock_Write : public FCollectionScopeLock_RW
{
public:
	UE_NODISCARD_CTOR explicit FCollectionScopeLock_Write(FCollectionRecursiveRwLock& InLockObject)
	: FCollectionScopeLock_RW(InLockObject, true)
	{
	}
};

/** Wraps up the lazy caching of the collection container */
class FCollectionContainerCache
{
public:
	FCollectionContainerCache(TMap<FCollectionNameType, TSharedRef<FCollection>>* InAvailableCollections);

	/** 
	 * Dirty the parts of the cache that need to change when a collection is added to our collection container.
	 * The collection container must be locked.
	 */
	void HandleCollectionAdded(FCollectionScopeLock_Write&);
	
	/** 
	 * Dirty the parts of the cache that need to change when a collection is removed from our collection container 
	 * The collection container must be locked.
	 */
	void HandleCollectionRemoved(FCollectionScopeLock_Write&);

	/** 
	 * Dirty the parts of the cache that need to change when a collection is modified 
	 * The collcetion container must be lockedl
	 */
	void HandleCollectionChanged(FCollectionScopeLock_Write&);

	/** 
	 * Update the given dirty parts of the cache based on which parts will be accessed while the given lock is held.
	 * A read/write lock will be promoted to a write lock if the cache must be updated.
	 * A write lock may also be passed as it extends the read/write lock.
	 * The calling thread may be interrupted by another write operation during the promotion operation.
	 * Therefore, caches should be updated as early as possible in order to prevent invalidation of state.
	 * 
	 * Returns false if the lock cannot be promoted preventing the cache from updating, which can happen if the
	 * thread already holds a read lock then reenters and tries to promote to a write lock.
	 * 
	 * This function is used rather than updating the caches in the Get* functions to prevent issues with pre-emption 
	 * on the lock upgrade deep into a method.
	 */
	bool UpdateCaches(FCollectionScopeLock_RW& InGuard, ECollectionCacheFlags Flags);

	/** 
	 * Access the CachedCollectionNamesFromGuids map, asserting that it is up-to-date.
	 * The collection container must be read-locked.
	 */
	const TMap<FGuid, FCollectionNameType>& GetCachedCollectionNamesFromGuids(FCollectionScopeLock&) const;

	/** 
	 * Access the CachedItems map, asserting that it is up-to-date.
	 * The collection container must be read-locked.
	 */
	const TArray<FObjectCollectionInfo>* FindCachedItem(FCollectionScopeLock&, const FCollectionItemPath& ItemPath) const;

	/**
	 * Returns the collections which hold one of ItemPaths, each collection once, asserting that the cache is up-to-date.
	 * The collection container must be read-locked.
	 */
	TArray<FObjectCollectionInfo> FindCachedItems(FCollectionScopeLock&, TConstArrayView<FCollectionItemPath> ItemPaths) const;

	/** Returns the paths of every object currently in the cache. */
	TArray<FSoftObjectPath> GetCachedObjectPaths(FCollectionScopeLock&) const;

	/** 
	 * Access the CachedHierarchy map, asserting that it is up-to-date.
	 * The collection container must be read-locked.
	 */
	const TMap<FGuid, TArray<FGuid>>& GetCachedHierarchy(FCollectionScopeLock&) const;

	/** 
	 * Access the CachedColors array, asserting that it is up-to-date 
	 * The collection container must be read-locked.
	 */
	const TArray<FLinearColor>& GetCachedColors(FCollectionScopeLock&) const;

	enum class ERecursiveWorkerFlowControl : uint8
	{
		Stop,
		Continue,
	};

	typedef TFunctionRef<ERecursiveWorkerFlowControl(const FCollectionNameType&, ECollectionRecursionFlags::Flag)> FRecursiveWorkerFunc;

	/** 
	 * Perform a recursive operation on the given collection and optionally its parents and children.
	 * The collection container must be read-locked and UpdateCaches must be called for names and hierarchy.
	 */
	void RecursionHelper_DoWork(FCollectionScopeLock&, const FCollectionNameType& InCollectionKey, const ECollectionRecursionFlags::Flags InRecursionMode, FRecursiveWorkerFunc InWorkerFunc) const;

private:
	static constexpr int32 NumPartitions = 64;

	/** Reference to the collections that are currently available in our owner collection container */
	TMap<FCollectionNameType, TSharedRef<FCollection>>* AvailableCollections;

	/** A map of collection GUIDs to their associated collection names */
	TMap<FGuid, FCollectionNameType> CachedCollectionNamesFromGuids_Internal;

	/** A partitioned map of item paths to their associated collection info - only items that are in collections will appear in here */
	TMap<FCollectionItemPath, TArray<FObjectCollectionInfo>> CachedItems_Internal[NumPartitions];

	/** A map of parent collection GUIDs to their child collection GUIDs - only collections that have children will appear in here */
	TMap<FGuid, TArray<FGuid>> CachedHierarchy_Internal;

	/** An array of all unique colors currently used by collections */
	TArray<FLinearColor> CachedColors_Internal;

	/** Which parts of the cache are dirty */
	ECollectionCacheFlags DirtyFlags = ECollectionCacheFlags::All;

	ERecursiveWorkerFlowControl RecursionHelper_DoWorkOnParents(FCollectionScopeLock&, const FCollectionNameType& InCollectionKey, FRecursiveWorkerFunc InWorkerFunc) const;
	ERecursiveWorkerFlowControl RecursionHelper_DoWorkOnChildren(FCollectionScopeLock&, const FCollectionNameType& InCollectionKey, FRecursiveWorkerFunc InWorkerFunc) const;
};

FCollectionContainerCache::FCollectionContainerCache(TMap<FCollectionNameType, TSharedRef<FCollection>>* InAvailableCollections)
	: AvailableCollections(InAvailableCollections)
{
}

void FCollectionContainerCache::HandleCollectionAdded(FCollectionScopeLock_Write&)
{
	DirtyFlags |= ECollectionCacheFlags::Names;
}

void FCollectionContainerCache::HandleCollectionRemoved(FCollectionScopeLock_Write&)
{
	DirtyFlags |= ECollectionCacheFlags::All;
}

void FCollectionContainerCache::HandleCollectionChanged(FCollectionScopeLock_Write&)
{
	DirtyFlags |= ECollectionCacheFlags::Objects | ECollectionCacheFlags::Hierarchy | ECollectionCacheFlags::Colors;
}

bool FCollectionContainerCache::UpdateCaches(FCollectionScopeLock_RW& InGuard, ECollectionCacheFlags ToUpdate)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCollectionContainerCache::UpdateCaches);

	// Updating objects or hierarchy requires name mapping
	if (EnumHasAnyFlags(ToUpdate, ECollectionCacheFlags::Hierarchy | ECollectionCacheFlags::Objects))
	{
		ToUpdate |= ECollectionCacheFlags::Names;
	}

	// Updating objects requires hierarchy
	if (EnumHasAnyFlags(ToUpdate, ECollectionCacheFlags::Objects))
	{
		ToUpdate |= ECollectionCacheFlags::Hierarchy;
	}

	if (EnumHasAnyFlags(DirtyFlags, ToUpdate))
	{
		if (!InGuard.PromoteInterruptible())
		{
			// We assume get operations that require updating the cache on a thread we've reentered are originating from Slate bindings,
			// as such using a stale cache should be ok since such operations should succeed again when Slate ticks after the stack unwinds.
			return false;
		}
	}

	if (!EnumHasAnyFlags(DirtyFlags, ToUpdate))
	{
		// Caches we care about were updated while we switched locks
		return true;
	}

	// Limit updates to what's dirty 
	ToUpdate = ToUpdate & DirtyFlags;
	const double CacheStartTime = FPlatformTime::Seconds();

	if (EnumHasAllFlags(ToUpdate, ECollectionCacheFlags::Names))
	{
		CachedCollectionNamesFromGuids_Internal.Reset();
		EnumRemoveFlags(DirtyFlags, ECollectionCacheFlags::Names);
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : *AvailableCollections)
		{
			const FCollectionNameType& CollectionKey = AvailableCollection.Key;
			const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

			CachedCollectionNamesFromGuids_Internal.Add(Collection->GetCollectionGuid(), CollectionKey);
		}
	}

	if (EnumHasAllFlags(ToUpdate, ECollectionCacheFlags::Hierarchy))
	{
		CachedHierarchy_Internal.Reset();
		EnumRemoveFlags(DirtyFlags, ECollectionCacheFlags::Hierarchy);
		const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = GetCachedCollectionNamesFromGuids(InGuard);

		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : *AvailableCollections)
		{
			const FCollectionNameType& CollectionKey = AvailableCollection.Key;
			const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

			// Make sure this is a known parent GUID before adding it to the map
			const FGuid& ParentCollectionGuid = Collection->GetParentCollectionGuid();
			if (CachedCollectionNamesFromGuids.Contains(ParentCollectionGuid))
			{
				TArray<FGuid>& CollectionChildren = CachedHierarchy_Internal.FindOrAdd(ParentCollectionGuid);
				CollectionChildren.AddUnique(Collection->GetCollectionGuid());
			}
		}
	}

	if (EnumHasAllFlags(ToUpdate, ECollectionCacheFlags::Objects))
	{
		for (auto& Partition : CachedItems_Internal)
		{
			Partition.Reset();
		}
		EnumRemoveFlags(DirtyFlags, ECollectionCacheFlags::Objects);

		TArray<const TPair<FCollectionNameType, TSharedRef<FCollection>>*> Collections;
		Collections.Reserve(AvailableCollections->Num());
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : *AvailableCollections)
		{
			Collections.Add(&AvailableCollection);
		}

		struct FHierarchyEntry
		{
			FCollectionNameType CollectionKey;
			ECollectionRecursionFlags::Flag Reason;
		};

		// Build hierarchies for each collection
		TArray<TArray<FHierarchyEntry, TInlineAllocator<8>>> AllHierarchyEntries;
		AllHierarchyEntries.SetNum(Collections.Num());
		for (int32 CollIdx = 0; CollIdx < Collections.Num(); ++CollIdx)
		{
			RecursionHelper_DoWork(InGuard, Collections[CollIdx]->Key, ECollectionRecursionFlags::All,
				[&AllHierarchyEntries, CollIdx](const FCollectionNameType& InCollectionKey, ECollectionRecursionFlags::Flag InReason) -> ERecursiveWorkerFlowControl
				{
					ECollectionRecursionFlags::Flag FlippedReason = InReason;
					switch (InReason)
					{
					case ECollectionRecursionFlags::Parents:
						FlippedReason = ECollectionRecursionFlags::Children;
						break;
					case ECollectionRecursionFlags::Children:
						FlippedReason = ECollectionRecursionFlags::Parents;
						break;
					default:
						break;
					}
					AllHierarchyEntries[CollIdx].Add({InCollectionKey, FlippedReason});
					return ERecursiveWorkerFlowControl::Continue;
				});
		}

		struct FHashedItem
		{
			const FCollectionItemPath* ItemPath;
			uint32 Hash;
		};

		// Flattened [collection][partition] grid of buckets.
		TArray<TArray<FHashedItem>> BucketedItems;
		BucketedItems.SetNum(Collections.Num() * NumPartitions);

		auto GetBucket = [&BucketedItems](int32 CollIdx, int32 BucketIdx) -> TArray<FHashedItem>&
		{
			return BucketedItems[CollIdx * NumPartitions + BucketIdx];
		};

		// Phase 1: hash every item once (in parallel) and scatter it into its
		// partition's bucket, so the build below neither re-hashes nor contends.
		ParallelFor(TEXT("CollectionCache_Scatter"), Collections.Num(), 1, [&](int32 CollIdx)
		{
			const TSet<FCollectionItemPath>& ItemsInCollection = Collections[CollIdx]->Value->GetItemSet();
			for (const FCollectionItemPath& ItemPath : ItemsInCollection)
			{
				const uint32 Hash = GetTypeHash(ItemPath);
				GetBucket(CollIdx, Hash % NumPartitions).Add({&ItemPath, Hash});
			}
		}, EParallelForFlags::Unbalanced);

		// Phase 2: build each partition from its own pre-scattered buckets.
		// Partitions are disjoint, so the threads never touch shared state.
		ParallelFor(TEXT("CollectionCache_BuildPartitions"), NumPartitions, 1, [&](int32 PartitionIdx)
		{
			TMap<FCollectionItemPath, TArray<FObjectCollectionInfo>>& PartitionMap = CachedItems_Internal[PartitionIdx];

			int32 PartitionItemCount = 0;
			for (int32 CollIdx = 0; CollIdx < Collections.Num(); ++CollIdx)
			{
				PartitionItemCount += GetBucket(CollIdx, PartitionIdx).Num();
			}
			PartitionMap.Reserve(PartitionItemCount);

			for (int32 CollIdx = 0; CollIdx < Collections.Num(); ++CollIdx)
			{
				const TArray<FHashedItem>& Items = GetBucket(CollIdx, PartitionIdx);
				if (Items.IsEmpty())
				{
					continue;
				}
				const TArray<FHierarchyEntry, TInlineAllocator<8>>& HierarchyEntries = AllHierarchyEntries[CollIdx];

				for (const FHashedItem& Item : Items)
				{
					TArray<FObjectCollectionInfo>& ObjectCollectionInfos =
						PartitionMap.FindOrAddByHash(Item.Hash, *Item.ItemPath);

					if (ObjectCollectionInfos.Num() == 0)
					{
						for (const FHierarchyEntry& Entry : HierarchyEntries)
						{
							ObjectCollectionInfos.Emplace(Entry.CollectionKey, Entry.Reason);
						}
					}
					else
					{
						for (const FHierarchyEntry& Entry : HierarchyEntries)
						{
							FObjectCollectionInfo* ObjectInfoPtr = ObjectCollectionInfos.FindByPredicate(
								[&Entry](const FObjectCollectionInfo& InCollectionInfo) { return InCollectionInfo.CollectionKey == Entry.CollectionKey; });
							if (ObjectInfoPtr)
							{
								ObjectInfoPtr->Reason |= Entry.Reason;
							}
							else
							{
								ObjectCollectionInfos.Emplace(Entry.CollectionKey, Entry.Reason);
							}
						}
					}
				}
			}
		}, EParallelForFlags::Unbalanced);
	}

	if (EnumHasAllFlags(ToUpdate, ECollectionCacheFlags::Colors))
	{
		CachedColors_Internal.Reset();
		EnumRemoveFlags(DirtyFlags, ECollectionCacheFlags::Colors);
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : *AvailableCollections)
		{
			const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

			if (const TOptional<FLinearColor> CollectionColor = Collection->GetCollectionColor())
			{
				CachedColors_Internal.Add(CollectionColor.GetValue());
			}
			// Deduplicate
			Algo::SortBy(CachedColors_Internal, [](FLinearColor Color) { return GetTypeHash(Color); });
			CachedColors_Internal.SetNum(Algo::Unique(CachedColors_Internal));
		}
	}

	UE_LOGF(LogCollectionManager, Verbose, "Rebuilt caches for %d collections in in %0.6f seconds", AvailableCollections->Num(), FPlatformTime::Seconds() - CacheStartTime);
	return true;
}

void FCollectionContainerCache::RecursionHelper_DoWork(FCollectionScopeLock& Guard,
	const FCollectionNameType& InCollectionKey,
	const ECollectionRecursionFlags::Flags InRecursionMode,
	FRecursiveWorkerFunc InWorkerFunc) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::RecursionWorker), TEXT("Collection cache must be updated with RecursionWorker flags before recursing through hierarchy."));

	if ((InRecursionMode & ECollectionRecursionFlags::Self) && InWorkerFunc(InCollectionKey, ECollectionRecursionFlags::Self) == ERecursiveWorkerFlowControl::Stop)
	{
		return;
	}

	if ((InRecursionMode & ECollectionRecursionFlags::Parents) && RecursionHelper_DoWorkOnParents(Guard, InCollectionKey, InWorkerFunc) == ERecursiveWorkerFlowControl::Stop)
	{
		return;
	}

	if ((InRecursionMode & ECollectionRecursionFlags::Children) && RecursionHelper_DoWorkOnChildren(Guard, InCollectionKey, InWorkerFunc) == ERecursiveWorkerFlowControl::Stop)
	{
		return;
	}
}

FCollectionContainerCache::ERecursiveWorkerFlowControl FCollectionContainerCache::RecursionHelper_DoWorkOnParents(
	FCollectionScopeLock& Guard, const FCollectionNameType& InCollectionKey, FRecursiveWorkerFunc InWorkerFunc) const
{
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections->Find(InCollectionKey);
	if (CollectionRefPtr)
	{
		const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = GetCachedCollectionNamesFromGuids(Guard);

		const FCollectionNameType* const ParentCollectionKeyPtr = CachedCollectionNamesFromGuids.Find((*CollectionRefPtr)->GetParentCollectionGuid());
		if (ParentCollectionKeyPtr)
		{
			if (InWorkerFunc(*ParentCollectionKeyPtr, ECollectionRecursionFlags::Parents) == ERecursiveWorkerFlowControl::Stop || RecursionHelper_DoWorkOnParents(Guard, *ParentCollectionKeyPtr, InWorkerFunc) == ERecursiveWorkerFlowControl::Stop)
			{
				return ERecursiveWorkerFlowControl::Stop;
			}
		}
	}

	return ERecursiveWorkerFlowControl::Continue;
}

FCollectionContainerCache::ERecursiveWorkerFlowControl FCollectionContainerCache::RecursionHelper_DoWorkOnChildren(
	FCollectionScopeLock& Guard, const FCollectionNameType& InCollectionKey, FRecursiveWorkerFunc InWorkerFunc) const
{
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections->Find(InCollectionKey);
	if (CollectionRefPtr)
	{
		const TMap<FGuid, TArray<FGuid>>& CachedHierarchy = GetCachedHierarchy(Guard);

		const TArray<FGuid>* const ChildCollectionGuids = CachedHierarchy.Find((*CollectionRefPtr)->GetCollectionGuid());
		if (ChildCollectionGuids)
		{
			for (const FGuid& ChildCollectionGuid : *ChildCollectionGuids)
			{
				const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = GetCachedCollectionNamesFromGuids(Guard);

				const FCollectionNameType* const ChildCollectionKeyPtr = CachedCollectionNamesFromGuids.Find(ChildCollectionGuid);
				if (ChildCollectionKeyPtr)
				{
					if (InWorkerFunc(*ChildCollectionKeyPtr, ECollectionRecursionFlags::Children) == ERecursiveWorkerFlowControl::Stop || RecursionHelper_DoWorkOnChildren(Guard, *ChildCollectionKeyPtr, InWorkerFunc) == ERecursiveWorkerFlowControl::Stop)
					{
						return ERecursiveWorkerFlowControl::Stop;
					}
				}
			}
		}
	}

	return ERecursiveWorkerFlowControl::Continue;
}

const TMap<FGuid, FCollectionNameType>& FCollectionContainerCache::GetCachedCollectionNamesFromGuids(FCollectionScopeLock&) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::Names), TEXT("Accessed guid->name map without updating cache"));
	return CachedCollectionNamesFromGuids_Internal;
}

const TArray<FObjectCollectionInfo>* FCollectionContainerCache::FindCachedItem(FCollectionScopeLock&, const FCollectionItemPath& ItemPath) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::Objects), TEXT("Accessed object->collection map without updating cache"));
	const uint32 Hash = GetTypeHash(ItemPath);
	return CachedItems_Internal[Hash % NumPartitions].FindByHash(Hash, ItemPath);
}

TArray<FObjectCollectionInfo> FCollectionContainerCache::FindCachedItems(FCollectionScopeLock& InGuard, TConstArrayView<FCollectionItemPath> ItemPaths) const
{
	TArray<FObjectCollectionInfo> ObjectCollectionInfos;
	for (const FCollectionItemPath& ItemPath : ItemPaths)
	{
		const TArray<FObjectCollectionInfo>* ItemInfosPtr = FindCachedItem(InGuard, ItemPath);
		if (!ItemInfosPtr)
		{
			continue;
		}
		if (ObjectCollectionInfos.IsEmpty())
		{
			// The cache holds each collection once per item, so only the infos of a later item need a merge
			// One asset has an object path and a Verse path, so a call merges once, over the collections of that asset only
			ObjectCollectionInfos = *ItemInfosPtr;
			continue;
		}
		for (const FObjectCollectionInfo& ItemInfo : *ItemInfosPtr)
		{
			FObjectCollectionInfo* FoundInfoPtr = ObjectCollectionInfos.FindByPredicate([&ItemInfo](const FObjectCollectionInfo& InCollectionInfo)
			{
				return InCollectionInfo.CollectionKey == ItemInfo.CollectionKey;
			});
			if (FoundInfoPtr)
			{
				FoundInfoPtr->Reason |= ItemInfo.Reason;
			}
			else
			{
				ObjectCollectionInfos.Add(ItemInfo);
			}
		}
	}
	return ObjectCollectionInfos;
}

TArray<FSoftObjectPath> FCollectionContainerCache::GetCachedObjectPaths(FCollectionScopeLock&) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::Objects), TEXT("Accessed object->collection map without updating cache"));

	int32 NumObjects = 0;
	for (const TMap<FCollectionItemPath, TArray<FObjectCollectionInfo>>& Partition : CachedItems_Internal)
	{
		NumObjects += Partition.Num();
	}

	TArray<FSoftObjectPath> ObjectPaths;
	ObjectPaths.Reserve(NumObjects);
	for (const TMap<FCollectionItemPath, TArray<FObjectCollectionInfo>>& Partition : CachedItems_Internal)
	{
		for (const TPair<FCollectionItemPath, TArray<FObjectCollectionInfo>>& Pair : Partition)
		{
			if (const FSoftObjectPath* ObjectPath = Pair.Key.GetObjectPath())
			{
				ObjectPaths.Add(*ObjectPath);
			}
		}
	}
	return ObjectPaths;
}

const TMap<FGuid, TArray<FGuid>>& FCollectionContainerCache::GetCachedHierarchy(FCollectionScopeLock&) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::Hierarchy), TEXT("Accessed collection hierarchy map without updating cache"));
	return CachedHierarchy_Internal;
}

const TArray<FLinearColor>& FCollectionContainerCache::GetCachedColors(FCollectionScopeLock&) const
{
	checkf(!EnumHasAnyFlags(DirtyFlags, ECollectionCacheFlags::Colors), TEXT("Accessed collection colors without updating cache"));
	return CachedColors_Internal;
}

FStringView FCollectionContainer::CollectionExtension = TEXTVIEW("collection");

FCollectionContainer::FCollectionContainer(FCollectionManager& InCollectionManager, const TSharedRef<ICollectionSource>& InCollectionSource)
	: CollectionManager(&InCollectionManager)
	, CollectionSource(InCollectionSource)
	, ReadOnlyFlags(0)
	, bIsHidden(false)
	, CollectionCache(MakePimpl<FCollectionContainerCache>(&AvailableCollections))
{
	LoadCollections();

	// Watch for changes that may happen outside of the collection container
	for (int32 CacheIdx = 0; CacheIdx < ECollectionShareType::CST_All; ++CacheIdx)
	{
		const FString& CollectionFolder = CollectionSource->GetCollectionFolder(static_cast<ECollectionShareType::Type>(CacheIdx));

		if (CollectionFolder.IsEmpty())
		{
			continue;
		}

		// Make sure the folder we want to watch exists on disk
		if (!IFileManager::Get().MakeDirectory(*CollectionFolder, true))
		{
			continue;
		}

		DirectoryWatcher::FFileCacheConfig FileCacheConfig(FPaths::ConvertRelativePathToFull(CollectionFolder), FString());
		FileCacheConfig.DetectMoves(false);
		FileCacheConfig.RequireFileHashes(false);

		CollectionFileCaches[CacheIdx] = MakeShareable(new DirectoryWatcher::FFileCache(FileCacheConfig));
	}

	// The first tick finds the assets of the Verse path items loaded here
	RequestVersePathAssetsSync();
}

FCollectionContainer::~FCollectionContainer() = default;

bool FCollectionContainer::IsReadOnly(ECollectionShareType::Type ShareType) const
{
	FCollectionScopeLock_Read Guard(Lock);

	return IsReadOnly(Guard, ShareType);
}

void FCollectionContainer::SetReadOnly(ECollectionShareType::Type ShareType, bool bReadOnly)
{
	check(ShareType <= ECollectionShareType::CST_All);

	FCollectionScopeLock_Write Guard(Lock);

	const uint8 ReadOnlyMask = GetReadOnlyMask(ShareType);
	if (bReadOnly)
	{
		ReadOnlyFlags |= ReadOnlyMask;
	}
	else
	{
		ReadOnlyFlags &= ~ReadOnlyMask;
	}
}

bool FCollectionContainer::IsHidden() const
{
	FCollectionScopeLock_Read Guard(Lock);
	return bIsHidden;
}

void FCollectionContainer::SetHidden(bool bHidden)
{
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (bIsHidden == bHidden)
		{
			return;
		}

		bIsHidden = bHidden;
	}

	IsHiddenChangedEvent.Broadcast(*this, bHidden);
}

bool FCollectionContainer::HasCollections() const
{
	FCollectionScopeLock_Read Guard(Lock);
	return AvailableCollections.Num() > 0;
}

void FCollectionContainer::GetCollections(TArray<FCollectionNameType>& OutCollections) const
{
	FCollectionScopeLock_Read Guard(Lock);
	OutCollections.Reserve(AvailableCollections.Num());
	for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
	{
		const FCollectionNameType& CollectionKey = AvailableCollection.Key;
		OutCollections.Add(CollectionKey);
	}
}

void FCollectionContainer::GetCollections(FName CollectionName, TArray<FCollectionNameType>& OutCollections) const
{
	FCollectionScopeLock_Read Guard(Lock);
	for (int32 CacheIdx = 0; CacheIdx < ECollectionShareType::CST_All; ++CacheIdx)
	{
		if (AvailableCollections.Contains(FCollectionNameType(CollectionName, ECollectionShareType::Type(CacheIdx))))
		{
			OutCollections.Add(FCollectionNameType(CollectionName, ECollectionShareType::Type(CacheIdx)));
		}
	}
}

void FCollectionContainer::GetCollectionNames(ECollectionShareType::Type ShareType, TArray<FName>& CollectionNames) const
{
	FCollectionScopeLock_Read Guard(Lock);
	for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
	{
		const FCollectionNameType& CollectionKey = AvailableCollection.Key;
		if (ShareType == ECollectionShareType::CST_All || ShareType == CollectionKey.Type)
		{
			CollectionNames.AddUnique(CollectionKey.Name);
		}
	}
}

void FCollectionContainer::GetRootCollections(TArray<FCollectionNameType>& OutCollections) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names);
	const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);

	OutCollections.Reserve(AvailableCollections.Num());
	for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
	{
		const FCollectionNameType& CollectionKey = AvailableCollection.Key;
		const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

		// A root collection either has no parent GUID, or a parent GUID that cannot currently be found - the check below handles both
		if (!CachedCollectionNamesFromGuids.Contains(Collection->GetParentCollectionGuid()))
		{
			OutCollections.Add(CollectionKey);
		}
	}
}

void FCollectionContainer::GetRootCollectionNames(ECollectionShareType::Type ShareType, TArray<FName>& CollectionNames) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names);
	const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);

	for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
	{
		const FCollectionNameType& CollectionKey = AvailableCollection.Key;
		const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

		if (ShareType == ECollectionShareType::CST_All || ShareType == CollectionKey.Type)
		{
			// A root collection either has no parent GUID, or a parent GUID that cannot currently be found - the check below handles both
			if (!CachedCollectionNamesFromGuids.Contains(Collection->GetParentCollectionGuid()))
			{
				CollectionNames.AddUnique(CollectionKey.Name);
			}
		}
	}
}

void FCollectionContainer::GetChildCollections(FName CollectionName, ECollectionShareType::Type ShareType, TArray<FCollectionNameType>& OutCollections) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names | ECollectionCacheFlags::Hierarchy);

	const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);
	const TMap<FGuid, TArray<FGuid>>& CachedHierarchy = CollectionCache->GetCachedHierarchy(Guard);

	const int32 Start = ShareType == ECollectionShareType::CST_All ? 0 : int32(ShareType);
	const int32 End = ShareType == ECollectionShareType::CST_All ? int32(ECollectionShareType::CST_All) : int32(ShareType) + 1;

	for (int32 CacheIdx = Start; CacheIdx < End; ++CacheIdx)
	{
		FCollectionNameType CollectionKey{ CollectionName, ECollectionShareType::Type(CacheIdx) };
		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			continue;
		}

		const TArray<FGuid>* ChildCollectionGuids = CachedHierarchy.Find((*CollectionRefPtr)->GetCollectionGuid());
		if (!ChildCollectionGuids)
		{
			continue;
		}

		for (const FGuid& ChildCollectionGuid : *ChildCollectionGuids)
		{
			const FCollectionNameType* const ChildCollectionKeyPtr = CachedCollectionNamesFromGuids.Find(ChildCollectionGuid);
			if (ChildCollectionKeyPtr)
			{
				OutCollections.Add(*ChildCollectionKeyPtr);
			}
		}
	};
}

void FCollectionContainer::GetChildCollectionNames(FName CollectionName, ECollectionShareType::Type ShareType, ECollectionShareType::Type ChildShareType, TArray<FName>& CollectionNames) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names | ECollectionCacheFlags::Hierarchy);
	const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);
	const TMap<FGuid, TArray<FGuid>>& CachedHierarchy = CollectionCache->GetCachedHierarchy(Guard);

	const int32 Start = ShareType == ECollectionShareType::CST_All ? 0 : int32(ShareType);
	const int32 End = ShareType == ECollectionShareType::CST_All ? int32(ECollectionShareType::CST_All) : int32(ShareType) + 1;

	for (int32 CacheIdx = Start; CacheIdx < End; ++CacheIdx)
	{
		FCollectionNameType CollectionKey{ CollectionName, ECollectionShareType::Type(CacheIdx) };
		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			continue;
		}

		const TArray<FGuid>* ChildCollectionGuids = CachedHierarchy.Find((*CollectionRefPtr)->GetCollectionGuid());
		if (!ChildCollectionGuids)
		{
			continue;
		}

		for (const FGuid& ChildCollectionGuid : *ChildCollectionGuids)
		{
			const FCollectionNameType* const ChildCollectionKeyPtr = CachedCollectionNamesFromGuids.Find(ChildCollectionGuid);
			if (ChildCollectionKeyPtr && (ChildShareType == ECollectionShareType::CST_All || ChildShareType == ChildCollectionKeyPtr->Type))
			{
				CollectionNames.AddUnique(ChildCollectionKeyPtr->Name);
			}
		}
	};
}

TOptional<FCollectionNameType> FCollectionContainer::GetParentCollection(FName CollectionName, ECollectionShareType::Type ShareType) const
{
	FCollectionScopeLock_RW Guard(Lock);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(FCollectionNameType(CollectionName, ShareType));
	if (!CollectionRefPtr)
	{
		return TOptional<FCollectionNameType>();
	}

	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names);
	const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);
	const FCollectionNameType* const ParentCollectionKeyPtr = CachedCollectionNamesFromGuids.Find((*CollectionRefPtr)->GetParentCollectionGuid());
	if (ParentCollectionKeyPtr)
	{
		return *ParentCollectionKeyPtr;
	}
	return TOptional<FCollectionNameType>();
}

bool FCollectionContainer::CollectionExists(FName CollectionName, ECollectionShareType::Type ShareType) const
{
	FCollectionScopeLock_Read Guard(Lock);
	return CollectionExists_Locked(Guard, CollectionName, ShareType);
}

bool FCollectionContainer::CollectionExists_Locked(FCollectionScopeLock&, FName CollectionName, ECollectionShareType::Type ShareType) const
{
	if (ShareType == ECollectionShareType::CST_All)
	{
		// Asked to check all share types...
		for (int32 CacheIdx = 0; CacheIdx < ECollectionShareType::CST_All; ++CacheIdx)
		{
			if (AvailableCollections.Contains(FCollectionNameType(CollectionName, ECollectionShareType::Type(CacheIdx))))
			{
				// Collection exists in at least one cache
				return true;
			}
		}

		// Collection not found in any cache
		return false;
	}
	else
	{
		return AvailableCollections.Contains(FCollectionNameType(CollectionName, ShareType));
	}
}

bool FCollectionContainer::GetAssetsInCollection(FName CollectionName, ECollectionShareType::Type ShareType, TArray<FSoftObjectPath>& AssetsPaths, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
	TArray<FCollectionItemPath> ItemPaths;
	const bool bFoundAssets = GetItemsInCollection(Guard, CollectionName, ShareType, ItemPaths, RecursionMode);
	TArray<FSoftObjectPath> ObjectPaths;
	AppendObjectPaths(Guard, ItemPaths, ObjectPaths);
	AssetsPaths.Reserve(AssetsPaths.Num() + ObjectPaths.Num());
	for (FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		if (!ObjectPath.GetLongPackageName().StartsWith(TEXT("/Script/")))
		{
			AssetsPaths.Add(MoveTemp(ObjectPath));
		}
	}
	return bFoundAssets;
}

bool FCollectionContainer::GetClassesInCollection(FName CollectionName, ECollectionShareType::Type ShareType, TArray<FTopLevelAssetPath>& ClassPaths, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
	TArray<FCollectionItemPath> ItemPaths;
	const bool bFoundClasses = GetItemsInCollection(Guard, CollectionName, ShareType, ItemPaths, RecursionMode);
	TArray<FSoftObjectPath> ObjectPaths;
	AppendObjectPaths(Guard, ItemPaths, ObjectPaths);
	for (const FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		if (ObjectPath.GetLongPackageName().StartsWith(TEXT("/Script/")))
		{
			ClassPaths.Add(ObjectPath.GetAssetPath());
		}
	}
	return bFoundClasses;
}

bool FCollectionContainer::GetObjectsInCollection(FName CollectionName, ECollectionShareType::Type ShareType, TArray<FSoftObjectPath>& ObjectPaths, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
	TArray<FCollectionItemPath> ItemPaths;
	const bool bFoundObjects = GetItemsInCollection(Guard, CollectionName, ShareType, ItemPaths, RecursionMode);
	AppendObjectPaths(Guard, ItemPaths, ObjectPaths);
	return bFoundObjects;
}

bool FCollectionContainer::GetVersePathsInCollection(FName CollectionName, ECollectionShareType::Type ShareType, TArray<UE::Core::FVersePath>& OutVersePaths, ECollectionRecursionFlags::Flags RecursionMode) const
{
	check(IsInGameThread());
	TArray<FCollectionItemPath> ItemPaths;
	bool bFoundItems = false;
	{
		FCollectionScopeLock_RW Guard(Lock);
		CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
		bFoundItems = GetItemsInCollection(Guard, CollectionName, ShareType, ItemPaths, RecursionMode);
	}
	// ResolveVersePath asks the asset registry, which has its own lock, so it runs after the container lock
	TSet<UE::Core::FVersePath> AddedVersePaths;
	for (const FCollectionItemPath& ItemPath : ItemPaths)
	{
		TOptional<UE::Core::FVersePath> VersePath = ItemPath.ResolveVersePath();
		if (!VersePath.IsSet())
		{
			continue;
		}
		// The object path and the Verse path of one asset give the same Verse path
		bool bIsAlreadyAdded = false;
		AddedVersePaths.Add(VersePath.GetValue(), &bIsAlreadyAdded);
		if (!bIsAlreadyAdded)
		{
			OutVersePaths.Add(MoveTemp(VersePath.GetValue()));
		}
	}
	return bFoundItems;
}

void FCollectionContainer::AppendObjectPaths(FCollectionScopeLock& InGuard, TConstArrayView<FCollectionItemPath> ItemPaths, TArray<FSoftObjectPath>& OutObjectPaths) const
{
	const int32 FirstNewIndex = OutObjectPaths.Num();
	bool bHasVersePaths = false;
	for (const FCollectionItemPath& ItemPath : ItemPaths)
	{
		if (const FSoftObjectPath* ObjectPath = ItemPath.GetObjectPath())
		{
			OutObjectPaths.Add(*ObjectPath);
		}
		else
		{
			bHasVersePaths = true;
		}
	}
	if (!bHasVersePaths)
	{
		return;
	}
	// A collection can hold an asset by its object path and its Verse path
	TSet<FSoftObjectPath> HeldObjectPaths(MakeArrayView(OutObjectPaths).RightChop(FirstNewIndex));
	for (const FCollectionItemPath& ItemPath : ItemPaths)
	{
		// Reads the cache instead of ResolveObjectPaths, as this function runs on any thread and ResolveObjectPaths on the game thread only
		// The tick of the collection manager fills the cache, so a commandlet, which does not tick, gets no asset here
		const FSoftObjectPath* ObjectPath = CachedVersePathAssets.Find(ItemPath);
		if (!ObjectPath)
		{
			continue;
		}
		bool bIsHeld = false;
		HeldObjectPaths.Add(*ObjectPath, &bIsHeld);
		if (!bIsHeld)
		{
			OutObjectPaths.Add(*ObjectPath);
		}
	}
}

TArray<FCollectionItemPath, TInlineAllocator<2>> FCollectionContainer::FindItemPathsOfSameAsset(FCollectionScopeLock& InGuard, const FCollectionItemPath& ItemPath) const
{
	TArray<FCollectionItemPath, TInlineAllocator<2>> ItemPaths;
	ItemPaths.Add(ItemPath);
	if (const FSoftObjectPath* ObjectPath = ItemPath.GetObjectPath())
	{
		CachedAssetVersePathItems.MultiFind(*ObjectPath, ItemPaths);
	}
	else if (const FSoftObjectPath* AssetPath = CachedVersePathAssets.Find(ItemPath))
	{
		ItemPaths.Emplace(*AssetPath);
	}
	return ItemPaths;
}

void FCollectionContainer::UpdateVersePathAssets(TConstArrayView<FCollectionItemPath> InVersePathItems)
{
	check(IsInGameThread());
	if (InVersePathItems.IsEmpty())
	{
		return;
	}
	// The search of the Verse classes finds the asset of a Verse path for one of its copies only, so each item is looked up once
	const TArray<FCollectionItemPath> VersePathItems = TSet<FCollectionItemPath>(InVersePathItems).Array();

	// ResolveObjectPaths asks the asset registry, which has its own lock, so it runs before the container lock
	SetVersePathAssets(VersePathItems, FCollectionItemPath::ResolveObjectPaths(VersePathItems));
}

void FCollectionContainer::ClearVersePathAssets(TConstArrayView<FAssetData> RemovedAssets)
{
	// The game thread writes the caches, so it reads them here with no lock
	check(IsInGameThread());
	TArray<FCollectionItemPath> VersePathItems;
	for (const FAssetData& RemovedAsset : RemovedAssets)
	{
		CachedAssetVersePathItems.MultiFind(RemovedAsset.GetSoftObjectPath(), VersePathItems);
	}
	if (VersePathItems.IsEmpty())
	{
		return;
	}
	// RemoveVersePathItemsOfDeletedAssets looks up another asset at the Verse path of each held item after this call, with the deleted assets skipped, so a pending lookup goes
	for (const FCollectionItemPath& VersePathItem : VersePathItems)
	{
		VersePathItemsToUpdate.Remove(VersePathItem);
	}
	TArray<FSoftObjectPath> NoObjectPaths;
	NoObjectPaths.SetNum(VersePathItems.Num());
	SetVersePathAssets(VersePathItems, NoObjectPaths);
}

void FCollectionContainer::RemoveVersePathItemsOfDeletedAssets(TConstArrayView<FAssetData> RemovedAssets)
{
	check(IsInGameThread());
	TMap<FCollectionItemPath, TArray<FSoftObjectPath>> DeletedObjectPathsByItem;
	for (const FAssetData& RemovedAsset : RemovedAssets)
	{
		// A redirector is not the asset of a Verse path item: the rename which made it already moved the item to the new Verse path.
		// A plugin unmount removes the mount point of the plugin before the asset registry removes its assets, which still exist on disk.
		// A migration deletes its temporary packages only when no package of the project has their name, so the item of such a package has no asset left already
		const FNameBuilder PackageName(RemovedAsset.PackageName);
		if (RemovedAsset.IsRedirector() || !FPackageName::IsValidLongPackageName(PackageName, /*bIncludeReadOnlyRoots=*/ true))
		{
			continue;
		}
		// The asset data holds the Verse path of a Verse class, which comes from its fields and not from its object path
		UE::Core::FVersePath VersePath = RemovedAsset.GetVersePath();
		if (VersePath.IsValid())
		{
			DeletedObjectPathsByItem.FindOrAdd(FCollectionItemPath(MoveTemp(VersePath))).Add(RemovedAsset.GetSoftObjectPath());
		}
	}
	if (DeletedObjectPathsByItem.IsEmpty())
	{
		return;
	}
	// A gather of the asset registry, at startup or after a plugin mount, can still miss another asset at the same Verse path.
	// So the lookup waits for the end of the gather
	if (IAssetRegistry::GetChecked().IsGathering())
	{
		for (const TPair<FCollectionItemPath, TArray<FSoftObjectPath>>& DeletedItem : DeletedObjectPathsByItem)
		{
			for (const FSoftObjectPath& DeletedObjectPath : DeletedItem.Value)
			{
				VersePathItemsOfAssetsDeletedDuringGather.Add(DeletedObjectPath, DeletedItem.Key);
			}
		}
		return;
	}
	RemoveVersePathItemsWithNoAssetLeft(MoveTemp(DeletedObjectPathsByItem));
}

void FCollectionContainer::KeepVersePathItemsOfAddedAssets(TConstArrayView<FAssetData> AddedAssets)
{
	check(IsInGameThread());
	// The first scan of the asset registry reports every asset, so the loop runs only while a delete waits for the end of a gather
	if (!VersePathItemsOfAssetsDeletedDuringGather.IsEmpty())
	{
		for (const FAssetData& AddedAsset : AddedAssets)
		{
			VersePathItemsOfAssetsDeletedDuringGather.Remove(AddedAsset.GetSoftObjectPath());
		}
	}
}

void FCollectionContainer::RemoveVersePathItemsOfAssetsDeletedDuringGather()
{
	check(IsInGameThread());
	TMap<FCollectionItemPath, TArray<FSoftObjectPath>> DeletedObjectPathsByItem;
	for (const TPair<FSoftObjectPath, FCollectionItemPath>& DeletedAsset : VersePathItemsOfAssetsDeletedDuringGather)
	{
		DeletedObjectPathsByItem.FindOrAdd(DeletedAsset.Value).Add(DeletedAsset.Key);
	}
	VersePathItemsOfAssetsDeletedDuringGather.Reset();
	RemoveVersePathItemsWithNoAssetLeft(MoveTemp(DeletedObjectPathsByItem));
}

void FCollectionContainer::RemoveVersePathItemsWithNoAssetLeft(TMap<FCollectionItemPath, TArray<FSoftObjectPath>> DeletedObjectPathsByItem)
{
	check(IsInGameThread());
	{
		FCollectionScopeLock_Read Guard(Lock);
		for (TMap<FCollectionItemPath, TArray<FSoftObjectPath>>::TIterator It = DeletedObjectPathsByItem.CreateIterator(); It; ++It)
		{
			// The lookup below scans the asset registry, so it covers only the Verse path items held by a collection, as a sync can delete many assets
			const bool bIsHeld = Algo::AnyOf(AvailableCollections, [&It](const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection)
			{
				return AvailableCollection.Value->IsItemInCollection(It.Key());
			});
			// An item whose cache holds an asset which is not deleted keeps that asset with no lookup, as RequestVersePathAssetsUpdate keeps the asset of an item until that asset changes
			const FSoftObjectPath* CachedObjectPath = CachedVersePathAssets.Find(It.Key());
			const bool bHasCachedAssetLeft = CachedObjectPath && !It.Value().Contains(*CachedObjectPath);
			if (!bIsHeld || bHasCachedAssetLeft)
			{
				It.RemoveCurrent();
			}
		}
	}
	if (DeletedObjectPathsByItem.IsEmpty())
	{
		return;
	}

	// Two plugins can mount assets at one Verse path, and a Verse path item does not say which asset it holds.
	// So the item stays while an asset is left at its Verse path, and the cache takes that asset in place of the deleted one.
	// ResolveObjectPaths asks the asset registry, which has its own lock, so it runs before the container lock
	TArray<FCollectionItemPath> DeletedItems;
	DeletedObjectPathsByItem.GenerateKeyArray(DeletedItems);
	TSet<FSoftObjectPath> DeletedObjectPaths;
	for (const TPair<FCollectionItemPath, TArray<FSoftObjectPath>>& DeletedItem : DeletedObjectPathsByItem)
	{
		DeletedObjectPaths.Append(DeletedItem.Value);
	}
	const TArray<FSoftObjectPath> LeftObjectPaths = FCollectionItemPath::ResolveObjectPaths(DeletedItems, DeletedObjectPaths);
	TArray<FCollectionItemPath> KeptItems;
	TArray<FSoftObjectPath> KeptObjectPaths;
	for (int32 ItemIndex = 0; ItemIndex < DeletedItems.Num(); ++ItemIndex)
	{
		if (!LeftObjectPaths[ItemIndex].IsNull())
		{
			KeptItems.Add(DeletedItems[ItemIndex]);
			KeptObjectPaths.Add(LeftObjectPaths[ItemIndex]);
			DeletedObjectPathsByItem.Remove(DeletedItems[ItemIndex]);
		}
	}
	if (!KeptItems.IsEmpty())
	{
		SetVersePathAssets(KeptItems, KeptObjectPaths);
	}
	if (DeletedObjectPathsByItem.IsEmpty())
	{
		return;
	}

	TArray<TPair<FCollectionNameType, TArray<FSoftObjectPath>>> UpdatedCollections;
	{
		FCollectionScopeLock_Write Guard(Lock);
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
		{
			TArray<FSoftObjectPath> RemovedObjectPaths;
			for (const TPair<FCollectionItemPath, TArray<FSoftObjectPath>>& DeletedItem : DeletedObjectPathsByItem)
			{
				if (AvailableCollection.Value->RemoveItemFromCollection(DeletedItem.Key))
				{
					RemovedObjectPaths.Append(DeletedItem.Value);
				}
			}
			if (!RemovedObjectPaths.IsEmpty())
			{
				UpdatedCollections.Emplace(AvailableCollection.Key, MoveTemp(RemovedObjectPaths));
			}
		}
		if (UpdatedCollections.Num() > 0)
		{
			CollectionCache->HandleCollectionChanged(Guard);
			// The sync drops the Verse path items which no other collection holds
			RequestVersePathAssetsSync();
		}
	}

	for (const TPair<FCollectionNameType, TArray<FSoftObjectPath>>& UpdatedCollection : UpdatedCollections)
	{
		AssetsRemovedFromCollectionDelegate.Broadcast(*this, UpdatedCollection.Key, UpdatedCollection.Value);
	}
}

void FCollectionContainer::SetVersePathAssets(TConstArrayView<FCollectionItemPath> VersePathItems, TConstArrayView<FSoftObjectPath> ObjectPaths)
{
	check(IsInGameThread());
	check(VersePathItems.Num() == ObjectPaths.Num());
	TArray<FCollectionNameType> ChangedCollections;
	{
		FCollectionScopeLock_Write Guard(Lock);
		TSet<FCollectionItemPath> ChangedItems;
		for (int32 ItemIndex = 0; ItemIndex < VersePathItems.Num(); ++ItemIndex)
		{
			const FCollectionItemPath& VersePathItem = VersePathItems[ItemIndex];
			const FSoftObjectPath& NewObjectPath = ObjectPaths[ItemIndex];
			FSoftObjectPath OldObjectPath;
			if (CachedVersePathAssets.RemoveAndCopyValue(VersePathItem, OldObjectPath))
			{
				CachedAssetVersePathItems.Remove(OldObjectPath, VersePathItem);
			}
			CachedVersePathItemsWithNoAsset.Remove(VersePathItem);
			if (NewObjectPath.IsNull())
			{
				CachedVersePathItemsWithNoAsset.Add(VersePathItem);
			}
			else
			{
				CachedVersePathAssets.Add(VersePathItem, NewObjectPath);
				CachedAssetVersePathItems.Add(NewObjectPath, VersePathItem);
			}
			if (NewObjectPath != OldObjectPath)
			{
				ChangedItems.Add(VersePathItem);
			}
		}

		// Each collection with a new asset at one of its Verse path items gets an update event
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
		{
			if (Algo::AnyOf(AvailableCollection.Value->GetVersePathItemSet(), [&ChangedItems](const FCollectionItemPath& VersePathItem) { return ChangedItems.Contains(VersePathItem); }))
			{
				ChangedCollections.Add(AvailableCollection.Key);
			}
		}
	}

	for (const FCollectionNameType& ChangedCollection : ChangedCollections)
	{
		CollectionUpdatedEvent.Broadcast(*this, ChangedCollection);
	}
}

void FCollectionContainer::SyncVersePathAssetsWithCollections()
{
	check(IsInGameThread());
	TArray<FCollectionItemPath> NewVersePathItems;
	{
		FCollectionScopeLock_Write Guard(Lock);
		TSet<FCollectionItemPath> HeldVersePathItems;
		for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
		{
			HeldVersePathItems.Append(AvailableCollection.Value->GetVersePathItemSet());
		}
		for (TMap<FCollectionItemPath, FSoftObjectPath>::TIterator It = CachedVersePathAssets.CreateIterator(); It; ++It)
		{
			if (!HeldVersePathItems.Contains(It.Key()))
			{
				CachedAssetVersePathItems.Remove(It.Value(), It.Key());
				It.RemoveCurrent();
			}
		}
		for (TSet<FCollectionItemPath>::TIterator It = CachedVersePathItemsWithNoAsset.CreateIterator(); It; ++It)
		{
			if (!HeldVersePathItems.Contains(*It))
			{
				It.RemoveCurrent();
			}
		}
		for (const FCollectionItemPath& HeldVersePathItem : HeldVersePathItems)
		{
			if (!CachedVersePathAssets.Contains(HeldVersePathItem) && !CachedVersePathItemsWithNoAsset.Contains(HeldVersePathItem))
			{
				NewVersePathItems.Add(HeldVersePathItem);
			}
		}
	}
	UpdateVersePathAssets(NewVersePathItems);
}

void FCollectionContainer::RequestVersePathAssetsSync()
{
	bVersePathAssetsSyncRequested = true;
}

void FCollectionContainer::RequestVersePathAssetsUpdate(const FAssetData& ChangedAsset, const FSoftObjectPath& OldObjectPath)
{
	// The game thread writes the caches, so it reads them here with no lock
	check(IsInGameThread());
	TArray<FCollectionItemPath> ItemsAtAsset;
	CachedAssetVersePathItems.MultiFind(ChangedAsset.GetSoftObjectPath(), ItemsAtAsset);
	CachedAssetVersePathItems.MultiFind(OldObjectPath, ItemsAtAsset);
	VersePathItemsToUpdate.Append(ItemsAtAsset);
	// The first scan of the asset registry reports every asset, so FCollectionManager looks up the items with no asset once when the scan ends
	if (CachedVersePathItemsWithNoAsset.IsEmpty() || IAssetRegistry::GetChecked().IsLoadingAssets())
	{
		return;
	}
	// An item with an asset keeps it until that asset changes, also when a new lookup would find another asset with the same Verse path first
	const UE::Core::FVersePath VersePath = ChangedAsset.GetVersePath();
	if (VersePath.IsValid() && CachedVersePathItemsWithNoAsset.Contains(FCollectionItemPath(VersePath)))
	{
		VersePathItemsToUpdate.Emplace(VersePath);
	}
}

void FCollectionContainer::RequestVersePathAssetsUpdate(TConstArrayView<UE::Core::FVersePath> VersePaths)
{
	// The game thread writes the caches, so it reads them here with no lock
	check(IsInGameThread());
	for (const UE::Core::FVersePath& VersePath : VersePaths)
	{
		FCollectionItemPath VersePathItem(VersePath);
		if (CachedVersePathAssets.Contains(VersePathItem))
		{
			VersePathItemsToUpdate.Add(MoveTemp(VersePathItem));
		}
	}
}

void FCollectionContainer::RequestVersePathItemsWithNoAssetUpdate()
{
	check(IsInGameThread());
	VersePathItemsToUpdate.Append(CachedVersePathItemsWithNoAsset);
}

void FCollectionContainer::RequestUpdateEventsForAddedAssets(TConstArrayView<FAssetData> AddedAssets)
{
	check(IsInGameThread());
	// The first scan of the asset registry reports every asset, so FCollectionManager requests the events of every object path item once when the scan ends
	if (IAssetRegistry::GetChecked().IsLoadingAssets())
	{
		return;
	}
	// A collection which holds an unloaded asset by its object path gives the Verse path of that asset only once the asset registry has the asset,
	// so the collection gets an update event, as SetVersePathAssets sends for a new asset at a Verse path item
	for (const FAssetData& AddedAsset : AddedAssets)
	{
		if (AddedAsset.GetVersePath().IsValid())
		{
			AddedAssetPaths.Add(AddedAsset.GetSoftObjectPath());
		}
	}
}

void FCollectionContainer::RequestUpdateEventsForObjectPathItems()
{
	check(IsInGameThread());
	bObjectPathItemsUpdateRequested = true;
}

TSet<FCollectionNameType> FCollectionContainer::FindCollectionsWithObjectPaths(FCollectionScopeLock& InGuard, TConstArrayView<FSoftObjectPath> ObjectPaths) const
{
	TSet<FCollectionNameType> Collections;
	for (const FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		if (const TArray<FObjectCollectionInfo>* ObjectCollectionInfos = CollectionCache->FindCachedItem(InGuard, FCollectionItemPath(ObjectPath)))
		{
			for (const FObjectCollectionInfo& ObjectCollectionInfo : *ObjectCollectionInfos)
			{
				if ((ObjectCollectionInfo.Reason & ECollectionRecursionFlags::Self) != 0)
				{
					Collections.Add(ObjectCollectionInfo.CollectionKey);
				}
			}
		}
	}
	return Collections;
}

bool FCollectionContainer::GetItemsInCollection(FCollectionScopeLock& InGuard, FName CollectionName, ECollectionShareType::Type ShareType, TArray<FCollectionItemPath>& OutItemPaths, ECollectionRecursionFlags::Flags RecursionMode) const
{
	bool bFoundItems = false;

	auto GetItemsInCollectionWorker = [AvailableCollections=&AvailableCollections, &OutItemPaths, &bFoundItems](const FCollectionNameType& InCollectionKey, ECollectionRecursionFlags::Flag InReason) -> FCollectionContainerCache::ERecursiveWorkerFlowControl
	{
		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections->Find(InCollectionKey);
		if (CollectionRefPtr)
		{
			(*CollectionRefPtr)->GetItemsInCollection(OutItemPaths);
			bFoundItems = true;
		}
		return FCollectionContainerCache::ERecursiveWorkerFlowControl::Continue;
	};

	if (ShareType == ECollectionShareType::CST_All)
	{
		// Asked for all share types, find classes in the specified collection name in any cache
		for (int32 CacheIdx = 0; CacheIdx < ECollectionShareType::CST_All; ++CacheIdx)
		{
			CollectionCache->RecursionHelper_DoWork(InGuard, FCollectionNameType(CollectionName, ECollectionShareType::Type(CacheIdx)), RecursionMode, GetItemsInCollectionWorker);
		}
	}
	else
	{
		CollectionCache->RecursionHelper_DoWork(InGuard, FCollectionNameType(CollectionName, ShareType), RecursionMode, GetItemsInCollectionWorker);
	}

	return bFoundItems;
}

void FCollectionContainer::GetCollectionsContainingObject(const FSoftObjectPath& ObjectPath, ECollectionShareType::Type ShareType, TArray<FName>& OutCollectionNames, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects);

	for (const FObjectCollectionInfo& ObjectCollectionInfo : CollectionCache->FindCachedItems(Guard, FindItemPathsOfSameAsset(Guard, FCollectionItemPath(ObjectPath))))
	{
		if ((ShareType == ECollectionShareType::CST_All || ShareType == ObjectCollectionInfo.CollectionKey.Type) && (RecursionMode & ObjectCollectionInfo.Reason) != 0)
		{
			OutCollectionNames.Add(ObjectCollectionInfo.CollectionKey.Name);
		}
	}
}

void FCollectionContainer::GetCollectionsContainingObject(const FSoftObjectPath& ObjectPath, TArray<FCollectionNameType>& OutCollections, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects);

	const TArray<FObjectCollectionInfo> ObjectCollectionInfos = CollectionCache->FindCachedItems(Guard, FindItemPathsOfSameAsset(Guard, FCollectionItemPath(ObjectPath)));
	OutCollections.Reserve(OutCollections.Num() + ObjectCollectionInfos.Num());
	for (const FObjectCollectionInfo& ObjectCollectionInfo : ObjectCollectionInfos)
	{
		if ((RecursionMode & ObjectCollectionInfo.Reason) != 0)
		{
			OutCollections.Add(ObjectCollectionInfo.CollectionKey);
		}
	}
}

void FCollectionContainer::GetCollectionsContainingObjects(const TArray<FSoftObjectPath>& ObjectPaths, TMap<FCollectionNameType, TArray<FSoftObjectPath>>& OutCollectionsAndMatchedObjects, ECollectionRecursionFlags::Flags RecursionMode) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects);

	for (const FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		for (const FObjectCollectionInfo& ObjectCollectionInfo : CollectionCache->FindCachedItems(Guard, FindItemPathsOfSameAsset(Guard, FCollectionItemPath(ObjectPath))))
		{
			if ((RecursionMode & ObjectCollectionInfo.Reason) != 0)
			{
				TArray<FSoftObjectPath>& MatchedObjects = OutCollectionsAndMatchedObjects.FindOrAdd(ObjectCollectionInfo.CollectionKey);
				MatchedObjects.Add(ObjectPath);
			}
		}
	}
}

FString FCollectionContainer::GetCollectionsStringForObject(const FSoftObjectPath& ObjectPath, ECollectionShareType::Type ShareType, ECollectionRecursionFlags::Flags RecursionMode, bool bFullPaths) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects | ECollectionCacheFlags::RecursionWorker);

	const TArray<FObjectCollectionInfo> ObjectCollectionInfos = CollectionCache->FindCachedItems(Guard, FindItemPathsOfSameAsset(Guard, FCollectionItemPath(ObjectPath)));
	if (ObjectCollectionInfos.Num() > 0)
	{
		TArray<FString> CollectionNameStrings;
		TArray<FString> CollectionPathStrings;

		auto GetCollectionsStringForObjectWorker = [&CollectionPathStrings](const FCollectionNameType& InCollectionKey, ECollectionRecursionFlags::Flag InReason) -> FCollectionContainerCache::ERecursiveWorkerFlowControl
		{
			CollectionPathStrings.Insert(InCollectionKey.Name.ToString(), 0);
			return FCollectionContainerCache::ERecursiveWorkerFlowControl::Continue;
		};

		for (const FObjectCollectionInfo& ObjectCollectionInfo : ObjectCollectionInfos)
		{
			if ((ShareType == ECollectionShareType::CST_All || ShareType == ObjectCollectionInfo.CollectionKey.Type) && (RecursionMode & ObjectCollectionInfo.Reason) != 0)
			{
				if (bFullPaths)
				{
					CollectionPathStrings.Reset();
					CollectionCache->RecursionHelper_DoWork(Guard, ObjectCollectionInfo.CollectionKey, ECollectionRecursionFlags::SelfAndParents, GetCollectionsStringForObjectWorker);
					CollectionNameStrings.Add(FString::Join(CollectionPathStrings, TEXT("/")));
				}
				else
				{
					CollectionNameStrings.Add(ObjectCollectionInfo.CollectionKey.Name.ToString());
				}
			}
		}

		if (CollectionNameStrings.Num() > 0)
		{
			CollectionNameStrings.Sort();
			return FString::Join(CollectionNameStrings, TEXT(", "));
		}
	}

	return FString();
}

FString FCollectionContainer::MakeCollectionPath(FName CollectionName, ECollectionShareType::Type ShareType) const
{
	if (ShareType == ECollectionShareType::CST_All)
	{
		return FString::Printf(TEXT("/%s/%s"), *CollectionSource->GetName().ToString(), *CollectionName.ToString());
	}
	else
	{
		return FString::Printf(TEXT("/%s/%s/%s"), *CollectionSource->GetName().ToString(), ECollectionShareType::ToString(ShareType), *CollectionName.ToString());
	}
}

void FCollectionContainer::CreateUniqueCollectionName(FName BaseName, ECollectionShareType::Type ShareType, FName& OutCollectionName) const
{
	FCollectionScopeLock_Read Guard(Lock);
	int32 IntSuffix = 1;
	bool CollectionAlreadyExists = false;
	do
	{
		if (IntSuffix <= 1)
		{
			OutCollectionName = BaseName;
		}
		else
		{
			OutCollectionName = *FString::Printf(TEXT("%s%d"), *BaseName.ToString(), IntSuffix);
		}

		CollectionAlreadyExists = CollectionExists_Locked(Guard, OutCollectionName, ShareType);
		++IntSuffix;
	}
	while (CollectionAlreadyExists);
}

bool FCollectionContainer::IsValidCollectionName(const FString& CollectionName, ECollectionShareType::Type ShareType, FText* OutError) const
{
	// Make sure we are not creating an FName that is too large
	if (CollectionName.Len() >= NAME_SIZE)
	{
		if (OutError)
		{
			*OutError = FText::Format(LOCTEXT("Error_CollectionNameTooLong","This collection name is too long ({0} characters), the maximum is {1}. Please choose a shorter name. Collection name: {2}"),
				FText::AsNumber(CollectionName.Len()), FText::AsNumber(NAME_SIZE), FText::FromString(CollectionName));
		}
		return false;
	}

	const FName CollectionNameFinal = *CollectionName;

	// Make sure the we actually have a new name set
	if (CollectionNameFinal.IsNone())
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_CollectionNameEmptyOrNone", "This collection name cannot be empty or 'None'.");
		}
		return false;
	}

	// Make sure the new name only contains valid characters
	if (!CollectionNameFinal.IsValidXName(INVALID_OBJECTNAME_CHARACTERS INVALID_LONGPACKAGE_CHARACTERS, OutError))
	{
		return false;
	}

	// Make sure we're not duplicating an existing collection name
	// NB: Ok to call public function here because we don't need acquire a lock for the previous checks 
	if (CollectionExists(CollectionNameFinal, ShareType))
	{
		if (OutError)
		{
			*OutError = FText::Format(LOCTEXT("Error_CollectionAlreadyExists", "A collection already exists with the name '{0}'."), FText::FromName(CollectionNameFinal));
		}
		return false;
	}

	return true;
}

bool FCollectionContainer::CreateCollection(FName CollectionName, ECollectionShareType::Type ShareType, ECollectionStorageMode::Type StorageMode, FText* OutError)
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	if (!IsValidCollectionName(CollectionName.ToString(), ShareType, OutError))
	{
		return false;
	}

	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		// Try to add the collection
		const bool bUseSCC = ShouldUseSCC(ShareType);
		const FString CollectionFilename = GetCollectionFilename(CollectionName, ShareType);

		// Validate collection name as file name
		FText UnusedError;
		bool bFilenameValid = FFileHelper::IsFilenameValidForSaving(CollectionName.ToString(), OutError ? *OutError : UnusedError);
		if (!bFilenameValid)
		{
			return false;
		}

		TSharedRef<FCollection> NewCollection = MakeShareable(new FCollection(CollectionFilename, bUseSCC, StorageMode));
		if (!AddCollection(Guard, NewCollection, ShareType))
		{
			// Failed to add the collection, it already exists
			if (OutError)
			{
				*OutError = LOCTEXT("Error_AlreadyExists", "The collection already exists.");
			}
			return false;
		}

		constexpr bool bForceCommitToRevisionControl = true;
		if (!InternalSaveCollection(Guard, NewCollection, OutError, bForceCommitToRevisionControl))
		{
			// Collection failed to save, remove it from the cache
			RemoveCollection(Guard, NewCollection, ShareType);
			return false;
		}

		CollectionFileCaches[ShareType]->IgnoreNewFile(NewCollection->GetSourceFilename());
	}

	// Collection saved!
	// Broadcast events outside of lock 
	CollectionCreatedEvent.Broadcast(*this, FCollectionNameType(CollectionName, ShareType));
	return true;
}

bool FCollectionContainer::RenameCollection(FName CurrentCollectionName, ECollectionShareType::Type CurrentShareType, FName NewCollectionName, ECollectionShareType::Type NewShareType, FText* OutError)
{
	const FCollectionNameType OriginalCollectionKey(CurrentCollectionName, CurrentShareType);
	const FCollectionNameType NewCollectionKey(NewCollectionName, NewShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, CurrentShareType, OutError) || !ValidateWritable(Guard, NewShareType, OutError))
		{
			return false;
		}

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(OriginalCollectionKey);
		if (!CollectionRefPtr)
		{
			// The collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		// Add the new collection
		TSharedPtr<FCollection> NewCollection;
		{
			const bool bUseSCC = ShouldUseSCC(NewShareType);
			const FString NewCollectionFilename = GetCollectionFilename(NewCollectionName, NewShareType);

			// Create an exact copy of the collection using its new path - this will preserve its GUID and avoid losing hierarchy data
			NewCollection = (*CollectionRefPtr)->Clone(NewCollectionFilename, bUseSCC, ECollectionCloneMode::Exact);
			if (!AddCollection(Guard, NewCollection.ToSharedRef(), NewShareType))
			{
				// Failed to add the collection, it already exists
				if (OutError)
				{
					*OutError = LOCTEXT("Error_AlreadyExists", "The collection already exists.");
				}
				return false;
			}

			bool bForceCommitToRevisionControl = true;
			if (!InternalSaveCollection(Guard, NewCollection.ToSharedRef(), OutError, bForceCommitToRevisionControl))
			{
				// Collection failed to save, remove it from the cache
				RemoveCollection(Guard, NewCollection.ToSharedRef(), NewShareType);
				return false;
			}
		}

		// Remove the old collection
		{
			FText UnusedError;
			if ((*CollectionRefPtr)->DeleteSourceFile(OutError ? *OutError : UnusedError))
			{
				CollectionFileCaches[CurrentShareType]->IgnoreDeletedFile((*CollectionRefPtr)->GetSourceFilename());

				RemoveCollection(Guard, *CollectionRefPtr, CurrentShareType);
			}
			else
			{
				// Failed to remove the old collection, so remove the collection we created.
				NewCollection->DeleteSourceFile(OutError ? *OutError : UnusedError);
				RemoveCollection(Guard, NewCollection.ToSharedRef(), NewShareType);
				return false;
			}
		}

		CollectionFileCaches[NewShareType]->IgnoreNewFile(NewCollection->GetSourceFilename());

		CollectionCache->HandleCollectionChanged(Guard);
	}

	// Success, broadcast events outside of lock 
	CollectionRenamedEvent.Broadcast(*this, OriginalCollectionKey, NewCollectionKey);
	return true;
}

bool FCollectionContainer::ReparentCollection(FName CollectionName, ECollectionShareType::Type ShareType, FName ParentCollectionName, ECollectionShareType::Type ParentShareType, FText* OutError) 
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	TOptional<FCollectionNameType> OldParentCollectionKey;
	TOptional<FCollectionNameType> NewParentCollectionKey;
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError) || (!ParentCollectionName.IsNone() && !ValidateWritable(Guard, ParentShareType, OutError)))
		{
			return false;
		}

		verifyf(CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// The collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		const FGuid OldParentGuid = (*CollectionRefPtr)->GetParentCollectionGuid();
		FGuid NewParentGuid;

		if (!ParentCollectionName.IsNone())
		{
			// Find and set the new parent GUID
			NewParentCollectionKey = FCollectionNameType(ParentCollectionName, ParentShareType);
			TSharedRef<FCollection>* const ParentCollectionRefPtr = AvailableCollections.Find(NewParentCollectionKey.GetValue());
			if (!ParentCollectionRefPtr)
			{
				// The collection doesn't exist
				if (OutError)
				{
					*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
				}
				return false;
			}

			// Does the parent collection need saving in order to have a stable GUID?
			if ((*ParentCollectionRefPtr)->GetCollectionVersion() < ECollectionVersion::AddedCollectionGuid)
			{
				bool bForceCommitToRevisionControl = false;
				// Try and re-save the parent collection now
				if (InternalSaveCollection(Guard, *ParentCollectionRefPtr, OutError, bForceCommitToRevisionControl))
				{
					CollectionFileCaches[ParentShareType]->IgnoreFileModification((*ParentCollectionRefPtr)->GetSourceFilename());
				}
				else
				{
					return false;
				}
			}

			if (!IsValidParentCollection_Locked(Guard, CollectionName, ShareType, ParentCollectionName, ParentShareType, OutError))
			{
				return false;
			}

			NewParentGuid = (*ParentCollectionRefPtr)->GetCollectionGuid();
		}

		// Anything changed?
		if (OldParentGuid == NewParentGuid)
		{
			return true;
		}

		(*CollectionRefPtr)->SetParentCollectionGuid(NewParentGuid);

		// Try and save with the new parent GUID
		bool bForceCommitToRevisionControl = false;
		if (InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());
		}
		else
		{
			// Failed to save... rollback the collection to use its old parent GUID
			(*CollectionRefPtr)->SetParentCollectionGuid(OldParentGuid);
			return false;
		}

		CollectionCache->HandleCollectionChanged(Guard);
		verifyf(CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Names), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));

		// Find the old parent so we can notify about the change
		{
			const TMap<FGuid, FCollectionNameType>& CachedCollectionNamesFromGuids = CollectionCache->GetCachedCollectionNamesFromGuids(Guard);

			const FCollectionNameType* const OldParentCollectionKeyPtr = CachedCollectionNamesFromGuids.Find(OldParentGuid);
			if (OldParentCollectionKeyPtr)
			{
				OldParentCollectionKey = *OldParentCollectionKeyPtr;
			}
		}
	}

	// Success, broadcast event outside of lock
	CollectionReparentedEvent.Broadcast(*this, CollectionKey, OldParentCollectionKey, NewParentCollectionKey);
	return true;
}

bool FCollectionContainer::DestroyCollection(FName CollectionName, ECollectionShareType::Type ShareType, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// The collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		FText UnusedError;
		if ((*CollectionRefPtr)->DeleteSourceFile(OutError ? *OutError : UnusedError))
		{
			CollectionFileCaches[ShareType]->IgnoreDeletedFile((*CollectionRefPtr)->GetSourceFilename());

			RemoveCollection(Guard, *CollectionRefPtr, ShareType);
		}
		else
		{
			// Failed to delete the source file
			return false;
		}
	}

	// Broadcast event outside of lock
	CollectionDestroyedEvent.Broadcast(*this, CollectionKey);
	return true;
}

bool FCollectionContainer::AddToCollection(FName CollectionName, ECollectionShareType::Type ShareType, const FSoftObjectPath& ObjectPath, FText* OutError)
{
	return AddToCollection(CollectionName, ShareType, MakeArrayView(&ObjectPath, 1), nullptr, OutError);
}

bool FCollectionContainer::AddToCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<FSoftObjectPath> ObjectPaths, int32* OutNumAdded, FText* OutError)
{
	TArray<FCollectionItemPath> ItemPaths;
	ItemPaths.Reserve(ObjectPaths.Num());
	for (const FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		ItemPaths.Emplace(ObjectPath);
	}
	return AddItemsToCollection(CollectionName, ShareType, ItemPaths, OutNumAdded, OutError);
}

bool FCollectionContainer::AddToCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<UE::Core::FVersePath> VersePaths, int32* OutNumAdded, FText* OutError)
{
	TArray<FCollectionItemPath> ItemPaths;
	ItemPaths.Reserve(VersePaths.Num());
	for (const UE::Core::FVersePath& VersePath : VersePaths)
	{
		ItemPaths.Emplace(VersePath);
	}
	// The add skips a Verse path which the collection holds by the object path of its asset, so it needs that asset
	UpdateVersePathAssets(ItemPaths);
	if (!AddItemsToCollection(CollectionName, ShareType, ItemPaths, OutNumAdded, OutError))
	{
		// The sync drops the items cached above when no collection holds them
		RequestVersePathAssetsSync();
		return false;
	}
	return true;
}

bool FCollectionContainer::AddItemsToCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<FCollectionItemPath> ItemPaths, int32* OutNumAdded, FText* OutError)
{
	if (OutNumAdded)
	{
		*OutNumAdded = 0;
	}

	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	TArray<FSoftObjectPath> AddedObjectPaths;
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// Collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		if ((*CollectionRefPtr)->GetStorageMode() != ECollectionStorageMode::Static)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_AddNeedsStaticCollection", "Objects can only be added to static collections.");
			}
			return false;
		}
		
		TArray<FCollectionItemPath> NewItemPaths;
		for (const FCollectionItemPath& ItemPath : ItemPaths)
		{
			const bool bIsHeld = FindItemPathsOfSameAsset(Guard, ItemPath).ContainsByPredicate([&CollectionRefPtr](const FCollectionItemPath& SameAssetItemPath)
			{
				return (*CollectionRefPtr)->IsItemInCollection(SameAssetItemPath);
			});
			if (!bIsHeld && (*CollectionRefPtr)->AddItemToCollection(ItemPath))
			{
				NewItemPaths.Add(ItemPath);
			}
		}

		const int32 NumAdded = NewItemPaths.Num();
		if (NumAdded > 0)
		{
			constexpr bool bForceCommitToRevisionControl = false;
			if (InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
			{
				CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());

				// Added and saved
				if (OutNumAdded)
				{
					*OutNumAdded = NumAdded;
				}

				CollectionCache->HandleCollectionChanged(Guard);
				AppendObjectPaths(Guard, ItemPaths, AddedObjectPaths);
				// Fall out of scope to return 
			}
			else
			{
				// Added but not saved, revert the add
				for (const FCollectionItemPath& ItemPath : NewItemPaths)
				{
					(*CollectionRefPtr)->RemoveItemFromCollection(ItemPath);
				}
				return false;
			}
		}
		else
		{
			// Failed to add, all of the objects were already in the collection
			if (OutError)
			{
				*OutError = FText::Format(LOCTEXT("Error_AlreadyInCollection", "The selected {0}|plural(one=item,other=items) {0}|plural(one=has,other=have) already been added to '{1}'"), ItemPaths.Num(), FText::FromName(CollectionName));
			}
			return false;
		}
	}
	   
	// Broadast event out of lock
	AssetsAddedToCollectionDelegate.Broadcast(*this, CollectionKey, AddedObjectPaths);
	return true;
}

bool FCollectionContainer::RemoveFromCollection(FName CollectionName, ECollectionShareType::Type ShareType, const FSoftObjectPath& ObjectPath, FText* OutError)
{
	return RemoveFromCollection(CollectionName, ShareType, MakeArrayView(&ObjectPath, 1), nullptr, OutError);
}

bool FCollectionContainer::RemoveFromCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<FSoftObjectPath> ObjectPaths, int32* OutNumRemoved, FText* OutError)
{
	TArray<FCollectionItemPath> ItemPaths;
	ItemPaths.Reserve(ObjectPaths.Num());
	for (const FSoftObjectPath& ObjectPath : ObjectPaths)
	{
		ItemPaths.Emplace(ObjectPath);
	}
	return RemoveItemsFromCollection(CollectionName, ShareType, ItemPaths, OutNumRemoved, OutError);
}

bool FCollectionContainer::RemoveFromCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<UE::Core::FVersePath> VersePaths, int32* OutNumRemoved, FText* OutError)
{
	TArray<FCollectionItemPath> ItemPaths;
	ItemPaths.Reserve(VersePaths.Num());
	for (const UE::Core::FVersePath& VersePath : VersePaths)
	{
		ItemPaths.Emplace(VersePath);
	}
	// The remove also removes the object path of the asset of each Verse path, so it needs that asset
	UpdateVersePathAssets(ItemPaths);
	if (!RemoveItemsFromCollection(CollectionName, ShareType, ItemPaths, OutNumRemoved, OutError))
	{
		// The sync drops the items cached above when no collection holds them
		RequestVersePathAssetsSync();
		return false;
	}
	return true;
}

bool FCollectionContainer::RemoveItemsFromCollection(FName CollectionName, ECollectionShareType::Type ShareType, TConstArrayView<FCollectionItemPath> ItemPaths, int32* OutNumRemoved, FText* OutError)
{
	if (OutNumRemoved)
	{
		*OutNumRemoved = 0;
	}

	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	TArray<FSoftObjectPath> RemovedObjectPaths;
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// Collection not found
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		if ((*CollectionRefPtr)->GetStorageMode() != ECollectionStorageMode::Static)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_RemoveNeedsStaticCollection", "Objects can only be removed from static collections.");
			}
			return false;
		}
		
		TArray<FCollectionItemPath> RemovedItemPaths;
		int32 NumRemoved = 0;
		for (const FCollectionItemPath& ItemPath : ItemPaths)
		{
			bool bRemovedItem = false;
			// The cache gets the asset made at a Verse path item with no asset at the next tick, so a remove of its object path before then keeps the Verse path item
			for (const FCollectionItemPath& SameAssetItemPath : FindItemPathsOfSameAsset(Guard, ItemPath))
			{
				if ((*CollectionRefPtr)->RemoveItemFromCollection(SameAssetItemPath))
				{
					RemovedItemPaths.Add(SameAssetItemPath);
					bRemovedItem = true;
				}
			}
			// An asset held by its object path and its Verse path counts as one removed item
			if (bRemovedItem)
			{
				NumRemoved++;
			}
		}

		if (RemovedItemPaths.Num() == 0)
		{
			// Failed to remove, none of the objects were in the collection
			if (OutError)
			{
				*OutError = LOCTEXT("Error_NotInCollection", "None of the assets were in the collection.");
			}
			return false;
		}

		constexpr bool bForceCommitToRevisionControl = false;
		if (!InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			// Removed but not saved, revert the remove
			for (const FCollectionItemPath& RemovedItemPath : RemovedItemPaths)
			{
				(*CollectionRefPtr)->AddItemToCollection(RemovedItemPath);
			}
			return false;
		}

		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());

		// Removed and saved
		if (OutNumRemoved)
		{
			*OutNumRemoved = NumRemoved;
		}

		CollectionCache->HandleCollectionChanged(Guard);
		AppendObjectPaths(Guard, ItemPaths, RemovedObjectPaths);
	}

	// Broadcast event out of lock
	AssetsRemovedFromCollectionDelegate.Broadcast(*this, CollectionKey, RemovedObjectPaths);
	return true;
}

bool FCollectionContainer::SetDynamicQueryText(FName CollectionName, ECollectionShareType::Type ShareType, const FString& InQueryText, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// Collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		if ((*CollectionRefPtr)->GetStorageMode() != ECollectionStorageMode::Dynamic)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_SetNeedsDynamicCollection", "Search queries can only be set on dynamic collections.");
			}
			return false;
		}

		(*CollectionRefPtr)->SetDynamicQueryText(InQueryText);
		
		constexpr bool bForceCommitToRevisionControl = true;
		if (!InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			return false;
		}
		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());
		CollectionCache->HandleCollectionChanged(Guard);
	}

	// Broadcast event outside of lock
	CollectionUpdatedEvent.Broadcast(*this, CollectionKey);
	return true;

}

bool FCollectionContainer::GetDynamicQueryText(FName CollectionName, ECollectionShareType::Type ShareType, FString& OutQueryText, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_Read Guard(Lock);
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
	if (!CollectionRefPtr)
	{
		// Collection doesn't exist
		if (OutError)
		{
			*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
		}
		return false;
	}

	if ((*CollectionRefPtr)->GetStorageMode() != ECollectionStorageMode::Dynamic)
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_GetNeedsDynamicCollection", "Search queries can only be got from dynamic collections.");
		}
		return false;
	}

	OutQueryText = (*CollectionRefPtr)->GetDynamicQueryText();
	return true;
}

bool FCollectionContainer::TestDynamicQuery(FName CollectionName, ECollectionShareType::Type ShareType, const ITextFilterExpressionContext& InContext, bool& OutResult, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_Read Guard(Lock);
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
	if (!CollectionRefPtr)
	{
		// Collection doesn't exist
		if (OutError)
		{
			*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
		}
		return false;
	}

	if ((*CollectionRefPtr)->GetStorageMode() != ECollectionStorageMode::Dynamic)
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_TestNeedsDynamicCollection", "Search queries can only be tested on dynamic collections.");
		}
		return false;
	}

	(*CollectionRefPtr)->PrepareDynamicQuery();
	OutResult = (*CollectionRefPtr)->TestDynamicQuery(InContext);
	return true;
}

bool FCollectionContainer::EmptyCollection(FName CollectionName, ECollectionShareType::Type ShareType, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			// Collection doesn't exist
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		if ((*CollectionRefPtr)->IsEmpty())
		{
			// Already empty - nothing to do
			return true;
		}

		(*CollectionRefPtr)->Empty();
		
		constexpr bool bForceCommitToRevisionControl = true;
		if (!InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			return false;
		}
		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());

		CollectionCache->HandleCollectionChanged(Guard);
	}

	// Broadcast event outside of lock
	CollectionUpdatedEvent.Broadcast(*this, CollectionKey);
	return true;
}

bool FCollectionContainer::SaveCollection(FName CollectionName, ECollectionShareType::Type ShareType, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		FCollectionStatusInfo StatusInfo = (*CollectionRefPtr)->GetStatusInfo(IsReadOnly(Guard, ShareType));

		const bool bNeedsSave = StatusInfo.bIsDirty || (StatusInfo.SCCState.IsValid() && StatusInfo.SCCState->IsModified());
		if (!bNeedsSave)
		{
			// No changes - nothing to save
			return true;
		}

		constexpr bool bForceCommitToRevisionControl = true;
		if (!InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			return false;
		}

		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());

		CollectionCache->HandleCollectionChanged(Guard);
	}
	
	// Broadcast event out of lock
	CollectionUpdatedEvent.Broadcast(*this, CollectionKey);
	return true;
}

bool FCollectionContainer::UpdateCollection(FName CollectionName, ECollectionShareType::Type ShareType, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		FText UnusedError;
		if (!(*CollectionRefPtr)->Update(OutError ? *OutError : UnusedError))
		{
			return false;
		}

		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());
		CollectionCache->HandleCollectionChanged(Guard);
		RequestVersePathAssetsSync();
	}

	// Broadcast event outside of lock
	CollectionUpdatedEvent.Broadcast(*this, CollectionKey);
	return true;
}

bool FCollectionContainer::GetCollectionStatusInfo(FName CollectionName, ECollectionShareType::Type ShareType, FCollectionStatusInfo& OutStatusInfo, FText* OutError) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCollectionContainer::GetCollectionStatusInfo);

	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_Read Guard(Lock);
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
	if (CollectionRefPtr)
	{
		OutStatusInfo = (*CollectionRefPtr)->GetStatusInfo(IsReadOnly(Guard, ShareType));
		// An asset held by its object path and by its Verse path counts once from the tick which finds the asset of the Verse path, and the update event of that tick shows the new count
		for (const FCollectionItemPath& VersePathItem : (*CollectionRefPtr)->GetVersePathItemSet())
		{
			const FSoftObjectPath* AssetPath = CachedVersePathAssets.Find(VersePathItem);
			if (AssetPath && (*CollectionRefPtr)->IsItemInCollection(FCollectionItemPath(*AssetPath)))
			{
				--OutStatusInfo.NumObjects;
			}
		}
		return true;
	}
	else
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
		}
	}

	return false;
}

bool FCollectionContainer::HasCollectionColors(TArray<FLinearColor>* OutColors) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Colors);
	const TArray<FLinearColor>& CollectionColors = CollectionCache->GetCachedColors(Guard);
	if (OutColors)
	{
		*OutColors = CollectionColors;
	}
	return CollectionColors.Num() > 0;
}

bool FCollectionContainer::GetCollectionColor(FName CollectionName, ECollectionShareType::Type ShareType, TOptional<FLinearColor>& OutColor, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_Read Guard(Lock);
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
	if (CollectionRefPtr)
	{
		OutColor = (*CollectionRefPtr)->GetCollectionColor();
		return true;
	}
	else
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
		}
	}

	return false;
}

bool FCollectionContainer::SetCollectionColor(FName CollectionName, ECollectionShareType::Type ShareType, const TOptional<FLinearColor>& NewColor, FText* OutError)
{
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	{
		FCollectionScopeLock_Write Guard(Lock);

		if (!ValidateWritable(Guard, ShareType, OutError))
		{
			return false;
		}

		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			if (OutError)
			{
				*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
			}
			return false;
		}

		if ((*CollectionRefPtr)->GetCollectionColor() == NewColor)
		{
			return true;
		}

		(*CollectionRefPtr)->SetCollectionColor(NewColor);

		constexpr bool bForceCommitToRevisionControl = false;
		if (!InternalSaveCollection(Guard, *CollectionRefPtr, OutError, bForceCommitToRevisionControl))
		{
			return false;
		}
		
		CollectionFileCaches[ShareType]->IgnoreFileModification((*CollectionRefPtr)->GetSourceFilename());
		
		CollectionCache->HandleCollectionChanged(Guard);
	}
	
	// Broadcast event outside of lock 
	CollectionUpdatedEvent.Broadcast(*this, CollectionKey);
	return true;
}

bool FCollectionContainer::GetCollectionStorageMode(FName CollectionName, ECollectionShareType::Type ShareType, ECollectionStorageMode::Type& OutStorageMode, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_Read Guard(Lock);
	const FCollectionNameType CollectionKey(CollectionName, ShareType);
	const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
	if (CollectionRefPtr)
	{
		OutStorageMode = (*CollectionRefPtr)->GetStorageMode();
		return true;
	}
	else
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_DoesntExist", "The collection doesn't exist.");
		}
	}

	return false;
}

bool FCollectionContainer::IsObjectInCollection(const FSoftObjectPath& ObjectPath, FName CollectionName, ECollectionShareType::Type ShareType,ECollectionRecursionFlags::Flags RecursionMode, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
	const TArray<FCollectionItemPath, TInlineAllocator<2>> ItemPaths = FindItemPathsOfSameAsset(Guard, FCollectionItemPath(ObjectPath));
	bool bFoundObject = false;

	auto IsObjectInCollectionWorker = [AvailableCollections=&AvailableCollections, &ItemPaths, &bFoundObject](const FCollectionNameType& InCollectionKey, ECollectionRecursionFlags::Flag InReason) -> FCollectionContainerCache::ERecursiveWorkerFlowControl
	{
		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections->Find(InCollectionKey);
		if (CollectionRefPtr)
		{
			bFoundObject = ItemPaths.ContainsByPredicate([CollectionRefPtr](const FCollectionItemPath& ItemPath) { return (*CollectionRefPtr)->IsItemInCollection(ItemPath); });
		}
		return (bFoundObject) ? FCollectionContainerCache::ERecursiveWorkerFlowControl::Stop : FCollectionContainerCache::ERecursiveWorkerFlowControl::Continue;
	};

	CollectionCache->RecursionHelper_DoWork(Guard, FCollectionNameType(CollectionName, ShareType), RecursionMode, IsObjectInCollectionWorker);

	return bFoundObject;
}

bool FCollectionContainer::IsValidParentCollection(FName CollectionName, ECollectionShareType::Type ShareType, FName ParentCollectionName,ECollectionShareType::Type ParentShareType, FText* OutError) const
{
	FCollectionScopeLock_RW Guard(Lock);
	CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::RecursionWorker);
	return IsValidParentCollection_Locked(Guard, CollectionName, ShareType, ParentCollectionName, ParentShareType, OutError);
}

bool FCollectionContainer::IsValidParentCollection_Locked(FCollectionScopeLock& InGuard, FName CollectionName, ECollectionShareType::Type ShareType, FName ParentCollectionName, ECollectionShareType::Type ParentShareType, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All) || (!ParentCollectionName.IsNone() && !ensure(ParentShareType < ECollectionShareType::CST_All)))
	{
		// Bad share type
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	if (ParentCollectionName.IsNone())
	{
		// Clearing the parent is always valid
		return true;
	}

	bool bValidParent = true;
	auto IsValidParentCollectionWorker = [OutError, CollectionName, ShareType, &bValidParent, AvailableCollections=&AvailableCollections]
	(const FCollectionNameType& InCollectionKey, ECollectionRecursionFlags::Flag InReason) -> FCollectionContainerCache::ERecursiveWorkerFlowControl
	{
		const bool bMatchesCollectionBeingReparented = (CollectionName == InCollectionKey.Name && ShareType == InCollectionKey.Type);
		if (bMatchesCollectionBeingReparented)
		{
			bValidParent = false;
			if (OutError)
			{
				*OutError = (InReason == ECollectionRecursionFlags::Self)
						? LOCTEXT("InvalidParent_CannotParentToSelf", "A collection cannot be parented to itself")
						: LOCTEXT("InvalidParent_CannotParentToChildren", "A collection cannot be parented to its children");
			}
			return FCollectionContainerCache::ERecursiveWorkerFlowControl::Stop;
		}

		const bool bIsValidChildType = ECollectionShareType::IsValidChildType(InCollectionKey.Type, ShareType);
		if (!bIsValidChildType)
		{
			bValidParent = false;
			if (OutError)
			{
				*OutError = FText::Format(LOCTEXT("InvalidParent_InvalidChildType", "A {0} collection cannot contain a {1} collection"), ECollectionShareType::ToText(InCollectionKey.Type), ECollectionShareType::ToText(ShareType));
			}
			return FCollectionContainerCache::ERecursiveWorkerFlowControl::Stop;
		}

		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections->Find(InCollectionKey);
		if (CollectionRefPtr)
		{
			const ECollectionStorageMode::Type StorageMode = (*CollectionRefPtr)->GetStorageMode();
			if (StorageMode == ECollectionStorageMode::Dynamic)
			{
				bValidParent = false;
				if (OutError)
				{
					*OutError = LOCTEXT("InvalidParent_InvalidParentStorageType", "A dynamic collection cannot contain child collections");
				}
				return FCollectionContainerCache::ERecursiveWorkerFlowControl::Stop;
			}
		}

		return FCollectionContainerCache::ERecursiveWorkerFlowControl::Continue;
	};

	CollectionCache->RecursionHelper_DoWork(InGuard, FCollectionNameType(ParentCollectionName, ParentShareType), ECollectionRecursionFlags::SelfAndParents, IsValidParentCollectionWorker);

	return bValidParent;
}

bool FCollectionContainer::UpdateCaches(ECollectionCacheFlags ToUpdate)
{
	FCollectionScopeLock_RW Guard(Lock);

	return CollectionCache->UpdateCaches(Guard, ToUpdate);
}

void FCollectionContainer::HandleFixupRedirectors(ICollectionRedirectorFollower& InRedirectorFollower)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCollectionContainer::HandleFixupRedirectors)
	TArray<FCollectionNameType> UpdatedCollections;
	TArray<FSoftObjectPath> AddedObjects;
	TArray<FSoftObjectPath> RemovedObjects;

	const double LoadStartTime = FPlatformTime::Seconds();

	// Extract the object paths under write lock, then release it for parallel fixup
	TArray<FSoftObjectPath> ObjectPaths;
	{
		FCollectionScopeLock_Write Guard(Lock);

		verifyf(CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));

		ObjectPaths = CollectionCache->GetCachedObjectPaths(Guard);
	}

	// Parallel redirector fixup - FixupObject is read-only against the asset registry and CoreRedirects
	TArray<FSoftObjectPath> NewObjectPaths;
	NewObjectPaths.SetNum(ObjectPaths.Num());
	ParallelFor(TEXT("FixupObject.PF"), ObjectPaths.Num(), 1, [&InRedirectorFollower, &ObjectPaths, &NewObjectPaths](int32 Index)
	{
		InRedirectorFollower.FixupObject(ObjectPaths[Index], NewObjectPaths[Index]);
	});

	// Collect rename pairs
	TArray<TPair<FSoftObjectPath, FSoftObjectPath>> ObjectsToRename;
	for (int32 Index = 0; Index < ObjectPaths.Num(); ++Index)
	{
		if (NewObjectPaths[Index].IsValid() && ObjectPaths[Index] != NewObjectPaths[Index])
		{
			ObjectsToRename.Emplace(ObjectPaths[Index], NewObjectPaths[Index]);
		}
	}

	// Apply renames under write lock
	{
		FCollectionScopeLock_Write Guard(Lock);

		AddedObjects.Reserve(ObjectsToRename.Num());
		RemovedObjects.Reserve(ObjectsToRename.Num());

		for (const TPair<FSoftObjectPath, FSoftObjectPath>& ObjectToRename : ObjectsToRename)
		{
			AddedObjects.Add(ObjectToRename.Value);
			RemovedObjects.Add(ObjectToRename.Key);

			ReplaceObjectInCollections(Guard, ObjectToRename.Key, ObjectToRename.Value, UpdatedCollections);
		}

		UE_LOGF(LogCollectionManager, Log, "Fixed up redirectors for %d collections in %0.6f seconds (updated %d objects)", AvailableCollections.Num(), FPlatformTime::Seconds() - LoadStartTime, ObjectsToRename.Num());

		for (const TPair<FSoftObjectPath, FSoftObjectPath>& ObjectToRename : ObjectsToRename)
		{
			UE_LOGF(LogCollectionManager, Verbose, "\tRedirected '%ls' to '%ls'", *ObjectToRename.Key.ToString(), *ObjectToRename.Value.ToString());
		}
		if (UpdatedCollections.Num() > 0)
		{
			CollectionCache->HandleCollectionChanged(Guard);
		}
	}

	// Notify every collection that changed, outside of the lock
	for (const FCollectionNameType& UpdatedCollection : UpdatedCollections)
	{
		AssetsRemovedFromCollectionDelegate.Broadcast(*this, UpdatedCollection, RemovedObjects);
		AssetsAddedToCollectionDelegate.Broadcast(*this, UpdatedCollection, AddedObjects);
	}
}

bool FCollectionContainer::HandleRedirectorsDeleted(TConstArrayView<FSoftObjectPath> ObjectPaths, FText* OutError)
{
	bool bSavedAllCollections = true;
	TArray<FCollectionNameType> UpdatedCollections;
	{ 
		FCollectionScopeLock_Write Guard(Lock);
		TSet<FCollectionNameType> CollectionsToSave;
		FTextBuilder ErrorBuilder;

		for (const FSoftObjectPath& ObjectPath : ObjectPaths)
		{
			// We don't have a cache for on-disk objects, so we have to do this the slower way and query each collection in turn
			for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
			{
				const FCollectionNameType& CollectionKey = AvailableCollection.Key;
				const TSharedRef<FCollection>& Collection = AvailableCollection.Value;

				if (Collection->IsRedirectorInCollection(ObjectPath) && !Collection->IsAutoGenerated())
				{
					CollectionsToSave.Add(CollectionKey);
				}
			}
		}

		for (const FCollectionNameType& CollectionKey : CollectionsToSave)
		{
			if (TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey))
			{
				const TSharedRef<FCollection>& Collection = *CollectionRefPtr;

				FText SaveError;
				constexpr bool bForceCommitToRevisionControl = false;
				if (InternalSaveCollection(Guard, Collection, &SaveError, bForceCommitToRevisionControl))
				{
					CollectionFileCaches[CollectionKey.Type]->IgnoreFileModification(Collection->GetSourceFilename());

					UpdatedCollections.Add(CollectionKey);
				}
				else
				{
					UE_LOGF(LogCollectionManager, Error, "Error saving collection on redirector deletion: %ls", *SaveError.ToString());
					ErrorBuilder.AppendLine(SaveError);
					bSavedAllCollections = false;
				}
			}
		}

		if (OutError)
		{
			*OutError = ErrorBuilder.ToText();
		}
	}

	// Notify every collection that changed, outside of the lock 
	for (const FCollectionNameType& UpdatedCollection : UpdatedCollections)
	{
		AssetsRemovedFromCollectionDelegate.Broadcast(*this, UpdatedCollection, ObjectPaths);
	}

	return bSavedAllCollections;
}

void FCollectionContainer::HandleObjectRenamed(const FSoftObjectPath& OldObjectPath, const FSoftObjectPath& NewObjectPath)
{
	// A Verse class takes its Verse path from its fields, not from its object path, so a rename keeps its Verse path
	const UObject* RenamedObject = NewObjectPath.ResolveObject();
	const bool bIsVerseClass = RenamedObject && RenamedObject->IsA<UVerseClass>();

	TArray<FCollectionItemPath> OldVersePathItems;
	{
		FCollectionScopeLock_Read Guard(Lock);
		CachedAssetVersePathItems.MultiFind(OldObjectPath, OldVersePathItems);
		// The cache has no asset for the Verse path item of an asset renamed before the tick looked it up, such as an asset created or a collection loaded in the same second
		const UE::Core::FVersePath OldVersePath = bIsVerseClass ? UE::Core::FVersePath() : FPackageName::GetVersePath(OldObjectPath.GetAssetPath());
		const FCollectionItemPath OldVersePathItem(OldVersePath);
		if (OldVersePath.IsValid() && !CachedVersePathAssets.Contains(OldVersePathItem) && Algo::AnyOf(AvailableCollections, [&OldVersePathItem](const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection) { return AvailableCollection.Value->IsItemInCollection(OldVersePathItem); }))
		{
			OldVersePathItems.Add(OldVersePathItem);
		}
	}
	TOptional<FCollectionItemPath> NewVersePathItem;
	if (!OldVersePathItems.IsEmpty())
	{
		// ResolveVersePath asks the asset registry, which has its own lock, so it runs before the container lock
		const TOptional<UE::Core::FVersePath> NewVersePath = FCollectionItemPath(NewObjectPath).ResolveVersePath();
		// An asset moved out of the plugins with a Verse path stays in the collection by its object path
		NewVersePathItem = NewVersePath.IsSet() ? FCollectionItemPath(NewVersePath.GetValue()) : FCollectionItemPath(NewObjectPath);
		// A collection line with the new Verse path already, such as the line of a Verse class, needs no replace and no save
		OldVersePathItems.Remove(NewVersePathItem.GetValue());
	}

	TArray<FCollectionNameType> UpdatedCollections;
	TArray<FSoftObjectPath> AddedObjects;
	TArray<FSoftObjectPath> RemovedObjects;
	{
		FCollectionScopeLock_Write Guard(Lock);

		ReplaceObjectInCollections(Guard, OldObjectPath, NewObjectPath, UpdatedCollections);
		if (NewVersePathItem.IsSet())
		{
			ReplaceVersePathItemsInCollections(Guard, OldVersePathItems, NewVersePathItem.GetValue(), UpdatedCollections);
		}

		AddedObjects.Add(NewObjectPath);
		RemovedObjects.Add(OldObjectPath);

		if (UpdatedCollections.Num() > 0)
		{
			CollectionCache->HandleCollectionChanged(Guard);
		}
	}	

	// The caches know the asset of the new Verse path item before the events, so a listener finds the renamed asset in its collections
	if (NewVersePathItem.IsSet())
	{
		if (NewVersePathItem->GetVersePath())
		{
			UpdateVersePathAssets({ NewVersePathItem.GetValue() });
		}
		// The sync drops the old Verse path items from the caches
		SyncVersePathAssetsWithCollections();
	}

	// Notify every collection that changed, outside the lock
	for (const FCollectionNameType& UpdatedCollection : UpdatedCollections)
	{
		AssetsRemovedFromCollectionDelegate.Broadcast(*this, UpdatedCollection, RemovedObjects);
		AssetsAddedToCollectionDelegate.Broadcast(*this, UpdatedCollection, AddedObjects);
	}
}

void FCollectionContainer::HandleObjectsDeleted(TConstArrayView<FSoftObjectPath> ObjectPaths)
{
	TArray<FCollectionNameType> UpdatedCollections;
	{
		FCollectionScopeLock_Write Guard(Lock);

		verifyf(CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));

		for (const FSoftObjectPath& ObjectPath : ObjectPaths)
		{
			RemoveObjectFromCollections(Guard, ObjectPath, UpdatedCollections);
		}

		if (UpdatedCollections.Num() > 0)
		{
			CollectionCache->HandleCollectionChanged(Guard);
		}
	}

	// Notify every collection that changed, outside the lock 
	for (const FCollectionNameType& UpdatedCollection : UpdatedCollections)
	{
		AssetsRemovedFromCollectionDelegate.Broadcast(*this, UpdatedCollection, ObjectPaths);
	}
}

void FCollectionContainer::OnRemovedFromCollectionManager()
{
	FCollectionScopeLock_Write Guard(Lock);

	CollectionManager = nullptr;
}

void FCollectionContainer::TickFileCache()
{
	enum class ECollectionFileAction : uint8
	{
		None,
		AddCollection,
		MergeCollection,
		RemoveCollection,
	};

	// Cached events to fire when we release the lock 
	TArray<TTuple<ECollectionFileAction, FCollectionNameType>> Events;
	{
		// Acquire write lock immediately so we don't need to deal with state change during promotion
		FCollectionScopeLock_Write Guard(Lock);

		// Process changes that have happened outside of the collection container
		for (int32 CacheIdx = 0; CacheIdx < ECollectionShareType::CST_All; ++CacheIdx)
		{
			const ECollectionShareType::Type ShareType = ECollectionShareType::Type(CacheIdx);

			TSharedPtr<DirectoryWatcher::FFileCache>& FileCache = CollectionFileCaches[CacheIdx];
			if (!FileCache.IsValid())
			{
				continue;
			}

			FileCache->Tick();

			const TArray<DirectoryWatcher::FUpdateCacheTransaction> FileCacheChanges = FileCache->GetOutstandingChanges();
			for (const DirectoryWatcher::FUpdateCacheTransaction& FileCacheChange : FileCacheChanges)
			{
				const FString CollectionFilename = FileCacheChange.Filename.Get();
				if (FPaths::GetExtension(CollectionFilename) != CollectionExtension)
				{
					continue;
				}

				const FName CollectionName = *FPaths::GetBaseFilename(CollectionFilename);

				ECollectionFileAction CollectionFileAction = ECollectionFileAction::None;
				switch (FileCacheChange.Action)
				{
				case DirectoryWatcher::EFileAction::Added:
				case DirectoryWatcher::EFileAction::Modified:
					// File was added or modified, but does this collection already exist?
					CollectionFileAction = (AvailableCollections.Contains(FCollectionNameType(CollectionName, ShareType))) 
						? ECollectionFileAction::MergeCollection 
						: ECollectionFileAction::AddCollection;
					break;

				case DirectoryWatcher::EFileAction::Removed:
					// File was removed, but does this collection actually exist?
					CollectionFileAction = (AvailableCollections.Contains(FCollectionNameType(CollectionName, ShareType))) 
						? ECollectionFileAction::RemoveCollection 
						: ECollectionFileAction::None;
					break;

				default:
					break;
				}

				switch (CollectionFileAction)
				{
				case ECollectionFileAction::AddCollection:
					{
						const bool bUseSCC = ShouldUseSCC(ShareType);

						FText LoadErrorText;
						TSharedRef<FCollection> NewCollection = MakeShareable(new FCollection(GetCollectionFilename(CollectionName, ShareType), bUseSCC, ECollectionStorageMode::Static));
						if (NewCollection->Load(LoadErrorText))
						{
							if (AddCollection(Guard, NewCollection, ShareType))
							{
								Events.Emplace(CollectionFileAction, FCollectionNameType(CollectionName, ShareType));
							}
						}
						else
						{
							UE_LOGF(LogCollectionManager, Warning, "%ls", *LoadErrorText.ToString());
						}
					}
					break;

				case ECollectionFileAction::MergeCollection:
					{
						TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(FCollectionNameType(CollectionName, ShareType));
						check(CollectionRefPtr); // We tested AvailableCollections.Contains(...) above, so this shouldn't fail

						FText LoadErrorText;
						FCollection TempCollection(GetCollectionFilename(CollectionName, ShareType), /*bUseSCC*/false, ECollectionStorageMode::Static);
						if (TempCollection.Load(LoadErrorText))
						{
							if ((*CollectionRefPtr)->Merge(TempCollection))
							{
								Events.Emplace(CollectionFileAction, FCollectionNameType(CollectionName, ShareType));
							}
						}
						else
						{
							UE_LOGF(LogCollectionManager, Warning, "%ls", *LoadErrorText.ToString());
						}
					}
					break;

				case ECollectionFileAction::RemoveCollection:
					{
						TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(FCollectionNameType(CollectionName, ShareType));
						check(CollectionRefPtr); // We tested AvailableCollections.Contains(...) above, so this shouldn't fail

						RemoveCollection(Guard, *CollectionRefPtr, ShareType);
						Events.Emplace(CollectionFileAction, FCollectionNameType(CollectionName, ShareType));
					}
					break;

				default:
					break;
				}
			}
		}

		if (Events.Num() > 0)
		{
			CollectionCache->HandleCollectionChanged(Guard);
		}	
	}

	// A merge from source control, a save and an asset change only request the sync or the update, so each runs once per tick
	if (!VersePathItemsToUpdate.IsEmpty())
	{
		// A listener of the update event can request more updates, which wait for the next tick
		const TSet<FCollectionItemPath> ItemsToUpdate = MoveTemp(VersePathItemsToUpdate);
		VersePathItemsToUpdate.Reset();
		UpdateVersePathAssets(ItemsToUpdate.Array());
	}
	if (bVersePathAssetsSyncRequested.exchange(false) || Events.Num() > 0)
	{
		SyncVersePathAssetsWithCollections();
	}
	// The collections are found here and not when the asset registry adds the assets, so a collection removed since then gets no event
	TSet<FCollectionNameType> CollectionsToUpdate;
	if (bObjectPathItemsUpdateRequested || !AddedAssetPaths.IsEmpty())
	{
		FCollectionScopeLock_Write Guard(Lock);
		verifyf(CollectionCache->UpdateCaches(Guard, ECollectionCacheFlags::Objects), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));
		CollectionsToUpdate = FindCollectionsWithObjectPaths(Guard, bObjectPathItemsUpdateRequested ? CollectionCache->GetCachedObjectPaths(Guard) : AddedAssetPaths.Array());
		bObjectPathItemsUpdateRequested = false;
		AddedAssetPaths.Reset();
	}

	// Broadcast events outside the lock
	for (const TTuple<ECollectionFileAction, FCollectionNameType>& Event : Events)
	{
		switch(Event.Key)
		{
		case ECollectionFileAction::AddCollection:
			CollectionCreatedEvent.Broadcast(*this, Event.Value);
			break;
		case ECollectionFileAction::MergeCollection:
			CollectionUpdatedEvent.Broadcast(*this, Event.Value);
			break;
		case ECollectionFileAction::RemoveCollection:
			CollectionDestroyedEvent.Broadcast(*this, Event.Value);
			break;
		}
	}
	for (const FCollectionNameType& Collection : CollectionsToUpdate)
	{
		CollectionUpdatedEvent.Broadcast(*this, Collection);
	}
}

void FCollectionContainer::LoadCollections()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCollectionContainer::LoadCollections)

	// For a process that never reads collections: loading them can take over a gigabyte in a large project.
	if (FParse::Param(FCommandLine::Get(), TEXT("NoCollections")))
	{
		return;
	}

	const double LoadStartTime = FPlatformTime::Seconds();
	const int32 PrevNumCollections = AvailableCollections.Num();
	LLM_SCOPE_BYNAME(TEXT("CollectionManager"));

	// This function should only be called during construction, don't acquire a lock here, acquire it for each individual add operation
	ParallelFor(
		TEXT("LoadCollections.PF"),
		ECollectionShareType::CST_All,1,
		[this](int32 CacheIdx)
		{
			const ECollectionShareType::Type ShareType = ECollectionShareType::Type(CacheIdx);
			const bool bUseSCC = ShouldUseSCC(ShareType);
			const FString& CollectionFolder = CollectionSource->GetCollectionFolder(static_cast<ECollectionShareType::Type>(CacheIdx));
			TStringBuilder<256> WildCard{InPlace, CollectionFolder, TEXTVIEW("/*."), CollectionExtension};

			TArray<FString> Filenames;
			IFileManager::Get().FindFiles(Filenames, *WildCard, true, false);

			ParallelFor(
				TEXT("LoadCollections.PF"),
				Filenames.Num(),1,
				[this, &Filenames, &CollectionFolder, bUseSCC, ShareType](int32 FilenameIdx)
				{
					const FString& BaseFilename = Filenames[FilenameIdx];
					const FString Filename = CollectionFolder / BaseFilename;

					FText LoadErrorText;
					TSharedRef<FCollection> NewCollection = MakeShareable(new FCollection(Filename, bUseSCC, ECollectionStorageMode::Static));
					if (NewCollection->Load(LoadErrorText))
					{
						FCollectionScopeLock_Write Guard(Lock);
						AddCollection(Guard, NewCollection, ShareType);
					}
					else
					{
						UE_LOGF(LogCollectionManager, Warning, "%ls", *LoadErrorText.ToString());
					}
				},
				EParallelForFlags::Unbalanced
			);
		},
		EParallelForFlags::Unbalanced
	);

	// AddCollection is assumed to be adding an empty collection, so also notify that collection cache that the collection has "changed" since loaded collections may not always be empty
	FCollectionScopeLock_Write Guard(Lock);
	CollectionCache->HandleCollectionChanged(Guard);

	UE_LOGF(LogCollectionManager, Log, "Loaded %d collections in %0.6f seconds", AvailableCollections.Num() - PrevNumCollections, FPlatformTime::Seconds() - LoadStartTime);
}

bool FCollectionContainer::ShouldUseSCC(ECollectionShareType::Type ShareType) const
{
	return ShareType != ECollectionShareType::CST_Local && ShareType != ECollectionShareType::CST_System;
}

FString FCollectionContainer::GetCollectionFilename(const FName& InCollectionName, const ECollectionShareType::Type InCollectionShareType) const
{
	FString CollectionFilename = CollectionSource->GetCollectionFolder(InCollectionShareType) / InCollectionName.ToString() + TEXT(".") + CollectionExtension;
	FPaths::NormalizeFilename(CollectionFilename);
	return CollectionFilename;
}

uint8 FCollectionContainer::GetReadOnlyMask(ECollectionShareType::Type ShareType)
{
	check(ShareType <= ECollectionShareType::CST_All);

	uint8 Mask = 0;

	if (ShareType == ECollectionShareType::CST_All)
	{
		for (std::underlying_type_t<ECollectionShareType::Type> Value = 0; Value < ECollectionShareType::CST_All; ++Value)
		{
			Mask |= static_cast<uint8>(1 << Value);
		}
	}
	else
	{
		Mask = static_cast<uint8>(1 << ShareType);
	}

	return Mask;
}

bool FCollectionContainer::IsReadOnly(FCollectionScopeLock& InGuard, ECollectionShareType::Type ShareType) const
{
	const uint8 ReadOnlyMask = GetReadOnlyMask(ShareType);
	return (ReadOnlyFlags & ReadOnlyMask) == ReadOnlyMask;
}

bool FCollectionContainer::ValidateWritable(FCollectionScopeLock& InGuard, ECollectionShareType::Type ShareType, FText* OutError) const
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_Internal", "There was an internal error.");
		}
		return false;
	}

	if (IsReadOnly(InGuard, ShareType))
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_ReadOnly", "The collection container is read-only.");
		}
		return false;
	}

	if (CollectionManager == nullptr)
	{
		if (OutError)
		{
			*OutError = LOCTEXT("Error_HasBeenRemoved", "The collection container has been removed.");
		}
		return false;
	}

	return true;
}

bool FCollectionContainer::AddCollection(FCollectionScopeLock_Write& Guard, const TSharedRef<FCollection>& CollectionRef, ECollectionShareType::Type ShareType)
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		return false;
	}

	const FCollectionNameType CollectionKey(CollectionRef->GetCollectionName(), ShareType);
	if (AvailableCollections.Contains(CollectionKey))
	{
		UE_LOGF(LogCollectionManager, Warning, "Failed to add collection '%ls' because it already exists.", *CollectionRef->GetCollectionName().ToString());
		return false;
	}

	AvailableCollections.Add(CollectionKey, CollectionRef);
	CollectionCache->HandleCollectionAdded(Guard);
	return true;
}

bool FCollectionContainer::RemoveCollection(FCollectionScopeLock_Write& Guard, const TSharedRef<FCollection>& CollectionRef, ECollectionShareType::Type ShareType)
{
	if (!ensure(ShareType < ECollectionShareType::CST_All))
	{
		// Bad share type
		return false;
	}

	const FCollectionNameType CollectionKey(CollectionRef->GetCollectionName(), ShareType);
	if (AvailableCollections.Remove(CollectionKey) > 0)
	{
		CollectionCache->HandleCollectionRemoved(Guard);
		// The sync drops the Verse path items which no other collection holds
		RequestVersePathAssetsSync();
		return true;
	}

	return false;
}

void FCollectionContainer::RemoveObjectFromCollections(FCollectionScopeLock_Write& Guard, const FSoftObjectPath& ObjectPath, TArray<FCollectionNameType>& OutUpdatedCollections)
{
	const FCollectionItemPath ItemPath(ObjectPath);
	const TArray<FObjectCollectionInfo>* ObjectCollectionInfosPtr = CollectionCache->FindCachedItem(Guard, ItemPath);
	if (!ObjectCollectionInfosPtr)
	{
		return;
	}

	// Remove this object reference from all collections that use it
	for (const FObjectCollectionInfo& ObjectCollectionInfo : *ObjectCollectionInfosPtr)
	{
		if ((ObjectCollectionInfo.Reason & ECollectionRecursionFlags::Self) != 0)
		{
			// The object is contained directly within this collection (rather than coming from a parent or child collection), so remove the object reference
			const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(ObjectCollectionInfo.CollectionKey);
			if (CollectionRefPtr)
			{
				OutUpdatedCollections.AddUnique(ObjectCollectionInfo.CollectionKey);

				(*CollectionRefPtr)->RemoveItemFromCollection(ItemPath);
			}
		}
	}
}

void FCollectionContainer::ReplaceObjectInCollections(FCollectionScopeLock_Write& InGuard, const FSoftObjectPath& OldObjectPath, const FSoftObjectPath& NewObjectPath, TArray<FCollectionNameType>& OutUpdatedCollections)
{
	verifyf(CollectionCache->UpdateCaches(InGuard, ECollectionCacheFlags::Objects), TEXT("UpdateCaches must be called within a write lock to guarantee subsequent usage to function as expected"));
	const FCollectionItemPath OldItemPath(OldObjectPath);
	const TArray<FObjectCollectionInfo>* OldObjectCollectionInfosPtr = CollectionCache->FindCachedItem(InGuard, OldItemPath);
	if (!OldObjectCollectionInfosPtr)
	{
		return;
	}

	// Replace this object reference in all collections that use it
	for (const FObjectCollectionInfo& OldObjectCollectionInfo : *OldObjectCollectionInfosPtr)
	{
		if ((OldObjectCollectionInfo.Reason & ECollectionRecursionFlags::Self) != 0)
		{
			// The old object is contained directly within this collection (rather than coming from a parent or child collection), so update the object reference
			const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(OldObjectCollectionInfo.CollectionKey);
			if (CollectionRefPtr)
			{
				OutUpdatedCollections.AddUnique(OldObjectCollectionInfo.CollectionKey);

				(*CollectionRefPtr)->RemoveItemFromCollection(OldItemPath);
				(*CollectionRefPtr)->AddItemToCollection(FCollectionItemPath(NewObjectPath));
			}
		}
	}
}

void FCollectionContainer::ReplaceVersePathItemsInCollections(FCollectionScopeLock_Write& InGuard, TConstArrayView<FCollectionItemPath> OldVersePathItems, const FCollectionItemPath& NewItemPath, TArray<FCollectionNameType>& OutUpdatedCollections)
{
	// A save can tick Slate, which can add or remove a collection, so the saves run after the loop over AvailableCollections
	TArray<FCollectionNameType> CollectionsToChange;
	for (const TPair<FCollectionNameType, TSharedRef<FCollection>>& AvailableCollection : AvailableCollections)
	{
		for (const FCollectionItemPath& OldVersePathItem : OldVersePathItems)
		{
			if (AvailableCollection.Value->IsItemInCollection(OldVersePathItem))
			{
				CollectionsToChange.Add(AvailableCollection.Key);
				break;
			}
		}
	}

	for (const FCollectionNameType& CollectionKey : CollectionsToChange)
	{
		const TSharedRef<FCollection>* const CollectionRefPtr = AvailableCollections.Find(CollectionKey);
		if (!CollectionRefPtr)
		{
			continue;
		}
		const TSharedRef<FCollection> Collection = *CollectionRefPtr;
		TArray<FCollectionItemPath, TInlineAllocator<1>> RemovedItemPaths;
		for (const FCollectionItemPath& OldVersePathItem : OldVersePathItems)
		{
			if (Collection->RemoveItemFromCollection(OldVersePathItem))
			{
				RemovedItemPaths.Add(OldVersePathItem);
			}
		}
		if (RemovedItemPaths.IsEmpty())
		{
			continue;
		}
		const bool bAddedNewItem = Collection->AddItemToCollection(NewItemPath);
		if (IsReadOnly(InGuard, CollectionKey.Type) || Collection->IsAutoGenerated())
		{
			// The container does not write this collection, so the change stays in memory, as in ReplaceObjectInCollections
			OutUpdatedCollections.AddUnique(CollectionKey);
			continue;
		}

		// A Verse path item has no redirector to replace it again at the next start, so the collection saves at once
		FText SaveError;
		constexpr bool bForceCommitToRevisionControl = false;
		if (!InternalSaveCollection(InGuard, Collection, &SaveError, bForceCommitToRevisionControl))
		{
			UE_LOGF(LogCollectionManager, Error, "Error saving collection '%ls' after a rename: %ls", *CollectionKey.Name.ToString(), *SaveError.ToString());
			if (bAddedNewItem)
			{
				Collection->RemoveItemFromCollection(NewItemPath);
			}
			for (const FCollectionItemPath& RemovedItemPath : RemovedItemPaths)
			{
				Collection->AddItemToCollection(RemovedItemPath);
			}
			continue;
		}
		CollectionFileCaches[CollectionKey.Type]->IgnoreFileModification(Collection->GetSourceFilename());
		OutUpdatedCollections.AddUnique(CollectionKey);
	}
}

bool FCollectionContainer::InternalSaveCollection(FCollectionScopeLock_Write& InGuard, const TSharedRef<FCollection>& CollectionRef, FText* OutError, bool bForceCommitToRevisionControl)
{
	if (!ensure(CollectionManager != nullptr))
	{
		return false;
	}

	TArray<FText> AdditionalChangelistText;

	// Give game specific editors a chance to add lines - do this under the lock because we don't expect re-entrancy
	CollectionManager->OnAddToCollectionCheckinDescriptionEvent().Broadcast(CollectionRef->GetCollectionName(), AdditionalChangelistText);

	// Give the source a chance to add lines
	AdditionalChangelistText.Append(CollectionSource->GetSourceControlCheckInDescription(CollectionRef->GetCollectionName()));

	// A save merges the newest revision of a shared collection, which can add Verse path items
	RequestVersePathAssetsSync();

	// Save the collection
	FText UnusedError;
	return CollectionRef->Save(AdditionalChangelistText, OutError ? *OutError : UnusedError, bForceCommitToRevisionControl);
}

#undef LOCTEXT_NAMESPACE
