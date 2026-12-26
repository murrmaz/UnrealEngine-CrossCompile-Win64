// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/StaticMeshDerivedDataEvents.h"

#if WITH_EDITOR
#include "Engine/StaticMesh.h"
#include "Templates/Casts.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshDerivedDataEvents)

#if WITH_EDITOR
IStaticMeshDerivedDataEvents& IStaticMeshDerivedDataEvents::Get(UStaticMesh* Mesh)
{
	if (IStaticMeshDerivedDataEvents* Events = Cast<IStaticMeshDerivedDataEvents>(Mesh))
	{
		return *Events;
	}
	// The interface defaults are how a mesh behaves without the derived data partial, as in a target without the mesh build.
	static struct FNoDerivedDataEvents final : IStaticMeshDerivedDataEvents {} Defaults;
	return Defaults;
}

const IStaticMeshDerivedDataEvents& IStaticMeshDerivedDataEvents::Get(const UStaticMesh* Mesh)
{
	return Get(const_cast<UStaticMesh*>(Mesh));
}
#endif
