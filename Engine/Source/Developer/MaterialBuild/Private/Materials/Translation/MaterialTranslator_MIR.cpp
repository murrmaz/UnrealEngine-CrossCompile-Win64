// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The MIR material translator. FTranslation holds all the data of the translation of a material to MIR, which the
// static functions below operate on, in the order the pipeline invokes them: the build of the module, crawling the
// material expression graph from the material outputs, then its analysis. TranslateMaterialToMIR at the end of the file
// drives the pipeline, and TranslateMaterialToHLSL_MIR lowers its module to HLSL, through the translation DDC.

#include "Materials/Translation/MaterialTranslator_MIR.h"

#if WITH_EDITOR

#include "Algo/Reverse.h"
#include "Algo/StableSort.h"
#include "Containers/ArrayView.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Texture.h"
#include "GlobalBeginCompileShader.h"
#include "HAL/IConsoleManager.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "MaterialCachedData.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialInsights.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialSourceTemplate.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialLayerTranslationPrivate.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialTranslatorDDC.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "MaterialShared.h"
#include "Math/Color.h"
#include "MIR/MIRDebug.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRModuleAnalyzer.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRUserData.h"
#include "MIR/MIRValues.h"
#include "Misc/FileHelper.h"
#include "Misc/MemStack.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "RenderUtils.h"
#include "ShaderCompileJobManager.h"
#include "ShaderPlatformConfig.h"

namespace MaterialTranslation
{

// Returns the settings the module of Params.Material is generated with: the effective settings of the material and the
// translation target of Params.
static FMaterialModuleParams MakeMaterialModuleParams(const FTranslateMaterialParams& Params)
{
	FMaterial* const Material = Params.Material;
	UMaterialInterface* const MaterialInterface = Material->GetMaterialInterface();
	const bool bCompatibilityMode = MaterialInterface->GetTranslatorProfile() == EMaterialTranslatorProfile::Compatibility;

	FMaterialModuleParams ModuleParams = {
		.MaterialInterface = MaterialInterface,
		.ShaderPlatform = Material->GetShaderPlatform(),
		.TargetPlatform = Params.TargetPlatform,
		.FeatureLevel = Params.FeatureLevel,
		.QualityLevel = Params.QualityLevel,
		.BlendMode = Material->GetBlendMode(),
		.MaterialDomain = Material->GetMaterialDomain(),
		.ShadingModels = Material->GetShadingModels(),
		.bIsShadingModelFromMaterialExpression = Material->IsShadingModelFromMaterialExpression(),
		.bBakeNormalsToTangentSpace = Material->ShouldBakeNormalsToTangentSpace(),
		.bAllowPixelDepthOffset = Params.bAllowPixelDepthOffset,
		.StaticParameters = Params.StaticParameters,
		.ShaderMapId = Params.ShaderMapId,
		.PreviewExpression = Params.PreviewExpression,
		.PreviewOutputIndex = Params.PreviewOutputIndex,
		.bPreviewExpressionIsSubstrate = Params.PreviewExpression && Params.PreviewExpression->IsResultSubstrateMaterial(Params.PreviewOutputIndex, {}),
		.bPreviewLinear = Params.bPreviewLinear,
		.bCompatibilityMode = bCompatibilityMode,
		.bBreakLoopsPerOutput = bCompatibilityMode,
		.bIsPreviewMaterial = Material->IsPreview(),
		.bValidationMode = Params.bValidationMode,
		.bForceMaterialLayerDispatch = Params.bForceMaterialLayerDispatch,
		.TargetInsights = Params.TargetInsights,
	};
	Material->GatherCustomOutputExpressions(ModuleParams.CustomOutputExpressions);
	return ModuleParams;
}

bool Private::CanInitializeEmitter(Private::FTranslation& T)
{
	if (!MaterialTranslation::GetSubstrateTranslator().GetDataType().IsPoison())
	{
		return true;
	}

	// With Substrate enabled, MaterialAttributes holds the Substrate data, which needs the Substrate translator.
	if (Substrate::IsSubstrateEnabled())
	{
		T.Frontend.AddError(nullptr, TEXT("Substrate is not available: no Substrate translator is installed."));
		return false;
	}
	return true;
}

// Sets up the module, the emitter and the builder auxiliary data, everything the expression graph traversal needs.
void Private::InitializeBuild(Private::FTranslation& T)
{
	// The uniforms of the root table data are declared on one table, laid out for the material uniform buffer.
	// Every other table data adds its own table.
	UMaterial const* Material = T.Params.MaterialInterface->GetMaterial();
	T.ModuleData.GetRootUniformTableData().Sources.Table = T.Module->AddUniformTable({
		.bDefaultUniformsHalf = Material && Material->FloatPrecisionMode == EMaterialFloatPrecisionMode::MFPM_Half_WithShaderParameters,
		.bVertexStageUniformsFirst = UseMaterialVSUniformBuffer(),
		.bPadUniforms = FDataDrivenShaderPlatformInfo::GetPreferPaddedUniformBufferLayout(T.Params.ShaderPlatform),
	});

	// Every entry point reads its uniforms from table 0 unless it names another (see FModule::FEntryPoint::UniformTable).
	check(T.ModuleData.GetRootUniformTableData().Sources.Table.Index == 0);

	// The emitter starts in the root scope for values emitted at the material level.
	T.Graph->ResetToRootScope();

	// Create an IR value to hold the material attributes aggregate default
	T.DefaultMaterialAggregate = T.Emitter.DefaultMaterialAttributes();

	// Set the preview input expression pin
	if (T.Params.PreviewExpression)
	{
		T.PreviewInput.Connect(T.Params.PreviewOutputIndex, T.Params.PreviewExpression);
	}
}

// Maps a material property to its source expression input, honoring preview expression overrides.
static bool GetExpressionInputDescription(Private::FTranslation& T, EMaterialProperty Property, FMaterialInputDescription& Input)
{
	if (Property == MP_EmissiveColor && T.PreviewInput.IsConnected())
	{
		Input.Type = UE::Shader::EValueType::Float3;
		Input.Input = &T.PreviewInput;
		return true;
	}
	else
	{
		bool bResult = T.Params.MaterialInterface->GetMaterial()->GetPartial<FMaterialBuildData>().GetExpressionInputDescription(Property, Input);
		/**
		* MP_SubsurfaceColor is currently hacked in the old translator to float4, 
		* but we rely on default types (i.e.float3) for default values in the material editor output.
		* 
		* This hack resolves the default value to use float4 rather than float3 until we can 
		* implement a permanent float4 alternative method in the new translator 
		* (i.e. work towards deprecating the MP_SubsurfaceColor hacks scattered throughout UE).
		*/
		if (Property == MP_SubsurfaceColor)
		{
			Input.Type = UE::Shader::EValueType::Float4;
			Input.ConstantValue = UE::Shader::FValue(Input.ConstantValue.AsLinearColor());
		}

		return bResult;
	}
}

// Adds per shader platform details to IsPropertyActive() which is platform agnostic.
static bool IsPropertyActiveForPlatform(Private::FTranslation& T, const EMaterialProperty Property)
{
	if (Property == MP_Displacement && !DoesPlatformSupportNanite(T.Params.ShaderPlatform))
	{
		return false;
	}
	return T.Emitter.GetMaterialInterface()->IsPropertyActive(Property);
}

// This function returns whether a given property is active in the translating material.
// Some properties may be deactivated in the material, such as CustomizedUVx properties, or properties that are inactive for the material's blend mode.
static bool PropertyIsActiveInMaterial(Private::FTranslation& T, const EMaterialProperty Property)
{
	// The node preview flows through the emissive channel and the rest of the material.
	if (T.PreviewInput.IsConnected())
	{
		return Property == MP_EmissiveColor;
	}
	if (!IsPropertyActiveForPlatform(T, Property))
	{
		return false;
	}
	if (Private::IsMaterialPropertyCustomizedUV(Property) && Property >= MP_CustomizedUVs0 + T.Emitter.GetBaseMaterial()->NumCustomizedUVs)
	{
		return false;
	}
	return true;
}

// Returns the MaterialAttributes attribute index the root pin Input of Property requests, see FMaterialGraph::RequestInputValue.
// None for FrontMaterial (SubstrateData) and the node preview.
static int32 GetRootPinAttributeIndex(Private::FTranslation& T, EMaterialProperty Property, const FExpressionInput* Input)
{
	return Property == MP_FrontMaterial || Input == &T.PreviewInput ? INDEX_NONE : MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property);
}

// GetRootPinAttributeIndex for Input, INDEX_NONE if it is not a root pin.
static int32 FindRootPinAttributeIndex(Private::FTranslation& T, const FExpressionInput* Input)
{
	for (EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		FMaterialInputDescription InputDesc;
		GetExpressionInputDescription(T, Property, InputDesc);
		if (InputDesc.Input == Input)
		{
			return GetRootPinAttributeIndex(T, Property, Input);
		}
	}
	return INDEX_NONE;
}

// Requests the value of the root pin of Property.
static TOptional<MIR::FValue*> RequestRootPinValue(Private::FTranslation& T, EMaterialProperty Property, const FExpressionInput* Input)
{
	return T.Graph->RequestInputValue(Input, 0, T.Emitter.IsCompatibilityMode() ? GetRootPinAttributeIndex(T, Property, Input) : INDEX_NONE);
}

// Whether the MaterialAttributes root requests AttributeIndex when split per attribute. Never FrontMaterial, which the
// root reads from its own pin.
static bool IsRootMaterialAttributeRequested(Private::FTranslation& T, int32 AttributeIndex)
{
	const EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);
	return Property != MP_FrontMaterial && (Property == MP_CustomOutput || Property == MP_ShadingModel || PropertyIsActiveInMaterial(T, Property));
}

