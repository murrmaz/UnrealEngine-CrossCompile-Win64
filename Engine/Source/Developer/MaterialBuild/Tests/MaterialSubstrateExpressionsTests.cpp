// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The Substrate shading models, material attributes conversion, slab and eye expressions, which a cooker without Engine loads and builds: their editor
// information, and the BSDF each emits. The Substrate tree the BSDFs are placed in is Engine's, so the cases install a
// Substrate translator that hands the BSDF of the front material to the test instead of placing it.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "MaterialBuildTestEngineHost.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/SubstrateTranslatorDataInterface.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialSubstrateBSDF.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRValues.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SubstrateMaterialShared.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "SubstrateDefinitions.h"
#include "TestHarness.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	using FInspectBSDF = TFunctionRef<void(FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)>;

	const MIR::FNamedUserType GTestSubstrateDataType{ TEXTVIEW("FSubstrateData") };

	// Hands the BSDF connected to the front material to the test, and translates the rest of the material without Substrate.
	class FInspectingSubstrateTranslator final : public MaterialTranslation::ISubstrateTranslator
	{
	public:
		explicit FInspectingSubstrateTranslator(FInspectBSDF InInspect)
			: Inspect(InInspect)
		{
		}

		virtual MIR::FType GetDataType() const override { return MIR::FType::MakeUserType(&GTestSubstrateDataType); }
		virtual bool IsData(const MIR::FType& Type) const override { return Type.AsUserType() == &GTestSubstrateDataType; }
		virtual MIR::FValueRef EmitDefaultSlab(MIR::FEmitter& Em) const override { return Em.Extern<FSubstrateDefaultSlabExtern>({}); }
		virtual void Initialize(FMaterialEmitter&, const FMaterialModuleParams&) const override {}
		virtual void GetFrontMaterialInputs(FMaterialEmitter& Em, TArray<const FExpressionInput*>& OutInputs) const override
		{
			OutInputs.Add(&Em.GetBaseMaterial()->GetEditorOnlyData()->FrontMaterial);
		}
		virtual MIR::FValueRef EmitFrontMaterial(FMaterialEmitter& Em, MIR::FValueRef) const override
		{
			const MIR::FValueRef FrontMaterial = Em.Input(&Em.GetBaseMaterial()->GetEditorOnlyData()->FrontMaterial);
			const FSubstrateBSDFExtern* BSDF = FrontMaterial.IsValid() ? FrontMaterial->AsExternDefinition<FSubstrateBSDFExtern>() : nullptr;
			if (BSDF)
			{
				++NumInspected;
				Inspect(Em, *BSDF, FrontMaterial->As<MIR::FExtern>()->GetArguments());
			}
			// The BSDF is placed in no tree, so the material must not read it.
			return {};
		}
		virtual MIR::FValueRef EmitPreviewColor(FMaterialEmitter& Em) const override { return Em.ConstantFloat3(FVector3f::ZeroVector); }
		virtual void GenerateOutputAndDefines(MIR::FModule&, MIR::FUserData&, const FMaterialModuleParams&) const override {}
		virtual void UpdateAnisotropy(MIR::FUserData&, bool) const override {}
		virtual void SetShadingModelOverriddenToDefaultLit(FMaterialEmitter&) const override {}

		mutable int32 NumInspected = 0;

	private:
		FInspectBSDF Inspect;
	};

	// Translates the material with Expression as its front material and calls Inspect with the BSDF the expression emitted.
	void InspectBSDF(UMaterial& Material, UMaterialExpression* Expression, FInspectBSDF Inspect,
		UMaterialInstance* Instance = nullptr, EMaterialShaderMapUsage::Type Usage = EMaterialShaderMapUsage::Default, bool bPreview = false)
	{
		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, Expression);

		const FDefaultTranslatorsGuard Guard;
		const FInspectingSubstrateTranslator Translator(Inspect);
		MaterialTranslation::SetSubstrateTranslator(&Translator);
		const FTranslation Translation = Translate(Material, Instance, Usage, bPreview ? Expression : nullptr);
		INFO(Translation.AllErrors());
		// Water and thin translucency need an output node, which Material lacks. The translator looks for it after it emitted the BSDF.
		for (const FString& Error : Translation.Errors)
		{
			CHECK(((Material.GetShadingModels().HasShadingModel(MSM_SingleLayerWater) && Error.Contains(TEXT("SingleLayerWater materials")))
				|| (Material.GetShadingModels().HasShadingModel(MSM_ThinTranslucent) && Error.Contains(TEXT("ThinTranslucent materials")))));
		}
		REQUIRE(Translator.NumInspected == 1);
	}

	// An instance of the material that overrides its shading model.
	TStrongObjectPtr<UMaterialInstanceConstant> NewInstance(UMaterial& Material, EMaterialShadingModel ShadingModel)
	{
		TStrongObjectPtr<UMaterialInstanceConstant> Instance(NewObject<UMaterialInstanceConstant>(GetTransientPackage(), NAME_None, RF_Transient));
		Instance->Parent = &Material;
		Instance->ShadingModels = FMaterialShadingModelField(ShadingModel);
		return Instance;
	}

	UMaterialExpressionConstant* AddConstant(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
		Constant->R = Value;
		return Constant;
	}

	// Gives the material the shading models its graph selects between, which only Engine collects from the graph.
	void SetShadingModels(UMaterial& Material, FMaterialShadingModelField ShadingModels)
	{
		const FStructProperty* Property = FindFProperty<FStructProperty>(UMaterial::StaticClass(), TEXT("ShadingModels"));
		REQUIRE(Property != nullptr);
		*Property->ContainerPtrToValuePtr<FMaterialShadingModelField>(&Material) = ShadingModels;
	}

	FString GetCaptionText(const UMaterialExpression* Expression)
	{
		TArray<FString> Captions;
		Expression->GetCaption(Captions);
		return FString::Join(Captions, TEXT(" "));
	}

	bool IsArgument(TConstArrayView<MIR::FValue*> Arguments, ESubstrateSlabArgument Index, float Value)
	{
		return Arguments[(int32)Index]->EqualsConstant(Value);
	}

	// Indices of the arguments of the conversion of a material authored without Substrate.
	constexpr int32 ConversionMetallic = 2;
	constexpr int32 ConversionRoughness = 3;
	constexpr int32 ConversionAnisotropy = 4;
	constexpr int32 ConversionProfile = 6;
	constexpr int32 ConversionOpacity = 10;
	constexpr int32 ConversionWaterPhaseG = 15;
	constexpr int32 ConversionShadingModel = 17;

	// Registers operators for a material of the given shading models, as the translator does while it builds the Substrate tree.
	class FRecordingTopologyData final : public FSubstrateTranslatorDataInterface
	{
	public:
		explicit FRecordingTopologyData(FMaterialShadingModelField InShadingModels)
			: ShadingModels(InShadingModels)
		{
		}

		virtual void Errorf(const FString&) override {}
		virtual FMaterialShadingModelField GetMaterialShadingModels() override { return ShadingModels; }
		virtual FGuid SubstrateTreeStackGetPathUniqueId() override { return FGuid(); }
		virtual FGuid SubstrateTreeStackGetParentPathUniqueId() override { return FGuid(); }
		virtual bool GetSubstrateTreeOutOfStackDepthOccurred() override { return false; }
		virtual int32 SubstrateThicknessStackGetThicknessIndex() override { return ThicknessIndex; }
		virtual int32 SubstrateThicknessStackPush(UMaterialExpression*, FScalarMaterialInput*) override { return INDEX_NONE; }
		virtual int32 SubstrateThicknessStackPush(UMaterialExpression*, FExpressionInput*) override { return INDEX_NONE; }
		virtual void SubstrateThicknessStackPop() override {}
		virtual FSubstrateThicknessExpression* SubstrateThicknessStackGetExpression(int32) override { return nullptr; }
		virtual FGuid SubstrateTreeStackPush(UMaterialExpression*, uint32) override { return FGuid(); }
		virtual void SubstrateTreeStackPop() override {}
		virtual FSubstrateOperator& SubstrateCompilationRegisterOperator(int32 OperatorType, FGuid, FGuid ChildMaterialExpressionGuid, UMaterialExpression*, FGuid, bool) override
		{
			++NumRegistered;
			Operator.OperatorType = OperatorType;
			Operator.MaterialExpressionGuid = ChildMaterialExpressionGuid;
			return Operator;
		}
		virtual FSubstrateOperator& SubstrateGetDefaultBSDFOperator(FGuid, UMaterialExpression*) override { return Operator; }
		virtual FSubstrateOperator& SubstrateCompilationGetOperator(FGuid) override { return Operator; }
		virtual FSubstrateOperator* SubstrateCompilationGetOperatorFromIndex(int32) override { return nullptr; }
		virtual FMaterialCompiler* GetCompilerLegacy() override { return nullptr; }
		virtual void PushFunction(FMaterialFunctionCompileState*) override {}
		virtual void PopFunction() override {}

		static constexpr int32 ThicknessIndex = 3;
		int32 NumRegistered = 0;

	private:
		FMaterialShadingModelField ShadingModels;
		FSubstrateOperator Operator;
	};
}

