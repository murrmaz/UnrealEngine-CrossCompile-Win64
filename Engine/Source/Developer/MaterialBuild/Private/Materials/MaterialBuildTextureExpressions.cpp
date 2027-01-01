// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture coordinate and texture sample expression classes the cooker of a game without Engine loads. Their legacy
// translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSample.h"

#if WITH_EDITOR
#include "Engine/Texture.h"
#include "Engine/TextureDefines.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Textures/TextureSamplerType.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

void UMaterialExpressionTextureBase::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty( PropertyChangedEvent );

	if (IsDefaultMeshpaintTexture && PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, IsDefaultMeshpaintTexture))
	{
		// Material is null when this expression lives inside a UMaterialFunction; the mesh paint default
		// only applies within a concrete UMaterial, so skip the duplicate-default check in that case.
		if (!Material)
		{
			return;
		}

		// Check for other defaulted textures in THIS material (does not search sub levels ie functions etc, as these are ignored in the texture painter).
		for (UMaterialExpression* Expression : this->Material->GetMaterial()->GetPartial<FMaterialBuildData>().GetExpressions())
		{
			UMaterialExpressionTextureBase* TextureSample = Cast<UMaterialExpressionTextureBase>(Expression);
			if (TextureSample != nullptr && TextureSample != this)
			{
				if(TextureSample->IsDefaultMeshpaintTexture)
				{
					// Inform the user of the default change
					UE::MaterialBuild::GetEngineHost().OnMeshPaintDefaultTextureCleared(*TextureSample);

					// Reset the previous default to false;
					TextureSample->IsDefaultMeshpaintTexture = false;
				}
			}
		}
	}
}

void UMaterialExpressionTextureBase::GetTexturesForceMaterialRecompile(TArray<UTexture*>& Textures) const
{
	if (Texture)
	{
		Textures.AddUnique(Texture);
	}
}

uint64 UMaterialExpressionTextureBase::GetTexturesForceMaterialRecompileHash() const
{
	return UE::Textures::GetTextureCompileRelevantStateHash(Texture);
}

FString UMaterialExpressionTextureBase::GetDescription() const
{
	FString Result = Super::GetDescription();
	Result += TEXT(" (");
	Result += Texture ? Texture->GetName() : TEXT("None");
	Result += TEXT(")");

	return Result;
}

bool UMaterialExpressionTextureBase::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (Texture != nullptr && Texture->GetName().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

FText UMaterialExpressionTextureBase::GetPreviewOverlayText() const
{
	if (IsVirtualSamplerType(SamplerType))
	{
		return LOCTEXT("VT", "VT");
	}
	else
	{
		return FText();
	}
}

bool UMaterialExpressionTextureBase::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	return true;
}

void UMaterialExpressionTextureBase::AutoSetSampleType()
{
	if (Texture)
	{
		SamplerType = UE::Textures::GetSamplerTypeForTexture(Texture);
	}
}

void UMaterialExpressionTextureBase::FixLegacySamplerType()
{
	if (!Texture)
	{
		return;
	}

	// Keep this mapping as it is, narrower than AutoSetSampleType's: old content must load with the sampler types it always got, because widening it would change Engine cooks of old content.
	switch (Texture->CompressionSettings)
	{
	case TC_Normalmap:
		SamplerType = SAMPLERTYPE_Normal;
		break;

	case TC_Grayscale:
		SamplerType = Texture->SRGB ? SAMPLERTYPE_Grayscale : SAMPLERTYPE_LinearGrayscale;
		break;

	case TC_Masks:
		SamplerType = SAMPLERTYPE_Masks;
		break;

	case TC_Alpha:
		SamplerType = SAMPLERTYPE_Alpha;
		break;

	default:
		SamplerType = Texture->SRGB ? SAMPLERTYPE_Color : SAMPLERTYPE_LinearColor;
		break;
	}
}

UObject* UMaterialExpressionTextureBase::GetReferencedTexture() const
{
	return Texture;
}

