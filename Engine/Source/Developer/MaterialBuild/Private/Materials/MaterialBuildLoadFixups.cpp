// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialBuildLoadFixups.h"

#if WITH_EDITOR

#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionFeatureLevelSwitch.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "UObject/ObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

namespace UE::MaterialBuild
{

//Reorder the output index for any FExpressionInput connected to a UMaterialExpressionBreakMaterialAttributes.
//If the order of pins in the material results or the make/break attributes nodes changes
//then the OutputIndex stored in any FExpressionInput coming from UMaterialExpressionBreakMaterialAttributes will be wrong and needs reordering.
void ReorderMaterialAttributeInput(FExpressionInput* Input, const FPackageFileVersion& UEVer, int32 RenderObjVer, int32 UE5MainVer)
{
	if (Input && Input->Expression && Input->Expression->IsA(UMaterialExpressionBreakMaterialAttributes::StaticClass()))
	{
		if (UEVer < VER_UE4_MATERIAL_ATTRIBUTES_REORDERING)
		{
			switch (Input->OutputIndex)
			{
			case 4: Input->OutputIndex = 7; break;
			case 5: Input->OutputIndex = 4; break;
			case 6: Input->OutputIndex = 5; break;
			case 7: Input->OutputIndex = 6; break;
			}
		}

		if (UEVer < VER_UE4_FIX_REFRACTION_INPUT_MASKING && Input->OutputIndex == 13)
		{
			Input->Mask = 1;
			Input->MaskR = 1;
			Input->MaskG = 1;
			Input->MaskB = 1;
			Input->MaskA = 0;
		}

		// closest version to the clear coat change
		if (UEVer < VER_UE4_ADD_ROOTCOMPONENT_TO_FOLIAGEACTOR && Input->OutputIndex >= 12)
		{
			Input->OutputIndex += 2;
		}

		if (RenderObjVer < FRenderingObjectVersion::AnisotropicMaterial)
		{
			int32 OutputIdx = Input->OutputIndex;

			if (OutputIdx >= 4)
			{
				++Input->OutputIndex;
			}

			if (OutputIdx >= 8)
			{
				++Input->OutputIndex;
			}
		}

		if (UE5MainVer < FUE5MainStreamObjectVersion::RemovingTessellationParameters)
		{
			// Removing MP_WorldDisplacement (11) and MP_TessellationMultiplier (12)
			if (Input->OutputIndex == 11 || Input->OutputIndex == 12)
			{
				Input->Expression = nullptr;
			}
			else if (Input->OutputIndex >= 13)
			{
				Input->OutputIndex -= 2;
			}
		}
	}
}

void ReorderMaterialAttributeInputs(UMaterial& Material)
{
	const int32 UE5MainVer = Material.GetLinkerCustomVersion(FUE5MainStreamObjectVersion::GUID);
	const FPackageFileVersion UEVer = Material.GetLinkerUEVersion();
	const int32 RenderObjVer = Material.GetLinkerCustomVersion(FRenderingObjectVersion::GUID);
	ReorderMaterialAttributeInputs(Material, UEVer, RenderObjVer, UE5MainVer);
}

void ReorderMaterialAttributeInputs(UMaterial& Material, const FPackageFileVersion& UEVer, int32 RenderObjVer, int32 UE5MainVer)
{
	UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();
	check(EditorOnly != nullptr);
	FMaterialLegacyBuildData& LegacyData = Material.GetPartial<FMaterialLegacyBuildData>();

	auto Reorder = [&](FExpressionInput* Input)
	{
		ReorderMaterialAttributeInput(Input, UEVer, RenderObjVer, UE5MainVer);
	};

	Reorder(&LegacyData.DiffuseColor_DEPRECATED);
	Reorder(&LegacyData.SpecularColor_DEPRECATED);
	Reorder(&EditorOnly->BaseColor);
	Reorder(&EditorOnly->Metallic);
	Reorder(&EditorOnly->Specular);
	Reorder(&EditorOnly->Roughness);
	Reorder(&EditorOnly->Anisotropy);
	Reorder(&EditorOnly->Normal);
	Reorder(&EditorOnly->Tangent);
	Reorder(&EditorOnly->EmissiveColor);
	Reorder(&EditorOnly->Opacity);
	Reorder(&EditorOnly->OpacityMask);
	Reorder(&EditorOnly->WorldPositionOffset);
	Reorder(&EditorOnly->SubsurfaceColor);
	Reorder(&EditorOnly->ClearCoat);
	Reorder(&EditorOnly->ClearCoatRoughness);
	Reorder(&EditorOnly->AmbientOcclusion);
	Reorder(&EditorOnly->Refraction);
	for (int32 UVIndex = 0; UVIndex < 8; ++UVIndex)
	{
		Reorder(&EditorOnly->CustomizedUVs[UVIndex]);
	}
	Reorder(&EditorOnly->PixelDepthOffset);
	Reorder(&EditorOnly->ShadingModelFromMaterialExpression);
	Reorder(&EditorOnly->FrontMaterial);
	Reorder(&EditorOnly->SurfaceThickness);
	Reorder(&EditorOnly->Displacement);
}

bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>> InExpressions)
{
	bool bRequiredChange = false;
	for (int32 ExpressionIndex = 0; ExpressionIndex < InExpressions.Num(); ExpressionIndex++)
	{
		UMaterialExpressionFeatureLevelSwitch* Expression = Cast<UMaterialExpressionFeatureLevelSwitch>(InExpressions[ExpressionIndex]);
		if (Expression != nullptr)
		{
			FExpressionInput const& ExpressionSM5 = Expression->Inputs[ERHIFeatureLevel::SM5];
			FExpressionInput& ExpressionSM6 = Expression->Inputs[ERHIFeatureLevel::SM6];

			if (ExpressionSM5.IsConnected() && !ExpressionSM6.IsConnected())
			{
				ExpressionSM6.Connect(ExpressionSM5.OutputIndex, ExpressionSM5.Expression);
				bRequiredChange = true;
			}
		}
	}

	return bRequiredChange;
}

bool IsRefractionPinPluggedIn(const UMaterialEditorOnlyData& EditorOnly, TFunctionRef<void(TFunctionRef<bool(UMaterialExpression*)>)> ForEachExpression)
{
	// check for a distortion value
	if (EditorOnly.Refraction.Expression
		|| (EditorOnly.Refraction.UseConstant && FMath::Abs(EditorOnly.Refraction.Constant - 1.0f) >= UE_KINDA_SMALL_NUMBER))
	{
		return true;
	}

	// check the material attributes for refraction expressions as well
	if (EditorOnly.MaterialAttributes.Expression)
	{
		// The node that possibly sets the refraction attribute can be anywhere in the sub-graph that eventually connects
		// to the material output expression. Look for any Make Material Attributes node, including those in functions, and
		// check whether it writes to the Refraction attribute. It does not check if the node is really connected to the
		// graph, so it can be over conservative.
		bool bFound = false;
		ForEachExpression([&bFound](UMaterialExpression* Expression)
		{
			const UMaterialExpressionMakeMaterialAttributes* Make = Cast<UMaterialExpressionMakeMaterialAttributes>(Expression);
			if (Make && Make->Refraction.Expression)
			{
				bFound = true;
			}
			return !bFound;
		});
		return bFound;
	}

	return false;
}

} // namespace UE::MaterialBuild

#endif // WITH_EDITOR
