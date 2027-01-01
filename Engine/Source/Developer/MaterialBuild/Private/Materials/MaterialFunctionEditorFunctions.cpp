// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionEditorFunctions.h"

#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/MaterialFunctionMaterialLayerBlend.h"
#include "RenderAssetsLogs.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UObjectAnnotation.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionEditorFunctions)

#if WITH_EDITOR

// Load fixups that a function's archive versions call for, recorded in SerializeEditor and applied in PostLoadEditorOnly.
static FUObjectAnnotationSparseBool GMaterialFunctionsThatNeedExpressionsFlipped;
static FUObjectAnnotationSparseBool GMaterialFunctionsThatNeedCoordinateCheck;
static FUObjectAnnotationSparseBool GMaterialFunctionsThatNeedCommentFix;
static FUObjectAnnotationSparseBool GMaterialFunctionsThatNeedSamplerFixup;
static FUObjectAnnotationSparseBool GMaterialFunctionsThatNeedFeatureLevelSM6Fix;

void FMaterialFunctionEditorFunctions::SerializeEditor(FArchive& Ar)
{
	UMaterialFunction& Function = GetOwner();
	if (Ar.UEVer() < VER_UE4_FLIP_MATERIAL_COORDS)
	{
		GMaterialFunctionsThatNeedExpressionsFlipped.Set(&Function);
	}
	else if (Ar.UEVer() < VER_UE4_FIX_MATERIAL_COORDS)
	{
		GMaterialFunctionsThatNeedCoordinateCheck.Set(&Function);
	}
	else if (Ar.UEVer() < VER_UE4_FIX_MATERIAL_COMMENTS)
	{
		GMaterialFunctionsThatNeedCommentFix.Set(&Function);
	}

	if (Ar.UEVer() < VER_UE4_ADD_LINEAR_COLOR_SAMPLER)
	{
		GMaterialFunctionsThatNeedSamplerFixup.Set(&Function);
	}

	if (Ar.IsLoading() && Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) < FUE5MainStreamObjectVersion::MaterialFeatureLevelNodeFixForSM6)
	{
		GMaterialFunctionsThatNeedFeatureLevelSM6Fix.Set(&Function);
	}
}

void FMaterialFunctionEditorFunctions::PreSaveEditorOnly()
{
	UMaterialFunction& Function = GetOwner();
	if (Function.GetPartial<FMaterialFunctionDependentsBuildData>().DependentFunctionExpressionCandidates.Remove(nullptr))
	{
		UE_LOGF(LogMaterial, Warning, "Material Function %ls contained some null dependent function expression calls. "
			"Please close and reopen this Material Function and verify it is still valid.",
			*Function.GetFullName());
	}
}

