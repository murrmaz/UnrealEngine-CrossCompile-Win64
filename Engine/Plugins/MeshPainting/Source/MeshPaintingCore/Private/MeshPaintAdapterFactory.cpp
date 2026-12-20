// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintAdapterFactory.h"
#include "MeshPaintAdapterRegistry.h"
#include "MeshPaintComponentAdapterFactory.h"

// The deprecated public FactoryList stays the storage until it is removed, so factories that code still adds to it directly
// keep working beside the ones registered through UE::MeshPaintingCore.
PRAGMA_DISABLE_DEPRECATION_WARNINGS

TArray<TSharedPtr<class IMeshPaintComponentAdapterFactory>> FMeshPaintComponentAdapterFactory::FactoryList;

namespace UE::MeshPaintingCore
{
	void RegisterAdapterFactory(TSharedRef<IMeshPaintComponentAdapterFactory> InFactory)
	{
		FMeshPaintComponentAdapterFactory::FactoryList.Insert(TSharedPtr<IMeshPaintComponentAdapterFactory>(MoveTemp(InFactory)), 0);
	}

	void UnregisterAdapterFactory(TSharedRef<IMeshPaintComponentAdapterFactory> const& InFactory)
	{
		FMeshPaintComponentAdapterFactory::FactoryList.Remove(InFactory);
	}

	TSharedPtr<IMeshPaintComponentAdapter> CreateAdapterForMesh(UMeshComponent* InComponent, int32 InPaintingMeshLODIndex)
	{
		for (TSharedPtr<IMeshPaintComponentAdapterFactory> const& Factory : FMeshPaintComponentAdapterFactory::FactoryList)
		{
			TSharedPtr<IMeshPaintComponentAdapter> Result = Factory->Construct(InComponent, InPaintingMeshLODIndex);
			if (Result.IsValid())
			{
				return Result;
			}
		}
		return nullptr;
	}

	void CleanupAdapterGlobals()
	{
		for (TSharedPtr<IMeshPaintComponentAdapterFactory> const& Factory : FMeshPaintComponentAdapterFactory::FactoryList)
		{
			Factory->CleanupGlobals();
		}
	}
}

TSharedPtr<class IMeshPaintComponentAdapter> FMeshPaintComponentAdapterFactory::CreateAdapterForMesh(UMeshComponent* InComponent, int32 InPaintingMeshLODIndex)
{
	return UE::MeshPaintingCore::CreateAdapterForMesh(InComponent, InPaintingMeshLODIndex);
}

void FMeshPaintComponentAdapterFactory::InitializeAdapterGlobals()
{
	for (const auto& Factory : FactoryList)
	{
		Factory->InitializeAdapterGlobals();
	}
}

void FMeshPaintComponentAdapterFactory::AddReferencedObjectsGlobals(FReferenceCollector& Collector)
{
	for (const auto& Factory : FactoryList)
	{
		Factory->AddReferencedObjectsGlobals(Collector);
	}
}

void FMeshPaintComponentAdapterFactory::CleanupGlobals()
{
	UE::MeshPaintingCore::CleanupAdapterGlobals();
}

PRAGMA_ENABLE_DEPRECATION_WARNINGS
