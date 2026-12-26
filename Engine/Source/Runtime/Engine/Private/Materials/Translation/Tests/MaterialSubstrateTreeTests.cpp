// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Algo/Find.h"
#include "Containers/ArrayView.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionQualitySwitch.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "RenderUtils.h"
#include "UObject/Package.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialBuildData.h"

// Tests of the Substrate tree the translator builds from the Substrate nodes the expressions emit: each builds a front
// material by hand and checks the Substrate calls the tree of each compilation context translates to.
namespace UE::MaterialSubstrateTreeTests
{
	using namespace UE::MaterialTranslationTests;

	static const EMaterialTranslatorProfile GProfiles[] = { EMaterialTranslatorProfile::Standard, EMaterialTranslatorProfile::Compatibility };

	// Returns the translator profiles to test, none when Substrate is disabled: the test is then skipped.
	static TConstArrayView<EMaterialTranslatorProfile> GetProfilesIfSubstrateEnabled(FAutomationTestBase& Test)
	{
		if (!Substrate::IsSubstrateEnabled())
		{
			Test.AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
			return {};
		}
		return GProfiles;
	}

	static int32 CountOccurrences(const FString& Text, const TCHAR* SubString)
	{
		int32 Count = 0;
		for (int32 Position = Text.Find(SubString, ESearchCase::CaseSensitive); Position != INDEX_NONE; Position = Text.Find(SubString, ESearchCase::CaseSensitive, ESearchDir::FromStart, Position + 1))
		{
			++Count;
		}
		return Count;
	}

	// Adds a slab whose diffuse albedo is the given constant color, which tells slabs apart.
	static UMaterialExpressionSubstrateSlabBSDF* AddSlab(UMaterial& Material, const FLinearColor& DiffuseAlbedo)
	{
		UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		Color->Constant = DiffuseAlbedo;

		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(Material);
		Slab->DiffuseAlbedo.Connect(0, Color);
		return Slab;
	}

	// Adds a metallic correction of Input forcing the given metallic.
	static UMaterialExpressionSubstrateMetallicCorrection* AddMetallicCorrection(UMaterial& Material, UMaterialExpression* Input, float MetallicValue)
	{
		UMaterialExpressionConstant* Metallic = AddExpression<UMaterialExpressionConstant>(Material);
		Metallic->R = MetallicValue;

		UMaterialExpressionSubstrateMetallicCorrection* Correction = AddExpression<UMaterialExpressionSubstrateMetallicCorrection>(Material);
		Correction->A.Connect(0, Input);
		Correction->Metallic.Connect(0, Metallic);
		return Correction;
	}

	// Returns the last argument of the first call to Function in HLSL, Function ending with the opening parenthesis of the
	// call, or an empty string if there is no such call.
	static FString GetLastCallArgument(const FString& HLSL, const TCHAR* Function)
	{
		const int32 Start = HLSL.Find(Function, ESearchCase::CaseSensitive);
		if (Start == INDEX_NONE)
		{
			return FString();
		}

		const int32 ArgumentsStart = Start + FCString::Strlen(Function);
		int32 LastArgumentStart = ArgumentsStart;
		int32 Depth = 0;
		for (int32 Index = ArgumentsStart; Index < HLSL.Len(); ++Index)
		{
			const TCHAR Character = HLSL[Index];
			if (Character == TEXT('('))
			{
				++Depth;
			}
			else if (Character == TEXT(')'))
			{
				if (Depth == 0)
				{
					return HLSL.Mid(LastArgumentStart, Index - LastArgumentStart).TrimStartAndEnd();
				}
				--Depth;
			}
			else if (Character == TEXT(',') && Depth == 0)
			{
				LastArgumentStart = Index + 1;
			}
		}
		return FString();
	}

	struct FFrontMaterialTranslation
	{
		// The HLSL evaluating the material in the pixel stage, empty when the translation failed.
		FString HLSL;

		// Number of closures of the default tree. The translator blends the parameters of the operators of a tree whose
		// closures don't fit the budget of the platform, down to a single closure.
		int32 NumClosures = 0;

		// The uniforms of the material.
		FMaterialUniformTable Uniforms;
	};