// Saved materials name the classes by their /Script/Engine paths.
TEST_CASE("MaterialBuild::SubstrateExpressions::The classes keep their Engine paths", "[MaterialBuild][SubstrateExpressions]")
{
	CHECK(UMaterialExpressionSubstrateShadingModels::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSubstrateShadingModels"));
	CHECK(UMaterialExpressionSubstrateConvertMaterialAttributes::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSubstrateConvertMaterialAttributes"));
	CHECK(UMaterialExpressionSubstrateSlabBSDF::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSubstrateSlabBSDF"));
	CHECK(UMaterialExpressionSubstrateEyeBSDF::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionSubstrateEyeBSDF"));
}

TEST_CASE("MaterialBuild::SubstrateExpressions::New nodes start with their defaults", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const UMaterialExpressionSubstrateShadingModels* ShadingModels = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
	const UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);
	const UMaterialExpressionSubstrateEyeBSDF* Eye = AddExpression<UMaterialExpressionSubstrateEyeBSDF>(*Material);

	const UMaterialExpressionSubstrateConvertMaterialAttributes* Convert = AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material);

	CHECK(ShadingModels->ShadingModelOverride == MSM_DefaultLit);
	CHECK(Convert->ShadingModelOverride == MSM_DefaultLit);
	CHECK(Slab->SubSurfaceType == MSS_Diffusion);

	// The palette lists the conversion nodes apart from the BSDFs.
	REQUIRE(ShadingModels->MenuCategories.Num() == 1);
	CHECK(ShadingModels->MenuCategories[0].ToString() == TEXT("Substrate Conversion"));
	REQUIRE(Convert->MenuCategories.Num() == 1);
	CHECK(Convert->MenuCategories[0].ToString() == TEXT("Substrate Conversion"));
	REQUIRE(Slab->MenuCategories.Num() == 1);
	CHECK(Slab->MenuCategories[0].ToString() == TEXT("Substrate BSDFs"));
	REQUIRE(Eye->MenuCategories.Num() == 1);
	CHECK(Eye->MenuCategories[0].ToString() == TEXT("Substrate BSDFs"));
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Pins have the names and types the editor shows", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();

	SECTION("Shading models")
	{
		UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
		CHECK(GetCaptionText(Node) == TEXT("Substrate Shading Models"));
		CHECK(Node->GetOutputValueType(0) == MCT_Substrate);
		CHECK(Node->IsResultSubstrateMaterial(0, {}));

		// Every input has a pin, a name and a type.
		const TPair<FExpressionInput*, EMaterialValueType> Inputs[] =
		{
			{ &Node->BaseColor, MCT_Float3 }, { &Node->Metallic, MCT_Float1 }, { &Node->Specular, MCT_Float1 }, { &Node->Roughness, MCT_Float1 },
			{ &Node->Anisotropy, MCT_Float1 }, { &Node->EmissiveColor, MCT_Float3 }, { &Node->Normal, MCT_Float3 }, { &Node->Tangent, MCT_Float3 },
			{ &Node->SubSurfaceColor, MCT_Float3 }, { &Node->ClearCoat, MCT_Float1 }, { &Node->ClearCoatRoughness, MCT_Float1 }, { &Node->Opacity, MCT_Float1 },
			{ &Node->TransmittanceColor, MCT_Float3 }, { &Node->WaterScatteringCoefficients, MCT_Float3 }, { &Node->WaterAbsorptionCoefficients, MCT_Float3 },
			{ &Node->WaterPhaseG, MCT_Float1 }, { &Node->ColorScaleBehindWater, MCT_Float3 }, { &Node->ClearCoatNormal, MCT_Float3 }, { &Node->CustomTangent, MCT_Float3 },
			{ &Node->ThinTranslucentSurfaceCoverage, MCT_Float1 }, { &Node->ShadingModel, MCT_ShadingModel },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Inputs); ++Index)
		{
			INFO(Index);
			CHECK(Node->GetInput(Index) == Inputs[Index].Key);
			CHECK(Node->GetInputValueType(Index) == Inputs[Index].Value);
			CHECK(Node->GetInputName(Index) != FName(TEXT("Unknown")));
		}
		CHECK(Node->GetInput(UE_ARRAY_COUNT(Inputs)) == nullptr);

		// The pins several shading models share are named after the one selected.
		CHECK(Node->GetInputName(9) == FName(TEXT("Unused")));
		Node->ShadingModelOverride = MSM_Cloth;
		CHECK(Node->GetInputName(8) == FName(TEXT("Fuzz Color")));
		CHECK(Node->GetInputName(9) == FName(TEXT("Fuzz Amount")));
		Node->ShadingModelOverride = MSM_Hair;
		CHECK(Node->GetInputName(9) == FName(TEXT("Backlit")));
		Node->ShadingModelOverride = MSM_ClearCoat;
		CHECK(Node->GetInputName(9) == FName(TEXT("Clear Coat")));
		CHECK(Node->GetInputName(10) == FName(TEXT("Clear Coat Roughness")));
		CHECK(Node->GetInputName(17) == FName(TEXT("Clear Coat Bottom Normal")));
		Node->ShadingModelOverride = MSM_Eye;
		CHECK(Node->GetInputName(9) == FName(TEXT("Iris Mask")));
		CHECK(Node->GetInputName(10) == FName(TEXT("Iris Distance")));
		CHECK(Node->GetInputName(17) == FName(TEXT("Iris Normal")));
		CHECK(Node->GetInputName(18) == FName(TEXT("Iris Tangent")));

		// A shading model selected per pixel can be any of them.
		Node->ShadingModel.Connect(0, AddConstant(*Material, 1.0f));
		CHECK(Node->GetInputName(8) == FName(TEXT("Subsurface Color")));
		CHECK(Node->GetInputName(9) == FName(TEXT("Custom0")));
		CHECK(Node->GetInputName(10) == FName(TEXT("Custom1")));
		CHECK(Node->GetInputName(17) == FName(TEXT("Unused")));
		CHECK(Node->GetInputName(18) == FName(TEXT("Custom Tangent")));
	}

	SECTION("Convert material attributes")
	{
		UMaterialExpressionSubstrateConvertMaterialAttributes* Node = AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material);
		CHECK(GetCaptionText(Node) == TEXT("Substrate Convert Material Attributes"));
		CHECK(Node->GetOutputValueType(0) == MCT_Substrate);
		CHECK(Node->IsResultSubstrateMaterial(0, {}));
		// It takes material attributes, but does not give any.
		CHECK_FALSE(Node->IsResultMaterialAttributes(0, {}));

		const TTuple<FExpressionInput*, EMaterialValueType, const TCHAR*> Inputs[] =
		{
			{ &Node->MaterialAttributes, MCT_MaterialAttributes, TEXT("Attributes") },
			{ &Node->WaterScatteringCoefficients, MCT_Float3, TEXT("Water Scattering Coefficients (Water)") },
			{ &Node->WaterAbsorptionCoefficients, MCT_Float3, TEXT("Water Absorption Coefficients (Water)") },
			{ &Node->WaterPhaseG, MCT_Float1, TEXT("Water Phase G (Water)") },
			{ &Node->ColorScaleBehindWater, MCT_Float3, TEXT("Color Scale BehindWater (Water)") },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Inputs); ++Index)
		{
			INFO(Index);
			CHECK(Node->GetInput(Index) == Inputs[Index].Get<0>());
			CHECK(Node->GetInputValueType(Index) == Inputs[Index].Get<1>());
			CHECK(Node->GetInputName(Index) == FName(Inputs[Index].Get<2>()));
		}
		CHECK(Node->GetInput(UE_ARRAY_COUNT(Inputs)) == nullptr);
		// The shading model property shows as a pin after the inputs.
		CHECK(Node->GetInputValueType(UE_ARRAY_COUNT(Inputs)) == MCT_ShadingModel);
	}

	SECTION("Slab")
	{
		UMaterialExpressionSubstrateSlabBSDF* Node = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);
		CHECK(Node->GetOutputValueType(0) == MCT_Substrate);
		CHECK(Node->IsResultSubstrateMaterial(0, {}));

		const TTuple<FExpressionInput*, EMaterialValueType, const TCHAR*> Inputs[] =
		{
			{ &Node->DiffuseAlbedo, MCT_Float3, TEXT("Diffuse Albedo") }, { &Node->F0, MCT_Float3, TEXT("F0") }, { &Node->F90, MCT_Float3, TEXT("F90") },
			{ &Node->Roughness, MCT_Float1, TEXT("Roughness") }, { &Node->Anisotropy, MCT_Float1, TEXT("Anisotropy") },
			{ &Node->Normal, MCT_Float3, TEXT("Normal") }, { &Node->Tangent, MCT_Float3, TEXT("Tangent") },
			{ &Node->SSSMFP, MCT_Float3, TEXT("SSS MFP") }, { &Node->SSSMFPScale, MCT_Float1, TEXT("SSS MFP Scale") }, { &Node->SSSPhaseAnisotropy, MCT_Float1, TEXT("SSS Phase Anisotropy") },
			{ &Node->EmissiveColor, MCT_Float3, TEXT("Emissive Color") },
			{ &Node->SecondRoughness, MCT_Float1, TEXT("Second Roughness") }, { &Node->SecondRoughnessWeight, MCT_Float1, TEXT("Second Roughness Weight") },
			{ &Node->FuzzRoughness, MCT_Float1, TEXT("Fuzz Roughness") }, { &Node->FuzzAmount, MCT_Float1, TEXT("Fuzz Amount") }, { &Node->FuzzColor, MCT_Float3, TEXT("Fuzz Color") },
			// Glints depend on the shader platform the editor runs, which says so in the name of their pins.
			{ &Node->GlintValue, MCT_Float, Substrate::IsGlintEnabled(GMaxRHIShaderPlatform) ? TEXT("Glint Density") : TEXT("Glint Density (Disabled)") },
			{ &Node->GlintUV, MCT_Float2, Substrate::IsGlintEnabled(GMaxRHIShaderPlatform) ? TEXT("Glint UVs") : TEXT("Glint UVs (Disabled)") },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Inputs); ++Index)
		{
			INFO(Index);
			// The pins are the input properties in the order they are declared.
			CHECK(Node->GetInput(Index) == Inputs[Index].Get<0>());
			CHECK(Node->GetInputValueType(Index) == Inputs[Index].Get<1>());
			CHECK(Node->GetInputName(Index) == FName(Inputs[Index].Get<2>()));
		}
		CHECK(Node->GetInput(UE_ARRAY_COUNT(Inputs)) == nullptr);
	}

	SECTION("Eye")
	{
		UMaterialExpressionSubstrateEyeBSDF* Node = AddExpression<UMaterialExpressionSubstrateEyeBSDF>(*Material);
		CHECK(GetCaptionText(Node) == TEXT("Substrate Eye BSDF"));
		CHECK(Node->GetOutputValueType(0) == MCT_Substrate);
		CHECK(Node->IsResultSubstrateMaterial(0, {}));

		const TPair<FExpressionInput*, EMaterialValueType> Inputs[] =
		{
			{ &Node->DiffuseColor, MCT_Float3 }, { &Node->Roughness, MCT_Float1 }, { &Node->CorneaNormal, MCT_Float3 }, { &Node->IrisNormal, MCT_Float3 },
			{ &Node->IrisPlaneNormal, MCT_Float3 }, { &Node->IrisMask, MCT_Float1 }, { &Node->IrisDistance, MCT_Float1 }, { &Node->EmissiveColor, MCT_Float3 },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Inputs); ++Index)
		{
			INFO(Index);
			CHECK(Node->GetInput(Index) == Inputs[Index].Key);
			CHECK(Node->GetInputValueType(Index) == Inputs[Index].Value);
		}
		CHECK(Node->GetInput(UE_ARRAY_COUNT(Inputs)) == nullptr);
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Tooltips describe the output and the slab's complexity", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);
	UMaterialExpression* const Nodes[] = { AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material), Slab };
	for (UMaterialExpression* Node : Nodes)
	{
		TArray<FString> OutputToolTip;
		Node->GetConnectorToolTip(INDEX_NONE, 0, OutputToolTip);
		REQUIRE(OutputToolTip.Num() == 1);
		CHECK(OutputToolTip[0] == TEXT("TT Ouput"));
	}

	TArray<FString> ConvertToolTip;
	AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material)->GetConnectorToolTip(INDEX_NONE, 0, ConvertToolTip);
	REQUIRE(ConvertToolTip.Num() == 1);
	CHECK(ConvertToolTip[0] == TEXT("TT Out Substrate Data"));

	TArray<FString> ToolTip;
	Slab->GetExpressionToolTip(ToolTip);
	REQUIRE(ToolTip.Num() == 7);
	CHECK(ToolTip[0] == TEXT("Substrate Slab BSDF"));
	CHECK(ToolTip[1] == TEXT("Complexity = Simple"));
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The slab's complexity follows the features it uses", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);
	UMaterialExpressionConstant* Constant = AddConstant(*Material, 0.5f);

	// The caption is where the editor shows the complexity.
	CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Simple"));

	// The diffuse albedo, F0 and roughness are what a simple slab has.
	Slab->DiffuseAlbedo.Connect(0, Constant);
	Slab->F0.Connect(0, Constant);
	Slab->Roughness.Connect(0, Constant);
	CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Simple"));

	SECTION("Features of a single slab")
	{
		struct FFeature
		{
			FExpressionInput* Input;
			bool (UMaterialExpressionSubstrateSlabBSDF::*Has)() const;
		};
		const FFeature Features[] =
		{
			{ &Slab->F90, &UMaterialExpressionSubstrateSlabBSDF::HasEdgeColor },
			{ &Slab->FuzzAmount, &UMaterialExpressionSubstrateSlabBSDF::HasFuzz },
			{ &Slab->SecondRoughnessWeight, &UMaterialExpressionSubstrateSlabBSDF::HasSecondRoughness },
			{ &Slab->SSSMFP, &UMaterialExpressionSubstrateSlabBSDF::HasMFPPluggedIn },
			{ &Slab->SSSMFP, &UMaterialExpressionSubstrateSlabBSDF::HasSSS },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Features); ++Index)
		{
			INFO(Index);
			CHECK_FALSE((Slab->*Features[Index].Has)());
			Features[Index].Input->Connect(0, Constant);
			CHECK((Slab->*Features[Index].Has)());
			CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Single"));
			*Features[Index].Input = FExpressionInput();
		}
	}

	SECTION("A subsurface profile")
	{
		CHECK_FALSE(Slab->HasSSSProfile());
		Slab->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		CHECK(Slab->HasSSSProfile());
		CHECK(Slab->HasSSS());
		CHECK_FALSE(Slab->HasMFPPluggedIn());
		CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Single"));
	}

	SECTION("Anisotropy and specular profiles are complex")
	{
		CHECK_FALSE(Slab->HasAnisotropy());
		Slab->Anisotropy.Connect(0, Constant);
		CHECK(Slab->HasAnisotropy());
		CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Complex"));
		Slab->Anisotropy = FExpressionInput();

		CHECK_FALSE(Slab->HasSpecularProfile());
		Slab->SpecularProfile = NewObject<USpecularProfile>(Material.Get());
		CHECK(Slab->HasSpecularProfile());
		CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Complex"));
	}

	SECTION("Glints are complex special")
	{
		CHECK_FALSE(Slab->HasGlint());
		Slab->GlintValue.Connect(0, Constant);
		CHECK(Slab->HasGlint());
		CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Complex Special"));
	}

	SECTION("The fuzz roughness alone adds no feature")
	{
		CHECK_FALSE(Slab->HasFuzzRoughness());
		Slab->FuzzRoughness.Connect(0, Constant);
		CHECK(Slab->HasFuzzRoughness());
		CHECK(GetCaptionText(Slab) == TEXT("Substrate Slab BSDF - Simple"));
	}
}

