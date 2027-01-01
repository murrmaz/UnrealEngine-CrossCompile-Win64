// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "FastUpdate/WidgetProxy.h"
#include "Widgets/SWidget.h"
#include "Application/SlateApplicationBase.h"
#include "Rendering/DrawElements.h"
#include "Rendering/SlateRenderer.h"
#include "Widgets/SWindow.h"
#include "SlateCoreDelegatesPrivate.h"
#include "FastUpdate/SlateInvalidationWidgetHeap.h"
#include "FastUpdate/SlateInvalidationWidgetList.h"
#include "HAL/LowLevelMemStats.h"
#include "UObject/Package.h"
#include "ProfilingDebugging/AssetMetadataTrace.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "Types/ReflectionMetadata.h"
#include "Input/HittestGrid.h"
#include "Trace/SlateTrace.h"
#include "Widgets/SWidgetUtils.h"

const FSlateWidgetPersistentState FSlateWidgetPersistentState::NoState;

namespace UE::Slate
{
	TAutoConsoleVariable<bool> CVarSlateEnableRenderTransformFastPath(
		TEXT("Slate.EnableRenderTransformFastPath"),
		true,
		TEXT("Used to enable a fast path for render transforms"),
		ECVF_Default);

	/**
	 * The render transform fast path derives a widget's new transform from the geometry of its paint parent.
	 * @return if that is correct for the root of the widget list: it has a paint parent, and its invalidation root paints it in that geometry.
	 */
	bool CanFastPathListRootRenderTransform(const SWidget& ListRoot, const FSlateInvalidationRoot& Root)
	{
		return ListRoot.GetPersistentState().PaintParent.IsValid() && Root.IsListRootPaintedInParentGeometry();
	}
}

FWidgetProxy::FWidgetProxy(SWidget& InWidget)
#if UE_SLATE_WITH_WIDGETPROXY_WEAKPTR
	: Widget(InWidget.AsShared())
#else
	: Widget(&InWidget)
#endif
	, Index(FSlateInvalidationWidgetIndex::Invalid)
	, ParentIndex(FSlateInvalidationWidgetIndex::Invalid)
	, LeafMostChildIndex(FSlateInvalidationWidgetIndex::Invalid)
	, CurrentInvalidateReason(EInvalidateWidgetReason::None)
	, Visibility()
	, PrivateFlags(0)
#if UE_SLATE_WITH_INVALIDATIONWIDGETLIST_DEBUGGING
	, PrivateDebugFlags(0)
#endif
{
#if UE_SLATE_WITH_WIDGETPROXY_WIDGETTYPE
	WidgetName = GetWidget()->GetType();
#endif
}

TSharedPtr<SWidget> FWidgetProxy::GetWidgetAsShared() const
{
#if UE_SLATE_WITH_WIDGETPROXY_WEAKPTR
	return Widget.Pin();
#else
	return Widget ? Widget->AsShared() : TSharedPtr<SWidget>();
#endif
}

