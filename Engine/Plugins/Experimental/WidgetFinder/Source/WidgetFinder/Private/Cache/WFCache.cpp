// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Cache/WFCache.h"
#include "Algo/AllOf.h"
#include "Cache/WFIdentity.h"
#include "Debugging/SlateDebugging.h"
#include "Framework/Application/PopupOwnerMetaData.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "IWFCoreStore.h"
#include "Layout/Children.h"
#include "Layout/Geometry.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/EnumClassFlags.h"
#include "MoviePlayer.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "SlateCoreDelegates.h"
#include "Templates/Function.h"
#include "Traits/WFTraitRegistry.h"
#include "Traits/WFWindowState.h"
#include "Types/ISlateMetaData.h"
#include "Types/NavigationMetaData.h"
#include "Types/ReflectionMetadata.h"
#include "UObject/NameTypes.h"
#include "WFCoreRecord.h"
#include "WFLog.h"
#include "WFTags.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetFinder::Private
{
	namespace Cache
	{
		/** Flush cadence: changed widgets are re-extracted at most this often. */
		static TAutoConsoleVariable<float> CVarFlushIntervalSeconds(
			TEXT("WidgetFinder.FlushIntervalSeconds"),
			0.4f,
			TEXT("Seconds between Widget Finder cache flushes. Changed widgets are re-extracted and written to the store at most this often: lower is more live, higher batches more per transaction."),
			ECVF_Default);

		static float GetFlushIntervalSeconds()
		{
			return FMath::Max(CVarFlushIntervalSeconds.GetValueOnGameThread(), 0.0f);
		}

		/** Per-flush extraction budget: a window opening dirties thousands of widgets, spread over frames rather than one. */
		static TAutoConsoleVariable<float> CVarFlushBudgetSeconds(
			TEXT("WidgetFinder.FlushBudgetSeconds"),
			0.004f,
			TEXT("Seconds of widget extraction one Widget Finder cache flush may spend at least before deferring the rest to the next frame, see WidgetFinder.FlushBudgetFrameFraction. 0 drains everything in one flush."),
			ECVF_Default);

		/** On slow frames a fixed budget stores as many rows per frame, so fewer per second, just when most are waiting. */
		static TAutoConsoleVariable<float> CVarFlushBudgetFrameFraction(
			TEXT("WidgetFinder.FlushBudgetFrameFraction"),
			0.1f,
			TEXT("Share of the last frame's time one Widget Finder cache flush may spend, when that is more than WidgetFinder.FlushBudgetSeconds and up to 0.05 seconds. 0 keeps the budget fixed."),
			ECVF_Default);

		/** However slow the last frame was: a frame that loads for seconds must not buy a hitch of its own. */
		static constexpr double MaxFlushBudgetSeconds = 0.05;

		/** The budget of a flush that follows a frame of FrameSeconds, 0 being unlimited. */
		static double GetFlushBudgetSeconds(double FrameSeconds)
		{
			const double FixedSeconds = FMath::Max(CVarFlushBudgetSeconds.GetValueOnGameThread(), 0.0f);
			if (FixedSeconds <= 0.0)
			{
				return 0.0;
			}

			const double FrameFraction = FMath::Clamp(CVarFlushBudgetFrameFraction.GetValueOnGameThread(), 0.0f, 1.0f);
			return FMath::Max(FixedSeconds, FMath::Min(FrameFraction * FrameSeconds, MaxFlushBudgetSeconds));
		}

		/** Flushes between the reconcile sweeps: integrity checks, kept off the per-flush fast path. */
		static TAutoConsoleVariable<int32> CVarReconcileEveryNFlushes(
			TEXT("WidgetFinder.ReconcileEveryNFlushes"),
			5,
			TEXT("Widget Finder cache flushes between two reconcile sweeps (detached state, orphan rows, undiscovered widgets), at least that many flush intervals apart. Lower catches drift sooner at a linear cost per sweep."),
			ECVF_Default);

		static int32 GetReconcileEveryNFlushes()
		{
			return FMath::Max(CVarReconcileEveryNFlushes.GetValueOnGameThread(), 1);
		}

		/**
		 * The store admits only arranged widgets. The live registry also surfaces pooled ones, constructed
		 * but never laid out, carrying 0,0 geometry, unactionable and with no tree position to build an id
		 * from. Such a widget joins the store the moment it first paints.
		 */
		static bool HasBeenArranged(const SWidget& Widget)
		{
			return Widget.HasEverPainted();
		}

		static FString GetReflectionName(const SWidget& Widget)
		{
			const TSharedPtr<FReflectionMetaData> Meta = Widget.GetMetaData<FReflectionMetaData>();
			if (Meta.IsValid() && Meta->Name != NAME_None)
			{
				return Meta->Name.ToString();
			}
			return FString();
		}

		/**
		 * A stable, readable anchor for a selector segment: reflection name, else a tag, else nothing, the
		 * segment then relying on type and nthtype. Never content such as text or a brush, since the selector
		 * hash is the primary key and anchoring on content would change a widget's id every time its text
		 * did. Content stays queryable through the meta.
		 */
		static void GetBestAnchor(const SWidget& Widget, FString& OutKey, FString& OutValue)
		{
			OutKey.Reset();
			OutValue.Reset();

			const FString Name = GetReflectionName(Widget);
			if (!Name.IsEmpty())
			{
				OutKey = TEXT("name");
				OutValue = Name;
				return;
			}

			for (const TSharedRef<FTagMetaData>& Tag : Widget.GetAllMetaData<FTagMetaData>())
			{
				if (!Tag->Tag.IsNone())
				{
					OutKey = TEXT("tag");
					OutValue = Tag->Tag.ToString();
					return;
				}
			}
		}

		/**
		 * Root segment of a top-level window: anchored on its title, or on its window type when untitled,
		 * which tells a menu from a tooltip or a notification. An untitled virtual window has neither, so only its slot.
		 * Slot is its ClaimRootSlot, or INDEX_NONE to leave it out.
		 */
		static FString ComposeWindowSegment(const SWidget& Window, int32 Slot)
		{
			const SWindow& AsWindow = static_cast<const SWindow&>(Window);
			const FString Title = AsWindow.GetTitle().ToString();
			const int32 NthTypeArg = Slot > 0 ? Slot : INDEX_NONE;
			if (!Title.IsEmpty())
			{
				return Identity::ComposeSegment(Window.GetTypeAsString(), TEXT("windowtitle"), Title, NthTypeArg);
			}
			return Identity::ComposeSegment(Window.GetTypeAsString(), TEXT("windowtype"), GetWindowTypeText(AsWindow), NthTypeArg);
		}
	}

	FCache::FCache(IStore& InDB)
		: DB(InDB)
	{
	}

	FCache::~FCache()
	{
		Stop();
	}

	void FCache::Start()
	{
		if (bStarted)
		{
			return;
		}
		bStarted = true;

		InvalidateHandle = FSlateCoreDelegates::OnWidgetInvalidated().AddRaw(this, &FCache::HandleWidgetInvalidated);
		StateChangedHandle = FSlateCoreDelegates::OnWidgetStateChanged().AddRaw(this, &FCache::HandleWidgetStateChanged);
		PaintHandle = FSlateCoreDelegates::OnBeginWidgetPaint().AddRaw(this, &FCache::HandleBeginWidgetPaint);
		if (FSlateApplication::IsInitialized())
		{
			FocusHandle = FSlateApplication::Get().OnFocusChanging().AddRaw(this, &FCache::HandleFocusChanging);
		}
		if (IGameMoviePlayer* MoviePlayer = GetMoviePlayer())
		{
			LoadingScreenFinishedHandle = MoviePlayer->OnMoviePlaybackFinished().AddRaw(this, &FCache::HandleLoadingScreenFinished);
		}

		LastFlushSeconds = 0.0;
		LastFlushCallSeconds = 0.0;
		bDrainingBacklog = false;

		Prime();
	}

	void FCache::Stop()
	{
		if (!bStarted)
		{
			return;
		}
		bStarted = false;

		if (InvalidateHandle.IsValid())
		{
			FSlateCoreDelegates::OnWidgetInvalidated().Remove(InvalidateHandle);
			InvalidateHandle.Reset();
		}
		if (StateChangedHandle.IsValid())
		{
			FSlateCoreDelegates::OnWidgetStateChanged().Remove(StateChangedHandle);
			StateChangedHandle.Reset();
		}
		if (PaintHandle.IsValid())
		{
			FSlateCoreDelegates::OnBeginWidgetPaint().Remove(PaintHandle);
			PaintHandle.Reset();
		}
		if (FocusHandle.IsValid())
		{
			// The delegate dies with the application, so there is nothing to remove from after its shutdown.
			if (FSlateApplication::IsInitialized())
			{
				FSlateApplication::Get().OnFocusChanging().Remove(FocusHandle);
			}
			FocusHandle.Reset();
		}
		if (LoadingScreenFinishedHandle.IsValid())
		{
			// Destroyed before the engine exits, and its delegate with it.
			if (IGameMoviePlayer* MoviePlayer = GetMoviePlayer())
			{
				MoviePlayer->OnMoviePlaybackFinished().Remove(LoadingScreenFinishedHandle);
			}
			LoadingScreenFinishedHandle.Reset();
		}

		PendingDirty.Reset();
		PendingNew.Reset();
		EnqueuedWhileReading.Reset();
		PendingChildOrder.Reset();
		FTraitRegistry::Get().ResetWatchers();
		KnownIds.Reset();
		LiveById.Reset();
		RootSlots.Reset();
		FlushesSinceReconcile = 0;
		bStructuralSinceReconcile = false;
		bDetachedCheckPending = false;
		LastVisibleWindows.Reset();
		PendingUpdate = FStoreUpdate();
		bDrainingBacklog = false;
		// Else the next Start's own prime is immediately repeated by the first tick after it.
		bReprimePending = false;
	}

	void FCache::RequestReprime()
	{
		bReprimePending = true;
	}

	bool FCache::Flush(FStoreUpdate& OutUpdate)
	{
		const double Now = FPlatformTime::Seconds();
		const double FrameSeconds = LastFlushCallSeconds > 0.0 ? Now - LastFlushCallSeconds : 0.0;
		LastFlushCallSeconds = Now;

		if (!bDrainingBacklog && !bReprimePending
			&& Now - LastFlushSeconds < UE::WidgetFinder::Private::Cache::GetFlushIntervalSeconds())
		{
			return false;
		}
		LastFlushSeconds = Now;

		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::Flush);

		if (bReprimePending)
		{
			bReprimePending = false;
			Prime();
			// So the re-primed backlog drains from next frame at the budget rather than waiting out a cadence.
			bDrainingBacklog = true;
			return false;
		}

		// First, so a widget a watcher reports is extracted again by this very flush.
		FTraitRegistry::Get().FindChangedWidgets([this](const SWidget& Widget) { EnqueueDirty(&Widget); });

		bool bBudgetExhausted = false;
		DB.BeginTransaction();
		bool bStructural = ProcessDirty(UE::WidgetFinder::Private::Cache::GetFlushBudgetSeconds(FrameSeconds), bBudgetExhausted);
		bStructural |= PruneDead();
		bStructuralSinceReconcile |= bStructural;

		// After ProcessDirty and PruneDead, so LiveById already reflects this flush's adds and removes.
		// After a cut-short flush too: a UI that changes faster than the budget reads it leaves no other kind.
		// The time check keeps the sweeps at their usual rate while a backlog flushes every frame.
		bool bSwept = false;
		const int32 ReconcileEveryNFlushes = UE::WidgetFinder::Private::Cache::GetReconcileEveryNFlushes();
		const double ReconcileIntervalSeconds = ReconcileEveryNFlushes * UE::WidgetFinder::Private::Cache::GetFlushIntervalSeconds();
		++FlushesSinceReconcile;
		const bool bReconcile = FlushesSinceReconcile >= ReconcileEveryNFlushes && Now - LastReconcileSeconds >= ReconcileIntervalSeconds;
		if (bReconcile)
		{
			FlushesSinceReconcile = 0;
			LastReconcileSeconds = Now;

			// First, so the sweeps below read a clean map: PruneDead only cleans it when a widget died.
			SweepKnown();

			// For a detached change that nothing announced.
			bDetachedCheckPending = true;

			// Orphan rows PruneDead cannot see. Skipping the O(N) sweep when nothing structural happened
			// keeps idle and attribute-only churn free.
			if (bStructuralSinceReconcile)
			{
				bSwept |= ReconcileOrphans();
				bStructuralSinceReconcile = false;
			}

#if WITH_SLATE_DEBUGGING
			// Widgets that never paint or invalidate. Enqueue-only as well, and unconditional:
			// a new widget gives no structural signal.
			DiscoverNewWidgets();
#endif
		}

		// After the reads, which already update most of what moved, and at most once per flush interval: what it finds
		// makes the next frame flush, which would check again. The reconcile cadence waits for neither: a UI that
		// changes faster than the budget reads it always has some waiting.
		const bool bMayCheckDetached = !bBudgetExhausted && Now - LastDetachedCheckSeconds >= UE::WidgetFinder::Private::Cache::GetFlushIntervalSeconds();
		const bool bFoundDetached = (bReconcile || bMayCheckDetached) && ReconcileDetached(Now);

		DB.CommitTransaction();

		// The rest is read from the next frame on, so a burst drains in frames rather than cadences.
		bDrainingBacklog = bBudgetExhausted || bFoundDetached;

		// Only when something changed: a no-op sweep triggering RebuildVisibleRows would flicker and steal an open combo's focus.
		// Every write records its id, so pending ids are the change test. The structural flag lets the UI skip list rebuilds on attribute-only churn.
		if (PendingUpdate.bReset || !PendingUpdate.ChangedIds.IsEmpty())
		{
			PendingUpdate.bStructural |= bStructural || bSwept;
			OutUpdate = MoveTemp(PendingUpdate);
			PendingUpdate = FStoreUpdate();
			return true;
		}
		return false;
	}

	void FCache::Prime()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::Prime);

		// RootSlots is kept: a window alive across the re-prime keeps its slot, so its id.
		KnownIds.Reset();
		LiveById.Reset();
		PendingDirty.Reset();
		PendingNew.Reset();
		EnqueuedWhileReading.Reset();
		PendingChildOrder.Reset();
		FTraitRegistry::Get().ResetWatchers();
		FlushesSinceReconcile = 0;
		LastReconcileSeconds = FPlatformTime::Seconds();
		bStructuralSinceReconcile = false;
		DB.ClearAll();
		// Readers hold copies of the old store, so the next broadcast tells them to start over.
		PendingUpdate = FStoreUpdate();
		PendingUpdate.bReset = true;
		PendingUpdate.bStructural = true;

		// So a manual Refresh picks up styles registered since the last prime.
		FTraitRegistry::Get().InvalidateStyleIndex();

#if WITH_SLATE_DEBUGGING
		// Empty unless the engine is built with UE_SLATE_WITH_MEMBER_ATTRIBUTE_DEBUGGING=1 (see DiscoverNewWidgets),
		// so the window walk below is the normal path and a prime reaches only the visible tree.
		const TArray<const SWidget*>& AllWidgets = FSlateDebugging::GetAllWidgets();
		if (!AllWidgets.IsEmpty())
		{
			// ProcessDirty re-checks, but gating here avoids enqueuing the large never-painted population
			// only to drop it.
			int32 Enqueued = 0;
			for (const SWidget* Widget : AllWidgets)
			{
				if (Widget && UE::WidgetFinder::Private::Cache::HasBeenArranged(*Widget))
				{
					EnqueueDirty(Widget);
					++Enqueued;
				}
			}
			UE_LOGF(LogWidgetFinder, Log, "Primed from widget registry: %d arranged of %d widgets", Enqueued, AllWidgets.Num());
			return;
		}
#endif

		// Fallback: a one-time walk of the live window tree.
		if (FSlateApplication::IsInitialized())
		{
			TArray<TSharedRef<SWindow>> Windows;
			FSlateApplication::Get().GetAllVisibleWindowsOrdered(Windows);
			for (const TSharedRef<SWindow>& Window : Windows)
			{
				WalkForPrime(Window);
			}
			UE_LOGF(LogWidgetFinder, Log, "Primed from window walk: %d top-level windows", Windows.Num());
		}
	}

	void FCache::WalkForPrime(const TSharedRef<SWidget>& Widget)
	{
		// Recurse regardless, so an arranged child under an unpainted wrapper is still reached.
		if (UE::WidgetFinder::Private::Cache::HasBeenArranged(Widget.Get()))
		{
			EnqueueDirty(&Widget.Get());
		}

		// GetChildren omits some wrapper children, which left static widgets out of the prime in retained mode.
		FChildren* Children = Widget->Debug_GetChildrenForReflector();
		if (!Children)
		{
			return;
		}

		const int32 Num = Children->Num();
		for (int32 Index = 0; Index < Num; ++Index)
		{
			WalkForPrime(Children->GetChildAt(Index));
		}
	}

	void FCache::UpsertRow(const FRecord& Record)
	{
		DB.UpsertWidget(Record);
		PendingUpdate.ChangedIds.Add(Record.StableId);
	}

	void FCache::DeleteRow(FWidgetId StableId)
	{
		DB.DeleteWidget(StableId);
		PendingUpdate.ChangedIds.Add(StableId);
	}

	void FCache::EnqueueDirty(const SWidget* Widget)
	{
		// AsWeak asserts on a widget with no shared instance, and the global registry the prime walks can
		// hold widgets never wrapped in a TSharedPtr.
		if (Widget && Widget->DoesSharedInstanceExist())
		{
			// Held while a flush reads: queued now, a widget this flush has read already is skipped when its turn
			// comes, and what the event reports is lost.
			if (bReadingPending)
			{
				EnqueuedWhileReading.Add(Widget->AsWeak());
				return;
			}

			// In one list only, however the widget was noticed: the paint hook reports an unknown one too, and
			// waiting in both lists it would be read twice.
			FPendingWidgets& Pending = FindKnown(Widget) != nullptr ? PendingDirty : PendingNew;
			Pending.Add(Widget->AsWeak());
		}
	}

	void FCache::EnqueueNew(const SWidget& Widget)
	{
		if (Widget.DoesSharedInstanceExist())
		{
			PendingNew.Add(Widget.AsWeak());
		}
	}

	void FCache::FPendingWidgets::Reset()
	{
		Waiting.Reset();
		Queue.Empty();
	}

	void FCache::FPendingWidgets::Add(const TWeakPtr<const SWidget>& Widget)
	{
		bool bAlreadyWaiting = false;
		Waiting.Add(Widget, &bAlreadyWaiting);
		if (!bAlreadyWaiting)
		{
			Queue.Add(Widget);
		}
	}

	bool FCache::FPendingWidgets::TakeNext(TWeakPtr<const SWidget>& OutWidget)
	{
		if (Queue.IsEmpty())
		{
			return false;
		}

		OutWidget = Queue.PopFrontValue();
		Waiting.Remove(OutWidget);
		return true;
	}

	void FCache::FPendingWidgets::FreeIfEmpty()
	{
		if (Queue.IsEmpty())
		{
			// Not Reset, which keeps the storage: lists that held a whole editor's widgets would keep that memory.
			Queue.Empty();

			// Nothing waits any more. The entry of a widget that died can outlive its turn: dead widgets compare
			// equal, so taking one out of Waiting can remove another's.
			Waiting.Empty();
		}
	}

	bool FCache::ProcessDirty(double BudgetSeconds, bool& bOutBudgetExhausted)
	{
		bOutBudgetExhausted = false;
		// A child order alone still runs: a stored widget moved under a parent that never painted is only reached through it.
		if (PendingDirty.Queue.IsEmpty() && PendingNew.Queue.IsEmpty() && PendingChildOrder.IsEmpty())
		{
			return false;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::ProcessDirty);

		++FlushFrame;
		FIdentityMemo Memo;

		// Keeps IsIgnored's and IsUMGOwnerGone's ancestor walks O(1) amortized across one subtree's dirty widgets.
		TMap<const SWidget*, bool> IgnoreMemo;
		TMap<const SWidget*, bool> UMGOwnerGoneMemo;

		// Back each record's `detached` state and window title. Built once per flush and shared, after the
		// early-return above since an idle flush writes no record.
		TSet<const SWidget*> VisibleRoots;
		CollectVisibleRoots(VisibleRoots);
		TMap<const SWidget*, const SWidget*> RootMemo;

		// Set when this flush adds, removes or re-identifies a row, so the result list changes.
		bool bStructural = false;

		// A work queue, not a flat pass: an id change is a structural move, leaving descendants' selectors
		// and ParentIds stale, so their children are pushed to re-extract in the same flush. A visited set
		// processes each once and the cascade only flows downward, so it terminates. An unchanged id, the
		// common case, never cascades.
		// Those children are read first, then new widgets, then known ones, or a budgeted flush leaves the first
		// two without a row that says where they are for as many frames as the known widgets take to be read again.
		// The known ones then wait for as long as new ones come faster than the budget reads them: a missing row
		// hides its whole subtree from under(), where a row read late only shows an older state.
		// The pending widgets are read where they are, not copied here: once they are many, copying them in and
		// the rest back out on every flush costs more than the budget.
		TArray<TWeakPtr<const SWidget>> Cascade;
		int32 CascadeHead = 0;

		// Sized for what a budgeted flush reads, the pending widgets being read over several.
		TSet<const SWidget*> Visited;
		Visited.Reserve(FMath::Min(PendingNew.Queue.Num() + PendingDirty.Queue.Num(), 1024));

		auto ForEachChild = [](const SWidget& Parent, TFunctionRef<void(const SWidget&)> Visit)
		{
			if (FChildren* Children = const_cast<SWidget&>(Parent).Debug_GetChildrenForReflector())
			{
				const int32 Num = Children->Num();
				for (int32 ChildIndex = 0; ChildIndex < Num; ++ChildIndex)
				{
					const SWidget& Child = Children->GetChildAt(ChildIndex).Get();
					if (Child.DoesSharedInstanceExist())
					{
						Visit(Child);
					}
				}
			}
		};

		// Push a widget's children for re-extraction, after a change that leaves their rows stale.
		auto EnqueueChildren = [&Cascade, &ForEachChild](const SWidget& Parent)
		{
			ForEachChild(Parent, [&Cascade](const SWidget& Child)
			{
				Cascade.Add(Child.AsWeak());
			});
		};

		// Only the children that painted, the others having no row to refresh: a toolbar being built reports its
		// child order once per block added. An ignored child is read whether it painted or not: a stored widget
		// moved under it has a row to drop, nothing reports that widget itself, and reading the child reaches it.
		// So is a known one: it never painted, so it was marked as ignored, and may no longer be.
		for (const TWeakPtr<const SWidget>& WeakParent : PendingChildOrder)
		{
			if (const TSharedPtr<const SWidget> Parent = WeakParent.Pin())
			{
				ForEachChild(*Parent, [this, &IgnoreMemo](const SWidget& Child)
				{
					if (UE::WidgetFinder::Private::Cache::HasBeenArranged(Child) || FindKnown(&Child) != nullptr || IsIgnored(Child, IgnoreMemo))
					{
						EnqueueDirty(&Child);
					}
				});
			}
		}
		PendingChildOrder.Reset();

		// Drop the row a widget stopped owning, unless another widget already claimed the id this flush,
		// eg: two same-type siblings trading places, where the first one processed wrote the id the second leaves.
		auto ReleaseId = [this](FWidgetId Id, const SWidget& Widget)
		{
			const TWeakPtr<const SWidget>* Owner = LiveById.Find(Id);
			if (Owner == nullptr || Owner->HasSameObject(&Widget))
			{
				DeleteRow(Id);
				LiveById.Remove(Id);
			}
		};

		// The budget is for extraction, so its clock starts here and not before the setup above.
		const double StartSeconds = FPlatformTime::Seconds();

		// True once this flush has spent its budget. The pending widgets not read stay where they are, and the
		// children pushed and not read join those read first.
		auto EndIfOverBudget = [this, &Cascade, &CascadeHead, &bOutBudgetExhausted, StartSeconds, BudgetSeconds]()
		{
			if (BudgetSeconds <= 0.0 || FPlatformTime::Seconds() - StartSeconds <= BudgetSeconds)
			{
				return false;
			}

			for (; CascadeHead < Cascade.Num(); ++CascadeHead)
			{
				PendingNew.Add(Cascade[CascadeHead]);
			}
			bOutBudgetExhausted = true;
			return true;
		};

		// For a widget that must have no row, ignored or with its UMG owner gone: drops the row it has and records it
		// id-less, or the paint hook re-enqueues it (our own UI, notably) every frame it paints, leaving PendingNew
		// never empty and the store never idle while the panel is open.
		// The first time, with or without a row, its children follow, each dropping its own row the same way: one can be
		// stored under a parent that never was. The marker then means the subtree was told.
		// Returns true once the flush budget is spent, a deleted row being a store write as an extracted one is.
		auto DropRowAndMark = [this, &ReleaseId, &EnqueueChildren, &EndIfOverBudget, &bStructural](const SWidget& Widget, const TWeakPtr<const SWidget>& Weak)
		{
			const FKnownWidget* Prev = FindKnown(&Widget);
			const bool bHadRow = Prev != nullptr && Prev->Id.IsValid();
			const bool bAlreadyMarked = Prev != nullptr && !bHadRow;
			if (bHadRow)
			{
				ReleaseId(Prev->Id, Widget);
				bStructural = true;
			}
			if (!bAlreadyMarked)
			{
				EnqueueChildren(Widget);
			}
			KnownIds.Add(&Widget, FKnownWidget{ FWidgetId(), /*bDetached*/ false, Weak });
			FTraitRegistry::Get().ForgetWidget(Widget);

			return bHadRow && EndIfOverBudget();
		};

		// For a widget that has no row and may get one later: forgotten, for the paint hook to bring it back.
		// If it was marked as ignored so were its children, and nothing else would lift their markers.
		auto Forget = [this, &EnqueueChildren](const SWidget& Widget)
		{
			const FKnownWidget* Prev = FindKnown(&Widget);
			const bool bHadMarker = Prev != nullptr && !Prev->Id.IsValid();
			KnownIds.Remove(&Widget);
			if (bHadMarker)
			{
				EnqueueChildren(Widget);
			}
		};

		auto TakeNext = [this, &Cascade, &CascadeHead](TWeakPtr<const SWidget>& OutWidget)
		{
			if (CascadeHead < Cascade.Num())
			{
				OutWidget = MoveTemp(Cascade[CascadeHead++]);
				return true;
			}
			return PendingNew.TakeNext(OutWidget) || PendingDirty.TakeNext(OutWidget);
		};

		bReadingPending = true;

		TWeakPtr<const SWidget> Current;
		while (TakeNext(Current))
		{
			const TSharedPtr<const SWidget> Pinned = Current.Pin();
			if (!Pinned.IsValid())
			{
				continue;
			}

			const SWidget& Widget = *Pinned;

			bool bAlreadyVisited = false;
			Visited.Add(&Widget, &bAlreadyVisited);
			if (bAlreadyVisited)
			{
				continue;
			}

			// Notably our own UI: else the trait reads our list cells back into the store, growing every refresh.
			if (IsIgnored(Widget, IgnoreMemo))
			{
				// A widget stored before it became ignored (reparented under our own UI, or tagged after its
				// first extraction) drops its row now, or it would stay queryable until destroyed.
				if (DropRowAndMark(Widget, Current))
				{
					break;
				}
				continue;
			}

			// Before anything reads the widget: once its UWidget is gone, its attributes may point into freed memory.
			// Dropped and recorded id-less as an ignored widget is, the subtree following the same way,
			// and a widget a recompile rebuilds is a new widget, discovered as usual.
			if (IsUMGOwnerGone(Widget, UMGOwnerGoneMemo))
			{
				if (DropRowAndMark(Widget, Current))
				{
					break;
				}
				continue;
			}

			// The first admission gate, however a widget got enqueued. The paint hook re-enqueues on the
			// frame it paints, so a genuine widget joins one flush later.
			if (!UE::WidgetFinder::Private::Cache::HasBeenArranged(Widget))
			{
				Forget(Widget);
				continue;
			}

			// Out of any painted window the attributes are not read (see IsUnderPaintedWindow), so the row keeps
			// what the last extraction read. A widget with no row of its own is not admitted: it is forgotten,
			// for the paint hook to bring it back once it is painted. That includes a widget whose id another
			// one has claimed since, eg: new content shown in its place. Its last read was overwritten with
			// that widget's, so nothing is left to keep, and reading it again is what this avoids.
			FRecord LastRead;
			bool bKeepLastRead = false;
			if (!IsUnderPaintedWindow(Widget, FindRoot(Widget, RootMemo), VisibleRoots))
			{
				const FKnownWidget* Stored = FindKnown(&Widget);
				const TWeakPtr<const SWidget>* Owner = Stored != nullptr && Stored->Id.IsValid() ? LiveById.Find(Stored->Id) : nullptr;
				bKeepLastRead = Owner != nullptr && Owner->HasSameObject(&Widget) && DB.QueryRow(Stored->Id, LastRead);
				if (!bKeepLastRead)
				{
					Forget(Widget);
					continue;
				}
			}

			const FIdentity Identity = ResolveIdentity(Widget, Memo);
			if (!Identity.Id.IsValid())
			{
				continue;
			}

			FRecord Record;
			ExtractRecord(Widget, Identity, VisibleRoots, RootMemo, Record);
			if (bKeepLastRead)
			{
				Record.bFocusable = LastRead.bFocusable;
				Record.Meta = MoveTemp(LastRead.Meta);

				// Plain state is read again, running no widget code: a minimized window stops being the active one.
				FTraitRegistry::Get().RefreshUnpaintedWidget(Widget, Record.Meta);
			}
			UpsertRow(Record);

			// On an id change, drop the row this widget used to own, so the store accumulates no orphans for
			// a live widget, PruneDead only catching dead ones. Read Prev before the Add below, which rehashes.
			// Through FindKnown, or a stale entry would have us delete another widget's id. An id-less one is
			// an ignore marker, so a widget that stops being ignored counts as first-time, not as an id change.
			const FKnownWidget* Prev = FindKnown(&Widget);
			const bool bHadRow = Prev != nullptr && Prev->Id.IsValid();
			const bool bHadMarker = Prev != nullptr && !bHadRow;

			bool bIdChanged = false;
			if (bHadRow && Prev->Id != Identity.Id)
			{
				bIdChanged = true;
				ReleaseId(Prev->Id, Widget);
			}

			// Structural when the row is new, moved, or back after another widget took its id and left it.
			// Otherwise only unshown attributes are refreshed.
			if (!bHadRow || bIdChanged || !LiveById.Contains(Identity.Id))
			{
				bStructural = true;
			}

			KnownIds.Add(&Widget, FKnownWidget{ Identity.Id, Record.bDetached, Current });

			// The id's previous owner, when it is another widget left out of any painted window (eg: in the closed
			// editor this one replaces), is forgotten as it would be if read now. Nothing else retires its entry
			// while the widget lives, and the paint hook brings it back if it paints again.
			const TWeakPtr<const SWidget>* PreviousOwner = LiveById.Find(Identity.Id);
			if (PreviousOwner != nullptr && !PreviousOwner->HasSameObject(&Widget))
			{
				const TSharedPtr<const SWidget> Previous = PreviousOwner->Pin();
				if (Previous.IsValid() && !IsUnderPaintedWindow(*Previous, FindRoot(*Previous, RootMemo), VisibleRoots))
				{
					KnownIds.Remove(Previous.Get());
				}
			}
			LiveById.Add(Identity.Id, Current);

			// The widget moved, so descendants' selectors, built from the ancestor path, and ParentIds are
			// stale. Without this, re-docking a subtree orphans its inner widgets until a manual refresh.
			// A widget leaving an id-less marker (no longer ignored, or moved out of a subtree whose UMG owner is gone)
			// has descendants that hold the same marker, and the paint hook never enqueues a marked widget.
			if (bIdChanged || bHadMarker)
			{
				EnqueueChildren(Widget);
			}

			// Only a store write can blow the budget.
			if (EndIfOverBudget())
			{
				break;
			}
		}

		bReadingPending = false;
		PendingNew.FreeIfEmpty();
		PendingDirty.FreeIfEmpty();

		for (const TWeakPtr<const SWidget>& Weak : EnqueuedWhileReading)
		{
			EnqueueDirty(Weak.Pin().Get());
		}
		EnqueuedWhileReading.Reset();

		return bStructural;
	}

	bool FCache::PruneDead()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::PruneDead);

		TArray<FWidgetId> DeadIds;
		for (const TPair<FWidgetId, TWeakPtr<const SWidget>>& Entry : LiveById)
		{
			if (!Entry.Value.IsValid())
			{
				DeadIds.Add(Entry.Key);
			}
		}

		if (DeadIds.IsEmpty())
		{
			return false;
		}

		for (const FWidgetId DeadId : DeadIds)
		{
			DeleteRow(DeadId);
			LiveById.Remove(DeadId);
		}

		SweepKnown();
		return true;
	}

	const FCache::FKnownWidget* FCache::FindKnown(const SWidget* Widget) const
	{
		const FKnownWidget* Known = KnownIds.Find(Widget);

		// SweepKnown drops stale entries, not this, which stays const for the paint hook. IsValid does not
		// pin, so a probe costs about what the raw Find did.
		return (Known != nullptr && Known->Widget.IsValid()) ? Known : nullptr;
	}

	bool FCache::IsWaiting(const TWeakPtr<const SWidget>& Widget) const
	{
		return PendingNew.Waiting.Contains(Widget) || PendingDirty.Waiting.Contains(Widget);
	}

	void FCache::SweepKnown()
	{
		// An entry with no row left hides its widget from discovery, or a new widget at a dead one's address.
		// An ignore marker names no row, so only death retires it.
		// A waiting widget keeps its entry: its read needs the old id to see that it moved, and its children with it.
		for (TMap<const SWidget*, FKnownWidget>::TIterator It(KnownIds); It; ++It)
		{
			const FKnownWidget& Known = It.Value();
			const bool bRowGone = Known.Id.IsValid() && !LiveById.Contains(Known.Id);
			if (!Known.Widget.IsValid() || (bRowGone && !IsWaiting(Known.Widget)))
			{
				It.RemoveCurrent();
			}
		}

		// A segment no live window resolves to any more, eg: a title that was only shown once.
		for (TMap<FString, TArray<TWeakPtr<const SWidget>>>::TIterator It(RootSlots); It; ++It)
		{
			if (!It.Value().ContainsByPredicate([](const TWeakPtr<const SWidget>& Window) { return Window.IsValid(); }))
			{
				It.RemoveCurrent();
			}
		}
	}

	void FCache::CollectVisibleRoots(TSet<const SWidget*>& OutRoots)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::CollectVisibleRoots);

		OutRoots.Reset();
		if (!FSlateApplication::IsInitialized())
		{
			return;
		}

		// The roots a re-prime would walk. A tracked widget is present exactly when its topmost ancestor is one of these.
		TArray<TSharedRef<SWindow>> VisibleWindows;
		FSlateApplication::Get().GetAllVisibleWindowsOrdered(VisibleWindows);
		OutRoots.Reserve(VisibleWindows.Num());
		for (const TSharedRef<SWindow>& Window : VisibleWindows)
		{
			OutRoots.Add(&Window.Get());
		}

		// Slate does not say when a window is hidden, minimized or shown again, so the visible ones are compared.
		// Each time, since rows are stored from this list and the windows can be back to what they were by the next check.
		// Through weak pointers: a new window can take the address of a closed one.
		const bool bSameWindows = LastVisibleWindows.Num() == OutRoots.Num()
			&& Algo::AllOf(LastVisibleWindows, [&OutRoots](const TWeakPtr<const SWidget>& Window) { return OutRoots.Contains(Window.Pin().Get()); });
		if (!bSameWindows)
		{
			bDetachedCheckPending = true;
			LastVisibleWindows.Reset(OutRoots.Num());
			for (const SWidget* Window : OutRoots)
			{
				LastVisibleWindows.Add(Window->AsWeak());
			}
		}
	}

	bool FCache::IsUnderPaintedWindow(const SWidget& Widget, const SWidget* Root, const TSet<const SWidget*>& VisibleRoots)
	{
		if (VisibleRoots.Contains(Root))
		{
			return true;
		}

		// A virtual window is drawn off screen (widget components, widget renderers), so it is never a visible root.
		// It is not always the topmost ancestor either: a widget component parents its window to the game viewport.
		for (const SWidget* Current = &Widget; Current != nullptr; Current = Current->GetParentWidget().Get())
		{
			if (Current->Advanced_IsWindow() && static_cast<const SWindow*>(Current)->IsVirtualWindow())
			{
				return true;
			}
		}
		return false;
	}

	const SWidget* FCache::FindRoot(const SWidget& Widget, TMap<const SWidget*, const SWidget*>& Memo)
	{
		// Memoized so shared ancestry across the many tested widgets is O(1) amortized, the same shape as
		// IsIgnored's walk, and each step pins a shared pointer so the saved walks are not free.
		TArray<const SWidget*, TInlineAllocator<32>> Chain;
		const SWidget* Root = &Widget;
		for (;;)
		{
			if (const SWidget* const* Cached = Memo.Find(Root))
			{
				Root = *Cached;
				break;
			}
			Chain.Add(Root);

			const SWidget* Parent = Root->GetParentWidget().Get();
			if (Parent == nullptr)
			{
				break;
			}
			Root = Parent;
		}
		for (const SWidget* Node : Chain)
		{
			Memo.Add(Node, Root);
		}
		return Root;
	}

	bool FCache::ReconcileDetached(double Now)
	{
		if (LiveById.IsEmpty() || !FSlateApplication::IsInitialized())
		{
			return false;
		}

		// First, as it asks for a check when the windows changed.
		TSet<const SWidget*> VisibleRoots;
		CollectVisibleRoots(VisibleRoots);
		if (!bDetachedCheckPending)
		{
			return false;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::ReconcileDetached);

		bDetachedCheckPending = false;
		LastDetachedCheckSeconds = Now;

		TMap<const SWidget*, const SWidget*> RootMemo;

		// Re-enqueue every widget whose live state differs from the last extracted one. Slate names the parent that
		// lost a child, not the child nor what it took along, so all of LiveById is walked.
		// Uses the SAME root primitive ExtractRecord does, or a re-extract would disagree and re-enqueue forever.
		int32 Enqueued = 0;
		for (const TPair<FWidgetId, TWeakPtr<const SWidget>>& Entry : LiveById)
		{
			const TSharedPtr<const SWidget> Pinned = Entry.Value.Pin();
			if (!Pinned.IsValid())
			{
				continue; // expired: PruneDead owns these
			}

			const SWidget* Widget = Pinned.Get();
			const FKnownWidget* Known = FindKnown(Widget);
			if (Known == nullptr)
			{
				continue; // no last-known state to compare; discovery or ProcessDirty will establish it
			}

			const bool bDetached = !VisibleRoots.Contains(FindRoot(*Pinned, RootMemo));
			if (bDetached != Known->bDetached)
			{
				// Enqueue only: ProcessDirty is the single writer of the flag.
				EnqueueDirty(Widget);
				++Enqueued;
			}
		}

		return Enqueued > 0;
	}

	bool FCache::ReconcileOrphans()
	{
		// Invariant: every stored id is a LiveById key. Structural churn can transiently map two widgets to
		// one id and strand a row whose id is no longer tracked, which PruneDead never sees since it only
		// sweeps LiveById. Deleting untracked ids restores the invariant and removes only true orphans: a
		// colliding id still owned by a live widget stays a LiveById key through the surviving owner.
		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::ReconcileOrphans);

		TArray<FWidgetId> AllIds;
		DB.QueryAllIds(AllIds);

		int32 Removed = 0;
		for (const FWidgetId Id : AllIds)
		{
			if (!LiveById.Contains(Id))
			{
				DeleteRow(Id);
				++Removed;
			}
		}

		if (Removed > 0)
		{
			// The rows are gone, so any entry still naming one would gate its widget out of discovery.
			SweepKnown();
			UE_LOGF(LogWidgetFinder, Verbose, "Reconciled %d orphan widget rows", Removed);
		}
		return Removed > 0;
	}

