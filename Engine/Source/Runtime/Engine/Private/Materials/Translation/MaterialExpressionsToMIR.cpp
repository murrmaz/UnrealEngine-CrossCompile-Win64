// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "ColorManagement/ColorSpace.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Engine.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/ToonProfile.h"
#include "Field/FieldSystemTypes.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/DistanceFieldTranslation.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/NoiseTranslation.h"
#include "Materials/Translation/PhysicsFieldTranslation.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "Materials/Translation/SparseVolumeTextureTranslation.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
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
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionConstantBiasScale.h"
#include "Materials/MaterialExpressionCosine.h"
#include "Materials/MaterialExpressionCrossProduct.h"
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
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionFresnel.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGenericConstant.h"
#include "Materials/MaterialExpressionHsvToRgb.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionIfThenElse.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionInverseLinearInterpolate.h"
#include "Materials/MaterialExpressionIsOrthographic.h"
#include "Materials/MaterialExpressionLength.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionNormalize.h"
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
#include "Materials/MaterialExpressionSine.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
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
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialExpressionFloatToUInt.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialFunctionInterface.h"
#include "UObject/StrongObjectPtr.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialSharedPrivate.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/Translation/VirtualTextureTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MaterialShared.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRExtern.h"
#include "MaterialCacheDefinitions.h"
#include "Misc/MemStackUtility.h"
#include "RenderUtils.h"
#include "Shader/Preshader2.h"
#include "ShaderPlatformConfig.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "TextureResource.h"
#include "VT/MeshPaintVirtualTexture.h"

#include "PostProcess/PostProcessMaterialInputs.h"

using FValueRef = MIR::FValueRef;
using MaterialTranslation::GetMaterialExpressionParameterMetadata;

/* Material builtin values emission */

/* Helper functions to emit inline HLSL instructions */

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

/* Unary Operators */

/* Binary Operators */


// Coordinates is an offset fraction (DefaultOffset if unset) when DefaultOffset is set, otherwise a viewport UV (the
// pixel's if unset).
static FValueRef SceneTextureExpressionTexCoords(FMaterialEmitter& Em, FValueRef SceneTextureInput, const FExpressionInput& Coordinates, const FVector2D* DefaultOffset = nullptr, bool bClamped = false)
{
	const FValueRef UV = DefaultOffset ? Em.InputDefaultFloat2(&Coordinates, { (float)DefaultOffset->X, (float)DefaultOffset->Y }) : Em.TryInput(&Coordinates);
	return MaterialTranslation::EmitSceneTextureUV(Em, SceneTextureInput, UV, DefaultOffset != nullptr, bClamped);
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
		PositionValue = Em.TransformVector(PositionValue, MCB_TranslatedWorld, MCB_World, true, {}, {});
	}
	else if (!PositionValue && PositionOriginType == EPositionOrigin::CameraRelative)
	{
		PositionValue = Em.TransformVector(Em.WorldPosition(WPT_CameraRelative), MCB_TranslatedWorld, MCB_World, true, {}, {});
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

#endif // WITH_EDITOR
