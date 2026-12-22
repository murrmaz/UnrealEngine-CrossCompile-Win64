// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#if WITH_EDITOR

#include "Containers/ContainersFwd.h"
#include "IO/IoHash.h"
#include "Templates/FunctionFwd.h"
#include "Templates/SharedPointerFwd.h"

#define UE_API MATERIALBUILD_API

class FMaterial;
class FMaterialCompilationOutput;
class FMaterialShaderMapId;
class ITargetPlatform;
struct FMaterialTranslationAsyncLookup;
struct FShaderCompilerEnvironment;

namespace MaterialTranslation
{

// Whether MIR translations of Material are read from and written to the DDC. Preview and transient materials never are.
UE_API bool IsMIRTranslationDDCAllowed(const FMaterial& Material);

// The DDC key a MIR translation of Material with ShaderMapId is stored under. Reuses the key the asynchronous lookup of Material
// hashed when its inputs are unchanged since (the lookup is the one shared for ShaderMapId, the same shader parameters, no console
// variable or other-platform config change); otherwise rebuilds it from current inputs, so a lookup started before a keyed global
// setting changed cannot supply a stale key.
UE_API FIoHash FindOrComputeMIRTranslationDDCKeyHash(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId);

// Reads the MIR translation stored under KeyHash, from the asynchronous lookup of Material or the active prefetch batch when they
// looked the key up, otherwise with a blocking request. Returns true on a hit. bOutPrefetched reports whether an earlier lookup
// served the call.
UE_API bool GetMIRTranslationFromDDC(
	const FIoHash& KeyHash,
	const FMaterial& Material,
	const ITargetPlatform* TargetPlatform,
	FMaterialCompilationOutput& OutCompilationOutput,
	TMap<FString, FString>& OutShaderStringParameters,
	FShaderCompilerEnvironment& OutEnvironment,
	bool& bOutPrefetched,
	double& OutDeserializeSeconds);

// Stores a MIR translation under KeyHash without waiting for the write.
UE_API void PutMIRTranslationToDDC(
	const FIoHash& KeyHash,
	const FMaterial& Material,
	FMaterialCompilationOutput& CompilationOutput,
	TMap<FString, FString>& ShaderStringParameters,
	FShaderCompilerEnvironment& Environment);

// Overlaps the MIR translation DDC lookups of a bulk recompile instead of blocking on one round trip per material.
// Owners are caller defined indices, typically one per UMaterial or UMaterialInstance.
// The first NumLeadingOwners (default materials, which others fall back to) are begun and finished one at a time before the rest begin.
// The rest begin in index order, during which FMaterial::BeginCacheShaders queues lookups, issued as one request, then finish preferring owners whose lookups have all completed.
UE_API void CacheWithMaterialTranslationPrefetch(
	int32 NumOwners,
	int32 NumLeadingOwners,
	TFunctionRef<void(int32 OwnerIndex)> BeginOwner, 
	TFunctionRef<void(int32 OwnerIndex)> FinishOwner);

// Called by FMaterial::BeginCacheShaders when the resource will be translated rather than served by a registered or DDC loaded
// shader map. Queues its translation lookup for the current owner of an active CacheWithMaterialTranslationPrefetch, if there is one.
UE_API void QueueMaterialTranslationPrefetch(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId);

// Starts looking up the MIR translation of Material with ShaderMapId without waiting, for a later translation of Material to
// consume through FMaterialAsyncCacheTracker, which owns the lookup. Materials beginning the same shader map (same id and
// platform) while a lookup for it is alive share that lookup instead of hashing the key and requesting it again, unless it
// completed without a record. Destroying the last reference cancels it. OnComplete runs once the lookup completed, on an
// arbitrary thread or, when a shared lookup already completed, before this returns; it must not access Material.
// Returns null, without starting anything, when the translation is not read from the DDC. Game thread only.
TSharedPtr<FMaterialTranslationAsyncLookup> BeginMaterialTranslationAsyncLookup(const FMaterial& Material, const FMaterialShaderMapId& ShaderMapId, TUniqueFunction<void()>&& OnComplete);

// Whether Lookup completed, so consuming it does not wait. Exported for Engine's MaterialAsyncCacheRecoveryTests.
UE_API bool IsMaterialTranslationAsyncLookupComplete(const FMaterialTranslationAsyncLookup& Lookup);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