// The shading model names pins and the profile sets the complexity in the caption, so the graph node is rebuilt.
TEST_CASE("MaterialBuild::SubstrateExpressions::Editing a property rebuilds the graph node", "[MaterialBuild][SubstrateExpressions]")
{
	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const TPair<UMaterialExpression*, const TCHAR*> Edits[] =
	{
		{ AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material), TEXT("ShadingModelOverride") },
		{ AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material), TEXT("ShadingModelOverride") },
		{ AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material), TEXT("SubsurfaceProfile") },
	};
	for (const TPair<UMaterialExpression*, const TCHAR*>& Edit : Edits)
	{
		const int32 Before = Recording.NumReconstructedNodes;
		FProperty* Property = Edit.Key->GetClass()->FindPropertyByName(Edit.Value);
		REQUIRE(Property != nullptr);
		FPropertyChangedEvent Changed(Property);
		Edit.Key->PostEditChangeProperty(Changed);
		CHECK(Recording.NumReconstructedNodes == Before + 1);

		// An event naming no property, as an undo sends, leaves the node alone.
		FPropertyChangedEvent NoProperty(nullptr);
		Edit.Key->PostEditChangeProperty(NoProperty);
		CHECK(Recording.NumReconstructedNodes == Before + 1);
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The slab emits its inputs and features", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);

	SECTION("Unconnected")
	{
		InspectBSDF(*Material, Slab, [Slab](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SLAB);
			CHECK(BSDF.Features == ESubstrateBsdfFeature::None);
			CHECK(BSDF.SubSurfaceType == MSS_Diffusion);
			CHECK(BSDF.ExpressionGuid == Slab->MaterialExpressionGuid);
			CHECK_FALSE(BSDF.bWritesEmissive);
			CHECK_FALSE(BSDF.bLegacyConversion);
			CHECK(BSDF.NormalArgument == (int8)ESubstrateSlabArgument::Normal);
			CHECK(BSDF.ThicknessArgument == (int8)ESubstrateSlabArgument::Thickness);
			CHECK(BSDF.TangentArgument == INDEX_NONE);
			REQUIRE(Arguments.Num() == (int32)ESubstrateSlabArgument::Num);
			CHECK(Arguments[(int32)ESubstrateSlabArgument::DiffuseAlbedo]->Equals(Em.ConstantFloat3(FVector3f(0.18f))));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::F90]->Equals(Em.ConstantFloat3(FVector3f::OneVector)));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::Roughness, 0.5f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SSSMFPScale, 1.0f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SSSType, float(MSS_Diffusion)));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::GlintValue, 1.0f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SpecularProfileId, 0.0f));
			// The parameter every material sets to the id of its own profile.
			CHECK(Arguments[(int32)ESubstrateSlabArgument::SSSProfileId]->Equals(Em.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), Em.ConstantFloat(1.0f))));
		});
	}

	SECTION("Connected")
	{
		Slab->Roughness.Connect(0, AddConstant(*Material, 0.11f));
		Slab->Anisotropy.Connect(0, AddConstant(*Material, 0.12f));
		Slab->SSSMFP.Connect(0, AddConstant(*Material, 0.13f));
		Slab->SSSMFPScale.Connect(0, AddConstant(*Material, 0.14f));
		Slab->SSSPhaseAnisotropy.Connect(0, AddConstant(*Material, 0.15f));
		Slab->SecondRoughness.Connect(0, AddConstant(*Material, 0.16f));
		Slab->SecondRoughnessWeight.Connect(0, AddConstant(*Material, 0.17f));
		Slab->FuzzAmount.Connect(0, AddConstant(*Material, 0.18f));
		Slab->GlintValue.Connect(0, AddConstant(*Material, 0.19f));
		Slab->F90.Connect(0, AddConstant(*Material, 0.21f));
		Slab->EmissiveColor.Connect(0, AddConstant(*Material, 0.22f));
		Slab->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		Slab->SubsurfaceProfile->Guid = FGuid(1, 2, 3, 4);
		Slab->SpecularProfile = NewObject<USpecularProfile>(Material.Get());
		Slab->SpecularProfile->Guid = FGuid(5, 6, 7, 8);
		Slab->SubSurfaceType = MSS_Wrap;

		InspectBSDF(*Material, Slab, [Slab](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == (ESubstrateBsdfFeature::EdgeColor | ESubstrateBsdfFeature::Fuzz | ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat | ESubstrateBsdfFeature::SSS
				| ESubstrateBsdfFeature::MFPPluggedIn | ESubstrateBsdfFeature::Anisotropy | ESubstrateBsdfFeature::Glint | ESubstrateBsdfFeature::SpecularProfile));
			CHECK(BSDF.SubSurfaceType == MSS_Wrap);
			CHECK(BSDF.bWritesEmissive);
			// Only an anisotropic slab reads a tangent, after the arguments of the shader function.
			CHECK(BSDF.TangentArgument == (int8)ESubstrateSlabArgument::Tangent);
			REQUIRE(Arguments.Num() == (int32)ESubstrateSlabArgument::Num + 1);
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::Roughness, 0.11f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::Anisotropy, 0.12f));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::SSSMFP]->Equals(Em.ConstantFloat3(FVector3f(0.13f))));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SSSMFPScale, 0.14f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SSSPhaseAnisotropy, 0.15f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SSSType, float(MSS_Wrap)));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SecondRoughness, 0.16f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::SecondRoughnessWeight, 0.17f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::FuzzAmount, 0.18f));
			// Fuzz without a roughness of its own takes the one of the slab.
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::FuzzRoughness, 0.11f));
			CHECK(IsArgument(Arguments, ESubstrateSlabArgument::GlintValue, 0.19f));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::F90]->Equals(Em.ConstantFloat3(FVector3f(0.21f))));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::EmissiveColor]->Equals(Em.ConstantFloat3(FVector3f(0.22f))));
			// Each profile is a parameter of its own, whose name the renderer looks the profile up by.
			CHECK(Arguments[(int32)ESubstrateSlabArgument::SSSProfileId]->Equals(Em.NamedPrimitiveUniform(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Slab->SubsurfaceProfile), Em.ConstantFloat(1.0f))));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::SpecularProfileId]->Equals(Em.NamedPrimitiveUniform(SpecularProfile::CreateSpecularProfileParameterName(Slab->SpecularProfile), Em.ConstantFloat(1.0f))));

			// The features the tree simplification takes away are turned off, and only those.
			REQUIRE(BSDF.ReduceFeatures != nullptr);
			TArray<MIR::FValueRef> Reduced;
			for (MIR::FValue* Argument : Arguments)
			{
				Reduced.Add(Argument);
			}
			BSDF.ReduceFeatures(Em, Reduced, ESubstrateBsdfFeature::Fuzz);
			CHECK(Reduced[(int32)ESubstrateSlabArgument::FuzzAmount]->EqualsConstant(0.18f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::Roughness]->EqualsConstant(0.11f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::Anisotropy]->EqualsConstant(0.0f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::SecondRoughnessWeight]->EqualsConstant(0.0f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::GlintValue]->EqualsConstant(1.0f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::SpecularProfileId]->EqualsConstant(0.0f));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::SSSMFP]->Equals(Em.ConstantFloat3(FVector3f::ZeroVector)));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::F90]->Equals(Em.ConstantFloat3(FVector3f::OneVector)));
			CHECK(Reduced[(int32)ESubstrateSlabArgument::SSSProfileId]->Equals(Em.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), Em.ConstantFloat(1.0f))));
		});
	}

	SECTION("A profile gives a second specular lobe, and no subsurface type ignores the mean free path")
	{
		Slab->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		Slab->SSSMFP.Connect(0, AddConstant(*Material, 0.13f));
		Slab->SubSurfaceType = MSS_None;
		InspectBSDF(*Material, Slab, [](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == (ESubstrateBsdfFeature::SSS | ESubstrateBsdfFeature::MFPPluggedIn | ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat));
			CHECK(Arguments[(int32)ESubstrateSlabArgument::SSSMFP]->Equals(Em.ConstantFloat3(FVector3f::ZeroVector)));
		});
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The eye emits its inputs and features", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateEyeBSDF* Eye = AddExpression<UMaterialExpressionSubstrateEyeBSDF>(*Material);

	SECTION("Unconnected")
	{
		InspectBSDF(*Material, Eye, [](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_EYE);
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Eye);
			CHECK_FALSE(BSDF.bWritesEmissive);
			REQUIRE(Arguments.Num() == 9);
			CHECK(BSDF.NormalArgument == 8);
			CHECK(Arguments[1]->EqualsConstant(0.5f));
			CHECK(Arguments[6]->Equals(Em.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), Em.ConstantFloat(1.0f))));
			// The cornea normal defaults to the vertex tangent, the iris normals to the vertex normal.
			CHECK(Arguments[8]->Equals(Em.Builtin(MaterialBuiltins::VertexTangent)));
			CHECK(Arguments[4]->Equals(Em.Builtin(MaterialBuiltins::VertexNormal)));
			CHECK(Arguments[5]->Equals(Em.Builtin(MaterialBuiltins::VertexNormal)));
		});
	}

	SECTION("Connected")
	{
		UMaterialExpressionConstant3Vector* Direction = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		Direction->Constant = FLinearColor(0.0f, 0.0f, 1.0f);
		Eye->Roughness.Connect(0, AddConstant(*Material, 0.31f));
		Eye->IrisMask.Connect(0, AddConstant(*Material, 0.32f));
		Eye->IrisDistance.Connect(0, AddConstant(*Material, 0.33f));
		Eye->EmissiveColor.Connect(0, AddConstant(*Material, 0.34f));
		Eye->IrisNormal.Connect(0, Direction);
		Eye->IrisPlaneNormal.Connect(0, Direction);
		Eye->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		Eye->SubsurfaceProfile->Guid = FGuid(1, 2, 3, 4);
		InspectBSDF(*Material, Eye, [Eye](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == (ESubstrateBsdfFeature::Eye | ESubstrateBsdfFeature::EyeIrisNormalPluggedIn | ESubstrateBsdfFeature::EyeIrisTangentPluggedIn));
			CHECK(BSDF.bWritesEmissive);
			REQUIRE(Arguments.Num() == 9);
			CHECK(Arguments[1]->EqualsConstant(0.31f));
			CHECK(Arguments[2]->EqualsConstant(0.32f));
			CHECK(Arguments[3]->EqualsConstant(0.33f));
			CHECK(Arguments[7]->Equals(Em.ConstantFloat3(FVector3f(0.34f))));
			CHECK(Arguments[6]->Equals(Em.NamedPrimitiveUniform(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Eye->SubsurfaceProfile), Em.ConstantFloat(1.0f))));
		});
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Each shading model converts to its BSDF", "[MaterialBuild][SubstrateExpressions]")
{
	struct FConversion
	{
		EMaterialShadingModel ShadingModel;
		uint8 BSDFType;
		// What the shading model needs on top of the anisotropy the node connects.
		ESubstrateBsdfFeature Features;
		bool bKeepsAnisotropy;
	};
	const FConversion Conversions[] =
	{
		{ MSM_Unlit, SUBSTRATE_BSDF_TYPE_UNLIT, ESubstrateBsdfFeature::None, false },
		{ MSM_DefaultLit, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::None, true },
		{ MSM_Subsurface, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, true },
		{ MSM_PreintegratedSkin, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, true },
		{ MSM_SubsurfaceProfile, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, true },
		{ MSM_TwoSidedFoliage, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, true },
		{ MSM_Cloth, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Fuzz, true },
		{ MSM_ClearCoat, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat, true },
		{ MSM_ThinTranslucent, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::MFPPluggedIn, true },
		{ MSM_Hair, SUBSTRATE_BSDF_TYPE_HAIR, ESubstrateBsdfFeature::Hair, false },
		{ MSM_Eye, SUBSTRATE_BSDF_TYPE_EYE, ESubstrateBsdfFeature::Eye, false },
		{ MSM_SingleLayerWater, SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER, ESubstrateBsdfFeature::None, false },
	};
	for (const FConversion& Conversion : Conversions)
	{
		INFO((int32)Conversion.ShadingModel);
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		Material->SetShadingModel(Conversion.ShadingModel);
		UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
		Node->ShadingModelOverride = Conversion.ShadingModel;
		Node->Anisotropy.Connect(0, AddConstant(*Material, 0.5f));
		CHECK(Node->HasAnisotropy());
		InspectBSDF(*Material, Node, [&Conversion](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.bLegacyConversion);
			CHECK(BSDF.BSDFType == Conversion.BSDFType);
			CHECK(BSDF.Features == (Conversion.Features | (Conversion.bKeepsAnisotropy ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None)));
			// Unlit is what emits, whatever is connected.
			CHECK(BSDF.bWritesEmissive == (Conversion.ShadingModel == MSM_Unlit));
			CHECK(BSDF.SubUsage == SUBSTRATE_OPERATOR_SUBUSAGE_NONE);
			REQUIRE(Arguments.Num() == 22);
			CHECK(Arguments[ConversionShadingModel]->EqualsConstant(float(Conversion.ShadingModel)));
		});
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The conversion reads the profile and the clear coat and eye normals", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
	UMaterialExpressionConstant3Vector* Direction = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	Direction->Constant = FLinearColor(0.0f, 0.0f, 1.0f);

	SECTION("Without them")
	{
		CHECK_FALSE(Node->HasSSS());
		InspectBSDF(*Material, Node, [](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.CoatNormalArgument == INDEX_NONE);
			CHECK(Arguments[ConversionProfile]->Equals(Em.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), Em.ConstantFloat(1.0f))));
		});
	}

	SECTION("With them")
	{
		Material->SetShadingModel(MSM_Eye);
		Node->ShadingModelOverride = MSM_Eye;
		Node->ClearCoatNormal.Connect(0, Direction);
		Node->CustomTangent.Connect(0, Direction);
		Node->EmissiveColor.Connect(0, AddConstant(*Material, 0.5f));
		Node->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		Node->SubsurfaceProfile->Guid = FGuid(1, 2, 3, 4);
		CHECK(Node->HasSSS());
		InspectBSDF(*Material, Node, [Node](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == (ESubstrateBsdfFeature::Eye | ESubstrateBsdfFeature::EyeIrisNormalPluggedIn | ESubstrateBsdfFeature::EyeIrisTangentPluggedIn));
			CHECK(BSDF.bWritesEmissive);
			CHECK(BSDF.CoatNormalArgument == 20);
			CHECK(Arguments[ConversionProfile]->Equals(Em.NamedPrimitiveUniform(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Node->SubsurfaceProfile), Em.ConstantFloat(1.0f))));
			// The custom tangent is taken as it is, while the normal is moved from tangent to world space.
			CHECK(Arguments[21]->Equals(Em.ConstantFloat3(FVector3f(0.0f, 0.0f, 1.0f))));
			CHECK_FALSE(Arguments[20]->Equals(Em.ConstantFloat3(FVector3f(0.0f, 0.0f, 1.0f))));
		});
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The conversion covers every shading model the material can have", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);

	SECTION("Several shading models")
	{
		FMaterialShadingModelField LitAndCloth(MSM_DefaultLit);
		LitAndCloth.AddShadingModel(MSM_Cloth);
		SetShadingModels(*Material, LitAndCloth);
		Node->ShadingModel.Connect(0, AddConstant(*Material, float(MSM_Cloth)));
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(FStringView(BSDF.Code).Contains(TEXTVIEW("SubstrateConvertLegacyMaterialDynamic")));
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SLAB);
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Fuzz);
			CHECK(Arguments[ConversionShadingModel]->EqualsConstant(float(MSM_Cloth)));
		});
	}

	// The slab holds the features of the eye, which its complexity depends on.
	SECTION("A single one selected by an expression")
	{
		Material->SetShadingModel(MSM_Eye);
		Node->ShadingModel.Connect(0, AddConstant(*Material, float(MSM_Eye)));
		Node->ClearCoatNormal.Connect(0, AddExpression<UMaterialExpressionConstant3Vector>(*Material));
		Node->Anisotropy.Connect(0, AddConstant(*Material, 0.5f));
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*>)
		{
			CHECK(FStringView(BSDF.Code).Contains(TEXTVIEW("SubstrateConvertLegacyMaterialStatic")));
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SLAB);
			CHECK(BSDF.Features == (ESubstrateBsdfFeature::Eye | ESubstrateBsdfFeature::SSS | ESubstrateBsdfFeature::EyeIrisNormalPluggedIn | ESubstrateBsdfFeature::Anisotropy));
		});
	}

	SECTION("Only unlit, selected by an expression")
	{
		Material->SetShadingModel(MSM_Unlit);
		Node->ShadingModel.Connect(0, AddConstant(*Material, float(MSM_Unlit)));
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*>)
		{
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_UNLIT);
			CHECK_FALSE(BSDF.bWritesEmissive);
		});
	}

	SECTION("An instance overrides several of them with one")
	{
		FMaterialShadingModelField LitAndHair(MSM_DefaultLit);
		LitAndHair.AddShadingModel(MSM_Hair);
		SetShadingModels(*Material, LitAndHair);
		const TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewInstance(*Material, MSM_Cloth);
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(FStringView(BSDF.Code).Contains(TEXTVIEW("SubstrateConvertLegacyMaterialStatic")));
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Fuzz);
			CHECK(Arguments[ConversionShadingModel]->EqualsConstant(float(MSM_Cloth)));
		}, Instance.Get());
	}
}

