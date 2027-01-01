// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PartialBlueprintAccessorTestTypes.h"

#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "UObject/Package.h"

int32 UPartialBlueprintAccessorTestOwner::GetClassAccessedValue() const
{
	return GetPartial<FPartialBlueprintAccessorTestData>().ClassAccessedValue + FPartialBlueprintAccessorTestData::GetterOffset;
}

void UPartialBlueprintAccessorTestOwner::SetClassAccessedValue(int32 InValue)
{
	FPartialBlueprintAccessorTestData& Data = GetPartial<FPartialBlueprintAccessorTestData>();
	Data.ClassAccessedValue = InValue;
	++Data.NumSetterCalls;
}

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Blueprint variable nodes of properties in a partial call the properties' BlueprintGetter and BlueprintSetter, whether the accessor is a
 * function of the class or of the partial.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPartialBlueprintAccessorTest, "Editor.Blueprint.PartialPropertyAccessors", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPartialBlueprintAccessorTest::RunTest(const FString& Parameters)
{
	UPackage* Package = GetTransientPackage();
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(UPartialBlueprintAccessorTestOwner::StaticClass(), Package,
		MakeUniqueObjectName(Package, UBlueprint::StaticClass(), TEXT("PartialBlueprintAccessorTest")), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!Blueprint)
	{
		AddError(TEXT("The Blueprint isn't created"));
		return false;
	}
	ON_SCOPE_EXIT { Blueprint->MarkAsGarbage(); };

	// A function that sets one property, then returns both
	const FName FunctionName(TEXT("SetAndRead"));
	UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(Blueprint, FunctionName, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
	FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint, Graph, /*bIsUserCreated*/ true, nullptr);

	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (!TestEqual(TEXT("Entry nodes"), Entries.Num(), 1))
	{
		return false;
	}
	UK2Node_FunctionResult* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entries[0]);
	if (!Result)
	{
		AddError(TEXT("The function has no result node"));
		return false;
	}

	const FName ClassAccessedName = GET_MEMBER_NAME_CHECKED(FPartialBlueprintAccessorTestData, ClassAccessedValue);
	const FName PartialAccessedName = GET_MEMBER_NAME_CHECKED(FPartialBlueprintAccessorTestData, PartialAccessedValue);

	FGraphNodeCreator<UK2Node_VariableSet> SetCreator(*Graph);
	UK2Node_VariableSet* Set = SetCreator.CreateNode();
	Set->VariableReference.SetSelfMember(ClassAccessedName);
	SetCreator.Finalize();

	UEdGraphPin* EntryThen = Entries[0]->FindPin(UEdGraphSchema_K2::PN_Then);
	UEdGraphPin* SetValue = Set->FindPin(ClassAccessedName, EGPD_Input);
	UEdGraphPin* SetThen = Set->FindPin(UEdGraphSchema_K2::PN_Then);
	UEdGraphPin* ResultExec = Result->GetExecPin();
	if (!EntryThen || !SetValue || !SetThen || !ResultExec)
	{
		AddError(TEXT("The entry, set or result node doesn't have its pins"));
		return false;
	}
	SetValue->DefaultValue = TEXT("42");
	EntryThen->BreakAllPinLinks();
	EntryThen->MakeLinkTo(Set->GetExecPin());
	SetThen->MakeLinkTo(ResultExec);

	const FEdGraphPinType IntType(UEdGraphSchema_K2::PC_Int, NAME_None, nullptr, EPinContainerType::None, /*bInIsReference*/ false, FEdGraphTerminalType());
	for (const FName PropertyName : { ClassAccessedName, PartialAccessedName })
	{
		FGraphNodeCreator<UK2Node_VariableGet> GetCreator(*Graph);
		UK2Node_VariableGet* Get = GetCreator.CreateNode();
		Get->VariableReference.SetSelfMember(PropertyName);
		GetCreator.Finalize();

		UEdGraphPin* Value = Get->GetValuePin();
		UEdGraphPin* Output = Result->CreateUserDefinedPin(FName(*(TEXT("Out") + PropertyName.ToString())), IntType, EGPD_Input);
		if (!Value || !Output)
		{
			AddError(FString::Printf(TEXT("The get node of %s doesn't have its pin"), *PropertyName.ToString()));
			return false;
		}
		Value->MakeLinkTo(Output);
	}

	FKismetEditorUtilities::CompileBlueprint(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection);
	TestEqual(TEXT("The Blueprint compiles"), Blueprint->Status.GetValue(), BS_UpToDate);

	UPartialBlueprintAccessorTestOwner* Object = NewObject<UPartialBlueprintAccessorTestOwner>(Package, Blueprint->GeneratedClass);
	UFunction* Function = Object->FindFunction(FunctionName);
	if (!Function)
	{
		AddError(TEXT("The compiled Blueprint doesn't have the function"));
		return false;
	}

	struct
	{
		int32 ClassAccessed = 0;
		int32 PartialAccessed = 0;
	} Results;
	if (!TestEqual(TEXT("The size of the function's parameters"), static_cast<int32>(Function->ParmsSize), static_cast<int32>(sizeof(Results))))
	{
		return false;
	}
	Object->ProcessEvent(Function, &Results);

	const FPartialBlueprintAccessorTestData& Data = Object->GetPartial<FPartialBlueprintAccessorTestData>();
	TestEqual(TEXT("The set node calls the setter of the class"), Data.NumSetterCalls, 1);
	TestEqual(TEXT("The set node sets the property of the partial"), Data.ClassAccessedValue, 42);
	TestEqual(TEXT("The get node calls the getter of the class"), Results.ClassAccessed, 42 + FPartialBlueprintAccessorTestData::GetterOffset);
	TestEqual(TEXT("The get node calls the getter of the partial"), Results.PartialAccessed, 7 + FPartialBlueprintAccessorTestData::GetterOffset);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
