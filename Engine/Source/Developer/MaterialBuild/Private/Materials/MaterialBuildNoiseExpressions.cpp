// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The noise and Sobol sequence expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionVectorNoise.h"

#if WITH_EDITOR
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Materials/Translation/NoiseTranslation.h"
#include "MIR/MIREmitter.h"

#define LOCTEXT_NAMESPACE "MaterialExpressionNoise"

using MIR::FValueRef;

//
//	UMaterialExpressionNoise
//
UMaterialExpressionNoise::UMaterialExpressionNoise(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Structure to hold one-time initialization
	struct FConstructorStatics
	{
		FText NAME_Utility;
		FConstructorStatics()
			: NAME_Utility(LOCTEXT("Utility", "Utility"))
		{
		}
	};
	static FConstructorStatics ConstructorStatics;

	Scale = 1.0f;
	Levels = 6;
	Quality = 1;
	OutputMin = -1.0f;
	OutputMax = 1.0f;
	LevelScale = 2.0f;
	NoiseFunction = NOISEFUNCTION_SimplexTex;
	bTurbulence = true;
	bTiling = false;
	RepeatSize = 512;

	MenuCategories.Add(ConstructorStatics.NAME_Utility);

}

bool UMaterialExpressionNoise::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		FName PropertyFName = InProperty->GetFName();

		bool bTilableNoiseType = NoiseFunction == NOISEFUNCTION_GradientALU || NoiseFunction == NOISEFUNCTION_ValueALU
			|| NoiseFunction == NOISEFUNCTION_GradientTex || NoiseFunction == NOISEFUNCTION_VoronoiALU;

		bool bSupportsQuality = (NoiseFunction == NOISEFUNCTION_VoronoiALU);

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionNoise, bTiling))
		{
			bIsEditable = bTilableNoiseType;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionNoise, RepeatSize))
		{
			bIsEditable = bTilableNoiseType && bTiling;
		}

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionNoise, Quality))
		{
			bIsEditable = bSupportsQuality;
		}
	}

	return bIsEditable;
}

FName UMaterialExpressionNoise::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionNoise::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionNoise::GetCaption(TArray<FString>& OutCaptions) const
{
	const UEnum* NFEnum = StaticEnum<ENoiseFunction>();
	check(NFEnum);
	OutCaptions.Add(NFEnum->GetDisplayNameTextByValue(NoiseFunction).ToString());
	OutCaptions.Add(TEXT("Noise"));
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
		PositionInput = Em.TransformVector(PositionInput, MCB_TranslatedWorld, MCB_World, true, {}, {});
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

//
//	UMaterialExpressionVectorNoise
//
UMaterialExpressionVectorNoise::UMaterialExpressionVectorNoise(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Structure to hold one-time initialization
	struct FConstructorStatics
	{
		FText NAME_Utility;
		FConstructorStatics()
			: NAME_Utility(LOCTEXT("Utility", "Utility"))
		{
		}
	};
	static FConstructorStatics ConstructorStatics;

	Quality = 1;
	NoiseFunction = VNF_CellnoiseALU;
	bTiling = false;
	TileSize = 300;

	MenuCategories.Add(ConstructorStatics.NAME_Utility);
}

bool UMaterialExpressionVectorNoise::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		FName PropertyFName = InProperty->GetFName();

		bool bSupportsQuality = (NoiseFunction == VNF_VoronoiALU);

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorNoise, TileSize))
		{
			bIsEditable = bTiling;
		}

		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionVectorNoise, Quality))
		{
			bIsEditable = bSupportsQuality;
		}
	}

	return bIsEditable;
}

FName UMaterialExpressionVectorNoise::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionVectorNoise::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionVectorNoise::GetCaption(TArray<FString>& OutCaptions) const
{
	const UEnum* VNFEnum = StaticEnum<EVectorNoiseFunction>();
	check(VNFEnum);
	OutCaptions.Add(VNFEnum->GetDisplayNameTextByValue(NoiseFunction).ToString());
	OutCaptions.Add(TEXT("Vector Noise"));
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
		PositionInput = Em.TransformVector(PositionInput, MCB_TranslatedWorld, MCB_World, true, {}, {});
	}

	Em.Output(0, MaterialTranslation::EmitVectorNoise(Em, PositionInput, NoiseFunction, Quality, bTiling, static_cast<float>(TileSize)));
}

//
//	UMaterialExpressionSobol
//
void UMaterialExpressionSobol::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Sobol"));
}

void UMaterialExpressionSobol::Build(FMaterialEmitter& Em)
{
	const FValueRef CellValue = Em.InputDefaultFloat2(&Cell, { 0.f, 0.f });
	const FValueRef IndexValue = Em.InputDefaultInt(&Index, ConstIndex);
	const FValueRef SeedValue = Em.InputDefaultFloat2(&Seed, { (float)ConstSeed.X, (float)ConstSeed.Y });
	Em.Output(0, MaterialTranslation::EmitSobol(Em, CellValue, IndexValue, SeedValue));
}

//
//	UMaterialExpressionTemporalSobol
//
void UMaterialExpressionTemporalSobol::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Temporal Sobol"));
}

void UMaterialExpressionTemporalSobol::Build(FMaterialEmitter& Em)
{
	const FValueRef IndexValue = Em.InputDefaultInt(&Index, ConstIndex);
	const FValueRef SeedValue = Em.InputDefaultFloat2(&Seed, { (float)ConstSeed.X, (float)ConstSeed.Y });
	Em.Output(0, MaterialTranslation::EmitTemporalSobol(Em, IndexValue, SeedValue));
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
