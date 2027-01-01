// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "HAL/IConsoleManager.h"
#include "MaterialShared.h"
#include "Materials/MaterialInsights.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionBlend.h"
#include "Materials/MaterialExpressionBlendMaterialAttributes.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionClearCoatNormalCustomOutput.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "RHIShaderPlatform.h"
#include "StaticParameterSet.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

// Legacy content can wire a MaterialAttributes output into a primitive input. The legacy translator compiles one
// attribute at a time and a MaterialAttributes producer yields the attribute being compiled, so the primitive input
// reads that attribute. The compatibility profile does the same.
//
// Each test builds a graph around a "signature" Make MaterialAttributes, whose pins hold distinct constants exactly
// representable as floats. Both translators only emit the pin of the attribute they select, so which constants appear
// in the generated Material.ush tells which attribute was read.
namespace MaterialAttributesInPrimitiveSocketTests
{
	struct FSignature
	{
		EMaterialProperty Property;
		float Value;
		const TCHAR* Text;
	};

	static const FSignature Signatures[] =
	{
		{ MP_BaseColor,				0.1875f, TEXT("0.18750000") },
		{ MP_Metallic,				0.3125f, TEXT("0.31250000") },
		{ MP_Specular,				0.4375f, TEXT("0.43750000") },
		{ MP_Roughness,				0.5625f, TEXT("0.56250000") },
		{ MP_EmissiveColor,			0.6875f, TEXT("0.68750000") },
		{ MP_AmbientOcclusion,		0.8125f, TEXT("0.81250000") },
		{ MP_WorldPositionOffset,	0.9375f, TEXT("0.93750000") },
	};

	static const TCHAR* GetPropertyName(EMaterialProperty Property)
	{
		return *FMaterialAttributeDefinitionMap::GetAttributeName(Property);
	}

	static TStrongObjectPtr<UMaterial> CreateMaterial(EMaterialTranslatorProfile Profile)
	{
		TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = Profile;
		return Material;
	}

	using UE::MaterialTranslationTests::AddExpression;

	// Whether a graph legacy rejects reaches MIR. From mode 2 up, r.Material.Translator.EnforceLegacySupport translates
	// every material with the legacy translator first.
	static bool IsNewTranslatorAvailable(FAutomationTestBase& Test)
	{
		const IConsoleVariable* EnforceLegacySupport = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.EnforceLegacySupport"));
		if (EnforceLegacySupport && EnforceLegacySupport->GetInt() >= 2)
		{
			Test.AddInfo(TEXT("Skipped: legacy support is enforced for every translation (r.Material.Translator.EnforceLegacySupport)."));
			return false;
		}
		return true;
	}

