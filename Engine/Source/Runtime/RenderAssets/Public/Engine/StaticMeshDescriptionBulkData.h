// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "MeshDescriptionBaseBulkData.h"
#include "UObject/ObjectMacros.h"

#include "StaticMeshDescriptionBulkData.generated.h"

/**
 * UObject wrapper for FMeshDescriptionBulkData: the bulk data of a static mesh source model. Saved static meshes hold it as a
 * subobject in builds of every kind, so it lives here rather than with the editor-only source model. ScriptPackage=Engine keeps
 * the class path that saved meshes name.
 */
UCLASS(MinimalAPI, ScriptPackage=Engine)
class UStaticMeshDescriptionBulkData : public UMeshDescriptionBaseBulkData
{
	GENERATED_BODY()

public:
	RENDERASSETS_API UStaticMeshDescriptionBulkData();
};
