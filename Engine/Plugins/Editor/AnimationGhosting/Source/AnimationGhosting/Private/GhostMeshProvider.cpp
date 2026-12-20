// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GhostMeshProvider.h"

#include "UObject/Class.h"
#include "UObject/Object.h"

namespace UE
{
namespace AnimationGhosting
{

FGhostMeshProviderRegistry& FGhostMeshProviderRegistry::Get()
{
	static FGhostMeshProviderRegistry Registry;
	return Registry;
}

void FGhostMeshProviderRegistry::RegisterProvider(const UClass* InObjectClass, FProvider InProvider)
{
	if (InObjectClass && InProvider)
	{
		Providers.Add(InObjectClass, MoveTemp(InProvider));
	}
}

void FGhostMeshProviderRegistry::UnregisterProvider(const UClass* InObjectClass)
{
	Providers.Remove(InObjectClass);
}

bool FGhostMeshProviderRegistry::FindGhostMesh(UObject* InObject, USkeletalMeshComponent* InBoundComponent, FGhostMeshSource& OutSource) const
{
	for (const UClass* Class = InObject ? InObject->GetClass() : nullptr; Class; Class = Class->GetSuperClass())
	{
		if (const FProvider* Provider = Providers.Find(Class))
		{
			return (*Provider)(InObject, InBoundComponent, OutSource);
		}
	}
	return false;
}

} // namespace AnimationGhosting
} // namespace UE
