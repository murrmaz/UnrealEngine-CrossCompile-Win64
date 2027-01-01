// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EdGraph/EdGraphPin.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "MaterialGraph/MaterialGraph.h"
#include "MaterialGraph/MaterialGraphNode_Composite.h"
#include "MaterialGraph/MaterialGraphSchema.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionComposite.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionGraphData.h"
#include "Materials/MaterialExpressionPinBase.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MaterialEditor::Tests
{

template<typename T>
static T* AddCompositeTestExpression(UMaterial& Material, UMaterialExpression* Subgraph)
{
	T* Expression = NewObject<T>(&Material, NAME_None, RF_Transient);
	Expression->Material = &Material;
	Expression->SubgraphExpression = Subgraph;
	Material.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

static UMaterialExpressionPinBase* AddCompositeTestPins(UMaterial& Material, UMaterialExpressionComposite& Composite, EEdGraphPinDirection Direction, TConstArrayView<FName> Names)
{
	UMaterialExpressionPinBase* PinBase = AddCompositeTestExpression<UMaterialExpressionPinBase>(Material, &Composite);
	PinBase->PinDirection = Direction;
	for (const FName Name : Names)
	{
		PinBase->ReroutePins.Emplace(Name, AddCompositeTestExpression<UMaterialExpressionReroute>(Material, &Composite));
	}
	return PinBase;
}

/** Changes the pin list the way the details panel does. */
static void EditCompositeTestPins(UMaterialExpressionPinBase& PinBase, EPropertyChangeType::Type ChangeType, int32 Index, TFunctionRef<void()> Edit)
{
	FProperty* Property = FindFProperty<FProperty>(UMaterialExpressionPinBase::StaticClass(), GET_MEMBER_NAME_CHECKED(UMaterialExpressionPinBase, ReroutePins));
	PinBase.PreEditChange(Property);
	Edit();
	FPropertyChangedEvent Event(Property, ChangeType);
	TMap<FPropertyChangeEventContainerKey, int32> ArrayIndices;
	ArrayIndices.Add(Property, Index);
	Event.SetArrayIndexPerObject(MakeArrayView(&ArrayIndices, 1));
	Event.ObjectIteratorIndex = 0;
	PinBase.PostEditChangeProperty(Event);
}

static TArray<UEdGraphPin*> GetCompositeTestInputs(const UEdGraphNode& Node)
{
	return Node.Pins.FilterByPredicate([](const UEdGraphPin* Pin) { return Pin->Direction == EGPD_Input; });
}

} // namespace UE::MaterialEditor::Tests

/**
 * With a graph open, editing the pins of a composite changes the pins of its node and keeps the links of the pins that stay, and
 * renaming the composite renames its graph.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMaterialCompositeGraphEditTest, "Editor.Materials.CompositeGraphEdit", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMaterialCompositeGraphEditTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialEditor::Tests;

	UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	// An edit to an expression of a preview material doesn't go on to the material's PostEditChangeProperty.
	Material->bIsPreviewMaterial = true;

	UMaterialExpressionComposite* Composite = AddCompositeTestExpression<UMaterialExpressionComposite>(*Material, nullptr);
	UMaterialExpressionPinBase* Inputs = AddCompositeTestPins(*Material, *Composite, EGPD_Output, { TEXT("First"), TEXT("Second") });
	UMaterialExpressionPinBase* Outputs = AddCompositeTestPins(*Material, *Composite, EGPD_Input, { TEXT("Out") });
	Composite->InputExpressions = Inputs;
	Composite->OutputExpressions = Outputs;
	UMaterialExpressionConstant* FirstSource = AddCompositeTestExpression<UMaterialExpressionConstant>(*Material, nullptr);
	UMaterialExpressionConstant* SecondSource = AddCompositeTestExpression<UMaterialExpressionConstant>(*Material, nullptr);
	Inputs->ReroutePins[0].Expression->Input.Connect(0, FirstSource);
	Inputs->ReroutePins[1].Expression->Input.Connect(0, SecondSource);
	// Inside of the composite, the first input goes to the output.
	Outputs->ReroutePins[0].Expression->Input.Connect(0, Inputs->ReroutePins[0].Expression);

	UMaterialGraph* Graph = CastChecked<UMaterialGraph>(FBlueprintEditorUtils::CreateNewGraph(Material, NAME_None, UMaterialGraph::StaticClass(), UMaterialGraphSchema::StaticClass()));
	Graph->Material = Material;
	Material->GetPartial<FMaterialGraphData>().MaterialGraph = Graph;
	Graph->RebuildGraph();

	UMaterialGraphNode_Composite* Node = Cast<UMaterialGraphNode_Composite>(Composite->GetPartial<FMaterialExpressionGraphData>().GraphNode);
	if (!Node || !Node->BoundGraph)
	{
		AddError(TEXT("The composite has no node with a graph"));
		return false;
	}
	TestEqual(TEXT("The node starts with two inputs"), GetCompositeTestInputs(*Node).Num(), 2);

	EditCompositeTestPins(*Inputs, EPropertyChangeType::ArrayAdd, 2, [Inputs] { Inputs->ReroutePins.AddDefaulted(); });
	TestEqual(TEXT("The added pin is on the node"), GetCompositeTestInputs(*Node).Num(), 3);
	TestTrue(TEXT("The first input keeps its connection"), Inputs->ReroutePins[0].Expression->Input.Expression == FirstSource);
	TestTrue(TEXT("The second input keeps its connection"), Inputs->ReroutePins[1].Expression->Input.Expression == SecondSource);

	// The removed pin was connected on both sides. The output must not keep reading the removed reroute.
	EditCompositeTestPins(*Inputs, EPropertyChangeType::ArrayRemove, 0, [Inputs] { Inputs->ReroutePins.RemoveAt(0); });
	const TArray<UEdGraphPin*> Pins = GetCompositeTestInputs(*Node);
	TestEqual(TEXT("The removed pin is gone from the node"), Pins.Num(), 2);
	TestTrue(TEXT("The remaining input keeps its connection"), Inputs->ReroutePins[0].Expression->Input.Expression == SecondSource);
	TestTrue(TEXT("The remaining pin is linked"), !Pins.IsEmpty() && Pins[0]->LinkedTo.Num() == 1);
	TestNull(TEXT("Nothing reads the removed pin"), Outputs->ReroutePins[0].Expression->Input.Expression);

	EditCompositeTestPins(*Inputs, EPropertyChangeType::ArrayClear, INDEX_NONE, [Inputs] { Inputs->ReroutePins.Empty(); });
	TestEqual(TEXT("The node has no inputs after a clear"), GetCompositeTestInputs(*Node).Num(), 0);

	Composite->SetEditableName(TEXT("RenamedByTest"));
	TestEqual(TEXT("The graph has the new name"), Node->BoundGraph->GetName(), FString(TEXT("RenamedByTest")));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
