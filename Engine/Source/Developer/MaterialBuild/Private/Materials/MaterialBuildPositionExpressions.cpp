// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The position and camera expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionActorPositionWS.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionDeterminantSign.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionReflectionVectorWS.h"
#include "Materials/MaterialExpressionScreenPosition.h"
#include "Materials/MaterialExpressionTwoSidedSign.h"
#include "Materials/MaterialExpressionWorldPosition.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"
#include "RenderAssetsLogs.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

void UMaterialExpressionCameraPositionWS::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ViewProperty(MEVP_WorldSpaceCameraPosition));
}

void UMaterialExpressionCameraPositionWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Camera Position"));
}

void UMaterialExpressionReflectionVectorWS::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef NormalValue = Em.TryInput(&CustomWorldNormal);

	// Lightmass reflects about a fixed direction whatever the normal, see FMaterialEmitter::TryEmitBakeReplacement.
	const bool bLightmassExport = Em.IsLightmassExport();

	// Compatibility mode: a connected normal with no value gives no value, like legacy INDEX_NONE.
	if (!bLightmassExport && Em.IsValueMissing(&CustomWorldNormal, NormalValue))
	{
		return;
	}

	if (NormalValue && !bLightmassExport)
	{
		NormalValue = Em.Cast(NormalValue, MIR::FType::MakeFloatVector(3));

		// Ported from HLSL utility function ReflectionAboutCustomWorldNormal
		if (bNormalizeCustomWorldNormal)
		{
			NormalValue = Em.Multiply(NormalValue, Em.Rsqrt(Em.Dot(NormalValue, NormalValue)));
		}

		// Normal * dot(Normal, CameraVector) * 2.0 - CameraVector;
		MIR::FValueRef CameraVector = Em.Builtin(MaterialBuiltins::CameraVector);
		Em.Output(0, Em.Subtract(Em.Multiply(NormalValue, Em.Multiply(Em.Dot(NormalValue, CameraVector), Em.ConstantFloat(2.0f))), CameraVector));
	}
	else
	{
		static FName NAME_ReflectionVector("ReflectionVector");
		Em.Output(0, Em.Builtin(MaterialBuiltins::ReflectionVector));
	}
}

void UMaterialExpressionReflectionVectorWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Reflection Vector"));
}

UMaterialExpressionScreenPosition::UMaterialExpressionScreenPosition(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("ViewportUV")));
	Outputs.Add(FExpressionOutput(TEXT("PixelPosition")));
}

void UMaterialExpressionScreenPosition::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ScreenPosition"));
}

UMaterialExpressionPixelDepth::UMaterialExpressionPixelDepth(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
#endif
}

void UMaterialExpressionPixelDepth::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PixelDepth"));
}

UMaterialExpressionLocalPosition::UMaterialExpressionLocalPosition(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("XYZ"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("XY"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Z"), 1, 0, 0, 1, 0));

	bShowOutputNameOnPin = true;
}

void UMaterialExpressionLocalPosition::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef LocalPosition = Em.LocalPosition(LocalOrigin, IncludedOffsets);

	Em.Output(0, LocalPosition);
	Em.Output(1, Em.Swizzle(LocalPosition, MIR::FSwizzleMask::XY()));
	Em.Output(2, Em.Subscript(LocalPosition, 2));
}

void UMaterialExpressionLocalPosition::GetCaption(TArray<FString>& OutCaptions) const
{
	if (LocalOrigin == ELocalPositionOrigin::InstancePreSkinning)
	{
		OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "LocalPositionPreSkinnedText", "Pre-Skinned Local Position").ToString());
	}
	else if (IncludedOffsets == EPositionIncludedOffsets::IncludeOffsets && LocalOrigin == ELocalPositionOrigin::Instance)
	{
		OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "LocalPositionInstanceIncludingOffsetsText", "Local Position").ToString());
	}
	else if (IncludedOffsets == EPositionIncludedOffsets::ExcludeOffsets && LocalOrigin == ELocalPositionOrigin::Instance)
	{
		OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "LocalPositionInstanceExcludingOffsetsText", "Local Position (Excluding Material Offsets)").ToString());
	}
	else if (IncludedOffsets == EPositionIncludedOffsets::IncludeOffsets && LocalOrigin == ELocalPositionOrigin::Primitive)
	{
		OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "LocalPositionComponentIncludingOffsetsText", "Component Local Position").ToString());
	}
	else if (IncludedOffsets == EPositionIncludedOffsets::ExcludeOffsets && LocalOrigin == ELocalPositionOrigin::Primitive)
	{
		OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "LocalPositionComponentExcludingOffsetsText", "Component Local Position (Excluding Material Offsets)").ToString());
	}
	else
	{
		checkNoEntry();
	}
}

void UMaterialExpressionLocalPosition::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Gets the local position of the mesh, based on the selected Local Origin"), 40, OutToolTip);
}

