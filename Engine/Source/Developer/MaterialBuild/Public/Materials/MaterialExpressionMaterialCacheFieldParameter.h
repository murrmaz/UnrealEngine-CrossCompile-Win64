// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Misc/Guid.h"
#include "UObject/ObjectMacros.h"
#include "MaterialValueType.h"
#include "Materials/MaterialParameters.h"
#if WITH_EDITOR
#include "Materials/MaterialExpression.h"
#endif // WITH_EDITOR
#include "MaterialExpressionMaterialCacheFieldParameter.generated.h"

#if WITH_EDITOR
UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Material Cache Field Parameter", Experimental, Partial, ScriptPackage=Engine)
class UMaterialExpressionMaterialCacheFieldParameter : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	virtual void Build(FMaterialEmitter& Em) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;

	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override { return MCT_MaterialCacheField; }

	virtual bool HasAParameterName() const override { return true; }
	virtual FName GetParameterName() const override { return ParameterName; }
	virtual void SetParameterName(const FName& Name) override { ParameterName = Name; }
	virtual FGuid& GetParameterExpressionId() override { return ExpressionGUID; }

	virtual FString GetEditableName() const override;
	virtual void SetEditableName(const FString& NewName) override;
	virtual void ValidateParameterName(const bool bAllowDuplicateName) override;

	virtual bool GetParameterValue(FMaterialParameterMetadata& OutMeta) const override
	{
		OutMeta.Value          = Field;
		OutMeta.ExpressionGuid = ExpressionGUID;
		OutMeta.Group          = Group;
		OutMeta.SortPriority   = SortPriority;

		return true;
	}

	virtual bool SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags) override
	{
		if (Meta.Value.Type == EMaterialParameterType::MaterialCacheField)
		{
			ParameterName = Name;

			if (Meta.Value.MaterialCacheField != nullptr)
			{
				Field = Meta.Value.MaterialCacheField;
			}

			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
			{
				Group        = Meta.Group;
				SortPriority = Meta.SortPriority;
			}

			return true;
		}

		return false;
	}

	/** Field used when no material instance supplies one */
	UPROPERTY(EditAnywhere, Category = MaterialCacheFieldParameter, meta = (DisplayName = "Field"))
	TObjectPtr<class UMaterialCacheField> Field;

	/** The name of the parameter that whoever owns the geometry assigns */
	UPROPERTY(EditAnywhere, Category = MaterialCacheFieldParameter)
	FName ParameterName;

	/** GUID that should be unique within the material, used for parameter renaming */
	UPROPERTY()
	FGuid ExpressionGUID;

	/** The name of the parameter Group to display in MaterialInstance Editor */
	UPROPERTY(EditAnywhere, Category = MaterialCacheFieldParameter)
	FName Group;

	/** Controls where this parameter is displayed in a material instance parameter list */
	UPROPERTY(EditAnywhere, Category = MaterialCacheFieldParameter)
	int32 SortPriority = 32;
};
#endif // WITH_EDITOR
