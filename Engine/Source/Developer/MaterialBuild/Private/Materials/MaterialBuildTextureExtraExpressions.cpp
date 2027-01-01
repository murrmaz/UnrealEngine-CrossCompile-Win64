// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture property, streaming info, mesh paint texture, runtime virtual texture and sparse volume texture expression classes the cooker
// of a game without Engine loads. Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionMeshPaintTextureCoordinateIndex.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureCustomData.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionSparseVolumeTextureBase.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionTextureProperty.h"

#if WITH_EDITOR
#include "Engine/Texture.h"
#include "MaterialCachedData.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialParameters.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "MIR/MIREmitter.h"
#include "RenderUtils.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;
using MaterialTranslation::BuildParameterValue;
using MaterialTranslation::GetMaterialExpressionParameterMetadata;

#define IF_INPUT_RETURN(Item) if(!InputIndex) return &Item; --InputIndex
#define IF_INPUT_RETURN_VALUE(Value) if(!InputIndex) return (Value); --InputIndex

//
//  UMaterialExpressionTextureProperty
//
UMaterialExpressionTextureProperty::UMaterialExpressionTextureProperty(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = false;
	
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionTextureProperty::GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const
{
	UMaterialExpression *TextureObjectExpression = TextureObject.GetTracedInput().Expression;

	if (TextureObjectExpression && TextureObjectExpression->IsA(UMaterialExpressionTextureBase::StaticClass()))
	{
		UMaterialExpressionTextureBase *TextureExpressionBase = Cast<UMaterialExpressionTextureBase>(TextureObjectExpression);
		if (TextureExpressionBase->Texture)
		{
			Textures.Add(TextureExpressionBase->Texture);
		}
	}
}

uint64 UMaterialExpressionTextureProperty::GetTexturesForceMaterialRecompileHash() const
{
	UMaterialExpression* TextureObjectExpression = TextureObject.GetTracedInput().Expression;
	UMaterialExpressionTextureBase* TextureExpressionBase = Cast<UMaterialExpressionTextureBase>(TextureObjectExpression);

	if (!TextureExpressionBase || !TextureExpressionBase->Texture)
	{
		return 0;
	}

	const EMaterialValueType TextureType = TextureExpressionBase->Texture->GetMaterialType();
	FXxHash64Builder TextureCompileDependencies;
	TextureCompileDependencies.Update(&TextureType, sizeof(TextureType));

	return TextureCompileDependencies.Finalize().Hash;
}

void UMaterialExpressionTextureProperty::GetCaption(TArray<FString>& OutCaptions) const
{
	const UEnum* TexturePropertyEnum = StaticEnum<EMaterialExposedTextureProperty>();
	check(TexturePropertyEnum);

	OutCaptions.Add(TexturePropertyEnum->GetDisplayNameTextByValue(Property).ToString());
}

EMaterialValueType UMaterialExpressionTextureProperty::GetInputValueType(int32 InputIndex)
{
	// TextureObject
	IF_INPUT_RETURN_VALUE(static_cast<EMaterialValueType>(MCT_Texture | MCT_SparseVolumeTexture));
	return MCT_Unknown;
}

bool UMaterialExpressionTextureProperty::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	TArray<FString> Captions;
	GetCaption(Captions);
	for (const FString& Caption : Captions)
	{
		if (Caption.Contains(SearchQuery))
		{
			return true;
		}
	}

	return Super::MatchesSearchQuery(SearchQuery);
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

UMaterialExpressionRecordTextureStreamingInfo::UMaterialExpressionRecordTextureStreamingInfo(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Tex")));
}

FExpressionInput* UMaterialExpressionRecordTextureStreamingInfo::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return &TextureObject;
	case 1: return &Coordinates;
	}

	return nullptr;
}

EMaterialValueType UMaterialExpressionRecordTextureStreamingInfo::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return MCT_Texture2D;
	case 1: return MCT_Float2;
	}

	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionRecordTextureStreamingInfo::GetOutputValueType(int32 OutputIndex)
{
	if (TextureObject.GetTracedInput().Expression)
	{
		return TextureObject.GetTracedInput().Expression->GetOutputValueType(0);
	}
	return MCT_Texture2D;
}

void UMaterialExpressionRecordTextureStreamingInfo::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Record Texture Streaming"));
}

