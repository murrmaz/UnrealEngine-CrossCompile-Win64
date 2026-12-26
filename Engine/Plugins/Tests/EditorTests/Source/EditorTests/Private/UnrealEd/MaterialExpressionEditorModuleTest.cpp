// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialExpressionEditorModuleTest.h"

#include "Materials/Translation/MaterialEmitter.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialExpressionEditorModuleTest)

void UMaterialExpressionEditorModuleTest::Build(FMaterialEmitter& Emitter)
{
	Emitter.Output(0, Emitter.ConstantFloat3({ 0.25f, 0.5f, 0.75f }));
}
