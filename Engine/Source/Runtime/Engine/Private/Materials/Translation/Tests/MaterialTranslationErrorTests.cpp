// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/Engine.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRValues.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Misc/ScopeExit.h"
#include "Tasks/Task.h"
#include "Textures/TextureSamplerType.h"

// How the errors of a translation are attributed to the expressions and inputs they come from. The material editor
// prefixes them with "(Node <Class>)" and shows them on that expression.
namespace UE::MaterialTranslationErrorTests
{
	using namespace UE::MaterialTranslationTests;

	// Returns the index of the first error starting with Prefix, INDEX_NONE if none.
	static int32 FindErrorStartingWith(const FTranslation& Translation, const TCHAR* Prefix)
	{
		return Translation.Errors.IndexOfByPredicate([Prefix](const FString& Error)
		{
			return Error.StartsWith(Prefix, ESearchCase::CaseSensitive);
		});
	}
}

// An extern reporting an error from its analysis, where the frontend is no longer building expressions, has it attributed
// to the expression it was emitted for. Clip is not allowed in opaque surfaces, nor in the vertex stage.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationExternErrorAttributionTest,
	"System.Engine.Materials.Translation.Errors.ExternAttribution",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationExternErrorAttributionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationErrorTests;

	struct FCase
	{
		const TCHAR* Name;
		EBlendMode BlendMode;
		EMaterialProperty Property;
		const TCHAR* ExpectedError;
	};
	const FCase Cases[] = {
		{ TEXT("Opaque"), BLEND_Opaque, MP_AmbientOcclusion, TEXT("(Node Clip) Clip cannot be used in Opaque surface materials") },
		{ TEXT("Vertex stage"), BLEND_Masked, MP_WorldPositionOffset, TEXT("(Node Clip) MaterialExpressionClip is not valid in the Vertex stage.") },
	};

	for (const FCase& Case : Cases)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		Material->BlendMode = Case.BlendMode;

		UMaterialExpressionConstant* Value = AddExpression<UMaterialExpressionConstant>(*Material);
		Value->R = 0.5f;
		UMaterialExpressionClip* Clip = AddExpression<UMaterialExpressionClip>(*Material);
		Clip->Value.Connect(0, Value);
		Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(Case.Property)->Connect(0, Clip);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		UTEST_FALSE(*FString::Printf(TEXT("%s: the translation fails"), Case.Name), Translation.Translate(*Material));

		const int32 ErrorIndex = FindErrorStartingWith(Translation, Case.ExpectedError);
		UTEST_TRUE(*FString::Printf(TEXT("%s: the error names the Clip node (%s)"), Case.Name, *FString::Join(Translation.Errors, TEXT(" | "))), ErrorIndex != INDEX_NONE);
		UTEST_TRUE(*FString::Printf(TEXT("%s: the error is attributed to the Clip node"), Case.Name), Translation.ErrorExpressions[ErrorIndex] == Clip);
		UTEST_TRUE(*FString::Printf(TEXT("%s: the error is shown on the Clip node"), Case.Name), Clip->LastErrorText.StartsWith(Case.ExpectedError, ESearchCase::CaseSensitive));
	}

	return true;
}

// A type error on the value of an input names that input, here a texture where AppendVector takes scalars and vectors.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationInputNameErrorTest,
	"System.Engine.Materials.Translation.Errors.InputName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationInputNameErrorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationErrorTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionTextureObject* Texture = AddExpression<UMaterialExpressionTextureObject>(*Material);
	Texture->Texture = GEngine->DefaultTexture;
	UMaterialExpressionAppendVector* Append = AddExpression<UMaterialExpressionAppendVector>(*Material);
	Append->A.Connect(0, Texture);
	Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, Append);
	Material->UpdateCachedExpressionData();

	FTranslation Translation;
	UTEST_FALSE(TEXT("The translation fails"), Translation.Translate(*Material));

	const TCHAR* ExpectedError = TEXT("(Node AppendVector) From expression input 'A': ");
	const int32 ErrorIndex = FindErrorStartingWith(Translation, ExpectedError);
	UTEST_TRUE(*FString::Printf(TEXT("The error names the input (%s)"), *FString::Join(Translation.Errors, TEXT(" | "))), ErrorIndex != INDEX_NONE);
	UTEST_TRUE(TEXT("The error is attributed to the AppendVector node"), Translation.ErrorExpressions[ErrorIndex] == Append);
	return true;
}

