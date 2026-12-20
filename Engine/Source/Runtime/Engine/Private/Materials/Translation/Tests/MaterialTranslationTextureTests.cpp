// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AssetRegistry/AssetData.h"
#include "Engine/Engine.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/TextureRenderTargetVolume.h"
#include "Engine/VolumeTexture.h"
#include "HAL/IConsoleManager.h"
#include "MaterialShared.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAntialiasedTextureMask.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionParticleSubUV.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "Materials/MaterialTranslatorProfile.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Misc/Optional.h"
#include "Misc/ScopedCVar.h"
#include "StaticParameterSet.h"
#include "UObject/StrongObjectPtr.h"

// A texture parameter sampled twice is one entry of the uniform table, named after the parameter.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationTextureParameterDedupeTest,
	"System.Engine.Materials.Translation.Texture.ParameterSampledTwice",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationTextureParameterDedupeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	UTEST_TRUE(TEXT("The engine default texture exists"), GEngine->DefaultTexture != nullptr);
	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionTextureSampleParameter2D* Samples[2] = {};
	for (UMaterialExpressionTextureSampleParameter2D*& Sample : Samples)
	{
		Sample = AddExpression<UMaterialExpressionTextureSampleParameter2D>(*Material);
		Sample->ParameterName = TEXT("Albedo");
		Sample->Texture = GEngine->DefaultTexture;
		Sample->AutoSetSampleType();
	}

	UMaterialExpressionAdd* Sum = AddExpression<UMaterialExpressionAdd>(*Material);
	Sum->A.Connect(0, Samples[0]);
	Sum->B.Connect(0, Samples[1]);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sum);
	Material->UpdateCachedExpressionData();

	FTranslation Translation;
	UTEST_TRUE(TEXT("The material translates"), Translation.TranslateOrError(*this, *Material));

	const auto& Entries = Translation.CompilationOutput.UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D];
	UTEST_EQUAL(TEXT("Two samples of one parameter are one table entry"), Entries.Num(), 1);
	UTEST_EQUAL(TEXT("The entry is named after the parameter"), Entries[0].ParameterInfo.GetName(), FName(TEXT("Albedo")));
	return true;
}

// Each texture parameter class registers under its own entry type of the table, which selects the sampler the shader uses.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationTextureParameterTypesTest,
	"System.Engine.Materials.Translation.Texture.ParameterTypes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationTextureParameterTypesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	UTextureCube* Cube = LoadObject<UTextureCube>(nullptr, TEXT("/Engine/EngineResources/DefaultTextureCube.DefaultTextureCube"));
	UTEST_NOT_NULL(TEXT("The engine cube texture loads"), Cube);
	UVolumeTexture* Volume = LoadObject<UVolumeTexture>(nullptr, TEXT("/Engine/EngineResources/DefaultVolumeTexture.DefaultVolumeTexture"));
	UTEST_NOT_NULL(TEXT("The engine volume texture loads"), Volume);

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionTextureSampleParameterCube* CubeSample = AddExpression<UMaterialExpressionTextureSampleParameterCube>(*Material);
	CubeSample->ParameterName = TEXT("Sky");
	CubeSample->Texture = Cube;
	CubeSample->AutoSetSampleType();
	CubeSample->Coordinates.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(*Material));

	UMaterialExpressionTextureSampleParameterVolume* VolumeSample = AddExpression<UMaterialExpressionTextureSampleParameterVolume>(*Material);
	VolumeSample->ParameterName = TEXT("Density");
	UTEST_TRUE(TEXT("Volume parameter starts with the default volume"), VolumeSample->Texture == Volume);
	VolumeSample->Texture = nullptr;
	VolumeSample->SetDefaultTexture();
	UTEST_TRUE(TEXT("Reset restores the default volume"), VolumeSample->Texture == Volume);
	UTEST_TRUE(TEXT("Volume texture assets are accepted"), VolumeSample->IsAllowedTextureAsset(FAssetData(Volume)));
	UTEST_TRUE(TEXT("Volume render target assets are accepted"), VolumeSample->IsAllowedTextureAsset(FAssetData(NewObject<UTextureRenderTargetVolume>())));
	UTEST_FALSE(TEXT("Cube assets are rejected"), VolumeSample->IsAllowedTextureAsset(FAssetData(Cube)));
	VolumeSample->AutoSetSampleType();
	VolumeSample->Coordinates.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(*Material));

	UMaterialExpressionAdd* Sum = AddExpression<UMaterialExpressionAdd>(*Material);
	Sum->A.Connect(0, CubeSample);
	Sum->B.Connect(0, VolumeSample);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Sum);
	Material->UpdateCachedExpressionData();

	FTranslation Translation;
	UTEST_TRUE(TEXT("The material translates"), Translation.TranslateOrError(*this, *Material));

	const FMaterialUniformTable& Table = Translation.CompilationOutput.UniformTable;
	const auto& Cubes = Table.TextureParameters[(uint32)EMaterialTextureParameterType::Cube];
	UTEST_EQUAL(TEXT("One cube entry"), Cubes.Num(), 1);
	UTEST_EQUAL(TEXT("The cube entry is the cube parameter"), Cubes[0].ParameterInfo.GetName(), FName(TEXT("Sky")));

	const auto& Volumes = Table.TextureParameters[(uint32)EMaterialTextureParameterType::Volume];
	UTEST_EQUAL(TEXT("One volume entry"), Volumes.Num(), 1);
	UTEST_EQUAL(TEXT("The volume entry is the volume parameter"), Volumes[0].ParameterInfo.GetName(), FName(TEXT("Density")));

	UTEST_EQUAL(TEXT("Neither is a 2D entry"), Table.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D].Num(), 0);
	return true;
}

