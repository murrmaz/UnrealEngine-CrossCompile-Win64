// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/RingBuffer.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
// Defines WITH_SLATE_DEBUGGING, so it must be included unconditionally, never from inside the guard it
// defines, or the members below vanish while the .cpp still defines them.
#include "Debugging/SlateDebugging.h"
#include "Delegates/Delegate.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "WFCoreTypes.h"

class FWeakWidgetPath;
class FWidgetPath;
class SWidget;
struct FFocusEvent;
struct FSlateWidgetInvalidatedArgs;
struct FSlateWidgetStateChangedArgs;
struct FSlateBeginWidgetPaintArgs;

namespace UE::WidgetFinder
{
	class IStore;
	struct FRecord;
}

namespace UE::WidgetFinder::Private
{
	/** What a flush changed, so a reader holding a copy of the store patches it instead of re-reading. */
	struct FStoreUpdate
	{
		/** Ids written or deleted since the last update, the reader re-queries each to learn which. */
		TSet<FWidgetId> ChangedIds;

		/** Rows were added, removed or re-identified, so result lists and the graph change. */
		bool bStructural = false;

		/** The store was emptied and refilled, so ChangedIds is not a usable diff. */
		bool bReset = false;
	};

	/**
	 * Keeps the store a self-updating mirror of the live Slate tree. Game thread only.
	 *
	 * Rather than re-walk the tree every tick, it primes once on Start, from the flat widget registry where
	 * available and else a window walk, then listens to FSlateCoreDelegates invalidation, state change and paint
	 * events to re-extract only what changed. Each row's `detached` state is refreshed once a child order or the
	 * visible windows change. A slow-cadence reconcile refreshes it too, picks up arranged widgets that fell quiet,
	 * and prunes rows for destroyed widgets.
	 *
	 * The store admits every widget arranged at least once and seen under a window Slate can paint, never the
	 * pooled never-laid-out population, and never drops an arranged widget merely for detaching. A widget that
	 * left every such window keeps its row with the attributes last read, since reading them is no longer safe.
	 * Extraction and writes batch on a throttled ticker.
	 */
	class FCache
	{
	public:
		explicit FCache(IStore& InDB);
		~FCache();

		FCache(const FCache&) = delete;
		FCache& operator=(const FCache&) = delete;

		/** Subscribe to Slate events and prime the store. */
		void Start();

		/** Unsubscribe and clear the cached widget references. */
		void Stop();

		/**
		 * Called every frame by the owner, flushing when a backlog is draining or the cadence has elapsed, else
		 * returning at once. True when the store changed, OutUpdate saying how. Returns rather than broadcasts,
		 * so a consumer tearing the cache down in reaction is never inside one of its member functions.
		 * The time between two calls is taken as the frame time, which the flush budget grows with.
		 */
		bool Flush(FStoreUpdate& OutUpdate);

		/** Re-prime from the current live tree. Backs the panel's Refresh button. */
		void RequestReprime();

		/** Resolve a stored stable id back to a live widget, for highlighting. */
		TWeakPtr<const SWidget> ResolveWidget(FWidgetId StableId) const;

		/**
		 * The stable id of a live widget's row. Invalid when the widget has no row (unseen, ignored, gone),
		 * or when another widget holds its id until the next flush.
		 */
		FWidgetId FindWidgetId(const SWidget& Widget) const;

	private:
		struct FIdentity
		{
			/** Compact hash of Selector, the store's stable id. */
			FWidgetId Id;
			/** The parent's hash key, or invalid for a root. */
			FWidgetId ParentId;
			/** Canonical readable absolute selector path. */
			FString Selector;
			int32 Depth = 0;
			int32 SiblingIndex = INDEX_NONE;
			int32 TypeIndex = INDEX_NONE;
		};

		/** A child's place among its parent's children, overall and among those of its type. */
		struct FChildPosition
		{
			int32 SiblingIndex = INDEX_NONE;
			int32 TypeIndex = INDEX_NONE;
			int32 SameTypeCount = 0;
			FName Type;
		};