	// A Make MaterialAttributes with a signature constant on each signature pin.
	static UMaterialExpressionMakeMaterialAttributes* AddSignatureMake(UMaterial& Material)
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		for (const FSignature& Signature : Signatures)
		{
			UMaterialExpression* Constant;
			if (FMaterialAttributeDefinitionMap::GetValueType(Signature.Property) == MCT_Float1)
			{
				UMaterialExpressionConstant* Scalar = AddExpression<UMaterialExpressionConstant>(Material);
				Scalar->R = Signature.Value;
				Constant = Scalar;
			}
			else
			{
				UMaterialExpressionConstant3Vector* Vector = AddExpression<UMaterialExpressionConstant3Vector>(Material);
				Vector->Constant = FLinearColor(Signature.Value, Signature.Value, Signature.Value);
				Constant = Vector;
			}

			switch (Signature.Property)
			{
				case MP_BaseColor:				Make->BaseColor.Connect(0, Constant); break;
				case MP_Metallic:				Make->Metallic.Connect(0, Constant); break;
				case MP_Specular:				Make->Specular.Connect(0, Constant); break;
				case MP_Roughness:				Make->Roughness.Connect(0, Constant); break;
				case MP_EmissiveColor:			Make->EmissiveColor.Connect(0, Constant); break;
				case MP_AmbientOcclusion:		Make->AmbientOcclusion.Connect(0, Constant); break;
				case MP_WorldPositionOffset:	Make->WorldPositionOffset.Connect(0, Constant); break;
				default:						checkNoEntry(); break;
			}
		}
		return Make;
	}

	// A value varying per pixel, so that nothing it is combined with gets folded into a constant or the preshader.
	static UMaterialExpression* AddVaryingScalar(UMaterial& Material)
	{
		UMaterialExpressionTextureCoordinate* Coordinates = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(Material);
		Mask->Input.Connect(0, Coordinates);
		Mask->R = true;
		Mask->G = false;
		Mask->B = false;
		Mask->A = false;
		return Mask;
	}

	// lerp(Source, 0, varying): a primitive socket reading Source, keeping it in the generated code.
	static UMaterialExpressionLinearInterpolate* AddLerp(UMaterial& Material, UMaterialExpression* Source, int32 SourceOutput = 0)
	{
		UMaterialExpressionLinearInterpolate* Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(Material);
		Lerp->A.Connect(SourceOutput, Source);
		Lerp->ConstB = 0.0f;
		Lerp->Alpha.Connect(0, AddVaryingScalar(Material));
		return Lerp;
	}

	// Translates Material with the translator of its profile into the generated Material.ush. Empty on failure, with the
	// errors in OutErrors.
	// Usage other than Default translates a material bake.
	static FString TranslateMaterialSource(UMaterial& Material, TArray<FString>& OutErrors, UMaterialExpression* PreviewExpression = nullptr, EMaterialShaderMapUsage::Type Usage = EMaterialShaderMapUsage::Default)
	{
		Material.UpdateCachedExpressionData();

		FMaterialResource Resource;
		Resource.SetMaterial(&Material, nullptr, GMaxRHIShaderPlatform, EMaterialQualityLevel::High);

		FStaticParameterSet StaticParameters;
		Resource.GetStaticParameterSet(StaticParameters);

		FMaterialShaderMapId ShaderMapId;
		Resource.BuildShaderMapId(ShaderMapId, nullptr);
		ShaderMapId.Usage = Usage;

		FTranslateMaterialParams Params;
		Params.Material = &Resource;
		Params.FeatureLevel = GetMaxSupportedFeatureLevel(Resource.GetShaderPlatform());
		Params.QualityLevel = Resource.GetQualityLevel();
		Params.StaticParameters = &StaticParameters;
		Params.ShaderMapId = &ShaderMapId;
		Params.OutCompileErrors = &OutErrors;
		Params.bForceDisableTranslationDDC = true;
		Params.PreviewExpression = PreviewExpression;

		FMaterialCompilationOutput CompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		if (MaterialTranslation::TranslateMaterialToHLSL(Params, CompilationOutput, MaterialEnvironment) != MaterialTranslation::EMaterialTranslationResult::Succeeded || !MaterialEnvironment.IsValid())
		{
			// The legacy translator reports its errors on the material resource.
			for (const FString& Error : Resource.GetCompileErrors())
			{
				OutErrors.AddUnique(Error);
			}
			return FString();
		}

		const FString* Source = MaterialEnvironment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
		return Source ? *Source : FString();
	}

	enum class ETranslator : uint8
	{
		Legacy,
		Compatibility,
	};

	static const TCHAR* GetTranslatorName(ETranslator Translator)
	{
		return Translator == ETranslator::Legacy ? TEXT("Legacy") : TEXT("MIR");
	}

	// Builds a graph on a new material translated by Translator, translates it, and checks that exactly the signatures of
	// ExpectedProperties appear in the generated code. BuildGraph returns the expression to preview, if any.
	static bool TestReadAttributes(FAutomationTestBase& Test, ETranslator Translator, TFunctionRef<UMaterialExpression*(UMaterial&)> BuildGraph, TConstArrayView<EMaterialProperty> ExpectedProperties, EMaterialShaderMapUsage::Type Usage = EMaterialShaderMapUsage::Default)
	{
		const TCHAR* TranslatorName = GetTranslatorName(Translator);
		TStrongObjectPtr<UMaterial> Material = CreateMaterial(Translator == ETranslator::Legacy ? EMaterialTranslatorProfile::Legacy : EMaterialTranslatorProfile::Compatibility);
		UMaterialExpression* PreviewExpression = BuildGraph(*Material);

		TArray<FString> Errors;
		const FString Source = TranslateMaterialSource(*Material, Errors, PreviewExpression, Usage);
		for (const FString& Error : Errors)
		{
			Test.AddError(FString::Printf(TEXT("%s: %s"), TranslatorName, *Error));
		}
		if (Source.IsEmpty())
		{
			Test.AddError(FString::Printf(TEXT("%s: translation failed."), TranslatorName));
			return false;
		}

		bool bResult = true;
		for (const FSignature& Signature : Signatures)
		{
			const bool bExpected = ExpectedProperties.Contains(Signature.Property);
			const bool bFound = Source.Contains(Signature.Text, ESearchCase::CaseSensitive);
			if (bExpected != bFound)
			{
				Test.AddError(FString::Printf(TEXT("%s: %s attribute %s."), TranslatorName, GetPropertyName(Signature.Property), bExpected ? TEXT("expected but not read") : TEXT("read but not expected")));
				bResult = false;
			}
		}
		return bResult;
	}

	// TestReadAttributes for both translators.
	static bool TestReadAttributesLikeLegacy(FAutomationTestBase& Test, TFunctionRef<UMaterialExpression*(UMaterial&)> BuildGraph, TConstArrayView<EMaterialProperty> ExpectedProperties)
	{
		const bool bLegacy = TestReadAttributes(Test, ETranslator::Legacy, BuildGraph, ExpectedProperties);
		const bool bCompatibility = TestReadAttributes(Test, ETranslator::Compatibility, BuildGraph, ExpectedProperties);
		return bLegacy && bCompatibility;
	}

	// A material function with one input of InputType, whose output returns lerp(input, 0, varying) when bLerp, the input
	// itself otherwise.
	static TStrongObjectPtr<UMaterialFunction> CreateFunction(EFunctionInputType InputType, bool bLerp)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));

		UMaterialExpressionFunctionInput* Input = AddExpression<UMaterialExpressionFunctionInput>(*Function);
		Input->InputName = TEXT("In");
		Input->InputType = InputType;
		Input->ConditionallyGenerateId(true);

		UMaterialExpressionFunctionOutput* Output = AddExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Out");
		Output->ConditionallyGenerateId(true);

		if (bLerp)
		{
			UMaterialExpressionTextureCoordinate* Coordinates = AddExpression<UMaterialExpressionTextureCoordinate>(*Function);
			UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(*Function);
			Mask->Input.Connect(0, Coordinates);
			Mask->R = true;
			Mask->G = false;
			Mask->B = false;
			Mask->A = false;

			UMaterialExpressionLinearInterpolate* Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(*Function);
			Lerp->A.Connect(0, Input);
			Lerp->ConstB = 0.0f;
			Lerp->Alpha.Connect(0, Mask);
			Output->A.Connect(0, Lerp);
		}
		else
		{
			Output->A.Connect(0, Input);
		}

		Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateFromFunctionResource();
		return Function;
	}

	static UMaterialExpressionMaterialFunctionCall* AddCall(UMaterial& Material, UMaterialFunctionInterface& Function, UMaterialExpression* Argument)
	{
		UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(Material);
		Call->SetMaterialFunction(&Function);
		Call->FunctionInputs[0].Input.Connect(0, Argument);
		return Call;
	}

	// Adds a Set MaterialAttributes pin for Property, returning its input.
	static FExpressionInput& AddSetPin(UMaterialExpressionSetMaterialAttributes& Set, EMaterialProperty Property)
	{
		Set.AttributeSetTypes.Add(FMaterialAttributeDefinitionMap::GetID(Property));
		return Set.Inputs.AddDefaulted_GetRef();
	}

	// A binary expression reading Source on A and a varying value on B.
	template <typename ExpressionType>
	static UMaterialExpression* AddVaryingBinary(UMaterial& Material, UMaterialExpression* Source)
	{
		ExpressionType* Expression = AddExpression<ExpressionType>(Material);
		Expression->A.Connect(0, Source);
		Expression->B.Connect(0, AddVaryingScalar(Material));
		return Expression;
	}

	// A unary expression reading Source, scaled by a varying value so that it is not folded.
	template <typename ExpressionType>
	static UMaterialExpression* AddVaryingUnary(UMaterial& Material, UMaterialExpression* Source)
	{
		ExpressionType* Expression = AddExpression<ExpressionType>(Material);
		Expression->Input.Connect(0, Source);
		return AddVaryingBinary<UMaterialExpressionMultiply>(Material, Expression);
	}

	// A primitive expression reading a MaterialAttributes value, see FPrimitiveReaderCase.
	using FAddPrimitiveReader = UMaterialExpression* (*)(UMaterial& Material, UMaterialExpression* Source);

	struct FPrimitiveReaderCase
	{
		const TCHAR* Name;
		FAddPrimitiveReader AddReader;
	};

	// Expressions with primitive inputs reading Source, each kept in the generated code by a varying value.
	static const FPrimitiveReaderCase PrimitiveReaderCases[] =
	{
		{ TEXT("Add"),		&AddVaryingBinary<UMaterialExpressionAdd> },
		{ TEXT("Subtract"),	&AddVaryingBinary<UMaterialExpressionSubtract> },
		{ TEXT("Multiply"),	&AddVaryingBinary<UMaterialExpressionMultiply> },
		{ TEXT("Max"),		&AddVaryingBinary<UMaterialExpressionMax> },
		{ TEXT("Append"),	&AddVaryingBinary<UMaterialExpressionAppendVector> },
		{ TEXT("Abs"),		&AddVaryingUnary<UMaterialExpressionAbs> },
		{ TEXT("Saturate"),	&AddVaryingUnary<UMaterialExpressionSaturate> },
		{ TEXT("Clamp"),	&AddVaryingUnary<UMaterialExpressionClamp> },
		{ TEXT("Mask"),		[](UMaterial& Material, UMaterialExpression* Source) -> UMaterialExpression*
			{
				UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(Material);
				Mask->Input.Connect(0, Source);
				// R exists on every attribute, scalar or vector.
				Mask->R = true;
				Mask->G = false;
				Mask->B = false;
				Mask->A = false;
				return AddVaryingBinary<UMaterialExpressionMultiply>(Material, Mask);
			} },
		{ TEXT("LerpAlpha"),	[](UMaterial& Material, UMaterialExpression* Source) -> UMaterialExpression*
			{
				UMaterialExpressionLinearInterpolate* Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(Material);
				Lerp->A.Connect(0, AddVaryingScalar(Material));
				Lerp->ConstB = 0.0f;
				Lerp->Alpha.Connect(0, Source);
				return Lerp;
			} },
		{ TEXT("LerpAB"),	[](UMaterial& Material, UMaterialExpression* Source) -> UMaterialExpression*
			{
				UMaterialExpressionLinearInterpolate* Lerp = AddExpression<UMaterialExpressionLinearInterpolate>(Material);
				Lerp->A.Connect(0, Source);
				Lerp->B.Connect(0, Source);
				Lerp->Alpha.Connect(0, AddVaryingScalar(Material));
				return Lerp;
			} },
	};

	// A MaterialAttributes expression passing the signature Make through, see FMaterialAttributesProducerCase.
	using FAddMaterialAttributesProducer = UMaterialExpression* (*)(UMaterial& Material, UMaterialExpression* Signature);

	struct FMaterialAttributesProducerCase
	{
		const TCHAR* Name;
		FAddMaterialAttributesProducer AddProducer;
	};

	// Expressions producing MaterialAttributes from the signature Make, keeping its attributes unchanged.
	static const FMaterialAttributesProducerCase MaterialAttributesProducerCases[] =
	{
		{ TEXT("Make"),	[](UMaterial& Material, UMaterialExpression* Signature) -> UMaterialExpression*
			{
				return Signature;
			} },
		{ TEXT("Set"),	[](UMaterial& Material, UMaterialExpression* Signature) -> UMaterialExpression*
			{
				// Sets an attribute out of the signature, keeping the others.
				UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(Material);
				Set->Inputs[0].Connect(0, Signature);
				AddSetPin(*Set, MP_Opacity).Connect(0, AddVaryingScalar(Material));
				return Set;
			} },
		{ TEXT("Blend"),	[](UMaterial& Material, UMaterialExpression* Signature) -> UMaterialExpression*
			{
				UMaterialExpressionBlendMaterialAttributes* Blend = AddExpression<UMaterialExpressionBlendMaterialAttributes>(Material);
				Blend->A.Connect(0, Signature);
				Blend->B.Connect(0, Signature);
				Blend->Alpha.Connect(0, AddVaryingScalar(Material));
				return Blend;
			} },
		{ TEXT("Get"),	[](UMaterial& Material, UMaterialExpression* Signature) -> UMaterialExpression*
			{
				// The MaterialAttributes output passes its input through.
				UMaterialExpressionGetMaterialAttributes* Get = AddExpression<UMaterialExpressionGetMaterialAttributes>(Material);
				Get->MaterialAttributes.Connect(0, Signature);
				return Get;
			} },
		{ TEXT("NamedReroute"),	[](UMaterial& Material, UMaterialExpression* Signature) -> UMaterialExpression*
			{
				UMaterialExpressionNamedRerouteDeclaration* Declaration = AddExpression<UMaterialExpressionNamedRerouteDeclaration>(Material);
				Declaration->Name = TEXT("Signature");
				Declaration->VariableGuid = FGuid::NewGuid();
				Declaration->Input.Connect(0, Signature);
				UMaterialExpressionNamedRerouteUsage* Usage = AddExpression<UMaterialExpressionNamedRerouteUsage>(Material);
				Usage->SetDeclaration(Declaration);
				return Usage;
			} },
	};
}

