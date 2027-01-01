// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The custom output expression classes (and ShadingModel and Error) the cooker of a game without Engine loads. Their legacy
// translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionAbsorptionMediumMaterialOutput.h"
#include "Materials/MaterialExpressionBentNormalCustomOutput.h"
#include "Materials/MaterialExpressionClearCoatNormalCustomOutput.h"
#include "Materials/MaterialExpressionError.h"
#include "Materials/MaterialExpressionFirstPersonOutput.h"
#include "Materials/MaterialExpressionMaterialLayerOutput.h"
#include "Materials/MaterialExpressionMotionVectorWorldOffsetOutput.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureOutput.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionSubsurfaceMediumMaterialOutput.h"
#include "Materials/MaterialExpressionTangentOutput.h"
#include "Materials/MaterialExpressionTemporalResponsivenessOutput.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Materials/MaterialExpressionTranslucentShadowBlurRadius.h"
#include "Materials/MaterialExpressionVolumetricAdvancedMaterialOutput.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "MaterialValueType.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRValues.h"
#include "RenderUtils.h"
#include "RHIDefinitions.h"
#include "VT/RuntimeVirtualTextureEnum.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;

// Em is only needed to resolve MaterialAttributes, whose aggregate is declared in the module being built.
static MIR::FType GetMaterialExpressionErrorType(FMaterialEmitter* Em, EMaterialExpressionErrorType Type)
{
	switch (Type)
	{
		case EMaterialExpressionErrorType::Unknown: return MIR::FType::MakePoison();
		case EMaterialExpressionErrorType::Bool1: return MIR::FType::MakeBoolVector(1);
		case EMaterialExpressionErrorType::Bool2: return MIR::FType::MakeBoolVector(2);
		case EMaterialExpressionErrorType::Bool3: return MIR::FType::MakeBoolVector(3);
		case EMaterialExpressionErrorType::Bool4: return MIR::FType::MakeBoolVector(4);
		case EMaterialExpressionErrorType::Integer1: return MIR::FType::MakeIntVector(1);
		case EMaterialExpressionErrorType::Integer2: return MIR::FType::MakeIntVector(2);
		case EMaterialExpressionErrorType::Integer3: return MIR::FType::MakeIntVector(3);
		case EMaterialExpressionErrorType::Integer4: return MIR::FType::MakeIntVector(4);
		case EMaterialExpressionErrorType::Float1: return MIR::FType::MakeFloatVector(1);
		case EMaterialExpressionErrorType::Float2: return MIR::FType::MakeFloatVector(2);
		case EMaterialExpressionErrorType::Float3: return MIR::FType::MakeFloatVector(3);
		case EMaterialExpressionErrorType::Float4: return MIR::FType::MakeFloatVector(4);
		case EMaterialExpressionErrorType::LWC1: return MIR::FType::MakeDoubleVector(1);
		case EMaterialExpressionErrorType::LWC2: return MIR::FType::MakeDoubleVector(2);
		case EMaterialExpressionErrorType::LWC3: return MIR::FType::MakeDoubleVector(3);
		case EMaterialExpressionErrorType::LWC4: return MIR::FType::MakeDoubleVector(4);
		case EMaterialExpressionErrorType::MaterialAttributes:
			check(Em);
			return Em->GetMaterialAttributesType();
		default: return MIR::FType::MakePoison();
	}
}

void UMaterialExpressionError::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.AnalysisError(GetMaterialExpressionErrorType(&Em, Type), Message));
}

void UMaterialExpressionError::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Error"));
}

EMaterialValueType UMaterialExpressionError::GetOutputValueType(int32 OutputIndex)
{
	return Type == EMaterialExpressionErrorType::MaterialAttributes
		? MCT_MaterialAttributes
		: MaterialTranslation::MaterialValueTypeFromMIRType(GetMaterialExpressionErrorType(nullptr, Type));
}

bool UMaterialExpressionError::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return Type == EMaterialExpressionErrorType::MaterialAttributes;
}

