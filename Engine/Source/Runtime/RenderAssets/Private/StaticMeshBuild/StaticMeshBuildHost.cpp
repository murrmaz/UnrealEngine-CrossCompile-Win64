// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/IStaticMeshBuildHost.h"

#if WITH_EDITOR
namespace UE::StaticMesh::Private
{
	// Without an editor host no async task starts, so there is nothing to wait for or cancel.
	struct FDefaultBuildHost final : IStaticMeshBuildHost
	{
		virtual void FinishCompilation(UStaticMesh&, bool) override {}
		virtual void MarkAsCanceled(UE::Tasks::FCancellationToken&) override {}
		virtual bool TryStartAsyncPostLoad(UStaticMesh&, TUniquePtr<FStaticMeshPostLoadContext>&) override { return false; }
		virtual void ShowNaniteAssembliesDisabledWarning() override {}
		virtual TUniquePtr<ITransaction> BeginTransaction(const FText&) override { return nullptr; }
	};

	static IStaticMeshBuildHost* GBuildHost = nullptr;
}

void IStaticMeshBuildHost::Set(IStaticMeshBuildHost* Host)
{
	UE::StaticMesh::Private::GBuildHost = Host;
}

bool IStaticMeshBuildHost::IsRegistered()
{
	return UE::StaticMesh::Private::GBuildHost != nullptr;
}

IStaticMeshBuildHost& IStaticMeshBuildHost::Get()
{
	using namespace UE::StaticMesh::Private;
	if (GBuildHost)
	{
		return *GBuildHost;
	}
	static FDefaultBuildHost Default;
	return Default;
}
#endif
