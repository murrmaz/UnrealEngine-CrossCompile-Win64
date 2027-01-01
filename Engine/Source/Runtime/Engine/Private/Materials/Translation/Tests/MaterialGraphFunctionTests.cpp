// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Materials/Material.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "MIR/Tests/MIRTestUtils.h"
#include "RHIShaderPlatform.h"
#include "Templates/Function.h"
#include "UObject/StrongObjectPtr.h"

// Graph functions through the material translator: printed as HLSL functions, declared before they are defined, kept
// only when called, and reading the material's uniforms from their body.
namespace UE::MaterialGraphFunctionTests
{
	using namespace UE::MaterialTranslationTests;
	using namespace UE::MIRTests;
	using MIR::FValueRef;

	static constexpr EShaderPlatform TestShaderPlatform = SP_PCD3D_SM6;

	struct FTestFunctionOptions
	{
		// Whether the body multiplies its parameter by a named material uniform instead of a constant.
		bool bReadsUniform = false;

		// Whether the material output calls the function.
		bool bCalled = true;
	};

	// Declares "float3 TestTwice(float3 A) { return A * 2; }" and outputs a call to it, as the options say.
	static void BuildTestTwice(FMaterialEmitter& InOutEm, FTestFunctionOptions const& InOptions)
	{
		MIR::FFunctionGraphDesc Desc;
		Desc.Name = TEXTVIEW("TestTwice");
		Desc.ReturnType = Float(3);
		Desc.PushInputOnlyParameter(FName("A"), Float(3));

		MIR::FFunction* Function = InOutEm.BeginFunctionGraph(Desc);
		if (!Function)
		{
			return;
		}

		const FValueRef Factor = InOptions.bReadsUniform
			? InOutEm.NamedPrimitiveUniform(TEXT("LayerGain"), InOutEm.ConstantFloat(0.5f))
			: InOutEm.ConstantFloat(2.0f);
		(void)InOutEm.EndFunctionGraph(Function, InOutEm.Multiply(InOutEm.FunctionParameter(Function, 0), Factor));

		if (!InOptions.bCalled)
		{
			return;
		}

		const FValueRef UV = InOutEm.TexCoord(0);
		const FValueRef Argument = InOutEm.Vector3(InOutEm.Subscript(UV, 0), InOutEm.Subscript(UV, 1), InOutEm.Subscript(UV, 0));
		// A body is called only from the stage it is built for. An ordinary custom output is evaluated in the compute stage
		// too, so the call goes through an output with its own pixel stage entry point.
		const FValueRef Outputs[] = { InOutEm.Call(Function, { Argument }) };
		const bool DedicatedEntryPointFlags[] = { true };
		InOutEm.SetCustomOutputs(TEXTVIEW("GraphFunctionOutput"), Outputs, EMaterialOutputFrequency::PerPixel, DedicatedEntryPointFlags);
	}

