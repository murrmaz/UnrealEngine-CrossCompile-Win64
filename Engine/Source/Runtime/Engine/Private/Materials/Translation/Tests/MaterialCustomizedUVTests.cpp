// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "UObject/StrongObjectPtr.h"

// A CustomizedUV root output starts dead and is marked live by the TexCoord extern only when the pixel or compute stage
// reads the matching texture coordinate, which is then interpolated in the vertex interpolator page of the same index.
// These tests check which CustomizedUV outputs end up evaluated in the vertex stage, that only those are written in the
// generated HLSL, and that custom vertex interpolators stay out of the pages of the interpolated texture coordinates.
namespace MaterialCustomizedUVTests
{
	using namespace UE::MaterialTranslationTests;

	static TStrongObjectPtr<UMaterial> CreateTestMaterial(int32 NumCustomizedUVs)
	{
		TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		Material->NumCustomizedUVs = NumCustomizedUVs;
		return Material;
	}

	// Connects a constant to the CustomizedUV with the given index.
	static void CustomizeUV(UMaterial& Material, int32 Index, float U, float V)
	{
		UMaterialExpressionConstant2Vector* Constant = AddExpression<UMaterialExpressionConstant2Vector>(Material);
		Constant->R = U;
		Constant->G = V;
		Material.GetEditorOnlyData()->CustomizedUVs[Index].Connect(0, Constant);
	}

	// Returns the first component of the texture coordinate with the given index, a scalar any material input accepts.
	static UMaterialExpression* ReadTexCoord(UMaterial& Material, int32 Index)
	{
		UMaterialExpressionTextureCoordinate* TexCoord = AddExpression<UMaterialExpressionTextureCoordinate>(Material);
		TexCoord->CoordinateIndex = Index;

		UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(Material);
		Mask->R = true;
		Mask->Input.Connect(0, TexCoord);
		return Mask;
	}

	struct FResult
	{
		TArray<FString> Errors;

		// Bit i is set if the CustomizedUV with index i is an output of the vertex stage entry point.
		uint32 LiveCustomizedUVsMask = 0;

		// Where the first component of each live custom vertex interpolator is allocated.
		TArray<MIR::FSetVertexInterpolator::FComponentAllocation> VertexInterpolatorAllocations;

		// The generated HLSL, concatenated and by material template parameter.
		FString HLSL;
		TMap<FString, FString> ShaderParameters;

		// Returns the template parameter Name, empty if it was not generated.
		FString GetShaderParameter(const TCHAR* Name) const
		{
			const FString* Parameter = ShaderParameters.Find(Name);
			return Parameter ? *Parameter : FString();
		}
	};

	static FResult Translate(UMaterial& Material)
	{
		FResult Result;
		Material.UpdateCachedExpressionData();

		FTranslation Translation;
		if (!Translation.Translate(Material))
		{
			Result.Errors = MoveTemp(Translation.Errors);
			return Result;
		}

		const MIR::FModule& Module = Translation.Module;
		const int32 VertexStage = FMaterialModuleData::Get(Module).EntryPoints.VertexStage;
		for (const MIR::FInstruction* Output : Module.GetEntryPoint(VertexStage).Outputs)
		{
			const FMaterialOutputInfo* Info = MaterialTranslation::FindOutputInfo(Module, Output);
			if (Info && Info->Property >= MP_CustomizedUVs0 && Info->Property <= MP_LastCustomizedUVs)
			{
				Result.LiveCustomizedUVsMask |= 1u << (Info->Property - MP_CustomizedUVs0);
			}
		}

		// A vertex interpolator write is live when it is an output of its entry point.
		for (const MIR::FValue* Value : Module.GetValues())
		{
			const MIR::FSetVertexInterpolator* SetInterpolator = MIR::As<MIR::FSetVertexInterpolator>(Value);
			if (SetInterpolator && Module.GetEntryPoint(SetInterpolator->EntryPointIndex).Outputs.Contains(SetInterpolator))
			{
				Result.VertexInterpolatorAllocations.Add(SetInterpolator->Analysis_ComponentAllocations[0]);
			}
		}

		Result.HLSL = Translation.TranslateToHLSL();
		Result.ShaderParameters = MoveTemp(Translation.ShaderParameters);

		// Keeps the "not written" checks from passing on empty output.
		if (Result.ShaderParameters.IsEmpty())
		{
			Result.Errors.Add(TEXT("No HLSL was generated"));
		}
		return Result;
	}

