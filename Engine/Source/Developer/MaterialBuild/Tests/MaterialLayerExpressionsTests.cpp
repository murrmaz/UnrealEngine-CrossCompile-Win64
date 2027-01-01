// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The layer expressions without Engine: a stack of layers translates to the blended attributes, and a stack that can't be used
// fails with an error that says why. Each case names the regression it catches.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionDynamicLayers.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Layers
{

using namespace UE::MaterialBuild::Tests::Translation;

// The Roughness output of Break Material Attributes.
static constexpr int32 BreakOutputRoughness = 3;

template<typename OwnerType>
static UMaterialExpressionConstant* AddConstant(OwnerType& Owner, float Value)
{
	UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Owner);
	Constant->R = Value;
	return Constant;
}

static void AddOutput(UMaterialFunction& Function, UMaterialExpression* Source)
{
	UMaterialExpressionFunctionOutput* Output = AddExpression<UMaterialExpressionFunctionOutput>(Function);
	Output->OutputName = TEXT("Result");
	Output->A.Connect(0, Source);
	Output->ConditionallyGenerateId(true);
}

static UMaterialExpressionBreakMaterialAttributes* AddAttributesInput(UMaterialFunction& Function, FName Name, EBlendInputRelevance Relevance, int32 SortPriority)
{
	UMaterialExpressionFunctionInput* Input = AddExpression<UMaterialExpressionFunctionInput>(Function);
	Input->InputName = Name;
	Input->InputType = FunctionInput_MaterialAttributes;
	Input->BlendInputRelevance = Relevance;
	Input->SortPriority = SortPriority;
	Input->ConditionallyGenerateId(true);
	UMaterialExpressionBreakMaterialAttributes* Break = AddExpression<UMaterialExpressionBreakMaterialAttributes>(Function);
	Break->MaterialAttributes.Connect(0, Input);
	return Break;
}

// A layer that writes only this roughness.
static TStrongObjectPtr<UMaterialFunction> NewLayer(const TCHAR* Name, float Roughness)
{
	TStrongObjectPtr<UMaterialFunction> Function = NewFunction(Name);
	Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayer);
	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->Roughness.Connect(0, AddConstant(*Function, Roughness));
	AddOutput(*Function, Make);
	return Function;
}

// A blend that keeps the roughness of the top layer and writes the roughness below it to Metallic, so the result shows both inputs.
static TStrongObjectPtr<UMaterialFunction> NewBlend(const TCHAR* Name)
{
	TStrongObjectPtr<UMaterialFunction> Function = NewFunction(Name);
	Function->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);
	UMaterialExpressionBreakMaterialAttributes* Bottom = AddAttributesInput(*Function, TEXT("Bottom"), EBlendInputRelevance::Bottom, 0);
	UMaterialExpressionBreakMaterialAttributes* Top = AddAttributesInput(*Function, TEXT("Top"), EBlendInputRelevance::Top, 1);
	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(*Function);
	Make->Roughness.Connect(BreakOutputRoughness, Top);
	Make->Metallic.Connect(BreakOutputRoughness, Bottom);
	AddOutput(*Function, Make);
	return Function;
}

static FMaterialLayersFunctions MakeStack(UMaterialFunctionInterface* Background, UMaterialFunctionInterface* Layer, UMaterialFunctionInterface* Blend)
{
	FMaterialLayersFunctions Stack;
	Stack.AddDefaultBackgroundLayer();
	Stack.AppendBlendedLayer();
	Stack.Layers[0] = Background;
	Stack.Layers[1] = Layer;
	Stack.Blends[0] = Blend;
	return Stack;
}

static UMaterialExpressionMaterialAttributeLayers* AddLayers(UMaterial& Material, const FMaterialLayersFunctions& Stack)
{
	Material.bUseMaterialAttributes = true;
	UMaterialExpressionMaterialAttributeLayers* Layers = AddExpression<UMaterialExpressionMaterialAttributeLayers>(Material);
	Layers->DefaultLayers = Stack;
	Layers->RebuildLayerGraph(false);
	Material.GetEditorOnlyData()->MaterialAttributes.Connect(0, Layers);
	return Layers;
}

static UMaterialExpressionMakeMaterialAttributes* AddRoughnessAttributes(UMaterial& Material, float Roughness)
{
	UMaterialExpressionMakeMaterialAttributes* Make = AddExpression<UMaterialExpressionMakeMaterialAttributes>(Material);
	Make->Roughness.Connect(0, AddConstant(Material, Roughness));
	return Make;
}