namespace MaterialTranslationTextureNodeTests
{
	using namespace UE::MaterialTranslationTests;

	/** Translates Material with the translator its profile selects, and returns whether it succeeded and the errors of both translators. */
	static bool TranslateWithProfile(UMaterial& Material, TArray<FString>& OutErrors)
	{
		FMaterialResource Resource;
		Resource.SetMaterial(&Material, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);

		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);

		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GMaxRHIFeatureLevel;
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &OutErrors;
		Params.bForceDisableTranslationDDC = true;

		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		const bool bTranslated = MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) == MaterialTranslation::EMaterialTranslationResult::Succeeded && MaterialEnvironment.IsValid();
		// The legacy translator reports its errors on the material resource instead.
		OutErrors.Append(Resource.GetCompileErrors());
		return bTranslated;
	}

	static bool HasErrorContaining(const TArray<FString>& Errors, const TCHAR* Text)
	{
		return Errors.ContainsByPredicate([Text](const FString& Error) { return Error.Contains(Text); });
	}

	/** Samples the texture object Source outputs, and connects the sample to the base color. */
	static void SampleIntoBaseColor(UMaterial& Material, UMaterialExpression* Source)
	{
		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(Material);
		Sample->TextureObject.Connect(0, Source);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Sample);
	}

	struct FCase
	{
		const TCHAR* Name;
		// Builds the graph of the material.
		TFunction<void(UMaterial&)> Build;
		// Null when the material translates, otherwise the error each translator reports.
		const TCHAR* LegacyError;
		const TCHAR* MIRError;
	};
}

