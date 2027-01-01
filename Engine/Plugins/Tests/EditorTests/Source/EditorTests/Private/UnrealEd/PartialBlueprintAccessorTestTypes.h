// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "PartialBlueprintAccessorTestTypes.generated.h"

// A class whose partial has properties with Blueprint accessors. PartialBlueprintAccessorTests.cpp compiles and runs a Blueprint of it.
UCLASS(Partial, Transient, Blueprintable)
class UPartialBlueprintAccessorTestOwner : public UObject
{
	GENERATED_BODY()

public:
	/** Accessors on the class of a property that is in the partial. */
	UFUNCTION(BlueprintGetter)
	int32 GetClassAccessedValue() const;

	UFUNCTION(BlueprintSetter)
	void SetClassAccessedValue(int32 InValue);
};

UPARTIAL(UPartialBlueprintAccessorTestOwner)
struct FPartialBlueprintAccessorTestData
{
	GENERATED_BODY()

	// What the getters add to the stored value, so that a read that goes past them gives another result
	static constexpr int32 GetterOffset = 1000;

	/** An accessor on the partial itself. */
	UFUNCTION(BlueprintGetter)
	int32 GetPartialAccessedValue() const
	{
		return PartialAccessedValue + GetterOffset;
	}

	UPROPERTY(BlueprintGetter = GetClassAccessedValue, BlueprintSetter = SetClassAccessedValue, Category = Test)
	int32 ClassAccessedValue = 0;

	UPROPERTY(BlueprintGetter = GetPartialAccessedValue, Category = Test)
	int32 PartialAccessedValue = 7;

	int32 NumSetterCalls = 0;
};
