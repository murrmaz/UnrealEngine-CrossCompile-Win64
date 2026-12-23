// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The distance field and noise expressions, which a cooker without Engine loads and translates.
// Each case translates a material with the new translator and reads the code the expression emits.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	FTranslation B4Translate(UMaterial& Material, UMaterialExpression* Expression, int32 OutputIndex = 0)
	{
		Material.GetEditorOnlyData()->Roughness.Connect(OutputIndex, Expression);
		FTranslation Translation = Translate(Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return Translation;
	}

	FString B4Caption(UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT(" "));
	}

	bool B4CanEdit(UMaterialExpression* Expression, const TCHAR* PropertyName)
	{
		const FProperty* Property = Expression->GetClass()->FindPropertyByName(PropertyName);
		REQUIRE(Property != nullptr);
		return Expression->CanEditChange(Property);
	}
}

// Saved materials and config name the classes and enums by their /Script/Engine paths.
TEST_CASE("MaterialBuild::Batch4DistanceNoise::The classes keep their Engine paths", "[MaterialBuild][Batch4DistanceNoise]")
{
	CHECK(UMaterialExpressionDistanceFieldApproxAO::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionDistanceFieldApproxAO"));
	CHECK(UMaterialExpressionDistanceFieldGradient::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionDistanceFieldGradient"));
	CHECK(UMaterialExpressionDistanceToNearestSurface::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionDistanceToNearestSurface"));
	CHECK(UMaterialExpressionNoise::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionNoise"));
	CHECK(UMaterialExpressionVectorNoise::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionVectorNoise"));
	CHECK(UMaterialExpressionSobol::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSobol"));
	CHECK(UMaterialExpressionTemporalSobol::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTemporalSobol"));

	const UEnum* NoiseEnum = StaticEnum<ENoiseFunction>();
	REQUIRE(NoiseEnum != nullptr);
	CHECK(NoiseEnum->GetPathName() == TEXT("/Script/Engine.ENoiseFunction"));
	const UEnum* VectorNoiseEnum = StaticEnum<EVectorNoiseFunction>();
	REQUIRE(VectorNoiseEnum != nullptr);
	CHECK(VectorNoiseEnum->GetPathName() == TEXT("/Script/Engine.EVectorNoiseFunction"));
}

TEST_CASE("MaterialBuild::Batch4DistanceNoise::The editor captions and defaults", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionNoise* Noise = AddExpression<UMaterialExpressionNoise>(*Material);
	UMaterialExpressionVectorNoise* VectorNoise = AddExpression<UMaterialExpressionVectorNoise>(*Material);

	CHECK(B4Caption(AddExpression<UMaterialExpressionDistanceFieldApproxAO>(*Material)) == TEXT("DistanceFieldApproxAO"));
	CHECK(B4Caption(AddExpression<UMaterialExpressionDistanceFieldGradient>(*Material)) == TEXT("DistanceFieldGradient"));
	CHECK(B4Caption(AddExpression<UMaterialExpressionDistanceToNearestSurface>(*Material)) == TEXT("DistanceToNearestSurface"));
	CHECK(B4Caption(AddExpression<UMaterialExpressionSobol>(*Material)) == TEXT("Sobol"));
	CHECK(B4Caption(AddExpression<UMaterialExpressionTemporalSobol>(*Material)) == TEXT("Temporal Sobol"));

	// The caption names the noise function by its display name.
	CHECK(B4Caption(Noise) == TEXT("Simplex - Texture Based Noise"));
	Noise->NoiseFunction = NOISEFUNCTION_VoronoiALU;
	CHECK(B4Caption(Noise) == TEXT("Voronoi Noise"));
	CHECK(B4Caption(VectorNoise) == TEXT("Cellnoise Vector Noise"));
	VectorNoise->NoiseFunction = VNF_CurlALU;
	CHECK(B4Caption(VectorNoise) == TEXT("Perlin Curl Vector Noise"));

	// The constructors set the defaults new nodes start with.
	const TStrongObjectPtr<UMaterial> Fresh = NewMaterial();
	const UMaterialExpressionNoise* DefaultNoise = AddExpression<UMaterialExpressionNoise>(*Fresh);
	CHECK(DefaultNoise->Scale == 1.0f);
	CHECK(DefaultNoise->Levels == 6);
	CHECK(DefaultNoise->Quality == 1);
	CHECK(DefaultNoise->OutputMin == -1.0f);
	CHECK(DefaultNoise->OutputMax == 1.0f);
	CHECK(DefaultNoise->LevelScale == 2.0f);
	CHECK(DefaultNoise->NoiseFunction == NOISEFUNCTION_SimplexTex);
	CHECK(DefaultNoise->bTurbulence);
	CHECK_FALSE(DefaultNoise->bTiling);
	CHECK(DefaultNoise->RepeatSize == 512);
	CHECK(DefaultNoise->MenuCategories.Num() == 1);
	const UMaterialExpressionVectorNoise* DefaultVectorNoise = AddExpression<UMaterialExpressionVectorNoise>(*Fresh);
	CHECK(DefaultVectorNoise->Quality == 1);
	CHECK(DefaultVectorNoise->NoiseFunction == VNF_CellnoiseALU);
	CHECK_FALSE(DefaultVectorNoise->bTiling);
	CHECK(DefaultVectorNoise->TileSize == 300);
	CHECK(DefaultVectorNoise->MenuCategories.Num() == 1);
}

TEST_CASE("MaterialBuild::Batch4DistanceNoise::The noise properties that apply to the chosen function are editable", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionNoise* Noise = AddExpression<UMaterialExpressionNoise>(*Material);

	// Only the Voronoi function has a quality, and the texture noises other than the gradient one cannot tile.
	Noise->NoiseFunction = NOISEFUNCTION_SimplexTex;
	CHECK_FALSE(B4CanEdit(Noise, TEXT("Quality")));
	CHECK_FALSE(B4CanEdit(Noise, TEXT("bTiling")));
	Noise->NoiseFunction = NOISEFUNCTION_VoronoiALU;
	CHECK(B4CanEdit(Noise, TEXT("Quality")));
	CHECK(B4CanEdit(Noise, TEXT("bTiling")));

	// The repeat size applies once the noise tiles.
	CHECK_FALSE(B4CanEdit(Noise, TEXT("RepeatSize")));
	Noise->bTiling = true;
	CHECK(B4CanEdit(Noise, TEXT("RepeatSize")));
	Noise->NoiseFunction = NOISEFUNCTION_GradientTex3D;
	CHECK_FALSE(B4CanEdit(Noise, TEXT("RepeatSize")));

	UMaterialExpressionVectorNoise* VectorNoise = AddExpression<UMaterialExpressionVectorNoise>(*Material);
	CHECK_FALSE(B4CanEdit(VectorNoise, TEXT("Quality")));
	CHECK_FALSE(B4CanEdit(VectorNoise, TEXT("TileSize")));
	VectorNoise->NoiseFunction = VNF_VoronoiALU;
	VectorNoise->bTiling = true;
	CHECK(B4CanEdit(VectorNoise, TEXT("Quality")));
	CHECK(B4CanEdit(VectorNoise, TEXT("TileSize")));
}

// The position pin is named after the space of its input.
TEST_CASE("MaterialBuild::Batch4DistanceNoise::The position pin is named by its origin", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionNoise* Noise = AddExpression<UMaterialExpressionNoise>(*Material);
	UMaterialExpressionVectorNoise* VectorNoise = AddExpression<UMaterialExpressionVectorNoise>(*Material);
	UMaterialExpressionDistanceFieldApproxAO* ApproxAO = AddExpression<UMaterialExpressionDistanceFieldApproxAO>(*Material);
	UMaterialExpressionDistanceFieldGradient* Gradient = AddExpression<UMaterialExpressionDistanceFieldGradient>(*Material);
	UMaterialExpressionDistanceToNearestSurface* Nearest = AddExpression<UMaterialExpressionDistanceToNearestSurface>(*Material);

	for (const EPositionOrigin Origin : { EPositionOrigin::Absolute, EPositionOrigin::CameraRelative })
	{
		const FName Expected = MaterialTranslation::GetWorldPositionInputName(Origin);
		Noise->WorldPositionOriginType = Origin;
		VectorNoise->WorldPositionOriginType = Origin;
		ApproxAO->WorldPositionOriginType = Origin;
		Gradient->WorldPositionOriginType = Origin;
		Nearest->WorldPositionOriginType = Origin;
		CHECK(Noise->GetInputName(0) == Expected);
		CHECK(VectorNoise->GetInputName(0) == Expected);
		CHECK(ApproxAO->GetInputName(0) == Expected);
		CHECK(Gradient->GetInputName(0) == Expected);
		CHECK(Nearest->GetInputName(0) == Expected);
	}
	CHECK(MaterialTranslation::GetWorldPositionInputName(EPositionOrigin::Absolute) != MaterialTranslation::GetWorldPositionInputName(EPositionOrigin::CameraRelative));
}

TEST_CASE("MaterialBuild::Batch4DistanceNoise::The noises translate to their HLSL functions", "[MaterialBuild][Batch4DistanceNoise]")
{
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionNoise* Noise = AddExpression<UMaterialExpressionNoise>(*Material);
		Noise->Levels = 3;
		Noise->NoiseFunction = NOISEFUNCTION_GradientALU;
		const FString Source = B4Translate(*Material, Noise).MaterialSource;
		CHECK(Source.Contains(TEXT("MaterialExpressionNoise(")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionVectorNoise* VectorNoise = AddExpression<UMaterialExpressionVectorNoise>(*Material);
		const FString Source = B4Translate(*Material, VectorNoise).MaterialSource;
		CHECK(Source.Contains(TEXT("MaterialExpressionVectorNoise(")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const FString Source = B4Translate(*Material, AddExpression<UMaterialExpressionSobol>(*Material)).MaterialSource;
		CHECK(Source.Contains(TEXT("SobolIndex(SobolPixel(")));
	}
	{
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		const FString Source = B4Translate(*Material, AddExpression<UMaterialExpressionTemporalSobol>(*Material)).MaterialSource;
		CHECK(Source.Contains(TEXT("SobolIndex(SobolPixel(uint2(Parameters.SvPosition.xy)")));
	}
}

// Without a connected index the Sobol point is the constant one, so another constant index gives another sequence point.
TEST_CASE("MaterialBuild::Batch4DistanceNoise::The Sobol constant index and seed reach the code", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionTemporalSobol* Sobol = AddExpression<UMaterialExpressionTemporalSobol>(*Material);
	const FString First = B4Translate(*Material, Sobol).MaterialSource;
	Sobol->ConstSeed = FVector2D(0.25, 0.5);
	const FString SeedOnly = B4Translate(*Material, Sobol).MaterialSource;
	CHECK(First != SeedOnly);
	Sobol->ConstIndex = 7;
	const FString Second = B4Translate(*Material, Sobol).MaterialSource;
	CHECK(SeedOnly != Second);

	// The line that calls the Sobol index carries the constant index.
	FString IndexLine;
	TArray<FString> Lines;
	Second.ParseIntoArrayLines(Lines);
	for (const FString& Line : Lines)
	{
		if (Line.Contains(TEXT("SobolIndex(SobolPixel(uint2(Parameters.SvPosition.xy)")))
		{
			IndexLine += Line.TrimStartAndEnd() + TEXT(" | ");
		}
	}
	INFO(IndexLine);
	CHECK(IndexLine.Contains(TEXT("7")));
}

// Whether the shader platform of the test has distance fields decides if the read is emitted or refused with an error.
TEST_CASE("MaterialBuild::Batch4DistanceNoise::The distance field reads are emitted or refused by the platform", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpression* Reads[] = {
		AddExpression<UMaterialExpressionDistanceToNearestSurface>(*Material),
		AddExpression<UMaterialExpressionDistanceFieldGradient>(*Material),
		AddExpression<UMaterialExpressionDistanceFieldApproxAO>(*Material),
	};
	const TCHAR* Functions[] = { TEXT("GetDistanceToNearestSurfaceGlobal"), TEXT("GetDistanceFieldGradientGlobal"), TEXT("CalculateDistanceFieldApproxAO") };

	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Reads); ++Index)
	{
		Material->GetEditorOnlyData()->Roughness.Connect(0, Reads[Index]);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		if (Translation.bSucceeded)
		{
			CHECK(Translation.MaterialSource.Contains(Functions[Index]));
		}
		else
		{
			CHECK(Translation.AllErrors().Contains(TEXT("DistanceField support")));
		}
	}
}

// The test program has no global distance field configuration, so the warning is always given.
TEST_CASE("MaterialBuild::Batch4DistanceNoise::The nearest surface warns when the global distance field is not configured", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const UMaterialExpressionDistanceToNearestSurface* Nearest = AddExpression<UMaterialExpressionDistanceToNearestSurface>(*Material);
	CHECK_FALSE(Nearest->GetConfigurationWarning().IsEmpty());
}

TEST_CASE("MaterialBuild::Batch4DistanceNoise::Changing the position origin rebuilds the graph node", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpression* Expressions[] = {
		AddExpression<UMaterialExpressionNoise>(*Material),
		AddExpression<UMaterialExpressionVectorNoise>(*Material),
		AddExpression<UMaterialExpressionDistanceFieldApproxAO>(*Material),
		AddExpression<UMaterialExpressionDistanceFieldGradient>(*Material),
		AddExpression<UMaterialExpressionDistanceToNearestSurface>(*Material),
	};

	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	for (UMaterialExpression* Expression : Expressions)
	{
		const int32 Before = Recording.NumReconstructedNodes;
		const FProperty* Origin = Expression->GetClass()->FindPropertyByName(TEXT("WorldPositionOriginType"));
		REQUIRE(Origin != nullptr);
		FPropertyChangedEvent Changed(const_cast<FProperty*>(Origin));
		Expression->PostEditChangeProperty(Changed);
		CHECK(Recording.NumReconstructedNodes == Before + 1);

		// Another property leaves the node alone.
		const FProperty* Desc = Expression->GetClass()->FindPropertyByName(TEXT("Desc"));
		REQUIRE(Desc != nullptr);
		FPropertyChangedEvent Other(const_cast<FProperty*>(Desc));
		Expression->PostEditChangeProperty(Other);
		CHECK(Recording.NumReconstructedNodes == Before + 1);
	}
}

TEST_CASE("MaterialBuild::Batch4DistanceNoise::The noise takes a camera relative position", "[MaterialBuild][Batch4DistanceNoise]")
{
	const TStrongObjectPtr<UMaterial> Absolute = NewMaterial();
	UMaterialExpressionNoise* AbsoluteNoise = AddExpression<UMaterialExpressionNoise>(*Absolute);
	const FString AbsoluteSource = B4Translate(*Absolute, AbsoluteNoise).MaterialSource;

	const TStrongObjectPtr<UMaterial> Relative = NewMaterial();
	UMaterialExpressionNoise* RelativeNoise = AddExpression<UMaterialExpressionNoise>(*Relative);
	RelativeNoise->WorldPositionOriginType = EPositionOrigin::CameraRelative;
	const FString RelativeSource = B4Translate(*Relative, RelativeNoise).MaterialSource;

	CHECK(AbsoluteSource != RelativeSource);
}

}

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