		/** One parent's children, indexed in a single pass so a burst over a wide panel is linear, not quadratic. */
		using FChildPositions = TMap<const SWidget*, FChildPosition>;

		/** Per-flush memo for ResolveIdentity: resolved identities plus each visited parent's child positions. */
		struct FIdentityMemo
		{
			TMap<const SWidget*, FIdentity> Identities;
			TMap<const SWidget*, FChildPositions> PositionsByParent;
		};

		/**
		 * What the cache last decided about a widget: the row it wrote, or that the widget is ignored. Both
		 * are worth recording, an unrecorded decision being re-made on every frame the widget paints.
		 */
		struct FKnownWidget
		{
			/** Invalid marks an ignored widget, which owns no row. */
			FWidgetId Id;
			/** Last extracted, so ReconcileDetached spots a flip without a store read. */
			bool bDetached = false;
			/** Liveness witness: the map's raw-pointer keys dangle, and the allocator reuses addresses. */
			TWeakPtr<const SWidget> Widget;
		};

		void Prime();
		void WalkForPrime(const TSharedRef<SWidget>& Widget);
		/**
		 * Queues a widget for the next flushes to read: with the new ones when nothing was decided about it yet,
		 * else with the known ones. Held until the flush is done reading when called from within one. Null is tolerated.
		 */
		void EnqueueDirty(const SWidget* Widget);

		/**
		 * Queues with the new ones a widget the caller already found unknown. Not held while a flush reads:
		 * the paint hook, its caller, reports the widget again on the next frame.
		 */
		void EnqueueNew(const SWidget& Widget);

		/** The store writes, recording each id into the pending update. */
		void UpsertRow(const FRecord& Record);
		void DeleteRow(FWidgetId StableId);

		/**
		 * Re-extract dirty widgets. True when the flush changed structure, not just a known widget's attributes.
		 * Stops past BudgetSeconds (0 is unlimited), leaving the rest pending and setting bOutBudgetExhausted.
		 */
		bool ProcessDirty(double BudgetSeconds, bool& bOutBudgetExhausted);

		/** Delete rows whose live widget expired. True if it removed anything, which is structural. */
		bool PruneDead();

		/**
		 * Keep each row's `detached` current: re-enqueues the widgets that left the visible windows (an inactive dock
		 * tab, a closed menu, a hidden tooltip) or came back. Checks every stored widget, so only once a child order or
		 * the visible windows changed, or the reconcile cadence asked.
		 * True if it enqueued any. ProcessDirty owns the writes, so that must not feed the flush broadcast.
		 */
		bool ReconcileDetached(double Now);

		/**
		 * Delete store rows no longer tracked in LiveById, enforcing that every stored id is a LiveById key.
		 * Orphans, rows stranded by id reuse during structural churn, are invisible to PruneDead, which only
		 * sweeps LiveById, and would leak until a manual Refresh. Slow cadence, true if it removed any.
		 */
		bool ReconcileOrphans();

		/**
		 * This widget's entry, or null when absent or stale. The single is-known test: a false positive hides
		 * the widget from the store until something invalidates it, which for one that paints once is never.
		 */
		const FKnownWidget* FindKnown(const SWidget* Widget) const;

		/** Whether a flush still has to read this widget. */
		bool IsWaiting(const TWeakPtr<const SWidget>& Widget) const;

		/** Drop entries describing no row, whose widget died or whose id left LiveById while it was not waiting. Both block discovery. */
		void SweepKnown();

		/**
		 * The visible top-level windows reachability is judged against. Empty when Slate is down.
		 * Asks for a detached check when they differ from the ones last collected.
		 */
		void CollectVisibleRoots(TSet<const SWidget*>& OutRoots);

		/**
		 * Widget's topmost ancestor, memoized so shared ancestry costs O(1) amortized.
		 *
		 * The single source of truth for tree position: `detached` is that root not being a visible window,
		 * and WindowTitle is read off the same root, so one walk answers both and they cannot disagree.
		 * ExtractRecord stores the state and ReconcileDetached detects flips from it, so a disagreement
		 * would re-enqueue every widget forever.
		 */
		static const SWidget* FindRoot(const SWidget& Widget, TMap<const SWidget*, const SWidget*>& Memo);