UMaterialExpressionWorldPosition::UMaterialExpressionWorldPosition(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("XYZ"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("XY"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Z"), 1, 0, 0, 1, 0));

	bShowOutputNameOnPin = true;
}

void UMaterialExpressionWorldPosition::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef WorldPosition = Em.WorldPosition(WorldPositionShaderOffset);

	Em.Output(0, WorldPosition);
	Em.Output(1, Em.Swizzle(WorldPosition, MIR::FSwizzleMask::XY()));
	Em.Output(2, Em.Subscript(WorldPosition, 2));
}

void UMaterialExpressionWorldPosition::GetCaption(TArray<FString>& OutCaptions) const
{
	switch (WorldPositionShaderOffset)
	{
	case WPT_Default:
		{
			OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "WorldPositionText", "Absolute World Position").ToString());
			break;
		}

	case WPT_ExcludeAllShaderOffsets:
		{
			OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "WorldPositionExcludingOffsetsText", "Absolute World Position (Excluding Material Offsets)").ToString());
			break;
		}

	case WPT_CameraRelative:
		{
			OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "CamRelativeWorldPositionText", "Camera Relative World Position").ToString());
			break;
		}

	case WPT_CameraRelativeNoOffsets:
		{
			OutCaptions.Add(NSLOCTEXT("MaterialExpressions", "CamRelativeWorldPositionExcludingOffsetsText", "Camera Relative World Position (Excluding Material Offsets)").ToString());
			break;
		}

	default:
		{
			UE_LOGF(LogMaterial, Fatal, "Unknown world position shader offset type");
			break;
		}
	}
}

void UMaterialExpressionWorldPosition::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasWorldPosition = true;
}

void UMaterialExpressionObjectPositionWS::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ActorOrObjectPosition(FMaterialEmitter::EActorOrObjectPosition::Object, OriginType));
}

void UMaterialExpressionObjectPositionWS::GetCaption(TArray<FString>& OutCaptions) const
{
	FString ObjectType = Material && Material->MaterialDomain == MD_LightFunction ? "Light" : "Object";
	switch (OriginType)
	{
		case EPositionOrigin::Absolute:
		{
			OutCaptions.Add(FString::Printf(TEXT("%s Position  (Absolute)"), *ObjectType));
			break;
		}

		case EPositionOrigin::CameraRelative:
		{
			OutCaptions.Add(FString::Printf(TEXT("%s Position  (Camera Relative)"), *ObjectType));
			break;
		}

		default:
		{
			UE_LOGF(LogMaterial, Fatal, "Unknown position origin type");
			break;
		}
	}
}

void UMaterialExpressionObjectPositionWS::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	if (!Material)
	{
		return;
	}
	FString ToolTipText;
	switch (Material->MaterialDomain)
	{
		case MD_LightFunction:
		{
			ToolTipText += "Gets the local position of the light, based on the selected Local Origin.\n";
			ToolTipText += "Note: Light Atlas cannot resolve positional data, so will always return 0.0f";
			break;
		}
		case MD_PostProcess:
		{
			ToolTipText += "PostProcess materials cannot resolve positional data, so will always return 0.0f";
			break;
		}
		default:
		{
			ToolTipText += "Gets the local position of the mesh, based on the selected Local Origin.\n";
			ToolTipText += "Note: Returns 0 if primitive data is not available to the material.";
			break;
		}
	}
	ConvertToMultilineToolTip(*ToolTipText, 40, OutToolTip);
}

void UMaterialExpressionActorPositionWS::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ActorOrObjectPosition(FMaterialEmitter::EActorOrObjectPosition::Actor, OriginType));
}

void UMaterialExpressionActorPositionWS::GetCaption(TArray<FString>& OutCaptions) const
{
	switch (OriginType)
	{
		case EPositionOrigin::Absolute:
		{
			OutCaptions.Add(TEXT("Actor Position (Absolute)"));
			break;
		}

		case EPositionOrigin::CameraRelative:
		{
			OutCaptions.Add(TEXT("Actor Position (Camera Relative)"));
			break;
		}

		default:
		{
			UE_LOGF(LogMaterial, Fatal, "Unknown position origin type");
			break;
		}
	}
}

void UMaterialExpressionActorPositionWS::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasWorldPosition = true;
}

void UMaterialExpressionTwoSidedSign::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("TwoSidedSign"));
}

void UMaterialExpressionDeterminantSign::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DeterminantSign"));
}

void UMaterialExpressionDeterminantSign::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(GetCreationDescription().ToString(), 40, OutToolTip);
}

FText UMaterialExpressionDeterminantSign::GetCreationDescription() const
{
	return LOCTEXT("DeterminantSignCreationDesc", "Returns -1 if the primitive's transform is mirrored (negatively scaled on an odd number of axes), +1 otherwise.");
}

#undef LOCTEXT_NAMESPACE
#endif // WITH_EDITOR
