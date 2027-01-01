// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInstanceEngineExtension.h"

#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "Materials/MaterialUpdateContext.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "Materials/MaterialFunctionInstanceBuildData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionInstanceEngineExtension)

#if WITH_EDITOR
void FMaterialFunctionInstanceEngineExtension::RecompileWithDependents()
{
	FMaterialUpdateContext UpdateContext;
	GetOwner().ForceRecompileForRendering(UpdateContext, nullptr);
}

UMaterialInterface* FMaterialFunctionInstanceEngineExtension::GetPreviewMaterial()
{
	UMaterialFunctionInstance& Instance = GetOwner();
	FMaterialFunctionInstanceBuildData& BuildData = Instance.GetPartial<FMaterialFunctionInstanceBuildData>();
	if (nullptr == BuildData.PreviewMaterial)
	{
		BuildData.PreviewMaterial = NewObject<UMaterialInstanceConstant>((UObject*)GetTransientPackage(), FName("None"), RF_Transient);
	}

	// Update parameters in case they've changed so we get a live preview.
	// Once the preview material is created for a material function instance we never re-create it again
	// so it is important to take parameter updates so thumbnail and preview renders are correct.
	UMaterialInstanceConstant* PreviewMaterial = BuildData.PreviewMaterial;
	PreviewMaterial->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Instance.Parent ? Instance.Parent->GetPreviewMaterial() : nullptr);
	BuildData.OverrideMaterialInstanceParameterValues(PreviewMaterial);
	PreviewMaterial->PreEditChange(nullptr);
	PreviewMaterial->PostEditChange();

	return PreviewMaterial;
}
#endif // WITH_EDITOR
