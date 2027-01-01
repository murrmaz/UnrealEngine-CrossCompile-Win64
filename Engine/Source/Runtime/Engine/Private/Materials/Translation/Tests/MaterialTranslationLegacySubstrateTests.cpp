// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/EngineTypes.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/SubstrateTranslatorCommon.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MaterialShared.h"
#include "RenderUtils.h"
#include "StaticParameterSet.h"
#include "SubstrateDefinitions.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace MaterialTranslationLegacySubstrateTests
{
	template<typename ExpressionType>
	static ExpressionType* AddExpression(UMaterial& Material)
	{
		ExpressionType* Expression = NewObject<ExpressionType>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Expression->Material = &Material;
		return Expression;
	}

	static UMaterialExpressionConstant* AddScalar(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
		Constant->R = Value;
		return Constant;
	}

	static UMaterialExpressionSubstrateSlabBSDF* AddSlab(UMaterial& Material, const FLinearColor& Albedo)
	{
		UMaterialExpressionConstant3Vector* AlbedoConstant = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		AlbedoConstant->Constant = Albedo;
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Slab->DiffuseAlbedo.Connect(0, AlbedoConstant);
		return Slab;
	}

	static TStrongObjectPtr<UMaterial> NewLegacyMaterial()
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Legacy;
		return Material;
	}

	// Translates the material with the legacy translator, which runs the Compile and the Substrate topology of each Substrate expression
	// through FHLSLMaterialTranslator, and fills OutOutput with the compilation output. Returns false when the translation fails, which
	// fails the test unless it passes OutErrors to receive the errors. OutSource receives the generated Material.ush.
	static bool TranslateLegacy(FAutomationTestBase& Test, UMaterial& Material, FMaterialCompilationOutput& OutOutput, TArray<FString>* OutErrors = nullptr, FString* OutSource = nullptr)
	{
		Material.UpdateCachedExpressionData();

		FMaterialResource Resource;
		Resource.SetMaterial(&Material, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);
		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		TArray<FString> CompileErrors;
		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Resource.GetShaderPlatform());
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &CompileErrors;
		Params.bForceDisableTranslationDDC = true;

		TRefCountPtr<FSharedShaderCompilerEnvironment> Environment;
		const bool bTranslated = MaterialTranslation::TranslateMaterialToHLSL(Params, OutOutput, Environment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
		for (const FString& Error : Resource.GetCompileErrors())
		{
			CompileErrors.AddUnique(Error);
		}
		if (OutSource && Environment.IsValid())
		{
			const FString* Source = Environment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
			*OutSource = Source ? *Source : FString();
		}
		if (ShaderMapId.bUsingNewHLSLGenerator)
		{
			Test.AddError(TEXT("The legacy translation of the test material ran the new translator."));
			return false;
		}
		if (OutErrors)
		{
			*OutErrors = MoveTemp(CompileErrors);
			return bTranslated;
		}
		for (const FString& Error : CompileErrors)
		{
			Test.AddError(Error);
		}
		if (!bTranslated)
		{
			Test.AddError(TEXT("The legacy translation of the test material failed."));
		}
		return bTranslated;
	}

	// The operators the translation registered, in index order: the registered operators are the leading entries that have an index.
	static TArray<const FSubstrateOperator*> GetOperators(const FMaterialCompilationOutput& Output)
	{
		TArray<const FSubstrateOperator*> Operators;
		for (const FSubstrateOperator& Operator : Output.SubstrateMaterialCompilationOutput.Operators)
		{
			if (Operator.Index == INDEX_NONE)
			{
				break;
			}
			Operators.Add(&Operator);
		}
		return Operators;
	}

}