// With nothing reading the signature Make, no signature appears: the checks do not match the material template.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBaselineTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Baseline",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBaselineTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		AddSignatureMake(Material);
		return nullptr;
	}, {});
	return !HasAnyErrors();
}

// MakeMaterialAttributes -> Lerp -> BaseColor pin: the Lerp reads BaseColor. MIR used to read EmissiveColor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketLerpTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Lerp",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketLerpTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	for (const EMaterialProperty Property : { MP_BaseColor, MP_Metallic, MP_Roughness, MP_EmissiveColor, MP_AmbientOcclusion, MP_WorldPositionOffset })
	{
		AddInfo(FString::Printf(TEXT("Pin %s"), GetPropertyName(Property)));
		TestReadAttributesLikeLegacy(*this, [Property](UMaterial& Material) -> UMaterialExpression*
		{
			UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
			FExpressionInput* Pin = Material.GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(Property);
			Pin->Connect(0, Lerp);
			return nullptr;
		}, { Property });
	}
	return !HasAnyErrors();
}

// Two Lerps of the same Make feed BaseColor and Roughness: each reads its own pin's attribute.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketTwoPinsTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.TwoPins",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketTwoPinsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, Make));
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddLerp(Material, Make));
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// One Lerp feeds BaseColor and Metallic. Known divergence: legacy compiles the Lerp once, for BaseColor which it compiles
// first, and shares it with Metallic; MIR gives each pin its own attribute.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketSharedTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Shared",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketSharedTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	auto BuildGraph = [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Lerp);
		Material.GetEditorOnlyData()->Metallic.Connect(0, Lerp);
		return nullptr;
	};
	TestReadAttributes(*this, ETranslator::Legacy, BuildGraph, { MP_BaseColor });
	TestReadAttributes(*this, ETranslator::Compatibility, BuildGraph, { MP_BaseColor, MP_Metallic });
	return !HasAnyErrors();
}

