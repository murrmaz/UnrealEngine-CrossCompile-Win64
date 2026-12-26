// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialTranslatorProfile.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "RHIStrings.h"
#include "Serialization/MemoryLayout.h"
#include "Shader.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

/**
 * A Substrate Shading Models node whose Shading Model pin is connected records no shading model while the graph is
 * gathered, only that the shading model comes from an expression. The connected inputs it gathers must still reach the
 * material's cached data: the shader map id picks its shader types from that data, while the translator reads the
 * node's pins. When they disagree, compiling the shader map asserts on a shader type the id lacks, FAnisotropyPS on
 * PCD3D_SM5.
 */
namespace MaterialSubstrateShadingModelFromExpressionTests
{
	static const TCHAR* GetProfileName(EMaterialTranslatorProfile Profile)
	{
		switch (Profile)
		{
		case EMaterialTranslatorProfile::Standard:		return TEXT("Standard");
		case EMaterialTranslatorProfile::Compatibility:	return TEXT("Compatibility");
		case EMaterialTranslatorProfile::Legacy:		return TEXT("Legacy");
		}
		return TEXT("Unknown");
	}

	template<typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	/**
	 * Builds Front Material = Substrate Shading Models with a constant in its Anisotropy pin, leaving the root Anisotropy
	 * input empty. With bShadingModelFromExpression a Shading Model node also feeds the node's Shading Model pin; without
	 * it the node uses its own shading model.
	 */
	static TStrongObjectPtr<UMaterial> CreateTestMaterial(bool bShadingModelFromExpression, EMaterialTranslatorProfile Profile)
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = Profile;

