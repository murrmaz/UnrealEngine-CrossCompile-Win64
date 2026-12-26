// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialExpression.h"

#include "MaterialExpressionEditorModuleTest.generated.h"

/**
 * A constant color whose class only an editor with this plugin has. A material that uses it tests what a cooker does with
 * an expression class it doesn't have: Layer1Project's /Game/Tests/M_UnknownExpression, which its CookMaterials test cooks.
 * Private keeps it out of the material editor's node list.
 */
UCLASS(meta=(Private))
class UMaterialExpressionEditorModuleTest : public UMaterialExpression
{
	GENERATED_BODY()

public:
	virtual void Build(FMaterialEmitter& Emitter) override;
};
