// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Blueprint/UserWidget.h"
#include "Components/InputComponent.h"
#include "InputCoreTypes.h"

#include "UMGScannerTestWidgets.generated.h"

/** UUserWidget is abstract, so the spec needs a concrete one. */
UCLASS(Hidden)
class UUMGScannerTestWidget : public UUserWidget
{
	GENERATED_BODY()

public:
	/** Listens for Listened as the ListenForInputAction node does, and for Bound as a Blueprint input action event does. Needs an owning player. */
	void ListenForActions(const FName Listened, const FName Bound)
	{
		ListenForInputAction(Listened, IE_Pressed, true, FOnInputAction());
		FInputActionBinding Binding(Bound, IE_Pressed);
		Binding.ActionDelegate.BindDelegate(this, GET_FUNCTION_NAME_CHECKED(UUMGScannerTestWidget, HandleInputAction));
		InputComponent->AddActionBinding(MoveTemp(Binding));
	}

	void StopProcessingActions()
	{
		UnregisterInputComponent();
	}

	UFUNCTION()
	void HandleInputAction(FKey Key)
	{
	}
};

/** A subclass with no contributor of its own, for the spec's contributor lookup. */
UCLASS(Hidden)
class UUMGScannerTestSubWidget : public UUMGScannerTestWidget
{
	GENERATED_BODY()
};

/** Listens on a button's delegates, which need a UFUNCTION to bind. */
UCLASS(Hidden)
class UUMGScannerTestListener : public UObject
{
	GENERATED_BODY()

public:
	UFUNCTION()
	void HandleClicked()
	{
	}

	UFUNCTION()
	void HandleHovered()
	{
	}

	/** A text binding that counts its calls. */
	UFUNCTION()
	FText ReadText()
	{
		++TextReads;
		return INVTEXT("Bound");
	}

	int32 TextReads = 0;
};
