// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EdGraph/EdGraphSchema.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "MaterialEditorUtilities.h"
#include "MaterialGraph/MaterialGraph.h"
#include "MaterialGraph/MaterialGraphNode.h"
#include "MaterialGraph/MaterialGraphSchema.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionOperator.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MaterialEditor::Tests
{

/** The actions the node menu has for the Convert class, by name, when it opens from FromPin, or on the empty graph without one. */
static TMap<FString, TSharedPtr<FMaterialGraphSchemaAction_NewNode>> GetConvertActions(const UMaterial& Material, const UEdGraphPin* FromPin)
{
	FGraphActionMenuBuilder Builder;
	Builder.FromPin = FromPin;
	FMaterialEditorUtilities::GetMaterialExpressionActions(Builder, &Material);

	TMap<FString, TSharedPtr<FMaterialGraphSchemaAction_NewNode>> Actions;
	for (int32 Index = 0; Index < Builder.GetNumActions(); ++Index)
	{
		const TSharedPtr<FEdGraphSchemaAction> Action = Builder.GetSchemaAction(Index);
		if (Action->GetTypeId() == FMaterialGraphSchemaAction_NewNode::StaticGetTypeId())
		{
			const TSharedPtr<FMaterialGraphSchemaAction_NewNode> NewNodeAction = StaticCastSharedPtr<FMaterialGraphSchemaAction_NewNode>(Action);
			if (NewNodeAction->MaterialExpressionClass == UMaterialExpressionConvert::StaticClass())
			{
				Actions.Add(Action->GetMenuDescription().ToString(), NewNodeAction);
			}
		}
	}
	return Actions;
}

} // namespace UE::MaterialEditor::Tests

