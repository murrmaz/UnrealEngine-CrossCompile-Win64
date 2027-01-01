// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A saved material keeps its SpeedTree, neural network and material cache field nodes, with their settings, when the process
// without Engine loads it.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialCookFixture.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionCollection.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "TestHarness.h"
#include "UObject/Package.h"

namespace UE::Cook::Tests
{

TEST_CASE("RenderCooker::A material with SpeedTree, neural network and material cache field nodes loads with its nodes", "[RenderCooker][Materials]")
{
	FMaterialCookFixture Fixture;
	UPackage* Package = Fixture.NewPackage(TEXT("SpeedTreeNeuralCache"));
	UMaterial* Material = Fixture.NewAsset<UMaterial>(*Package, TEXT("Material"));
	Material->MaterialDomain = MD_PostProcess;
	UMaterialEditorOnlyData* EditorOnly = Material->GetEditorOnlyData();
	REQUIRE(EditorOnly);

	UMaterialExpressionSpeedTree* SpeedTree = NewObject<UMaterialExpressionSpeedTree>(Material, TEXT("SpeedTree"));
	SpeedTree->GeometryType = STG_Billboard;
	SpeedTree->WindType = STW_Fastest;   // one of the wind types that an old asset would have changed
	SpeedTree->LODType = STLOD_Smooth;
	SpeedTree->BillboardThreshold = 0.625f;
	SpeedTree->bAccurateWindVelocities = true;
	UMaterialExpressionNeuralNetworkInput* Input = NewObject<UMaterialExpressionNeuralNetworkInput>(Material, TEXT("Input"));
	Input->NeuralIndexType = NIT_BufferIndex;
	UMaterialExpressionNeuralNetworkOutput* Output = NewObject<UMaterialExpressionNeuralNetworkOutput>(Material, TEXT("Output"));
	Output->NeuralIndexType = NIT_BufferIndex;
	UMaterialExpressionMaterialCacheFieldParameter* Field = NewObject<UMaterialExpressionMaterialCacheFieldParameter>(Material, TEXT("Field"));
	Field->ParameterName = TEXT("SavedField");
	Field->Group = TEXT("SavedGroup");
	for (UMaterialExpression* Expression : TArray<UMaterialExpression*>{ SpeedTree, Input, Output, Field })
	{
		EditorOnly->ExpressionCollection.AddExpression(Expression);
	}
	Input->Input0.Connect(0, Output);
	EditorOnly->EmissiveColor.Connect(0, Output);

	UMaterial* Loaded = Fixture.SaveAndReload<UMaterial>(*Package, TEXT("Material"));
	REQUIRE(Loaded);
	const UMaterialEditorOnlyData* LoadedData = Loaded->GetEditorOnlyData();
	REQUIRE(LoadedData);
	REQUIRE(LoadedData->ExpressionCollection.Expressions.Num() == 4);

	const UMaterialExpressionSpeedTree* LoadedSpeedTree = Cast<UMaterialExpressionSpeedTree>(LoadedData->ExpressionCollection.Expressions[0]);
	REQUIRE(LoadedSpeedTree);
	CHECK(LoadedSpeedTree->GeometryType == STG_Billboard);
	CHECK(LoadedSpeedTree->WindType == STW_Fastest);
	CHECK(LoadedSpeedTree->LODType == STLOD_Smooth);
	CHECK(LoadedSpeedTree->BillboardThreshold == 0.625f);
	CHECK(LoadedSpeedTree->bAccurateWindVelocities);

	const UMaterialExpressionNeuralNetworkInput* LoadedInput = Cast<UMaterialExpressionNeuralNetworkInput>(LoadedData->ExpressionCollection.Expressions[1]);
	const UMaterialExpressionNeuralNetworkOutput* LoadedOutput = Cast<UMaterialExpressionNeuralNetworkOutput>(LoadedData->ExpressionCollection.Expressions[2]);
	REQUIRE(LoadedInput);
	REQUIRE(LoadedOutput);
	CHECK(LoadedInput->NeuralIndexType == NIT_BufferIndex);
	CHECK(LoadedInput->Input0.Expression == LoadedOutput);
	CHECK(LoadedOutput->NeuralIndexType == NIT_BufferIndex);
	CHECK(LoadedData->EmissiveColor.Expression == LoadedOutput);

	const UMaterialExpressionMaterialCacheFieldParameter* LoadedField = Cast<UMaterialExpressionMaterialCacheFieldParameter>(LoadedData->ExpressionCollection.Expressions[3]);
	REQUIRE(LoadedField);
	CHECK(LoadedField->ParameterName == TEXT("SavedField"));
	CHECK(LoadedField->Group == TEXT("SavedGroup"));
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