FWidgetProxy::FUpdateResult FWidgetProxy::Update(const FPaintArgs& PaintArgs, FSlateWindowElementList& OutDrawElements)
{
	TSharedPtr<SWidget> CurrentWidget = GetWidgetAsShared();
	check(Visibility.IsVisible());

	// If Outgoing layer id remains index none, there was no change
	FUpdateResult Result;

	if (!CurrentWidget.IsValid())
	{
		return Result;
	}

	if (CurrentWidget->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsRepaint|EWidgetUpdateFlags::NeedsVolatilePaint))
	{
		Result = Repaint(PaintArgs, OutDrawElements);
	}
	else
	{
		UE_TRACE_SCOPED_SLATE_WIDGET_UPDATE(CurrentWidget.Get());
		EWidgetUpdateFlags PreviousUpdateFlag = CurrentWidget->UpdateFlags;
		if (CurrentWidget->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsActiveTimerUpdate))
		{
			SCOPE_CYCLE_COUNTER(STAT_SlateExecuteActiveTimers);
			CurrentWidget->ExecuteActiveTimers(PaintArgs.GetCurrentTime(), PaintArgs.GetDeltaTime());

#if UE_SLATE_WITH_INVALIDATIONWIDGETLIST_DEBUGGING
			bDebug_Updated = true;
#endif
		}

		if (CurrentWidget->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsTick))
		{
			const FSlateWidgetPersistentState& MyState = CurrentWidget->GetPersistentState();

			INC_DWORD_STAT(STAT_SlateNumTickedWidgets);
			SCOPE_CYCLE_COUNTER(STAT_SlateTickWidgets);

			CurrentWidget->Tick(MyState.DesktopGeometry, PaintArgs.GetCurrentTime(), PaintArgs.GetDeltaTime());

#if UE_SLATE_WITH_INVALIDATIONWIDGETLIST_DEBUGGING
			bDebug_Updated = true;
#endif
		}
		
		if (CurrentWidget->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsRenderTransform))
		{
			Result = UpdateRenderTransform(PaintArgs);
			CurrentWidget->RemoveUpdateFlags(EWidgetUpdateFlags::NeedsRenderTransform);
		}

		// If the widet was invalidated while ticking. In slow mode the widget would be painted right away.
		//For now postpone for the next frame. Enabling this code would cause more issues with the list management.
		//if (EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::Paint))
		//{
		//	EnumRemoveFlags(CurrentInvalidateReason, EInvalidateWidgetReason::Paint);
		//	const EWidgetUpdateFlags FlagToAddAfterRepaint = CurrentWidget->UpdateFlags & (EWidgetUpdateFlags::NeedsActiveTimerUpdate | EWidgetUpdateFlags::NeedsTick);
		//	EnumRemoveFlags(CurrentWidget->UpdateFlags, EWidgetUpdateFlags::NeedsActiveTimerUpdate | EWidgetUpdateFlags::NeedsTick);
		//	Result = Repaint(PaintArgs, OutDrawElements);
		//	EnumAddFlags(CurrentWidget->UpdateFlags, FlagToAddAfterRepaint);
		//}

#if WITH_SLATE_DEBUGGING
		FSlateDebugging::BroadcastWidgetUpdated(CurrentWidget.Get(), PreviousUpdateFlag);
#endif
	}

	return Result;
}

