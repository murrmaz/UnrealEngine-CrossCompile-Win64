// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialParameters.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpressionEnums.h"
#endif
#include "MaterialExpressionTextureSample.generated.h"

#define UE_API MATERIALBUILD_API

class FMaterialEmitter;
struct FPropertyChangedEvent;
enum ESamplerSourceMode : int;
namespace MIR { struct FValueRef; }

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionTextureSample : public UMaterialExpressionTextureBase
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Defaults to 'ConstCoordinate' if not specified"))
	FExpressionInput Coordinates;

	/** 
	 * Texture object input which overrides Texture if specified. 
	 * This only shows up in material functions and is used to implement texture parameters without actually putting the texture parameter in the function.
	 */
	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Defaults to 'Texture' if not specified"))
	FExpressionInput TextureObject;

	/** Meaning depends on MipValueMode, a single unit is one mip level  */
	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Defaults to 'AutomaticViewMipBias' if not specified"))
	FExpressionInput MipValue;
	
	/** Enabled only if MipValueMode == TMVM_Derivative */
	UPROPERTY(meta = (RequiredInput = "true", ToolTip = "Coordinates derivative over the X axis"))
	FExpressionInput CoordinatesDX;
	
	/** Enabled only if MipValueMode == TMVM_Derivative */
	UPROPERTY(meta = (RequiredInput = "true", ToolTip = "Coordinates derivative over the Y axis"))
	FExpressionInput CoordinatesDY;

	UPROPERTY(meta = (RequiredInput = "false", ToolTip = "Ignored if not specified"))
	FExpressionInput AutomaticViewMipBiasValue;

	/** Defines how the MipValue property is applied to the texture lookup */
	UPROPERTY(EditAnywhere, Category=MaterialExpressionTextureSample, meta=(ShowAsInputPin = "Advanced"))
	TEnumAsByte<ETextureMipValueMode> MipValueMode;

	/** 
	 * Controls where the sampler for this texture lookup will come from.  
	 * Choose 'from texture asset' to make use of the UTexture addressing settings,
	 * Otherwise use one of the global samplers, which will not consume a sampler slot.
	 * This allows materials to use more than 16 unique textures on SM5 platforms.
	 */
	UPROPERTY(EditAnywhere, Category=MaterialExpressionTextureSample, Meta = (ShowAsInputPin = "Advanced"))
	TEnumAsByte<ESamplerSourceMode> SamplerSource;

	/**
	 * Whether to do a Gather of the given component from 4 neighboring texels (xyzw in counter clockwise order starting with the sample to the lower left).
	 * Only works with Texture2D or TextureCube.  Doesn't work with virtual textures.
	 */
	UPROPERTY(EditAnywhere, Category = MaterialExpressionTextureSample)
	TEnumAsByte<ETextureGatherMode> GatherMode;

	/** Whether the texture should be sampled with per view mip biasing for sharper output with Temporal AA. */
	UPROPERTY(EditAnywhere, Category = MaterialExpressionTextureSample)
	uint8 AutomaticViewMipBias : 1;

	UPROPERTY(EditAnywhere, Category = ParameterCustomization, meta=(EditorOnlyLocalization))
	FParameterChannelNames ChannelNames;

protected:
	// Inherited parameter expressions can hide unused input pin
	uint8 bShowTextureInputPin : 1;

public:

	/** only used if Coordinates is not hooked up */
	UPROPERTY(EditAnywhere, Category = MaterialExpressionTextureSample, meta = (OverridingInputProperty = "Coordinates"))
	uint8 ConstCoordinate;

	/** only used if MipValue is not hooked up */
	UPROPERTY(EditAnywhere, Category = MaterialExpressionTextureSample)
	int32 ConstMipValue;

	//~ Begin UObject Interface
	UE_API virtual bool CanEditChange(const FProperty* InProperty) const override;
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual void PostLoad() override;

	UE_API void ApplyChannelNames();
	FParameterChannelNames GetTextureChannelNames() const
	{
		return ChannelNames;
	}
	//~ End UObject Interface

	//~ Begin UMaterialExpression Interface
	UE_API virtual void Build(FMaterialEmitter& Emitter) override;
	UE_DEPRECATED_OVERRIDE(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	UE_API virtual TArrayView<FExpressionInput*> GetInputsView() override;
	UE_API virtual FExpressionInput* GetInput(int32 InputIndex) override;
	UE_API virtual FName GetInputName(int32 InputIndex) const override;
	UE_API virtual int32 GetWidth() const override;
	UE_API virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) override;
	virtual int32 GetLabelPadding() override { return 8; }
	UE_API virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	UE_API virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	UE_API virtual void GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const override;
	virtual bool CanIgnoreOutputIndex() override { return true; }
	//~ End UMaterialExpression Interface

	/**
	 * Samples TextureValue at TexCoords with this expression's mip, gather and sampler settings, and returns the read value.
	 * TextureSamplerType is the sampler type to read TextureValue with, SAMPLERTYPE_MAX for the one it was declared with. Returns no
	 * value when TextureValue or TexCoords has none.
	 */
	UE_API MIR::FValueRef BuildTextureSample(FMaterialEmitter& Emitter, MIR::FValueRef TextureValue, EMaterialSamplerType TextureSamplerType, MIR::FValueRef TexCoords, bool bAutomaticViewMipBias);

	/**
	 * Samples TextureValue at the Coordinates input, or at ConstCoordinate when it is not connected, and outputs the read value: RGB,
	 * each channel, and RGBA. TextureSamplerType is as for BuildTextureSample. bMarkPotentiallyManipulateTexCoords marks connected coordinates as possibly manipulated. With
	 * bAutomaticViewMipBiasFromProperty the AutomaticViewMipBias property decides the view mip bias and its input is ignored, as named
	 * texture parameters do.
	 */
	UE_API void BuildTextureSampleExpression(FMaterialEmitter& Emitter, MIR::FValueRef TextureValue, EMaterialSamplerType TextureSamplerType, bool bMarkPotentiallyManipulateTexCoords, bool bAutomaticViewMipBiasFromProperty);

protected:
	/**
	 * The texture value of the TextureObject input, or a nameless uniform of Texture when it is not connected. OutSamplerType receives
	 * the sampler type to read it with, SAMPLERTYPE_MAX for the one it was declared with. With bLegacyIgnoresTextureObject, a connected
	 * input with no value falls back to Texture, as the legacy expression only used the Texture property.
	 */
	UE_API MIR::FValueRef BuildTextureValue(FMaterialEmitter& Emitter, EMaterialSamplerType& OutSamplerType, bool bLegacyIgnoresTextureObject = false);

private:
	/** The index InputIndex has among all the inputs, from the index it has among the inputs the expression shows. INDEX_NONE if it shows fewer. */
	int32 GetAbsoluteInputIndex(int32 InputIndex) const;
};
#endif // WITH_EDITOR

#undef UE_API