// One Lerp feeds BaseColor and WorldPositionOffset. Legacy caches per shader stage, so it agrees with MIR here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketSharedAcrossStagesTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.SharedAcrossStages",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketSharedAcrossStagesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Lerp);
		Material.GetEditorOnlyData()->WorldPositionOffset.Connect(0, Lerp);
		return nullptr;
	}, { MP_BaseColor, MP_WorldPositionOffset });
	return !HasAnyErrors();
}

// Make -> float3 function input -> Lerp in the function -> BaseColor pin (the Fortress_BaseMaterial case).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionInputTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionInput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionInputTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, true);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddCall(Material, *Function, AddSignatureMake(Material)));
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// The same function called for BaseColor and for Roughness: each call reads its own pin's attribute.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionTwoCallsTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionTwoCalls",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionTwoCallsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, true);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddCall(Material, *Function, Make));
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddCall(Material, *Function, Make));
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// Make -> MaterialAttributes function input -> output -> Lerp -> BaseColor: the function passes the whole value.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionPassThroughTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionPassThrough",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionPassThroughTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_MaterialAttributes, false);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMaterialFunctionCall* Call = AddCall(Material, *Function, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, Call));
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Make -> Reroute -> StaticSwitch -> Lerp -> BaseColor: pass-through expressions keep the whole value.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketPassThroughTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.PassThrough",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketPassThroughTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionReroute* Reroute = AddExpression<UMaterialExpressionReroute>(Material);
		Reroute->Input.Connect(0, AddSignatureMake(Material));

		UMaterialExpressionStaticSwitch* Switch = AddExpression<UMaterialExpressionStaticSwitch>(Material);
		Switch->DefaultValue = true;
		Switch->A.Connect(0, Reroute);

		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, Switch));
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Make -> Custom HLSL input -> BaseColor: a Custom input has no declared type, yet reads a primitive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketCustomTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Custom",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketCustomTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionCustom* Custom = AddExpression<UMaterialExpressionCustom>(Material);
		Custom->Code = TEXT("return In * Scale;");
		Custom->OutputType = CMOT_Float3;
		Custom->Inputs.Reset();
		FCustomInput& In = Custom->Inputs.AddDefaulted_GetRef();
		In.InputName = TEXT("In");
		In.Input.Connect(0, AddSignatureMake(Material));
		FCustomInput& Scale = Custom->Inputs.AddDefaulted_GetRef();
		Scale.InputName = TEXT("Scale");
		Scale.Input.Connect(0, AddVaryingScalar(Material));

		Material.GetEditorOnlyData()->BaseColor.Connect(0, Custom);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Make -> Break MaterialAttributes Roughness output -> BaseColor: Break reads the attribute of its own output.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBreakTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Break",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBreakTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionBreakMaterialAttributes* Break = AddExpression<UMaterialExpressionBreakMaterialAttributes>(Material);
		Break->MaterialAttributes.Connect(0, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, Break, 3)); // The Roughness output.
		return nullptr;
	}, { MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: signature Make -> Lerp -> Make BaseColor and Roughness pins -> MaterialAttributes output.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketMakePinTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.MakePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketMakePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpressionMakeMaterialAttributes* Signature = AddSignatureMake(Material);
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->BaseColor.Connect(0, AddLerp(Material, Signature));
		Make->Roughness.Connect(0, AddLerp(Material, Signature));
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Make);
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: signature Make wired straight into Make BaseColor and Set Roughness pins.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketAttributePinTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.AttributePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketAttributePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpressionMakeMaterialAttributes* Signature = AddSignatureMake(Material);
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->BaseColor.Connect(0, Signature);

		UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(Material);
		Set->Inputs[0].Connect(0, Make);
		AddSetPin(*Set, MP_Roughness).Connect(0, AddLerp(Material, Signature));

		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Set);
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: Blend whose Alpha reads the signature Make, read by a Make BaseColor pin. The Blend is
// built for BaseColor, so its Alpha reads BaseColor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBlendAlphaTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.BlendAlpha",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBlendAlphaTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;

		// A white BaseColor on A, so that blending it with the default black of B keeps the Alpha.
		UMaterialExpressionConstant3Vector* White = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		White->Constant = FLinearColor::White;
		UMaterialExpressionMakeMaterialAttributes* A = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		A->BaseColor.Connect(0, White);

		UMaterialExpressionBlendMaterialAttributes* Blend = AddExpression<UMaterialExpressionBlendMaterialAttributes>(Material);
		Blend->A.Connect(0, A);
		Blend->Alpha.Connect(0, AddLerp(Material, AddSignatureMake(Material)));

		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->BaseColor.Connect(0, Blend);
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Make);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Previewing the Lerp compiles it as EmissiveColor, like legacy (FMatExpressionPreview). Only the MIR side is checked:
// the legacy translator previews through a material editor resource, not the preview expression of the translation.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketPreviewTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Preview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketPreviewTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Lerp);
		return Lerp;
	}, { MP_EmissiveColor });
	return !HasAnyErrors();
}