void FMaterialFunctionEditorFunctions::PostLoadEditorOnly()
{
	UMaterialFunction& Function = GetOwner();
	UMaterialFunctionEditorOnlyData* EditorOnly = Function.GetEditorOnlyData();
	FMaterialFunctionLegacyBuildData& LegacyData = Function.GetPartial<FMaterialFunctionLegacyBuildData>();

	if (EditorOnly && LegacyData.FunctionExpressions_DEPRECATED.Num() > 0)
	{
		ensure(EditorOnly->ExpressionCollection.Expressions.Num() == 0);
		EditorOnly->ExpressionCollection.Expressions = MoveTemp(LegacyData.FunctionExpressions_DEPRECATED);
	}

	if (EditorOnly && LegacyData.FunctionEditorComments_DEPRECATED.Num() > 0)
	{
		ensure(EditorOnly->ExpressionCollection.EditorComments.Num() == 0);
		EditorOnly->ExpressionCollection.EditorComments = MoveTemp(LegacyData.FunctionEditorComments_DEPRECATED);
	}

	if (EditorOnly)
	{
		for (UMaterialExpression* Expression : EditorOnly->ExpressionCollection.Expressions)
		{
			// Expressions whose type was removed can be nullptr
			if (Expression)
			{
				Expression->ConditionalPostLoad();
			}
		}
	}

	if (!EditorOnly || (Function.GetPackage()->HasAnyFlags(EObjectFlags::RF_WasLoaded) && !EditorOnly->HasAnyFlags(EObjectFlags::RF_WasLoaded)))
	{
		UE_LOGF(LogMaterial, Error, "Material function '%ls' was loaded, but it is missing editor-only data. Materials calling this function will not translate correctly.", *Function.GetFullName());
	}

	FMaterialFunctionBuildData& BuildData = Function.GetPartial<FMaterialFunctionBuildData>();

	// Recomputed on every load, not only when unset: an output can pass on the type of a called function, which may have
	// changed since this function was saved.
	UpdateInputOutputTypes();
	BuildData.UpdateDependentFunctionCandidates();

	BuildData.bAllExpressionsLoadedCorrectly = true;

	if (EditorOnly)
	{
		// Go over all expressions in the collection and invalidate the function if a null expression is found. Then
		// remove the null expression from the array. This runs in every process that loads editor-only data, such as a
		// cook without Engine, like the material path does, so a dropped expression is never silent.
		int32 NumDropped = 0;
		for (int32 Index = 0; Index < EditorOnly->ExpressionCollection.Expressions.Num();)
		{
			if (EditorOnly->ExpressionCollection.Expressions[Index].Get())
			{
				++Index;
				continue;
			}

			// Mark this function as invalid. This will cause the material containing an active call to it to fail translation.
			BuildData.bAllExpressionsLoadedCorrectly = false;

			EditorOnly->ExpressionCollection.Expressions.RemoveAt(Index);
			++NumDropped;
		}

		if (!BuildData.bAllExpressionsLoadedCorrectly)
		{
			UE::MaterialBuild::LogDroppedMaterialExpressions(&Function, NumDropped);

			// Dirty this function by deterministically changing its StateId.
			static constexpr FGuid NotAllExpressionsLoadedCorrectlyToken(TEXT("6B9D300E-ED9D-4E4A-A141-05DE059B5704"));
			Function.StateId.A ^= NotAllExpressionsLoadedCorrectlyToken.A;
			Function.StateId.B ^= NotAllExpressionsLoadedCorrectlyToken.B;
			Function.StateId.C ^= NotAllExpressionsLoadedCorrectlyToken.C;
			Function.StateId.D ^= NotAllExpressionsLoadedCorrectlyToken.D;

			UE_LOGF(LogMaterial, Log, "Some expression in Material Function %ls failed to load correctly. "
				"This will cause any material using this MF to fail translation. "
				"Please check open affected Material Function, make sure its expression graph is valid and resave it. "
				"Material Function's GUID was changed to %ls.", *Function.GetFullName(), *Function.StateId.ToString());
		}
	}

	if (GMaterialFunctionsThatNeedExpressionsFlipped.Get(&Function))
	{
		GMaterialFunctionsThatNeedExpressionsFlipped.Clear(&Function);
		if (EditorOnly)
		{
			UE::MaterialBuild::FlipExpressionPositions(EditorOnly->ExpressionCollection.Expressions, EditorOnly->ExpressionCollection.EditorComments, true);
		}
	}
	else if (GMaterialFunctionsThatNeedCoordinateCheck.Get(&Function))
	{
		GMaterialFunctionsThatNeedCoordinateCheck.Clear(&Function);
		if (EditorOnly)
		{
			if (HasFlippedCoordinates())
			{
				UE::MaterialBuild::FlipExpressionPositions(EditorOnly->ExpressionCollection.Expressions, EditorOnly->ExpressionCollection.EditorComments, false);
			}
			UE::MaterialBuild::FixCommentPositions(EditorOnly->ExpressionCollection.EditorComments);
		}
	}
	else if (GMaterialFunctionsThatNeedCommentFix.Get(&Function))
	{
		GMaterialFunctionsThatNeedCommentFix.Clear(&Function);
		if (EditorOnly)
		{
			UE::MaterialBuild::FixCommentPositions(EditorOnly->ExpressionCollection.EditorComments);
		}
	}

	if (GMaterialFunctionsThatNeedFeatureLevelSM6Fix.Get(&Function))
	{
		GMaterialFunctionsThatNeedFeatureLevelSM6Fix.Clear(&Function);
		if (EditorOnly)
		{
			UE::MaterialBuild::GetEngineHost().FixFeatureLevelNodesForSM6(EditorOnly->ExpressionCollection.Expressions);
		}
	}

	if (GMaterialFunctionsThatNeedSamplerFixup.Get(&Function))
	{
		GMaterialFunctionsThatNeedSamplerFixup.Clear(&Function);
		if (EditorOnly)
		{
			for (UMaterialExpression* Expression : EditorOnly->ExpressionCollection.Expressions)
			{
				if (UMaterialExpressionTextureBase* TextureExpression = Cast<UMaterialExpressionTextureBase>(Expression))
				{
					TextureExpression->FixLegacySamplerType();
				}
			}
		}
	}
}

