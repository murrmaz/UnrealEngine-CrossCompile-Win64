// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/**
 *
 *	A material expression that routes particle emitter parameters to the
 *	material.
 */

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionDynamicParameter.generated.h"

#define UE_API MATERIALBUILD_API

struct FPropertyChangedEvent;

#if WITH_EDITOR
UCLASS(collapsecategories, hidecategories=Object, MinimalAPI, Partial, ScriptPackage=Engine)
class UMaterialExpressionDynamicParameter : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	/** 
	 *	The names of the parameters.
	 *	These will show up in Cascade when editing a particle system
	 *	that uses the material it is in...
	 */
	UPROPERTY(EditAnywhere, editfixedsize, Category=MaterialExpressionDynamicParameter)
	TArray<FString> ParamNames;

	UPROPERTY(EditAnywhere, Category = MaterialExpressionDynamicParameter, Meta = (ShowAsInputPin = "Primary"))
	FLinearColor DefaultValue = FLinearColor::White;

	/** The index of the dynamic parameter for use in tools that allow > 1 */
	UPROPERTY(EditAnywhere, Category = MaterialExpressionDynamicParameter, meta = (UIMin = 0, ClampMin = 0, UIMax = 3, ClampMax = 3, ShowAsInputPin = "Primary"))
	uint32 ParameterIndex = 0;

	//~ Begin UObject Interface
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;

	virtual void PostLoad() override;
	//~ End UObject Interface

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis) override;
	virtual TArray<FExpressionOutput>& GetOutputs() override;
	virtual bool MatchesSearchQuery(const TCHAR* SearchQuery) override;
	virtual int32 GetWidth() const override;
	virtual int32 GetLabelPadding() override { return 8; }
	virtual FText GetKeywords() const override { return FText::FromString(TEXT("dynamic")); }

	//~ End UMaterialExpression Interface

	/**
	 * Iterate through all of the expression nodes until we find another 
	 * dynamic parameter we can copy the properties from
	 */
	UE_API void UpdateDynamicParameterProperties();

	/**
	 * Copy the properties from the specified dynamic parameter
	 *
	 * @param	FromParam	The param to copy from
	 * @return	true if sucessful
	 */
	UE_API bool CopyDynamicParameterProperties(const UMaterialExpressionDynamicParameter* FromParam);
};
#endif // WITH_EDITOR

#undef UE_API