// A custom output reading the Lerp: legacy compiles custom outputs with no current attribute, so no attribute is read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketCustomOutputTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.CustomOutput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketCustomOutputTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	if (!IsNewTranslatorAvailable(*this))
	{
		return true;
	}

	auto BuildGraph = [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.SetShadingModel(MSM_ClearCoat);
		UMaterialExpressionClearCoatNormalCustomOutput* Output = AddExpression<UMaterialExpressionClearCoatNormalCustomOutput>(Material);
		Output->Input.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		return nullptr;
	};

	// Only the MIR side is checked: whether legacy errors or compiles the Lerp without its A input is not the point.
	TestReadAttributes(*this, ETranslator::Compatibility, BuildGraph, {});
	return !HasAnyErrors();
}

// Make -> float3 input of an outer function, which passes it to the float3 input of an inner function that lerps it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketNestedFunctionTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.NestedFunction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketNestedFunctionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Inner = CreateFunction(FunctionInput_Vector3, true);

	TStrongObjectPtr<UMaterialFunction> Outer(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialExpressionFunctionInput* Input = AddExpression<UMaterialExpressionFunctionInput>(*Outer);
	Input->InputName = TEXT("In");
	Input->InputType = FunctionInput_Vector3;
	Input->ConditionallyGenerateId(true);
	UMaterialExpressionMaterialFunctionCall* InnerCall = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Outer);
	InnerCall->SetMaterialFunction(Inner.Get());
	InnerCall->FunctionInputs[0].Input.Connect(0, Input);
	UMaterialExpressionFunctionOutput* Output = AddExpression<UMaterialExpressionFunctionOutput>(*Outer);
	Output->OutputName = TEXT("Out");
	Output->A.Connect(0, InnerCall);
	Output->ConditionallyGenerateId(true);
	Outer->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateFromFunctionResource();

	TestReadAttributesLikeLegacy(*this, [&Outer](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddCall(Material, *Outer, Make));
		Material.GetEditorOnlyData()->Specular.Connect(0, AddCall(Material, *Outer, Make));
		return nullptr;
	}, { MP_BaseColor, MP_Specular });
	return !HasAnyErrors();
}

// A call to an instance of a function links its inputs into, and compiles, the function at the root of the instance's parents.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionInstanceTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionInstance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionInstanceTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, true);
	TStrongObjectPtr<UMaterialFunctionInstance> Parent(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	Parent->SetParent(Function.Get());
	TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
	Instance->SetParent(Parent.Get());

	const auto BuildGraph = [&Instance](UMaterial& Material) -> UMaterialExpression*
	{
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddCall(Material, *Instance, AddSignatureMake(Material)));
		return nullptr;
	};
	TestReadAttributesLikeLegacy(*this, BuildGraph, { MP_BaseColor });

	// An instance that lost its parent has no inputs and outputs. Translating refreshes the call, which disconnects BaseColor, so the
	// attribute's default is used.
	TStrongObjectPtr<UMaterialExpressionMaterialFunctionCall> Call;
	TestReadAttributes(*this, ETranslator::Legacy, [&Call, &Instance, &Parent](UMaterial& Material) -> UMaterialExpression*
	{
		Instance->Parent = Parent.Get();
		Call.Reset(AddCall(Material, *Instance, AddSignatureMake(Material)));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Call.Get());
		Instance->Parent = nullptr;
		return nullptr;
	}, {});
	TestEqual(TEXT("The number of inputs of a call to an instance without a parent"), Call->FunctionInputs.Num(), 0);
	TestEqual(TEXT("The number of outputs of a call to an instance without a parent"), Call->FunctionOutputs.Num(), 0);
	return !HasAnyErrors();
}

