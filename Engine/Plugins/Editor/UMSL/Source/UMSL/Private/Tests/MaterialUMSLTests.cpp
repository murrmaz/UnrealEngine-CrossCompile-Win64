// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Algo/Find.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCollection.h"
#include "Engine/ToonProfile.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionUMSL.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationTesting.h"
#include "Materials/UMSLCodeUsage.h"
#include "Materials/UMSLCompiler.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "RenderUtils.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "RHIShaderPlatform.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "VT/RuntimeVirtualTexture.h"

// Tests of UMSL, the language of the UMSL material expression. Each value case parses its code with FUMSLCompiler, translates the module to MIR and HLSL,
// and runs it through the test interpreter (see UE::MaterialTranslationTests::RunEntryPoint) to check what it computes.
// It runs once with inputs only known when the shader runs, so control flow is dynamic, and once with constant inputs,
// which MIR folds at translation time.
namespace UMSLTests
{
	using FValueRef = MIR::FValueRef;
	using UE::MaterialTranslationTests::AddExpression;

	static const TCHAR* TestOutputName = TEXT("UMSLTest");

	// Values of the inputs X, Y, Z and W the code reads.
	struct FInputs
	{
		double X = 0.0;
		double Y = 0.0;
		double Z = 0.0;
		double W = 0.0;
	};

	// What the code computes from its inputs: the scalars of its outputs, one after the other.
	using FOut = TArray<double>;
	using FExpected = TFunction<FOut(const FInputs&)>;

	// The value of a bool scalar.
	static double Bool(bool bValue)
	{
		return bValue ? 1.0 : 0.0;
	}

	// The inputs each value case runs with: X and Y in [0, 1], Z signed and W a small integer, e.g. a count.
	static const FInputs InputSets[] = {
		{ 0.25, 0.75, -1.5, 3.0 },
		{ 0.8, 0.1, 2.25, 0.0 },
		{ 0.5, 0.5, 0.0, 7.0 },
	};

	// Names of the inputs, by index in[i]. The last one has no value, like an unconnected input pin.
	static const TCHAR* const InputNames[] = { TEXT("X"), TEXT("Y"), TEXT("Z"), TEXT("W"), TEXT("Unconnected") };
	static constexpr int32 NumInputs = UE_ARRAY_COUNT(InputNames);

	// Names of the two texture parameters, Tex and Tex2. They are distinct parameters of the same texture.
	static const TCHAR* const TextureNames[] = { TEXT("Tex"), TEXT("Tex2") };
	static constexpr int32 NumTextures = UE_ARRAY_COUNT(TextureNames);

	// Provides the code with the inputs X, Y, Z, W and Unconnected (also read as in[0] to in[4]), and the textures Tex
	// and Tex2. Inputs are constant, or the components of the first two texture coordinates, whose values the
	// interpreter is given.
	struct FTestHost
	{
		int32 NumOutputs = 1;
		const FInputs* ConstantInputs = nullptr;

		// Declares more on the compiler, e.g. the values a test of the host reads.
		TFunction<void(FUMSLCompiler&)> DeclareMore;

		void Declare(FUMSLCompiler& Compiler) const
		{
			auto ReadInput = [Constants = ConstantInputs](FMaterialEmitter& Em, int32 Index) -> FValueRef
			{
				if (Index == NumInputs - 1)
				{
					return {};
				}
				if (Constants)
				{
					const double Values[] = { Constants->X, Constants->Y, Constants->Z, Constants->W };
					return Em.ConstantFloat(static_cast<float>(Values[Index]));
				}
				return Em.Subscript(Em.TexCoord(Index / 2), Index % 2);
			};
			Compiler.DeclareOutputs(NumOutputs);
			Compiler.DeclareInputs(NumInputs, ReadInput);
			for (int32 Index = 0; Index < NumInputs; ++Index)
			{
				Compiler.DeclareValue({ .Name = InputNames[Index], .KindNoun = TEXT("an input"), .Read = [ReadInput, Index](FMaterialEmitter& Em) { return ReadInput(Em, Index); } });
			}
			for (const TCHAR* const TextureName : TextureNames)
			{
				Compiler.DeclareValue({ .Name = TextureName, .KindNoun = TEXT("a parameter"), .Read = [TextureName](FMaterialEmitter& Em)
				{
					return Em.TextureUniform(FName(*FString::Printf(TEXT("UMSLTest%s"), TextureName)), GEngine->DefaultTexture, MIR::FType::MakeTexture2D(), SAMPLERTYPE_Color);
				} });
			}
			if (DeclareMore)
			{
				DeclareMore(Compiler);
			}
		}
	};

	static TStrongObjectPtr<UMaterial> CreateTestMaterial(EMaterialTranslatorProfile Profile)
	{
		TStrongObjectPtr<UMaterial> Material = UE::MaterialTranslationTests::NewTestMaterial(Profile);

		// The texture the code samples must be referenced by the material.
		AddExpression<UMaterialExpressionTextureObject>(*Material)->Texture = GEngine->DefaultTexture;
		Material->UpdateCachedExpressionData();
		return Material;
	}

	static const TCHAR* GetProfileName(EMaterialTranslatorProfile Profile)
	{
		return Profile == EMaterialTranslatorProfile::Compatibility ? TEXT("Compatibility") : TEXT("Standard");
	}

	// A module translated from UMSL code, whose outputs are the custom outputs of a dedicated pixel entry point.
	struct FTranslation
	{
		// The translation of the material running the code, which holds the module.
		UE::MaterialTranslationTests::FTranslation MaterialTranslation;
		const MIR::FModule& Module = MaterialTranslation.Module;

		TArray<FString> Errors;
		FString HLSL;
		int32 EntryPointIndex = INDEX_NONE;

		// The first two texture coordinates, whose components are the dynamic inputs, and which the code can also read.
		const MIR::FValue* TexCoords[2] = {};

		bool Succeeded() const { return Errors.IsEmpty() && EntryPointIndex != INDEX_NONE; }

		// Runs the entry point with the given inputs, returning the scalars of its outputs, one after the other. Texture
		// reads are zero, or, with bDistinguishTextureReads, values telling them apart (see UE::MaterialTranslationTests::RunEntryPoint).
		bool Run(const FInputs& Inputs, FOut& OutValue, FString& OutError, bool bDistinguishTextureReads = false) const
		{
			TMap<const MIR::FValue*, TArray<double>> Overrides;
			if (TexCoords[0])
			{
				Overrides.Add(TexCoords[0], { Inputs.X, Inputs.Y });
			}
			if (TexCoords[1])
			{
				Overrides.Add(TexCoords[1], { Inputs.Z, Inputs.W });
			}

			TArray<TArray<double>> Outputs;
			if (!UE::MaterialTranslationTests::RunEntryPoint(MaterialTranslation, EntryPointIndex, Overrides, bDistinguishTextureReads, Outputs, OutError))
			{
				return false;
			}
			OutValue.Reset();
			for (const TArray<double>& Output : Outputs)
			{
				OutValue.Append(Output);
			}
			return true;
		}
	};

	// Compiles the code with the test host, in the build of a test output of the material, and translates the material.
	// The outputs of the code are the custom outputs of the test output; its error, if any, is the only one.
	static void Translate(UMaterial& Material, const TCHAR* Code, const FTestHost& Host, FTranslation& Out)
	{
		UE::MaterialTranslationTests::SetTestOutput(Material, [&Out, &Host, Code](FMaterialEmitter& Em)
		{
			FUMSLCompiler Parser{ Em, Code };
			for (const UMaterialAggregate* Aggregate : UMaterialExpressionUMSL::GetCodeAggregates())
			{
				FValueRef Error;
				if (const MIR::FAggregate* Declared = Em.DeclareMaterialAggregate(Aggregate, Error))
				{
					Parser.DeclareAggregate(Declared);
				}
			}
			Host.Declare(Parser);

			TArray<FValueRef> Outputs;
			if (Parser.Run())
			{
				Outputs = TArray<FValueRef>{ Parser.GetOutputs() };
			}
			if (FValueRef Error = Parser.GetError())
			{
				Outputs = { Error };
			}
			Em.SetCustomOutputs(TestOutputName, Outputs, EMaterialOutputFrequency::PerPixel, EMaterialCustomOutputEvaluation::DedicatedEntryPoint);

			// The interpreter is given the values of the texture coordinates, which the dynamic inputs and the code read.
			Out.TexCoords[0] = Em.TexCoord(0);
			Out.TexCoords[1] = Em.TexCoord(1);
		});

		const bool bSucceeded = Out.MaterialTranslation.Translate(Material);
		UE::MaterialTranslationTests::SetTestOutput(Material, nullptr);
		if (!bSucceeded)
		{
			Out.Errors = Out.MaterialTranslation.Errors;
			return;
		}

		const FMaterialEmitter::FCustomOutputGroup* Group = MaterialTranslation::GetCustomOutputGroups(Out.Module).FindByPredicate([](const FMaterialEmitter::FCustomOutputGroup& Candidate)
		{
			return Candidate.Name == TestOutputName;
		});
		if (!Group || Group->EntryPointIndex == INDEX_NONE)
		{
			Out.Errors.Add(TEXT("The test output entry point is missing."));
			return;
		}
		Out.EntryPointIndex = Group->EntryPointIndex;
		Out.HLSL = Out.MaterialTranslation.TranslateToHLSL();
	}

	static int32 CountOccurrences(const FString& Text, const TCHAR* Pattern)
	{
		int32 Count = 0;
		for (int32 Index = Text.Find(Pattern, ESearchCase::CaseSensitive); Index != INDEX_NONE; Index = Text.Find(Pattern, ESearchCase::CaseSensitive, ESearchDir::FromStart, Index + 1))
		{
			++Count;
		}
		return Count;
	}

	static FString ToString(TConstArrayView<double> Values)
	{
		return FString::JoinBy(Values, TEXT(", "), [](double Value) { return FString::SanitizeFloat(Value); });
	}

	static bool HasError(const TArray<FString>& Errors, const TCHAR* Message)
	{
		return Errors.ContainsByPredicate([Message](const FString& Error) { return Error.Contains(Message, ESearchCase::CaseSensitive); });
	}

	// Tests that there are no errors, or one containing ExpectedError, reporting the errors under What otherwise.
	static bool TestErrors(FAutomationTestBase& Test, const FString& What, const TArray<FString>& Errors, const TCHAR* ExpectedError = nullptr)
	{
		const bool bAsExpected = ExpectedError ? HasError(Errors, ExpectedError) : Errors.IsEmpty();
		if (!bAsExpected)
		{
			Test.AddError(FString::Printf(TEXT("%s: %s"), *What, Errors.IsEmpty() ? TEXT("no errors") : *FString::Join(Errors, TEXT(" | "))));
		}
		return bAsExpected;
	}

	// Code and what it computes.
	struct FValueCase
	{
		const TCHAR* Name;
		const TCHAR* Code;
		FExpected Expected;
		int32 NumOutputs = 1;

		// The minimum number of loops expected in the HLSL generated from the dynamic inputs.
		int32 MinNumLoopsInHLSL = 0;

		// Whether texture reads return values telling them apart instead of zero (see UE::MaterialTranslationTests::RunEntryPoint).
		bool bDistinguishTextureReads = false;
	};

	// Code and a substring of the error it fails to translate with.
	struct FErrorCase
	{
		const TCHAR* Name;
		const TCHAR* Code;
		const TCHAR* ExpectedError;
		int32 NumOutputs = 1;
	};

	static TArray<FValueCase> MakeValueCases();
	static TArray<FErrorCase> MakeErrorCases();

