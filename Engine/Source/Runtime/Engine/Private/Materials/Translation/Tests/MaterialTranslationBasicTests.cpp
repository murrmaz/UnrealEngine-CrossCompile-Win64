// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "MIR/MIRValues.h"
#include "RenderUtils.h"
#include "Textures/TextureSamplerType.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

// BaseColor = float3 constant + vector parameter.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationConstantPlusVectorParameterTest,
	"System.Engine.Materials.Translation.Basic.ConstantPlusVectorParameter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationConstantPlusVectorParameterTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	// The pinned HLSL includes the default Substrate front material, which the translation adds only when Substrate is enabled.
	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

	UMaterialExpressionConstant3Vector* Constant = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	Constant->Constant = FLinearColor(0.25f, 0.5f, 0.75f);

	UMaterialExpressionVectorParameter* Parameter = AddExpression<UMaterialExpressionVectorParameter>(*Material);
	Parameter->ParameterName = TEXT("Tint");
	Parameter->DefaultValue = FLinearColor(0.1f, 0.2f, 0.3f, 1.0f);

	UMaterialExpressionAdd* Add = AddExpression<UMaterialExpressionAdd>(*Material);
	Add->A.Connect(0, Constant);
	Add->B.Connect(0, Parameter); // The RGB output.

	Material->GetEditorOnlyData()->BaseColor.Connect(0, Add);
	Material->UpdateCachedExpressionData();

	FTranslation Translation;
	if (!Translation.TranslateOrError(*this, *Material))
	{
		return false;
	}
	Translation.TranslateToHLSL();

	// The sum is uniform, so it is computed by the preshader and BaseColor reads it from the uniform buffer. The other
	// attributes keep their defaults, EmissiveColor shows the editor selection color and FrontMaterial is the default
	// Substrate data.
	FTranslationTestHarness::TestShaderParameter(*this, Translation, TEXT("calc_pixel_material_inputs_other_inputs"),
		TEXT("PixelMaterialInputs.AmbientOcclusion = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Anisotropy = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.BaseColor = __Material_UB__.PreshaderBuffer[0].xyz;\n")
		TEXT("\tPixelMaterialInputs.CustomData0 = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.CustomData1 = 0.10000000f;\n")
		TEXT("\tPixelMaterialInputs.Displacement = -1.0000000f;\n")
		TEXT("\t\n")
		TEXT("\tfloat3 _0 = __Material_UB__.PreshaderBuffer[1].xyz;\n")
		TEXT("\tfloat3 _1 = (float3)__Material_UB__.PreshaderBuffer[1].w;\n")
		TEXT("\tMaterialFloat3 _2 = lerp((float3)0.0000000f, _0, _1);\n")
		TEXT("\tPixelMaterialInputs.EmissiveColor = _2;\n")
		TEXT("\t\n")
		TEXT("\tFSubstrateData _3 = GetInitialisedSubstrateData();\n")
		TEXT("\tPixelMaterialInputs.FrontMaterial = _3;\n")
		TEXT("\tPixelMaterialInputs.Metallic = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Opacity = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.OpacityMask = 1.0000000f;\n")
		TEXT("\tPixelMaterialInputs.PixelDepthOffset = 0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Refraction = (float3)0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.Roughness = 0.50000000f;\n")
		TEXT("\tPixelMaterialInputs.ShadingModel = 1;\n")
		TEXT("\tPixelMaterialInputs.Specular = 0.50000000f;\n")
		TEXT("\tPixelMaterialInputs.Subsurface = (float4)0.0000000f;\n")
		TEXT("\tPixelMaterialInputs.SurfaceThickness = 0.0099999998f;\n")
		TEXT("\tPixelMaterialInputs.Tangent = float3(1.0000000f, 0.0000000f, 0.0000000f);\n")
		TEXT("\t"));
	return true;
}

