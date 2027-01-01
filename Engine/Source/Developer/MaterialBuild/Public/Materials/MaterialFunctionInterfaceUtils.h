// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Templates/Casts.h"

#define UE_API MATERIALBUILD_API

class UMaterialExpression;

namespace UE::MaterialBuild
{

/** Adds the functions Function depends on, directly or through nested calls, to OutFunctions, each once. */
UE_API void GetDependentFunctions(const UMaterialFunctionInterface& Function, TArray<UMaterialFunctionInterface*>& OutFunctions);

/** Returns the functions Function's base function depends on, each once, then the base function itself. Empty if Function has no base function. */
UE_API TArray<UMaterialFunctionInterface*> GetDependenciesAndBaseFunction(UMaterialFunctionInterface& Function);

/** Adds the expressions of ExpressionType in Function's base function, and with bRecursive in every function it depends on, to OutExpressions. */
template<typename ExpressionType>
void GetAllExpressionsOfType(UMaterialFunctionInterface& Function, TArray<ExpressionType*>& OutExpressions, const bool bRecursive = true)
{
	TArray<UMaterialFunctionInterface*> Functions;
	if (bRecursive)
	{
		Functions = GetDependenciesAndBaseFunction(Function);
	}
	else if (UMaterialFunctionInterface* BaseFunction = Function.GetBaseFunctionInterface())
	{
		Functions.Add(BaseFunction);
	}

	for (UMaterialFunctionInterface* SearchedFunction : Functions)
	{
		for (UMaterialExpression* Expression : SearchedFunction->GetExpressions())
		{
			if (ExpressionType* ExpressionOfType = Cast<ExpressionType>(Expression))
			{
				OutExpressions.Add(ExpressionOfType);
			}
		}
	}
}

/**
 * Sets Parameter.ExpressionGUID from the first ExpressionType parameter expression named Parameter.ParameterInfo.Name, searching the
 * functions Function's base function depends on before the base function itself. Returns whether a matching expression was found.
 */
template<typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(UMaterialFunctionInterface& Function, ParameterType& Parameter)
{
	for (UMaterialFunctionInterface* SearchedFunction : GetDependenciesAndBaseFunction(Function))
	{
		for (UMaterialExpression* Expression : SearchedFunction->GetExpressions())
		{
			if (ExpressionType* ParameterExpression = Cast<ExpressionType>(Expression))
			{
				if (ParameterExpression->ParameterName == Parameter.ParameterInfo.Name)
				{
					Parameter.ExpressionGUID = ParameterExpression->ExpressionGUID;
					return true;
				}
			}
		}
	}
	return false;
}

} // namespace UE::MaterialBuild

#undef UE_API