	static void RunValueCase(FAutomationTestBase& Test, const FValueCase& Case)
	{
		auto Check = [&Test, &Case](const FString& Context, const FTranslation& Translation, const FInputs& Inputs)
		{
			FOut Value;
			FString Error;
			if (!Translation.Run(Inputs, Value, Error, Case.bDistinguishTextureReads))
			{
				Test.AddError(FString::Printf(TEXT("%s %s"), *Context, *Error));
				return;
			}

			const FOut Expected = Case.Expected(Inputs);
			bool bMatches = Value.Num() == Expected.Num();
			for (int32 Index = 0; bMatches && Index < Expected.Num(); ++Index)
			{
				bMatches = FMath::IsNearlyEqual(Value[Index], Expected[Index], 1e-4 * FMath::Max(1.0, FMath::Abs(Expected[Index])));
			}
			if (!bMatches)
			{
				Test.AddError(FString::Printf(TEXT("%s With inputs (%s), expected (%s), got (%s)."), *Context,
					*ToString(TArray<double>{ Inputs.X, Inputs.Y, Inputs.Z, Inputs.W }), *ToString(Expected), *ToString(Value)));
			}
		};

		// Dynamic inputs: one translation, run with each set of inputs.
		for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Standard, EMaterialTranslatorProfile::Compatibility })
		{
			const FString Context = FString::Printf(TEXT("[%s, dynamic, %s]"), Case.Name, GetProfileName(Profile));
			TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(Profile);
			FTestHost Host{ Case.NumOutputs, nullptr };
			FTranslation Translation;
			Translate(*Material, Case.Code, Host, Translation);
			if (!Translation.Succeeded())
			{
				Test.AddError(FString::Printf(TEXT("%s Translation failed: %s"), *Context, *FString::Join(Translation.Errors, TEXT(" | "))));
				continue;
			}
			for (const FInputs& Inputs : InputSets)
			{
				Check(Context, Translation, Inputs);
			}

			const int32 NumLoopsInHLSL = CountOccurrences(Translation.HLSL, TEXT("for (int _i"));
			if (NumLoopsInHLSL < Case.MinNumLoopsInHLSL)
			{
				Test.AddError(FString::Printf(TEXT("%s Expected at least %d loops in the generated HLSL, found %d."), *Context, Case.MinNumLoopsInHLSL, NumLoopsInHLSL));
			}
		}

		// Constant inputs, which MIR folds: one translation per set of inputs.
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(EMaterialTranslatorProfile::Standard);
		for (const FInputs& Inputs : InputSets)
		{
			const FString Context = FString::Printf(TEXT("[%s, constant]"), Case.Name);
			FTestHost Host{ Case.NumOutputs, &Inputs };
			FTranslation Translation;
			Translate(*Material, Case.Code, Host, Translation);
			if (!Translation.Succeeded())
			{
				Test.AddError(FString::Printf(TEXT("%s Translation failed: %s"), *Context, *FString::Join(Translation.Errors, TEXT(" | "))));
				continue;
			}
			Check(Context, Translation, Inputs);
		}
	}

	static void RunErrorCase(FAutomationTestBase& Test, const FErrorCase& Case)
	{
		for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Standard, EMaterialTranslatorProfile::Compatibility })
		{
			TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(Profile);
			FTestHost Host{ Case.NumOutputs, nullptr };
			FTranslation Translation;
			Translate(*Material, Case.Code, Host, Translation);
			TestErrors(Test, FString::Printf(TEXT("[%s, %s] Expected an error containing \"%s\", got"), Case.Name, GetProfileName(Profile), Case.ExpectedError), Translation.Errors, Case.ExpectedError);
		}
	}

	static TArray<FValueCase> MakeValueCases()
	{
		TArray<FValueCase> Cases;

		//------------------------------------ Literals and locals ------------------------------------

		Cases.Add({ TEXT("Literals"), TEXT("out[0] = 42; out[1] = float4(3.14, .5, 1.5e3, 2.0f); out[2] = bool2(true, false);"),
			[](const FInputs& In) -> FOut { return { 42, 3.14, 0.5, 1500.0, 2.0, 1, 0 }; }, 3 });

		// Where a double is expected, a float literal keeps the precision a float loses: 1234567.891 is 1234567.875 as a float.
		Cases.Add({ TEXT("DoubleLiterals"), TEXT("struct FS { double D = 1234567.891; }; double Neg() { return -1234567.891; } double Sub(double A = 1234567.891) { return A - 1234567.0; }\n")
			TEXT("double L = 1234567.891; double M; M = 1234567.891; FS S; FS T = { .D = 1234567.891 }; double3 P = double3(1234567.891, 0.0, 0.0); double3 Q = double3(-1234567.891);\n")
			TEXT("out[0] = float4(L - 1234567.0, M - 1234567.0, S.D - 1234567.0, T.D - 1234567.0); out[1] = float4(P.x - 1234567.0, Q.y + 1234567.0, Neg() + 1234567.0, Sub() + Sub(1234567.891));"),
			[](const FInputs& In) -> FOut { return { 0.891, 0.891, 0.891, 0.891, 0.891, -0.891, -0.891, 1.782 }; }, 2 });
		Cases.Add({ TEXT("FloatLiteralsWhereNoDoubleIsExpected"), TEXT("float F = 1234567.891; auto A = 1234567.891; double D = 1234567.891f; out = float3(F - 1234567.0, A - 1234567.0, D - 1234567.0);"),
			[](const FInputs& In) -> FOut { return { 0.875, 0.875, 0.875 }; } });
		Cases.Add({ TEXT("DefaultInitializedLocals"), TEXT("float A; int B; bool C; float3 D; out = float4(A, float(B), float(C), D.y);"),
			[](const FInputs& In) -> FOut { return { 0, 0, 0, 0 }; } });
		// A postfix increment of a swizzle assigns only its components, and is the value before.
		Cases.Add({ TEXT("PostfixIncrementOfASwizzle"), TEXT("float3 V = float3(X, Y, Z); float Old = V.y++; out = float4(V, Old);"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y + 1.0, In.Z, In.Y }; } });
		// A statement starting with a type is a declaration or an expression, e.g. a constructor read by a suffix. The last
		// expression is the output.
		Cases.Add({ TEXT("StatementStartingWithAConstructor"), TEXT("float3(X, Y, Z).zy"),
			[](const FInputs& In) -> FOut { return { In.Z, In.Y }; } });
		Cases.Add({ TEXT("StatementStartingWithAConversion"), TEXT("float(X) > 0.5 ? Y : Z"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? In.Y : In.Z }; } });
		Cases.Add({ TEXT("ConditionalArmAssigns"), TEXT("float I = 0.0; out = float2(X > 0.5 ? (I += 1.0) : 0.0, I);"),
			[](const FInputs& In) -> FOut { return In.X > 0.5 ? FOut{ 1.0, 1.0 } : FOut{ 0.0, 0.0 }; } });
		// An assignment is an expression, whose value has the type of its target.
		Cases.Add({ TEXT("AssignmentIsAnExpression"), TEXT("float A; float B; A = B = X + 1.0; float F = 0.0; float G = 0.0; out = float4(A, B, (F = 1) / 2, (G += 3) / 2);"),
			[](const FInputs& In) -> FOut { return { In.X + 1.0, In.X + 1.0, 0.5, 1.5 }; } });
		Cases.Add({ TEXT("Auto"), TEXT("auto A = X * 2.0; auto B = int(W); auto C = A > 1.0; out = float3(A, float(B), float(C));"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0, In.W, Bool(In.X * 2.0 > 1.0) }; } });
		Cases.Add({ TEXT("LocalsKeepTheirType"), TEXT("int A = 0; A = X * 10.0; bool B = false; B = Z; out = int2(A, B);"),
			[](const FInputs& In) -> FOut { return { FMath::TruncToDouble(In.X * 10.0), Bool(In.Z != 0.0) }; } });
		Cases.Add({ TEXT("Float1"), TEXT("float1 A = X; int1 B = 2; out = A * float(B);"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 }; } });

		//------------------------------------ Constructors and conversions ------------------------------------

		Cases.Add({ TEXT("ExplicitConversions"), TEXT("out[0] = int2(Z, -Z); out[1] = bool3(X > 0.5, Z, 0); out[2] = float(X > 0.5) * 2.0 + float(true);"),
			[](const FInputs& In) -> FOut { return { FMath::TruncToDouble(In.Z), FMath::TruncToDouble(-In.Z), Bool(In.X > 0.5), Bool(In.Z != 0.0), 0, (In.X > 0.5 ? 2.0 : 0.0) + 1.0 }; }, 3 });
		// Where the code spells no conversion, a scalar converts to each component and a vector to its first ones.
		Cases.Add({ TEXT("ImplicitConversions"), TEXT("float4 V = float4(X, Y, Z, W); float3 S = X; float2 A = V; float B = V; int I = W; out = float4(S.z, A.y, B, I);"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y, In.X, FMath::TruncToDouble(In.W) }; } });
		// A constructor converts a single argument, padding a smaller vector with zeros, or assembles the components of several.
		Cases.Add({ TEXT("Constructors"), TEXT("float2 UV = float2(X, Y); out = float4(float3(UV).z, float3(UV, Z).z, float2(float4(UV, Z, W)).y, float3(W).y);"),
			[](const FInputs& In) -> FOut { return { 0.0, In.Z, In.Y, In.W }; } });

		//------------------------------------ Operators ------------------------------------

		// Operators broadcast scalars.
		Cases.Add({ TEXT("Arithmetic"), TEXT("out[0] = float4(X + Y, X - Y, X * Y, X / Y); out[1] = float2(-X, -(X - Y)); out[2] = float2(X, Y) * 2.0 + 0.5;"),
			[](const FInputs& In) -> FOut { return { In.X + In.Y, In.X - In.Y, In.X * In.Y, In.X / In.Y, -In.X, -(In.X - In.Y), In.X * 2.0 + 0.5, In.Y * 2.0 + 0.5 }; }, 3 });
		Cases.Add({ TEXT("IntegerOperators"), TEXT("int A = int(W); int B = int(Z * 2.0); out[0] = int4(A / 2, A % 2, B / 2, B % 2); out[1] = int4(A & 5, A | 8, A ^ 6, ~A); out[2] = int2(A << 2, (A + 16) >> 1);"),
			[](const FInputs& In) -> FOut
			{
				const int32 A = (int32)In.W;
				const int32 B = (int32)(In.Z * 2.0);
				const int32 ShiftedLeft = A << 2;
				const int32 ShiftedRight = (A + 16) >> 1;
				return { double(A / 2), double(A % 2), double(B / 2), double(B % 2), double(A & 5), double(A | 8), double(A ^ 6), double(~A), double(ShiftedLeft), double(ShiftedRight) };
			}, 3 });
		Cases.Add({ TEXT("Comparisons"), TEXT("out[0] = bool4(X < Y, X <= 0.5, X > Y, X >= 0.5); out[1] = bool2(X == 0.5, X != 0.5); out[2] = float2(X, Y) < float2(0.5, 0.5);"),
			[](const FInputs& In) -> FOut { return { Bool(In.X < In.Y), Bool(In.X <= 0.5), Bool(In.X > In.Y), Bool(In.X >= 0.5), Bool(In.X == 0.5), Bool(In.X != 0.5), Bool(In.X < 0.5), Bool(In.Y < 0.5) }; }, 3 });
		Cases.Add({ TEXT("Logical"), TEXT("out = bool3(X < 0.5 && Y > 0.5, X < 0.5 || Y > 0.5, !(X < 0.5));"),
			[](const FInputs& In) -> FOut { return { Bool(In.X < 0.5 && In.Y > 0.5), Bool(In.X < 0.5 || In.Y > 0.5), Bool(!(In.X < 0.5)) }; } });
		// Unlike C, bitwise operators bind tighter than comparisons.
		Cases.Add({ TEXT("Precedence"), TEXT("out[0] = float4(1 + 2 * 3, (1 + 2) * 3, 10 - 4 - 3, X + Y * 2.0); out[1] = int4(1 + 2 << 1, 6 & 3 == 2, 1 | 2 ^ 3 & 1, 8 / 4 / 2);\nout[2] = bool2(X < 0.5 == Y > 0.5, X < 0.3 || X > 0.7 && Y < 0.5);"),
			[](const FInputs& In) -> FOut { return { 7, 9, 3, In.X + In.Y * 2.0, 6, 1, 3, 1, Bool((In.X < 0.5) == (In.Y > 0.5)), Bool(In.X < 0.3 || (In.X > 0.7 && In.Y < 0.5)) }; }, 3 });
		Cases.Add({ TEXT("IncrementDecrement"), TEXT("int A = int(W); int B = A++; int C = ++A; int D = A--; int E = --A; float F = X; F++; ++F; F--; out[0] = int4(B, C, D, E * 10 + A); out[1] = F;"),
			[](const FInputs& In) -> FOut { return { In.W, In.W + 2.0, In.W + 2.0, In.W * 10.0 + In.W, In.X + 1.0 }; }, 2 });
		Cases.Add({ TEXT("CompoundAssignment"), TEXT("float A = X; A += 1.0; A *= 3.0; A -= Y; A /= 2.0; int B = int(W) * 3 + 2; B %= 5; B &= 6; B |= 1; B ^= 8; out[0] = A; out[1] = B;"),
			[](const FInputs& In) -> FOut { return { ((In.X + 1.0) * 3.0 - In.Y) / 2.0, double((((((int32)In.W * 3 + 2) % 5) & 6) | 1) ^ 8) }; }, 2 });

		//------------------------------------ Swizzles ------------------------------------

		Cases.Add({ TEXT("SwizzleRead"), TEXT("float4 C = float4(X, Y, Z, W); out[0] = float4(C.wzyx.x, C.g, C.ba); out[1] = C.xxz; out[2] = float4((float2(X, Y) * 2.0).yx, X.xx);"),
			[](const FInputs& In) -> FOut { return { In.W, In.Y, In.Z, In.W, In.X, In.X, In.Z, In.Y * 2.0, In.X * 2.0, In.X, In.X }; }, 3 });
		Cases.Add({ TEXT("SwizzleWrite"), TEXT("float4 C = float4(X, Y, Z, W); C.yw = float2(1, 2); C.r = 5.0; float3 D = float3(X, Y, Z); D.zx = float2(1, 2); float3 E = float3(X, Y, Z); E.xz += 1.0;\nout[0] = C; out[1] = D; out[2] = E;"),
			[](const FInputs& In) -> FOut { return { 5.0, 1.0, In.Z, 2.0, 2.0, In.Y, 1.0, In.X + 1.0, In.Y, In.Z + 1.0 }; }, 3 });
		// The value assigned to components converts like one assigned to a vector of as many: a scalar to each of them, a
		// larger vector to its first ones.
		Cases.Add({ TEXT("SwizzleWriteConverts"), TEXT("float3 C = float3(X, Y, Z); C.xy = 1.0; C.z = int(2); float3 D = float3(0.0); D.zy = float4(X, Y, Z, W); out[0] = C; out[1] = D;"),
			[](const FInputs& In) -> FOut { return { 1.0, 1.0, 2.0, 0.0, In.Y, In.X }; }, 2 });

		//------------------------------------ Blocks, comments and statements ------------------------------------

		Cases.Add({ TEXT("Blocks"), TEXT("float A = X; { float B = 2.0; A *= B; } { float B = 3.0; A += B; } out = A;"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 + 3.0 }; } });
		Cases.Add({ TEXT("CommentsAndLines"), TEXT("// A line comment.\nfloat A =\n\tX\n\t+ Y; /* A block\ncomment. */ A += 1.0;;;\nout\n=\nA // No final semicolon."),
			[](const FInputs& In) -> FOut { return { In.X + In.Y + 1.0 }; } });

		//------------------------------------ Ternary operator ------------------------------------

		Cases.Add({ TEXT("Ternary"), TEXT("out[0] = X > 0.7 ? 1.0 : X > 0.4 ? 0.5 : 0.0; out[1] = X < Y ? float2(X, Y) : float2(Y, X);"),
			[](const FInputs& In) -> FOut { return { In.X > 0.7 ? 1.0 : In.X > 0.4 ? 0.5 : 0.0, FMath::Min(In.X, In.Y), FMath::Max(In.X, In.Y) }; }, 2 });
		Cases.Add({ TEXT("TernaryOfStructs"), TEXT("struct FPair { float A; float B; }; FPair P = { .A = X, .B = Y }; FPair Q = { .A = Z, .B = W }; FPair R = X > 0.5 ? P : Q; out = float2(R.A, R.B);"),
			[](const FInputs& In) -> FOut { return In.X > 0.5 ? FOut{ In.X, In.Y } : FOut{ In.Z, In.W }; } });

		//------------------------------------ if ------------------------------------

		Cases.Add({ TEXT("If"), TEXT("float A = 0.0; if (X > 0.5) A = Y; float B; if (X > 0.5) { B = Y; } else { B = Z; } float C; if (X > 0.7) C = 1.0; else if (X > 0.4) C = 2.0; else C = 3.0;\nfloat D = 0.0; if (int(W)) D = 1.0; out = float4(A, B, C, D);"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? In.Y : 0.0, In.X > 0.5 ? In.Y : In.Z, In.X > 0.7 ? 1.0 : In.X > 0.4 ? 2.0 : 3.0, In.W != 0.0 ? 1.0 : 0.0 }; } });
		// Both arms of an 'if' assigning a slot the same value keep it, next to the slots they assign differently.
		Cases.Add({ TEXT("IfArmsAssigningTheSameValue"), TEXT("float A = 0.0; float B = 0.0; if (X > 0.5) { A = 1.0; B = 2.0; } else { A = 1.0; B = 3.0; } out = float2(A, B);"),
			[](const FInputs& In) -> FOut { return { 1.0, In.X > 0.5 ? 2.0 : 3.0 }; } });
		Cases.Add({ TEXT("IfAssignsSeveralLocals"), TEXT("float A = X; float B = Y; float C = Z; if (X < Y) { A = 1.0; B += 2.0; } else { C = 4.0; } out = float3(A, B, C);"),
			[](const FInputs& In) -> FOut { return In.X < In.Y ? FOut{ 1.0, In.Y + 2.0, In.Z } : FOut{ In.X, In.Y, 4.0 }; } });
		Cases.Add({ TEXT("NestedIf"), TEXT("float A = 0.0; if (X > 0.2) { if (Y > 0.5) A = 1.0; else A = 2.0; A += 10.0; } out = A;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.2 ? (In.Y > 0.5 ? 11.0 : 12.0) : 0.0 }; } });
		// A constant condition selects its arm as the code translates, which may then assign an output alone.
		Cases.Add({ TEXT("IfConstantCondition"), TEXT("float A = X; if (true) A = 1.0; else A = 2.0; float B = X; if (1 > 2) B = 3.0; if (true) out = float2(A, B);"),
			[](const FInputs& In) -> FOut { return { 1.0, In.X }; } });
		Cases.Add({ TEXT("IfLocalOfAnArm"), TEXT("float A = X; if (X > 0.5) { float T = A * 2.0; A = T; } else { float T = 3.0; A += T; } out = A;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? In.X * 2.0 : In.X + 3.0 }; } });
		Cases.Add({ TEXT("IfOutputAssignedBefore"), TEXT("out = 1.0; if (X > 0.5) out = 2.0;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 2.0 : 1.0 }; } });
		Cases.Add({ TEXT("IfAssignsSeveralOutputs"), TEXT("out[0] = 0.0; out[1] = 1.0; if (X > 0.5) { out[0] = Y; } else { out[1] = Z; }"),
			[](const FInputs& In) -> FOut { return In.X > 0.5 ? FOut{ In.Y, 1.0 } : FOut{ 0.0, In.Z }; }, 2 });
		Cases.Add({ TEXT("IfOutputsOfDifferentTypes"), TEXT("if (X > 0.5) out = 1; else out = Y;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 1.0 : In.Y }; } });
		Cases.Add({ TEXT("IfSwizzleAndAttributeWrites"), TEXT("struct FPair { float A; float3 B; }; FPair P; P.A = X; float3 C = float3(X, Y, Z);\nif (Y > 0.5) { P.B.y = 2.0; C.y = 0.0; } else { P.A = 3.0; C.xz = float2(1, 2); }\nout[0] = float4(P.A, P.B); out[1] = C;"),
			[](const FInputs& In) -> FOut { return In.Y > 0.5 ? FOut{ In.X, 0.0, 2.0, 0.0, In.X, 0.0, In.Z } : FOut{ 3.0, 0.0, 0.0, 0.0, 1.0, In.Y, 2.0 }; }, 2 });
		Cases.Add({ TEXT("IfNestedStructAttributes"),
			TEXT("struct FInner { float A; float B; };\n")
			TEXT("struct FOuter { FInner I; FInner J; float C; };\n")
			TEXT("FOuter O;\n")
			TEXT("if (X > 0.5) { O.I.B = Y; O.C = 1.0; } else { O.J.A = Z; }\n")
			TEXT("out = float4(O.I.B, O.J.A, O.C, O.I.A);"),
			[](const FInputs& In) -> FOut { return In.X > 0.5 ? FOut{ In.Y, 0.0, 1.0, 0.0 } : FOut{ 0.0, In.Z, 0.0, 0.0 }; } });
		Cases.Add({ TEXT("IfMaterialAttributes"), TEXT("FMaterialAttributes M; if (X > 0.5) M.BaseColor = float3(1, 0, Y); else M.Roughness = 0.25; out = float4(M.BaseColor, M.Roughness);"),
			[](const FInputs& In) -> FOut { return In.X > 0.5 ? FOut{ 1.0, 0.0, In.Y, 0.5 } : FOut{ 0.0, 0.0, 0.0, 0.25 }; } });
		Cases.Add({ TEXT("IfTexture"), TEXT("float S = 0.0; if (X > 0.5) S = Tex.Sample(float2(X, Y)).r + 2.0; out = S;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 2.0 : 0.0 }; } });
		// The reads are told apart, so that a read of another texture, at other coordinates, at another mip or of another
		// kind doesn't compare equal.
		Cases.Add({ TEXT("TextureSampleDefaultUV"),
			TEXT("bool bSame = Tex.Sample().r == Tex.Sample(UE::TexCoord(0)).r && Tex.Gather().g == Tex.Gather(UE::TexCoord(0)).g;\n")
			TEXT("bool bOther = Tex.Sample().r != Tex.Sample(UE::TexCoord(0) + 1.0).r && Tex.Sample().r != Tex2.Sample().r;\n")
			TEXT("bOther = bOther && Tex.SampleLevel(UE::TexCoord(0), 0).r != Tex.SampleLevel(UE::TexCoord(0), 1).r && Tex.Gather().g != Tex.Sample().g;\n")
			TEXT("out = float2(bSame ? 1.0 : 0.0, bOther ? 1.0 : 0.0);"),
			[](const FInputs& In) -> FOut { return { 1.0, 1.0 }; }, 1, 0, true });
		Cases.Add({ TEXT("IfTextureAssignedUnderConstantCondition"), TEXT("Texture2D T = Tex; if (true) T = Tex2; float2 UV = float2(X, Y);\nout = T.SampleLevel(UV, 0).r == Tex2.SampleLevel(UV, 0).r && T.SampleLevel(UV, 0).r != Tex.SampleLevel(UV, 0).r ? 1.0 : 0.0;"),
			[](const FInputs& In) -> FOut { return { 1.0 }; }, 1, 0, true });

		// A static if only parses the arm its constant condition selects; the other one is only syntax checked.
		Cases.Add({ TEXT("StaticIf"), TEXT("float A = 1.0; static if (false) { A = Unknown; } else { A = Y; } static if (2 > 1) out = float2(X, A); else out = Unknown(Y);"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y }; } });
		Cases.Add({ TEXT("StaticIfDeadArmUsingUnknownNames"),
			TEXT("float A = X; static if (false) { A = in[99]; UE::FNoSuchType V = UE::NoSuchFunction(A, { .B = 1 }); const auto C = FNoSuchStruct{ .X = 1, .Y = 2 }; A = V.Member.Call(A)[0] + C; Unknown::Name += 1; for (int j : Count) A *= Tex.NoSuchMethod(j); } out = A;"),
			[](const FInputs& In) -> FOut { return { In.X }; } });

		//------------------------------------ functions ------------------------------------

		Cases.Add({ TEXT("Function"), TEXT("float Add(float A, float B = 1.0) { return A + B; } float Twice(float V) { return V * 2.0; } float Quad(float V) { return Twice(Twice(V)); } out = float2(Add(X) + Add(Y, 2), Quad(X));"),
			[](const FInputs& In) -> FOut { return { In.X + 1.0 + In.Y + 2.0, In.X * 4.0 }; } });
		// A function with a constant parameter is checked when called, with the value of its argument.
		Cases.Add({ TEXT("FunctionOfAConstantChecksAtTheCall"), TEXT("float2 UV(const int C) { return UE::TexCoord(C - 1); } out = UV(1);"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y }; } });
		Cases.Add({ TEXT("FunctionWithLocalsAndIf"), TEXT("float Clamp1(float V) { float R = V; if (R > 1.0) R = 1.0; return R; } float R = X * 2.0; out = Clamp1(R) + R;"),
			[](const FInputs& In) -> FOut { return { FMath::Min(In.X * 2.0, 1.0) + In.X * 2.0 }; } });
		Cases.Add({ TEXT("FunctionInALoop"), TEXT("float Inc(float V) { return V + 1.0; } float S = X; for (int i : 3) S = Inc(S); out = S;"),
			[](const FInputs& In) -> FOut { return { In.X + 3.0 }; }, 1, 1 });
		Cases.Add({ TEXT("FunctionEnumParameterAndReturn"), TEXT("float Pick(const UE::ESpace S) { float R = 0.0; static if (S == UE::ESpace::World) R = 1.0; return R; } UE::ESpace Space(float V) { return UE::ESpace::World; }\nfloat T = 0.0; static if (Space(X) == UE::ESpace::World) T = X; out = Pick(UE::ESpace::World) + Pick(UE::ESpace::Local) * 2.0 + T;"),
			[](const FInputs& In) -> FOut { return { 1.0 + In.X }; } });
		Cases.Add({ TEXT("FunctionParameterNamedLikeATopLevelLocal"), TEXT("float A = 1.0; float F(float A) { return A * 2.0; } out = F(X) + A;"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 + 1.0 }; } });
		// A struct passed to a constant parameter, a local or a temporary, is constant at any depth.
		Cases.Add({ TEXT("FunctionConstStructParameter"), TEXT("struct FS { float A = 1.0; float3 B; }; float Pick(const FS S) { float R = 0.0; static if (S.A == 1.0) R = S.B.y; return R; }\nFS S0 = { .B = float3(0, 3, 0) }; out = Pick(S0) + Pick(FS{ .B = float3(0, 7, 0) }) + X;"),
			[](const FInputs& In) -> FOut { return { 10.0 + In.X }; } });
		Cases.Add({ TEXT("FunctionStructDefault"), TEXT("struct FS { float3 C; }; float F(FS S = FS{ .C = float3(4, 0, 0) }) { return S.C.x; } out = F() + X;"),
			[](const FInputs& In) -> FOut { return { 4.0 + In.X }; } });
		// Constants, read by functions too, select code with static if, also in a block.
		Cases.Add({ TEXT("Constants"), TEXT("const float Sigma = 2.0; float Scale(float V) { return V * Sigma; }\nconst int Mode = 1; const float3 C = float3(1, 2, 3); const auto K2 = float2(2.0, 3.0); float R = Y; static if (Mode == 1) R = X;\nfloat B = 0.0; if (X > 0.5) { const float K = 2.0; B = K; }\nout = float4(Scale(X) + Sigma, R + C.z, X * K2.y, B);"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 + 2.0, In.X + 3.0, In.X * 3.0, In.X > 0.5 ? 2.0 : 0.0 }; } });
		// A constant struct is constant at any depth: its nested structs, vectors and the defaults of its attributes.
		Cases.Add({ TEXT("ConstantStruct"), TEXT("struct FInner { float2 V = float2(4, 5); }; struct FOuter { FInner I; float3 C; float W = 2.0; }; const FOuter K = { .C = float3(1, 2, 3) }; float R = 0.0; static if (K.W == 2.0 && K.C.z == 3.0) R = K.I.V.y; out = R + X;"),
			[](const FInputs& In) -> FOut { return { 5.0 + In.X }; } });
		// Braces construct the struct the context expects: a local, an argument, a constant passed along, a return value,
		// an assignment, the arms of a ?: and the attributes of a struct.
		Cases.Add({ TEXT("BracesFromTheContext"), TEXT("struct FS { float A = 1.0; float2 B; }; struct FT { FS S; float W = 3.0; };\n")
			TEXT("float Sum(const FS S) { return S.A + S.B.y; } FS Make(float V) { return { .B = float2(0, V) }; }\n")
			TEXT("const FS K = { .A = 2.0 }; FS L = X > 0.5 ? { .A = 4.0 } : Make(5.0); L = { .B = float2(0, L.A) };\n")
			TEXT("FT T = { .S = { .A = 6.0 } };\n")
			TEXT("out = float2(Sum(K) + Sum({ .B = float2(0, 7) }) + L.B.y, T.S.A + T.W);"),
			[](const FInputs& In) -> FOut { return { 2.0 + 8.0 + (In.X > 0.5 ? 4.0 : 1.0), 9.0 }; } });
		// A function is only scanned where it is declared: what its body means is only known at its calls.
		Cases.Add({ TEXT("FunctionNeverCalledWithSemanticErrors"), TEXT("float F(float V) { float W = V + Foo + UE::NoSuchBuiltin(Tex); out = W; return W.q; } out = X;"),
			[](const FInputs& In) -> FOut { return { In.X }; } });
		Cases.Add({ TEXT("FunctionAutoParameters"), TEXT("auto Twice(auto V) { return V * 2.0; } auto Inc(auto V, float D = 1.0) { V += D; return V; }\nout = float2(Twice(X) + Twice(float2(Y, 1.0)).x, Inc(X) + Inc(float2(Y, 0.0), 2.0).x);"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 + In.Y * 2.0, In.X + 1.0 + In.Y + 2.0 }; } });
		Cases.Add({ TEXT("FunctionAutoParameterOfAnEnum"), TEXT("enum EMode { A, B };\nauto Same(auto M) { return M; } float Pick(auto M) { return M == EMode::B ? 1.0 : 2.0; }\n")
			TEXT("float Static(const auto S) { float R = 0.0; static if (S == UE::ESpace::World) R = 4.0; return R; }\n")
			TEXT("EMode M = Same(X > 0.5 ? EMode::B : EMode::A); out = float4(Pick(M), Pick(Same(EMode::A)), Same(M) == EMode::B ? 3.0 : 5.0, Static(UE::ESpace::World) + Static(UE::ESpace::Local));"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 1.0 : 2.0, 2.0, In.X > 0.5 ? 3.0 : 5.0, 4.0 }; } });
		Cases.Add({ TEXT("FunctionReturningAStruct"), TEXT("struct FP { float A; float B; }; FP Make(float V) { FP P; P.A = V; P.B = V * 3.0; return P; } FP P = Make(X); out = P.A + P.B;"),
			[](const FInputs& In) -> FOut { return { In.X * 4.0 }; } });

		//------------------------------------ for ------------------------------------

		Cases.Add({ TEXT("For"), TEXT("float S = 0.0; for (auto i : 4) S += float(i); float T = 0.0; for (int i : 5) { T += X * float(i); } out = float2(S, T);"),
			[](const FInputs& In) -> FOut { return { 6.0, In.X * 10.0 }; }, 1, 2 });
		// The number of iterations is a constant integer: a literal, a constant, or an expression of them, and may be zero.
		Cases.Add({ TEXT("ForCounts"), TEXT("const int N = 3; float A = X; for (int i : 0) A += 1.0; float B = 0.0; for (int i : N) B += X; float C = X; for (int i : N * 2 - 1) C += 1.0; out = float3(A, B, C);"),
			[](const FInputs& In) -> FOut { return { In.X, 3.0 * In.X, In.X + 5.0 }; } });
		Cases.Add({ TEXT("ForLocalsOfTheBody"), TEXT("float S = X; for (int i : 3) { float T = S * 2.0; } float U = 0.0; for (int i : 3) { float T = float(i) * X; U += T; } out = float2(S, U);"),
			[](const FInputs& In) -> FOut { return { In.X, In.X * 3.0 }; } });
		Cases.Add({ TEXT("ForSeveralLocals"), TEXT("float A = X; float B = Y; for (int i : 3) { A = A + B; B = B * 2.0; } out = float2(A, B);"),
			[](const FInputs& In) -> FOut { return { In.X + 7.0 * In.Y, 8.0 * In.Y }; }, 1, 1 });
		Cases.Add({ TEXT("ForSwap"), TEXT("float A = X; float B = Y; for (int i : 3) { float T = A; A = B; B = T; } out = float2(A, B);"),
			[](const FInputs& In) -> FOut { return { In.Y, In.X }; } });
		Cases.Add({ TEXT("ForOutput"), TEXT("out = X; for (int i : 3) out = out * 2.0;"),
			[](const FInputs& In) -> FOut { return { In.X * 8.0 }; } });
		Cases.Add({ TEXT("ForIndexIsScopedToTheLoop"), TEXT("float S = 0.0; for (int i : 2) S += 1.0; for (int i : 3) S += 1.0; int i = 5; out = S + float(i);"),
			[](const FInputs& In) -> FOut { return { 10.0 }; } });
		Cases.Add({ TEXT("ForIf"), TEXT("float S = 0.0; for (int i : 4) { if (float(i) < W) S += 1.0; else S += 0.5; } out = S;"),
			[](const FInputs& In) -> FOut { return { 2.0 + 0.5 * FMath::Min(In.W, 4.0) }; } });
		Cases.Add({ TEXT("NestedFor"), TEXT("float S = 0.0; for (int i : 3) for (int j : 4) S += float(i * j); float U = 0.0; for (int i : 3) { float T = 0.0; for (int j : 2) T += float(i) + X; U += T; } out = float2(S, U);"),
			[](const FInputs& In) -> FOut { return { 18.0, 6.0 + 6.0 * In.X }; }, 1, 4 });

		// The expected values of loops that exit early are in closed form, as W is a small non-negative integer.
		Cases.Add({ TEXT("ForBreak"), TEXT("float S = 0.0; for (int i : 10) { if (float(i) >= W) break; S += 1.0; } out = S;"),
			[](const FInputs& In) -> FOut { return { FMath::Min(In.W, 10.0) }; }, 1, 1 });
		Cases.Add({ TEXT("ForBreakAfterWork"), TEXT("float S = 0.0; for (int i : 8) { S += X; if (S > 1.0) break; } out = S;"),
			[](const FInputs& In) -> FOut { return { In.X * FMath::Min(8.0, FMath::FloorToDouble(1.0 / In.X) + 1.0) }; } });
		Cases.Add({ TEXT("ForBreakInElse"), TEXT("float S = 0.0; for (int i : 10) { if (S < W) { S += 1.0; } else { break; } S += 0.25; } out = S;"),
			[](const FInputs& In) -> FOut { return { 1.25 * FMath::Min(FMath::CeilToDouble(In.W / 1.25), 10.0) }; } });
		Cases.Add({ TEXT("ForContinueKeepsTheStateBeforeIt"), TEXT("float S = 0.0; float C = 0.0; for (int i : 6) { C += 1.0; if (float(i) < W) continue; S += 1.0; } out = float2(S, C);"),
			[](const FInputs& In) -> FOut { return { FMath::Clamp(6.0 - In.W, 0.0, 6.0), 6.0 }; } });
		Cases.Add({ TEXT("ForBreakKeepsTheStateBeforeIt"), TEXT("float S = 0.0; for (int i : 10) { S += 1.0; if (S > W) { S += 100.0; break; } } out = S;"),
			[](const FInputs& In) -> FOut { return { In.W < 10.0 ? In.W + 101.0 : 10.0 }; } });
		Cases.Add({ TEXT("ForBothArmsExit"), TEXT("float S = 0.0; for (int i : 8) { S += 1.0; if (S >= W) break; else continue; S += 100.0; } out = S;"),
			[](const FInputs& In) -> FOut { return { FMath::Clamp(In.W, 1.0, 8.0) }; } });
		Cases.Add({ TEXT("ForCodeAfterBreakIsUnreachable"), TEXT("float S = 0.0; for (int i : 4) { S += 1.0; break; S += 100.0; } out = S;"),
			[](const FInputs& In) -> FOut { return { 1.0 }; } });
		Cases.Add({ TEXT("ForSeveralBreaks"), TEXT("float S = 0.0; float Hit = 0.0; for (int i : 10) { if (float(i) == W) { Hit = 1.0; break; } if (i == 5) { Hit = 2.0; break; } S += 1.0; } out = float2(S, Hit);"),
			[](const FInputs& In) -> FOut { return In.W <= 5.0 ? FOut{ In.W, 1.0 } : FOut{ 5.0, 2.0 }; } });
		Cases.Add({ TEXT("ForContinueThenBreak"), TEXT("float S = 0.0; for (int i : 10) { if (i < 2) continue; if (float(i) > W) break; S += float(i); } out = S;"),
			[](const FInputs& In) -> FOut { return { FMath::Max(0.0, FMath::Min(In.W, 9.0) * (FMath::Min(In.W, 9.0) + 1.0) / 2.0 - 1.0) }; } });
		Cases.Add({ TEXT("ForBreakInNestedIf"), TEXT("float S = 0.0; for (int i : 10) { if (X > 0.3) { if (float(i) >= W) { break; } } S += 1.0; } out = S;"),
			[](const FInputs& In) -> FOut { return { In.X > 0.3 ? FMath::Min(In.W, 10.0) : 10.0 }; } });
		Cases.Add({ TEXT("NestedForBreaksTheInnerLoop"), TEXT("float S = 0.0; for (int i : 3) { for (int j : 10) { if (float(j) >= W) break; S += 1.0; } S += 10.0; } out = S;"),
			[](const FInputs& In) -> FOut { return { 3.0 * (FMath::Min(In.W, 10.0) + 10.0) }; }, 1, 2 });
		Cases.Add({ TEXT("NestedForContinuesTheOuterLoop"), TEXT("float S = 0.0; for (int i : 4) { float T = 0.0; for (int j : 3) T += 1.0; if (float(i) < W) continue; S += T; } out = S;"),
			[](const FInputs& In) -> FOut { return { 3.0 * FMath::Clamp(4.0 - In.W, 0.0, 4.0) }; } });
		Cases.Add({ TEXT("ForOutputWithBreak"), TEXT("out = 0.0; for (int i : 5) { if (float(i) >= W) break; out = float(i); }"),
			[](const FInputs& In) -> FOut { return { FMath::Max(0.0, FMath::Min(In.W, 5.0) - 1.0) }; } });
		Cases.Add({ TEXT("ForSwizzleWrite"), TEXT("float3 C = float3(0.0); for (int i : 3) { C.x += 1.0; if (i == 1) continue; C.z += X; } out = C;"),
			[](const FInputs& In) -> FOut { return { 3.0, 0.0, 2.0 * In.X }; } });
		Cases.Add({ TEXT("ForStruct"), TEXT("struct FAccumulator { float Sum; float3 Color; }; FAccumulator A; for (int i : 3) { A.Sum += X; A.Color.y += 1.0; } out = float4(A.Sum, A.Color);"),
			[](const FInputs& In) -> FOut { return { 3.0 * In.X, 0.0, 3.0, 0.0 }; } });
		Cases.Add({ TEXT("ForNestedStructWithBreak"),
			TEXT("struct FInner { float A; float B; };\n")
			TEXT("struct FOuter { FInner I; float N; };\n")
			TEXT("FOuter O;\n")
			TEXT("for (int i : 8) { O.N += 1.0; if (O.N > W) break; O.I.B += X; }\n")
			TEXT("out = float3(O.I.A, O.I.B, O.N);"),
			[](const FInputs& In) -> FOut { return { 0.0, In.X * FMath::Min(In.W, 8.0), FMath::Min(In.W + 1.0, 8.0) }; } });
		Cases.Add({ TEXT("ForMaterialAttributes"), TEXT("FMaterialAttributes M; for (int i : 4) { M.Roughness = M.Roughness * 0.5; if (M.Roughness < X) break; } out = M.Roughness;"),
			[](const FInputs& In) -> FOut
			{
				double Roughness = 0.5;
				for (int32 i = 0; i < 4; ++i)
				{
					Roughness *= 0.5;
					if (Roughness < In.X)
					{
						break;
					}
				}
				return { Roughness };
			} });
		Cases.Add({ TEXT("ForTexture"), TEXT("float S = 0.0; for (int i : 3) S += Tex.SampleLevel(float2(X, float(i)), 0).r + 1.0; out = S;"),
			[](const FInputs& In) -> FOut { return { 3.0 }; }, 1, 1 });
		Cases.Add({ TEXT("ForDeclaredTexture"), TEXT("Texture2D T = Tex; float2 UV = float2(X, Y); float S = 0.0; for (int i : 2) { S += T.SampleLevel(UV, float(i)).g; }\nout = abs(S - (Tex.SampleLevel(UV, 0).g + Tex.SampleLevel(UV, 1).g)) < 1e-5 && S != 2.0 * Tex.SampleLevel(UV, 0).g ? 1.0 : 0.0;"),
			[](const FInputs& In) -> FOut { return { 1.0 }; }, 1, 0, true });
		// The scan of the body of a loop resolves the names it assigns to their variables: those of the body aren't state.
		Cases.Add({ TEXT("ForLocalOfTheBodyNamedLikeAnEarlierOne"), TEXT("float S = 0.0; { float T = 5.0; S = T; } for (int i : 2) { float T = X; T += 1.0; S += T; } out = S;"),
			[](const FInputs& In) -> FOut { return { 5.0 + 2.0 * (In.X + 1.0) }; } });
		Cases.Add({ TEXT("ForInAFunctionLocalNamedLikeATopLevelOne"), TEXT("float A = 10.0; float F(float V) { float A = V; for (int i : 3) A += 1.0; return A; } out = F(X) + A;"),
			[](const FInputs& In) -> FOut { return { In.X + 3.0 + 10.0 }; } });
		Cases.Add({ TEXT("ForAttributePathAndSwizzle"), TEXT("struct FI { float3 C; }; struct FO { FI I; }; FO O; for (int i : 2) O.I.C.yz += float2(X, 1.0); out = O.I.C;"),
			[](const FInputs& In) -> FOut { return { 0.0, 2.0 * In.X, 2.0 }; } });
		Cases.Add({ TEXT("ForOneOfTwoOutputs"), TEXT("out[0] = X; out[1] = Y; for (int i : 2) { out[1] = out[1] * 2.0; }"),
			[](const FInputs& In) -> FOut { return { In.X, 4.0 * In.Y }; }, 2 });
		Cases.Add({ TEXT("ForIncrements"), TEXT("int N = 0; int M = 0; float3 V = float3(0.0); for (int i : 3) { N++; ++M; V.z++; } out = float3(float(N), float(M), V.z) + X;"),
			[](const FInputs& In) -> FOut { return { 3.0 + In.X, 3.0 + In.X, 3.0 + In.X }; } });
		Cases.Add({ TEXT("ForStaticIfDeadArmUsingUnknownNames"),
			TEXT("float S = 0.0; for (int i : 3) { static if (false) { UE::FNoSuchType V = { .A = 1 }; S = Unknown(S, UE::NoSuchBuiltin) + Foo::Bar.x + V.A; } else { S += X; } } out = S;"),
			[](const FInputs& In) -> FOut { return { 3.0 * In.X }; } });

		//------------------------------------ Structs ------------------------------------

		// Attributes are separated by ';' or ','.
		Cases.Add({ TEXT("StructDefaults"), TEXT("struct FLayer { float3 Color = float3(1, 1, 1); float Roughness = 0.5, bool bWet, int Count = 3; }; FLayer L; out = float4(L.Color.g, L.Roughness, float(L.bWet), float(L.Count));"),
			[](const FInputs& In) -> FOut { return { 1.0, 0.5, 0.0, 3.0 }; } });
		Cases.Add({ TEXT("NestedStructs"),
			TEXT("struct FLayer { float3 Color = float3(1, 1, 1); float Roughness = 0.5; };\n")
			TEXT("struct FBlend { FLayer Top = { .Roughness = 0.1 }; FLayer Bottom; float Alpha = 0.5; };\n")
			TEXT("FBlend Blend;\n")
			TEXT("Blend.Bottom.Color = float3(X, Y, Z);\n")
			TEXT("out = float4(lerp(Blend.Bottom.Color, Blend.Top.Color, Blend.Alpha), Blend.Top.Roughness);"),
			[](const FInputs& In) -> FOut { return { (In.X + 1.0) * 0.5, (In.Y + 1.0) * 0.5, (In.Z + 1.0) * 0.5, 0.1 }; } });
		Cases.Add({ TEXT("StructConstructors"), TEXT("struct FPoint { float A = 7.0; float2 B; }; FPoint P = { .B = float2(Y, Z), }; FPoint Q = FPoint { .A = X, .B = float2(Y, 0.0) }; out = float4(P.A, P.B, Q.A + Q.B.x);"),
			[](const FInputs& In) -> FOut { return { 7.0, In.Y, In.Z, In.X + In.Y }; } });
		// Empty braces construct a struct of its defaults, with its type or where one is expected.
		Cases.Add({ TEXT("StructEmptyBraces"), TEXT("struct FPoint { float A = 2.0; float B; }; FPoint P = FPoint{}; FPoint Q = {}; Q.B = X; out = float3(P.A + Q.A, P.B, Q.B);"),
			[](const FInputs& In) -> FOut { return { 4.0, 0.0, In.X }; } });
		Cases.Add({ TEXT("StructsAreValues"), TEXT("struct FPoint { float A; float B; }; FPoint P = { .A = X, .B = Y }; FPoint Q = P; Q.A += 1.0; out = float2(P.A, Q.A);"),
			[](const FInputs& In) -> FOut { return { In.X, In.X + 1.0 }; } });
		Cases.Add({ TEXT("StructOfMaterialAttributes"), TEXT("struct FLayered { FMaterialAttributes Base; float Weight = 0.25; }; FLayered L; L.Base.BaseColor = float3(X, Y, Z); out = float4(L.Base.BaseColor * L.Weight, L.Base.Roughness);"),
			[](const FInputs& In) -> FOut { return { In.X * 0.25, In.Y * 0.25, In.Z * 0.25, 0.5 }; } });

		//------------------------------------ Material attributes ------------------------------------

		Cases.Add({ TEXT("MaterialAttributesConstructors"), TEXT("FMaterialAttributes M = { .BaseColor = float3(X, Y, Z), .Roughness = 0.25 }; FMaterialAttributes N = FMaterialAttributes { .Roughness = X, }; out = float4(M.BaseColor, M.Roughness + N.Roughness);"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y, In.Z, 0.25 + In.X }; } });
		Cases.Add({ TEXT("MaterialAttributesSwizzleWrite"), TEXT("FMaterialAttributes M; M.BaseColor = float3(X, Y, Z); M.BaseColor.b = 0.0; out[0] = M.BaseColor; M.BaseColor.rg = 0.5; out[1] = M.BaseColor;"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y, 0.0, 0.5, 0.5, 0.0 }; }, 2 });
		// A value assigned to an attribute converts to its type, like one assigned to a local.
		Cases.Add({ TEXT("MaterialAttributesAssignedAScalarAndALargerVector"), TEXT("FMaterialAttributes M; M.BaseColor = X; M.Roughness = float2(Y, Z); out = float4(M.BaseColor, M.Roughness);"),
			[](const FInputs& In) -> FOut { return { In.X, In.X, In.X, In.Y }; } });

		//------------------------------------ Builtin functions ------------------------------------

		Cases.Add({ TEXT("Rounding"), TEXT("out[0] = float4(abs(Z), floor(Z), frac(Z), saturate(Z)); out[1] = float4(ceil(Z), round(Z * 0.9), trunc(Z), sign(Z));"),
			[](const FInputs& In) -> FOut
			{
				return { FMath::Abs(In.Z), FMath::FloorToDouble(In.Z), In.Z - FMath::FloorToDouble(In.Z), FMath::Clamp(In.Z, 0.0, 1.0),
					FMath::CeilToDouble(In.Z), FMath::RoundToDouble(In.Z * 0.9), FMath::TruncToDouble(In.Z), In.Z < 0.0 ? -1.0 : In.Z > 0.0 ? 1.0 : 0.0 };
			}, 2 });
		// Derivatives are zero in the interpreter.
		Cases.Add({ TEXT("ScalarFunctions"), TEXT("out[0] = float4(min(X, Y), max(X, Y), clamp(Z, -1.0, 1.0), lerp(X, Y, 0.25)); out[1] = float4(sqrt(X), pow(X, 2.0), sin(X), cos(X));\n")
			TEXT("out[2] = float4(exp(X), exp2(X), log(X + 1.0), log2(X + 1.0)); out[3] = float3(smoothstep(0.0, 1.0, X), select(X > 0.5, Y, Z), ddx(X) + ddy(Y) + 1.0);"),
			[](const FInputs& In) -> FOut
			{
				return { FMath::Min(In.X, In.Y), FMath::Max(In.X, In.Y), FMath::Clamp(In.Z, -1.0, 1.0), In.X + 0.25 * (In.Y - In.X),
					FMath::Sqrt(In.X), In.X * In.X, FMath::Sin(In.X), FMath::Cos(In.X),
					FMath::Exp(In.X), FMath::Pow(2.0, In.X), FMath::Loge(In.X + 1.0), FMath::Log2(In.X + 1.0),
					In.X * In.X * (3.0 - 2.0 * In.X), In.X > 0.5 ? In.Y : In.Z, 1.0 };
			}, 4 });
		Cases.Add({ TEXT("VectorFunctions"), TEXT("out[0] = float4(dot(float3(X, Y, Z), float3(1, 2, 3)), length(float2(X, Y)), distance(float2(X, Y), float2(1, 1)), step(0.5, X));\n")
			TEXT("out[1] = cross(float3(X, 0, 0), float3(0, Y, 0)); out[2] = normalize(float2(X, Y)); out[3] = reflect(float2(X, -Y), float2(0, 1));"),
			[](const FInputs& In) -> FOut
			{
				const double Length = FMath::Sqrt(In.X * In.X + In.Y * In.Y);
				return { In.X + 2.0 * In.Y + 3.0 * In.Z, Length, FMath::Sqrt(FMath::Square(In.X - 1.0) + FMath::Square(In.Y - 1.0)), In.X >= 0.5 ? 1.0 : 0.0,
					0.0, 0.0, In.X * In.Y, In.X / Length, In.Y / Length, In.X, In.Y };
			}, 4 });
		// Arguments cast to their parameters, e.g. the float 1.0 to the index of a texture coordinate.
		Cases.Add({ TEXT("TexCoord"), TEXT("out = float4(UE::TexCoord(0) * 2.0 + UE::TexCoord(1).y, UE::TexCoord(1.0));"),
			[](const FInputs& In) -> FOut { return { In.X * 2.0 + In.W, In.Y * 2.0 + In.W, In.Z, In.W }; } });
		// The builtins of the engine are in the namespace UE, so a local may have the name of one.
		Cases.Add({ TEXT("LocalNamedLikeABuiltin"), TEXT("float2 TexCoord = float2(X, Y); out = TexCoord + UE::TexCoord(1) * 0.0;"),
			[](const FInputs& In) -> FOut { return { In.X, In.Y }; } });
		// A declaration of a local of a qualified type, and an expression starting with a qualified name.
		Cases.Add({ TEXT("QualifiedDeclaration"), TEXT("UE::ESpace S = UE::ESpace::World; float R = 0.0; static if (S == UE::ESpace::World) R = 1.0; out = float2(R, X);"),
			[](const FInputs& In) -> FOut { return { 1.0, In.X }; } });

		//------------------------------------ Inputs and outputs ------------------------------------

		Cases.Add({ TEXT("IndexedInputs"), TEXT("out = in[0] + in[1] * 10.0 + in[3] * 100.0;"),
			[](const FInputs& In) -> FOut { return { In.X + In.Y * 10.0 + In.W * 100.0 }; } });
		Cases.Add({ TEXT("SeveralOutputs"), TEXT("out[0] = X; out[1] = float2(Y, Z); out[0] = out[0] + 1.0;"),
			[](const FInputs& In) -> FOut { return { In.X + 1.0, In.Y, In.Z }; }, 2 });
		Cases.Add({ TEXT("FirstOutputFromTheLastExpression"), TEXT("out[1] = Y; X * 3.0"),
			[](const FInputs& In) -> FOut { return { In.X * 3.0, In.Y }; }, 2 });

		//------------------------------------ Textures ------------------------------------

		Cases.Add({ TEXT("TextureMethods"),
			TEXT("float2 UV = float2(X, Y);\n")
			TEXT("out = Tex.Sample(UV).r + Tex.SampleLevel(UV, 0).g + Tex.SampleBias(UV, 1).b + Tex.SampleGrad(UV, float2(0.1, 0), float2(0, 0.1)).a + Tex.Gather(UV).r\n")
			TEXT("\t+ Tex.GatherRed(UV).r + Tex.GatherGreen(UV).g + Tex.GatherBlue(UV).b + Tex.GatherAlpha(UV, UE::ESamplerSource::Clamp).a + Tex.Sample(UV, UE::ESamplerSource::Wrap).r\n")
			TEXT("\t+ Tex.SampleGrad(UV, float2(0.1, 0), float2(0, 0.1), UE::ESamplerSource::FromAsset).a + 1.0;"),
			[](const FInputs& In) -> FOut { return { 1.0 }; } });

		//------------------------------------ Spaces ------------------------------------

		Cases.Add({ TEXT("TransformWithinASpace"), TEXT("out = UE::TransformVector(float3(X, Y, Z), UE::ESpace::World, UE::ESpace::World) + UE::TransformPosition(float3(W, X, Y), UE::ESpace::Local, UE::ESpace::Local);"),
			[](const FInputs& In) -> FOut { return { In.X + In.W, In.Y + In.X, In.Z + In.Y }; } });

		//------------------------------------ Enums ------------------------------------

		Cases.Add({ TEXT("EnumValues"), TEXT("enum EBlend { Opaque, Additive = 3, Modulate };\nenum E : int { A = 2, B };\nEBlend M = EBlend::Modulate;\nout = float4(int(M), int(EBlend::Opaque), int(UE::ESpace::World), int(E::B));"),
			[](const FInputs& In) -> FOut { return { 4.0, 0.0, static_cast<double>(MCB_World), 3.0 }; } });
		Cases.Add({ TEXT("EnumComparisons"), TEXT("enum EMode { A, B };\nauto Pick(float V) { return V > 0.5 ? EMode::B : EMode::A; }\nEMode M = Pick(X);\nout = float2(M == EMode::B ? 1.0 : 2.0, M != EMode::B ? 1.0 : 2.0);"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 1.0 : 2.0, In.X > 0.5 ? 2.0 : 1.0 }; } });
		Cases.Add({ TEXT("EnumAssignedAndConverted"), TEXT("enum EMode { A, B, C };\nEMode M;\nif (X > 0.5) M = EMode::B;\nEMode N = EMode(2);\nout = float2(int(M), N == EMode::C ? 1.0 : 0.0);"),
			[](const FInputs& In) -> FOut { return { In.X > 0.5 ? 1.0 : 0.0, 1.0 }; } });
		Cases.Add({ TEXT("EnumAttributes"), TEXT("enum EMode { A, B };\nstruct FS { EMode M; float V; };\nFS S;\nS.M = EMode::B;\nFS T = { .V = 1.0 };\nout = float2(int(S.M) + (S.M == EMode::B ? 10 : 0), int(T.M));"),
			[](const FInputs& In) -> FOut { return { 11.0, 0.0 }; } });

		//------------------------------------ Objects ------------------------------------

		// A local of an object type takes another object of its type.
		Cases.Add({ TEXT("TextureLocalReassigned"), TEXT("Texture2D T = Tex; T = Tex2; auto U = T; U = Tex; float2 UV = float2(X, Y);\nout = float2(U.Sample(UV).r == Tex.Sample(UV).r ? 1.0 : 0.0, T.SampleLevel(UV, 0).r == Tex2.SampleLevel(UV, 0).r && U.SampleLevel(UV, 0).r != Tex2.SampleLevel(UV, 0).r ? 1.0 : 0.0);"),
			[](const FInputs& In) -> FOut { return { 1.0, 1.0 }; }, 1, 0, true });
		// A function takes objects too, e.g. the texture it samples, by a parameter of their type or an 'auto' one.
		Cases.Add({ TEXT("FunctionTextureParameter"),
			TEXT("float Read(Texture2D T, float2 UV) { return T.SampleLevel(UV, 0).r + 1.0; }\n")
			TEXT("auto ReadAny(auto T) { return T.SampleLevel(float2(0.5, 0.5), 0).g + 2.0; }\n")
			TEXT("float2 UV = float2(X, Y);\n")
			TEXT("out = float2(Read(Tex, UV) == Tex.SampleLevel(UV, 0).r + 1.0 ? 1.0 : 0.0, ReadAny(Tex2) == Tex2.SampleLevel(float2(0.5, 0.5), 0).g + 2.0 && ReadAny(Tex2) != ReadAny(Tex) ? 1.0 : 0.0);"),
			[](const FInputs& In) -> FOut { return { 1.0, 1.0 }; }, 1, 0, true });

		return Cases;
	}

	static TArray<FErrorCase> MakeErrorCases()
	{
		TArray<FErrorCase> Cases;

		// Locations
		Cases.Add({ TEXT("LocationOnALaterLine"), TEXT("float A = X;\n  out = A + Foo;"), TEXT("at 2:13: Unknown identifier 'Foo'.") });
		Cases.Add({ TEXT("UnknownNameOfANamespace"), TEXT("out = GameTime;"), TEXT("Unknown identifier 'GameTime'. Did you mean 'UE::GameTime'?") });

		// The errors the emitter reports are located too, where the code they come from is, and end the parse in every
		// profile, though their value is never used.
		Cases.Add({ TEXT("OperatorErrorLocation"), TEXT("out = Tex * 2.0;"), TEXT("at 1:11: ") });
		Cases.Add({ TEXT("UnaryOperatorErrorLocation"), TEXT("float A = 1.0;\nout = -Tex;"), TEXT("at 2:7: ") });
		Cases.Add({ TEXT("DeclarationErrorLocation"), TEXT("float3 V = Tex; out = 1.0;"), TEXT("at 1:8: Cannot construct a 'float3' from") });
		Cases.Add({ TEXT("AssignmentErrorLocation"), TEXT("float3 V;\nV = Tex;\nout = 1.0;"), TEXT("at 2:3: Cannot construct a 'float3' from") });
		Cases.Add({ TEXT("AttributeErrorLocation"), TEXT("FMaterialAttributes M = { .Roughness = Tex }; out = 1.0;"), TEXT("at 1:28: Cannot construct a 'float' from") });
		Cases.Add({ TEXT("ReturnErrorLocation"), TEXT("float F(float V) { return Tex; }\nout = F(X);"), TEXT("at 2:7: In the call of 'F': at 1:20: Cannot construct a 'float' from") });
		Cases.Add({ TEXT("ConditionalErrorLocation"), TEXT("out = X > 0.5 ? Tex : 1.0;"), TEXT("at 1:17: ") });

		// Values of enums
		Cases.Add({ TEXT("ConstantNotOfTheEnum"), TEXT("out = UE::TransformVector(float3(X, Y, Z), UE::ESpace(42), UE::ESpace::World);"), TEXT("42 is not a value of the enum 'UE::ESpace'") });
		Cases.Add({ TEXT("NegativeTexCoord"), TEXT("out = UE::TexCoord(-1);"), TEXT("Texture coordinate -1 out of bounds") });

		// Objects
		Cases.Add({ TEXT("ObjectOfAnotherType"), TEXT("TextureCube T = Tex; out = T.Sample(float3(X, Y, Z));"), TEXT("A value of type 'Texture2D' doesn't convert to 'TextureCube'") });
		Cases.Add({ TEXT("ObjectLocalAssignedAValue"), TEXT("Texture2D T = Tex; T = 1.0; out = T.Sample(float2(X, Y)).r;"), TEXT("A value of type 'float' doesn't convert to 'Texture2D'") });
		Cases.Add({ TEXT("ObjectArgumentOfAnotherType"), TEXT("float F(TextureCube T) { return 1.0; } out = F(Tex);"), TEXT("Argument 'T' of 'float F(TextureCube T)': A value of type 'Texture2D' doesn't convert to 'TextureCube'") });

		// Inputs and outputs
		Cases.Add({ TEXT("UnconnectedInput"), TEXT("out = Unconnected;"), TEXT("Missing 'Unconnected' input value.") });
		Cases.Add({ TEXT("UnconnectedIndexedInput"), TEXT("out = in[4];"), TEXT("Missing 'in[4]' input value.") });
		Cases.Add({ TEXT("InputIndexOutOfRange"), TEXT("out = in[5];"), TEXT("Input index 5 out of range (have 5 inputs).") });
		Cases.Add({ TEXT("InputIndexBeyondAnInt"), TEXT("out = in[4294967296];"), TEXT("Input index 4294967296 out of range (have 5 inputs).") });
		Cases.Add({ TEXT("OutputIndexBeyondAnInt"), TEXT("out[4294967296] = X;"), TEXT("Output index 4294967296 out of range (have 1 outputs).") });
		Cases.Add({ TEXT("InputIndexNotAnInteger"), TEXT("out = in[X];"), TEXT("Expected an integer literal index in 'in[...]'.") });
		Cases.Add({ TEXT("OutputIndexOutOfRange"), TEXT("out[1] = X;"), TEXT("Output index 1 out of range (have 1 outputs).") });
		Cases.Add({ TEXT("OutAloneWithSeveralOutputs"), TEXT("out = X;"), TEXT("'out' alone is only available with a single output, use out[N] to address one of the 2 outputs."), 2 });
		Cases.Add({ TEXT("UnassignedOutput"), TEXT("out[0] = X;"), TEXT("Unspecified output with index '1'"), 2 });
		Cases.Add({ TEXT("OutputAssignedPartially"), TEXT("out.x = 1.0;"), TEXT("out[0] has no value yet, so no members nor elements: an output is assigned as a whole") });
		Cases.Add({ TEXT("OutputMemberReadBeforeItIsAssigned"), TEXT("float A = out.x; out = A;"), TEXT("out[0] has no value yet, so no members nor elements") });
		Cases.Add({ TEXT("OutputIndexedBeforeItIsAssigned"), TEXT("float A = out[0][1]; out = A;"), TEXT("out[0] has no value yet, so no members nor elements") });
		Cases.Add({ TEXT("MaterialAttributeWithoutDefaultMemberRead"), TEXT("FMaterialAttributes M; out = M.BentNormal.x;"), TEXT("'M.BentNormal' is read before it is assigned a value") });
		Cases.Add({ TEXT("OutputReadBeforeItIsAssigned"), TEXT("float A = out + 1.0; out = A;"), TEXT("is read before it is assigned a value") });
		Cases.Add({ TEXT("InputAssigned"), TEXT("X = 1.0;"), TEXT("Left hand side is not assignable.") });

		// Functions and textures
		Cases.Add({ TEXT("WrongNumberOfArguments"), TEXT("out = pow(X);"), TEXT("'pow' takes 2 argument(s), got 1: auto pow(auto base, auto exponent).") });
		Cases.Add({ TEXT("TextureMethodArguments"), TEXT("out = Tex.SampleLevel();"), TEXT("'SampleLevel' takes 2 to 3 argument(s), got 0") });
		Cases.Add({ TEXT("FunctionNotCalled"), TEXT("out = UE::BlackBody;"), TEXT("'BlackBody' is a function, call it: float3 BlackBody(float temperature).") });
		Cases.Add({ TEXT("ObjectForAValueArgument"), TEXT("out = UE::BlackBody(Tex);"), TEXT("at 1:21: Argument 'temperature' of 'float3 BlackBody(float temperature)': Cannot construct a 'float' from") });
		Cases.Add({ TEXT("NotASamplingMethod"), TEXT("out = Tex.Load(float2(X, Y));"), TEXT("'Tex' (of type Texture2D) has no member 'Load' (expected Sample, SampleLevel") });
		Cases.Add({ TEXT("TexCoordIndexNotConstant"), TEXT("out = UE::TexCoord(int(X));"), TEXT("constant") });
		Cases.Add({ TEXT("TexCoordIndexIsALoopIndex"), TEXT("float2 S = float2(0.0); for (int i : 2) S += UE::TexCoord(i); out = S;"), TEXT("constant") });
		Cases.Add({ TEXT("ConstructingAnObjectType"), TEXT("out = Texture2D(1);"), TEXT("A value of type 'int' doesn't convert to 'Texture2D'") });
		Cases.Add({ TEXT("TooManyConstructorArguments"), TEXT("out = float2(1, 2, 3);"), TEXT("Too many arguments for constructor (expected 2 or less).") });
		Cases.Add({ TEXT("SamplerSourceNotLast"), TEXT("out = Tex.Sample(UE::ESamplerSource::Clamp, float2(X, Y));"), TEXT("Argument 'uv' of 'Sample' takes no value of an enum, got one of 'UE::ESamplerSource'") });
		Cases.Add({ TEXT("SamplerSourceOfAnotherEnum"), TEXT("out = Tex.Sample(float2(X, Y), UE::ESpace::World);"), TEXT("Argument 'sampler' of 'Sample' is a value of the enum 'UE::ESamplerSource', e.g. 'UE::ESamplerSource::FromAsset'") });

		// Enums
		Cases.Add({ TEXT("EnumValueInAnExpression"), TEXT("out = UE::ESpace::World + 1.0;"), TEXT("The values of the enum 'UE::ESpace' only compare with each other, with == and !=; convert them with int(...) to compute with them.") });
		Cases.Add({ TEXT("EnumValueAsAnOperand"), TEXT("out = 1.0 + UE::ESpace::World;"), TEXT("The values of the enum 'UE::ESpace' only compare with each other") });
		Cases.Add({ TEXT("EnumValueNegated"), TEXT("out = -UE::ESpace::World;"), TEXT("The values of the enum 'UE::ESpace' only compare with each other") });
		Cases.Add({ TEXT("EnumValueIncremented"), TEXT("enum E { A, B }; E M; M++; out = 1.0;"), TEXT("The values of the enum 'E' only compare with each other") });
		Cases.Add({ TEXT("EnumValueAsACondition"), TEXT("enum E { A, B }; E M; out = M ? 1.0 : 0.0;"), TEXT("The values of the enum 'E' only compare with each other") });
		Cases.Add({ TEXT("EnumValueAssigned"), TEXT("float A = UE::ESamplerSource::Wrap; out = A;"), TEXT("Expected a value of no enum, got one of 'UE::ESamplerSource'; convert it with int(...).") });
		Cases.Add({ TEXT("EnumValueOutput"), TEXT("out = UE::ESpace::World;"), TEXT("Expected a value of no enum, got one of 'UE::ESpace'") });
		Cases.Add({ TEXT("ValueAssignedToAnEnum"), TEXT("enum E { A, B }; E M = 1; out = 1.0;"), TEXT("Expected a value of the enum 'E', e.g. 'E::A', or a value converted to it, e.g. 'E(1)'.") });
		Cases.Add({ TEXT("EnumsCompared"), TEXT("out = UE::ESpace::World == UE::ESamplerSource::Wrap ? 1.0 : 0.0;"), TEXT("Expected a value of the enum 'UE::ESpace', got one of 'UE::ESamplerSource'.") });
		Cases.Add({ TEXT("EnumComparedWithAValue"), TEXT("out = UE::ESpace::World == 2 ? 1.0 : 0.0;"), TEXT("Expected a value of the enum 'UE::ESpace', e.g. 'UE::ESpace::Tangent'") });
		Cases.Add({ TEXT("EnumWithoutValue"), TEXT("out = UE::ESpace;"), TEXT("'UE::ESpace' is an enum, name one of its values, e.g. 'UE::ESpace::Tangent', or convert a value to it, e.g. 'UE::ESpace(1)'.") });
		Cases.Add({ TEXT("EnumValueMember"), TEXT("enum E { A }; out = E::A.x;"), TEXT("The values of the enum 'E' have no members or elements.") });
		Cases.Add({ TEXT("EnumConvertedFromAnotherEnum"), TEXT("enum E { A }; E M = E(UE::ESpace::World); out = 1.0;"), TEXT("A value of the enum 'UE::ESpace' doesn't convert to the enum 'E'; convert it with int(...) first.") });
		Cases.Add({ TEXT("UnknownEnumValue"), TEXT("out = UE::TransformVector(float3(X, Y, Z), UE::ESpace::Foo, UE::ESpace::World);"), TEXT("'Foo' is not a value of 'UE::ESpace' (expected Tangent, Local, World, CameraRelativeWorld, PeriodicWorld, FirstPerson, View, Camera, Instance).") });
		Cases.Add({ TEXT("ValueForAnEnumArgument"), TEXT("out = UE::TransformVector(float3(X, Y, Z), 1, UE::ESpace::World);"), TEXT("Argument 'from' of 'TransformVector' is a value of the enum 'UE::ESpace', e.g. 'UE::ESpace::Tangent'") });
		Cases.Add({ TEXT("EnumValueForAValueArgument"), TEXT("out = UE::BlackBody(UE::ESpace::World);"), TEXT("Argument 'temperature' of 'BlackBody' takes no value of an enum, got one of 'UE::ESpace'; convert it with int(...)") });
		Cases.Add({ TEXT("EnumArgumentNotConstant"), TEXT("UE::ESpace S = UE::ESpace::World; if (X > 0.5) S = UE::ESpace::Local; out = UE::TransformVector(float3(X, Y, Z), S, UE::ESpace::World);"), TEXT("Argument 'from' of 'TransformVector' must be constant") });
		Cases.Add({ TEXT("LocalShadowsAnEnum"), TEXT("enum E { A }; float E = 1.0;"), TEXT("Local 'E' shadows an enum.") });
		Cases.Add({ TEXT("EnumInABlock"), TEXT("{ enum E { A }; } out = 1.0;"), TEXT("Enums can only be declared at the top level, outside of blocks.") });
		Cases.Add({ TEXT("EnumDuplicateValue"), TEXT("enum E { A, A }; out = 1.0;"), TEXT("Value 'A' already declared.") });
		Cases.Add({ TEXT("EnumWithoutValues"), TEXT("enum E { }; out = 1.0;"), TEXT("Enum 'E' must declare at least one value.") });
		Cases.Add({ TEXT("EnumOfAVectorType"), TEXT("enum E : int2 { A }; out = 1.0;"), TEXT("Enums are of type int, e.g. 'enum E : int { ... };'") });
		Cases.Add({ TEXT("EnumOfFloatType"), TEXT("enum E : float { A = 0.5 }; out = 1.0;"), TEXT("Enums are of type int, e.g. 'enum E : int { ... };'; name a float with a const, e.g. 'const float Scale = 0.5;'.") });
		Cases.Add({ TEXT("EnumValueNotConstant"), TEXT("enum E { A = int(X) }; out = 1.0;"), TEXT("Value 'A' must be constant.") });
		Cases.Add({ TEXT("EnumAlreadyDeclared"), TEXT("enum E { A }; enum E { B }; out = 1.0;"), TEXT("Type 'E' already declared.") });
		Cases.Add({ TEXT("EnumAttributeAssignedAValue"), TEXT("enum E { A }; struct FS { E M; }; FS S; S.M = 1; out = 1.0;"), TEXT("Expected a value of the enum 'E'") });

		// Spaces
		Cases.Add({ TEXT("VectorInAPositionSpace"), TEXT("out = UE::TransformVector(float3(X, Y, Z), UE::ESpace::PeriodicWorld, UE::ESpace::World);"), TEXT("TransformVector transforms vectors between the Tangent, Local, World, View, Camera and Instance spaces, not 'UE::ESpace::PeriodicWorld'") });
		Cases.Add({ TEXT("PositionInTangentSpace"), TEXT("out = UE::TransformPosition(float3(X, Y, Z), UE::ESpace::Tangent, UE::ESpace::World);"), TEXT("Tangent basis not available for position transformations") });
		Cases.Add({ TEXT("PositionFromFirstPersonSpace"), TEXT("out = UE::TransformPosition(float3(X, Y, Z), UE::ESpace::FirstPerson, UE::ESpace::CameraRelativeWorld);"), TEXT("Transforming from First Person Space is not supported") });

		// Swizzles
		Cases.Add({ TEXT("UnknownVectorMember"), TEXT("float3 Scale = float3(X, Y, Z); out = Scale.Vass;"), TEXT("'Scale' (of type float3) has no member 'Vass' (expected its components, e.g. 'xyz' or 'rgb').") });
		Cases.Add({ TEXT("SwizzledOutOfRange"), TEXT("float3 Scale = float3(X, Y, Z); out = Scale.xy.z;"), TEXT("'Scale.xy' (of type float2) has no component 'z'.") });
		Cases.Add({ TEXT("SwizzleTooLong"), TEXT("out = X.xxxxx;"), TEXT("A swizzle reads 4 components at most: 'xxxxx'.") });
		Cases.Add({ TEXT("SwizzleWriteRepeated"), TEXT("float3 C = float3(X, Y, Z); C.xx = float2(1, 2); out = C;"), TEXT("A swizzle assigns a component once, but this one assigns 'x' more than once.") });
		Cases.Add({ TEXT("SwizzleWriteOfASmallerVector"), TEXT("float3 C = float3(X, Y, Z); C.xyz = float2(1, 2); out = C;"), TEXT("A 'float2' doesn't convert to a 'float3', which has more components") });
		Cases.Add({ TEXT("SwizzleWriteOfAnObject"), TEXT("float3 C = float3(X, Y, Z); C.xy = Tex; out = C;"), TEXT("Cannot construct a 'float2' from") });

		// Conversions: a vector doesn't grow where the code spells no conversion, and a constructor takes all its components.
		Cases.Add({ TEXT("LocalOfALargerVector"), TEXT("float2 UV = float2(X, Y); float3 P = UV; out = P;"), TEXT("A 'float2' doesn't convert to a 'float3', which has more components; construct one from it, e.g. float3(Value, 0.0).") });
		Cases.Add({ TEXT("AssignmentOfASmallerVector"), TEXT("float4 C = float4(0.0); C = float3(X, Y, Z); out = C;"), TEXT("A 'float3' doesn't convert to a 'float4'") });
		Cases.Add({ TEXT("AttributeOfALargerVector"), TEXT("FMaterialAttributes M; M.BaseColor = float2(X, Y); out = M.BaseColor;"), TEXT("A 'float2' doesn't convert to a 'float3'") });
		Cases.Add({ TEXT("ArgumentOfALargerVector"), TEXT("out = UE::Fresnel(5.0, 0.04, float2(X, Y));"), TEXT("Argument 'normal' of 'float Fresnel(") });
		Cases.Add({ TEXT("ReturnOfALargerVector"), TEXT("float3 F(float2 V) { return V; } out = F(float2(X, Y));"), TEXT("A 'float2' doesn't convert to a 'float3'") });
		Cases.Add({ TEXT("ConstructorWithTooFewComponents"), TEXT("out = float3(X, Y);"), TEXT("'float3' is constructed from 3 components, got 2.") });
		Cases.Add({ TEXT("ConstructorWithTooManyComponents"), TEXT("out = float2(float2(X, Y), Z);"), TEXT("'float2' is constructed from 2 components, got 3.") });

		// The names of the attributes of a struct are case sensitive, like every name of the code.
		Cases.Add({ TEXT("AttributeOfAnotherCase"), TEXT("FMaterialAttributes M; M.basecolor = float3(1.0); out = M.BaseColor;"), TEXT("has no member 'basecolor'") });
		Cases.Add({ TEXT("NamedInitializerOfAnotherCase"), TEXT("FMaterialAttributes M = { .roughness = 1.0 }; out = M.Roughness;"), TEXT("'roughness' is not an attribute of this aggregate type.") });

		// Locals
		Cases.Add({ TEXT("DuplicateLocal"), TEXT("float A = X; float A = Y;"), TEXT("Local 'A' already declared.") });
		Cases.Add({ TEXT("LocalShadowsAnInput"), TEXT("float X = 1.0;"), TEXT("Local 'X' shadows an input.") });
		Cases.Add({ TEXT("LocalShadowsAParameter"), TEXT("float Tex = 1.0;"), TEXT("Local 'Tex' shadows a parameter.") });
		Cases.Add({ TEXT("LocalShadowsABuiltinFunction"), TEXT("float sin = 1.0;"), TEXT("Local 'sin' shadows a builtin function.") });
		Cases.Add({ TEXT("LocalShadowsANamespace"), TEXT("float UE = 1.0;"), TEXT("Local 'UE' shadows a namespace.") });
		Cases.Add({ TEXT("NamespaceWithoutMember"), TEXT("out = UE;"), TEXT("'UE' is a namespace, name one of its members, e.g. 'UE::GameTime'.") });
		// A symbol names no value: an operand is a value, of a variable assigned before it is read.
		Cases.Add({ TEXT("NamespaceInArithmetic"), TEXT("out = UE + 1.0;"), TEXT("'UE' is a namespace, name one of its members") });
		Cases.Add({ TEXT("EnumTypeInArithmetic"), TEXT("out = float(UE::ESpace + 1);"), TEXT("'UE::ESpace' is an enum, name one of its values") });
		Cases.Add({ TEXT("ObjectTypeAsValue"), TEXT("out = Texture2D;"), TEXT("'Texture2D' is a type, not a value") });
		Cases.Add({ TEXT("StructTypeAsValue"), TEXT("FMaterialAttributes M = FMaterialAttributes; out = M;"), TEXT("'FMaterialAttributes' is a type, construct a value of it") });
		Cases.Add({ TEXT("UnknownNamespaceMember"), TEXT("out = UE::Foo;"), TEXT("at 1:11: 'Foo' is not a member of namespace 'UE'.") });
		Cases.Add({ TEXT("NamespaceMemberWithADot"), TEXT("out = UE.GameTime;"), TEXT("The members of namespace 'UE' are named with '::', e.g. 'UE::GameTime'.") });
		Cases.Add({ TEXT("EnumValueWithADot"), TEXT("out = int(UE::ESpace.World);"), TEXT("The values of an enum are named with '::', e.g. 'UE::ESpace::World'.") });
		Cases.Add({ TEXT("ScopeOfAValue"), TEXT("out = X::Y;"), TEXT("'::' names a member of a namespace or a value of an enum") });
		Cases.Add({ TEXT("UnknownTypeMember"), TEXT("out = Texture2D::Foo;"), TEXT("at 1:18: 'Foo' is not a member of 'Texture2D'.") });
		Cases.Add({ TEXT("UnknownCodeEnumValue"), TEXT("enum EBlend { Opaque, Additive };\nout = int(EBlend::Foo);"), TEXT("'Foo' is not a value of 'EBlend' (expected Opaque, Additive).") });
		Cases.Add({ TEXT("QualifiedNameNotAType"), TEXT("struct FFoo { UE::GameTime T; }; out = 1.0;"), TEXT("'UE::GameTime' is not a type.") });
		Cases.Add({ TEXT("UnknownQualifiedType"), TEXT("UE::FFoo F; out = 1.0;"), TEXT("'FFoo' is not a member of namespace 'UE'.") });
		Cases.Add({ TEXT("TextureLocalWithoutInitializer"), TEXT("Texture2D T; out = 1.0;"), TEXT("Object variable 'T' requires an initializer.") });
		Cases.Add({ TEXT("AutoWithoutInitializer"), TEXT("auto A; out = 1.0;"), TEXT("Cannot declare variable with 'auto' type without initializer.") });
		Cases.Add({ TEXT("LocalOutOfScope"), TEXT("{ float A = X; } out = A;"), TEXT("Unknown identifier 'A'.") });

		// if
		Cases.Add({ TEXT("OutputAssignedOnOneSideOfAnIf"), TEXT("if (X > 0.5) out = 1.0;"), TEXT("at 1:1: out[0] is assigned on only one side of the 'if'; assign it on both sides or before the 'if'.") });
		Cases.Add({ TEXT("TextureAssignedUnderADynamicCondition"), TEXT("Texture2D T = Tex; if (X > 0.5) T = Tex2; out = T.Sample(float2(X, Y)).r;"), TEXT("local 'T' of type 'Texture2D' cannot be assigned under control flow; only primitives and structs can.") });
		Cases.Add({ TEXT("ElseWithoutIf"), TEXT("else { out = 1.0; }"), TEXT("'else' without a matching 'if'.") });
		Cases.Add({ TEXT("StaticWithoutIf"), TEXT("static out = 1.0;"), TEXT("Expected 'if' after 'static'.") });
		Cases.Add({ TEXT("StaticIfNotConstant"), TEXT("static if (X > 0.5) out = X; else out = Y;"), TEXT("at 1:8: The condition of a 'static if' must be constant.") });
		Cases.Add({ TEXT("StaticIfDeadArmSyntax"), TEXT("static if (true) out = X; else out = X +;"), TEXT("Unexpected token") });
		Cases.Add({ TEXT("StaticIfDeadArmSyntaxOfAnUnknownName"), TEXT("static if (false) { Foo::; } out = X;"), TEXT("Unexpected token") });
		Cases.Add({ TEXT("StaticIfDeadArmBreakOutsideALoop"), TEXT("static if (false) { break; } out = X;"), TEXT("'break' outside of a 'for' loop.") });
		Cases.Add({ TEXT("StaticIfDeadArmUnclosedBlock"), TEXT("out = X; static if (false) { out = Y;"), TEXT("Expected '}'.") });
		Cases.Add({ TEXT("ForBodySyntaxError"), TEXT("float S = 0.0; for (int i : 2) { S += (X; } out = S;"), TEXT("Unexpected token") });

		// Functions
		Cases.Add({ TEXT("FunctionRecursive"), TEXT("float F(float V) { return F(V); } out = F(X);"), TEXT("Function 'F' calls itself, but functions can't be recursive.") });
		Cases.Add({ TEXT("FunctionSyntaxErrorWithoutCalls"), TEXT("float F(float V) { float A = V +; return A; } out = X;"), TEXT("at 1:33: Unexpected token") });
		Cases.Add({ TEXT("FunctionReturnNotLastWithoutCalls"), TEXT("float F(float V) { return V; V += 1.0; } out = X;"), TEXT("'return' must be the last statement of the body of a function") });
		Cases.Add({ TEXT("FunctionWithoutReturnWithoutCalls"), TEXT("float F(float V) { float A = V; } out = X;"), TEXT("Function 'F' must end with a return statement.") });
		Cases.Add({ TEXT("FunctionSemanticErrorAtTheFirstCall"), TEXT("float F(float V) { return V + Foo; }\nout = X;\nout = F(Y);"), TEXT("at 3:7: In the call of 'F': at 1:31: Unknown identifier 'Foo'.") });
		Cases.Add({ TEXT("FunctionReturnInIf"), TEXT("float F(float V) { if (V > 0.5) return V; return 0.0; } out = F(X);"), TEXT("'return' must be the last statement of the body of a function") });
		Cases.Add({ TEXT("ReturnOutsideFunction"), TEXT("return 1.0;"), TEXT("'return' is only allowed in the body of a function.") });
		Cases.Add({ TEXT("FunctionInABlock"), TEXT("if (X > 0.5) { float F(float V) { return V; } } out = X;"), TEXT("Functions can only be declared at the top level, outside of blocks and functions.") });
		Cases.Add({ TEXT("FunctionDefaultSpelled"), TEXT("float F(float V, float S = 0.5 * 2.0) { return V; } out = F();"), TEXT("'F' takes 1 to 2 argument(s), got 0: float F(float V, float S = 0.5 * 2.0).") });
		Cases.Add({ TEXT("FunctionConstParameterNotConstant"), TEXT("float F(const int I) { return float(I); } out = F(int(X));"), TEXT("Argument 'I' of 'F' must be constant") });
		Cases.Add({ TEXT("FunctionParameterFeedsAConstArgument"), TEXT("float2 UV(int I) { return UE::TexCoord(I); } out = UV(int(X)).x;"), TEXT("Argument 'index' of 'TexCoord' must be constant") });
		Cases.Add({ TEXT("FunctionAssignsAnOutput"), TEXT("float F(float V) { out = V; return V; } out = F(X);"), TEXT("Functions can't read or assign out[0]; return a value instead.") });
		Cases.Add({ TEXT("FunctionDefaultNotConstant"), TEXT("float F(float V = X) { return V; } out = F();"), TEXT("The default of parameter 'V' of function 'F' must be constant.") });
		Cases.Add({ TEXT("FunctionDefaultMissing"), TEXT("float F(float V = 1.0, float S) { return V; } out = F();"), TEXT("Parameter 'S' of function 'F' must have a default, as the parameters before it do.") });
		Cases.Add({ TEXT("FunctionShadowsABuiltin"), TEXT("float sin(float V) { return V; } out = X;"), TEXT("Function 'sin' shadows a builtin function.") });
		Cases.Add({ TEXT("LocalShadowsAFunction"), TEXT("float F(float V) { return V; } float F = 1.0; out = X;"), TEXT("Local 'F' shadows a function.") });
		Cases.Add({ TEXT("LocalShadowsThePins"), TEXT("float in = 1.0; out = X;"), TEXT("Local 'in' shadows") });
		Cases.Add({ TEXT("ConstantAssigned"), TEXT("const float A = 1.0; A = 2.0; out = A;"), TEXT("'A' is a constant, it can't be assigned.") });

		// The outputs are variables like the locals, which functions can't access.
		Cases.Add({ TEXT("OutputReadInAFunction"), TEXT("float F() { return out; } out = F();"), TEXT("Functions can't read or assign out[0]; return a value instead.") });
		Cases.Add({ TEXT("OutputOfAnObjectInAnIf"), TEXT("if (X > 0.5) out = Tex; else out = Tex2;"), TEXT("out[0] of type 'Texture2D' cannot be assigned under control flow") });
		// A loop carries at most 64 values (MIR::MaxLeafComponentsPerValue).
		Cases.Add({ TEXT("LoopStateTooLarge"), TEXT("float V0 = X; float V1 = X; float V2 = X; float V3 = X; float V4 = X; float V5 = X; float V6 = X; float V7 = X; float V8 = X; float V9 = X; float V10 = X; float V11 = X; float V12 = X; float V13 = X; float V14 = X; float V15 = X; float V16 = X; float V17 = X; float V18 = X; float V19 = X; float V20 = X; float V21 = X; float V22 = X; float V23 = X; float V24 = X; float V25 = X; float V26 = X; float V27 = X; float V28 = X; float V29 = X; float V30 = X; float V31 = X; float V32 = X; float V33 = X; float V34 = X; float V35 = X; float V36 = X; float V37 = X; float V38 = X; float V39 = X; float V40 = X; float V41 = X; float V42 = X; float V43 = X; float V44 = X; float V45 = X; float V46 = X; float V47 = X; float V48 = X; float V49 = X; float V50 = X; float V51 = X; float V52 = X; float V53 = X; float V54 = X; float V55 = X; float V56 = X; float V57 = X; float V58 = X; float V59 = X; float V60 = X; float V61 = X; float V62 = X; float V63 = X; float V64 = X; for (int i : 2) { V0 += 1.0; V1 += 1.0; V2 += 1.0; V3 += 1.0; V4 += 1.0; V5 += 1.0; V6 += 1.0; V7 += 1.0; V8 += 1.0; V9 += 1.0; V10 += 1.0; V11 += 1.0; V12 += 1.0; V13 += 1.0; V14 += 1.0; V15 += 1.0; V16 += 1.0; V17 += 1.0; V18 += 1.0; V19 += 1.0; V20 += 1.0; V21 += 1.0; V22 += 1.0; V23 += 1.0; V24 += 1.0; V25 += 1.0; V26 += 1.0; V27 += 1.0; V28 += 1.0; V29 += 1.0; V30 += 1.0; V31 += 1.0; V32 += 1.0; V33 += 1.0; V34 += 1.0; V35 += 1.0; V36 += 1.0; V37 += 1.0; V38 += 1.0; V39 += 1.0; V40 += 1.0; V41 += 1.0; V42 += 1.0; V43 += 1.0; V44 += 1.0; V45 += 1.0; V46 += 1.0; V47 += 1.0; V48 += 1.0; V49 += 1.0; V50 += 1.0; V51 += 1.0; V52 += 1.0; V53 += 1.0; V54 += 1.0; V55 += 1.0; V56 += 1.0; V57 += 1.0; V58 += 1.0; V59 += 1.0; V60 += 1.0; V61 += 1.0; V62 += 1.0; V63 += 1.0; V64 += 1.0; } out = V0 + V64;"), TEXT("The variables the 'for' loop assigns can't be carried from an iteration to the next") });
		Cases.Add({ TEXT("NoiseOptionsNotConstant"), TEXT("float L = X; out = UE::Noise(UE::Position(), { .Scale = L });"), TEXT("Argument 'options' of 'Noise' must be constant") });
		Cases.Add({ TEXT("NoiseOptionOfAnotherEnum"), TEXT("out = UE::Noise(UE::Position(), { .Function = UE::ESpace::World });"), TEXT("Expected a value of the enum 'UE::ENoiseFunction', got one of 'UE::ESpace'.") });
		Cases.Add({ TEXT("BracesForAValueArgument"), TEXT("out = UE::BlackBody({ .A = 1.0 });"), TEXT("Braces construct a value of the struct expected here, but no struct is expected") });
		Cases.Add({ TEXT("BracesWithoutType"), TEXT("auto S = { .A = 1.0 }; out = X;"), TEXT("Braces construct a value of the struct expected here, but no struct is expected") });
		Cases.Add({ TEXT("ConstantStructNotConstant"), TEXT("struct FS { float3 B; }; const FS K = { .B = float3(X, 0, 0) }; out = K.B.x;"), TEXT("The value of constant 'K' must be constant.") });
		Cases.Add({ TEXT("ConstantStructArgumentNotConstant"), TEXT("struct FS { float3 B; }; float Pick(const FS S) { return S.B.x; } out = Pick(FS{ .B = float3(X, 0, 0) });"), TEXT("must be constant") });
		Cases.Add({ TEXT("ConstantNotConstant"), TEXT("const float A = X; out = A;"), TEXT("The value of constant 'A' must be constant.") });
		Cases.Add({ TEXT("ConstantNotInitialized"), TEXT("const float A; out = A;"), TEXT("Constant 'A' must be initialized.") });
		Cases.Add({ TEXT("ConstantRedeclared"), TEXT("const float A = 1.0; float A = 2.0; out = A;"), TEXT("Local 'A' already declared.") });
		Cases.Add({ TEXT("FunctionAutoParameterCheckedAtTheCall"), TEXT("auto F(auto V) { return V.w; } out = F(X);"), TEXT("'V' (of type float) has no component 'w'.") });
		Cases.Add({ TEXT("FunctionAutoParameterKeepsItsEnum"), TEXT("float F(auto M) { return M + 1.0; } out = F(UE::ESpace::World);"), TEXT("The values of the enum 'UE::ESpace' only compare with each other") });
		Cases.Add({ TEXT("BuiltinAnyParameterTakesNoEnum"), TEXT("out = abs(UE::ESpace::World);"), TEXT("Argument 'x' of 'abs' takes no value of an enum, got one of 'UE::ESpace'") });
		Cases.Add({ TEXT("PositionInAnotherSpace"), TEXT("out = UE::Position(UE::ESpace::Tangent);"), TEXT("Positions are in the World, CameraRelativeWorld, Local and Instance spaces") });
		Cases.Add({ TEXT("ActorPositionInAnotherSpace"), TEXT("out = UE::ActorPosition(UE::ESpace::Local);"), TEXT("The positions of actors and objects are in the World and CameraRelativeWorld spaces") });
		Cases.Add({ TEXT("LocalCalled"), TEXT("float A = 1.0; out = A(2.0);"), TEXT("'A' is a local, not a function.") });
		Cases.Add({ TEXT("InputCalled"), TEXT("out = X(1.0);"), TEXT("'X' is an input, not a function.") });
		Cases.Add({ TEXT("TypeMember"), TEXT("out = Texture2D.Foo;"), TEXT("Type 'Texture2D' has no members.") });
		Cases.Add({ TEXT("TypeIndexed"), TEXT("out = float(UE::ESpace[0]);"), TEXT("Type 'UE::ESpace' has no elements.") });
		Cases.Add({ TEXT("FunctionDoesntSeeCallerLocals"), TEXT("float A = 1.0; float F(float V) { return V + A; } out = F(X);"), TEXT("Unknown identifier 'A'.") });
		Cases.Add({ TEXT("ErrorInAnArmNotTaken"), TEXT("if (false) out = Foo; else out = 1.0;"), TEXT("Unknown identifier 'Foo'.") });
		Cases.Add({ TEXT("ErrorInATernaryArmNotTaken"), TEXT("out = true ? 1.0 : Foo;"), TEXT("Unknown identifier 'Foo'.") });

		// for
		Cases.Add({ TEXT("OutputAssignedOnlyInALoop"), TEXT("for (int i : 3) out = 1.0;"), TEXT("at 1:1: out[0] is assigned in the 'for' loop; assign it before the loop too.") });
		Cases.Add({ TEXT("LoopCountNotConstant"), TEXT("float S = 0.0; for (int i : int(X * 4.0)) S += 1.0; out = S;"), TEXT("The number of iterations of a 'for' loop must be a non-negative constant integer") });
		Cases.Add({ TEXT("LoopCountNegative"), TEXT("for (int i : -1) { } out = 1.0;"), TEXT("The number of iterations of a 'for' loop must be a non-negative constant integer") });
		Cases.Add({ TEXT("LoopCountFloat"), TEXT("for (int i : 3.0) { } out = 1.0;"), TEXT("The number of iterations of a 'for' loop must be a non-negative constant integer") });
		Cases.Add({ TEXT("LoopIndexWithoutType"), TEXT("for (i : 3) { } out = 1.0;"), TEXT("A 'for' index is an int: write 'for (int i : 8)' or 'for (auto i : 8)'.") });
		Cases.Add({ TEXT("LoopIndexAVector"), TEXT("for (int2 i : 3) { } out = 1.0;"), TEXT("A 'for' index is an int") });
		Cases.Add({ TEXT("TextureAssignedInALoop"), TEXT("Texture2D T = Tex; for (int i : 2) T = Tex2; out = T.Sample(float2(X, Y)).r;"), TEXT("local 'T' of type 'Texture2D' cannot be assigned under control flow; only primitives and structs can.") });
		Cases.Add({ TEXT("LoopIndexAlreadyDeclared"), TEXT("float i = 0.0; for (int i : 2) { } out = i;"), TEXT("Local 'i' already declared.") });
		Cases.Add({ TEXT("LoopIndexShadowsAnInput"), TEXT("for (int X : 2) { } out = 1.0;"), TEXT("shadows an input") });
		Cases.Add({ TEXT("LoopIndexOutOfScope"), TEXT("for (int i : 2) { } out = i;"), TEXT("Unknown identifier 'i'.") });
		Cases.Add({ TEXT("ErrorInALoopOfZeroIterations"), TEXT("float S = 0.0; for (int i : 0) S += Foo; out = S;"), TEXT("Unknown identifier 'Foo'.") });
		Cases.Add({ TEXT("BreakOutsideOfALoop"), TEXT("break; out = 1.0;"), TEXT("'break' outside of a 'for' loop.") });
		Cases.Add({ TEXT("ContinueOutsideOfALoop"), TEXT("if (X > 0.5) { continue; } out = 1.0;"), TEXT("'continue' outside of a 'for' loop.") });
		Cases.Add({ TEXT("CLikeForLoop"), TEXT("for (int i = 0; i < 4; ++i) { } out = 1.0;"), TEXT("C-like 'for' loops aren't supported") });
		Cases.Add({ TEXT("LoopIndexAssigned"), TEXT("float S = 0.0; for (int i : 3) { i = 1; S += 1.0; } out = S;"), TEXT("'i' is the index of a 'for' loop, it can't be assigned.") });

		// A loop carries each variable it assigns with the type it has before the loop, which an output takes from its value.
		Cases.Add({ TEXT("LoopChangesTheTypeOfAnOutput"), TEXT("out = 0.0;\nfor (int i : 4) out += float3(X, Y, Z);"), TEXT("at 2:1: out[0] is of type 'float' before the 'for' loop, which assigns it a value of type 'float3'") });
		Cases.Add({ TEXT("LoopChangesTheScalarOfAnOutput"), TEXT("out = 0; for (int i : 4) { if (X > 0.5) continue; out += X; }"), TEXT("out[0] is of type 'int' before the 'for' loop, which assigns it a value of type 'float'") });

		// Structs
		Cases.Add({ TEXT("StructInABlock"), TEXT("{ struct FS { float A; }; } out = 1.0;"), TEXT("Structs can only be declared at the top level, outside of blocks.") });
		Cases.Add({ TEXT("StructDuplicateAttribute"), TEXT("struct FS { float A; float A; }; out = 1.0;"), TEXT("Attribute 'A' already declared.") });
		Cases.Add({ TEXT("StructNonConstantDefault"), TEXT("struct FS { float A = X; }; out = 1.0;"), TEXT("Default of attribute 'A' must be constant.") });
		Cases.Add({ TEXT("StructWithoutAttributes"), TEXT("struct FS { }; out = 1.0;"), TEXT("Struct 'FS' must declare at least one attribute.") });
		Cases.Add({ TEXT("StructObjectAttribute"), TEXT("struct FS { Texture2D T; }; out = 1.0;"), TEXT("Expected an attribute of primitive, enum or struct type, got 'Texture2D'.") });
		Cases.Add({ TEXT("StructAlreadyDeclared"), TEXT("struct FS { float A; }; struct FS { float B; }; out = 1.0;"), TEXT("Type 'FS' already declared.") });
		Cases.Add({ TEXT("StructShadowsALocal"), TEXT("float FS = 1.0; struct FS { float A; }; out = FS;"), TEXT("Struct 'FS' shadows a local.") });
		Cases.Add({ TEXT("StructMissingSemicolonAfterAttribute"), TEXT("struct FS { float A }; out = 1.0;"), TEXT("Expected ';' after attribute 'A'.") });
		Cases.Add({ TEXT("UnknownAttribute"), TEXT("FMaterialAttributes M; out = M.Foo;"), TEXT("'M' (of type FMaterialAttributes) has no member 'Foo' (expected Normal, BaseColor, ") });
		Cases.Add({ TEXT("PositionalAfterNamedInitializer"), TEXT("FMaterialAttributes M = { .Roughness = 0.5, float3(1, 0, 0) }; out = 1.0;"), TEXT("An attribute is initialized by its name, e.g. { .Roughness = 0.5 }.") });
		Cases.Add({ TEXT("AttributeInitializedTwice"), TEXT("FMaterialAttributes M = { .Roughness = 0.5, .Roughness = 0.2 }; out = 1.0;"), TEXT("Attribute 'Roughness' is assigned more than once.") });

		// Syntax
		Cases.Add({ TEXT("MissingSemicolon"), TEXT("float A = X float B = Y; out = A;"), TEXT("Expected") });
		Cases.Add({ TEXT("UnexpectedCharacter"), TEXT("out = X @ Y;"), TEXT("Unexpected character '@'.") });
		Cases.Add({ TEXT("ExponentWithoutDigits"), TEXT("out = 1e;"), TEXT("Expected digit in exponent.") });
		Cases.Add({ TEXT("UnclosedBlockComment"), TEXT("out = X;\n/* A comment"), TEXT("at 2:1: The block comment has no closing '*/'.") });

		// The parser bounds how deep the code nests, and how many calls of functions it expands.
		static const FString NestedTooDeeply = FString::Printf(TEXT("out = %sX%s;"), *FString::ChrN(40, TEXT('(')), *FString::ChrN(40, TEXT(')')));
		Cases.Add({ TEXT("NestedTooDeeply"), *NestedTooDeeply, TEXT("The code is nested too deeply") });
		static const FString TooManyExpansions = []()
		{
			FString Code = TEXT("float F0(float V) { return V; }\n");
			for (int32 Index = 1; Index <= 13; ++Index)
			{
				Code.Appendf(TEXT("float F%d(float V) { return F%d(V) + F%d(V); }\n"), Index, Index - 1, Index - 1);
			}
			return Code + TEXT("out = F13(X);");
		}();
		Cases.Add({ TEXT("TooManyFunctionExpansions"), *TooManyExpansions, TEXT("The code expands more than 4096 calls of functions") });
		Cases.Add({ TEXT("UnclosedBlock"), TEXT("float A = X; { A += 1.0; out = A;"), TEXT("Expected '}'.") });
		Cases.Add({ TEXT("WhileLoop"), TEXT("float A = X; while (A < 1.0) { A += 0.1; } out = A;"), TEXT("'while'") });

		return Cases;
	}

	static UMaterialExpressionConstant* AddConstant(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
		Constant->R = Value;
		return Constant;
	}

	static FMaterialExpressionUMSLParameter MakeParameter(const TCHAR* Name, EMaterialExpressionUMSLParameterType Type)
	{
		FMaterialExpressionUMSLParameter Parameter;
		Parameter.Name = Name;
		Parameter.Id = FGuid::NewGuid();
		Parameter.Type = Type;
		return Parameter;
	}

	// A material whose emissive color is the output of a UMSL expression, translated through the whole translator.
	struct FUMSLMaterial
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(EMaterialTranslatorProfile::Standard);
		UMaterialExpressionUMSL* UMSL = AddExpression<UMaterialExpressionUMSL>(*Material);
		TArray<FString> Errors;
		FString HLSL;

		FUMSLMaterial()
		{
			Material->GetEditorOnlyData()->EmissiveColor.Connect(0, UMSL);
		}

		// Translates the material, with Code as the code of the expression unless null, into Errors and HLSL.
		void Translate(const TCHAR* Code = nullptr)
		{
			if (Code)
			{
				UMSL->Code = Code;
			}
			Material->UpdateCachedExpressionData();
			UE::MaterialTranslationTests::FTranslation Translation;
			HLSL.Reset();
			Errors.Reset();
			if (!Translation.Translate(*Material))
			{
				Errors = MoveTemp(Translation.Errors);
				return;
			}
			HLSL = Translation.TranslateToHLSL();
		}

		// Translates as Translate does, testing that the material translates, or fails with ExpectedError.
		bool Test(FAutomationTestBase& Test, const TCHAR* What, const TCHAR* Code, const TCHAR* ExpectedError = nullptr)
		{
			Translate(Code);
			return TestErrors(Test, What, Errors, ExpectedError);
		}
	};
} // namespace UMSLTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLValuesTest,
	"System.Engine.Materials.UMSL.Values",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLValuesTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	for (const FValueCase& Case : MakeValueCases())
	{
		RunValueCase(*this, Case);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLErrorsTest,
	"System.Engine.Materials.UMSL.Errors",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLErrorsTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	for (const FErrorCase& Case : MakeErrorCases())
	{
		RunErrorCase(*this, Case);
	}
	return true;
}

// Every name the language defines is reserved and usable: each builtin function can be called, each builtin value,
// external declaration and material attribute read.
// The values the host declares: read once, as the enum they are of, with the names of their channels, or reporting the
// error they are declared with where the code reads them. Objects are values the code passes around and calls the
// methods of, which have no value in the generated code.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLHostTest,
	"System.Engine.Materials.UMSL.Host",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLHostTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	int32 NumReads = 0;
	const FTestHost Host{ .DeclareMore = [&NumReads](FUMSLCompiler& Compiler)
	{
		Compiler.DeclareValue({ .Name = TEXT("Counted"), .KindNoun = TEXT("a parameter"), .Read = [&NumReads](FMaterialEmitter& Em)
		{
			++NumReads;
			return Em.ConstantFloat(2.0f);
		} });
		const TPair<FString, double> WeatherValues[] = { { TEXT("Sun"), 0.0 }, { TEXT("Rain"), 1.0 } };
		const FUMSLType Weather = Compiler.DeclareEnum(TEXT("EWeather"), WeatherValues);
		Compiler.DeclareValue({ .Name = TEXT("Sky"), .KindNoun = TEXT("a parameter"), .Type = Weather, .Read = [](FMaterialEmitter& Em) { return Em.ConstantFloat(1.0f); } });
		Compiler.DeclareValue({ .Name = TEXT("Tint"), .KindNoun = TEXT("a parameter"), .Read = [](FMaterialEmitter& Em) { return Em.ConstantFloat3({ 1.0f, 2.0f, 3.0f }); },
			.Channels = { TEXT("Hue"), TEXT("Sat"), TEXT("Val") } });
		Compiler.DeclareValue({ .Name = TEXT("Packed"), .KindNoun = TEXT("a parameter"), .Read = [](FMaterialEmitter& Em)
		{
			return Em.TextureUniform(FName(TEXT("UMSLTestPacked")), GEngine->DefaultTexture, MIR::FType::MakeTexture2D(), SAMPLERTYPE_Color);
		}, .Channels = { TEXT("Hue"), TEXT("Sat"), TEXT("Val"), TEXT("Mask") } });
		Compiler.DeclareValue({ .Name = TEXT("Broken"), .KindNoun = TEXT("a parameter"), .Error = TEXT("Broken can't be read.") });
		for (const TCHAR* const TagName : { TEXT("Surface"), TEXT("Other") })
		{
			Compiler.DeclareValue({ .Name = TagName, .KindNoun = TEXT("a material cache tag"), .Read = [TagName](FMaterialEmitter& Em)
			{
				return Em.Object({ .Kind = EMaterialObject::MaterialCacheTag, .ParameterName = TagName });
			} });
		}
	} };

	TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(EMaterialTranslatorProfile::Standard);
	// Tests that Code translates, or fails with ExpectedError.
	auto TestCode = [this, &Material, &Host](const TCHAR* What, const TCHAR* Code, const TCHAR* ExpectedError = nullptr)
	{
		FTranslation Translation;
		Translate(*Material, Code, Host, Translation);
		return TestErrors(*this, What, Translation.Errors, ExpectedError);
	};
	// Tests that Code translates and computes Expected.
	auto TestValue = [this, &Material, &Host](const TCHAR* What, const TCHAR* Code, double Expected)
	{
		FTranslation Translation;
		Translate(*Material, Code, Host, Translation);
		FOut Value;
		FString Error;
		if (Translation.Succeeded() && !Translation.Run(FInputs{}, Value, Error))
		{
			Translation.Errors.Add(Error);
		}
		if (TestErrors(*this, What, Translation.Errors) && Value != FOut{ Expected })
		{
			AddError(FString::Printf(TEXT("%s: expected %s, got (%s)."), What, *FString::SanitizeFloat(Expected), *ToString(Value)));
		}
	};

	TestValue(TEXT("The code reads a value of the host"), TEXT("out = Counted + Counted * Counted;"), 6.0);
	UTEST_EQUAL(TEXT("A value of the host is read once"), NumReads, 1);
	TestValue(TEXT("A value of the host is read as its enum"), TEXT("out = Sky == EWeather::Rain ? 1.0 : 0.0;"), 1.0);
	TestCode(TEXT("A value of the host read as an enum only compares"), TEXT("out = Sky + 1.0;"), TEXT("The values of the enum 'EWeather' only compare with each other"));
	TestValue(TEXT("The channels of a value of the host are read by name"), TEXT("out = Tint.Sat + Tint.b;"), 5.0);
	TestCode(TEXT("A local doesn't have the channel names of a value of the host"), TEXT("float3 T = Tint;\nout = T.Sat;"), TEXT("has no member 'Sat'"));

	// The samples of a texture keep the names of its channels; its other members don't have them.
	TestCode(TEXT("The channels of the samples of a texture are read by name"), TEXT("out = Packed.Sample(UE::TexCoord(0)).Sat + Packed.SampleLevel(UE::TexCoord(0), 0).Mask;"));
	TestCode(TEXT("The size of a texture doesn't have the names of its channels"), TEXT("out = Packed.Size.Hue;"), TEXT("has no member 'Hue'"));
	TestCode(TEXT("A gather of a texture doesn't have the names of its channels"), TEXT("out = Packed.Gather(UE::TexCoord(0)).Sat;"), TEXT("has no member 'Sat'"));

	TestCode(TEXT("The error of a value of the host is reported where the code reads it"), TEXT("float A = 1.0;\nout = Broken;"), TEXT("at 2:7: Broken can't be read."));
	TestCode(TEXT("The error of a value of the host the code doesn't read is not reported"), TEXT("out = 1.0;"));

	TestCode(TEXT("An object is a value the code passes around"), TEXT("auto S = Surface;\nUE::FMaterialCacheTag T = S;\nout = T.Sample(UE::TexCoord(0)).BaseColor;"));
	TestCode(TEXT("An object has no value in the generated code"), TEXT("out = Surface;"), TEXT("Material cache tag 'Surface' has no value; sample it, e.g. 'Surface.Sample(UV)'."));
	TestCode(TEXT("An object can't be assigned as the shader runs"), TEXT("auto S = Surface;\nif (X > 0.5)\n{\n\tS = Other;\n}\nout = S.Sample(UE::TexCoord(0)).BaseColor;"),
		TEXT("at 2:1: local 'S' of type 'FMaterialCacheTag' cannot be assigned under control flow"));
	TestCode(TEXT("An object chosen as the shader runs can't be sampled"), TEXT("out = (X > 0.5 ? Surface : Other).Sample(UE::TexCoord(0)).BaseColor;"), TEXT("Dynamic branches cannot select values of type 'FMaterialCacheTag'."));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLVocabularyTest,
	"System.Engine.Materials.UMSL.Vocabulary",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLVocabularyTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	// What an identifier is, and where an error is located, are the compiler's to tell.
	UTEST_TRUE(TEXT("An identifier is letters, digits and underscores"), FUMSLCompiler::IsIdentifier(TEXT("_Base2Color")) && FUMSLCompiler::IsIdentifier(TEXT("x")));
	UTEST_TRUE(TEXT("A keyword is spelled like an identifier"), FUMSLCompiler::IsIdentifier(TEXT("float3")) && FUMSLCompiler::IsIdentifier(TEXT("for")) && FUMSLCompiler::IsReservedName(TEXT("for")));
	UTEST_FALSE(TEXT("An identifier doesn't start with a digit, and has no other characters"),
		FUMSLCompiler::IsIdentifier(TEXT("")) || FUMSLCompiler::IsIdentifier(TEXT("2Color")) || FUMSLCompiler::IsIdentifier(TEXT("Base Color")) || FUMSLCompiler::IsIdentifier(TEXT("Base.Color"))
		|| FUMSLCompiler::IsIdentifier(TEXT(" Color")) || FUMSLCompiler::IsIdentifier(TEXT("Color ")) || FUMSLCompiler::IsIdentifier(TEXT("UE::GameTime")) || FUMSLCompiler::IsIdentifier(TEXT("A//B"))
		|| FUMSLCompiler::IsIdentifier(TEXT("42")) || FUMSLCompiler::IsIdentifier(TEXT("\"Color\"")));

	int32 ErrorLine = 0;
	int32 ErrorColumn = 0;
	UTEST_TRUE(TEXT("An error is located by its line and column"), FUMSLCompiler::TryGetErrorLocation(TEXT("at 3:17: Unknown identifier 'Colour'."), ErrorLine, ErrorColumn) && ErrorLine == 3 && ErrorColumn == 17);
	UTEST_TRUE(TEXT("An error is located within a longer text"), FUMSLCompiler::TryGetErrorLocation(TEXT("(Node UMSL) From expression input 'A': at 12:4: Cannot construct a 'float'."), ErrorLine, ErrorColumn) && ErrorLine == 12 && ErrorColumn == 4);
	UTEST_TRUE(TEXT("An error in a function is located in its body"), FUMSLCompiler::TryGetErrorLocation(TEXT("at 5:7: In the call of 'F': at 2:31: Unknown identifier 'Foo'."), ErrorLine, ErrorColumn) && ErrorLine == 2 && ErrorColumn == 31);
	UTEST_FALSE(TEXT("An error without a location isn't located"),
		FUMSLCompiler::TryGetErrorLocation(TEXT("Material cache tag 'Surface' has no value; sample it at 3:1 or elsewhere."), ErrorLine, ErrorColumn) || FUMSLCompiler::TryGetErrorLocation(TEXT("Float 3:4: no."), ErrorLine, ErrorColumn));

	const FUMSLVocabulary& Vocabulary = FUMSLCompiler::GetVocabulary();
	UTEST_TRUE(TEXT("The vocabulary lists keywords"), Vocabulary.Keywords.Contains(TEXT("for")) && Vocabulary.Keywords.Contains(TEXT("break")) && Vocabulary.Keywords.Contains(TEXT("continue")) && Vocabulary.Keywords.Contains(TEXT("float4")));
	UTEST_TRUE(TEXT("The vocabulary lists the object types of the language, the engine and the frontend"), Vocabulary.ObjectTypes.Contains(TEXT("Texture2D"))
		&& Vocabulary.ObjectTypes.Contains(TEXT("FMaterialCacheField")) && Vocabulary.ObjectTypes.Contains(TEXT("FSceneTexture"))
		&& Vocabulary.ObjectTypes.Contains(TEXT("FMaterialCacheTag")) && Vocabulary.ObjectTypes.Contains(TEXT("FRuntimeVirtualTexture")) && Vocabulary.ObjectTypes.Contains(TEXT("FCurveAtlasRow")));
	UTEST_TRUE(TEXT("The namespace of the engine, its members and the values of its enums are reserved, qualified"),
		FUMSLCompiler::IsReservedName(TEXT("UE")) && FUMSLCompiler::IsReservedName(TEXT("UE::ESpace")) && FUMSLCompiler::IsReservedName(TEXT("UE::ESpace::World")));
	UTEST_FALSE(TEXT("A member of the namespace unqualified, an unknown value of an enum and an identifier aren't reserved"),
		FUMSLCompiler::IsReservedName(TEXT("ESpace")) || FUMSLCompiler::IsReservedName(TEXT("UE::ESpace::Foo")) || FUMSLCompiler::IsReservedName(TEXT("Foo")));
	UTEST_TRUE(TEXT("The vocabulary lists the builtin names, unqualified"), Vocabulary.BuiltinNames.Contains(TEXT("pow")) && Vocabulary.BuiltinNames.Contains(TEXT("GameTime")));

	// The completions of the name before the end of Code, found by name.
	auto Complete = [](const TCHAR* Code, int32& OutPrefixStart)
	{
		const FStringView CodeView(Code);
		// The host declares a virtual texture, a parameter collection, a texture whose samples have channel names, and an
		// enum.
		FUMSLCompletionHost Host;
		Host.Aggregates = UMaterialExpressionUMSL::GetCodeAggregates();
		Host.Values.Add({ .Name = TEXT("Landscape"), .Declaration = TEXT("parameter Landscape"), .TypeName = TEXT("UE::FRuntimeVirtualTexture") });
		Host.Values.Add({ .Name = TEXT("Weather"), .TypeName = TEXT("UE::FParameterCollection"), .Members = { { .Name = TEXT("WindSpeed"), .TypeName = TEXT("float") } } });
		Host.Values.Add({ .Name = TEXT("Packed"), .TypeName = TEXT("Texture2D"), .SampleTypeName = TEXT("float4 (Packed)") });
		Host.Values.Add({ .Name = TEXT("Weather2"), .TypeName = TEXT("EWeather") });
		Host.Types.Add({ .Completion = { .Name = TEXT("float4 (Packed)") }, .Members = { { .Name = TEXT("Roughness"), .TypeName = TEXT("float") } } });
		Host.Types.Add({ .Completion = { .Name = TEXT("EWeather") }, .bEnum = true, .Members = { { .Name = TEXT("HeavyRain"), .TypeName = TEXT("EWeather") } } });
		return FUMSLCompiler::GetCompletions(CodeView, CodeView.Len(), Host, OutPrefixStart);
	};
	auto Find = [](const TArray<FUMSLCompletion>& Completions, const TCHAR* Name) -> const FUMSLCompletion*
	{
		return Completions.FindByPredicate([Name](const FUMSLCompletion& Completion) { return Completion.Name.Equals(Name, ESearchCase::CaseSensitive); });
	};
	{
		int32 PrefixStart = 0;
		const TArray<FUMSLCompletion> Completions = Complete(TEXT("float T = UE::Ga"), PrefixStart);
		const FUMSLCompletion* GameTime = Find(Completions, TEXT("GameTime"));
		UTEST_TRUE(TEXT("A namespace completes its members, declared"), GameTime && GameTime->Declaration == TEXT("float UE::GameTime"));
		UTEST_EQUAL(TEXT("The completed name starts after the qualifier"), PrefixStart, 14);
		UTEST_NULL(TEXT("A namespace completes only its members"), Find(Completions, TEXT("lerp")));
	}
	{
		int32 PrefixStart = 0;
		UTEST_NOT_NULL(TEXT("A builtin enum completes its values"), Find(Complete(TEXT("auto S = UE::ESpace::Wo"), PrefixStart), TEXT("World")));
		UTEST_NOT_NULL(TEXT("An enum of the code completes its values"), Find(Complete(TEXT("enum EMode { Fast, Slow = 3 };\nout = float(EMode::S"), PrefixStart), TEXT("Slow")));
		const TArray<FUMSLCompletion> CodeNames = Complete(TEXT("float Weight = 1.0;\nout = We"), PrefixStart);
		const FUMSLCompletion* Weight = Find(CodeNames, TEXT("Weight"));
		UTEST_TRUE(TEXT("A name of the code completes, declared by its line"), Weight && Weight->Declaration == TEXT("float Weight = 1.0;"));
		UTEST_NOT_NULL(TEXT("An intrinsic completes"), Find(Complete(TEXT("out = le"), PrefixStart), TEXT("lerp")));
		UTEST_NOT_NULL(TEXT("A keyword completes"), Find(Complete(TEXT("con"), PrefixStart), TEXT("continue")));
		UTEST_NOT_NULL(TEXT("A host value completes"), Find(Complete(TEXT("out = La"), PrefixStart), TEXT("Landscape")));
		UTEST_NOT_NULL(TEXT("A host value completes its own members"), Find(Complete(TEXT("out = Weather.Wi"), PrefixStart), TEXT("WindSpeed")));
		UTEST_NOT_NULL(TEXT("A sample of a host value has the type the host gives it"), Find(Complete(TEXT("out = Packed.Sample(UV)."), PrefixStart), TEXT("Roughness")));
		UTEST_NOT_NULL(TEXT("A host enum completes its values"), Find(Complete(TEXT("if (Weather2 == EWeather::"), PrefixStart), TEXT("HeavyRain")));

		// '.' and "::" list the members of what the path before them names.
		const TCHAR* Structs = TEXT("struct FLayer { float3 Color; float Roughness = 0.5; };\nstruct FBlend { FLayer Top; FLayer Bottom; };\nFBlend Blend;\n");
		const TArray<FUMSLCompletion> Attributes = Complete(*(FString(Structs) + TEXT("out = Blend.")), PrefixStart);
		UTEST_TRUE(TEXT("A struct of the code completes its attributes, without a typed name"), Find(Attributes, TEXT("Top")) && Find(Attributes, TEXT("Bottom")));
		UTEST_NOT_NULL(TEXT("An attribute of a struct completes its own attributes"), Find(Complete(*(FString(Structs) + TEXT("out = Blend.Top.Rou")), PrefixStart), TEXT("Roughness")));
		UTEST_NOT_NULL(TEXT("A namespace completes its members without a typed name"), Find(Complete(TEXT("out = UE::"), PrefixStart), TEXT("GameTime")));
		{
			// A local of a function, declared after the variable of the same name, is out of scope after the function.
			const TCHAR* Scopes = TEXT("struct FA { float InA; };\nstruct FB { float InB; };\nFA V;\nfloat F(FB V) { FB W = V; return W.InB; }\nout = V.");
			const TArray<FUMSLCompletion> Members = Complete(Scopes, PrefixStart);
			UTEST_TRUE(TEXT("A name resolves to its declaration in scope"), Find(Members, TEXT("InA")) && !Find(Members, TEXT("InB")));
			UTEST_NULL(TEXT("The locals of a function are out of scope after it"), Find(Complete(TEXT("float F(float Param) { float Inner = Param; return Inner; }\nout = Inn"), PrefixStart), TEXT("Inner")));
			UTEST_NOT_NULL(TEXT("A parameter is in scope in its function"), Find(Complete(TEXT("struct FB { float InB; };\nfloat F(FB V) { return V."), PrefixStart), TEXT("InB")));
		}
		UTEST_NOT_NULL(TEXT("A local completes its attributes in a loop"), Find(Complete(TEXT("enum EPart { Room, Ring };\nstruct FHit\n{\n    float Distance = 1e4;\n    EPart Part;\n};\nFHit Hit;\nfor (int i : 96)\n{\n    Hit."), PrefixStart), TEXT("Part")));
		UTEST_NOT_NULL(TEXT("A host value completes the methods of its type"), Find(Complete(TEXT("out = Landscape.Sam"), PrefixStart), TEXT("SampleWorld")));
		UTEST_NOT_NULL(TEXT("The value a method returns completes its attributes"), Find(Complete(TEXT("out = Landscape.SampleWorld(UE::Position()).Ba"), PrefixStart), TEXT("BaseColor")));
		UTEST_NOT_NULL(TEXT("A local declared auto has the type of its initializer"), Find(Complete(TEXT("auto Ground = Landscape.SampleWorld();\nout = Ground.Ma"), PrefixStart), TEXT("Mask")));
		UTEST_NOT_NULL(TEXT("Material attributes complete their attributes"), Find(Complete(TEXT("FMaterialAttributes M;\nM.Base"), PrefixStart), TEXT("BaseColor")));
		UTEST_NOT_NULL(TEXT("A builtin returning an object completes its members"), Find(Complete(TEXT("out = UE::SceneTexture(UE::ESceneTexture::CustomDepth).Tex"), PrefixStart), TEXT("TexelSize")));
		UTEST_NOT_NULL(TEXT("A parameter of a function of the code completes"), Find(Complete(TEXT("float Twice(float Value) { return Val"), PrefixStart), TEXT("Value")));
		UTEST_TRUE(TEXT("A value of a primitive type has no members"), Complete(TEXT("float3 C; out = C.r"), PrefixStart).IsEmpty());
	}

	TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(EMaterialTranslatorProfile::Standard);

	// The builtins the test material can't read, an opaque surface whose code runs in the pixel stage, by qualified name,
	// each with the error it fails with there. Every other name of the language translates without error.
	static const TPair<const TCHAR*, const TCHAR*> ExpectedErrors[] =
	{
		{ TEXT("UE::SceneDepth"), TEXT("Only transparent or post process materials can read from SceneDepth.") },
		{ TEXT("UE::SceneDepthWithoutWater"), TEXT("Reading scene depth below water requires Single Layer Water or PostProcess domain.") },
		{ TEXT("UE::SceneColor"), TEXT("Only translucent materials can use the scene color node.") },
		{ TEXT("UE::PathTracingBuffer"), TEXT("Expression does not support material domain 'MD_Surface'") },
		{ TEXT("UE::SpeedTree"), TEXT("MaterialExpressionSpeedTree is not valid in the Pixel stage.") },

		// The test calls every function with the first value of its enums, and with a float for an argument of any type.
		{ TEXT("UE::TransformPosition"), TEXT("Tangent basis not available for position transformations") },
		{ TEXT("select"), TEXT("Expected a boolean value, got a 'float' instead.") },
	};
	auto FindExpectedError = [](const FString& Name) -> const TCHAR*
	{
		const TPair<const TCHAR*, const TCHAR*>* Expected = Algo::FindByPredicate(ExpectedErrors, [&Name](const TPair<const TCHAR*, const TCHAR*>& Pair) { return Name.Equals(Pair.Key, ESearchCase::CaseSensitive); });
		return Expected ? Expected->Value : nullptr;
	};

	// Translates Code, which reads Name: it translates without error, or fails with the error expected of Name if the test
	// material can't read it. Returns whether it translated.
	auto CheckTranslates = [this, &Material, &FindExpectedError](const FString& Code, const FString& Name)
	{
		FTranslation Translation;
		Translate(*Material, *Code, FTestHost{}, Translation);
		const TCHAR* const ExpectedError = FindExpectedError(Name);
		TestErrors(*this, FString::Printf(TEXT("'%s' %s (should the test material be unable to read '%s', list it with its error in ExpectedErrors)"), *Code,
			ExpectedError ? TEXT("doesn't fail with the error expected of it") : TEXT("fails to translate"), *Name), Translation.Errors, ExpectedError);
		return Translation.Errors.IsEmpty();
	};

	// Large World Coordinates are spelled double, in locals, attributes, parameters and returns.
	CheckTranslates(TEXT("double3 P = UE::Position(); P += double3(1.0, 0.0, 0.0); out = float3(P - UE::ObjectPosition());"), TEXT("double3"));
	CheckTranslates(TEXT("struct FSample { double3 Where; };\ndouble3 Offset(double3 P, float3 D) { return P + D; }\nFSample S = { .Where = Offset(UE::Position(), float3(0, 0, 1)) };\nout = float3(S.Where - UE::ActorPosition());"), TEXT("double3"));

	auto IsPrimitiveType = [](const FString& Type)
	{
		return Type.StartsWith(TEXT("bool")) || Type.StartsWith(TEXT("int")) || Type.StartsWith(TEXT("float")) || Type.StartsWith(TEXT("double"));
	};

	// The type of the value of Code, read as its last statement, or empty if it doesn't translate.
	auto GetValueType = [&Material](const FString& Code)
	{
		FString Spelling;
		UE::MaterialTranslationTests::SetTestOutput(*Material, [&Spelling, &Code](FMaterialEmitter& Em)
		{
			FUMSLCompiler Parser{ Em, *Code };
			FTestHost{}.Declare(Parser);
			if (Parser.Run() && Parser.GetLastValue() && !Parser.GetLastValue().IsPoison())
			{
				// Large World Coordinates are spelled like the double vectors of UMSL, e.g. double3.
				const MIR::FType Type = Parser.GetLastValue()->Type;
				const bool bIsDouble = Type.IsPrimitive() && Type.GetPrimitive().IsDouble();
				const int32 NumComponents = bIsDouble ? Type.GetPrimitive().NumComponents() : 0;
				Spelling = !bIsDouble ? Type.GetSpelling() : NumComponents > 1 ? FString::Printf(TEXT("double%d"), NumComponents) : FString(TEXT("double"));
			}
			const FValueRef Outputs[] = { Em.ConstantFloat(1.0f) };
			Em.SetCustomOutputs(TestOutputName, Outputs, EMaterialOutputFrequency::PerPixel, EMaterialCustomOutputEvaluation::DedicatedEntryPoint);
		});
		UE::MaterialTranslationTests::FTranslation Translation;
		(void)Translation.Translate(*Material);
		UE::MaterialTranslationTests::SetTestOutput(*Material, nullptr);
		return Spelling;
	};

	// Checks that the value of Code, a call or a value that translates, is of ReturnType when it is a primitive type.
	auto CheckReturnType = [this, &GetValueType, &IsPrimitiveType](const FString& Code, const FString& ReturnType)
	{
		if (!IsPrimitiveType(ReturnType))
		{
			return;
		}
		const FString Type = GetValueType(Code);
		if (Type != ReturnType)
		{
			AddError(FString::Printf(TEXT("'%s' is a '%s', but its signature returns a '%s'."), *Code, Type.IsEmpty() ? TEXT("value of no type") : *Type, *ReturnType));
		}
	};

	// Returns the name of a signature, e.g. "pow" of "auto pow(auto base, auto exponent)", its return type and the types of
	// its required parameters, e.g. "auto" and "auto".
	auto ParseSignature = [](const FString& Signature, FString& OutReturnType, TArray<FString>& OutRequiredTypes)
	{
		int32 OpenParen = INDEX_NONE;
		const bool bHasParams = Signature.FindChar(TEXT('('), OpenParen);
		const FString Head = bHasParams ? Signature.Left(OpenParen) : Signature;
		int32 NameStart = INDEX_NONE;
		const bool bHasReturnType = Head.FindLastChar(TEXT(' '), NameStart);
		OutReturnType = bHasReturnType ? Head.Left(NameStart) : FString();
		OutRequiredTypes.Reset();
		if (bHasParams)
		{
			FString Params = Signature.Mid(OpenParen + 1);
			int32 End = INDEX_NONE;
			if (Params.FindChar(TEXT('['), End) || Params.FindLastChar(TEXT(')'), End))
			{
				Params.LeftInline(End);
			}
			TArray<FString> Declarations;
			Params.ParseIntoArray(Declarations, TEXT(","));
			for (const FString& Declaration : Declarations)
			{
				if (Declaration.Contains(TEXT("=")))
				{
					break;
				}
				TArray<FString> Words;
				Declaration.ParseIntoArrayWS(Words);
				OutRequiredTypes.Add(Words.Num() >= 2 ? Words[Words.Num() - 2] : Words[0]);
			}
		}
		return bHasReturnType ? Head.Mid(NameStart + 1) : Head;
	};

	// The declarations of the builtins, qualified, e.g. "auto UE::Fresnel(...)", as their completions spell them: the
	// functions, the values and the externs, and the first value of each enum, e.g. "UE::ESpace::Tangent", by enum name.
	TArray<FString> Functions;
	TArray<FString> Values;
	TArray<FString> ExternalDeclarations;
	TMap<FString, FString> FirstEnumValues;
	{
		TSet<FString> ExternNames;
		for (const MaterialTranslation::FBuiltinDeclarationInfo& Declaration : MaterialTranslation::GetBuiltinDeclarations())
		{
			ExternNames.Add(Declaration.Name.ToString());
		}
		const FUMSLCompletionHost NoHost;
		int32 PrefixStart = 0;
		TArray<FUMSLCompletion> Builtins = FUMSLCompiler::GetCompletions(TEXT(""), 0, NoHost, PrefixStart);
		Builtins.Append(FUMSLCompiler::GetCompletions(TEXT("UE::"), 4, NoHost, PrefixStart));
		for (const FUMSLCompletion& Completion : Builtins)
		{
			const FString& Declaration = Completion.Declaration;
			if (Declaration.IsEmpty() || Declaration == TEXT("keyword") || Declaration.StartsWith(TEXT("struct ")) || Declaration.StartsWith(TEXT("namespace ")))
			{
				continue;
			}
			if (Declaration.StartsWith(TEXT("enum ")))
			{
				FString EnumName, EnumValues;
				Declaration.Mid(5).Split(TEXT(" { "), &EnumName, &EnumValues);
				FString FirstValue;
				EnumValues.Split(TEXT(","), &FirstValue, nullptr);
				FirstEnumValues.Add(EnumName, EnumName + TEXT("::") + (FirstValue.IsEmpty() ? EnumValues.LeftChop(2) : FirstValue));
				continue;
			}
			const bool bHasArguments = Declaration.Contains(TEXT("("), ESearchCase::CaseSensitive);
			(ExternNames.Contains(Completion.Name) ? ExternalDeclarations : bHasArguments ? Functions : Values).Add(Declaration);
		}
	}
	UTEST_TRUE(TEXT("The builtins are functions, values, externs and enums"), !Functions.IsEmpty() && !Values.IsEmpty() && !ExternalDeclarations.IsEmpty() && FirstEnumValues.Contains(TEXT("UE::ESpace")));

	for (const FString& Signature : Functions)
	{
		FString ReturnType;
		TArray<FString> RequiredTypes;
		const FString Name = ParseSignature(Signature, ReturnType, RequiredTypes);
		UTEST_TRUE(*FString::Printf(TEXT("Function '%s' is reserved"), *Name), FUMSLCompiler::IsReservedName(Name));

		// Matrices can't be declared in code.
		if (Name == TEXT("transpose"))
		{
			continue;
		}

		// Arguments are floats, but for the functions taking vectors or indices, the values of enums, and strings.
		const TCHAR* Argument = TEXT("X");
		if (Name == TEXT("UE::TexCoord") || Name == TEXT("UE::CustomPrimitiveData") || Name == TEXT("UE::DynamicParameter"))
		{
			Argument = TEXT("0");
		}
		else if (Name == TEXT("cross") || Name == TEXT("UE::SRGBColorToWorkingColorSpace"))
		{
			Argument = TEXT("float3(X, Y, Z)");
		}
		TArray<FString> Arguments;
		for (const FString& Type : RequiredTypes)
		{
			const FString* EnumValue = FirstEnumValues.Find(Type);
			Arguments.Add(EnumValue ? *EnumValue : Type == TEXT("string") ? FString(TEXT("\"Name\"")) : FString(Argument));
		}
		// The value of the call is the output, so that its analysis runs too; a struct or an object, which an output can't
		// be, is read into a local.
		const FString Call = FString::Printf(TEXT("%s(%s)"), *Name, *FString::Join(Arguments, TEXT(", ")));
		const bool bIsValue = IsPrimitiveType(ReturnType) || ReturnType == TEXT("auto");
		const FString Code = bIsValue ? FString::Printf(TEXT("out = %s;"), *Call) : FString::Printf(TEXT("auto V = %s; out = 1.0;"), *Call);
		if (CheckTranslates(Code, Name))
		{
			CheckReturnType(Call, ReturnType);
		}
	}

	// Values and externs are read into a local, as some aren't of a type an output can have.
	for (const FString& Value : Values)
	{
		FString ReturnType;
		TArray<FString> RequiredTypes;
		const FString Name = ParseSignature(Value, ReturnType, RequiredTypes);
		UTEST_TRUE(*FString::Printf(TEXT("Value '%s' is reserved"), *Name), FUMSLCompiler::IsReservedName(Name));
		if (CheckTranslates(FString::Printf(TEXT("auto V = %s; out = 1.0;"), *Name), Name))
		{
			CheckReturnType(Name, ReturnType);
		}
	}

	// The externs are spelled like the builtins, with arguments of any type.
	UTEST_TRUE(TEXT("The externs are declared with the types the code spells"), ExternalDeclarations.Contains(TEXT("float UE::GetPerInstanceRandom")));
	for (const FString& Declaration : ExternalDeclarations)
	{
		FString ReturnType;
		TArray<FString> RequiredTypes;
		const FString Name = ParseSignature(Declaration, ReturnType, RequiredTypes);
		UTEST_TRUE(*FString::Printf(TEXT("External declaration '%s' is reserved"), *Name), FUMSLCompiler::IsReservedName(Name));
		UTEST_TRUE(*FString::Printf(TEXT("External declaration '%s' returns a type the code spells"), *Declaration), IsPrimitiveType(ReturnType) || ReturnType == TEXT("auto") || FUMSLCompiler::IsReservedName(ReturnType));

		TArray<FString> Arguments;
		Arguments.Init(TEXT("X"), RequiredTypes.Num());
		const FString Read = Arguments.IsEmpty() ? Name : FString::Printf(TEXT("%s(%s)"), *Name, *FString::Join(Arguments, TEXT(", ")));
		CheckTranslates(FString::Printf(TEXT("auto V = %s; out = 1.0;"), *Read), Name);
	}

	// Material attributes start at their default value, except the Optional ones, which have none until assigned.
	FTranslation AggregateTranslation;
	Translate(*Material, TEXT("out = 1.0;"), FTestHost{}, AggregateTranslation);
	const MIR::FAggregate* MaterialAttributes = MaterialTranslation::GetMaterialAttributesAggregate(AggregateTranslation.Module);
	UTEST_NOT_NULL(TEXT("The material attributes aggregate is declared"), MaterialAttributes);

	for (int32 AttributeIndex = 0; AttributeIndex < MaterialAttributes->Attributes.Num(); ++AttributeIndex)
	{
		const MIR::FAggregateAttribute& Attribute = MaterialAttributes->Attributes[AttributeIndex];
		const FString Name = Attribute.Name.ToString();
		const FString ReadCode = FString::Printf(TEXT("FMaterialAttributes M; auto V = M.%s; M.%s = V; out = 1.0;"), *Name, *Name);
		if (!MaterialAttributes->HasAttributeFlags(AttributeIndex, MIR::EAggregateAttributeFlags::Optional))
		{
			CheckTranslates(ReadCode, Name);
			continue;
		}

		FTranslation Translation;
		Translate(*Material, *ReadCode, FTestHost{}, Translation);
		TestErrors(*this, FString::Printf(TEXT("Reading material attribute '%s' before assigning it is an error"), *Name), Translation.Errors, TEXT("is read before it is assigned a value"));

		// Once assigned, it can be read.
		if (Attribute.Type.IsPrimitive())
		{
			CheckTranslates(FString::Printf(TEXT("FMaterialAttributes M; M.%s = %s(0); auto V = M.%s; out = 1.0;"), *Name, *Attribute.Type.GetSpelling(), *Name), Name);
		}
	}

	return true;
}

// The UMSL expression in a material: its inputs, parameters and outputs, and the errors it reports.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLExpressionTest,
	"System.Engine.Materials.UMSL.Expression",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLExpressionTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	// A material whose emissive color is computed by a UMSL expression reading two inputs, the second converted to
	// float3, and parameters of every kind but virtual textures. The static switch selects the arm calling cos or sin,
	// of a texture coordinate so that the arm is computed by the shader rather than by the preshader.
	auto MakeMaterial = [](const TCHAR* Code, bool bUseCos = true, int32 NumOutputs = 1)
	{
		FUMSLMaterial M;
		UMaterialExpressionUMSL* UMSL = M.UMSL;
		UMSL->Code = Code;
		UMSL->NumOutputs = NumOutputs;

		FMaterialExpressionUMSLInput& A = UMSL->Inputs.AddDefaulted_GetRef();
		A.Name = TEXT("A");
		A.Input.Connect(0, AddConstant(*M.Material, 0.25f));
		FMaterialExpressionUMSLInput& B = UMSL->Inputs.AddDefaulted_GetRef();
		B.Name = TEXT("B");
		B.Type = EMaterialExpressionUMSLType::Float3;
		B.Input.Connect(0, AddConstant(*M.Material, 2.0f));
		UMSL->Inputs.AddDefaulted_GetRef().Name = TEXT("Unconnected");

		FMaterialExpressionUMSLParameter& Scale = UMSL->Parameters.Add_GetRef(MakeParameter(TEXT("Scale"), EMaterialExpressionUMSLParameterType::Float));
		Scale.ScalarValue = 3.0f;
		FMaterialExpressionUMSLParameter& Tint = UMSL->Parameters.Add_GetRef(MakeParameter(TEXT("Tint"), EMaterialExpressionUMSLParameterType::Float3));
		Tint.VectorValue = FLinearColor(0.1f, 0.2f, 0.3f);
		FMaterialExpressionUMSLParameter& UseCos = UMSL->Parameters.Add_GetRef(MakeParameter(TEXT("UseCos"), EMaterialExpressionUMSLParameterType::Bool));
		UseCos.bStatic = true;
		UseCos.bBoolValue = bUseCos;
		UMSL->Parameters.Add(MakeParameter(TEXT("Flip"), EMaterialExpressionUMSLParameterType::Bool));
		UMSL->Parameters.Add_GetRef(MakeParameter(TEXT("Noise"), EMaterialExpressionUMSLParameterType::Texture2D)).ObjectValue = GEngine->DefaultTexture;

		if (NumOutputs > 1)
		{
			M.Material->GetEditorOnlyData()->Roughness.Connect(1, UMSL);
		}
		return M;
	};

	static const TCHAR* const Code =
		TEXT("float3 C = B * A * Scale + Tint;\n")
		TEXT("if (UseCos) C.x = cos(UE::TexCoord(0).x * 1.25); else C.x = sin(UE::TexCoord(0).x * 1.75);\n")
		TEXT("if (Flip) C = C.zyx;\n")
		TEXT("float S = 0.0;\n")
		TEXT("for (int i : 4) { S += Noise.SampleLevel(UE::TexCoord(0) + float(i) * 0.1, 0).r; if (S > C.y) break; }\n")
		TEXT("out = C + S;");

	for (const bool bUseCos : { true, false })
	{
		FUMSLMaterial M = MakeMaterial(Code, bUseCos);
		TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
		M.UMSL->GetInnerParameters(InnerParameters);
		UTEST_EQUAL(TEXT("The expression declares its parameters"), InnerParameters.Num(), 5);
		if (M.Test(*this, TEXT("The UMSL expression translates"), nullptr))
		{
			UTEST_TRUE(TEXT("The static switch selects its arm"), M.HLSL.Contains(bUseCos ? TEXT("1.25") : TEXT("1.75")) && !M.HLSL.Contains(bUseCos ? TEXT("1.75") : TEXT("1.25")));
			UTEST_TRUE(TEXT("The loop is in the generated HLSL"), M.HLSL.Contains(TEXT("for (int _i")));
		}
	}

	// Errors are located in the code and reported by the translation. The first output defaults to the last expression, every
	// other must be assigned.
	MakeMaterial(TEXT("float3 C = A;\nout = C * Foo;")).Test(*this, TEXT("An error in the code is reported"), nullptr, TEXT("at 2:11: Unknown identifier 'Foo'."));
	MakeMaterial(TEXT("out = Unconnected;")).Test(*this, TEXT("Reading an unconnected input is an error"), nullptr, TEXT("Missing 'Unconnected' input value."));
	MakeMaterial(TEXT("out[1] = A; B * Scale"), true, 2).Test(*this, TEXT("The first output defaults to the last expression"), nullptr);

	// Invalid parameters and inputs are errors.
	{
		FUMSLMaterial M = MakeMaterial(TEXT("out = A;"));
		UMaterialExpressionUMSL* UMSL = M.UMSL;
		UMSL->Parameters.Add(MakeParameter(TEXT("sin"), EMaterialExpressionUMSLParameterType::Float));
		M.Test(*this, TEXT("A parameter named like a builtin is an error"), nullptr, TEXT("Parameter name 'sin' is reserved by the language."));
		UMSL->Parameters.Pop();
		for (const TCHAR* Name : { TEXT("sin"), TEXT("A"), TEXT("scale") })
		{
			UTEST_FALSE(*FString::Printf(TEXT("Validation rejects a parameter named '%s', like a builtin, an input or another parameter"), Name), UMSL->ValidateParameter(MakeParameter(Name, EMaterialExpressionUMSLParameterType::Float)).IsEmpty());
		}
		UTEST_TRUE(TEXT("Validation accepts a parameter replacing the one of the same name"), UMSL->ValidateParameter(MakeParameter(TEXT("Scale"), EMaterialExpressionUMSLParameterType::Float), 0).IsEmpty());

		UMSL->Inputs[1].Name = TEXT("1x");
		M.Test(*this, TEXT("An input name that isn't an identifier is an error"), nullptr, TEXT("'1x'"));
		UMSL->Inputs[1].Name = TEXT("B");
		UMSL->Parameters.Last().ObjectValue = nullptr;
		M.Test(*this, TEXT("A texture parameter without a default texture is an error"), nullptr, TEXT("has no default texture"));
	}

	// A whole material written in UMSL.
	{
		FUMSLMaterial M;
		M.Material->bUseMaterialAttributes = true;
		M.Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, M.UMSL);
		const TCHAR* const MaterialCode =
			TEXT("FMaterialAttributes M;\n")
			TEXT("M.BaseColor = float3(0.123, 0.5, 0.5);\n")
			TEXT("if (UE::TexCoord(0).x > 0.5) { M.Roughness = 0.75; }\n")
			TEXT("out = M;");
		if (M.Test(*this, TEXT("A material written in UMSL translates"), MaterialCode))
		{
			UTEST_TRUE(TEXT("The base color set by the code is in the generated HLSL"), M.HLSL.Contains(TEXT("0.123")));
		}
	}

	return true;
}

