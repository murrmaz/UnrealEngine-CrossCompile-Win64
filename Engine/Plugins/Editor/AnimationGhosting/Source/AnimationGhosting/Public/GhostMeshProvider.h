// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Map.h"
#include "Templates/Function.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

#define UE_API ANIMATIONGHOSTING_API

class UClass;
class UObject;
class USkeletalMesh;
class USkeletalMeshComponent;

namespace UE
{
namespace AnimationGhosting
{

/** A skinned mesh drawn as the ghost of an object that has no mesh of its own, and the component whose pose it takes. */
struct FGhostMeshSource
{
	/** Mesh to draw; it has the reference skeleton of SourceComponent's mesh. */
	USkeletalMesh* SkeletalMesh = nullptr;

	/** Component whose bone pose and world transform the ghost takes at each ghost frame. */
	USkeletalMeshComponent* SourceComponent = nullptr;
};

/** Maps object classes to functions that provide the mesh ghosts draw for objects of that class. */
class FGhostMeshProviderRegistry
{
public:
	/** Fills OutSource for InObject, which belongs to the rig or actor bound to InBoundComponent; returns false when there is no mesh. */
	using FProvider = TFunction<bool(UObject* InObject, USkeletalMeshComponent* InBoundComponent, FGhostMeshSource& OutSource)>;

	static UE_API FGhostMeshProviderRegistry& Get();

	/** Registers the provider for objects of InObjectClass and its subclasses, replacing any provider already registered for the class. */
	UE_API void RegisterProvider(const UClass* InObjectClass, FProvider InProvider);

	UE_API void UnregisterProvider(const UClass* InObjectClass);

	/** Runs the provider registered for InObject's class or the nearest registered parent class. */
	UE_API bool FindGhostMesh(UObject* InObject, USkeletalMeshComponent* InBoundComponent, FGhostMeshSource& OutSource) const;

private:
	TMap<TWeakObjectPtr<const UClass>, FProvider> Providers;
};

} // namespace AnimationGhosting
} // namespace UE

#undef UE_API