UMaterialExpressionTextureSample::UMaterialExpressionTextureSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("R"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("G"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("B"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));

	bShowOutputNameOnPin = true;
	bShowTextureInputPin = true;
	bCollapsed = false;

	MipValueMode = TMVM_None;
	ConstCoordinate = 0;
	ConstMipValue = INDEX_NONE;
	AutomaticViewMipBias = true;

	ApplyChannelNames();
}

bool UMaterialExpressionTextureSample::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		FName PropertyFName = InProperty->GetFName();

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionTextureSample, ConstMipValue))
		{
			bIsEditable = MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionTextureSample, ConstCoordinate))
		{
			bIsEditable = !Coordinates.GetTracedInput().Expression;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionTextureSample, Texture))
		{
			// The Texture property is overridden by a connection to TextureObject
			bIsEditable = TextureObject.GetTracedInput().Expression == nullptr;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionTextureSample, AutomaticViewMipBias))
		{
			bIsEditable = AutomaticViewMipBiasValue.GetTracedInput().Expression == nullptr;
		}
	}

	return bIsEditable;
}

void UMaterialExpressionTextureSample::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if ( PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Texture) )
	{
		if ( Texture )
		{
			AutoSetSampleType();
			UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
		}
	}

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, MipValueMode))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, ChannelNames))
	{
		ApplyChannelNames();

		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	// Need to update expression properties before super call (which triggers recompile)
	Super::PostEditChangeProperty( PropertyChangedEvent );
}

void UMaterialExpressionTextureSample::PostLoad()
{
	Super::PostLoad();

	// Clear invalid input reference
	if (!bShowTextureInputPin && TextureObject.Expression)
	{
		TextureObject.Expression = nullptr;
	}
}

