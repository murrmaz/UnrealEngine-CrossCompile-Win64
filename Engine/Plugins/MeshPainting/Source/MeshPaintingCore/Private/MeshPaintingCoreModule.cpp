// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintComponentAdapterFactory.h"
#include "MeshPaintGeometryCollectionAdapter.h"
#include "MeshPaintingCoreTypes.h"
#include "MeshPaintSkeletalMeshAdapter.h"
#include "MeshPaintSplineMeshAdapter.h"
#include "MeshPaintStaticMeshAdapter.h"
#include "Modules/ModuleManager.h"
#include "PixelFormat.h"

namespace UE::MeshPaintingCore
{
	int32 GetMaxSupportedBytesPerPixelForPainting()
	{
		return GPixelFormats[PF_B8G8R8A8].BlockBytes;
	}
}

class FMeshPaintingCoreModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// A later registration is tried first, so register the most specialized last. Spline meshes are static mesh components,
		// so the spline factory must come after the static one.
		RegisterAdapterFactory(MakeShared<FMeshPaintGeometryCollectionComponentAdapterFactory>());
		RegisterAdapterFactory(MakeShared<FMeshPaintSkeletalMeshComponentAdapterFactory>());
		RegisterAdapterFactory(MakeShared<FMeshPaintStaticMeshComponentAdapterFactory>());
		RegisterAdapterFactory(MakeShared<FMeshPaintSplineMeshComponentAdapterFactory>());
	}

	virtual void ShutdownModule() override
	{
		for (TSharedRef<IMeshPaintComponentAdapterFactory> const& Factory : RegisteredFactories)
		{
			UE::MeshPaintingCore::UnregisterAdapterFactory(Factory);
		}
		RegisteredFactories.Reset();
	}

private:
	void RegisterAdapterFactory(TSharedRef<IMeshPaintComponentAdapterFactory> InFactory)
	{
		UE::MeshPaintingCore::RegisterAdapterFactory(InFactory);
		RegisteredFactories.Add(MoveTemp(InFactory));
	}

	TArray<TSharedRef<IMeshPaintComponentAdapterFactory>> RegisteredFactories;
};

IMPLEMENT_MODULE(FMeshPaintingCoreModule, MeshPaintingCore)