// Catches: a Substrate topology partial that is dropped (the expression then registers no operator), registers its operators in
// another order, or links its children to the wrong sides. A weighted slab added to a second slab registers, in the order the
// translator visits them, the Add as the root, the Weight as its left child with the first slab below it, and the second slab as
// its right child.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateAddTreeTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateAddTree",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateAddTreeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	UMaterialExpressionSubstrateWeight* Weight = AddExpression<UMaterialExpressionSubstrateWeight>(*Material);
	Weight->A.Connect(0, AddSlab(*Material, FLinearColor(0.2f, 0.4f, 0.6f)));
	Weight->Weight.Connect(0, AddScalar(*Material, 0.5f));
	UMaterialExpressionSubstrateAdd* Add = AddExpression<UMaterialExpressionSubstrateAdd>(*Material);
	Add->A.Connect(0, Weight);
	Add->B.Connect(0, AddSlab(*Material, FLinearColor(0.8f, 0.1f, 0.1f)));
	Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Add);

	FMaterialCompilationOutput Output;
	UTEST_TRUE(TEXT("The tree translates"), TranslateLegacy(*this, *Material, Output));

	const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
	UTEST_EQUAL(TEXT("The tree registers an Add, a Weight and two BSDF operators"), Operators.Num(), 4);
	UTEST_EQUAL(TEXT("The Add is the root"), Output.SubstrateMaterialCompilationOutput.RootOperatorIndex, 0);

	// The Add is parameter blended by default: its operator becomes the BSDF of the blended sub tree, and the operators below it
	// are discarded children. The indices follow the order the translator visits the tree: Add, Weight, first slab, second slab.
	UTEST_EQUAL(TEXT("Operator 0 is the blended BSDF root"), Operators[0]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
	UTEST_TRUE(TEXT("Operator 0 roots the parameter blended sub tree"), Operators[0]->bRootOfParameterBlendingSubTree != 0);
	UTEST_EQUAL(TEXT("The Add links the Weight on its left"), Operators[0]->LeftIndex, 1);
	UTEST_EQUAL(TEXT("The Add links the second slab on its right"), Operators[0]->RightIndex, 3);
	UTEST_EQUAL(TEXT("Operator 1 is the Weight"), Operators[1]->OperatorType, SUBSTRATE_OPERATOR_WEIGHT);
	UTEST_EQUAL(TEXT("The Weight is below the Add"), Operators[1]->ParentIndex, 0);
	UTEST_EQUAL(TEXT("The Weight links the first slab"), Operators[1]->LeftIndex, 2);
	UTEST_EQUAL(TEXT("Operator 2 is the first slab"), Operators[2]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
	UTEST_EQUAL(TEXT("The first slab is below the Weight"), Operators[2]->ParentIndex, 1);
	UTEST_EQUAL(TEXT("The first slab is the first BSDF"), Operators[2]->BSDFIndex, 0);
	UTEST_EQUAL(TEXT("Operator 3 is the second slab"), Operators[3]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
	UTEST_EQUAL(TEXT("The second slab is below the Add"), Operators[3]->ParentIndex, 0);
	UTEST_EQUAL(TEXT("The second slab is the second BSDF"), Operators[3]->BSDFIndex, 1);
	for (const FSubstrateOperator* Operator : Operators)
	{
		UTEST_TRUE(TEXT("Every operator of the tree is parameter blended"), Operator->bUseParameterBlending != 0);
	}
	return true;
}

// Catches: a Select partial that loses the parameter blending flags of its children. The Select merges the BSDF features of its two
// slabs into the operator it registers through CombineFlagForParameterBlending, so the root carries the anisotropy of the first
// slab and the fuzz of the second, and the slabs keep only their own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateSelectTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateSelect",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateSelectTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	UMaterialExpressionSubstrateSlabBSDF* Anisotropic = AddSlab(*Material, FLinearColor(0.2f, 0.4f, 0.6f));
	Anisotropic->Anisotropy.Connect(0, AddScalar(*Material, 0.5f));
	UMaterialExpressionSubstrateSlabBSDF* Fuzzy = AddSlab(*Material, FLinearColor(0.8f, 0.1f, 0.1f));
	Fuzzy->FuzzAmount.Connect(0, AddScalar(*Material, 0.5f));
	UMaterialExpressionSubstrateSelect* Select = AddExpression<UMaterialExpressionSubstrateSelect>(*Material);
	Select->A.Connect(0, Anisotropic);
	Select->B.Connect(0, Fuzzy);
	Select->SelectValue.Connect(0, AddScalar(*Material, 1.0f));
	Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Select);

	FMaterialCompilationOutput Output;
	UTEST_TRUE(TEXT("The select translates"), TranslateLegacy(*this, *Material, Output));

	const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
	UTEST_EQUAL(TEXT("The select registers itself and its two slabs"), Operators.Num(), 3);
	UTEST_EQUAL(TEXT("The select is the root"), Output.SubstrateMaterialCompilationOutput.RootOperatorIndex, 0);
	UTEST_TRUE(TEXT("The select roots the parameter blended sub tree"), Operators[0]->bRootOfParameterBlendingSubTree != 0);
	UTEST_EQUAL(TEXT("The select links the first slab on its left"), Operators[0]->LeftIndex, 1);
	UTEST_EQUAL(TEXT("The select links the second slab on its right"), Operators[0]->RightIndex, 2);
	UTEST_EQUAL(TEXT("The select is the only BSDF of the blended sub tree"), Operators[0]->BSDFIndex, 0);
	UTEST_TRUE(TEXT("The first slab has only its anisotropy"), Operators[1]->BSDFFeatures == ESubstrateBsdfFeature::Anisotropy);
	UTEST_TRUE(TEXT("The second slab has only its fuzz"), Operators[2]->BSDFFeatures == ESubstrateBsdfFeature::Fuzz);
	UTEST_TRUE(TEXT("The select merges the features of both slabs"), Operators[0]->BSDFFeatures == (ESubstrateBsdfFeature::Anisotropy | ESubstrateBsdfFeature::Fuzz));
	UTEST_EQUAL(TEXT("The blended slabs register no BSDF of their own"), Operators[1]->BSDFIndex, int32(INDEX_NONE));
	UTEST_EQUAL(TEXT("The blended slabs register no BSDF of their own"), Operators[2]->BSDFIndex, int32(INDEX_NONE));
	return true;
}

