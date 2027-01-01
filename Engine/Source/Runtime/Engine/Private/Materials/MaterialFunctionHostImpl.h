// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

class UMaterialFunction;
class UMaterialInterface;
struct FPropertyChangedEvent;

// The parts of UMaterialFunction that need Engine: the preview material and the material graph the editor shows. They are defined in
// MaterialExpressions.cpp, and the Engine material build host forwards to them. MaterialBuild's FMaterialFunctionEditorFunctions reads
// the function's expressions.
namespace UE::Materials::Private
{
#if WITH_EDITOR
	void MaterialFunction_PostEditChangePropertyImpl(UMaterialFunction& Function, FPropertyChangedEvent& PropertyChangedEvent);
	UMaterialInterface* MaterialFunction_GetPreviewMaterialImpl(UMaterialFunction& Function);
#endif // WITH_EDITOR
}