	// Returns the default value of each scalar parameter of the given name.
	static TArray<float> GetScalarParameterDefaults(const FMaterialUniformTable& Uniforms, FName Name)
	{
		TArray<float> Defaults;
		for (const FMaterialNumericParameterInfo& Parameter : Uniforms.NumericParameters)
		{
			if (Parameter.ParameterType == EMaterialParameterType::Scalar && Parameter.ParameterInfo.GetName() == Name)
			{
				Defaults.Add(Uniforms.GetDefaultParameterValue(Parameter.ParameterType, Parameter.DefaultValueOffset).AsFloatScalar());
			}
		}
		return Defaults;
	}

	// Connects the front material and translates the material.
	static FFrontMaterialTranslation TranslateFrontMaterial(FAutomationTestBase& Test, UMaterial& Material, UMaterialExpression* FrontMaterial)
	{
		Material.GetEditorOnlyData()->FrontMaterial.Connect(0, FrontMaterial);
		Material.UpdateCachedExpressionData();
		Material.GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();

		FFrontMaterialTranslation Result;
		FTranslation Translation;
		if (Translation.TranslateOrError(Test, Material))
		{
			// The pixel stage is enough: the compute stage evaluates the same tree.
			Translation.TranslateToHLSL();
			Result.HLSL = Translation.ShaderParameters.FindRef(TEXT("calc_pixel_material_inputs_other_inputs"));
			Result.NumClosures = Translation.CompilationOutput.SubstrateMaterialCompilationOutput.SubstrateClosureCount;
			Result.Uniforms = Translation.CompilationOutput.UniformTable;
		}
		return Result;
	}
}

// Front material = slab. Each compilation context promotes its own slab to a closure of its tree.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeSingleSlabTest,
	"System.Engine.Materials.Substrate.Tree.SingleSlab",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeSingleSlabTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
		const FString HLSL = TranslateFrontMaterial(*this, *Material, AddSlab(*Material, FLinearColor::Red)).HLSL;

		UTEST_EQUAL(TEXT("The default tree promotes one closure"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), 1);
		UTEST_EQUAL(TEXT("The fully simplified tree promotes one closure"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTreeFullySimplified.PromoteParameterBlendedBSDFToOperator(")), 1);
		UTEST_EQUAL(TEXT("Each compilation context has its slab"), CountOccurrences(HLSL, TEXT("GetSubstrateSlabBSDF(")), 2);
		UTEST_TRUE(TEXT("The slab of the default context registers in its shared local bases"), HLSL.Contains(TEXT("Parameters.SharedLocalBases.Types)"), ESearchCase::CaseSensitive));
		UTEST_TRUE(TEXT("The slab of the fully simplified context registers in its shared local bases"), HLSL.Contains(TEXT("Parameters.SharedLocalBasesFullySimplified.Types)"), ESearchCase::CaseSensitive));
	}
	return true;
}

// Front material = horizontal mix of two slabs. The default tree keeps the operator and its two closures when they fit
// the budget of the platform and the node does not ask to blend them. Otherwise, like the fully simplified tree, it
// blends their parameters into a single closure.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeHorizontalMixTest,
	"System.Engine.Materials.Substrate.Tree.HorizontalMix",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeHorizontalMixTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		for (const bool bUseParameterBlending : { false, true })
		{
			const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

			UMaterialExpressionSubstrateHorizontalMixing* Mix = AddExpression<UMaterialExpressionSubstrateHorizontalMixing>(*Material);
			Mix->Background.Connect(0, AddSlab(*Material, FLinearColor::Red));
			Mix->Foreground.Connect(0, AddSlab(*Material, FLinearColor::Green));
			Mix->bUseParameterBlending = bUseParameterBlending;

			const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, Mix);
			const FString& HLSL = Translation.HLSL;
			const bool bDefaultTreeIsBlended = Translation.NumClosures == 1;

			UTEST_TRUE(TEXT("The default tree has the closures of both slabs or of their blend"), Translation.NumClosures == 1 || (Translation.NumClosures == 2 && !bUseParameterBlending));
			UTEST_EQUAL(TEXT("Closures of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), Translation.NumClosures);
			UTEST_EQUAL(TEXT("Operators of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateHorizontalMixing(")), bDefaultTreeIsBlended ? 0 : 1);
			UTEST_EQUAL(TEXT("Closures of the fully simplified tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTreeFullySimplified.PromoteParameterBlendedBSDFToOperator(")), 1);
			UTEST_EQUAL(TEXT("Operators of the fully simplified tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTreeFullySimplified.SubstrateHorizontalMixing(")), 0);
			UTEST_EQUAL(TEXT("Parameter blended mixes"), CountOccurrences(HLSL, TEXT("SubstrateHorizontalMixingParameterBlending(")), bDefaultTreeIsBlended ? 2 : 1);
		}
	}
	return true;
}