// Baking BaseColor reads it like rendering does, the BaseColor attribute. Only the MIR side is checked: the legacy
// translator bakes through a material proxy, not the shader map usage of the translation.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBakeTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Bake",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBakeTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	// Only the baked pin is connected: Substrate hidden conversion builds every pin, bake or not.
	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		return nullptr;
	}, { MP_BaseColor }, EMaterialShaderMapUsage::MaterialExportBaseColor);
	return !HasAnyErrors();
}

// Collecting insights reads the connection values recorded while building split expressions.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketInsightsTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Insights",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketInsightsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;
	using namespace UE::MaterialTranslationTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, true);
	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
	UMaterialExpressionMakeMaterialAttributes* Make = MaterialAttributesInPrimitiveSocketTests::AddSignatureMake(*Material);
	UMaterialExpressionLinearInterpolate* Lerp = MaterialAttributesInPrimitiveSocketTests::AddLerp(*Material, Make);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, Lerp);
	Material->GetEditorOnlyData()->Roughness.Connect(0, MaterialAttributesInPrimitiveSocketTests::AddCall(*Material, *Function, Make));
	Material->UpdateCachedExpressionData();

	FMaterialInsights Insights;
	FTranslation Translation;
	Translation.Insights = &Insights;
	if (!Translation.TranslateOrError(*this, *Material))
	{
		return false;
	}

	const FString HLSL = Translation.TranslateToHLSL();
	TestTrue(TEXT("BaseColor reads the BaseColor attribute"), HLSL.Contains(TEXT("0.18750000")));
	TestTrue(TEXT("Roughness reads the Roughness attribute"), HLSL.Contains(TEXT("0.56250000")));
	TestFalse(TEXT("Nothing reads the EmissiveColor attribute"), HLSL.Contains(TEXT("0.68750000")));
	TestTrue(TEXT("The Make to Lerp connection is recorded"), Insights.ConnectionInsights.ContainsByPredicate([Make, Lerp](const FMaterialInsights::FConnectionInsight& Insight)
	{
		return Insight.InputObject == Lerp && Insight.OutputExpression == Make && Insight.InputIndex == 0;
	}));
	return !HasAnyErrors();
}

// The standard profile keeps rejecting a MaterialAttributes value in a primitive socket.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketStandardProfileTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.StandardProfile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketStandardProfileTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterial> Material = CreateMaterial(EMaterialTranslatorProfile::Standard);
	Material->GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(*Material, AddSignatureMake(*Material)));

	TArray<FString> Errors;
	const FString Source = TranslateMaterialSource(*Material, Errors);
	for (const FString& Error : Errors)
	{
		AddInfo(FString::Printf(TEXT("Translation error: %s"), *Error));
	}
	TestTrue(TEXT("Translation fails"), Source.IsEmpty());
	TestTrue(TEXT("The Lerp rejects the MaterialAttributes value"), Errors.ContainsByPredicate([](const FString& Error)
	{
		return Error.Contains(TEXT("Expected a primitive value, got a 'MaterialAttributes' instead"));
	}));
	return !HasAnyErrors();
}

// Make -> each primitive reader -> a scalar, vector and vertex stage pin: the reader reads the pin's attribute.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketReadersTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Readers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketReadersTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	for (const FPrimitiveReaderCase& Reader : PrimitiveReaderCases)
	{
		for (const EMaterialProperty Property : { MP_BaseColor, MP_Metallic, MP_WorldPositionOffset })
		{
			AddInfo(FString::Printf(TEXT("%s -> %s"), Reader.Name, GetPropertyName(Property)));
			TestReadAttributesLikeLegacy(*this, [&Reader, Property](UMaterial& Material) -> UMaterialExpression*
			{
				Material.GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(Property)->Connect(0, Reader.AddReader(Material, AddSignatureMake(Material)));
				return nullptr;
			}, { Property });
		}
	}
	return !HasAnyErrors();
}

// Make -> each MaterialAttributes producer -> each primitive reader -> BaseColor: producers yield the attribute being read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketProducersTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Producers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketProducersTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	for (const FMaterialAttributesProducerCase& Producer : MaterialAttributesProducerCases)
	{
		for (const FPrimitiveReaderCase& Reader : PrimitiveReaderCases)
		{
			AddInfo(FString::Printf(TEXT("%s -> %s -> BaseColor"), Producer.Name, Reader.Name));
			TestReadAttributesLikeLegacy(*this, [&Producer, &Reader](UMaterial& Material) -> UMaterialExpression*
			{
				UMaterialExpression* Source = Producer.AddProducer(Material, AddSignatureMake(Material));
				Material.GetEditorOnlyData()->BaseColor.Connect(0, Reader.AddReader(Material, Source));
				return nullptr;
			}, { MP_BaseColor });
		}
	}
	return !HasAnyErrors();
}

// A MaterialAttributes material: Make -> each primitive reader -> Make Metallic pin -> MaterialAttributes output.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketReadersInMakePinTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.ReadersInMakePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketReadersInMakePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	for (const FPrimitiveReaderCase& Reader : PrimitiveReaderCases)
	{
		AddInfo(FString::Printf(TEXT("%s -> Make Metallic"), Reader.Name));
		TestReadAttributesLikeLegacy(*this, [&Reader](UMaterial& Material) -> UMaterialExpression*
		{
			Material.bUseMaterialAttributes = true;
			UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
			Make->Metallic.Connect(0, Reader.AddReader(Material, AddSignatureMake(Material)));
			Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Make);
			return nullptr;
		}, { MP_Metallic });
	}
	return !HasAnyErrors();
}