// Catches: a partial that is missing for a class, derives from the wrong parent partial, or loses an override. Each class below is
// the front material, or the input of a slab, and must register the operator and the features its Substrate topology gives it
// Not covered here: VolumetricFogCloudBSDF, LightFunction, PostProcess, UI, SingleLayerWaterBSDF, Volumetric6AxisBSDF, ConvertToDecal and
// ConvertMaterialAttributes need a non surface material domain or a shading model setup, and the toon profile, MetalnessToDiffuseAlbedoF0,
// HazinessToSecondaryRoughness and ThinFilm utilities need a profile asset or a dedicated shading setup. They have no test here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateClassesTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateClasses",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateClassesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	// A single BSDF class as the front material registers one BSDF operator carrying the features of the BSDF.
	struct FLeafCase
	{
		const TCHAR* Name;
		TFunction<UMaterialExpression*(UMaterial&)> Make;
		ESubstrateBsdfFeature Features;
	};
	const FLeafCase LeafCases[] =
	{
		{ TEXT("Slab"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateSlabBSDF>(M); }, ESubstrateBsdfFeature::None },
		{ TEXT("SimpleClearCoat"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateSimpleClearCoatBSDF>(M); }, ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat },
		{ TEXT("Unlit"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateUnlitBSDF>(M); }, ESubstrateBsdfFeature::None },
		{ TEXT("Hair"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateHairBSDF>(M); }, ESubstrateBsdfFeature::Hair },
		{ TEXT("Eye"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateEyeBSDF>(M); }, ESubstrateBsdfFeature::Eye },
		{ TEXT("Toon"), [](UMaterial& M) -> UMaterialExpression* { return AddExpression<UMaterialExpressionSubstrateToonBSDF>(M); }, ESubstrateBsdfFeature::Toon },
		// A function input nothing is connected to stands for a default slab.
		{ TEXT("UnconnectedFunctionInput"), [](UMaterial& M) -> UMaterialExpression*
			{
				UMaterialExpressionFunctionInput* Input = AddExpression<UMaterialExpressionFunctionInput>(M);
				Input->InputType = FunctionInput_Substrate;
				return Input;
			}, ESubstrateBsdfFeature::None },
		// The tree continues inside the function a call enters.
		{ TEXT("FunctionCall"), [](UMaterial& M) -> UMaterialExpression*
			{
				UMaterialFunction* Function = NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient);
				auto AddToFunction = [Function](UMaterialExpression* Expression)
				{
					Function->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Expression);
					Expression->Function = Function;
				};
				UMaterialExpressionConstant* Anisotropy = NewObject<UMaterialExpressionConstant>(Function);
				Anisotropy->R = 0.5f;
				AddToFunction(Anisotropy);
				UMaterialExpressionSubstrateSlabBSDF* Slab = NewObject<UMaterialExpressionSubstrateSlabBSDF>(Function);
				Slab->Anisotropy.Connect(0, Anisotropy);
				AddToFunction(Slab);
				UMaterialExpressionFunctionOutput* Output = NewObject<UMaterialExpressionFunctionOutput>(Function);
				Output->A.Connect(0, Slab);
				Output->ConditionallyGenerateId(true);
				AddToFunction(Output);

				UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(M);
				Call->SetMaterialFunction(Function);
				return Call;
			}, ESubstrateBsdfFeature::Anisotropy },
	};
	for (const FLeafCase& Case : LeafCases)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Case.Make(*Material));

		FMaterialCompilationOutput Output;
		if (!TranslateLegacy(*this, *Material, Output))
		{
			AddError(FString::Printf(TEXT("%s does not translate"), Case.Name));
			continue;
		}
		const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
		if (Operators.Num() != 1)
		{
			AddError(FString::Printf(TEXT("%s registers %d operators instead of one"), Case.Name, Operators.Num()));
			continue;
		}
		TestEqual(*FString::Printf(TEXT("%s registers a BSDF operator"), Case.Name), Operators[0]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
		TestTrue(*FString::Printf(TEXT("%s carries its BSDF features"), Case.Name), Operators[0]->BSDFFeatures == Case.Features);
	}

	// A mixing class over an anisotropic slab and a fuzzy slab. The translator blends the parameters of the tree into the BSDF
	// of the mixing operator, which links the first input on its left and the second on its right and merges the features of both.
	struct FMixCase
	{
		const TCHAR* Name;
		TFunction<UMaterialExpression*(UMaterial&, UMaterialExpression*, UMaterialExpression*)> Make;
		// The features of the slab on the left of the root operator: the layering visits its top first, the mixing its background first.
		ESubstrateBsdfFeature Left;
		ESubstrateBsdfFeature Right;
	};
	const FMixCase MixCases[] =
	{
		{ TEXT("VerticalLayering"), [](UMaterial& M, UMaterialExpression* A, UMaterialExpression* B) -> UMaterialExpression*
			{
				UMaterialExpressionSubstrateVerticalLayering* Layering = AddExpression<UMaterialExpressionSubstrateVerticalLayering>(M);
				Layering->bUseParameterBlending = false;
				Layering->Top.Connect(0, A);
				Layering->Base.Connect(0, B);
				return Layering;
			}, ESubstrateBsdfFeature::Anisotropy, ESubstrateBsdfFeature::Fuzz },
		{ TEXT("HorizontalMixing"), [](UMaterial& M, UMaterialExpression* A, UMaterialExpression* B) -> UMaterialExpression*
			{
				UMaterialExpressionSubstrateHorizontalMixing* Mixing = AddExpression<UMaterialExpressionSubstrateHorizontalMixing>(M);
				Mixing->bUseParameterBlending = false;
				Mixing->Foreground.Connect(0, A);
				Mixing->Background.Connect(0, B);
				Mixing->Mix.Connect(0, AddScalar(M, 0.5f));
				return Mixing;
			}, ESubstrateBsdfFeature::Fuzz, ESubstrateBsdfFeature::Anisotropy },
	};
	for (const FMixCase& Case : MixCases)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionSubstrateSlabBSDF* Anisotropic = AddSlab(*Material, FLinearColor(0.2f, 0.4f, 0.6f));
		Anisotropic->Anisotropy.Connect(0, AddScalar(*Material, 0.5f));
		UMaterialExpressionSubstrateSlabBSDF* Fuzzy = AddSlab(*Material, FLinearColor(0.8f, 0.1f, 0.1f));
		Fuzzy->FuzzAmount.Connect(0, AddScalar(*Material, 0.5f));
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Case.Make(*Material, Anisotropic, Fuzzy));

		FMaterialCompilationOutput Output;
		if (!TranslateLegacy(*this, *Material, Output))
		{
			AddError(FString::Printf(TEXT("%s does not translate"), Case.Name));
			continue;
		}
		const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
		if (Operators.Num() != 3)
		{
			AddError(FString::Printf(TEXT("%s registers %d operators instead of three"), Case.Name, Operators.Num()));
			continue;
		}
		TestTrue(*FString::Printf(TEXT("%s roots the parameter blended sub tree"), Case.Name), Operators[0]->bRootOfParameterBlendingSubTree != 0);
		TestEqual(*FString::Printf(TEXT("%s links its left slab"), Case.Name), Operators[0]->LeftIndex, 1);
		TestEqual(*FString::Printf(TEXT("%s links its right slab"), Case.Name), Operators[0]->RightIndex, 2);
		TestTrue(*FString::Printf(TEXT("%s has the expected slab on the left"), Case.Name), Operators[1]->BSDFFeatures == Case.Left);
		TestTrue(*FString::Printf(TEXT("%s has the expected slab on the right"), Case.Name), Operators[2]->BSDFFeatures == Case.Right);
		TestTrue(*FString::Printf(TEXT("%s merges the features of both slabs"), Case.Name), Operators[0]->BSDFFeatures == (ESubstrateBsdfFeature::Anisotropy | ESubstrateBsdfFeature::Fuzz));
	}

	// A metallic correction over a slab registers its own operator above the slab.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionSubstrateMetallicCorrection* Correction = AddExpression<UMaterialExpressionSubstrateMetallicCorrection>(*Material);
		Correction->A.Connect(0, AddSlab(*Material, FLinearColor(0.2f, 0.4f, 0.6f)));
		Correction->Metallic.Connect(0, AddScalar(*Material, 1.0f));
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Correction);

		FMaterialCompilationOutput Output;
		UTEST_TRUE(TEXT("The metallic correction translates"), TranslateLegacy(*this, *Material, Output));
		const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
		UTEST_EQUAL(TEXT("The metallic correction registers itself and its slab"), Operators.Num(), 2);
		UTEST_EQUAL(TEXT("The metallic correction is the root operator"), Operators[0]->OperatorType, SUBSTRATE_OPERATOR_METALLICCORRECTION);
		UTEST_EQUAL(TEXT("The slab is below the metallic correction"), Operators[1]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
	}

	// The Substrate utilities compile through their partials into the inputs of a slab, which then reports the features they switch on.
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		UMaterialExpressionSubstrateTransmittanceToMFP* ToMFP = AddExpression<UMaterialExpressionSubstrateTransmittanceToMFP>(*Material);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddSlab(*Material, FLinearColor(0.2f, 0.4f, 0.6f));
		Slab->SSSMFP.Connect(0, ToMFP);
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);

		FMaterialCompilationOutput Output;
		UTEST_TRUE(TEXT("The slab with a transmittance converted to a mean free path translates"), TranslateLegacy(*this, *Material, Output));
		const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
		UTEST_EQUAL(TEXT("The slab registers one operator"), Operators.Num(), 1);
		UTEST_TRUE(TEXT("The slab reports its plugged in mean free path"), EnumHasAnyFlags(Operators[0]->BSDFFeatures, ESubstrateBsdfFeature::MFPPluggedIn));
	}
	return true;
}

