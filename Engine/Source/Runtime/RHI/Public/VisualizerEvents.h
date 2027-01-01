// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreMinimal.h"
#include "HAL/Platform.h"
#include "HAL/PlatformCrt.h"
#include "Templates/SharedPointer.h"

/** A graph event represented by SGraphBar as a single bar.*/
struct FVisualizerEvent
{
	/** Normalized start time (0.0-1.0) of the event relative to the first event in the profile */
	double Start;

	/** Normalized duration time (0.0-1.0) of the event. */
	double Duration;

	/** Duration of the event in milliseconds */
	double DurationMs;

	/** Category this event belongs to (thread/file etc.) */
	int32 Category;

	/** Name of the event. */
	FString EventName;

	/** Determines if this event is selected or not. */
	bool IsSelected;

	/** Bar color */
	uint32 ColorIndex;

	/** Parent event */
	TSharedPtr< FVisualizerEvent > ParentEvent;

	/**  Child events */
	TArray< TSharedPtr< FVisualizerEvent > > Children;

	FVisualizerEvent(const double InStart, const double InDuration, const double InDurationMs, const int32 InCategory, const FString& InEventName)
		: Start( InStart )
		, Duration( InDuration )
		, DurationMs( InDurationMs )
		, Category( InCategory )
		, EventName( InEventName )
		, IsSelected( false )
		, ColorIndex( 0 )
	{
		ColorIndex = GetTypeHash( InEventName );
	}
};