// Engine converts the root node of a material authored without Substrate, which is what passes the editor only data.
TEST_CASE("MaterialBuild::SubstrateExpressions::Converting the root node of a decal makes a decal", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
	Material->BlendMode = BLEND_Translucent;
	Material->GetEditorOnlyData()->Roughness.UseConstant = true;
	Material->GetEditorOnlyData()->Roughness.Constant = 0.15f;

	const EMaterialDomain Domains[] = { MD_Surface, MD_DeferredDecal };
	for (EMaterialDomain Domain : Domains)
	{
		INFO((int32)Domain);
		Material->MaterialDomain = Domain;
		InspectBSDF(*Material, Node, [&Material, Domain](FMaterialEmitter& Em, const FSubstrateBSDFExtern& NodeBSDF, TConstArrayView<MIR::FValue*>)
		{
			// The node itself never makes one.
			CHECK(NodeBSDF.SubUsage == SUBSTRATE_OPERATOR_SUBUSAGE_NONE);

			UMaterialEditorOnlyData* Root = Material->GetEditorOnlyData();
			FExpressionInput Unconnected;
			const MIR::FValueRef Converted = UMaterialExpressionSubstrateShadingModels::BuildCommon(Em, Material.Get(),
				Root->BaseColor, Root->Specular, Root->Metallic, Root->Roughness, Root->EmissiveColor,
				Root->Opacity, Root->SubsurfaceColor, Root->ClearCoat, Root->ClearCoatRoughness,
				Root->ShadingModelFromMaterialExpression, MSM_DefaultLit,
				Unconnected, Unconnected, Unconnected, Unconnected, Unconnected, Unconnected,
				false, Root->Anisotropy, Root->Normal, Root->Tangent, Unconnected, Unconnected,
				false, nullptr, Root);
			REQUIRE(Converted.IsValid());
			const FSubstrateBSDFExtern* BSDF = Converted->AsExternDefinition<FSubstrateBSDFExtern>();
			REQUIRE(BSDF != nullptr);
			CHECK(BSDF->SubUsage == (Domain == MD_DeferredDecal ? SUBSTRATE_OPERATOR_SUBUSAGE_DECAL : SUBSTRATE_OPERATOR_SUBUSAGE_NONE));
			// The constants of the root node pins are their defaults.
			CHECK(Converted->As<MIR::FExtern>()->GetArguments()[ConversionRoughness]->EqualsConstant(0.15f));
		});
	}
}