// Catches: an error of the code both translators share that does not reach the legacy translator. The material would then translate
// with a broken tree, or fail without telling why. A metallic correction only has a meaning for a single BSDF, so one over two added
// slabs is refused.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateTreeErrorTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateTreeError",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateTreeErrorTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	UMaterialExpressionSubstrateAdd* Add = AddExpression<UMaterialExpressionSubstrateAdd>(*Material);
	Add->A.Connect(0, AddSlab(*Material, FLinearColor::Red));
	Add->B.Connect(0, AddSlab(*Material, FLinearColor::Green));
	UMaterialExpressionSubstrateMetallicCorrection* Correction = AddExpression<UMaterialExpressionSubstrateMetallicCorrection>(*Material);
	Correction->A.Connect(0, Add);
	Correction->Metallic.Connect(0, AddScalar(*Material, 1.0f));
	Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Correction);

	FMaterialCompilationOutput Output;
	TArray<FString> Errors;
	UTEST_FALSE(TEXT("The translation fails"), TranslateLegacy(*this, *Material, Output, &Errors));
	UTEST_TRUE(TEXT("The error tells the correction must be fed a single BSDF"),
		Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("must be fed a single BSDF")); }));
	return true;
}

// Catches: a tree deeper than the translator supports that is not refused. A graph with a cycle is found by its depth, so the crawl of
// one would never end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateTreeDepthTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateTreeDepth",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateTreeDepthTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	UMaterialExpression* Top = AddSlab(*Material, FLinearColor::Red);
	for (int32 Depth = 0; Depth <= SUBSTRATE_TREE_MAX_DEPTH; ++Depth)
	{
		UMaterialExpressionSubstrateWeight* Weight = AddExpression<UMaterialExpressionSubstrateWeight>(*Material);
		Weight->A.Connect(0, Top);
		Top = Weight;
	}
	Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Top);

	FMaterialCompilationOutput Output;
	TArray<FString> Errors;
	UTEST_FALSE(TEXT("The translation fails"), TranslateLegacy(*this, *Material, Output, &Errors));
	UTEST_TRUE(TEXT("The error tells only acyclic graphs are supported"),
		Errors.ContainsByPredicate([](const FString& Error) { return Error.Contains(TEXT("Cyclic graph detected")); }));
	return true;
}