// Front material = the same slab added to itself. A node used at several positions of the tree is emitted once per
// compilation context, and is a closure at each position unless the tree blends them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeSharedNodeTest,
	"System.Engine.Materials.Substrate.Tree.SharedNode",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeSharedNodeTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionSubstrateSlabBSDF* Slab = AddSlab(*Material, FLinearColor::Red);
		UMaterialExpressionSubstrateAdd* Add = AddExpression<UMaterialExpressionSubstrateAdd>(*Material);
		Add->A.Connect(0, Slab);
		Add->B.Connect(0, Slab);

		const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, Add);
		const FString& HLSL = Translation.HLSL;

		UTEST_EQUAL(TEXT("Slabs, one per compilation context"), CountOccurrences(HLSL, TEXT("GetSubstrateSlabBSDF(")), 2);
		UTEST_EQUAL(TEXT("Closures of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), Translation.NumClosures);
		UTEST_EQUAL(TEXT("Operators of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateAdd(")), Translation.NumClosures == 2 ? 1 : 0);
	}
	return true;
}

// Front material = vertical layering of two slabs. The top slab takes the thickness of the operator, the base slab the
// default one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeVerticalThicknessTest,
	"System.Engine.Materials.Substrate.Tree.VerticalThickness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeVerticalThicknessTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionConstant* Thickness = AddExpression<UMaterialExpressionConstant>(*Material);
		Thickness->R = 0.375f;

		UMaterialExpressionSubstrateVerticalLayering* Layering = AddExpression<UMaterialExpressionSubstrateVerticalLayering>(*Material);
		Layering->Top.Connect(0, AddSlab(*Material, FLinearColor::Red));
		Layering->Base.Connect(0, AddSlab(*Material, FLinearColor::Green));
		Layering->Thickness.Connect(0, Thickness);

		const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, Layering);
		const FString& HLSL = Translation.HLSL;
		const bool bDefaultTreeIsBlended = Translation.NumClosures == 1;

		UTEST_EQUAL(TEXT("Operators of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateVerticalLayering(")), bDefaultTreeIsBlended ? 0 : 1);
		UTEST_EQUAL(TEXT("Closures of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), Translation.NumClosures);
		// The top and base slabs of each compilation context.
		UTEST_EQUAL(TEXT("Slabs with the thickness of the operator"), CountOccurrences(HLSL, TEXT("/*Thickness*/ 0.37500000f")), 2);
		UTEST_EQUAL(TEXT("Slabs with the default thickness"), CountOccurrences(HLSL, TEXT("/*Thickness*/ 0.0099999998f")), 2);
		// The slabs of a blended tree all are the bottom layer the blend makes, otherwise only the base slab is.
		UTEST_EQUAL(TEXT("Slabs at the bottom"), CountOccurrences(HLSL, TEXT("/*IsAtBottom*/ true")), bDefaultTreeIsBlended ? 4 : 3);
	}
	return true;
}

// Front material = metallic correction of a slab, directly or through a weight. Without parameter blending, the correction is
// not an operator of the tree: it forces the metallic of the closure it applies to, whose index the translator finds
// through the weight. The fully simplified tree blends it into its closure instead.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeMetallicCorrectionTest,
	"System.Engine.Materials.Substrate.Tree.MetallicCorrection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeMetallicCorrectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (EMaterialTranslatorProfile Profile : GProfiles)
	{
		for (const bool bThroughWeight : { false, true })
		{
			const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

			UMaterialExpression* Corrected = AddSlab(*Material, FLinearColor::Red);
			if (bThroughWeight)
			{
				UMaterialExpressionSubstrateWeight* Weight = AddExpression<UMaterialExpressionSubstrateWeight>(*Material);
				Weight->A.Connect(0, Corrected);
				Corrected = Weight;
			}

			const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, AddMetallicCorrection(*Material, Corrected, 0.25f));
			const FString& HLSL = Translation.HLSL;
			const FString Case = FString::Printf(TEXT("[profile %d, through weight %d]"), (int32)Profile, bThroughWeight ? 1 : 0);

			UTEST_EQUAL(Case + TEXT(" Closures of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), 1);
			UTEST_EQUAL(Case + TEXT(" Weights of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateWeight(")), bThroughWeight ? 1 : 0);
			UTEST_EQUAL(Case + TEXT(" Corrections of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateMetallicCorrection(")), 1);
			UTEST_EQUAL(Case + TEXT(" The correction applies to the only closure"), GetLastCallArgument(HLSL, TEXT("Parameters.SubstrateTree.SubstrateMetallicCorrection(")), FString(TEXT("0")));
			UTEST_EQUAL(Case + TEXT(" Corrections of the fully simplified tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTreeFullySimplified.SubstrateMetallicCorrection(")), 0);
			UTEST_EQUAL(Case + TEXT(" Parameter blended corrections"), CountOccurrences(HLSL, TEXT("SubstrateMetallicCorrectionParameterBlending(")), 1);
		}
	}
	return true;
}