void FWidgetProxy::ProcessLayoutInvalidation(FSlateInvalidationWidgetPostHeap& UpdateList, FSlateInvalidationWidgetList& FastWidgetPathList, FSlateInvalidationRoot& Root)
{
	SWidget* WidgetPtr = GetWidget();
	SCOPE_CYCLE_SWIDGET(WidgetPtr);
#if UE_TRACE_ASSET_METADATA_ENABLED
	FName AssetName = NAME_None;
	FName ClassName = NAME_None;
	FName PackageName = NAME_None;
	if (UE_TRACE_CHANNELEXPR_IS_ENABLED(AssetMetadataChannel))
	{
		TSharedPtr<FReflectionMetaData> AssetMetaData = FReflectionMetaData::GetWidgetOrParentMetaData(WidgetPtr);
		if (AssetMetaData.IsValid())
		{
			if (const UObject* AssetPtr = AssetMetaData->Asset.Get())
			{
				AssetName = AssetMetaData->Name;
				ClassName = AssetMetaData->Class.Get()->GetFName();
				PackageName = AssetPtr->GetPackage()->GetFName();
			}
		}
	}
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(PackageName, ELLMTagSet::Assets);
	LLM_SCOPE_DYNAMIC_STAT_OBJECTPATH_FNAME(ClassName, ELLMTagSet::AssetClasses);
	UE_TRACE_METADATA_SCOPE_ASSET_FNAME(AssetName, ClassName, PackageName);
#endif
	// When layout changes compute a new desired size for this widget
	const FVector2f CurrentDesiredSize = WidgetPtr->GetDesiredSize();
	FVector2f NewDesiredSize = FVector2f::ZeroVector;
	if (!Visibility.IsCollapseDirectly())
	{
		if (WidgetPtr->NeedsPrepass())
		{
			WidgetPtr->SlatePrepass(WidgetPtr->GetPrepassLayoutScaleMultiplier());
		}
		else
		{
			WidgetPtr->CacheDesiredSize(WidgetPtr->GetPrepassLayoutScaleMultiplier());
		}

		NewDesiredSize = WidgetPtr->GetDesiredSize();
	}

	const bool bRenderTransformFastPathEnabled = UE::Slate::CVarSlateEnableRenderTransformFastPath.GetValueOnGameThread();
	const bool bRenderTransformInvalidated = EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::RenderTransform);
	const bool bIsInvalidationListRoot = ParentIndex == FSlateInvalidationWidgetIndex::Invalid;
	const bool bFastPathCanMoveWidget = bRenderTransformFastPathEnabled && (!bIsInvalidationListRoot || UE::Slate::CanFastPathListRootRenderTransform(*WidgetPtr, Root));

	// Note even if volatile we need to recompute desired size. We do not need to invalidate parents though if they are volatile since they will naturally redraw this widget
	if (!WidgetPtr->IsVolatileIndirectly() && Visibility.IsVisible())
	{
		// Set the value directly instead of calling AddUpdateFlags as an optimization
		WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRepaint;
		// A list root that the fast path can't move gets its new render transform from the rebuild below, which does not clear NeedsRenderTransform
		if (bRenderTransformInvalidated && bFastPathCanMoveWidget)
		{
			WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRenderTransform;
		}
	}

	// The invalidation list root has no parent in the list to arrange it, so when the fast path can't move it, a new render transform needs the invalidation root rebuilt.
	if (bRenderTransformInvalidated && bIsInvalidationListRoot && !bFastPathCanMoveWidget)
	{
		Root.InvalidateRootLayout(WidgetPtr);
	}

	// If the desired size changed, invalidate the parent if it is visible
	const bool bForceParentInvalidation = !bRenderTransformFastPathEnabled && bRenderTransformInvalidated;
	if (NewDesiredSize != CurrentDesiredSize || bNeedsPostVisibilityUpdate || bForceParentInvalidation)
	{
		if (!bIsInvalidationListRoot)
		{
			FWidgetProxy& ParentProxy = FastWidgetPathList[ParentIndex];
			if (ParentIndex == FastWidgetPathList.FirstIndex())
			{
				// root of the invalidation panel just invalidate the whole thing
				Root.InvalidateRootLayout(WidgetPtr);
			}
			else if (!ParentProxy.Visibility.IsCollapseDirectly())
			{
				ParentProxy.CurrentInvalidateReason |= EInvalidateWidgetReason::Layout;
#if WITH_SLATE_DEBUGGING
				FSlateDebugging::BroadcastWidgetInvalidate(ParentProxy.GetWidget(), WidgetPtr, EInvalidateWidgetReason::Layout);
#endif
				UE::SlateCore::Private::BroadcastWidgetInvalidated(ParentProxy.GetWidget(), { .Investigator = WidgetPtr, .WidgetReason = EInvalidateWidgetReason::Layout });
				UE_TRACE_SLATE_WIDGET_INVALIDATED(ParentProxy.GetWidget(), WidgetPtr, EInvalidateWidgetReason::Layout);
				UpdateList.PushBackOrHeapUnique(ParentProxy);
			}
		}
		else if (TSharedPtr<SWidget> ParentWidget = WidgetPtr->GetParentWidget())
		{
			ParentWidget->Invalidate(EInvalidateWidgetReason::Layout);
		}
	}
}

