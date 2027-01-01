// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The convert, operator and aggregate expressions, which a cooker without Engine loads and translates.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "MaterialBuildTestEngineHost.h"
#include "MaterialTranslationTestHelpers.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionOperator.h"
#include "Misc/ScopeExit.h"
#include "TestHarness.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialBuild::Tests::Translation
{

namespace
{
	UMaterialExpressionConstant* AddConstant(UMaterial& Material, float Value)
	{
		UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(Material);
		Constant->R = Value;
		return Constant;
	}

	UMaterialExpressionConstant3Vector* AddConstant3(UMaterial& Material, const FLinearColor& Value)
	{
		UMaterialExpressionConstant3Vector* Constant = AddExpression<UMaterialExpressionConstant3Vector>(Material);
		Constant->Constant = Value;
		return Constant;
	}

	// Sends the event of an edit of a property of Expression, as the details panel does after it changed the value.
	void SendPropertyEdit(UMaterialExpression& Expression, FName PropertyName)
	{
		FProperty* Property = Expression.GetClass()->FindPropertyByName(PropertyName);
		REQUIRE(Property);
		FPropertyChangedEvent Event(Property, EPropertyChangeType::ValueSet);
		Expression.PostEditChangeProperty(Event);
	}

	// Adds an operator node and picks its operator the way an edit does, which gives it the operator's number of inputs.
	UMaterialExpressionOperator* AddOperator(UMaterial& Material, EMaterialExpressionOperatorKind Kind, std::initializer_list<float> Inputs)
	{
		UMaterialExpressionOperator* Operator = AddExpression<UMaterialExpressionOperator>(Material);
		Operator->Operator = Kind;
		SendPropertyEdit(*Operator, GET_MEMBER_NAME_CHECKED(UMaterialExpressionOperator, Operator));
		while (Operator->DynamicInputs.Num() < (int32)Inputs.size())
		{
			Operator->AddInputPin();
		}
		REQUIRE(Operator->DynamicInputs.Num() == (int32)Inputs.size());
		int32 InputIndex = 0;
		for (const float Value : Inputs)
		{
			Operator->DynamicInputs[InputIndex++].ExpressionInput.Connect(0, AddConstant(Material, Value));
		}
		return Operator;
	}

	// An aggregate of a float3 Color and a float Weight, whose defaults are (0.125, 0.25, 0.375) and 0.625.
	TStrongObjectPtr<UMaterialAggregate> NewColorAndWeightAggregate()
	{
		TStrongObjectPtr<UMaterialAggregate> Aggregate(NewObject<UMaterialAggregate>(GetTransientPackage(), NAME_None, RF_Transient));
		FMaterialAggregateAttribute& Color = Aggregate->Attributes.AddDefaulted_GetRef();
		Color.Name = TEXT("Color");
		Color.Type = EMaterialAggregateAttributeType::Float3;
		Color.DefaultValue = FVector4f(0.125f, 0.25f, 0.375f, 0.0f);
		FMaterialAggregateAttribute& Weight = Aggregate->Attributes.AddDefaulted_GetRef();
		Weight.Name = TEXT("Weight");
		Weight.Type = EMaterialAggregateAttributeType::Float1;
		Weight.DefaultValue = FVector4f(0.625f, 0.0f, 0.0f, 0.0f);
		return Aggregate;
	}

	// Changes the attributes a node shows, with the events that the details panel sends.
	void EditAttributeNames(UMaterialExpressionAggregate& Node, TArray<FName> Names)
	{
		FProperty* Property = Node.GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, AttributeNames));
		REQUIRE(Property);
		Node.PreEditChange(Property);
		Node.AttributeNames = MoveTemp(Names);
		FPropertyChangedEvent Event(Property, EPropertyChangeType::ValueSet);
		Node.PostEditChangeProperty(Event);
	}

	// The names the attribute list of the details panel offers. The panel calls the function by its name, too.
	TArray<FString> GetOfferedAttributeNames(UMaterialExpressionAggregate& Node)
	{
		UFunction* Function = Node.FindFunction(TEXT("GetPossibleAttributeNames"));
		REQUIRE(Function);
		struct { TArray<FString> ReturnValue; } Result;
		Node.ProcessEvent(Function, &Result);
		return Result.ReturnValue;
	}

	UMaterialExpressionAggregate* AddUserAggregate(UMaterial& Material, UMaterialAggregate& Aggregate, TArray<FName> Names)
	{
		UMaterialExpressionAggregate* Node = AddExpression<UMaterialExpressionAggregate>(Material);
		Node->Kind = EMaterialExpressionMakeAggregateKind::UserDefined;
		Node->UserAggregate = &Aggregate;
		EditAttributeNames(*Node, MoveTemp(Names));
		return Node;
	}

	// A material whose expression edits don't go on to the material's PostEditChangeProperty.
	TStrongObjectPtr<UMaterial> NewPreviewMaterial()
	{
		TStrongObjectPtr<UMaterial> Material = NewMaterial();
		Material->bIsPreviewMaterial = true;
		return Material;
	}
}

