// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/IMaterialEditorOnlyDataHost.h"

#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionInterfaceEditorOnlyData.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterfaceEditorOnlyData.h"

#if WITH_EDITOR

namespace UE::Materials::Private
{

// Registers itself when MaterialBuild loads, before any module starts up, so RenderAssets reaches the editor-only data of every
// material and function.
static struct FMaterialEditorOnlyDataHost final : IMaterialEditorOnlyDataHost
{
	FMaterialEditorOnlyDataHost()
	{
		SetMaterialEditorOnlyDataHost(this);
	}

	virtual const UClass* GetEditorOnlyDataClass(const UMaterialInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialInterfaceEditorOnlyFunctions>().GetEditorOnlyDataClass();
	}

	virtual const UClass* GetEditorOnlyDataClass(const UMaterialFunctionInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialFunctionInterfaceEditorOnlyFunctions>().GetEditorOnlyDataClass();
	}

	virtual UObject* GetEditorOnlyDataObject(const UMaterialInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialInterfaceEditorOnly>().EditorOnlyData;
	}

	virtual UObject* GetEditorOnlyDataObject(const UMaterialFunctionInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialFunctionInterfaceEditorOnly>().EditorOnlyData;
	}

	virtual void SetEditorOnlyDataObject(UMaterialFunctionInterface& Owner, UObject* EditorOnlyData) override
	{
		Owner.GetPartial<FMaterialFunctionInterfaceEditorOnly>().EditorOnlyData = CastChecked<UMaterialFunctionInterfaceEditorOnlyData>(EditorOnlyData, ECastCheckedType::NullAllowed);
	}

	virtual UMaterialInterfaceEditorOnlyData* GetMaterialInterfaceEditorOnlyData(const UMaterialInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialInterfaceEditorOnly>().EditorOnlyData;
	}

	virtual UMaterialInstanceEditorOnlyData* GetMaterialInstanceEditorOnlyData(const UMaterialInstance& Owner) override
	{
		return CastChecked<UMaterialInstanceEditorOnlyData>(GetMaterialInterfaceEditorOnlyData(Owner), ECastCheckedType::NullAllowed);
	}

	virtual UMaterialEditorOnlyData* GetMaterialEditorOnlyData(const UMaterial& Owner) override
	{
		return CastChecked<UMaterialEditorOnlyData>(GetMaterialInterfaceEditorOnlyData(Owner), ECastCheckedType::NullAllowed);
	}

	virtual UMaterialFunctionInterfaceEditorOnlyData* GetMaterialFunctionInterfaceEditorOnlyData(const UMaterialFunctionInterface& Owner) override
	{
		return Owner.GetPartial<FMaterialFunctionInterfaceEditorOnly>().EditorOnlyData;
	}

	virtual UMaterialFunctionEditorOnlyData* GetMaterialFunctionEditorOnlyData(const UMaterialFunction& Owner) override
	{
		return CastChecked<UMaterialFunctionEditorOnlyData>(GetMaterialFunctionInterfaceEditorOnlyData(Owner), ECastCheckedType::NullAllowed);
	}

	virtual FStaticParameterSetEditorOnlyData* GetMaterialInstanceStaticParameters(const UMaterialInstance& Owner) override
	{
		UMaterialInstanceEditorOnlyData* EditorOnlyData = GetMaterialInstanceEditorOnlyData(Owner);
		return EditorOnlyData ? &EditorOnlyData->StaticParameters : nullptr;
	}

	virtual void SetCachedExpressionData(UMaterialInterface& Owner, const TSharedPtr<FMaterialCachedExpressionEditorOnlyData>& CachedExpressionData) override
	{
		if (UMaterialInterfaceEditorOnlyData* EditorOnlyData = GetMaterialInterfaceEditorOnlyData(Owner))
		{
			EditorOnlyData->CachedExpressionData = CachedExpressionData;
		}
	}

	virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetMaterialFunctionExpressions(const UMaterialFunctionEditorOnlyData& EditorOnlyData) override
	{
		return EditorOnlyData.ExpressionCollection.Expressions;
	}

	virtual void GatherCustomOutputExpressions(const UMaterial& Owner, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) override
	{
		Owner.GetPartial<FMaterialBuildData>().GetAllCustomOutputExpressions(OutCustomOutputs);
	}
} GMaterialEditorOnlyDataHost;

} // namespace UE::Materials::Private

#endif // WITH_EDITOR