// Make -> Lerp -> Abs -> Add -> Metallic, and Make -> Multiply -> Lerp -> Specular: every expression between the reader
// and the pin is built for the pin's attribute.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketChainTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.Chain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketChainTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		UMaterialExpression* Metallic = AddVaryingBinary<UMaterialExpressionAdd>(Material, AddVaryingUnary<UMaterialExpressionAbs>(Material, AddLerp(Material, Make)));
		Material.GetEditorOnlyData()->Metallic.Connect(0, Metallic);
		Material.GetEditorOnlyData()->Specular.Connect(0, AddLerp(Material, AddVaryingBinary<UMaterialExpressionMultiply>(Material, Make)));
		return nullptr;
	}, { MP_Metallic, MP_Specular });
	return !HasAnyErrors();
}

// Make -> float3 function input -> function output -> BaseColor: the function input itself reads the primitive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionInputDirectTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionInputDirect",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionInputDirectTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, false);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, AddCall(Material, *Function, Make)));
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddLerp(Material, AddCall(Material, *Function, Make)));
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// Make -> MaterialAttributes function input -> Lerp in the function -> BaseColor and Roughness: the Lerp inside the
// function reads the attribute of the pin its call feeds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionReaderTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionReader",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionReaderTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_MaterialAttributes, true);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddSignatureMake(Material);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddCall(Material, *Function, Make));
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddCall(Material, *Function, Make));
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: Make -> float3 function input of a call -> Make Roughness pin.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketFunctionInMakePinTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.FunctionInMakePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketFunctionInMakePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TStrongObjectPtr<UMaterialFunction> Function = CreateFunction(FunctionInput_Vector3, true);
	TestReadAttributesLikeLegacy(*this, [&Function](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->Roughness.Connect(0, AddCall(Material, *Function, AddSignatureMake(Material)));
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Make);
		return nullptr;
	}, { MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: Make with Lerps of the signature on BaseColor and Roughness -> Blend of it with itself
// -> MaterialAttributes output. The Blend reads its inputs per attribute, and so each Lerp.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBlendOfReadersTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.BlendOfReaders",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBlendOfReadersTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpressionMakeMaterialAttributes* Signature = AddSignatureMake(Material);
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->BaseColor.Connect(0, AddLerp(Material, Signature));
		Make->Roughness.Connect(0, AddLerp(Material, Signature));

		UMaterialExpressionBlendMaterialAttributes* Blend = AddExpression<UMaterialExpressionBlendMaterialAttributes>(Material);
		Blend->A.Connect(0, Make);
		Blend->B.Connect(0, Make);
		Blend->Alpha.Connect(0, AddVaryingScalar(Material));
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Blend);
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// Make with a Lerp of the signature on Roughness -> Break Roughness output -> BaseColor: the Lerp reads Roughness, the
// attribute Break reads, not BaseColor, the pin.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBreakOfReaderTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.BreakOfReader",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBreakOfReaderTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Make->Roughness.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		UMaterialExpressionBreakMaterialAttributes* Break = AddExpression<UMaterialExpressionBreakMaterialAttributes>(Material);
		Break->MaterialAttributes.Connect(0, Make);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddLerp(Material, Break, 3)); // The Roughness output.
		return nullptr;
	}, { MP_Roughness });
	return !HasAnyErrors();
}

// Make -> Lerp -> VertexInterpolator -> BaseColor: the Lerp reads the attribute of the pin reading the interpolator. Only
// the MIR side is checked: legacy compiles interpolator inputs before any attribute, so the Make yields no value and the
// translation fails.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketVertexInterpolatorTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.VertexInterpolator",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketVertexInterpolatorTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	if (!IsNewTranslatorAvailable(*this))
	{
		return true;
	}

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(Material);
		Interpolator->Input.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Interpolator);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Make -> Lerp -> a custom output and BaseColor. The custom output reads no attribute, and BaseColor still reads its own
// whichever of the two builds the Lerp first. Only the MIR side is checked, like CustomOutput.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketSharedWithCustomOutputTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.SharedWithCustomOutput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketSharedWithCustomOutputTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	if (!IsNewTranslatorAvailable(*this))
	{
		return true;
	}

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.SetShadingModel(MSM_ClearCoat);
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
		UMaterialExpressionClearCoatNormalCustomOutput* Output = AddExpression<UMaterialExpressionClearCoatNormalCustomOutput>(Material);
		Output->Input.Connect(0, Lerp);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, Lerp);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// Make -> Lerp -> AmbientOcclusion of a volume material, which the Substrate conversion reads as a root pin. Only the MIR
// side is checked: legacy reads the pin with the blendable Substrate GBuffer format, not with the adaptive one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketVolumeAmbientOcclusionTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.VolumeAmbientOcclusion",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketVolumeAmbientOcclusionTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.MaterialDomain = MD_Volume;
		Material.BlendMode = BLEND_Additive;
		Material.GetEditorOnlyData()->AmbientOcclusion.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		return nullptr;
	}, { MP_AmbientOcclusion });
	return !HasAnyErrors();
}

// Make -> If.A -> Metallic: the comparison operand reads the pin's attribute, although the input also accepts
// MaterialAttributes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketIfOperandTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.IfOperand",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketIfOperandTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionIf* If = AddExpression<UMaterialExpressionIf>(Material);
		If->A.Connect(0, AddSignatureMake(Material));
		If->B.Connect(0, AddVaryingScalar(Material));
		If->AGreaterThanB.Connect(0, AddVaryingScalar(Material));
		UMaterialExpressionConstant* Zero = AddExpression<UMaterialExpressionConstant>(Material);
		Zero->R = 0.0f;
		If->ALessThanB.Connect(0, Zero); // Differs from AGreaterThanB, or the If folds away with A.
		Material.GetEditorOnlyData()->Metallic.Connect(0, If);
		return nullptr;
	}, { MP_Metallic });
	return !HasAnyErrors();
}