bool FWidgetProxy::ProcessPostInvalidation(FSlateInvalidationWidgetPostHeap& UpdateList, FSlateInvalidationWidgetList& FastWidgetPathList, FSlateInvalidationRoot& Root)
{
	bool bWidgetNeedsUpdate = false;
	SWidget* WidgetPtr = GetWidget();
	const bool bRenderTransformFastPathEnabled = UE::Slate::CVarSlateEnableRenderTransformFastPath.GetValueOnGameThread();
	const bool bIsInvalidationListRoot = ParentIndex == FSlateInvalidationWidgetIndex::Invalid;
	const bool bFastPathCanMoveWidget = bRenderTransformFastPathEnabled && (!bIsInvalidationListRoot || UE::Slate::CanFastPathListRootRenderTransform(*WidgetPtr, Root));

	if (Visibility.IsVisible() && !bIsInvalidationListRoot && !WidgetPtr->bPrepassLayoutScaleMultiplierSet)
	{
		SCOPE_CYCLE_SWIDGET(WidgetPtr);
		// If this widget has never been prepassed make sure the parent prepasses it to set the correct multiplier
		FWidgetProxy& ParentProxy = FastWidgetPathList[ParentIndex];
		if (SWidget* ParentWidgetPtr = ParentProxy.GetWidget())
		{
			ParentWidgetPtr->MarkPrepassAsDirty();
			ParentProxy.CurrentInvalidateReason |= EInvalidateWidgetReason::Layout;
#if WITH_SLATE_DEBUGGING
			FSlateDebugging::BroadcastWidgetInvalidate(ParentWidgetPtr, WidgetPtr, EInvalidateWidgetReason::Layout);
#endif
			UE::SlateCore::Private::BroadcastWidgetInvalidated(ParentWidgetPtr, { .Investigator = WidgetPtr, .WidgetReason = EInvalidateWidgetReason::Layout });
			UE_TRACE_SLATE_WIDGET_INVALIDATED(ParentWidgetPtr, WidgetPtr, EInvalidateWidgetReason::Layout);
			UpdateList.HeapPushUnique(ParentProxy);
		}
		bWidgetNeedsUpdate = true;
	}
	else if (bNeedsPostVisibilityUpdate || 
		EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::Layout) ||
		(!bRenderTransformFastPathEnabled && EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::RenderTransform)))
	{
		ProcessLayoutInvalidation(UpdateList, FastWidgetPathList, Root);

		bWidgetNeedsUpdate = true;
	}
	else if (EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::Paint) && !WidgetPtr->IsVolatileIndirectly())
	{
		SCOPE_CYCLE_SWIDGET(WidgetPtr);
		// Set the value directly instead of calling AddUpdateFlags as an optimization
		WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRepaint;

		// Handles the case when we've got both a paint invalidation and a render transform invalidation. Let's Repaint
		// apply the new render transform before painting.
		if (bRenderTransformFastPathEnabled && EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::RenderTransform))
		{
			if (bFastPathCanMoveWidget)
			{
				WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRenderTransform;
			}
			else
			{
				// The fast path can't move this list root, so rebuild the invalidation root.
				Root.InvalidateRootLayout(WidgetPtr);
			}
		}

		bWidgetNeedsUpdate = true;
	}
	else if (bRenderTransformFastPathEnabled && EnumHasAnyFlags(CurrentInvalidateReason, EInvalidateWidgetReason::RenderTransform))
	{
		// Skip prepass and parent invalidation - geometry hasn't changed, just the transform.
		if (!WidgetPtr->IsVolatileIndirectly() && Visibility.IsVisible())
		{
			if (bFastPathCanMoveWidget)
			{
				// The render-transform fast path recomputes this widget's new accumulated transform from its paint parent's
				// geometry. A widget that clips inside its own OnPaint can't have that clip rebuilt from geometry, so
				// it repaints rather than moving its cached drawing, and Repaint applies the new transform first.
				WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRenderTransform;
				if (WidgetPtr->GetPersistentState().bClipsInOnPaint)
				{
					WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRepaint;
				}
			}
			else
			{
				// The invalidation list root has no paint parent, or the invalidation root paints it in a space of its own
				// (SRetainerWidget drops its rotation), so the fast path can't move it. Rebuild the invalidation root.
				Root.InvalidateRootLayout(WidgetPtr);
			}
		}
		bWidgetNeedsUpdate = true;
	}

	return bWidgetNeedsUpdate;
}

void FWidgetProxy::MarkProxyUpdatedThisFrame(FSlateInvalidationWidgetPostHeap& PostUpdateList)
{
	SWidget* WidgetPtr = GetWidget();
	if (WidgetPtr && Visibility.IsVisible() && WidgetPtr->HasAnyUpdateFlags(EWidgetUpdateFlags::AnyUpdate))
	{
		// If there are any updates still needed add them to the next update list
		PostUpdateList.PushBackUnique(*this);
	}
}

namespace UE::Slate
{
	/**
	 * Works out what the widget's full geometry should be, from its paint parent's current geometry plus its
	 * own layout and render transform. Same math paint does.
	 * @param Widget The widget we're using to get our transform change.
	 * @param MyState The currently stored state for the widget from last paint.
	 * @return Unset if there is no paint parent to derive from.
	 */
	TOptional<FGeometry> ComputeTargetGeometry(SWidget* Widget, const FSlateWidgetPersistentState& MyState)
	{
		TSharedPtr<const SWidget> ParentWidget = MyState.PaintParent.Pin();
		if (!ParentWidget.IsValid())
		{
			return TOptional<FGeometry>();
		}
		const FGeometry& ParentGeometry = ParentWidget->GetPersistentState().AllottedGeometry;

		const FSlateLayoutTransform LocalLayout = MyState.AllottedGeometry.GetAccumulatedLayoutTransform().Concatenate(ParentGeometry.GetAccumulatedLayoutTransform().Inverse());
		const TOptional<FSlateRenderTransform> NewRenderTransform = Widget->GetRenderTransformWithRespectToFlowDirection();

		return NewRenderTransform.IsSet()
			? ParentGeometry.MakeChild(MyState.AllottedGeometry.GetLocalSize(), LocalLayout, NewRenderTransform.GetValue(), UE::Slate::CastToVector2f(Widget->GetRenderTransformPivotWithRespectToFlowDirection()))
			: ParentGeometry.MakeChild(MyState.AllottedGeometry.GetLocalSize(), LocalLayout);
	}

