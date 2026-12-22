// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The texture sample parameter expressions and the texture object expressions, which the cooker of a game without Engine
// loads. Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation. The textures they start
// with come from the engine host, which loads them only with Engine.

#include "Materials/MaterialExpressionTextureSampleParameter.h"

#if WITH_EDITOR
#include "AssetRegistry/AssetData.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/VolumeTexture.h"
#include "HAL/IConsoleManager.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialExpressionAntialiasedTextureMask.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionParticleSubUV.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameter2DArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterCubeArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "UObject/UObjectGlobals.h"
#include <atomic>

namespace UE::MaterialBuild::Private
{

// The texture classes of Engine that MaterialBuild cannot name.
enum class EEngineTextureClass : uint8
{
	Texture2DArray,
	TextureCubeArray,
	TextureRenderTarget2DArray,
	TextureRenderTargetCube,
	TextureRenderTargetVolume,
	Num
};

// The Engine texture class Which, or null without Engine. A found class is kept, since native classes are never
// unloaded; a class not found is looked up again on the next call, in case Engine loads later.
static UClass* FindEngineTextureClass(EEngineTextureClass Which)
{
	static const TCHAR* const ClassNames[] =
	{
		TEXT("Texture2DArray"),
		TEXT("TextureCubeArray"),
		TEXT("TextureRenderTarget2DArray"),
		TEXT("TextureRenderTargetCube"),
		TEXT("TextureRenderTargetVolume"),
	};
	static_assert(UE_ARRAY_COUNT(ClassNames) == static_cast<int32>(EEngineTextureClass::Num));
	static std::atomic<UClass*> FoundClasses[UE_ARRAY_COUNT(ClassNames)];

	const int32 Index = static_cast<int32>(Which);
	UClass* Class = FoundClasses[Index].load(std::memory_order_acquire);
	if (!Class)
	{
		Class = FindObject<UClass>(FTopLevelAssetPath(TEXT("/Script/Engine"), ClassNames[Index]));
		FoundClasses[Index].store(Class, std::memory_order_release);
	}
	return Class;
}

// Whether AssetData is an asset of the Engine texture class Which.
static bool IsEngineTextureAsset(const FAssetData& AssetData, EEngineTextureClass Which)
{
	const UClass* Class = FindEngineTextureClass(Which);
	return Class && AssetData.IsInstanceOf(Class);
}

// Whether Texture is of the Engine texture class Which.
static bool IsEngineTexture(const UTexture* Texture, EEngineTextureClass Which)
{
	const UClass* Class = FindEngineTextureClass(Which);
	return Texture && Class && Texture->IsA(Class);
}

} // namespace UE::MaterialBuild::Private

//
//  UMaterialExpressionTextureSampleParameter
//
UMaterialExpressionTextureSampleParameter::UMaterialExpressionTextureSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
	bShowTextureInputPin = false;
}

void UMaterialExpressionTextureSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Texture Param"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionTextureSampleParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

FString UMaterialExpressionTextureSampleParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionTextureSampleParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

void UMaterialExpressionTextureSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

bool UMaterialExpressionTextureSampleParameter::SetParameterValue(FName InParameterName, UTexture* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (Texture != InValue)
		{
			Texture = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Texture));
			}
		}
		return true;
	}
	return false;
}

bool UMaterialExpressionTextureSampleParameter::TextureIsValid(UTexture* /*InTexture*/, FString& OutMessage)
{
	OutMessage = TEXT("Invalid texture type");
	return false;
}

void UMaterialExpressionTextureSampleParameter::SetDefaultTexture()
{
	// Does nothing in the base case...
}

void UMaterialExpressionTextureSampleParameter::Build(FMaterialEmitter& Em)
{
	BuildTextureSampleParameter(Em);
}

