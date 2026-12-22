// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Templates/Function.h"

#if WITH_EDITOR
namespace UE::DNA3Module::Private
{
	// How a cook's value came through TakeOrBuildCooked.
	enum class ECookCacheOutcome : uint8
	{
		// The derived data cache held it and Gate took it.
		Cached,
		// Build made it and Gate took it: it is put under the key.
		Built,
		// Build made no bytes: nothing is put.
		NotBuilt,
		// Gate refused what Build made: nothing is put, Refusal says why.
		BuiltRefused,
	};

	struct FCookCacheResult
	{
		ECookCacheOutcome Outcome = ECookCacheOutcome::NotBuilt;
		// BuiltRefused: Gate's words; empty under the other outcomes.
		FString Refusal;
	};

	// A cook's one pass through the derived data cache for the value CacheKey names: a blocking get; a held value is
	// handed to Gate, and one Gate refuses is reported in one Log line, as What of Owner, and built again; Build's bytes,
	// where it makes any, are handed to Gate and put under CacheKey only where Gate takes them, the put not waited for.
	// Gate takes the bytes and keeps what it makes of them: empty where it took them, else why not. Game thread.
	FCookCacheResult TakeOrBuildCooked(const FString& Owner, const TCHAR* What, const FString& CacheKey,
		TFunctionRef<FString(TArray<uint8>&&)> Gate, TFunctionRef<TArray<uint8>()> Build);

	// Blake3 of Inputs joined by newline, as "DNA3COOK_<hex>": the derived data cache's legacy bucket LegacyDNA3COOK.
	FString CookKeyOf(const TArray<FString>& Inputs);
}
#endif