// A texture reaching a sample through a side effect is read with the sampler type it was declared with.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationGivenTextureSamplerTypeTest,
	"System.Engine.Materials.Translation.Basic.GivenTextureSamplerType",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationGivenTextureSamplerTypeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	UTexture2D* Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineMaterials/DefaultNormal.DefaultNormal"));
	UTEST_NOT_NULL(TEXT("The engine normal map loads"), Texture);
	const EMaterialSamplerType SamplerType = UE::Textures::GetSamplerTypeForTexture(Texture);
	UTEST_TRUE(TEXT("The texture is not read as a color"), SamplerType != SAMPLERTYPE_Color);

	for (const EMaterialTranslatorProfile Profile : { EMaterialTranslatorProfile::Compatibility, EMaterialTranslatorProfile::Standard })
	{
		const TCHAR* ProfileName = Profile == EMaterialTranslatorProfile::Compatibility ? TEXT("Compatibility") : TEXT("Standard");
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionTextureObject* TextureObject = AddExpression<UMaterialExpressionTextureObject>(*Material);
		TextureObject->Texture = Texture;
		TextureObject->SamplerType = SamplerType;

		UMaterialExpressionTextureCoordinate* Coordinates = AddExpression<UMaterialExpressionTextureCoordinate>(*Material);

		UMaterialExpressionRecordTextureStreamingInfo* StreamingInfo = AddExpression<UMaterialExpressionRecordTextureStreamingInfo>(*Material);
		StreamingInfo->TextureObject.Connect(0, TextureObject);
		StreamingInfo->Coordinates.Connect(0, Coordinates);

		UMaterialExpressionTextureSample* Sample = AddExpression<UMaterialExpressionTextureSample>(*Material);
		Sample->TextureObject.Connect(0, StreamingInfo);

		Material->GetEditorOnlyData()->Normal.Connect(0, Sample);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		if (!Translation.TranslateOrError(*this, *Material))
		{
			return false;
		}

		int32 NumReads = 0;
		for (const MIR::FValue* Value : Translation.Module.GetValues())
		{
			if (const MIR::FTextureRead* Read = MIR::As<MIR::FTextureRead>(Value))
			{
				++NumReads;
				UTEST_EQUAL(*FString::Printf(TEXT("%s: the texture is read with the sampler type it was declared with"), ProfileName), (int32)Read->SamplerType, (int32)SamplerType);
			}
		}
		UTEST_TRUE(*FString::Printf(TEXT("%s: the texture is read"), ProfileName), NumReads > 0);
	}

	return true;
}

// One component of a uniform, in a composite with constants, is read where it lives in the preshader buffer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationPartialUniformInCompositeTest,
	"System.Engine.Materials.Translation.Basic.PartialUniformInComposite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationPartialUniformInCompositeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	for (const bool bTextureSize : { false, true })
	{
		const TCHAR* Variant = bTextureSize ? TEXT("Texture size") : TEXT("Vector parameter");
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

		// The first component of the size of a texture, or of a vector parameter.
		UMaterialExpression* FirstComponent = nullptr;
		int32 FirstComponentOutput = 0;
		if (bTextureSize)
		{
			UMaterialExpressionTextureObject* TextureObject = AddExpression<UMaterialExpressionTextureObject>(*Material);
			TextureObject->Texture = GEngine->DefaultTexture;
			TextureObject->AutoSetSampleType();

			UMaterialExpressionTextureProperty* TextureSize = AddExpression<UMaterialExpressionTextureProperty>(*Material);
			TextureSize->TextureObject.Connect(0, TextureObject);
			TextureSize->Property = TMTM_TextureSize;

			UMaterialExpressionComponentMask* Mask = AddExpression<UMaterialExpressionComponentMask>(*Material);
			Mask->Input.Connect(0, TextureSize);
			Mask->R = true;
			Mask->G = false;
			Mask->B = false;
			Mask->A = false;
			FirstComponent = Mask;
		}
		else
		{
			UMaterialExpressionVectorParameter* Parameter = AddExpression<UMaterialExpressionVectorParameter>(*Material);
			Parameter->ParameterName = TEXT("Tint");
			FirstComponent = Parameter;
			FirstComponentOutput = 1; // The R output.
		}

		UMaterialExpressionConstant2Vector* Constants = AddExpression<UMaterialExpressionConstant2Vector>(*Material);
		Constants->R = 1.0f;
		Constants->G = 0.0f;

		UMaterialExpressionAppendVector* Append = AddExpression<UMaterialExpressionAppendVector>(*Material);
		Append->A.Connect(FirstComponentOutput, FirstComponent);
		Append->B.Connect(0, Constants);

		Material->GetEditorOnlyData()->BaseColor.Connect(0, Append);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		if (!Translation.TranslateOrError(*this, *Material))
		{
			return false;
		}

		// The uniform table reads the texture size from the texture.
		if (bTextureSize)
		{
			const FMaterialUniformTable& UniformTable = Translation.CompilationOutput.UniformTable;
			UTEST_EQUAL(TEXT("Texture size: the uniform table has one value read from a texture"), UniformTable.TextureValues.Num(), 1);
			UTEST_TRUE(TEXT("Texture size: the value is the size of the texture"), UniformTable.TextureValues[0].Value == EMaterialTextureValue::Size);

			// Nothing samples the texture, which is still one of the textures of the material.
			const TConstArrayView<FMaterialTextureParameterInfo> Textures = UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Standard2D];
			UTEST_EQUAL(TEXT("Texture size: the texture the value is read from has a row"), Textures.Num(), 1);
			UTEST_EQUAL(TEXT("Texture size: the row is of the texture the value is read from"), Textures[0].TextureIndex, UniformTable.TextureValues[0].TextureIndex);
		}

		// The uniform read in part is the vector one with a single component in the buffer.
		const MIR::FPrimitiveUniformRef* Uniform = nullptr;
		for (const MIR::FValue* Value : Translation.Module.GetValues())
		{
			const MIR::FPrimitiveUniformRef* PrimitiveUniform = MIR::As<MIR::FPrimitiveUniformRef>(Value);
			if (PrimitiveUniform && PrimitiveUniform->Type.IsVector() && PrimitiveUniform->Analysis_PreshaderOffset && PrimitiveUniform->Analysis_NumAllocatedComponents() == 1)
			{
				Uniform = PrimitiveUniform;
			}
		}
		UTEST_NOT_NULL(*FString::Printf(TEXT("%s: one component of the uniform is in the buffer"), Variant), Uniform);

		// A read of the start of the slot would go unnoticed if the component was there.
		const int32 Offset = Uniform->Analysis_PreshaderOffset - 1;
		UTEST_TRUE(*FString::Printf(TEXT("%s: the component is not at the start of its float4 slot"), Variant), Offset % 4 != 0);

		Translation.TranslateToHLSL();
		const FString Expected = FString::Printf(TEXT(".PreshaderBuffer[%d].%c.x, 1.0000000f, 0.0000000f)"), Offset / 4, TEXT("xyzw")[Offset % 4]);
		const FString* PixelInputs = Translation.ShaderParameters.Find(TEXT("calc_pixel_material_inputs_other_inputs"));
		UTEST_TRUE(*FString::Printf(TEXT("%s: the pixel inputs read the component where it is in the buffer, as '%s'"), Variant, *Expected), PixelInputs && PixelInputs->Contains(Expected, ESearchCase::CaseSensitive));
	}

	return true;
}


