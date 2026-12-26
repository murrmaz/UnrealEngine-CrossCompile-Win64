// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "IO/IoHash.h"

#if WITH_EDITOR
#include "DerivedDataCacheKeyProxy.h"
#endif

#define UE_API RENDERSCENE_API

class UObject;

namespace Nanite
{

struct FResources;

#if WITH_EDITOR
/** What the editor knows about registered resources besides the resources themselves: their name for logs, and where their streaming pages are in the derived data cache. */
struct FResourceEditorInfo
{
	FString								Name;
	UE::DerivedData::FCacheKeyProxy		DDCKey;
	FIoHash								DDCRawHash;
};
#endif

/** The streaming manager that registered Nanite resources stream their pages through. Called on the render thread. */
class IResourceStreamingManager
{
public:
	virtual ~IResourceStreamingManager() = default;

	virtual void Add(FResources* Resources) = 0;
#if WITH_EDITOR
	/** Add, then keeps the editor info of the resources until they are removed. */
	virtual void Add(FResources* Resources, FResourceEditorInfo&& EditorInfo) = 0;
#endif
	virtual void Remove(FResources* Resources) = 0;
};

/**
 * The streaming manager, set while it exists: Engine's sets it during static initialization, and a program without Engine has none.
 * InitResources and ReleaseResources read it on the game thread to skip the resources when there is none; it is called on the render thread.
 */
extern UE_API IResourceStreamingManager* GResourceStreamingManager;

/**
 * Registers the resources with the streaming manager on the render thread. Resources without pages, on a platform without Nanite, or
 * in a program without a streaming manager are skipped.
 */
UE_API void InitResources(FResources& Resources, const UObject* Owner);

#if WITH_EDITOR
/**
 * Same as InitResources(Resources, Owner) for resources whose streaming pages are in the derived data cache
 * (NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC): the streaming manager fetches them with this key and raw hash.
 * It keeps a copy, so the key and hash must be final before this call; resources whose cache state changes register again.
 */
UE_API void InitResources(FResources& Resources, const UObject* Owner, const UE::DerivedData::FCacheKeyProxy& DDCKey, const FIoHash& DDCRawHash);
#endif

/** Unregisters the resources from the streaming manager on the render thread. Returns false when InitResources skipped them. */
UE_API bool ReleaseResources(FResources& Resources);

} // namespace Nanite

#undef UE_API