void UMaterialExpressionRecordTextureStreamingInfo::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(
		TEXT("Adds functionality to record the material UV scales for use by the automatic texture streaming system. If this material uses Texture ")
		TEXT("Sample nodes then this node isn't required. But if any texture sampling is done inside Custom HLSL nodes then this node should be added ")
		TEXT("so that the texture streaming system can record the UV scales of the texture being sampled."), 40, OutToolTip);
}

void UMaterialExpressionRecordTextureStreamingInfo::Build(FMaterialEmitter& Em)
{
	FValueRef TextureValue = Em.Input(&TextureObject);

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!TextureValue)
	{
		return;
	}

	if (!MaterialTranslation::IsTextureKindTexture(TextureValue->Type))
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

UMaterialExpressionMeshPaintTextureCoordinateIndex::UMaterialExpressionMeshPaintTextureCoordinateIndex(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionMeshPaintTextureCoordinateIndex::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Coordinate Index"));
}

void UMaterialExpressionMeshPaintTextureCoordinateIndex::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Get the Mesh Paint Texture UV coordinate index."), 40, OutToolTip);
}

UMaterialExpressionMeshPaintTextureObject::UMaterialExpressionMeshPaintTextureObject(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionMeshPaintTextureObject::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Object"));
}

void UMaterialExpressionMeshPaintTextureObject::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Super::AnalyzeCachedData(Analysis);
	Analysis.GetData().bHasMeshPaintTexture = true;
}

void UMaterialExpressionMeshPaintTextureObject::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Get the Mesh Paint Texture object for feeding to a Texture Sample node."), 40, OutToolTip);
}

EMaterialValueType UMaterialExpressionMeshPaintTextureObject::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Texture2D;
}

void UMaterialExpressionMeshPaintTextureObject::Build(FMaterialEmitter& Em)
{
	Em.Output(0, MaterialTranslation::GetTextureKindTranslator().EmitMeshPaintTexture(Em));
}

UMaterialExpressionMeshPaintTextureReplace::UMaterialExpressionMeshPaintTextureReplace(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionMeshPaintTextureReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Replace"));
}

void UMaterialExpressionMeshPaintTextureReplace::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Switch between inputs according to whether there is a valid Mesh Paint Texture available to sample."), 40, OutToolTip);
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

UMaterialExpressionRuntimeVirtualTextureSample::UMaterialExpressionRuntimeVirtualTextureSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	InitOutputs();
	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

bool UMaterialExpressionRuntimeVirtualTextureSample::InitVirtualTextureDependentSettings()
{
	bool bChanged = false;
	if (VirtualTexture != nullptr)
	{
		bChanged |= MaterialType != VirtualTexture->GetMaterialType();
		MaterialType = VirtualTexture->GetMaterialType();
		bChanged |= bSinglePhysicalSpace != VirtualTexture->GetSinglePhysicalSpace();
		bSinglePhysicalSpace = VirtualTexture->GetSinglePhysicalSpace();
		bChanged |= bAdaptive != VirtualTexture->GetAdaptivePageTable();
		bAdaptive = VirtualTexture->GetAdaptivePageTable();
	}
	return bChanged;
}

ESamplerSourceMode UMaterialExpressionRuntimeVirtualTextureSample::GetSamplerSourceMode() const
{
	// Convert texture address mode to matching sampler source mode.
	// Would be better if ESamplerSourceMode had a Mirror enum that we could also use...
	switch (TextureAddressMode)
	{
	case RVTTA_Clamp:
		return SSM_Clamp_WorldGroupSettings;
	case RVTTA_Wrap:
		return SSM_Wrap_WorldGroupSettings;
	case RVTTA_MAX:
		break;
	}
	return SSM_Clamp_WorldGroupSettings;
}

void UMaterialExpressionRuntimeVirtualTextureSample::InitOutputs()
{
	Outputs.Reset();
	
	Outputs.Add(FExpressionOutput(TEXT("BaseColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Specular")));
	Outputs.Add(FExpressionOutput(TEXT("Roughness")));
	Outputs.Add(FExpressionOutput(TEXT("Normal")));
	Outputs.Add(FExpressionOutput(TEXT("WorldHeight")));
	Outputs.Add(FExpressionOutput(TEXT("Mask")));
	Outputs.Add(FExpressionOutput(TEXT("Displacement")));
	Outputs.Add(FExpressionOutput(TEXT("Mask4")));
}

UObject* UMaterialExpressionRuntimeVirtualTextureSample::GetReferencedTexture() const
{
	return VirtualTexture; 
}

