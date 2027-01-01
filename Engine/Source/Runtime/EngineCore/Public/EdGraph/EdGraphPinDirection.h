// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// This directory is also compiled into programs that do not link EngineCore. It may include only Core and CoreUObject.

#pragma once

#include "UObject/ObjectMacros.h"
#include "EdGraphPinDirection.generated.h"

/** Enum used to define which way data flows into or out of a graph pin. */
UENUM(ScriptPackage=Engine)
enum EEdGraphPinDirection : int
{
	EGPD_Input,
	EGPD_Output,
	EGPD_MAX,
};
