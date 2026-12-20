// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "ColorManagement/ColorSpace.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/ToonProfile.h"
#include "Field/FieldSystemTypes.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/Translation/ConditionalReplace.h"
#include "Materials/Translation/DistanceFieldTranslation.h"
#include "Materials/Translation/MaterialAttributesTranslation.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/NoiseTranslation.h"
#include "Materials/Translation/PhysicsFieldTranslation.h"
#include "Materials/Translation/SceneTextureTranslation.h"
#include "Materials/Translation/SparseVolumeTextureTranslation.h"
#include "Materials/Translation/SubstrateTranslation.h"
#include "Materials/Translation/TransformTranslation.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialBuildUtils.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionActorPositionWS.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAntialiasedTextureMask.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionArccosine.h"
#include "Materials/MaterialExpressionArccosineFast.h"
#include "Materials/MaterialExpressionArcsine.h"
#include "Materials/MaterialExpressionArcsineFast.h"
#include "Materials/MaterialExpressionArctangent.h"
#include "Materials/MaterialExpressionArctangent2.h"
#include "Materials/MaterialExpressionArctangent2Fast.h"
#include "Materials/MaterialExpressionArctangentFast.h"
#include "Materials/MaterialExpressionBlackBody.h"
#include "Materials/MaterialExpressionBumpOffset.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionConstantBiasScale.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionCosine.h"
#include "Materials/MaterialExpressionCrossProduct.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDynamicLayers.h"
#include "Materials/MaterialExpressionDDX.h"
#include "Materials/MaterialExpressionDDY.h"
#include "Materials/MaterialExpressionDeltaTime.h"
#include "Materials/MaterialExpressionDepthOfFieldFunction.h"
#include "Materials/MaterialExpressionDeriveNormalZ.h"
#include "Materials/MaterialExpressionDesaturation.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceFieldsRenderingSwitch.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"
#include "Materials/MaterialExpressionDivide.h"
#include "Materials/MaterialExpressionDotProduct.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionFresnel.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGenericConstant.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionHsvToRgb.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionIfThenElse.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionInverseLinearInterpolate.h"
#include "Materials/MaterialExpressionIsOrthographic.h"
#include "Materials/MaterialExpressionLength.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionNormalize.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionPanner.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPower.h"
#include "Materials/MaterialExpressionSamplePhysicsField.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionReflectionVectorWS.h"
#include "Materials/MaterialExpressionRgbToHsv.h"
#include "Materials/MaterialExpressionRotateAboutAxis.h"
#include "Materials/MaterialExpressionRotator.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionScreenPosition.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionSine.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionSphereMask.h"
#include "Materials/MaterialExpressionSRGBColorToWorkingColorSpace.h"
#include "Materials/MaterialExpressionStep.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTangent.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionTwoSidedSign.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialExpressionFloatToUInt.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialLayerSignature.h"
#include "StaticParameterSet.h"
#include "UObject/StrongObjectPtr.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialExpressionOperator.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "Materials/MaterialSharedPrivate.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/Translation/VirtualTextureTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialLayerTranslation.h"
#include "MaterialShared.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRExtern.h"
#include "Materials/Translation/Utility.h"
#include "MaterialCacheDefinitions.h"
#include "Misc/MemStackUtility.h"
#include "RenderUtils.h"
#include "Shader/Preshader2.h"
#include "ShaderPlatformConfig.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Materials/SubstrateTranslatorCommon.h"
#include "TextureResource.h"
#include "VT/MeshPaintVirtualTexture.h"

#include "PostProcess/PostProcessMaterialInputs.h"

using FValueRef = MIR::FValueRef;
using MaterialTranslation::BuildParameterValue;
using MaterialTranslation::GetMaterialExpressionParameterMetadata;

/* Material builtin values emission */

/* Helper functions to emit inline HLSL instructions */

// Present in the build user data once the layers expression of the material has been built, as only one is allowed.
struct FMaterialLayersTranslationState
{
};

// The scope an active layer or blend of a layer stack builds in.
struct FMaterialLayerScope
{
	// The inputs and outputs of the layer or blend function, as a call of it would list them.
	TArray<FFunctionExpressionInput> FunctionInputs;
	TArray<FFunctionExpressionOutput> FunctionOutputs;

	// What Declaration views. Inputs is parallel to FunctionInputs.
	TArray<FMaterialSubgraphInput> Inputs;
	TArray<FMaterialSubgraphOutputMapping> Outputs;

	FMaterialSubgraphDeclaration Declaration;
};

// Fills the scope of a layer or blend function: one input per function input, read by its function input expression and
// fed by nothing yet, and one output per function output.
static void InitializeMaterialLayerScope(FMaterialLayerScope& OutScope, UMaterialFunctionInterface* InFunction, EMaterialParameterAssociation InAssociation, int32 InIndex)
{
	InFunction->GetInputsAndOutputs(OutScope.FunctionInputs, OutScope.FunctionOutputs);

	OutScope.Inputs.SetNum(OutScope.FunctionInputs.Num());
	for (int32 InputIndex = 0; InputIndex < OutScope.FunctionInputs.Num(); ++InputIndex)
	{
		OutScope.Inputs[InputIndex].Reader = OutScope.FunctionInputs[InputIndex].ExpressionInput.Get();
	}

	OutScope.Outputs.Reserve(OutScope.FunctionOutputs.Num());
	for (const FFunctionExpressionOutput& FunctionOutput : OutScope.FunctionOutputs)
	{
		// A function output expression has a single bypass output.
		OutScope.Outputs.Add({ FunctionOutput.ExpressionOutput.Get(), 0 });
	}

	// The parameter owner scopes the material parameters inside the function with {Name, LayerParameter/BlendParameter, Index}.
	OutScope.Declaration.Name = InFunction->GetFName();
	OutScope.Declaration.ParameterOwner.Association = InAssociation;
	OutScope.Declaration.ParameterOwner.Index = InIndex;
	OutScope.Declaration.Function = InFunction;
}

// Returns the input of InOutScope that feeds InFunctionInput, one of its function inputs.
static FMaterialSubgraphInput& GetMaterialLayerScopeInput(FMaterialLayerScope& InOutScope, const FFunctionExpressionInput* InFunctionInput)
{
	return InOutScope.Inputs[UE_PTRDIFF_TO_INT32(InFunctionInput - InOutScope.FunctionInputs.GetData())];
}

// Passes the ReadOnly pin to the read-only input of InOutScope, if it has one. Returns the error when it has one and the pin is not active, else null.
static MIR::FValueRef ConnectMaterialLayerReadOnlyInput(UMaterialExpressionMaterialAttributeLayers const& InSelf, FMaterialLayerScope& InOutScope, MIR::FEmitter& InOutEm)
{
	FFunctionExpressionInput* ReadOnlyInput = UE::MaterialLayers::FindReadOnlyInput(InOutScope.FunctionInputs);
	if (!ReadOnlyInput)
	{
		return {};
	}
	if (!InSelf.IsReadOnlyInputActive())
	{
		return InOutEm.Errorf(TEXT("MaterialAttributeLayers: %s declares a ReadOnly input, but the ReadOnly pin of the layers node is not connected."), *InOutScope.Declaration.Function->GetName());
	}
	GetMaterialLayerScopeInput(InOutScope, ReadOnlyInput).Connection = &InSelf.ReadOnly;
	return {};
}

// Feeds the Bottom and Top payload inputs of the blend scope InBlendScope from the first output of the scopes InBottomScope and InTopScope.
static void ConnectMaterialLayerBlendInputs(TArrayView<FMaterialLayerScope> InOutScopes, int32 InBlendScope, int32 InBottomScope, int32 InTopScope)
{
	FMaterialLayerScope& BlendScope = InOutScopes[InBlendScope];
	UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs Slots = UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(MakeArrayView(BlendScope.FunctionInputs));
	if (Slots.Bottom)
	{
		GetMaterialLayerScopeInput(BlendScope, Slots.Bottom).NestedScope = InBottomScope;
	}
	if (Slots.Top)
	{
		GetMaterialLayerScopeInput(BlendScope, Slots.Top).NestedScope = InTopScope;
	}
}

void UMaterialExpressionMaterialAttributeLayers::Build(FMaterialEmitter& Em)
{
	// The layer stack belongs to the material: inside a material function, the Input and ReadOnly pins would not read
	// what the function is called with.
	if (Em.GetSubgraphExpression() || Em.GetSubgraphFunction())
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: Layer expressions cannot be used within a material function."));
	}

	// Only one MaterialAttributeLayers expression is supported per material.
	if (Em.BuildUserData().Get<FMaterialLayersTranslationState>())
	{
		UE_MIR_ERROR(Em, TEXT("Material has more than one MaterialAttributeLayers expression. Only one is allowed."));
	}

	Em.BuildUserData().SetNew<FMaterialLayersTranslationState>();

	// Resolve effective layer stack: instance override from the static parameter set, else the expression's defaults.
	// When an override is present, also stash a copy keyed by FMaterialLayersFunctions for later feedback to FMaterialResource.
	const FStaticParameterSet* StaticParameters = Em.GetStaticParameterSet();
	const FMaterialLayersFunctions* EffectiveLayers = &DefaultLayers;
	{
		FMaterialLayersFunctions OverrideLayers;
		if (StaticParameters && StaticParameters->GetMaterialLayers(OverrideLayers))
		{
			EffectiveLayers = Em.BuildUserData().SetNew<FMaterialLayersFunctions>(MoveTemp(OverrideLayers));
		}
	}
	const TArray<bool>& LayerStates = EffectiveLayers->EditorOnly.LayerStates;

	TArray<FString> ValidationErrors;
	if (!ValidateLayerConfiguration(*EffectiveLayers, /*Compiler*/ nullptr, /*bReportErrors*/ true, &ValidationErrors))
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: %s"), ValidationErrors.IsEmpty() ? TEXT("invalid layer configuration.") : *ValidationErrors[0]);
	}

	// The scopes of the active layers and blends, nested in the scope of this expression.
	TArray<FMaterialLayerScope> Scopes;
	Scopes.Reserve(EffectiveLayers->Layers.Num() + EffectiveLayers->Blends.Num());

	// The scope of each active layer, as an index in Scopes.
	TArray<int32, TInlineAllocator<8>> LayerScopes;
	for (int32 LayerIndex = 0; LayerIndex < EffectiveLayers->Layers.Num(); ++LayerIndex)
	{
		if (!MaterialTranslation::IsMaterialLayerActive(EffectiveLayers->Layers, LayerStates, LayerIndex))
		{
			continue;
		}

		LayerScopes.Add(Scopes.Num());
		FMaterialLayerScope& Scope = Scopes.AddDefaulted_GetRef();
		InitializeMaterialLayerScope(Scope, EffectiveLayers->Layers[LayerIndex], EMaterialParameterAssociation::LayerParameter, LayerIndex);

		// Pass the layers expression Input pin to the layer's payload input (base material attributes).
		FFunctionExpressionInput* PayloadInput = UE::MaterialLayers::FindLayerPayloadInput(Scope.FunctionInputs);
		if (PayloadInput && Input.GetTracedInput().Expression)
		{
			GetMaterialLayerScopeInput(Scope, PayloadInput).Connection = &Input;
		}
		UE_MIR_CHECK(Em, ConnectMaterialLayerReadOnlyInput(*this, Scope, Em));
	}

	// The scope of the blend of each active layer above the first, INDEX_NONE for a null blend function (an opaque layer).
	TArray<int32, TInlineAllocator<8>> BlendScopes;
	for (int32 BlendIndex = 0; BlendIndex < EffectiveLayers->Blends.Num(); ++BlendIndex)
	{
		if (!MaterialTranslation::IsMaterialLayerActive(EffectiveLayers->Layers, LayerStates, BlendIndex + 1))
		{
			continue;
		}

		if (!EffectiveLayers->Blends[BlendIndex])
		{
			BlendScopes.Add(INDEX_NONE);
			continue;
		}

		BlendScopes.Add(Scopes.Num());
		FMaterialLayerScope& Scope = Scopes.AddDefaulted_GetRef();
		InitializeMaterialLayerScope(Scope, EffectiveLayers->Blends[BlendIndex], EMaterialParameterAssociation::BlendParameter, BlendIndex);
		UE_MIR_CHECK(Em, ConnectMaterialLayerReadOnlyInput(*this, Scope, Em));
	}

	// Connect blend inputs so each blend mixes (previous result, current layer).
	if (LayerScopes.Num() >= 2 && BlendScopes.Num() >= 1)
	{
		if (BlendScopes[0] != INDEX_NONE)
		{
			ConnectMaterialLayerBlendInputs(Scopes, BlendScopes[0], LayerScopes[0], LayerScopes[1]);
		}

		for (int32 LayerIndex = 2; LayerIndex < LayerScopes.Num(); ++LayerIndex)
		{
			const int32 CurrentBlend = BlendScopes[LayerIndex - 1];
			if (CurrentBlend == INDEX_NONE)
			{
				continue;
			}

			// Active blend input is previous blend, or the direct layer if previous was opaque.
			const int32 PrevBlend = BlendScopes[LayerIndex - 2];
			const int32 BlendInput = PrevBlend != INDEX_NONE ? PrevBlend : LayerScopes[LayerIndex - 1];
			ConnectMaterialLayerBlendInputs(Scopes, CurrentBlend, BlendInput, LayerScopes[LayerIndex]);
		}
	}

	// The top active layer decides the final material attributes: its blend when it has one,
	// else the layer itself, which is then opaque and hides every layer below it.
	int32 TerminalScope = INDEX_NONE;
	if (!BlendScopes.IsEmpty() && BlendScopes.Last() != INDEX_NONE)
	{
		TerminalScope = BlendScopes.Last();
	}
	else if (!LayerScopes.IsEmpty())
	{
		TerminalScope = LayerScopes.Last();
	}

	if (TerminalScope == INDEX_NONE)
	{
		// No active layers: pass through the Input pin.
		FValueRef InputValue = Em.TryInput(&Input);
		UE_MIR_CHECK(Em, InputValue);
		if (!PayloadAggregate)
		{
			Em.Output(0, InputValue ? InputValue : Em.DefaultMaterialAttributes());
			return;
		}

		FValueRef Error;
		MIR::FAggregate const* MIRPayloadAggregate = Em.DeclareMaterialAggregate(PayloadAggregate, Error);
		UE_MIR_CHECK(Em, Error);
		FValueRef OutputValue = InputValue ? Em.CheckIsAggregate(InputValue, MIRPayloadAggregate) : Em.Aggregate(MIRPayloadAggregate);
		UE_MIR_CHECK(Em, OutputValue);
		Em.Output(0, OutputValue);
		return;
	}

	if (Scopes[TerminalScope].Outputs.IsEmpty())
	{
		UE_MIR_ERROR(Em, TEXT("MaterialAttributeLayers: %s has no outputs."), *Scopes[TerminalScope].Declaration.Function->GetName());
	}

	TArray<FMaterialSubgraphDeclaration, TInlineAllocator<16>> NestedDeclarations;
	NestedDeclarations.Reserve(Scopes.Num());
	for (FMaterialLayerScope& Scope : Scopes)
	{
		Scope.Declaration.Inputs = Scope.Inputs;
		Scope.Declaration.Outputs = Scope.Outputs;
		NestedDeclarations.Add(Scope.Declaration);
	}

	// Declare this expression as a subgraph with the layer and blend scopes nested in it. It has no inputs, as the layer
	// scopes read the Input and ReadOnly pins themselves, and its single output is the first output of the terminal scope.
	FMaterialSubgraphDeclaration Declaration;
	Declaration.Outputs = MakeArrayView(&Scopes[TerminalScope].Outputs[0], 1);
	Declaration.OutputNestedScopes = MakeArrayView(&TerminalScope, 1);
	Declaration.NestedScopes = NestedDeclarations;
	Em.Subgraph(Declaration);
}