void UMaterialExpressionTextureSample::ApplyChannelNames()
{
	static const FName Red("R");
	static const FName Green("G");
	static const FName Blue("B");
	static const FName Alpha("A");
	if (GetOutputValueType(0) != MCT_Texture)
	{
		Outputs[1].OutputName = !ChannelNames.R.IsEmpty() ? FName(*ChannelNames.R.ToString()) : Red;
		Outputs[2].OutputName = !ChannelNames.G.IsEmpty() ? FName(*ChannelNames.G.ToString()) : Green;
		Outputs[3].OutputName = !ChannelNames.B.IsEmpty() ? FName(*ChannelNames.B.ToString()) : Blue;
		Outputs[4].OutputName = !ChannelNames.A.IsEmpty() ? FName(*ChannelNames.A.ToString()) : Alpha;
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionTextureSample::GetInputsView()
{
	CachedInputs.Empty();
	uint32 InputIndex = 0;
	while (FExpressionInput* Ptr = GetInput(InputIndex++))
	{
		CachedInputs.Add(Ptr);
	}
	return CachedInputs;
}

// this define is only used for the following function
#define IF_INPUT_RETURN(Item) if(!InputIndex) return &Item; --InputIndex
FExpressionInput* UMaterialExpressionTextureSample::GetInput(int32 InputIndex)
{
	IF_INPUT_RETURN(Coordinates);

	if (bShowTextureInputPin)
	{
		IF_INPUT_RETURN(TextureObject);
	}

	if (MipValueMode == TMVM_Derivative)
	{
		IF_INPUT_RETURN(CoordinatesDX);
		IF_INPUT_RETURN(CoordinatesDY);
	}
	else if(MipValueMode != TMVM_None)
	{
		IF_INPUT_RETURN(MipValue);
	}

	IF_INPUT_RETURN(AutomaticViewMipBiasValue);

	return nullptr;
}
#undef IF_INPUT_RETURN

// this define is only used for the following function
#define IF_INPUT_RETURN(Name) if(!InputIndex) return Name; --InputIndex
FName UMaterialExpressionTextureSample::GetInputName(int32 InputIndex) const
{
	// Coordinates
	IF_INPUT_RETURN(TEXT("Coordinates"));

	if (bShowTextureInputPin)
	{
		// TextureObject
		IF_INPUT_RETURN(TEXT("TextureObject"));
	}

	if(MipValueMode == TMVM_MipLevel)
	{
		// MipValue
		IF_INPUT_RETURN(TEXT("MipLevel"));
	}
	else if(MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN(TEXT("MipBias"));
	}
	else if(MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN(TEXT("DDX(UVs)"));
		// CoordinatesDY
		IF_INPUT_RETURN(TEXT("DDY(UVs)"));
	}

	// AutomaticViewMipBiasValue
	IF_INPUT_RETURN(TEXT("Apply View MipBias"));

	return TEXT("");
}
#undef IF_INPUT_RETURN

int32 UMaterialExpressionTextureSample::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

#define IF_INPUT_RETURN(Value) if(!InputIndex) return (Value); --InputIndex
int32 UMaterialExpressionTextureSample::GetAbsoluteInputIndex(int32 InputIndex) const
{
	// Coordinates
	IF_INPUT_RETURN(0);
	if (bShowTextureInputPin)
	{
		// TextureObject
		IF_INPUT_RETURN(1);
	}
	if(MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN(3);
		// CoordinatesDY
		IF_INPUT_RETURN(4);
	}
	else if(MipValueMode != TMVM_None)
	{
		// MipValue
		IF_INPUT_RETURN(2);
	}
	// AutomaticViewMipBiasValue
	IF_INPUT_RETURN(5);
	// If not found
	return INDEX_NONE;
}
#undef IF_INPUT_RETURN

void UMaterialExpressionTextureSample::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	const int32 AbsoluteIndex = GetAbsoluteInputIndex(InputIndex);
	Super::GetConnectorToolTip(AbsoluteIndex, OutputIndex, OutToolTip);
}

void UMaterialExpressionTextureSample::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	// The material template includes this file, so the shader map key covers it already. Listing it here changes the key of the
	// materials that sample a virtual texture with explicit gradients only: their shaders from before samples with different
	// gradients each requested their pages are not reused, and no other material is compiled again.
	if (MipValueMode == TMVM_Derivative)
	{
		// A connected texture node gives its own sampler type.
		const UMaterialExpressionTextureBase* ConnectedTexture = Cast<UMaterialExpressionTextureBase>(TextureObject.GetTracedInput().Expression);
		if (IsVirtualSamplerType(SamplerType) || (ConnectedTexture && IsVirtualSamplerType(ConnectedTexture->SamplerType)))
		{
			OutIncludeFilePaths.Add(TEXT("/Engine/Private/VirtualTextureCommon.ush"));
		}
	}
}

void UMaterialExpressionTextureSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Texture Sample"));
}

// this define is only used for the following function
#define IF_INPUT_RETURN(Type) if(!InputIndex) return (Type); --InputIndex

EMaterialValueType UMaterialExpressionTextureSample::GetInputValueType(int32 InputIndex)
{
	// Coordinates
	IF_INPUT_RETURN(MCT_Float);

	if (bShowTextureInputPin)
	{
		// TextureObject
		// TODO: Only show the TextureObject input inside a material function, since that's the only place it is useful
		IF_INPUT_RETURN(MCT_Texture);
	}

	if(MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN(MCT_Float);
	}
	else if(MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN(MCT_Float);
		// CoordinatesDY
		IF_INPUT_RETURN(MCT_Float);
	}

	// AutomaticViewMipBiasValue
	IF_INPUT_RETURN(MCT_StaticBool);

	return MCT_Unknown;
}
#undef IF_INPUT_RETURN

