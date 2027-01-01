// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A material function reads its own expression graph without Engine: its inputs and outputs, the pins of the calls to it, the
// functions it calls through nested calls, and its load fixups.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MaterialBuild::Tests
{

static UMaterialFunction* NewTestFunction()
{
	return NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient);
}

template<typename ExpressionType>
static ExpressionType* AddFunctionExpression(UMaterialFunction& Function)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Function);
	Expression->Function = &Function;
	Function.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

static UMaterialExpressionFunctionOutput* AddOutput(UMaterialFunction& Function, const TCHAR* Name)
{
	UMaterialExpressionFunctionOutput* Output = AddFunctionExpression<UMaterialExpressionFunctionOutput>(Function);
	Output->OutputName = Name;
	Output->ConditionallyGenerateId(true);
	return Output;
}

static UMaterialExpressionMaterialFunctionCall* AddCall(UMaterialFunction& Caller, UMaterialFunction& Called)
{
	UMaterialExpressionMaterialFunctionCall* Call = AddFunctionExpression<UMaterialExpressionMaterialFunctionCall>(Caller);
	REQUIRE(Call->SetMaterialFunction(&Called));
	return Call;
}

static TArray<UMaterialFunctionInterface*> GetDependentFunctions(const UMaterialFunction& Function)
{
	TArray<UMaterialFunctionInterface*> Functions;
	UE::MaterialBuild::GetDependentFunctions(Function, Functions);
	return Functions;
}

TEST_CASE("MaterialBuild::FunctionEditorFunctions::InputsOutputsAndCallPins", "[MaterialBuild][FunctionExpressions]")
{
	TStrongObjectPtr<UMaterialFunction> Function(NewTestFunction());
	UMaterialExpressionFunctionInput* ValueInput = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	ValueInput->InputName = TEXT("Value");
	ValueInput->SortPriority = 1;
	ValueInput->ConditionallyGenerateId(true);
	UMaterialExpressionFunctionInput* ScaleInput = AddFunctionExpression<UMaterialExpressionFunctionInput>(*Function);
	ScaleInput->InputName = TEXT("Scale");
	ScaleInput->SortPriority = 0;
	ScaleInput->ConditionallyGenerateId(true);
	UMaterialExpressionFunctionOutput* Output = AddOutput(*Function, TEXT("Result"));

	// Inputs come sorted by their sort priority, not in graph order
	TArray<FFunctionExpressionInput> Inputs;
	TArray<FFunctionExpressionOutput> Outputs;
	FMaterialFunctionInterfaceEditorFunctions& EditorFunctions = Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
	EditorFunctions.GetInputsAndOutputs(Inputs, Outputs);
	REQUIRE(Inputs.Num() == 2);
	REQUIRE(Outputs.Num() == 1);
	CHECK(Inputs[0].ExpressionInput == ScaleInput);
	CHECK(Inputs[0].ExpressionInputId == ScaleInput->Id);
	CHECK(Inputs[0].Input.InputName == FName(TEXT("Scale")));
	CHECK(Inputs[0].Input.OutputIndex == INDEX_NONE);
	CHECK(Inputs[1].ExpressionInput == ValueInput);
	CHECK(Outputs[0].ExpressionOutput == Output);
	CHECK(Outputs[0].ExpressionOutputId == Output->Id);
	CHECK(Outputs[0].Output.OutputName == FName(TEXT("Result")));

	// The material editor offers the function for a pin through these masks: inputs for an output pin, outputs for an input pin.
	EditorFunctions.UpdateInputOutputTypes();
	CHECK(Function->CombinedInputTypes == (ScaleInput->GetInputValueType(0) | ValueInput->GetInputValueType(0)));
	CHECK(Function->CombinedOutputTypes == Output->GetOutputValueType(0));
	CHECK(Function->CombinedOutputTypes != 0);

	// A call takes its pins from the function, keeps the links to an output whose name changed and breaks the links to an output
	// that was removed.
	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
	REQUIRE(EditorOnlyData);
	UMaterialExpressionMaterialFunctionCall* Call = NewObject<UMaterialExpressionMaterialFunctionCall>(Material.Get());
	Call->Material = Material.Get();
	EditorOnlyData->ExpressionCollection.AddExpression(Call);

	CHECK(Call->FunctionInputs.IsEmpty());
	CHECK(Call->Outputs.IsEmpty());
	REQUIRE(Call->SetMaterialFunction(Function.Get()));
	REQUIRE(Call->FunctionInputs.Num() == 2);
	REQUIRE(Call->Outputs.Num() == 1);
	CHECK(Call->GetInputName(0) == FName(TEXT("Scale (V3)")));
	CHECK(Call->GetInputName(1) == FName(TEXT("Value (V3)")));
	CHECK(Call->Outputs[0].OutputName == FName(TEXT("Result")));

	EditorOnlyData->BaseColor.Connect(0, Call);
	Output->OutputName = TEXT("Renamed");
	Call->UpdateFromFunctionResource(false, false);
	CHECK(Call->Outputs[0].OutputName == FName(TEXT("Renamed")));
	CHECK(EditorOnlyData->BaseColor.Expression == Call);

	// FName comparison ignores case, but the editor shows the name, so a case-only rename must still refresh the pin.
	Output->OutputName = TEXT("renamed");
	Call->UpdateFromFunctionResource(false, false);
	CHECK(Call->Outputs[0].OutputName.ToString().Equals(TEXT("renamed"), ESearchCase::CaseSensitive));
	CHECK(EditorOnlyData->BaseColor.Expression == Call);

	Function->GetEditorOnlyData()->ExpressionCollection.RemoveExpression(Output);
	Call->UpdateFromFunctionResource(false, false);
	CHECK(Call->Outputs.IsEmpty());
	CHECK(EditorOnlyData->BaseColor.Expression == nullptr);
}