// The parameters of every type of the UMSL expression: what material instances read of them, how material instances
// set them, how the code reads them and what makes them invalid, like for parameter expressions.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLExpressionParametersTest,
	"System.Engine.Materials.UMSL.ExpressionParameters",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLExpressionParametersTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;
	using EType = EMaterialExpressionUMSLParameterType;

	// An atlas of two curves, the second one selected by the CurveAtlasRow parameter.
	TStrongObjectPtr<UCurveLinearColorAtlas> Atlas(NewObject<UCurveLinearColorAtlas>(GetTransientPackage(), NAME_None, RF_Transient));
	UCurveLinearColor* FirstCurve = NewObject<UCurveLinearColor>(Atlas.Get());
	UCurveLinearColor* SecondCurve = NewObject<UCurveLinearColor>(Atlas.Get());
	Atlas->GetGradientCurves() = { FirstCurve, SecondCurve };

	FUMSLMaterial M;
	UMaterialExpressionUMSL* UMSL = M.UMSL;
	UMSL->UpdateMaterialExpressionGuid(true, false);
	auto Add = [UMSL](const TCHAR* Name, EType Type) -> FMaterialExpressionUMSLParameter&
	{
		FMaterialExpressionUMSLParameter& Parameter = UMSL->Parameters.Add_GetRef(MakeParameter(Name, Type));
		Parameter.Group = TEXT("Group");
		return Parameter;
	};

	FMaterialExpressionUMSLParameter& Slider = Add(TEXT("Slider"), EType::Float);
	Slider.ScalarValue = 2.0f;
	Slider.SliderMin = 1.0f;
	Slider.SliderMax = 5.0f;
	Slider.Description = TEXT("A slider.");
	Slider.Precision = EMaterialExpressionPrecision::Half;
	FMaterialExpressionUMSLParameter& Enumerated = Add(TEXT("Enumerated"), EType::Float);
	Enumerated.ControlType = EMaterialScalarParameterControlType::Enumeration;
	Enumerated.Enumeration = StaticEnum<EMaterialSamplerType>();
	Enumerated.SliderMax = 5.0f;
	FMaterialExpressionUMSLParameter& EnumerationIndex = Add(TEXT("EnumerationIndex"), EType::Float);
	EnumerationIndex.ControlType = EMaterialScalarParameterControlType::EnumerationIndex;
	EnumerationIndex.EnumerationIndex = 3;
	FMaterialExpressionUMSLParameter& PrimitiveScalar = Add(TEXT("PrimitiveScalar"), EType::Float);
	PrimitiveScalar.bUseCustomPrimitiveData = true;
	PrimitiveScalar.PrimitiveDataIndex = 7;
	PrimitiveScalar.SliderMax = 5.0f;
	FMaterialExpressionUMSLParameter& Color = Add(TEXT("Color"), EType::Float3);
	Color.VectorValue = FLinearColor(0.25f, 0.5f, 0.75f, 1.0f);
	Color.ChannelNames.R = FText::FromString(TEXT("Hue"));
	FMaterialExpressionUMSLParameter& PrimitiveVector = Add(TEXT("PrimitiveVector"), EType::Float4);
	PrimitiveVector.bUseCustomPrimitiveData = true;
	PrimitiveVector.PrimitiveDataIndex = 12;
	FMaterialExpressionUMSLParameter& Position = Add(TEXT("Location"), EType::Double3);
	Position.DoubleVectorValue = FVector4(1.0e6, 2.0, 3.0, 4.0);
	FMaterialExpressionUMSLParameter& Switch = Add(TEXT("Switch"), EType::Bool);
	Switch.bBoolValue = true;
	Switch.TrueLabel = TEXT("On");
	FMaterialExpressionUMSLParameter& StaticSwitch = Add(TEXT("StaticSwitch"), EType::Bool);
	StaticSwitch.bStatic = true;
	FMaterialExpressionUMSLParameter& Channel = Add(TEXT("Channel"), EType::ChannelMask);
	Channel.MaskChannel = EChannelMaskParameterColor::Green;
	FMaterialExpressionUMSLParameter& Components = Add(TEXT("Components"), EType::ComponentMask);
	Components.bComponentMaskR = true;
	Components.bComponentMaskB = true;
	FMaterialExpressionUMSLParameter& Texture = Add(TEXT("Texture"), EType::Texture2D);
	Texture.ObjectValue = GEngine->DefaultTexture;
	Texture.ChannelNames.A = FText::FromString(TEXT("Mask"));
	FMaterialExpressionUMSLParameter& Curve = Add(TEXT("Curve"), EType::CurveAtlasRow);
	Curve.Atlas = Atlas.Get();
	Curve.Curve = SecondCurve;

	for (int32 Index = 0; Index < UMSL->Parameters.Num(); ++Index)
	{
		UTEST_TRUE(*FString::Printf(TEXT("Parameter '%s' is valid (%s)"), *UMSL->Parameters[Index].Name.ToString(), *UMSL->ValidateParameter(UMSL->Parameters[Index], Index)), UMSL->ValidateParameter(UMSL->Parameters[Index], Index).IsEmpty());
	}

	// What material instances read of the parameters, like what they read of parameter expressions.
	TArray<TPair<FName, FMaterialParameterMetadata>> Declared;
	UMSL->GetInnerParameters(Declared);
	UTEST_EQUAL(TEXT("Every parameter is declared"), Declared.Num(), UMSL->Parameters.Num());
	for (const FMaterialExpressionUMSLParameter& Parameter : UMSL->Parameters)
	{
		UTEST_TRUE(*FString::Printf(TEXT("'%s' is declared"), *Parameter.Name.ToString()), Declared.ContainsByPredicate([&Parameter](const TPair<FName, FMaterialParameterMetadata>& Pair) { return Pair.Key == Parameter.Name; }));
	}
	auto Find = [&Declared](const TCHAR* Name) -> const FMaterialParameterMetadata&
	{
		return Declared.FindByPredicate([Name](const TPair<FName, FMaterialParameterMetadata>& Pair) { return Pair.Key == Name; })->Value;
	};
	for (int32 Index = 0; Index < Declared.Num(); ++Index)
	{
		UTEST_EQUAL(TEXT("Parameters sort in the order of the list"), Declared[Index].Value.SortPriority, Index);
		UTEST_EQUAL(TEXT("Parameters are in their group"), Declared[Index].Value.Group, FName(TEXT("Group")));
		UTEST_TRUE(TEXT("Parameters have a GUID"), Declared[Index].Value.ExpressionGuid.IsValid());
	}

	UTEST_EQUAL(TEXT("A scalar has its value"), Find(TEXT("Slider")).Value.AsScalar(), 2.0f);
	UTEST_EQUAL(TEXT("A scalar has its description"), Find(TEXT("Slider")).Description, FString(TEXT("A slider.")));
	UTEST_TRUE(TEXT("A numeric scalar has its slider range"), Find(TEXT("Slider")).ScalarMin == 1.0f && Find(TEXT("Slider")).ScalarMax == 5.0f);
	UTEST_TRUE(TEXT("An enumerated scalar has its enumeration"), Find(TEXT("Enumerated")).ScalarEnumeration.Get() == StaticEnum<EMaterialSamplerType>());
	UTEST_EQUAL(TEXT("An enumerated scalar has no slider range"), Find(TEXT("Enumerated")).ScalarMax, 0.0f);
	UTEST_EQUAL(TEXT("A scalar of an enumeration of the instance has its index"), Find(TEXT("EnumerationIndex")).ScalarEnumerationIndex, 3);
	UTEST_EQUAL(TEXT("A scalar of the custom primitive data has its index"), Find(TEXT("PrimitiveScalar")).PrimitiveDataIndex, 7);
	UTEST_EQUAL(TEXT("A scalar of the custom primitive data has no slider range"), Find(TEXT("PrimitiveScalar")).ScalarMax, 0.0f);
	UTEST_EQUAL(TEXT("A scalar not of the custom primitive data has no index"), Find(TEXT("Slider")).PrimitiveDataIndex, (int32)INDEX_NONE);
	UTEST_TRUE(TEXT("A vector has its value"), Find(TEXT("Color")).Value.AsLinearColor() == FLinearColor(0.25f, 0.5f, 0.75f, 1.0f));
	UTEST_EQUAL(TEXT("A vector has its channel names"), Find(TEXT("Color")).ChannelNames.R.ToString(), FString(TEXT("Hue")));
	UTEST_EQUAL(TEXT("A vector of the custom primitive data has its index"), Find(TEXT("PrimitiveVector")).PrimitiveDataIndex, 12);
	UTEST_TRUE(TEXT("A double vector has its value"), Find(TEXT("Location")).Value.Type == EMaterialParameterType::DoubleVector && Find(TEXT("Location")).Value.AsVector4d().X == 1.0e6);
	UTEST_TRUE(TEXT("A dynamic switch is declared as one"), Find(TEXT("Switch")).Value.AsStaticSwitch() && Find(TEXT("Switch")).bDynamicSwitchParameter);
	UTEST_FALSE(TEXT("A static switch is declared as one"), Find(TEXT("StaticSwitch")).bDynamicSwitchParameter);
	UTEST_TRUE(TEXT("A channel mask is a vector of its channel"), Find(TEXT("Channel")).Value.AsLinearColor() == FLinearColor(0.0f, 1.0f, 0.0f, 0.0f) && Find(TEXT("Channel")).bUsedAsChannelMask);
	UTEST_TRUE(TEXT("A component mask has its components"), Find(TEXT("Components")).Value.Type == EMaterialParameterType::StaticComponentMask && Find(TEXT("Components")).Value.Bool[0] && !Find(TEXT("Components")).Value.Bool[1] && Find(TEXT("Components")).Value.Bool[2]);
	UTEST_TRUE(TEXT("A texture has its texture"), Find(TEXT("Texture")).Value.Texture == GEngine->DefaultTexture);
	UTEST_EQUAL(TEXT("A texture has its channel names"), Find(TEXT("Texture")).ChannelNames.A.ToString(), FString(TEXT("Mask")));
	UTEST_EQUAL(TEXT("A curve atlas row is the row of its curve"), Find(TEXT("Curve")).Value.AsScalar(), 1.0f);
	UTEST_TRUE(TEXT("A curve atlas row has its curve and atlas"), Find(TEXT("Curve")).bUsedAsAtlasPosition && Find(TEXT("Curve")).ScalarAtlas.Get() == Atlas.Get() && Find(TEXT("Curve")).ScalarCurve.Get() == SecondCurve);
	UTEST_TRUE(TEXT("The atlas is a texture of the material"), UMSL->GetReferencedTextures().Contains(Atlas.Get()));

	// The expression holding a switch is found from the GUID of the switch, like a static bool parameter expression, and the
	// labels are in its metadata.
	const FGuid SwitchGuid = Find(TEXT("Switch")).ExpressionGuid;
	UTEST_TRUE(TEXT("A parameter is found from its GUID"), M.Material->GetPartial<FMaterialBuildEngineData>().FindExpressionByGUID<UMaterialExpression>(SwitchGuid) == UMSL && Find(TEXT("Switch")).TrueLabel == TEXT("On"));

	// Like a parameter expression, a parameter keeps its GUID when renamed, which material instances find their values of
	// it by.
	{
		FMaterialExpressionUMSLParameter& Renamed = UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Switch"))];
		Renamed.Name = TEXT("RenamedSwitch");
		UTEST_TRUE(TEXT("A renamed parameter keeps its GUID"), UMSL->GetParameterGuid(Renamed) == SwitchGuid);
		Renamed.Name = TEXT("Switch");
	}

	// Material instances set the values of the parameters of their types.
	{
		FMaterialParameterMetadata Meta;
		Meta.Value = FLinearColor(0.0f, 0.0f, 1.0f, 0.0f);
		UTEST_TRUE(TEXT("A channel mask takes a vector"), UMSL->SetParameterValue(TEXT("Channel"), Meta, EMaterialExpressionSetParameterValueFlags::None));
		UTEST_EQUAL(TEXT("A channel mask takes the channel of a vector"), (int32)UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Channel"))].MaskChannel, (int32)EChannelMaskParameterColor::Blue);
		Meta.Value = FMaterialParameterValue(false, true, false, true);
		UTEST_TRUE(TEXT("A component mask takes a component mask"), UMSL->SetParameterValue(TEXT("Components"), Meta, EMaterialExpressionSetParameterValueFlags::None));
		UTEST_TRUE(TEXT("A component mask takes its components"), UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Components"))].bComponentMaskG);
		Meta.Value = FVector4d(5.0, 6.0, 7.0, 8.0);
		UTEST_TRUE(TEXT("A double vector takes a double vector"), UMSL->SetParameterValue(TEXT("Location"), Meta, EMaterialExpressionSetParameterValueFlags::None));
		UTEST_EQUAL(TEXT("A double vector takes its value"), UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Location"))].DoubleVectorValue.X, 5.0);
		UTEST_FALSE(TEXT("A scalar doesn't take a vector"), UMSL->SetParameterValue(TEXT("Slider"), Meta, EMaterialExpressionSetParameterValueFlags::None));
		Meta.Value = 4.0f;
		Meta.Group = TEXT("OtherGroup");
		UTEST_TRUE(TEXT("A scalar takes a scalar"), UMSL->SetParameterValue(TEXT("Slider"), Meta, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority));
		UTEST_EQUAL(TEXT("A parameter takes its group from material instances"), UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Slider"))].Group, FName(TEXT("OtherGroup")));
		UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Slider"))].Group = TEXT("Group");
	}

	// What makes parameters invalid.
	{
		FMaterialExpressionUMSLParameter Invalid = MakeParameter(TEXT("Invalid"), EType::Float4);
		Invalid.bUseCustomPrimitiveData = true;
		Invalid.PrimitiveDataIndex = 33;
		UTEST_FALSE(TEXT("A vector of the custom primitive data must fit in it"), UMSL->ValidateParameter(Invalid).IsEmpty());
		Invalid.Type = EType::Float;
		UTEST_TRUE(TEXT("A scalar of the custom primitive data fits in it"), UMSL->ValidateParameter(Invalid).IsEmpty());

		FMaterialExpressionUMSLParameter InvalidCurve = MakeParameter(TEXT("InvalidCurve"), EType::CurveAtlasRow);
		InvalidCurve.Atlas = Atlas.Get();
		InvalidCurve.Curve = NewObject<UCurveLinearColor>(GetTransientPackage());
		UTEST_FALSE(TEXT("The curve of a curve atlas row must be in its atlas"), UMSL->ValidateParameter(InvalidCurve).IsEmpty());

		FMaterialExpressionUMSLParameter InvalidSampler = MakeParameter(TEXT("InvalidSampler"), EType::Texture2D);
		InvalidSampler.ObjectValue = GEngine->DefaultTexture;
		InvalidSampler.SamplerType = SAMPLERTYPE_Normal;
		UTEST_FALSE(TEXT("The sampler type of a texture must suit it"), UMSL->ValidateParameter(InvalidSampler).IsEmpty());

		// The code reads channels by name like swizzles.
		for (const TCHAR* ChannelName : { TEXT("X"), TEXT("w"), TEXT("rg"), TEXT("Base Color"), TEXT("1st") })
		{
			FMaterialExpressionUMSLParameter InvalidChannel = MakeParameter(TEXT("InvalidChannel"), EType::Float3);
			InvalidChannel.ChannelNames.G = FText::FromString(ChannelName);
			UTEST_FALSE(*FString::Printf(TEXT("A channel named '%s' is invalid"), ChannelName), UMSL->ValidateParameter(InvalidChannel).IsEmpty());
		}
		FMaterialExpressionUMSLParameter DuplicateChannel = MakeParameter(TEXT("DuplicateChannel"), EType::Float3);
		DuplicateChannel.ChannelNames.R = FText::FromString(TEXT("Same"));
		DuplicateChannel.ChannelNames.B = FText::FromString(TEXT("Same"));
		UTEST_FALSE(TEXT("Two channels can't have the same name"), UMSL->ValidateParameter(DuplicateChannel).IsEmpty());

		// The enum of an enumeration is named like an identifier, apart from the other names, and names one enumeration.
		UTEST_EQUAL(TEXT("An enum is named after its enumeration"), FMaterialExpressionUMSLParameter::MakeEnumerationName(StaticEnum<EMaterialSamplerType>()), FString(TEXT("EMaterialSamplerType")));
		UTEST_TRUE(TEXT("The enum of an enumeration without prefix is prefixed"), FMaterialExpressionUMSLParameter::MakeEnumerationName(Atlas.Get()).StartsWith(TEXT("ECurveLinearColorAtlas"), ESearchCase::CaseSensitive));
		for (const TCHAR* EnumerationName : { TEXT("1st"), TEXT("Wet Sand"), TEXT("Enumerated"), TEXT("Slider"), TEXT("float") })
		{
			FMaterialExpressionUMSLParameter InvalidEnum = MakeParameter(TEXT("InvalidEnum"), EType::Float);
			InvalidEnum.ControlType = EMaterialScalarParameterControlType::Enumeration;
			InvalidEnum.Enumeration = StaticEnum<EMaterialSamplerType>();
			InvalidEnum.EnumerationName = EnumerationName;
			UTEST_FALSE(*FString::Printf(TEXT("An enum named '%s' is invalid"), EnumerationName), UMSL->ValidateParameter(InvalidEnum).IsEmpty());
		}
		FMaterialExpressionUMSLParameter OtherEnum = MakeParameter(TEXT("OtherEnum"), EType::Float);
		OtherEnum.ControlType = EMaterialScalarParameterControlType::Enumeration;
		OtherEnum.Enumeration = StaticEnum<EMaterialSamplerType>();
		UTEST_TRUE(*FString::Printf(TEXT("Parameters share the enum of an enumeration (%s)"), *UMSL->ValidateParameter(OtherEnum)), UMSL->ValidateParameter(OtherEnum).IsEmpty());
		OtherEnum.Enumeration = StaticEnum<EMaterialScalarParameterControlType>();
		OtherEnum.EnumerationName = TEXT("EMaterialSamplerType");
		UTEST_FALSE(TEXT("An enum names one enumeration"), UMSL->ValidateParameter(OtherEnum).IsEmpty());

		FMaterialExpressionUMSLParameter InvalidAsset = MakeParameter(TEXT("InvalidAsset"), EType::Font);
		InvalidAsset.ObjectValue = GEngine->DefaultTexture;
		UTEST_FALSE(TEXT("The default value must be an asset of the type"), UMSL->ValidateParameter(InvalidAsset).IsEmpty());
	}

	// The code reads every type it supports: from material parameters, the custom primitive data, or static values.
	const TCHAR* const Code =
		TEXT("float3 C = Color * Slider + float(Enumerated) + EnumerationIndex + PrimitiveScalar + Color.Hue;\n")
		TEXT("C *= Enumerated == EMaterialSamplerType::Normal ? 2.0 : 1.0;\n")
		TEXT("C += PrimitiveVector.rgb + float3(Location) + dot(float4(C, 1.0), Channel);\n")
		TEXT("if (Switch) C *= 2.0;\n")
		TEXT("if (Components.x) C = float3(0.123);\n")
		TEXT("if (StaticSwitch) C = float3(0.456);\n")
		TEXT("out = C + Texture.Sample(UE::TexCoord(0)).rgb * Texture.Sample(UE::TexCoord(0)).Mask + float3(Texture.Size, Texture.TexelSize.x) + float3(Texture.ResidentSize, 0.0);");
	if (M.Test(*this, TEXT("The code reads the parameters"), Code))
	{
		UTEST_TRUE(TEXT("Custom primitive data is read"), M.HLSL.Contains(TEXT("CustomPrimitiveData")));
		UTEST_FALSE(TEXT("A component mask is resolved at translate time"), M.HLSL.Contains(TEXT("0.123")));
		UTEST_FALSE(TEXT("A static switch is resolved at translate time"), M.HLSL.Contains(TEXT("0.456")));
	}

	// A texture parameter is sampled with its sampler type.
	{
		UTexture2D* NormalMap = NewObject<UTexture2D>(GetTransientPackage());
		NormalMap->CompressionSettings = TC_Normalmap;
		NormalMap->SRGB = false;
		FMaterialExpressionUMSLParameter& Parameter = UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Texture"))];
		const FMaterialExpressionUMSLParameter Saved = Parameter;
		Parameter.ObjectValue = NormalMap;
		Parameter.SamplerType = SAMPLERTYPE_Normal;
		M.Test(*this, TEXT("A normal map is sampled"), TEXT("out = Texture.Sample(UE::TexCoord(0)).rgb;"));
		UMSL->Parameters[UMSL->FindParameterIndex(TEXT("Texture"))] = Saved;
		UTEST_TRUE(TEXT("A normal map is unpacked"), M.HLSL.Contains(TEXT("UnpackNormalMap(")));
	}

	// A curve atlas row has no value: the code samples its curve.
	M.Test(*this, TEXT("The code samples a curve atlas row"), TEXT("out = Curve.Sample(UE::TexCoord(0).x).rgb;"));
	M.Test(*this, TEXT("A curve atlas row is a value the code passes around"), TEXT("UE::FCurveAtlasRow Row = Curve;\nout = Row.Sample(0.5).rgb;"));
	M.Test(*this, TEXT("A curve atlas row has no value in the generated code"), TEXT("float A = 1.0;\nout = Curve;"), TEXT("Cannot construct a 'float3' from a 'FCurveAtlasRow'."));

	// A font is sampled like a texture, if the engine font has pages.
	UFont* Font = GEngine->GetSmallFont();
	if (Font && Font->Textures.Num() > 0)
	{
		Add(TEXT("FontPage"), EType::Font).ObjectValue = Font;
		M.Test(*this, TEXT("The code samples a font"), TEXT("out = FontPage.Sample(UE::TexCoord(0)).rgb;"));
	}

	return true;
}

// The parameters the code reads through their methods, members and accessors: curve atlas rows, runtime and sparse
// volume textures, texture and parameter collections, and toon profiles.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLExpressionObjectsTest,
	"System.Engine.Materials.UMSL.ExpressionObjects",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLExpressionObjectsTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;
	using EType = EMaterialExpressionUMSLParameterType;

	TStrongObjectPtr<UTextureCollection> Collection(NewObject<UTextureCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	Collection->Textures = { GEngine->DefaultTexture };

	TStrongObjectPtr<UMaterialParameterCollection> Weather(NewObject<UMaterialParameterCollection>(GetTransientPackage(), NAME_None, RF_Transient));
	FCollectionScalarParameter& WindSpeed = Weather->ScalarParameters.AddDefaulted_GetRef();
	WindSpeed.ParameterName = TEXT("WindSpeed");
	WindSpeed.DefaultValue = 2.0f;
	FCollectionVectorParameter& Sky = Weather->VectorParameters.AddDefaulted_GetRef();
	Sky.ParameterName = TEXT("Sky");

	TStrongObjectPtr<URuntimeVirtualTexture> VirtualTexture(NewObject<URuntimeVirtualTexture>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UToonProfile> ToonProfile(NewObject<UToonProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UStaticSparseVolumeTexture> Volume(NewObject<UStaticSparseVolumeTexture>(GetTransientPackage(), NAME_None, RF_Transient));

	FUMSLMaterial M;
	UMaterialExpressionUMSL* UMSL = M.UMSL;
	auto Add = [UMSL](const TCHAR* Name, EType Type, UObject* Value)
	{
		UMSL->Parameters.Add_GetRef(MakeParameter(Name, Type)).ObjectValue = Value;
	};
	Add(TEXT("Decals"), EType::TextureCollection, Collection.Get());
	Add(TEXT("Weather"), EType::ParameterCollection, Weather.Get());
	Add(TEXT("Landscape"), EType::RuntimeVirtualTexture, VirtualTexture.Get());
	Add(TEXT("Profile"), EType::ToonProfile, ToonProfile.Get());
	Add(TEXT("Smoke"), EType::SparseVolumeTexture, Volume.Get());
	Add(TEXT("Color"), EType::Float3, nullptr);

	// The textures of a collection are read by index, as Texture2Ds or converted to another type of texture.
	M.Test(*this, TEXT("The code reads a texture of a collection"), TEXT("auto T = Decals[0];\nout = T.Sample(UE::TexCoord(0)).rgb * float(Decals.Count);"));
	M.Test(*this, TEXT("A texture of a collection converts to another type"), TEXT("TextureCube Cube = Decals[1];\nout = Cube.Sample(float3(0.0, 0.0, 1.0)).rgb + TextureCube(Decals[0]).Sample(float3(1.0, 0.0, 0.0)).rgb;"));
	M.Test(*this, TEXT("Only collections can be indexed"), TEXT("out = Color[0];"), TEXT("A value of type 'float3' can't be indexed."));
	M.Test(*this, TEXT("A collection only has a count"), TEXT("out = float(Decals.Size);"), TEXT("has no member 'Size'"));
	M.Test(*this, TEXT("A texture of a collection only converts to a type of texture of collections"), TEXT("out = TextureExternal(Decals[0]).Sample(UE::TexCoord(0)).rgb;"), TEXT("Texture collections hold no 'TextureExternal'"));
	M.Test(*this, TEXT("A texture of a collection samples with a shared sampler"), TEXT("out = Decals[0].Sample(UE::TexCoord(0), UE::ESamplerSource::Clamp).rgb;"));
	if (M.Test(*this, TEXT("A texture of a collection has the size the collection reads"), TEXT("out = float3(Decals[0].Size, Decals[0].TexelSize.y);")))
	{
		UTEST_TRUE(TEXT("The size is read from the collection"), M.HLSL.Contains(TEXT("TextureSizeFromCollection_Texture2D")));
	}
	M.Test(*this, TEXT("A texture of a collection has no sampler of its own"), TEXT("out = Decals[0].Sample(UE::TexCoord(0), UE::ESamplerSource::FromAsset).rgb;"), TEXT("have no per-asset sampler companion"));

	// The parameters of a parameter collection are read by name: scalars as floats, vectors as float4s.
	if (M.Test(*this, TEXT("The code reads the parameters of a collection"), TEXT("out = Weather.WindSpeed * Weather.Sky.rgb;")))
	{
		UTEST_TRUE(TEXT("The parameters are read from the collection"), M.HLSL.Contains(TEXT("MaterialCollection")));
	}
	M.Test(*this, TEXT("A missing parameter of a collection is an error"), TEXT("out = Weather.Rain;"), TEXT("has no parameter 'Rain'."));

	// A runtime virtual texture is sampled at a UV, a world position or the position of the pixel, into a struct of the
	// values it holds.
	M.Test(*this, TEXT("The code samples a runtime virtual texture"), TEXT("auto S = Landscape.Sample(UE::TexCoord(0));\nout = S.BaseColor * S.Roughness + Landscape.SampleWorld().Normal + Landscape.SampleWorldLevel(UE::Position(), 2.0).BaseColor + Landscape.SampleLevel(UE::TexCoord(0), 1.0).BaseColor;"));
	M.Test(*this, TEXT("A runtime virtual texture has sampling methods only"), TEXT("out = Landscape.Gather(UE::TexCoord(0)).BaseColor;"),
		TEXT("'Landscape' (of type UE::FRuntimeVirtualTexture) has no member 'Gather' (expected Sample, SampleLevel, SampleBias, SampleGrad, SampleWorld, SampleWorldLevel, SampleWorldBias, SampleWorldGrad)."));
	M.Test(*this, TEXT("A runtime virtual texture has no members"), TEXT("out = Landscape.BaseColor;"), TEXT("'Landscape' (of type UE::FRuntimeVirtualTexture) has no member 'BaseColor'"));

	// A sparse volume texture is sampled at a UVW, by default the one of the pixel in the local bounds of the object, into
	// a struct of its two sets of attributes.
	if (M.Test(*this, TEXT("The code samples a sparse volume texture"), TEXT("out = Smoke.Sample().AttributesA.rgb + Smoke.SampleLevel(float3(0.5), 1.0).AttributesB.rgb;")))
	{
		UTEST_TRUE(TEXT("The default UVW is in the local bounds of the object"), M.HLSL.Contains(TEXT("LocalObjectBoundsMin")) || M.HLSL.Contains(TEXT("ObjectLocalBoundsMin")));
	}
	M.Test(*this, TEXT("A sparse volume texture samples with a sampler source"), TEXT("out = Smoke.Sample(UE::ObjectLocalBoundsUVW, UE::ESamplerSource::Clamp).AttributesA.rgb;"));
	M.Test(*this, TEXT("Only Sample defaults the UVW"), TEXT("out = Smoke.SampleLevel(1.0).AttributesA.rgb;"), TEXT("'SampleLevel' takes 2 to 3 argument(s), got 1"));

	// A material cache tag samples the cache of the shaded primitive, or of a field, into a struct of the values the tag
	// holds, here the default ones.
	{
		FMaterialExpressionUMSLMaterialCacheTag& Surface = UMSL->MaterialCacheTags.AddDefaulted_GetRef();
		Surface.Name = TEXT("Surface");
		Add(TEXT("Egg"), EType::MaterialCacheField, nullptr);

		M.Test(*this, TEXT("The code samples a material cache"), TEXT("auto S = Surface.Sample(UE::TexCoord(0));\nout = S.BaseColor * S.Roughness + Surface.SampleWorldLevel(UE::Position(), 1.0, Egg).Normal + Surface.SampleWorld(UE::Position(), Egg).BaseColor + Surface.SampleWorld().BaseColor + Surface.SampleLevel(UE::TexCoord(0), 1.0, Egg).BaseColor;"));
		M.Test(*this, TEXT("A sample has the values of the tag only"), TEXT("out = Surface.Sample(UE::TexCoord(0)).Color;"), TEXT("has no member 'Color'"));
		M.Test(*this, TEXT("A field is a UE::FMaterialCacheField"), TEXT("UE::FMaterialCacheField Field = Egg;\nout = Surface.SampleWorld(UE::Position(), Field).BaseColor;"));
		M.Test(*this, TEXT("A field has no members"), TEXT("out = Egg.Foo;"), TEXT("'Egg' (of type UE::FMaterialCacheField) has no member 'Foo'"));
		M.Test(*this, TEXT("The field follows the position"), TEXT("out = Surface.SampleWorldLevel(Egg, 1.0).BaseColor;"), TEXT("Cannot construct a"));

		// The other sources: a primitive by ID, a tag offset and the global field grid; and the options of a sample at a position.
		M.Test(*this, TEXT("The code samples the other sources of material caches"), TEXT("const UE::FMaterialCacheOptions Analytic = { .AnalyticField = true };\n")
			TEXT("out = Surface.Sample(UE::TexCoord(0), UE::CachePrimitive(3)).BaseColor + Surface.SampleLevel(UE::TexCoord(0), 1.0, UE::CacheTagOffset(7)).BaseColor\n")
			TEXT("    + Surface.SampleWorld(UE::Position(), UE::CacheGlobalField, { .SurfaceDistanceFallback = 512.0 }).BaseColor + Surface.SampleWorld(UE::Position(), Egg, Analytic).BaseColor;"));
		M.Test(*this, TEXT("The global field grid is sampled at a position"), TEXT("out = Surface.Sample(UE::TexCoord(0), UE::CacheGlobalField).BaseColor;"), TEXT("The global field grid resolves a field from a position"));
		M.Test(*this, TEXT("A source is a field or a material cache source"), TEXT("out = Surface.Sample(UE::TexCoord(0), 1.0).BaseColor;"), TEXT("The source of a material cache sample must be a field or a constant FMaterialCacheSource"));

		UTEST_FALSE(TEXT("A parameter can't be named like a tag"), UMSL->ValidateParameter(MakeParameter(TEXT("Surface"), EType::Float)).IsEmpty());
		FMaterialExpressionUMSLMaterialCacheTag Renamed = Surface;
		Renamed.Name = TEXT("Egg");
		UTEST_FALSE(TEXT("A tag can't be named like a parameter"), UMSL->ValidateMaterialCacheTag(Renamed, 0).IsEmpty());
		UTEST_TRUE(TEXT("A tag replaces the one of the same name"), UMSL->ValidateMaterialCacheTag(Surface, 0).IsEmpty());
		UMSL->MaterialCacheTags.Reset();
	}

	// A toon profile parameter is the ID of its profile, which the expression registers for the material.
	{
		FSubstrateMaterialInfo Info;
		UMSL->GatherSubstrateMaterialInfo(Info, 0);
		UTEST_TRUE(TEXT("The profile of a toon profile parameter is registered"), Info.CountToonProfiles() == 1 && Info.GetToonProfile(0)->ToonProfile == ToonProfile.Get() && Info.GetToonProfile(0)->ParameterName == TEXT("Profile"));
	}

	return true;
}

// The UMSL expression in a material reads the primitives of the shader stages and spaces: transforms between spaces,
// Interpolate(), StageSwitch and the positions in every mode.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLExpressionPrimitivesTest,
	"System.Engine.Materials.UMSL.ExpressionPrimitives",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLExpressionPrimitivesTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	FUMSLMaterial M;
	UMaterial* Material = M.Material.Get();
	UMaterialExpressionUMSL* UMSL = M.UMSL;

	// A derivative of a value computed from a texture sample is taken before a loop that may exit early, where derivatives
	// are undefined (see the LoopPlacement test for where the sample is evaluated).
	UMSL->Parameters.Add_GetRef(MakeParameter(TEXT("Noise"), EMaterialExpressionUMSLParameterType::Texture2D)).ObjectValue = GEngine->DefaultTexture;
	M.Test(*this, TEXT("A derivative of a sample is taken before a loop that may exit early"), TEXT("float2 UV = UE::TexCoord(0) + Noise.Sample().rg; float2 D = ddx(UV); float S = 0.0;\n")
		TEXT("for (int i : 4) { if (S > 0.5) break; S += Noise.SampleGrad(UV, D, D).r; }\n")
		TEXT("out = float3(S);"));
	UMSL->Parameters.Reset();

	// Vectors and positions transform between spaces; the extra arguments of a position default to those of the
	// Transform Position expression.
	M.Test(*this, TEXT("The code transforms vectors and positions"), TEXT("float3 V = UE::TransformVector(float3(1.0, 0.0, 0.0), UE::ESpace::Tangent, UE::ESpace::World) + UE::TransformVector(1.0, UE::ESpace::Tangent, UE::ESpace::View) + UE::TransformVector(UE::CameraVectorWS, UE::ESpace::World, UE::ESpace::Instance);\n")
		TEXT("float3 P = UE::TransformPosition(UE::Position(UE::ESpace::Local), UE::ESpace::Local, UE::ESpace::CameraRelativeWorld) + UE::TransformPosition(UE::Position(UE::ESpace::CameraRelativeWorld), UE::ESpace::CameraRelativeWorld, UE::ESpace::PeriodicWorld, 64.0);\n")
		TEXT("P += UE::TransformPosition(UE::Position(UE::ESpace::CameraRelativeWorld), UE::ESpace::CameraRelativeWorld, UE::ESpace::FirstPerson) + float3(UE::TransformPosition(UE::Position(UE::ESpace::Instance), UE::ESpace::Instance, UE::ESpace::World));\n")
		TEXT("out = V + P;"));

	// Interpolate() evaluates a value in the vertex stage and interpolates it to the pixel stage; StageSwitch picks the
	// value of each stage.
	M.Test(*this, TEXT("The code interpolates values and switches on the stage"), TEXT("float3 Interpolated = UE::Interpolate(UE::Position(UE::ESpace::Local)) + UE::Interpolate(float3(UE::TexCoord(0), 1.0));\nout = UE::StageSwitch(float3(0.0), Interpolated) + UE::StageSwitch(1, 0.5);"));

	// The positions in every mode.
	M.Test(*this, TEXT("The code reads the positions in every mode"), TEXT("float3 P = float3(UE::Position(UE::ESpace::World, false)) + UE::Position(UE::ESpace::CameraRelativeWorld) + UE::Position(UE::ESpace::CameraRelativeWorld, false) + UE::Position(UE::ESpace::Local, false);\n")
		TEXT("out = P + UE::Position(UE::ESpace::Instance) + UE::Position(UE::ESpace::Instance, false) + UE::ActorPosition(UE::ESpace::CameraRelativeWorld) + UE::ObjectPosition(UE::ESpace::CameraRelativeWorld);"));

	// The fade of a primitive culled by distance, and the value of the previous frame.
	M.Test(*this, TEXT("The code reads the distance cull fade and what the shader computes"), TEXT("float3 P = UE::IsPreviousFrame ? UE::Position(UE::ESpace::Local) * 0.5 : UE::Position(UE::ESpace::Local);\n")
		TEXT("if (UE::IsRayTracingQuality) P *= 2.0;\n")
		TEXT("static if (UE::IsRayTracingSupported) P += float3(1.0);\n")
		TEXT("float S = UE::IsPathTracingQuality ? 1.0 : 0.0;\n")
		TEXT("if (UE::PathTracingRayType == UE::EPathTracingRay::Shadow) S = 2.0;\n")
		TEXT("out = P * UE::DistanceCullFade + S;"));

	// The constants of the platform and of the compilation select code with static if.
	M.Test(*this, TEXT("The code branches on the constants of the platform"), TEXT("float R = 0.0;\n")
		TEXT("static if (UE::FeatureLevel == UE::EFeatureLevel::ES3_1 || UE::ShadingPath == UE::EShadingPath::Mobile) R = 1.0; else R = 2.0;\n")
		TEXT("static if (UE::IsDistanceFieldsEnabled && UE::IsVirtualTexturingEnabled && UE::MaxSamplers >= 16) R += 1.0;\n")
		TEXT("static if (UE::BindlessConfiguration != UE::EBindlessConfiguration::Disabled || UE::IsMaterialExport || UE::IsLightmassExport) R += 4.0;\n")
		TEXT("static if (UE::HasShaderPlatformInfo(UE::EShaderPlatformInfo::IsPC) && !UE::HasShaderPlatformInfo(UE::EShaderPlatformInfo::IsMobile)) R += 8.0;\n")
		TEXT("out = float3(R);"));

	// The dynamic parameters of particles and the global distance field.
	if (M.Test(*this, TEXT("The code reads dynamic parameters and the distance field"), TEXT("float4 P = UE::DynamicParameter(0) + UE::DynamicParameter(3, float4(0, 0, 0, 1));\n")
		TEXT("float D = UE::DistanceToNearestSurface() + UE::DistanceFieldGradient(UE::Position() + float3(0, 0, 10)).z;\n")
		TEXT("out = P.xyz * D * UE::DistanceFieldApproxAO() * UE::DistanceFieldApproxAO(UE::Position(), float3(0, 0, 1), 10.0, 100.0, 3, 2.0);")))
	{
		UTEST_TRUE(TEXT("The dynamic parameters are read with their defaults"), M.HLSL.Contains(TEXT("GetDynamicParameter(Parameters.Particle, MaterialFloat4(0")) && M.HLSL.Contains(TEXT("), 3)")));
		UTEST_TRUE(TEXT("The distance field is read"), M.HLSL.Contains(TEXT("GetDistanceToNearestSurfaceGlobal")) && M.HLSL.Contains(TEXT("GetDistanceFieldGradientGlobal")) && M.HLSL.Contains(TEXT("CalculateDistanceFieldApproxAO")));
	}
	M.Test(*this, TEXT("A dynamic parameter is from 0 to 3"), TEXT("out = float3(UE::DynamicParameter(4).x);"), TEXT("The index of a dynamic parameter is from 0 to 3, got 4."));

	// The low discrepancy sequences, color spaces, post process flags, AR passthrough and physics fields.
	if (M.Test(*this, TEXT("The code reads sequences, colors, flags and physics fields"), TEXT("float2 S = UE::Sobol(UE::TexCoord(0) * 8.0, 3, float2(0.1, 0.2)) + UE::TemporalSobol(1);\n")
		TEXT("float3 C = UE::SRGBColorToWorkingColorSpace(float3(S, 1.0)) + UE::SRGBColorToWorkingColorSpace(float4(1, 0, 0, 0.5)).rgb;\n")
		TEXT("float F = UE::PostVolumeUserFlagTest(2) + UE::MapARPassthroughCameraUV(S).x;\n")
		TEXT("float3 P = UE::SamplePhysicsField(UE::EPhysicsField::LinearVelocity) + UE::EvalPhysicsField(UE::EPhysicsField::Kill, UE::Position()) + float(UE::SamplePhysicsField(UE::EPhysicsField::DynamicState));\n")
		TEXT("out = C * F + P;")))
	{
		UTEST_TRUE(TEXT("The sequences, flags and AR passthrough are read"), M.HLSL.Contains(TEXT("SobolIndex(SobolPixel(uint2(Parameters.SvPosition.xy))")) && M.HLSL.Contains(TEXT("PostVolumeUserFlagTest(")) && M.HLSL.Contains(TEXT("XRPassthroughCameraUVs")));
		UTEST_TRUE(TEXT("The physics fields are sampled and evaluated by target type"), M.HLSL.Contains(TEXT("MatPhysicsField_SamplePhysicsVectorField")) && M.HLSL.Contains(TEXT("MatPhysicsField_EvalPhysicsScalarField")) && M.HLSL.Contains(TEXT("MatPhysicsField_SamplePhysicsIntegerField")));
	}
	M.Test(*this, TEXT("A flag has a non-negative bit"), TEXT("out = float3(UE::PostVolumeUserFlagTest(-1));"), TEXT("Invalid constant bit index provided."));

	// Hair, SpeedTree in the vertex stage, and shading models.
	if (M.Test(*this, TEXT("The code reads hair, SpeedTree and shading models"), TEXT("UE::FHairAttributes H = UE::HairAttributes(true);\n")
		TEXT("float3 C = H.BaseColor * H.Roughness + H.Tangent + UE::HairColor(0.3) + UE::HairColor(0.5, 0.2, float3(1, 0, 0));\n")
		TEXT("C += UE::Interpolate(UE::SpeedTree(UE::ESpeedTreeGeometry::Leaf, UE::ESpeedTreeWind::Best, UE::ESpeedTreeLOD::Smooth, 0.5, float3(0, 0, 1)));\n")
		TEXT("out = C * float(UE::ShadingModel(UE::EShadingModel::ClearCoat));")))
	{
		UTEST_TRUE(TEXT("Hair and SpeedTree are read"), M.HLSL.Contains(TEXT("MaterialExpressionGetHairBaseColor")) && M.HLSL.Contains(TEXT("MaterialExpressionGetHairColorFromMelanin")) && M.HLSL.Contains(TEXT("SpeedTreeVertexOffset")));
	}

	// Noise takes its options as a struct, initialized by name; a vector noise per function returns its type.
	if (M.Test(*this, TEXT("The code computes noises"), TEXT("float N = UE::Noise() + UE::Noise(UE::Position(), { .Function = UE::ENoiseFunction::Voronoi, .Levels = 4, .OutputMin = 0.0 });\n")
		TEXT("const UE::FNoiseOptions Tiled = { .Tiling = true, .RepeatSize = 64.0 };\n")
		TEXT("N += UE::Noise(UE::Position(), Tiled, 0.1) + UE::Noise(UE::Position(), UE::FNoiseOptions{ .Turbulence = false });\n")
		TEXT("float3 V = UE::CellNoise() + UE::PerlinNoise3D() + UE::PerlinCurlNoise() + UE::PerlinGradientNoise().xyz + UE::VoronoiNoise(UE::Position(), 2, true, 100.0).w;\n")
		TEXT("out = V * N;")))
	{
		UTEST_TRUE(TEXT("The noises are computed"), M.HLSL.Contains(TEXT("MaterialExpressionNoise(")) && M.HLSL.Contains(TEXT("MaterialExpressionVectorNoise(")));
	}

	// The scene textures, at the UV of the pixel or at another one, in the materials that can read them.
	M.Test(*this, TEXT("An opaque material reads no scene texture"), TEXT("out = UE::SceneTexture(UE::ESceneTexture::CustomDepth).Sample().rgb;"), TEXT("SceneTexture expressions cannot be used in opaque materials"));
	Material->BlendMode = BLEND_Translucent;
	M.Test(*this, TEXT("A translucent material reads the scene"), TEXT("float4 C = UE::SceneColor() + UE::SceneColor(float2(0.01, 0.0), UE::ESceneUV::OffsetFraction);\n")
		TEXT("float D = UE::SceneDepth() + UE::SceneDepth(float2(0.5, 0.5)) + UE::SceneTexture(UE::ESceneTexture::CustomDepth).Sample(float2(0.25, 0.75), true).r;\n")
		TEXT("UE::FSceneTexture T = UE::SceneTexture(UE::ESceneTexture::CustomDepth);\n")
		TEXT("float2 S = T.Size * T.TexelSize;\n")
		TEXT("out = C.rgb * D * S.x;"));
	UTEST_TRUE(TEXT("The scene is read"), M.HLSL.Contains(TEXT("DecodeSceneColorAndAlpharForMaterialNode")) && M.HLSL.Contains(TEXT("CalcSceneDepth")) && M.HLSL.Contains(TEXT("SceneTextureLookup")) && M.HLSL.Contains(TEXT("CalcScreenUVFromOffsetFraction")) && M.HLSL.Contains(TEXT("GetSceneTextureViewSize")));
	Material->BlendMode = BLEND_Masked;
	if (M.Test(*this, TEXT("A masked material reads the decal buffers"), TEXT("out = UE::DBufferTexture(UE::EDBufferTexture::A).rgb + UE::DBufferTexture(UE::EDBufferTexture::C, UE::TexCoord(0)).rgb;")))
	{
		UTEST_TRUE(TEXT("The decal buffers are read"), M.HLSL.Contains(TEXT("MaterialExpressionDBufferTextureLookup")));
	}
	Material->BlendMode = BLEND_Opaque;

	// The user scene textures, named by a string, are objects like the scene textures. A string is a value of the string
	// type: a local, a constant, an argument of a function the code declares, and the value one returns.
	Material->MaterialDomain = MD_PostProcess;
	M.Test(*this, TEXT("A post process material reads a user scene texture"), TEXT("UE::FSceneTexture B = UE::UserSceneTexture(\"Blurred\");\nout = B.Sample(UE::TexCoord(0)).rgb + B.Sample().rgb * B.Size.x;"));
	UTEST_TRUE(TEXT("The user scene texture is read"), M.HLSL.Contains(TEXT("SceneTextureLookup")) && M.HLSL.Contains(TEXT("GetSceneTextureViewSize")));
	M.Test(*this, TEXT("The code passes a string through a constant and functions"), TEXT("const string Blurred = \"Blu\\\"rred\";\n")
		TEXT("UE::FSceneTexture Read(const string Name) { return UE::UserSceneTexture(Name); }\n")
		TEXT("string Sharp() { return \"Sharp\"; }\n")
		TEXT("out = Read(Blurred).Sample().rgb + Read(Sharp()).Sample().rgb;"));

	// A string chosen while the shader runs is no constant: the branch or the select choosing it reports that it is of a
	// string, whoever reads it.
	for (const TCHAR* Code : {
		TEXT("const string Name = UE::TexCoord(0).x > 0.5 ? \"A\" : \"B\"; out = UE::UserSceneTexture(Name).Sample().rgb;"),
		TEXT("out = UE::UserSceneTexture(select(UE::TexCoord(0).x > 0.5, \"A\", \"B\")).Sample().rgb;"),
		TEXT("string Pick(float X) { return X > 0.5 ? \"A\" : \"B\"; } out = UE::UserSceneTexture(Pick(UE::TexCoord(0).x)).Sample().rgb;"),
		TEXT("out = select(UE::TexCoord(0).x > 0.5, \"A\", \"B\");") })
	{
		M.Test(*this, *FString::Printf(TEXT("A string chosen while the shader runs is an error about the string (%s)"), Code), Code, TEXT("'string'"));
	}
	Material->MaterialDomain = MD_Surface;

	// String literals: escapes, and they are only the arguments of string parameters, which are constants.
	M.Test(*this, TEXT("A user scene texture has a name"), TEXT("out = UE::UserSceneTexture(\"\").Sample().rgb;"), TEXT("A user scene texture has a name"));
	M.Test(*this, TEXT("A string local is a constant"), TEXT("string Name = \"Blurred\"; out = UE::UserSceneTexture(Name).Sample().rgb;"), TEXT("A string is constant: write 'const string'."));
	M.Test(*this, TEXT("A string parameter is a constant"), TEXT("UE::FSceneTexture Read(string Name) { return UE::UserSceneTexture(Name); } out = Read(\"Blurred\").Sample().rgb;"), TEXT("A string is constant: write 'const string'."));
	M.Test(*this, TEXT("A string is no value of an output"), TEXT("out = \"Blurred\";"), TEXT("from a 'string'"));
	M.Test(*this, TEXT("A string is closed"), TEXT("out = UE::UserSceneTexture(\"Blurred).Sample().rgb;"), TEXT("closing"));
	M.Test(*this, TEXT("A string has known escapes"), TEXT("out = UE::UserSceneTexture(\"Blu\\qrred\").Sample().rgb;"), TEXT("escape"));
	M.Test(*this, TEXT("A string isn't a value"), TEXT("out = float3(\"Blurred\");"), TEXT("string"));
	M.Test(*this, TEXT("A string is no enum"), TEXT("out = UE::SceneTexture(\"Blurred\").Sample().rgb;"), TEXT("is a value of the enum 'UE::ESceneTexture'"));
	M.Test(*this, TEXT("A string parameter takes a string"), TEXT("float X = 1.0; out = UE::UserSceneTexture(X).Sample().rgb;"), TEXT("Cannot construct a 'string' from a 'float'"));
	M.Test(*this, TEXT("A string isn't a number"), TEXT("out = float3(1.0) + \"Blurred\";"), TEXT("string"));
	M.Test(*this, TEXT("A string doesn't convert to a number"), TEXT("float3 C = \"Blurred\"; out = C;"), TEXT("Cannot construct a 'float3' from a 'string'"));
	M.Test(*this, TEXT("A string has no members"), TEXT("const string Name = \"Blurred\"; out = Name.x;"), TEXT("has no member 'x'"));

	// What the code uses, from its tokens, without translating it: the material attributes it assigns, named as the members
	// it assigns, and the builtins it names, resolved by the symbols of the language. Names match exactly.
	{
		const TArray<FMaterialAggregateAttribute>& Attributes = MaterialAttributesAggregate::Get()->Attributes;
		auto Assigns = [&Attributes](const FUMSLCodeUsage& Usage, const TCHAR* AttributeName)
		{
			return Usage.AssignedMaterialAttributes.ContainsByPredicate([&Attributes, AttributeName](int32 Index) { return Attributes[Index].Name == AttributeName; });
		};

		FUMSLCodeUsage Usage = GetUMSLCodeUsage(
			TEXT("FMaterialAttributes M; M.BaseColor = C; M.Normal.xy += D; FMaterialAttributes N = { .Roughness = 0.5, .Specular = 0.1 };\n")
			TEXT("M.Layer.Metallic++; ++M.Opacity; M.EmissiveColor *= 2.0; out = M;"));
		UTEST_TRUE(TEXT("The attributes the code assigns are assigned"), Assigns(Usage, TEXT("BaseColor")) && Assigns(Usage, TEXT("Normal")) && Assigns(Usage, TEXT("Roughness"))
			&& Assigns(Usage, TEXT("Specular")) && Assigns(Usage, TEXT("Metallic")) && Assigns(Usage, TEXT("Opacity")) && Assigns(Usage, TEXT("EmissiveColor")));
		UTEST_EQUAL(TEXT("Only the attributes the code assigns are"), Usage.AssignedMaterialAttributes.Num(), 7);

		// A local or an input named like an attribute, an attribute the code reads or compares, one of another case, and
		// the ones comments and strings spell, aren't assigned.
		Usage = GetUMSLCodeUsage(
			TEXT("float3 normal = M.Normal; float displacement = Ground.Displacement; float3 WorldPositionOffset = float3(0.0);\n")
			TEXT("float PixelDepthOffset = X.Roughness == 1.0 ? 1.0 : 0.0; M.basecolor = normal; // M.Anisotropy = 1.0;\n")
			TEXT("/* M.Tangent = T; */ out = UE::UserSceneTexture(\"M.Specular = 1\").Sample().rgb * M.Opacity;"));
		UTEST_EQUAL(TEXT("The attributes the code doesn't assign aren't assigned"), Usage.AssignedMaterialAttributes.Num(), 0);

		Usage = GetUMSLCodeUsage(TEXT("M.BaseColor = 1.0; @ M.Roughness = 1.0;"));
		UTEST_TRUE(TEXT("Code with a lexical error is read up to it"), Assigns(Usage, TEXT("BaseColor")) && !Assigns(Usage, TEXT("Roughness")));

		Usage = GetUMSLCodeUsage(TEXT("out = UE::SceneColor().rgb * UE::Interpolate(UE::GetPerInstanceRandom) + UE::GetPerInstanceCustomData(0, 0.0) + float3(UE::ActorPosition());"));
		UTEST_TRUE(TEXT("The builtins the code names are used"), Usage.Builtins == (EUMSLBuiltinUsage::SceneColor | EUMSLBuiltinUsage::VertexInterpolator | EUMSLBuiltinUsage::PerInstanceRandom
			| EUMSLBuiltinUsage::PerInstanceCustomData | EUMSLBuiltinUsage::WorldPosition));

		// A local named like a builtin of the engine, a value of an enum named like one, and a builtin reading none of what
		// the material tracks, use nothing.
		Usage = GetUMSLCodeUsage(
			TEXT("float SceneColor = 1.0; float interpolate = SceneColor; float Position = UE::ObjectPosition().x + UE::Fresnel();\n")
			TEXT("out = UE::ESceneTexture::SceneColor == UE::ESceneTexture::SceneDepth ? Position : interpolate;"));
		UTEST_TRUE(TEXT("The builtins the code doesn't name aren't used"), Usage.Builtins == EUMSLBuiltinUsage::None);

		// A builtin an optional argument defaults to is used by the calls that may omit it, methods included.
		UTEST_TRUE(TEXT("A function uses the builtin its argument defaults to"), GetUMSLCodeUsage(TEXT("out = UE::Noise();")).Builtins == EUMSLBuiltinUsage::WorldPosition);
		UTEST_TRUE(TEXT("A method uses the builtin its argument defaults to"), EnumHasAllFlags(GetUMSLCodeUsage(TEXT("out = Landscape.SampleWorld().BaseColor;")).Builtins, EUMSLBuiltinUsage::WorldPosition));
		UTEST_TRUE(TEXT("A sample of a material cache at a world position binds its field automatically"), EnumHasAllFlags(GetUMSLCodeUsage(TEXT("out = Surface.SampleWorld().BaseColor;")).Builtins, EUMSLBuiltinUsage::MaterialCacheAutoField));
		UTEST_TRUE(TEXT("A method reading none uses nothing"), GetUMSLCodeUsage(TEXT("out = Landscape.Sample(UV).BaseColor;")).Builtins == EUMSLBuiltinUsage::None);
	}

	// The cached expression data counts what the code uses, like the expressions of a graph doing the same: the material
	// attributes it sets and the builtins it reads. The shaders of the material are laid out from it before translation.
	{
		UMSL->Code = TEXT("FMaterialAttributes M; M.WorldPositionOffset = float3(0, 0, 1); M.BaseColor = UE::Interpolate(float3(UE::GetPerInstanceRandom)); out = M;");
		Material->UpdateCachedExpressionData();
		{
			const FMaterialCachedExpressionData& Cached = Material->GetCachedExpressionData();
			UTEST_TRUE(TEXT("The material attributes the code assigns are connected"), Cached.IsPropertyConnected(MP_WorldPositionOffset) && Cached.IsPropertyConnected(MP_BaseColor));
			UTEST_FALSE(TEXT("The material attributes the code doesn't assign aren't"), Cached.IsPropertyConnected(MP_PixelDepthOffset) || Cached.IsPropertyConnected(MP_Anisotropy));
			UTEST_TRUE(TEXT("The builtins the code names count like their expressions"), Cached.bHasVertexInterpolator && Cached.bHasPerInstanceRandom);
			UTEST_FALSE(TEXT("The builtins the code doesn't name don't"), Cached.bHasPerInstanceCustomData || Cached.bHasSceneColor);
		}

		// Locals named like material attributes, and attributes the code only reads, turn nothing on.
		UMSL->Code = TEXT("float3 normal = float3(0, 0, 1); float displacement = 0.5; float PixelDepthOffset = 1.0; FMaterialAttributes M;\n")
			TEXT("M.BaseColor = normal * displacement * PixelDepthOffset * M.Displacement * M.Normal; out = M;");
		Material->UpdateCachedExpressionData();
		{
			const FMaterialCachedExpressionData& Cached = Material->GetCachedExpressionData();
			UTEST_TRUE(TEXT("The material attribute the code assigns is connected"), Cached.IsPropertyConnected(MP_BaseColor));
			UTEST_FALSE(TEXT("A local named like a material attribute, or an attribute only read, isn't connected"),
				Cached.IsPropertyConnected(MP_Normal) || Cached.IsPropertyConnected(MP_Displacement) || Cached.IsPropertyConnected(MP_PixelDepthOffset));
		}
	}

	return true;
}

// Where the code of a loop is evaluated: what doesn't depend on its iterations is evaluated once, before it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialUMSLLoopPlacementTest,
	"System.Engine.Materials.UMSL.LoopPlacement",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialUMSLLoopPlacementTest::RunTest(const FString& Parameters)
{
	using namespace UMSLTests;

	// A texture sample taken before a loop, and the derivative of a value computed from it, are evaluated before the loop,
	// though only its body reads them and it may exit early; the sample the body takes at each iteration stays in it.
	for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Standard, EMaterialTranslatorProfile::Compatibility })
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(Profile);
		FTranslation Translation;
		Translate(*Material,
			TEXT("float2 UV = float2(X, Y) + Tex.Sample(float2(X, Y)).rg; float2 D = ddx(UV); float S = 0.0;\n")
			TEXT("for (int i : 4) { if (S > 0.5) break; S += Tex.SampleGrad(UV + float(i), D, D).r; }\n")
			TEXT("out = S;"), FTestHost{}, Translation);
		UTEST_TRUE(*FString::Printf(TEXT("[%s] The loop translates (%s)"), GetProfileName(Profile), *FString::Join(Translation.Errors, TEXT(" | "))), Translation.Succeeded());

		// The blocks of an entry point nest from its root block, of level zero: the body of a loop is within it.
		int32 NumReadsBeforeTheLoop = 0;
		int32 NumReadsInTheLoop = 0;
		for (const MIR::FValue* Value : Translation.Module.GetValues())
		{
			const MIR::FTextureRead* Read = Value->As<MIR::FTextureRead>();
			const MIR::FBlock* Block = Read && Read->Linkage.IsValidIndex(Translation.EntryPointIndex) ? Read->GetBlock(Translation.EntryPointIndex) : nullptr;
			if (!Block)
			{
				continue;
			}
			++(Block->Level == 0 ? NumReadsBeforeTheLoop : NumReadsInTheLoop);
		}
		UTEST_EQUAL(*FString::Printf(TEXT("[%s] The sample taken before the loop is evaluated before it"), GetProfileName(Profile)), NumReadsBeforeTheLoop, 1);
		UTEST_EQUAL(*FString::Printf(TEXT("[%s] The sample of each iteration is evaluated in the loop"), GetProfileName(Profile)), NumReadsInTheLoop, 1);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