// Must match the BSDFs the conversion emits, as the tree is built before them.
TEST_CASE("MaterialBuild::SubstrateExpressions::The shading models node registers the operator of its shading models", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	FExpressionInput Connected;
	Connected.Connect(0, AddConstant(*Material, 0.5f));
	const FExpressionInput Unconnected;
	FMaterialShadingModelField LitAndCloth(MSM_DefaultLit);
	LitAndCloth.AddShadingModel(MSM_Cloth);

	const ESubstrateBsdfFeature IrisFeatures = ESubstrateBsdfFeature::EyeIrisNormalPluggedIn | ESubstrateBsdfFeature::EyeIrisTangentPluggedIn;
	struct FCase
	{
		FMaterialShadingModelField ShadingModels;
		bool bShadingModelConnected;
		int32 BSDFType;
		// Expected when only the emissive color is connected, and what connecting the anisotropy and the iris directions adds.
		ESubstrateBsdfFeature Features;
		ESubstrateBsdfFeature ConnectedFeatures;
		bool bWritesEmissive;
	};
	const ESubstrateBsdfFeature None = ESubstrateBsdfFeature::None;
	const ESubstrateBsdfFeature Anisotropy = ESubstrateBsdfFeature::Anisotropy;
	const FCase Cases[] =
	{
		{ FMaterialShadingModelField(MSM_Unlit), false, SUBSTRATE_BSDF_TYPE_UNLIT, None, None, true },
		{ FMaterialShadingModelField(MSM_DefaultLit), false, SUBSTRATE_BSDF_TYPE_SLAB, None, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_ThinTranslucent), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::MFPPluggedIn, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_Subsurface), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_SubsurfaceProfile), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_TwoSidedFoliage), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_PreintegratedSkin), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_Cloth), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Fuzz, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_ClearCoat), false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_Hair), false, SUBSTRATE_BSDF_TYPE_HAIR, ESubstrateBsdfFeature::Hair, None, true },
		{ FMaterialShadingModelField(MSM_Eye), false, SUBSTRATE_BSDF_TYPE_EYE, ESubstrateBsdfFeature::Eye, IrisFeatures, true },
		{ FMaterialShadingModelField(MSM_SingleLayerWater), false, SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER, None, None, true },
		{ LitAndCloth, false, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Fuzz, Anisotropy, true },
		{ FMaterialShadingModelField(MSM_Eye), true, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Eye | ESubstrateBsdfFeature::SSS, Anisotropy | IrisFeatures, true },
		// Only unlit keeps its fast path, which writes no emissive when an expression selects it.
		{ FMaterialShadingModelField(MSM_Unlit), true, SUBSTRATE_BSDF_TYPE_UNLIT, None, None, false },
	};
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Cases); ++Index)
	{
		for (const bool bConnect : { false, true })
		{
			INFO(Index << " connected " << bConnect);
			const FCase& Case = Cases[Index];
			const FExpressionInput& Input = bConnect ? Connected : Unconnected;
			const FGuid ExpressionGuid(1, 2, 3, 4);
			FRecordingTopologyData Data(Case.ShadingModels);
			const FSubstrateOperator* Operator = UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
				Data, ExpressionGuid, nullptr, 0, Connected, Input, Input, Input, Case.bShadingModelConnected ? Connected : Unconnected);
			REQUIRE(Operator != nullptr);
			CHECK(Data.NumRegistered == 1);
			CHECK(Operator->OperatorType == SUBSTRATE_OPERATOR_BSDF_LEGACY);
			CHECK(Operator->MaterialExpressionGuid == ExpressionGuid);
			CHECK(Operator->ThicknessIndex == FRecordingTopologyData::ThicknessIndex);
			CHECK(Operator->BSDFType == Case.BSDFType);
			CHECK(Operator->BSDFFeatures == (Case.Features | (bConnect ? Case.ConnectedFeatures : None)));
			CHECK((Operator->bBSDFWritesEmissive != 0) == Case.bWritesEmissive);
		}
	}

	// Without an emissive color connected, a slab writes none.
	FRecordingTopologyData Data{FMaterialShadingModelField(MSM_DefaultLit)};
	const FSubstrateOperator* Operator = UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
		Data, FGuid(1, 2, 3, 4), nullptr, 0, Unconnected, Unconnected, Unconnected, Unconnected, Unconnected);
	REQUIRE(Operator != nullptr);
	CHECK(Operator->bBSDFWritesEmissive == 0);
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Material bakes and node previews read the opacity of an opaque material", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
	Node->Opacity.Connect(0, AddConstant(*Material, 0.25f));
	auto CheckOpacity = [](FMaterialEmitter&, const FSubstrateBSDFExtern&, TConstArrayView<MIR::FValue*> Arguments)
	{
		CHECK(Arguments[ConversionOpacity]->EqualsConstant(0.25f));
	};

	SECTION("Material bake")
	{
		InspectBSDF(*Material, Node, CheckOpacity, nullptr, EMaterialShaderMapUsage::MaterialExportOpacity);
	}

	SECTION("Node preview")
	{
		InspectBSDF(*Material, Node, CheckOpacity, nullptr, EMaterialShaderMapUsage::Default, true);
	}
}