		UMaterialExpressionSubstrateShadingModels* SubstrateNode = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);

		UMaterialExpressionConstant* AnisotropyValue = AddExpression<UMaterialExpressionConstant>(*Material);
		AnisotropyValue->R = 0.5f;
		SubstrateNode->Anisotropy.Connect(0, AnisotropyValue);

		if (bShadingModelFromExpression)
		{
			UMaterialExpressionShadingModel* ShadingModelNode = AddExpression<UMaterialExpressionShadingModel>(*Material);
			ShadingModelNode->ShadingModel = MSM_DefaultLit;
			SubstrateNode->ShadingModel.Connect(0, ShadingModelNode);
		}

		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, SubstrateNode);

		// Rebuild what an edit of the graph rebuilds: the cached expression data and the shading models.
		Material->UpdateCachedExpressionData();
		Material->GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();
		return Material;
	}

	static void AddShaderTypeNames(TConstArrayView<FDebugShaderTypeInfo> ShaderTypeInfos, TSet<FString>& OutNames)
	{
		for (const FDebugShaderTypeInfo& Info : ShaderTypeInfos)
		{
			const FString VertexFactory = Info.VFType ? FString(Info.VFType->GetName()) : FString(TEXT("None"));
			for (const FShaderType* ShaderType : Info.ShaderTypes)
			{
				OutNames.Add(FString::Printf(TEXT("%s/%s"), *VertexFactory, ShaderType->GetName()));
			}
			for (const FDebugShaderPipelineInfo& PipelineInfo : Info.Pipelines)
			{
				OutNames.Add(FString::Printf(TEXT("%s/%s"), *VertexFactory, PipelineInfo.Pipeline->GetName()));
			}
		}
	}

	struct FPlatformResult
	{
		bool bTranslated = false;
		bool bConservativeHasAnisotropy = false;
		bool bCompilationHasAnisotropy = false;
		bool bCompilationHasAnisotropyPS = false;
		/** Shader types the translated material needs that the conservative layout, and so the shader map id, lacks. */
		TArray<FString> MissingShaderTypes;
	};

	/** Translates the material for Platform and compares the shader parameters and shader types that the conservative data and the translation give. */
	static FPlatformResult TranslateForPlatform(FAutomationTestBase& Test, UMaterial& Material, EShaderPlatform Platform)
	{
		FPlatformResult Result;

		FMaterialResource Resource;
		Resource.SetMaterial(&Material, nullptr, Platform, EMaterialQualityLevel::High);

		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);

		TArray<FString> CompileErrors;
		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Platform);
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &CompileErrors;
		Params.bForceDisableTranslationDDC = true;

		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		if (MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) != MaterialTranslation::EMaterialTranslationResult::Succeeded)
		{
			// The legacy translator reports its errors on the material resource instead.
			CompileErrors.Append(Resource.GetCompileErrors());
			for (const FString& Error : CompileErrors)
			{
				Test.AddError(Error);
			}
			Test.AddError(FString::Printf(TEXT("Translating the test material for %s failed."), *FDataDrivenShaderPlatformInfo::GetName(Platform).ToString()));
			return Result;
		}
		Result.bTranslated = true;

		const FConservativeShaderParameters ConservativeParameters(&Resource);
		const FCompilationShaderParameters CompilationParameters(&Resource, CompilationOutput);
		Result.bConservativeHasAnisotropy = ConservativeParameters.bHasAnisotropyConnected;
		// Read the translation output directly: FCompilationShaderParameters copies the material data instead when r.Material.UseShaderCompilationParameters is 0.
		Result.bCompilationHasAnisotropy = CompilationOutput.bUsesAnisotropy;

		FPlatformTypeLayoutParameters LayoutParams;
		LayoutParams.InitializeForPlatform(nullptr);

		TArray<FDebugShaderTypeInfo> ConservativeShaderTypes;
		TArray<FDebugShaderTypeInfo> CompilationShaderTypes;
		Resource.GetShaderTypes(LayoutParams, ConservativeShaderTypes, ConservativeParameters);
		Resource.GetShaderTypes(LayoutParams, CompilationShaderTypes, CompilationParameters);

		TSet<FString> ConservativeNames;
		TSet<FString> CompilationNames;
		AddShaderTypeNames(ConservativeShaderTypes, ConservativeNames);
		AddShaderTypeNames(CompilationShaderTypes, CompilationNames);
		for (const FString& Name : CompilationNames)
		{
			if (!ConservativeNames.Contains(Name))
			{
				Result.MissingShaderTypes.Add(Name);
			}
			if (Name.EndsWith(TEXT("/FAnisotropyPS")))
			{
				Result.bCompilationHasAnisotropyPS = true;
			}
		}
		Result.MissingShaderTypes.Sort();
		return Result;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateShadingModelFromExpressionTest,
	"System.Engine.Materials.Substrate.ShadingModelFromExpression",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateShadingModelFromExpressionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialSubstrateShadingModelFromExpressionTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	// The running platform, plus PCD3D_SM5: there Substrate uses the blendable GBuffer and anisotropy needs its own pass
	// (FAnisotropyPS), so a wrong connected Anisotropy input drops a shader type the compile needs.
	TArray<EShaderPlatform, TInlineAllocator<2>> Platforms;
	Platforms.Add(GMaxRHIShaderPlatform);
	if (GMaxRHIShaderPlatform != SP_PCD3D_SM5)
	{
		if (FDataDrivenShaderPlatformInfo::IsValid(SP_PCD3D_SM5)
			&& GetTargetPlatformManagerRef().FindShaderFormat(LegacyShaderPlatformToShaderFormat(SP_PCD3D_SM5)))
		{
			Platforms.Add(SP_PCD3D_SM5);
		}
		else
		{
			AddInfo(TEXT("PCD3D_SM5 skipped: its shader format isn't available."));
		}
	}

	for (const bool bShadingModelFromExpression : { false, true })
	{
		for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Standard, EMaterialTranslatorProfile::Compatibility, EMaterialTranslatorProfile::Legacy })
		{
			const TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(bShadingModelFromExpression, Profile);
			const FString Case = FString::Printf(TEXT("[%s, %s translator profile]"),
				bShadingModelFromExpression ? TEXT("shading model from expression") : TEXT("shading model on the node"),
				GetProfileName(Profile));

			UTEST_TRUE(*FString::Printf(TEXT("%s The cached expression data has the Substrate node's Anisotropy input connected"), *Case),
				Material->GetCachedExpressionData().IsPropertyConnected(MP_Anisotropy));

			for (const EShaderPlatform Platform : Platforms)
			{
				const FString PlatformCase = FString::Printf(TEXT("%s [%s]"), *Case, *FDataDrivenShaderPlatformInfo::GetName(Platform).ToString());
				const FPlatformResult Result = TranslateForPlatform(*this, *Material, Platform);
				if (!Result.bTranslated)
				{
					return false;
				}

				UTEST_TRUE(*FString::Printf(TEXT("%s The translation uses anisotropy"), *PlatformCase), Result.bCompilationHasAnisotropy);
				UTEST_EQUAL(*FString::Printf(TEXT("%s The conservative parameters agree with the translation on bHasAnisotropyConnected"), *PlatformCase),
					Result.bConservativeHasAnisotropy, Result.bCompilationHasAnisotropy);
				UTEST_TRUE(*FString::Printf(TEXT("%s The shader map id has every shader type the translation needs (missing: %s)"), *PlatformCase,
					Result.MissingShaderTypes.IsEmpty() ? TEXT("none") : *FString::Join(Result.MissingShaderTypes, TEXT(", "))),
					Result.MissingShaderTypes.IsEmpty());

				if (Platform == SP_PCD3D_SM5 && !Result.bCompilationHasAnisotropyPS)
				{
					AddWarning(FString::Printf(TEXT("%s The translation needs no FAnisotropyPS, so this test no longer covers the shader type that went missing."), *PlatformCase));
				}
			}
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
