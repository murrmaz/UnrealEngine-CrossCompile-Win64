// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Materials/MaterialAttributeDefinitions.h"

#define UE_API ENGINE_API

class FMaterialCompiler;
class UMaterialExpressionCustomOutput;

/**
 * Material property to attribute data mappings, with the parts that need the material compiler, or the expressions.
 * The definitions themselves are in MaterialBuild's FMaterialAttributeDefinitions. Editor only, like MaterialBuild.
 */
class FMaterialAttributeDefinitionMap : public FMaterialAttributeDefinitions
{
public:
	/** Sets the shading model blend function and the material cache expression class, which are in Engine. Called at engine pre-init. */
	static void RegisterEngineParts();

	/** Compiles the default value of a material attribute */
	static UE_API int32 CompileDefaultValue(const FMaterialAttributeDefinition& Attribute, FMaterialCompiler* Compiler);

	/** Compiles the default expression for a material attribute */
	static UE_API int32 CompileDefaultExpression(FMaterialCompiler* Compiler, EMaterialProperty Property);

	/** Compiles the default expression for a material attribute */
	static UE_API int32 CompileDefaultExpression(FMaterialCompiler* Compiler, const FGuid& AttributeID);

	/** Returns a bitmask of all supported custom output attributes in the given array of custom output expressions */
	static UE_API uint64 GetCustomOutputNodesBitmask(TConstArrayView<UMaterialExpressionCustomOutput*> Expressions);
};

/**
 * Compile a select "blend" between ShadingModels
 *
 * @param Compiler				The compiler to add code to
 * @param A						Select A if Alpha is less than 0.5f
 * @param B						Select B if Alpha is greater or equal to 0.5f
 * @param Alpha					Bland factor [0..1]
 * @return						Index to a new code chunk
 */
extern UE_API int32 CompileShadingModelBlendFunction(FMaterialCompiler* Compiler, const int32 A, const int32 B, const int32 Alpha);

#undef UE_API

#endif // WITH_EDITOR
