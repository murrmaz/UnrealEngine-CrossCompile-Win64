// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/ObjectMacros.h"
#include "UObject/ObjectPtr.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR

#include "MaterialExpressionDynamicLayers.generated.h"

#if WITH_EDITOR

class UMaterialAggregate;
namespace UE::MaterialLayers { struct FLayerSignature; }

/**
 * Runs the layers a material instance stacks at runtime over a value, a MaterialAttributes one or one of
 * the aggregate PayloadAggregate.
 *
 * The layers come from the material layer palette of the material instance (FMaterialLayerPalette): the material holds the
 * code of every layer and blend of the palette, and each slot of the stack selects one of them. Without a palette, or
 * where the shader platform cannot run one, the output is the input unchanged. A material has at most one such node.
 *
 * Each layer of the stack is bounded by the loop iteration budget on its own, so the cost of the node is bounded by the
 * number of slots times that budget.
 */
UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, ScriptPackage = Engine, meta = (NewMaterialTranslator, DevelopmentStatus = "Experimental"))
class UMaterialExpressionDynamicLayers : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	/** The aggregate the layers are stacked over, MaterialAttributes when not set. Every layer and blend of the palette takes and returns it. */
	UPROPERTY(EditAnywhere, Category = DynamicLayers)
	TObjectPtr<UMaterialAggregate> PayloadAggregate;

	/** Optional aggregate every layer and blend can read and none can change. */
	UPROPERTY(EditAnywhere, Category = DynamicLayers)
	TObjectPtr<UMaterialAggregate> ReadOnlyAggregate;

	/** The value the layers are stacked over, of PayloadAggregate. */
	UPROPERTY(meta = (RequiredInput = "false"))
	FExpressionInput Input;

	/** The read-only value, a pin only when ReadOnlyAggregate is set. */
	UPROPERTY(meta = (RequiredInput = "false"))
	FExpressionInput ReadOnly;

	/** Returns what the node passes to its layers and blends: the payload aggregate and the read-only aggregate. */
	UE::MaterialLayers::FLayerSignature GetSignature() const;

	//~ Begin UObject Interface
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	//~ End UObject Interface

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual int32 Compile(class FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual FExpressionInput* GetInput(int32 InputIndex) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual void GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual bool IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};

#endif // WITH_EDITOR
