// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Tests/UhtEditorMemberTestTypes.h"

#include "Misc/AutomationTest.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Editor-only members are registered in the editor. Game targets build without the types these members use, and still have
 * the other members.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUhtEditorMemberTest, "System.Engine.UHT.EditorMember", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FUhtEditorMemberTest::RunTest(const FString& Parameters)
{
	const UScriptStruct* Struct = FUhtEditorMemberTestStruct::StaticStruct();
	TestNotNull(TEXT("Struct property before the editor-only one"), Struct->FindPropertyByName(TEXT("Value")));
	TestNotNull(TEXT("Struct property after the editor-only one"), Struct->FindPropertyByName(TEXT("ValueAfter")));
	TestEqual(TEXT("Editor-only struct property"), Struct->FindPropertyByName(TEXT("EditorOnlyStruct")) != nullptr, static_cast<bool>(WITH_EDITORONLY_DATA));

	const UClass* Class = UUhtEditorMemberTestObject::StaticClass();
	TestNotNull(TEXT("Class property before the editor-only one"), Class->FindPropertyByName(TEXT("Value")));
	TestNotNull(TEXT("Class property after the editor-only one"), Class->FindPropertyByName(TEXT("Struct")));
	TestEqual(TEXT("Editor-only class property"), Class->FindPropertyByName(TEXT("EditorOnlyStructs")) != nullptr, static_cast<bool>(WITH_EDITORONLY_DATA));
	TestTrue(TEXT("Class whose only config property is editor only is a config class"), Class->HasAnyClassFlags(CLASS_Config));

	TestNotNull(TEXT("Partial property"), Class->FindPropertyByName(TEXT("PartialValue")));
	TestEqual(TEXT("Editor-only partial property"), Class->FindPropertyByName(TEXT("PartialEditorOnlyStruct")) != nullptr, static_cast<bool>(WITH_EDITORONLY_DATA));
	TestEqual(TEXT("Property of an editor-only partial"), Class->FindPropertyByName(TEXT("EditorOnlyPartialStruct")) != nullptr, static_cast<bool>(WITH_EDITORONLY_DATA));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
