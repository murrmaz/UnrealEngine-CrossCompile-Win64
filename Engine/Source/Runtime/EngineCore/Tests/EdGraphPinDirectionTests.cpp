// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "EdGraph/EdGraphPinDirection.h"
#include "TestHarness.h"
#include "UObject/Class.h"

// Saved graphs and materials store a pin direction by the path of the enum and the name of the value.
// This executable links EngineCore without Engine.
TEST_CASE("EngineCore::EdGraphPinDirection::The enum keeps its Engine script path and value names", "[EngineCore][EdGraphPinDirection]")
{
	const UEnum* Enum = StaticEnum<EEdGraphPinDirection>();
	REQUIRE(Enum);
	CHECK(Enum->GetPathName() == TEXT("/Script/Engine.EEdGraphPinDirection"));
	CHECK(Enum->GetValueByNameString(TEXT("EGPD_Input")) == 0);
	CHECK(Enum->GetValueByNameString(TEXT("EGPD_Output")) == 1);
}

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION
