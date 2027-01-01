// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The SpeedTree, neural network and material cache field parameter expressions, which the cooker of a game without Engine loads.
// Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionSpeedTree.h"

#if WITH_EDITOR
#include "MaterialDomain.h"
#include "MaterialValueType.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRExtern.h"
#include "UObject/UnrealType.h"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMaterialCacheFieldParameter
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionMaterialCacheFieldParameter::UMaterialExpressionMaterialCacheFieldParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
	bShowOutputNameOnPin = false;
}

void UMaterialExpressionMaterialCacheFieldParameter::Build(FMaterialEmitter& Em)
{
	Em.Output(0, MaterialTranslation::BuildParameterValue(Em, this));
}

void UMaterialExpressionMaterialCacheFieldParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Material Cache Field Parameter"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionMaterialCacheFieldParameter::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(
		TEXT("Names a material cache volumetric field, for the MaterialCache node's Field input"),
		40, OutToolTip
	);
}

FString UMaterialExpressionMaterialCacheFieldParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionMaterialCacheFieldParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

void UMaterialExpressionMaterialCacheFieldParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	const bool bAllowDuplicateNameOverride = false;
	ValidateParameterNameInternal(this, Material, bAllowDuplicateNameOverride);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionNeuralNetworkInput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionNeuralNetworkInput::UMaterialExpressionNeuralNetworkInput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionNeuralNetworkInput::Build(FMaterialEmitter& Em)
{
	bool bUseTextureAsInput = NeuralIndexType == ENeuralIndexType::NIT_TextureIndex;

	FValueRef CoordinatesValue = Em.TryInput(&Coordinates);

	// Compatibility mode: like legacy, only a disconnected input uses the viewport UV.
	if (Em.IsCompatibilityMode() ? Em.IsInputConnected(&Coordinates) : (bool)CoordinatesValue)
	{
		if (bUseTextureAsInput)
		{
			CoordinatesValue = Em.Swizzle(CoordinatesValue, MIR::FSwizzleMask { MIR::EVectorComponent::Y, MIR::EVectorComponent::Z, MIR::EVectorComponent::W });
			CoordinatesValue = Em.Vector4(Em.ConstantFloat(-1.0f), CoordinatesValue);
		}
	}
	else
	{
		FValueRef ViewportUV = Em.Builtin(MaterialBuiltins::ViewportUV);
		float     BatchIndex = bUseTextureAsInput ? -1.0f : 0.0f;
		CoordinatesValue     = Em.Vector4(Em.ConstantFloat2({ BatchIndex, 0.0f }), ViewportUV);
	}

	FValueRef OutputValues[] =
	{
		CoordinatesValue,
		Em.CastToFloat(Em.InputDefaultFloat3(&Input0, { 0.5f, 0.5f, 0.5f }), 3),
		Em.CastToFloat(Em.InputDefaultFloat(&Mask, 1.0f), 1)
	};

	Em.SetCustomOutputs(TEXTVIEW("NeuralInput"), OutputValues, EMaterialOutputFrequency::PerPixel);
}

void UMaterialExpressionNeuralNetworkInput::GetCaption(TArray<FString>& OutCaptions) const
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		OutCaptions.Add(TEXT("Neural Input (Texture)"));
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		OutCaptions.Add(TEXT("Neural Input (Buffer)"));
	}
}

EMaterialValueType UMaterialExpressionNeuralNetworkInput::GetInputValueType(int32 InputIndex)
{

	switch (InputIndex)
	{
	case 0:return MCT_Float4;
	case 1:return MCT_Float3;
	case 2:return MCT_Float1;
	default: checkNoEntry(); break;
	}

	return MCT_Float1;
}

int32 UMaterialExpressionNeuralNetworkInput::GetNumOutputs() const
{
	return 3;
}

FString UMaterialExpressionNeuralNetworkInput::GetFunctionName() const
{
	return TEXT("GetNeuralInput");
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionNeuralNetworkOutput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionNeuralNetworkOutput::UMaterialExpressionNeuralNetworkOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
}

