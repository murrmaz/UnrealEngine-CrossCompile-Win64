// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialInstance.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/Tests/MaterialTranslationTestExpressions.h"
#include "ShaderCore.h"
#include "MIR/Tests/MIRTestInterpreter.h"
#include "UObject/Package.h"
#include "Materials/MaterialBuildData.h"

namespace UE::MaterialTranslationTests
{
	TStrongObjectPtr<UMaterial> NewTestMaterial(EMaterialTranslatorProfile Profile)
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = Profile;
		return Material;
	}

	void FTranslationTestHarness::AddTestOutput(UMaterial& Material, TFunction<void(FMaterialEmitter&)> BuildFunction)
	{
		AddExpression<UMaterialExpressionTranslationTestOutput>(Material)->BuildFunction = MoveTemp(BuildFunction);
	}

	void SetTestOutput(UMaterial& Material, TFunction<void(FMaterialEmitter&)> BuildFunction)
	{
		for (UMaterialExpression* Expression : Material.GetPartial<FMaterialBuildData>().GetExpressions())
		{
			if (UMaterialExpressionTranslationTestOutput* TestOutput = Cast<UMaterialExpressionTranslationTestOutput>(Expression))
			{
				TestOutput->BuildFunction = MoveTemp(BuildFunction);
				return;
			}
		}
		FTranslationTestHarness::AddTestOutput(Material, MoveTemp(BuildFunction));
	}

	bool RunEntryPoint(const FTranslation& Translation, int32 EntryPointIndex, const TMap<const MIR::FValue*, TArray<double>>& Overrides,
		bool bDistinguishTextureReads, TArray<TArray<double>>& OutOutputs, FString& OutError)
	{
		const MIR::FModule& Module = Translation.Module;
		UE::MIRTests::FInterpreter Interpreter{ Module, EntryPointIndex };
		Interpreter.bDistinguishTextureReads = bDistinguishTextureReads;
		Interpreter.GetUniformDefault = [&Module](const MIR::FPrimitiveUniformRef* Uniform) -> const MIR::FValue*
		{
			// The uniform's source is in the table data that declared it.
			FMaterialUniformTableData const* TableData = FMaterialModuleData::Get(Module).FindUniformTableData(Uniform);
			const FMaterialUniformSource* Source = TableData ? TableData->Sources.FindSource(Uniform) : nullptr;
			return Source ? Source->DefaultValue : nullptr;
		};
		for (const TPair<const MIR::FValue*, TArray<double>>& Override : Overrides)
		{
			Interpreter.Overrides.Add(Override.Key, UE::MIRTests::FComponents(Override.Value));
		}
		return Interpreter.RunOutputs(OutOutputs, OutError);
	}

	FTranslation::FTranslation(EShaderPlatform InShaderPlatform)
		: ShaderPlatform(InShaderPlatform)
	{
	}

	FTranslation::~FTranslation() = default;

	bool FTranslation::Translate(UMaterialInterface& Material)
	{
		MaterialInterface.Reset(&Material);
		Resource.SetMaterial(Material.GetMaterial(), Cast<UMaterialInstance>(&Material), ShaderPlatform, EMaterialQualityLevel::High);
		Resource.GetStaticParameterSet(StaticParameters);
		if (ModifyStaticParameters)
		{
			ModifyStaticParameters(StaticParameters);
		}

		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = Resource.GetFeatureLevel();
		Params.QualityLevel = EMaterialQualityLevel::High;
		Params.StaticParameters = &StaticParameters;
		Params.PreviewExpression = PreviewExpression;
		Params.TargetInsights = Insights;
		Params.OutCompileErrors = &Errors;
		Params.OutErrorExpressions = &ErrorExpressions;
		Params.bForceDisableTranslationDDC = true;
		Params.bForceMaterialLayerDispatch = bForceMaterialLayerDispatch;

		const bool bSucceeded = MaterialTranslation::TranslateMaterialToMIR(Params, Module, CompilationOutput) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
		if (!bSucceeded && Errors.IsEmpty())
		{
			Errors.Add(TEXT("The translation failed without reporting an error."));
			ErrorExpressions.Add(nullptr);
		}
		return bSucceeded;
	}

	bool FTranslation::TranslateOrError(FAutomationTestBase& Test, UMaterialInterface& Material)
	{
		if (Translate(Material))
		{
			return true;
		}
		Test.AddError(FString::Printf(TEXT("MIR translation failed: %s"), *FString::Join(Errors, TEXT(" | "))));
		return false;
	}

	FString FTranslation::TranslateToHLSL()
	{
		FMaterialIRToHLSLTranslation HLSLTranslation{
			.Module = &Module,
			.Material = &Resource,
			.StaticParameters = &StaticParameters,
		};

		ShaderParameters.Reset();
		FShaderCompilerEnvironment Environment;
		HLSLTranslation.Run(ShaderParameters, Environment);

		FString Code;
		for (const TPair<FString, FString>& Parameter : ShaderParameters)
		{
			Code += Parameter.Value;
			Code += TEXT("\n");
		}
		return Code;
	}

	bool FTranslation::HasError(const TCHAR* Text) const
	{
		return Errors.ContainsByPredicate([Text](const FString& Error)
		{
			return Error.Contains(Text, ESearchCase::CaseSensitive);
		});
	}

	bool FTranslationTestHarness::TestShaderParameter(FAutomationTestBase& Test, const FTranslation& Translation, const TCHAR* Name, const TCHAR* Expected)
	{
		const FString* Actual = Translation.ShaderParameters.Find(Name);
		if (!Actual)
		{
			Test.AddError(FString::Printf(TEXT("No shader parameter '%s' was generated."), Name));
			return false;
		}

		if (!Actual->Equals(Expected, ESearchCase::CaseSensitive))
		{
			Test.AddError(FString::Printf(TEXT("Shader parameter '%s' mismatch.\nExpected:\n%s\nActual:\n%s"), Name, Expected, **Actual));
			return false;
		}
		return true;
	}

	bool FTranslationTestHarness::EvaluateExpression(FAutomationTestBase& Test, UMaterial& Material, UMaterialExpression& Expression, int32 OutputIndex, TArray<double>& OutValues)
	{
		static const TCHAR* const OutputName = TEXT("EvaluateExpression");

		UMaterialExpressionTranslationTestInputOutput* TestOutput = AddExpression<UMaterialExpressionTranslationTestInputOutput>(Material);
		TestOutput->Input.Connect(OutputIndex, &Expression);
		TestOutput->BuildFunction = [TestOutput](FMaterialEmitter& Em)
		{
			// The value is missing while the translator is still building the expression.
			const MIR::FValueRef Value = Em.Input(&TestOutput->Input);
			if (Value)
			{
				Em.SetCustomOutputs(OutputName, TConstArrayView<MIR::FValueRef>(&Value, 1), EMaterialOutputFrequency::PerPixel, EMaterialCustomOutputEvaluation::DedicatedEntryPoint);
			}
		};

		Material.UpdateCachedExpressionData();

		FTranslation Translation;
		const bool bTranslated = Translation.TranslateOrError(Test, Material);
		TestOutput->BuildFunction = nullptr;
		if (!bTranslated)
		{
			return false;
		}

		const FMaterialCustomOutputGroup* Group = MaterialTranslation::GetCustomOutputGroups(Translation.Module).FindByPredicate([](const FMaterialCustomOutputGroup& Candidate)
		{
			return Candidate.Name == OutputName;
		});
		if (!Group || Group->EntryPointIndex == INDEX_NONE)
		{
			Test.AddError(TEXT("The evaluated output has no entry point."));
			return false;
		}

		TArray<TArray<double>> Outputs;
		FString Error;
		if (!RunEntryPoint(Translation, Group->EntryPointIndex, {}, false, Outputs, Error))
		{
			Test.AddError(FString::Printf(TEXT("Running the entry point failed: %s"), *Error));
			return false;
		}
		OutValues.Reset();
		for (const TArray<double>& Output : Outputs)
		{
			OutValues.Append(Output);
		}
		return true;
	}

	UMaterialExpression* FTranslationTestHarness::AddScalar(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
		Constant->R = Value;
		return Constant;
	}

	UMaterialExpression* FTranslationTestHarness::AddVector(UMaterial& Material, const FLinearColor& Value)
	{
		UMaterialExpressionConstant3Vector* Constant = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		Constant->Constant = Value;
		return Constant;
	}

	bool FTranslationTestHarness::ExpectValues(FAutomationTestBase& Test, const TCHAR* What, const TArray<double>& Actual, TConstArrayView<double> Expected)
	{
		if (Actual.Num() != Expected.Num())
		{
			Test.AddError(FString::Printf(TEXT("%s: expected %d components, got %d."), What, Expected.Num(), Actual.Num()));
			return false;
		}
		for (int32 Index = 0; Index < Expected.Num(); ++Index)
		{
			if (!FMath::IsNearlyEqual(Actual[Index], Expected[Index], 1e-6))
			{
				Test.AddError(FString::Printf(TEXT("%s: component %d is %f, expected %f."), What, Index, Actual[Index], Expected[Index]));
				return false;
			}
		}
		return true;
	}

	bool FTranslationTestHarness::HasNumericParameter(FMaterialUniformTable const& InTable, EMaterialParameterType InType, FName InName)
	{
		return InTable.NumericParameters.ContainsByPredicate([InType, InName](FMaterialNumericParameterInfo const& Parameter)
		{
			return Parameter.ParameterType == InType && Parameter.ParameterInfo.GetName() == InName;
		});
	}
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
