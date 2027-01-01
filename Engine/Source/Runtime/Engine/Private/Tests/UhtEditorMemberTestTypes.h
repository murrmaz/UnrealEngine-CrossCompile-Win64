// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#if WITH_TESTS && WITH_EDITOR
#include "Tests/UhtEditorClassTestBase.h"
#include "Tests/UhtEditorStructTestTypes.h"
#endif

#include "UhtEditorMemberTestTypes.generated.h"

#if WITH_TESTS

#if WITH_EDITOR
/** A function signature inside WITH_EDITOR may use a struct declared there */
DECLARE_DYNAMIC_DELEGATE_OneParam(FUhtEditorMemberTestDelegate, const FUhtEditorStructTestStruct&, Struct);
#endif

/**
 * Types that every target has, with editor-only members whose types are in MaterialBuild. Game targets don't have that module,
 * so UHT has to leave those members out of them. Test builds only.
 */
USTRUCT()
struct FUhtEditorMemberTestStruct
{
	GENERATED_BODY()

	UPROPERTY()
	int32 Value = 0;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FUhtEditorClassTestStruct EditorOnlyStruct;
#endif

	UPROPERTY()
	int32 ValueAfter = 0;
};

UCLASS(Partial, config=Engine)
class UUhtEditorMemberTestObject : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY()
	int32 Value = 0;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	TArray<FUhtEditorClassTestStruct> EditorOnlyStructs;

	UPROPERTY(config)
	int32 EditorOnlyConfigValue = 0;
#endif

	UPROPERTY()
	FUhtEditorMemberTestStruct Struct;
};

UPARTIAL(UUhtEditorMemberTestObject)
struct FUhtEditorMemberTestPartial
{
	GENERATED_BODY()

	UPROPERTY()
	int32 PartialValue = 0;

#if WITH_EDITORONLY_DATA
	UPROPERTY()
	FUhtEditorClassTestStruct PartialEditorOnlyStruct;
#endif
};

#if WITH_EDITORONLY_DATA
UPARTIAL(UUhtEditorMemberTestObject)
struct FUhtEditorMemberTestEditorOnlyPartial
{
	GENERATED_BODY()

	UPROPERTY()
	FUhtEditorClassTestStruct EditorOnlyPartialStruct;
};
#endif

#endif // WITH_TESTS