/**
 * The node menu offers Convert nodes that are set up to make and break each vector type, the created node shows the pins of its
 * preset, and a pin that can't connect to them doesn't get the presets offered.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialConvertPresetActionsTest, "Editor.Materials.ConvertPresetActions", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialConvertPresetActionsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialEditor::Tests;

	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	UMaterialGraph* Graph = CastChecked<UMaterialGraph>(FBlueprintEditorUtils::CreateNewGraph(Material, NAME_None, UMaterialGraph::StaticClass(), UMaterialGraphSchema::StaticClass()));
	Graph->Material = Material;

	const TMap<FString, TSharedPtr<FMaterialGraphSchemaAction_NewNode>> Actions = GetConvertActions(*Material, nullptr);
	for (int32 NumComponents = 2; NumComponents <= 4; ++NumComponents)
	{
		for (const bool bMake : { true, false })
		{
			// The same texts as in the menu, so that the names match in every editor language
			const FText NameFormat = bMake
				? NSLOCTEXT("MaterialExpression", "Convert_MakeNode_Name", "Make Vector{0}")
				: NSLOCTEXT("MaterialExpression", "Convert_BreakNode_Name", "Break Float{0}");
			const FString Name = FText::Format(NameFormat, NumComponents).ToString();
			const TSharedPtr<FMaterialGraphSchemaAction_NewNode>* Action = Actions.Find(Name);
			if (!Action || !(*Action)->PostCreationDelegate.IsBound())
			{
				AddError(Name + TEXT(" is not in the menu"));
				continue;
			}

			UMaterialExpressionConvert* Convert = NewObject<UMaterialExpressionConvert>(Material, NAME_None, RF_Transient);
			Convert->Material = Material;
			UMaterialGraphNode* Node = Graph->AddExpression(Convert, false);
			(*Action)->PostCreationDelegate.Execute(Convert);

			TestEqual(Name + TEXT(": title"), Convert->NodeName, Name);
			const bool bInputsMatch = TestEqual(Name + TEXT(": inputs"), Convert->ConvertInputs.Num(), bMake ? NumComponents : 1);
			const bool bOutputsMatch = TestEqual(Name + TEXT(": outputs"), Convert->ConvertOutputs.Num(), bMake ? 1 : NumComponents);
			if (!bInputsMatch || !bOutputsMatch)
			{
				continue;
			}
			const EMaterialExpressionConvertType VectorType = bMake ? Convert->ConvertOutputs[0].Type : Convert->ConvertInputs[0].Type;
			TestEqual(Name + TEXT(": components of the vector"), MaterialExpressionConvertType::GetComponentCount(VectorType), NumComponents);
			if (TestEqual(Name + TEXT(": mappings"), Convert->ConvertMappings.Num(), NumComponents))
			{
				for (int32 Component = 0; Component < NumComponents; ++Component)
				{
					const FMaterialExpressionConvertMapping& Mapping = Convert->ConvertMappings[Component];
					TestEqual(Name + TEXT(": input of the mapping"), Mapping.InputIndex, bMake ? Component : 0);
					TestEqual(Name + TEXT(": input component of the mapping"), Mapping.InputComponentIndex, bMake ? 0 : Component);
					TestEqual(Name + TEXT(": output of the mapping"), Mapping.OutputIndex, bMake ? 0 : Component);
					TestEqual(Name + TEXT(": output component of the mapping"), Mapping.OutputComponentIndex, bMake ? Component : 0);
				}
			}
			const int32 NumInputPins = Node->Pins.FilterByPredicate([](const UEdGraphPin* Pin) { return Pin->Direction == EGPD_Input; }).Num();
			TestEqual(Name + TEXT(": the graph node shows the pins"), NumInputPins, Convert->ConvertInputs.Num());
		}
	}

	const auto CountPresetsFrom = [&](UMaterialExpression* Source)
	{
		Source->Material = Material;
		UMaterialGraphNode* Node = Graph->AddExpression(Source, false);
		UEdGraphPin* const* OutputPin = Node->Pins.FindByPredicate([](const UEdGraphPin* Pin) { return Pin->Direction == EGPD_Output; });
		if (!OutputPin)
		{
			AddError(TEXT("The source node has no output"));
			return 0;
		}
		int32 NumPresets = 0;
		for (const TPair<FString, TSharedPtr<FMaterialGraphSchemaAction_NewNode>>& Action : GetConvertActions(*Material, *OutputPin))
		{
			// Only the presets set up the node after its creation
			NumPresets += Action.Value->PostCreationDelegate.IsBound();
		}
		return NumPresets;
	};
	TestEqual(TEXT("A number connects to every preset"), CountPresetsFrom(NewObject<UMaterialExpressionConstant>(Material, NAME_None, RF_Transient)), 6);
	TestEqual(TEXT("A texture connects to none"), CountPresetsFrom(NewObject<UMaterialExpressionTextureObject>(Material, NAME_None, RF_Transient)), 0);
	return true;
}

/** Pins of an expression without a graph node can be edited, as scripts do with a material that isn't open. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialEditPinsWithoutGraphNodeTest, "Editor.Materials.EditPinsWithoutGraphNode", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialEditPinsWithoutGraphNodeTest::RunTest(const FString& Parameters)
{
	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	// An edit to an expression of a preview material doesn't go on to the material's PostEditChangeProperty.
	Material->bIsPreviewMaterial = true;
	UMaterialExpressionOperator* Operator = NewObject<UMaterialExpressionOperator>(Material, NAME_None, RF_Transient);
	Operator->Material = Material;

	Operator->AddInputPin();
	Operator->DeletePin(/*bInputPin*/ true, 2);
	TestEqual(TEXT("The added input is gone"), Operator->DynamicInputs.Num(), 2);

	Operator->Operator = EMaterialExpressionOperatorKind::Negate;
	FPropertyChangedEvent Event(FindFProperty<FProperty>(UMaterialExpressionOperator::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionOperator, Operator)));
	Operator->PostEditChangeProperty(Event);
	TestEqual(TEXT("The operator has one input"), Operator->DynamicInputs.Num(), 1);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