// Two expressions sampling the same texture share its uniform, yet each samples it with its own sampler type: a wrong
// one is reported whichever expression declares the texture first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationOwnSamplerTypeErrorTest,
	"System.Engine.Materials.Translation.Errors.OwnSamplerType",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationOwnSamplerTypeErrorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationErrorTests;

	UTexture2D* Texture = GEngine->DefaultTexture;
	const EMaterialSamplerType RightSamplerType = UE::Textures::GetSamplerTypeForTexture(Texture);
	const EMaterialSamplerType WrongSamplerType = RightSamplerType == SAMPLERTYPE_LinearColor ? SAMPLERTYPE_Color : SAMPLERTYPE_LinearColor;

	struct FCase
	{
		const TCHAR* Name;
		EMaterialTranslatorProfile Profile;
		EMaterialProperty RightProperty;
		EMaterialProperty WrongProperty;
	};
	const FCase Cases[] = {
		{ TEXT("Compatibility"), EMaterialTranslatorProfile::Compatibility, MP_BaseColor, MP_EmissiveColor },
		{ TEXT("Compatibility, swapped"), EMaterialTranslatorProfile::Compatibility, MP_EmissiveColor, MP_BaseColor },
		{ TEXT("Standard"), EMaterialTranslatorProfile::Standard, MP_BaseColor, MP_EmissiveColor },
		{ TEXT("Standard, swapped"), EMaterialTranslatorProfile::Standard, MP_EmissiveColor, MP_BaseColor },
	};

	for (const FCase& Case : Cases)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Case.Profile);

		UMaterialExpressionTextureSample* RightSample = AddExpression<UMaterialExpressionTextureSample>(*Material);
		RightSample->Texture = Texture;
		RightSample->SamplerType = RightSamplerType;
		UMaterialExpressionTextureSample* WrongSample = AddExpression<UMaterialExpressionTextureSample>(*Material);
		WrongSample->Texture = Texture;
		WrongSample->SamplerType = WrongSamplerType;
		Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(Case.RightProperty)->Connect(0, RightSample);
		Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(Case.WrongProperty)->Connect(0, WrongSample);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		UTEST_FALSE(*FString::Printf(TEXT("%s: the translation fails"), Case.Name), Translation.Translate(*Material));

		const int32 ErrorIndex = Translation.Errors.IndexOfByPredicate([](const FString& Error)
		{
			return Error.Contains(TEXT("Sampler type is"), ESearchCase::CaseSensitive);
		});
		UTEST_TRUE(*FString::Printf(TEXT("%s: the wrong sampler type is reported (%s)"), Case.Name, *FString::Join(Translation.Errors, TEXT(" | "))), ErrorIndex != INDEX_NONE);
		UTEST_TRUE(*FString::Printf(TEXT("%s: the error is attributed to the expression with the wrong sampler type"), Case.Name), Translation.ErrorExpressions[ErrorIndex] == WrongSample);
		UTEST_FALSE(*FString::Printf(TEXT("%s: no error is attributed to the expression with the right sampler type"), Case.Name), Translation.ErrorExpressions.Contains(RightSample));

		// By the time the compatibility profile checks the sampler type, both expressions have declared the texture.
		if (Case.Profile == EMaterialTranslatorProfile::Compatibility)
		{
			int32 NumTextureUniforms = 0;
			for (const MIR::FValue* Value : Translation.Module.GetValues())
			{
				NumTextureUniforms += Value->IsA(MIR::VK_TextureUniformRef) ? 1 : 0;
			}
			UTEST_EQUAL(*FString::Printf(TEXT("%s: the two expressions share the uniform of the texture"), Case.Name), NumTextureUniforms, 1);
		}
	}

	return true;
}

