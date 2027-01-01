// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The reroute expressions without Engine: reroutes pass their input through and stop at loops, named reroute declarations
// get unique names, a pasted usage finds its declaration by GUID, and the input loop check can stop at function calls and layers.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionInputLoop.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionReroute.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UObjectGlobals.h"

namespace UE::MaterialBuild::Tests
{

// Creates an expression of type T in Material's graph.
template<typename T>
static T* AddExpression(UMaterial& Material)
{
	T* Expression = NewObject<T>(&Material, NAME_None, RF_Transient);
	Expression->Material = &Material;
	Material.GetEditorOnlyData()->ExpressionCollection.Expressions.Add(Expression);
	return Expression;
}

TEST_CASE("MaterialBuild::RerouteExpressions::Reroutes, named reroutes and input loops", "[MaterialBuild][RerouteExpressions]")
{
	// Saved materials name the classes by these paths, so they stay in Engine's script package.
	CHECK(FTopLevelAssetPath(UMaterialExpressionReroute::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionReroute"));
	CHECK(FTopLevelAssetPath(UMaterialExpressionNamedRerouteDeclaration::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionNamedRerouteDeclaration"));
	CHECK(FTopLevelAssetPath(UMaterialExpressionNamedRerouteUsage::StaticClass()).ToString() == TEXT("/Script/Engine.MaterialExpressionNamedRerouteUsage"));

	TStrongObjectPtr<UMaterial> Material(NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient));
	REQUIRE(Material);
	REQUIRE(Material->GetEditorOnlyData());

	// A chain of reroutes traces to the expression behind it and takes its type.
	UMaterialExpressionConstant* Constant = AddExpression<UMaterialExpressionConstant>(*Material);
	UMaterialExpressionReroute* First = AddExpression<UMaterialExpressionReroute>(*Material);
	UMaterialExpressionReroute* Second = AddExpression<UMaterialExpressionReroute>(*Material);
	First->Input.Connect(0, Constant);
	Second->Input.Connect(0, First);
	CHECK(Second->TraceInputsToRealInput().Expression == Constant);
	CHECK(Second->GetOutputValueType(0) == Constant->GetOutputValueType(0));

	// An input connected to a reroute traces through it; an input connected to anything else traces to itself.
	UMaterialExpressionMultiply* Consumer = AddExpression<UMaterialExpressionMultiply>(*Material);
	Consumer->A.Connect(0, Second);
	Consumer->B.Connect(0, Constant);
	CHECK(Consumer->A.GetTracedInput().Expression == Constant);
	CHECK(Consumer->B.GetTracedInput().Expression == Constant);
	TSet<UMaterialExpression*> VisitedExpressions;
	CHECK_FALSE(UE::Materials::ContainsInputLoop(*Second, VisitedExpressions));

	// A loop of reroutes traces to nothing.
	UMaterialExpressionReroute* LoopA = AddExpression<UMaterialExpressionReroute>(*Material);
	UMaterialExpressionReroute* LoopB = AddExpression<UMaterialExpressionReroute>(*Material);
	LoopA->Input.Connect(0, LoopB);
	LoopB->Input.Connect(0, LoopA);
	CHECK(LoopA->TraceInputsToRealInput().Expression == nullptr);

	// A loop through another expression is found by the input loop check, so the reroute's queries stop instead of recursing.
	UMaterialExpressionReroute* Looped = AddExpression<UMaterialExpressionReroute>(*Material);
	UMaterialExpressionMultiply* Multiply = AddExpression<UMaterialExpressionMultiply>(*Material);
	Looped->Input.Connect(0, Multiply);
	Multiply->A.Connect(0, Looped);
	VisitedExpressions.Reset();
	CHECK(UE::Materials::ContainsInputLoop(*Looped, VisitedExpressions));
	CHECK_FALSE(Looped->IsResultMaterialAttributes(0, {}));
	CHECK_FALSE(Looped->IsResultSubstrateMaterial(0, {}));

	// A loop through a function call is found only when the check walks into function calls.
	UMaterialExpressionReroute* BeforeCall = AddExpression<UMaterialExpressionReroute>(*Material);
	UMaterialExpressionMaterialFunctionCall* Call = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Material);
	// A call without a function has no outputs for Connect to pick, so the test points the input at it directly.
	BeforeCall->Input.Expression = Call;
	Call->FunctionInputs.AddDefaulted_GetRef().Input.Connect(0, BeforeCall);
	VisitedExpressions.Reset();
	CHECK(UE::Materials::ContainsInputLoop(*BeforeCall, VisitedExpressions, false));
	VisitedExpressions.Reset();
	CHECK_FALSE(UE::Materials::ContainsInputLoop(*BeforeCall, VisitedExpressions, true));

	// So is a loop through a layers expression.
	UMaterialExpressionReroute* BeforeLayers = AddExpression<UMaterialExpressionReroute>(*Material);
	UMaterialExpressionMaterialAttributeLayers* Layers = AddExpression<UMaterialExpressionMaterialAttributeLayers>(*Material);
	BeforeLayers->Input.Connect(0, Layers);
	Layers->Input.Connect(0, BeforeLayers);
	VisitedExpressions.Reset();
	CHECK(UE::Materials::ContainsInputLoop(*BeforeLayers, VisitedExpressions, false));
	VisitedExpressions.Reset();
	CHECK_FALSE(UE::Materials::ContainsInputLoop(*BeforeLayers, VisitedExpressions, true));

	// A second declaration with a name in use gets the next free number.
	UMaterialExpressionNamedRerouteDeclaration* Declaration = AddExpression<UMaterialExpressionNamedRerouteDeclaration>(*Material);
	UMaterialExpressionNamedRerouteDeclaration* Other = AddExpression<UMaterialExpressionNamedRerouteDeclaration>(*Material);
	Declaration->SetEditableName(TEXT("Shared"));
	Other->SetEditableName(TEXT("Shared"));
	CHECK(Declaration->Name == FName(TEXT("Shared")));
	CHECK(Other->Name == FName(TEXT("Shared"), 2));

	// A pasted usage finds its declaration in the material by GUID and takes the type of what the declaration reroutes.
	// Outside the editor declarations make no GUID of their own, so the test gives them one.
	Declaration->VariableGuid = FGuid::NewGuid();
	Other->VariableGuid = FGuid::NewGuid();
	Declaration->Input.Connect(0, Second);
	UMaterialExpressionNamedRerouteUsage* Usage = AddExpression<UMaterialExpressionNamedRerouteUsage>(*Material);
	Usage->DeclarationGuid = Declaration->VariableGuid;
	Usage->PostCopyNode({});
	CHECK(Usage->Declaration == Declaration);
	CHECK(Usage->IsDeclarationValid());
	CHECK(Usage->GetOutputValueType(0) == Constant->GetOutputValueType(0));
}

} // namespace UE::MaterialBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
