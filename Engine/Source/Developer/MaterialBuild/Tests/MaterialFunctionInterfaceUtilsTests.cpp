// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Tests for GetAllExpressionsOfType and UpdateParameterSet, which search a material function and the functions it calls.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "Materials/MaterialInstance.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MaterialBuild::Tests::MaterialFunctionInterfaceUtils
{

template<typename ExpressionType>
static ExpressionType* AddExpression(UMaterialFunction& Function)
{
	ExpressionType* Expression = NewObject<ExpressionType>(&Function);
	Expression->Function = &Function;
	Function.GetEditorOnlyData()->ExpressionCollection.AddExpression(Expression);
	return Expression;
}

template<typename ExpressionType>
static ExpressionType* AddParameter(UMaterialFunction& Function, const TCHAR* Name, const FGuid& Guid)
{
	ExpressionType* Expression = AddExpression<ExpressionType>(Function);
	Expression->ParameterName = Name;
	Expression->ExpressionGUID = Guid;
	return Expression;
}

TEST_CASE("MaterialBuild::FunctionInterfaceUtils::Expression searches cover a function and the functions it calls", "[MaterialBuild][FunctionExpressions]")
{
	// Outer calls Middle, which calls Inner, and Outer calls Inner too; Unrelated is called by none of them.
	TStrongObjectPtr<UMaterialFunction> Outer(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialFunction> Middle(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialFunction> Inner(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));
	TStrongObjectPtr<UMaterialFunction> Unrelated(NewObject<UMaterialFunction>(GetTransientPackage(), NAME_None, RF_Transient));

	const FGuid OuterGuid(1, 0, 0, 0);
	const FGuid MiddleGuid(2, 0, 0, 0);
	const FGuid InnerGuid(3, 0, 0, 0);
	const FGuid VectorGuid(4, 0, 0, 0);
	const FGuid UnrelatedGuid(5, 0, 0, 0);
	UMaterialExpressionScalarParameter* OuterScalar = AddParameter<UMaterialExpressionScalarParameter>(*Outer, TEXT("Shared"), OuterGuid);
	UMaterialExpressionVectorParameter* OuterVector = AddParameter<UMaterialExpressionVectorParameter>(*Outer, TEXT("Vector"), VectorGuid);
	UMaterialExpressionScalarParameter* MiddleScalar = AddParameter<UMaterialExpressionScalarParameter>(*Middle, TEXT("Middle"), MiddleGuid);
	UMaterialExpressionScalarParameter* InnerScalar = AddParameter<UMaterialExpressionScalarParameter>(*Inner, TEXT("Shared"), InnerGuid);
	AddParameter<UMaterialExpressionScalarParameter>(*Unrelated, TEXT("Unrelated"), UnrelatedGuid);
	UMaterialExpressionMaterialFunctionCall* OuterCall = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Outer);
	REQUIRE(OuterCall->SetMaterialFunction(Middle.Get()));
	UMaterialExpressionMaterialFunctionCall* MiddleCall = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Middle);
	REQUIRE(MiddleCall->SetMaterialFunction(Inner.Get()));
	UMaterialExpressionMaterialFunctionCall* OuterInnerCall = AddExpression<UMaterialExpressionMaterialFunctionCall>(*Outer);
	REQUIRE(OuterInnerCall->SetMaterialFunction(Inner.Get()));
	// Collect each function's call expressions, which the walk over the called functions reads.
	for (UMaterialFunction* Function : { Inner.Get(), Middle.Get(), Outer.Get(), Unrelated.Get() })
	{
		Function->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().UpdateDependentFunctionCandidates();
	}

	SECTION("The expressions of a type come from the called functions, then the function itself; without recursion only from it")
	{
		TArray<UMaterialExpressionScalarParameter*> Scalars;
		GetAllExpressionsOfType(*Outer, Scalars);
		// Inner, called twice, is searched once.
		REQUIRE(Scalars.Num() == 3);
		CHECK(Scalars.Contains(MiddleScalar));
		CHECK(Scalars.Contains(InnerScalar));
		CHECK(Scalars.Last() == OuterScalar);

		TArray<UMaterialExpressionScalarParameter*> OwnScalars;
		GetAllExpressionsOfType(*Outer, OwnScalars, false);
		CHECK(OwnScalars == TArray<UMaterialExpressionScalarParameter*>{ OuterScalar });

		// Other types are left out; the found expressions are added after what the array holds.
		TArray<UMaterialExpressionVectorParameter*> Vectors{ nullptr };
		GetAllExpressionsOfType(*Outer, Vectors);
		CHECK(Vectors == TArray<UMaterialExpressionVectorParameter*>{ nullptr, OuterVector });

		TArray<UMaterialExpressionMaterialFunctionCall*> Calls;
		GetAllExpressionsOfType(*Outer, Calls);
		CHECK(Calls.Num() == 3);
		CHECK(Calls.Contains(OuterCall));
		CHECK(Calls.Contains(OuterInnerCall));
		CHECK(Calls.Contains(MiddleCall));

		// A function that calls none has only its own.
		TArray<UMaterialExpressionScalarParameter*> InnerScalars;
		GetAllExpressionsOfType(*Inner, InnerScalars);
		CHECK(InnerScalars == TArray<UMaterialExpressionScalarParameter*>{ InnerScalar });
	}

	SECTION("The searched functions are the called functions, then the base function, which a function instance takes from its parent")
	{
		const TArray<UMaterialFunctionInterface*> Functions = GetDependenciesAndBaseFunction(*Outer);
		REQUIRE(Functions.Num() == 3);
		CHECK(Functions.Contains(Middle.Get()));
		CHECK(Functions.Contains(Inner.Get()));
		CHECK(Functions.Last() == Outer.Get());

		TStrongObjectPtr<UMaterialFunctionInstance> Instance(NewObject<UMaterialFunctionInstance>(GetTransientPackage(), NAME_None, RF_Transient));
		CHECK(GetDependenciesAndBaseFunction(*Instance).IsEmpty());
		Instance->SetParent(Outer.Get());
		CHECK(GetDependenciesAndBaseFunction(*Instance) == Functions);

		TArray<UMaterialExpressionScalarParameter*> OwnScalars;
		GetAllExpressionsOfType(*Instance, OwnScalars, false);
		CHECK(OwnScalars == TArray<UMaterialExpressionScalarParameter*>{ OuterScalar });
	}

	SECTION("A parameter takes the GUID of the first expression of its type and name, the called functions searched first")
	{
		FScalarParameterValue Shared(FMaterialParameterInfo(TEXT("Shared")));
		CHECK(UpdateParameterSet<FScalarParameterValue, UMaterialExpressionScalarParameter>(*Outer, Shared));
		CHECK(Shared.ExpressionGUID == InnerGuid);

		// Searching from the inner function finds its own.
		FScalarParameterValue InnerShared(FMaterialParameterInfo(TEXT("Shared")));
		CHECK(UpdateParameterSet<FScalarParameterValue, UMaterialExpressionScalarParameter>(*Inner, InnerShared));
		CHECK(InnerShared.ExpressionGUID == InnerGuid);

		FScalarParameterValue MiddleValue(FMaterialParameterInfo(TEXT("Middle")));
		CHECK(UpdateParameterSet<FScalarParameterValue, UMaterialExpressionScalarParameter>(*Outer, MiddleValue));
		CHECK(MiddleValue.ExpressionGUID == MiddleGuid);

		// Nothing is found, and the GUID stays, for a name only a vector has, a name only the uncalled function has, and a
		// name no parameter has.
		const FGuid Kept(9, 9, 9, 9);
		for (const TCHAR* Name : { TEXT("Vector"), TEXT("Unrelated"), TEXT("Missing") })
		{
			INFO(TCHAR_TO_UTF8(Name));
			FScalarParameterValue Value{ FMaterialParameterInfo(Name) };
			Value.ExpressionGUID = Kept;
			CHECK_FALSE(UpdateParameterSet<FScalarParameterValue, UMaterialExpressionScalarParameter>(*Outer, Value));
			CHECK(Value.ExpressionGUID == Kept);
		}

		// The vector type finds the vector, and not a scalar.
		FVectorParameterValue Vector(FMaterialParameterInfo(TEXT("Vector")));
		CHECK(UpdateParameterSet<FVectorParameterValue, UMaterialExpressionVectorParameter>(*Outer, Vector));
		CHECK(Vector.ExpressionGUID == VectorGuid);
		FVectorParameterValue ScalarName{ FMaterialParameterInfo(TEXT("Middle")) };
		CHECK_FALSE(UpdateParameterSet<FVectorParameterValue, UMaterialExpressionVectorParameter>(*Outer, ScalarName));
	}
}

} // namespace UE::MaterialBuild::Tests::MaterialFunctionInterfaceUtils

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