// Front material = parameter blended select between two metallic corrections of a slab. Each correction blends into the BSDF
// the select makes, in both compilation contexts.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeMetallicCorrectionParameterBlendingTest,
	"System.Engine.Materials.Substrate.Tree.MetallicCorrectionParameterBlending",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeMetallicCorrectionParameterBlendingTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (EMaterialTranslatorProfile Profile : GProfiles)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionSubstrateSelect* Select = AddExpression<UMaterialExpressionSubstrateSelect>(*Material);
		Select->A.Connect(0, AddMetallicCorrection(*Material, AddSlab(*Material, FLinearColor::Red), 0.25f));
		Select->B.Connect(0, AddMetallicCorrection(*Material, AddSlab(*Material, FLinearColor::Green), 1.0f));

		const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, Select);
		const FString& HLSL = Translation.HLSL;
		const FString Case = FString::Printf(TEXT("[profile %d]"), (int32)Profile);

		UTEST_EQUAL(Case + TEXT(" Closures of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.PromoteParameterBlendedBSDFToOperator(")), 1);
		UTEST_EQUAL(Case + TEXT(" Corrections of the default tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTree.SubstrateMetallicCorrection(")), 0);
		UTEST_EQUAL(Case + TEXT(" Corrections of the fully simplified tree"), CountOccurrences(HLSL, TEXT("Parameters.SubstrateTreeFullySimplified.SubstrateMetallicCorrection(")), 0);
		UTEST_EQUAL(Case + TEXT(" Parameter blended corrections, two per compilation context"), CountOccurrences(HLSL, TEXT("SubstrateMetallicCorrectionParameterBlending(")), 4);
	}
	return true;
}

// Front material = metallic correction of two slabs added together. The correction only has a meaning for a single BSDF,
// so the translation fails.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeMetallicCorrectionTwoBSDFsTest,
	"System.Engine.Materials.Substrate.Tree.MetallicCorrectionTwoBSDFs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeMetallicCorrectionTwoBSDFsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (EMaterialTranslatorProfile Profile : GProfiles)
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionSubstrateAdd* Add = AddExpression<UMaterialExpressionSubstrateAdd>(*Material);
		Add->A.Connect(0, AddSlab(*Material, FLinearColor::Red));
		Add->B.Connect(0, AddSlab(*Material, FLinearColor::Green));

		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, AddMetallicCorrection(*Material, Add, 1.0f));
		Material->UpdateCachedExpressionData();
		Material->GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();

		FTranslation Translation;
		const bool bTranslated = Translation.Translate(*Material);
		const FString Case = FString::Printf(TEXT("[profile %d]"), (int32)Profile);

		UTEST_FALSE(Case + TEXT(" The translation fails"), bTranslated);
		UTEST_TRUE(Case + TEXT(" The error tells the correction must be fed a single BSDF"), Translation.HasError(TEXT("must be fed a single BSDF")));
	}
	return true;
}

