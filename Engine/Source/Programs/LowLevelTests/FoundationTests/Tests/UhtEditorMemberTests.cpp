// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TestHarness.h"
#include "UhtEditorMemberTestTypes.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"

TEST_CASE("UHT EditorMembersLeftOutWithoutEditor", "[CoreUObject][UHT]")
{
	const UClass* Class = UUhtEditorMemberTestObject::StaticClass();
	CHECK(Class->FindPropertyByName(TEXT("Value")) != nullptr);
	CHECK((Class->FindPropertyByName(TEXT("EditorOnlyValue")) != nullptr) == static_cast<bool>(WITH_EDITORONLY_DATA));
	CHECK(Class->FindFunctionByName(TEXT("GetValue")) != nullptr);
	CHECK(Class->FindFunctionByName(TEXT("EditorFunctionLeftOut")) == nullptr);
}