void UMaterialExpressionTextureSampleParameter::BuildTextureSampleParameter(FMaterialEmitter& Em)
{
	FString ErrorMessage;
	if (!TextureIsValid(Texture, ErrorMessage))
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *ErrorMessage);
	}

	MIR::FValueRef ParameterValue = MaterialTranslation::BuildParameterValue(Em, this, { .SamplerType = SamplerType });
	UE_MIR_CHECK(Em, ParameterValue);

	// Named parameter nodes ignore the AutomaticViewMipBias pin and use the property (legacy parity)
	const bool bHasParameterName = GetParameterName().IsValid() && !GetParameterName().IsNone();
	BuildTextureSampleExpression(Em, ParameterValue, SamplerType, /*bMarkPotentiallyManipulateTexCoords=*/true, /*bAutomaticViewMipBiasFromProperty=*/bHasParameterName);
}

void UMaterialExpressionTextureSampleParameter::BuildTextureSampleParameterWithCoordinatesInput(FMaterialEmitter& Em)
{
	MIR::FValueRef CoordinatesValue = Em.Input(&Coordinates);
	UE_MIR_CHECK(Em, CoordinatesValue);

	BuildTextureSampleParameter(Em);
}

//
//  UMaterialExpressionTextureSampleParameter2D
//
UMaterialExpressionTextureSampleParameter2D::UMaterialExpressionTextureSampleParameter2D(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Texture = UE::MaterialBuild::GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D);
}

void UMaterialExpressionTextureSampleParameter2D::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Param2D"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionTextureSampleParameter2D::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	const bool bRequiresVirtualTexture = IsVirtualSamplerType(SamplerType);
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires Texture2D");
		return false;
	}
	else if (!(InTexture->GetMaterialType() & (MCT_Texture2D | MCT_TextureExternal | MCT_TextureVirtual)))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires Texture2D"), *InTexture->GetClass()->GetName());
		return false;
	}
	else if (bRequiresVirtualTexture && !InTexture->VirtualTextureStreaming)
	{
		OutMessage = TEXT("Sampler requires VirtualTexture");
		return false;
	}
	else if (!bRequiresVirtualTexture && InTexture->VirtualTextureStreaming)
	{
		OutMessage = TEXT("Sampler requires non-VirtualTexture");
		return false;
	}

	return true;
}

void UMaterialExpressionTextureSampleParameter2D::SetDefaultTexture()
{
	Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/DefaultTexture.DefaultTexture"), nullptr, LOAD_None, nullptr);
}

bool UMaterialExpressionTextureSampleParameter2D::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	using namespace UE::MaterialBuild::Private;

	// There are potentially other UTexture derived class that we don't have knowledge of that we need to keep in the filter (i.e. UMediaTexture)
	// So we can't simply filter all non-UTexture2D classes here, instead we are going to remove those that we know should never pass the test
	return
		!IsEngineTextureAsset(AssetData, EEngineTextureClass::Texture2DArray) &&
		!AssetData.IsInstanceOf(UTextureCube::StaticClass()) &&
		!IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureCubeArray) &&
		!AssetData.IsInstanceOf(UVolumeTexture::StaticClass()) &&
		!IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureRenderTarget2DArray) &&
		!IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureRenderTargetCube) &&
		!IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureRenderTargetVolume);
}

//
//  UMaterialExpressionTextureSampleParameterSubUV
//
void UMaterialExpressionTextureSampleParameterSubUV::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Parameter SubUV"));
}

bool UMaterialExpressionTextureSampleParameterSubUV::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	return UMaterialExpressionTextureSampleParameter2D::TextureIsValid(InTexture, OutMessage);
}

void UMaterialExpressionParticleSubUV::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Particle SubUV"));
}

// Particle UVs replace the coordinates of a normal texture sample. Blending reads two frames.
void UMaterialExpressionParticleSubUV::Build(FMaterialEmitter& Em)
{
	EMaterialSamplerType ReadSamplerType;
	MIR::FValueRef TextureValue = BuildTextureValue(Em, ReadSamplerType);
	UE_MIR_CHECK(Em, TextureValue);
	if (!TextureValue)
	{
		return;
	}

	MaterialTranslation::BuildParticleSubUV(Em, this, TextureValue, ReadSamplerType, bBlend, {});
}