// An opaque material pays for the opacity only with a shading model that reads it.
TEST_CASE("MaterialBuild::SubstrateExpressions::The conversion skips the opacity an opaque material does not read", "[MaterialBuild][SubstrateExpressions]")
{
	struct FCase
	{
		EMaterialShadingModel ShadingModel;
		EBlendMode BlendMode;
		float ExpectedOpacity;
	};
	const FCase Cases[] =
	{
		{ MSM_DefaultLit, BLEND_Opaque, 1.0f },
		{ MSM_DefaultLit, BLEND_Masked, 1.0f },
		{ MSM_ClearCoat, BLEND_Opaque, 1.0f },
		{ MSM_DefaultLit, BLEND_Translucent, 0.25f },
		{ MSM_Subsurface, BLEND_Opaque, 0.25f },
		{ MSM_SubsurfaceProfile, BLEND_Opaque, 0.25f },
		{ MSM_TwoSidedFoliage, BLEND_Opaque, 0.25f },
		{ MSM_PreintegratedSkin, BLEND_Opaque, 0.25f },
		{ MSM_SingleLayerWater, BLEND_Opaque, 0.25f },
	};
	for (const FCase& Case : Cases)
	{
		INFO((int32)Case.ShadingModel << " blend mode " << (int32)Case.BlendMode);
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		Material->SetShadingModel(Case.ShadingModel);
		Material->BlendMode = Case.BlendMode;
		UMaterialExpressionSubstrateShadingModels* Node = AddExpression<UMaterialExpressionSubstrateShadingModels>(*Material);
		Node->ShadingModelOverride = Case.ShadingModel;
		Node->Opacity.Connect(0, AddConstant(*Material, 0.25f));
		InspectBSDF(*Material, Node, [&Case](FMaterialEmitter&, const FSubstrateBSDFExtern&, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(Arguments[ConversionOpacity]->EqualsConstant(Case.ExpectedOpacity));
		});
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Material attributes convert to a BSDF", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
	Make->Metallic.Connect(0, AddConstant(*Material, 0.11f));
	Make->Roughness.Connect(0, AddConstant(*Material, 0.12f));
	UMaterialExpressionSubstrateConvertMaterialAttributes* Node = AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material);
	Node->MaterialAttributes.Connect(0, Make);

	SECTION("The attributes are read")
	{
		Node->WaterPhaseG.Connect(0, AddConstant(*Material, 0.13f));
		InspectBSDF(*Material, Node, [](FMaterialEmitter& Em, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.bLegacyConversion);
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SLAB);
			CHECK(BSDF.Features == ESubstrateBsdfFeature::None);
			CHECK_FALSE(BSDF.bWritesEmissive);
			// Material attributes have no clear coat normal.
			CHECK(BSDF.CoatNormalArgument == INDEX_NONE);
			REQUIRE(Arguments.Num() == 22);
			CHECK(Arguments[ConversionMetallic]->EqualsConstant(0.11f));
			CHECK(Arguments[ConversionRoughness]->EqualsConstant(0.12f));
			CHECK(Arguments[ConversionAnisotropy]->EqualsConstant(0.0f));
			CHECK(Arguments[ConversionWaterPhaseG]->EqualsConstant(0.13f));
			CHECK(Arguments[ConversionShadingModel]->EqualsConstant(float(MSM_DefaultLit)));
			CHECK(Arguments[ConversionProfile]->Equals(Em.NamedPrimitiveUniform(UE::Materials::GetSubsurfaceProfileParameterName(), Em.ConstantFloat(1.0f))));
		});
	}

	SECTION("The anisotropy feature follows the attributes the material connects")
	{
		Make->Anisotropy.Connect(0, AddConstant(*Material, 0.14f));
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Anisotropy);
			CHECK(Arguments[ConversionAnisotropy]->EqualsConstant(0.14f));
		});
	}

	SECTION("The profile of the node")
	{
		CHECK_FALSE(Node->HasSSS());
		Node->SubsurfaceProfile = NewObject<USubsurfaceProfile>(Material.Get());
		Node->SubsurfaceProfile->Guid = FGuid(1, 2, 3, 4);
		CHECK(Node->HasSSS());
		InspectBSDF(*Material, Node, [Node](FMaterialEmitter& Em, const FSubstrateBSDFExtern&, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(Arguments[ConversionProfile]->Equals(Em.NamedPrimitiveUniform(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Node->SubsurfaceProfile), Em.ConstantFloat(1.0f))));
		});
	}

	SECTION("In compatibility mode, connected attributes without a value are the default ones")
	{
		// A static switch with nothing connected to its active input gives no value, which is an error in the other modes.
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Compatibility;
		Node->MaterialAttributes.Connect(0, AddExpression<UMaterialExpressionStaticSwitch>(*Material));
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern&, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(Arguments[ConversionMetallic]->EqualsConstant(0.0f));
			CHECK(Arguments[ConversionRoughness]->EqualsConstant(0.5f));
		});
	}

	SECTION("Several shading models are selected per pixel")
	{
		FMaterialShadingModelField LitAndCloth(MSM_DefaultLit);
		LitAndCloth.AddShadingModel(MSM_Cloth);
		SetShadingModels(*Material, LitAndCloth);
		// The shading model of the node is not used.
		Node->ShadingModelOverride = MSM_Hair;
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(FStringView(BSDF.Code).Contains(TEXTVIEW("SubstrateConvertLegacyMaterialDynamic")));
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SLAB);
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Fuzz);
			CHECK_FALSE(Arguments[ConversionShadingModel]->EqualsConstant(float(MSM_Hair)));
		});
	}

	SECTION("An instance overrides the shading model")
	{
		const TStrongObjectPtr<UMaterialInstanceConstant> Instance = NewInstance(*Material, MSM_Cloth);
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*> Arguments)
		{
			CHECK(BSDF.Features == ESubstrateBsdfFeature::Fuzz);
			CHECK(Arguments[ConversionShadingModel]->EqualsConstant(float(MSM_Cloth)));
		}, Instance.Get());
	}

	SECTION("Water writes emissive, which attributes always carry")
	{
		Material->SetShadingModel(MSM_SingleLayerWater);
		Node->ShadingModelOverride = MSM_SingleLayerWater;
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*>)
		{
			CHECK(BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER);
			CHECK(BSDF.bWritesEmissive);
		});
	}

	SECTION("Thin translucency has no mean free path, as attributes carry no transmittance")
	{
		Material->SetShadingModel(MSM_ThinTranslucent);
		Node->ShadingModelOverride = MSM_ThinTranslucent;
		InspectBSDF(*Material, Node, [](FMaterialEmitter&, const FSubstrateBSDFExtern& BSDF, TConstArrayView<MIR::FValue*>)
		{
			CHECK(BSDF.Features == ESubstrateBsdfFeature::None);
		});
	}
}