// Catches a class, struct or enum whose path isn't /Script/Engine, which saved materials name it by.
TEST_CASE("MaterialBuild::ConvertOperatorAggregate::The types keep their Engine paths", "[MaterialBuild][ConvertOperatorAggregate]")
{
	CHECK(UMaterialExpressionConvert::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionConvert"));
	CHECK(FMaterialExpressionConvertInput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionConvertInput"));
	CHECK(FMaterialExpressionConvertOutput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionConvertOutput"));
	CHECK(FMaterialExpressionConvertMapping::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionConvertMapping"));
	CHECK(StaticEnum<EMaterialExpressionConvertType>()->GetPathName() == TEXT("/Script/Engine.EMaterialExpressionConvertType"));
	CHECK(UMaterialExpressionOperator::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionOperator"));
	CHECK(FMaterialExpressionOperatorInput::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionOperatorInput"));
	CHECK(StaticEnum<EMaterialExpressionOperatorKind>()->GetPathName() == TEXT("/Script/Engine.EMaterialExpressionOperatorKind"));
	CHECK(UMaterialExpressionAggregate::StaticClass()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionAggregate"));
	CHECK(FMaterialExpressionAggregateEntry::StaticStruct()->GetPathName() == TEXT("/Script/Engine.MaterialExpressionAggregateEntry"));
	CHECK(StaticEnum<EMaterialExpressionMakeAggregateKind>()->GetPathName() == TEXT("/Script/Engine.EMaterialExpressionMakeAggregateKind"));
}

// Catches a component that reaches the wrong place, or a default that is lost, when no Engine is there.
TEST_CASE("MaterialBuild::Convert::The components go where the mappings say", "[MaterialBuild][Convert]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();
	UMaterialExpressionConvert* Convert = AddExpression<UMaterialExpressionConvert>(*Material);

	SECTION("Scalars make a vector")
	{
		Convert->ConvertInputs.SetNum(3);
		Convert->ConvertInputs[0].ExpressionInput.Connect(0, AddConstant(*Material, 0.25f));
		Convert->ConvertInputs[1].ExpressionInput.Connect(0, AddConstant(*Material, 0.5f));
		// Not connected, so it gives its default.
		Convert->ConvertInputs[2].DefaultValue = FLinearColor(0.75f, 0.0f, 0.0f);
		Convert->ConvertOutputs.SetNum(1);
		Convert->ConvertOutputs[0].Type = EMaterialExpressionConvertType::Vector3;
		// The first two are swapped.
		Convert->ConvertMappings = { { 0, 0, 0, 1 }, { 1, 0, 0, 0 }, { 2, 0, 0, 2 } };
		Inputs.BaseColor.Connect(0, Convert);

		CHECK(Convert->GetOutputValueType(0) == MCT_Float3);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("BaseColor")) == TEXT("float3(0.50000000f, 0.25000000f, 0.75000000f)"));
	}

	SECTION("A vector breaks into scalars, and a component without a mapping gets the output's default")
	{
		Convert->ConvertInputs.SetNum(1);
		Convert->ConvertInputs[0].Type = EMaterialExpressionConvertType::Vector3;
		Convert->ConvertInputs[0].ExpressionInput.Connect(0, AddConstant3(*Material, FLinearColor(0.25f, 0.5f, 0.75f)));
		Convert->ConvertOutputs.SetNum(2);
		Convert->ConvertOutputs[1].Type = EMaterialExpressionConvertType::Vector3;
		Convert->ConvertOutputs[1].DefaultValue = FLinearColor(0.0625f, 0.125f, 0.1875f);
		Convert->ConvertMappings = { { 0, 1, 0, 0 }, { 0, 2, 1, 1 } };
		REQUIRE(Convert->GetOutputs().Num() == 2);
		Inputs.Roughness.Connect(0, Convert);
		Inputs.BaseColor.Connect(1, Convert);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.50000000f"));
		CHECK(Translation.GetPixelInput(TEXT("BaseColor")) == TEXT("float3(0.062500000f, 0.75000000f, 0.18750000f)"));
	}

	SECTION("A mapping of something that isn't there is an error")
	{
		Convert->ConvertInputs.SetNum(1);
		Convert->ConvertOutputs.SetNum(1);
		Inputs.Roughness.Connect(0, Convert);

		const auto GetError = [&Material, Convert](const FMaterialExpressionConvertMapping& Mapping)
		{
			Convert->ConvertMappings = { Mapping };
			const FTranslation Translation = Translate(*Material);
			CHECK_FALSE(Translation.bSucceeded);
			return Translation.AllErrors();
		};
		CHECK(GetError({ 0, 0, 0, 1 }).Contains(TEXT("Convert mapping's output component `1` is invalid.")));
		CHECK(GetError({ 0, 0, 0, -1 }).Contains(TEXT("Convert mapping's output component `-1` is invalid.")));
		CHECK(GetError({ 1, 0, 0, 0 }).Contains(TEXT("Convert mapping's input `1` is invalid.")));
		CHECK(GetError({ 0, 1, 0, 0 }).Contains(TEXT("Convert mapping's input component `1` is invalid.")));
		CHECK(GetError({ 0, -1, 0, 0 }).Contains(TEXT("Convert mapping's input component `-1` is invalid.")));
	}
}

// Catches an edit of the pins that leaves the graph node as it was, or a mapping that outlives the pin it names.
TEST_CASE("MaterialBuild::Convert::An edit of the pins rebuilds the graph node", "[MaterialBuild][Convert]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	UMaterialExpressionConvert* Convert = AddExpression<UMaterialExpressionConvert>(*Material);
	Convert->NodeName = TEXT("Break Float3");
	Convert->ConvertInputs.SetNum(2);
	Convert->ConvertInputs[1].Type = EMaterialExpressionConvertType::Vector3;
	Convert->ConvertOutputs.SetNum(2);
	Convert->ConvertMappings = { { 0, 0, 0, 0 }, { 1, 2, 0, 0 }, { 0, 0, 1, 0 } };

	TArray<FString> Captions;
	Convert->GetCaption(Captions);
	CHECK(Captions == TArray<FString>{ TEXT("Break Float3") });
	TArray<FString> ToolTip;
	Convert->GetConnectorToolTip(1, INDEX_NONE, ToolTip);
	CHECK(ToolTip == TArray<FString>{ TEXT("Vector3") });
	CHECK(Convert->CountInputs() == 2);
	CHECK(Convert->GetInput(1) == &Convert->ConvertInputs[1].ExpressionInput);
	CHECK(Convert->GetInput(2) == nullptr);
	CHECK(Convert->GetInputValueType(1) == MCT_Float3);

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	SendPropertyEdit(*Convert, GET_MEMBER_NAME_CHECKED(UMaterialExpressionConvert, ConvertOutputs));
	CHECK(Host.NumReconstructedNodes == 1);
	CHECK(Convert->Outputs.Num() == 2);

	// The edit of a type inside the array arrives as a chain.
	FProperty* InputsProperty = Convert->GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionConvert, ConvertInputs));
	FProperty* TypeProperty = FMaterialExpressionConvertInput::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FMaterialExpressionConvertInput, Type));
	REQUIRE(InputsProperty);
	REQUIRE(TypeProperty);
	FEditPropertyChain Chain;
	Chain.AddTail(InputsProperty);
	Chain.AddTail(TypeProperty);
	Chain.SetActiveMemberPropertyNode(InputsProperty);
	Chain.SetActivePropertyNode(TypeProperty);
	FPropertyChangedEvent TypeEvent(TypeProperty, EPropertyChangeType::ValueSet);
	FPropertyChangedChainEvent ChainEvent(Chain, TypeEvent);
	Convert->PostEditChangeChainProperty(ChainEvent);
	CHECK(Host.NumReconstructedNodes == 2);

	CHECK(Convert->CanDeletePin(/*bInputPin*/ true, 1));
	Convert->DeletePin(/*bInputPin*/ true, 1);
	CHECK(Host.NumReconstructedNodes == 3);
	CHECK(Convert->ConvertInputs.Num() == 1);
	CHECK(Convert->ConvertOutputs.Num() == 2);
	REQUIRE(Convert->ConvertMappings.Num() == 2);
	CHECK(Convert->ConvertMappings[1].OutputIndex == 1);

	Convert->DeletePin(/*bInputPin*/ false, 1);
	CHECK(Host.NumReconstructedNodes == 4);
	CHECK(Convert->ConvertInputs.Num() == 1);
	CHECK(Convert->ConvertOutputs.Num() == 1);
	CHECK(Convert->Outputs.Num() == 1);
	CHECK(Convert->ConvertMappings.Num() == 1);
}

// Catches an operator that is lost without Engine, or that is applied to the wrong number of inputs.
TEST_CASE("MaterialBuild::Operator::The operators translate without Engine", "[MaterialBuild][Operator]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	const auto GetRoughness = [&Material](UMaterialExpressionOperator* Operator)
	{
		Material->GetEditorOnlyData()->Roughness.Connect(0, Operator);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return Translation.GetPixelInput(TEXT("Roughness"));
	};

	CHECK(GetRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Negate, { -0.25f })) == TEXT("0.25000000f"));
	CHECK(GetRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Subtract, { 0.75f, 0.25f })) == TEXT("0.50000000f"));
	CHECK(GetRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Lerp, { 0.25f, 0.75f, 0.25f })) == TEXT("0.37500000f"));
	CHECK(GetRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Add, { 0.125f, 0.25f, 0.5f })) == TEXT("0.87500000f"));

	// An input that isn't connected gives its constant.
	UMaterialExpressionOperator* Constants = AddExpression<UMaterialExpressionOperator>(*Material);
	Constants->DynamicInputs[0].ConstValue = 0.25f;
	Constants->DynamicInputs[1].ConstValue = 0.375f;
	CHECK(GetRoughness(Constants) == TEXT("0.62500000f"));
}