// Catches: the thickness of a thin surface that does not reach the slab it applies to. The slab would then get the default thickness.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateThicknessTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateThickness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateThicknessTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (const bool bConnected : { true, false })
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->bIsThinSurface = true;
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, AddSlab(*Material, FLinearColor::Red));
		FScalarMaterialInput& Thickness = Material->GetEditorOnlyData()->SurfaceThickness;
		Thickness.UseConstant = !bConnected;
		if (bConnected)
		{
			Thickness.Connect(0, AddScalar(*Material, 7.25f));
		}
		else
		{
			Thickness.Constant = 7.25f;
		}

		const TCHAR* CaseName = bConnected ? TEXT("connected") : TEXT("constant");
		FMaterialCompilationOutput Output;
		FString Source;
		UTEST_TRUE(*FString::Printf(TEXT("The thin surface with a %s thickness translates"), CaseName), TranslateLegacy(*this, *Material, Output, nullptr, &Source));

		TArray<FString> Lines;
		Source.ParseIntoArrayLines(Lines);
		UTEST_TRUE(*FString::Printf(TEXT("The slab gets the %s thickness"), CaseName),
			Lines.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("Thickness*/")) && Line.Contains(TEXT("7.25")); }));
	}
	return true;
}

// Catches: a material without a front material that is converted to the wrong BSDF, or not at all. Each domain converts its root node to
// an operator of its own. With a blendable GBuffer there is no conversion, and the material must pass its GBuffer data through instead.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateRootNodeTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateRootNode",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateRootNodeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled() || !Substrate::IsHiddenMaterialAssetConversionEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate or its conversion of root nodes is disabled."));
		return true;
	}

	struct FRootCase
	{
		const TCHAR* Name;
		EMaterialDomain Domain;
		EBlendMode BlendMode;
		bool bUseMaterialAttributes;
		int32 BSDFType;
		int32 SubUsage;
	};
	const FRootCase Cases[] =
	{
		{ TEXT("Surface"), MD_Surface, BLEND_Opaque, false, SUBSTRATE_BSDF_TYPE_SLAB, SUBSTRATE_OPERATOR_SUBUSAGE_NONE },
		{ TEXT("Material attributes"), MD_Surface, BLEND_Opaque, true, SUBSTRATE_BSDF_TYPE_SLAB, SUBSTRATE_OPERATOR_SUBUSAGE_NONE },
		{ TEXT("Decal"), MD_DeferredDecal, BLEND_Translucent, false, SUBSTRATE_BSDF_TYPE_SLAB, SUBSTRATE_OPERATOR_SUBUSAGE_DECAL },
		{ TEXT("Volume"), MD_Volume, BLEND_Additive, false, SUBSTRATE_BSDF_TYPE_VOLUMETRICFOGCLOUD, SUBSTRATE_OPERATOR_SUBUSAGE_NONE },
		{ TEXT("Light function"), MD_LightFunction, BLEND_Opaque, false, SUBSTRATE_BSDF_TYPE_UNLIT, SUBSTRATE_OPERATOR_SUBUSAGE_LIGHTFUNCTION },
		{ TEXT("Post process"), MD_PostProcess, BLEND_Opaque, false, SUBSTRATE_BSDF_TYPE_UNLIT, SUBSTRATE_OPERATOR_SUBUSAGE_POSTPROCESS },
		{ TEXT("UI"), MD_UI, BLEND_Opaque, false, SUBSTRATE_BSDF_TYPE_UNLIT, SUBSTRATE_OPERATOR_SUBUSAGE_UI },
	};
	const bool bConverts = !Substrate::IsSubstrateBlendableGBufferEnabled(GMaxRHIShaderPlatform);
	AddInfo(bConverts ? TEXT("Root nodes convert to Substrate.") : TEXT("Root nodes do not convert: the GBuffer is blendable (r.Substrate.ProjectGBufferFormat=0)."));
	for (const FRootCase& Case : Cases)
	{
		const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
		Material->MaterialDomain = Case.Domain;
		Material->BlendMode = Case.BlendMode;
		Material->bUseMaterialAttributes = Case.bUseMaterialAttributes;

		FMaterialCompilationOutput Output;
		if (!TranslateLegacy(*this, *Material, Output))
		{
			AddError(FString::Printf(TEXT("%s does not translate"), Case.Name));
			continue;
		}
		TestEqual(*FString::Printf(TEXT("%s passes its GBuffer data through only without a conversion"), Case.Name),
			Output.SubstrateMaterialCompilationOutput.bMaterialUsesLegacyGBufferDataPassThrough != 0, !bConverts);

		const TArray<const FSubstrateOperator*> Operators = GetOperators(Output);
		if (!TestEqual(*FString::Printf(TEXT("%s registers one operator when it converts"), Case.Name), Operators.Num(), bConverts ? 1 : 0) || !bConverts)
		{
			continue;
		}
		TestEqual(*FString::Printf(TEXT("%s registers a BSDF operator"), Case.Name), Operators[0]->OperatorType, SUBSTRATE_OPERATOR_BSDF);
		TestEqual(*FString::Printf(TEXT("%s converts to its BSDF"), Case.Name), int32(Operators[0]->BSDFType), Case.BSDFType);
		TestEqual(*FString::Printf(TEXT("%s marks what the BSDF is used for"), Case.Name), int32(Operators[0]->SubUsage), Case.SubUsage);
	}
	return true;
}