void FMaterialFunctionEditorFunctions::PostLoadLegacyBlendInputs()
{
	UMaterialFunctionMaterialLayerBlend* Blend = Cast<UMaterialFunctionMaterialLayerBlend>(&GetOwner());
	if (!Blend || Blend->GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::MaterialFunctionBlendTopBottomInputEnum)
	{
		return;
	}

	// Legacy blends named their two material attributes inputs. Give those inputs the role that says which layer each blends.
	bool bTopAssigned = false;
	bool bBottomAssigned = false;
	for (UMaterialExpression* Expression : Blend->GetPartial<FMaterialFunctionBuildData>().GetExpressionCollection().Expressions)
	{
		UMaterialExpressionFunctionInput* InputNode = Cast<UMaterialExpressionFunctionInput>(Expression);
		if (!InputNode || InputNode->InputType != FunctionInput_MaterialAttributes)
		{
			continue;
		}

		if (!bTopAssigned && InputNode->InputName == TopMaterialBlendInputName)
		{
			InputNode->BlendInputRelevance = EBlendInputRelevance::Top;
			bTopAssigned = true;
		}
		if (!bBottomAssigned && InputNode->InputName == BottomMaterialBlendInputName)
		{
			InputNode->BlendInputRelevance = EBlendInputRelevance::Bottom;
			bBottomAssigned = true;
		}

		// Legacy blends have only these two inputs
		if (bTopAssigned && bBottomAssigned)
		{
			break;
		}
	}

	if (!bTopAssigned || !bBottomAssigned)
	{
		UE_LOGF(LogMaterial, Warning, "Legacy Material Layer Blend Function \"%ls\" has renamed Top and Bottom input nodes. Please manually set Layer Input Role (BlendInputRelevance) on these nodes to Blend Top and Blend Bottom.", *Blend->GetFullName());
	}
}

void FMaterialFunctionEditorFunctions::UpdateInputOutputTypes()
{
	UMaterialFunction& Function = GetOwner();
	Function.CombinedInputTypes = {};
	Function.CombinedOutputTypes = {};

	for (UMaterialExpression* CurrentExpression : Function.GetExpressions())
	{
		if (UMaterialExpressionFunctionInput* InputExpression = Cast<UMaterialExpressionFunctionInput>(CurrentExpression))
		{
			Function.CombinedInputTypes |= InputExpression->GetInputValueType(0);
		}
		else if (UMaterialExpressionFunctionOutput* OutputExpression = Cast<UMaterialExpressionFunctionOutput>(CurrentExpression))
		{
			Function.CombinedOutputTypes |= OutputExpression->GetOutputValueType(0);
		}
	}
}

void FMaterialFunctionEditorFunctions::UpdateDependentFunctionCandidates()
{
	GetOwner().GetPartial<FMaterialFunctionBuildData>().UpdateDependentFunctionCandidates();
}

void FMaterialFunctionEditorFunctions::UpdateFromFunctionResource()
{
	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		if (UMaterialExpressionMaterialFunctionCall* MaterialFunctionExpression = Cast<UMaterialExpressionMaterialFunctionCall>(CurrentExpression))
		{
			MaterialFunctionExpression->UpdateFromFunctionResource();
		}
	}
}

void FMaterialFunctionEditorFunctions::RefreshCallNodesForCook()
{
	for (UMaterialExpression* Expression : GetOwner().GetExpressions())
	{
		if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			FunctionCall->UpdateFromFunctionResource(/*bRecreateAndLinkNode*/ false, /*bUpdateCalledFunction*/ false);
		}
	}
}

void FMaterialFunctionEditorFunctions::GetInputsAndOutputs(TArray<FFunctionExpressionInput>& OutInputs, TArray<FFunctionExpressionOutput>& OutOutputs) const
{
	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		if (UMaterialExpressionFunctionInput* InputExpression = Cast<UMaterialExpressionFunctionInput>(CurrentExpression))
		{
			FFunctionExpressionInput& NewInput = OutInputs.AddDefaulted_GetRef();
			NewInput.ExpressionInput = InputExpression;
			NewInput.ExpressionInputId = InputExpression->Id;
			NewInput.Input.InputName = InputExpression->InputName;
			NewInput.Input.OutputIndex = INDEX_NONE;
		}
		else if (UMaterialExpressionFunctionOutput* OutputExpression = Cast<UMaterialExpressionFunctionOutput>(CurrentExpression))
		{
			FFunctionExpressionOutput& NewOutput = OutOutputs.AddDefaulted_GetRef();
			NewOutput.ExpressionOutput = OutputExpression;
			NewOutput.ExpressionOutputId = OutputExpression->Id;
			NewOutput.Output.OutputName = OutputExpression->OutputName;
		}
	}

	OutInputs.Sort([](const FFunctionExpressionInput& A, const FFunctionExpressionInput& B)
	{
		return A.ExpressionInput->SortPriority < B.ExpressionInput->SortPriority;
	});
	OutOutputs.Sort([](const FFunctionExpressionOutput& A, const FFunctionExpressionOutput& B)
	{
		return A.ExpressionOutput->SortPriority < B.ExpressionOutput->SortPriority;
	});
}

