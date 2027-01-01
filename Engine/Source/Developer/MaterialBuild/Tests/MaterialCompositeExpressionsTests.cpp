// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Composites without Engine: a material with collapsed nodes translates as if they were not collapsed, and the pins can be edited
// without a graph. Each case names the regression it catches.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialExpressionComposite.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionPinBase.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Composite
{

using namespace UE::MaterialBuild::Tests::Translation;

static UMaterialExpressionPinBase* AddPinBase(UMaterial& Material, UMaterialExpressionComposite& Composite, EEdGraphPinDirection Direction, TConstArrayView<FName> PinNames)
{
	UMaterialExpressionPinBase* PinBase = AddExpression<UMaterialExpressionPinBase>(Material);
	PinBase->SubgraphExpression = &Composite;
	PinBase->PinDirection = Direction;
	for (const FName PinName : PinNames)
	{
		UMaterialExpressionReroute* Reroute = AddExpression<UMaterialExpressionReroute>(Material);
		Reroute->SubgraphExpression = &Composite;
		PinBase->ReroutePins.Emplace(PinName, Reroute);
	}
	return PinBase;
}

// A composite with these pins, as the material editor makes it: the pins of the input base are outputs inside of the composite.
static UMaterialExpressionComposite* AddComposite(UMaterial& Material, TConstArrayView<FName> InputNames, TConstArrayView<FName> OutputNames)
{
	UMaterialExpressionComposite* Composite = AddExpression<UMaterialExpressionComposite>(Material);
	Composite->InputExpressions = AddPinBase(Material, *Composite, EGPD_Output, InputNames);
	Composite->OutputExpressions = AddPinBase(Material, *Composite, EGPD_Input, OutputNames);
	return Composite;
}

static UMaterialExpressionConstant* AddConstant(UMaterial& Material, float Value)
{
	UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
	Constant->R = Value;
	return Constant;
}

// Multiplies the first pin of From by Value and connects the result to the first pin of To, both inside of a composite.
static void MultiplyBetween(UMaterial& Material, UMaterialExpression& From, UMaterialExpression& To, float Value)
{
	UMaterialExpressionMultiply* Multiply = AddExpression<UMaterialExpressionMultiply>(Material);
	From.ConnectExpression(&Multiply->A, 0);
	Multiply->B.Connect(0, AddConstant(Material, Value));
	FExpressionInput* Input = To.GetInput(0);
	REQUIRE(Input);
	Input->Connect(0, Multiply);
}

// Sends the event the property editor sends for a change to the list of pins.
static void EditPins(UMaterialExpressionPinBase& PinBase, EPropertyChangeType::Type ChangeType, int32 Index, TFunctionRef<void()> Edit)
{
	FProperty* Property = FindFProperty<FProperty>(UMaterialExpressionPinBase::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionPinBase, ReroutePins));
	REQUIRE(Property);
	PinBase.PreEditChange(Property);
	Edit();
	FPropertyChangedEvent Event(Property, ChangeType);
	TMap<FPropertyChangeEventContainerKey, int32> ArrayIndices;
	ArrayIndices.Add(Property, Index);
	Event.SetArrayIndexPerObject(MakeArrayView(&ArrayIndices, 1));
	Event.ObjectIteratorIndex = 0;
	PinBase.PostEditChangeProperty(Event);
}