//
// UMaterialExpressionShadingModel
//
UMaterialExpressionShadingModel::UMaterialExpressionShadingModel(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{

	MenuCategories.Add(LOCTEXT("Shading Model", "Shading Model"));

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionShadingModel::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ShadingModel(ShadingModel));
}

void UMaterialExpressionShadingModel::GetCaption(TArray<FString>& OutCaptions) const
{
	UEnum const* ShadingModelEnum = StaticEnum<EMaterialShadingModel>();
	check(ShadingModelEnum);

	const FString ShadingModelDisplayName = ShadingModelEnum->GetDisplayNameTextByValue(ShadingModel).ToString();

	// Add as a stack, last caption to be added will be the main (bold) caption
	OutCaptions.Add(ShadingModelDisplayName);
	OutCaptions.Add(TEXT("Shading Model"));
}

EMaterialValueType UMaterialExpressionShadingModel::GetOutputValueType(int32 OutputIndex)
{
	return MCT_ShadingModel;
}

//
// UMaterialExpressionMaterialLayerOutput
//
UMaterialExpressionMaterialLayerOutput::UMaterialExpressionMaterialLayerOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	OutputName = TEXT("Material Attributes");
}

//
// UMaterialExpressionRuntimeVirtualTextureOutput
//
UMaterialExpressionRuntimeVirtualTextureOutput::UMaterialExpressionRuntimeVirtualTextureOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionRuntimeVirtualTextureOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Runtime Virtual Texture Output"));
}

void UMaterialExpressionRuntimeVirtualTextureOutput::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasRuntimeVirtualTextureOutput = true;
}

int32 UMaterialExpressionRuntimeVirtualTextureOutput::GetNumOutputs() const
{
	return 9;
}

FString UMaterialExpressionRuntimeVirtualTextureOutput::GetFunctionName() const
{
	return TEXT("GetVirtualTextureOutput");
}

FString UMaterialExpressionRuntimeVirtualTextureOutput::GetDisplayName() const
{
	return TEXT("Runtime Virtual Texture");
}