// Material translated to preview a node outputting a slab. The tree is rooted at the node and the emissive output reads
// its preview color, even when the expression of the node does not tell it outputs a Substrate material, like a switch
// with an input left unconnected (see IsResultSubstrateMaterial). Such a node translates without Substrate on the
// blendable GBuffer, where its preview is an error, as the preview of any Substrate node is when Substrate is disabled.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeNodePreviewTest,
	"System.Engine.Materials.Substrate.Tree.NodePreview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeNodePreviewTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GProfiles)
	{
		// One material holds every previewed node: a preview only translates the node it is rooted at.
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddSlab(*Material, FLinearColor::Red);

		UMaterialExpressionStaticSwitch* Switch = AddExpression<UMaterialExpressionStaticSwitch>(*Material);
		Switch->DefaultValue = true;
		Switch->A.Connect(0, Slab);
		Switch->B.Connect(0, AddSlab(*Material, FLinearColor::Green));

		UMaterialExpressionStaticSwitch* SwitchWithOneInput = AddExpression<UMaterialExpressionStaticSwitch>(*Material);
		SwitchWithOneInput->DefaultValue = true;
		SwitchWithOneInput->A.Connect(0, Slab);

		UMaterialExpressionQualitySwitch* QualitySwitchWithDefaultOnly = AddExpression<UMaterialExpressionQualitySwitch>(*Material);
		QualitySwitchWithDefaultOnly->Default.Connect(0, Slab);

		Material->UpdateCachedExpressionData();
		Material->GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();

		UMaterialExpression* const PreviewedNodes[] = { Slab, Switch, SwitchWithOneInput, QualitySwitchWithDefaultOnly };
		for (int32 NodeIndex = 0; NodeIndex < UE_ARRAY_COUNT(PreviewedNodes); ++NodeIndex)
		{
			UMaterialExpression* Previewed = PreviewedNodes[NodeIndex];

			FTranslation Translation;
			Translation.PreviewExpression = Previewed;
			const bool bTranslated = Translation.Translate(*Material);
			const FString Case = FString::Printf(TEXT("[node %d, profile %d]"), NodeIndex, (int32)Profile);

			// The material is set to translate with Substrate before its expressions are built, from what they tell.
			const bool bTranslatesWithSubstrate = Substrate::IsSubstrateEnabled()
				&& (Previewed->IsResultSubstrateMaterial(0, {}) || !Substrate::IsSubstrateBlendableGBufferEnabled(Translation.ShaderPlatform));
			if (!bTranslatesWithSubstrate)
			{
				UTEST_TRUE(Case + TEXT(" The preview is an error"), !bTranslated && Translation.HasError(TEXT("cannot be previewed")));
				continue;
			}

			if (!bTranslated)
			{
				AddError(FString::Printf(TEXT("%s MIR translation failed: %s"), *Case, *FString::Join(Translation.Errors, TEXT(" | "))));
				return false;
			}
			const FString HLSL = Translation.TranslateToHLSL();
			UTEST_TRUE(Case + TEXT(" The emissive output reads a preview color"), HLSL.Contains(TEXT(".PreviewColor"), ESearchCase::CaseSensitive));
			UTEST_TRUE(Case + TEXT(" The tree has the slab"), HLSL.Contains(TEXT("GetSubstrateSlabBSDF("), ESearchCase::CaseSensitive));
			UTEST_FALSE(Case + TEXT(" The tree is a default slab"), HLSL.Contains(TEXT("GetInitialisedSubstrateData()"), ESearchCase::CaseSensitive));
		}
	}

	// A node setting the front material of material attributes tells it outputs a Substrate material while it outputs
	// material attributes: the tree is a default slab. Only the compatibility profile previews material attributes.
	if (Substrate::IsSubstrateEnabled())
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(EMaterialTranslatorProfile::Compatibility);
		UMaterialExpressionSetMaterialAttributes* SetAttributes = AddExpression<UMaterialExpressionSetMaterialAttributes>(*Material);
		SetAttributes->AttributeSetTypes.Add(FMaterialAttributeDefinitionMap::GetID(MP_FrontMaterial));
		SetAttributes->Inputs.AddDefaulted_GetRef().Connect(0, AddSlab(*Material, FLinearColor::Red));
		Material->UpdateCachedExpressionData();
		Material->GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();

		FTranslation Translation;
		Translation.PreviewExpression = SetAttributes;
		UTEST_TRUE(TEXT("The expression tells the node outputs a Substrate material"), SetAttributes->IsResultSubstrateMaterial(0, {}));
		UTEST_TRUE(TEXT("The preview of material attributes translates"), Translation.TranslateOrError(*this, *Material));
		UTEST_TRUE(TEXT("The tree is a default slab"), Translation.TranslateToHLSL().Contains(TEXT("GetInitialisedSubstrateData()"), ESearchCase::CaseSensitive));
	}
	return true;
}