// Dividing by a constant zero is an error in the Standard profile. The Compatibility profile clamps zero and near-zero divisors to
// UE_DELTA, and the Standard profile near-zero ones per r.Material.Translator.ClampNearZeroDivisors, folding like the preshader.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationDivisorTest,
	"System.Engine.Materials.Translation.Errors.Divisor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationDivisorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationErrorTests;
	using FEmit = TFunction<MIR::FValueRef(FMaterialEmitter&)>;
	constexpr EMaterialTranslatorProfile Standard = EMaterialTranslatorProfile::Standard;
	constexpr EMaterialTranslatorProfile Compatibility = EMaterialTranslatorProfile::Compatibility;

	// Translates a material outputting the value Emit returns, setting OutFolded to it if it is a float constant.
	const auto Translate = [](FTranslation& Translation, EMaterialTranslatorProfile Profile, const FEmit& Emit, float* OutFolded = nullptr)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
		FTranslationTestHarness::AddTestOutput(*Material, [&Emit, OutFolded](FMaterialEmitter& Em)
		{
			const MIR::FValueRef Value = Emit(Em);
			if (const MIR::FConstant* Constant = OutFolded ? MIR::As<MIR::FConstant>(Value.Value) : nullptr)
			{
				*OutFolded = Constant->Float;
			}
			Em.SetCustomOutputs(TEXTVIEW("Divisor"), MakeArrayView(&Value, 1), EMaterialOutputFrequency::PerPixel);
		});
		return Translation.Translate(*Material);
	};

	const TPair<FEmit, const TCHAR*> ErrorCases[] = {
		{ [](FMaterialEmitter& Em) { return Em.Fmod(Em.ConstantFloat(1.5f), Em.ConstantFloat(0.0f)); }, TEXT("Division by zero.") },
		{ [](FMaterialEmitter& Em) { return Em.Divide(Em.ConstantFloat2(FVector2f(1.0f, 2.0f)), Em.ConstantFloat2(FVector2f(1.0f, 0.0f))); }, TEXT("Division by zero.") },
		{ [](FMaterialEmitter& Em) { return Em.Divide(Em.ConstantFloat3(FVector3f(1.0f)), Em.ConstantFloat2(FVector2f(2.0f, 3.0f))); }, TEXT("Division by zero.") },
	};
	for (const TPair<FEmit, const TCHAR*>& Case : ErrorCases)
	{
		FTranslation Translation;
		UTEST_FALSE(TEXT("The translation fails"), Translate(Translation, Standard, Case.Key));
		UTEST_TRUE(*FString::Printf(TEXT("The error is \"%s\" (%s)"), Case.Value, *FString::Join(Translation.Errors, TEXT(" | "))),
			Translation.Errors.ContainsByPredicate([&Case](const FString& Error) { return Error.Contains(Case.Value); }));
	}

	FTranslation CompatibilityTranslation;
	float CompatibilityFolded = 0.0f;
	UTEST_TRUE(TEXT("Compatibility translates a zero divisor"), Translate(CompatibilityTranslation, Compatibility, ErrorCases[0].Key, &CompatibilityFolded));
	UTEST_EQUAL_TOLERANCE(TEXT("Compatibility folds a zero divisor clamped"), CompatibilityFolded, fmodf(1.5f, UE_DELTA), 0.0f);

	// Set at the highest priority so nothing set earlier overrides it, then restored with its original priority.
	IConsoleVariable* ClampNearZeroDivisors = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.ClampNearZeroDivisors"));
	UTEST_NOT_NULL(TEXT("r.Material.Translator.ClampNearZeroDivisors exists"), ClampNearZeroDivisors);
	const bool bPreviousValue = ClampNearZeroDivisors->GetBool();
	const EConsoleVariableFlags PreviousFlags = ClampNearZeroDivisors->GetFlags();
	ON_SCOPE_EXIT
	{
		ClampNearZeroDivisors->Set(bPreviousValue, ECVF_SetByConsole);
		ClampNearZeroDivisors->SetFlags(PreviousFlags);
	};

	struct FConfig
	{
		EMaterialTranslatorProfile Profile;
		bool bClamp;
		float Divisor;
	};
	for (const FConfig& Config : { FConfig{ Compatibility, false, UE_DELTA }, FConfig{ Standard, true, UE_DELTA }, FConfig{ Standard, false, 1e-7f } })
	{
		ClampNearZeroDivisors->Set(Config.bClamp, ECVF_SetByConsole);
		const float Divisor = Config.Divisor;
		const TPair<FEmit, float> FoldCases[] = {
			{ [](FMaterialEmitter& Em) { return Em.Fmod(Em.ConstantFloat(1.5f), Em.ConstantFloat(1e-7f)); }, fmodf(1.5f, Divisor) },
			{ [](FMaterialEmitter& Em) { return Em.Divide(Em.ConstantFloat(2.0f), Em.ConstantFloat(1e-7f)); }, 2.0f / Divisor },
			{ [](FMaterialEmitter& Em) { return Em.Reciprocal(Em.ConstantFloat(-1e-7f)); }, -1.0f / Divisor },
		};
		for (const TPair<FEmit, float>& Case : FoldCases)
		{
			FTranslation Translation;
			float Folded = 0.0f;
			UTEST_TRUE(TEXT("The translation succeeds"), Translate(Translation, Config.Profile, Case.Key, &Folded));
			UTEST_EQUAL_TOLERANCE(TEXT("The division folds like the preshader"), Folded, Case.Value, 0.0f);
		}
	}

	return true;
}