void UMaterialExpressionNeuralNetworkOutput::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, Em.CheckMaterialDomainIsAnyOf({ MD_PostProcess }));

	const bool bReadBuffer = NeuralIndexType == ENeuralIndexType::NIT_BufferIndex;

	FValueRef Index = Em.TryInput(&Coordinates);
	UE_MIR_CHECK(Em, Index);

	if (!Index)
	{
		Index = Em.Builtin(MaterialBuiltins::ViewportUV);
		if (bReadBuffer)
		{
			// Batch 0 and channel 0
			Index = Em.Vector(Em.ConstantFloat2({ 0.0f, 0.0f }), Index);
		}
	}

	// A texture is read at a UV, a buffer at a batch, a channel and a UV
	Index = Em.CastToFloat(Index, bReadBuffer ? 4 : 2);

	struct FNeuralNetworkOutputExtern
	{
		const TCHAR* Code;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name = TEXT("NeuralNetworkOutputExtern"),
				.Type = MIR::FType::MakeFloatVector(4),
				.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
				.EstimatedTextureSamples = 1,
			};
		}

		void Analyze(MIR::FExternAnalysisContext& Context)
		{
			FMaterialModuleData::Get(*Context.Module).CompilationOutput.bUsedWithNeuralNetworks = true;
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			Printer << Code;
		}
	};

	const TCHAR* Code = bReadBuffer ? TEXT("NeuralBufferOutput(Parameters, $0)") : TEXT("NeuralTextureOutput(Parameters, $0)");
	Em.Output(0, Em.Extern<FNeuralNetworkOutputExtern>({ Code }, Index));
}

void UMaterialExpressionNeuralNetworkOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		OutCaptions.Add(TEXT("Neural Output (Texture)"));
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		OutCaptions.Add(TEXT("Neural Output (Buffer)"));
	}
}

EMaterialValueType UMaterialExpressionNeuralNetworkOutput::GetInputValueType(int32 InputIndex)
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		return MCT_Float2;
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		return MCT_Float4;
	}

	checkNoEntry();
	return MCT_Float2;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSpeedTree
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionSpeedTree::Build(FMaterialEmitter& Em)
{
	FValueRef GeometryValue = Em.InputDefaultInt(&GeometryInput, GeometryType);
	FValueRef WindValue = Em.InputDefaultInt(&WindInput, WindType);
	FValueRef LODValue = Em.InputDefaultInt(&LODInput, LODType);
	FValueRef ExtraBendValue = Em.TryInput(&ExtraBendWS);

	// Compatibility mode: like legacy, connectivity enables the extra bend, and a connected input with no value bends by zero.
	const bool bUseExtraBend = Em.IsCompatibilityMode() ? Em.IsInputConnected(&ExtraBendWS) : (bool)ExtraBendValue;
	Em.Output(0, Em.SpeedTree(GeometryValue, WindValue, LODValue, BillboardThreshold, bUseExtraBend, ExtraBendValue, bAccurateWindVelocities));
}

void UMaterialExpressionSpeedTree::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SpeedTree"));
}

void UMaterialExpressionSpeedTree::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	// The material template includes this file for the code of the node, so the shader map key covers it already. Listing it here
	// changes the key of the materials with the node only, with any translator: their shaders from before the accurate wind
	// velocities setting was fixed are not reused, and no other material is compiled again.
	OutIncludeFilePaths.Add(TEXT("/Engine/Private/SpeedTreeCommon.ush"));
}

#if WITH_EDITORONLY_DATA
void UMaterialExpressionSpeedTree::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);

	// Change this when the translation of the node changes: it recooks the materials that have one. An incremental cook compares
	// with the include files recorded by the earlier cook, so a file that GetIncludeFilePaths adds later does not recook them.
	constexpr FGuid TranslationVersion(0x35BF6332, 0xC5F147CB, 0xBF67F467, 0x907CDF86);
	Context.Update(&TranslationVersion, sizeof(TranslationVersion));
}
#endif // WITH_EDITORONLY_DATA

void UMaterialExpressionSpeedTree::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);

	if (Record.GetUnderlyingArchive().UEVer() < VER_UE4_SPEEDTREE_WIND_V7)
	{
		// update wind presets for speedtree v7
		switch (WindType)
		{
		case STW_Fastest:
			WindType = STW_Better;
			break;
		case STW_Fast:
			WindType = STW_Palm;
			break;
		case STW_Better:
			WindType = STW_Best;
			break;
		default:
			break;
		}
	}
}

bool UMaterialExpressionSpeedTree::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);

	if (GeometryType == STG_Billboard)
	{
		if (InProperty->GetFName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, LODType))
		{
			bIsEditable = false;
		}
	}
	else
	{
		if (InProperty->GetFName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, BillboardThreshold))
		{
			bIsEditable = false;
		}
	}

	return bIsEditable;
}

#endif // WITH_EDITOR
