// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Templates/SharedPointer.h"

#define UE_API MESHPAINTINGCORE_API

class IMeshPaintComponentAdapter;
class UMeshComponent;
class FReferenceCollector;

/**
 * Factory for IMeshPaintGeometryAdapter
 */
class IMeshPaintComponentAdapterFactory
{
public:
	virtual TSharedPtr<IMeshPaintComponentAdapter> Construct(UMeshComponent* InComponent, int32 InMeshLODIndex) const = 0;
	virtual void InitializeAdapterGlobals() = 0;
	virtual void AddReferencedObjectsGlobals(FReferenceCollector& Collector) = 0;
	virtual void CleanupGlobals() = 0;
	virtual ~IMeshPaintComponentAdapterFactory() = default;
};

namespace UE::MeshPaintingCore
{
	/**
	 * Adds a factory that builds adapters for the mesh components it supports. A later registration is tried first, so a
	 * factory for a more specialized component type wins over the built-in ones. Unregister it before the owning module unloads.
	 */
	UE_API void RegisterAdapterFactory(TSharedRef<IMeshPaintComponentAdapterFactory> InFactory);
	UE_API void UnregisterAdapterFactory(TSharedRef<IMeshPaintComponentAdapterFactory> const& InFactory);

	/** Returns an adapter from the first registered factory that supports the component, or null when none does. */
	[[nodiscard]] UE_API TSharedPtr<IMeshPaintComponentAdapter> CreateAdapterForMesh(UMeshComponent* InComponent, int32 InPaintingMeshLODIndex);
}

#undef UE_API