void UMaterialExpressionDynamicLayers::Build(FMaterialEmitter& Em)
{
	// The stack belongs to the material: inside a material function, the pins would not read what the function is
	// called with, and a layer cannot stack layers.
	if (Em.GetSubgraphExpression() || Em.GetSubgraphFunction())
	{
		UE_MIR_ERROR(Em, TEXT("Dynamic Layers: the expression cannot be used within a material function."));
	}

	// Record the expression before checking compatibility mode or reading inputs, so the post-build palette check knows
	// the material has a Dynamic Layers expression even if this build reports an error or defers.
	if (!MaterialTranslation::RegisterDynamicLayersExpression(Em, *this))
	{
		UE_MIR_ERROR(Em, TEXT("The material has more than one Dynamic Layers expression. Only one is allowed."));
	}

	// A layer is translated on its own with the Standard profile, and its body here must read its uniforms the same way.
	if (Em.IsCompatibilityMode())
	{
		UE_MIR_ERROR(Em, TEXT("Materials with a Dynamic Layers expression require the Standard translator profile."));
	}

	MIR::FAggregate const* MIRPayloadAggregate = Em.GetMaterialAttributesAggregate();
	const bool bIsMaterialAttributesPayload = !PayloadAggregate || PayloadAggregate == MaterialAttributesAggregate::Get();
	if (!bIsMaterialAttributesPayload)
	{
		MIR::FValueRef Error;
		MIRPayloadAggregate = Em.DeclareMaterialAggregate(PayloadAggregate, Error);
		UE_MIR_CHECK(Em, Error);
	}

	MIR::FValueRef InputValue = Em.TryInput(&Input);
	UE_MIR_CHECK(Em, InputValue);
	if (InputValue)
	{
		InputValue = Em.CheckIsAggregate(InputValue, MIRPayloadAggregate);
	}
	else
	{
		InputValue = bIsMaterialAttributesPayload ? Em.DefaultMaterialAttributes() : Em.Aggregate(MIRPayloadAggregate);
	}
	UE_MIR_CHECK(Em, InputValue);

	MIR::FAggregate const* MIRReadOnlyAggregate = nullptr;
	MIR::FValueRef ReadOnlyValue;
	if (ReadOnlyAggregate)
	{
		MIR::FValueRef Error;
		MIRReadOnlyAggregate = Em.DeclareMaterialAggregate(ReadOnlyAggregate, Error);
		UE_MIR_CHECK(Em, Error);

		ReadOnlyValue = Em.TryInput(&ReadOnly);
		UE_MIR_CHECK(Em, ReadOnlyValue);
		ReadOnlyValue = ReadOnlyValue ? Em.CheckIsAggregate(ReadOnlyValue, MIRReadOnlyAggregate) : Em.Aggregate(MIRReadOnlyAggregate);
		UE_MIR_CHECK(Em, ReadOnlyValue);
	}

	const MIR::FValueRef Stacked = MaterialTranslation::EmitMaterialLayerDispatch(Em, GetSignature(), MIRPayloadAggregate, InputValue, ReadOnlyValue, MIRReadOnlyAggregate);
	UE_MIR_CHECK(Em, Stacked);
	Em.Output(0, Stacked ? Stacked : InputValue);
}

void UMaterialExpressionLayerStack::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Error(RemovedError));
}

void UMaterialExpressionDoubleVectorParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Value = BuildParameterValue(Em, this);
	Em.Output(0, Em.Cast(Value, MIR::FType::MakeDoubleVector(3)));
	Em.Output(1, Em.Subscript(Value, 0));
	Em.Output(2, Em.Subscript(Value, 1));
	Em.Output(3, Em.Subscript(Value, 2));
	Em.Output(4, Em.Subscript(Value, 3));
}

void UMaterialExpressionChannelMaskParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Value = BuildParameterValue(Em, this);
	Em.Output(0, Em.Dot(Em.CastToFloat(Em.Input(&Input), 4), Value));
}

void UMaterialExpressionDistanceFieldsRenderingSwitch::Build(FMaterialEmitter& Em)
{
	const bool bDistanceFieldsEnabled = MaterialTranslation::IsDistanceFieldsEnabled(Em.GetShaderPlatform());

	// Make sure both input pins are always connected to some expression even if we don't build one.
	if (Em.IsCompatibilityMode())
	{
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Yes, TEXT("Yes")), Em.CheckInputIsConnected(No, TEXT("No")));
	}

	Em.Output(0, Em.Input(bDistanceFieldsEnabled ? &Yes : &No));
}

void UMaterialExpressionMeshPaintTextureReplace::Build(FMaterialEmitter& Em)
{
	if (MeshPaintVirtualTexture::IsSupported(Em.GetShaderPlatform()))
	{
		MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("MeshPaintTextureReplace"), Default, MeshPaintTexture);
	}
	else
	{
		MaterialTranslation::EmitFalseConditionalReplace(Em, Default, MeshPaintTexture);
	}
}

/* Unary Operators */

void UMaterialExpressionMeshPaintTextureObject::Build(FMaterialEmitter& Em)
{
	Em.Output(0, MaterialTranslation::EmitMeshPaintVirtualTexture(Em));
}

/* Binary Operators */


// Coordinates is an offset fraction (DefaultOffset if unset) when DefaultOffset is set, otherwise a viewport UV (the
// pixel's if unset).
static FValueRef SceneTextureExpressionTexCoords(FMaterialEmitter& Em, FValueRef SceneTextureInput, const FExpressionInput& Coordinates, const FVector2D* DefaultOffset = nullptr, bool bClamped = false)
{
	const FValueRef UV = DefaultOffset ? Em.InputDefaultFloat2(&Coordinates, { (float)DefaultOffset->X, (float)DefaultOffset->Y }) : Em.TryInput(&Coordinates);
	return MaterialTranslation::EmitSceneTextureUV(Em, SceneTextureInput, UV, DefaultOffset != nullptr, bClamped);
}

void UMaterialExpressionTextureProperty::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef TextureValue = Em.Input(&TextureObject);
	UE_MIR_CHECK(Em, TextureValue);
	if (!TextureValue)
	{
		return;
	}

	const MIR::FValueRef Value = Property == TMTM_ResidentTextureSize ? Em.TextureResidentSize(TextureValue)
		: Property == TMTM_TexelSize ? Em.TextureTexelSize(TextureValue)
		: Em.TextureSize(TextureValue);
	UE_MIR_CHECK(Em, Value);
	Em.Output(0, Value);
}

void UMaterialExpressionFontSample::Build(FMaterialEmitter& Em)
{
	// Nameless uniform so material instance overrides don't bind to it.
	const FValueRef Texture = Em.FontTextureUniform(NAME_None, Font, FontTexturePage);
	UE_MIR_CHECK(Em, Texture);

	Em.OutputsWithComponentMask(Em.TextureSample(Texture, Em.TexCoord(0), false, { MIR::EPrecisionFlags::None, SSM_FromTextureAsset }));
}

void UMaterialExpressionFontSampleParameter::Build(FMaterialEmitter& Em)
{
	// Without a name, font or page, fall back to Font Sample, which reports what's missing.
	if (!ParameterName.IsValid() || ParameterName.IsNone() || !Font || !Font->Textures.IsValidIndex(FontTexturePage))
	{
		UMaterialExpressionFontSample::Build(Em);
		return;
	}

	const FValueRef Texture = BuildParameterValue(Em, this);
	UE_MIR_CHECK(Em, Texture);
	if (!Texture->Type.IsTexture())
	{
		UE_MIR_ERROR(Em, TEXT("Parameter is not a texture"));
	}

	Em.OutputsWithComponentMask(Em.TextureSample(Texture, Em.TexCoord(0), false, { MIR::EPrecisionFlags::None, SSM_FromTextureAsset }));
}

void UMaterialExpressionCurveAtlasRowParameter::Build(FMaterialEmitter& Em)
{
	// Some error checking. Note that when bUseCustomPrimitiveData is true we don't rely on the Curve at all
	if (!Atlas && !Curve && !bUseCustomPrimitiveData)
	{
		UE_MIR_ERROR(Em, TEXT("The curve and atlas are not currently set."));
	}
	else if (!Atlas)
	{
		UE_MIR_ERROR(Em, TEXT("The atlas is not currently set."));
	}
	else if (!Curve && !bUseCustomPrimitiveData)
	{
		UE_MIR_ERROR(Em, TEXT("The curve is not currently set."));
	}

	FValueRef Slot;
	int32 CurveIndex = 0;

	// Support for using the Custom Primitive Data to fetch an atlas index if that is chosen
	if (bUseCustomPrimitiveData)
	{
		Slot = Em.CustomPrimitiveDataFloat1(PrimitiveDataIndex, this);
	}
	else if (Curve && Atlas->GetEditorCurveIndex(Curve, CurveIndex))
	{
		// Retrieve the curve index directly from the atlas rather than relying on the scalar parameter defaults
		Slot = Em.NamedPrimitiveUniform(ParameterName, Em.ConstantFloat((float)CurveIndex));
	}
	else if (Em.IsCompatibilityMode())
	{
		// Compatibility: fall back to the serialized scalar default so content with a curve not in the atlas keeps compiling, matching the legacy translator.
		Slot = Em.NamedPrimitiveUniform(ParameterName, Em.ConstantFloat(DefaultValue));
	}
	else
	{
		// The curve is set but isn't part of the atlas, so there is no valid row to sample.
		Slot = Em.Error(TEXT("The curve is not contained within the atlas."));
	}

	const FValueRef Sample = Em.SampleCurveAtlas(Atlas, Slot, Em.InputDefaultFloat(&InputTime, 0.0f), MaterialTranslation::GetPrecisionFlags(Precision));

	Em.Output(0, Em.Swizzle(Sample, MIR::FSwizzleMask::XYZ()));
	Em.Output(1, Em.Subscript(Sample, 0));
	Em.Output(2, Em.Subscript(Sample, 1));
	Em.Output(3, Em.Subscript(Sample, 2));
	Em.Output(4, Em.Subscript(Sample, 3));
	Em.Output(5, Sample);
}