		/**
		 * True when Widget sits under a window Slate can paint: Root, its topmost ancestor from FindRoot, is a
		 * visible window, or one of its ancestors is a virtual window drawn off screen. A widget anywhere else is
		 * never laid out or painted, so nothing keeps the owners its attribute getters point at alive: the cache
		 * keeps its row and stops reading its attributes.
		 */
		static bool IsUnderPaintedWindow(const SWidget& Widget, const SWidget* Root, const TSet<const SWidget*>& VisibleRoots);

#if WITH_SLATE_DEBUGGING
		/**
		 * Enqueues non-ignored widgets from FSlateDebugging::GetAllWidgets() that KnownIds has not seen, so
		 * widgets which stopped painting or invalidating (collapsed content) still reach the store without a
		 * manual Refresh. Only those under a painted window, as ProcessDirty admits no other on a first sighting.
		 * Enqueue-only, so the result must not feed the flush broadcast.
		 */
		bool DiscoverNewWidgets();
#endif

		/**
		 * True if the widget or any ancestor carries the IgnoreWidgetTreeTag, excluding it and its subtree.
		 * The tool tags its own UI so the cache never mirrors itself back, and any widget can opt out the
		 * same way with only a SlateCore include. Memoized per flush.
		 */
		bool IsIgnored(const SWidget& Widget, TMap<const SWidget*, bool>& Memo) const;

		/**
		 * True when the UWidget behind the widget, or behind its nearest UMG-built ancestor, is gone or garbage.
		 * Slate built for a UWidget points into it (an SImage holds the UImage's brush), so once a compile
		 * reinstances or frees the UWidget, reading such a widget reads freed memory. Memoized per flush.
		 * A widget inside a menu is judged by the widget the menu was opened from (FPopupOwnerMetaData).
		 */
		static bool IsUMGOwnerGone(const SWidget& Widget, TMap<const SWidget*, bool>& Memo);

		FIdentity ResolveIdentity(const SWidget& Widget, FIdentityMemo& Memo);

		/**
		 * The slot a window holds among the live windows resolving to the same root segment, 0 for the first.
		 * Kept for as long as the window lives and its row is stored under it, so its id is stable,
		 * and windows that would share an id (two menus, a menu and its submenu) get one each.
		 * A window renamed since keeps the slot until it is extracted again under its new title.
		 */
		int32 ClaimRootSlot(const SWidget& Window, const FString& Segment);

		/** Child's position under Parent, indexing all of Parent's children on the first ask per flush. */
		static FChildPosition FindChildPosition(const SWidget& Parent, const SWidget& Child, FIdentityMemo& Memo);

		/**
		 * Copy the widget's metadata into OutRecord. VisibleRoots and RootMemo back its `detached`.
		 * Out of any painted window, bFocusable and Meta are left unset, for the caller to carry over.
		 */
		void ExtractRecord(
			const SWidget& Widget,
			const FIdentity& Identity,
			const TSet<const SWidget*>& VisibleRoots,
			TMap<const SWidget*, const SWidget*>& RootMemo,
			FRecord& OutRecord) const;

		void HandleWidgetInvalidated(const SWidget& Widget, const FSlateWidgetInvalidatedArgs& Args);
		void HandleWidgetStateChanged(const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args);
		void HandleBeginWidgetPaint(const SWidget& Widget, const FSlateBeginWidgetPaintArgs& Args);

		/**
		 * Queues every stored widget to be read again: a loading screen drives Slate from its own thread,
		 * and what it changed there was not reported.
		 */
		void HandleLoadingScreenFinished();

		/** Re-extract the widgets losing and gaining focus: a focus change is not reliably invalidated. */
		void HandleFocusChanging(
			const FFocusEvent& FocusEvent,
			const FWeakWidgetPath& OldFocusedWidgetPath,
			const TSharedPtr<SWidget>& OldFocusedWidget,
			const FWidgetPath& NewFocusedWidgetPath,
			const TSharedPtr<SWidget>& NewFocusedWidget);