// A cancelled translation ends as cancelled and reports no error, whether its token is cancelled before it starts or by an
// expression while it is built. The same materials translated without a cancel end as failed, with the error, and as
// succeeded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationCancelledTest,
	"System.Engine.Materials.Translation.Errors.Cancelled",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationCancelledTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationErrorTests;
	using MaterialTranslation::EMaterialTranslationResult;

	const auto Translate = [](UMaterial& Material, const UE::Tasks::FCancellationToken& Token, TArray<FString>& OutErrors, TArray<TObjectPtr<UMaterialExpression>>& OutErrorExpressions)
	{
		FMaterialResource Resource;
		Resource.SetMaterial(&Material, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);
		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = Resource.GetFeatureLevel();
		Params.QualityLevel = EMaterialQualityLevel::High;
		Params.StaticParameters = &StaticParameters;
		Params.OutCompileErrors = &OutErrors;
		Params.OutErrorExpressions = &OutErrorExpressions;
		Params.bForceDisableTranslationDDC = true;
		Params.CancellationToken = &Token;

		MIR::FModule Module;
		FMaterialCompilationOutput CompilationOutput;
		return MaterialTranslation::TranslateMaterialToMIR(Params, Module, CompilationOutput);
	};

	TArray<FString> Errors;
	TArray<TObjectPtr<UMaterialExpression>> ErrorExpressions;

	// AppendVector takes no texture: the error is found while the expressions are built, before the first step ends.
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		UMaterialExpressionTextureObject* Texture = AddExpression<UMaterialExpressionTextureObject>(*Material);
		Texture->Texture = GEngine->DefaultTexture;
		UMaterialExpressionAppendVector* Append = AddExpression<UMaterialExpressionAppendVector>(*Material);
		Append->A.Connect(0, Texture);
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, Append);
		Material->UpdateCachedExpressionData();

		UE::Tasks::FCancellationToken CancelledToken;
		CancelledToken.Cancel();
		UTEST_TRUE(TEXT("A translation cancelled before it starts ends as cancelled"), Translate(*Material, CancelledToken, Errors, ErrorExpressions) == EMaterialTranslationResult::Cancelled);
		UTEST_TRUE(TEXT("A cancelled translation reports no error"), Errors.IsEmpty() && ErrorExpressions.IsEmpty());
		UTEST_TRUE(TEXT("A cancelled translation shows no error on the node"), Append->LastErrorText.IsEmpty());

		const UE::Tasks::FCancellationToken Token;
		UTEST_TRUE(TEXT("The same material ends as failed without a cancel"), Translate(*Material, Token, Errors, ErrorExpressions) == EMaterialTranslationResult::Failed);
		UTEST_TRUE(TEXT("The failed translation reports the error"), !Errors.IsEmpty() && ErrorExpressions.Contains(Append));
		UTEST_FALSE(TEXT("The failed translation shows the error on the node"), Append->LastErrorText.IsEmpty());
	}

	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		UE::Tasks::FCancellationToken CancelledWhileBuilding;
		SetTestOutput(*Material, [&CancelledWhileBuilding](FMaterialEmitter&)
		{
			CancelledWhileBuilding.Cancel();
		});
		Material->UpdateCachedExpressionData();
		UTEST_TRUE(TEXT("A translation cancelled while an expression is built ends as cancelled"), Translate(*Material, CancelledWhileBuilding, Errors, ErrorExpressions) == EMaterialTranslationResult::Cancelled);
		UTEST_TRUE(TEXT("The translation cancelled while building reports no error"), Errors.IsEmpty() && ErrorExpressions.IsEmpty());

		SetTestOutput(*Material, nullptr);
		const UE::Tasks::FCancellationToken Token;
		UTEST_TRUE(TEXT("The same material ends as succeeded without a cancel"), Translate(*Material, Token, Errors, ErrorExpressions) == EMaterialTranslationResult::Succeeded);
	}

	// Two outputs are queued together: the one built first cancels, and the other is left on the stack.
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		UE::Tasks::FCancellationToken CancelledByFirst;
		int32 NumBuilt = 0;
		const auto CountAndCancel = [&CancelledByFirst, &NumBuilt](FMaterialEmitter&)
		{
			++NumBuilt;
			CancelledByFirst.Cancel();
		};
		FTranslationTestHarness::AddTestOutput(*Material, CountAndCancel);
		FTranslationTestHarness::AddTestOutput(*Material, CountAndCancel);
		Material->UpdateCachedExpressionData();
		UTEST_TRUE(TEXT("A translation cancelled by the first of two expressions ends as cancelled"), Translate(*Material, CancelledByFirst, Errors, ErrorExpressions) == EMaterialTranslationResult::Cancelled);
		UTEST_EQUAL(TEXT("Expressions built once the translation is cancelled"), NumBuilt, 1);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