// A Custom expression whose code reads a scene texture translates, the texture marked used like by a Scene Texture
// expression.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationCustomSceneTextureTest,
	"System.Engine.Materials.Translation.Basic.CustomSceneTexture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationCustomSceneTextureTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Standard);
	Material->MaterialDomain = MD_PostProcess;

	UMaterialExpressionCustom* Custom = AddExpression<UMaterialExpressionCustom>(*Material);
	Custom->OutputType = CMOT_Float3;
	Custom->Code = TEXT("return SceneTextureLookup(GetDefaultSceneTextureUV(Parameters, PPI_CustomDepth), PPI_CustomDepth, false).rgb;");

	Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Custom);
	Material->UpdateCachedExpressionData();

	FTranslation Translation;
	if (!Translation.TranslateOrError(*this, *Material))
	{
		return false;
	}
	const FString HLSL = Translation.TranslateToHLSL();
	TestTrue(TEXT("The code of the Custom expression reads the scene texture"), HLSL.Contains(TEXT("SceneTextureLookup(")));
	TestTrue(TEXT("The scene texture the code reads is used"), Translation.CompilationOutput.IsSceneTextureUsed(PPI_CustomDepth));
	return true;
}

// A texture parameter of a material function takes the texture a function instance overrides it with and keeps its own
// when the override has none. A curve atlas row takes the row it is overridden with. A font parameter takes no override, like the legacy translator.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationFunctionParameterOverridesTest,
	"System.Engine.Materials.Translation.Basic.FunctionParameterOverrides",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationFunctionParameterOverridesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	auto MakeFunction = [](TFunctionRef<UMaterialExpression*(UMaterialFunction&)> AddValue)
	{
		TStrongObjectPtr<UMaterialFunction> Function(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
		UMaterialExpressionFunctionOutput* Output = AddExpression<UMaterialExpressionFunctionOutput>(*Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, AddValue(*Function));
		Output->ConditionallyGenerateId(true);
		return Function;
	};

	auto MakeInstance = [](UMaterialFunction& Function)
	{
		TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->SetParent(&Function);
		return Instance;
	};

	// Returns the uniform textures of a material calling Function.
	auto TranslateTextures = [this](UMaterialFunctionInterface& Function, TArray<UObject*>& OutTextures)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();
		UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
		Call->SetMaterialFunction(&Function);
		Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Call);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		if (!Translation.TranslateOrError(*this, *Material))
		{
			return false;
		}
		for (const MIR::FValue* Value : Translation.Module.GetValues())
		{
			if (const MIR::FTextureUniformRef* Uniform = Value->As<MIR::FTextureUniformRef>())
			{
				OutTextures.AddUnique(Uniform->Texture);
			}
		}
		return true;
	};

	// Texture parameter.
	{
		const TStrongObjectPtr<UTexture2D> DefaultTexture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
		const TStrongObjectPtr<UTexture2D> OverrideTexture(NewObject<UTexture2D>(GetTransientPackage(), NAME_None, RF_Transient));
		const TStrongObjectPtr<UMaterialFunction> Function = MakeFunction([&DefaultTexture](UMaterialFunction& InFunction) -> UMaterialExpression*
		{
			UMaterialExpressionTextureSampleParameter2D* Sample = AddExpression<UMaterialExpressionTextureSampleParameter2D>(InFunction);
			Sample->ParameterName = TEXT("Tex");
			Sample->Texture = DefaultTexture.Get();
			Sample->AutoSetSampleType();
			return Sample;
		});

		TArray<UObject*> Textures;
		if (TranslateTextures(*Function, Textures))
		{
			TestTrue(TEXT("Without override, the parameter reads its own texture"), Textures.Num() == 1 && Textures[0] == DefaultTexture.Get());
		}

		const TStrongObjectPtr<UMaterialFunctionInstance> Overriding = MakeInstance(*Function);
		Overriding->TextureParameterValues.Emplace(FMaterialParameterInfo(TEXT("Tex")), OverrideTexture.Get());
		Textures.Reset();
		if (TranslateTextures(*Overriding, Textures))
		{
			TestTrue(TEXT("The parameter reads the texture the function instance overrides it with"), Textures.Num() == 1 && Textures[0] == OverrideTexture.Get());
		}

		const TStrongObjectPtr<UMaterialFunctionInstance> OverridingWithNone = MakeInstance(*Function);
		OverridingWithNone->TextureParameterValues.Emplace(FMaterialParameterInfo(TEXT("Tex")), nullptr);
		Textures.Reset();
		if (TranslateTextures(*OverridingWithNone, Textures))
		{
			TestTrue(TEXT("An override without a texture keeps the texture of the parameter"), Textures.Num() == 1 && Textures[0] == DefaultTexture.Get());
		}
	}

	// The row of a curve atlas is a scalar parameter.
	{
		const TStrongObjectPtr<UCurveLinearColorAtlas> Atlas(NewObject<UCurveLinearColorAtlas>(GetTransientPackage(), NAME_None, RF_Transient));
		UCurveLinearColor* Curve = NewObject<UCurveLinearColor>(Atlas.Get());
		Atlas->GetGradientCurves() = { NewObject<UCurveLinearColor>(Atlas.Get()), NewObject<UCurveLinearColor>(Atlas.Get()), Curve };
		const TStrongObjectPtr<UMaterialFunction> Function = MakeFunction([&Atlas, Curve](UMaterialFunction& InFunction) -> UMaterialExpression*
		{
			UMaterialExpressionCurveAtlasRowParameter* Row = AddExpression<UMaterialExpressionCurveAtlasRowParameter>(InFunction);
			Row->ParameterName = TEXT("Row");
			Row->Atlas = Atlas.Get();
			Row->Curve = Curve;
			return Row;
		});

		// Returns the default values of the parameter in a material calling InFunction.
		auto TranslateRows = [this](UMaterialFunctionInterface& InFunction, EMaterialTranslatorProfile Profile = EMaterialTranslatorProfile::Standard)
		{
			const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
			UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
			Call->SetMaterialFunction(&InFunction);
			Material->GetEditorOnlyData()->EmissiveColor.Connect(0, Call);
			Material->UpdateCachedExpressionData();

			TArray<float> Rows;
			FTranslation Translation;
			if (Translation.TranslateOrError(*this, *Material))
			{
				Translation.TranslateToHLSL();
				const FMaterialUniformTable& Uniforms = Translation.CompilationOutput.UniformTable;
				for (const FMaterialNumericParameterInfo& Parameter : Uniforms.NumericParameters)
				{
					if (Parameter.ParameterType == EMaterialParameterType::Scalar && Parameter.ParameterInfo.GetName() == TEXT("Row"))
					{
						Rows.Add(Uniforms.GetDefaultParameterValue(Parameter.ParameterType, Parameter.DefaultValueOffset).AsFloatScalar());
					}
				}
			}
			return Rows;
		};

		TestTrue(TEXT("Without override, the row is the one of the curve"), TranslateRows(*Function) == TArray<float>{ 2.0f });

		const TStrongObjectPtr<UMaterialFunctionInstance> Overriding = MakeInstance(*Function);
		Overriding->ScalarParameterValues.Emplace(FMaterialParameterInfo(TEXT("Row")), 1.0f);
		TestTrue(TEXT("The row is the one the function instance overrides it with"), TranslateRows(*Overriding) == TArray<float>{ 1.0f });

		// The compatibility profile reads the saved row of a curve that isn't in the atlas.
		const TStrongObjectPtr<UMaterialFunction> StrayFunction = MakeFunction([&Atlas](UMaterialFunction& InFunction) -> UMaterialExpression*
		{
			UMaterialExpressionCurveAtlasRowParameter* Row = AddExpression<UMaterialExpressionCurveAtlasRowParameter>(InFunction);
			Row->ParameterName = TEXT("Row");
			Row->Atlas = Atlas.Get();
			Row->Curve = NewObject<UCurveLinearColor>(Atlas.Get());
			Row->DefaultValue = 2.0f;
			return Row;
		});
		TestTrue(TEXT("Without override, the row of a curve outside the atlas is the saved one"), TranslateRows(*StrayFunction, EMaterialTranslatorProfile::Compatibility) == TArray<float>{ 2.0f });
		const TStrongObjectPtr<UMaterialFunctionInstance> OverridingStray = MakeInstance(*StrayFunction);
		OverridingStray->ScalarParameterValues.Emplace(FMaterialParameterInfo(TEXT("Row")), 1.0f);
		TestTrue(TEXT("The function instance overrides the row of a curve outside the atlas"), TranslateRows(*OverridingStray, EMaterialTranslatorProfile::Compatibility) == TArray<float>{ 1.0f });
	}

	// Font parameter, of fonts with one page each.
	auto MakeFont = []()
	{
		TStrongObjectPtr<UFont> Font(NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient));
		Font->Textures.Add(NewObject<UTexture2D>(Font.Get(), NAME_None, RF_Transient));
		return Font;
	};
	const TStrongObjectPtr<UFont> DefaultFont = MakeFont();
	const TStrongObjectPtr<UFont> OverrideFont = MakeFont();
	const TStrongObjectPtr<UMaterialFunction> FontFunction = MakeFunction([&DefaultFont](UMaterialFunction& InFunction) -> UMaterialExpression*
	{
		UMaterialExpressionFontSampleParameter* Sample = AddExpression<UMaterialExpressionFontSampleParameter>(InFunction);
		Sample->ParameterName = TEXT("Glyphs");
		Sample->Font = DefaultFont.Get();
		Sample->FontTexturePage = 0;
		return Sample;
	});
	const TStrongObjectPtr<UMaterialFunctionInstance> OverridingFont = MakeInstance(*FontFunction);
	OverridingFont->FontParameterValues.Emplace(FMaterialParameterInfo(TEXT("Glyphs")), OverrideFont.Get(), 0);
	TArray<UObject*> FontTextures;
	if (TranslateTextures(*OverridingFont, FontTextures))
	{
		TestTrue(TEXT("A font parameter keeps its font whatever the function instance says"), FontTextures.Num() == 1 && FontTextures[0] == DefaultFont->Textures[0].Get());
	}
	return true;
}

// The material cache output, whose expression is Engine's, has its class when Engine is there. Without it, SetMaterialAttributes can't write the output.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationMaterialCacheOutputClassTest,
	"System.Engine.Materials.Translation.Basic.MaterialCacheOutputClass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationMaterialCacheOutputClassTest::RunTest(const FString& Parameters)
{
	const TOptional<FMaterialCustomOutputAttributeDefinition> Attribute = FMaterialAttributeDefinitions::GetCustomAttributeCopy(TEXT("MaterialCache"));
	if (TestTrue(TEXT("The material cache attribute is defined"), Attribute.IsSet()))
	{
		TestTrue(TEXT("The class of the material cache attribute"), Attribute->GetExpressionClass() == UMaterialExpressionMaterialCache::StaticClass());
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
