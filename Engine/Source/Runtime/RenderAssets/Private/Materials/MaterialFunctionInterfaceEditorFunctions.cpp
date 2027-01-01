// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionInterfaceEditorFunctions)

#if WITH_EDITORONLY_DATA
bool FMaterialFunctionInterfaceEditorFunctions::IsDependent(UMaterialFunctionInterface* OtherFunction)
{
	UMaterialFunctionInterface* Parent = nullptr;
	if (GetOwner().GetParentFunction(Parent))
	{
		return Parent && Parent->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IsDependent(OtherFunction);
	}
	return OtherFunction == &GetOwner();
}

bool FMaterialFunctionInterfaceEditorFunctions::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	UMaterialFunctionInterface* Parent = nullptr;
	GetOwner().GetParentFunction(Parent);
	return !Parent || (Parent->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IterateDependentFunctions(Predicate) && Predicate(Parent));
}
#endif // WITH_EDITORONLY_DATA
