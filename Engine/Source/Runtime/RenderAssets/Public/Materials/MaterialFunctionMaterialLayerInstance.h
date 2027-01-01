// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunctionInstance.h"

#include "MaterialFunctionMaterialLayerInstance.generated.h"

/**
* Specialized Material Function Instance that instances a layer
*/
UCLASS(hidecategories = object, MinimalAPI, ScriptPackage=Engine)
class UMaterialFunctionMaterialLayerInstance : public UMaterialFunctionInstance
{
	GENERATED_BODY()
};