// Seeds the expression stack with the expressions linked to final material outputs.
static void PushRootExpressionDependencies(Private::FTranslation& T)
{
	// If we are processing from the Material Attributes output node, push that dependency here.
	if (T.Params.MaterialInterface->GetMaterial()->bUseMaterialAttributes)
	{
		FMaterialInputDescription Input;
		GetExpressionInputDescription(T, MP_MaterialAttributes, Input);
		if (T.Graph->bSplitRootMaterialAttributes)
		{
			// Compatibility mode: a primitive socket on the MaterialAttributes path needed per-attribute slicing,
			// so request each attribute slice separately instead of the whole aggregate.
			const MIR::FAggregate* MaterialAttributes = T.Emitter.GetMaterialAttributesAggregate();
			for (int32 AttributeIndex = 0; AttributeIndex < MaterialAttributes->Attributes.Num(); ++AttributeIndex)
			{
				if (IsRootMaterialAttributeRequested(T, AttributeIndex))
				{
					T.Graph->RequestInputValue(Input.Input, 0, AttributeIndex);
				}
			}
		}
		else
		{
			T.Graph->RequestInputValue(Input.Input);
		}

		// The node preview input is separate from the material attributes aggregate, so seed it explicitly.
		if (T.PreviewInput.IsConnected())
		{
			T.Graph->RequestInputValue(&T.PreviewInput);
		}
	}
	else
	{
		// Otherwise iterate over each individual material attribute pin and push its connected expression as a dependency.
		for (EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
		{
			// Ignore deactivated properties.
			if (!PropertyIsActiveInMaterial(T, Property))
			{
				continue;
			}

			// Read the material input associated to this property
			FMaterialInputDescription Input;
			GetExpressionInputDescription(T, Property, Input);

			// Push the connected expression to this material attribute input as a dependency, if any.
			RequestRootPinValue(T, Property, Input.Input);
		}
	}

	// Push the custom output expressions to the dependency queue too.
	// Note: unfortunately the vertex interpolator expression derives from custom output (even if it isn't a custom output)
	// 	     as an artifact of the old translator. We're only interested in actual custom outputs, as vertex interpolators are
	//       handled differently. They are the only custom outputs generating their own source, which is how the old
	//       translator skips them too. When the old translator is removed, make UMaterialExpressionVertexInterpolator a
	//       simple UMaterialExpression.
	for (UMaterialExpressionCustomOutput* Expression : T.Params.CustomOutputExpressions)
	{
		if (!Expression->HasCustomSourceOutput())
		{
			T.Graph->QueueExpression(Expression);
		}
	}
}

// Builds the expression on top of the build stack, or defers it if its dependencies are not built yet.
static void BuildTopExpression(Private::FTranslation& T)
{
	if (UMaterialExpression* Expression = T.Graph->BeginTopExpression())
	{
		// Invoke the expression build function. This will perform semantic analysis, error reporting and
		// emit IR values for its outputs (which will flow into connected expressions inputs).
		Expression->Build(T.Emitter);
		T.Graph->EndTopExpression();
	}
}

// Builds the expressions on the build stack until it is empty, or until the translation is cancelled. An error does not
// end it, see BuildRootInputs.
void Private::BuildExpressionStack(Private::FTranslation& T)
{
	while (!T.Graph->ExpressionStack.IsEmpty())
	{
		if (T.IsCancelled())
		{
			// Not an error of the material: it makes every step that follows stop as it does on an error, and it is
			// never published, see EndStoppedTranslation.
			T.Frontend.AddError(nullptr, TEXT("The translation was cancelled."));
			return;
		}

		FMemMark MemMark{ FMemStack::Get() };
		BuildTopExpression(T);
	}
}

// Main step. It crawls the expression graph and calls the Build() function on each
// visited expression in order to emit the IR values that implement that expression
// semantics. At the end of this step the IR values graph has been built, but is still
// missing the root SetMaterialProperty instructions.
static bool BuildMaterialExpressionsToIRGraph(Private::FTranslation& T)
{
	// Identify the material property output pins and push their value-producing
	// expressions onto the expression stack to start crawling from them.
	PushRootExpressionDependencies(T);

	do
	{
		Private::BuildExpressionStack(T);

		// Re-seeds root dependencies after each drain because subgraph declarations may have registered
		// new subgraph contexts that change how root inputs resolve (two-pass resolution).
		T.Graph->ResetToRootScope();
		PushRootExpressionDependencies(T);
	}
	while (!T.Frontend.HasErrors() && !T.Graph->ExpressionStack.IsEmpty());

	return !T.Frontend.HasErrors();
}

// Builds the expressions the given inputs, read from the material root scope, depend on.
static void BuildRootInputs(Private::FTranslation& T, TConstArrayView<const FExpressionInput*> Inputs)
{
	// Requesting an input queues the expressions it depends on. Building them can declare subgraphs, break loops (see
	// TryBreakLoop) or split expressions per attribute, which changes how the inputs resolve, so request them again
	// until every one has its value.
	bool bPending;
	do
	{
		const int32 NumSplitExpressions = T.Graph->PerOutputExpressions.Num() + T.Graph->PerAttributeExpressions.Num();

		T.Graph->ResetToRootScope();
		bPending = false;
		for (const FExpressionInput* Input : Inputs)
		{
			// Hidden conversion reads a root pin either whole or as an attribute pin, see TryRootPinInput.
			bPending |= !T.Graph->RequestInputValue(Input).IsSet();
			if (T.Emitter.IsCompatibilityMode())
			{
				bPending |= !T.Graph->RequestInputValue(Input, 0, FindRootPinAttributeIndex(T, Input)).IsSet();
			}
		}
		const bool bQueued = !T.Graph->ExpressionStack.IsEmpty();

		// Drain fully.  Exiting early on error can trigger the check(bExpressionRequestsInputsOnDemand) assert in
		// FMaterialEmitter::TryInput, producing a fatal crash instead of reporting encountered errors normally.
		Private::BuildExpressionStack(T);

		bPending &= bQueued || NumSplitExpressions != T.Graph->PerOutputExpressions.Num() + T.Graph->PerAttributeExpressions.Num();
	}
	while (bPending && !T.Frontend.HasErrors());

	// Building leaves the emitter in the scope of the last-built expression.
	T.Graph->ResetToRootScope();
}

// Emits the deferred MaterialCache outputs at root scope.
static bool EmitMaterialCacheOutputs(Private::FTranslation& T)
{
	// Emissions in this step are synthesized by the translator; attribute them at root.
	T.Graph->ResetToRootScope();
	MaterialTranslation::GetTextureKindTranslator().PostBuild(T.Emitter, *T.Module);
	return !T.Frontend.HasErrors();
}

// Material bakes and Lightmass exports render a single material property through the emissive output, which the
// baking renderer reads back, and neutralize the rest of the material. This mirrors what FExportMaterialProxy and
// FLightmassMaterialProxy do with the legacy translator. The shader map usage tells which property is baked.
static EMaterialShaderMapUsage::Type GetShaderMapUsage(Private::FTranslation& T)
{
	return T.Params.ShaderMapId ? T.Params.ShaderMapId->Usage : EMaterialShaderMapUsage::Default;
}

// Returns the material property the bake renders, or MP_MAX when not baking.
static EMaterialProperty GetBakedProperty(Private::FTranslation& T)
{
	switch (GetShaderMapUsage(T))
	{
		case EMaterialShaderMapUsage::LightmassExportEmissive:			return MP_EmissiveColor;
		case EMaterialShaderMapUsage::LightmassExportDiffuse:			return MP_BaseColor;
		case EMaterialShaderMapUsage::LightmassExportOpacity:			return MP_Opacity;
		case EMaterialShaderMapUsage::LightmassExportNormal:			return MP_Normal;
		case EMaterialShaderMapUsage::MaterialExportBaseColor:			return MP_BaseColor;
		case EMaterialShaderMapUsage::MaterialExportSpecular:			return MP_Specular;
		case EMaterialShaderMapUsage::MaterialExportNormal:				return MP_Normal;
		case EMaterialShaderMapUsage::MaterialExportTangent:			return MP_Tangent;
		case EMaterialShaderMapUsage::MaterialExportMetallic:			return MP_Metallic;
		case EMaterialShaderMapUsage::MaterialExportRoughness:			return MP_Roughness;
		case EMaterialShaderMapUsage::MaterialExportAnisotropy:			return MP_Anisotropy;
		case EMaterialShaderMapUsage::MaterialExportAO:					return MP_AmbientOcclusion;
		case EMaterialShaderMapUsage::MaterialExportEmissive:			return MP_EmissiveColor;
		case EMaterialShaderMapUsage::MaterialExportOpacity:			return MP_Opacity;
		case EMaterialShaderMapUsage::MaterialExportOpacityMask:		return MP_OpacityMask;
		case EMaterialShaderMapUsage::MaterialExportSubSurfaceColor:	return MP_SubsurfaceColor;
		case EMaterialShaderMapUsage::MaterialExportClearCoat:			return MP_CustomData0;
		case EMaterialShaderMapUsage::MaterialExportClearCoatRoughness:	return MP_CustomData1;
		case EMaterialShaderMapUsage::MaterialExportCustomOutput:		return MP_CustomOutput;
		case EMaterialShaderMapUsage::MaterialExportShadingModel:		return MP_ShadingModel;
		case EMaterialShaderMapUsage::MaterialExportRefraction:			return MP_Refraction;
		default:														return MP_MAX;
	}
}

// Returns the value of a property the bake reads, defaulted when not connected.
static MIR::FValueRef GetBakeSourcePropertyValue(Private::FTranslation& T, EMaterialProperty Property, MIR::FValue* MaterialAttributesValue)
{
	FMaterialInputDescription InputDesc;
	GetExpressionInputDescription(T, Property, InputDesc);

	// Like legacy (UMaterialInterface::CompileProperty), a property inactive for the material reads as its default,
	// even when connected. For example, an opaque material bakes an opacity of 1 whatever its opacity pin holds.
	if (!IsPropertyActiveForPlatform(T, Property))
	{
		MIR::FValueRef Default = T.Emitter.Subscript(T.DefaultMaterialAggregate, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
		return Property == MP_ShadingModel ? Default : T.Emitter.Cast(Default, MIR::FType::FromShaderType(InputDesc.Type));
	}

	MIR::FValueRef Value = MaterialAttributesValue
		? T.Emitter.Subscript(MaterialAttributesValue, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property))
		: MIR::FValueRef(RequestRootPinValue(T, Property, InputDesc.Input).Get(nullptr));

	// Same as the material outputs: the compatibility mode reads a MaterialAttributes value wired into a property pin as that property's attribute.
	if (!MaterialAttributesValue && T.Emitter.IsCompatibilityMode() && Value && T.Emitter.IsMaterialAttributes(Value->Type))
	{
		Value = T.Emitter.Subscript(Value, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
	}

	if (Property == MP_ShadingModel)
	{
		return Value ? Value : T.Emitter.ConstantInt(T.Params.ShadingModels.GetFirstShadingModel());
	}

	if (!Value)
	{
		// Same as the material outputs: a world space normal ignores the inline constant for its default, the vertex normal.
		Value = (Property != MP_Normal || T.Emitter.GetBaseMaterial()->bTangentSpaceNormal) && InputDesc.bUseConstant && MaterialTranslation::IsValidPropertyForInlineConst(Property)
			? T.Emitter.ConstantFromShaderValue(InputDesc.ConstantValue)
			: T.Emitter.Subscript(T.DefaultMaterialAggregate, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
	}
	return T.Emitter.Cast(Value, MIR::FType::FromShaderType(InputDesc.Type));
}

// Remaps a normal or tangent from [-1, 1] to [0, 1], first converting it to tangent space if the bake asks for it.
static MIR::FValueRef EncodeBakedNormal(Private::FTranslation& T, MIR::FValueRef Normal)
{
	if (T.Params.bBakeNormalsToTangentSpace && !T.Emitter.GetBaseMaterial()->bTangentSpaceNormal)
	{
		Normal = T.Emitter.MatrixMultiply(T.Emitter.Builtin(MaterialBuiltins::TangentToWorld), T.Emitter.CastToFloat(Normal, 3));
	}
	MIR::FValueRef Half = T.Emitter.ConstantFloat(0.5f);
	return T.Emitter.Add(T.Emitter.Multiply(Normal, Half), Half);
}

// Returns the value of the custom output a material bake renders, named by the shader map id.
static MIR::FValueRef GetBakedCustomOutputValue(Private::FTranslation& T)
{
	const FMaterialCustomOutputAttributeDefinition* CustomAttribute = FMaterialAttributeDefinitions::GetCustomAttribute(T.Params.ShaderMapId->UsageCustomOutput);
	if (!CustomAttribute)
	{
		return T.Emitter.ConstantFloat(0.0f);
	}

	// All registered custom output attributes are read from the first input of their expression.
	MIR::FValueRef Value;
	for (UMaterialExpressionCustomOutput* Expression : T.Params.CustomOutputExpressions)
	{
		if (Expression->GetFunctionName() == CustomAttribute->FunctionName)
		{
			if (const FExpressionInput* Input = Expression->GetInput(0))
			{
				Value = T.Graph->RequestInputValue(Input).Get(nullptr);
			}
			break;
		}
	}

	const MIR::FType Type = T.Emitter.TypeFromMaterialValue(CustomAttribute->ValueType);
	if (!Value)
	{
		Value = T.Emitter.ConstantFloat4(FVector4f(CustomAttribute->DefaultValue));
	}
	Value = T.Emitter.Cast(Value, Type);

	if (T.Params.ShaderMapId->UsageCustomOutput == TEXT("ClearCoatBottomNormal"))
	{
		Value = T.Emitter.Cast(EncodeBakedNormal(T, Value), Type);
	}
	return Value;
}

// Builds the value the bake renders through the emissive output.
static MIR::FValueRef BuildBakedEmissive(Private::FTranslation& T, MIR::FValue* MaterialAttributesValue)
{
	const EMaterialProperty BakedProperty = GetBakedProperty(T);
	MIR::FValueRef Zero = T.Emitter.ConstantZero(MIR::EScalarKind::Float);

	if (EMaterialShaderMapUsage::IsLightmassExport(GetShaderMapUsage(T)))
	{
		// Lightmass only reads diffuse, normal and opacity for blend modes it handles, see FLightmassMaterialProxy::WillFillData.
		const UMaterialInterface& MaterialInterface = *T.Params.MaterialInterface;
		const bool bIsOpaqueOrMasked = IsOpaqueBlendMode(MaterialInterface) || IsMaskedBlendMode(MaterialInterface);
		switch (BakedProperty)
		{
			case MP_EmissiveColor:
				return T.Emitter.Max(GetBakeSourcePropertyValue(T, MP_EmissiveColor, MaterialAttributesValue), Zero);

			case MP_BaseColor:
				return bIsOpaqueOrMasked ? T.Emitter.Saturate(GetBakeSourcePropertyValue(T, MP_BaseColor, MaterialAttributesValue)) : Zero;

			case MP_Normal:
				return bIsOpaqueOrMasked ? GetBakeSourcePropertyValue(T, MP_Normal, MaterialAttributesValue) : Zero;

			case MP_Opacity:
			{
				if (IsMaskedBlendMode(MaterialInterface))
				{
					return GetBakeSourcePropertyValue(T, MP_OpacityMask, MaterialAttributesValue);
				}
				if (IsTranslucentBlendMode(MaterialInterface) && T.Emitter.GetBaseMaterial()->GetCastShadowAsMasked())
				{
					return GetBakeSourcePropertyValue(T, MP_Opacity, MaterialAttributesValue);
				}

				const bool bIsModulate = IsModulateBlendMode(MaterialInterface);
				if (!bIsModulate && !IsTranslucentOnlyBlendMode(MaterialInterface) && !IsAdditiveBlendMode(MaterialInterface) && !IsAlphaCompositeBlendMode(MaterialInterface) && !IsAlphaHoldoutBlendMode(MaterialInterface))
				{
					return Zero;
				}

				// Transmission color, from the emissive of unlit materials and the diffuse of lit ones.
				MIR::FValueRef ColoredOpacity = MaterialInterface.GetShadingModels().IsUnlit()
					? GetBakeSourcePropertyValue(T, MP_EmissiveColor, MaterialAttributesValue)
					: T.Emitter.Saturate(GetBakeSourcePropertyValue(T, MP_BaseColor, MaterialAttributesValue));
				if (bIsModulate)
				{
					return ColoredOpacity;
				}
				MIR::FValueRef Opacity = T.Emitter.Saturate(GetBakeSourcePropertyValue(T, MP_Opacity, MaterialAttributesValue));
				return T.Emitter.Lerp(T.Emitter.ConstantFloat3({ 1.0f, 1.0f, 1.0f }), ColoredOpacity, Opacity);
			}

			default:
				UE_MIR_UNREACHABLE();
		}
	}

	switch (BakedProperty)
	{
		case MP_Normal:
		case MP_Tangent:
			return EncodeBakedNormal(T, GetBakeSourcePropertyValue(T, BakedProperty, MaterialAttributesValue));

		case MP_Refraction:
		{
			// Only the index of refraction has a range an 8 bit texture can hold, once remapped from [1, inf) to [1, 0].
			if (T.Emitter.GetBaseMaterial()->RefractionMethod != RM_IndexOfRefraction)
			{
				return Zero;
			}
			MIR::FValueRef One = T.Emitter.ConstantFloat(1.0f);
			return T.Emitter.Divide(One, T.Emitter.Max(One, GetBakeSourcePropertyValue(T, MP_Refraction, MaterialAttributesValue)));
		}

		case MP_ShadingModel:
			// Remapped from [0, MSM_NUM] to [0, 1].
			return T.Emitter.Divide(T.Emitter.CastToFloat(GetBakeSourcePropertyValue(T, MP_ShadingModel, MaterialAttributesValue), 1), T.Emitter.ConstantFloat(static_cast<float>(MSM_NUM)));

		case MP_CustomOutput:
			return GetBakedCustomOutputValue(T);

		default:
			return GetBakeSourcePropertyValue(T, BakedProperty, MaterialAttributesValue);
	}
}

// Returns the value a bake sets to the given material output, or null when the output is built as usual.
static MIR::FValue* BuildBakedPropertyValue(Private::FTranslation& T, EMaterialProperty Property, const FMaterialInputDescription& InputDesc, MIR::FValue* MaterialAttributesValue)
{
	if (GetBakedProperty(T) == MP_MAX)
	{
		return nullptr;
	}

	switch (Property)
	{
		case MP_EmissiveColor:
			return T.Emitter.Cast(BuildBakedEmissive(T, MaterialAttributesValue), MIR::FType::MakeFloatVector(3));

		// Must stay zero, otherwise the texels rendered for the bake would be offset.
		case MP_WorldPositionOffset:
		case MP_Displacement:
		case MP_PixelDepthOffset:
			return T.Emitter.ConstantZero(MIR::FType::FromShaderType(InputDesc.Type));

		// Built as usual. With Substrate, the bake reads its property back from the front material through the
		// Substrate export type instead of the emissive output, see GetSubstrateMaterialExport.
		case MP_FrontMaterial:
		case MP_OpacityMask:
		case MP_ShadingModel:
		case MP_SurfaceThickness:
			return nullptr;

		default:
			// Default values keep the rest of the material from enabling features such as anisotropy.
			return Private::IsMaterialPropertyCustomizedUV(Property)
				? nullptr
				: T.Emitter.Subscript(T.DefaultMaterialAggregate, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
	}
}

// Emit SetCustomOutputs for custom attributes set on the root MaterialAttributes value.
// Groups already registered by dedicated UMaterialExpression*CustomOutput nodes take precedence.
// Sibling slots in a touched group are guaranteed non-null by UMaterialExpressionSetMaterialAttributes::Build,
// which backfills registered defaults for any siblings the user did not explicitly assign.
//
// MIR_TODO: move to MaterialTranslator.cpp, custom outputs are a frontend concept.
static void EmitMaterialAttributesCustomOutputs(Private::FTranslation& T, MIR::FValue* MaterialAttributesValue)
{
	TArray<FMaterialCustomOutputAttributeDefinition> CustomAttribs;
	FMaterialAttributeDefinitions::GetCustomAttributeList(CustomAttribs);
	const MIR::FAggregate* MaterialAttributes = T.Emitter.GetMaterialAttributesAggregate();

	// Custom-output slots are the tail of the aggregate, in CustomAttribs order.
	const int32 FirstCustomSlot = MaterialAttributes->Attributes.Num() - CustomAttribs.Num();

	// Custom-output slots are Optional attributes, left unset unless assigned. If none was assigned anywhere in this
	// build, there is nothing to emit.
	const uint64 NonNullAttributesMask = T.Emitter.GetNonNullAttributesMask(MaterialAttributes);
	if (CustomAttribs.IsEmpty() || (NonNullAttributesMask >> FirstCustomSlot) == 0)
	{
		return;
	}

	// On a composite we can inspect components directly, otherwise fall back to the emitter bitmask.
	MIR::FComposite* Composite = MIR::As<MIR::FComposite>(MaterialAttributesValue);
	auto IsSlotConnected = [&](int32 SlotIndex) -> bool
	{
		return Composite
			? Composite->GetComponents()[SlotIndex] != nullptr
			: (NonNullAttributesMask & (1ull << SlotIndex)) != 0;
	};

	// Each unique ExpressionClass is one custom-output group. Visit each class at most once.
	TArray<UClass*, TInlineAllocator<8>> SeenClasses;
	for (int32 First = 0; First < CustomAttribs.Num(); ++First)
	{
		UClass* GroupClass = CustomAttribs[First].GetExpressionClass();
		if (!GroupClass || SeenClasses.Contains(GroupClass))
		{
			continue;
		}
		SeenClasses.Add(GroupClass);

		// Pull out the attribs belonging to this group, the max OutputIndex, and whether any slot is connected.
		TArray<int32, TInlineAllocator<4>> GroupIndices;
		int32 MaxOutputIndex = -1;
		bool bAnyConnected = false;
		for (int32 i = First; i < CustomAttribs.Num(); ++i)
		{
			if (CustomAttribs[i].GetExpressionClass() != GroupClass)
			{
				continue;
			}
			GroupIndices.Add(i);
			MaxOutputIndex = FMath::Max(MaxOutputIndex, CustomAttribs[i].OutputIndex);
			bAnyConnected |= IsSlotConnected(FirstCustomSlot + i);
		}
		if (!bAnyConnected)
		{
			continue;
		}

		// Custom-output FunctionNames are "Get"-prefixed (e.g. "GetBentNormal", "GetClearCoatBottomNormal");
		// strip that prefix to recover the bare group name the UMaterialExpression*CustomOutput nodes register
		// (e.g. "BentNormal"), so the bAlreadyEmitted dedup below matches.  The HLSL backend re-adds "Get".
		FStringView GroupName(CustomAttribs[First].FunctionName);
		if (GroupName.StartsWith(TEXT("Get"), ESearchCase::CaseSensitive))
		{
			GroupName.RightChopInline(3);
		}

		// Defer to dedicated UMaterialExpression*CustomOutput nodes if they already emitted this group.
		bool bAlreadyEmitted = false;
		for (FMaterialCustomOutputGroup const& Existing : MaterialTranslation::GetCustomOutputGroups(*T.Module))
		{
			if (Existing.Name == GroupName)
			{
				bAlreadyEmitted = true;
				break;
			}
		}
		if (bAlreadyEmitted)
		{
			continue;
		}

		// TTemporaryArray hands back uninitialized memory.
		MIR::TTemporaryArray<MIR::FValueRef> Args{ MaxOutputIndex + 1 };
		Args.Zero();
		EShaderFrequency Frequency = SF_Pixel;
		for (int32 i : GroupIndices)
		{
			FMaterialCustomOutputAttributeDefinition const& Attr = CustomAttribs[i];
			Args[Attr.OutputIndex] = T.Emitter.Cast(
				T.Emitter.Subscript(MaterialAttributesValue, FirstCustomSlot + i),
				T.Emitter.TypeFromMaterialValue(Attr.ValueType)); // MIR_TODO dependency on MaterialToMIR temporary, soon to be removed.
			Frequency = Attr.ShaderFrequency;
		}

		T.Emitter.SetCustomOutputs(GroupName, Args,
			Frequency == SF_Vertex
				? EMaterialOutputFrequency::PerVertex
				: EMaterialOutputFrequency::PerPixel);
	}
}

// Materials dont have a final "output expression", so this step grabs the values flowing
// into the material property output pins (if any) and generates SetMaterialProperty instructions
// handling details such as default values, preview material expression, etc.
//
// MIR_TODO: move to MaterialTranslator.cpp, material outputs are a frontend concept.
static bool EmitSetMaterialPropertyInstructions(Private::FTranslation& T)
{

	// Emissions in this step are synthesized by the translator; attribute them at root.
	T.Graph->ResetToRootScope();

	// First, if the material is flagged to use the material attributes aggregate, read its value now
	// so that we can extract its individual attributes later.
	MIR::FValue* MaterialAttributesValue = nullptr;
	if (T.Emitter.GetBaseMaterial()->bUseMaterialAttributes)
	{
		FMaterialInputDescription InputDesc;
		GetExpressionInputDescription(T, MP_MaterialAttributes, InputDesc);

		// Fetch the value from the material attributes input.
		if (T.Graph->bSplitRootMaterialAttributes)
		{
			// Assemble the root aggregate from each attribute's slice build so downstream consumers read the per-attribute value.
			const MIR::FAggregate* MaterialAttributes = T.Emitter.GetMaterialAttributesAggregate();
			MIR::TTemporaryArray<MIR::FValueRef> AttributeValues{ MaterialAttributes->Attributes.Num() };
			for (int32 AttributeIndex = 0; AttributeIndex < MaterialAttributes->Attributes.Num(); ++AttributeIndex)
			{
				if (!IsRootMaterialAttributeRequested(T, AttributeIndex))
				{
					AttributeValues[AttributeIndex] = T.Emitter.Subscript(T.DefaultMaterialAggregate, AttributeIndex);
					continue;
				}

				MIR::FValue* SliceValue = T.Graph->RequestInputValue(InputDesc.Input, 0, AttributeIndex).Get(nullptr);
				if (!SliceValue)
				{
					AttributeValues[AttributeIndex] = T.Emitter.Subscript(T.DefaultMaterialAggregate, AttributeIndex);
					continue;
				}
				if (SliceValue->Type.IsPoison() || !T.Emitter.IsMaterialAttributes(SliceValue->Type))
				{
					MaterialAttributesValue = SliceValue;
					break;
				}
				AttributeValues[AttributeIndex] = T.Emitter.Subscript(SliceValue, AttributeIndex);
			}
			if (!MaterialAttributesValue)
			{
				MaterialAttributesValue = T.Emitter.Aggregate(MaterialAttributes, {}, AttributeValues);
			}
		}
		else
		{
			MaterialAttributesValue = T.Graph->RequestInputValue(InputDesc.Input).Get(nullptr);
		}
		if (!MaterialAttributesValue)
		{
			MaterialAttributesValue = T.DefaultMaterialAggregate;
		}

		// Compatibility mode: a primitive passed through by a static switch yielding MaterialAttributes only sets BaseColor.
		{
			MIR::FValueRef MaterialAttributesRef{ MaterialAttributesValue };
			MaterialTranslation::ApplyStaticSwitchPrimitive(T.Emitter, MaterialAttributesRef);
			MaterialAttributesValue = MaterialAttributesRef;
		}

		// Make sure a valid value is present and it is of the correct type. A poison-typed value
		// carries its own deferred error, which reports when the root is analyzed: do not pile a
		// misleading type-mismatch diagnostic on top of it.
		check(!MaterialAttributesValue->IsInvalid());

		if (!MaterialAttributesValue->Type.IsPoison() && !T.Emitter.IsMaterialAttributes(MaterialAttributesValue->Type))
		{
			T.Frontend.AddError(T.Frontend.GetCurrentSource(), FString::Printf(TEXT("Expression connected to the MaterialAttributes material output is not a MaterialAttributes value (it is a '%s' instead)."), *MaterialAttributesValue->Type.GetSpelling()));
		}

		// Push insight for the MaterialAttributes connection itself so the edge colorizes.
		// The consumer is the material output rather than an expression, so there is no consumer value.
		T.Frontend.OnConnection(T.Params.MaterialInterface->GetMaterial(), (int32)MP_MaterialAttributes, InputDesc.Input->Expression, InputDesc.Input->OutputIndex, MaterialAttributesValue, /*ConsumerValue*/ nullptr);
	}

	// The declared models narrowed to what this platform actually compiles.
	const FMaterialShadingModelField PlatformShadingModels = T.Params.GetPlatformShadingModels();

	// The front material of a material translating with Substrate is its Substrate tree, which reads its own inputs.
	TArray<const FExpressionInput*> SubstrateInputs;
	MaterialTranslation::GetSubstrateTranslator().GetFrontMaterialInputs(T.Emitter, SubstrateInputs);
	BuildRootInputs(T, SubstrateInputs);
	if (T.Frontend.HasErrors())
	{
		return false;
	}

	// Emitted once no expression is left to build, as building one can register MaterialCache data.
	if (!EmitMaterialCacheOutputs(T))
	{
		return false;
	}

	MIR::FValue* const SubstrateFrontMaterial = MaterialTranslation::GetSubstrateTranslator().EmitFrontMaterial(T.Emitter, MaterialAttributesValue);

	for (EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		// Skip CustomizedUV slots that aren't enabled as there is no output to emit for these.
		if (Property >= MP_CustomizedUVs0 + T.Emitter.GetBaseMaterial()->NumCustomizedUVs && Property <= MP_LastCustomizedUVs)
		{
			continue;
		}

		// Get the input description of this material property (input, type, default value, etc).
		FMaterialInputDescription InputDesc;
		GetExpressionInputDescription(T, Property, InputDesc);

		// This holds the value being set to this property.
		MIR::FValue* PropertyValue = nullptr;

		MIR::FValue* BakedPropertyValue = BuildBakedPropertyValue(T, Property, InputDesc, MaterialAttributesValue);

		// Only evaluate expressions for properties that are active for the current blend mode.
		// Inactive properties will skip expression evaluation and leave PropertyValue as nullptr. Then we fall through to the default value path below.
		// SetMaterialOutput is still emitted so the shader variable is always initialized.
		bool bIsPropertyActive = (Property == MP_ShadingModel) || IsPropertyActiveForPlatform(T, Property);
		if (T.PreviewInput.IsConnected())
		{
			// The node preview flows through the emissive channel and neutralizes the rest of the material.
			bIsPropertyActive = Property == MP_EmissiveColor;
		}
		if (bIsPropertyActive && !BakedPropertyValue)
		{
			// If the material attributes value is valid, extract this property attribute from the material attributes aggregate value
			// and manually flow it into the this property material expression input pin.
			// The node preview value supersedes the aggregate's emissive slot when a preview is active.
			if (MaterialAttributesValue && !(Property == MP_EmissiveColor && T.PreviewInput.IsConnected()))
			{
				PropertyValue = T.Emitter.Subscript(MaterialAttributesValue, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
			}
			else
			{
				// Otherwise grab the value from the individual attribute pin.
				PropertyValue = RequestRootPinValue(T, Property, InputDesc.Input).Get(nullptr);

				// Compatibility mode: the legacy translator compiles a MaterialAttributes value wired into a property pin as that property's attribute.
				if (T.Emitter.IsCompatibilityMode() && PropertyValue && T.Emitter.IsMaterialAttributes(PropertyValue->Type))
				{
					PropertyValue = T.Emitter.Subscript(PropertyValue, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
				}
			}
		}
		
		// Determine the value to assign to this material attribute "SetMaterialOutput" instruction
		if (BakedPropertyValue)
		{
			PropertyValue = BakedPropertyValue;
		}
		else if (Property == MP_FrontMaterial && SubstrateFrontMaterial)
		{
			PropertyValue = SubstrateFrontMaterial;
		}
		else if (Property == MP_ShadingModel && (!T.Params.bIsShadingModelFromMaterialExpression || T.PreviewInput.IsConnected()))
		{
			// Don't use shading model coming from expressions if the material states a shading model explicitly, intead of setting it "FromMaterialExpression".
			// Take the platform filtered set, not the declared one.
			PropertyValue = T.Emitter.ConstantInt(PlatformShadingModels.GetFirstShadingModel());
		}
		else if (PropertyValue)
		{
			// Case when the value to assigne to the material attribute is given.

			// If this property is the emissive color and we're previewing the material, apply gamma correction to the previewed value.
			if (Property == MP_EmissiveColor && T.PreviewInput.IsConnected())
			{
				if (MaterialTranslation::IsSubstrateData(PropertyValue->Type))
				{
					PropertyValue = MaterialTranslation::GetSubstrateTranslator().EmitPreviewColor(T.Emitter);
				}

				MIR::FValue* Zero = T.Emitter.ConstantZero(MIR::EScalarKind::Float);

				// Get preview expression back into gamma corrected space, as DrawTile does not do this adjustment.
				if (!T.Params.bPreviewLinear)
				{
					PropertyValue = T.Emitter.Pow(T.Emitter.Max(PropertyValue, Zero), T.Emitter.ConstantFloat(1.0f / 2.2f));
				}
				else
				{
					// Without the gamma math, nothing demotes a large world coordinate value to the float the output takes.
					PropertyValue = T.Emitter.CastToFloatKind(PropertyValue);
				}

				// Preview should display scalars as red, so if this is a scalar, create a vector padded with zeroes
				if (PropertyValue->Type.IsScalar())
				{
					PropertyValue = T.Emitter.Vector3(PropertyValue, Zero, Zero);
				}
				else if (T.Params.bPreviewLinear && PropertyValue->Type.IsVector(2))
				{
					PropertyValue = T.Emitter.Vector3(T.Emitter.Subscript(PropertyValue, 0), T.Emitter.Subscript(PropertyValue, 1), Zero);
				}
				else if (T.Params.bPreviewLinear && PropertyValue->Type.IsVector(4))
				{
					PropertyValue = T.Emitter.Swizzle(PropertyValue, MIR::FSwizzleMask::XYZ());
				}
			}
			else if (Property == MP_FrontMaterial)
			{
				// FrontMaterial must receive a SubstrateData value. Poison values already reported their error.
				if (!MaterialTranslation::IsSubstrateData(PropertyValue->Type) && !PropertyValue->Type.IsPoison())
				{
					PropertyValue = T.Emitter.Error(PropertyValue, TEXT("FrontMaterial must receive a SubstrateData value. Connect a Substrate BSDF node to this input."));
				}
			}
			else
			{
				// If a value is flowing in through the connection, cast it to this material attribute type and assign it.
				MIR::FType OutputArgType = MIR::FType::FromShaderType(InputDesc.Type);
				PropertyValue = T.Emitter.Cast(PropertyValue, OutputArgType);
			}
		}
		else if (Private::IsMaterialPropertyCustomizedUV(Property))
		{
			// To keep backwards compatibility with the old translator, a CustomUV attribute pin with no given value
			// does not default to (0,0) (as it should) but to the uncustomized texture coordinate. If we find a customized UV
			// attribute with no value, simply don't emit it entirely. This will default to the default texture coordinates.
			continue;
		}
		else if (bIsPropertyActive && (Property != MP_Normal || T.Emitter.GetBaseMaterial()->bTangentSpaceNormal) && InputDesc.bUseConstant && MaterialTranslation::IsValidPropertyForInlineConst(Property))
		{
			// If the input is marked to use a constant, assign this output to the specified constant value.
			// Exception: a world-space Normal (bTangentSpaceNormal == false) ignores the inline constant and
			// falls through to its default value (the vertex normal).

			// TWOSIDEDFOLIAGE_SUBSURFACECOLOR_HACK : mirror FColorMaterialInput::CompileWithDefault, where TwoSidedFoliage swaps the generic SubsurfaceColor default for black
			bool bIsGenericSubsurfaceColorDefault = false;
			if (Property == MP_SubsurfaceColor)
			{
				const FLinearColor ConstantColor = InputDesc.ConstantValue.AsLinearColor();
				bIsGenericSubsurfaceColorDefault = (FLinearColor(ConstantColor.R, ConstantColor.G, ConstantColor.B, 0.f) == FLinearColor(FMaterialAttributeDefinitions::GetDefaultValue(MP_SubsurfaceColor)));
			}

			PropertyValue = bIsGenericSubsurfaceColorDefault ? T.Emitter.SubsurfaceColorDefault() : T.Emitter.ConstantFromShaderValue(InputDesc.ConstantValue);
		}
		else
		{
			// Otherwise, fallback to assigning this material output to its default value.
			PropertyValue = T.Emitter.Subscript(T.DefaultMaterialAggregate, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
		}
		
		// Quit if some error occurred in the operations above.
		if (T.Frontend.HasErrors())
		{
			return false;
		}

		// The value being set to this material output is now valid.
		check(PropertyValue);

		// Add support for lerp to selection color for PC development builds. Like the legacy proxies, bakes leave it out.
		if (Property == MP_EmissiveColor &&
			!BakedPropertyValue &&
			T.Params.MaterialDomain != MD_Volume &&
			MaterialTranslation::IsDevelopmentFeatureEnabled(NAME_SelectionColor, T.Params.ShaderPlatform, T.Params.MaterialInterface->GetMaterial()))
		{
			MIR::FValue* SelectionColor = T.Emitter.NamedPrimitiveUniform(NAME_SelectionColor, T.Emitter.ConstantFloat4(UE::Math::TVector4<float>{ 0.f, 0.f, 0.f, 0.f }));
			PropertyValue = T.Emitter.Lerp(PropertyValue, T.Emitter.Swizzle(SelectionColor, MIR::FSwizzleMask::XYZ()), T.Emitter.Subscript(SelectionColor, 3));
		}
		// Append refraction depth bias to refraction for translucent and single layer water materials
		else if (Property == MP_Refraction && (IsTranslucentBlendMode(T.Params.BlendMode) || PlatformShadingModels.HasShadingModel(MSM_SingleLayerWater)))
		{
			MIR::FValueRef RefractionDepthBias = T.Emitter.NamedPrimitiveUniform(FName(TEXT("RefractionDepthBias")), T.Emitter.ConstantFloat(T.Emitter.GetBaseMaterial()->RefractionDepthBias));
			PropertyValue = T.Emitter.Vector3(T.Emitter.CastToFloat(PropertyValue, 2), RefractionDepthBias);
		}
		// Non-distortion blend modes don't consume refraction.
		else if (Property == MP_Refraction)
		{
			PropertyValue = T.Emitter.ConstantFloat3({ 0.0f, 0.0f, 0.0f });
		}
		// Pack SubsurfaceColor (float3) with SubsurfaceProfile ID (float1) into float4.
		else if (Property == MP_SubsurfaceColor)
		{
			const bool bCompilesSubsurface = T.Params.MaterialDomain == MD_Volume
				|| (T.Params.MaterialDomain == MD_Surface && IsSubsurfaceShadingModel(PlatformShadingModels));
			if (bCompilesSubsurface)
			{
				MIR::FValueRef ColorRGB = T.Emitter.Swizzle(PropertyValue, MIR::FSwizzleMask::XYZ());
				MIR::FValueRef ProfileParam = T.Emitter.CastToFloat(T.Emitter.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), T.Emitter.ConstantFloat(1.0f)), 1);
				PropertyValue = T.Emitter.Vector4(ColorRGB, ProfileParam);
			}
			else
			{
				PropertyValue = T.Emitter.ConstantFloat4(UE::Math::TVector4<float>{ 0.0f, 0.0f, 0.0f, 0.0f });
			}
		}
		
		// Quit if some error occurred in the operations above.
		if (T.Frontend.HasErrors())
		{
			return false;
		}

		// Emit the SetMaterialProperty instruction
		MIR::FValue* OutputArg = T.Emitter.SetMaterialOutput(Property, PropertyValue);

		// Finally, push this connection insight.  Record it against OutputArg (not PropertyValue), which is the
		// output after StageSwitch peeling was applied (pixel or vertex specific output).  This is the value
		// that entry point precision analysis actually occurs on, while the original StageSwitch never gets
		// precision markup set on it.  As above, the consumer is the material output, so no consumer value is
		// available as a precision fallback.
		T.Frontend.OnConnection(T.Params.MaterialInterface->GetMaterial(), (int32)Property, InputDesc.Input->Expression, InputDesc.Input->OutputIndex, OutputArg, /*ConsumerValue*/ nullptr);
	}

	if (MaterialAttributesValue)
	{
		EmitMaterialAttributesCustomOutputs(T, MaterialAttributesValue);
	}

	return !T.Frontend.HasErrors();
}

// Builds the IR graph implementing the material: crawls its expression graph from the material outputs, calling Build()
// on each expression, then emits the material outputs. Returns whether the module is still valid.
static bool BuildMaterialModule(Private::FTranslation& T)
{
	// The layers expression builds the layer and blend functions without function call expressions of its own, so the
	// call expressions nested in those functions are refreshed here.
	Private::UpdateMaterialLayerFunctions(T.Params);

	if (!Private::CanInitializeEmitter(T))
	{
		return false;
	}

	T.Emitter.Initialize(T.Params, T.BuildUserData);

	FMemMark MemMark { FMemStack::Get() };
	T.Graph.Emplace(T.Emitter, T.Frontend, T.Params.bBreakLoopsPerOutput, static_cast<bool>(T.Params.MaterialInterface->GetMaterial()->bUseMaterialAttributes));
	T.Emitter.SetGraph(&T.Graph.GetValue());
	ON_SCOPE_EXIT
	{
		T.Frontend.SetCurrentSource(nullptr);
		T.Emitter.SetGraph(nullptr);
	};

	Private::InitializeBuild(T);
	MaterialTranslation::GetSubstrateTranslator().Initialize(T.Emitter, T.Params);

	if (!BuildMaterialExpressionsToIRGraph(T))
	{
		return false;
	}

	if (!Private::CheckMaterialLayerPaletteBuilt(T))
	{
		return false;
	}

	return EmitSetMaterialPropertyInstructions(T);
}

// Returns "{ProjectSavedDir}/Materials/{BaseName}_{material name}_{object path hash}_{shader platform}_{quality level}{Extension}".
// Translations of different materials, platforms or quality levels each get their own file. The name is cut to a
// length that keeps the file name within file system limits, and the hash keeps apart materials that share a name.
static FString GetDebugDumpFilePath(const Private::FTranslation& T, const TCHAR* BaseName, const TCHAR* Extension)
{
	const int32 MaxMaterialNameLength = 96;
	const UMaterialInterface* MaterialInterface = T.Params.MaterialInterface;

	const FString FileName = FString::Printf(TEXT("%s_%s_%08X_%s_%s%s"),
		BaseName,
		*FPaths::MakeValidFileName(MaterialInterface->GetName().Left(MaxMaterialNameLength), TEXT('_')),
		GetTypeHash(MaterialInterface->GetPathName()),
		*FDataDrivenShaderPlatformInfo::GetName(T.Params.ShaderPlatform).ToString(),
		*LexToString(T.Params.QualityLevel),
		Extension);
	return FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Materials"), FileName);
}

static TAutoConsoleVariable<bool> CVarMaterialIREnableDumpIRGraph(
	TEXT("r.Material.Translator.EnableDumpIRGraph"),
	false,
	TEXT("If true, the material IR translator emits a self-contained interactive HTML use-graph ")
	TEXT("visualization to '{SavedDir}/Materials/IRDumpUseGraph_{material name}_{object path hash}_{shader platform}_{quality level}.html' every time a material is built."),
	ECVF_RenderThreadSafe);

// Reports an error on the source that emitted Value. The frontend dedups it, as outputs shared by several entry points
// are checked once per entry point.
static void ReportError(Private::FTranslation& T, const MIR::FValue* Value, FString Message)
{
	T.Frontend.AddError(T.Frontend.FindSource(Value), Message);
}

// Validates a root output of the entry point with given index and records the value of the material property it sets.
static void CheckRootOutput(Private::FTranslation& T, MIR::FRootOutput* SetMaterialOutput, int32 CurrentEntryPointIndex)
{
	const FMaterialOutputInfo* OutputInfo = MaterialTranslation::FindOutputInfo(*T.Module, SetMaterialOutput);
	if (!OutputInfo)
	{
		return;
	}

	// Normal output cannot read the pixel normal.
	if (OutputInfo->Property == EMaterialProperty::MP_Normal && SetMaterialOutput->Arg &&
		SetMaterialOutput->Arg->HasAccumulatedGraphProperties(MIR::EGraphProperties::ReadsPixelNormal, CurrentEntryPointIndex))
	{
		ReportError(T, SetMaterialOutput->Arg, TEXT("Normal depends on, or is evaluated together with, a value that reads the PixelNormal, which is only available after the Normal is applied."));
		return;
	}

	// Register the material output argument into the module. This "declares" the final output value of a material property.
	if (OutputInfo->Property < MP_MaterialAttributes)
	{
		T.ModuleData.PropertyValues[OutputInfo->Property] = SetMaterialOutput->Arg;
	}
}

// Validates the root outputs of every entry point. The order decides which entry point's value of a property shared by
// several is recorded: the pixel stage one wins over the compute stage one, as in the analysis order.
static void CheckRootOutputs(Private::FTranslation& T)
{
	TArray<int32, TInlineAllocator<8>> SortedEntryPointIndices;
	for (int32 EntryPointIndex = 0; EntryPointIndex < T.Module->GetNumEntryPoints(); ++EntryPointIndex)
	{
		SortedEntryPointIndices.Add(EntryPointIndex);
	}
	Algo::StableSort(SortedEntryPointIndices, [&T](int32 A, int32 B)
	{
		return T.Module->GetEntryPoint(A).Stage > T.Module->GetEntryPoint(B).Stage;
	});

	for (int32 EntryPointIndex : SortedEntryPointIndices)
	{
		for (MIR::FInstruction* Output : T.Module->GetEntryPoint(EntryPointIndex).Outputs)
		{
			if (MIR::FRootOutput* RootOutput = MIR::As<MIR::FRootOutput>(Output))
			{
				CheckRootOutput(T, RootOutput, EntryPointIndex);
			}
		}
	}
}

static void ValidateEnvironmentDefines(Private::FTranslation& T)
{
	// Match various defines against the material configuration
	if (T.ModuleData.EnvironmentDefines.Contains(TEXT("MIR.SceneDepth")))
	{
		T.ModuleData.bUsesSceneDepth = true;

		if (T.Params.MaterialDomain != MD_PostProcess && !IsTranslucentBlendMode(T.Params.BlendMode))
		{
			T.Frontend.AddError(nullptr, TEXT("Only transparent or postprocess materials can read from scene depth."));
		}
	}

	// Remove all environment defines that have the "MIR." prefix as they are not meant to propagate into the set of compiler environment defines.
	TCHAR DefineMIRPrefix[5] = {};
	for (auto Iter = T.ModuleData.EnvironmentDefines.CreateIterator(); Iter; ++Iter)
	{
		Iter->ToStringTruncate(DefineMIRPrefix, UE_ARRAY_COUNT(DefineMIRPrefix));
		if (FCString::Strncmp(DefineMIRPrefix, TEXT("MIR."), UE_ARRAY_COUNT(DefineMIRPrefix)) == 0)
		{
			Iter.RemoveCurrent();
		}
	}
}

// Returns whether a material property (e.g. MP_BaseColor) has a value assigned that isn't a constant zero.
// Used to determine if a property is being used.
static bool MaterialPropertyHasNonZeroValue(Private::FTranslation& T, EMaterialProperty InProperty)
{
	const MIR::FValue* Value = T.ModuleData.PropertyValues[InProperty];
	return Value && !Value->AreAllExactlyZero();
}

// Fills in the compilation output that downstream systems (shader compiler, renderer) depend on.
static void FinishSetupMaterialCompilationOutput(Private::FTranslation& T, const MIR::FModuleAnalysisResult& Result)
{
	FMaterialCompilationOutput& CompilationOutput = T.ModuleData.CompilationOutput;

	MaterialTranslation::RegisterMaterialParameterCollections(*T.Module);

	// NumUsedUVScalars
	const int32 NumInterpolatedTexCoords = 32 - static_cast<int32>(FMath::CountLeadingZeros(T.ModuleData.InterpolatedTexCoordsMask));
	CompilationOutput.NumUsedUVScalars = NumInterpolatedTexCoords * FMaterialIRToHLSLTranslation::NumVertexInterpolatorSlotsPerPage;

	CompilationOutput.NumUsedCustomInterpolatorScalars = Result.NumUsedVertexInterpolatorScalars;

	// Decal response DBuffer samples, one per enabled response channel.
	int32 NumDecalResponseChannels = 0;
	if (UMaterial const* ResponseMaterial = T.Params.MaterialInterface->GetMaterial())
	{
		switch ((EMaterialDecalResponse)ResponseMaterial->GetMaterialDecalResponse())
		{
			case MDR_None:			NumDecalResponseChannels = 0; break;
			case MDR_Color:			NumDecalResponseChannels = 1; break;
			case MDR_Normal:		NumDecalResponseChannels = 1; break;
			case MDR_Roughness:		NumDecalResponseChannels = 1; break;
			case MDR_ColorNormal:		NumDecalResponseChannels = 2; break;
			case MDR_ColorRoughness:	NumDecalResponseChannels = 2; break;
			case MDR_NormalRoughness:	NumDecalResponseChannels = 2; break;
			case MDR_ColorNormalRoughness:	NumDecalResponseChannels = 3; break;
			case MDR_MAX:			break;
		}
	}

	// EstimatedNumTextureSamplesVS/PS are uint16 so clamp for pathological case.
	CompilationOutput.EstimatedNumTextureSamplesVS = (uint16)FMath::Clamp(Result.EstimatedTextureSamples[MIR::Stage_Vertex], 0, (int32)MAX_uint16);
	CompilationOutput.EstimatedNumTextureSamplesPS = (uint16)FMath::Clamp(Result.EstimatedTextureSamples[MIR::Stage_Pixel] + NumDecalResponseChannels, 0, (int32)MAX_uint16);

	// Simple on/off flags depending on whether a non-default value is set to some material property
	CompilationOutput.bUsesWorldPositionOffset  = MaterialPropertyHasNonZeroValue(T, MP_WorldPositionOffset);
	CompilationOutput.bUsesAnisotropy           = MaterialPropertyHasNonZeroValue(T, MP_Anisotropy);
	CompilationOutput.bUsesOpacityMask          = T.ModuleData.IsMaterialPropertyUsed(MP_OpacityMask);
	CompilationOutput.bUsesOpacity              = T.ModuleData.IsMaterialPropertyUsed(MP_Opacity);

	// Pixel depth offset is additionally disabled per platform (usually mobile) and per material resource (for material baking export proxies).
	const bool bPixelDepthOffsetAllowed = AllowPixelDepthOffset(T.Params.ShaderPlatform) && T.Params.bAllowPixelDepthOffset;
	CompilationOutput.bUsesPixelDepthOffset = bPixelDepthOffsetAllowed && MaterialPropertyHasNonZeroValue(T, MP_PixelDepthOffset);

	MaterialTranslation::GetSubstrateTranslator().UpdateAnisotropy(T.BuildUserData, CompilationOutput.bUsesAnisotropy);

	// Check if displacement is actually used (disable if it was left at the default, out-of-range negative sentinel).
	// An unconnected pin resolves to the negative sentinel emitted by EmitMaterialAttributeDefaultValue, while any
	// authored value is non-negative (in [0,1]) or a dynamic expression.
	const MIR::FValue* DisplacementValue = T.ModuleData.PropertyValues[MP_Displacement];
	const bool bDisplacementConnected = DisplacementValue && !DisplacementValue->AreAllNegative();
	CompilationOutput.bUsesDisplacement 	 |= DoesPlatformSupportNanite(T.Params.ShaderPlatform) && T.Params.MaterialInterface->IsTessellationEnabled() && bDisplacementConnected;
	CompilationOutput.bModifiesMeshPosition  |= CompilationOutput.bUsesPixelDepthOffset || CompilationOutput.bUsesWorldPositionOffset || CompilationOutput.bUsesDisplacement;

	// Custom outputs that the renderer must know about, whether a node or the material attributes set them.
	for (const FMaterialCustomOutputGroup& Group : MaterialTranslation::GetCustomOutputGroups(*T.Module))
	{
		if (Group.NumEmittedOutputs > 0)
		{
			CompilationOutput.bModifiesMeshPosition        |= Group.Name == TEXTVIEW("FirstPersonOutput");
			CompilationOutput.bUsesTemporalResponsiveness  |= Group.Name == TEXTVIEW("TemporalResponsivenessOutput");
			CompilationOutput.bUsesMotionVectorWorldOffset |= Group.Name == TEXTVIEW("MotionVectorWorldOffsetOutput");
		}
	}

	// A material is atlas-compatible if it doesn't sample vertex position, scene depth, scene textures, or manipulate UVs, OR if the artist forced compatibility.
	UMaterial const* const BaseMaterial = T.Params.MaterialInterface->GetMaterial();
	const bool bForceAtlasCompatible = BaseMaterial && BaseMaterial->bForceCompatibleWithLightFunctionAtlas;
	CompilationOutput.bIsLightFunctionAtlasCompatible = (!T.ModuleData.bUsesVertexPosition && !T.ModuleData.bUsesSceneDepth && !CompilationOutput.bNeedsSceneTextures && !T.ModuleData.bPotentiallyManipulateTexCoords) || bForceAtlasCompatible;

	// Run a final material compilation output validation and report any error reported.
	TArray<FString> ValidationErrors;
	MaterialTranslation::FinalCompileValidation(
		T.Params.MaterialInterface->GetBaseMaterial(),
		CompilationOutput,
		T.ModuleData.ShadingModelsFromCompilation,
		T.Params.BlendMode,
		T.Params.MaterialInterface->GetTranslucencyLightingMode(),
		T.ModuleData.IsMaterialPropertyUsed(MP_FrontMaterial),
		T.Params.ShaderPlatform,
		ValidationErrors);

	for (const FString& ValidationError : ValidationErrors)
	{
		T.Frontend.AddError(nullptr, ValidationError);
	}
}

// Completes the module with the material data derived from the analysis.
static bool CompleteMaterialData(Private::FTranslation& T, const MIR::FModuleAnalysisResult& Result)
{

	T.ModuleData.CompilationOutput.bUsesVertexInterpolator |= Result.bUsesVertexInterpolator;
	T.ModuleData.CompilationOutput.NumHalfPrecisionMathComponents = Result.NumHalfPrecisionMathComponents;
	T.ModuleData.CompilationOutput.NumFullPrecisionMathComponents = Result.NumFullPrecisionMathComponents;

	// With precision analysis done, update bIsHalf from each producing value's Analysis_Half flag,
	// so the graph editor can color half-precision wires, and bInLoop from its scopes.
	T.Frontend.FinalizeConnectionInsights();

	// If the material isn't preview and doesn't use expression shading models, or they aren't valid, initialize the shading models to the ones from the material.
	if (T.Params.PreviewExpression || !T.Params.bIsShadingModelFromMaterialExpression || !T.ModuleData.ShadingModelsFromCompilation.IsValid())
	{
		T.ModuleData.ShadingModelsFromCompilation = T.Params.GetPlatformShadingModels();
	}

	// Check the number of post process input is not too large
	int32 NumPostProcessInputs = T.ModuleData.CompilationOutput.GetNumPostProcessInputsUsed();
	if (NumPostProcessInputs > UE::Materials::MaxPostProcessMaterialInputs)
	{
		T.Frontend.AddError(nullptr, FString::Printf(TEXT("Maximum Scene Texture post process inputs exceeded (%d > %d), between SceneTexture nodes with PostProcessInputs or UserSceneTexture nodes."), NumPostProcessInputs, UE::Materials::MaxPostProcessMaterialInputs));
	}

	// Generate specific code and define.
	MaterialTranslation::GetSubstrateTranslator().GenerateOutputAndDefines(*T.Module, T.BuildUserData, T.Params);

	// Validate environment defines
	ValidateEnvironmentDefines(T);

	// If the layers expression resolved an instance override during Build, leave it to be fed back to the material resource.
	if (const FMaterialLayersFunctions* InstancedLayers = T.BuildUserData.Get<FMaterialLayersFunctions>())
	{
		T.Feedback.InstancedLayers = *InstancedLayers;
	}

	// Complete the setup of the MaterialCompilationOutput instance
	FinishSetupMaterialCompilationOutput(T, Result);

	return !T.Frontend.HasErrors();
}

// Records the preshader buffer layout in the compilation output.
static void RecordPreshaderLayout(Private::FTranslation& T, const MIR::FModuleAnalysisResult& Result)
{
	FMaterialCompilationOutput& CompilationOutput = T.ModuleData.CompilationOutput;
	const MIR::FUniformTableId UniformTableId = T.ModuleData.GetRootUniformTableData().Sources.Table;

	// VS-frequency preshader outputs are allocated first, so the compact VS buffer is a prefix of the PreshaderBuffer.
	CompilationOutput.UniformTable.CompactUniformsVS.Empty();
	if (UseMaterialVSUniformBuffer())
	{
		CompilationOutput.UniformTable.CompactUniformsVS.AddDefaulted_GetRef().UniformPreshaderBufferSize = T.Module->GetUniformTable(UniformTableId).NumVertexStageFloat4s;
	}

	// Counted by the preshader fixup and not recomputable later, so it has to be carried in the compilation output.
	const int32 NumPreshaderOutputs = Result.UniformTables[UniformTableId.Index].NumPreshaderOutputs;
	check(NumPreshaderOutputs <= (int32)MAX_uint16);
	CompilationOutput.NumPreshaderOutputs = (uint16)NumPreshaderOutputs;
}

// Appends the caption of Expression, or its class name when it has none, followed by its class name and address.
// Example: "Multiply" MaterialExpressionMultiply "0x00007FFEDEADBEEF"
static void AppendExpressionDescription(const UMaterialExpression* Expression, FString& Out)
{
	Out.Append(TEXT("\""));
	TArray<FString> Captions;
	Expression->GetCaption(Captions);
	if (Captions.IsEmpty())
	{
		Out.Append(Expression->GetClass()->GetName());
	}
	else
	{
		Out.Append(FString::Join(Captions, TEXT(" ")));
	}
	Out.Append(TEXT("\" "));
	Out.Append(Expression->GetClass()->GetName());
	Out.Appendf(TEXT(" \"0x%p\"\n"), Expression);
}

// Describes the origin of values for the IR dump (see MIR::DebugDumpIR): the originating expression, or a placeholder
// for translator-synthesized values, then a bulleted context chain from the material down the subgraph scopes.
static FString DescribeValueOrigin(const FMaterialInsights::FValueOriginInsight& Origin, FStringView MaterialName)
{
	FString Out;
	if (Origin.OriginExpression)
	{
		AppendExpressionDescription(Origin.OriginExpression, Out);
	}
	else
	{
		Out.Append(TEXT("<builder-internal>\n"));
	}

	Out.Appendf(TEXT("     | %.*s\n"), MaterialName.Len(), MaterialName.GetData());
	for (const FMaterialInsights::FValueContextInsight* Context = Origin.Context; Context; Context = Context->Parent)
	{
		Out.Append(TEXT("     | "));
		if (Context->SubgraphExpression)
		{
			// The scopes an expression nests in its own, such as the layers and blends of a layer stack, share its
			// expression, so they are told apart by their label.
			if (Context->ScopeIndex != 0)
			{
				Out.Appendf(TEXT("\"%s\" in "), *Context->ScopeName.ToString());
			}
			AppendExpressionDescription(Context->SubgraphExpression, Out);
		}
		else if (!Context->ScopeName.IsNone())
		{
			// A scope the translator declares, such as a layer of a material layer palette, has no expression declaring it.
			Out.Appendf(TEXT("\"%s\"\n"), *Context->ScopeName.ToString());
		}
		else
		{
			Out.Append(TEXT("<null>\n"));
		}
	}
	return Out;
}

static TAutoConsoleVariable<int32> CVarMaterialIRDebugDumpLevel(
	TEXT("r.Material.Translator.DebugDump"),
	0,
	TEXT("Whether the material translator should dump debug information about the translated module IR.\n")
	TEXT("0 (Default): No debug dump generated.\n")
	TEXT("1: Dump the material IR instructions to a human-readable textual representation (to '{SavedDir}/Materials/IRDump_{material name}_{object path hash}_{shader platform}_{quality level}.txt').\n"),
	ECVF_RenderThreadSafe);

static void GenerateDebugInsights(Private::FTranslation& T, const MIR::FModuleAnalysisResult& Result)
{
	if (!T.Params.TargetInsights)
	{
		return;
	}

	// Dump the module IR to string and store it inside the material insights.
	const FString MaterialName = T.Params.MaterialInterface->GetFullName();
	TMap<const FMaterialInsights::FValueOriginInsight*, FString> OriginDescriptions;
	TMultiMap<const MIR::FValue*, FStringView> ValueOrigins;
	for (const TPair<const MIR::FValue*, const FMaterialInsights::FValueOriginInsight*>& ValueOrigin : T.Params.TargetInsights->ValueOriginInsights)
	{
		FString* Description = OriginDescriptions.Find(ValueOrigin.Value);
		if (!Description)
		{
			Description = &OriginDescriptions.Add(ValueOrigin.Value, DescribeValueOrigin(*ValueOrigin.Value, MaterialName));
		}
		ValueOrigins.Add(ValueOrigin.Key, *Description);
	}

	T.Params.TargetInsights->IRString = MIR::DebugDumpIR(MaterialName, *T.Module, &Result, &ValueOrigins, &T.Frontend);

	// Dump the requested debugging information
	if (CVarMaterialIRDebugDumpLevel.GetValueOnAnyThread() >= 1)
	{
		FFileHelper::SaveStringToFile(T.Params.TargetInsights->IRString, *GetDebugDumpFilePath(T, TEXT("IRDump"), TEXT(".txt")));
	}
}

MIR::FModuleAnalysisParams Private::MakeModuleAnalysisParams(Private::FTranslation& T)
{
	return {
		.Module = T.Module,
		.Frontend = &T.Frontend,
		.BuildUserData = &T.BuildUserData,
		.NumVertexInterpolatorSlotsPerPage = FMaterialIRToHLSLTranslation::NumVertexInterpolatorSlotsPerPage,
		.MaxNumVertexInterpolatorPages = FMaterialIRToHLSLTranslation::MaxNumVertexInterpolatorPages,
		.MaxLoopIterations = (int32)FShaderPlatformConfig::GetMaxMaterialLoopIterations(T.Params.ShaderPlatform),
	};
}

// Analyzes the IR graph built for the material with the MIR module analyzer, and completes the module with the material
// data derived from it: the compilation output, the environment defines and the per entry point ordered instruction
// lists a backend can lower. Returns whether the module is still valid.
static bool AnalyzeMaterialModule(Private::FTranslation& T)
{
	FMemMark MemMark { FMemStack::Get() };
	const MIR::FModuleAnalysisParams AnalysisParams = Private::MakeModuleAnalysisParams(T);

	MIR::FModuleAnalysisResult Result;
	const bool bAnalyzed = MIR::AnalyzeModule(AnalysisParams, Result);
	if (bAnalyzed)
	{
		MaterialTranslation::RegisterMaterialUniforms(*T.Module, Result, T.Frontend);
	}
	Private::CheckMaterialLayerPalette(T, bAnalyzed);
	if (!bAnalyzed)
	{
		return false;
	}

	CheckRootOutputs(T);
	if (T.Frontend.HasErrors())
	{
		return false;
	}

	if (!CompleteMaterialData(T, Result))
	{
		return false;
	}

	RecordPreshaderLayout(T, Result);
	GenerateDebugInsights(T, Result);
	return true;
}

// Appends a "Called from: outer -> ... -> inner" trail tracing Subgraph back to root.
static void AppendSubgraphCallstack(const FMaterialSubgraphContext* Subgraph, FString& OutString)
{
	if (!Subgraph || !Private::IsSubgraphCall(*Subgraph))
	{
		return;
	}
	OutString.Append(TEXT("\n  Called from: "));
	OutString.Append(Private::FormatSubgraphCallChain(Subgraph));
}

// Formats a module error for presentation, prefixing the class of the source expression and appending the subgraph
// callstack it was built in. Also returns the source expression, if any.
static FString FormatMaterialError(const FMaterialFrontend::FError& Error, UMaterialExpression*& OutExpression)
{
	const FMaterialValueSource* Source = Error.Source;
	OutExpression = Source ? Source->Expression : nullptr;

	FString Message = Error.Message;

	// Prepend a "(Node Type)" hint when the source expression is known. ChopCount strips the
	// "MaterialExpression" prefix so the displayed name is the short, user-recognizable class name.
	if (OutExpression)
	{
		const int32 ChopCount = FCString::Strlen(TEXT("MaterialExpression"));
		const FString& ClassName = OutExpression->GetClass()->GetName();
		Message = FString::Printf(TEXT("(Node %s) %s"), *ClassName + ChopCount, *Message);
	}

	// Append the subgraph callstack when the source isn't at root, so users can navigate from the
	// reported error to the outermost function/layer call that led to it.
	AppendSubgraphCallstack(Source ? Source->Subgraph : nullptr, Message);
	return Message;
}

TArray<Private::FTranslationError> Private::FormatModuleErrors(const FMaterialFrontend& Frontend)
{
	struct FFormattedError : Private::FTranslationError
	{
		uint32 ReportIndex;
	};

	TArray<FFormattedError> FormattedErrors;
	FormattedErrors.Reserve(Frontend.GetErrors().Num());
	for (const FMaterialFrontend::FError& Error : Frontend.GetErrors())
	{
		FFormattedError& Formatted = FormattedErrors.AddDefaulted_GetRef();
		Formatted.Message = FormatMaterialError(Error, Formatted.Expression);
		Formatted.ReportIndex = Error.ReportIndex;
	}

	// Order diagnostics by report index, then by case-sensitive message text.
	FormattedErrors.StableSort([](const FFormattedError& A, const FFormattedError& B)
	{
		return A.ReportIndex != B.ReportIndex ? A.ReportIndex < B.ReportIndex : A.Message.Compare(B.Message, ESearchCase::CaseSensitive) < 0;
	});

	TArray<Private::FTranslationError> Errors;
	Errors.Reserve(FormattedErrors.Num());
	for (FFormattedError& Formatted : FormattedErrors)
	{
		Errors.Emplace(MoveTemp(Formatted));
	}
	return Errors;
}

void Private::PublishTranslationFeedback(Private::FTranslationFeedback&& Feedback, const FMaterialModuleParams& Params, TArray<FString>* OutCompileErrors, TArray<TObjectPtr<UMaterialExpression>>* OutErrorExpressions)
{
	for (Private::FTranslationError& Error : Feedback.Errors)
	{
		// The material editor shows it on the node, as the legacy translator does.
		if (Error.Expression)
		{
			Error.Expression->LastErrorText = Error.Message;
		}
		if (OutErrorExpressions)
		{
			OutErrorExpressions->Push(Error.Expression);
		}
		if (OutCompileErrors)
		{
			OutCompileErrors->Push(MoveTemp(Error.Message));
		}
	}

	// The editor topology widget displays the instanced layer stack from the material resource.
	if (Feedback.InstancedLayers)
	{
		if (FMaterialResource* Resource = Params.MaterialInterface->GetMaterialResource(Params.ShaderPlatform))
		{
			Resource->FeedbackMaterialLayersInstancedGraphFromCompilation(&*Feedback.InstancedLayers);
		}
	}
}

// Appends a block comment to the generated HLSL encoding uniform buffer slot assignments, so they are visible when inspecting shaders in a debugger.
static void EmitDebugInfoComment(const FMaterialInsights& Insights, FString& ShaderCode)
{
	ShaderCode.Append("\n/* INSIGHTS\n");
	ShaderCode.Append("Uniform Buffer Content:\n");

	// Still close the block comment before returning even when there are no entries.
	if (Insights.UniformParameterAllocationInsights.IsEmpty())
	{
		ShaderCode.Append(TEXT("\tNo uniform parameters used by the material\n"));
		ShaderCode.Append("*/\n");
		return;
	}

	// Emit slot index, component swizzle, and parameter name for each allocated uniform so the reader can trace preshader buffer assignments.
	for (const FMaterialInsights::FUniformParameterAllocationInsight& ParamInsight : Insights.UniformParameterAllocationInsights)
	{
		ShaderCode.Appendf(TEXT(" - UniformBuffer[%d]."), ParamInsight.BufferSlotIndex);

		if (ParamInsight.ComponentType == FMaterialInsights::FUniformBufferSlotComponentType::CT_Bool)
		{
			ShaderCode.AppendChar(TEXT("xyzw")[ParamInsight.BufferSlotOffset]);
			ShaderCode.Appendf(TEXT(" (bit %d) = %s\n"), ParamInsight.BitOffset, *ParamInsight.ParameterName.ToString());
		}
		else
		{
			for (uint32 i = 0; i < ParamInsight.ComponentsCount; ++i)
			{
				check(ParamInsight.BufferSlotOffset + i < 4);
				ShaderCode.AppendChar(TEXT("xyzw")[ParamInsight.BufferSlotOffset + i]);
			}
			ShaderCode.Appendf(TEXT(" = %s."), *ParamInsight.ParameterName.ToString());
			for (uint32 i = 0; i < ParamInsight.ComponentsCount; ++i)
			{
				check(i < 4);
				ShaderCode.AppendChar(TEXT("xyzw")[i]);
			}
			ShaderCode.AppendChar('\n');
		}
	}

	ShaderCode.Append("*/\n");
}

// Ends a translation that stopped before completing. A cancelled one leaves nothing to publish: its errors are those found
// so far, and its layer stack may not be the one a complete translation builds.
static EMaterialTranslationResult EndStoppedTranslation(Private::FTranslation& T)
{
	if (T.IsCancelled())
	{
		T.Feedback = {};
		return EMaterialTranslationResult::Cancelled;
	}

	T.Feedback.Errors = Private::FormatModuleErrors(T.Frontend);
	return EMaterialTranslationResult::Failed;
}

// The pipeline: builds the module of the material, then analyzes it. The errors of a failure and the instanced layer
// stack are left in T.Feedback, not written to the objects they are for.
static EMaterialTranslationResult BuildAndAnalyzeMaterialModule(Private::FTranslation& T, FMaterialCompilationOutput& OutCompilationOutput)
{
	// A step that completes is asked for a cancel too: one that arrives after the last drain of the expression stack
	// leaves no error.
	if (!BuildMaterialModule(T) || T.IsCancelled())
	{
		return EndStoppedTranslation(T);
	}

	// The graph is now complete enough to visualize, whether the analysis below succeeds or fails.
	ON_SCOPE_EXIT
	{
		if (CVarMaterialIREnableDumpIRGraph.GetValueOnAnyThread())
		{
			MIR::DebugDumpIRUseGraph(T.Params.MaterialInterface->GetFullName(), *T.Module, GetDebugDumpFilePath(T, TEXT("IRDumpUseGraph"), TEXT(".html")), &T.Frontend);
		}
	};

	if (!AnalyzeMaterialModule(T) || T.IsCancelled())
	{
		return EndStoppedTranslation(T);
	}

	// Record virtual texture feedback and lookup counts from the analyzed graph.
	MaterialTranslation::GetTextureKindTranslator().PostAnalyze(*T.Module);

	OutCompilationOutput = T.ModuleData.CompilationOutput;
	return EMaterialTranslationResult::Succeeded;
}


bool BuildMaterialToMIR(const FTranslateMaterialParams& Params, MIR::FModule& OutModule)
{
	OutModule.Empty();
	if (!Params.Material || !Params.StaticParameters || !Params.Material->GetMaterialInterface() || !Params.Material->GetMaterialInterface()->GetMaterial())
	{
		return false;
	}

	Private::FTranslation T{ MakeMaterialModuleParams(Params), OutModule };
	T.CancellationToken = Params.CancellationToken;
	return BuildMaterialModule(T) && !T.IsCancelled();
}

bool BuildMaterialModule(UMaterialInterface& Material, EShaderPlatform ShaderPlatform, MIR::FModule& OutModule, bool bForceRecompileIfMissing)
{
	FMaterialResource* MaterialResource = Material.GetMaterialResource(ShaderPlatform);
	if (!MaterialResource && bForceRecompileIfMissing)
	{
		Material.ForceRecompileForRendering();
		MaterialResource = Material.GetMaterialResource(ShaderPlatform);
	}
	if (!MaterialResource)
	{
		return false;
	}

	FStaticParameterSet StaticParameters;
	MaterialResource->GetStaticParameterSet(StaticParameters);

	FTranslateMaterialParams Params;
	Params.Material = MaterialResource;
	Params.FeatureLevel = MaterialResource->GetFeatureLevel();
	Params.QualityLevel = MaterialResource->GetQualityLevel();
	Params.StaticParameters = &StaticParameters;
	if (!BuildMaterialToMIR(Params, OutModule))
	{
		return false;
	}

	// A material instance without static-parameter overrides shares its parent's FMaterialResource;
	// bind ModuleData.MaterialInterface to the requested instance so runtime parameter overrides resolve against it.
	FMaterialModuleData::Get(OutModule).MaterialInterface = &Material;
	return true;
}

EMaterialTranslationResult TranslateMaterialToMIR(const FTranslateMaterialParams& Params, MIR::FModule& OutModule, FMaterialCompilationOutput& OutCompilationOutput)
{
	if (Params.OutCompileErrors) { Params.OutCompileErrors->Empty(); }
	if (Params.OutErrorExpressions) { Params.OutErrorExpressions->Empty(); }

	OutModule.Empty();
	Private::FTranslation T{ MakeMaterialModuleParams(Params), OutModule };
	T.CancellationToken = Params.CancellationToken;

	const EMaterialTranslationResult Result = BuildAndAnalyzeMaterialModule(T, OutCompilationOutput);
	Private::PublishTranslationFeedback(MoveTemp(T.Feedback), T.Params, Params.OutCompileErrors, Params.OutErrorExpressions);
	return Result;
}

// Drives the MIR translation path: builds the MIR module, lowers it to HLSL snippets,
// resolves them into the material template, and registers the result for shader compilation.

void Private::UpdateMaterialLayerFunctions(const FMaterialModuleParams& Params)
{
	// The stack the layers expression builds is the override of the static parameter set, else its defaults, which the
	// cached expression data of the material holds.
	FMaterialLayersFunctions OverrideLayers;
	TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> Layers;
	TConstArrayView<TObjectPtr<UMaterialFunctionInterface>> Blends;
	TConstArrayView<bool> LayerStates;
	if (Params.StaticParameters && Params.StaticParameters->GetMaterialLayers(OverrideLayers))
	{
		Layers = OverrideLayers.Layers;
		Blends = OverrideLayers.Blends;
		LayerStates = OverrideLayers.EditorOnly.LayerStates;
	}
	else
	{
		const FMaterialCachedExpressionData& CachedExpressionData = Params.MaterialInterface->GetCachedExpressionData();
		if (!CachedExpressionData.bHasMaterialLayers)
		{
			return;
		}
		Layers = CachedExpressionData.MaterialLayers.Layers;
		Blends = CachedExpressionData.MaterialLayers.Blends;
		if (CachedExpressionData.EditorOnlyData)
		{
			LayerStates = CachedExpressionData.EditorOnlyData->MaterialLayers.LayerStates;
		}
	}

	// The functions the layers expression builds: those of the active layers, and of the blends onto those layers.
	TArray<UMaterialFunctionInterface*, TInlineAllocator<16>> Functions;
	for (int32 LayerIndex = 0; LayerIndex < Layers.Num(); ++LayerIndex)
	{
		if (!IsMaterialLayerActive(Layers, LayerStates, LayerIndex))
		{
			continue;
		}
		Functions.AddUnique(Layers[LayerIndex]);

		const int32 BlendIndex = LayerIndex - 1;
		if (Blends.IsValidIndex(BlendIndex) && Blends[BlendIndex])
		{
			Functions.AddUnique(Blends[BlendIndex]);
		}
	}
	if (Functions.IsEmpty())
	{
		return;
	}

	// The update can write function call expressions, which is only safe on the game thread.
	checkf(IsInGameThread(), TEXT("The layer functions of %s would be brought up to date off the game thread."), *Params.MaterialInterface->GetPathName());
	for (UMaterialFunctionInterface* Function : Functions)
	{
		Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateFromFunctionResource();
	}
}

EMaterialTranslationResult Private::TranslateMaterialToHLSL_MIR(FTranslateMaterialParams const& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment, bool& bOutWasCacheHit)
{
	bOutWasCacheHit = false;

	FMaterial* const Material = Params.Material;
	UMaterialInterface* const MaterialInterface = Material->GetMaterialInterface();
	EShaderPlatform const ShaderPlatform = Material->GetShaderPlatform();

	STAT(double TotalTime = FPlatformTime::Seconds());
	STAT(double TranslationOnlyTime = 0.0);
	STAT(double DDCRequestSerializeTime = 0.0);

	// Validation mode output differs from a normal translation under the same key.
	bool const bDisableDDC = Params.bForceDisableTranslationDDC || Params.bValidationMode || !MaterialTranslation::IsMIRTranslationDDCAllowed(*Material);

	// Diagnostic translation logging, gated by the same flag as the legacy translator (HLSLMaterialTranslator.cpp:1188).
	static bool const bVerbose = FParse::Param(FCommandLine::Get(), TEXT("verbosematerialtranslation"));

	FIoHash const DDCKeyHash = MaterialTranslation::FindOrComputeMIRTranslationDDCKeyHash(*Material, *Params.ShaderMapId);

	if (bVerbose)
	{
		UE_LOGF(LogMaterial, Display, "[MIR-DDC] TranslateMaterialToHLSL_MIR ENTER material=%ls bDisableDDC=%d MIR_DDCKeyHash=%ls",
			*MaterialInterface->GetName(), bDisableDDC ? 1 : 0, *LexToString(DDCKeyHash));
	}

	// Shared finalization: resolves the material template using ShaderStringParameters and registers Material.ush.
	// Runs on both DDC hit and miss because the template hash is part of the DDC key, so the resolved output
	// is deterministic given (ShaderStringParameters, template). Done after either branch fills the map.
	auto FinalizeShaderCode = [&](TMap<FString, FString>& ShaderStringParameters)
	{
		int32 LineNumber;
		FStringTemplateResolver Resolver = FMaterialSourceTemplate::Get().BeginResolve(ShaderPlatform, &LineNumber);
		ShaderStringParameters.Add({ TEXT("line_number"), FString::Printf(TEXT("%u"), LineNumber) });
		Resolver.SetParameterMap(&ShaderStringParameters);

		FString MaterialShaderCode = Resolver.Finalize();
		if (Params.TargetInsights)
		{
			EmitDebugInfoComment(*Params.TargetInsights, MaterialShaderCode);
			Params.TargetInsights->New_ShaderStringParameters = ShaderStringParameters;
		}
		OutMaterialEnvironment->IncludeVirtualPathToContentsMap.Add(TEXT("/Engine/Generated/Material.ush"), MoveTemp(MaterialShaderCode));
	};

	// ----- DDC GET -----
	if (!bDisableDDC)
	{
		FMaterialCompilationOutput DDCCompilationOutput;
		TMap<FString, FString> DDCShaderStringParameters;
		FShaderCompilerEnvironment DDCEnvironment;
		bool bPrefetched = false;
		double DeserializeSeconds = 0.0;

		const bool bDDCHit = MaterialTranslation::GetMIRTranslationFromDDC(DDCKeyHash, *Material, Params.TargetPlatform, DDCCompilationOutput, DDCShaderStringParameters, DDCEnvironment, bPrefetched, DeserializeSeconds);
		STAT(DDCRequestSerializeTime = DeserializeSeconds);

		if (bVerbose)
		{
			UE_LOGF(LogMaterial, Display, "[MIR-DDC] MIR DDC %s%s for %ls", bDDCHit ? "HIT" : "MISS", bPrefetched ? " (prefetched)" : "", *MaterialInterface->GetName());
		}

		if (bDDCHit)
		{
			bOutWasCacheHit = true;
			OutCompilationOutput = MoveTemp(DDCCompilationOutput);
			OutMaterialEnvironment = new FSharedShaderCompilerEnvironment();
			OutMaterialEnvironment->TargetPlatform = Params.TargetPlatform;
			OutMaterialEnvironment->Merge(DDCEnvironment);
			FinalizeShaderCode(DDCShaderStringParameters);
#if STATS
			GShaderCompilerStats->IncrementMaterialCacheHit();
			TotalTime = FPlatformTime::Seconds() - TotalTime;
			GShaderCompilerStats->IncrementMaterialTranslated(TotalTime, 0.0, DDCRequestSerializeTime);
			INC_FLOAT_STAT_BY(STAT_ShaderCompiling_HLSLTranslation, (float)TotalTime);
#endif
			return EMaterialTranslationResult::Succeeded;
		}
	}

	// ----- DDC MISS: full MIR translation -----
	STAT(double const TranslationOnlyStart = FPlatformTime::Seconds());

	// Build MIR first. OutCompilationOutput and error arrays are populated by TranslateMaterialToMIR before we touch HLSL.
	MIR::FModule Module;
	const EMaterialTranslationResult MIRResult = MaterialTranslation::TranslateMaterialToMIR(Params, Module, OutCompilationOutput);
	if (MIRResult != EMaterialTranslationResult::Succeeded)
	{
		return MIRResult;
	}

	// Allocate the environment before translation so the HLSL translator can write platform defines and texture bindings into it.
	OutMaterialEnvironment = new FSharedShaderCompilerEnvironment(Params.Material->GetDebugGroupName());

	// Keyed HLSL snippets produced by translation, substituted into the material template to produce the final source.
	TMap<FString, FString> ShaderStringParameters;

	// Converts MIR instructions to HLSL snippets and writes platform-specific defines into OutMaterialEnvironment.
	FMaterialIRToHLSLTranslation Translation{
		.Module = &Module,
		.Material = Material,
		.StaticParameters = Params.StaticParameters,
		.TargetPlatform = Params.TargetPlatform,
		// LWC usage stats are stored to OutCompilationOutput, rather than the module's own output, as TranslateMaterialToMIR already
		// copied the latter out above, and this copy is the one serialized to DDC and read back by the material stats grid.
		.LWCUsageOutput = &OutCompilationOutput,
	};
	Translation.Run(ShaderStringParameters, *OutMaterialEnvironment);

	STAT(TranslationOnlyTime = FPlatformTime::Seconds() - TranslationOnlyStart);

	// Checked before the put: what a cancelled translation read may be out of date, so its result is not stored.
	if (Params.CancellationToken && Params.CancellationToken->IsCanceled())
	{
		OutMaterialEnvironment = nullptr;
		return EMaterialTranslationResult::Cancelled;
	}

	// ----- DDC PUT -----
	if (!bDisableDDC)
	{
		MaterialTranslation::PutMIRTranslationToDDC(DDCKeyHash, *Material, OutCompilationOutput, ShaderStringParameters, *OutMaterialEnvironment);
	}

	// LineNumber is where material code starts in the template, needed to remap shader compiler error line numbers back to the source.
	FinalizeShaderCode(ShaderStringParameters);

#if STATS
	TotalTime = FPlatformTime::Seconds() - TotalTime;
	GShaderCompilerStats->IncrementMaterialTranslated(TotalTime, TranslationOnlyTime, 0.0);
	INC_FLOAT_STAT_BY(STAT_ShaderCompiling_HLSLTranslation, (float)TotalTime);
#endif

	return EMaterialTranslationResult::Succeeded;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
