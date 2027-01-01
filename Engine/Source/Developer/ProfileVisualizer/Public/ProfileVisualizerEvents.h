// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "HAL/Platform.h"
#include "Templates/SharedPointer.h"
#include "VisualizerEvents.h"

namespace EVisualizerTimeUnits
{
	typedef uint8 Type;

		/** Microseconds */
	const Type Microseconds = 0;

		/** Milliseconds */
	const Type Milliseconds = 1;

		/** Seconds */
	const Type Seconds = 2;
};

namespace EVisualizerViewMode
{
	typedef uint8 Type;

	/** Hierarchical */
	const Type Hierarchical = 0;

	/** Flat */
	const Type Flat = 1;

	/** Coalesced */
	const Type Coalesced = 2;

	/** FlatCoalesced */
	const Type FlatCoalesced = 3;
};

/** Array of graph events.*/
typedef TArray< TSharedPtr< FVisualizerEvent > > FVisualizerEventsArray;