void UMaterialExpressionRuntimeVirtualTextureSample::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::FRuntimeVirtualTextureSampleParams Params
	{
		.MaterialType = MaterialType,
		.bSinglePhysicalSpace = bSinglePhysicalSpace,
		.SamplerSourceMode = GetSamplerSourceMode(),
		.bEnableFeedback = bEnableFeedback,
	};

	auto OutputValues = [&Em, &Params]
	{
		const FValueRef Sample = MaterialTranslation::EmitRuntimeVirtualTextureSample(Em, Params);
		for (int32 OutputIndex = 0; OutputIndex < MaterialTranslation::NumRuntimeVirtualTextureSampleValues; ++OutputIndex)
		{
			Em.Output(OutputIndex, Em.Subscript(Sample, OutputIndex));
		}
	};

	// Without virtual texturing, every output is its default value, or the error of the strict mode.
	if (!UseVirtualTexturing(Em.GetShaderPlatform()))
	{
		OutputValues();
		return;
	}

	// Check validity of current texture
	FString TextureValidityError;
	bool bIsVirtualTextureValid = false;
	if (!ValidateVirtualTextureParameters(TextureValidityError, bIsVirtualTextureValid))
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *TextureValidityError);
	}
	else if (!TextureValidityError.IsEmpty())
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *TextureValidityError);
	}

	// A non-parameter node with no bound texture isn't an error for the legacy translator: it emits the
	// per-output default constants and skips the sample. Reproduce that in compatibility mode, error in strict.
	if (!IsParameter() && !VirtualTexture)
	{
		if (!Em.IsCompatibilityMode())
		{
			UE_MIR_ERROR(Em, TEXT("No virtual texture object specified."));
		}

		OutputValues();
		return;
	}

	if (IsParameter())
	{
		FMaterialParameterMetadata Metadata;
		UE_MIR_CHECK(Em, GetMaterialExpressionParameterMetadata(Em, this, Metadata));

		// Like the legacy translator: sample the resolved parameter value, falling back to the serialized VirtualTexture
		// default, which ValidateVirtualTextureParameters guarantees is non-null.
		Params.Name = GetParameterName();
		Params.Texture = Metadata.Value.RuntimeVirtualTexture ? Metadata.Value.RuntimeVirtualTexture : VirtualTexture.Get();
	}
	else
	{
		// Nameless uniform so material instance overrides don't bind to it.
		Params.Texture = VirtualTexture;
	}

	// We use the texture world space transform by default
	if (Coordinates.GetTracedInput().Expression != nullptr && WorldPosition.GetTracedInput().Expression != nullptr)
	{
		UE_MIR_ERROR(Em, TEXT("Only one of 'Coordinates' and 'WorldPosition' can be used"));
	}

	// Compatibility mode: missing coordinates or world position leave the samples without a value, like legacy INDEX_NONE.
	// The outputs the texture doesn't hold are still their constants.
	Params.Coordinates = Em.TryInput(&Coordinates);
	if (!Params.Coordinates && !Em.IsValueMissing(&Coordinates, Params.Coordinates))
	{
		Params.bWorldPosition = true;
		if (WorldPosition.GetTracedInput().Expression != nullptr)
		{
			Params.Coordinates = Em.Input(&WorldPosition);
			if (!Params.Coordinates.IsNullOrPoison() && WorldPositionOriginType == EPositionOrigin::CameraRelative)
			{
				// Promote camera relative world position to LWC for calculating texture coordinates.
				// This can all be done in single precision if we can guarantee that world is small enough. 
				// todo: Consider making that an option on the RVT sample material expression for "float precision only" or something.
				Params.Coordinates = MaterialTranslation::EmitTransformVector(Em, Params.Coordinates, MCB_TranslatedWorld, MCB_World, true, {}, {});
			}
		}
		else
		{
			Params.Coordinates = Em.WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(EPositionOrigin::Absolute));
		}
	}

	const bool bMipValueExpressionValid = MipValue.GetTracedInput().Expression != nullptr;
	switch (MipValueMode)
	{
		case RVTMVM_MipLevel:
		case RVTMVM_MipBias:
			Params.Mip.Mode = MipValueMode == RVTMVM_MipLevel ? TMVM_MipLevel : TMVM_MipBias;
			Params.Mip.Value = bMipValueExpressionValid ? Em.Input(&MipValue) : FValueRef{};

			// Compatibility mode: legacy samples with a zero mip value when a connected MipValue has no value.
			if (!Params.Mip.Value)
			{
				Params.Mip.Value = Em.ConstantFloat(0.0f);
			}
			break;

		case RVTMVM_DerivativeUV:
		case RVTMVM_DerivativeWorld:
			Params.Mip.Mode = TMVM_Derivative;
			Params.Mip.Ddx = Em.Input(&DDX);
			Params.Mip.Ddy = Em.Input(&DDY);
			Params.bWorldDerivatives = MipValueMode == RVTMVM_DerivativeWorld;
			break;

		default:
			break;
	}

	OutputValues();
}

void UMaterialExpressionSparseVolumeTextureObject::Build(FMaterialEmitter& Em)
{
	if (!SparseVolumeTexture)
	{
		UE_MIR_ERROR(Em, TEXT("No SparseVolumeTexture specified."));
	}
	// Non-parameter texture reference: emit a nameless uniform (NAME_None) so material instance overrides don't bind to it.
	Em.Output(0, Em.TextureUniform(NAME_None, SparseVolumeTexture.Get(), SAMPLERTYPE_LinearColor));
}

void UMaterialExpressionSparseVolumeTextureObjectParameter::Build(FMaterialEmitter& Em)
{
	FMaterialParameterMetadata Metadata;
	UE_MIR_CHECK(Em, GetMaterialExpressionParameterMetadata(Em, this, Metadata));

	if (!Metadata.Value.SparseVolumeTexture)
	{
		UE_MIR_ERROR(Em, TEXT("No SparseVolumeTexture specified."));
	}
	Em.Output(0, Em.Parameter(GetParameterName(), Metadata));
}

static void BuildSparseVolumeTextureSampleExpression(FMaterialEmitter& Em, UMaterialExpressionSparseVolumeTextureSample* Expr, FValueRef SVTValue)
{
	FValueRef UVW = Em.InputDefault(&Expr->Coordinates, [&Em] { return Em.ObjectLocalBoundsUVW(); });

	FValueRef MipValueRef;
	if (Expr->MipValueMode == TMVM_MipLevel || Expr->MipValueMode == TMVM_MipBias)
	{
		MipValueRef = Em.InputDefaultInt(&Expr->MipValue, Expr->ConstMipValue);
		// Legacy translator coerces the MipValue input to MCT_Float1 so do the same in compatibility mode.
		MipValueRef = Em.IsCompatibilityMode() ? Em.CastToScalar(MipValueRef) : Em.CheckIsScalar(MipValueRef);
	}

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!UVW || ((Expr->MipValueMode == TMVM_MipLevel || Expr->MipValueMode == TMVM_MipBias) && !MipValueRef))
	{
		return;
	}

	// For Derivative mode the explicit DDX/DDY inputs are evaluated once and shared across both attribute channels.
	FValueRef ExplicitDdx;
	FValueRef ExplicitDdy;
	if (Expr->MipValueMode == TMVM_Derivative)
	{
		// Match column count to UVW then demote any LWC to float.
		ExplicitDdx = Em.CastToFloatKind(Em.Cast(Em.Input(&Expr->CoordinatesDX), UVW->Type));
		ExplicitDdy = Em.CastToFloatKind(Em.Cast(Em.Input(&Expr->CoordinatesDY), UVW->Type));
		if (!ExplicitDdx || !ExplicitDdy)
		{
			return;
		}
	}

	const FMaterialEmitter::FTextureSampleMip Mip
	{
		.Mode = Expr->MipValueMode,
		.Value = MipValueRef,
		.Ddx = ExplicitDdx,
		.Ddy = ExplicitDdy,
	};

	static constexpr int32 NumSVTAttributeSets = 2;
	for (int32 Channel = 0; Channel < NumSVTAttributeSets; ++Channel)
	{
		Em.Output(Channel, MaterialTranslation::EmitSparseVolumeTextureSample(Em, SVTValue, UVW, Mip, Channel, Expr->SamplerSource));
	}
}

void UMaterialExpressionSparseVolumeTextureSample::Build(FMaterialEmitter& Em)
{
	FValueRef SVTValue = Em.TryInput(&TextureObject);
	if (!SVTValue)
	{
		// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
		if (Em.IsValueMissing(&TextureObject, SVTValue))
		{
			return;
		}

		if (!SparseVolumeTexture)
		{
			UE_MIR_ERROR(Em, TEXT("No SparseVolumeTexture specified."));
		}
		// Non-parameter texture reference: emit a nameless uniform (NAME_None) so material instance overrides don't bind to it.
		SVTValue = Em.TextureUniform(NAME_None, SparseVolumeTexture.Get(), SAMPLERTYPE_LinearColor);
	}

	UE_MIR_CHECK(Em, SVTValue);
	BuildSparseVolumeTextureSampleExpression(Em, this, SVTValue);
}

void UMaterialExpressionSparseVolumeTextureSampleParameter::Build(FMaterialEmitter& Em)
{
	FValueRef SVTValue = Em.TryInput(&TextureObject);
	if (!SVTValue)
	{
		// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
		if (Em.IsValueMissing(&TextureObject, SVTValue))
		{
			return;
		}

		if (!SparseVolumeTexture)
		{
			UE_MIR_ERROR(Em, TEXT("No SparseVolumeTexture specified."));
		}

		SVTValue = BuildParameterValue(Em, this);
	}

	UE_MIR_CHECK(Em, SVTValue);
	BuildSparseVolumeTextureSampleExpression(Em, this, SVTValue);
}

// Unpacks the runtime argument array into a compile-time Em.Extern call. Em.Extern bakes its argument count into the
// extern type (TConcreteExtern<Def, N>), but the material cache make helper takes a data-driven count.
template <typename TDefinition, uint32... Indices>
static FValueRef EmitMaterialCacheExternWithArgs(FMaterialEmitter& Em, TDefinition const& Definition, TConstArrayView<FValueRef> Args, TIntegerSequence<uint32, Indices...>)
{
	return Em.Extern<TDefinition>(Definition, Args[Indices]...);
}

// Dispatches on the runtime argument count, calling Em.Extern with that exact (compile-time) arity, up to MaxArgs.
// Returns an invalid ref when Args.Num() is 0 or exceeds MaxArgs so the caller can report a translation error.
template <typename TDefinition, uint32 MaxArgs>
static FValueRef EmitMaterialCacheCountedExtern(FMaterialEmitter& Em, TDefinition const& Definition, TConstArrayView<FValueRef> Args)
{
	if constexpr (MaxArgs == 0)
	{
		return FValueRef{};
	}
	else
	{
		if (Args.Num() == (int32)MaxArgs)
		{
			return EmitMaterialCacheExternWithArgs<TDefinition>(Em, Definition, Args, TMakeIntegerSequence<uint32, MaxArgs>{});
		}
		return EmitMaterialCacheCountedExtern<TDefinition, MaxArgs - 1>(Em, Definition, Args);
	}
}

// Upper bound on the number of flat-packed attributes in one tag.
static constexpr uint32 MaxMaterialCacheMakeArgs = 16;