// The tree is built from the shading models before any code is emitted, so it must reserve what the BSDF then needs.
TEST_CASE("MaterialBuild::SubstrateExpressions::Material attributes register the operator of their shading model", "[MaterialBuild][SubstrateExpressions]")
{
	const uint64 AnisotropyConnected = FMaterialAttributeDefinitions::GetBitmask(MP_Anisotropy);
	const uint64 ShadingModelConnected = FMaterialAttributeDefinitions::GetBitmask(MP_ShadingModel);
	FMaterialShadingModelField LitAndCloth(MSM_DefaultLit);
	LitAndCloth.AddShadingModel(MSM_Cloth);

	struct FCase
	{
		FMaterialShadingModelField ShadingModels;
		uint64 ConnectedAttributes;
		int32 BSDFType;
		ESubstrateBsdfFeature Features;
		// Whether the node asks for the shading model attribute.
		bool bShadingModelFromExpression = false;
	};
	const FCase Cases[] =
	{
		{ FMaterialShadingModelField(MSM_Unlit), AnisotropyConnected, SUBSTRATE_BSDF_TYPE_UNLIT, ESubstrateBsdfFeature::None },
		{ FMaterialShadingModelField(MSM_DefaultLit), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::None },
		{ FMaterialShadingModelField(MSM_DefaultLit), AnisotropyConnected, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Anisotropy },
		{ FMaterialShadingModelField(MSM_ThinTranslucent), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::None },
		{ FMaterialShadingModelField(MSM_Subsurface), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS },
		{ FMaterialShadingModelField(MSM_SubsurfaceProfile), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS },
		{ FMaterialShadingModelField(MSM_TwoSidedFoliage), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS },
		{ FMaterialShadingModelField(MSM_PreintegratedSkin), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SSS },
		{ FMaterialShadingModelField(MSM_Cloth), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Fuzz },
		{ FMaterialShadingModelField(MSM_ClearCoat), AnisotropyConnected, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat | ESubstrateBsdfFeature::Anisotropy },
		{ FMaterialShadingModelField(MSM_Hair), 0, SUBSTRATE_BSDF_TYPE_HAIR, ESubstrateBsdfFeature::Hair },
		{ FMaterialShadingModelField(MSM_Eye), 0, SUBSTRATE_BSDF_TYPE_EYE, ESubstrateBsdfFeature::Eye },
		{ FMaterialShadingModelField(MSM_SingleLayerWater), 0, SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER, ESubstrateBsdfFeature::None },
		// Several shading models, or one selected per pixel, make a slab with the features of them all.
		{ LitAndCloth, 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Fuzz },
		{ FMaterialShadingModelField(MSM_Hair), ShadingModelConnected, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Hair },
		{ FMaterialShadingModelField(MSM_Hair), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::Hair, true },
		// A Select node picking either attributes or a toon BSDF.
		{ FMaterialShadingModelField(MSM_Strata), 0, SUBSTRATE_BSDF_TYPE_SLAB, ESubstrateBsdfFeature::None },
	};
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Cases); ++Index)
	{
		INFO(Index);
		const FCase& Case = Cases[Index];
		const FGuid ExpressionGuid(1, 2, 3, 4);
		FRecordingTopologyData Data(Case.ShadingModels);
		const FSubstrateOperator* Operator = UMaterialExpressionSubstrateConvertMaterialAttributes::SubstrateGenerateMaterialTopologyTreeCommon(
			Data, ExpressionGuid, nullptr, 0, Case.ConnectedAttributes, Case.bShadingModelFromExpression, true);
		REQUIRE(Operator != nullptr);
		CHECK(Data.NumRegistered == 1);
		CHECK(Operator->OperatorType == SUBSTRATE_OPERATOR_BSDF_LEGACY);
		CHECK(Operator->MaterialExpressionGuid == ExpressionGuid);
		CHECK(Operator->ThicknessIndex == FRecordingTopologyData::ThicknessIndex);
		CHECK(Operator->BSDFType == Case.BSDFType);
		CHECK(Operator->BSDFFeatures == Case.Features);
		CHECK((Operator->bBSDFWritesEmissive != 0) == (Case.BSDFType == SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER));
	}
}

