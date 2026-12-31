// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreGlobals.h"
#include "SlateCoreDelegates.h"

/** Private broadcasting side of FSlateCoreDelegates */
namespace UE::SlateCore::Private
{
	inline FSlateCoreDelegates::FOnWidgetInvalidated OnWidgetInvalidatedDelegate;
	inline FSlateCoreDelegates::FOnWidgetStateChanged OnWidgetStateChangedDelegate;
	inline FSlateCoreDelegates::FOnBeginWidgetPaint OnBeginWidgetPaintDelegate;
	inline FSlateCoreDelegates::FOnEndWindowPaint OnEndWindowPaintDelegate;

	/** Whether to broadcast Delegate. It is not thread safe and IsBound reads its listeners, so the thread is checked first. */
	template <typename DelegateType>
	bool ShouldBroadcast(const DelegateType& Delegate)
	{
		return IsInGameThread() && Delegate.IsBound();
	}

	inline void BroadcastWidgetInvalidated(const FSlateWidgetInvalidatedArgs& Args)
	{
		if (ShouldBroadcast(OnWidgetInvalidatedDelegate))
		{
			OnWidgetInvalidatedDelegate.Broadcast(Args);
		}
	}

	inline void BroadcastWidgetStateChanged(const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args)
	{
		if (ShouldBroadcast(OnWidgetStateChangedDelegate))
		{
			OnWidgetStateChangedDelegate.Broadcast(Widget, Args);
		}
	}

	inline void BroadcastBeginWidgetPaint(const FSlateBeginWidgetPaintArgs& Args)
	{
		if (ShouldBroadcast(OnBeginWidgetPaintDelegate))
		{
			OnBeginWidgetPaintDelegate.Broadcast(Args);
		}
	}

	inline void BroadcastEndWindowPaint(const FSlateEndWindowPaintArgs& Args)
	{
		if (ShouldBroadcast(OnEndWindowPaintDelegate))
		{
			OnEndWindowPaintDelegate.Broadcast(Args);
		}
	}
}