// Catches a loaded node that no longer applies its operator to all of its inputs. Duplicating a node restores what loading it
// does: only its saved properties are copied, and PostLoad runs.
TEST_CASE("MaterialBuild::Operator::A loaded node keeps its inputs", "[MaterialBuild][Operator]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	const auto GetLoadedRoughness = [&Material](UMaterialExpressionOperator* Saved)
	{
		UMaterialExpressionOperator* Loaded = DuplicateObject(Saved, Material.Get());
		Material->GetEditorOnlyData()->ExpressionCollection.AddExpression(Loaded);
		CHECK(Loaded->Arity == Saved->Arity);
		Material->GetEditorOnlyData()->Roughness.Connect(0, Loaded);
		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		return Translation.GetPixelInput(TEXT("Roughness"));
	};
	CHECK(GetLoadedRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Subtract, { 0.75f, 0.25f })) == TEXT("0.50000000f"));
	CHECK(GetLoadedRoughness(AddOperator(*Material, EMaterialExpressionOperatorKind::Multiply, { 0.5f, 0.5f, 0.5f })) == TEXT("0.12500000f"));
}

// Catches an operator change that leaves the wrong number of pins, or a graph node that isn't rebuilt.
TEST_CASE("MaterialBuild::Operator::An edit gives the node the pins of its operator", "[MaterialBuild][Operator]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	UMaterialExpressionOperator* Operator = AddExpression<UMaterialExpressionOperator>(*Material);
	CHECK(Operator->CountInputs() == 2);
	CHECK(Operator->GetInput(1) == &Operator->DynamicInputs[1].ExpressionInput);
	CHECK(Operator->GetInput(2) == nullptr);
	CHECK(Operator->GetInputName(1) == FName(TEXT("B")));
	CHECK(Operator->GetInputName(26) == FName(TEXT("Input 27")));
	TArray<FString> Captions;
	Operator->GetCaption(Captions);
	CHECK(Captions == TArray<FString>{ TEXT("Add") });
	CHECK(Operator->GetKeywords().ToString() == TEXT("operator"));
	CHECK(Operator->GetCreationName().ToString() == TEXT("Operator"));

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	// Two inputs is the least an add can have.
	CHECK_FALSE(Operator->CanDeletePin(/*bInputPin*/ true, 0));
	Operator->AddInputPin();
	CHECK(Operator->CountInputs() == 3);
	REQUIRE(Operator->CanDeletePin(/*bInputPin*/ true, 0));
	Operator->DynamicInputs[0].ConstValue = 0.25f;
	Operator->DeletePin(/*bInputPin*/ true, 0);
	CHECK(Operator->CountInputs() == 2);
	CHECK(Operator->DynamicInputs[0].ConstValue == 1.0f);
	CHECK(Host.NumReconstructedNodes == 1);
	CHECK(Host.NumRefreshedNodes == 1);

	// Between two operators with a variable number of inputs, the node keeps its pins.
	Operator->AddInputPin();
	const auto SetOperator = [Operator](EMaterialExpressionOperatorKind Kind)
	{
		Operator->Operator = Kind;
		SendPropertyEdit(*Operator, GET_MEMBER_NAME_CHECKED(UMaterialExpressionOperator, Operator));
	};
	SetOperator(EMaterialExpressionOperatorKind::Multiply);
	CHECK(Operator->CountInputs() == 3);
	CHECK(Host.NumReconstructedNodes == 1);

	SetOperator(EMaterialExpressionOperatorKind::Sin);
	CHECK(Operator->CountInputs() == 1);
	CHECK_FALSE(Operator->bAllowAddPin);
	CHECK(Host.NumReconstructedNodes == 2);

	SetOperator(EMaterialExpressionOperatorKind::Clamp);
	CHECK(Operator->CountInputs() == 3);
	CHECK(Host.NumReconstructedNodes == 3);
}