void UMaterialExpressionRuntimeVirtualTextureOutput::Build(FMaterialEmitter& Em)
{
	// Prevent the virtual texture custom outputs from being generated if the platform has the feature disabled.
	if (!UseVirtualTexturing(Em.GetShaderPlatform()))
	{
		return;
	}

	// Get RVT Values
	FValueRef BaseColorValue	= Em.TryInput(&BaseColor);
	FValueRef SpecularValue		= Em.TryInput(&Specular);
	FValueRef RoughnessValue	= Em.TryInput(&Roughness);
	FValueRef NormalValue		= Em.TryInput(&Normal);
	FValueRef WorldHeightValue	= Em.TryInput(&WorldHeight);
	FValueRef OpacityValue		= Em.TryInput(&Opacity);
	FValueRef MaskValue			= Em.TryInput(&Mask);
	FValueRef DisplacementValue	= Em.TryInput(&Displacement);
	FValueRef Mask4Value		= Em.TryInput(&Mask4);

	// Compatibility mode: like legacy, a connected pin writes its attribute even with no value, which then leaves its
	// output slot unset (legacy INDEX_NONE) instead of taking the default.
	const bool bCompatibility = Em.IsCompatibilityMode();
	auto IsWritten = [bCompatibility](const FExpressionInput& Input, FValueRef Value)
	{
		return bCompatibility ? Input.IsConnected() : Value.Value != nullptr;
	};
	auto DefaultUnlessWritten = [&IsWritten](const FExpressionInput& Input, FValueRef Value, FValueRef Default)
	{
		return IsWritten(Input, Value) ? FValueRef{} : Default;
	};

	// Generate output mask (Note opacity does not have a type bit)
	uint8 AttributeMask = 0;
	if (IsWritten(BaseColor, BaseColorValue))       AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::BaseColor;
	if (IsWritten(Specular, SpecularValue))         AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Specular;
	if (IsWritten(Roughness, RoughnessValue))       AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Roughness;
	if (IsWritten(Normal, NormalValue))             AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Normal;
	if (IsWritten(WorldHeight, WorldHeightValue))   AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::WorldHeight;
	if (IsWritten(Mask, MaskValue))                 AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Mask;
	if (IsWritten(Displacement, DisplacementValue)) AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Displacement;
	if (IsWritten(Mask4, Mask4Value))               AttributeMask |= 1 << (uint8)ERuntimeVirtualTextureAttributeType::Mask4;

	// Generate output value array to match VirtualTextureMaterial.usf GetVirtualTextureOutputX order
	FValueRef OutputValues[] =
	{
		BaseColorValue		? Em.CastToFloat(BaseColorValue, 3)		: DefaultUnlessWritten(BaseColor, BaseColorValue, Em.ConstantFloat3({0.f, 0.f, 0.f})),		// 0: BaseColor
		SpecularValue		? Em.CastToFloat(SpecularValue, 1)		: DefaultUnlessWritten(Specular, SpecularValue, Em.ConstantFloat(0.5f)),					// 1: Specular
		RoughnessValue		? Em.CastToFloat(RoughnessValue, 1)		: DefaultUnlessWritten(Roughness, RoughnessValue, Em.ConstantFloat(0.5f)),					// 2: Roughness
		NormalValue			? Em.CastToFloat(NormalValue, 3)		: DefaultUnlessWritten(Normal, NormalValue, Em.ConstantFloat3({0.f, 0.f, 1.f})),			// 3: Normal
		WorldHeightValue	? Em.CastToFloat(WorldHeightValue, 1)	: DefaultUnlessWritten(WorldHeight, WorldHeightValue, Em.ConstantFloat(0.f)),				// 4: WorldHeight
		OpacityValue		? Em.CastToFloat(OpacityValue, 1)		: DefaultUnlessWritten(Opacity, OpacityValue, Em.ConstantFloat(1.f)),						// 5: Opacity
		MaskValue			? Em.CastToFloat(MaskValue, 1)			: DefaultUnlessWritten(Mask, MaskValue, Em.ConstantFloat(1.f)),							// 6: Mask
		DisplacementValue	? Em.CastToFloat(DisplacementValue, 1)	: DefaultUnlessWritten(Displacement, DisplacementValue, Em.ConstantFloat(0.f)),				// 7: Displacement
		Mask4Value			? Em.CastToFloat(Mask4Value, 4)			: DefaultUnlessWritten(Mask4, Mask4Value, Em.ConstantFloat4(FLinearColor(0.f, 0.f, 0.f, 0.f))),	// 8: Mask4
	};

	Em.SetCustomOutputs(TEXTVIEW("VirtualTextureOutput"), OutputValues, EMaterialOutputFrequency::PerPixel);

	FMaterialCompilationOutput& CompilationOutput = FMaterialModuleData::Get(Em.GetModule()).CompilationOutput;
	CompilationOutput.bHasRuntimeVirtualTextureOutputNode |= (AttributeMask != 0);
	CompilationOutput.RuntimeVirtualTextureOutputAttributeMask |= AttributeMask;
}

//
// UMaterialExpressionTangentOutput
//
UMaterialExpressionTangentOutput::UMaterialExpressionTangentOutput(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
	// No outputs
	Outputs.Reset();
}

void UMaterialExpressionTangentOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Tangent output"));
}

void UMaterialExpressionTangentOutput::Build(FMaterialEmitter& Em)
{
	FValueRef InputValue = Em.CastToFloat(Em.Input(&Input), 3);
	Em.SetCustomOutputs(TEXTVIEW("TangentOutput"), { &InputValue, 1 }, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// Clear Coat Custom Normal Input
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionClearCoatNormalCustomOutput::UMaterialExpressionClearCoatNormalCustomOutput(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
	bCollapsed = true;

	// No outputs
	Outputs.Reset();
}

void UMaterialExpressionClearCoatNormalCustomOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("ClearCoatBottomNormal"));
}