void UMaterialExpressionMaterialCacheFieldParameter::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildParameterValue(Em, this));
}

void UMaterialExpressionMaterialCache::Build(FMaterialEmitter& Em)
{
	auto RetainWriteError = [this, &Em](FValueRef Value) -> FValueRef
	{
		return IsSample() ? Value : MaterialTranslation::RetainMaterialCacheError(Em, Value);
	};

	// Constructs the opaque per-tag ABuffer from all flat-packed attribute values, in declaration-flattened order.
	// Lowers to the per-tag helper MakeMaterialCacheABuffer_<N>() generated by the virtual texture module.
	struct FMakeABufferExtern
	{
		MIR::FType Type;
		int32 StackIndex;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("MaterialCacheMakeABuffer"),
				.Type  = Type,
				.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
				.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
			};
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			using namespace MIR::PrintTokens;
			Printer << TEXTVIEW("MakeMaterialCacheABuffer_") << StackIndex << BeginArgs;
			for (int32 i = 0; i < Printer.Arguments.Num(); ++i)
			{
				Printer << ListSeparator << Printer.Arg(i);
			}
			Printer << EndArgs;
		}

		void EmitDebugInfo(FString& Out) const
		{
			Out.Appendf(TEXT("StackIndex=%d"), StackIndex);
		}

		void CopyTo(FMakeABufferExtern& Other) const
		{
			Other.Type = Type;
			Other.StackIndex = StackIndex;
		}
	};

	// The write fails like the samples of the tag.
	if (const FString LayoutError = MaterialTranslation::GetMaterialCacheTagLayoutError(TagLayout); !LayoutError.IsEmpty())
	{
		UE_MIR_CHECK(Em, RetainWriteError(Em.Error(LayoutError)));
	}

	if (Attributes.Num() != TagAttributes.Num())
	{
		UE_MIR_CHECK(Em, RetainWriteError(Em.Error(TEXT("Material Cache node is out of date with its Tag asset. Reapply the Tag to rebuild its pins."))));
	}

	// Register the tag stack up front: both the ABuffer FType spelling (FMaterialCacheABuffer_<N>) and the make/unpack
	// externs need the stack index while emitting. Idempotent across a tag's write and per-layer sample uniforms.
	const int32 StackIndex = MaterialTranslation::RegisterMaterialCacheTagStack(Em, TagLayout);

	// The node's pins follow the tag's declaration order, while the generated ABuffer fields and the parameters of
	// MakeMaterialCacheABuffer_<N> run in packed layer-major order. Flatten the layout once so both paths can resolve a
	// pin to its packed slot by name, the attribute's identity within a tag: a tag may declare the same type more than
	// once, and matching on the type alone would point every such pin at the first slot.
	TArray<FMaterialCacheAttributeDecl, TInlineAllocator<MaxMaterialCacheMakeArgs>> PackedAttributes;
	for (FMaterialCacheLayer const& Layer : TagLayout.Layers)
	{
		PackedAttributes.Append(Layer.Attributes);
	}

	auto FindPackedIndex = [&PackedAttributes](FName Name)
	{
		return PackedAttributes.IndexOfByPredicate([Name](const FMaterialCacheAttributeDecl& Declaration)
		{
			return Declaration.Name == Name;
		});
	};

	// Read the sample-path inputs up front, before the write path records anything into the module sidecar. TryInput can
	// defer this Build() (leaving the emitter pending, which UE_MIR_CHECK returns on) so the expression is rebuilt once
	// the input resolves, which means every deferral point must precede the non-idempotent output record below --
	// otherwise the re-entry would see its own slot already filled and report a spurious duplicate-writer error.
	// Null means unconnected, which is the legitimate default-substitution case handled after each check. A write
	// node shows no source pin, so it always reads back its own primitive.
	const bool bPositionSample = IsSample() && SampleMode == EMaterialCacheSampleMode::Position;

	MaterialTranslation::FMaterialCacheSampleParams Params
	{
		.TagLayout = &TagLayout,
		.Attributes = TagAttributes,
		.bPosition = bPositionSample,
		.bAnalyticField = bAnalyticField,
		.SurfaceDistanceFallback = SurfaceDistanceFallback,
		.bGeometricNormal = HasGeometricNormalOutput(),
	};

	if (bPositionSample)
	{
		Params.Coordinates = Em.TryInput(&Position);
		UE_MIR_CHECK(Em, Params.Coordinates);
	}

	// Source of the sampled cache: a field header or tag offset, an explicit primitive, or the shaded primitive's own
	if (IsSample())
	{
		switch (SampleSource)
		{
			case EMaterialCacheSampleSource::Field:
			{
				switch (BindMode)
				{
					case EMaterialCacheFieldBindMode::Parameter:
					{
						Params.Source = Em.TryInput(&Field);
						UE_MIR_CHECK(Em, Params.Source);

						if (!Params.Source)
						{
							UE_MIR_ERROR(Em, TEXT("Sample source is Field, but no field is connected"));
						}

						if (!MaterialTranslation::IsMaterialCacheFieldType(Params.Source->Type) && !Params.Source->Type.IsScalar())
						{
							UE_MIR_ERROR(Em, TEXT("Field input must be a Material Cache Field or a tag offset"));
						}
						break;
					}
					case EMaterialCacheFieldBindMode::Global:
					{
						if (!bPositionSample)
						{
							UE_MIR_ERROR(Em, TEXT("Bind mode is Global, which resolves a field from a position, but the sample mode is not Position"));
						}

						Params.bGlobalField = true;
						break;
					}
					default:
					{
						break;
					}
				}
				break;
			}
			case EMaterialCacheSampleSource::Primitive:
			{
				Params.Primitive = Em.TryInput(&PrimitiveId);
				UE_MIR_CHECK(Em, Params.Primitive);

				if (Params.Primitive)
				{
					Params.Primitive = Em.CastToInt(Params.Primitive, 1);
				}
				break;
			}
			case EMaterialCacheSampleSource::TagOffset:
			{
				Params.Source = Em.TryInput(&TagOffset);
				UE_MIR_CHECK(Em, Params.Source);

				if (!Params.Source)
				{
					UE_MIR_ERROR(Em, TEXT("Sample source is Tag Offset, but no offset is connected"));
				}

				Params.Source = Em.CastToInt(Params.Source, 1);
				break;
			}
			default:
			{
				break;
			}
		}
	}

	if (!bPositionSample)
	{
		Params.Coordinates = Em.InputDefault(&UV, [&Em] { return Em.TexCoord(0); });
		UE_MIR_CHECK(Em, RetainWriteError(Params.Coordinates));
	}

	// The mip pins are subject to the same deferral constraint, so they are read here too. A write node has no mip
	// pins and reads back its own cache at the hardware computed level.
	Params.Mip.Mode = IsSample() ? MipValueMode.GetValue() : TMVM_None;
	switch (Params.Mip.Mode)
	{
		case TMVM_MipLevel:
		case TMVM_MipBias:
		{
			Params.Mip.Value = Em.InputDefaultInt(&MipValue, ConstMipValue);
			UE_MIR_CHECK(Em, Params.Mip.Value);

			// Legacy translator coerces the MipValue input to MCT_Float1 so do the same in compatibility mode.
			Params.Mip.Value = Em.IsCompatibilityMode() ? Em.CastToScalar(Params.Mip.Value) : Em.CheckIsScalar(Params.Mip.Value);
			UE_MIR_CHECK(Em, Params.Mip.Value);
			break;
		}
		case TMVM_Derivative:
		{
			// Compatibility mode: a connected UV with no value leaves the samples without a value, see below.
			if (!Params.Coordinates && !bPositionSample)
			{
				break;
			}

			Params.Mip.Ddx = Em.Input(&CoordinatesDX);
			Params.Mip.Ddy = Em.Input(&CoordinatesDY);
			UE_MIR_CHECK(Em, Params.Mip.Ddx, Params.Mip.Ddy);
			break;
		}
		default:
		{
			break;
		}
	}

	// Write path: non-sample nodes emit the packed ABuffer as a deferred custom output. Aggregation into the single
	// "MaterialCache" custom-output group happens during VT finalization so multiple tags share it.
	if (!IsSample())
	{
		const int32 FlatCount = PackedAttributes.Num();
		if (FlatCount == 0 || FlatCount > (int32)MaxMaterialCacheMakeArgs)
		{
			UE_MIR_CHECK(Em, RetainWriteError(Em.Errorf(TEXT("Material cache tag packs %d attributes, which is outside the supported range of 1 to %d."), FlatCount, (int32)MaxMaterialCacheMakeArgs)));
		}

		// One value per packed slot, claimed in pin order.
		TArray<FValueRef> Args;
		Args.SetNum(FlatCount);

		for (int32 i = 0; i < Attributes.Num(); ++i)
		{
			FMaterialExpressionMaterialCacheAttribute const& Attribute = Attributes[i];
			const FMaterialCacheAttributeDecl& Declaration = TagAttributes[i];
			const EMaterialCacheAttribute AttributeKind = Declaration.Attribute;

			// Names are unique within a tag, so each pin lands on a slot of its own and a tag that packs the same type
			// more than once cannot overwrite one slot and leave a hole. A hole would collapse the make-ABuffer extern
			// to an invalid value and drop the write silently.
			const int32 PackedIndex = FindPackedIndex(Declaration.Name);
			if (PackedIndex == INDEX_NONE)
			{
				UE_MIR_CHECK(Em, RetainWriteError(Em.Errorf(TEXT("Material cache attribute '%s' has no slot in the tag layout."), *GetMaterialCacheAttributeDisplayName(Declaration))));
			}

			const int32 NumComponents = GetMaterialCacheAttributeComponentCount(AttributeKind, /* bIsStore */ false);

			// The cache render derives it from the sample, see ResolveMaterialCacheDerivedAttributes. The pin is hidden, so
			// the slot is only filled to keep the make extern whole.
			if (IsMaterialCacheAttributeDerived(AttributeKind))
			{
				Args[PackedIndex] = Em.ConstantFloat(0.f);
				continue;
			}

			FValueRef Value = Em.TryInput(&Attribute.Input);
			UE_MIR_CHECK(Em, RetainWriteError(Value));

			if (Value)
			{
				// Match legacy ForceCast to the attribute's value type. All cache attributes are float scalars/vectors.
				Value = Em.CastToFloat(Value, NumComponents);
			}
			else if (Em.IsValueMissing(&Attribute.Input, Value))
			{
				// Like legacy, a connected attribute with no value fails the write rather than taking the default.
				UE_MIR_CHECK(Em, RetainWriteError(Em.Errorf(TEXT("Failed to compile attribute '%s'"), *Attribute.Decoration)));
			}
			else
			{
				// Unbound inputs are supported, albeit a waste. Defaults match DefaultMaterialCacheABuffer_<N> so the
				// written value equals legacy's DefaultMaterialCacheAttribute result.
				UE_LOGF(LogMaterial, Warning, "Material Cache expression with unbound inputs in '%ls', consider a minimal tag.", Material ? *Material->GetName() : TEXT("Unknown"));

				if (AttributeKind == EMaterialCacheAttribute::Normal)
				{
					Value = Em.ConstantFloat3({ 0.f, 0.f, 1.f });
				}
				else if (NumComponents == 3)
				{
					Value = Em.ConstantFloat3({ 0.f, 0.f, 0.f });
				}
				else
				{
					Value = Em.ConstantFloat(0.f);
				}
			}

			Args[PackedIndex] = Value;
		}

		// Every packed slot must be filled. A hole reaches the extern as a null argument, which it reports the same way
		// as a genuine emit failure, so diagnose it here where the offending slot is still known.
		for (int32 Slot = 0; Slot < FlatCount; ++Slot)
		{
			if (!Args[Slot])
			{
				UE_MIR_CHECK(Em, RetainWriteError(Em.Errorf(TEXT("Material cache tag layout slot %d ('%s') has no matching pin on this node."), Slot, *GetMaterialCacheAttributeDisplayName(PackedAttributes[Slot]))));
			}
		}

		const MIR::FType ABufferType = MaterialTranslation::GetMaterialCacheABufferType(Em, StackIndex);
		FValueRef ABuffer = EmitMaterialCacheCountedExtern<FMakeABufferExtern, MaxMaterialCacheMakeArgs>(Em, { ABufferType, StackIndex }, Args);
		UE_MIR_CHECK(Em, RetainWriteError(ABuffer));

		if (!ABuffer)
		{
			UE_MIR_CHECK(Em, RetainWriteError(Em.Error(TEXT("Failed to construct the material cache ABuffer for this tag."))));
		}

		UE_MIR_CHECK(Em, MaterialTranslation::RecordMaterialCacheOutput(Em, StackIndex, ABuffer, Tag ? *Tag->GetName() : TEXT("Unknown")));
	}

	// Compatibility mode: like legacy, a connected UV, mip or derivative input with no value gives the samples no value.
	const bool bUVMissing = !bPositionSample && !Params.Coordinates;
	const bool bMipValueMissing = (Params.Mip.Mode == TMVM_MipLevel || Params.Mip.Mode == TMVM_MipBias) && !Params.Mip.Value;
	const bool bDerivativeMissing = Params.Mip.Mode == TMVM_Derivative && (!Params.Mip.Ddx || !Params.Mip.Ddy);
	if (bUVMissing || bMipValueMissing || bDerivativeMissing)
	{
		return;
	}

	// Sample path, also for write nodes so their outputs can be read: an output per tag attribute, then the geometric
	// normal. MIR builds every custom output as a root, so an unconnected sample node registers one benign extra tag
	// stack, which legacy skips. Source, UV and mip were resolved above, before the write path's sidecar side effect.
	const FValueRef Sample = MaterialTranslation::EmitMaterialCacheSample(Em, Params);
	const int32 NumOutputs = Params.Attributes.Num() + (Params.bGeometricNormal ? 1 : 0);
	for (int32 OutputIndex = 0; OutputIndex < NumOutputs; ++OutputIndex)
	{
		Em.Output(OutputIndex, Em.Subscript(Sample, OutputIndex));
	}
}

