// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"
#include "RenderCooker/TextureBuildData.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "MaterialBakeAsset.h"
#include "MaterialBakeTool.h"
#include "MaterialBakeStreaming.h"
#include "MaterialBakeValidation.h"
#include "IMaterialBakingModule.h"
#include "MaterialBakingStructures.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/IPluginManager.h"
#include "IPythonScriptPlugin.h"
#include "Misc/Paths.h"

#include "AssetCompilingManager.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "UObject/UObjectIterator.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "MaterialShared.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Math/Float16Color.h"
#include "Misc/DataValidation.h"
#include "RenderUtils.h"
#include "TextureCompiler.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_EDITOR
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#endif

IMPLEMENT_COMPLEX_AUTOMATION_TEST(
	FMaterialBakeToolPythonTest,
	"MaterialBakeTool.Python",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)

void FMaterialBakeToolPythonTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	const IPythonScriptPlugin* Python = IPythonScriptPlugin::Get();
	if (Python && Python->IsPythonAvailable())
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MaterialBakeTool"));
		if (Plugin)
		{
			OutBeautifiedNames.Add(TEXT("RenderingAPI"));
			OutTestCommands.Add(FPaths::ConvertRelativePathToFull(FPaths::Combine(Plugin->GetContentDir(), TEXT("Python/test_material_bake_tool.py"))));
		}
	}
}

bool FMaterialBakeToolPythonTest::RunTest(const FString& Parameters)
{
	IPythonScriptPlugin* Python = IPythonScriptPlugin::Get();
	if (!TestNotNull(TEXT("Python module remains available"), Python))
	{
		return false;
	}
	if (!TestTrue(TEXT("Python support is available"), Python->IsPythonAvailable())
		|| !TestTrue(TEXT("Python API test script exists"), FPaths::FileExists(Parameters)))
	{
		return false;
	}
	FPythonCommandEx Command;
	Command.Command = FString::Printf(TEXT("\"%s\" --rendering"), *Parameters);
	Command.ExecutionMode = EPythonCommandExecutionMode::ExecuteFile;
	return TestTrue(TEXT("Python rendering API checks complete without exceptions"), Python->ExecPythonCommandEx(Command));
}

namespace UE::MaterialBakeTool::Tests
{
	/** Small, so tests stay fast. Large enough that the bake isn't a degenerate single-pixel case. */
	const FIntPoint TestSize(32, 32);

	/** Allow 1.5 quantization steps for 8-bit bakes of constant inputs. */
	constexpr float ByteTolerance = 1.5f / 255.0f;

	static float LinearToSrgb(float Linear)
	{
		return (Linear <= 0.0031308f) ? (Linear * 12.92f) : (1.055f * FMath::Pow(Linear, 1.0f / 2.4f) - 0.055f);
	}

