// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialTranslationQueries.h"

#if WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "RenderUtils.h"

static int32 GLWCEnabled = 1;
static FAutoConsoleVariableRef CVarLWCEnabled(
	TEXT("r.MaterialEditor.LWCEnabled"),
	GLWCEnabled,
	TEXT("Enable generation of LWC values in materials. If disabled, materials will perform all operations at float-precision")
);

namespace MaterialTranslation
{

TArray<FBuiltinDeclarationInfo> GetBuiltinDeclarations()
{
	TArray<FBuiltinDeclarationInfo> Declarations;
	const MaterialExternalCodeRegistry& Registry = MaterialExternalCodeRegistry::Get();
	for (const FMaterialExternalCodeDeclaration& Listed : GetDefault<UMaterialBuiltinCollection>()->Builtins)
	{
		// A declaration taking more arguments than Builtin passes can't be called.
		const FMaterialExternalCodeDeclaration* Declaration = Registry.FindExternalCode(Listed.Name);
		if (Declaration && Declaration->NumArguments <= FMaterialEmitter::MaxBuiltinArguments)
		{
			Declarations.Add({ .Name = Declaration->Name, .NumArguments = Declaration->NumArguments, .ReturnType = Declaration->GetReturnTypeValue() });
		}
	}
	return Declarations;
}

MIR::EPrecisionFlags GetPrecisionFlags(EMaterialExpressionPrecision Precision)
{
	switch (Precision)
	{
		case EMaterialExpressionPrecision::Full: return MIR::EPrecisionFlags::FullRequested;
		case EMaterialExpressionPrecision::Half: return MIR::EPrecisionFlags::HalfRequested;
		default: return MIR::EPrecisionFlags::None;
	}
}

ERHIFeatureLevel::Type GetFeatureLevelToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel)
{
	// Preview platforms use their parent's material logic.
	if (FDataDrivenShaderPlatformInfo::GetIsPreviewPlatform(ShaderPlatform))
	{
		return FDataDrivenShaderPlatformInfo::GetMaxFeatureLevel(FDataDrivenShaderPlatformInfo::GetPreviewShaderPlatformParent(ShaderPlatform));
	}
	return FeatureLevel;
}

ERHIShadingPath::Type GetShadingPathToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel)
{
	// Ignore out of range overrides: the result indexes the Shading Path Switch inputs.
	if (const int32 Override = GetMaterialShadingPathNodeOverride(ShaderPlatform); Override >= 0 && Override < ERHIShadingPath::Num)
	{
		return ERHIShadingPath::Type(Override);
	}
	if (IsForwardShadingEnabled(ShaderPlatform))
	{
		return ERHIShadingPath::Forward;
	}
	return FeatureLevel < ERHIFeatureLevel::SM5 ? ERHIShadingPath::Mobile : ERHIShadingPath::Deferred;
}

bool IsLWCEnabled()
{
	return GLWCEnabled != 0;
}

EMaterialCommonBasis GetMaterialCommonBasis(EMaterialVectorCoordTransformSource X)
{
	static const EMaterialCommonBasis ConversionTable[] = {
		MCB_Tangent,					// TRANSFORMSOURCE_Tangent
		MCB_Local,						// TRANSFORMSOURCE_Local
		MCB_World,						// TRANSFORMSOURCE_World
		MCB_View,						// TRANSFORMSOURCE_View
		MCB_Camera,						// TRANSFORMSOURCE_Camera
		MCB_MeshParticle,				// TRANSFORMSOURCE_Particle
		MCB_Instance,					// TRANSFORMSOURCE_Instance
	};
	static_assert(
		EMaterialVectorCoordTransformSource::TRANSFORMSOURCE_MAX == UE_ARRAY_COUNT(ConversionTable),
		"Mapping of enum EMaterialVectorCoordTransformSource to EMaterialCommonBasis is out of sync; ConversionTable[] array needs to be updated!");
	return ConversionTable[X];
}

EMaterialCommonBasis GetMaterialCommonBasis(EMaterialVectorCoordTransform X)
{
	static const EMaterialCommonBasis ConversionTable[] = {
		MCB_Tangent,					// TRANSFORM_Tangent
		MCB_Local,						// TRANSFORM_Local
		MCB_World,						// TRANSFORM_World
		MCB_View,						// TRANSFORM_View
		MCB_Camera,						// TRANSFORM_Camera
		MCB_MeshParticle,				// TRANSFORM_Particle
		MCB_Instance,					// TRANSFORM_Instance
	};
	static_assert(
		EMaterialVectorCoordTransform::TRANSFORM_MAX == UE_ARRAY_COUNT(ConversionTable),
		"Mapping of enum EMaterialVectorCoordTransform to EMaterialCommonBasis is out of sync; ConversionTable[] array needs to be updated!");
	return ConversionTable[X];
}

EMaterialCommonBasis GetMaterialCommonBasis(EMaterialPositionTransformSource X)
{
	static const EMaterialCommonBasis ConversionTable[] = {
		MCB_Local,						// TRANSFORMPOSSOURCE_Local
		MCB_World,						// TRANSFORMPOSSOURCE_World
		MCB_PeriodicWorld,				// TRANSFORMPOSSOURCE_PeriodicWorld
		MCB_TranslatedWorld,			// TRANSFORMPOSSOURCE_TranslatedWorld
		MCB_FirstPerson,				// TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld
		MCB_View,						// TRANSFORMPOSSOURCE_View
		MCB_Camera,						// TRANSFORMPOSSOURCE_Camera
		MCB_MeshParticle,				// TRANSFORMPOSSOURCE_Particle
		MCB_Instance,					// TRANSFORMPOSSOURCE_Instance
	};
	static_assert(
		EMaterialPositionTransformSource::TRANSFORMPOSSOURCE_MAX == UE_ARRAY_COUNT(ConversionTable),
		"Mapping of enum EMaterialPositionTransformSource to EMaterialCommonBasis is out of sync; ConversionTable[] array needs to be updated!");
	return ConversionTable[X];
}

EWorldPositionIncludedOffsets GetWorldPositionTypeWithOrigin(EPositionOrigin PositionOrigin, bool IncludeOffsets)
{
	switch (PositionOrigin)
	{
		case EPositionOrigin::Absolute: return IncludeOffsets ? WPT_Default : WPT_ExcludeAllShaderOffsets;
		case EPositionOrigin::CameraRelative: return IncludeOffsets ? WPT_CameraRelative : WPT_CameraRelativeNoOffsets;
		default: checkNoEntry();
	}
	return WPT_Default;
}

FName GetWorldPositionInputName(EPositionOrigin PositionOrigin)
{
	switch (PositionOrigin)
	{
		case EPositionOrigin::CameraRelative: return TEXT("Translated World Position");
		case EPositionOrigin::Absolute: return TEXT("World Position");
		default: checkNoEntry();
	}
	return FName();
}

EMaterialValueType GetTexturePropertyValueType(EMaterialValueType TextureType)
{
	return (TextureType == MCT_VolumeTexture || TextureType == MCT_Texture2DArray || TextureType == MCT_SparseVolumeTexture) ? MCT_Float3 : MCT_Float2;
}

bool IsMaterialLayerActive(TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> InLayers, TConstArrayView<bool> InLayerStates, int32 InLayerIndex)
{
	return InLayers.IsValidIndex(InLayerIndex) && InLayers[InLayerIndex] && (!InLayerStates.IsValidIndex(InLayerIndex) || InLayerStates[InLayerIndex]);
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