MIR::FValueRef UMaterialExpressionTextureSample::BuildTextureSample(FMaterialEmitter& Em, MIR::FValueRef TextureValue, EMaterialSamplerType TextureSamplerType, MIR::FValueRef TexCoords, bool bAutomaticViewMipBias)
{
	// Compatibility mode: no texture or coordinates value gives no value, like legacy INDEX_NONE.
	if (!TextureValue || !TexCoords)
	{
		return {};
	}

	// A texture with no asset (e.g. of a collection) uses the expression's sampler type.
	const EMaterialSamplerType ReadSamplerType = MaterialTranslation::GetTextureObject(TextureValue) ? TextureSamplerType : EMaterialSamplerType(SamplerType);
	FMaterialEmitter::FTextureSampleParams Options
	{
		.Mip = { .Mode = MipValueMode },
		.GatherMode = GatherMode,
		.SamplerSourceMode = SamplerSource,
		.SamplerType = ReadSamplerType,
		.bAutomaticViewMipBias = bAutomaticViewMipBias,
		.Precision = MaterialTranslation::GetPrecisionFlags(Precision),
	};

	// A gather reads no mip pins.
	if (GatherMode == TGM_None)
	{
		if (MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias)
		{
			// Get the mip value level (either through the expression input or using the given constant if disconnected).
			MIR::FValueRef MipLevel = Em.InputDefaultInt(&MipValue, ConstMipValue);
			// Compatibility mode: legacy samples with a zero mip value when a connected MipValue has no value.
			MipLevel = MipLevel ? MipLevel : Em.ConstantInt(0);
			// Legacy translator coerces the MipValue input to MCT_Float1 so do the same in compatibility mode.
			Options.Mip.Value = Em.IsCompatibilityMode() ? Em.CastToScalar(MipLevel) : Em.CheckIsScalar(MipLevel);
		}
		else if (MipValueMode == TMVM_Derivative)
		{
			Options.Mip.Ddx = Em.Input(&CoordinatesDX);
			Options.Mip.Ddy = Em.Input(&CoordinatesDY);
		}
	}

	return Em.SampleTexture(TextureValue, TexCoords, Options);
}

MIR::FValueRef UMaterialExpressionTextureSample::BuildTextureValue(FMaterialEmitter& Em, EMaterialSamplerType& OutSamplerType, bool bLegacyIgnoresTextureObject)
{
	OutSamplerType = SAMPLERTYPE_MAX;
	MIR::FValueRef TextureValue = Em.TryInput(&TextureObject);
	if (!TextureValue)
	{
		// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
		if (!bLegacyIgnoresTextureObject && Em.IsValueMissing(&TextureObject, TextureValue))
		{
			return TextureValue;
		}

		if (!Texture)
		{
			return Em.Error(TEXT("No texture specified for this expression."));
		}

		// Non-parameter texture reference: emit a nameless uniform (NAME_None) so material instance overrides don't bind to it.
		TextureValue = Em.TextureUniform(NAME_None, Texture.Get(), SamplerType);
		OutSamplerType = SamplerType;
	}
	return TextureValue;
}

void UMaterialExpressionTextureSample::BuildTextureSampleExpression(FMaterialEmitter& Em, MIR::FValueRef TextureValue, EMaterialSamplerType TextureSamplerType, bool bMarkPotentiallyManipulateTexCoords, bool bAutomaticViewMipBiasFromProperty)
{
	MIR::FValueRef TexCoords = Em.TryInput(&Coordinates);
	if (TexCoords)
	{
		if (bMarkPotentiallyManipulateTexCoords)
		{
			TexCoords = Em.PotentiallyManipulatedTexCoord(TexCoords);
		}
	}
	else if (!Em.IsCompatibilityMode() || !Em.IsInputConnected(&Coordinates))
	{
		TexCoords = Em.TexCoord(ConstCoordinate);
	}
	else
	{
		// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
		return;
	}

	// Named parameter nodes ignore the pin and use the property (legacy parity); base nodes read the pin.
	bool bAutomaticViewMipBias;
	if (bAutomaticViewMipBiasFromProperty)
	{
		bAutomaticViewMipBias = AutomaticViewMipBias;
	}
	else
	{
		UE_MIR_CHECK(Em, Em.ToConstantBool(Em.CompileWithDefaultBool(&AutomaticViewMipBiasValue, AutomaticViewMipBias), bAutomaticViewMipBias));
	}

	MIR::FValueRef TextureRead = BuildTextureSample(Em, TextureValue, TextureSamplerType, TexCoords, bAutomaticViewMipBias);

	// Outputs 0-4 are masked views of TextureRead. Register the unmasked source so the Compatibility mode can honor legacy connection-mask form.
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Em.SetPreMaskOutputValue(TextureRead);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	Em.Output(0, Em.Swizzle(TextureRead, MIR::FSwizzleMask::XYZ()));
	Em.Output(1, Em.Subscript(TextureRead, 0));
	Em.Output(2, Em.Subscript(TextureRead, 1));
	Em.Output(3, Em.Subscript(TextureRead, 2));
	Em.Output(4, Em.Subscript(TextureRead, 3));
	Em.Output(5, TextureRead);
}

