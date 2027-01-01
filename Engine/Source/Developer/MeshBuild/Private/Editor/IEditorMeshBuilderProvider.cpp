// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Editor/IEditorMeshBuilderProvider.h"
#include "Modules/ModuleManager.h"

// The header declares the provider only with editor-only data; games reach this module through MeshBuilder's include
// path without it
#if WITH_EDITORONLY_DATA

namespace
{
	IEditorMeshBuilderProvider* GEditorMeshBuilderProvider = nullptr;
}

void SetEditorMeshBuilderProvider(IEditorMeshBuilderProvider* InProvider) { GEditorMeshBuilderProvider = InProvider; }

IEditorMeshBuilderProvider* GetEditorMeshBuilderProvider()
{
	if (!GEditorMeshBuilderProvider)
	{
		// Registers the provider synchronously in FMeshBuilderModule::StartupModule. Engine lists MeshBuilder as a
		// dynamically loaded module, so the editor builds it. A program without Engine that builds meshes must add
		// MeshBuilder to its own modules.
		FModuleManager::Get().LoadModuleChecked(TEXT("MeshBuilder"));
		checkf(GEditorMeshBuilderProvider, TEXT("MeshBuilder module loaded without registering the editor mesh builder provider"));
	}
	return GEditorMeshBuilderProvider;
}

#endif // WITH_EDITORONLY_DATA