	/**
	 * Works out where the widget's accumulated render transform should be, from its paint parent's current
	 * geometry plus its own layout and render transform. Same math paint does.
	 * @param Widget The widget we're using to get our transform change.
	 * @param MyState The currently stored state for the widget from last paint.
	 * @return Unset if there is no paint parent to derive from.
	 */
	TOptional<FSlateRenderTransform> ComputeTargetRenderTransform(SWidget* Widget, const FSlateWidgetPersistentState& MyState)
	{
		TOptional<FGeometry> TargetGeometry = ComputeTargetGeometry(Widget, MyState);
		return TargetGeometry.IsSet() ? TargetGeometry->GetAccumulatedRenderTransform() : TOptional<FSlateRenderTransform>();
	}

	/** Whether a delta can be derived from where the widget currently is. */
	bool CanDeriveRenderTransformDelta(const FSlateWidgetPersistentState& MyState)
	{
		const float Determinant = MyState.AllottedGeometry.GetAccumulatedRenderTransform().GetMatrix().Determinant();
		return FMath::Abs(Determinant) > UE_SMALL_NUMBER;
	}

	/**
	 * The delta needed to move the widget from where it is to where it should be.
	 * @return Unset if it is already there, there is no paint parent, or it cannot be derived.
	 */
	TOptional<FSlateRenderTransform> ComputeRenderTransformDelta(SWidget* Widget, const FSlateWidgetPersistentState& MyState)
	{
		const TOptional<FSlateRenderTransform> Target = ComputeTargetRenderTransform(Widget, MyState);
		if (!Target.IsSet())
		{
			return TOptional<FSlateRenderTransform>();
		}

		const FSlateRenderTransform OldAccumulatedRenderTrans = MyState.AllottedGeometry.GetAccumulatedRenderTransform();
		if (Target.GetValue() == OldAccumulatedRenderTrans)
		{
			return TOptional<FSlateRenderTransform>();
		}

		if (!CanDeriveRenderTransformDelta(MyState))
		{
			return TOptional<FSlateRenderTransform>();
		}

		return Concatenate(Inverse(OldAccumulatedRenderTrans), Target.GetValue());
	}
}

