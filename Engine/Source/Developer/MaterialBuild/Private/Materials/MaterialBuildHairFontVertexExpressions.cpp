// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The hair, font and vertex attribute expressions, which the cooker of a game without Engine loads. Their legacy translation
// is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionFontSignedDistance.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"

#if WITH_EDITOR
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "MIR/MIREmitter.h"
#include "UObject/UnrealType.h"

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVertexColor
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionVertexColor::UMaterialExpressionVertexColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));

	bShowOutputNameOnPin = true;

	ApplyChannelNames();
#endif
}

void UMaterialExpressionVertexColor::ApplyChannelNames()
{
	Outputs[1].OutputName = !ChannelNames.R.IsEmpty() ? FName(*ChannelNames.R.ToString()) : NAME_None;
	Outputs[2].OutputName = !ChannelNames.G.IsEmpty() ? FName(*ChannelNames.G.ToString()) : NAME_None;
	Outputs[3].OutputName = !ChannelNames.B.IsEmpty() ? FName(*ChannelNames.B.ToString()) : NAME_None;
	Outputs[4].OutputName = !ChannelNames.A.IsEmpty() ? FName(*ChannelNames.A.ToString()) : NAME_None;
}

void UMaterialExpressionVertexColor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(UMaterialExpressionVertexColor, ChannelNames))
	{
		ApplyChannelNames();
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionVertexColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Vertex Color"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVertexNormalWS and UMaterialExpressionVertexTangentWS
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionVertexNormalWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("VertexNormalWS"));
}

void UMaterialExpressionVertexTangentWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("VertexTangentWS"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFontSignedDistance
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionFontSignedDistance::UMaterialExpressionFontSignedDistance(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Signed Distance"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Smooth Signed Distance"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Pixel Distance Factor"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Implicit Opacity"), 1, 0, 0, 0, 1));

	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

void UMaterialExpressionFontSignedDistance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Signed Distance"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFontSample
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionFontSample::UMaterialExpressionFontSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));

	bCollapsed = false;
#endif
}

void UMaterialExpressionFontSample::Build(FMaterialEmitter& Em)
{
	// Nameless uniform so material instance overrides don't bind to it.
	const MIR::FValueRef Texture = Em.FontTextureUniform(NAME_None, Font, FontTexturePage);
	UE_MIR_CHECK(Em, Texture);

	Em.OutputsWithComponentMask(Em.TextureSample(Texture, Em.TexCoord(0), false, { MIR::EPrecisionFlags::None, SSM_FromTextureAsset }));
}

int32 UMaterialExpressionFontSample::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

void UMaterialExpressionFontSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Sample"));
}

bool UMaterialExpressionFontSample::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if( Font != nullptr && Font->GetName().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

UObject* UMaterialExpressionFontSample::GetReferencedTexture() const
{
	if (Font && Font->Textures.IsValidIndex(FontTexturePage))
	{
		UTexture* Texture = Font->Textures[FontTexturePage];
		return Texture;
	}

	return nullptr;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFontSampleParameter
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionFontSampleParameter::UMaterialExpressionFontSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

void UMaterialExpressionFontSampleParameter::Build(FMaterialEmitter& Em)
{
	// Without a name, font or page, fall back to Font Sample, which reports what's missing.
	if (!ParameterName.IsValid() || ParameterName.IsNone() || !Font || !Font->Textures.IsValidIndex(FontTexturePage))
	{
		UMaterialExpressionFontSample::Build(Em);
		return;
	}

	const MIR::FValueRef Texture = MaterialTranslation::BuildParameterValue(Em, this);
	UE_MIR_CHECK(Em, Texture);
	if (!Texture->Type.IsTexture())
	{
		UE_MIR_ERROR(Em, TEXT("Parameter is not a texture"));
	}

	Em.OutputsWithComponentMask(Em.TextureSample(Texture, Em.TexCoord(0), false, { MIR::EPrecisionFlags::None, SSM_FromTextureAsset }));
}

void UMaterialExpressionFontSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Param"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionFontSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

bool UMaterialExpressionFontSampleParameter::SetParameterValue(FName InParameterName, UFont* InFontValue, int32 InFontPage, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		const bool bFontValueChanged = (Font != InFontValue);
		const bool bFontPageChanged = (FontTexturePage != InFontPage);
		if (bFontValueChanged || bFontPageChanged)
		{
			Font = InFontValue;
			FontTexturePage = InFontPage;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				if (bFontValueChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Font));
				}
				if (bFontPageChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, FontTexturePage));
				}
			}
		}
		return true;
	}

	return false;
}