// Catches an attribute that is lost, or that gets another attribute's value, when no Engine is there.
TEST_CASE("MaterialBuild::Aggregate::The attributes go through an aggregate", "[MaterialBuild][Aggregate]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	UMaterialEditorOnlyData& Inputs = *Material->GetEditorOnlyData();

	SECTION("Of the user, with and without a prototype")
	{
		const TStrongObjectPtr<UMaterialAggregate> Aggregate = NewColorAndWeightAggregate();
		// The node shows the attributes in another order than the aggregate has them.
		UMaterialExpressionAggregate* Make = AddUserAggregate(*Material, *Aggregate, { TEXT("Weight"), TEXT("Color") });
		REQUIRE(Make->Entries.Num() == 2);
		CHECK(Make->GetInputName(1) == FName(TEXT("Weight")));
		CHECK(Make->GetInputValueType(1) == MCT_Float1);
		CHECK(Make->GetOutputValueType(2) == MCT_Float3);
		Make->Entries[0].Input.Connect(0, AddConstant(*Material, 0.75f));

		// Without a prototype, an attribute that isn't connected has the aggregate's default.
		Inputs.Roughness.Connect(1, Make);
		Inputs.BaseColor.Connect(2, Make);
		const FTranslation Made = Translate(*Material);
		INFO(Made.AllErrors());
		REQUIRE(Made.bSucceeded);
		CHECK(Made.GetPixelInput(TEXT("Roughness")) == TEXT("0.75000000f"));
		CHECK(Made.GetPixelInput(TEXT("BaseColor")) == TEXT("float3(0.12500000f, 0.25000000f, 0.37500000f)"));

		// With one, it has the prototype's value.
		UMaterialExpressionAggregate* Change = AddUserAggregate(*Material, *Aggregate, { TEXT("Color"), TEXT("Weight") });
		Change->PrototypeInput.Connect(0, Make);
		Change->Entries[0].Input.Connect(0, AddConstant3(*Material, FLinearColor(0.5f, 0.625f, 0.875f)));
		Inputs.Roughness.Connect(2, Change);
		Inputs.BaseColor.Connect(1, Change);
		const FTranslation Changed = Translate(*Material);
		INFO(Changed.AllErrors());
		REQUIRE(Changed.bSucceeded);
		CHECK(Changed.GetPixelInput(TEXT("Roughness")) == TEXT("0.75000000f"));
		CHECK(Changed.GetPixelInput(TEXT("BaseColor")) == TEXT("float3(0.50000000f, 0.62500000f, 0.87500000f)"));
	}

	SECTION("Of the material attributes")
	{
		UMaterialExpressionAggregate* Make = AddExpression<UMaterialExpressionAggregate>(*Material);
		CHECK(Make->IsResultMaterialAttributes(0, {}));
		const FName RoughnessName(TEXT("Roughness"));
		CHECK(GetOfferedAttributeNames(*Make).Contains(RoughnessName.ToString()));
		EditAttributeNames(*Make, { RoughnessName });
		REQUIRE(Make->Entries.Num() == 1);
		CHECK_FALSE(GetOfferedAttributeNames(*Make).Contains(RoughnessName.ToString()));
		Make->Entries[0].Input.Connect(0, AddConstant(*Material, 0.375f));
		Material->bUseMaterialAttributes = true;
		Inputs.MaterialAttributes.Connect(0, Make);

		const FTranslation Translation = Translate(*Material);
		INFO(Translation.AllErrors());
		REQUIRE(Translation.bSucceeded);
		CHECK(Translation.GetPixelInput(TEXT("Roughness")) == TEXT("0.37500000f"));
	}

	SECTION("Without an aggregate, or with an attribute that is past the end of the aggregate by now, there is an error")
	{
		const TStrongObjectPtr<UMaterialAggregate> Aggregate = NewColorAndWeightAggregate();
		UMaterialExpressionAggregate* Make = AddUserAggregate(*Material, *Aggregate, { TEXT("Weight") });
		TArray<FString> Captions;
		Make->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ Aggregate->GetName() });
		Make->Entries[0].Input.Connect(0, AddConstant(*Material, 0.25f));
		Inputs.Roughness.Connect(1, Make);
		// Weight is still there, but at another index than when the node was edited.
		Aggregate->Attributes.RemoveAt(0);
		const FTranslation Moved = Translate(*Material);
		CHECK_FALSE(Moved.bSucceeded);
		INFO(Moved.AllErrors());
		CHECK(Moved.HasError(*FString::Printf(TEXT("Attribute `Weight` of material aggregate `%s` was moved or removed."), *Aggregate->GetName())));

		// Selecting the attribute again, as the error says, finds it.
		EditAttributeNames(*Make, { TEXT("Weight") });
		const FTranslation Selected = Translate(*Material);
		INFO(Selected.AllErrors());
		REQUIRE(Selected.bSucceeded);
		CHECK(Selected.GetPixelInput(TEXT("Roughness")) == TEXT("0.25000000f"));

		Make->UserAggregate = nullptr;
		Captions.Reset();
		Make->GetCaption(Captions);
		CHECK(Captions == TArray<FString>{ TEXT("Aggregate") });
		const FTranslation Unspecified = Translate(*Material);
		CHECK_FALSE(Unspecified.bSucceeded);
		CHECK(Unspecified.HasError(TEXT("Unspecified material aggregate.")));
	}
}