// Front material = simple clear coat. The layer under the clear coat has its own normal only when the bottom normal is
// connected to another value than the normal of the clear coat.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeClearCoatBottomNormalTest,
	"System.Engine.Materials.Substrate.Tree.ClearCoatBottomNormal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeClearCoatBottomNormalTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);

		UMaterialExpressionConstant3Vector* Normal = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		Normal->Constant = FLinearColor(0.0f, 0.0f, 1.0f);
		// The other normal has a component no other value of the material has, which tells whether the slabs read it.
		UMaterialExpressionConstant3Vector* OtherNormal = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
		OtherNormal->Constant = FLinearColor(0.0f, 0.625f, 0.0f);

		UMaterialExpressionSubstrateSimpleClearCoatBSDF* ClearCoat = AddExpression<UMaterialExpressionSubstrateSimpleClearCoatBSDF>(*Material);
		ClearCoat->Normal.Connect(0, Normal);

		// The bottom normal is left unconnected, then connected to the normal, then to another value.
		UMaterialExpression* const BottomNormals[] = { nullptr, Normal, OtherNormal };
		for (UMaterialExpression* BottomNormal : BottomNormals)
		{
			if (BottomNormal)
			{
				ClearCoat->BottomNormal.Connect(0, BottomNormal);
			}

			const FString HLSL = TranslateFrontMaterial(*this, *Material, ClearCoat).HLSL;
			const TCHAR* BottomNormalName = !BottomNormal ? TEXT("unconnected") : BottomNormal == Normal ? TEXT("the normal") : TEXT("another value");
			const FString Case = FString::Printf(TEXT("[bottom normal %s, profile %d]"), BottomNormalName, (int32)Profile);
			const bool bHasBottomNormal = BottomNormal == OtherNormal;

			// Each compilation context has its slab.
			UTEST_EQUAL(*(Case + TEXT(" Slabs with their own bottom normal")), CountOccurrences(HLSL, TEXT("/*ClearCoatUseSecondNormal*/ 1.")), bHasBottomNormal ? 2 : 0);
			UTEST_EQUAL(*(Case + TEXT(" Slabs without their own bottom normal")), CountOccurrences(HLSL, TEXT("/*ClearCoatUseSecondNormal*/ 0.")), bHasBottomNormal ? 0 : 2);
			UTEST_EQUAL(*(Case + TEXT(" Slabs with no bottom normal value")), CountOccurrences(HLSL, TEXT("/*ClearCoatBottomNormal*/ (float3)0.")), bHasBottomNormal ? 0 : 2);
			UTEST_EQUAL(*(Case + TEXT(" The slabs read the other normal")), HLSL.Contains(TEXT("0.62500000f"), ESearchCase::CaseSensitive), bHasBottomNormal);
		}
	}
	return true;
}

// Front material = eye. The eye reads the id of its subsurface profile from the uniforms of the material: a parameter
// of the profile set on the node, the parameter of the profile of the material otherwise. Like legacy, the parameters
// default to 1 and the material has each once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeEyeSubsurfaceProfileTest,
	"System.Engine.Materials.Substrate.Tree.EyeSubsurfaceProfile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeEyeSubsurfaceProfileTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	const TArray<float> OneParameterDefaultingToOne = { 1.0f };
	const TStrongObjectPtr<USubsurfaceProfile> EyeProfile(NewObject<USubsurfaceProfile>(GetTransientPackage(), NAME_None, RF_Transient));

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
		UMaterialExpressionSubstrateEyeBSDF* EyeBSDF = AddExpression<UMaterialExpressionSubstrateEyeBSDF>(*Material);

		for (const bool bHasProfile : { false, true })
		{
			EyeBSDF->SubsurfaceProfile = bHasProfile ? EyeProfile.Get() : nullptr;
			const FFrontMaterialTranslation Translation = TranslateFrontMaterial(*this, *Material, EyeBSDF);

			UTEST_EQUAL(TEXT("Eyes, one per compilation context"), CountOccurrences(Translation.HLSL, TEXT("GetSubstrateEyeBSDF(")), 2);
			UTEST_EQUAL(TEXT("Eyes reading the id of their subsurface profile from the uniforms"), CountOccurrences(Translation.HLSL, TEXT("ExtractSubsurfaceProfileInt(__Material_UB__.Preshader")), 2);

			UTEST_TRUE(TEXT("The parameter of the profile of the material"), GetScalarParameterDefaults(Translation.Uniforms, UE::Materials::GetSubsurfaceProfileParameterName()) == OneParameterDefaultingToOne);
			if (bHasProfile)
			{
				UTEST_TRUE(TEXT("The parameter of the profile of the eye"), GetScalarParameterDefaults(Translation.Uniforms, SubsurfaceProfile::CreateSubsurfaceProfileParameterName(EyeProfile.Get())) == OneParameterDefaultingToOne);
			}
		}
	}
	return true;
}