// Similar to UMaterialExpressionParticleSubUV, but the texture comes from a parameter, rather than a local or object texture reference.
void UMaterialExpressionTextureSampleParameterSubUV::Build(FMaterialEmitter& Em)
{
	FMaterialParameterMetadata Metadata;
	UE_MIR_CHECK(Em, MaterialTranslation::GetMaterialExpressionParameterMetadata(Em, this, Metadata));

	FString ErrorMessage;
	if (!TextureIsValid(Metadata.Value.Texture, ErrorMessage))
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *ErrorMessage);
	}

	MIR::FValueRef ParameterValue = Em.Parameter(GetParameterName(), Metadata, { .SamplerType = SamplerType });
	UE_MIR_CHECK(Em, ParameterValue);

	// while this expression does provide a TextureCoordinate input pin, it is, and has always been, ignored.  And only
	// supports using UV0.  Further, in order to support non-vertex fetch implementations we need to be sure to register
	// the use of the first texture slot
	MIR::FValueRef DummyDependency = Em.TexCoord(0);

	MaterialTranslation::BuildParticleSubUV(Em, this, ParameterValue, SamplerType, bBlend, DummyDependency);
}

//
//  UMaterialExpressionAntialiasedTextureMask
//
UMaterialExpressionAntialiasedTextureMask::UMaterialExpressionAntialiasedTextureMask(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// The default texture comes from the constructor of UMaterialExpressionTextureSampleParameter2D.
	ParameterName = NAME_None;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
}

void UMaterialExpressionAntialiasedTextureMask::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("AAMasked Param2D"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionAntialiasedTextureMask::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires Texture2D");
		return false;
	}
	// Doesn't allow virtual/external textures here
	else if (!(InTexture->GetMaterialType() & MCT_Texture2D))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires Texture2D"), *InTexture->GetClass()->GetName());
		return false;
	}

	return true;
}

void UMaterialExpressionAntialiasedTextureMask::SetDefaultTexture()
{
	Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/DefaultTexture.DefaultTexture"), nullptr, LOAD_None, nullptr);
}

// Inherits from UMaterialExpressionTextureSample, but does extra math on the sample afterwards.  Note that this was an HLSL utility function in the
// original translator, but uses ops here.  The main advantage of the ops version is that it uses the standard texture sampling code path, rather than
// sampling the texture in the utility function, meaning it supports all sampling features (the original would break if using non-standard sampling).
void UMaterialExpressionAntialiasedTextureMask::Build(FMaterialEmitter& Em)
{
	// Check if a texture is assigned and the right type.
	FString ErrorMessage;
	if (!TextureIsValid(Texture, ErrorMessage))
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *ErrorMessage);
	}

	MIR::FValueRef TexCoords = Em.InputDefault(&Coordinates, [&Em, this] { return Em.TexCoord(ConstCoordinate); });

	EMaterialSamplerType ReadSamplerType;
	MIR::FValueRef TextureValue = BuildTextureValue(Em, ReadSamplerType, /*bLegacyIgnoresTextureObject=*/ true);
	UE_MIR_CHECK(Em, TextureValue);
	if (!TexCoords)
	{
		return;
	}
	MIR::FValueRef Sample1 = BuildTextureSample(Em, TextureValue, ReadSamplerType, TexCoords, /*bAutomaticViewMipBias=*/ false);

	MIR::FValueRef ThresholdConst = Em.ConstantFloat(Threshold);

	// Logic below ported from the AntialiasedTextureMask HLSL function.
	Sample1 = Em.Subscript(Sample1, FMath::Clamp(Channel, 0, 3));

	MIR::FValueRef TexDDLength = Em.Max(Em.Abs(Em.PartialDerivative(Sample1, MIR::EDerivativeAxis::X)), Em.Abs(Em.PartialDerivative(Sample1, MIR::EDerivativeAxis::Y)));
	MIR::FValueRef Top = Em.Subtract(Sample1, ThresholdConst);
	Em.Output(0, Em.Add(Em.Divide(Top, TexDDLength), ThresholdConst));
}