FExpressionInput* UMaterialExpressionClearCoatNormalCustomOutput::GetInput(int32 InputIndex)
{
	return InputIndex == 0 ? &Input : nullptr;
}

void UMaterialExpressionClearCoatNormalCustomOutput::Build(FMaterialEmitter& Em)
{
	FValueRef InputValue = Em.CastToFloat(Em.Input(&Input), 3);
	Em.SetCustomOutputs(TEXTVIEW("ClearCoatBottomNormal"), { &InputValue, 1 }, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// Bent Normal Output
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionBentNormalCustomOutput::UMaterialExpressionBentNormalCustomOutput(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
	bCollapsed = true;

	// No outputs
	Outputs.Reset();
}

void UMaterialExpressionBentNormalCustomOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("BentNormal"));
}

FExpressionInput* UMaterialExpressionBentNormalCustomOutput::GetInput(int32 InputIndex)
{
	return InputIndex == 0 ? &Input : nullptr;
}

void UMaterialExpressionBentNormalCustomOutput::Build(FMaterialEmitter& Em)
{
	FValueRef InputValue = Em.CastToFloat(Em.Input(&Input), 3);
	Em.SetCustomOutputs(TEXTVIEW("BentNormal"), { &InputValue, 1 }, EMaterialOutputFrequency::PerPixel);
}

//
// UMaterialExpressionSingleLayerWaterMaterialOutput
//
UMaterialExpressionSingleLayerWaterMaterialOutput::UMaterialExpressionSingleLayerWaterMaterialOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionSingleLayerWaterMaterialOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Single Layer Water Material"));
}

int32 UMaterialExpressionSingleLayerWaterMaterialOutput::GetNumOutputs() const
{
	return 4;
}

FString UMaterialExpressionSingleLayerWaterMaterialOutput::GetFunctionName() const
{
	return TEXT("GetSingleLayerWaterMaterialOutput");
}

FString UMaterialExpressionSingleLayerWaterMaterialOutput::GetDisplayName() const
{
	return TEXT("Single Layer Water Material");
}

