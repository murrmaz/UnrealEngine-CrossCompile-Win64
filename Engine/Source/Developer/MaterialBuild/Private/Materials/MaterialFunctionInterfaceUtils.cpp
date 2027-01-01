// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInterfaceUtils.h"

#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"

#if WITH_EDITOR
void UE::MaterialBuild::GetDependentFunctions(const UMaterialFunctionInterface& Function, TArray<UMaterialFunctionInterface*>& OutFunctions)
{
	// The parents of an instance are added even when a function that awaits its PostLoad stops the walk below them
	UMaterialFunctionInterface* Parent = nullptr;
	if (Function.GetParentFunction(Parent))
	{
		if (Parent)
		{
			GetDependentFunctions(*Parent, OutFunctions);
			OutFunctions.AddUnique(Parent);
		}
		return;
	}

	Function.GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions([&OutFunctions](UMaterialFunctionInterface* DependentFunction)
	{
		OutFunctions.AddUnique(DependentFunction);
		return true;
	});
}

TArray<UMaterialFunctionInterface*> UE::MaterialBuild::GetDependenciesAndBaseFunction(UMaterialFunctionInterface& Function)
{
	TArray<UMaterialFunctionInterface*> Functions;
	if (UMaterialFunctionInterface* BaseFunction = Function.GetBaseFunctionInterface())
	{
		GetDependentFunctions(*BaseFunction, Functions);
		Functions.AddUnique(BaseFunction);
	}
	return Functions;
}
#endif // WITH_EDITOR