// Front material = slab with a subsurface and a specular profile. Like legacy, the parameter the slab reads the id of
// each profile from defaults to 1.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeSlabProfilesTest,
	"System.Engine.Materials.Substrate.Tree.SlabProfiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeSlabProfilesTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	const TArray<float> OneParameterDefaultingToOne = { 1.0f };
	const TStrongObjectPtr<USubsurfaceProfile> SlabSubsurfaceProfile(NewObject<USubsurfaceProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	const TStrongObjectPtr<USpecularProfile> SlabSpecularProfile(NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient));

	for (EMaterialTranslatorProfile Profile : GetProfilesIfSubstrateEnabled(*this))
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
		UMaterialExpressionSubstrateSlabBSDF* Slab = AddSlab(*Material, FLinearColor::Red);
		Slab->SubsurfaceProfile = SlabSubsurfaceProfile.Get();
		Slab->SpecularProfile = SlabSpecularProfile.Get();

		const FMaterialUniformTable Uniforms = TranslateFrontMaterial(*this, *Material, Slab).Uniforms;
		UTEST_TRUE(TEXT("The parameter of the subsurface profile"), GetScalarParameterDefaults(Uniforms, SubsurfaceProfile::CreateSubsurfaceProfileParameterName(SlabSubsurfaceProfile.Get())) == OneParameterDefaultingToOne);
		UTEST_TRUE(TEXT("The parameter of the specular profile"), GetScalarParameterDefaults(Uniforms, SpecularProfile::CreateSpecularProfileParameterName(SlabSpecularProfile.Get())) == OneParameterDefaultingToOne);
	}
	return true;
}

// Front material = material attributes converted to single layer water. The water writes emissive whether or not an
// expression sets the emissive attribute, as material attributes always carry one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialSubstrateTreeWaterEmissiveTest,
	"System.Engine.Materials.Substrate.Tree.WaterEmissive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialSubstrateTreeWaterEmissiveTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialSubstrateTreeTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (EMaterialTranslatorProfile Profile : GProfiles)
	{
		for (const bool bSetsEmissive : { false, true })
		{
			const TStrongObjectPtr<UMaterial> Material = NewTestMaterial(Profile);
			Material->SetShadingModel(MSM_SingleLayerWater);

			UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
			Color->Constant = FLinearColor::Red;

			UMaterialExpressionMakeMaterialAttributes* Attributes = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Material);
			Attributes->BaseColor.Connect(0, Color);
			if (bSetsEmissive)
			{
				Attributes->EmissiveColor.Connect(0, Color);
			}

			UMaterialExpressionSubstrateConvertMaterialAttributes* Convert = AddExpression<UMaterialExpressionSubstrateConvertMaterialAttributes>(*Material);
			Convert->MaterialAttributes.Connect(0, Attributes);
			Convert->ShadingModelOverride = MSM_SingleLayerWater;
			Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Convert);
			Material->UpdateCachedExpressionData();

			FTranslation Translation;
			UTEST_TRUE(TEXT("The material translates"), Translation.TranslateOrError(*this, *Material));

			const FSubstrateMaterialCompilationOutput& Output = Translation.CompilationOutput.SubstrateMaterialCompilationOutput;
			const FSubstrateOperator* Water = Algo::FindByPredicate(Output.Operators, [](const FSubstrateOperator& Operator)
			{
				return Operator.OperatorType == SUBSTRATE_OPERATOR_BSDF && Operator.BSDFType == SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER;
			});
			UTEST_NOT_NULL(TEXT("The tree has a single layer water closure"), Water);

			UTEST_TRUE(*FString::Printf(TEXT("Water writes emissive [profile %d, sets emissive %d]"), static_cast<int32>(Profile), bSetsEmissive ? 1 : 0), Water->bBSDFWritesEmissive != 0);
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