void UMaterialExpressionRecordTextureStreamingInfo::Build(FMaterialEmitter& Em)
{
	FValueRef TextureValue = Em.Input(&TextureObject);

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!TextureValue)
	{
		return;
	}

	if (!MaterialTranslation::IsVirtualTextureType(TextureValue->Type))
	{
		TextureValue = Em.CheckIsTexture(TextureValue);
	}
	const FValueRef CoordinatesValue = Em.CastToFloat(Em.Input(&Coordinates), 2);

	// Compatibility mode: like legacy, connected coordinates with no value only skip the markup.
	if (!CoordinatesValue)
	{
		Em.Output(0, TextureValue);
		return;
	}

	const FValueRef StoreScaleValue = Em.TextureStreamingCoordinates(TextureValue, CoordinatesValue);

	// Emit a side-effect node to forward the texture object while keeping StoreScaleValue live.
	Em.Output(0, Em.SideEffect(TextureValue, StoreScaleValue));
}

void UMaterialExpressionColorRamp::Build(FMaterialEmitter& Em)
{	
	// Check that the ColorCurve is set
	if (!ColorCurve)
	{
		UE_MIR_ERROR(Em, TEXT("Missing ColorCurve"));
	}

	FValueRef InputValue = Em.CastToFloat(Em.InputDefaultFloat(&Input, ConstInput), 1);

	// If the input is constant, evaluate at compile time.
	if (const MIR::FConstant* Constant = MIR::As<MIR::FConstant>(InputValue))
	{
		FLinearColor ColorValue = ColorCurve->GetLinearColorValue(Constant->Float);
		Em.Output(0, Em.ConstantFloat4(ColorValue));
		return;
	}

	// Helper lambda to evaluate a curve
	auto EvaluateCurve = [&Em, InputValue](const FRichCurve& Curve) -> FValueRef
		{
			const int32 NumKeys = Curve.Keys.Num();

			switch (NumKeys)
			{
				case 0:
					return Em.ConstantFloat(0.0f);

				case 1:
					return Em.ConstantFloat(Curve.Keys[0].Value);

				case 2:
				{
					float StartTime = Curve.Keys[0].Time;
					float EndTime = Curve.Keys[1].Time;
					float StartValue = Curve.Keys[0].Value;
					float EndValue = Curve.Keys[1].Value;

					FValueRef TimeDelta = Em.ConstantFloat(EndTime - StartTime);
					FValueRef TimeDiff = Em.Subtract(InputValue, Em.ConstantFloat(StartTime));
					FValueRef Fraction = Em.Divide(TimeDiff, TimeDelta);

					return Em.Lerp(Em.ConstantFloat(StartValue), Em.ConstantFloat(EndValue), Fraction);
				}
			}

			FValueRef InValueVec = Em.Vector4(InputValue, InputValue, InputValue, InputValue);

			FValueRef Result = Em.ConstantFloat(Curve.Keys[0].Value);
			int32 i = 0;

			// Use vector operations for segments of 4
			for (; i < NumKeys - 4; i += 4)
			{
				FVector4f StartTimeVector(
					Curve.Keys[i].Time,
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time
				);
				FValueRef StartTimeVec = Em.ConstantFloat4(StartTimeVector);

				FVector4f EndTimeVector(
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time,
					Curve.Keys[i + 4].Time
				);
				FValueRef EndTimeVec = Em.ConstantFloat4(EndTimeVector);

				FVector4f StartValueVector(
					Curve.Keys[i].Value,
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value
				);
				FValueRef StartValueVec = Em.ConstantFloat4(StartValueVector);

				FVector4f EndValueVector(
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value,
					Curve.Keys[i + 4].Value
				);
				FValueRef EndValueVec = Em.ConstantFloat4(EndValueVector);

				FValueRef TimeDeltaVec = Em.Subtract(EndTimeVec, StartTimeVec);
				FValueRef ValueDeltaVec = Em.Subtract(EndValueVec, StartValueVec);

				FValueRef TimeDiffVec = Em.Subtract(InValueVec, StartTimeVec);
				FValueRef FractionVec = Em.Divide(TimeDiffVec, TimeDeltaVec);
				FValueRef SatFractionVec = Em.Saturate(FractionVec);
				FValueRef ContributionVec = Em.Multiply(ValueDeltaVec, SatFractionVec);

				FVector4f Ones(1.0f, 1.0f, 1.0f, 1.0f);
				FValueRef OnesVec = Em.ConstantFloat4(Ones);
				FValueRef ContributionSum = Em.Dot(ContributionVec, OnesVec);

				Result = Em.Add(Result, ContributionSum);
			}
			
			// Use scalar operations for the remaining keys
			for (; i < NumKeys - 1; i++)
			{
				float StartTime = Curve.Keys[i].Time;
				float EndTime = Curve.Keys[i + 1].Time;
				float StartValue = Curve.Keys[i].Value;
				float EndValue = Curve.Keys[i + 1].Value;

				FValueRef TimeDelta = Em.ConstantFloat(EndTime - StartTime);
				FValueRef ValueDelta = Em.ConstantFloat(EndValue - StartValue);
				FValueRef TimeDiff = Em.Subtract(InputValue, Em.ConstantFloat(StartTime));
				FValueRef Fraction = Em.Divide(TimeDiff, TimeDelta);
				FValueRef SatFraction = Em.Saturate(Fraction);
				FValueRef Contribution = Em.Multiply(ValueDelta, SatFraction);
				Result = Em.Add(Result, Contribution);
			}
			return Result;
		};

	FValueRef Red = EvaluateCurve(ColorCurve->FloatCurves[0]);
	FValueRef Green = EvaluateCurve(ColorCurve->FloatCurves[1]);
	FValueRef Blue = EvaluateCurve(ColorCurve->FloatCurves[2]);
	FValueRef Alpha = EvaluateCurve(ColorCurve->FloatCurves[3]);

	FValueRef FinalVector = Em.Vector4(Red, Green, Blue, Alpha);
	Em.Output(0, FinalVector);
}

void UMaterialExpressionConvert::Build(FMaterialEmitter& Em)
{
	TArray<FValueRef, TInlineAllocator<8>> InputValues;
	InputValues.Init(nullptr, ConvertInputs.Num());

	for (int32 OutputIndex = 0; OutputIndex < ConvertOutputs.Num(); ++OutputIndex)
	{
		const FMaterialExpressionConvertOutput& ConvertOutput = ConvertOutputs[OutputIndex];
		FValueRef OutComponents[4] = { nullptr, nullptr, nullptr, nullptr };

		for (const FMaterialExpressionConvertMapping& Mapping : ConvertMappings)
		{
			// We only care about mappings relevant to this output
			if (Mapping.OutputIndex != OutputIndex)
			{
				continue;
			}

			const int32 OutputComponentIndex = Mapping.OutputComponentIndex;
			if (!IsValidComponentIndex(OutputComponentIndex, ConvertOutput.Type))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's output component `%d` is invalid."), OutputComponentIndex);
			}

			const int32 InputIndex = Mapping.InputIndex;
			if (!ConvertInputs.IsValidIndex(InputIndex))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's input `%d` is invalid."), InputIndex);
			}

			FMaterialExpressionConvertInput& ConvertInput = ConvertInputs[InputIndex];
			const int32 InputComponentIndex = Mapping.InputComponentIndex;
			if (!IsValidComponentIndex(InputComponentIndex, ConvertInput.Type))
			{
				UE_MIR_ERROR(Em, TEXT("Convert mapping's input component `%d` is invalid."), InputComponentIndex);
			}

			// If not already emitted, read the input value, cast it to the specified input
			// type and cache it into an array, as each input could be used multiple times
			// by output values.
			if (!InputValues[InputIndex])
			{
				// Read the input's value (or read float zero if disconnected).
				InputValues[InputIndex] = Em.InputDefaultFloat4(&ConvertInput.ExpressionInput, ConvertInput.DefaultValue);

				// Compatibility mode: like legacy, a connected input with no value leaves the component at its output default.
				if (!InputValues[InputIndex])
				{
					continue;
				}

				// Forward upstream poison so its error is reported, instead of masking it below.
				UE_MIR_CHECK(Em, InputValues[InputIndex]);

				// Expect type to be primitive.
				TOptional<MIR::FPrimitive> InputPrimitiveType = InputValues[InputIndex]->Type.AsPrimitive();
				if (!InputPrimitiveType)
				{
					UE_MIR_ERROR(Em, TEXT("Input `%d` of type `%s` is not primitive."), InputComponentIndex, *InputValues[InputIndex]->Type.GetSpelling());
				}

				// Determine the target type.
				MIR::FType InputType = MIR::FType::MakeVector(InputPrimitiveType->ScalarKind, MaterialExpressionConvertType::GetComponentCount(ConvertInput.Type));

				// Cast the input value to the target type.
				InputValues[InputIndex] = Em.Cast(InputValues[InputIndex], InputType);
			}

			// Subscript the input value to the specified component index.
			OutComponents[OutputComponentIndex] = Em.Subscript(InputValues[InputIndex], InputComponentIndex);
		}

		const int32 OutputNumComponents = MaterialExpressionConvertType::GetComponentCount(ConvertOutput.Type);

		// For any component still unset, give assign it to the default value.
		for (int32 OutputComponentIndex = 0; OutputComponentIndex < OutputNumComponents; ++OutputComponentIndex)
		{
			// If we don't have a compile result here, default it to a that component's default value
			if (!OutComponents[OutputComponentIndex])
			{
				OutComponents[OutputComponentIndex] = Em.ConstantFloat(ConvertOutput.DefaultValue.Component(OutputComponentIndex));
			}
		}

		// Finally create the output dimensional value by combining the output components.
		FValueRef OutValue;
		switch (OutputNumComponents)
		{
			case 1: OutValue = OutComponents[0]; break;
			case 2: OutValue = Em.Vector2(OutComponents[0], OutComponents[1]); break;
			case 3: OutValue = Em.Vector3(OutComponents[0], OutComponents[1], OutComponents[2]); break;
			case 4: OutValue = Em.Vector4(OutComponents[0], OutComponents[1], OutComponents[2], OutComponents[3]); break;
			
			default:
				OutValue = Em.Errorf(TEXT("Convert node has an invalid component count of %d"), OutputNumComponents);
				break;
		}

		Em.Output(OutputIndex, OutValue);
	}
}

static constexpr MIR::EOperator MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind Operator)
{
	return static_cast<MIR::EOperator>(static_cast<uint32>(Operator) + 1);
}

// Checks to make sure the two enums are aligned.
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::BitwiseNot) == MIR::UO_BitwiseNot);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::Sign) == MIR::UO_Sign);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::BitwiseAnd) == MIR::BO_BitwiseAnd);
static_assert(MaterialExpressionOperatorToMIR(EMaterialExpressionOperatorKind::Smoothstep) == MIR::TO_Smoothstep);