FWidgetProxy::FUpdateResult FWidgetProxy::Repaint(const FPaintArgs& PaintArgs, FSlateWindowElementList& OutDrawElements) const
{
	SWidget* WidgetPtr = GetWidget();
	check(WidgetPtr);

	const FSlateWidgetPersistentState& MyState = WidgetPtr->GetPersistentState();

	if (WidgetPtr->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsRenderTransform))
	{
		const TOptional<FSlateRenderTransform> WinDelta = UE::Slate::ComputeRenderTransformDelta(WidgetPtr, MyState);
		if (WinDelta.IsSet())
		{
			WidgetPtr->PersistentState.AllottedGeometry.AppendAccumulatedRenderTransform(WinDelta.GetValue());
		}
		else if (!UE::Slate::CanDeriveRenderTransformDelta(MyState))
		{
			// Geometry was zero. See if we can rederive it from the parent.
			if (TOptional<FGeometry> TargetGeometry = UE::Slate::ComputeTargetGeometry(WidgetPtr, MyState))
			{
				WidgetPtr->PersistentState.AllottedGeometry = TargetGeometry.GetValue();
			}
			else
			{
				// No persistent state paint parent set, fall back to getting our parent to layout this widget.
				WidgetPtr->Invalidate(EInvalidateWidgetReason::Layout);
			}
		}

		WidgetPtr->RemoveUpdateFlags(EWidgetUpdateFlags::NeedsRenderTransform);
	}

	const int32 StartingClipIndex = OutDrawElements.GetClippingIndex();

	// Get the clipping manager into the correct state
	const bool bNeedsNewClipState = MyState.InitialClipState.IsSet();
	if (bNeedsNewClipState)
	{
		OutDrawElements.GetClippingManager().PushClippingState(MyState.InitialClipState.GetValue());
	}
	
	const int32 PrevUserIndex = PaintArgs.GetHittestGrid().GetUserIndex();

	PaintArgs.GetHittestGrid().SetUserIndex(MyState.IncomingUserIndex);

	FSlateRenderer* Renderer = FSlateApplicationBase::Get().GetRenderer();
	const int32 PrevSceneIndex = Renderer->GetCurrentSceneIndex();
	Renderer->SetCurrentSceneIndex(MyState.IncomingSceneIndex);

	TGuardValue<EFlowDirection> FlowGuard(GSlateFlowDirection, MyState.IncomingFlowDirection);
	
	FPaintArgs UpdatedArgs = PaintArgs.WithNewParent(MyState.PaintParent.Pin().Get());
	UpdatedArgs.SetInheritedHittestability(MyState.bInheritedHittestability);
	UpdatedArgs.SetDeferredPaint(MyState.bDeferredPainting);

	int32 PrevLayerId = MyState.OutgoingLayerId;

	if (PaintArgs.IsGlobalInvalidationActive())
	{
		if (WidgetPtr->HasAnyUpdateFlags(EWidgetUpdateFlags::NeedsVolatilePaint))
		{
			// Todo: this should be deprecated in favor of NeedsVolatilePrepass
			if (WidgetPtr->ShouldInvalidatePrepassDueToVolatility())
			{
				WidgetPtr->MarkPrepassAsDirty();
				WidgetPtr->SlatePrepass(WidgetPtr->GetPrepassLayoutScaleMultiplier());
			}
		}
	}

	if (MyState.InitialPixelSnappingMethod != EWidgetPixelSnapping::Inherit)
	{
		OutDrawElements.PushPixelSnappingMethod(MyState.InitialPixelSnappingMethod);
	}
	
	const int32 NewLayerId = WidgetPtr->Paint(UpdatedArgs, MyState.AllottedGeometry, MyState.CullingBounds, OutDrawElements, MyState.LayerId, MyState.WidgetStyle, MyState.bParentEnabled);

	PaintArgs.GetHittestGrid().SetUserIndex(PrevUserIndex);
	Renderer->SetCurrentSceneIndex(PrevSceneIndex);

	if (bNeedsNewClipState)
	{
		OutDrawElements.PopClip();
		// clip index should be what it was before.  if this assert fails something internal inside the above paint call did not pop clip properly
		check(StartingClipIndex == OutDrawElements.GetClippingIndex());
	}
	
	if (MyState.InitialPixelSnappingMethod != EWidgetPixelSnapping::Inherit)
	{
		OutDrawElements.PopPixelSnappingMethod();
	}

	OutDrawElements.SetIsInProjectContent(MyState.IsProjectContent());
	return FUpdateResult{ PrevLayerId, NewLayerId };
}

FWidgetProxy::FUpdateResult FWidgetProxy::UpdateRenderTransform(const FPaintArgs& PaintArgs)
{
	FUpdateResult Result;

	SWidget* WidgetPtr = GetWidget();
	check(WidgetPtr);

	const FSlateWidgetPersistentState& MyState = WidgetPtr->GetPersistentState();
	Result.PreviousOutgoingLayerId = MyState.OutgoingLayerId;
	Result.NewOutgoingLayerId = MyState.OutgoingLayerId;

	const TOptional<FSlateRenderTransform> WinDelta = UE::Slate::ComputeRenderTransformDelta(WidgetPtr, MyState);
	if (WinDelta.IsSet())
	{
		FHittestGrid* HittestGrid = &PaintArgs.GetHittestGrid();

		Result.bMovedCachedElements = WidgetPtr->UpdateFastPathRenderTransform(WinDelta.GetValue(), HittestGrid, MyState.InitialClipState, MyState.CullingBounds);
	}
	else if (!UE::Slate::CanDeriveRenderTransformDelta(MyState))
	{
		// Geometry was zero. See if we can rederive it from the parent.
		if (TOptional<FGeometry> TargetGeometry = UE::Slate::ComputeTargetGeometry(WidgetPtr, MyState))
		{
			WidgetPtr->PersistentState.AllottedGeometry = TargetGeometry.GetValue();
			WidgetPtr->UpdateFlags |= EWidgetUpdateFlags::NeedsRepaint;
		}
		else
		{
			// No persistent state paint parent set, fall back to getting our parent to layout this widget.
			WidgetPtr->Invalidate(EInvalidateWidgetReason::Layout);
		}
	}

	return Result;
}

