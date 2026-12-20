// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Logging/LogMacros.h"
#include "Stats/Stats.h"
#include "Templates/SharedPointer.h"

class IMediaClock;
class UMediaPlayer;

namespace UE::MediaAssets::Private
{
	/** The clock a texture or sound component attached to InPlayer registers on: its player's, or the global clock without one. */
	TSharedPtr<IMediaClock, ESPMode::ThreadSafe> ResolveClock(const UMediaPlayer* InPlayer);
}

struct FMediaErrorInfo;


/** Declares a log category for this module. */
DECLARE_LOG_CATEGORY_EXTERN(LogMediaAssets, Log, All);

namespace UE::MediaAssets::Private
{
	/** One line per error, each with the name of the player that reported it. URLs are redacted, as the text can reach the log. */
	FString FormatErrors(TConstArrayView<FMediaErrorInfo> InErrors);
}