	// Translates a material using the function, and lowers it to HLSL.
	static bool TranslateTestTwice(FAutomationTestBase& InOutTest, FTranslation& OutTranslation, TStrongObjectPtr<UMaterial>& OutMaterial, FTestFunctionOptions const& InOptions, FString& OutFunctions, FString& OutAll)
	{
		OutMaterial = NewTestMaterial(EMaterialTranslatorProfile::Standard);
		FTranslationTestHarness::AddTestOutput(*OutMaterial, [InOptions](FMaterialEmitter& Em)
		{
			BuildTestTwice(Em, InOptions);
		});

		if (!OutTranslation.TranslateOrError(InOutTest, *OutMaterial))
		{
			return false;
		}

		OutAll = OutTranslation.TranslateToHLSL();
		FString const* Functions = OutTranslation.ShaderParameters.Find(TEXT("custom_functions"));
		if (!Functions)
		{
			InOutTest.AddError(TEXT("No custom_functions shader parameter was generated."));
			return false;
		}
		OutFunctions = *Functions;
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialGraphFunctionPrintTest, "System.Engine.Materials.GraphFunctions.Print", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphFunctionPrintTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialGraphFunctionTests;

	FTranslation Translation{ TestShaderPlatform };
	TStrongObjectPtr<UMaterial> Material;
	FString Functions;
	FString All;
	if (!TranslateTestTwice(*this, Translation, Material, {}, Functions, All))
	{
		return false;
	}

	UTEST_TRUE("declared, then defined", ContainsInOrder(Functions, { TEXT("C1_TestTwice(inout FMaterialPixelParameters Parameters, "), TEXT("3 A);"), TEXT("C1_TestTwice(inout FMaterialPixelParameters Parameters, "), TEXT("3 A)"), TEXT("return ") }));
	UTEST_EQUAL("one declaration and one definition", CountOccurrences(Functions, TEXT("C1_TestTwice(")), 2);
	UTEST_TRUE("the body multiplies its parameter", Functions.Contains(TEXT("A * ")) || Functions.Contains(TEXT("* A")));
	UTEST_TRUE("the material calls it", All.Contains(TEXT("C1_TestTwice(Parameters, ")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialGraphFunctionUnreferencedTest, "System.Engine.Materials.GraphFunctions.Unreferenced", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphFunctionUnreferencedTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialGraphFunctionTests;

	{
		FTestFunctionOptions Options;
		Options.bCalled = false;

		FTranslation Translation{ TestShaderPlatform };
		TStrongObjectPtr<UMaterial> Material;
		FString Functions;
		FString All;
		if (!TranslateTestTwice(*this, Translation, Material, Options, Functions, All))
		{
			return false;
		}
		UTEST_FALSE("a function nothing calls is not printed", Functions.Contains(TEXT("TestTwice")));
	}
	return true;
}

// The body of a graph function reads a uniform from the material's buffer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialGraphFunctionUniformInBodyTest, "System.Engine.Materials.GraphFunctions.UniformInBody", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphFunctionUniformInBodyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialGraphFunctionTests;

	FTestFunctionOptions Options;
	Options.bReadsUniform = true;

	FTranslation Translation{ TestShaderPlatform };
	TStrongObjectPtr<UMaterial> Material;
	FString Functions;
	FString All;
	if (!TranslateTestTwice(*this, Translation, Material, Options, Functions, All))
	{
		return false;
	}

	const FString BufferRead = FString(MaterialTranslation::GetMaterialUBName(MIR::Stage_Pixel)) + TEXT(".PreshaderBuffer[");
	UTEST_TRUE("the body reads the material buffer", ContainsInOrder(Functions, { TEXT("C1_TestTwice("), TEXT("{"), *BufferRead, TEXT("return ") }));
	UTEST_TRUE("the uniform is the material's", FTranslationTestHarness::HasNumericParameter(Translation.CompilationOutput.UniformTable, EMaterialParameterType::Scalar, TEXT("LayerGain")));
	return true;
}

// The shape of a dispatch over graph functions: a loop over a fixed number of slots, running only the first SlotCount
// of them, each choosing one of three bodies through a branch chain on its case, and folding the bodies' results.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialGraphFunctionDispatchShapeTest, "System.Engine.Materials.GraphFunctions.DispatchShape", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMaterialGraphFunctionDispatchShapeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialGraphFunctionTests;

	TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	FTranslationTestHarness::AddTestOutput(*Material, [](FMaterialEmitter& Em)
	{
		// Declares "float4 <Name>(int Slot, float4 Acc)", its body built by BuildBody from the two parameters.
		auto DeclareBody = [&Em](FStringView InName, TFunctionRef<FValueRef(FValueRef, FValueRef)> BuildBody) -> MIR::FFunction*
		{
			MIR::FFunctionGraphDesc Desc;
			Desc.Name = InName;
			Desc.ReturnType = Float(4);
			Desc.PushInputOnlyParameter(FName("Slot"), MIR::FType::MakeIntScalar());
			Desc.PushInputOnlyParameter(FName("Acc"), Float(4));
			MIR::FFunction* Function = Em.BeginFunctionGraph(Desc);
			if (Function)
			{
				(void)Em.EndFunctionGraph(Function, BuildBody(Em.FunctionParameter(Function, 0), Em.FunctionParameter(Function, 1)));
			}
			return Function;
		};

		MIR::FFunction* const Bodies[] =
		{
			DeclareBody(TEXTVIEW("DispatchL0"), [&Em](FValueRef Slot, FValueRef Acc)
			{
				return Em.Add(Acc, Em.CastToFloat(Slot, 4));
			}),
			// A body with a loop of its own, as a layer may have.
			DeclareBody(TEXTVIEW("DispatchL1"), [&Em](FValueRef Slot, FValueRef Acc)
			{
				const FValueRef Value = Em.LoopIterationValue(Float(4));
				const FValueRef Next = Em.Add(Value, Em.CastToFloat(Em.LoopIterationIndex(Value), 4));
				return Em.Loop(Value, Acc, Em.ConstantInt(16), Next);
			}),
			DeclareBody(TEXTVIEW("DispatchL2"), [&Em](FValueRef Slot, FValueRef Acc)
			{
				return Em.Multiply(Acc, Em.ConstantFloat(2.0f));
			}),
		};
		if (!Bodies[0] || !Bodies[1] || !Bodies[2])
		{
			return;
		}

		const FValueRef UV = Em.TexCoord(0);
		const FValueRef Init = Em.Vector4(Em.Subscript(UV, 0), Em.Subscript(UV, 1), Em.ConstantFloat(0.0f), Em.ConstantFloat(1.0f));
		const FValueRef SlotCount = Em.CastToInt(Em.NamedPrimitiveUniform(TEXT("SlotCount"), Em.ConstantFloat(3.0f)), 1);
		const FValueRef CaseOffset = Em.CastToInt(Em.NamedPrimitiveUniform(TEXT("CaseOffset"), Em.ConstantFloat(0.0f)), 1);

		const FValueRef Acc = Em.LoopIterationValue(Float(4));
		const FValueRef Slot = Em.LoopIterationIndex(Acc);
		const FValueRef Case = Em.Add(Slot, CaseOffset);
		const FValueRef CaseResult = Em.Branch(Em.Equals(Case, Em.ConstantInt(0)), Em.Call(Bodies[0], { Slot, Acc }),
			Em.Branch(Em.Equals(Case, Em.ConstantInt(1)), Em.Call(Bodies[1], { Slot, Acc }), Em.Call(Bodies[2], { Slot, Acc })));
		const FValueRef Next = Em.Branch(Em.LessThan(Slot, SlotCount), CaseResult, Acc);

		const FValueRef Outputs[] = { Em.Loop(Acc, Init, Em.ConstantInt(8), Next, {}, MIR::ELoopControlHint::DontUnroll) };
		const bool DedicatedEntryPointFlags[] = { true };
		Em.SetCustomOutputs(TEXTVIEW("DispatchOutput"), Outputs, EMaterialOutputFrequency::PerPixel, DedicatedEntryPointFlags);
	});

	FTranslation Translation{ TestShaderPlatform };
	if (!Translation.TranslateOrError(*this, *Material))
	{
		return false;
	}
	const FString All = Translation.TranslateToHLSL();
	FString const* Functions = Translation.ShaderParameters.Find(TEXT("custom_functions"));
	UTEST_NOT_NULL("custom_functions is generated", Functions);

	TCHAR const* const BodyNames[] = { TEXT("_DispatchL0("), TEXT("_DispatchL1("), TEXT("_DispatchL2(") };
	for (TCHAR const* BodyName : BodyNames)
	{
		UTEST_EQUAL(*FString::Printf(TEXT("%s is declared and defined once"), BodyName), CountOccurrences(*Functions, BodyName), 2);
	}

	const int32 DispatchLoop = All.Find(TEXT("LOOP for (int _i"), ESearchCase::CaseSensitive);
	UTEST_TRUE("the dispatch loop is printed with LOOP", DispatchLoop != INDEX_NONE);
	for (TCHAR const* BodyName : BodyNames)
	{
		const FString CallSite = FString(BodyName) + TEXT("Parameters, ");
		UTEST_EQUAL(*FString::Printf(TEXT("%s is called once"), BodyName), CountOccurrences(All, *CallSite), 1);
		UTEST_TRUE(*FString::Printf(TEXT("%s is called inside the dispatch loop"), BodyName), All.Find(CallSite, ESearchCase::CaseSensitive) > DispatchLoop);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
