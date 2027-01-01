// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterfaceExtension.h"

#include "MaterialFunctionInstanceEngineExtension.generated.h"

#if WITH_EDITOR
/** Recompiles the materials that use a material function instance, and makes its preview material. */
UPARTIAL(UMaterialFunctionInstance)
struct FMaterialFunctionInstanceEngineExtension : public FMaterialFunctionInterfaceExtension
{
	GENERATED_BODY()

	virtual void RecompileWithDependents() override;
	virtual UMaterialInterface* GetPreviewMaterial() override;
};
#endif // WITH_EDITOR