uint32 GetMaterialExpressionOperatorArity(EMaterialExpressionOperatorKind Operator)
{
	return MIR::GetOperatorArity(MaterialExpressionOperatorToMIR(Operator));
}

void UMaterialExpressionOperator::Build(FMaterialEmitter& Em)
{
	FValueRef AValue = Em.CompileWithDefaultFloat(&DynamicInputs[0].ExpressionInput, DynamicInputs[0].ConstValue);
	if (bAllowAddPin)
	{
		MIR::EOperator OpMIR = MaterialExpressionOperatorToMIR(Operator);

		// Apply operation to iteratively to all input values
		FValueRef Value = AValue;
		for (int32 i = 1; i < DynamicInputs.Num(); i++)
		{
			FValueRef CurValue = Em.CompileWithDefaultFloat(&DynamicInputs[i].ExpressionInput, DynamicInputs[i].ConstValue);
			Value = Em.Operator(OpMIR, Value, CurValue);
		}

		Em.Output(0, Value);
	}
	else
	{
		MIR::EOperator OpMIR = MaterialExpressionOperatorToMIR(Operator);
		int32 OperatorArity = MIR::GetOperatorArity(OpMIR);

		FValueRef BValue = OperatorArity >= 2 ? Em.CompileWithDefaultFloat(&DynamicInputs[1].ExpressionInput, DynamicInputs[1].ConstValue) : FValueRef{};
		FValueRef CValue = OperatorArity >= 3 ? Em.CompileWithDefaultFloat(&DynamicInputs[2].ExpressionInput, DynamicInputs[2].ConstValue) : FValueRef{};

		Em.Output(0, Em.Operator(OpMIR, AValue, BValue, CValue));
	}
}

// Returns the MaterialAttributes aggregate attribute index of the given attribute, INDEX_NONE for attributes without one (deprecated).
static int32 GetMaterialAttributeIndex(const FGuid& AttributeID)
{
	return UE::MaterialAggregate::FindAttributeIndexByName(*MaterialAttributesAggregate::Get(), *FMaterialAttributeDefinitionMap::GetAttributeName(AttributeID));
}

// Verifies that the attribute ids in the MaterialAttributes expression are valid (e.g. no duplicates, proper mapping).
// Returns null on success, otherwise the error value for the caller to flow (see UE_MIR_CHECK).
static FValueRef CheckMaterialAttributesExpression(FMaterialEmitter& Em, TConstArrayView<FGuid> AttributeIds)
{
	const UMaterialAggregate* Aggregate = MaterialAttributesAggregate::Get();

	for (int32 i = 0; i < AttributeIds.Num(); ++i)
	{
		for (int j = i + 1; j < AttributeIds.Num(); ++j)
		{
			if (AttributeIds[i] == AttributeIds[j])
			{
				return Em.Error(TEXT("Duplicate attribute types."));
			}
		}

		const FString& AttributeName = FMaterialAttributeDefinitionMap::GetAttributeName(AttributeIds[i]);
		if (UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, *AttributeName) == INDEX_NONE)
		{
			// Deprecated attributes (e.g. WorldDisplacement, TessellationMultiplier) are still registered in FMaterialAttributeDefinitionMap but were dropped from MaterialAttributesAggregate.
			// The legacy translator silently no-ops them so mirror that in Compatibility mode. Strict mode still errors so authors fix stale slots.
			// MIREmitter::Aggregate drops unknown-name assignments at lowering, so a continue here is enough.
			if (Em.IsCompatibilityMode())
			{
				continue;
			}
			return Em.Errorf(TEXT("Unknown material attribute '%s' on Get/SetMaterialAttributes pin %d."), *AttributeName, i);
		}
	}
	return {};
}

// Emits the registered default value of an attribute that no longer has a slot in MaterialAttributesAggregate.
// Deprecated attributes still live in FMaterialAttributeDefinitionMap.
static FValueRef ConstantDeprecatedAttributeDefault(FMaterialEmitter& Em, FGuid const& AttributeID)
{
	const MIR::FType Type = Em.TypeFromMaterialValue(FMaterialAttributeDefinitionMap::GetValueType(AttributeID));
	TOptional<MIR::FPrimitive> const Primitive = Type.AsPrimitive();
	if (!Primitive || Primitive->IsMatrix())
	{
		return Em.Errorf(TEXT("Removed material attribute '%s' has type '%s'. Expected a scalar or vector."),
			*FMaterialAttributeDefinitionMap::GetAttributeName(AttributeID), *Type.GetSpelling());
	}

	return Em.ConstantPrimitive(Type, FMaterialAttributeDefinitionMap::GetDefaultValue(AttributeID));
}

void UMaterialExpressionGetMaterialAttributes::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, CheckMaterialAttributesExpression(Em, AttributeGetTypes));

	// Built for a single output, the pass-through output 0 reads the input in the requested variant and any other output
	// reads only its attribute.
	const int32 RequestedOutput = Em.GetRequestedOutput();
	FMaterialAttributesSlice InputSlice = RequestedOutput == 0 ? FMaterialAttributesSlice::FromVariant(Em.GetVariant()) : FMaterialAttributesSlice::Whole();
	if (RequestedOutput > 0 && AttributeGetTypes.IsValidIndex(RequestedOutput - 1))
	{
		const int32 AttributeIndex = GetMaterialAttributeIndex(AttributeGetTypes[RequestedOutput - 1]);
		if (AttributeIndex == INDEX_NONE)
		{
			// A deprecated attribute's default doesn't depend on the input, see below.
			Em.Output(RequestedOutput, ConstantDeprecatedAttributeDefault(Em, AttributeGetTypes[RequestedOutput - 1]));
			return;
		}
		InputSlice = FMaterialAttributesSlice::Single(AttributeIndex);
	}

	FValueRef Input = Em.TryInput(&MaterialAttributes, InputSlice.ToVariant());
	UE_MIR_CHECK(Em, Input);

	// Legacy translator can silently pass a non MaterialAttributes value through a FunctionInput and it broadcasts to all properties.
	// Allow on compatibility mode, though this is likely never an intentional setup. Error on strict mode.
	const MIR::FAggregate* MIRMaterialAttributes = Em.GetMaterialAttributesAggregate();

	MaterialTranslation::ApplyStaticSwitchPrimitive(Em, Input);

	const bool bBroadcastNonAggregate = Em.IsCompatibilityMode() && Input.IsValid() && !Em.IsMaterialAttributes(Input->Type);

	FValueRef Prototype;
	if (!bBroadcastNonAggregate)
	{
		Prototype = Em.CheckIsAggregate(Input, MIRMaterialAttributes);
		UE_MIR_CHECK(Em, Prototype);

		// When the MaterialAttributes input is disconnected, fall back to a default aggregate.
		if (!Prototype)
		{
			Prototype = Em.DefaultMaterialAttributes();
		}
	}

	if (RequestedOutput == INDEX_NONE || RequestedOutput == 0)
	{
		Em.Output(0, bBroadcastNonAggregate ? Input : Prototype);
	}

	// Lookup by AttributeID-derived name covers both standard and custom-output slots uniformly.
	for (int32 i = 0; i < AttributeGetTypes.Num(); ++i)
	{
		if (RequestedOutput != INDEX_NONE && i + 1 != RequestedOutput)
		{
			continue;
		}

		FString const& AttributeName = FMaterialAttributeDefinitionMap::GetAttributeName(AttributeGetTypes[i]);
		int32 const AttributeIndex = MIRMaterialAttributes->FindAttributeIndex(*AttributeName);
		if (AttributeIndex == INDEX_NONE)
		{
			// Deprecated attributes (e.g. WorldDisplacement, TessellationMultiplier) are still registered in FMaterialAttributeDefinitionMap.
			// CheckMaterialAttributesExpression lets them through on the Compatibility mode only and errors out on the strict mode before reaching here.
			Em.Output(i + 1, ConstantDeprecatedAttributeDefault(Em, AttributeGetTypes[i]));
			continue;
		}

		FValueRef SlotValue;
		if (bBroadcastNonAggregate)
		{
			SlotValue = Input;
		}
		else
		{
			SlotValue = MaterialTranslation::ReadMaterialAttributePin(Em, Prototype, AttributeIndex);

			// Custom output slots are Optional attributes, intentionally left null unless assigned so the builder
			// knows which slots were explicitly assigned. That null leaks through Subscript here as an invalid
			// FValueRef, which would cause Em.Output to skip binding, and any downstream reader to error.
			// Mirror the legacy behavior and fall back to the attribute default.
			if (!SlotValue.IsValid() && Prototype.IsValid())
			{
				SlotValue = MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, AttributeIndex);
			}
		}

		Em.Output(i + 1, SlotValue);
	}
}

// Compatibility mode: whether a SetMaterialAttributes attribute pin connected to an expression with no value gives the
// attribute default instead of the base's attribute, like legacy compiling the pin to INDEX_NONE for that attribute.
// Custom output attributes are left to the base, there is no default to assign them.
static bool IsConnectedPinWithoutValueDefaulted(FMaterialEmitter& Em, const FExpressionInput& Pin, const FGuid& AttributeID)
{
	return Em.IsCompatibilityMode()
		&& Em.IsInputConnected(&Pin)
		&& !FMaterialAttributeDefinitionMap::GetCustomAttribute(AttributeID)
		&& GetMaterialAttributeIndex(AttributeID) != INDEX_NONE;
}

void UMaterialExpressionSetMaterialAttributes::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, CheckMaterialAttributesExpression(Em, AttributeSetTypes));

	// Built for a single attribute, only the attribute's own pin is read, and the base only if that pin yields no value.
	const FMaterialAttributesSlice Slice = FMaterialAttributesSlice::FromVariant(Em.GetVariant());
	int32 SlicePinIndex = INDEX_NONE;
	bool bSlicePinHasValue = false;
	if (!Slice.IsWhole())
	{
		SlicePinIndex = AttributeSetTypes.IndexOfByPredicate([&Slice](const FGuid& AttributeID) { return GetMaterialAttributeIndex(AttributeID) == Slice.GetAttributeIndex(); });
		if (SlicePinIndex != INDEX_NONE)
		{
			// Read like in the pin loop below.
			FValueRef SlicePinValue = Em.TryAttributePinInput(&Inputs[SlicePinIndex + 1], GetMaterialAttributeIndex(AttributeSetTypes[SlicePinIndex]));
			UE_MIR_CHECK(Em);
			bSlicePinHasValue = static_cast<bool>(SlicePinValue) || IsConnectedPinWithoutValueDefaulted(Em, Inputs[SlicePinIndex + 1], AttributeSetTypes[SlicePinIndex]);
		}
	}

	FValueRef Prototype = bSlicePinHasValue ? FValueRef{} : Em.TryInput(&Inputs[0]);
	UE_MIR_CHECK(Em, Prototype);

	const MIR::FAggregate* MIRMaterialAttributes = Em.GetMaterialAttributesAggregate();

	// Compatibility mode: a non-MaterialAttributes value on the MA base pin is routed to BaseColor only (the rest default), matching legacy CompileStaticSwitchBranch. Strict mode errors via CheckIsAggregate.
	if (Em.IsCompatibilityMode())
	{
		if (Prototype.IsValid() && !Em.IsMaterialAttributes(Prototype->Type))
		{
			// Seed a prototype carrying only BaseColor; the attribute pins below layer over it, so an explicit BaseColor pin takes precedence.
			const MIR::FAttributeAssignment BaseColorAssignment = { *FMaterialAttributeDefinitionMap::GetAttributeName(MP_BaseColor), Prototype };
			Prototype = Em.Aggregate(MIRMaterialAttributes, {}, MakeArrayView(&BaseColorAssignment, 1));
		}
	}
	else
	{
		Prototype = Em.CheckIsAggregate(Prototype, MIRMaterialAttributes);
	}

	// Som custom output attributes are grouped as siblings under the same custom output expression class.
	// For example TransmittanceColor and ThinTranslucentSurfaceCoverage are both managed by UMaterialExpressionThinTranslucentMaterialOutput.
	// If we only partially set the group attributes, then we want to at default all the unset siblings here.
	TArray<FMaterialCustomOutputAttributeDefinition> AllCustomAttribs;
	FMaterialAttributeDefinitionMap::GetCustomAttributeList(AllCustomAttribs);

	MIR::TTemporaryArray<MIR::FAttributeAssignment> Assignments{ AttributeSetTypes.Num() + AllCustomAttribs.Num() };
	int32 NumAssignments = 0;

	TSet<UClass*> TouchedClasses;
	TSet<FGuid> UserSetGuids;

	for (int32 i = 0; i < AttributeSetTypes.Num(); ++i)
	{
		if (!Slice.IsWhole() && i != SlicePinIndex)
		{
			continue;
		}

		// Attribute pins hold whole values, whatever attribute this expression is built for.
		FValueRef Value = Em.TryAttributePinInput(&Inputs[i + 1], GetMaterialAttributeIndex(AttributeSetTypes[i]));
		if (!Value && IsConnectedPinWithoutValueDefaulted(Em, Inputs[i + 1], AttributeSetTypes[i]))
		{
			const int32 SlotIndex = GetMaterialAttributeIndex(AttributeSetTypes[i]);
			Assignments[NumAssignments++] = { *FMaterialAttributeDefinitionMap::GetAttributeName(AttributeSetTypes[i]), MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, SlotIndex) };
		}
		else if (Value)
		{
			FGuid const& AttributeID = AttributeSetTypes[i];
			FString const& AttributeName = FMaterialAttributeDefinitionMap::GetAttributeName(AttributeID);
			Assignments[NumAssignments++] = { *AttributeName, Value };
			UserSetGuids.Add(AttributeID);

			if (FMaterialCustomOutputAttributeDefinition const* Custom = FMaterialAttributeDefinitionMap::GetCustomAttribute(AttributeID))
			{
				if (Custom->CustomOutputExpressionStaticClass)
				{
					TouchedClasses.Add(Custom->CustomOutputExpressionStaticClass);
				}
			}
		}
	}
	UE_MIR_CHECK(Em);

	if (!TouchedClasses.IsEmpty())
	{
		const int32 FirstCustomSlot = MIRMaterialAttributes->Attributes.Num() - AllCustomAttribs.Num();

		for (int32 i = 0; i < AllCustomAttribs.Num(); ++i)
		{
			FMaterialCustomOutputAttributeDefinition const& Sibling = AllCustomAttribs[i];
			if (!TouchedClasses.Contains(Sibling.CustomOutputExpressionStaticClass))
			{
				continue;
			}
			if (UserSetGuids.Contains(Sibling.AttributeID))
			{
				continue;
			}
			// If the prototype already carries this sibling, let it pass through unchanged.
			const int32 SiblingSlotIndex = FirstCustomSlot + i;
			if (Prototype && Em.Subscript(Prototype, SiblingSlotIndex))
			{
				continue;
			}
			Assignments[NumAssignments++] = { *Sibling.AttributeName, MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, SiblingSlotIndex) };
		}
	}

	Prototype = Em.Aggregate(MIRMaterialAttributes, Prototype, Assignments.Left(NumAssignments));

	Em.Output(0, Prototype);
}