void UMaterialExpressionSingleLayerWaterMaterialOutput::Build(FMaterialEmitter& Em)
{
	FValueRef ScatteringCoefficientsValue = Em.TryInput(&ScatteringCoefficients);
	FValueRef AbsorptionCoefficientsValue = Em.TryInput(&AbsorptionCoefficients);
	FValueRef PhaseGValue = Em.TryInput(&PhaseG);

	// Compatibility mode: like legacy, the defaults only replace disconnected inputs (a connected input with no value
	// gets no getter), and the error tests connectivity.
	const bool bCompatibility = Em.IsCompatibilityMode();
	bool bHasScatteringCoefficients = bCompatibility ? Em.IsInputConnected(&ScatteringCoefficients) : (bool)ScatteringCoefficientsValue;
	const bool bHasAbsorptionCoefficients = bCompatibility ? Em.IsInputConnected(&AbsorptionCoefficients) : (bool)AbsorptionCoefficientsValue;
	const bool bHasPhaseG = bCompatibility ? Em.IsInputConnected(&PhaseG) : (bool)PhaseGValue;

	if (!bHasScatteringCoefficients && !bHasAbsorptionCoefficients && !bHasPhaseG && !Substrate::IsSubstrateEnabled())
	{
		// This node has no output pins to forward the error through: flow it out of the first
		// custom output slot instead, so it reports when the custom output is analyzed.
		ScatteringCoefficientsValue = Em.Error(TEXTVIEW("No inputs to Single Layer Water Material."));
		bHasScatteringCoefficients = true;
	}

	// Generates function names GetSingleLayerWaterMaterialOutput{index} used in BasePixelShader.usf.
	FValueRef OutputValues[] =
	{
		bHasScatteringCoefficients ? Em.CastToFloat(ScatteringCoefficientsValue, 3) : Em.ConstantFloat3({ 0.f, 0.f, 0.f }),
		bHasAbsorptionCoefficients ? Em.CastToFloat(AbsorptionCoefficientsValue, 3) : Em.ConstantFloat3({ 0.f, 0.f, 0.f }),
		bHasPhaseG ? Em.CastToFloat(PhaseGValue, 1) : Em.ConstantFloat(0.f),
		Em.CastToFloat(Em.InputDefaultFloat(&ColorScaleBehindWater, 1.f), 1),
	};
	Em.SetCustomOutputs(TEXTVIEW("SingleLayerWaterMaterialOutput"), OutputValues, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVolumetricAdvancedMaterialOutput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionVolumetricAdvancedMaterialOutput::UMaterialExpressionVolumetricAdvancedMaterialOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionVolumetricAdvancedMaterialOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Volumetric Advanced Output"));
}

bool UMaterialExpressionVolumetricAdvancedMaterialOutput::GetEvaluatePhaseOncePerSample() const
{
	return PerSamplePhaseEvaluation && (PhaseG.IsConnected() || PhaseG2.IsConnected() || PhaseBlend.IsConnected());
}

uint32 UMaterialExpressionVolumetricAdvancedMaterialOutput::GetMultiScatteringApproximationOctaveCount() const
{
	return MultiScatteringApproximationOctaveCount;
}

int32 UMaterialExpressionVolumetricAdvancedMaterialOutput::GetNumOutputs() const
{
	return 7;
}

FString UMaterialExpressionVolumetricAdvancedMaterialOutput::GetFunctionName() const
{
	return TEXT("GetVolumetricAdvancedMaterialOutput");
}

FString UMaterialExpressionVolumetricAdvancedMaterialOutput::GetDisplayName() const
{
	return TEXT("Volumetric Advanced Ouput");
}

void UMaterialExpressionVolumetricAdvancedMaterialOutput::Build(FMaterialEmitter& Em)
{
	FValueRef OutputValues[] =
	{
		Em.CastToFloat(Em.InputDefaultFloat(&PhaseG, ConstPhaseG), 1),
		Em.CastToFloat(Em.InputDefaultFloat(&PhaseG2, ConstPhaseG2), 1),
		Em.CastToFloat(Em.InputDefaultFloat(&PhaseBlend, ConstPhaseBlend), 1),
		Em.CastToFloat(Em.InputDefaultFloat(&MultiScatteringContribution, ConstMultiScatteringContribution), 1),
		Em.CastToFloat(Em.InputDefaultFloat(&MultiScatteringOcclusion, ConstMultiScatteringOcclusion), 1),
		Em.CastToFloat(Em.InputDefaultFloat(&MultiScatteringEccentricity, ConstMultiScatteringEccentricity), 1),
		Em.CastToFloat(Em.InputDefaultFloat4(&ConservativeDensity, FVector4f{ 1.0f, 1.0f, 1.0f, 0.0f }), 4),
	};

	// ConservativeDensity (index 6) is read in the cloud ray march loop, so its getter must evaluate it in its own entry point rather than reading a cached field.
	const bool DedicatedEntryPointFlags[] = { false, false, false, false, false, false, true };
	Em.SetCustomOutputs(TEXTVIEW("VolumetricAdvancedMaterialOutput"), OutputValues, EMaterialOutputFrequency::PerPixel, DedicatedEntryPointFlags);

	FMaterialModuleData::FVolumetricAdvancedOutput& Settings = FMaterialModuleData::Get(Em.GetModule()).VolumetricAdvancedOutputs.FindOrAdd(this);
	Settings.bEvaluatePhaseOncePerSample = GetEvaluatePhaseOncePerSample();
	Settings.bGrayScaleMaterial = bGrayScaleMaterial;
	Settings.bRayMarchVolumeShadow = bRayMarchVolumeShadow;
	Settings.bClampMultiScatteringContribution = bClampMultiScatteringContribution;
	Settings.bConservativeDensity = ConservativeDensity.IsConnected();
	Settings.bGroundContribution = bGroundContribution;
	Settings.MultiScatteringApproximationOctaveCount = GetMultiScatteringApproximationOctaveCount();
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVolumetricCloudEmptySpaceSkippingOutput
///////////////////////////////////////////////////////////////////////////////

UDEPRECATED_MaterialExpressionVolumetricCloudEmptySpaceSkippingOutput::UDEPRECATED_MaterialExpressionVolumetricCloudEmptySpaceSkippingOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

FString UDEPRECATED_MaterialExpressionVolumetricCloudEmptySpaceSkippingOutput::GetFunctionName() const
{
	return TEXT("GetVolumetricCloudEmptySpaceSkippingOutput");
}

//
// UMaterialExpressionThinTranslucentMaterialOutput
//
UMaterialExpressionThinTranslucentMaterialOutput::UMaterialExpressionThinTranslucentMaterialOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionThinTranslucentMaterialOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Thin Translucent Material"));
}

EMaterialValueType UMaterialExpressionThinTranslucentMaterialOutput::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

int32 UMaterialExpressionThinTranslucentMaterialOutput::GetNumOutputs() const
{
	return 2;
}

FString UMaterialExpressionThinTranslucentMaterialOutput::GetFunctionName() const
{
	return TEXT("GetThinTranslucentMaterialOutput");
}

FString UMaterialExpressionThinTranslucentMaterialOutput::GetDisplayName() const
{
	return TEXT("Thin Translucent Material");
}

void UMaterialExpressionThinTranslucentMaterialOutput::Build(FMaterialEmitter& Em)
{
	FValueRef OutputValues[] =
	{
		Em.CastToFloat(Em.InputDefaultFloat3(&TransmittanceColor, {0.5f, 0.5f, 0.5f}), 3),
		Em.CastToFloat(Em.InputDefaultFloat(&SurfaceCoverage, 1.0f), 1),
	};
	Em.SetCustomOutputs(TEXTVIEW("ThinTranslucentMaterialOutput"), OutputValues, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionAbsorptionMediumMaterialOutput
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionAbsorptionMediumMaterialOutput::UMaterialExpressionAbsorptionMediumMaterialOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionAbsorptionMediumMaterialOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Absorption Medium (Path Tracer Only)"));
}

int32 UMaterialExpressionAbsorptionMediumMaterialOutput::GetNumOutputs() const
{
	return 1;
}

FString UMaterialExpressionAbsorptionMediumMaterialOutput::GetFunctionName() const
{
	return TEXT("GetAbsorptionMediumMaterialOutput");
}

FString UMaterialExpressionAbsorptionMediumMaterialOutput::GetDisplayName() const
{
	return TEXT("Absorption Medium");
}

void UMaterialExpressionAbsorptionMediumMaterialOutput::Build(FMaterialEmitter& Em)
{
	FValueRef OutputValues[] =
	{
		Em.CastToFloat(Em.InputDefaultFloat3(&TransmittanceColor, { 1.0f, 1.0f, 1.0f }), 3),
	};
	Em.SetCustomOutputs(TEXTVIEW("AbsorptionMediumMaterialOutput"), OutputValues, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSubsurfaceMediumMaterialOutput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionSubsurfaceMediumMaterialOutput::UMaterialExpressionSubsurfaceMediumMaterialOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionSubsurfaceMediumMaterialOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Subsurface Medium (Path Tracer Only)"));
}

EMaterialValueType UMaterialExpressionSubsurfaceMediumMaterialOutput::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float1;
	default:
		break;
	}

	check(false);
	return MCT_Float1;
}

int32 UMaterialExpressionSubsurfaceMediumMaterialOutput::GetNumOutputs() const
{
	return 2;
}

FString UMaterialExpressionSubsurfaceMediumMaterialOutput::GetFunctionName() const
{
	return TEXT("GetSubsurfaceMediumMaterialOutput");
}

FString UMaterialExpressionSubsurfaceMediumMaterialOutput::GetDisplayName() const
{
	return TEXT("Subsurface Medium");
}

void UMaterialExpressionSubsurfaceMediumMaterialOutput::Build(FMaterialEmitter& Em)
{
	FValueRef OutputValues[] =
	{
		Em.CastToFloat(Em.TryInput(&MeanFreePath), 3),
		Em.CastToFloat(Em.TryInput(&ScatteringDistribution), 1),
	};
	Em.SetCustomOutputs(TEXTVIEW("SubsurfaceMediumMaterialOutput"), OutputValues, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// First Person Output
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionFirstPersonOutput::UMaterialExpressionFirstPersonOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionFirstPersonOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("First Person Output"));
}

void UMaterialExpressionFirstPersonOutput::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasFirstPersonOutput = true;
}