// Catches: the unit behaviour of CombineFlagForParameterBlending, which the Substrate topology partials call to merge the flags of the
// operators below a parameter blended operator into it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateCombineFlagsTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateCombineFlags",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateCombineFlagsTest::RunTest(const FString& Parameters)
{
	FSubstrateOperator A;
	A.BSDFFeatures = ESubstrateBsdfFeature::Anisotropy;
	A.SubSurfaceType = MSS_Wrap;
	A.Index = 3;
	FSubstrateOperator B;
	B.BSDFFeatures = ESubstrateBsdfFeature::Fuzz;
	B.SubSurfaceType = MSS_Diffusion;

	FSubstrateOperator Both;
	CombineFlagForParameterBlending(Both, &A, &B);
	UTEST_TRUE(TEXT("Two operators merge their BSDF features"), Both.BSDFFeatures == (ESubstrateBsdfFeature::Anisotropy | ESubstrateBsdfFeature::Fuzz));
	UTEST_EQUAL(TEXT("Two operators merge their subsurface type to the most complex"), int32(Both.SubSurfaceType), int32(MSS_Diffusion));

	FSubstrateOperator OnlyA;
	CombineFlagForParameterBlending(OnlyA, &A, nullptr);
	UTEST_TRUE(TEXT("A single first operator is copied"), OnlyA.BSDFFeatures == ESubstrateBsdfFeature::Anisotropy);
	UTEST_EQUAL(TEXT("A single first operator copies its subsurface type"), int32(OnlyA.SubSurfaceType), int32(MSS_Wrap));

	FSubstrateOperator OnlyB;
	CombineFlagForParameterBlending(OnlyB, nullptr, &B);
	UTEST_TRUE(TEXT("A single second operator is copied"), OnlyB.BSDFFeatures == ESubstrateBsdfFeature::Fuzz);
	UTEST_EQUAL(TEXT("A single second operator copies its subsurface type"), int32(OnlyB.SubSurfaceType), int32(MSS_Diffusion));

	FSubstrateOperator None;
	None.BSDFFeatures = ESubstrateBsdfFeature::Hair;
	CombineFlagForParameterBlending(None, nullptr, nullptr);
	UTEST_TRUE(TEXT("No operator leaves the flags untouched"), None.BSDFFeatures == ESubstrateBsdfFeature::Hair);

	int32 Pin = 7;
	AssignOperatorIndexIfNotNull(Pin, &A);
	UTEST_EQUAL(TEXT("An operator assigns its index to the pin"), Pin, A.Index);
	AssignOperatorIndexIfNotNull(Pin, nullptr);
	UTEST_EQUAL(TEXT("No operator clears the pin"), Pin, int32(INDEX_NONE));
	return true;
}

// Catches: a CompileCommon static of a partial that is no longer reached. A material without a front material takes its BSDF from the
// root pins through the shading models partial's CompileCommon, which registers the BSDF operator of the material.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationLegacySubstrateRootPinsTest,
	"System.Engine.Materials.Translation.Legacy.SubstrateRootPins",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationLegacySubstrateRootPinsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialTranslationLegacySubstrateTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewLegacyMaterial();
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddScalar(*Material, 0.5f));
	Material->GetEditorOnlyData()->Roughness.Connect(0, AddScalar(*Material, 0.25f));

	FMaterialCompilationOutput Output;
	UTEST_TRUE(TEXT("The material translates"), TranslateLegacy(*this, *Material, Output));
	UTEST_EQUAL(TEXT("The root pins make a single closure"), int32(Output.SubstrateMaterialCompilationOutput.SubstrateClosureCount), 1);
	UTEST_EQUAL(TEXT("The root pins make a simple material"), int32(Output.SubstrateMaterialCompilationOutput.SubstrateMaterialType), int32(SUBSTRATE_MATERIAL_TYPE_SIMPLE));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