FExpressionInput* UMaterialExpressionRuntimeVirtualTextureSample::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: 
		return &Coordinates;
	case 1: 
		return &WorldPosition;
	case 2:
		if (MipValueMode == RVTMVM_MipLevel || MipValueMode == RVTMVM_MipBias)
		{
			return &MipValue;
		}
		else if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
		{
			return &DDX;
		}
		break;
	case 3:
		if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
		{
			return &DDY;
		}
		break;
	}

	return nullptr;
}

FName UMaterialExpressionRuntimeVirtualTextureSample::GetInputName(int32 InputIndex) const
{
	switch (InputIndex)
	{
	case 1:
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	case 2:
		if (MipValueMode == RVTMVM_MipLevel)
		{
			return TEXT("Mip Level");
		}
		if (MipValueMode == RVTMVM_MipBias)
		{
			return TEXT("Mip Bias");
		}
		else if (MipValueMode == RVTMVM_DerivativeUV)
		{
			return TEXT("DDX (UV)");
		}
		else if (MipValueMode == RVTMVM_DerivativeWorld)
		{
			return TEXT("DDX (World)");
		}
		break;
	case 3:
		if (MipValueMode == RVTMVM_DerivativeUV)
		{
			return TEXT("DDY (UV)");
		}
		else if (MipValueMode == RVTMVM_DerivativeWorld)
		{
			return TEXT("DDY (World)");
		}
		break;
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionRuntimeVirtualTextureSample::PostLoad()
{
	Super::PostLoad();

	InitOutputs();
}

bool UMaterialExpressionRuntimeVirtualTextureSample::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		const FString PropertyName = InProperty->GetName();

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterialExpressionRuntimeVirtualTextureSample, bEnableFeedback))
		{
			// We can support disabling feedback for MipLevel mode.
			// We could allow for other modes too, but it's not a good idea to freely expose this option since it makes it easy could break things by accicent.
			// Instead the user has to explicitly set the mip level mode before disabling feedback.
			bIsEditable &= MipValueMode == RVTMVM_MipLevel;
		}
	}
	return bIsEditable;
}

void UMaterialExpressionRuntimeVirtualTextureSample::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update MaterialType setting to match VirtualTexture
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, VirtualTexture))
	{
		if (VirtualTexture != nullptr)
		{
			InitVirtualTextureDependentSettings();
			UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
		}
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType) || PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MipValueMode))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

bool UMaterialExpressionRuntimeVirtualTextureSample::IsParameter() const
{
	return HasAParameterName() && GetParameterName().IsValid() && !GetParameterName().IsNone();
}