// Regression: saved materials no longer find the classes, or load the pin bases with the wrong direction.
TEST_CASE("MaterialBuild::CompositeExpressions::Saved names and text", "[MaterialBuild][CompositeExpressions]")
{
	CHECK(FTopLevelAssetPath(UMaterialExpressionComposite::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionComposite"));
	CHECK(FTopLevelAssetPath(UMaterialExpressionPinBase::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionPinBase"));
	CHECK(FTopLevelAssetPath(FCompositeReroute::StaticStruct()).ToString() == TEXT("/Script/Engine.CompositeReroute"));

	// Copy and paste writes the direction as text.
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	const FProperty* Property = FindFProperty<FProperty>(UMaterialExpressionPinBase::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionPinBase, PinDirection));
	REQUIRE(Property);
	UMaterialExpressionPinBase* Source = AddExpression<UMaterialExpressionPinBase>(*Material);
	UMaterialExpressionPinBase* Target = AddExpression<UMaterialExpressionPinBase>(*Material);
	Source->PinDirection = EGPD_Output;
	Target->PinDirection = EGPD_Input;
	FString Text;
	Property->ExportTextItem_InContainer(Text, Source, nullptr, nullptr, PPF_None);
	CHECK(Text == TEXT("EGPD_Output"));
	CHECK(Property->ImportText_InContainer(*Text, Target, Target, PPF_None) != nullptr);
	CHECK(Target->PinDirection == EGPD_Output);
}

// Regression: the pins of a composite and of its pin bases have the wrong names, types or connections.
TEST_CASE("MaterialBuild::CompositeExpressions::Pins", "[MaterialBuild][CompositeExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionComposite* Composite = AddComposite(*Material, { TEXT("Color"), TEXT("Scale") }, { TEXT("Result") });
	UMaterialExpressionPinBase* InputBase = Composite->InputExpressions;
	UMaterialExpressionPinBase* OutputBase = Composite->OutputExpressions;
	CHECK(Composite->GetCurrentReroutes().Num() == 3);

	UMaterialExpressionConstant3Vector* Color = AddExpression<UMaterialExpressionConstant3Vector>(*Material);
	REQUIRE(Composite->GetInput(0));
	REQUIRE(Composite->GetInput(1));
	Composite->GetInput(0)->Connect(0, Color);
	Composite->GetInput(1)->Connect(0, AddConstant(*Material, 0.5f));
	CHECK(Composite->GetInput(2) == nullptr);
	CHECK(Composite->GetInputName(0) == TEXT("Color"));
	CHECK(Composite->GetInputName(1) == TEXT("Scale"));

	// What goes into the composite comes out of its input base, with the same name and type.
	REQUIRE(InputBase->GetOutputs().Num() == 2);
	CHECK(InputBase->GetOutputs()[0].OutputName == TEXT("Color"));
	CHECK(InputBase->GetOutputs()[1].OutputName == TEXT("Scale"));
	CHECK(InputBase->GetOutputValueType(0) == Color->GetOutputValueType(0));
	CHECK(InputBase->GetInput(0) == nullptr);

	// What goes into the output base comes out of the composite.
	InputBase->ConnectExpression(OutputBase->GetInput(0), 0);
	CHECK(InputBase->IsExpressionConnected(OutputBase->GetInput(0), 0));
	CHECK_FALSE(InputBase->IsExpressionConnected(OutputBase->GetInput(0), 1));
	CHECK(OutputBase->GetInputName(0) == TEXT("Result"));
	CHECK(OutputBase->GetOutputs().IsEmpty());
	REQUIRE(Composite->GetOutputs().Num() == 1);
	CHECK(Composite->GetOutputs()[0].OutputName == TEXT("Result"));
	CHECK(Composite->GetOutputValueType(0) == Color->GetOutputValueType(0));

	FExpressionInput Consumer;
	Composite->ConnectExpression(&Consumer, 0);
	CHECK(Composite->IsExpressionConnected(&Consumer, 0));
	CHECK(Consumer.GetTracedInput().Expression == Color);

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	CHECK(TArray<FExpressionInput*>(Composite->GetInputsView()) == TArray<FExpressionInput*>({ Composite->GetInput(0), Composite->GetInput(1) }));
	CHECK(InputBase->GetInputsView().IsEmpty());
	CHECK(TArray<FExpressionInput*>(OutputBase->GetInputsView()) == TArray<FExpressionInput*>({ OutputBase->GetInput(0) }));
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	TArray<FString> Captions;
	Composite->GetCaption(Captions);
	InputBase->GetCaption(Captions);
	OutputBase->GetCaption(Captions);
	CHECK(Captions == TArray<FString>({ TEXT("Collapsed Nodes"), TEXT("Input"), TEXT("Output") }));

	// A pin whose reroute is missing has a name and nothing else.
	InputBase->ReroutePins[0].Expression = nullptr;
	CHECK(Composite->GetInput(0) == nullptr);
	CHECK(Composite->GetInputName(0) == TEXT("Color"));
	CHECK(InputBase->GetOutputs().Num() == 1);
}

// Regression: a material with collapsed nodes fails to translate without Engine, or to a different result.
TEST_CASE("MaterialBuild::CompositeExpressions::Collapsed nodes translate like the nodes in them", "[MaterialBuild][CompositeExpressions][Translation]")
{
	FDefaultTranslatorsGuard DefaultTranslators;

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionComposite* Outer = AddComposite(*Material, { TEXT("In") }, { TEXT("Out") });
	Outer->GetInput(0)->Connect(0, AddConstant(*Material, 0.5f));
	Outer->ConnectExpression(&Material->GetEditorOnlyData()->Roughness, 0);

	SECTION("One level")
	{
		MultiplyBetween(*Material, *Outer->InputExpressions, *Outer->OutputExpressions, 0.25f);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.12500000f"));
	}

	SECTION("A composite in a composite")
	{
		UMaterialExpressionComposite* Inner = AddComposite(*Material, { TEXT("In") }, { TEXT("Out") });
		Inner->SubgraphExpression = Outer;
		MultiplyBetween(*Material, *Inner->InputExpressions, *Inner->OutputExpressions, 0.5f);
		Outer->InputExpressions->ConnectExpression(Inner->GetInput(0), 0);
		MultiplyBetween(*Material, *Inner, *Outer->OutputExpressions, 0.25f);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.062500000f"));
	}

	SECTION("An output with nothing connected acts like a reroute with nothing connected")
	{
		const TStrongObjectPtr<UMaterial> Plain = NewMaterial();
		Plain->GetEditorOnlyData()->Roughness.Connect(0, AddExpression<UMaterialExpressionReroute>(*Plain));
		const FTranslation Expected = Translate(*Plain);
		const FTranslation Translation = Translate(*Material);
		CHECK(Translation.bSucceeded == Expected.bSucceeded);
		CHECK(Translation.Errors.Num() == Expected.Errors.Num());
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == Expected.GetPixelInput(TEXT("Roughness")));
	}
}

// Regression: an edit of the pins or the name crashes without a graph, leaves reroutes behind or doesn't reach the graph.
TEST_CASE("MaterialBuild::CompositeExpressions::Edits", "[MaterialBuild][CompositeExpressions]")
{
	FRecordingHost Recording;
	SetEngineHost(&Recording);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionComposite* Composite = AddComposite(*Material, { TEXT("In") }, {});
	UMaterialExpressionPinBase* PinBase = Composite->InputExpressions;
	const TArray<TObjectPtr<UMaterialExpression>>& Expressions = Material->GetEditorOnlyData()->ExpressionCollection.Expressions;
	const int32 NumExpressions = Expressions.Num();

	// A new pin gets a name and a reroute in the material and the composite.
	EditPins(*PinBase, EPropertyChangeType::ArrayAdd, 1, [PinBase] { PinBase->ReroutePins.AddDefaulted(); });
	REQUIRE(PinBase->ReroutePins.Num() == 2);
	UMaterialExpressionReroute* Added = PinBase->ReroutePins[1].Expression;
	REQUIRE(Added);
	CHECK(PinBase->ReroutePins[1].Name == FName(TEXT("Pin 2")));
	CHECK(Added->Material == Material.Get());
	CHECK(Added->SubgraphExpression == Composite);
	CHECK(Expressions.Num() == NumExpressions + 1);
	CHECK(Expressions.Contains(Added));
	CHECK(Recording.RebuiltNodes == TArray<UMaterialExpression*>({ PinBase, Composite }));

	// The reroute of a removed pin goes, the other one stays.
	UMaterialExpressionReroute* First = PinBase->ReroutePins[0].Expression;
	EditPins(*PinBase, EPropertyChangeType::ArrayRemove, 0, [PinBase] { PinBase->ReroutePins.RemoveAt(0); });
	CHECK(Expressions.Num() == NumExpressions);
	CHECK_FALSE(Expressions.Contains(First));
	CHECK(Expressions.Contains(Added));

	EditPins(*PinBase, EPropertyChangeType::ArrayClear, INDEX_NONE, [PinBase] { PinBase->ReroutePins.Empty(); });
	CHECK(Expressions.Num() == NumExpressions - 1);
	CHECK_FALSE(Expressions.Contains(Added));
	CHECK(Recording.RebuiltNodes.Num() == 6);

	Composite->SetEditableName(TEXT("Renamed"));
	CHECK(Composite->GetEditableName() == TEXT("Renamed"));
	CHECK(Recording.CompositeGraphNames == TArray<FString>({ TEXT("Renamed") }));

	// The same edit in the property editor.
	Composite->SubgraphName = TEXT("Edited");
	FPropertyChangedEvent NameEvent(FindFProperty<FProperty>(UMaterialExpressionComposite::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionComposite, SubgraphName)));
	Composite->PostEditChangeProperty(NameEvent);
	CHECK(Recording.CompositeGraphNames == TArray<FString>({ TEXT("Renamed"), TEXT("Edited") }));

	// DeleteReroutePins removes every reroute of the list.
	UMaterialExpressionPinBase* Other = AddPinBase(*Material, *Composite, EGPD_Input, { TEXT("A"), TEXT("B") });
	const int32 NumBeforeDelete = Expressions.Num();
	Other->DeleteReroutePins();
	CHECK(Other->ReroutePins.IsEmpty());
	CHECK(Expressions.Num() == NumBeforeDelete - 2);
}

// Regression: an edit of the pins without a graph removes a reroute that other inputs still read.
TEST_CASE("MaterialBuild::CompositeExpressions::Edits without a graph leave the reroutes alone", "[MaterialBuild][CompositeExpressions]")
{
	const TStrongObjectPtr<UMaterial> Material = NewMaterial();
	UMaterialExpressionComposite* Composite = AddComposite(*Material, { TEXT("In") }, {});
	UMaterialExpressionPinBase* PinBase = Composite->InputExpressions;
	UMaterialExpressionReroute* Reroute = PinBase->ReroutePins[0].Expression;
	const TArray<TObjectPtr<UMaterialExpression>>& Expressions = Material->GetEditorOnlyData()->ExpressionCollection.Expressions;
	const int32 NumExpressions = Expressions.Num();

	EditPins(*PinBase, EPropertyChangeType::ArrayAdd, 1, [PinBase] { PinBase->ReroutePins.AddDefaulted(); });
	CHECK(PinBase->ReroutePins[1].Expression == nullptr);
	EditPins(*PinBase, EPropertyChangeType::ArrayRemove, 0, [PinBase] { PinBase->ReroutePins.RemoveAt(0); });
	CHECK(IsValid(Reroute));
	CHECK(Expressions.Contains(Reroute));
	CHECK(Expressions.Num() == NumExpressions);
}

} // namespace UE::MaterialBuild::Tests::Composite

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
