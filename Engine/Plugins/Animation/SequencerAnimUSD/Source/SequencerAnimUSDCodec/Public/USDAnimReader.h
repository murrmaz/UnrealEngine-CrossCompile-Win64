// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "UsdWrappers/UsdStage.h"

struct FUSDAnimFile;
struct FUSDAnimHeader;
struct FUSDAnimMessages;

#define UE_API SEQUENCERANIMUSDCODEC_API

namespace UE::SequencerAnimUSD
{
	/**
	 * Validates a SequencerAnimUSD file from disk and reads it when validation finds no errors, bypassing the stage cache and
	 * reloading layers that are already open. Problems go into OutMessages, except validation warnings.
	 */
	UE_API bool ReadFile(const FString& FilePath, FUSDAnimFile& OutFile, FUSDAnimMessages& OutMessages);

	/**
	 * Opens a file from disk as ReadFile does; an invalid stage, with an error in OutMessages, when it doesn't exist or isn't USD.
	 * When the header is in a sublayer, the stage's root is an in-memory layer with that sublayer's metadata, over the file.
	 */
	UE_API UE::FUsdStage OpenFileStage(const FString& FilePath, FUSDAnimMessages& OutMessages);

	/** Reads only the header from the layer metadata, without loading the prims; from the file's sublayers when its layer has none. */
	UE_API bool ReadHeader(const FString& FilePath, FUSDAnimHeader& OutHeader, FUSDAnimMessages& OutMessages);

	/** Reads the file data from a stage, for example one that WriteToStage filled. */
	UE_API bool ReadFromStage(const UE::FUsdStage& Stage, FUSDAnimFile& OutFile, FUSDAnimMessages& OutMessages);
}

#undef UE_API
