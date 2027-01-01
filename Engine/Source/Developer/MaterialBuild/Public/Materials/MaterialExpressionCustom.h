// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.


#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#include "MaterialValueType.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif
#include "MaterialExpressionCustom.generated.h"

#define UE_API MATERIALBUILD_API

struct FPropertyChangedEvent;

UENUM(ScriptPackage=Engine)
enum ECustomMaterialOutputType : int
{
	CMOT_Float1,
	CMOT_Float2,
	CMOT_Float3,
	CMOT_Float4,
	CMOT_MaterialAttributes,
	CMOT_MAX,
};

#if WITH_EDITOR
USTRUCT(ScriptPackage=Engine)
struct FCustomInput
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, Category=CustomInput)
	FName InputName;

	UPROPERTY()
	FExpressionInput Input;
};

USTRUCT(ScriptPackage=Engine)
struct FCustomOutput
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, Category = CustomOutput)
	FName OutputName;

	UPROPERTY(EditAnywhere, Category = CustomOutput)
	TEnumAsByte<enum ECustomMaterialOutputType> OutputType = ECustomMaterialOutputType::CMOT_Float1;
};

USTRUCT(ScriptPackage=Engine)
struct FCustomDefine
{
	GENERATED_USTRUCT_BODY()

	UPROPERTY(EditAnywhere, Category = CustomInput)
	FString DefineName;

	UPROPERTY(EditAnywhere, Category = CustomInput)
	FString DefineValue;
};

UENUM(ScriptPackage=Engine)
enum ECustomMaterialClipInstruction : int
{
	/** Search the Code string for clip() or discard at compile time to determine whether pixel discarding is possible. */
	CMCI_Search	UMETA(DisplayName="Search"),
	/** Assume this expression may discard pixels, regardless of what the Code contains. */
	CMCI_Yes	UMETA(DisplayName="Yes"),
	/** Assume this expression never discards pixels, regardless of what the Code contains. */
	CMCI_No		UMETA(DisplayName="No"),
};

UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionCustom : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom, meta=(MultiLine=true))
	FString Code;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	TEnumAsByte<enum ECustomMaterialOutputType> OutputType = ECustomMaterialOutputType::CMOT_Float1;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	FString Description;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	TArray<struct FCustomInput> Inputs;

	UPROPERTY(EditAnywhere, Category = MaterialExpressionCustom)
	TArray<struct FCustomOutput> AdditionalOutputs;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	TArray<struct FCustomDefine> AdditionalDefines;

	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	TArray<FString> IncludeFilePaths;

	/** Multiline HLSL pasted as-is before the generated custom function. Intended for small helper functions used by Code. */
	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom, meta=(MultiLine=true))
	FString Preamble;

	/** Controls whether this expression is considered to contain a clip() or discard instruction that may conditionally discard pixels. */
	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom)
	TEnumAsByte<enum ECustomMaterialClipInstruction> ContainsClipInstruction = ECustomMaterialClipInstruction::CMCI_Search;

	/**
	 * Declares that the code does nothing but compute its outputs from its inputs: no clip() or discard, no writes to
	 * buffers, textures or shader state, including through the engine functions it calls. The compiler may then reuse
	 * the result of identical calls, and run the code fewer times or earlier than the graph shows, e.g. once before a loop
	 * instead of in every iteration. Off by default: the code runs exactly where it is used. Enabling it on code that has
	 * side effects gives wrong results.
	 */
	UPROPERTY(EditAnywhere, Category=MaterialExpressionCustom, meta=(DisplayName="Pure"))
	bool bPure = false;

	UPROPERTY(VisibleAnywhere, Category=MaterialExpressionCustom)
	bool ShowCode;

	//~ Begin UObject Interface.
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API void RebuildOutputs();
	virtual void Serialize(FStructuredArchive::FRecord Record) override;
	//~ End UObject Interface.
	
	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis) override;
	virtual FText GetCreationName() const override { return FText::FromString(TEXT("Custom")); }
	UE_DEPRECATED_OVERRIDE(5.5, "Use FExpressionInputIterator instead or GetInput() directly.")
	virtual TArrayView<FExpressionInput*> GetInputsView() override;
	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override {return MCT_Unknown;}
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual bool IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	virtual void GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const override;
	//~ End UMaterialExpression Interface

	/** 
	 * Returns true if this expression may conditionally discard pixels using clip() or discard.
	 * The string search is conservative so ContainsClipInstruction lets the material author override if necessary.
	 */
	UE_API bool HasPixelDiscard() const;
};
#endif // WITH_EDITOR

#undef UE_API