bool UMaterialExpressionRuntimeVirtualTextureSample::ValidateVirtualTextureParameters(FString& OutError, bool& bOutIsVirtualTextureValid) const
{
	bOutIsVirtualTextureValid = VirtualTexture != nullptr;
	if (!bOutIsVirtualTextureValid)
	{
		if (IsParameter())
		{
			OutError = TEXT("Missing input Virtual Texture");
			return false;
		}
	}
	else if (VirtualTexture->GetMaterialType() != MaterialType)
	{
		UEnum const* Enum = StaticEnum<ERuntimeVirtualTextureMaterialType>();
		FString MaterialTypeDisplayName = Enum->GetDisplayNameTextByValue((int64)MaterialType).ToString();
		FString TextureTypeDisplayName = Enum->GetDisplayNameTextByValue((int64)VirtualTexture->GetMaterialType()).ToString();

		OutError = FString::Printf(TEXT("Material type is '%s', should be '%s' to match %s"),
			*MaterialTypeDisplayName,
			*TextureTypeDisplayName,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}
	else if (VirtualTexture->GetSinglePhysicalSpace() != bSinglePhysicalSpace)
	{
		OutError = FString::Printf(TEXT("Page table packing is '%d', should be '%d' to match %s"),
			bSinglePhysicalSpace ? 1 : 0,
			VirtualTexture->GetSinglePhysicalSpace() ? 1 : 0,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}
	else if ((VirtualTexture->GetAdaptivePageTable()) != bAdaptive)
	{
		OutError = FString::Printf(TEXT("Adaptive page table is '%d', should be '%d' to match %s"),
			bAdaptive ? 1 : 0,
			VirtualTexture->GetAdaptivePageTable() ? 1 : 0,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}

	return true;
}

bool UMaterialExpressionRuntimeVirtualTextureSample::GetRVTUnpackProperties(int32 OutputIndex, bool bIsVirtualTextureValid, FRuntimeVirtualTextureUnpackProperties& Output) const
{
	return MaterialExpressionUtils::GetRuntimeVirtualTextureUnpackProperties(MaterialType, OutputIndex, bIsVirtualTextureValid, Output);
}

void UMaterialExpressionRuntimeVirtualTextureSample::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	// For the shader map key, as in UMaterialExpressionTextureSample::GetIncludeFilePaths.
	if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
	{
		OutIncludeFilePaths.Add(TEXT("/Engine/Private/VirtualTextureCommon.ush"));
	}
}

void UMaterialExpressionRuntimeVirtualTextureSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Runtime Virtual Texture Sample"));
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
		const FValueRef Sample = MaterialTranslation::GetTextureKindTranslator().EmitRuntimeVirtualTextureSample(Em, Params);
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
				Params.Coordinates = Em.TransformVector(Params.Coordinates, MCB_TranslatedWorld, MCB_World, true, {}, {});
			}
		}
		else
		{
			Params.Coordinates = Em.WorldPosition(MaterialTranslation::GetWorldPositionTypeWithOrigin(EPositionOrigin::Absolute));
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

UMaterialExpressionRuntimeVirtualTextureSampleParameter::UMaterialExpressionRuntimeVirtualTextureSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

bool UMaterialExpressionRuntimeVirtualTextureSampleParameter::SetParameterValue(FName InParameterName, URuntimeVirtualTexture* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (VirtualTexture != InValue)
		{
			VirtualTexture = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, VirtualTexture));
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

FString UMaterialExpressionRuntimeVirtualTextureSampleParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Runtime Virtual Texture Sample Param "));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionRuntimeVirtualTextureSampleParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

void UMaterialExpressionRuntimeVirtualTextureCustomData::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RuntimeVirtualTextureCustomData"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureBase
///////////////////////////////////////////////////////////////////////////////
UObject* UMaterialExpressionSparseVolumeTextureBase::GetReferencedTexture() const
{
	return SparseVolumeTexture;
}

UMaterialExpressionSparseVolumeTextureObject::UMaterialExpressionSparseVolumeTextureObject(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	bCollapsed = true;
	bHidePreviewWindow = true;
}

void UMaterialExpressionSparseVolumeTextureObject::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update what needs to be when the texture is changed
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture))
	{
		if (SparseVolumeTexture != nullptr)
		{
			UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSparseVolumeTextureObject::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SparseVolumeTexture Object"));
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureObject::GetOutputValueType(int32 OutputIndex)
{
	return MCT_SparseVolumeTexture;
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

UMaterialExpressionSparseVolumeTextureObjectParameter::UMaterialExpressionSparseVolumeTextureObjectParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	// Hide the texture coordinate input
	CachedInputs.Empty();
}

void UMaterialExpressionSparseVolumeTextureObjectParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Param Tex Object"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureObjectParameter::GetOutputValueType(int32 OutputIndex)
{
	return MCT_SparseVolumeTexture;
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

UMaterialExpressionSparseVolumeTextureSample::UMaterialExpressionSparseVolumeTextureSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Attributes A"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("Attributes B"), 1, 1, 1, 1, 1));
	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

bool UMaterialExpressionSparseVolumeTextureSample::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		FName PropertyFName = InProperty->GetFName();

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSparseVolumeTextureSample, ConstMipValue))
		{
			bIsEditable = MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSparseVolumeTextureSample, SparseVolumeTexture))
		{
			// The Texture property is overridden by a connection to TextureObject
			bIsEditable = TextureObject.GetTracedInput().Expression == nullptr;
		}
	}

	return bIsEditable;
}

void UMaterialExpressionSparseVolumeTextureSample::PostLoad()
{
	Super::PostLoad();
}

TArrayView<FExpressionInput*> UMaterialExpressionSparseVolumeTextureSample::GetInputsView()
{
	CachedInputs.Empty();
	uint32 InputIndex = 0;
	while (FExpressionInput* Ptr = GetInput(InputIndex++))
	{
		CachedInputs.Add(Ptr);
	}
	return CachedInputs;
}