#if WITH_SLATE_DEBUGGING
	bool FCache::DiscoverNewWidgets()
	{
		// GetAllWidgets is the authoritative construction registry, every SWidget adding itself in its ctor.
		// The event hooks only catch widgets that paint or invalidate, so an *arranged* widget going quiet
		// afterwards (a background dock tab, a collapsed section) would be absent until a manual Refresh.
		// Only arranged widgets, never the pooled population, so this re-enqueues no junk each cadence.
		//
		// Inert in a normal build: the registry needs UE_SLATE_WITH_MEMBER_ATTRIBUTE_DEBUGGING=1, which
		// defaults to 0 and gates UE_WITH_SLATE_DEBUG_WIDGETLIST, so GetAllWidgets hands back a static empty
		// array and this returns on the next line. Kept because it costs nothing when compiled out and is the
		// only thing that converges the store to widgets no event ever mentions. Enable the flag to get it.
		const TArray<const SWidget*>& AllWidgets = FSlateDebugging::GetAllWidgets();
		if (AllWidgets.IsEmpty())
		{
			return false;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::DiscoverNewWidgets);

		// Shared across the sweep, keeping the ignore and root ancestor walks O(1) amortized.
		TMap<const SWidget*, bool> IgnoreMemo;
		TMap<const SWidget*, const SWidget*> RootMemo;
		TSet<const SWidget*> VisibleRoots;
		CollectVisibleRoots(VisibleRoots);

		int32 EnqueuedCount = 0;
		for (const SWidget* Widget : AllWidgets)
		{
			// Cheapest rejection first: an already-tracked widget, the steady-state majority, is one probe.
			if (Widget == nullptr || FindKnown(Widget) != nullptr)
			{
				continue;
			}

			// Before the costlier IsIgnored walk, so the sweep never re-enqueues the pooled population.
			if (!UE::WidgetFinder::Private::Cache::HasBeenArranged(*Widget))
			{
				continue;
			}

			// Only for a first sighting: ProcessDirty records an ignore marker, so FindKnown above catches
			// every widget a flush has already looked at.
			if (IsIgnored(*Widget, IgnoreMemo))
			{
				continue;
			}

			// ProcessDirty does not admit a widget out of any painted window on a first sighting, so enqueuing
			// one here would bring it back every cadence. The paint hook finds it once it is painted.
			if (!IsUnderPaintedWindow(*Widget, FindRoot(*Widget, RootMemo), VisibleRoots))
			{
				continue;
			}

			EnqueueDirty(Widget);
			++EnqueuedCount;
		}

		// One-time visibility into the steady-state cost: the walked-but-never-enqueued gap should be
		// bounded, in the hundreds, not pathological.
		static int32 DiscoverLogBudget = 3;
		if (DiscoverLogBudget > 0)
		{
			--DiscoverLogBudget;
			UE_LOGF(LogWidgetFinder, Log,
				"Discovery sweep: registry=%d known=%d enqueued=%d",
				AllWidgets.Num(), KnownIds.Num(), EnqueuedCount);
		}

		return EnqueuedCount > 0;
	}