// Catches an edit of the attributes that moves a connection to another attribute, or a graph node that keeps its old pins.
TEST_CASE("MaterialBuild::Aggregate::The connections follow their attributes through an edit", "[MaterialBuild][Aggregate]")
{
	const TStrongObjectPtr<UMaterial> Material = NewPreviewMaterial();
	const TStrongObjectPtr<UMaterialAggregate> Aggregate = NewColorAndWeightAggregate();
	UMaterialExpressionAggregate* Node = AddUserAggregate(*Material, *Aggregate, { TEXT("Color"), TEXT("Weight") });
	UMaterialExpressionConstant* Weight = AddConstant(*Material, 0.75f);
	Node->Entries[1].Input.Connect(0, Weight);

	FRecordingHost Host;
	SetEngineHost(&Host);
	ON_SCOPE_EXIT { SetEngineHost(nullptr); };

	EditAttributeNames(*Node, { TEXT("Weight") });
	REQUIRE(Node->Entries.Num() == 1);
	CHECK(Node->Entries[0].Input.Expression == Weight);
	CHECK(Node->Entries[0].AttributeIndex == 1);
	CHECK(Node->Outputs.Num() == 2);
	REQUIRE(Host.PinRemaps.Num() == 1);
	CHECK(Host.PinRemaps[0].bInputPins);
	CHECK(Host.PinRemaps[0].bOutputPins);

	// An entry added without a name gets an attribute that isn't shown yet, and a name the aggregate doesn't have is dropped.
	EditAttributeNames(*Node, { TEXT("Weight"), NAME_None, TEXT("Missing") });
	CHECK(Node->AttributeNames == TArray<FName>{ TEXT("Weight"), TEXT("Color") });
	CHECK(Node->Entries.Num() == 2);

	// Another aggregate has none of the attributes.
	const TStrongObjectPtr<UMaterialAggregate> Other = NewColorAndWeightAggregate();
	FProperty* AggregateProperty = Node->GetClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, UserAggregate));
	REQUIRE(AggregateProperty);
	Node->PreEditChange(AggregateProperty);
	Node->UserAggregate = Other.Get();
	SendPropertyEdit(*Node, GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, UserAggregate));
	CHECK(Node->AttributeNames.IsEmpty());
	CHECK(Node->Entries.IsEmpty());
	CHECK(Node->Outputs.Num() == 1);
}

} // namespace UE::MaterialBuild::Tests::Translation

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
