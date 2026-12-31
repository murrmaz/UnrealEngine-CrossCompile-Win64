// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "UObject/NameTypes.h"

struct FUSDAnimMessages;

/** Control name map files: JSON with a type, a version and a "map" object of file control name to target control name. */
namespace UE::SequencerAnimUSD
{
	/** Parses map file text; SourceName names it in messages. OutMap is replaced only on success. */
	bool ParseControlNameMap(const FString& JsonText, const FString& SourceName, TMap<FName, FName>& OutMap, FUSDAnimMessages& OutMessages);

	/** The map file text: its type, its version and the entries sorted by file control name. */
	FString MakeControlNameMapJson(const TMap<FName, FName>& Map);

	bool ReadControlNameMap(const FString& FilePath, TMap<FName, FName>& OutMap, FUSDAnimMessages& OutMessages);
	bool WriteControlNameMap(const FString& FilePath, const TMap<FName, FName>& Map, FUSDAnimMessages& OutMessages);
}