		FDelegateHandle InvalidateHandle;
		FDelegateHandle StateChangedHandle;
		FDelegateHandle PaintHandle;
		FDelegateHandle FocusHandle;
		FDelegateHandle LoadingScreenFinishedHandle;

		IStore& DB;

		/**
		 * Widgets waiting to be read, each one once however many events name it. Queue holds them in the order
		 * they came and flushes take them from its front, as many flushes as its length takes, so a flush cut
		 * short hands nothing back. A widget leaves Waiting when it is read, so an event that follows has it
		 * read again.
		 */
		struct FPendingWidgets
		{
			/** The widgets of Queue, to tell whether one waits already. */
			TSet<TWeakPtr<const SWidget>> Waiting;
			TRingBuffer<TWeakPtr<const SWidget>> Queue;

			void Reset();
			void Add(const TWeakPtr<const SWidget>& Widget);

			/** Hands out the next widget to read, false when none is left. */
			bool TakeNext(TWeakPtr<const SWidget>& OutWidget);

			/** Frees the memory of a queue read to its end. Called once a flush is done reading. */
			void FreeIfEmpty();
		};

		/** Widgets seen via events that still need re-extraction. */
		FPendingWidgets PendingDirty;

		/**
		 * Widgets read before PendingDirty: those nothing was decided about yet, most of them seen by the paint
		 * hook with no row, and the children a flush was cut short before reading under a widget whose id changed.
		 * The first are enqueued at paint, after everything the frame invalidated, so in one queue a rebuilt subtree
		 * whose old rows were already pruned would wait for every known widget to be read again first.
		 */
		FPendingWidgets PendingNew;

		/**
		 * Widgets an event named while a flush was reading, eg: one that reading another invalidates. Queued once
		 * the flush is done reading, so the next one reads them, whether this flush had read them or not.
		 * A set: code that runs when a widget is read can report the same one many times.
		 */
		TSet<TWeakPtr<const SWidget>> EnqueuedWhileReading;

		/** A flush is reading its pending widgets. */
		bool bReadingPending = false;

		/**
		 * Parents whose children the next flush reads again, rather than mid-event: their child order was invalidated,
		 * or they never painted and their metadata changed.
		 */
		TSet<TWeakPtr<const SWidget>> PendingChildOrder;

		/** Widgets already decided about, stored or ignored, doubling as the is-known test via FindKnown. */
		TMap<const SWidget*, FKnownWidget> KnownIds;

		/** Stable id to live widget, for highlight resolution and prune sweeps. */
		TMap<FWidgetId, TWeakPtr<const SWidget>> LiveById;

		/** Windows by root selector segment, each at the slot ClaimRootSlot gave it. */
		TMap<FString, TArray<TWeakPtr<const SWidget>>> RootSlots;

		int64 FlushFrame = 0;

		double LastFlushSeconds = 0.0;

		/** When Flush was last called, whether it flushed or not. */
		double LastFlushCallSeconds = 0.0;

		/** The last flush ran out of budget, so the next frame flushes again instead of waiting out the cadence. */
		bool bDrainingBacklog = false;

		/** Flushes since the last reconcile sweeps, which run on a slow cadence. */
		int32 FlushesSinceReconcile = 0;

		/** When the reconcile sweeps or a prime last ran, to space the sweeps while a backlog flushes every frame. */
		double LastReconcileSeconds = 0.0;

		/** Orphans only form during structural ops, so the sweep is skipped while this is false. */
		bool bStructuralSinceReconcile = false;

		/** A child order or the visible windows changed since the last detached check, or the reconcile cadence asks for one. */
		bool bDetachedCheckPending = false;

		/** When the detached check last ran, to space it while the cache flushes every frame. */
		double LastDetachedCheckSeconds = 0.0;

		/** The visible windows last collected. */
		TArray<TWeakPtr<const SWidget>> LastVisibleWindows;

		/** Everything written since the last broadcast, which hands it over. */
		FStoreUpdate PendingUpdate;

		bool bReprimePending = false;
		bool bStarted = false;
	};
}