	static bool WritesCustomizedUV(const FResult& Result, int32 Index)
	{
		return Result.HLSL.Contains(FString::Printf(TEXT("Parameters.CustomizedUVs[%d] ="), Index), ESearchCase::CaseSensitive);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCustomizedUVLivenessTest,
	"System.Engine.Materials.MIR.CustomizedUVs.Liveness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCustomizedUVLivenessTest::RunTest(const FString& Parameters)
{
	using namespace MaterialCustomizedUVTests;

	// Pixel stage reads go through AmbientOcclusion, active on a lit material with or without Substrate.
	// A pixel stage read of the texture coordinate makes its CustomizedUV live.
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(1);
		CustomizeUV(*Material, 0, 0.25f, 0.75f);
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, ReadTexCoord(*Material, 0));

		const FResult Result = Translate(*Material);
		UTEST_TRUE(*FString::Printf(TEXT("ReadInPixel translates (%s)"), *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
		UTEST_EQUAL(TEXT("ReadInPixel: CustomizedUV0 is live"), Result.LiveCustomizedUVsMask, 1u);
		UTEST_TRUE(TEXT("ReadInPixel: CustomizedUV0 is written"), WritesCustomizedUV(Result, 0));
	}

	// A CustomizedUV no later stage reads stays dead.
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(1);
		CustomizeUV(*Material, 0, 0.25f, 0.75f);
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(*Material);
		Constant->R = 0.5f;
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, Constant);

		const FResult Result = Translate(*Material);
		UTEST_TRUE(*FString::Printf(TEXT("NotRead translates (%s)"), *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
		UTEST_EQUAL(TEXT("NotRead: no CustomizedUV is live"), Result.LiveCustomizedUVsMask, 0u);
		UTEST_FALSE(TEXT("NotRead: CustomizedUV0 is not written"), WritesCustomizedUV(Result, 0));
	}

	// A vertex stage read is the mesh UV, so it does not make the CustomizedUV live.
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(1);
		CustomizeUV(*Material, 0, 0.25f, 0.75f);
		Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, ReadTexCoord(*Material, 0));

		const FResult Result = Translate(*Material);
		UTEST_TRUE(*FString::Printf(TEXT("ReadInVertex translates (%s)"), *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
		UTEST_EQUAL(TEXT("ReadInVertex: no CustomizedUV is live"), Result.LiveCustomizedUVsMask, 0u);
		UTEST_FALSE(TEXT("ReadInVertex: CustomizedUV0 is not written"), WritesCustomizedUV(Result, 0));
	}

	// Only the CustomizedUV whose texture coordinate is read becomes live.
	{
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(2);
		CustomizeUV(*Material, 0, 0.25f, 0.75f);
		CustomizeUV(*Material, 1, 0.5f, 0.125f);
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, ReadTexCoord(*Material, 1));

		const FResult Result = Translate(*Material);
		UTEST_TRUE(*FString::Printf(TEXT("ReadSecond translates (%s)"), *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
		UTEST_EQUAL(TEXT("ReadSecond: only CustomizedUV1 is live"), Result.LiveCustomizedUVsMask, 2u);
		UTEST_FALSE(TEXT("ReadSecond: CustomizedUV0 is not written"), WritesCustomizedUV(Result, 0));
		UTEST_TRUE(TEXT("ReadSecond: CustomizedUV1 is written"), WritesCustomizedUV(Result, 1));
	}

	return true;
}

// One texture coordinate read feeding both a vertex and a pixel attribute. The pixel read makes the CustomizedUV live and
// reads the texture coordinate the vertex stage interpolates it as, while the vertex read stays the mesh UV.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCustomizedUVReadInBothStagesTest,
	"System.Engine.Materials.MIR.CustomizedUVs.ReadInBothStages",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCustomizedUVReadInBothStagesTest::RunTest(const FString& Parameters)
{
	using namespace MaterialCustomizedUVTests;

	TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(1);
	CustomizeUV(*Material, 0, 0.25f, 0.75f);
	UMaterialExpression* TexCoord = ReadTexCoord(*Material, 0);
	Material->GetEditorOnlyData()->WorldPositionOffset.Connect(0, TexCoord);
	Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, TexCoord);

	const FResult Result = Translate(*Material);
	UTEST_TRUE(*FString::Printf(TEXT("The material translates (%s)"), *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
	UTEST_EQUAL(TEXT("CustomizedUV0 is live"), Result.LiveCustomizedUVsMask, 1u);
	UTEST_TRUE(TEXT("CustomizedUV0 is written"), WritesCustomizedUV(Result, 0));

	const FString CustomizedUVs = Result.GetShaderParameter(TEXT("get_material_customized_u_vs"));
	const FString PixelInputs = Result.GetShaderParameter(TEXT("calc_pixel_material_inputs_other_inputs"));
	const FString WorldPositionOffset = Result.GetShaderParameter(TEXT("get_material_world_position_offset_raw"));
	AddInfo(FString::Printf(TEXT("Customized UVs:\n%s\nWorld position offset:\n%s"), *CustomizedUVs, *WorldPositionOffset));
	UTEST_TRUE(TEXT("The vertex stage interpolates CustomizedUV0 as texture coordinate 0"), CustomizedUVs.Contains(TEXT("OutTexCoords[0] = Parameters.CustomizedUVs[0]"), ESearchCase::CaseSensitive));
	UTEST_TRUE(TEXT("The pixel stage reads the interpolated texture coordinate 0"), PixelInputs.Contains(TEXT("Parameters.TexCoords[0]"), ESearchCase::CaseSensitive));
	UTEST_TRUE(TEXT("World position offset reads the mesh texture coordinate 0"), WorldPositionOffset.Contains(TEXT("Parameters.TexCoords[0]"), ESearchCase::CaseSensitive));
	UTEST_FALSE(TEXT("World position offset does not read the CustomizedUV"), WorldPositionOffset.Contains(TEXT("CustomizedUVs"), ESearchCase::CaseSensitive));
	return true;
}

// A pixel stage read of a texture coordinate reserves the vertex interpolator page of the same index, which carries the
// interpolated texture coordinate, so custom vertex interpolators are allocated in other pages.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTexCoordInterpolatorPageReservationTest,
	"System.Engine.Materials.MIR.TexCoords.InterpolatorPageReservation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTexCoordInterpolatorPageReservationTest::RunTest(const FString& Parameters)
{
	using namespace MaterialCustomizedUVTests;

	for (const bool bReadTexCoord0InPixel : { false, true })
	{
		const TCHAR* Variant = bReadTexCoord0InPixel ? TEXT("with a pixel read of texture coordinate 0") : TEXT("without texture coordinate reads");

		// The interpolated value reads texture coordinate 1 in the vertex stage, which reserves nothing.
		TStrongObjectPtr<UMaterial> Material = CreateTestMaterial(0);
		UMaterialExpressionVertexInterpolator* Interpolator = AddExpression<UMaterialExpressionVertexInterpolator>(*Material);
		Interpolator->Input.Connect(0, ReadTexCoord(*Material, 1));
		UMaterialExpression* PixelValue = Interpolator;
		if (bReadTexCoord0InPixel)
		{
			UMaterialExpressionAdd* Add = AddExpression<UMaterialExpressionAdd>(*Material);
			Add->A.Connect(0, Interpolator);
			Add->B.Connect(0, ReadTexCoord(*Material, 0));
			PixelValue = Add;
		}
		Material->GetEditorOnlyData()->AmbientOcclusion.Connect(0, PixelValue);

		const FResult Result = Translate(*Material);
		UTEST_TRUE(*FString::Printf(TEXT("The material translates, %s (%s)"), Variant, *FString::Join(Result.Errors, TEXT(" | "))), Result.Errors.IsEmpty());
		UTEST_EQUAL(*FString::Printf(TEXT("One custom vertex interpolator is live, %s"), Variant), Result.VertexInterpolatorAllocations.Num(), 1);

		const int32 Page = Result.VertexInterpolatorAllocations[0].PageIndex;
		const FString CustomInterpolators = Result.GetShaderParameter(TEXT("get_custom_interpolators"));
		AddInfo(FString::Printf(TEXT("Custom interpolators, %s:\n%s"), Variant, *CustomInterpolators));
		if (bReadTexCoord0InPixel)
		{
			UTEST_NOT_EQUAL(TEXT("The custom interpolator is not allocated in the page of texture coordinate 0"), Page, 0);
			UTEST_FALSE(TEXT("The custom interpolators do not write the page of texture coordinate 0"), CustomInterpolators.Contains(TEXT("OutTexCoords[0]"), ESearchCase::CaseSensitive));
		}
		else
		{
			UTEST_EQUAL(TEXT("Nothing reserved, the custom interpolator is allocated in the first page"), Page, 0);
		}
		UTEST_TRUE(*FString::Printf(TEXT("The custom interpolators write the allocated page, %s"), Variant), CustomInterpolators.Contains(FString::Printf(TEXT("OutTexCoords[%d]"), Page), ESearchCase::CaseSensitive));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