//
//  UMaterialExpressionTextureSampleParameterCube
//
UMaterialExpressionTextureSampleParameterCube::UMaterialExpressionTextureSampleParameterCube(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Texture = UE::MaterialBuild::GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::TextureCube);
}

void UMaterialExpressionTextureSampleParameterCube::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ParamCube"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionTextureSampleParameterCube::Build(FMaterialEmitter& Em)
{
	BuildTextureSampleParameterWithCoordinatesInput(Em);
}

bool UMaterialExpressionTextureSampleParameterCube::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires TextureCube");
		return false;
	}
	else if (!(InTexture->GetMaterialType() & MCT_TextureCube))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires TextureCube"), *InTexture->GetClass()->GetName());
		return false;
	}

	return true;
}

void UMaterialExpressionTextureSampleParameterCube::SetDefaultTexture()
{
	Texture = LoadObject<UTextureCube>(nullptr, TEXT("/Engine/EngineResources/DefaultTextureCube.DefaultTextureCube"), nullptr, LOAD_None, nullptr);
}

bool UMaterialExpressionTextureSampleParameterCube::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	return AssetData.IsInstanceOf(UTextureCube::StaticClass()) || UE::MaterialBuild::Private::IsEngineTextureAsset(AssetData, UE::MaterialBuild::Private::EEngineTextureClass::TextureRenderTargetCube);
}

UMaterialExpressionTextureSampleParameterVolume::UMaterialExpressionTextureSampleParameterVolume(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Texture = UE::MaterialBuild::GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::VolumeTexture);
}

void UMaterialExpressionTextureSampleParameterVolume::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ParamVolume"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionTextureSampleParameterVolume::Build(FMaterialEmitter& Em)
{
	BuildTextureSampleParameterWithCoordinatesInput(Em);
}

bool UMaterialExpressionTextureSampleParameterVolume::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires VolumeTexture");
		return false;
	}
	if (!(InTexture->GetMaterialType() & MCT_VolumeTexture))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires VolumeTexture"), *InTexture->GetClass()->GetName());
		return false;
	}
	return true;
}

void UMaterialExpressionTextureSampleParameterVolume::SetDefaultTexture()
{
	Texture = LoadObject<UVolumeTexture>(nullptr, TEXT("/Engine/EngineResources/DefaultVolumeTexture.DefaultVolumeTexture"), nullptr, LOAD_None, nullptr);
}

bool UMaterialExpressionTextureSampleParameterVolume::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	using namespace UE::MaterialBuild::Private;
	return AssetData.IsInstanceOf(UVolumeTexture::StaticClass()) || IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureRenderTargetVolume);
}

//
//  UMaterialExpressionTextureSampleParameter2DArray
//
void UMaterialExpressionTextureSampleParameter2DArray::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Param2DArray"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionTextureSampleParameter2DArray::Build(FMaterialEmitter& Em)
{
	BuildTextureSampleParameterWithCoordinatesInput(Em);
}

bool UMaterialExpressionTextureSampleParameter2DArray::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires Texture2DArray");
		return false;
	}
	else if (!(InTexture->GetMaterialType() & MCT_Texture2DArray))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires Texture2DArray"), *InTexture->GetClass()->GetName());
		return false;
	}

	return true;
}

bool UMaterialExpressionTextureSampleParameter2DArray::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	using namespace UE::MaterialBuild::Private;
	return IsEngineTextureAsset(AssetData, EEngineTextureClass::Texture2DArray) || IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureRenderTarget2DArray);
}

bool UMaterialExpressionTextureSampleParameter2DArray::IsAllowedIn(const UObject* MaterialOrFunction) const
{
	// Engine registers the variable, which defaults to on, so it does not exist for a cooker without Engine.
	const TConsoleVariableData<int32>* AllowTextureArrayAssetCreationVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.AllowTexture2DArrayCreation"));
	if (AllowTextureArrayAssetCreationVar && AllowTextureArrayAssetCreationVar->GetValueOnGameThread() == 0)
	{
		return false;
	}

	return Super::IsAllowedIn(MaterialOrFunction);
}

