// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunctionInterface.h"

#include "MaterialFunctionInterfaceExtension.generated.h"

class UMaterialInterface;

#if WITH_EDITORONLY_DATA
/**
 * The editor steps of a material function that touch the materials rendering with it. The module that updates those materials
 * overrides these in a partial of UMaterialFunctionInstance that derives from this one. By default nothing renders with the
 * function: there is nothing to recompile and no preview material.
 */
UPARTIAL(UMaterialFunctionInterface)
struct FMaterialFunctionInterfaceExtension
{
	GENERATED_BODY()

	virtual ~FMaterialFunctionInterfaceExtension() = default;

	/** Gives the function a new StateId and recompiles the materials that use it, directly or through other functions. */
	virtual void RecompileWithDependents() {}

	/** Returns a material that previews the function with its current parameter values, or null. */
	virtual UMaterialInterface* GetPreviewMaterial() { return nullptr; }
};
#endif // WITH_EDITORONLY_DATA