	static UMaterial* NewTestMaterial()
	{
		UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UMaterial::StaticClass(), TEXT("M_BakeTest")), RF_Transient);
		Material->SetShadingModel(MSM_DefaultLit);
		return Material;
	}

	static UMaterialExpressionConstant* NewConstant(UObject& Outer, float Value)
	{
		UMaterialExpressionConstant* Expression = NewObject<UMaterialExpressionConstant>(&Outer);
		Expression->R = Value;
		return Expression;
	}

	static void ConnectConstant(UMaterial& Material, FExpressionInput& Input, float Value)
	{
		UMaterialExpressionConstant* Expression = NewConstant(Material, Value);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Input.Connect(0, Expression);
	}

	static void ConnectConstant3(UMaterial& Material, FExpressionInput& Input, const FLinearColor& Value)
	{
		UMaterialExpressionConstant3Vector* Expression = NewObject<UMaterialExpressionConstant3Vector>(&Material);
		Expression->Constant = Value;
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Input.Connect(0, Expression);
	}

	static void ConnectScalarParameter(UMaterial& Material, FExpressionInput& Input, FName ParameterName, float DefaultValue)
	{
		UMaterialExpressionScalarParameter* Expression = NewObject<UMaterialExpressionScalarParameter>(&Material);
		Expression->ParameterName = ParameterName;
		Expression->DefaultValue = DefaultValue;
		Expression->ExpressionGUID = FGuid::NewGuid();
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Input.Connect(0, Expression);
	}

	static void ConnectVectorParameter(UMaterial& Material, FExpressionInput& Input, FName ParameterName, const FLinearColor& DefaultValue)
	{
		UMaterialExpressionVectorParameter* Expression = NewObject<UMaterialExpressionVectorParameter>(&Material);
		Expression->ParameterName = ParameterName;
		Expression->DefaultValue = DefaultValue;
		Expression->ExpressionGUID = FGuid::NewGuid();
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Input.Connect(0, Expression);
	}

	/** Connect a static switch parameter to Input that selects TrueValue or FalseValue. */
	static void ConnectStaticSwitch(UMaterial& Material, FExpressionInput& Input, FName ParameterName, bool bDefaultValue, float TrueValue, float FalseValue)
	{
		UMaterialExpressionConstant* TrueExpression = NewConstant(Material, TrueValue);
		UMaterialExpressionConstant* FalseExpression = NewConstant(Material, FalseValue);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(TrueExpression);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(FalseExpression);

		UMaterialExpressionStaticSwitchParameter* Switch = NewObject<UMaterialExpressionStaticSwitchParameter>(&Material);
		Switch->ParameterName = ParameterName;
		Switch->DefaultValue = bDefaultValue;
		Switch->ExpressionGUID = FGuid::NewGuid();
		Switch->A.Connect(0, TrueExpression);
		Switch->B.Connect(0, FalseExpression);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Switch);
		Input.Connect(0, Switch);
	}

	/** Connect the RGB output of a linear texture parameter to Input. */
	static void ConnectTextureParameter(UMaterial& Material, FExpressionInput& Input, FName ParameterName, UTexture* DefaultTexture)
	{
		UMaterialExpressionTextureSampleParameter2D* Expression = NewObject<UMaterialExpressionTextureSampleParameter2D>(&Material);
		Expression->ParameterName = ParameterName;
		Expression->Texture = DefaultTexture;
		Expression->SamplerType = SAMPLERTYPE_LinearColor;
		Expression->ExpressionGUID = FGuid::NewGuid();
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Expression);
		Input.Connect(0, Expression);
	}

	/** A material function whose single output is a constant. */
	static UMaterialFunction* NewConstantFunction(float Value)
	{
		UMaterialFunction* Function = NewObject<UMaterialFunction>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UMaterialFunction::StaticClass(), TEXT("MF_BakeTest")), RF_Transient);

		UMaterialExpressionConstant* Constant = NewConstant(*Function, Value);
		UMaterialExpressionFunctionOutput* Output = NewObject<UMaterialExpressionFunctionOutput>(Function);
		Output->OutputName = TEXT("Result");
		Output->A.Connect(0, Constant);
		Function->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Constant);
		Function->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Output);
		Function->PostEditChange();
		return Function;
	}

	static void ConnectFunctionCall(UMaterial& Material, FExpressionInput& Input, UMaterialFunction& Function)
	{
		UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(&Material);
		Material.GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Call);
		Call->SetMaterialFunction(&Function);
		Input.Connect(0, Call);
	}

	static void CompileMaterial(UMaterial& Material)
	{
		Material.PostEditChange();
		FAssetCompilingManager::Get().FinishAllCompilation();
	}

	static UMaterialInstanceConstant* NewTestInstance(UMaterialInterface& Parent)
	{
		UMaterialInstanceConstant* Instance = NewObject<UMaterialInstanceConstant>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UMaterialInstanceConstant::StaticClass(), TEXT("MI_BakeTest")), RF_Transient);
		Instance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(&Parent);
		Instance->PostEditChange();
		FAssetCompilingManager::Get().FinishAllCompilation();
		return Instance;
	}

	/** A small uncompressed, linear texture filled with Color. */
	static UTexture2D* NewLinearTexture(const FColor& Color)
	{
		UTexture2D* Texture = NewObject<UTexture2D>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UTexture2D::StaticClass(), TEXT("T_BakeTest")), RF_Transient);

		TArray<FColor> Pixels;
		Pixels.Init(Color, 4 * 4);
		Texture->GetPartial<FTextureBuildData>().Source.Init(4, 4, 1, 1, TSF_BGRA8, reinterpret_cast<const uint8*>(Pixels.GetData()));
		Texture->SRGB = false;
		Texture->CompressionSettings = TC_VectorDisplacementmap;
		Texture->GetPartial<FTextureBuildData>().MipGenSettings = TMGS_NoMipmaps;
		Texture->UpdateResource();

		const TArray<UTexture*> TexturesToFinish = { Texture };
		FTextureCompilingManager::Get().FinishCompilation(TexturesToFinish);
		return Texture;
	}

	static UMaterialBakeAsset* NewBakeAsset()
	{
		return NewObject<UMaterialBakeAsset>(GetTransientPackage(), NAME_None, RF_Transient);
	}

	static FMaterialBakeOutput MakeOutput(FName Name, bool bSRGB, TextureCompressionSettings Compression)
	{
		FMaterialBakeOutput Output;
		Output.Name = Name;
		Output.Size = TestSize;
		Output.bSRGB = bSRGB;
		Output.Compression = Compression;
		return Output;
	}

	static FMaterialBakeChannelMapping MakeMapping(
		EMaterialProperty Property,
		EMaterialBakeTextureChannel RTarget,
		EMaterialBakeTextureChannel GTarget = EMaterialBakeTextureChannel::None,
		EMaterialBakeTextureChannel BTarget = EMaterialBakeTextureChannel::None,
		EMaterialBakeTextureChannel ATarget = EMaterialBakeTextureChannel::None)
	{
		FMaterialBakeChannelMapping Mapping;
		Mapping.SourceProperty = Property;
		Mapping.RTarget = RTarget;
		Mapping.GTarget = GTarget;
		Mapping.BTarget = BTarget;
		Mapping.ATarget = ATarget;
		return Mapping;
	}

	static FMaterialBakeChannelMapping MakeRGBMapping(EMaterialProperty Property)
	{
		return MakeMapping(Property, EMaterialBakeTextureChannel::R, EMaterialBakeTextureChannel::G, EMaterialBakeTextureChannel::B);
	}

	static FMaterialBakeParameterOverride MakeScalarOverride(FName Name, float Value)
	{
		FMaterialBakeParameterOverride Override;
		Override.Parameter = FMaterialParameterInfo(Name);
		Override.Type = EMaterialBakeParameterType::Scalar;
		Override.ScalarValue = Value;
		return Override;
	}

	static FMaterialBakeParameterOverride MakeVectorOverride(FName Name, const FLinearColor& Value)
	{
		FMaterialBakeParameterOverride Override;
		Override.Parameter = FMaterialParameterInfo(Name);
		Override.Type = EMaterialBakeParameterType::Vector;
		Override.VectorValue = Value;
		return Override;
	}

	static FMaterialBakeParameterOverride MakeStaticSwitchOverride(FName Name, bool bValue)
	{
		FMaterialBakeParameterOverride Override;
		Override.Parameter = FMaterialParameterInfo(Name);
		Override.Type = EMaterialBakeParameterType::StaticSwitch;
		Override.bStaticSwitchValue = bValue;
		return Override;
	}

	static FMaterialBakeParameterOverride MakeBakeOutputOverride(FName Name, FName BakeOutputName)
	{
		FMaterialBakeParameterOverride Override;
		Override.Parameter = FMaterialParameterInfo(Name);
		Override.Type = EMaterialBakeParameterType::Texture;
		Override.TextureSource = EMaterialBakeTextureSource::BakeOutput;
		Override.BakeOutputName = BakeOutputName;
		return Override;
	}

	/** An asset with one entry that bakes Material's Roughness into the R channel of an 8-bit output. */
	static UMaterialBakeAsset* NewRoughnessBakeAsset(UMaterialInterface* Material, FName OutputName)
	{
		UMaterialBakeAsset* Asset = NewBakeAsset();
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = TEXT("Roughness");
		Entry.Material = Material;
		FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(OutputName, false, TC_Masks));
		Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
		return Asset;
	}

	/** A material whose BaseColor is Color. */
	static UMaterial* NewColorMaterial(const FLinearColor& Color)
	{
		UMaterial* Material = NewTestMaterial();
		ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, Color);
		CompileMaterial(*Material);
		return Material;
	}

	/** A material whose Roughness is Value. */
	static UMaterial* NewRoughnessMaterial(float Value)
	{
		UMaterial* Material = NewTestMaterial();
		ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, Value);
		CompileMaterial(*Material);
		return Material;
	}

	/**
	 * A parent for target materials: texture parameter "ColorMap" drives BaseColor (black by default),
	 * scalar "Tiling" drives Roughness (1.0) and scalar "Specular Amount" drives Specular (0.5).
	 */
	static UMaterial* NewTargetParentMaterial()
	{
		UMaterial* Material = NewTestMaterial();
		ConnectTextureParameter(*Material, Material->GetEditorOnlyData()->BaseColor, TEXT("ColorMap"), NewLinearTexture(FColor(0, 0, 0, 255)));
		ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Tiling"), 1.0f);
		ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->Specular, TEXT("Specular Amount"), 0.5f);
		CompileMaterial(*Material);
		return Material;
	}

	/** An output that bakes BaseColor uncompressed, so sampling it again doesn't add compression error. */
	static FMaterialBakeOutput MakeColorOutput(FName Name)
	{
		FMaterialBakeOutput Output = MakeOutput(Name, false, TC_VectorDisplacementmap);
		Output.Channels.Add(MakeRGBMapping(MP_BaseColor));
		return Output;
	}

	/** An asset that bakes Material's BaseColor and Roughness, to check what a material renders. */
	static UMaterialBakeAsset* NewColorAndRoughnessBakeAsset(UMaterialInterface* Material)
	{
		UMaterialBakeAsset* Asset = NewBakeAsset();
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = TEXT("Check");
		Entry.Material = Material;
		Entry.Outputs.Add(MakeColorOutput(TEXT("T_CheckColor")));
		FMaterialBakeOutput& RoughnessOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_CheckRoughness"), false, TC_VectorDisplacementmap));
		RoughnessOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
		return Asset;
	}

	/**
	 * Remove the assets a write-assets bake created, so they don't linger as dirty packages in the
	 * editor session the tests ran in.
	 */
	static void DiscardWrittenAssets(const FMaterialBakeResult& Result)
	{
		TArray<UObject*> Objects;
		for (const TPair<FName, TObjectPtr<UTexture2D>>& Texture : Result.Textures)
		{
			Objects.Add(Texture.Value);
		}
		for (const TPair<FName, TObjectPtr<UMaterialInstanceConstant>>& Material : Result.Materials)
		{
			Objects.Add(Material.Value);
		}

		for (UObject* Object : Objects)
		{
			if (Object == nullptr || Object->HasAnyFlags(RF_Transient))
			{
				continue;
			}

			Object->GetPackage()->SetDirtyFlag(false);
			Object->ClearFlags(RF_Public | RF_Standalone);
			Object->MarkAsGarbage();
		}
	}

	static bool HasScalarOverride(const UMaterialInstance& Instance, FName ParameterName)
	{
		return Instance.ScalarParameterValues.ContainsByPredicate([ParameterName](const FScalarParameterValue& Value)
		{
			return Value.ParameterInfo.Name == ParameterName;
		});
	}

	static FMaterialBakeOptions InMemoryOptions()
	{
		FMaterialBakeOptions Options;
		Options.Destination = EMaterialBakeDestination::InMemory;
		return Options;
	}

	static EDataValidationResult RunDataValidation(const UMaterialBakeAsset& Asset, int32& OutNumErrors, int32& OutNumWarnings)
	{
		FDataValidationContext Context;
		const EDataValidationResult Result = Asset.IsDataValid(Context);
		OutNumErrors = Context.GetNumErrors();
		OutNumWarnings = Context.GetNumWarnings();
		return Result;
	}

	/** Read the stored values of mip 0, without any sRGB decode. */
	static bool ReadSourcePixels(FAutomationTestBase& Test, UTexture2D* Texture, TArray<FLinearColor>& OutPixels)
	{
		OutPixels.Reset();
		if (!Test.TestNotNull(TEXT("Output texture"), Texture))
		{
			return false;
		}

		TArray64<uint8> MipData;
		if (!Test.TestTrue(TEXT("Read texture source mip 0"), Texture->GetPartial<FTextureBuildData>().Source.GetMipData(MipData, 0)))
		{
			return false;
		}

		const int64 PixelCount = Texture->GetPartial<FTextureBuildData>().Source.GetSizeX() * Texture->GetPartial<FTextureBuildData>().Source.GetSizeY();
		const ETextureSourceFormat Format = Texture->GetPartial<FTextureBuildData>().Source.GetFormat();
		if (Format == TSF_BGRA8)
		{
			const FColor* Colors = reinterpret_cast<const FColor*>(MipData.GetData());
			for (int64 Pixel = 0; Pixel < PixelCount; ++Pixel)
			{
				OutPixels.Add(FLinearColor(Colors[Pixel].R / 255.0f, Colors[Pixel].G / 255.0f, Colors[Pixel].B / 255.0f, Colors[Pixel].A / 255.0f));
			}
		}
		else if (Format == TSF_RGBA16F)
		{
			const FFloat16Color* Colors = reinterpret_cast<const FFloat16Color*>(MipData.GetData());
			for (int64 Pixel = 0; Pixel < PixelCount; ++Pixel)
			{
				OutPixels.Add(Colors[Pixel].GetFloats());
			}
		}
		else
		{
			Test.AddError(FString::Printf(TEXT("Unexpected texture source format %d"), static_cast<int32>(Format)));
			return false;
		}

		return true;
	}

	/** Check every pixel's stored value against Expected, per channel. */
	static void TestAllPixels(FAutomationTestBase& Test, const TCHAR* What, UTexture2D* Texture, const FLinearColor& Expected, float Tolerance)
	{
		TArray<FLinearColor> Pixels;
		if (!ReadSourcePixels(Test, Texture, Pixels))
		{
			return;
		}

		Test.TestEqual(FString::Printf(TEXT("%s: pixel count"), What), Pixels.Num(), TestSize.X * TestSize.Y);

		// Report the first mismatch only, so a wrong bake doesn't flood the log with a line per pixel.
		for (int32 Pixel = 0; Pixel < Pixels.Num(); ++Pixel)
		{
			if (!Pixels[Pixel].Equals(Expected, Tolerance))
			{
				Test.AddError(FString::Printf(TEXT("%s: pixel %d is %s, expected %s (tolerance %f)"),
					What, Pixel, *Pixels[Pixel].ToString(), *Expected.ToString(), Tolerance));
				return;
			}
		}
	}

	/** Check the R channel of every pixel against Expected. */
	static void TestAllPixelsRed(FAutomationTestBase& Test, const TCHAR* What, UTexture2D* Texture, float Expected, float Tolerance)
	{
		TArray<FLinearColor> Pixels;
		if (!ReadSourcePixels(Test, Texture, Pixels))
		{
			return;
		}

		for (int32 Pixel = 0; Pixel < Pixels.Num(); ++Pixel)
		{
			if (!FMath::IsNearlyEqual(Pixels[Pixel].R, Expected, Tolerance))
			{
				Test.AddError(FString::Printf(TEXT("%s: pixel %d R is %f, expected %f (tolerance %f)"), What, Pixel, Pixels[Pixel].R, Expected, Tolerance));
				return;
			}
		}
	}

	/**
	 * Check that a bake with a simulated missing graph fails cleanly: data validation is Invalid, and
	 * the bake call writes no texture and creates no package.
	 *
	 * ExpectedMessage is a plain substring of the error naming the asset that's missing its graph;
	 * ExpectedErrors is how many errors the asset produces.
	 */
	static void TestMissingGraphFailsCleanly(FAutomationTestBase& Test, UMaterialBakeAsset& Asset, const FString& ExpectedMessage, int32 ExpectedErrors)
	{
		int32 NumErrors = 0;
		int32 NumWarnings = 0;
		Test.TestTrue(TEXT("Data validation result"), RunDataValidation(Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
		Test.TestEqual(TEXT("Data validation errors"), NumErrors, ExpectedErrors);

		const UE::MaterialBakeTool::Private::FValidationResult Validation = UE::MaterialBakeTool::Private::ValidateBakeAsset(Asset, /*bWillWriteAssets*/ true);
		const bool bNamesAsset = Validation.Messages.ContainsByPredicate([&ExpectedMessage](const UE::MaterialBakeTool::Private::FValidationMessage& Message)
		{
			return Message.bIsError && Message.Text.ToString().Contains(ExpectedMessage);
		});
		Test.TestTrue(FString::Printf(TEXT("An error contains '%s'"), *ExpectedMessage), bNamesAsset);

		// Write-assets mode, so a bake that got past validation would create a package under OutputPath.
		const FString OutputPath = FString::Printf(TEXT("/Game/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString());
		Asset.OutputPath.Path = OutputPath;

		Test.AddExpectedError(ExpectedMessage, EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(Asset, FMaterialBakeOptions());
		Test.TestFalse(TEXT("Bake failed"), Result.bSuccess);
		Test.TestEqual(TEXT("No textures were produced"), Result.Textures.Num(), 0);

		for (const FMaterialBakeEntry& Entry : Asset.Entries)
		{
			for (const FMaterialBakeOutput& Output : Entry.Outputs)
			{
				const FString PackageName = OutputPath / Output.Name.ToString();
				Test.TestNull(*FString::Printf(TEXT("No package was created at %s"), *PackageName), FindPackage(nullptr, *PackageName));
			}
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolBaseColorTest, "MaterialBakeTool.BaseColorToSrgbTexture", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolBaseColorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor BaseColor(0.5f, 0.25f, 0.1f);

	UMaterial* Material = NewTestMaterial();
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, BaseColor);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("BaseColor");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_BaseColor"), true, TC_Default));
	Output.Channels.Add(MakeRGBMapping(MP_BaseColor));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	// An sRGB texture stores RGB sRGB-encoded. Unmapped alpha keeps DefaultColor's 255.
	const FLinearColor Expected(LinearToSrgb(BaseColor.R), LinearToSrgb(BaseColor.G), LinearToSrgb(BaseColor.B), 1.0f);
	TestAllPixels(*this, TEXT("T_BaseColor"), Result.Textures.FindRef(TEXT("T_BaseColor")), Expected, ByteTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolChannelPackingTest, "MaterialBakeTool.ChannelPacking", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolChannelPackingTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// Metallic and Specular aren't used: with Substrate at SM6 the export rebuilds them from the
	// simplified slab's F0, so they don't come back as authored (and Metallic also changes Base Color).
	const float Roughness = 0.25f;
	const float Emissive = 0.75f;
	const float BaseColorBlue = 0.4f;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, Roughness);
	ConnectConstant(*Material, Material->GetEditorOnlyData()->EmissiveColor, Emissive);
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, FLinearColor(0.0f, 0.0f, BaseColorBlue));
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Packed");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Packed"), false, TC_Masks));
	Output.DefaultColor = FColor(0, 0, 0, 255);
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	Output.Channels.Add(MakeMapping(MP_EmissiveColor, EMaterialBakeTextureChannel::G));
	Output.Channels.Add(MakeMapping(MP_BaseColor, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::B));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);
	TestAllPixels(*this, TEXT("T_Packed"), Result.Textures.FindRef(TEXT("T_Packed")), FLinearColor(Roughness, Emissive, BaseColorBlue, 1.0f), ByteTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolHighPrecisionTest, "MaterialBakeTool.HighPrecisionOutput", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolHighPrecisionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// Exactly halfway between two 8-bit steps, so an 8-bit bake would be off by half a step.
	const float Roughness = 100.5f / 255.0f;
	const float HalfFloatTolerance = 0.25f / 255.0f;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, Roughness);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("HighPrecision");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_HighPrecision"), false, TC_HDR));
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	UTexture2D* Texture = Result.Textures.FindRef(TEXT("T_HighPrecision"));
	if (TestNotNull(TEXT("T_HighPrecision"), Texture))
	{
		TestTrue(TEXT("HDR compression stores float16 source"), Texture->GetPartial<FTextureBuildData>().Source.GetFormat() == TSF_RGBA16F);
		TestAllPixels(*this, TEXT("T_HighPrecision"), Texture, FLinearColor(Roughness, 0.0f, 0.0f, 1.0f), HalfFloatTolerance);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolOutputModeIsolationTest, "MaterialBakeTool.OutputModeIsolation", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolOutputModeIsolationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor BaseColor(0.5f, 0.25f, 0.75f, 1.0f);
	const FLinearColor Emissive(2.0f, 1.5f, 0.5f, 1.0f);
	const TStrongObjectPtr<UMaterial> Material(NewTestMaterial());
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, BaseColor);
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->EmissiveColor, Emissive);
	CompileMaterial(*Material);

	const TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("OutputMode");
	Entry.Material = Material.Get();
	FMaterialBakeOutput& ColorOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_LinearHDR"), false, TC_HDR));
	ColorOutput.Channels.Add(MakeRGBMapping(MP_BaseColor));
	FMaterialBakeOutput& EmissiveOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_EmissiveHDR"), false, TC_HDR));
	EmissiveOutput.Channels.Add(MakeRGBMapping(MP_EmissiveColor));

	IMaterialBakingModule& BakingModule = FModuleManager::LoadModuleChecked<IMaterialBakingModule>(TEXT("MaterialBaking"));
	// The baker explicitly requests HDR for both properties. Toggling the legacy default must
	// neither change those results nor be changed by the baker.
	for (bool bLegacyHDR : { false, true })
	{
		BakingModule.SetEmissiveHDR(bLegacyHDR);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Explicit HDR output requests ignore the legacy emissive setting"), Result.bSuccess);
		TestAllPixels(*this, TEXT("Linear HDR base color"), Result.Textures.FindRef(TEXT("T_LinearHDR")), BaseColor, 0.001f);
		TestAllPixels(*this, TEXT("Unscaled HDR emissive"), Result.Textures.FindRef(TEXT("T_EmissiveHDR")), Emissive, 0.001f);

		FMaterialData LegacySettings;
		LegacySettings.Material = Material.Get();
		LegacySettings.PropertySizes.Add(MP_EmissiveColor, TestSize);
		LegacySettings.bPerformBorderSmear = false;
		LegacySettings.bPerformShrinking = false;
		FMeshData MeshSettings;
		TArray<FBakeOutput> LegacyOutputs;
		BakingModule.BakeMaterials({ &LegacySettings }, { &MeshSettings }, LegacyOutputs);
		if (TestEqual(TEXT("Subsequent default bake returns one result"), LegacyOutputs.Num(), 1))
		{
			TestEqual(TEXT("Prototype preserves the legacy emissive HDR default"), LegacyOutputs[0].HDRPropertyData.Contains(MP_EmissiveColor), bLegacyHDR);
		}
	}
	BakingModule.SetEmissiveHDR(false);
	BakingModule.ReleaseResources();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolEmissiveTest, "MaterialBakeTool.EmissiveIsNotRescaled", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolEmissiveTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// MaterialBaking's 8-bit emissive data is normalized by the texture's maximum value, which would
	// turn this into (0.33, 0.67, 1.0). Data packed into emissive (e.g. MetaHuman SRMF) must come
	// through unchanged, so the baker has to use the raw readback instead.
	const FLinearColor Emissive(0.3f, 0.6f, 0.9f);

	UMaterial* Material = NewTestMaterial();
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->EmissiveColor, Emissive);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Emissive");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Emissive"), false, TC_Default));
	Output.Channels.Add(MakeRGBMapping(MP_EmissiveColor));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);
	TestAllPixels(*this, TEXT("T_Emissive"), Result.Textures.FindRef(TEXT("T_Emissive")), FLinearColor(Emissive.R, Emissive.G, Emissive.B, 1.0f), ByteTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolChainTest, "MaterialBakeTool.ChainedBake", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolChainTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor Color(0.2f, 0.4f, 0.6f);

	UMaterial* Producer = NewTestMaterial();
	ConnectConstant3(*Producer, Producer->GetEditorOnlyData()->BaseColor, Color);
	CompileMaterial(*Producer);

	// The default texture is black, so a consumer that didn't receive the chained output bakes black.
	UMaterial* Consumer = NewTestMaterial();
	ConnectTextureParameter(*Consumer, Consumer->GetEditorOnlyData()->BaseColor, TEXT("Input"), NewLinearTexture(FColor(0, 0, 0, 255)));
	CompileMaterial(*Consumer);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());

	// The consumer is listed first so the bake has to reorder entries to satisfy the dependency.
	FMaterialBakeEntry& ConsumerEntry = Asset->Entries.AddDefaulted_GetRef();
	ConsumerEntry.Name = TEXT("Consumer");
	ConsumerEntry.Material = Consumer;
	ConsumerEntry.ParameterOverrides.Add(MakeBakeOutputOverride(TEXT("Input"), TEXT("T_Intermediate")));
	FMaterialBakeOutput& FinalOutput = ConsumerEntry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Final"), false, TC_Default));
	FinalOutput.Channels.Add(MakeRGBMapping(MP_BaseColor));

	FMaterialBakeEntry& ProducerEntry = Asset->Entries.AddDefaulted_GetRef();
	ProducerEntry.Name = TEXT("Producer");
	ProducerEntry.Material = Producer;
	FMaterialBakeOutput& IntermediateOutput = ProducerEntry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Intermediate"), false, TC_Default));
	IntermediateOutput.bTransient = true;
	IntermediateOutput.Channels.Add(MakeRGBMapping(MP_BaseColor));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	const FLinearColor Expected(Color.R, Color.G, Color.B, 1.0f);
	TestAllPixels(*this, TEXT("T_Intermediate"), Result.Textures.FindRef(TEXT("T_Intermediate")), Expected, ByteTolerance);

	// Allow the combined tolerance of two 8-bit bake passes: intermediate, then final.
	TestAllPixels(*this, TEXT("T_Final"), Result.Textures.FindRef(TEXT("T_Final")), Expected, 2.0f * ByteTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolInMemoryTest, "MaterialBakeTool.InMemoryCreatesNoPackages", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolInMemoryTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, FLinearColor(0.3f, 0.3f, 0.3f));
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	Asset->OutputPath.Path = TEXT("/Game/MaterialBakeToolTests_ShouldNotExist");
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("InMemory");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_InMemory"), true, TC_Default));
	Output.Channels.Add(MakeRGBMapping(MP_BaseColor));

	UPackage* OuterPackage = CreatePackage(*FString::Printf(TEXT("/Temp/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString()));
	OuterPackage->SetFlags(RF_Transient);
	TStrongObjectPtr<UObject> Outer(OuterPackage);
	FMaterialBakeOptions Options = InMemoryOptions();
	Options.Outer = Outer.Get();

	const FMaterialBakeResult First = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
	const FMaterialBakeResult Second = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
	TestTrue(TEXT("First bake succeeded"), First.bSuccess);
	TestTrue(TEXT("Second bake succeeded"), Second.bSuccess);

	UTexture2D* FirstTexture = First.Textures.FindRef(TEXT("T_InMemory"));
	UTexture2D* SecondTexture = Second.Textures.FindRef(TEXT("T_InMemory"));
	if (TestNotNull(TEXT("First texture"), FirstTexture) && TestNotNull(TEXT("Second texture"), SecondTexture))
	{
		TestTrue(TEXT("Texture is owned by the given outer"), FirstTexture->GetOuter() == Outer.Get());
		TestTrue(TEXT("Texture is transient"), FirstTexture->HasAnyFlags(RF_Transient));
		TestFalse(TEXT("Texture's package is not dirty"), FirstTexture->GetPackage()->IsDirty());
		TestTrue(TEXT("Repeated bakes create separate textures"), FirstTexture != SecondTexture);
		TestTrue(TEXT("Texture keeps the output's compression setting"), FirstTexture->CompressionSettings == TC_Default);
	}

	TestNull(TEXT("No package was created under OutputPath"), FindPackage(nullptr, TEXT("/Game/MaterialBakeToolTests_ShouldNotExist/T_InMemory")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolChannelCollisionTest, "MaterialBakeTool.Validation.ChannelCollision", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolChannelCollisionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Collision");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Collision"), false, TC_Masks));
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	Output.Channels.Add(MakeMapping(MP_Metallic, EMaterialBakeTextureChannel::R));

	// The error names both mappings that write the channel.
	AddExpectedError(TEXT("texture channel R is written by both mapping 0 (Roughness R) and mapping 1 (Metallic R)"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestFalse(TEXT("Bake failed validation"), Result.bSuccess);
	TestEqual(TEXT("No textures were produced"), Result.Textures.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolCycleTest, "MaterialBakeTool.Validation.ChainCycle", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolCycleTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectTextureParameter(*Material, Material->GetEditorOnlyData()->BaseColor, TEXT("Input"), NewLinearTexture(FColor(0, 0, 0, 255)));
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	const FName Names[2] = { TEXT("A"), TEXT("B") };
	for (int32 Index = 0; Index < 2; ++Index)
	{
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = Names[Index];
		Entry.Material = Material;

		// Each entry consumes the other's output.
		Entry.ParameterOverrides.Add(MakeBakeOutputOverride(TEXT("Input"), Names[1 - Index]));

		FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(Names[Index], false, TC_Default));
		Output.bTransient = true;
		Output.Channels.Add(MakeRGBMapping(MP_BaseColor));
	}

	AddExpectedError(TEXT("Cyclic bake dependency between entries: A -> B -> A"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestFalse(TEXT("Bake failed validation"), Result.bSuccess);
	TestEqual(TEXT("No textures were produced"), Result.Textures.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolEntryNameTest, "MaterialBakeTool.Validation.EntryNames", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolEntryNameTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_First")));
	Asset->Entries[0].Name = NAME_None;

	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("Unnamed entry: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
	TestEqual(TEXT("Unnamed entry: errors"), NumErrors, 1);

	Asset->Entries[0].Name = TEXT("Same");
	const FMaterialBakeEntry First = Asset->Entries[0];
	FMaterialBakeEntry& Second = Asset->Entries.Add_GetRef(First);
	Second.Outputs[0].Name = TEXT("T_Second");
	const FValidationResult Validation = ValidateBakeAsset(*Asset, /*bWillWriteAssets*/ false);
	TestTrue(TEXT("Duplicate entry names are an error"), Validation.Messages.ContainsByPredicate([](const FValidationMessage& Message)
	{
		return Message.bIsError && Message.Text.ToString().Contains(TEXT("More than one entry is named 'Same'"));
	}));

	Second.Name = TEXT("Other");
	TestTrue(TEXT("Unique names: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	TestEqual(TEXT("Unique names: errors"), NumErrors, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingChannelTest, "MaterialBakeTool.Validation.MissingSourceChannel", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolMissingChannelTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const float Roughness = 0.75f;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, Roughness);
	CompileMaterial(*Material);

	// A single value is copied into R, G and B but not A, so reading A from Roughness only warns.
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Roughness");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Roughness"), false, TC_Masks));
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::A));

	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("Data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	TestEqual(TEXT("Warnings"), NumWarnings, 1);

	AddExpectedMessage(TEXT("Roughness has no A channel"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1, /*IsRegex*/ false);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);
	TestAllPixelsRed(*this, TEXT("T_Roughness"), Result.Textures.FindRef(TEXT("T_Roughness")), Roughness, ByteTolerance);

	// Reading G from Roughness is fine: the value is replicated into it.
	Asset->Entries[0].Outputs[0].Channels[0] = MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::R);
	TestTrue(TEXT("Replicated channel: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	TestEqual(TEXT("Replicated channel: warnings"), NumWarnings, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolOverridesTest, "MaterialBakeTool.ParameterOverrides.ScalarAndVector", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolOverridesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectVectorParameter(*Material, Material->GetEditorOnlyData()->BaseColor, TEXT("Color"), FLinearColor(0.1f, 0.1f, 0.1f));
	ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Rough"), 0.1f);
	ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->EmissiveColor, TEXT("Glow"), 0.1f);
	CompileMaterial(*Material);

	const FLinearColor SharedColor(0.2f, 0.4f, 0.6f);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());

	// Shared overrides apply to every entry; the entry's value for the same parameter wins.
	Asset->ParameterOverrides.Add(MakeVectorOverride(TEXT("Color"), SharedColor));
	Asset->ParameterOverrides.Add(MakeScalarOverride(TEXT("Rough"), 0.3f));
	Asset->ParameterOverrides.Add(MakeScalarOverride(TEXT("Glow"), 0.5f));

	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Overrides");
	Entry.Material = Material;
	Entry.ParameterOverrides.Add(MakeScalarOverride(TEXT("Rough"), 0.7f));

	FMaterialBakeOutput& ColorOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Color"), false, TC_Default));
	ColorOutput.Channels.Add(MakeRGBMapping(MP_BaseColor));
	FMaterialBakeOutput& MaskOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Mask"), false, TC_Masks));
	MaskOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	MaskOutput.Channels.Add(MakeMapping(MP_EmissiveColor, EMaterialBakeTextureChannel::G));

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	// A linear texture stores the linear color the vector parameter outputs.
	TestAllPixels(*this, TEXT("T_Color"), Result.Textures.FindRef(TEXT("T_Color")), FLinearColor(SharedColor.R, SharedColor.G, SharedColor.B, 1.0f), ByteTolerance);
	TestAllPixels(*this, TEXT("T_Mask"), Result.Textures.FindRef(TEXT("T_Mask")), FLinearColor(0.7f, 0.5f, 0.0f, 1.0f), ByteTolerance);

	// The source material is untouched.
	float Rough = 0.0f;
	Material->GetScalarParameterValue(FHashedMaterialParameterInfo(TEXT("Rough")), Rough);
	TestEqual(TEXT("Source material keeps its default"), Rough, 0.1f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolStaticSwitchTest, "MaterialBakeTool.ParameterOverrides.StaticSwitch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolStaticSwitchTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const float OnValue = 0.8f;
	const float OffValue = 0.2f;

	// Defaults to off, like a material's baking-mode switch.
	UMaterial* Material = NewTestMaterial();
	ConnectStaticSwitch(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, OnValue, OffValue);
	ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->EmissiveColor, TEXT("Glow"), 0.1f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	Asset->ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));

	// A non-static override alongside it goes through the same constant instance.
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Switch");
	Entry.Material = Material;
	Entry.ParameterOverrides.Add(MakeScalarOverride(TEXT("Glow"), 0.6f));
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Switch"), false, TC_Masks));
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	Output.Channels.Add(MakeMapping(MP_EmissiveColor, EMaterialBakeTextureChannel::G));

	const FMaterialBakeResult On = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Switch on: bake succeeded"), On.bSuccess);
	TestAllPixels(*this, TEXT("Switch on"), On.Textures.FindRef(TEXT("T_Switch")), FLinearColor(OnValue, 0.6f, 0.0f, 1.0f), ByteTolerance);

	// Without the override, the material's default permutation is baked.
	Asset->ParameterOverrides.Reset();
	const FMaterialBakeResult Off = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Switch off: bake succeeded"), Off.bSuccess);
	TestAllPixels(*this, TEXT("Switch off"), Off.Textures.FindRef(TEXT("T_Switch")), FLinearColor(OffValue, 0.6f, 0.0f, 1.0f), ByteTolerance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolOverrideValidationTest, "MaterialBakeTool.Validation.ParameterOverrides", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolOverrideValidationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	ConnectScalarParameter(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Rough"), 0.1f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_Rough")));

	const auto HasMessage = [](const FValidationResult& Validation, bool bIsError, const TCHAR* Text)
	{
		return Validation.Messages.ContainsByPredicate([bIsError, Text](const FValidationMessage& Message)
		{
			return Message.bIsError == bIsError && Message.Text.ToString().Contains(Text);
		});
	};

	// A parameter the material doesn't have is a warning: the override would do nothing.
	Asset->Entries[0].ParameterOverrides = { MakeScalarOverride(TEXT("NotAParameter"), 0.5f) };
	TestTrue(TEXT("Unknown parameter warns"), HasMessage(ValidateBakeAsset(*Asset, false), false, TEXT("has no Scalar parameter 'NotAParameter'")));

	// The same parameter twice in one list is ambiguous.
	Asset->Entries[0].ParameterOverrides = { MakeScalarOverride(TEXT("Rough"), 0.5f), MakeScalarOverride(TEXT("Rough"), 0.6f) };
	TestTrue(TEXT("Duplicate override is an error"), HasMessage(ValidateBakeAsset(*Asset, false), true, TEXT("parameter 'Rough' is overridden more than once")));

	// A chained input nobody produces.
	Asset->Entries[0].ParameterOverrides = { MakeBakeOutputOverride(TEXT("Rough"), TEXT("T_Nowhere")) };
	TestTrue(TEXT("Unknown bake output is an error"), HasMessage(ValidateBakeAsset(*Asset, false), true, TEXT("references bake output 'T_Nowhere', which no entry produces")));

	// An entry can't consume its own output, including through a shared override.
	Asset->Entries[0].ParameterOverrides.Reset();
	Asset->ParameterOverrides = { MakeBakeOutputOverride(TEXT("Rough"), TEXT("T_Rough")) };
	TestTrue(TEXT("Self-reference is an error"), HasMessage(ValidateBakeAsset(*Asset, false), true, TEXT("uses its own output 'T_Rough'")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolOutputDimensionsTest, "MaterialBakeTool.Validation.OutputDimensions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolOutputDimensionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	const int32 MaxBakeTextureSize = IMaterialBakingModule::GetMaxBakeTextureSize();
	TestTrue(TEXT("Maximum bake texture size is positive"), MaxBakeTextureSize > 0);

	const auto ValidateDimensions = [](FIntPoint Size, EMaterialBakeRenderSize RenderSizeMode, FIntPoint RenderSize)
	{
		FMaterialBakeEntry Entry;
		Entry.Name = TEXT("Dimensions");
		FMaterialBakeOutput& Output = Entry.Outputs.AddDefaulted_GetRef();
		Output.Name = TEXT("T_Dimensions");
		Output.Size = Size;
		Output.RenderSizeMode = RenderSizeMode;
		Output.RenderSize = RenderSize;
		Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));

		TArray<FMaterialBakeEntry> Entries;
		Entries.Add(MoveTemp(Entry));
		return ValidateEntries(Entries, TConstArrayView<FMaterialBakeParameterOverride>());
	};
	const auto HasDiagnostic = [](const FValidationResult& Validation, const TCHAR* Text)
	{
		return Validation.Messages.ContainsByPredicate([Text](const FValidationMessage& Message)
		{
			return Message.bIsError && Message.Text.ToString().Contains(Text);
		});
	};

	// Non-positive dimensions report an invalid size without an additional upper-limit error.
	for (const FIntPoint Size : { FIntPoint(0, 8), FIntPoint(8, 0), FIntPoint(-1, 8), FIntPoint(8, -1) })
	{
		const FValidationResult Validation = ValidateDimensions(Size, EMaterialBakeRenderSize::OutputSize, FIntPoint(1, 1));
		TestTrue(FString::Printf(TEXT("Output size %dx%d is invalid"), Size.X, Size.Y),
			HasDiagnostic(Validation, TEXT("output 'T_Dimensions': size ")) && HasDiagnostic(Validation, TEXT("is invalid.")));
		TestFalse(FString::Printf(TEXT("Output size %dx%d has no duplicate limit error"), Size.X, Size.Y), HasDiagnostic(Validation, TEXT("exceeds the maximum bake texture size")));
	}

	for (const FIntPoint Size : { FIntPoint(MaxBakeTextureSize + 1, 8), FIntPoint(8, MaxBakeTextureSize + 1) })
	{
		const FValidationResult Validation = ValidateDimensions(Size, EMaterialBakeRenderSize::OutputSize, FIntPoint(1, 1));
		TestTrue(FString::Printf(TEXT("Output size %dx%d exceeds the limit"), Size.X, Size.Y),
			HasDiagnostic(Validation, TEXT("output 'T_Dimensions': size ")) && HasDiagnostic(Validation, TEXT("exceeds the maximum bake texture size")));
	}

	// A custom render target has the same per-axis range as an output texture.
	for (const FIntPoint RenderSize : { FIntPoint(0, 8), FIntPoint(8, 0), FIntPoint(-1, 8), FIntPoint(8, -1) })
	{
		const FValidationResult Validation = ValidateDimensions(FIntPoint(8, 8), EMaterialBakeRenderSize::Custom, RenderSize);
		TestTrue(FString::Printf(TEXT("Custom render size %dx%d is invalid"), RenderSize.X, RenderSize.Y),
			HasDiagnostic(Validation, TEXT("render size ")) && HasDiagnostic(Validation, TEXT("is invalid.")));
	}
	for (const FIntPoint RenderSize : { FIntPoint(MaxBakeTextureSize + 1, 8), FIntPoint(8, MaxBakeTextureSize + 1) })
	{
		const FValidationResult Validation = ValidateDimensions(FIntPoint(8, 8), EMaterialBakeRenderSize::Custom, RenderSize);
		TestTrue(FString::Printf(TEXT("Custom render size %dx%d exceeds the limit"), RenderSize.X, RenderSize.Y),
			HasDiagnostic(Validation, TEXT("render size ")) && HasDiagnostic(Validation, TEXT("exceeds the maximum bake texture size")));
	}

	// Exact maximums are validation-only: no output texture or render target is allocated.
	const FValidationResult AtMaximum = ValidateDimensions(
		FIntPoint(MaxBakeTextureSize, MaxBakeTextureSize),
		EMaterialBakeRenderSize::Custom,
		FIntPoint(MaxBakeTextureSize, MaxBakeTextureSize));
	TestFalse(TEXT("Maximum output and custom render dimensions are legal"), HasDiagnostic(AtMaximum, TEXT("exceeds the maximum bake texture size")));

	// Output Size and custom Render Size are checked independently; OutputSize ignores the stored custom size.
	const FValidationResult OversizedOutputOnly = ValidateDimensions(
		FIntPoint(MaxBakeTextureSize + 1, 8), EMaterialBakeRenderSize::Custom, FIntPoint(8, 8));
	TestTrue(TEXT("Oversized output is rejected when custom render size is legal"), HasDiagnostic(OversizedOutputOnly, TEXT("output 'T_Dimensions': size ")));
	TestFalse(TEXT("Legal custom render size remains accepted"), HasDiagnostic(OversizedOutputOnly, TEXT("render size ")));

	const FValidationResult OversizedRenderOnly = ValidateDimensions(
		FIntPoint(8, 8), EMaterialBakeRenderSize::Custom, FIntPoint(8, MaxBakeTextureSize + 1));
	TestFalse(TEXT("Legal output size remains accepted"), HasDiagnostic(OversizedRenderOnly, TEXT("output 'T_Dimensions': size ")));
	TestTrue(TEXT("Oversized custom render size is rejected independently"), HasDiagnostic(OversizedRenderOnly, TEXT("render size ")));

	const FValidationResult OutputSizeMode = ValidateDimensions(
		FIntPoint(MaxBakeTextureSize, 8), EMaterialBakeRenderSize::OutputSize, FIntPoint(MaxBakeTextureSize + 1, 8));
	TestFalse(TEXT("OutputSize mode ignores its stored RenderSize"), HasDiagnostic(OutputSizeMode, TEXT("exceeds the maximum bake texture size")));

	const FValidationResult OutputSizeModeTooLarge = ValidateDimensions(
		FIntPoint(MaxBakeTextureSize + 1, 8), EMaterialBakeRenderSize::OutputSize, FIntPoint(8, 8));
	TestTrue(TEXT("OutputSize effective render dimensions are rejected"), HasDiagnostic(OutputSizeModeTooLarge, TEXT("output 'T_Dimensions': size ")));
	int32 NumOutputSizeLimitErrors = 0;
	for (const FValidationMessage& Message : OutputSizeModeTooLarge.Messages)
	{
		if (Message.bIsError && Message.Text.ToString().Contains(TEXT("exceeds the maximum bake texture size")))
		{
			++NumOutputSizeLimitErrors;
		}
	}
	TestEqual(TEXT("OutputSize mode reports one limit error, not duplicate size and render errors"), NumOutputSizeLimitErrors, 1);

	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTextureSettingsTest, "MaterialBakeTool.TextureSettings", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTextureSettingsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Settings");
	Entry.Material = Material;

	FMaterialBakeOutput& NormalOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Normal"), false, TC_Normalmap));
	NormalOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));

	FMaterialBakeOutput& MaskOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Mask"), false, TC_Masks));
	MaskOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));

	// Every setting set away from its default. Virtual textures need mips, so the mip setting is one that has them.
	FMaterialBakeOutput& CustomOutput = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_Custom"), false, TC_Normalmap));
	CustomOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	CustomOutput.bOverrideLODGroup = true;
	CustomOutput.LODGroup = TEXTUREGROUP_CharacterSpecular;
	CustomOutput.bVirtualTextureStreaming = true;
	CustomOutput.MipGenSettings = TMGS_Sharpen2;
	CustomOutput.AddressX = TA_Clamp;
	CustomOutput.AddressY = TA_Mirror;

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	const UTexture2D* Normal = Result.Textures.FindRef(TEXT("T_Normal"));
	const UTexture2D* Mask = Result.Textures.FindRef(TEXT("T_Mask"));
	const UTexture2D* Custom = Result.Textures.FindRef(TEXT("T_Custom"));
	if (!TestNotNull(TEXT("T_Normal"), Normal) || !TestNotNull(TEXT("T_Mask"), Mask) || !TestNotNull(TEXT("T_Custom"), Custom))
	{
		return true;
	}

	TestTrue(TEXT("Normalmap compression derives CharacterNormalMap"), Normal->LODGroup.GetValue() == TEXTUREGROUP_CharacterNormalMap);
	TestTrue(TEXT("Other compression derives Character"), Mask->LODGroup.GetValue() == TEXTUREGROUP_Character);
	TestTrue(TEXT("Default mip settings"), Mask->GetPartial<FTextureBuildData>().MipGenSettings.GetValue() == TMGS_FromTextureGroup);
	TestTrue(TEXT("Default address X"), Mask->AddressX.GetValue() == TA_Wrap);
	TestFalse(TEXT("Default is not virtual texture streaming"), static_cast<bool>(Mask->VirtualTextureStreaming));

	TestTrue(TEXT("Overridden texture group"), Custom->LODGroup.GetValue() == TEXTUREGROUP_CharacterSpecular);
	TestTrue(TEXT("Virtual texture streaming"), static_cast<bool>(Custom->VirtualTextureStreaming));
	TestTrue(TEXT("Mip settings"), Custom->GetPartial<FTextureBuildData>().MipGenSettings.GetValue() == TMGS_Sharpen2);
	TestTrue(TEXT("Address X"), Custom->AddressX.GetValue() == TA_Clamp);
	TestTrue(TEXT("Address Y"), Custom->AddressY.GetValue() == TA_Mirror);

	// The engine forces mips on virtual textures, so validation warns about asking for none.
	Asset->Entries[0].Outputs[2].MipGenSettings = TMGS_NoMipmaps;
	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("Virtual texture without mips: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	TestEqual(TEXT("Virtual texture without mips: warnings"), NumWarnings, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolOutputPathTest, "MaterialBakeTool.Validation.OutputPath", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolOutputPathTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_OutputPath")));
	Asset->OutputPath.Path = TEXT("/MaterialBakeToolTestsNotAMount/Textures");

	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("Unmounted path: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);

	AddExpectedError(TEXT("isn't a writable content path"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	const FMaterialBakeResult Written = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
	TestFalse(TEXT("Writing to an unmounted path fails"), Written.bSuccess);

	// An in-memory bake doesn't write assets, so OutputPath doesn't matter.
	const FMaterialBakeResult InMemory = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("In-memory bake ignores OutputPath"), InMemory.bSuccess);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingGraphBaseTest, "MaterialBakeTool.MissingGraph.BaseMaterial", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolMissingGraphBaseTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_MissingBase")));

	const UObject* Missing[] = { Material };
	FScopedSimulateMissingGraph Simulate(Missing);
	TestMissingGraphFailsCleanly(*this, *Asset, FString::Printf(TEXT("material '%s' has no editor-only graph"), *Material->GetPathName()), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingGraphInstanceTest, "MaterialBakeTool.MissingGraph.InstanceBaseMaterial", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolMissingGraphInstanceTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, 0.5f);
	CompileMaterial(*Material);
	UMaterialInstanceConstant* Instance = NewTestInstance(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Instance, TEXT("T_MissingInstanceBase")));

	// The error names the base material, which is what's missing, and the instance that uses it.
	const UObject* Missing[] = { Material };
	FScopedSimulateMissingGraph Simulate(Missing);
	TestMissingGraphFailsCleanly(*this, *Asset, FString::Printf(TEXT("base material '%s' (of '%s') has no editor-only graph"), *Material->GetPathName(), *Instance->GetPathName()), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingGraphFunctionTest, "MaterialBakeTool.MissingGraph.Function", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolMissingGraphFunctionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterialFunction* Function = NewConstantFunction(0.5f);
	UMaterial* Material = NewTestMaterial();
	ConnectFunctionCall(*Material, Material->GetEditorOnlyData()->Roughness, *Function);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_MissingFunction")));

	const UObject* Missing[] = { Function };
	FScopedSimulateMissingGraph Simulate(Missing);
	TestMissingGraphFailsCleanly(*this, *Asset, FString::Printf(TEXT("material function '%s', used by '%s', has no editor-only graph"), *Function->GetPathName(), *Material->GetPathName()), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingGraphStaticSwitchTest, "MaterialBakeTool.MissingGraph.StaticSwitch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolMissingGraphStaticSwitchTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	ConnectStaticSwitch(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, 0.8f, 0.2f);
	CompileMaterial(*Material);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_MissingSwitch")));
	Asset->ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));

	// Both the missing graph and the static switch that needs it are reported.
	const UObject* Missing[] = { Material };
	FScopedSimulateMissingGraph Simulate(Missing);
	AddExpectedError(TEXT("has no editor-only graph"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	TestMissingGraphFailsCleanly(*this, *Asset, FString::Printf(TEXT("static switch overrides need base material '%s'"), *Material->GetPathName()), 2);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMissingGraphCounterfactualTest, "MaterialBakeTool.MissingGraph.Counterfactual", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolMissingGraphCounterfactualTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// The same fixtures as the MissingGraph tests, without simulating anything: each validates and
	// bakes, so those tests fail because of the simulated missing graph rather than the fixture.
	const float Value = 0.5f;

	UMaterial* Material = NewTestMaterial();
	ConnectConstant(*Material, Material->GetEditorOnlyData()->Roughness, Value);
	CompileMaterial(*Material);

	UMaterialFunction* Function = NewConstantFunction(Value);
	UMaterial* FunctionMaterial = NewTestMaterial();
	ConnectFunctionCall(*FunctionMaterial, FunctionMaterial->GetEditorOnlyData()->Roughness, *Function);
	CompileMaterial(*FunctionMaterial);

	UMaterial* SwitchMaterial = NewTestMaterial();
	ConnectStaticSwitch(*SwitchMaterial, SwitchMaterial->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, Value, 0.2f);
	CompileMaterial(*SwitchMaterial);

	struct FCase
	{
		const TCHAR* Name;
		UMaterialInterface* Material;
		bool bStaticSwitch;
	};
	const FCase Cases[] =
	{
		{ TEXT("Base material"), Material, false },
		{ TEXT("Instance"), NewTestInstance(*Material), false },
		{ TEXT("Function"), FunctionMaterial, false },
		{ TEXT("Static switch"), SwitchMaterial, true }
	};

	for (const FCase& Case : Cases)
	{
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Case.Material, TEXT("T_Counterfactual")));
		if (Case.bStaticSwitch)
		{
			Asset->ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));
		}

		int32 NumErrors = 0;
		int32 NumWarnings = 0;
		TestTrue(*FString::Printf(TEXT("%s: data validation"), Case.Name), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(*FString::Printf(TEXT("%s: bake succeeded"), Case.Name), Result.bSuccess);
		TestAllPixelsRed(*this, Case.Name, Result.Textures.FindRef(TEXT("T_Counterfactual")), Value, ByteTolerance);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetMaterialInMemoryTest, "MaterialBakeTool.TargetMaterial.InMemory", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTargetMaterialInMemoryTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor Color(0.2f, 0.4f, 0.6f);
	const float SourceTiling = 0.7f;

	// The source has a Tiling parameter for the target material to copy.
	UMaterial* Source = NewTestMaterial();
	ConnectConstant3(*Source, Source->GetEditorOnlyData()->BaseColor, Color);
	ConnectScalarParameter(*Source, Source->GetEditorOnlyData()->Roughness, TEXT("Tiling"), SourceTiling);
	CompileMaterial(*Source);

	UMaterial* Parent = NewTargetParentMaterial();

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Source");
	Entry.Material = Source;
	Entry.Outputs.Add(MakeColorOutput(TEXT("T_Color")));
	Entry.TargetMaterial.Parent = Parent;
	Entry.TargetMaterial.Name = TEXT("MI_Baked");
	Entry.TargetMaterial.ParametersToCopy.Add(FMaterialParameterInfo(TEXT("Tiling")));
	Entry.TargetMaterial.ParameterValues.Add(MakeBakeOutputOverride(TEXT("ColorMap"), TEXT("T_Color")));
	Entry.TargetMaterial.ParameterValues.Add(MakeScalarOverride(TEXT("Specular Amount"), 0.25f));

	UPackage* OuterPackage = CreatePackage(*FString::Printf(TEXT("/Temp/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString()));
	OuterPackage->SetFlags(RF_Transient);
	TStrongObjectPtr<UObject> Outer(OuterPackage);
	FMaterialBakeOptions Options = InMemoryOptions();
	Options.Outer = Outer.Get();

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	UMaterialInstanceConstant* Instance = Result.Materials.FindRef(TEXT("MI_Baked"));
	UTexture2D* ColorTexture = Result.Textures.FindRef(TEXT("T_Color"));
	if (!TestNotNull(TEXT("Target material"), Instance) || !TestNotNull(TEXT("Baked texture"), ColorTexture))
	{
		return true;
	}

	TestTrue(TEXT("Instance is owned by the given outer"), Instance->GetOuter() == Outer.Get());
	TestTrue(TEXT("Instance is transient"), Instance->HasAnyFlags(RF_Transient));
	TestTrue(TEXT("Instance's parent"), Instance->Parent == Parent);

	UTexture* AssignedTexture = nullptr;
	TestTrue(TEXT("ColorMap is set"), Instance->GetTextureParameterValue(FMaterialParameterInfo(TEXT("ColorMap")), AssignedTexture, /*bOveriddenOnly*/ true));
	TestTrue(TEXT("ColorMap is the baked texture"), AssignedTexture == ColorTexture);

	float Tiling = 0.0f;
	TestTrue(TEXT("Tiling is set"), Instance->GetScalarParameterValue(FMaterialParameterInfo(TEXT("Tiling")), Tiling, /*bOveriddenOnly*/ true));
	TestEqual(TEXT("Tiling is copied from the source"), Tiling, SourceTiling);

	float Specular = 0.0f;
	TestTrue(TEXT("Specular Amount is set"), Instance->GetScalarParameterValue(FMaterialParameterInfo(TEXT("Specular Amount")), Specular, /*bOveriddenOnly*/ true));
	TestEqual(TEXT("Specular Amount is the explicit value"), Specular, 0.25f);

	// The instance renders with the baked texture and the copied value.
	TStrongObjectPtr<UMaterialBakeAsset> Check(NewColorAndRoughnessBakeAsset(Instance));
	const FMaterialBakeResult CheckResult = UE::MaterialBakeTool::BakeAsset(*Check, InMemoryOptions());
	TestTrue(TEXT("Baking the instance succeeded"), CheckResult.bSuccess);
	TestAllPixels(*this, TEXT("Instance BaseColor"), CheckResult.Textures.FindRef(TEXT("T_CheckColor")), FLinearColor(Color.R, Color.G, Color.B, 1.0f), 2.0f * ByteTolerance);
	TestAllPixelsRed(*this, TEXT("Instance Roughness"), CheckResult.Textures.FindRef(TEXT("T_CheckRoughness")), SourceTiling, ByteTolerance);

	// In memory, each bake creates a new instance.
	const FMaterialBakeResult Second = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
	TestTrue(TEXT("Repeated bakes create separate instances"), Second.Materials.FindRef(TEXT("MI_Baked")) != Instance);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetMaterialCopyAllTest, "MaterialBakeTool.TargetMaterial.CopyAllNumericalParameters", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTargetMaterialCopyAllTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor SourceColor(0.1f, 0.2f, 0.3f);

	UMaterial* Source = NewTestMaterial();
	ConnectScalarParameter(*Source, Source->GetEditorOnlyData()->Roughness, TEXT("Differs"), 0.3f);
	ConnectScalarParameter(*Source, Source->GetEditorOnlyData()->Metallic, TEXT("Same"), 0.5f);
	ConnectVectorParameter(*Source, Source->GetEditorOnlyData()->BaseColor, TEXT("Tint"), SourceColor);
	CompileMaterial(*Source);

	// "OnlyInParent" has nothing to copy from. "Same" matches the source, so it isn't overridden.
	UMaterial* Parent = NewTestMaterial();
	ConnectScalarParameter(*Parent, Parent->GetEditorOnlyData()->Roughness, TEXT("Differs"), 0.1f);
	ConnectScalarParameter(*Parent, Parent->GetEditorOnlyData()->Metallic, TEXT("Same"), 0.5f);
	ConnectVectorParameter(*Parent, Parent->GetEditorOnlyData()->BaseColor, TEXT("Tint"), FLinearColor(0.9f, 0.9f, 0.9f));
	ConnectScalarParameter(*Parent, Parent->GetEditorOnlyData()->Specular, TEXT("OnlyInParent"), 0.4f);
	CompileMaterial(*Parent);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Source, TEXT("T_Rough")));
	FMaterialBakeTargetMaterial& Target = Asset->Entries[0].TargetMaterial;
	Target.Parent = Parent;
	Target.Name = TEXT("MI_CopyAll");
	Target.bCopyAllNumericalParameters = true;

	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	const UMaterialInstanceConstant* Instance = Result.Materials.FindRef(TEXT("MI_CopyAll"));
	if (!TestNotNull(TEXT("Target material"), Instance))
	{
		return true;
	}

	float Differs = 0.0f;
	TestTrue(TEXT("Differing scalar is overridden"), Instance->GetScalarParameterValue(FMaterialParameterInfo(TEXT("Differs")), Differs, /*bOveriddenOnly*/ true));
	TestEqual(TEXT("Differing scalar value"), Differs, 0.3f);

	FLinearColor Tint;
	TestTrue(TEXT("Differing vector is overridden"), Instance->GetVectorParameterValue(FMaterialParameterInfo(TEXT("Tint")), Tint, /*bOveriddenOnly*/ true));
	TestTrue(TEXT("Differing vector value"), Tint.Equals(SourceColor));

	TestFalse(TEXT("Equal scalar isn't overridden"), HasScalarOverride(*Instance, TEXT("Same")));
	TestFalse(TEXT("Parent-only scalar isn't overridden"), HasScalarOverride(*Instance, TEXT("OnlyInParent")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetMaterialCopyStaticTest, "MaterialBakeTool.TargetMaterial.CopyStaticSwitch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTargetMaterialCopyStaticTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	constexpr float OnValue = 0.8f;
	constexpr float OffValue = 0.2f;

	// The source turns the switch on; the parent leaves it off by default.
	UMaterial* Source = NewTestMaterial();
	ConnectStaticSwitch(*Source, Source->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), true, OnValue, OffValue);
	CompileMaterial(*Source);

	UMaterial* Parent = NewTestMaterial();
	ConnectStaticSwitch(*Parent, Parent->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, OnValue, OffValue);
	CompileMaterial(*Parent);

	const auto NewAsset = [Source, Parent]()
	{
		UMaterialBakeAsset* Asset = NewRoughnessBakeAsset(Source, TEXT("T_Rough"));
		FMaterialBakeTargetMaterial& Target = Asset->Entries[0].TargetMaterial;
		Target.Parent = Parent;
		Target.Name = TEXT("MI_CopyStatic");
		Target.ParametersToCopy.Add(FMaterialParameterInfo(TEXT("Bake ON")));
		return Asset;
	};

	// The roughness the instance renders shows which permutation it compiled.
	const auto TestRenderedRoughness = [this](const TCHAR* What, const FMaterialBakeResult& Result, float Expected)
	{
		UMaterialInstanceConstant* Instance = Result.Materials.FindRef(TEXT("MI_CopyStatic"));
		if (TestNotNull(What, Instance))
		{
			TStrongObjectPtr<UMaterialBakeAsset> Check(NewColorAndRoughnessBakeAsset(Instance));
			const FMaterialBakeResult CheckResult = UE::MaterialBakeTool::BakeAsset(*Check, InMemoryOptions());
			TestAllPixelsRed(*this, What, CheckResult.Textures.FindRef(TEXT("T_CheckRoughness")), Expected, ByteTolerance);
		}
	};

	int32 NumErrors = 0;
	int32 NumWarnings = 0;

	{
		// A copied switch selects the new permutation on its own, without any explicit static values.
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		TestTrue(TEXT("Copied switch: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
		TestEqual(TEXT("Copied switch: no warnings"), NumWarnings, 0);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Copied switch: bake succeeds"), Result.bSuccess);
		TestRenderedRoughness(TEXT("Copied switch Roughness"), Result, OnValue);
	}

	{
		// Explicit values are applied after copied ones, so they win.
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].TargetMaterial.ParameterValues.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), false));

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Explicit switch: bake succeeds"), Result.bSuccess);
		TestRenderedRoughness(TEXT("Explicit switch Roughness"), Result, OffValue);
	}

	{
		// Without the parent's graph the permutation can't compile, and validation reports that.
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		const UObject* Missing[] = { Parent };
		FScopedSimulateMissingGraph Simulate(Missing);
		TestTrue(TEXT("Parent without graph: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);

		AddExpectedError(TEXT("static parameter values need base material"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestFalse(TEXT("Parent without graph: bake fails"), Result.bSuccess);
		TestEqual(TEXT("Parent without graph: no instance"), Result.Materials.Num(), 0);
	}

	{
		// A copied value equal to the parent's wouldn't change the permutation, so it isn't set and the
		// parent's graph isn't needed.
		UMaterial* OnParent = NewTestMaterial();
		ConnectStaticSwitch(*OnParent, OnParent->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), true, OnValue, OffValue);
		CompileMaterial(*OnParent);

		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].TargetMaterial.Parent = OnParent;
		const UObject* Missing[] = { OnParent };
		FScopedSimulateMissingGraph Simulate(Missing);
		TestTrue(TEXT("Equal switch, parent without graph: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Equal switch, parent without graph: bake succeeds"), Result.bSuccess);
		const UMaterialInstanceConstant* Instance = Result.Materials.FindRef(TEXT("MI_CopyStatic"));
		if (TestNotNull(TEXT("Equal switch instance"), Instance))
		{
			FMaterialParameterMetadata Override;
			TestFalse(TEXT("Equal switch isn't overridden"), Instance->GetParameterValue(EMaterialParameterType::StaticSwitch,
				FMemoryImageMaterialParameterInfo(FMaterialParameterInfo(TEXT("Bake ON"))), Override, EMaterialGetParameterValueFlags::CheckInstanceOverrides));
		}
	}

	{
		// A parent parameter of the same name but another type can't take the copied value, so it isn't
		// set and the parent's graph isn't needed.
		UMaterial* ScalarParent = NewTestMaterial();
		ConnectScalarParameter(*ScalarParent, ScalarParent->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), OffValue);
		CompileMaterial(*ScalarParent);

		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].TargetMaterial.Parent = ScalarParent;
		const UObject* Missing[] = { ScalarParent };
		FScopedSimulateMissingGraph Simulate(Missing);
		const FValidationResult Validation = ValidateBakeAsset(*Asset, /*bWillWriteAssets*/ false);
		TestFalse(TEXT("Parent with a scalar of the same name: no graph needed"), Validation.HasErrors());
		const bool bWarned = Validation.Messages.ContainsByPredicate([](const FValidationMessage& Message)
		{
			return !Message.bIsError && Message.Text.ToString().Contains(TEXT("has no static switch parameter 'Bake ON'"));
		});
		TestTrue(TEXT("Parent with a scalar of the same name: warning"), bWarned);
	}

	{
		// A re-bake into an existing asset drops a static value that's no longer copied, along with its
		// permutation, so it needs no compile and the parent's graph isn't needed.
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->OutputPath.Path = FString::Printf(TEXT("/Game/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString());

		const FMaterialBakeResult First = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
		TestTrue(TEXT("Written switch: first bake succeeds"), First.bSuccess);
		UMaterialInstanceConstant* Instance = First.Materials.FindRef(TEXT("MI_CopyStatic"));
		if (!TestNotNull(TEXT("Written switch instance"), Instance))
		{
			DiscardWrittenAssets(First);
			return true;
		}
		TestTrue(TEXT("Written switch: first bake has a static permutation"), Instance->bHasStaticPermutationResource);
		TestRenderedRoughness(TEXT("Written switch Roughness"), First, OnValue);

		Asset->Entries[0].TargetMaterial.ParametersToCopy.Reset();
		FMaterialBakeResult Second;
		{
			const UObject* Missing[] = { Parent };
			FScopedSimulateMissingGraph Simulate(Missing);
			Second = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
		}
		TestTrue(TEXT("Re-bake without the switch, parent without graph: bake succeeds"), Second.bSuccess);
		TestTrue(TEXT("Re-bake without the switch: updates the existing instance"), Second.Materials.FindRef(TEXT("MI_CopyStatic")) == Instance);

		FMaterialParameterMetadata Override;
		TestFalse(TEXT("Re-bake without the switch: switch isn't overridden"), Instance->GetParameterValue(EMaterialParameterType::StaticSwitch,
			FMemoryImageMaterialParameterInfo(FMaterialParameterInfo(TEXT("Bake ON"))), Override, EMaterialGetParameterValueFlags::CheckInstanceOverrides));
		TestFalse(TEXT("Re-bake without the switch: no static permutation"), Instance->bHasStaticPermutationResource);
		TestRenderedRoughness(TEXT("Re-bake without the switch Roughness"), Second, OffValue);

		DiscardWrittenAssets(Second);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetMaterialWriteTest, "MaterialBakeTool.TargetMaterial.WriteAssetsUpdatesInPlace", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTargetMaterialWriteTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Parent = NewTargetParentMaterial();

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	Asset->OutputPath.Path = FString::Printf(TEXT("/Game/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("Source");
	Entry.Material = NewColorMaterial(FLinearColor(0.2f, 0.4f, 0.6f));
	Entry.Outputs.Add(MakeColorOutput(TEXT("T_Color")));
	Entry.TargetMaterial.Parent = Parent;
	Entry.TargetMaterial.Name = TEXT("MI_Written");
	Entry.TargetMaterial.ParameterValues.Add(MakeBakeOutputOverride(TEXT("ColorMap"), TEXT("T_Color")));
	Entry.TargetMaterial.ParameterValues.Add(MakeScalarOverride(TEXT("Specular Amount"), 0.25f));

	const FMaterialBakeResult First = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
	TestTrue(TEXT("First bake succeeded"), First.bSuccess);

	UMaterialInstanceConstant* Instance = First.Materials.FindRef(TEXT("MI_Written"));
	UTexture2D* ColorTexture = First.Textures.FindRef(TEXT("T_Color"));
	if (!TestNotNull(TEXT("Target material"), Instance) || !TestNotNull(TEXT("Baked texture"), ColorTexture))
	{
		DiscardWrittenAssets(First);
		return true;
	}

	const FString PackageName = Asset->OutputPath.Path / TEXT("MI_Written");
	TestTrue(TEXT("Instance is in its own package under OutputPath"), Instance->GetPackage() == FindPackage(nullptr, *PackageName));
	TestTrue(TEXT("Instance is a public, standalone asset"), Instance->HasAllFlags(RF_Public | RF_Standalone));
	TestTrue(TEXT("Instance's package is dirty"), Instance->GetPackage()->IsDirty());

	UTexture* AssignedTexture = nullptr;
	Instance->GetTextureParameterValue(FMaterialParameterInfo(TEXT("ColorMap")), AssignedTexture, /*bOveriddenOnly*/ true);
	TestTrue(TEXT("ColorMap is the written texture asset"), AssignedTexture == ColorTexture);
	TestTrue(TEXT("Specular Amount is set"), HasScalarOverride(*Instance, TEXT("Specular Amount")));

	// Without the explicit value, a re-bake updates the same asset and the value goes back to the parent's.
	Asset->Entries[0].TargetMaterial.ParameterValues.RemoveAt(1);
	const FMaterialBakeResult Second = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
	TestTrue(TEXT("Second bake succeeded"), Second.bSuccess);
	TestTrue(TEXT("Re-bake updates the existing instance"), Second.Materials.FindRef(TEXT("MI_Written")) == Instance);
	TestTrue(TEXT("Re-bake updates the existing texture"), Second.Textures.FindRef(TEXT("T_Color")) == ColorTexture);
	TestFalse(TEXT("A value no longer set is cleared"), HasScalarOverride(*Instance, TEXT("Specular Amount")));

	AssignedTexture = nullptr;
	Instance->GetTextureParameterValue(FMaterialParameterInfo(TEXT("ColorMap")), AssignedTexture, /*bOveriddenOnly*/ true);
	TestTrue(TEXT("ColorMap is still set after the re-bake"), AssignedTexture == ColorTexture);

	DiscardWrittenAssets(Second);
	return true;
}

namespace UE::MaterialBakeTool::Private
{
	extern int32 GNumRenderBatchesForTests;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolFailedStaticPermutationTest, "MaterialBakeTool.Compilation.FailedStaticPermutationDoesNotWriteAssets", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolFailedStaticPermutationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewTestMaterial();
	UMaterialExpressionConstant4Vector* Vector = NewObject<UMaterialExpressionConstant4Vector>(Material);
	Vector->Constant = FLinearColor(0.2f, 0.3f, 0.4f, 1.0f);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Vector);
	UMaterialExpressionConstant* Scalar = NewConstant(*Material, 0.1f);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Scalar);
	UMaterialExpressionAppendVector* InvalidExpression = NewObject<UMaterialExpressionAppendVector>(Material);
	InvalidExpression->A.Connect(0, Vector);
	InvalidExpression->B.Connect(0, Scalar);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(InvalidExpression);

	UMaterialExpressionConstant* ValidExpression = NewConstant(*Material, 0.4f);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(ValidExpression);

	UMaterialExpressionStaticSwitchParameter* Switch = NewObject<UMaterialExpressionStaticSwitchParameter>(Material);
	Switch->ParameterName = TEXT("Bake Invalid Branch");
	Switch->DefaultValue = false;
	Switch->ExpressionGUID = FGuid::NewGuid();
	Switch->A.Connect(0, InvalidExpression);
	Switch->B.Connect(0, ValidExpression);
	Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Switch);
	Material->GetEditorOnlyData()->Roughness.Connect(0, Switch);
	CompileMaterial(*Material);
	const FMaterialResource* BaseResource = Material->GetMaterialResource(GMaxRHIShaderPlatform);
	if (!TestNotNull(TEXT("Valid default static-switch material resource"), BaseResource))
	{
		return true;
	}
	if (!TestTrue(TEXT("Default false branch translates without errors"), BaseResource->GetCompileErrors().IsEmpty()))
	{
		return true;
	}

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	Asset->OutputPath.Path = FString::Printf(TEXT("/Game/MaterialBakeToolTests_%s"), *FGuid::NewGuid().ToString());
	FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
	Entry.Name = TEXT("InvalidPermutation");
	Entry.Material = Material;
	FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_FailedPermutation"), false, TC_Masks));
	Output.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	Entry.ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Bake Invalid Branch"), true));
	Entry.TargetMaterial.Parent = Material;
	Entry.TargetMaterial.Name = TEXT("MI_FailedPermutation");

	const int32 RenderBatchesBefore = GNumRenderBatchesForTests;
	AddExpectedError(TEXT("Entry 'InvalidPermutation'"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, FMaterialBakeOptions());
	TestFalse(TEXT("Failed static permutation fails the bake"), Result.bSuccess);
	TestTrue(TEXT("Diagnostic identifies the entry and shader failure"), Result.Errors.ContainsByPredicate([](const FString& Error)
	{
		return Error.Contains(TEXT("Entry 'InvalidPermutation'")) && Error.Contains(TEXT("shader"));
	}));
	TestTrue(TEXT("Failed entry produces no texture or target material"), Result.Textures.IsEmpty() && Result.Materials.IsEmpty());
	TestEqual(TEXT("Failed permutation is rejected before rendering"), GNumRenderBatchesForTests, RenderBatchesBefore);

	const FString TexturePackageName = Asset->OutputPath.Path / TEXT("T_FailedPermutation");
	const FString MaterialPackageName = Asset->OutputPath.Path / TEXT("MI_FailedPermutation");
	TestNull(TEXT("Failed output creates no texture package"), FindPackage(nullptr, *TexturePackageName));
	TestNull(TEXT("Failed entry creates no material package"), FindPackage(nullptr, *MaterialPackageName));

	IAssetRegistry& AssetRegistry = FAssetRegistryModule::GetRegistry();
	const FAssetData TextureAsset = AssetRegistry.GetAssetByObjectPath(FSoftObjectPath(TexturePackageName + TEXT(".T_FailedPermutation")));
	const FAssetData MaterialAsset = AssetRegistry.GetAssetByObjectPath(FSoftObjectPath(MaterialPackageName + TEXT(".MI_FailedPermutation")));
	TestFalse(TEXT("Failed output is not registered as an asset"), TextureAsset.IsValid());
	TestFalse(TEXT("Failed target material is not registered as an asset"), MaterialAsset.IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetMaterialValidationTest, "MaterialBakeTool.Validation.TargetMaterial", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolTargetMaterialValidationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Source = NewColorMaterial(FLinearColor(0.2f, 0.4f, 0.6f));
	UMaterial* Parent = NewTargetParentMaterial();

	const auto NewAsset = [Source, Parent]()
	{
		UMaterialBakeAsset* Asset = NewBakeAsset();
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = TEXT("Source");
		Entry.Material = Source;
		Entry.Outputs.Add(MakeColorOutput(TEXT("T_Color")));
		Entry.TargetMaterial.Parent = Parent;
		Entry.TargetMaterial.Name = TEXT("MI_Validation");
		Entry.TargetMaterial.ParameterValues.Add(MakeBakeOutputOverride(TEXT("ColorMap"), TEXT("T_Color")));
		return Asset;
	};

	int32 NumErrors = 0;
	int32 NumWarnings = 0;

	{
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		TestTrue(TEXT("Valid target: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	}

	{
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].TargetMaterial.Name = NAME_None;
		TestTrue(TEXT("No name: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
	}

	{
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].TargetMaterial.Name = TEXT("T_Color");
		TestTrue(TEXT("Name collides with an output: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
	}

	{
		// A saved instance can't reference a texture that isn't saved, but an in-memory one can.
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewAsset());
		Asset->Entries[0].Outputs[0].bTransient = true;
		TestTrue(TEXT("Uses transient output: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);

		const FMaterialBakeResult InMemory = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Uses transient output: in-memory bake succeeds"), InMemory.bSuccess);
		TestNotNull(TEXT("Uses transient output: in-memory instance"), InMemory.Materials.FindRef(TEXT("MI_Validation")).Get());
	}

	// Static switch values on the target need the parent's graph.
	UMaterial* SwitchParent = NewTestMaterial();
	ConnectStaticSwitch(*SwitchParent, SwitchParent->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, 0.8f, 0.2f);
	CompileMaterial(*SwitchParent);

	TStrongObjectPtr<UMaterialBakeAsset> SwitchAsset(NewAsset());
	FMaterialBakeTargetMaterial& SwitchTarget = SwitchAsset->Entries[0].TargetMaterial;
	SwitchTarget.Parent = SwitchParent;
	SwitchTarget.ParameterValues.Reset();
	SwitchTarget.ParameterValues.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));

	{
		const UObject* Missing[] = { SwitchParent };
		FScopedSimulateMissingGraph Simulate(Missing);
		TestTrue(TEXT("Static switch on parent without graph: data validation"), RunDataValidation(*SwitchAsset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);

		AddExpectedError(TEXT("static parameter values need base material"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*SwitchAsset, InMemoryOptions());
		TestFalse(TEXT("Static switch on parent without graph: bake fails"), Result.bSuccess);
		TestEqual(TEXT("Static switch on parent without graph: no instance"), Result.Materials.Num(), 0);
		TestEqual(TEXT("Static switch on parent without graph: nothing baked"), Result.Textures.Num(), 0);
	}

	// With the graph available, the switch value is compiled into the instance and renders.
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*SwitchAsset, InMemoryOptions());
	TestTrue(TEXT("Static switch on parent with graph: bake succeeds"), Result.bSuccess);
	UMaterialInstanceConstant* Instance = Result.Materials.FindRef(TEXT("MI_Validation"));
	if (TestNotNull(TEXT("Static switch instance"), Instance))
	{
		TStrongObjectPtr<UMaterialBakeAsset> Check(NewColorAndRoughnessBakeAsset(Instance));
		const FMaterialBakeResult CheckResult = UE::MaterialBakeTool::BakeAsset(*Check, InMemoryOptions());
		TestAllPixelsRed(*this, TEXT("Static switch instance Roughness"), CheckResult.Textures.FindRef(TEXT("T_CheckRoughness")), 0.8f, ByteTolerance);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolEntryNamesTest, "MaterialBakeTool.Options.EntryNames", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolEntryNamesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Consumer = NewTestMaterial();
	ConnectTextureParameter(*Consumer, Consumer->GetEditorOnlyData()->BaseColor, TEXT("Input"), NewLinearTexture(FColor(0, 0, 0, 255)));
	CompileMaterial(*Consumer);

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());

	// Producer -> Consumer through a parameter override; Producer -> Targeted through a target material value.
	FMaterialBakeEntry& ProducerEntry = Asset->Entries.AddDefaulted_GetRef();
	ProducerEntry.Name = TEXT("Producer");
	ProducerEntry.Material = NewColorMaterial(FLinearColor(0.2f, 0.4f, 0.6f));
	FMaterialBakeOutput& Intermediate = ProducerEntry.Outputs.Add_GetRef(MakeColorOutput(TEXT("T_Intermediate")));
	Intermediate.bTransient = true;

	FMaterialBakeEntry& ConsumerEntry = Asset->Entries.AddDefaulted_GetRef();
	ConsumerEntry.Name = TEXT("Consumer");
	ConsumerEntry.Material = Consumer;
	ConsumerEntry.ParameterOverrides.Add(MakeBakeOutputOverride(TEXT("Input"), TEXT("T_Intermediate")));
	ConsumerEntry.Outputs.Add(MakeColorOutput(TEXT("T_Final")));

	FMaterialBakeEntry& TargetedEntry = Asset->Entries.AddDefaulted_GetRef();
	TargetedEntry.Name = TEXT("Targeted");
	TargetedEntry.Material = NewRoughnessMaterial(0.3f);
	TargetedEntry.Outputs.Add(MakeOutput(TEXT("T_Targeted"), false, TC_Masks));
	TargetedEntry.Outputs[0].Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
	TargetedEntry.TargetMaterial.Parent = NewTargetParentMaterial();
	TargetedEntry.TargetMaterial.Name = TEXT("MI_Targeted");
	TargetedEntry.TargetMaterial.ParameterValues.Add(MakeBakeOutputOverride(TEXT("ColorMap"), TEXT("T_Intermediate")));

	FMaterialBakeEntry& IndependentEntry = Asset->Entries.AddDefaulted_GetRef();
	IndependentEntry.Name = TEXT("Independent");
	IndependentEntry.Material = NewRoughnessMaterial(0.5f);
	IndependentEntry.Outputs.Add(MakeOutput(TEXT("T_Independent"), false, TC_Masks));
	IndependentEntry.Outputs[0].Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));

	{
		FMaterialBakeOptions Options = InMemoryOptions();
		Options.EntryNames.Add(TEXT("Consumer"));
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestTrue(TEXT("Consumer: bake succeeded"), Result.bSuccess);
		TestTrue(TEXT("Consumer: its output is baked"), Result.Textures.Contains(TEXT("T_Final")));
		TestTrue(TEXT("Consumer: the producer it uses is baked"), Result.Textures.Contains(TEXT("T_Intermediate")));
		TestFalse(TEXT("Consumer: other entries aren't baked"), Result.Textures.Contains(TEXT("T_Targeted")) || Result.Textures.Contains(TEXT("T_Independent")));
		TestEqual(TEXT("Consumer: no target materials"), Result.Materials.Num(), 0);
		TestAllPixels(*this, TEXT("Consumer: T_Final"), Result.Textures.FindRef(TEXT("T_Final")), FLinearColor(0.2f, 0.4f, 0.6f, 1.0f), 2.0f * ByteTolerance);
	}

	{
		FMaterialBakeOptions Options = InMemoryOptions();
		Options.EntryNames.Add(TEXT("Targeted"));
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestTrue(TEXT("Targeted: bake succeeded"), Result.bSuccess);
		TestTrue(TEXT("Targeted: the producer its target material uses is baked"), Result.Textures.Contains(TEXT("T_Intermediate")));
		TestFalse(TEXT("Targeted: the consumer isn't baked"), Result.Textures.Contains(TEXT("T_Final")));
		TestTrue(TEXT("Targeted: its target material is created"), Result.Materials.Contains(TEXT("MI_Targeted")));
	}

	{
		FMaterialBakeOptions Options = InMemoryOptions();
		Options.EntryNames.Add(TEXT("NotAnEntry"));
		AddExpectedError(TEXT("Entry 'NotAnEntry' was selected for baking, but isn't in the bake asset"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestFalse(TEXT("Unknown entry: bake fails"), Result.bSuccess);
		TestEqual(TEXT("Unknown entry: nothing baked"), Result.Textures.Num(), 0);
		TestEqual(TEXT("Unknown entry: one error in the result"), Result.Errors.Num(), 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolMaterialOverridesTest, "MaterialBakeTool.Options.MaterialOverrides", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolMaterialOverridesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Original = NewRoughnessMaterial(0.2f);
	UMaterial* Replacement = NewRoughnessMaterial(0.8f);
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Original, TEXT("T_Swapped")));

	FMaterialBakeOptions Options = InMemoryOptions();
	Options.MaterialOverrides.Add(TEXT("Roughness"), Replacement);

	{
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestTrue(TEXT("Swapped: bake succeeded"), Result.bSuccess);
		TestAllPixelsRed(*this, TEXT("Swapped: bakes the replacement"), Result.Textures.FindRef(TEXT("T_Swapped")), 0.8f, ByteTolerance);
		TestTrue(TEXT("Swapped: the asset is unchanged"), Asset->Entries[0].Material == Original);
	}

	{
		// The replacement is checked like the asset's own material, which isn't used.
		const UObject* Missing[] = { Replacement };
		FScopedSimulateMissingGraph Simulate(Missing);
		const FString Expected = FString::Printf(TEXT("material '%s' has no editor-only graph"), *Replacement->GetPathName());
		AddExpectedError(Expected, EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestFalse(TEXT("Replacement without graph: bake fails"), Result.bSuccess);
		TestEqual(TEXT("Replacement without graph: nothing baked"), Result.Textures.Num(), 0);
		const bool bNamesReplacement = Result.Errors.ContainsByPredicate([&Expected](const FString& Error)
		{
			return Error.Contains(Expected);
		});
		TestTrue(TEXT("Replacement without graph: the error names the replacement"), bNamesReplacement);
	}

	{
		const UObject* Missing[] = { Original };
		FScopedSimulateMissingGraph Simulate(Missing);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestTrue(TEXT("Replaced material without graph: bake succeeds, since it isn't used"), Result.bSuccess);
	}

	{
		FMaterialBakeOptions UnknownOptions = InMemoryOptions();
		UnknownOptions.MaterialOverrides.Add(TEXT("NotAnEntry"), Replacement);
		AddExpectedError(TEXT("A material override is set for entry 'NotAnEntry'"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, UnknownOptions);
		TestFalse(TEXT("Unknown entry: bake fails"), Result.bSuccess);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolDynamicMaterialOverrideTest, "MaterialBakeTool.Options.DynamicMaterialOverride", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolDynamicMaterialOverrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const FLinearColor Color(0.2f, 0.4f, 0.6f);
	constexpr float DynamicRoughness = 0.7f;
	constexpr float SwitchOnSpecular = 1.0f;
	constexpr float SwitchOffSpecular = 0.5f;

	UMaterial* Producer = NewColorMaterial(Color);

	// A consumer that didn't receive the chained output bakes black, and one that lost the dynamic instance's value
	// bakes the default Roughness of 1.
	UMaterial* Consumer = NewTestMaterial();
	ConnectTextureParameter(*Consumer, Consumer->GetEditorOnlyData()->BaseColor, TEXT("Input"), NewLinearTexture(FColor(0, 0, 0, 255)));
	ConnectScalarParameter(*Consumer, Consumer->GetEditorOnlyData()->Roughness, TEXT("Rough"), 1.0f);
	ConnectStaticSwitch(*Consumer, Consumer->GetEditorOnlyData()->Specular, TEXT("Switch"), false, SwitchOnSpecular, SwitchOffSpecular);
	CompileMaterial(*Consumer);

	UMaterialInstanceDynamic* DynamicConsumer = UMaterialInstanceDynamic::Create(Consumer, GetTransientPackage());
	DynamicConsumer->SetScalarParameterValue(TEXT("Rough"), DynamicRoughness);

	// A dynamic instance can't parent another, so each proxy path must instance the dynamic instance's parent.
	for (const bool bWithStaticSwitch : { false, true })
	{
		const TCHAR* Case = bWithStaticSwitch ? TEXT("Static switch") : TEXT("Dynamic");

		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());

		FMaterialBakeEntry& ProducerEntry = Asset->Entries.AddDefaulted_GetRef();
		ProducerEntry.Name = TEXT("Producer");
		ProducerEntry.Material = Producer;
		FMaterialBakeOutput& IntermediateOutput = ProducerEntry.Outputs.Add_GetRef(MakeColorOutput(TEXT("T_Intermediate")));
		IntermediateOutput.bTransient = true;

		FMaterialBakeEntry& ConsumerEntry = Asset->Entries.AddDefaulted_GetRef();
		ConsumerEntry.Name = TEXT("Consumer");
		ConsumerEntry.Material = Consumer;
		ConsumerEntry.ParameterOverrides.Add(MakeBakeOutputOverride(TEXT("Input"), TEXT("T_Intermediate")));
		if (bWithStaticSwitch)
		{
			ConsumerEntry.ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Switch"), true));
		}
		ConsumerEntry.Outputs.Add(MakeColorOutput(TEXT("T_FinalColor")));
		FMaterialBakeOutput& RoughnessOutput = ConsumerEntry.Outputs.Add_GetRef(MakeOutput(TEXT("T_FinalRoughness"), false, TC_VectorDisplacementmap));
		RoughnessOutput.Channels.Add(MakeMapping(MP_Roughness, EMaterialBakeTextureChannel::R));
		FMaterialBakeOutput& SpecularOutput = ConsumerEntry.Outputs.Add_GetRef(MakeOutput(TEXT("T_FinalSpecular"), false, TC_VectorDisplacementmap));
		SpecularOutput.Channels.Add(MakeMapping(MP_Specular, EMaterialBakeTextureChannel::R));

		FMaterialBakeOptions Options = InMemoryOptions();
		Options.MaterialOverrides.Add(TEXT("Consumer"), DynamicConsumer);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, Options);
		TestTrue(*FString::Printf(TEXT("%s: bake succeeded"), Case), Result.bSuccess);

		// Allow the combined tolerance of two 8-bit bake passes: intermediate, then final.
		const FLinearColor Expected(Color.R, Color.G, Color.B, 1.0f);
		TestAllPixels(*this, *FString::Printf(TEXT("%s: the chained output is used"), Case), Result.Textures.FindRef(TEXT("T_FinalColor")), Expected, 2.0f * ByteTolerance);
		TestAllPixelsRed(*this, *FString::Printf(TEXT("%s: the dynamic instance's value is used"), Case), Result.Textures.FindRef(TEXT("T_FinalRoughness")), DynamicRoughness, ByteTolerance);
		TestAllPixelsRed(*this, *FString::Printf(TEXT("%s: the switch's permutation is used"), Case), Result.Textures.FindRef(TEXT("T_FinalSpecular")),
			bWithStaticSwitch ? SwitchOnSpecular : SwitchOffSpecular, ByteTolerance);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolFinalAncestorTest, "MaterialBakeTool.Options.StaticSwitchBelowFinalInstance", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolFinalAncestorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewTestMaterial();
	ConnectStaticSwitch(*Material, Material->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, 0.8f, 0.2f);
	CompileMaterial(*Material);

	// A final instance doesn't let its descendants change static switches, so the override can't take effect.
	UMaterialInstanceConstant* FinalInstance = NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient);
	FinalInstance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Material);
	FinalInstance->bFinal = true;

	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(FinalInstance, TEXT("T_BelowFinal")));
	Asset->Entries[0].ParameterOverrides.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));

	AddExpectedError(TEXT("which doesn't allow them"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	AddExpectedError(TEXT("was not baked because its overrides couldn't be applied"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestFalse(TEXT("Below a final instance: bake fails"), Result.bSuccess);
	TestTrue(TEXT("Below a final instance: the error names the final instance"), Result.Errors.ContainsByPredicate([FinalInstance](const FString& Error)
	{
		return Error.Contains(TEXT("final material instance")) && Error.Contains(FinalInstance->GetPathName());
	}));
	return true;
}

namespace UE::MaterialBakeTool::Tests
{
	/**
	 * An uncompressed, linear texture whose texels hold the given bytes in R (and G and B), with
	 * nearest filtering so a render at the texture's size reads texels exactly.
	 *
	 * bWithMips builds a full mip chain.
	 */
	static UTexture2D* NewByteTexture(int32 Width, int32 Height, TConstArrayView<uint8> Values, bool bWithMips)
	{
		check(Values.Num() == Width * Height);
		UTexture2D* Texture = NewObject<UTexture2D>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UTexture2D::StaticClass(), TEXT("T_BakePattern")), RF_Transient);

		TArray<FColor> Pixels;
		for (const uint8 Value : Values)
		{
			Pixels.Add(FColor(Value, Value, Value, 255));
		}

		Texture->GetPartial<FTextureBuildData>().Source.Init(Width, Height, 1, 1, TSF_BGRA8, reinterpret_cast<const uint8*>(Pixels.GetData()));
		Texture->SRGB = false;
		Texture->CompressionSettings = TC_VectorDisplacementmap;
		Texture->GetPartial<FTextureBuildData>().MipGenSettings = bWithMips ? TMGS_SimpleAverage : TMGS_NoMipmaps;
		Texture->Filter = TF_Nearest;
		Texture->UpdateResource();

		const TArray<UTexture*> TexturesToFinish = { Texture };
		FTextureCompilingManager::Get().FinishCompilation(TexturesToFinish);
		return Texture;
	}

	/** A material whose emissive color is a texture parameter "Pattern" set to Texture. */
	static UMaterial* NewEmissiveTextureMaterial(UTexture* Texture)
	{
		UMaterial* Material = NewTestMaterial();
		ConnectTextureParameter(*Material, Material->GetEditorOnlyData()->EmissiveColor, TEXT("Pattern"), Texture);
		CompileMaterial(*Material);
		return Material;
	}

	/** A bake asset with one entry baking Material's emissive R into the R channel of an 8-bit linear output. */
	static UMaterialBakeAsset* NewEmissiveBakeAsset(UMaterialInterface* Material, FName OutputName, const FIntPoint& Size)
	{
		UMaterialBakeAsset* Asset = NewBakeAsset();
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = OutputName;
		Entry.Material = Material;
		FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(OutputName, false, TC_Masks));
		Output.Size = Size;
		Output.Channels.Add(MakeMapping(MP_EmissiveColor, EMaterialBakeTextureChannel::R));
		return Asset;
	}

	/** Check the R channel of every texel against the expected bytes, reporting the first mismatch. */
	static void TestRedBytes(FAutomationTestBase& Test, const TCHAR* What, UTexture2D* Texture, TConstArrayView<uint8> Expected)
	{
		TArray<FLinearColor> Pixels;
		if (!ReadSourcePixels(Test, Texture, Pixels) || !Test.TestEqual(FString::Printf(TEXT("%s: pixel count"), What), Pixels.Num(), Expected.Num()))
		{
			return;
		}

		for (int32 Pixel = 0; Pixel < Pixels.Num(); ++Pixel)
		{
			const int32 Byte = FMath::RoundToInt(Pixels[Pixel].R * 255.0f);
			if (Byte != Expected[Pixel])
			{
				Test.AddError(FString::Printf(TEXT("%s: pixel %d R is %d, expected %d"), What, Pixel, Byte, Expected[Pixel]));
				return;
			}
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolResampleTest, "MaterialBakeTool.Resample", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolResampleTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// An 8x8 ramp, rendered at 8x8 and resampled to 4x4. Multiples of 4 keep box averages whole bytes.
	constexpr int32 RenderWidth = 8;
	constexpr int32 OutputWidth = 4;
	TArray<uint8> Ramp;
	for (int32 Index = 0; Index < RenderWidth * RenderWidth; ++Index)
	{
		Ramp.Add(static_cast<uint8>(Index * 4));
	}

	UMaterial* Material = NewEmissiveTextureMaterial(NewByteTexture(RenderWidth, RenderWidth, Ramp, /*bWithMips*/ false));
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewEmissiveBakeAsset(Material, TEXT("T_Resampled"), FIntPoint(OutputWidth, OutputWidth)));
	FMaterialBakeOutput& Output = Asset->Entries[0].Outputs[0];
	Output.RenderSizeMode = EMaterialBakeRenderSize::Custom;
	Output.RenderSize = FIntPoint(RenderWidth, RenderWidth);

	// Box: the average of the 2x2 rendered texels each output texel covers.
	TArray<uint8> BoxExpected;
	TArray<uint8> PointExpected;
	for (int32 Y = 0; Y < OutputWidth; ++Y)
	{
		for (int32 X = 0; X < OutputWidth; ++X)
		{
			const int32 TopLeft = (2 * Y) * RenderWidth + 2 * X;
			BoxExpected.Add(static_cast<uint8>((Ramp[TopLeft] + Ramp[TopLeft + 1] + Ramp[TopLeft + RenderWidth] + Ramp[TopLeft + RenderWidth + 1]) / 4));

			// Point: the rendered texel under the output texel's center, (2X + 1, 2Y + 1).
			PointExpected.Add(Ramp[(2 * Y + 1) * RenderWidth + 2 * X + 1]);
		}
	}

	Output.ResampleFilter = EMaterialBakeResampleFilter::Box;
	const FMaterialBakeResult Box = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Box: bake succeeded"), Box.bSuccess);
	TestRedBytes(*this, TEXT("Box"), Box.Textures.FindRef(TEXT("T_Resampled")), BoxExpected);

	Output.ResampleFilter = EMaterialBakeResampleFilter::Point;
	const FMaterialBakeResult Point = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Point: bake succeeded"), Point.bSuccess);
	TestRedBytes(*this, TEXT("Point"), Point.Textures.FindRef(TEXT("T_Resampled")), PointExpected);

	// Rendering at the output size samples the texture's nearest texel at each output texel center:
	// the same texels as the point filter here.
	Output.RenderSizeMode = EMaterialBakeRenderSize::OutputSize;
	const FMaterialBakeResult Direct = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Direct: bake succeeded"), Direct.bSuccess);
	TestRedBytes(*this, TEXT("Direct"), Direct.Textures.FindRef(TEXT("T_Resampled")), PointExpected);

	// Resizing from 8 to 6 texels gives each output texel 4/3 source texels of coverage per axis.
	// MeanTexel holds the source indices averaged by that coverage: the first is
	// (0 * 1 + 1 * 1/3) / (4/3) = 0.25. For the ramp 4 * (8 * Y + X), the expected byte
	// is 32 * MeanTexel[Y] + 4 * MeanTexel[X].
	constexpr int32 FractionalWidth = 6;
	constexpr double MeanTexel[FractionalWidth] = { 0.25, 1.5, 2.75, 4.25, 5.5, 6.75 };
	TArray<uint8> FractionalExpected;
	for (int32 Y = 0; Y < FractionalWidth; ++Y)
	{
		for (int32 X = 0; X < FractionalWidth; ++X)
		{
			FractionalExpected.Add(static_cast<uint8>(32.0 * MeanTexel[Y] + 4.0 * MeanTexel[X]));
		}
	}

	Output.RenderSizeMode = EMaterialBakeRenderSize::Custom;
	Output.ResampleFilter = EMaterialBakeResampleFilter::Box;
	Output.Size = FIntPoint(FractionalWidth, FractionalWidth);
	const FMaterialBakeResult Fractional = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Box to a size that doesn't divide the render size: bake succeeded"), Fractional.bSuccess);
	TestRedBytes(*this, TEXT("Box to a size that doesn't divide the render size"), Fractional.Textures.FindRef(TEXT("T_Resampled")), FractionalExpected);

	// Box upscaling from 8 to 16 texels: each output texel lies within one rendered texel.
	constexpr int32 UpscaledWidth = 16;
	TArray<uint8> UpscaledExpected;
	for (int32 Y = 0; Y < UpscaledWidth; ++Y)
	{
		for (int32 X = 0; X < UpscaledWidth; ++X)
		{
			UpscaledExpected.Add(Ramp[(Y / 2) * RenderWidth + X / 2]);
		}
	}

	Output.Size = FIntPoint(UpscaledWidth, UpscaledWidth);
	const FMaterialBakeResult Upscaled = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Box upscaling: bake succeeded"), Upscaled.bSuccess);
	TestRedBytes(*this, TEXT("Box upscaling"), Upscaled.Textures.FindRef(TEXT("T_Resampled")), UpscaledExpected);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolSupersampleTest, "MaterialBakeTool.Supersample", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolSupersampleTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	// The test texture uses nearest filtering, so a render reads its texels exactly only when the render
	// size is a multiple of the texture size. Each case below picks sizes that render the 8x8 ramp at 8x8.
	constexpr int32 RampWidth = 8;
	TArray<uint8> Ramp;
	for (int32 Index = 0; Index < RampWidth * RampWidth; ++Index)
	{
		Ramp.Add(static_cast<uint8>(Index * 4));
	}

	UMaterial* Material = NewEmissiveTextureMaterial(NewByteTexture(RampWidth, RampWidth, Ramp, /*bWithMips*/ false));
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewEmissiveBakeAsset(Material, TEXT("T_Supersampled"), FIntPoint(4, 4)));
	FMaterialBakeOutput& Output = Asset->Entries[0].Outputs[0];
	Output.ResampleFilter = EMaterialBakeResampleFilter::Box;

	// The ramp is 4 * (8 * Y + X), so the box average over a Block x Block square is 4 * (8 * MeanY + MeanX).
	const auto BoxAverages = [&Ramp](int32 OutputWidth)
	{
		const int32 Block = RampWidth / OutputWidth;
		TArray<uint8> Expected;
		for (int32 Y = 0; Y < OutputWidth; ++Y)
		{
			for (int32 X = 0; X < OutputWidth; ++X)
			{
				int32 Sum = 0;
				for (int32 TexelY = Y * Block; TexelY < (Y + 1) * Block; ++TexelY)
				{
					for (int32 TexelX = X * Block; TexelX < (X + 1) * Block; ++TexelX)
					{
						Sum += Ramp[TexelY * RampWidth + TexelX];
					}
				}
				Expected.Add(static_cast<uint8>(Sum / (Block * Block)));
			}
		}
		return Expected;
	};

	// 2x on a 4x4 output renders 8x8 and averages 2x2 blocks.
	Output.RenderSizeMode = EMaterialBakeRenderSize::Supersample2x;
	TestEqual(TEXT("2x: render size"), GetRenderSize(Output), FIntPoint(8, 8));
	const FMaterialBakeResult TwoTimes = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("2x: bake succeeded"), TwoTimes.bSuccess);
	TestEqual(TEXT("2x: no warnings"), TwoTimes.Warnings.Num(), 0);
	TestRedBytes(*this, TEXT("2x"), TwoTimes.Textures.FindRef(TEXT("T_Supersampled")), BoxAverages(4));

	// 4x on a 2x2 output also renders 8x8, and averages 4x4 blocks. Had it rendered at 2x (4x4), it
	// would read texels 1, 3, 5 and 7 instead and the averages would be 18 higher.
	Output.RenderSizeMode = EMaterialBakeRenderSize::Supersample4x;
	Output.Size = FIntPoint(2, 2);
	TestEqual(TEXT("4x: render size"), GetRenderSize(Output), FIntPoint(8, 8));
	const FMaterialBakeResult FourTimes = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("4x: bake succeeded"), FourTimes.bSuccess);
	TestEqual(TEXT("4x: no warnings"), FourTimes.Warnings.Num(), 0);
	TestRedBytes(*this, TEXT("4x"), FourTimes.Textures.FindRef(TEXT("T_Supersampled")), BoxAverages(2));

	// Custom ignores the supersampling factor; Output Size ignores RenderSize.
	Output.RenderSizeMode = EMaterialBakeRenderSize::Custom;
	Output.RenderSize = FIntPoint(16, 16);
	TestEqual(TEXT("Custom: render size"), GetRenderSize(Output), FIntPoint(16, 16));
	Output.RenderSizeMode = EMaterialBakeRenderSize::OutputSize;
	TestEqual(TEXT("Output Size: render size"), GetRenderSize(Output), FIntPoint(2, 2));

	const auto HasCapWarning = [](const FValidationResult& Validation)
	{
		return Validation.Messages.ContainsByPredicate([](const FValidationMessage& Message)
		{
			return !Message.bIsError && Message.Text.ToString().Contains(TEXT("supersampling would render larger than 16384 texels"));
		});
	};

	// Exactly at the limit: 4x of 4096 is 16384, so nothing is reduced.
	Output.RenderSizeMode = EMaterialBakeRenderSize::Supersample4x;
	Output.Size = FIntPoint(4096, 1);
	TestEqual(TEXT("At the limit: render size"), GetRenderSize(Output), FIntPoint(16384, 4));
	TestFalse(TEXT("At the limit: no warning"), HasCapWarning(ValidateBakeAsset(*Asset, false)));

	// An output already at the limit renders at its own size, and warns that it isn't supersampled.
	Output.RenderSizeMode = EMaterialBakeRenderSize::Supersample2x;
	Output.Size = FIntPoint(16384, 1);
	TestEqual(TEXT("Over the limit: render size"), GetRenderSize(Output), FIntPoint(16384, 1));
	TestTrue(TEXT("Over the limit: warns"), HasCapWarning(ValidateBakeAsset(*Asset, false)));

	// 4x of 8192 would be 32768 wide, so it drops to 2x on both axes, 16384x2, and the bake warns but
	// still succeeds. A 1x2 texture holding 0 and 255 is read exactly by the two rendered rows; their
	// average shows the output was supersampled vertically as well.
	const uint8 Rows[] = { 0, 255 };
	UMaterial* RowsMaterial = NewEmissiveTextureMaterial(NewByteTexture(1, 2, Rows, /*bWithMips*/ false));
	TStrongObjectPtr<UMaterialBakeAsset> Capped(NewEmissiveBakeAsset(RowsMaterial, TEXT("T_Capped"), FIntPoint(8192, 1)));
	FMaterialBakeOutput& CappedOutput = Capped->Entries[0].Outputs[0];
	CappedOutput.RenderSizeMode = EMaterialBakeRenderSize::Supersample4x;
	CappedOutput.ResampleFilter = EMaterialBakeResampleFilter::Box;
	TestEqual(TEXT("Capped: supersample factor"), GetSupersampleScale(CappedOutput), 2);
	TestEqual(TEXT("Capped: render size"), GetRenderSize(CappedOutput), FIntPoint(16384, 2));
	TestTrue(TEXT("Capped: data validation warns"), HasCapWarning(ValidateBakeAsset(*Capped, false)));

	const FMaterialBakeResult CappedResult = UE::MaterialBakeTool::BakeAsset(*Capped, InMemoryOptions());
	TestTrue(TEXT("Capped: bake succeeded"), CappedResult.bSuccess);
	TestTrue(TEXT("Capped: bake result warns"), CappedResult.Warnings.ContainsByPredicate([](const FString& Warning)
	{
		return Warning.Contains(TEXT("renders at 16384x2 (2x) instead"));
	}));

	TArray<FLinearColor> Pixels;
	if (ReadSourcePixels(*this, CappedResult.Textures.FindRef(TEXT("T_Capped")), Pixels) && TestEqual(TEXT("Capped: pixel count"), Pixels.Num(), 8192))
	{
		const int32 Byte = FMath::RoundToInt(Pixels[0].R * 255.0f);
		TestTrue(FString::Printf(TEXT("Capped: averages both rows (got %d)"), Byte), Byte == 127 || Byte == 128);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolFullResolutionTest, "MaterialBakeTool.Streaming.FullResolution", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolFullResolutionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// A one-texel checker averages to flat gray at mip 1, so any bake from a lower mip shows.
	constexpr int32 Width = 64;
	TArray<uint8> Checker;
	for (int32 Y = 0; Y < Width; ++Y)
	{
		for (int32 X = 0; X < Width; ++X)
		{
			Checker.Add(((X + Y) % 2 == 0) ? 255 : 0);
		}
	}

	UTexture2D* Texture = NewByteTexture(Width, Width, Checker, /*bWithMips*/ true);
	UMaterial* Material = NewEmissiveTextureMaterial(Texture);
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewEmissiveBakeAsset(Material, TEXT("T_Checker"), FIntPoint(Width, Width)));

	const FMaterialBakeResult FullResolution = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Full resolution: bake succeeded"), FullResolution.bSuccess);
	TestRedBytes(*this, TEXT("Full resolution"), FullResolution.Textures.FindRef(TEXT("T_Checker")), Checker);

	// Streaming and LOD-bias rejection need saved asset fixtures: transient textures do not stream,
	// and their render resources ignore LOD bias.
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolVirtualTextureSourceTest, "MaterialBakeTool.Validation.VirtualTextureSource", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolVirtualTextureSourceTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UTexture2D* Texture = NewLinearTexture(FColor(128, 128, 128));
	Texture->VirtualTextureStreaming = true;

	// The material's own texture isn't virtual; the override replaces it with one that is.
	UMaterial* Material = NewEmissiveTextureMaterial(NewLinearTexture(FColor(10, 10, 10)));
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewEmissiveBakeAsset(Material, TEXT("T_FromVirtual"), TestSize));
	Asset->Entries[0].ParameterOverrides.Add(FMaterialBakeParameterOverride());
	FMaterialBakeParameterOverride& Override = Asset->Entries[0].ParameterOverrides.Last();
	Override.Parameter.Name = TEXT("Pattern");
	Override.Type = EMaterialBakeParameterType::Texture;
	Override.ExternalTexture = Texture;

	const FString ExpectedMessage = FString::Printf(TEXT("the material samples virtual texture '%s'"), *Texture->GetPathName());

	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("Data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
	TestTrue(TEXT("Validation reports the virtual texture"), NumErrors >= 1);

	AddExpectedError(ExpectedMessage, EAutomationExpectedErrorFlags::Contains, 0, /*IsRegex*/ false);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestFalse(TEXT("Bake fails"), Result.bSuccess);
	TestEqual(TEXT("No texture produced"), Result.Textures.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolBatchSplitTest, "MaterialBakeTool.Streaming.BatchSplit", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolBatchSplitTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	// Two independent entries, each sampling its own texture.
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
	const uint8 Values[2] = { 64, 192 };
	for (int32 Index = 0; Index < 2; ++Index)
	{
		const FColor Color(Values[Index], Values[Index], Values[Index]);
		UMaterial* Material = NewEmissiveTextureMaterial(NewLinearTexture(Color));
		TStrongObjectPtr<UMaterialBakeAsset> Single(NewEmissiveBakeAsset(Material, *FString::Printf(TEXT("T_Split%d"), Index), TestSize));
		Asset->Entries.Add(Single->Entries[0]);
	}

	const auto TestOutputs = [this](const TCHAR* What, const FMaterialBakeResult& Result)
	{
		TestTrue(FString::Printf(TEXT("%s: bake succeeded"), What), Result.bSuccess);
		TestAllPixelsRed(*this, What, Result.Textures.FindRef(TEXT("T_Split0")), 64.0f / 255.0f, ByteTolerance);
		TestAllPixelsRed(*this, What, Result.Textures.FindRef(TEXT("T_Split1")), 192.0f / 255.0f, ByteTolerance);
	};

	// With room for everything, both entries render in one batch.
	int32 BatchesBefore = GNumRenderBatchesForTests;
	TestOutputs(TEXT("One batch"), UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions()));
	TestEqual(TEXT("One batch: batches"), GNumRenderBatchesForTests - BatchesBefore, 1);

	// When their textures can't all be resident at once, the batch splits and gives the same result.
	{
		FScopedSimulateStreamingPressure Pressure(/*MaxTextures*/ 1);
		BatchesBefore = GNumRenderBatchesForTests;
		TestOutputs(TEXT("Split"), UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions()));
		TestEqual(TEXT("Split: batches"), GNumRenderBatchesForTests - BatchesBefore, 2);
	}

	// When even a single entry's textures can't be resident, the bake fails and says so.
	{
		FScopedSimulateStreamingPressure Pressure(/*MaxTextures*/ 0);
		AddExpectedError(TEXT("isn't at full resolution: simulated streaming pressure"), EAutomationExpectedErrorFlags::Contains, 2, /*IsRegex*/ false);
		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestFalse(TEXT("No room: bake fails"), Result.bSuccess);
		TestEqual(TEXT("No room: no textures"), Result.Textures.Num(), 0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolReleasesResourcesTest, "MaterialBakeTool.ReleasesRenderTargets", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolReleasesResourcesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	const auto CountRenderTargetsWithResources = []()
	{
		int32 Count = 0;
		for (TObjectIterator<UTextureRenderTarget2D> It; It; ++It)
		{
			if (It->GetResource() != nullptr)
			{
				++Count;
			}
		}
		return Count;
	};

	// A size no other test uses, so the bake needs new render targets rather than reusing pooled ones.
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(NewRoughnessMaterial(0.5f), TEXT("T_Release")));
	Asset->Entries[0].Outputs[0].Size = FIntPoint(48, 48);

	const int32 Before = CountRenderTargetsWithResources();
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("Bake succeeded"), Result.bSuccess);

	// The engine pools its render targets between bakes; without a garbage collection, only an explicit
	// release frees their GPU memory.
	TestTrue(FString::Printf(TEXT("No render target keeps GPU memory after the bake (%d before, %d after)"), Before, CountRenderTargetsWithResources()),
		CountRenderTargetsWithResources() <= Before);
	return true;
}

namespace UE::MaterialBakeTool::Tests
{
	static int32 CountWarningsContaining(const UMaterialBakeAsset& Asset, const FString& Text)
	{
		int32 Count = 0;
		for (const UE::MaterialBakeTool::Private::FValidationMessage& Message : UE::MaterialBakeTool::Private::ValidateBakeAsset(Asset, /*bWillWriteAssets*/ false).Messages)
		{
			if (!Message.bIsError && Message.Text.ToString().Contains(Text))
			{
				++Count;
			}
		}
		return Count;
	}

	static int32 CountErrorsContaining(const UMaterialBakeAsset& Asset, const FString& Text)
	{
		int32 Count = 0;
		for (const UE::MaterialBakeTool::Private::FValidationMessage& Message : UE::MaterialBakeTool::Private::ValidateBakeAsset(Asset, /*bWillWriteAssets*/ false).Messages)
		{
			if (Message.bIsError && Message.Text.ToString().Contains(Text))
			{
				++Count;
			}
		}
		return Count;
	}

	/** An asset with one entry that writes each of Properties to the R channel of its own output. */
	static UMaterialBakeAsset* NewPropertiesBakeAsset(UMaterialInterface* Material, TConstArrayView<EMaterialProperty> Properties)
	{
		UMaterialBakeAsset* Asset = NewBakeAsset();
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = TEXT("Properties");
		Entry.Material = Material;
		for (const EMaterialProperty Property : Properties)
		{
			const FName OutputName(FString::Printf(TEXT("T_Property%d"), static_cast<int32>(Property)));
			FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(OutputName, false, TC_VectorDisplacementmap));
			Output.Channels.Add(MakeMapping(Property, EMaterialBakeTextureChannel::R));
		}
		return Asset;
	}

	static FName GetPropertyOutputName(EMaterialProperty Property)
	{
		return FName(FString::Printf(TEXT("T_Property%d"), static_cast<int32>(Property)));
	}

	static float GetFirstPixelRed(FAutomationTestBase& Test, UTexture2D* Texture)
	{
		TArray<FLinearColor> Pixels;
		if (!ReadSourcePixels(Test, Texture, Pixels) || Pixels.Num() == 0)
		{
			return -1.0f;
		}
		return Pixels[0].R;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolPropertyUseValidationTest, "MaterialBakeTool.Validation.PropertyUse", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolPropertyUseValidationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using UE::MaterialBakeTool::Private::FScopedSimulateSubstrate;

	const FString Inactive = TEXT("doesn't use");
	const FString Metallic = TEXT("baked Metallic is estimated");
	const FString Mixed = TEXT("also bakes Metallic");
	const FString Opacity = TEXT("baked Opacity is the surface coverage");

	// Opaque Default Lit: Opacity and Opacity Mask aren't used, so they bake their defaults with either renderer.
	{
		UMaterial* Material = NewTestMaterial();
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_BaseColor, MP_Specular, MP_Metallic, MP_Roughness, MP_EmissiveColor, MP_Opacity, MP_OpacityMask };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));

		{
			FScopedSimulateSubstrate Simulate(false);
			TestEqual(TEXT("Legacy: inactive Opacity and Opacity Mask"), CountWarningsContaining(*Asset, Inactive), 2);
			TestEqual(TEXT("Legacy: no Metallic warning"), CountWarningsContaining(*Asset, Metallic), 0);
			TestEqual(TEXT("Legacy: no Specular/Base Color warning"), CountWarningsContaining(*Asset, Mixed), 0);
		}
		{
			FScopedSimulateSubstrate Simulate(true);
			TestEqual(TEXT("Substrate: inactive Opacity and Opacity Mask"), CountWarningsContaining(*Asset, Inactive), 2);
			TestEqual(TEXT("Substrate: Metallic warning"), CountWarningsContaining(*Asset, Metallic), 1);
			TestEqual(TEXT("Substrate: Specular and Base Color warnings, since the entry bakes Metallic"), CountWarningsContaining(*Asset, Mixed), 2);
			TestEqual(TEXT("Substrate: inactive Opacity isn't also reported as coverage"), CountWarningsContaining(*Asset, Opacity), 0);
		}

		// Without a Metallic mapping, Specular and Base Color aren't flagged.
		const EMaterialProperty WithoutMetallic[] = { MP_BaseColor, MP_Specular };
		TStrongObjectPtr<UMaterialBakeAsset> NoMetallicAsset(NewPropertiesBakeAsset(Material, WithoutMetallic));
		FScopedSimulateSubstrate Simulate(true);
		TestEqual(TEXT("Substrate: no Specular/Base Color warning without Metallic"), CountWarningsContaining(*NoMetallicAsset, Mixed), 0);
	}

	// Subsurface uses Opacity (as the scattering amount), but Substrate's export bakes coverage instead.
	{
		UMaterial* Material = NewTestMaterial();
		Material->SetShadingModel(MSM_Subsurface);
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_Opacity };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));

		{
			FScopedSimulateSubstrate Simulate(false);
			TestEqual(TEXT("Legacy subsurface: no Opacity warning"), CountWarningsContaining(*Asset, Opacity) + CountWarningsContaining(*Asset, Inactive), 0);
		}
		{
			FScopedSimulateSubstrate Simulate(true);
			TestEqual(TEXT("Substrate subsurface: Opacity coverage warning"), CountWarningsContaining(*Asset, Opacity), 1);
		}
	}

	// Masked: Opacity Mask is used.
	{
		UMaterial* Material = NewTestMaterial();
		Material->BlendMode = BLEND_Masked;
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_OpacityMask };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));
		FScopedSimulateSubstrate Simulate(true);
		TestEqual(TEXT("Masked: Opacity Mask is used"), CountWarningsContaining(*Asset, Inactive), 0);
	}

	// Front Material root: the material reports its legacy inputs unused, but the Substrate export rebuilds them.
	{
		UMaterial* Material = NewTestMaterial();
		UMaterialExpressionSubstrateSlabBSDF* Slab = NewObject<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(Slab);
		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_BaseColor, MP_Normal, MP_EmissiveColor, MP_Opacity };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));
		if (Substrate::IsSubstrateEnabled())
		{
			TestEqual(TEXT("Front Material: only Opacity is unused"), CountWarningsContaining(*Asset, Inactive), 1);
		}
		else
		{
			AddInfo(TEXT("Front Material case skipped: Substrate is disabled, so the Front Material isn't used."));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolPropertyNamesTest, "MaterialBakeTool.Validation.PropertyNames", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolPropertyNamesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// Names match the Material Editor's pins, which depend on the material's shading model.
	UMaterial* ClearCoatMaterial = NewTestMaterial();
	ClearCoatMaterial->SetShadingModel(MSM_ClearCoat);
	TestEqual(TEXT("Base Color without a material"), UMaterialBakeAsset::GetPropertyDisplayName(MP_BaseColor, nullptr).ToString(), FString(TEXT("Base Color")));
	TestEqual(TEXT("Custom Data 0 without a material"), UMaterialBakeAsset::GetPropertyDisplayName(MP_CustomData0, nullptr).ToString(), FString(TEXT("Custom Data 0")));
	TestEqual(TEXT("Custom Data 0 with Clear Coat"), UMaterialBakeAsset::GetPropertyDisplayName(MP_CustomData0, ClearCoatMaterial).ToString(), FString(TEXT("Clear Coat")));

	// Validation messages use the entry's material for names.
	{
		CompileMaterial(*ClearCoatMaterial);
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewBakeAsset());
		FMaterialBakeEntry& Entry = Asset->Entries.AddDefaulted_GetRef();
		Entry.Name = TEXT("ClearCoat");
		Entry.Material = ClearCoatMaterial;
		FMaterialBakeOutput& Output = Entry.Outputs.Add_GetRef(MakeOutput(TEXT("T_ClearCoat"), false, TC_Masks));
		Output.Channels.Add(MakeMapping(MP_CustomData0, EMaterialBakeTextureChannel::R, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::None, EMaterialBakeTextureChannel::A));
		TestEqual(TEXT("Missing channel warning uses the shading model's pin name"), CountWarningsContaining(*Asset, TEXT("Clear Coat has no A channel")), 1);
	}

	// A property that can't be baked fails validation, so older assets can't bake it.
	{
		UMaterial* Material = NewTestMaterial();
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_MaterialAttributes };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));

		int32 NumErrors = 0;
		int32 NumWarnings = 0;
		TestTrue(TEXT("Unsupported property: data validation"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Invalid);
		TestEqual(TEXT("Unsupported property: error"), CountErrorsContaining(*Asset, TEXT("Material Attributes can't be baked to a texture")), 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolPropertyUseBakeTest, "MaterialBakeTool.PropertyUse.BakedValues", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolPropertyUseBakeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	// Checks that the warnings describe what this renderer actually bakes.
	const bool bSubstrate = Substrate::IsSubstrateEnabled()
		&& (!Substrate::IsHiddenMaterialAssetConversionEnabled() || !Substrate::IsSubstrateBlendableGBufferEnabled(GMaxRHIShaderPlatform));
	AddInfo(FString::Printf(TEXT("Legacy-root materials use %s export"), bSubstrate ? TEXT("Substrate") : TEXT("legacy")));

	// Metallic as data: Metallic 0.2 on a dark Base Color. With Substrate, F0 = lerp(0.04, 0.25, 0.2) = 0.082,
	// which the export maps back to Metallic (0.082 - 0.08) / 0.32 = 0.006, and Base Color to the diffuse
	// albedo 0.25 * (1 - 0.2) = 0.2.
	{
		const float AuthoredMetallic = 0.2f;
		const float AuthoredBaseColor = 0.25f;
		UMaterial* Material = NewTestMaterial();
		ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, FLinearColor(AuthoredBaseColor, AuthoredBaseColor, AuthoredBaseColor));
		ConnectConstant(*Material, Material->GetEditorOnlyData()->Metallic, AuthoredMetallic);
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_Metallic, MP_BaseColor };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));
		TestEqual(TEXT("Metallic conversion warning matches the active export path"), CountWarningsContaining(*Asset, TEXT("baked Metallic is estimated")), bSubstrate ? 1 : 0);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Metallic bake succeeded"), Result.bSuccess);
		const float BakedMetallic = GetFirstPixelRed(*this, Result.Textures.FindRef(GetPropertyOutputName(MP_Metallic)));
		const float BakedBaseColor = GetFirstPixelRed(*this, Result.Textures.FindRef(GetPropertyOutputName(MP_BaseColor)));
		AddInfo(FString::Printf(TEXT("Metallic authored %f, baked %f; Base Color authored %f, baked %f"), AuthoredMetallic, BakedMetallic, AuthoredBaseColor, BakedBaseColor));
		if (bSubstrate)
		{
			const float F0 = FMath::Lerp(0.08f * 0.5f, AuthoredBaseColor, AuthoredMetallic);
			const float EstimatedMetallic = FMath::Clamp((F0 - 0.08f) / (0.4f - 0.08f), 0.0f, 1.0f);
			TestTrue(TEXT("Substrate: baked Metallic is the F0 estimate, not the input"), FMath::IsNearlyEqual(BakedMetallic, EstimatedMetallic, ByteTolerance));
			TestTrue(TEXT("Substrate: baked Base Color is the diffuse albedo"), FMath::IsNearlyEqual(BakedBaseColor, AuthoredBaseColor * (1.0f - AuthoredMetallic), ByteTolerance));
		}
		else
		{
			TestTrue(TEXT("Legacy: baked Metallic is the input"), FMath::IsNearlyEqual(BakedMetallic, AuthoredMetallic, ByteTolerance));
			TestTrue(TEXT("Legacy: baked Base Color is the input"), FMath::IsNearlyEqual(BakedBaseColor, AuthoredBaseColor, ByteTolerance));
		}
	}

	// Specular with Metallic 0 survives the rebuild with either renderer.
	{
		const float AuthoredSpecular = 0.3f;
		UMaterial* Material = NewTestMaterial();
		ConnectConstant3(*Material, Material->GetEditorOnlyData()->BaseColor, FLinearColor(0.6f, 0.6f, 0.6f));
		ConnectConstant(*Material, Material->GetEditorOnlyData()->Specular, AuthoredSpecular);
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_Specular };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Specular bake succeeded"), Result.bSuccess);
		const float BakedSpecular = GetFirstPixelRed(*this, Result.Textures.FindRef(GetPropertyOutputName(MP_Specular)));
		AddInfo(FString::Printf(TEXT("Specular authored %f, baked %f"), AuthoredSpecular, BakedSpecular));
		TestTrue(TEXT("Specular with Metallic 0 is baked as authored"), FMath::IsNearlyEqual(BakedSpecular, AuthoredSpecular, ByteTolerance));
	}

	// Opacity on an opaque subsurface material (where it's the scattering amount) and on a translucent one. MaterialBaking
	// exports every property in an opaque context, so with Substrate both bake the coverage of an opaque surface.
	const EBlendMode BlendModes[] = { BLEND_Opaque, BLEND_Translucent };
	for (const EBlendMode BlendMode : BlendModes)
	{
		const float AuthoredOpacity = 0.25f;
		UMaterial* Material = NewTestMaterial();
		Material->BlendMode = BlendMode;
		if (BlendMode == BLEND_Opaque)
		{
			Material->SetShadingModel(MSM_Subsurface);
		}
		ConnectConstant(*Material, Material->GetEditorOnlyData()->Opacity, AuthoredOpacity);
		CompileMaterial(*Material);
		const EMaterialProperty Properties[] = { MP_Opacity };
		TStrongObjectPtr<UMaterialBakeAsset> Asset(NewPropertiesBakeAsset(Material, Properties));
		TestEqual(TEXT("Opacity coverage warning matches the active export path"), CountWarningsContaining(*Asset, TEXT("baked Opacity is the surface coverage")), bSubstrate ? 1 : 0);

		const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
		TestTrue(TEXT("Opacity bake succeeded"), Result.bSuccess);
		const float BakedOpacity = GetFirstPixelRed(*this, Result.Textures.FindRef(GetPropertyOutputName(MP_Opacity)));
		const TCHAR* BlendModeName = BlendMode == BLEND_Opaque ? TEXT("opaque") : TEXT("translucent");
		AddInfo(FString::Printf(TEXT("Opacity (%s) authored %f, baked %f"), BlendModeName, AuthoredOpacity, BakedOpacity));
		const float Expected = bSubstrate ? 1.0f : AuthoredOpacity;
		TestTrue(FString::Printf(TEXT("Opacity (%s) bakes %s"), BlendModeName, bSubstrate ? TEXT("coverage") : TEXT("the input")), FMath::IsNearlyEqual(BakedOpacity, Expected, ByteTolerance));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolUnusedTextureOverrideTest, "MaterialBakeTool.Validation.UnusedTextureOverride", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FMaterialBakeToolUnusedTextureOverrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;

	UMaterial* Material = NewEmissiveTextureMaterial(NewLinearTexture(FColor(64, 64, 64)));
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewEmissiveBakeAsset(Material, TEXT("T_UnusedOverride"), TestSize));
	UTexture2D* Unused = NewLinearTexture(FColor(128, 128, 128));
	Unused->VirtualTextureStreaming = true;
	FMaterialBakeParameterOverride Override;
	Override.Parameter.Name = TEXT("NotAParameter");
	Override.Type = EMaterialBakeParameterType::Texture;
	Override.ExternalTexture = Unused;
	Asset->Entries[0].ParameterOverrides.Add(Override);

	int32 NumErrors = 0;
	int32 NumWarnings = 0;
	TestTrue(TEXT("An unused texture override does not invalidate the material"), RunDataValidation(*Asset, NumErrors, NumWarnings) == EDataValidationResult::Valid);
	TestEqual(TEXT("No virtual texture error for an unused override"), NumErrors, 0);
	TestTrue(TEXT("The ineffective parameter is still diagnosed"), NumWarnings > 0);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestTrue(TEXT("An unused virtual texture is not a bake source"), Result.bSuccess);
	TestAllPixelsRed(*this, TEXT("Actual source texture is unchanged"), Result.Textures.FindRef(TEXT("T_UnusedOverride")), 64.0f / 255.0f, ByteTolerance);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolEffectiveSelectionTest, "MaterialBakeTool.Options.EffectiveDependencies", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolEffectiveSelectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterial* Material = NewRoughnessMaterial(0.5f);
	TStrongObjectPtr<UTexture2D> External(NewObject<UTexture2D>(GetTransientPackage()));
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(Material, TEXT("T_Producer")));
	Asset->Entries[0].Name = TEXT("Producer");
	Asset->ParameterOverrides.Add(MakeBakeOutputOverride(TEXT("Input"), TEXT("T_Producer")));
	FMaterialBakeParameterOverride ExternalOverride;
	ExternalOverride.Parameter.Name = TEXT("Input");
	ExternalOverride.Type = EMaterialBakeParameterType::Texture;
	ExternalOverride.ExternalTexture = External.Get();
	Asset->Entries[0].ParameterOverrides.Add(ExternalOverride);

	FMaterialBakeEntry Consumer = Asset->Entries[0];
	Consumer.Name = TEXT("Consumer");
	Consumer.Outputs[0].Name = TEXT("T_Consumer");
	Asset->Entries.Add(Consumer);

	FMaterialBakeOptions Options = InMemoryOptions();
	Options.EntryNames.Add(TEXT("Consumer"));
	TArray<FName> Required;
	TArray<FString> Errors;
	TestTrue(TEXT("Shadowed shared dependency resolves"), UE::MaterialBakeTool::GetRequiredEntryNames(*Asset, Options.EntryNames, Required, Errors));
	TestTrue(TEXT("Only the consumer is required"), Required == TArray<FName>{ TEXT("Consumer") });
	TArray<FMaterialBakeEntry> Prepared;
	TestFalse(TEXT("Shadowed shared reference does not fail selected validation"), PrepareBake(*Asset, Options, Prepared).HasErrors());
	if (TestEqual(TEXT("One prepared entry"), Prepared.Num(), 1))
	{
		if (TestEqual(TEXT("One effective override"), Prepared[0].ParameterOverrides.Num(), 1))
		{
			TestTrue(TEXT("The prepared override is the external texture"), Prepared[0].ParameterOverrides[0].ExternalTexture == External.Get());
		}
	}
	TestTrue(TEXT("Preparation leaves the shared definition unchanged"), Asset->ParameterOverrides[0].TextureSource == EMaterialBakeTextureSource::BakeOutput);

	Asset->Entries[1].ParameterOverrides.Reset();
	TestTrue(TEXT("Inherited shared dependency resolves"), UE::MaterialBakeTool::GetRequiredEntryNames(*Asset, Options.EntryNames, Required, Errors));
	TestTrue(TEXT("Producer and consumer retain asset order"), Required == TArray<FName>{ TEXT("Producer"), TEXT("Consumer") });
	TestFalse(TEXT("Inherited dependency validates"), PrepareBake(*Asset, Options, Prepared).HasErrors());
	TestEqual(TEXT("Two prepared entries"), Prepared.Num(), 2);

	Asset->Entries[1].ParameterOverrides.Add(ExternalOverride);
	Asset->Entries[1].TargetMaterial.Parent = Material;
	Asset->Entries[1].TargetMaterial.Name = TEXT("MI_Consumer");
	Asset->Entries[1].TargetMaterial.ParameterValues.Add(MakeBakeOutputOverride(TEXT("Input"), TEXT("T_Producer")));
	TestTrue(TEXT("Target texture dependency resolves"), UE::MaterialBakeTool::GetRequiredEntryNames(*Asset, Options.EntryNames, Required, Errors));
	TestEqual(TEXT("Target includes its producer"), Required.Num(), 2);

	TestFalse(TEXT("Unknown selection is rejected"), UE::MaterialBakeTool::GetRequiredEntryNames(*Asset, { FName(TEXT("Missing")) }, Required, Errors));
	TestTrue(TEXT("Failed selection clears required entries"), Required.IsEmpty());
	TestEqual(TEXT("Unknown selection reports an error"), Errors.Num(), 1);

	FMaterialBakeEntry Duplicate = Asset->Entries[0];
	Duplicate.Name = TEXT("OtherProducer");
	Asset->Entries.Add(Duplicate);
	TestFalse(TEXT("Ambiguous dependency producers are rejected"), UE::MaterialBakeTool::GetRequiredEntryNames(*Asset, Options.EntryNames, Required, Errors));
	TestTrue(TEXT("Ambiguous selection clears required entries"), Required.IsEmpty());
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolTargetNestedGraphTest, "MaterialBakeTool.MissingGraph.TargetNestedFunction", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolTargetNestedGraphTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Tests;
	using namespace UE::MaterialBakeTool::Private;

	UMaterialFunction* Nested = NewConstantFunction(0.5f);
	UMaterialFunction* Wrapper = NewConstantFunction(0.2f);
	UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(Wrapper);
	Call->SetMaterialFunction(Nested);
	Wrapper->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().AddExpression(Call);
	UMaterialExpressionFunctionOutput* FunctionOutput = CastChecked<UMaterialExpressionFunctionOutput>(Wrapper->GetExpressions()[1]);
	FunctionOutput->A.Connect(0, Call);
	Wrapper->PostEditChange();

	UMaterial* Parent = NewTestMaterial();
	ConnectStaticSwitch(*Parent, Parent->GetEditorOnlyData()->Roughness, TEXT("Bake ON"), false, 0.8f, 0.2f);
	ConnectFunctionCall(*Parent, Parent->GetEditorOnlyData()->BaseColor, *Wrapper);
	CompileMaterial(*Parent);
	TStrongObjectPtr<UMaterialBakeAsset> Asset(NewRoughnessBakeAsset(NewRoughnessMaterial(0.5f), TEXT("T_TargetSource")));
	FMaterialBakeTargetMaterial& Target = Asset->Entries[0].TargetMaterial;
	Target.Parent = NewTestInstance(*Parent);
	Target.Name = TEXT("MI_Nested");
	Target.ParameterValues.Add(MakeStaticSwitchOverride(TEXT("Bake ON"), true));
	TestFalse(TEXT("Complete target graph validates"), ValidateBakeAsset(*Asset, false).HasErrors());

	const UObject* Missing[] = { Nested };
	FScopedSimulateMissingGraph Simulate(Missing);
	const FValidationResult Validation = ValidateBakeAsset(*Asset, false);
	TestTrue(TEXT("Nested target function is required for static switches"), Validation.HasErrors());
	TestTrue(TEXT("The diagnostic identifies the missing nested function"), Validation.Messages.ContainsByPredicate([Nested](const FValidationMessage& Message)
	{
		return Message.bIsError && Message.Text.ToString().Contains(Nested->GetPathName());
	}));
	const int32 BatchesBefore = GNumRenderBatchesForTests;
	AddExpectedError(TEXT("static parameter values need material function"), EAutomationExpectedErrorFlags::Contains, 1, /*IsRegex*/ false);
	const FMaterialBakeResult Result = UE::MaterialBakeTool::BakeAsset(*Asset, InMemoryOptions());
	TestFalse(TEXT("Bake rejects a missing target function"), Result.bSuccess);
	TestTrue(TEXT("Validation failure produces no textures or materials"), Result.Textures.IsEmpty() && Result.Materials.IsEmpty());
	TestEqual(TEXT("Validation failure does no rendering"), GNumRenderBatchesForTests, BatchesBefore);

	Target.ParameterValues.Reset();
	TestFalse(TEXT("An unchanged target permutation does not require graph recompilation"), ValidateBakeAsset(*Asset, false).HasErrors());
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolResidencyScopeTest, "MaterialBakeTool.Streaming.ResidencyScope", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolResidencyScopeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Private;

	TStrongObjectPtr<UTexture2D> Texture(NewObject<UTexture2D>(GetTransientPackage()));
	UTexture* Textures[] = { Texture.Get() };
	Texture->bForceMiplevelsToBeResident = false;
	Texture->bIgnoreStreamingMipBias = false;
	Texture->bIgnoreDynamicMipBias = false;
	const auto ExitEarly = [this, &Texture, &Textures]()
	{
		FScopedFullResidency Residency(Textures);
		TestTrue(TEXT("Scope requests full mips"), static_cast<bool>(Texture->bForceMiplevelsToBeResident));
		TestTrue(TEXT("Scope ignores streaming bias"), static_cast<bool>(Texture->bIgnoreStreamingMipBias));
		TestTrue(TEXT("Scope ignores dynamic bias"), static_cast<bool>(Texture->bIgnoreDynamicMipBias));
		return;
	};
	ExitEarly();
	TestFalse(TEXT("Early exit releases the permanent residency flag"), static_cast<bool>(Texture->bForceMiplevelsToBeResident));
	TestFalse(TEXT("Early exit restores streaming bias"), static_cast<bool>(Texture->bIgnoreStreamingMipBias));
	TestFalse(TEXT("Early exit restores dynamic bias"), static_cast<bool>(Texture->bIgnoreDynamicMipBias));
	TestFalse(TEXT("Scope leaves no residency request"), Texture->ShouldMipLevelsBeForcedResident());

	Texture->bIgnoreStreamingMipBias = true;
	Texture->bIgnoreDynamicMipBias = false;
	Texture->SetForceMipLevelsToBeResident(30.0f);
	{
		FScopedFullResidency Residency(Textures);
	}
	TestTrue(TEXT("Existing streaming bias is retained"), static_cast<bool>(Texture->bIgnoreStreamingMipBias));
	TestFalse(TEXT("Existing dynamic bias is restored"), static_cast<bool>(Texture->bIgnoreDynamicMipBias));
	TestFalse(TEXT("Timed request does not become a permanent flag"), static_cast<bool>(Texture->bForceMiplevelsToBeResident));
	TestTrue(TEXT("Scope does not cancel an existing timed request"), Texture->ShouldMipLevelsBeForcedResident());

	Texture->SetForceMipLevelsToBeResident(0.0f);
	{
		FScopedFullResidency Residency(Textures);
		Texture->SetForceMipLevelsToBeResident(30.0f);
	}
	TestTrue(TEXT("Scope does not cancel a request made while it runs"), Texture->ShouldMipLevelsBeForcedResident());
	TestFalse(TEXT("New timed request does not become permanent"), static_cast<bool>(Texture->bForceMiplevelsToBeResident));
	Texture->SetForceMipLevelsToBeResident(0.0f);
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialBakeToolResidencyDestroyedTest, "MaterialBakeTool.Streaming.ResidencyScopeDestroyedTexture", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialBakeToolResidencyDestroyedTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialBakeTool::Private;

	// The scope doesn't keep its textures alive, so nothing but the scope refers to this one.
	UTexture2D* Destroyed = NewObject<UTexture2D>(GetTransientPackage());
	const FString DestroyedPath = Destroyed->GetPathName();
	const TWeakObjectPtr<UTexture2D> WeakDestroyed(Destroyed);

	TStrongObjectPtr<UTexture2D> Kept(NewObject<UTexture2D>(GetTransientPackage()));
	Kept->bForceMiplevelsToBeResident = false;
	Kept->bIgnoreStreamingMipBias = false;
	Kept->bIgnoreDynamicMipBias = false;

	UTexture* Textures[] = { Kept.Get(), Destroyed };
	{
		FScopedFullResidency Residency(Textures);

		Destroyed->MarkAsGarbage();
		const double CollectStart = FPlatformTime::Seconds();
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		AddInfo(FString::Printf(TEXT("Garbage collection took %.1f ms"), (FPlatformTime::Seconds() - CollectStart) * 1000.0));
		if (!TestFalse(TEXT("Texture was collected"), WeakDestroyed.IsValid(/*bEvenIfGarbage*/ true)))
		{
			return false;
		}

		const TArray<FResidencyProblem> Problems = Residency.WaitAndVerify(/*TimeoutSeconds*/ 0.0);
		const FResidencyProblem* Problem = Problems.FindByPredicate([](const FResidencyProblem& Candidate)
		{
			return Candidate.TextureIndex == 1;
		});
		if (TestNotNull(TEXT("Destroyed texture is reported"), Problem))
		{
			TestEqual(TEXT("Problem keeps the texture's path"), Problem->TexturePath, DestroyedPath);
			TestTrue(TEXT("Problem says the texture was destroyed"), Problem->Reason.Contains(TEXT("destroyed")));
			TestFalse(TEXT("Destroyed texture can't be retried"), Problem->bRetryable);
		}
	}

	TestFalse(TEXT("Surviving texture's residency flag is restored"), static_cast<bool>(Kept->bForceMiplevelsToBeResident));
	TestFalse(TEXT("Surviving texture's streaming bias is restored"), static_cast<bool>(Kept->bIgnoreStreamingMipBias));
	TestFalse(TEXT("Surviving texture's dynamic bias is restored"), static_cast<bool>(Kept->bIgnoreDynamicMipBias));
	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS
