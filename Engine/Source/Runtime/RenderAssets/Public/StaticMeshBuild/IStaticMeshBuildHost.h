// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Templates/UniquePtr.h"

#define UE_API RENDERASSETS_API

class FText;
class FStaticMeshPostLoadContext;
class UStaticMesh;
namespace UE::Tasks { class FCancellationToken; }

#if WITH_EDITOR

/** Editor services shared by meshes. The mesh's own build steps belong to its build partial. */
class IStaticMeshBuildHost
{
public:
	/** Change only while no mesh is loading or building. Null restores the synchronous defaults. */
	static UE_API void Set(IStaticMeshBuildHost* Host);
	static UE_API IStaticMeshBuildHost& Get();
	/** The build partial may launch work only when a host can wait for it. */
	static UE_API bool IsRegistered();

	virtual void FinishCompilation(UStaticMesh& Mesh, bool bIncludeDependentMeshes = false) = 0;
	virtual void MarkAsCanceled(UE::Tasks::FCancellationToken& Token) = 0;
	/** Takes ownership of Context only if the host starts the task. */
	virtual bool TryStartAsyncPostLoad(UStaticMesh& Mesh, TUniquePtr<FStaticMeshPostLoadContext>& Context) = 0;
	virtual void ShowNaniteAssembliesDisabledWarning() = 0;

	/** Keeps the editor transaction open until the caller finishes editing the mesh. */
	struct ITransaction
	{
		virtual ~ITransaction() = default;
	};
	virtual TUniquePtr<ITransaction> BeginTransaction(const FText& Description) = 0;

protected:
	~IStaticMeshBuildHost() = default;
};

#endif // WITH_EDITOR

#undef UE_API