TEST_CASE("MaterialBuild::LayerExpressions::Saved names", "[MaterialBuild][LayerExpressions]")
{
	CHECK(FTopLevelAssetPath(UMaterialExpressionMaterialAttributeLayers::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionMaterialAttributeLayers"));
	CHECK(FTopLevelAssetPath(UMaterialExpressionLayerStack::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionLayerStack"));
	CHECK(FTopLevelAssetPath(UMaterialExpressionDynamicLayers::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionDynamicLayers"));
}

// Regression: a material with layers fails to translate without Engine, or blends the wrong layers.
TEST_CASE("MaterialBuild::LayerExpressions::A stack translates to its blended attributes", "[MaterialBuild][LayerExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterialFunction> Background = NewLayer(TEXT("ML_TestBackground"), 0.25f);
	const TStrongObjectPtr<UMaterialFunction> Top = NewLayer(TEXT("ML_TestTop"), 0.75f);
	const TStrongObjectPtr<UMaterialFunction> Blend = NewBlend(TEXT("MLB_TestBlend"));
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	FMaterialLayersFunctions Stack = MakeStack(Background.Get(), Top.Get(), Blend.Get());

	SECTION("Two layers and a blend")
	{
		AddLayers(*Material, Stack);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.75000000f"));
		CHECK(Translation.GetPixelInput(TEXT("Metallic")) == TEXT("0.25000000f"));
	}

	SECTION("A hidden layer takes no part")
	{
		Stack.EditorOnly.LayerStates[1] = false;
		AddLayers(*Material, Stack);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.25000000f"));
	}

	SECTION("A stack without functions passes the input through")
	{
		UMaterialExpressionMaterialAttributeLayers* Layers = AddLayers(*Material, MakeStack(nullptr, nullptr, nullptr));
		Layers->Input.Connect(0, AddRoughnessAttributes(*Material, 0.625f));
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.62500000f"));
	}
}

// Regression: a check for a type of node misses the nodes inside the layers and blends of a material, so the material translates
// as if it didn't have them.
TEST_CASE("MaterialBuild::LayerExpressions::The nodes of layers and blends are found", "[MaterialBuild][LayerExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const TStrongObjectPtr<UMaterialFunction> Background = NewLayer(TEXT("ML_TestBackground"), 0.25f);
	const TStrongObjectPtr<UMaterialFunction> Layer = NewLayer(TEXT("ML_TestLayer"), 0.5f);
	const TStrongObjectPtr<UMaterialFunction> Blend = NewBlend(TEXT("MLB_TestBlend"));
	AddLayers(*Material, MakeStack(Background.Get(), Layer.Get(), Blend.Get()));
	const FMaterialBuildData& BuildData = Material->GetPartial<FMaterialBuildData>();

	CHECK_FALSE(BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionThinTranslucentMaterialOutput>());
	CHECK_FALSE(BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSingleLayerWaterMaterialOutput>());

	const UMaterialExpression* InLayer = AddExpression<UMaterialExpressionThinTranslucentMaterialOutput>(*Layer);
	CHECK(BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionThinTranslucentMaterialOutput>());
	CHECK_FALSE(BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSingleLayerWaterMaterialOutput>());

	const UMaterialExpression* InBlend = AddExpression<UMaterialExpressionSingleLayerWaterMaterialOutput>(*Blend);
	CHECK(BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSingleLayerWaterMaterialOutput>());

	// The walk stops at the node the predicate returns false for.
	TArray<const UMaterialExpression*> Visited;
	BuildData.ForEachExpressionInMaterialAndFunctions([&Visited](UMaterialExpression* Expression) { Visited.Add(Expression); return true; });
	CHECK(Visited.Contains(InLayer));
	CHECK(Visited.Contains(InBlend));
	int32 NumVisited = 0;
	BuildData.ForEachExpressionInMaterialAndFunctions([&NumVisited, InLayer](UMaterialExpression* Expression) { ++NumVisited; return Expression != InLayer; });
	CHECK(NumVisited == Visited.Find(InLayer) + 1);
}

// Regression: a stack that can't be used translates anyway, or fails without saying which entry is wrong.
TEST_CASE("MaterialBuild::LayerExpressions::Invalid stacks fail with the entry in the error", "[MaterialBuild][LayerExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterialFunction> Layer = NewLayer(TEXT("ML_TestValid"), 0.25f);
	const TStrongObjectPtr<UMaterialFunction> Blend = NewBlend(TEXT("MLB_TestValid"));
	const TStrongObjectPtr<UMaterialFunction> OneInputBlend = NewFunction(TEXT("MLB_TestOneInput"));
	OneInputBlend->SetMaterialFunctionUsage(EMaterialFunctionUsage::MaterialLayerBlend);
	AddAttributesInput(*OneInputBlend, TEXT("Bottom"), EBlendInputRelevance::Bottom, 0);
	AddOutput(*OneInputBlend, AddExpression<UMaterialExpressionMakeMaterialAttributes>(*OneInputBlend));
	const TStrongObjectPtr<UMaterialFunction> TwoInputLayer = NewLayer(TEXT("ML_TestTwoInputs"), 0.5f);
	AddAttributesInput(*TwoInputLayer, TEXT("First"), EBlendInputRelevance::General, 0);
	AddAttributesInput(*TwoInputLayer, TEXT("Second"), EBlendInputRelevance::General, 1);

	struct FCase
	{
		FMaterialLayersFunctions Stack;
		const TCHAR* Error;
	};
	FMaterialLayersFunctions HiddenBackground = MakeStack(Layer.Get(), Layer.Get(), Blend.Get());
	HiddenBackground.EditorOnly.LayerStates[0] = false;
	const FCase Cases[] =
	{
		{ MakeStack(Blend.Get(), Layer.Get(), Blend.Get()), TEXT("Layer 0, MLB_TestValid, not set for layer usage.") },
		{ MakeStack(Layer.Get(), TwoInputLayer.Get(), Blend.Get()), TEXT("Layer 1, ML_TestTwoInputs, must have one MaterialAttributes input only.") },
		{ MakeStack(Layer.Get(), Layer.Get(), Layer.Get()), TEXT("Blend 0, ML_TestValid, not set for layer blend usage.") },
		{ MakeStack(Layer.Get(), Layer.Get(), OneInputBlend.Get()), TEXT("Blend 0, MLB_TestOneInput, must have two MaterialAttributes inputs.") },
		{ HiddenBackground, TEXT("Invalid number of layers (1) or blends (1) assigned.") },
	};
	for (const FCase& Case : Cases)
	{
		INFO(Case.Error);
		const TStrongObjectPtr<UMaterial> Material = NewMaterial();
		UMaterialExpressionMaterialAttributeLayers* Layers = AddLayers(*Material, Case.Stack);
		TArray<FString> Errors;
		CHECK_FALSE(Layers->ValidateLayerConfiguration(Case.Stack, nullptr, false, &Errors));
		CHECK(Errors.Contains(Case.Error));

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		CHECK_FALSE(Translation.bSucceeded);
		CHECK(Translation.HasError(Case.Error));
	}
}

// Regression: a saved Layer Stack loses its input pins, or translates instead of asking for its replacement.
TEST_CASE("MaterialBuild::LayerExpressions::A removed Layer Stack keeps its pins and fails with an error", "[MaterialBuild][LayerExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bUseMaterialAttributes = true;
	UMaterialExpressionLayerStack* Stack = AddExpression<UMaterialExpressionLayerStack>(*Material);
	// Added the way loading adds them.
	const FArrayProperty* InputsProperty = FindFProperty<FArrayProperty>(UMaterialExpressionLayerStack::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionLayerStack, LayerInputs));
	REQUIRE(InputsProperty);
	FScriptArrayHelper_InContainer(InputsProperty, Stack).AddValues(2);
	REQUIRE(Stack->LayerInputs.Num() == 2);
	FMaterialLayerInput& Tint = Stack->LayerInputs[0];
	CHECK(Tint.InputType == FunctionInput_MAX);
	Tint.InputName = TEXT("Tint");
	Tint.InputType = FunctionInput_Vector3;
	FMaterialLayerInput& Flag = Stack->LayerInputs[1];
	Flag.InputName = TEXT("Flag");
	Flag.InputType = FunctionInput_StaticBool;

	CHECK(Stack->GetInput(0) == &Tint);
	CHECK(Stack->GetInput(2) == nullptr);
	CHECK(Stack->GetInputName(0) == FName(TEXT("Tint (Vector3)")));
	CHECK(Stack->GetInputName(1).IsNone());
	CHECK(Stack->GetInputValueType(0) == MCT_Float3);
	CHECK(Stack->GetInputValueType(2) == MCT_Unknown);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	CHECK(TArray<FExpressionInput*>(Stack->GetInputsView()) == TArray<FExpressionInput*>({ &Tint, &Flag }));
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	TArray<FString> Captions;
	Stack->GetCaption(Captions);
	CHECK(Captions == TArray<FString>({ TEXT("Layer Stack (Removed)") }));

	Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Stack);
	const FTranslation Translation = Translate(*Material);
	INFO(Translation.AllErrors());
	CHECK_FALSE(Translation.bSucceeded);
	CHECK(Translation.HasError(UMaterialExpressionLayerStack::RemovedError));
}

// Regression: layers in a material function, or two layer nodes, translate to a wrong result instead of an error.
TEST_CASE("MaterialBuild::LayerExpressions::One node per material and none in functions", "[MaterialBuild][LayerExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bUseMaterialAttributes = true;

	const auto TranslateInFunction = [&Material]<typename LayersType>(LayersType*)
	{
		const TStrongObjectPtr<UMaterialFunction> Function = NewFunction(TEXT("MF_TestLayersInside"));
		AddOutput(*Function, AddExpression<LayersType>(*Function));
		UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
		REQUIRE(Call->SetMaterialFunction(Function.Get()));
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Call);
		return Translate(*Material);
	};
	// The second node reads the first one, so both are built.
	const auto TranslateTwo = [&Material]<typename LayersType>(LayersType*)
	{
		LayersType* First = AddExpression<LayersType>(*Material);
		LayersType* Second = AddExpression<LayersType>(*Material);
		Second->Input.Connect(0, First);
		Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Second);
		return Translate(*Material);
	};

	SECTION("Material Attribute Layers")
	{
		const FTranslation InFunction = TranslateInFunction(static_cast<UMaterialExpressionMaterialAttributeLayers*>(nullptr));
		INFO(InFunction.AllErrors());
		CHECK(InFunction.HasError(TEXT("Layer expressions cannot be used within a material function.")));
		const FTranslation Two = TranslateTwo(static_cast<UMaterialExpressionMaterialAttributeLayers*>(nullptr));
		INFO(Two.AllErrors());
		CHECK(Two.HasError(TEXT("Material has more than one MaterialAttributeLayers expression.")));
	}

	SECTION("Dynamic Layers")
	{
		Material->bMaterialTranslatorProfileOverridden = true;
		Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Standard;
		const FTranslation InFunction = TranslateInFunction(static_cast<UMaterialExpressionDynamicLayers*>(nullptr));
		INFO(InFunction.AllErrors());
		CHECK(InFunction.HasError(TEXT("Dynamic Layers: the expression cannot be used within a material function.")));
		const FTranslation Two = TranslateTwo(static_cast<UMaterialExpressionDynamicLayers*>(nullptr));
		INFO(Two.AllErrors());
		CHECK(Two.HasError(TEXT("The material has more than one Dynamic Layers expression.")));
	}
}

// Regression: Dynamic Layers fails to translate without Engine, drops its input, or runs with a profile it doesn't support.
TEST_CASE("MaterialBuild::LayerExpressions::Dynamic Layers without a palette passes its input through", "[MaterialBuild][LayerExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	Material->bUseMaterialAttributes = true;
	Material->bMaterialTranslatorProfileOverridden = true;
	UMaterialExpressionDynamicLayers* Layers = AddExpression<UMaterialExpressionDynamicLayers>(*Material);
	Layers->Input.Connect(0, AddRoughnessAttributes(*Material, 0.625f));
	Material->GetEditorOnlyData()->MaterialAttributes.Connect(0, Layers);

	Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Standard;
	const FTranslation Standard = Translate(*Material);
	INFO(Standard.AllErrors());
	REQUIRE(Standard.bSucceeded);
	CHECK(Standard.GetPixelInput(TEXT("Roughness")) == TEXT("0.62500000f"));

	Material->MaterialTranslatorProfile = EMaterialTranslatorProfile::Compatibility;
	const FTranslation Compatibility = Translate(*Material);
	CHECK_FALSE(Compatibility.bSucceeded);
	CHECK(Compatibility.HasError(TEXT("require the Standard translator profile")));
}

// Regression: clearing the read-only type leaves its connection behind, or the node keeps showing the pin.
TEST_CASE("MaterialBuild::LayerExpressions::Clearing the read-only type removes its pin", "[MaterialBuild][LayerExpressions]")
{
	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const TStrongObjectPtr<UMaterialAggregate> Aggregate(NewObject<UMaterialAggregate>(GetTransientPackage(), NAME_None, RF_Transient));
	const auto TestClear = [&]<typename LayersType>(LayersType* Layers)
	{
		Layers->ReadOnlyAggregate = Aggregate.Get();
		CHECK(Layers->GetInput(1) == &Layers->ReadOnly);
		Layers->ReadOnly.Connect(0, AddConstant(*Material, 1.f));

		Layers->ReadOnlyAggregate = nullptr;
		FPropertyChangedEvent Event(FindFProperty<FProperty>(LayersType::StaticClass(), GET_MEMBER_NAME_CHECKED(LayersType, ReadOnlyAggregate)));
		const int32 NumReconstructed = Recording.NumReconstructedNodes;
		Layers->PostEditChangeProperty(Event);
		CHECK(Layers->GetInput(1) == nullptr);
		CHECK(Layers->ReadOnly.Expression == nullptr);
		CHECK(Recording.NumReconstructedNodes == NumReconstructed + 1);
	};
	TestClear(AddExpression<UMaterialExpressionMaterialAttributeLayers>(*Material));
	TestClear(AddExpression<UMaterialExpressionDynamicLayers>(*Material));
}

} // namespace UE::MaterialBuild::Tests::Layers

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