void UMaterialExpressionAggregate::Build(FMaterialEmitter& Em)
{
	// Get the material aggregate definition.
	const UMaterialAggregate* Aggregate = GetAggregate();
	if (!Aggregate)
	{
		UE_MIR_ERROR(Em, TEXT("Unspecified material aggregate."));
	}

	FValueRef Error;
	const MIR::FAggregate* MIRAggregate = Em.DeclareMaterialAggregate(Aggregate, Error);
	UE_MIR_CHECK(Em, Error);

	// Read the aggregate prototype value, if present, and make sure it is of the right type.
	FValueRef Prototype = Em.CheckIsAggregate(Em.TryInput(&PrototypeInput), MIRAggregate);
	UE_MIR_CHECK(Em, Prototype);

	// Collect the attribute assignments from the input pins.
	MIR::TTemporaryArray<MIR::FAttributeAssignment> Assignments{ Entries.Num() };
	int32 NumAssignments = 0;

	for (const FMaterialExpressionAggregateEntry& Entry : Entries)
	{
		// If value is present, push this attribute assignment.
		if (FValueRef AttributeValue = Em.TryInput(&Entry.Input))
		{
			Assignments[NumAssignments++] = { Aggregate->Attributes[Entry.AttributeIndex].Name, AttributeValue };
		}
	}
	
	// Make the aggregate value using the optional prototype and assignments.
	Prototype = Em.Aggregate(MIRAggregate, Prototype, Assignments.Left(NumAssignments));

	// Output the aggregate value
	Em.Output(0, Prototype);

	// And output each individual aggregate attribute through the invidual output pins
	for (int i = 0; i < Entries.Num(); ++i)
	{
		Em.Output(i + 1, Em.Subscript(Prototype, Entries[i].AttributeIndex));
	}
}

void UMaterialExpressionDistanceFieldApproxAO::Build(FMaterialEmitter& Em)
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}

	const FValueRef PositionValue = Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType);
	const FValueRef NormalValue = Em.TryInput(&Normal);
	if (Em.IsValueMissing(&Normal, NormalValue))
	{
		return;
	}
	const FValueRef BaseDistanceValue = Em.InputDefaultFloat(&BaseDistance, BaseDistanceDefault);
	// A single step doesn't reach the radius.
	const FValueRef RadiusValue = FMath::Clamp(NumSteps, 1u, 4u) > 1 ? Em.InputDefaultFloat(&Radius, RadiusDefault) : FValueRef{};
	Em.Output(0, MaterialTranslation::EmitDistanceFieldApproxAO(Em, PositionValue, NormalValue, BaseDistanceValue, RadiusValue, NumSteps, StepScaleDefault));
}

// Position defaults to the pixel's.
static void EmitDistanceFieldExpression(FMaterialEmitter& Em, FExpressionInput& Position, EPositionOrigin WorldPositionOriginType, FValueRef (*Function)(FMaterialEmitter&, FValueRef))
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}
	Em.Output(0, Function(Em, Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType)));
}

void UMaterialExpressionDistanceFieldGradient::Build(FMaterialEmitter& Em)
{
	EmitDistanceFieldExpression(Em, Position, WorldPositionOriginType, &MaterialTranslation::EmitDistanceFieldGradient);
}

void UMaterialExpressionDistanceToNearestSurface::Build(FMaterialEmitter& Em)
{
	EmitDistanceFieldExpression(Em, Position, WorldPositionOriginType, &MaterialTranslation::EmitDistanceToNearestSurface);
}

// Returns whether the character is an ASCII decimal digit.
// Deliberately not FChar::IsDigit, since shader pipeline works with ASCII only source.
static bool IsAsciiDigit(TCHAR Ch)
{
	return Ch >= TEXT('0') && Ch <= TEXT('9');
}

// Returns whether the character is an ASCII letter or digit. 
static bool IsAsciiAlnum(TCHAR Ch)
{
	return IsAsciiDigit(Ch)
		|| (Ch >= TEXT('a') && Ch <= TEXT('z'))
		|| (Ch >= TEXT('A') && Ch <= TEXT('Z'));
}

// Takes a description user string and turns it into a valid C/HLSL identifier.
static FString DescriptionToIdentifier(FStringView Source)
{
	FString Out;
	Out.Reserve(Source.Len());
	// Append an underscore if the source starts by a digit
	if (!Source.IsEmpty() && IsAsciiDigit(Source[0]))
	{
		Out.AppendChar('_');
	}
	for (TCHAR Ch : Source)
	{
		Out.AppendChar(IsAsciiAlnum(Ch) ? Ch : '_');
	}
	return Out;
}

// Custom material output to MIR type conversion.
static MIR::FType CustomMaterialOutputTypeToMIR(FMaterialEmitter& Em, ECustomMaterialOutputType Type)
{
	switch (Type) 
	{
		case CMOT_Float1: return MIR::FType::MakeFloatScalar();
		case CMOT_Float2: return MIR::FType::MakeFloatVector(2);
		case CMOT_Float3: return MIR::FType::MakeFloatVector(3);
		case CMOT_Float4: return MIR::FType::MakeFloatVector(4);
		case CMOT_MaterialAttributes: return Em.GetMaterialAttributesType();
		default: UE_MIR_UNREACHABLE();
	}
}

void UMaterialExpressionCustom::Build(FMaterialEmitter& Em)
{
	using UE::MaterialTranslatorUtils::FCustomHLSLSceneTextureRef;

	// Convert the description to a valid HLSL identifier
	FString Name = DescriptionToIdentifier(Description);

	// Fixup scene texture identifiers, and scan for inline scene-texture helper calls. Each scanned ref becomes a
	// synthetic input-only param below so analyze sets NEEDS_SCENE_TEXTURES + UsedSceneTextures for it.
	TArray<int8> SceneTextureInfo;
	TArray<FCustomHLSLSceneTextureRef> ScannedSceneTextureRefs;
	FString FixedCode = UE::MaterialTranslatorUtils::CustomExpressionSceneTextureInputFixup(this, *Code, SceneTextureInfo, ScannedSceneTextureRefs);

	// Sized to hold an argument for every input-only parameter (expression inputs + synthetic scene-texture refs)
	// plus every input-output parameter (additional outputs, declared "inout" and passed a zero argument below).
	MIR::TTemporaryArray<MIR::FValueRef> InputArgs { Inputs.Num() + ScannedSceneTextureRefs.Num() + AdditionalOutputs.Num() };

	// Prepare a description of the user-defined HLSL function for the emitter.
	MIR::FFunctionHLSLDesc FuncDesc;
	FuncDesc.Name = Name;
	FuncDesc.ReturnType = CustomMaterialOutputTypeToMIR(Em, OutputType);
	FuncDesc.bPure = bPure;
	FuncDesc.Code = FixedCode;
	if (FuncDesc.Code.IsEmpty())
	{
		FuncDesc.Code = Code;
	}
	FuncDesc.Preamble = Preamble;

	// Turn each expression input into an input-only parameter.
	for (int32 i = 0; i < Inputs.Num(); ++i)
	{
		FCustomInput const& Input = Inputs[i];

		if (Input.InputName.IsNone())
		{
			// Ignore this input parameters with "None" name.
			continue;
		}
		
		// Read the input argument
		InputArgs[FuncDesc.NumInputOnlyParams] = Em.CustomHLSLTextureInput(Em.Input(&Input.Input));
		UE_MIR_CHECK(Em, InputArgs[FuncDesc.NumInputOnlyParams]);

		// Compatibility mode: like legacy, a connected input with no value gives the node no value.
		if (!InputArgs[FuncDesc.NumInputOnlyParams])
		{
			return;
		}

		// Is this argument an unused scene texture sample?
		if (SceneTextureInfo.IsValidIndex(i) && SceneTextureInfo[i] == -1)
		{
			// If this parameter samples an unused scene texture, skip the parameter, but still
			// make sure the scene-texture sample is analyzed.
			InputArgs[FuncDesc.NumInputOnlyParams] = Em.Nop(InputArgs[FuncDesc.NumInputOnlyParams]);
		}
		
		// Declare an input-only parameter
		if (!FuncDesc.PushInputOnlyParameter(Input.InputName, InputArgs[FuncDesc.NumInputOnlyParams]->Type))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}
	}

	// Append an unused int param per scene texture the code reads, so the analysis marks it used.
	for (int32 i = 0; i < ScannedSceneTextureRefs.Num(); ++i)
	{
		InputArgs[FuncDesc.NumInputOnlyParams] = MaterialTranslation::EmitCustomHLSLSceneTextureUse(Em, ScannedSceneTextureRefs[i]);

		FName SyntheticName(*FString::Printf(TEXT("__MIR_SceneTextureRef_%d"), i));
		if (!FuncDesc.PushInputOnlyParameter(SyntheticName, InputArgs[FuncDesc.NumInputOnlyParams]->Type))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}
	}

	// Turn each expression additional output into an input-output parameter.  Declaring output parameters "inout"
	// and zero initializing their value lets custom HLSL code optionally leave some outputs unset without producing
	// uninitialized values, which will fail DXC validation.
	for (FCustomOutput const& AdditionalOutput : AdditionalOutputs)
	{
		// Ignore output parameters with "None" name.
		if (AdditionalOutput.OutputName.IsNone())
		{
			continue;
		}

		const MIR::FType OutputParamType = CustomMaterialOutputTypeToMIR(Em, AdditionalOutput.OutputType);

		// The argument slot for this input-output parameter (the input-only parameters precede it).
		const uint32 ArgIndex = FuncDesc.NumInputOnlyParams + FuncDesc.NumInputOutputParams;

		if (!FuncDesc.PushInputOutputParameter(AdditionalOutput.OutputName, OutputParamType))
		{
			UE_MIR_ERROR(Em, TEXT("Too many input/output pins. Custom expressions can have at most %d combined."), MIR::MaxNumFunctionParameters);
		}

		// Zero initialize the incoming argument value.
		InputArgs[ArgIndex] = Em.ConstantDefault(OutputParamType);
	}

	// Generate the array of additional defines
	MIR::TTemporaryArray<MIR::FFunctionHLSLDefine> Defines{ AdditionalDefines.Num() };
	for (int32 i = 0; i < AdditionalDefines.Num(); ++i)
	{
		if (AdditionalDefines[i].DefineName.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Define with index '%d' has no valid name."), i);
		}

		if (AdditionalDefines[i].DefineValue.IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Define with index '%d' has no valid value."), i);
		}

		Defines[i] = { AdditionalDefines[i].DefineName, AdditionalDefines[i].DefineValue };
	}
	FuncDesc.Defines = Defines;

	// Generate the array of additional includes
	MIR::TTemporaryArray<FStringView> Includes{ IncludeFilePaths.Num() };
	for (int32 i = 0; i < IncludeFilePaths.Num(); ++i)
	{
		if (IncludeFilePaths[i].IsEmpty())
		{
			UE_MIR_ERROR(Em, TEXT("Include with index '%d' has no valid value."), i);
		}

		Includes[i] = IncludeFilePaths[i];
	}

	FuncDesc.Includes = Includes;

	// Declare the HLSL function with the description we generated
	MIR::FFunction* Func = Em.FunctionHLSL(FuncDesc);

	// Pass arguments for every input parameter: the input-only parameters followed by the input-output parameters
	// (the latter carrying the zero-initialized incoming values prepared above).
	FValueRef Call = Em.Call(Func, { InputArgs.GetData(), (int32)Func->NumInputAndOutputParams });

	// Output the call return value through the first output pin
	Em.Output(0, Call);

	// Output the additional outputs through subsequent output pins
	for (uint32 i = 0; i < Func->GetNumOutputParameters(); ++i)
	{
		Em.Output(i + 1, Em.CallParameterOutput(Call, i));
	}
}

