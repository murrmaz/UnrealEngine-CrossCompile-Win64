// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "UsdWrappers/UsdStage.h"

struct FUSDAnimMessages;

#define UE_API SEQUENCERANIMUSDCODEC_API

namespace UE::SequencerAnimUSD
{
	/**
	 * Checks a stage against the SequencerAnimUSD format (design doc 10.2). Errors are problems that would make an import wrong;
	 * warnings are data that an import ignores or reads with a fallback.
	 */
	UE_API void ValidateStage(const UE::FUsdStage& Stage, FUSDAnimMessages& OutMessages);

	/** Opens a file from disk and validates it; false, with an error, only when it doesn't exist or isn't a USD stage. */
	UE_API bool ValidateFile(const FString& FilePath, FUSDAnimMessages& OutMessages);
}

#undef UE_API