FWidgetProxyHandle::FWidgetProxyHandle(const FSlateInvalidationRootHandle& InInvalidationRoot, FSlateInvalidationWidgetIndex InIndex, FSlateInvalidationWidgetSortOrder InSortIndex)
	: InvalidationRootHandle(InInvalidationRoot)
	, WidgetIndex(InIndex)
	, WidgetSortOrder(InSortIndex)
{
}

FWidgetProxyHandle::FWidgetProxyHandle(FSlateInvalidationWidgetIndex InIndex)
	: InvalidationRootHandle()
	, WidgetIndex(InIndex)
	, WidgetSortOrder()
{
}

bool FWidgetProxyHandle::IsValid(const SWidget& Widget) const
{
	FSlateInvalidationRoot* InvalidationRoot = InvalidationRootHandle.GetInvalidationRoot();
	return InvalidationRoot
		&& InvalidationRoot->GetFastPathWidgetList().IsValidIndex(WidgetIndex)
		&& InvalidationRoot->GetFastPathWidgetList()[WidgetIndex].GetWidget() == &Widget;
}

bool FWidgetProxyHandle::IsValid(const SWidget* Widget) const
{
	check(Widget);
	return IsValid(*Widget);
}

FSlateInvalidationWidgetVisibility FWidgetProxyHandle::GetWidgetVisibility(const SWidget* Widget) const
{
	if (IsValid(Widget))
	{
		return GetProxy().Visibility;
	}
	return FSlateInvalidationWidgetVisibility();
}

bool FWidgetProxyHandle::HasAllInvalidationReason(const SWidget* Widget, EInvalidateWidgetReason Reason) const
{
	if (IsValid(Widget))
	{
		return EnumHasAllFlags(GetProxy().CurrentInvalidateReason, Reason);
	}
	return false;
}

bool FWidgetProxyHandle::HasAnyInvalidationReason(const SWidget* Widget, EInvalidateWidgetReason Reason) const
{
	if (IsValid(Widget))
	{
		return EnumHasAnyFlags(GetProxy().CurrentInvalidateReason, Reason);
	}
	return false;
}

FWidgetProxy& FWidgetProxyHandle::GetProxy()
{
	return GetInvalidationRoot_NoCheck()->GetFastPathWidgetList()[WidgetIndex];
}

const FWidgetProxy& FWidgetProxyHandle::GetProxy() const
{
	return GetInvalidationRoot_NoCheck()->GetFastPathWidgetList()[WidgetIndex];
}

void FWidgetProxyHandle::MarkWidgetDirty_NoCheck(EInvalidateWidgetReason InvalidateReason)
{
	FWidgetProxy& Proxy = GetInvalidationRoot_NoCheck()->GetFastPathWidgetList()[WidgetIndex];
	GetInvalidationRoot_NoCheck()->InvalidateWidget(Proxy, InvalidateReason);
}

void FWidgetProxyHandle::MarkWidgetDirty_NoCheck(FWidgetProxy& Proxy)
{
	GetInvalidationRoot_NoCheck()->InvalidateWidget(Proxy, Proxy.CurrentInvalidateReason);
}

void FWidgetProxyHandle::UpdateWidgetFlags(const SWidget* Widget, EWidgetUpdateFlags PreviousFlags, EWidgetUpdateFlags NewFlags)
{
	if (PreviousFlags != NewFlags)
	{
		if ( FSlateInvalidationWidgetList::HasVolatileUpdateFlags(PreviousFlags) != FSlateInvalidationWidgetList::HasVolatileUpdateFlags(NewFlags)
			|| EnumHasAnyFlags(PreviousFlags, EWidgetUpdateFlags::NeedsVolatilePrepass) != EnumHasAnyFlags(NewFlags, EWidgetUpdateFlags::NeedsVolatilePrepass))
		{
			if (IsValid(Widget))
			{
				FWidgetProxy& Proxy = GetProxy();
				GetInvalidationRoot_NoCheck()->GetFastPathWidgetList().ProcessVolatileUpdateInvalidation(Proxy);
			}
		}
	}
}
