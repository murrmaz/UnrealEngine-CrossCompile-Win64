// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Templates/SharedPointer.h"

#define UE_API MESHPAINTINGCORE_API

class UMeshComponent;
class IMeshPaintComponentAdapterFactory;
class FReferenceCollector;

class UE_DEPRECATED(6.0, "Use UE::MeshPaintingCore::RegisterAdapterFactory, UnregisterAdapterFactory and CreateAdapterForMesh in MeshPaintComponentAdapterFactory.h.") FMeshPaintComponentAdapterFactory
{
public:
	static UE_API TArray<TSharedPtr<IMeshPaintComponentAdapterFactory>> FactoryList;

public:
	static UE_API TSharedPtr<class IMeshPaintComponentAdapter> CreateAdapterForMesh(UMeshComponent* InComponent, int32 InPaintingMeshLODIndex);
	static UE_API void InitializeAdapterGlobals();
	static UE_API void AddReferencedObjectsGlobals(FReferenceCollector& Collector);
	static UE_API void CleanupGlobals();
};

#undef UE_API