#endif

	FCache::FChildPosition FCache::FindChildPosition(const SWidget& Parent, const SWidget& Child, FIdentityMemo& Memo)
	{
		FChildPositions* Positions = Memo.PositionsByParent.Find(&Parent);
		if (Positions == nullptr)
		{
			Positions = &Memo.PositionsByParent.Add(&Parent);

			// The reflector-grade child set, so this matches what the prime walk sees.
			if (FChildren* Children = const_cast<SWidget&>(Parent).Debug_GetChildrenForReflector())
			{
				const int32 Num = Children->Num();
				Positions->Reserve(Num);
				TMap<FName, int32> CountByType;
				for (int32 Index = 0; Index < Num; ++Index)
				{
					const SWidget& Sibling = Children->GetChildAt(Index).Get();
					FChildPosition& Position = Positions->Add(&Sibling);
					Position.SiblingIndex = Index;
					Position.Type = Sibling.GetType();
					Position.TypeIndex = CountByType.FindOrAdd(Position.Type)++;
				}
				for (TPair<const SWidget*, FChildPosition>& Pair : *Positions)
				{
					Pair.Value.SameTypeCount = CountByType[Pair.Value.Type];
				}
			}
		}

		const FChildPosition* Found = Positions->Find(&Child);
		return Found != nullptr ? *Found : FChildPosition();
	}

	int32 FCache::ClaimRootSlot(const SWidget& Window, const FString& Segment)
	{
		TArray<TWeakPtr<const SWidget>>& Slots = RootSlots.FindOrAdd(Segment);

		int32 FreeSlot = INDEX_NONE;
		for (int32 Slot = 0; Slot < Slots.Num(); ++Slot)
		{
			const TSharedPtr<const SWidget> Holder = Slots[Slot].Pin();
			if (Holder.Get() == &Window)
			{
				return Slot;
			}

			if (FreeSlot != INDEX_NONE)
			{
				continue;
			}

			// A holder that died has left its slot. One whose title changed leaves it once its row has moved too:
			// until that window is extracted again its row and content are still stored under this slot's id,
			// and a window taking the slot would overwrite them.
			bool bHasLeft = !Holder.IsValid();
			if (!bHasLeft && Cache::ComposeWindowSegment(*Holder, INDEX_NONE) != Segment)
			{
				const FKnownWidget* Known = FindKnown(Holder.Get());
				bHasLeft = Known == nullptr || Known->Id != Identity::HashSelector(TEXT("/") + Cache::ComposeWindowSegment(Window, Slot));
			}
			if (bHasLeft)
			{
				FreeSlot = Slot;
			}
		}

		if (FreeSlot == INDEX_NONE)
		{
			FreeSlot = Slots.AddDefaulted();
		}
		Slots[FreeSlot] = Window.AsWeak();
		return FreeSlot;
	}

	FCache::FIdentity FCache::ResolveIdentity(const SWidget& Widget, FIdentityMemo& Memo)
	{
		using namespace Cache;

		if (const FIdentity* Cached = Memo.Identities.Find(&Widget))
		{
			return *Cached;
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::ResolveIdentity);

		FIdentity Result;

		const FName TypeName = Widget.GetType();

		const TSharedPtr<SWidget> Parent = Widget.GetParentWidget();
		if (!Parent.IsValid())
		{
			if (Widget.Advanced_IsWindow())
			{
				// Untitled windows, or two with one title, would all share an id, each overwriting the others' row
				// and gathering their content under it. The slot keeps them apart.
				const int32 Slot = ClaimRootSlot(Widget, Cache::ComposeWindowSegment(Widget, INDEX_NONE));
				Result.Selector = TEXT("/") + Cache::ComposeWindowSegment(Widget, Slot);
				Result.TypeIndex = Slot;
			}
			else
			{
				FString AnchorKey;
				FString AnchorValue;
				GetBestAnchor(Widget, AnchorKey, AnchorValue);
				Result.Selector = TEXT("/") + UE::WidgetFinder::Private::Identity::ComposeSegment(TypeName.ToString(), AnchorKey, AnchorValue, INDEX_NONE);
				Result.TypeIndex = 0;
			}
			Result.Depth = 0;
			Result.SiblingIndex = 0;
		}
		else
		{
			const FIdentity ParentIdentity = ResolveIdentity(*Parent, Memo);

			const FChildPosition Position = FindChildPosition(*Parent, Widget, Memo);
			Result.TypeIndex = Position.TypeIndex;

			FString AnchorKey;
			FString AnchorValue;
			GetBestAnchor(Widget, AnchorKey, AnchorValue);

			// nthtype only when siblings share this type, type alone being unique otherwise. An anchor, when
			// present, is kept regardless, for readability.
			const int32 NthTypeArg = (Position.SameTypeCount >= 2) ? Result.TypeIndex : INDEX_NONE;
			const FString Segment = UE::WidgetFinder::Private::Identity::ComposeSegment(TypeName.ToString(), AnchorKey, AnchorValue, NthTypeArg);

			Result.Selector = ParentIdentity.Selector + TEXT("/") + Segment;
			Result.ParentId = ParentIdentity.Id;
			Result.Depth = ParentIdentity.Depth + 1;
			Result.SiblingIndex = Position.SiblingIndex;
		}

		Result.Id = UE::WidgetFinder::Private::Identity::HashSelector(Result.Selector);

		Memo.Identities.Add(&Widget, Result);
		return Result;
	}

	void FCache::ExtractRecord(
		const SWidget& Widget,
		const FIdentity& Identity,
		const TSet<const SWidget*>& VisibleRoots,
		TMap<const SWidget*, const SWidget*>& RootMemo,
		FRecord& OutRecord) const
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(WidgetFinder::FCache::ExtractRecord);

		OutRecord.StableId = Identity.Id;
		OutRecord.ParentId = Identity.ParentId;
		OutRecord.Depth = Identity.Depth;
		OutRecord.SiblingIndex = Identity.SiblingIndex;
		OutRecord.TypeIndex = Identity.TypeIndex;
		OutRecord.LastSeenFrame = FlushFrame;

		OutRecord.Type = Widget.GetType().ToString();

		const FString ReflectionName = UE::WidgetFinder::Private::Cache::GetReflectionName(Widget);
		OutRecord.Name = ReflectionName.IsEmpty() ? OutRecord.Type : ReflectionName;

		// The canonical selector path doubles as a readable identity and a valid query.
		OutRecord.Path = Identity.Selector;

		// One memoized walk answers both the window title and `detached`, keeping them consistent by
		// construction. The title comes off the root even when that root is not a *visible* window, so a
		// detached widget stays findable by the window it belongs to.
		const SWidget* Root = FindRoot(Widget, RootMemo);
		if (Root != nullptr && Root->Advanced_IsWindow())
		{
			OutRecord.WindowTitle = static_cast<const SWindow*>(Root)->GetTitle().ToString();
		}

		// State: what the widget is right now.
		OutRecord.bVisible = Widget.GetVisibility().IsVisible();
		OutRecord.bEnabled = Widget.IsEnabled();
		OutRecord.bHovered = Widget.IsHovered();
		OutRecord.bFocused = Widget.HasAnyUserFocus().IsSet();
		// The same root ReconcileDetached compares against, so the two never disagree. A disagreement
		// would re-enqueue this widget every cadence, forever.
		OutRecord.bDetached = !VisibleRoots.Contains(Root);
		// The reads that run widget code, a virtual below and the trait extractors at the end. The others above
		// and below are cached values.
		const bool bReadAttributes = IsUnderPaintedWindow(Widget, Root, VisibleRoots);
		// Capability: what the widget can be. navigable is derived at query time, so it is not stored.
		if (bReadAttributes)
		{
			OutRecord.bFocusable = Widget.SupportsKeyboardFocus();
		}
		OutRecord.bHoverable = Widget.GetVisibility().IsHitTestVisible();
		OutRecord.bHasCustomNav = Widget.GetMetaData<FNavigationMetaData>().IsValid();

		// tag, isa and tooltip are universal meta, from the trait registry's SWidget base extractor, applied
		// by the Apply below.

		const FGeometry& Geometry = Widget.GetCachedGeometry();
		const FVector2f Position = Geometry.GetAbsolutePosition();
		const FVector2f LocalSize = Geometry.GetLocalSize();
		// Absolute size shares Position's render space, both applying the accumulated transform, keeping the
		// position() hit-test rect correct on DPI-scaled monitors. Local size stays, for size().
		const FVector2f AbsoluteSize = Geometry.GetAbsoluteSize();
		OutRecord.PosX = static_cast<float>(Position.X);
		OutRecord.PosY = static_cast<float>(Position.Y);
		OutRecord.SizeX = static_cast<float>(LocalSize.X);
		OutRecord.SizeY = static_cast<float>(LocalSize.Y);
		OutRecord.AbsSizeX = static_cast<float>(AbsoluteSize.X);
		OutRecord.AbsSizeY = static_cast<float>(AbsoluteSize.Y);

		// "<absolute path>:line", Slate storing the compiler's __FILE__, so `src` globs it. NAME_None outside
		// non-shipping builds, where it stays empty and `src` simply never matches.
		const FName Created = Widget.GetCreatedInLocation();
		if (!Created.IsNone())
		{
			OutRecord.SourceLocation = FString::Printf(TEXT("%s:%d"), *Created.GetPlainNameString(), Created.GetNumber());
		}

		// The trait extractors evaluate bound attributes (text, tooltip, checked state, brush). Their getters
		// assume the widget is still in its view, as it is whenever Slate lays it out and paints it: a row that
		// outlived its view dereferences an owner that is gone.
		if (bReadAttributes)
		{
			FTraitRegistry::Get().Apply(Widget, OutRecord.Meta);
		}
	}

	bool FCache::IsIgnored(const SWidget& Widget, TMap<const SWidget*, bool>& Memo) const
	{
		// Ignored if the widget or any ancestor carries the marker. Ignoring propagates down a subtree, so every
		// widget on the chain shares the outcome and is recorded, stopping at the first one already decided this flush.
		TArray<const SWidget*, TInlineAllocator<32>> Chain;
		bool bIgnored = false;
		for (const SWidget* Current = &Widget; Current != nullptr; Current = Current->GetParentWidget().Get())
		{
			if (const bool* Cached = Memo.Find(Current))
			{
				bIgnored = *Cached;
				break;
			}

			Chain.Add(Current);

			// Every FTagMetaData, not just the first, or ours hides behind another system's tag.
			// GetAllMetaData allocates nothing on the common path, where a widget carries no tag.
			bool bTagged = false;
			for (const TSharedRef<FTagMetaData>& Tag : Current->GetAllMetaData<FTagMetaData>())
			{
				if (Tag->Tag == IgnoreWidgetTreeTag)
				{
					bTagged = true;
					break;
				}
			}
			if (bTagged)
			{
				bIgnored = true;
				break;
			}
		}

		for (const SWidget* Node : Chain)
		{
			Memo.Add(Node, bIgnored);
		}
		return bIgnored;
	}

	bool FCache::IsUMGOwnerGone(const SWidget& Widget, TMap<const SWidget*, bool>& Memo)
	{
		// The nearest widget UMG built decides: Slate children a widget makes for itself (an SButton's content border)
		// carry no metadata but point into the same UWidget's style.
		// A widget with no UMG ancestor is Slate-owned and never gone.
		// Weak pointer checks only, nothing behind them is read.
		// A menu's content is parented to its own window or popup layer, so the walk goes on from the widget
		// the menu was opened from: a combo box's rows read the style of the UWidget that owns the combo box.
		// A widget UMG built inside the menu is decided by its own UWidget, which it reads, not by the menu owner.
		// This only gates reads of dirty widgets: a row nothing invalidates keeps its last values and is not read again.
		TArray<const SWidget*, TInlineAllocator<32>> Chain;
		bool bGone = false;
		const SWidget* Current = &Widget;
		while (Current != nullptr)
		{
			if (const bool* Cached = Memo.Find(Current))
			{
				bGone = *Cached;
				break;
			}

			Chain.Add(Current);

			const TSharedPtr<FReflectionMetaData> Reflection = Current->GetMetaData<FReflectionMetaData>();
			if (Reflection.IsValid() && !Reflection->SourceObject.IsExplicitlyNull())
			{
				bGone = !Reflection->SourceObject.IsValid();
				break;
			}

			// An owner that was destroyed says nothing: a context menu commonly outlives the list row it was opened from.
			// One already in the chain would loop.
			const SWidget* Next = Current->GetParentWidget().Get();
			if (const TSharedPtr<FPopupOwnerMetaData> PopupOwner = Current->GetMetaData<FPopupOwnerMetaData>())
			{
				const TSharedPtr<SWidget> Owner = PopupOwner->GetOwner();
				if (Owner.IsValid() && !Chain.Contains(Owner.Get()))
				{
					Next = Owner.Get();
				}
			}
			Current = Next;
		}

		for (const SWidget* Node : Chain)
		{
			Memo.Add(Node, bGone);
		}
		return bGone;
	}

	TWeakPtr<const SWidget> FCache::ResolveWidget(FWidgetId StableId) const
	{
		if (const TWeakPtr<const SWidget>* Found = LiveById.Find(StableId))
		{
			return *Found;
		}
		return nullptr;
	}

	FWidgetId FCache::FindWidgetId(const SWidget& Widget) const
	{
		const FKnownWidget* Known = FindKnown(&Widget);
		if (Known == nullptr || !Known->Id.IsValid())
		{
			return FWidgetId();
		}

		// Another widget can hold the id until this one is extracted again (two same-type siblings trading places,
		// the flush budget ending between them), and the row then describes that other widget.
		const TWeakPtr<const SWidget>* Owner = LiveById.Find(Known->Id);
		return Owner != nullptr && Owner->HasSameObject(&Widget) ? Known->Id : FWidgetId();
	}

	void FCache::HandleWidgetInvalidated(const SWidget& Widget, const FSlateWidgetInvalidatedArgs& Args)
	{
		// Any invalidation may have moved this widget's metadata or geometry. Not for a widget that never painted:
		// it has no row, and the paint hook reports it once it does. A menu being built invalidates each of its
		// widgets many times before that, most of them never shown, and a flush would read each one only to drop it.
		if (UE::WidgetFinder::Private::Cache::HasBeenArranged(Widget))
		{
			EnqueueDirty(&Widget);
		}

		// A reparented child (eg: a docked tab) keeps its pointer and never self-invalidates, so only re-reading
		// the parent's children refreshes its row. Not here though: AssignParentWidget sends this while the slot
		// is still being built, when Num() can count a child GetChildAt() cannot return yet.
		if (Widget.DoesSharedInstanceExist()
			&& EnumHasAnyFlags(Args.WidgetReason, EInvalidateWidgetReason::ChildOrder))
		{
			PendingChildOrder.Add(Widget.AsWeak());

			// A child may have left with all it holds, or come back.
			bDetachedCheckPending = true;
		}
	}

	void FCache::HandleWidgetStateChanged(const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args)
	{
		// A known widget that never painted was marked as ignored, and may no longer be.
		if (UE::WidgetFinder::Private::Cache::HasBeenArranged(Widget) || FindKnown(&Widget) != nullptr)
		{
			// Whatever the state, since a trait extractor can read any of them.
			EnqueueDirty(&Widget);
		}
		else if (Widget.DoesSharedInstanceExist() && Args.State == UE::SlateCore::WidgetState::MetaData)
		{
			// It has no row, but its tags are part of its children's paths, or have them ignored.
			PendingChildOrder.Add(Widget.AsWeak());
		}
	}

	void FCache::HandleBeginWidgetPaint(const SWidget& Widget, const FSlateBeginWidgetPaintArgs& /*Args*/)
	{
		// Paint fires for every visible widget every frame, so it enqueues newly seen widgets: enough to
		// discover what appeared since the last prime, without re-extracting the visible tree each frame.
		// Invalidation aside, this is the only discovery most widgets get, so a widget wrongly read as known
		// here never reaches the store at all. Hence FindKnown, never a bare Contains.
		// What a watcher follows (IWidgetWatcher) is left to the flush.
		if (FindKnown(&Widget) == nullptr)
		{
			EnqueueNew(Widget);
		}
	}

	void FCache::HandleLoadingScreenFinished()
	{
		// Not a reprime, which would leave the store empty until it is filled again.
		for (const TPair<FWidgetId, TWeakPtr<const SWidget>>& Live : LiveById)
		{
			EnqueueDirty(Live.Value.Pin().Get());
		}
	}

	void FCache::HandleFocusChanging(
		const FFocusEvent& /*FocusEvent*/,
		const FWeakWidgetPath& /*OldFocusedWidgetPath*/,
		const TSharedPtr<SWidget>& OldFocusedWidget,
		const FWidgetPath& /*NewFocusedWidgetPath*/,
		const TSharedPtr<SWidget>& NewFocusedWidget)
	{
		// Both endpoints, so the old widget drops `focused` and the new gains it. Either may be null, focus
		// arriving from or leaving to nothing, which EnqueueDirty tolerates.
		EnqueueDirty(OldFocusedWidget.Get());
		EnqueueDirty(NewFocusedWidget.Get());
	}
}