void FMaterialFunctionEditorFunctions::LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs)
{
	// Hook each input expression up to the expression the call connects to that input in the material being compiled
	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		UMaterialExpressionFunctionInput* InputExpression = Cast<UMaterialExpressionFunctionInput>(CurrentExpression);
		if (!InputExpression)
		{
			continue;
		}

		// Initialize for this function call
		FExpressionInput* CurrentPreview = InputExpression->AddNewEffectivePreviewDuringCompile(InputExpression->Preview);

		const FFunctionExpressionInput* MatchingCallerInput = CallerInputs.FindByPredicate([InputExpression](const FFunctionExpressionInput& CallerInput)
		{
			return CallerInput.ExpressionInput == InputExpression;
		});
		const FExpressionInput* MatchingInput = MatchingCallerInput ? &MatchingCallerInput->Input : nullptr;

		// Only change the connection if the call connects the input, or else the input uses what its Preview connects
		if (CurrentPreview && MatchingInput && (MatchingInput->Expression || !InputExpression->bUsePreviewValueAsDefault))
		{
			CurrentPreview->Expression = MatchingInput->Expression;
			CurrentPreview->OutputIndex = MatchingInput->OutputIndex;
			CurrentPreview->Mask = MatchingInput->Mask;
			CurrentPreview->MaskR = MatchingInput->MaskR;
			CurrentPreview->MaskG = MatchingInput->MaskG;
			CurrentPreview->MaskB = MatchingInput->MaskB;
			CurrentPreview->MaskA = MatchingInput->MaskA;
		}
	}
}

void FMaterialFunctionEditorFunctions::UnlinkFromCaller()
{
	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		if (UMaterialExpressionFunctionInput* InputExpression = Cast<UMaterialExpressionFunctionInput>(CurrentExpression))
		{
			InputExpression->RemoveLastEffectivePreviewDuringCompile();
		}
	}
}

bool FMaterialFunctionEditorFunctions::IsDependent(UMaterialFunctionInterface* OtherFunction)
{
	if (!OtherFunction)
	{
		return false;
	}

	UMaterialFunction& Function = GetOwner();
	UMaterialFunction* AsFunction = Cast<UMaterialFunction>(OtherFunction);
	const bool bIsChild = AsFunction && AsFunction->GetPartial<FMaterialFunctionBuildData>().ParentFunction == &Function;
	if (OtherFunction == &Function || bIsChild)
	{
		return true;
	}

	// The flag marks the functions on the current call path, so a cycle counts as a dependency instead of recursing forever
	Function.SetReentrantFlag(true);

	bool bIsDependent = false;
	for (UMaterialExpression* CurrentExpression : Function.GetExpressions())
	{
		UMaterialExpressionMaterialFunctionCall* MaterialFunctionExpression = Cast<UMaterialExpressionMaterialFunctionCall>(CurrentExpression);
		if (MaterialFunctionExpression && MaterialFunctionExpression->MaterialFunction)
		{
			bIsDependent = bIsDependent
				|| MaterialFunctionExpression->MaterialFunction->GetReentrantFlag()
				|| MaterialFunctionExpression->MaterialFunction->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().IsDependent(OtherFunction);
		}
	}

	Function.SetReentrantFlag(false);

	return bIsDependent;
}

bool FMaterialFunctionEditorFunctions::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	// The candidates are collected in PostLoad
	if (!ensure(!GetOwner().HasAnyFlags(RF_NeedPostLoad)))
	{
		return false;
	}

	for (UMaterialExpressionMaterialFunctionCall* MaterialFunctionExpression : GetOwner().GetPartial<FMaterialFunctionDependentsBuildData>().DependentFunctionExpressionCandidates)
	{
		if (!MaterialFunctionExpression->IterateDependentFunctions(Predicate))
		{
			return false;
		}
	}
	return true;
}

bool FMaterialFunctionEditorFunctions::HasFlippedCoordinates() const
{
	uint32 ReversedInputCount = 0;
	uint32 StandardInputCount = 0;

	for (UMaterialExpression* CurrentExpression : GetOwner().GetExpressions())
	{
		UMaterialExpressionFunctionOutput* FunctionOutput = Cast<UMaterialExpressionFunctionOutput>(CurrentExpression);
		if (FunctionOutput && FunctionOutput->A.Expression)
		{
			if (FunctionOutput->A.Expression->MaterialExpressionEditorX > FunctionOutput->MaterialExpressionEditorX)
			{
				++ReversedInputCount;
			}
			else
			{
				++StandardInputCount;
			}
		}
	}

	// Can't be sure coords are flipped if most are set out correctly
	return ReversedInputCount > StandardInputCount;
}

#endif // WITH_EDITOR
