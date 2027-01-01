// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"

#include "UhtEditorMemberTestTypes.generated.h"

// FoundationTests has no editor, and editor-only data in some configurations only. The type that the WITH_EDITOR delegate and
// function use is declared in no module of the target, so UHT has to leave both out. The configurations share their
// generated code, so the editor-only property has to be in it for those that have the data.
#if WITH_EDITOR
DECLARE_DYNAMIC_DELEGATE_OneParam(FUhtEditorDelegateLeftOut, FUhtTestStructOutsideTheTarget, Struct);
#endif

UCLASS()
class UUhtEditorMemberTestObject : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY()
	int32 Value = 0;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	int32 EditorOnlyValue = 0;
#endif

	UFUNCTION()
	int32 GetValue() const
	{
		return Value;
	}

#if WITH_EDITOR
	UFUNCTION()
	void EditorFunctionLeftOut(FUhtTestStructOutsideTheTarget Struct);
#endif
};