TEST_CASE("MaterialBuild::FunctionEditorFunctions::NestedDependencies", "[MaterialBuild][FunctionExpressions]")
{
	TStrongObjectPtr<UMaterialFunction> Inner(NewTestFunction());
	AddOutput(*Inner, TEXT("Result"));
	TStrongObjectPtr<UMaterialFunction> Middle(NewTestFunction());
	UMaterialExpressionMaterialFunctionCall* MiddleCallsInner = AddCall(*Middle, *Inner);
	TStrongObjectPtr<UMaterialFunction> Outer(NewTestFunction());
	AddCall(*Outer, *Middle);
	TStrongObjectPtr<UMaterialFunction> Unrelated(NewTestFunction());

	CHECK(MiddleCallsInner->Outputs.Num() == 1);

	FMaterialFunctionInterfaceEditorFunctions& OuterEditorFunctions = Outer->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
	CHECK(OuterEditorFunctions.IsDependent(Outer.Get()));
	CHECK(OuterEditorFunctions.IsDependent(Middle.Get()));
	CHECK(OuterEditorFunctions.IsDependent(Inner.Get()));
	CHECK_FALSE(Inner->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IsDependent(Outer.Get()));
	CHECK_FALSE(OuterEditorFunctions.IsDependent(Unrelated.Get()));
	CHECK_FALSE(OuterEditorFunctions.IsDependent(nullptr));
	CHECK_FALSE(Outer->GetReentrantFlag());

	// The preview copy the material editor makes counts as the function it previews
	TStrongObjectPtr<UMaterialFunction> PreviewCopy(NewTestFunction());
	PreviewCopy->GetPartial<FMaterialFunctionBuildData>().ParentFunction = Outer.Get();
	CHECK(OuterEditorFunctions.IsDependent(PreviewCopy.Get()));

	// The called functions are the ones the candidates list, which loading or recompiling the function collects
	CHECK(GetDependentFunctions(*Outer).IsEmpty());
	for (UMaterialFunction* Function : { Inner.Get(), Middle.Get(), Outer.Get() })
	{
		Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateDependentFunctionCandidates();
	}
	TArray<UMaterialFunctionInterface*> OuterDependencies = GetDependentFunctions(*Outer);
	CHECK(OuterDependencies.Num() == 2);
	CHECK(OuterDependencies.Contains(Middle.Get()));
	CHECK(OuterDependencies.Contains(Inner.Get()));
	CHECK(GetDependentFunctions(*Inner).IsEmpty());

	int32 NumVisited = 0;
	CHECK_FALSE(OuterEditorFunctions.IterateDependentFunctions([&NumVisited](UMaterialFunctionInterface*) { ++NumVisited; return false; }));
	CHECK(NumVisited == 1);

	// A call cycle counts as a dependency of anything, and the walk still ends
	UMaterialExpressionMaterialFunctionCall* InnerCallsOuter = AddFunctionExpression<UMaterialExpressionMaterialFunctionCall>(*Inner);
	InnerCallsOuter->MaterialFunction = Outer.Get();
	CHECK(OuterEditorFunctions.IsDependent(Unrelated.Get()));
	CHECK_FALSE(Outer->GetReentrantFlag());
	CHECK_FALSE(Inner->GetReentrantFlag());

	// Null candidates are dropped before saving
	Outer->GetPartial<FMaterialFunctionDependentsBuildData>().DependentFunctionExpressionCandidates.Add(nullptr);
	OuterEditorFunctions.PreSaveEditorOnly();
	CHECK_FALSE(Outer->GetPartial<FMaterialFunctionDependentsBuildData>().DependentFunctionExpressionCandidates.Contains(nullptr));
}