void UMaterialExpressionSparseVolumeTextureSample::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update what needs to be when the texture is changed
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture))
	{
		if (SparseVolumeTexture != nullptr)
		{
			UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
		}
	}

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, MipValueMode))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureSample::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
	case 1:
		return MCT_Float;	// Attributes A and B defined in constructor for now
	}

	check(false);
	return MCT_Float1;
}

FExpressionInput* UMaterialExpressionSparseVolumeTextureSample::GetInput(int32 InputIndex)
{
	IF_INPUT_RETURN(Coordinates);

	IF_INPUT_RETURN(TextureObject);

	if (MipValueMode == TMVM_Derivative)
	{
		IF_INPUT_RETURN(CoordinatesDX);
		IF_INPUT_RETURN(CoordinatesDY);
	}
	else if (MipValueMode != TMVM_None)
	{
		IF_INPUT_RETURN(MipValue);
	}

	return nullptr;
}

FName UMaterialExpressionSparseVolumeTextureSample::GetInputName(int32 InputIndex) const
{
	// Coordinates
	IF_INPUT_RETURN_VALUE(TEXT("Coordinates"));

	// TextureObject
	IF_INPUT_RETURN_VALUE(TEXT("TextureObject"));

	if (MipValueMode == TMVM_MipLevel)
	{
		// MipValue
		IF_INPUT_RETURN_VALUE(TEXT("MipLevel"));
	}
	else if (MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN_VALUE(TEXT("MipBias"));
	}
	else if (MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN_VALUE(TEXT("DDX(UVs)"));
		// CoordinatesDY
		IF_INPUT_RETURN_VALUE(TEXT("DDY(UVs)"));
	}

	return TEXT("");
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureSample::GetInputValueType(int32 InputIndex)
{
	// Coordinates
	IF_INPUT_RETURN_VALUE(MCT_Float3);

	// TextureObject
	IF_INPUT_RETURN_VALUE(MCT_SparseVolumeTexture);

	if (MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN_VALUE(MCT_Float);
	}
	else if (MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN_VALUE(MCT_Float);
		// CoordinatesDY
		IF_INPUT_RETURN_VALUE(MCT_Float);
	}

	return MCT_Unknown;
}

void UMaterialExpressionSparseVolumeTextureSample::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	// The material template includes this file for the code of the node, so the shader map key covers it already. Listing it here
	// changes the key of the materials with the node only: their shaders from before the mip selection in the compute stage was
	// fixed are not reused, and no other material is compiled again.
	OutIncludeFilePaths.Add(TEXT("/Engine/Private/SparseVolumeTexture/SparseVolumeTextureCommon.ush"));
}

#if WITH_EDITORONLY_DATA
void UMaterialExpressionSparseVolumeTextureSample::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);

	// Change this when the translation of the node changes: it recooks the materials that have one. An incremental cook compares
	// with the include files recorded by the earlier cook, so a file that GetIncludeFilePaths adds later does not recook them.
	constexpr FGuid TranslationVersion(0x5A0E6C1D, 0x94B74F32, 0x8D23E1F6, 0x3BC7A958);
	Context.Update(&TranslationVersion, sizeof(TranslationVersion));
}
#endif // WITH_EDITORONLY_DATA

void UMaterialExpressionSparseVolumeTextureSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Sparse Volume Texture Sample"));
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
		Em.Output(Channel, MaterialTranslation::GetTextureKindTranslator().EmitSparseVolumeTextureSample(Em, SVTValue, UVW, Mip, Channel, Expr->SamplerSource));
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

UMaterialExpressionSparseVolumeTextureSampleParameter::UMaterialExpressionSparseVolumeTextureSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::SetParameterValue(FName InParameterName, USparseVolumeTexture* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (SparseVolumeTexture != InValue)
		{
			SparseVolumeTexture = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture));
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionSparseVolumeTextureSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

void UMaterialExpressionSparseVolumeTextureSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Sparse Volume Texture Sample Param "));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}
	return Super::MatchesSearchQuery(SearchQuery);
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	OutMeta.Value = SparseVolumeTexture;
	OutMeta.Description = Desc;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Meta.Value.Type == EMaterialParameterType::SparseVolumeTexture)
	{
		if (SetParameterValue(Name, Meta.Value.SparseVolumeTexture, Flags))
		{
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
			{
				Group = Meta.Group;
				SortPriority = Meta.SortPriority;
			}
			return true;
		}
	}
	return false;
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

#undef IF_INPUT_RETURN
#undef IF_INPUT_RETURN_VALUE
#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