TEST_CASE("MaterialBuild::SubstrateExpressions::The connected attributes include those set in functions", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const TStrongObjectPtr<UMaterialFunction> Function = NewFunction(TEXT("SubstrateConnectedAttributes"));

	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
	Make->Roughness.Connect(0, AddConstant(*Material, 0.5f));

	UMaterialExpressionSetMaterialAttributes* Set = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Function);
	Set->AttributeSetTypes = { FMaterialAttributeDefinitions::GetID(MP_Metallic) };
	Set->Inputs.SetNum(2);

	UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	Call->MaterialFunction = Function.Get();
	// A call to no function, and an expression whose class no longer loads.
	UMaterialExpressionMaterialFunctionCall* EmptyCall = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);

	const uint64 Roughness = FMaterialAttributeDefinitions::GetBitmask(MP_Roughness);
	const uint64 Metallic = FMaterialAttributeDefinitions::GetBitmask(MP_Metallic);

	UMaterialExpression* const WithoutCall[] = { Make, EmptyCall, nullptr };
	CHECK(FMaterialAttributeDefinitions::GetConnectedMaterialAttributesBitmask(MakeConstArrayView(WithoutCall)) == Roughness);

	const TObjectPtr<UMaterialExpression> WithCall[] = { Make, EmptyCall, nullptr, Call };
	CHECK(FMaterialAttributeDefinitions::GetConnectedMaterialAttributesBitmask(MakeConstArrayView(WithCall)) == (Roughness | Metallic));
}

TEST_CASE("MaterialBuild::SubstrateExpressions::Substrate converts the declared shading models when expressions select them", "[MaterialBuild][SubstrateExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	FMaterialModuleParams Params;
	Params.ShaderPlatform = SP_PCD3D_SM6;
	Params.ShadingModels.AddShadingModel(MSM_DefaultLit);
	Params.ShadingModels.AddShadingModel(MSM_Cloth);

	// Otherwise the ones the platform compiles.
	CHECK(Params.GetSubstrateShadingModels() == Params.GetPlatformShadingModels());
	Params.bIsShadingModelFromMaterialExpression = true;
	CHECK(Params.GetSubstrateShadingModels() == Params.ShadingModels);

	// A node preview is unlit in both cases.
	Params.PreviewExpression = AddConstant(*Material, 1.0f);
	CHECK(Params.GetSubstrateShadingModels() == FMaterialShadingModelField(MSM_Unlit));
	Params.bIsShadingModelFromMaterialExpression = false;
	CHECK(Params.GetSubstrateShadingModels() == FMaterialShadingModelField(MSM_Unlit));
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