void UMaterialExpressionTextureSample::Build(FMaterialEmitter& Em)
{
	EMaterialSamplerType ReadSamplerType = SAMPLERTYPE_MAX;
	MIR::FValueRef TextureValue = Em.TryInput(&TextureObject);
	if (!TextureValue)
	{
		// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
		if (Em.IsValueMissing(&TextureObject, TextureValue))
		{
			return;
		}

		if (!Texture)
		{
			UE_MIR_ERROR(Em, TEXT("No texture specified for this expression."));
		}

		// Non-parameter texture reference: emit a nameless uniform (NAME_None) so material instance overrides don't bind to it.
		TextureValue = Em.TextureUniform(NAME_None, Texture.Get(), SamplerType);
		ReadSamplerType = SamplerType;
	}

	UE_MIR_CHECK(Em, TextureValue);

	// Prefer the source texture asset's material type, falling back to the MIR type kind for sources with no associated UObject (e.g. textures resolved from a UTextureCollection, or mesh-paint VT carried on the MIR type).
	UObject* DefaultTexture = MaterialTranslation::GetTextureObject(TextureValue);
	const EMaterialValueType TextureType = DefaultTexture ? MaterialTranslation::GetTextureMaterialValueType(DefaultTexture) : MaterialTranslation::MaterialValueTypeFromMIRType(TextureValue->Type);
	if (TextureType == MCT_Unknown)
	{
		UE_MIR_ERROR(Em, TEXT("Missing texture object from input"));
	}

	BuildTextureSampleExpression(Em, TextureValue, ReadSamplerType, /*bMarkPotentiallyManipulateTexCoords=*/false, /*bAutomaticViewMipBiasFromProperty=*/false);
}

UMaterialExpressionTextureCoordinate::UMaterialExpressionTextureCoordinate(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = true;
}

void UMaterialExpressionTextureCoordinate::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("TexCoord[%i]"), CoordinateIndex));
}

bool UMaterialExpressionTextureCoordinate::MatchesSearchQuery(const TCHAR* SearchQuery)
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

void UMaterialExpressionTextureCoordinate::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef OutputValue = Em.TexCoord(CoordinateIndex);

	if (UnMirrorU || UnMirrorV)
	{
		// Parameters.UnMirrored is +1 for non-mirrored fragments, -1 for mirrored ones,
		// It is written per-pixel by every vertex factory from TangentToWorld2.w.
		MIR::FValueRef UnMirroredParam = Em.UnMirrored();
		MIR::FValueRef Scale = Em.Multiply(UnMirroredParam, Em.ConstantFloat(0.5f));
		MIR::FValueRef Bias = Em.ConstantFloat(0.5f);

		MIR::FValueRef U = Em.Swizzle(OutputValue, MIR::EVectorComponent::X);
		MIR::FValueRef V = Em.Swizzle(OutputValue, MIR::EVectorComponent::Y);

		if (UnMirrorU)
		{
			U = Em.Add(Em.Multiply(U, Scale), Bias);
		}
		if (UnMirrorV)
		{
			V = Em.Add(Em.Multiply(V, Scale), Bias);
		}

		OutputValue = Em.Vector2(U, V);
	}

	// Multiply the UV input by the UV tiling constants
	OutputValue = Em.Multiply(OutputValue, Em.ConstantFloat2({ UTiling, VTiling }));

	// Mark this UV path as potentially manipulating texcoords.
	Em.Output(0, Em.PotentiallyManipulatedTexCoord(OutputValue));
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
