// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/Texture2D.h"
#include "Engine/VolumeTexture.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionParticleSubUV.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "TestHarness.h"

namespace UE::MaterialBuild::Tests::Translation
{

TEST_CASE("MaterialBuild::ParticleTexture::Particle channels and volume validation", "[MaterialBuild][ParticleTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(*Material);
	CHECK(Sample->GetClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionParticleSubUV"));
	CHECK(Sample->bBlend);
	CHECK(Sample->GetWidth() == ME_STD_THUMBNAIL_SZ + ME_STD_BORDER * 2);
	CHECK(Sample->GetLabelPadding() == 8);
	TArray<FString> Captions;
	Sample->GetCaption(Captions);
	REQUIRE(Captions.Num() == 1);
	CHECK(Captions[0] == TEXT("Particle SubUV"));
	const int32 ExpectedMasks[] = { 7, 1, 2, 4, 8, 15 };
	REQUIRE(Sample->Outputs.Num() == UE_ARRAY_COUNT(ExpectedMasks));
	for (int32 Index = 0; Index < Sample->Outputs.Num(); ++Index)
	{
		const FExpressionOutput& Output = Sample->Outputs[Index];
		const int32 Mask = Output.MaskR | (Output.MaskG << 1) | (Output.MaskB << 2) | (Output.MaskA << 3);
		CHECK(Mask == ExpectedMasks[Index]);
	}

	auto* Volume = AddExpression<UMaterialExpressionTextureSampleParameterVolume>(*Material);
	CHECK(Volume->GetClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionTextureSampleParameterVolume"));
	Volume->ParameterName = TEXT("Density");
	Captions.Reset();
	Volume->GetCaption(Captions);
	REQUIRE(Captions.Num() == 2);
	CHECK(Captions[0] == TEXT("ParamVolume"));
	CHECK(Captions[1] == TEXT("'Density'"));
	FString Error;
	CHECK_FALSE(Volume->TextureIsValid(nullptr, Error));
	CHECK(Error == TEXT("Found NULL, requires VolumeTexture"));
	CHECK_FALSE(Volume->TextureIsValid(NewObject<UTexture2D>(), Error));
	CHECK(Error == TEXT("Found Texture2D, requires VolumeTexture"));
	CHECK(Volume->TextureIsValid(NewObject<UVolumeTexture>(), Error));
}

TEST_CASE("MaterialBuild::ParticleTexture::Only blended samples read the second frame", "[MaterialBuild][ParticleTexture]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(*Material);
	Sample->Texture = NewObject<UTexture2D>();
	Sample->AutoSetSampleType();
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sample);

	// Ignore references in the shader template by comparing against a graph without a sample.
	const FTranslation Empty = Translate(*NewMaterial());
	REQUIRE(Empty.bSucceeded);
	const auto Count = [](const FString& Source, const TCHAR* Fragment)
	{
		int32 Matches = 0;
		for (int32 Pos = Source.Find(Fragment, ESearchCase::CaseSensitive); Pos != INDEX_NONE; Pos = Source.Find(Fragment, ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos + 1))
		{
			++Matches;
		}
		return Matches;
	};
	for (bool bBlend : { false, true })
	{
		Sample->bBlend = bBlend;
		Sample->AutomaticViewMipBias = true;
		const FTranslation Result = Translate(*Material);
		INFO(Result.AllErrors());
		REQUIRE(Result.bSucceeded);
		const auto Added = [&](const TCHAR* Fragment)
		{
			return Count(Result.MaterialSource, Fragment) - Count(Empty.MaterialSource, Fragment);
		};
		CHECK(Added(TEXT("Parameters.Particle.SubUVCoords[0]")) > 0);
		CHECK((Added(TEXT("Parameters.Particle.SubUVCoords[1]")) > 0) == bBlend);
		CHECK((Added(TEXT("Parameters.Particle.SubUVLerp")) > 0) == bBlend);

		Sample->AutomaticViewMipBias = false;
		const FTranslation WithoutBias = Translate(*Material);
		REQUIRE(WithoutBias.bSucceeded);
		CHECK(WithoutBias.MaterialSource.Equals(Result.MaterialSource, ESearchCase::CaseSensitive));
	}
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif
