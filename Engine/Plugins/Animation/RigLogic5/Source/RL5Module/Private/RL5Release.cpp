// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5Release.h"

#include "RL5MeshMapping.h"
#include "RL5SharedRig.h"

void FRL5Residency::ReleaseOnAWorker(const FRL5SharedRig& Rig, TSharedPtr<const FRL5MeshCapture>&& Mesh, TSharedPtr<const FRL5MeshMapping>&& Mapping)
{
	FNodeRelease Released;
	Released.Mesh = MoveTemp(Mesh);
	Released.Mapping = MoveTemp(Mapping);
	// Handed whether or not another holder stands: a uniqueness test here and a reset behind it lets two threads dropping
	// the last two references both find another, and the free run on the second's thread.
	if (Released.Mesh.IsValid() || Released.Mapping.IsValid())
	{
		Released.ForTestRecord([&Rig](TSharedPtr<FRL5ReleaseCounts>& Counts)
		{
			Rig.ForTestRecord([&Counts](const TSharedRef<FRL5ReleaseCounts>& Record) { Counts = Record; });
		});
		ReleaseOnAWorker(MoveTemp(Released));
	}
}

void FRL5Residency::WaitForReleases()
{
	FRL5Module::GetReleasePipe().WaitUntilEmpty();
}

void FRL5Residency::CountTheDestroyed(FRL5ResidencyUpdate& Released)
{
	Released.ForTestRecord([&Released](const TSharedPtr<FRL5ReleaseCounts>& Counts)
	{
		for (const TSharedPtr<const FRL5MeshMapping>& Each : Released.Mappings)
		{
			Counts->NumMappingsDestroyed += Each.IsUnique() ? 1u : 0u;
		}
		Counts->NumRigNamesDestroyed += Released.Names.IsSet() ? 1u : 0u;
	});
}

void FRL5Residency::CountTheDestroyed(FNodeRelease& Released)
{
	Released.ForTestRecord([&Released](const TSharedPtr<FRL5ReleaseCounts>& Counts)
	{
		Counts->NumNodeReleases += (Released.Mesh.IsUnique() || Released.Mapping.IsUnique()) ? 1u : 0u;
		Counts->NumMappingsDestroyed += Released.Mapping.IsUnique() ? 1u : 0u;
	});
}