int32 UMaterialExpressionFirstPersonOutput::GetNumOutputs() const
{
	return 1;
}

FString UMaterialExpressionFirstPersonOutput::GetFunctionName() const
{
	return TEXT("GetFirstPersonOutput");
}

FString UMaterialExpressionFirstPersonOutput::GetDisplayName() const
{
	return TEXT("First Person Output");
}

void UMaterialExpressionFirstPersonOutput::Build(FMaterialEmitter& Em)
{
	FValueRef InputValue = Em.CastToFloat(Em.InputDefaultFloat(&FirstPersonInterpolationAlpha, ConstFirstPersonInterpolationAlpha), 1);
	Em.SetCustomOutputs(TEXTVIEW("FirstPersonOutput"), { &InputValue, 1 }, EMaterialOutputFrequency::PerVertex);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTemporalResponsivenessOutput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionTemporalResponsivenessOutput::UMaterialExpressionTemporalResponsivenessOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionTemporalResponsivenessOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Temporal Responsiveness"));
}

void UMaterialExpressionTemporalResponsivenessOutput::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (Input.IsConnected())
	{
		Analysis.GetData().bUsesTemporalResponsiveness = true;
	}
}

EMaterialValueType UMaterialExpressionTemporalResponsivenessOutput::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

int32 UMaterialExpressionTemporalResponsivenessOutput::GetNumOutputs() const
{
	return 1;
}