// The texture nodes that MaterialBuild declares, and whose legacy translation Engine provides, translate with both translators,
// and each reports its own errors about its own inputs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationTextureNodesTest,
	"System.Engine.Materials.Translation.Texture.NodesBothTranslators",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationTextureNodesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationTextureNodeTests;

	const FCase Cases[] =
	{
		{ TEXT("ParticleSubUV"), [](UMaterial& Material)
			{
				auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(Material);
				Sample->Texture = GEngine->DefaultTexture;
				Sample->AutoSetSampleType();
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Sample);
			}, nullptr, nullptr },
		{ TEXT("ParticleSubUVObject"), [](UMaterial& Material)
			{
				auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(Material);
				Sample->Texture = nullptr;
				Sample->SamplerType = SAMPLERTYPE_Normal;
				Sample->bBlend = false;
				Sample->TextureObject.Connect(0, AddExpression<UMaterialExpressionTextureObject>(Material));
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Sample);
			}, nullptr, nullptr },
		{ TEXT("ParticleSubUVParameter"), [](UMaterial& Material)
			{
				auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(Material);
				auto* Parameter = AddExpression<UMaterialExpressionTextureObjectParameter>(Material);
				Parameter->ParameterName = TEXT("Atlas");
				Sample->Texture = nullptr;
				Sample->SamplerType = SAMPLERTYPE_Normal;
				Sample->TextureObject.Connect(0, Parameter);
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Sample);
			}, nullptr, nullptr },
		{ TEXT("ParticleSubUVWithoutTexture"), [](UMaterial& Material)
			{
				auto* Sample = AddExpression<UMaterialExpressionParticleSubUV>(Material);
				Sample->Texture = nullptr;
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Sample);
			}, TEXT("Missing ParticleSubUV input texture"), TEXT("No texture specified for this expression.") },
		{ TEXT("VolumeWithoutCoordinates"), [](UMaterial& Material)
			{
				auto* Volume = AddExpression<UMaterialExpressionTextureSampleParameterVolume>(Material);
				Volume->ParameterName = TEXT("Density");
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Volume);
			}, TEXT("Volume sample needs UVW input"), TEXT("Missing 'Coordinates' input value.") },
		{ TEXT("VolumeWithCoordinates"), [](UMaterial& Material)
			{
				auto* Volume = AddExpression<UMaterialExpressionTextureSampleParameterVolume>(Material);
				Volume->ParameterName = TEXT("Density");
				Volume->AutoSetSampleType();
				auto* Coordinates = AddExpression<UMaterialExpressionConstant3Vector>(Material);
				Coordinates->Constant = FLinearColor(0.125f, 0.375f, 0.75f);
				Volume->Coordinates.Connect(0, Coordinates);
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Volume);
			}, nullptr, nullptr },
		{ TEXT("SubUV"), [](UMaterial& Material)
			{
				UMaterialExpressionTextureSampleParameterSubUV* SubUV = AddExpression<UMaterialExpressionTextureSampleParameterSubUV>(Material);
				SubUV->ParameterName = TEXT("Flipbook");
				Material.GetEditorOnlyData()->BaseColor.Connect(0, SubUV);
			}, nullptr, nullptr },
		{ TEXT("AntialiasedTextureMask"), [](UMaterial& Material)
			{
				UMaterialExpressionAntialiasedTextureMask* Mask = AddExpression<UMaterialExpressionAntialiasedTextureMask>(Material);
				Mask->ParameterName = TEXT("Mask");
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Mask);
			}, nullptr, nullptr },
		{ TEXT("AntialiasedTextureMaskWithoutName"), [](UMaterial& Material)
			{
				Material.GetEditorOnlyData()->BaseColor.Connect(0, AddExpression<UMaterialExpressionAntialiasedTextureMask>(Material));
			}, nullptr, nullptr },
		{ TEXT("TextureObjectParameter"), [](UMaterial& Material)
			{
				UMaterialExpressionTextureObjectParameter* Parameter = AddExpression<UMaterialExpressionTextureObjectParameter>(Material);
				Parameter->ParameterName = TEXT("TexObj");
				SampleIntoBaseColor(Material, Parameter);
			}, nullptr, nullptr },
		{ TEXT("TextureObject"), [](UMaterial& Material)
			{
				SampleIntoBaseColor(Material, AddExpression<UMaterialExpressionTextureObject>(Material));
			}, nullptr, nullptr },
		{ TEXT("TextureObjectWithoutTexture"), [](UMaterial& Material)
			{
				UMaterialExpressionTextureObject* Object = AddExpression<UMaterialExpressionTextureObject>(Material);
				Object->Texture = nullptr;
				SampleIntoBaseColor(Material, Object);
			}, TEXT("Requires valid texture"), TEXT("No texture specified for this expression.") },
		{ TEXT("CubeWithoutCoordinates"), [](UMaterial& Material)
			{
				UMaterialExpressionTextureSampleParameterCube* Cube = AddExpression<UMaterialExpressionTextureSampleParameterCube>(Material);
				Cube->ParameterName = TEXT("Sky");
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Cube);
			}, TEXT("Cube sample needs UV input"), nullptr },
		{ TEXT("CubeWithCoordinates"), [](UMaterial& Material)
			{
				UMaterialExpressionTextureSampleParameterCube* Cube = AddExpression<UMaterialExpressionTextureSampleParameterCube>(Material);
				Cube->ParameterName = TEXT("Sky");
				Cube->Coordinates.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(Material));
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Cube);
			}, nullptr, nullptr },
	};

	for (const FCase& Case : Cases)
	{
		for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Legacy, EMaterialTranslatorProfile::Compatibility })
		{
			const bool bLegacy = Profile == EMaterialTranslatorProfile::Legacy;
			// A project can enforce legacy support for every translation, which puts the legacy translator in front of the MIR one.
			// The MIR runs turn it off, so they check the MIR translator's own result whatever the project sets.
			TOptional<FScopedCVar<int32>> NoLegacyEnforcement;
			if (!bLegacy)
			{
				NoLegacyEnforcement.Emplace(TEXT("r.Material.Translator.EnforceLegacySupport"), 0, TEXT("MaterialTranslationTextureTests"));
			}
			const FString What = FString::Printf(TEXT("%s, %s translator:"), Case.Name, bLegacy ? TEXT("legacy") : TEXT("MIR"));

			const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
			Case.Build(*Material);
			Material->UpdateCachedExpressionData();

			TArray<FString> Errors;
			const bool bTranslated = TranslateWithProfile(*Material, Errors);
			const TCHAR* ExpectedError = bLegacy ? Case.LegacyError : Case.MIRError;
			if (!Case.LegacyError && !Case.MIRError)
			{
				TestTrue(FString::Printf(TEXT("%s translates (%s)"), *What, *FString::Join(Errors, TEXT(" | "))), bTranslated);
			}
			else
			{
				TestFalse(FString::Printf(TEXT("%s fails"), *What), bTranslated);
				if (ExpectedError)
				{
					TestTrue(FString::Printf(TEXT("%s reports '%s' (%s)"), *What, ExpectedError, *FString::Join(Errors, TEXT(" | "))), HasErrorContaining(Errors, ExpectedError));
				}
			}
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