void UMaterialExpressionDynamicParameter::Build(FMaterialEmitter& Em)
{
	FValueRef Result = Em.DynamicParameter(ParameterIndex, FVector4f(DefaultValue.R, DefaultValue.G, DefaultValue.B, DefaultValue.A));
	UE_MIR_CHECK(Em, Result);

	Em.Output(0, Em.Subscript(Result, 0));
	Em.Output(1, Em.Subscript(Result, 1));
	Em.Output(2, Em.Subscript(Result, 2));
	Em.Output(3, Em.Subscript(Result, 3));
	Em.Output(4, Em.Swizzle(Result, MIR::FSwizzleMask::XYZ()));		// RGB
	Em.Output(5, Result);											// RGBA
}

void UMaterialExpressionNoise::Build(FMaterialEmitter& Em)
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}

	FValueRef PositionInput = Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType);

	if (WorldPositionOriginType == EPositionOrigin::CameraRelative)
	{
		// LWC_TODO: add support for translated world positions in the corresponding HLSL function
		PositionInput = MaterialTranslation::EmitTransformVector(Em, PositionInput, MCB_TranslatedWorld, MCB_World, true, {}, {});
	}

	MaterialTranslation::FNoiseParams Params;
	Params.Function = NoiseFunction;
	Params.Quality = Quality;
	Params.Levels = Levels;
	Params.LevelScale = LevelScale;
	Params.bTurbulence = bTurbulence;
	Params.Scale = Scale;
	Params.OutputMin = OutputMin;
	Params.OutputMax = OutputMax;
	Params.bTiling = bTiling;
	Params.RepeatSize = static_cast<float>(RepeatSize);
	const FValueRef FilterWidthValue = Em.InputDefaultFloat(&FilterWidth, 0.0f);
	if (Em.IsValueMissing(&FilterWidth, FilterWidthValue))
	{
		return;
	}
	Em.Output(0, MaterialTranslation::EmitNoise(Em, PositionInput, FilterWidthValue, Params));
}

void UMaterialExpressionVectorNoise::Build(FMaterialEmitter& Em)
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}

	FValueRef PositionInput = Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType);

	if (WorldPositionOriginType == EPositionOrigin::CameraRelative)
	{
		// LWC_TODO: add support for translated world positions in the corresponding HLSL function
		PositionInput = MaterialTranslation::EmitTransformVector(Em, PositionInput, MCB_TranslatedWorld, MCB_World, true, {}, {});
	}

	Em.Output(0, MaterialTranslation::EmitVectorNoise(Em, PositionInput, NoiseFunction, Quality, bTiling, static_cast<float>(TileSize)));
}

void UMaterialExpressionHairAttributes::Build(FMaterialEmitter& Em)
{
	const FValueRef Attributes = Em.HairAttributes(bUseTangentSpace);
	for (int32 Index = 0; Index < MaterialTranslation::GetHairAttributesAggregate()->Attributes.Num(); ++Index)
	{
		Em.Output(Index, Em.Subscript(Attributes, Index));
	}
}

void UMaterialExpressionHairColor::Build(FMaterialEmitter& Em)
{
	const FValueRef MelaninValue = Em.InputDefaultFloat(&Melanin, 0.5f);
	const FValueRef RednessValue = Em.InputDefaultFloat(&Redness, 0.0f);
	const FValueRef DyeColorValue = Em.InputDefaultFloat3(&DyeColor, FVector3f(1.f, 1.f, 1.f));
	Em.Output(0, Em.HairColor(MelaninValue, RednessValue, DyeColorValue));
}

// Reads the physics field Target, of the type OutputType (see MaterialTranslation::EmitPhysicsField).
static FValueRef EmitPhysicsFieldOfType(FMaterialEmitter& Em, FValueRef InWorldPosition, EFieldOutputType OutputType, int32 Target, bool bSample)
{
	// TODO: add physics field sampling to mobile
	if (Em.GetFeatureLevel() == ERHIFeatureLevel::ES3_1)
	{
		return OutputType == Field_Output_Vector ? Em.ConstantFloat3({ 0.0f, 0.0f, 0.0f }) : Em.ConstantFloat(0.0f);
	}
	if (const FValueRef Error = Em.CheckFeatureLevelIsAtLeast(ERHIFeatureLevel::SM5))
	{
		return Error;
	}

	// LWC_TODO: LWC aware physics field
	const FValueRef Position = Em.Cast(InWorldPosition ? InWorldPosition : Em.WorldPosition(WPT_Default), MIR::FType::MakeFloatVector(3));
	const TCHAR* Code = OutputType == Field_Output_Vector
		? (bSample ? TEXT("MatPhysicsField_SamplePhysicsVectorField($0, $1)") : TEXT("MatPhysicsField_EvalPhysicsVectorField($0, $1)"))
		: OutputType == Field_Output_Scalar
		? (bSample ? TEXT("MatPhysicsField_SamplePhysicsScalarField($0, $1)") : TEXT("MatPhysicsField_EvalPhysicsScalarField($0, $1)"))
		: (bSample ? TEXT("MatPhysicsField_SamplePhysicsIntegerField($0, $1)") : TEXT("MatPhysicsField_EvalPhysicsIntegerField($0, $1)"));
	const MIR::EExternSimpleType Type = OutputType == Field_Output_Vector ? MIR::EExternSimpleType::Float3 : MIR::EExternSimpleType::Float1;
	return Em.Extern<MIR::FExternSimpleHLSL>({ Type, Code }, Position, Em.ConstantInt(Target));
}

FValueRef MaterialTranslation::EmitPhysicsField(FMaterialEmitter& Em, FValueRef WorldPosition, EFieldVectorType Target, bool bSample)
{
	return EmitPhysicsFieldOfType(Em, WorldPosition, Field_Output_Vector, Target, bSample);
}

FValueRef MaterialTranslation::EmitPhysicsField(FMaterialEmitter& Em, FValueRef WorldPosition, EFieldScalarType Target, bool bSample)
{
	return EmitPhysicsFieldOfType(Em, WorldPosition, Field_Output_Scalar, Target, bSample);
}

FValueRef MaterialTranslation::EmitPhysicsField(FMaterialEmitter& Em, FValueRef WorldPosition, EFieldIntegerType Target, bool bSample)
{
	return EmitPhysicsFieldOfType(Em, WorldPosition, Field_Output_Integer, Target, bSample);
}

// Position defaults to the pixel's.
template <typename TFieldTarget>
static FValueRef EmitProcessPhysicsField(FMaterialEmitter& Em, FExpressionInput* PositionInput, EPositionOrigin PositionOriginType, TFieldTarget Target, const bool bSampleField)
{
	FValueRef PositionValue = Em.TryInput(PositionInput);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE, but on mobile, where the
	// field reads zero whatever the position.
	if (Em.IsValueMissing(PositionInput, PositionValue) && Em.GetFeatureLevel() != ERHIFeatureLevel::ES3_1)
	{
		return {};
	}

	// LWC_TODO: support translated-world coordinates
	if (PositionValue && PositionOriginType == EPositionOrigin::CameraRelative)
	{
		PositionValue = MaterialTranslation::EmitTransformVector(Em, PositionValue, MCB_TranslatedWorld, MCB_World, true, {}, {});
	}
	else if (!PositionValue && PositionOriginType == EPositionOrigin::CameraRelative)
	{
		PositionValue = MaterialTranslation::EmitTransformVector(Em, Em.WorldPosition(WPT_CameraRelative), MCB_TranslatedWorld, MCB_World, true, {}, {});
	}
	return MaterialTranslation::EmitPhysicsField(Em, PositionValue, Target, bSampleField);
}

void UMaterialExpressionSamplePhysicsIntegerField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), true));
}

void UMaterialExpressionSamplePhysicsScalarField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), true));
}

void UMaterialExpressionSamplePhysicsVectorField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), true));
}

void UMaterialExpressionEvalPhysicsIntegerField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), false));
}

void UMaterialExpressionEvalPhysicsScalarField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), false));
}

void UMaterialExpressionEvalPhysicsVectorField::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitProcessPhysicsField(Em, &WorldPosition, WorldPositionOriginType, FieldTarget.GetValue(), false));
}

void UMaterialExpressionSobol::Build(FMaterialEmitter& Em)
{
	const FValueRef CellValue = Em.InputDefaultFloat2(&Cell, { 0.f, 0.f });
	const FValueRef IndexValue = Em.InputDefaultInt(&Index, ConstIndex);
	const FValueRef SeedValue = Em.InputDefaultFloat2(&Seed, { (float)ConstSeed.X, (float)ConstSeed.Y });
	Em.Output(0, MaterialTranslation::EmitSobol(Em, CellValue, IndexValue, SeedValue));
}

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

void UMaterialExpressionTemporalSobol::Build(FMaterialEmitter& Em)
{
	const FValueRef IndexValue = Em.InputDefaultInt(&Index, ConstIndex);
	const FValueRef SeedValue = Em.InputDefaultFloat2(&Seed, { (float)ConstSeed.X, (float)ConstSeed.Y });
	Em.Output(0, MaterialTranslation::EmitTemporalSobol(Em, IndexValue, SeedValue));
}

void UMaterialExpressionNeuralNetworkInput::Build(FMaterialEmitter& Em)
{
	int32 CodeInput = INDEX_NONE;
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

void UMaterialExpressionNeuralNetworkOutput::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, Em.CheckMaterialDomainIsAnyOf({ MD_PostProcess }));

	FValueRef ViewportUV = Em.CastToFloat(Em.TryInput(&Coordinates), 2);
	UE_MIR_CHECK(Em, ViewportUV);

	FValueRef BufferIndex = ViewportUV;

	if (!ViewportUV)
	{
		ViewportUV = Em.Builtin(MaterialBuiltins::ViewportUV);
		BufferIndex = Em.Vector(Em.ConstantFloat2({ 0.0f, 0.0f }), ViewportUV);
	}

	BufferIndex = Em.CastToFloat(BufferIndex, 4);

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
	
	Em.Output(0, Em.Extern<FNeuralNetworkOutputExtern>({ TEXT("NeuralTextureOutput(Parameters, $0)") }, ViewportUV));
	Em.Output(1, Em.Extern<FNeuralNetworkOutputExtern>({ TEXT("NeuralBufferOutput(Parameters, $0)") }, BufferIndex));
}

void UMaterialExpressionVertexInterpolator::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.VertexInterpolator(Em.Input(&Input)));
}

#endif // WITH_EDITOR