FString UMaterialExpressionTemporalResponsivenessOutput::GetFunctionName() const
{
	return TEXT("GetTemporalResponsivenessOutput");
}

FString UMaterialExpressionTemporalResponsivenessOutput::GetDisplayName() const
{
	return TEXT("TemporalResponsiveness");
}

void UMaterialExpressionTemporalResponsivenessOutput::Build(FMaterialEmitter& Em)
{
	// Compatibility mode: legacy silently drops unconnected nodes instead of erroring.
	FValueRef SourceValue = Em.IsCompatibilityMode() ? Em.TryInput(&Input) : Em.Input(&Input);
	FValueRef InputValue = Em.CastToFloat(SourceValue, 1);
	Em.SetCustomOutputs(TEXTVIEW("TemporalResponsivenessOutput"), { &InputValue, 1 }, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMotionVectorWorldOffsetOutput
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionMotionVectorWorldOffsetOutput::UMaterialExpressionMotionVectorWorldOffsetOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

void UMaterialExpressionMotionVectorWorldOffsetOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Motion Vector World Offset (Per-Pixel)"));
}

void UMaterialExpressionMotionVectorWorldOffsetOutput::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (Input.IsConnected())
	{
		Analysis.GetData().bUsesMotionVectorWorldOffset = true;
	}
}

EMaterialValueType UMaterialExpressionMotionVectorWorldOffsetOutput::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Float3;
	}

	check(false);
	return MCT_Float1;
}

int32 UMaterialExpressionMotionVectorWorldOffsetOutput::GetNumOutputs() const
{
	return 1;
}

FString UMaterialExpressionMotionVectorWorldOffsetOutput::GetFunctionName() const
{
	return TEXT("GetMotionVectorWorldOffsetOutput");
}

FString UMaterialExpressionMotionVectorWorldOffsetOutput::GetDisplayName() const
{
	return TEXT("MotionVectorWorldOffset");
}