const TCHAR* UMaterialExpressionTextureSampleParameter2DArray::GetRequirements()
{
	return TEXT("Requires Texture2DArray");
}

//
//  UMaterialExpressionTextureSampleParameterCubeArray
//
void UMaterialExpressionTextureSampleParameterCubeArray::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ParamCubeArray"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionTextureSampleParameterCubeArray::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Found NULL, requires TextureCubeArray");
		return false;
	}
	else if (!(InTexture->GetMaterialType() & MCT_TextureCubeArray))
	{
		OutMessage = FString::Printf(TEXT("Found %s, requires TextureCubeArray"), *InTexture->GetClass()->GetName());
		return false;
	}

	return true;
}

bool UMaterialExpressionTextureSampleParameterCubeArray::IsAllowedTextureAsset(const FAssetData& AssetData) const
{
	using namespace UE::MaterialBuild::Private;
	return IsEngineTextureAsset(AssetData, EEngineTextureClass::TextureCubeArray);
}

const TCHAR* UMaterialExpressionTextureSampleParameterCubeArray::GetRequirements()
{
	return TEXT("Requires TextureCubeArray");
}

//
//  UMaterialExpressionTextureObjectParameter
//
UMaterialExpressionTextureObjectParameter::UMaterialExpressionTextureObjectParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Texture = UE::MaterialBuild::GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D);

	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	// Hide the texture coordinate input
	CachedInputs.Empty();
}

bool UMaterialExpressionTextureObjectParameter::TextureIsValid(UTexture* InTexture, FString& OutMessage)
{
	if (!InTexture)
	{
		OutMessage = TEXT("Requires valid texture");
		return false;
	}

	return true;
}

void UMaterialExpressionTextureObjectParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Param Tex Object"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionTextureObjectParameter::Build(FMaterialEmitter& Em)
{
	FString ErrorMessage;
	if (!TextureIsValid(Texture, ErrorMessage))
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *ErrorMessage);
	}

	Em.Output(0, MaterialTranslation::BuildParameterValue(Em, this, { .SamplerType = SamplerType }));
}

//
//  UMaterialExpressionTextureObject
//
UMaterialExpressionTextureObject::UMaterialExpressionTextureObject(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Texture = UE::MaterialBuild::GetEngineHost().GetMaterialExpressionDefaultTexture(EMaterialExpressionDefaultTexture::Texture2D);

	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	bCollapsed = false;
}

void UMaterialExpressionTextureObject::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Texture))
	{
		if (Texture)
		{
			AutoSetSampleType();
			UE::MaterialBuild::GetEngineHost().ForcePropertyWindowRebuild(*this);
		}
	}
}

void UMaterialExpressionTextureObject::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Texture Object"));
}

EMaterialValueType UMaterialExpressionTextureObject::GetOutputValueType(int32 OutputIndex)
{
	using namespace UE::MaterialBuild::Private;

	if (Cast<UTextureCube>(Texture) != nullptr)
	{
		return MCT_TextureCube;
	}
	else if (IsEngineTexture(Texture, EEngineTextureClass::Texture2DArray))
	{
		return MCT_Texture2DArray;
	}
	else if (IsEngineTexture(Texture, EEngineTextureClass::TextureCubeArray))
	{
		return MCT_TextureCubeArray;
	}
	else if (Cast<UVolumeTexture>(Texture) != nullptr)
	{
		return MCT_VolumeTexture;
	}
	else
	{
		return MCT_Texture2D;
	}
}

void UMaterialExpressionTextureObject::Build(FMaterialEmitter& Em)
{
	if (!Texture)
	{
		UE_MIR_ERROR(Em, TEXT("No texture specified for this expression."));
	}
	// Non-parameter texture reference: emit a nameless uniform (NAME_None) so material instance overrides don't bind to it.
	Em.Output(0, Em.TextureUniform(NAME_None, Texture, SamplerType));
}
#endif // WITH_EDITOR
