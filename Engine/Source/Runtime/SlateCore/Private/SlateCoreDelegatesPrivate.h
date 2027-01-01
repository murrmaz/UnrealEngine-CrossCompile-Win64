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

	/** Broadcasts on the game thread only. A delegate is not thread safe and IsBound reads its listeners, so the thread is checked first. */
	template <typename DelegateType, typename WidgetType, typename ArgsType>
	void Broadcast(const DelegateType& Delegate, const WidgetType& Widget, const ArgsType& Args)
	{
		if (IsInGameThread() && Delegate.IsBound())
		{
			Delegate.Broadcast(Widget, Args);
		}
	}

	/** Widget is null when it comes from a proxy whose widget was destroyed. Nothing is reported then. */
	inline void BroadcastWidgetInvalidated(const SWidget* Widget, const FSlateWidgetInvalidatedArgs& Args)
	{
		if (Widget != nullptr)
		{
			Broadcast(OnWidgetInvalidatedDelegate, *Widget, Args);
		}
	}

	inline void BroadcastWidgetStateChanged(const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args)
	{
		Broadcast(OnWidgetStateChangedDelegate, Widget, Args);
	}

	inline void BroadcastBeginWidgetPaint(const SWidget& Widget, const FSlateBeginWidgetPaintArgs& Args)
	{
		Broadcast(OnBeginWidgetPaintDelegate, Widget, Args);
	}

	inline void BroadcastEndWindowPaint(const SWindow& Window, const FSlateEndWindowPaintArgs& Args)
	{
		Broadcast(OnEndWindowPaintDelegate, Window, Args);
	}
}