TEST_CASE("MaterialBuild::FunctionEditorFunctions::LoadFixups", "[MaterialBuild][FunctionExpressions]")
{
	TStrongObjectPtr<UMaterialFunction> Called(NewTestFunction());
	AddOutput(*Called, TEXT("Result"));

	// Expressions saved before the editor-only data existed move into it on load, and the calls among them become candidates
	TStrongObjectPtr<UMaterialFunction> Function(NewTestFunction());
	UMaterialExpressionMaterialFunctionCall* LegacyCall = NewObject<UMaterialExpressionMaterialFunctionCall>(Function.Get());
	LegacyCall->Function = Function.Get();
	LegacyCall->MaterialFunction = Called.Get();
	UMaterialExpressionFunctionOutput* LegacyOutput = NewObject<UMaterialExpressionFunctionOutput>(Function.Get());
	LegacyOutput->Function = Function.Get();
	FMaterialFunctionLegacyBuildData& LegacyData = Function->GetPartial<FMaterialFunctionLegacyBuildData>();
	LegacyData.FunctionExpressions_DEPRECATED.Add(LegacyCall);
	LegacyData.FunctionExpressions_DEPRECATED.Add(LegacyOutput);

	// A type mask saved before the function it reaches changed is replaced on load.
	Function->CombinedOutputTypes = MCT_StaticBool;

	Function->SetFlags(RF_NeedPostLoad);
	Function->ConditionalPostLoad();

	CHECK(Function->CombinedOutputTypes == LegacyOutput->GetOutputValueType(0));
	CHECK(Function->CombinedOutputTypes != MCT_StaticBool);

	CHECK(LegacyData.FunctionExpressions_DEPRECATED.IsEmpty());
	const TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions = Function->GetExpressions();
	REQUIRE(Expressions.Num() == 2);
	CHECK(Expressions[0] == LegacyCall);
	CHECK(Expressions[1] == LegacyOutput);
	CHECK(Function->GetPartial<FMaterialFunctionBuildData>().bAllExpressionsLoadedCorrectly);
	CHECK(GetDependentFunctions(*Function) == TArray<UMaterialFunctionInterface*>{ Called.Get() });

	// Functions saved before the coordinates were flipped have their outputs left of what they connect.
	// The input is set as saved data holds it: Connect needs the call's output pins, which this call never had refreshed.
	LegacyOutput->A.Expression = LegacyCall;
	LegacyOutput->MaterialExpressionEditorX = 0;
	LegacyCall->MaterialExpressionEditorX = 100;
	const FMaterialFunctionInterfaceEditorFunctions& EditorFunctions = Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
	CHECK(EditorFunctions.HasFlippedCoordinates());
	LegacyCall->MaterialExpressionEditorX = -100;
	CHECK_FALSE(EditorFunctions.HasFlippedCoordinates());
}

TEST_CASE("MaterialBuild::FunctionEditorFunctions::DroppedExpressions", "[MaterialBuild][FunctionExpressions]")
{
	// An expression whose class is gone loads as null. Without Engine (GIsEditor is false here), the load still drops it and
	// marks the function as not loaded correctly, so materials calling it fail translation instead of silently losing a node.
	REQUIRE_FALSE(GIsEditor);
	TStrongObjectPtr<UMaterialFunction> Function(NewTestFunction());
	UMaterialExpressionFunctionOutput* Output = AddOutput(*Function, TEXT("Result"));
	Function->GetEditorOnlyData()->ExpressionCollection.Expressions.Add(nullptr);
	const FGuid StateIdBefore = Function->StateId;

	Function->SetFlags(RF_NeedPostLoad);
	Function->ConditionalPostLoad();

	const TConstArrayView<TObjectPtr<UMaterialExpression>> Expressions = Function->GetExpressions();
	REQUIRE(Expressions.Num() == 1);
	CHECK(Expressions[0] == Output);
	CHECK_FALSE(Function->GetPartial<FMaterialFunctionBuildData>().bAllExpressionsLoadedCorrectly);
	CHECK(Function->StateId != StateIdBefore);
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