// Make -> Lerp -> two Multiply -> BaseColor and Roughness: the shared Lerp is reported, as legacy gives both the
// attribute it compiles first.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketSharedThroughReadersTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.SharedThroughReaders",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketSharedThroughReadersTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	AddExpectedMessagePlain(TEXT("feeds several attributes"), ELogVerbosity::Display, EAutomationExpectedMessageFlags::Contains, 1);
	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));
		Material.GetEditorOnlyData()->BaseColor.Connect(0, AddVaryingBinary<UMaterialExpressionMultiply>(Material, Lerp));
		Material.GetEditorOnlyData()->Roughness.Connect(0, AddVaryingBinary<UMaterialExpressionMultiply>(Material, Lerp));
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// A MaterialAttributes material: one Lerp read by a Set BaseColor pin and a Set custom attribute pin, which reports the
// divergence for a custom attribute slot. Only the MIR side is checked, as the custom slot reads no signature.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketCustomAttributePinTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.CustomAttributePin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketCustomAttributePinTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		Material.SetShadingModel(MSM_ClearCoat);
		UMaterialExpressionLinearInterpolate* Lerp = AddLerp(Material, AddSignatureMake(Material));

		UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(Material);
		AddSetPin(*Set, MP_BaseColor).Connect(0, Lerp);
		Set->AttributeSetTypes.Add(FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("ClearCoatBottomNormal")));
		Set->Inputs.AddDefaulted_GetRef().Connect(0, Lerp);

		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Set);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// A MaterialAttributes material outputting a Blend of the signature Make: the Blend blends the whole MaterialAttributes
// values, so every signature is read. Only the MIR side is checked, as legacy has no Blend.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketBlendOfMaterialAttributesTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.BlendOfMaterialAttributes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketBlendOfMaterialAttributesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;
		UMaterialExpressionBlend* Blend = AddExpression<UMaterialExpressionBlend>(Material);
		Blend->A.Connect(0, AddSignatureMake(Material));
		Blend->B.Connect(0, AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material));
		Blend->Alpha.Connect(0, AddVaryingScalar(Material));
		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Blend);
		return nullptr;
	}, { MP_BaseColor, MP_Metallic, MP_Specular, MP_Roughness, MP_EmissiveColor, MP_AmbientOcclusion, MP_WorldPositionOffset });
	return !HasAnyErrors();
}

// Make -> If.A, with MaterialAttributes arms, -> BaseColor: the comparison operand reads the pin's attribute although
// the If outputs MaterialAttributes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketIfOperandWithMaterialAttributesArmsTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.IfOperandWithMaterialAttributesArms",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketIfOperandWithMaterialAttributesArmsTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		UMaterialExpressionMakeMaterialAttributes* Greater = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Greater->BaseColor.Connect(0, AddVaryingScalar(Material));
		UMaterialExpressionIf* If = AddExpression<UMaterialExpressionIf>(Material);
		If->A.Connect(0, AddSignatureMake(Material));
		If->B.Connect(0, AddVaryingScalar(Material));
		If->AGreaterThanB.Connect(0, Greater);
		// Each arm sets BaseColor, which legacy compiles, and they differ, or the If folds away with A.
		UMaterialExpressionConstant* Zero = AddExpression<UMaterialExpressionConstant>(Material);
		Zero->R = 0.0f;
		UMaterialExpressionMakeMaterialAttributes* Less = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		Less->BaseColor.Connect(0, Zero);
		If->ALessThanB.Connect(0, Less);
		Material.GetEditorOnlyData()->BaseColor.Connect(0, If);
		return nullptr;
	}, { MP_BaseColor });
	return !HasAnyErrors();
}

// A MaterialAttributes material: BlendMaterialAttributes wired straight to the MaterialAttributes output, with its
// Alpha reading the signature Make directly. Each active output attribute reads its own attribute through Alpha, not EmissiveColor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketRootBlendAlphaTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.RootBlendAlpha",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketRootBlendAlphaTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributesLikeLegacy(*this, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bUseMaterialAttributes = true;

		// Varying BaseColor and Roughness on A so neither folds away when blended with default B, keeping Alpha live for both.
		UMaterialExpressionMakeMaterialAttributes* A = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
		A->BaseColor.Connect(0, AddVaryingScalar(Material));
		A->Roughness.Connect(0, AddVaryingScalar(Material));

		UMaterialExpressionBlendMaterialAttributes* Blend = AddExpression<UMaterialExpressionBlendMaterialAttributes>(Material);
		Blend->A.Connect(0, A);
		Blend->Alpha.Connect(0, AddSignatureMake(Material));

		Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Blend);
		return nullptr;
	}, { MP_BaseColor, MP_Roughness });
	return !HasAnyErrors();
}

// A thin-surface Substrate material: Make -> Lerp -> SurfaceThickness pin reads SurfaceThickness (not EmissiveColor).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialAttributesInPrimitiveSocketSurfaceThicknessTest,
	"System.Engine.Materials.Translation.MaterialAttributesInPrimitiveSocket.SurfaceThickness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialAttributesInPrimitiveSocketSurfaceThicknessTest::RunTest(const FString& Parameters)
{
	using namespace MaterialAttributesInPrimitiveSocketTests;

	TestReadAttributes(*this, ETranslator::Compatibility, [](UMaterial& Material) -> UMaterialExpression*
	{
		Material.bIsThinSurface = true;
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
		Material.GetEditorOnlyData()->SurfaceThickness.UseConstant = false;
		Material.GetEditorOnlyData()->SurfaceThickness.Connect(0, AddLerp(Material, AddSignatureMake(Material)));
		return nullptr;
	}, {});
	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
