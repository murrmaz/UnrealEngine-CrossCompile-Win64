// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/Tests/MaterialTranslationTestHarness.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "UObject/StrongObjectPtr.h"

// A parameter connected to an input of the slab is read by the front material, so the table holds it, and the same
// slab without the connection does not. A translator that dropped the slab's inputs would lose the parameters.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialTranslationSubstrateSlabInputsTest,
	"System.Engine.Materials.Translation.Substrate.SlabConnectedInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialTranslationSubstrateSlabInputsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialTranslationTests;

	if (!Substrate::IsSubstrateEnabled())
	{
		AddInfo(TEXT("Skipped: Substrate is disabled (r.Substrate=0)."));
		return true;
	}

	for (const bool bConnected : { false, true })
	{
		const TStrongObjectPtr<UMaterial> Material = NewTestMaterial();

		UMaterialExpressionScalarParameter* Roughness = AddExpression<UMaterialExpressionScalarParameter>(*Material);
		Roughness->ParameterName = TEXT("SlabRoughness");
		Roughness->DefaultValue = 0.9f;

		UMaterialExpressionVectorParameter* Albedo = AddExpression<UMaterialExpressionVectorParameter>(*Material);
		Albedo->ParameterName = TEXT("SlabAlbedo");
		Albedo->DefaultValue = FLinearColor(0.2f, 0.4f, 0.6f, 1.0f);

		UMaterialExpressionSubstrateSlabBSDF* Slab = AddExpression<UMaterialExpressionSubstrateSlabBSDF>(*Material);
		Slab->DiffuseAlbedo.Connect(0, Albedo);
		if (bConnected)
		{
			Slab->Roughness.Connect(0, Roughness);
		}

		Material->GetEditorOnlyData()->FrontMaterial.Connect(0, Slab);
		Material->UpdateCachedExpressionData();

		FTranslation Translation;
		UTEST_TRUE(TEXT("The material translates"), Translation.TranslateOrError(*this, *Material));

		const FMaterialUniformTable& Table = Translation.CompilationOutput.UniformTable;
		UTEST_TRUE(TEXT("The connected albedo is in the table"), FTranslationTestHarness::HasNumericParameter(Table, EMaterialParameterType::Vector, TEXT("SlabAlbedo")));
		UTEST_EQUAL(TEXT("The roughness is in the table only when connected"), FTranslationTestHarness::HasNumericParameter(Table, EMaterialParameterType::Scalar, TEXT("SlabRoughness")), bConnected);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