bool UMaterialExpressionFontSampleParameter::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if( ParameterName.ToString().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

FString UMaterialExpressionFontSampleParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionFontSampleParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionHairAttributes
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionHairAttributes::UMaterialExpressionHairAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("U"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("V"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Length"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Radius"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Seed"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Tangent"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Root UV"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("BaseColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Roughness"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Depth"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Coverage"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("AuxilaryData"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("AtlasUVs"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Group Index"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("AO"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Clump ID"), 1, 1, 0, 0, 0));
#endif
}

void UMaterialExpressionHairAttributes::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef Attributes = Em.HairAttributes(bUseTangentSpace);
	for (int32 Index = 0; Index < MaterialTranslation::GetHairAttributesAggregate()->Attributes.Num(); ++Index)
	{
		Em.Output(Index, Em.Subscript(Attributes, Index));
	}
}

void UMaterialExpressionHairAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Hair Attributes"));
}

void UMaterialExpressionHairAttributes::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex == 0)
	{
		OutToolTip.Add(TEXT("The U coordinates of hair. Coordinate along the hair, with 0 being the root and 1 the tip."));
		return;
	}
	else if (OutputIndex == 1)
	{
		OutToolTip.Add(TEXT("The V coordinates of hair. Coordinate across the hair, with 0 being the left and 1 the right."));
		return;
	}
	else if (OutputIndex == 2)
	{
		OutToolTip.Add(TEXT("The length of the current curve. Length from the root to the shading point, in cm."));
		return;
	}
	else if (OutputIndex == 3)
	{
		OutToolTip.Add(TEXT("Radius of the curve at the current position."));
		return;
	}
	else if (OutputIndex == 4)
	{
		OutToolTip.Add(TEXT("Random value in 0 to 1, and uniform along the curve."));
		return;
	}
	else if (OutputIndex == 5)
	{
		OutToolTip.Add(TEXT("Tangent vector aligned in the direction of the curve."));
		return;
	}
	else if (OutputIndex == 6)
	{
		OutToolTip.Add(TEXT("UV of the underlying mesh at the curve's root position."));
		return;
	}
	else if (OutputIndex == 7)
	{
		OutToolTip.Add(TEXT("Per curve's point color."));
		return;
	}
	else if (OutputIndex == 8)
	{
		OutToolTip.Add(TEXT("Per curve's point roughness."));
		return;
	}
	else if (OutputIndex == 9)
	{
		OutToolTip.Add(TEXT("Depth offset. Only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 10)
	{
		OutToolTip.Add(TEXT("Coverage mask value. Only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 11)
	{
		OutToolTip.Add(TEXT("Auxiliary data that is only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 12)
	{
		OutToolTip.Add(TEXT("Cards UVs that are only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 13)
	{
		OutToolTip.Add(TEXT("The group index of the curve."));
		return;
	}
	else if (OutputIndex == 14)
	{
		OutToolTip.Add(TEXT("Per curve's ambient occlusion."));
		return;
	}
	else if (OutputIndex == 15)
	{
		OutToolTip.Add(TEXT("The clump ID of the curve."));
		return;
	}

	Super::GetConnectorToolTip(InputIndex, INDEX_NONE, OutToolTip);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionHairColor
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionHairColor::UMaterialExpressionHairColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Color"), 1, 1, 1, 1, 0));
#endif
}

void UMaterialExpressionHairColor::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef MelaninValue = Em.InputDefaultFloat(&Melanin, 0.5f);
	const MIR::FValueRef RednessValue = Em.InputDefaultFloat(&Redness, 0.0f);
	const MIR::FValueRef DyeColorValue = Em.InputDefaultFloat3(&DyeColor, FVector3f(1.f, 1.f, 1.f));
	Em.Output(0, Em.HairColor(MelaninValue, RednessValue, DyeColorValue));
}

void UMaterialExpressionHairColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Hair Color"));
}

#endif // WITH_EDITOR