void UMaterialExpressionMotionVectorWorldOffsetOutput::Build(FMaterialEmitter& Em)
{
	// Compatibility mode: legacy silently drops unconnected nodes instead of erroring.
	FValueRef SourceValue = Em.IsCompatibilityMode() ? Em.TryInput(&Input) : Em.Input(&Input);
	FValueRef InputValue = Em.CastToFloat(SourceValue, 3);
	Em.SetCustomOutputs(TEXTVIEW("MotionVectorWorldOffsetOutput"), { &InputValue, 1 }, EMaterialOutputFrequency::PerPixel);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTranslucentShadowBlurRadius
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionTranslucentShadowBlurRadius::UMaterialExpressionTranslucentShadowBlurRadius(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bEnableForDirectionalLight(true)
	, bEnableForLocalLights(true)
{
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(LOCTEXT("Shading", "Shading"));
	Outputs.Reset();
#endif
}

void UMaterialExpressionTranslucentShadowBlurRadius::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Translucent Shadow Blur Radius"));
}

void UMaterialExpressionTranslucentShadowBlurRadius::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Blurs the dynamic shadows (shadow maps and virtual shadow maps) received by translucent materials, by sampling them at a blue noise rotated offset of Radius cm in the local tangent plane. 0 disables the blur. Desktop renderer only: not supported on mobile. Ignored on opaque and masked materials, and when r.Translucent.UsesShadowBlurRadius is 0."), 80, OutToolTip);
}

EMaterialValueType UMaterialExpressionTranslucentShadowBlurRadius::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

int32 UMaterialExpressionTranslucentShadowBlurRadius::GetNumOutputs() const
{
	return 1;
}

FString UMaterialExpressionTranslucentShadowBlurRadius::GetFunctionName() const
{
	return TEXT("GetTranslucentShadowBlurRadius");
}

FString UMaterialExpressionTranslucentShadowBlurRadius::GetDisplayName() const
{
	return TEXT("TranslucentShadowBlurRadius");
}

void UMaterialExpressionTranslucentShadowBlurRadius::Build(FMaterialEmitter& Em)
{
	TMap<FName, int32>& IntegerEnvironmentDefines = FMaterialModuleData::Get(Em.GetModule()).IntegerEnvironmentDefines;
	FValueRef RadiusValue = Em.ConstantFloat(0.0f);

	if (!IsMobilePlatform(Em.GetShaderPlatform()))
	{
		// Compatibility mode: legacy silently drops unconnected nodes instead of erroring.
		RadiusValue = Em.IsCompatibilityMode() ? Em.TryInput(&Radius) : Em.Input(&Radius);
		if (!RadiusValue)
		{
			// No custom output: the shadow blur code is not compiled in (MATERIAL_USES_TRANSLUCENT_SHADOW_BLUR is 0).
			return;
		}
		// Deferred while the input is pending: the defines below are only added by the build that completes, so a re-run build is not mistaken for a second node.
		UE_MIR_CHECK(Em, RadiusValue);

		// Only one node per material: the light type defines below are set once (SetCustomOutputs also rejects a second custom output of the same name).
		if (IntegerEnvironmentDefines.Contains(TEXT("MATERIAL_TRANSLUCENT_SHADOW_BLUR_DIRECTIONAL_LIGHT")))
		{
			Em.ReportImmediateError(TEXTVIEW("The material can contain only one Translucent Shadow Blur Radius node."));
			return;
		}

		RadiusValue = Em.CastToFloat(RadiusValue, 1);
	}

	Em.SetCustomOutputs(TEXTVIEW("TranslucentShadowBlurRadius"), { &RadiusValue, 1 }, EMaterialOutputFrequency::PerPixel);

	IntegerEnvironmentDefines.Add(TEXT("MATERIAL_TRANSLUCENT_SHADOW_BLUR_DIRECTIONAL_LIGHT"), bEnableForDirectionalLight ? 1 : 0);
	IntegerEnvironmentDefines.Add(TEXT("MATERIAL_TRANSLUCENT_SHADOW_BLUR_LOCAL_LIGHTS"), bEnableForLocalLights ? 1 : 0);
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
