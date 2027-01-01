// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionBuildData.h"

#include "MaterialAsyncCacheTracker.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "Materials/MaterialParameters.h"

#if WITH_EDITOR
TConstArrayView<TObjectPtr<UMaterialExpressionComment>> FMaterialFunctionBuildData::GetEditorComments() const
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection.EditorComments;
}

const FMaterialExpressionCollection& FMaterialFunctionBuildData::GetExpressionCollection() const
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection;
}

FMaterialExpressionCollection& FMaterialFunctionBuildData::GetExpressionCollection()
{
	return GetOwner().GetEditorOnlyData()->ExpressionCollection;
}

void FMaterialFunctionBuildData::AssignExpressionCollection(const FMaterialExpressionCollection& InCollection)
{
	GetOwner().GetEditorOnlyData()->ExpressionCollection = InCollection;
}

void FMaterialFunctionBuildData::UpdateDependentFunctionCandidates()
{
	TArray<TObjectPtr<UMaterialExpressionMaterialFunctionCall>>& Candidates = GetOwner().GetPartial<FMaterialFunctionDependentsBuildData>().DependentFunctionExpressionCandidates;
	Candidates.Reset();
	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		if (UMaterialExpressionMaterialFunctionCall* MaterialFunctionExpression = Cast<UMaterialExpressionMaterialFunctionCall>(CurrentExpression))
		{
			Candidates.Add(MaterialFunctionExpression);
		}
	}
}

bool FMaterialFunctionBuildData::SetParameterValueEditorOnly(const FName& ParameterName, const FMaterialParameterMetadata& Meta)
{
	// The expressions written below are read by the pending caches of the materials that use their function, so the
	// owner and the functions it calls are cancelled before their expressions are written.
	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	Tracker.CancelForEdit(GetOwner());

	bool bResult = false;
	for (UMaterialExpression* Expression : GetOwner().GetExpressions())
	{
		if (Expression->SetParameterValue(ParameterName, Meta))
		{
			bResult = true;
		}
		else if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			if (FunctionCall->MaterialFunction)
			{
				TArray<UMaterialFunctionInterface*> Functions;
				Functions.Add(FunctionCall->MaterialFunction);
				UE::MaterialBuild::GetDependentFunctions(*FunctionCall->MaterialFunction, Functions);

				// All of them before the first write: a function instance holds the expressions of its base function, which
				// comes after it in the list.
				for (UMaterialFunctionInterface* Function : Functions)
				{
					Tracker.CancelForEdit(*Function);
				}

				for (UMaterialFunctionInterface* Function : Functions)
				{
					for (const TObjectPtr<UMaterialExpression>& FunctionExpression : Function->GetExpressions())
					{
						if (FunctionExpression->SetParameterValue(ParameterName, Meta))
						{
							bResult = true;
						}
					}
				}
			}
		}
	}
	return bResult;
}
#endif // WITH_EDITOR
