// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"

// Where an entry is in the FCreatedHandleTable of its session. Not valid until the table gives one: no entry.
struct FCreatedIndex
{
	bool IsValid() const { return Value != 0; }

	bool operator==(const FCreatedIndex& Other) const { return Value == Other.Value; }
	bool operator!=(const FCreatedIndex& Other) const { return Value != Other.Value; }

	uint32 Value = 0;
};
