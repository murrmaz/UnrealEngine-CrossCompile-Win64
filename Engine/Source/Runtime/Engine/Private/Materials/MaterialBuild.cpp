// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialBuild.cpp: Editor, graph, and cook implementation for UMaterial.
=============================================================================*/

#include "Materials/MaterialBuildData.h"

#include "Algo/Count.h"
#include "Algo/Sort.h"
#include "Algo/Transform.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Texture.h"
#include "HAL/FileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildEngineFixups.h"
#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialExpressionGraphData.h"
#if WITH_EDITOR
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionSubstrate.h"
#endif
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterfaceBuildData.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialShaderRecache.h"
#include "Materials/MaterialSharedBuild.h"
#include "Materials/MaterialSharedPrivate.h"
#include "Materials/MaterialUniformExpressions.h"
#include "MaterialShaderType.h"
#include "MaterialShared.h"
#include "Misc/FeedbackContext.h"
#include "Misc/ScopedSlowTask.h"
#include "RenderingAvailable.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "ShaderCodeLibrary.h"
#include "ShaderCompilerCore.h"
#include "String/ParseTokens.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/FortniteReleaseBranchCustomObjectVersion.h"
#include "UObject/LinkerLoad.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UObjectAnnotation.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITORONLY_DATA
#include "Materials/MaterialFunctionInterface.h"
#endif

#if WITH_EDITOR
#include "EdGraph/EdGraphNode.h"
#include "Logging/MessageLog.h"
#include "MaterialAsyncCacheTracker.h"
#include "MaterialCompiler.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialEditorEvents.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionComment.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionFeatureLevelSwitch.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionQualitySwitch.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureOutput.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionShaderStageSwitch.h"
#include "Materials/MaterialExpressionShadingPathSwitch.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialStaticSwitchBranchOverrideRegistry.h"
#include "Materials/MaterialUpdateScope.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "MIR/MIRModule.h"
#include "Misc/UObjectToken.h"
#include "ScopedTransaction.h"
#include "UObject/SavePackage.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialBuildData)

#define LOCTEXT_NAMESPACE "Material"

namespace MaterialBuildImpl
{
	// Filtered list of properties that we follow on mobile platforms.
	struct FMobileProperty
	{
		EMaterialProperty Property;
		EShaderFrequency Frequency;
	};
	static constexpr FMobileProperty GMobileRelevantMaterialProperties[] =
	{
		{ MP_WorldPositionOffset, SF_Vertex },
		{ MP_EmissiveColor, SF_Pixel },
		{ MP_BaseColor, SF_Pixel },
		{ MP_Normal, SF_Pixel },
		{ MP_OpacityMask, SF_Pixel },
	};
}

#if WITH_EDITORONLY_DATA
FMaterialBuildData& FMaterialBuildEngineData::GetBuildData()
{
	return GetOwner().GetPartial<FMaterialBuildData>();
}

const FMaterialBuildData& FMaterialBuildEngineData::GetBuildData() const
{
	return GetOwner().GetPartial<FMaterialBuildData>();
}
#endif

#if WITH_EDITOR
bool FMaterialBuildEngineData::SetParameterValueEditorOnly(const FName& ParameterName, const FMaterialParameterMetadata& Meta)
{
	bool bResult = false;
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		if (Expression && Expression->SetParameterValue(ParameterName, Meta, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
		{
			bResult = true;
		}
		else if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			if (FunctionCall->MaterialFunction)
			{
				TArray<UMaterialFunctionInterface*> Functions;
				Functions.Add(FunctionCall->MaterialFunction);
				FunctionCall->MaterialFunction->GetDependentFunctions(Functions);

				for (UMaterialFunctionInterface* Function : Functions)
				{
					for (const TObjectPtr<UMaterialExpression>& FunctionExpression : Function->GetExpressions())
					{
						if (FunctionExpression && FunctionExpression->SetParameterValue(ParameterName, Meta, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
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

bool FMaterialBuildEngineData::SetVectorParameterValueEditorOnly(FName ParameterName, FLinearColor InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetScalarParameterValueEditorOnly(FName ParameterName, float InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetTextureParameterValueEditorOnly(FName ParameterName, UTexture* InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetTextureCollectionParameterValueEditorOnly(FName ParameterName, UTextureCollection* InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetRuntimeVirtualTextureParameterValueEditorOnly(FName ParameterName, URuntimeVirtualTexture* InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetSparseVolumeTextureParameterValueEditorOnly(FName ParameterName, USparseVolumeTexture* InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetToonProfileParameterValueEditorOnly(FName ParameterName, UToonProfile* InValue)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetFontParameterValueEditorOnly(FName ParameterName, UFont* InFontValue, int32 InFontPage)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = FMaterialParameterValue(InFontValue, InFontPage);
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

bool FMaterialBuildEngineData::SetStaticSwitchParameterValueEditorOnly(FName ParameterName, bool InValue, FGuid InExpressionGuid)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = InValue;
	Meta.ExpressionGuid = InExpressionGuid;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}

EMaterialStaticSwitchBranchOverride FMaterialBuildEngineData::GetStaticSwitchBranchOverride(const UMaterialExpressionStaticBoolParameter* Expression, FName ShaderPlatform) const
{
	return Expression
		? UMaterialStaticSwitchBranchOverrideRegistry::GetOverride(GetOwner(), Expression->GetParameterName(), ShaderPlatform)
		: EMaterialStaticSwitchBranchOverride::Inherit;
}

bool FMaterialBuildEngineData::SetStaticSwitchBranchOverride(UMaterialExpressionStaticBoolParameter* Expression, FName ShaderPlatform, EMaterialStaticSwitchBranchOverride Override)
{
	if (!Expression)
	{
		return false;
	}

	UMaterialStaticSwitchBranchOverrideRegistry* Registry = Override == EMaterialStaticSwitchBranchOverride::Inherit
		? UMaterialStaticSwitchBranchOverrideRegistry::Get()
		: UMaterialStaticSwitchBranchOverrideRegistry::GetOrCreate();
	return Registry && Registry->SetOverride(GetOwner(), Expression->GetParameterName(), ShaderPlatform, Override);
}

bool FMaterialBuildEngineData::SetStaticComponentMaskParameterValueEditorOnly(FName ParameterName, bool R, bool G, bool B, bool A, FGuid InExpressionGuid)
{
	FMaterialParameterMetadata Meta;
	Meta.Value = FMaterialParameterValue(R, G, B, A);
	Meta.ExpressionGuid = InExpressionGuid;
	return SetParameterValueEditorOnly(ParameterName, Meta);
}
#endif

#if WITH_EDITOR
void BuildExpressionParametersGuidsMapRecursive(TConstArrayView<TObjectPtr<UMaterialExpression>> InMaterialExpression, TMap<FGuid, TObjectPtr<UMaterialExpression>>& OutExpressionMap)
{
	const int32 NumExpressions = InMaterialExpression.Num();
	for (int32 ExpressionIndex = 0; ExpressionIndex < NumExpressions; ++ExpressionIndex)
	{
		UMaterialExpression* ExpressionPtr = InMaterialExpression[ExpressionIndex];

		// The parameters an expression holds inside, e.g. those of a UMSL expression, map to the expression.
		TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
		if (ExpressionPtr)
		{
			ExpressionPtr->GetInnerParameters(InnerParameters);
		}
		for (const TPair<FName, FMaterialParameterMetadata>& InnerParameter : InnerParameters)
		{
			if (!OutExpressionMap.Contains(InnerParameter.Value.ExpressionGuid))
			{
				OutExpressionMap.Add(InnerParameter.Value.ExpressionGuid, TObjectPtr<UMaterialExpression>(ExpressionPtr));
			}
		}

		if (ExpressionPtr && ExpressionPtr->bIsParameterExpression)
		{
			const FGuid ExpressionGuid = ExpressionPtr->GetParameterExpressionId();
			if (!OutExpressionMap.Contains(ExpressionGuid))
			{
				OutExpressionMap.Add(ExpressionGuid, TObjectPtr<UMaterialExpression>(ExpressionPtr));
			}
		}
		else if (UMaterialFunctionInterface* MaterialFunction = UE::MaterialBuild::GetExpressionFunctionPointer(ExpressionPtr))
		{
			BuildExpressionParametersGuidsMapRecursive(MaterialFunction->GetExpressions(), OutExpressionMap);
		}
		else if (TOptional<UE::MaterialBuild::FLayersInterfaces> LayersInterfaces = UE::MaterialBuild::GetExpressionLayers(ExpressionPtr))
		{
			for (const UMaterialFunctionInterface* Layer : LayersInterfaces->Layers)
			{
				if (Layer)
				{
					BuildExpressionParametersGuidsMapRecursive(Layer->GetExpressions(), OutExpressionMap);
				}
			}

			for (const UMaterialFunctionInterface* Blend : LayersInterfaces->Blends)
			{
				if (Blend)
				{
					BuildExpressionParametersGuidsMapRecursive(Blend->GetExpressions(), OutExpressionMap);
				}
			}
		}
	}
}

void FMaterialBuildEngineData::BuildExpressionParametersGuidsMap(TMap<FGuid, TObjectPtr<UMaterialExpression>>& OutExpressionMap)
{
	BuildExpressionParametersGuidsMapRecursive(GetBuildData().GetExpressions(), OutExpressionMap);
}

UMaterialFunctionInterface* UE::MaterialBuild::GetExpressionFunctionPointer(const UMaterialExpression* Expression)
{
	const UMaterialExpressionMaterialFunctionCall* ExpressionFunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression);
	if (ExpressionFunctionCall && ExpressionFunctionCall->MaterialFunction)
	{
		return ExpressionFunctionCall->MaterialFunction;
	}
	return nullptr;
}

TOptional<UE::MaterialBuild::FLayersInterfaces> UE::MaterialBuild::GetExpressionLayers(const UMaterialExpression* Expression)
{
	const UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression);
	if (LayersExpression)
	{
		FLayersInterfaces Interfaces;
		Interfaces.Layers = LayersExpression->GetLayers();
		Interfaces.Blends = LayersExpression->GetBlends();
		return Interfaces;
	}
	return {};
}

static bool ForEachExpressionInFunction(UMaterialFunctionInterface* MaterialFunction, TFunctionRef<bool(UMaterialExpression*)> Predicate)
{
	if (UMaterialFunctionInterface* ParameterFunction = MaterialFunction ? MaterialFunction->GetBaseFunctionInterface() : nullptr)
	{
		TArray<UMaterialFunctionInterface*> Functions;
		ParameterFunction->GetDependentFunctions(Functions);
		Functions.AddUnique(ParameterFunction);

		for (UMaterialFunctionInterface* Function : Functions)
		{
			for (UMaterialExpression* FunctionExpression : Function->GetExpressions())
			{
				if (!Predicate(FunctionExpression))
				{
					return false;
				}
			}
		}
	}
	return true;
}

bool FMaterialBuildEngineData::ForEachExpressionInMaterialAndFunctions(TFunctionRef<bool(UMaterialExpression*)> Predicate) const
{
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		if (!Predicate(Expression))
		{
			return false;
		}

		if (UMaterialFunctionInterface* MaterialFunction = UE::MaterialBuild::GetExpressionFunctionPointer(Expression))
		{
			if (!ForEachExpressionInFunction(MaterialFunction, Predicate))
			{
				return false;
			}
		}
		else if (TOptional<UE::MaterialBuild::FLayersInterfaces> LayersInterfaces = UE::MaterialBuild::GetExpressionLayers(Expression))
		{
			for (UMaterialFunctionInterface* Layer : LayersInterfaces->Layers)
			{
				if (Layer && !ForEachExpressionInFunction(Layer, Predicate))
				{
					return false;
				}
			}

			for (UMaterialFunctionInterface* Blend : LayersInterfaces->Blends)
			{
				if (Blend && !ForEachExpressionInFunction(Blend, Predicate))
				{
					return false;
				}
			}
		}
	}
	return true;
}

static UMaterialExpression* FindExpressionByGUIDRecursiveInternal(const FGuid& InGUID, TConstArrayView<TObjectPtr<UMaterialExpression>> InMaterialExpression, const UClass* ExpectedClass)
{
	auto MatchesExpectedClass = [ExpectedClass](UMaterialExpression* Expression) -> UMaterialExpression*
	{
		return (!ExpectedClass || Expression->IsA(ExpectedClass)) ? Expression : nullptr;
	};

	for (int32 ExpressionIndex = 0; ExpressionIndex < InMaterialExpression.Num(); ExpressionIndex++)
	{
		UMaterialExpression* ExpressionPtr = InMaterialExpression[ExpressionIndex];

		if (ExpressionPtr && ExpressionPtr->GetParameterExpressionId() == InGUID)
		{
			check(ExpressionPtr->bIsParameterExpression);
			return MatchesExpectedClass(ExpressionPtr);
		}
		else if (ExpressionPtr && ExpressionPtr->GetInnerParameter(InGUID, nullptr, nullptr))
		{
			return MatchesExpectedClass(ExpressionPtr);
		}
		else if (UMaterialFunctionInterface* MaterialFunction = UE::MaterialBuild::GetExpressionFunctionPointer(ExpressionPtr))
		{
			if (UMaterialExpression* Expression = FindExpressionByGUIDRecursiveInternal(InGUID, MaterialFunction->GetExpressions(), ExpectedClass))
			{
				return Expression;
			}
		}
		else if (TOptional<UE::MaterialBuild::FLayersInterfaces> LayersInterfaces = UE::MaterialBuild::GetExpressionLayers(ExpressionPtr))
		{
			for (const auto* Layer : LayersInterfaces->Layers)
			{
				if (Layer)
				{
					if (UMaterialExpression* Expression = FindExpressionByGUIDRecursiveInternal(InGUID, Layer->GetExpressions(), ExpectedClass))
					{
						return Expression;
					}
				}
			}

			for (const auto* Blend : LayersInterfaces->Blends)
			{
				if (Blend)
				{
					if (UMaterialExpression* Expression = FindExpressionByGUIDRecursiveInternal(InGUID, Blend->GetExpressions(), ExpectedClass))
					{
						return Expression;
					}
				}
			}
		}
	}

	return nullptr;
}

UMaterialExpression* FMaterialBuildEngineData::FindExpressionByGUIDInternal(const FGuid& InGUID, const UClass* ExpectedClass)
{
	return FindExpressionByGUIDRecursiveInternal(InGUID, GetBuildData().GetExpressions(), ExpectedClass);
}

#endif // WITH_EDITOR

#if WITH_EDITOR

bool FMaterialBuildEngineData::UserRequestsConvertMaterialToSubstrateMaterial()
{
	UMaterial& Owner = GetOwner();
	bool bUpdated = false;
	UMaterialEditorOnlyData* EditorOnly = Owner.GetEditorOnlyData();
	if (Substrate::IsSubstrateEnabled() && EditorOnly && !EditorOnly->FrontMaterial.IsConnected())
	{
		const FScopedTransaction Transaction(LOCTEXT("SubstrateConversion", "Substrate Conversion"));

		GetTransientPackage()->Modify();
		EditorOnly->Modify();
		UE::MaterialBuild::GetEngineHost().ModifyMaterialGraph(Owner);
		Owner.Modify(true);

		bUpdated = UE::Materials::Private::FMaterialBuildEngineFixups::ConvertToSubstrate(Owner, true /*bAllowEmptyMaterialUpdate*/, true /*bRequestedByUser*/);
		if (bUpdated)
		{
			UE::MaterialBuild::GetEngineHost().RebuildMaterialGraph(Owner);

			GetTransientPackage()->MarkPackageDirty();
			EditorOnly->MarkPackageDirty();
			UE::MaterialBuild::GetEngineHost().MarkMaterialGraphPackageDirty(Owner);
			Owner.MarkPackageDirty();

			Owner.UpdateCachedExpressionData();

			Owner.PropagateDataToMaterialProxy();

			Owner.PostEditChange();

			Owner.ForceRecompileForRendering();
		}
	}
	return bUpdated;
}

#endif // WITH_EDITOR

#if WITH_EDITOR

// The type of the parameter named Name of Expression: its own, or one it holds inside (see UMaterialExpression::GetInnerParameters).
static EMaterialParameterType GetExpressionParameterType(const UMaterialExpression& Expression, FName Name)
{
	if (Expression.HasAParameterName())
	{
		return Expression.GetParameterType();
	}
	TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
	Expression.GetInnerParameters(InnerParameters);
	const TPair<FName, FMaterialParameterMetadata>* InnerParameter = InnerParameters.FindByPredicate([Name](const TPair<FName, FMaterialParameterMetadata>& Candidate) { return Candidate.Key == Name; });
	return InnerParameter ? InnerParameter->Value.Value.Type : EMaterialParameterType::None;
}

static bool GetExpressionParameterName(const UMaterialExpression* Expression, FName& OutName)
{
	bool bRet = false;
	if (Expression->HasAParameterName())
	{
		OutName = Expression->GetParameterName();
		bRet = true;
	}
	return bRet;
}

bool FMaterialBuildEngineData::AddExpressionParameter(UMaterialExpression* Expression)
{
	if (!Expression)
	{
		return false;
	}

	if (Expression->HasAParameterName())
	{
		GetBuildData().EditorParameters.FindOrAdd(Expression->GetParameterName()).Add(Expression);
		return true;
	}

	// The expression is listed under each parameter it holds inside, e.g. those of a UMSL expression.
	TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
	Expression->GetInnerParameters(InnerParameters);
	for (const TPair<FName, FMaterialParameterMetadata>& InnerParameter : InnerParameters)
	{
		GetBuildData().EditorParameters.FindOrAdd(InnerParameter.Key).AddUnique(Expression);
	}
	return !InnerParameters.IsEmpty();
}

bool FMaterialBuildEngineData::RemoveExpressionParameter(UMaterialExpression* Expression)
{
	if (Expression && Expression->HasAParameterName())
	{
		const FName ParameterName = Expression->GetParameterName();
		TArray<UMaterialExpression*>* ExpressionList = GetBuildData().EditorParameters.Find(ParameterName);
		if (ExpressionList)
		{
			return ExpressionList->Remove(Expression) > 0;
		}
		return false;
	}

	// Listed under the parameters it held inside, which may have been renamed since.
	bool bRemoved = false;
	for (TPair<FName, TArray<UMaterialExpression*>>& ExpressionList : GetBuildData().EditorParameters)
	{
		bRemoved |= ExpressionList.Value.Remove(Expression) > 0;
	}
	return bRemoved;
}

bool UE::MaterialBuild::IsParameter(const UMaterialExpression* Expression)
{
	return Expression->HasAParameterName();
}

bool UE::MaterialBuild::IsDynamicParameter(const UMaterialExpression* Expression)
{
	if (Expression->IsA(UMaterialExpressionDynamicParameter::StaticClass()))
	{
		return true;
	}

	return false;
}

void FMaterialBuildEngineData::BuildEditorParameterList()
{
	GetBuildData().EditorParameters.Empty();
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		AddExpressionParameter(Expression);
	}
}

bool FMaterialBuildEngineData::HasDuplicateParameters(const UMaterialExpression* Expression)
{
	FName ExpressionName;
	if (GetExpressionParameterName(Expression, ExpressionName))
	{
		const TArray<UMaterialExpression*>* ExpressionList = GetBuildData().EditorParameters.Find(ExpressionName);
		if (ExpressionList)
		{
			const EMaterialParameterType ParameterType = Expression->GetParameterType();
			for (UMaterialExpression* CurNode : *ExpressionList)
			{
				if (CurNode != Expression && GetExpressionParameterType(*CurNode, ExpressionName) == ParameterType)
				{
					return true;
				}
			}
		}
	}

	return false;
}

bool FMaterialBuildEngineData::HasDuplicateDynamicParameters(const UMaterialExpression* InExpression)
{
	const UMaterialExpressionDynamicParameter* DynParam = Cast<UMaterialExpressionDynamicParameter>(InExpression);
	if (DynParam)
	{
		for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
		{
			UMaterialExpressionDynamicParameter* CheckDynParam = Cast<UMaterialExpressionDynamicParameter>(Expression);
			if (CheckDynParam != InExpression)
			{
				return true;
			}
		}
	}
	return false;
}

void FMaterialBuildEngineData::UpdateExpressionDynamicParameters(const UMaterialExpression* InExpression)
{
	const UMaterialExpressionDynamicParameter* DynParam = Cast<UMaterialExpressionDynamicParameter>(InExpression);
	if (DynParam)
	{
		for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
		{
			UMaterialExpressionDynamicParameter* CheckParam = Cast<UMaterialExpressionDynamicParameter>(Expression);
			if (CheckParam && CheckParam->CopyDynamicParameterProperties(DynParam))
			{
				CastChecked<UEdGraphNode>(CheckParam->GetPartial<FMaterialExpressionGraphData>().GraphNode)->ReconstructNode();
			}
		}
	}
}

void FMaterialBuildEngineData::PropagateExpressionParameterChanges(const UMaterialExpression* Parameter)
{
	FMaterialParameterMetadata Meta;
	if (Parameter->GetParameterValue(Meta))
	{
		PropagateExpressionParameterChanges(Parameter->GetParameterName(), Meta);
	}
}

void FMaterialBuildEngineData::PropagateExpressionParameterChanges(const FName& ParameterName, const FMaterialParameterMetadata& Meta)
{
	TArray<UMaterialExpression*>* ExpressionList = GetBuildData().EditorParameters.Find(ParameterName);
	if (ExpressionList && ExpressionList->Num() > 1)
	{
		for (UMaterialExpression* Expression : *ExpressionList)
		{
			const EMaterialExpressionSetParameterValueFlags Flags = EMaterialExpressionSetParameterValueFlags::NoUpdateExpressionGuid | EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority;
			if (Expression->SetParameterValue(ParameterName, Meta, Flags) && Expression->HasAParameterName())
			{
				// The comment of an expression holding several parameters, e.g. a UMSL expression, isn't the description of one.
				Expression->Modify();
				Expression->Desc = Meta.Description;

				// An expression of an asset no editor shows, e.g. one a script edits, has no node.
				if (UEdGraphNode* GraphNode = Expression->GetPartial<FMaterialExpressionGraphData>().GraphNode)
				{
					GraphNode->OnUpdateCommentText(Meta.Description);
				}
			}
		}
	}
}

void FMaterialBuildEngineData::UpdateExpressionParameterName(UMaterialExpression* Expression)
{
	for (TMap<FName, TArray<UMaterialExpression*>>::TIterator Iter(GetBuildData().EditorParameters); Iter; ++Iter)
	{
		if (Iter.Value().Remove(Expression) > 0)
		{
			if (Iter.Value().Num() == 0)
			{
				GetBuildData().EditorParameters.Remove(Iter.Key());
			}

			AddExpressionParameter(Expression);
			break;
		}
	}
}


void FMaterialBuildEngineData::RebuildShadingModelField()
{
	UE::Materials::Private::FMaterialBuildEngineFixups::RebuildShadingModelField(GetOwner());
}
#endif // WITH_EDITOR

#if WITH_EDITOR
void UE::MaterialBuild::CompileMaterialsForRemoteRecompile(
	const TArray<UMaterialInterface*>& MaterialsToCompile,
	EShaderPlatform ShaderPlatform,
	ITargetPlatform* TargetPlatform,
	TMap<FString, TArray<TRefCountPtr<FMaterialShaderMap> > >& OutShaderMaps)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMaterial::CompileMaterialsForRemoteRecompile);

	// Build a map from UMaterial / UMaterialInstance to the resources which are being compiled
	TMap<FString, TArray<TRefCountPtr<FMaterialResource>> > CompilingResources;

	// compile the requested materials
	for (int32 Index = 0; Index < MaterialsToCompile.Num(); Index++)
	{
		// get the material resource from the UMaterialInterface
		UMaterialInterface* Material = MaterialsToCompile[Index];
		UMaterialInstance* MaterialInstance = Cast<UMaterialInstance>(Material);
		UMaterial* BaseMaterial = Cast<UMaterial>(Material);

		TArray<FMaterialResourceForCooking> ResourcesForCooking;
		if (MaterialInstance && MaterialInstance->bHasStaticPermutationResource)
		{
			MaterialInstance->CacheResourceShadersForCooking(ShaderPlatform, ResourcesForCooking,
				EMaterialShaderPrecompileMode::Default, TargetPlatform, true /* Blocking */);
		}
		else if (BaseMaterial)
		{
			BaseMaterial->CacheResourceShadersForCooking(ShaderPlatform, ResourcesForCooking,
				TargetPlatform, true /* Blocking */);
		}

		if (!ResourcesForCooking.IsEmpty())
		{
			TArray<TRefCountPtr<FMaterialResource>>& ResourceArray = CompilingResources.Add(Material->GetPathName(), 
				TArray<TRefCountPtr<FMaterialResource>>());
			ResourceArray.Reserve(ResourcesForCooking.Num());
			for (FMaterialResourceForCooking& ResourceForCooking : ResourcesForCooking)
			{
				ResourceArray.Add(MoveTemp(ResourceForCooking.Resource));
			}
		}
	}

	// Wait until all compilation is finished and all of the gathered FMaterialResources have their GameThreadShaderMap up to date
	UE::Materials::GetMaterialBuildHost().FinishAllShaderCompilation();

	// This is heavy handed, but wait until we've set the render thread shader map before proceeding to delete the FMaterialResource below.
	// This is code that should be run on the cooker so shouldn't be a big deal.
	FlushRenderingCommands();

	for(TMap<FString, TArray<TRefCountPtr<FMaterialResource>> >::TIterator It(CompilingResources); It; ++It)
	{
		TArray<TRefCountPtr<FMaterialResource>>& ResourceArray = It.Value();
		TArray<TRefCountPtr<FMaterialShaderMap>>& OutShaderMapArray = OutShaderMaps.Add(It.Key(), TArray<TRefCountPtr<FMaterialShaderMap>>());

		for (int32 Index = 0; Index < ResourceArray.Num(); Index++)
		{
			TRefCountPtr<FMaterialResource> CurrentResource = MoveTemp(ResourceArray[Index]);
			OutShaderMapArray.Add(CurrentResource->GetGameThreadShaderMap());
		}
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR

void FMaterialBuildEngineData::GetAllFunctionOutputExpressions(TArray<class UMaterialExpressionFunctionOutput*>& OutFunctionOutputs) const
{
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		UMaterialExpressionFunctionOutput* FunctionOutput = Cast<UMaterialExpressionFunctionOutput>(Expression);
		if (FunctionOutput)
		{
			OutFunctionOutputs.Add(FunctionOutput);
		}
	}
}

void FMaterialBuildEngineData::GetAllCustomOutputExpressions(TArray<class UMaterialExpressionCustomOutput*>& OutCustomOutputs) const
{
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		UMaterialExpressionCustomOutput* CustomOutput = Cast<UMaterialExpressionCustomOutput>(Expression);
		if (CustomOutput)
		{
			OutCustomOutputs.Add(CustomOutput);
		}
	}
}

void FMaterialBuildEngineData::GetAllExpressionsForCustomInterpolators(TArray<class UMaterialExpression*>& OutExpressions) const
{
	for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
	{
		if (Expression &&
			(Expression->IsA(UMaterialExpressionVertexInterpolator::StaticClass()) ||
			Expression->IsA(UMaterialExpressionMaterialFunctionCall::StaticClass()) ||
			Expression->IsA(UMaterialExpressionMaterialAttributeLayers::StaticClass())) )
		{
				OutExpressions.Add(Expression);
		}
	}
}

#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
bool FMaterialBuildEngineData::SupportsShadingModelOverride() const
{
	// If the material contains a Substrate's SubstrateShadingModels node, then we can support shading model override.
	// That is when SubstrateShadingModels nodes are used. And only if hidden conversion is not enabled, otherwise we always display it.
	bool Out = true;
	if (Substrate::IsSubstrateEnabled() && !Substrate::IsHiddenMaterialAssetConversionEnabled())
	{
		for (UMaterialExpression* Expression : GetBuildData().GetExpressions())
		{		
			if (UMaterialExpressionSubstrateShadingModels* ShadingModelNode = Cast<UMaterialExpressionSubstrateShadingModels>(Expression))
			{
				return true;
			}
		}
		Out = false;
	}
	return Out;
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
bool FMaterialBuildEngineData::GetAllReferencedExpressions(TArray<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
	ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality, ERHIShadingPath::Type InShadingPath, const bool bInRecurseIntoMaterialFunctions, TSet<UClass*>* InMobileCustomOutputExpressionTypesToQuery)
{
	using namespace MaterialBuildImpl;
	UMaterial& Owner = GetOwner();

	TSet<UMaterialExpression*> TmpExpressions;
	OutExpressions.Empty();

	// For mobile only consider nodes connected to material properties that affect mobile, and exclude any custom outputs
	if (InFeatureLevel <= ERHIFeatureLevel::ES3_1)
	{
		if (Owner.bUseMaterialAttributes)
		{
			TArray<UMaterialExpression*> MPRefdExpressions;
			if (GetExpressionsInPropertyChain(MP_MaterialAttributes, MPRefdExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, bInRecurseIntoMaterialFunctions) == true)
			{
				for (int32 AddIdx = 0; AddIdx < MPRefdExpressions.Num(); AddIdx++)
				{
					TmpExpressions.Add(MPRefdExpressions[AddIdx]);
				}
			}
		}
		else
		{
			for (FMobileProperty MobileProperty : GMobileRelevantMaterialProperties)
			{
				EMaterialProperty MaterialProp = MobileProperty.Property;
				TArray<UMaterialExpression*> MPRefdExpressions;
				if (GetExpressionsInPropertyChain(MaterialProp, MPRefdExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, bInRecurseIntoMaterialFunctions) == true)
				{
					for (int32 AddIdx = 0; AddIdx < MPRefdExpressions.Num(); AddIdx++)
					{
						TmpExpressions.Add(MPRefdExpressions[AddIdx]);
					}
				}
			}
		}

		// TODO: Need an actual ShaderPlatform for a more precise result. This just grabs the handiest one on the current machine.
		EShaderPlatform ShaderPlatform = GetFeatureLevelShaderPlatform(ERHIFeatureLevel::ES3_1);
		
		bool bMobileUseVirtualTexturing = UseVirtualTexturing(ShaderPlatform);
		if (bMobileUseVirtualTexturing || (InMobileCustomOutputExpressionTypesToQuery && InMobileCustomOutputExpressionTypesToQuery->Num() > 0))
		{
			TArray<class UMaterialExpressionCustomOutput*> CustomOutputExpressions;
			GetAllCustomOutputExpressions(CustomOutputExpressions);
			for (UMaterialExpressionCustomOutput* Expression : CustomOutputExpressions)
			{
				if ((bMobileUseVirtualTexturing && Expression->IsA<UMaterialExpressionRuntimeVirtualTextureOutput>()) ||
					(InMobileCustomOutputExpressionTypesToQuery && InMobileCustomOutputExpressionTypesToQuery->Contains(Expression->GetClass())))
				{
					TSet<FExpressionInput*> ProcessedInputs;
					RecursiveGetExpressionChain(Expression, ProcessedInputs, TmpExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, SF_NumFrequencies, MP_MAX, bInRecurseIntoMaterialFunctions);
				}
			}
		}
	}
	else
	{
	    for (int32 MPIdx = 0; MPIdx < MP_MAX; MPIdx++)
	    {
		    EMaterialProperty MaterialProp = EMaterialProperty(MPIdx);
		    TArray<UMaterialExpression*> MPRefdExpressions;
			if (GetExpressionsInPropertyChain(MaterialProp, MPRefdExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, bInRecurseIntoMaterialFunctions) == true)
			{
			    for (int32 AddIdx = 0; AddIdx < MPRefdExpressions.Num(); AddIdx++)
			    {
				    TmpExpressions.Add(MPRefdExpressions[AddIdx]);
			    }
		    }
	    }
    
	    TArray<class UMaterialExpressionCustomOutput*> CustomOutputExpressions;
	    GetAllCustomOutputExpressions(CustomOutputExpressions);
	    for (UMaterialExpressionCustomOutput* Expression : CustomOutputExpressions)
	    {
			TSet<FExpressionInput*> ProcessedInputs;
			RecursiveGetExpressionChain(Expression, ProcessedInputs, TmpExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, SF_NumFrequencies, MP_MAX, bInRecurseIntoMaterialFunctions);
		}

		// If this is a material function, we want to also trace function outputs
		TArray<class UMaterialExpressionFunctionOutput*> FunctionOutputExpressions;
		GetAllFunctionOutputExpressions(FunctionOutputExpressions);
		for (UMaterialExpressionFunctionOutput* Expression : FunctionOutputExpressions)
		{
			TSet<FExpressionInput*> ProcessedInputs;
			RecursiveGetExpressionChain(Expression, ProcessedInputs, TmpExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, SF_NumFrequencies, MP_MAX, bInRecurseIntoMaterialFunctions);
		}
	}


	OutExpressions = TmpExpressions.Array();

	return true;
}


bool FMaterialBuildEngineData::GetExpressionsInPropertyChain(EMaterialProperty InProperty, 
	TArray<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
	ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality, ERHIShadingPath::Type InShadingPath, const bool bInRecurseIntoMaterialFunctions)
{
	TSet<UMaterialExpression*> TmpExpressions;
	OutExpressions.Empty();
	FExpressionInput* StartingExpression = GetBuildData().GetExpressionInputForProperty(InProperty);

	if (StartingExpression == NULL)
	{
		// Failed to find the starting expression
		return false;
	}

	TSet<FExpressionInput*> ProcessedInputs;
	if (StartingExpression->Expression)
	{
		ProcessedInputs.Add(StartingExpression);
		
		EShaderFrequency ShaderFrequency = SF_NumFrequencies;
		// These properties are "special", attempting to pass them to FMaterialAttributeDefinitionMap::GetShaderFrequency() will generate log spam
		if (!(InProperty == MP_MaterialAttributes || InProperty == MP_CustomOutput))
		{
			ShaderFrequency = FMaterialAttributeDefinitionMap::GetShaderFrequency(InProperty);
		}

		RecursiveGetExpressionChain(StartingExpression->Expression, ProcessedInputs, TmpExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, ShaderFrequency, InProperty, bInRecurseIntoMaterialFunctions);
	}
	OutExpressions = TmpExpressions.Array();
	return true;
}

bool FMaterialBuildEngineData::RecursiveGetExpressionChain(
	UMaterialExpression* InExpression, TSet<FExpressionInput*>& InOutProcessedInputs, 
	TSet<UMaterialExpression*>& OutExpressions, struct FStaticParameterSet* InStaticParameterSet,
	ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality, ERHIShadingPath::Type InShadingPath, EShaderFrequency InShaderFrequency, EMaterialProperty InProperty, const bool bInRecurseIntoMaterialFunctions)
{
	using namespace MaterialBuildImpl;

	OutExpressions.Add(InExpression);
	TArray<FExpressionInput*, TInlineAllocator<8>> Inputs;
	TArray<EShaderFrequency, TInlineAllocator<8>> InputsFrequency;
	
	UMaterialExpressionFeatureLevelSwitch* FeatureLevelSwitchExp;
	UMaterialExpressionQualitySwitch* QualitySwitchExp;
	UMaterialExpressionShadingPathSwitch* ShadingPathSwitchExp;
	UMaterialExpressionMakeMaterialAttributes* MakeMaterialAttributesExp;
	UMaterialExpressionSetMaterialAttributes* SetMaterialAttributesExp;
	UMaterialExpressionShaderStageSwitch* ShaderStageSwitchExp;
	UMaterialExpressionNamedRerouteUsage* RerouteUsageExp;
	UMaterialExpressionMaterialFunctionCall* MaterialFunctionCallExp;

	const bool bMobileOnly = InFeatureLevel <= ERHIFeatureLevel::ES3_1;

	// special case the various switch nodes to only follow the currently active path
	if (InFeatureLevel != ERHIFeatureLevel::Num && (FeatureLevelSwitchExp = Cast<UMaterialExpressionFeatureLevelSwitch>(InExpression)) != nullptr)
	{
		if (FeatureLevelSwitchExp->Inputs[InFeatureLevel].IsConnected())
		{
			Inputs.Add(&FeatureLevelSwitchExp->Inputs[InFeatureLevel]);
			InputsFrequency.Add(InShaderFrequency);
		}
		else
		{
			Inputs.Add(&FeatureLevelSwitchExp->Default);
			InputsFrequency.Add(InShaderFrequency);
		}
	}
	else if (InQuality != EMaterialQualityLevel::Num && (QualitySwitchExp = Cast<UMaterialExpressionQualitySwitch>(InExpression)) != nullptr)
	{
		if (QualitySwitchExp->Inputs[InQuality].IsConnected())
		{
			Inputs.Add(&QualitySwitchExp->Inputs[InQuality]);
			InputsFrequency.Add(InShaderFrequency);
		}
		else
		{
			Inputs.Add(&QualitySwitchExp->Default);
			InputsFrequency.Add(InShaderFrequency);
		}
	}
	else if (InShadingPath != ERHIShadingPath::Num && (ShadingPathSwitchExp = Cast<UMaterialExpressionShadingPathSwitch>(InExpression)) != nullptr)
	{
		if (ShadingPathSwitchExp->Inputs[InShadingPath].IsConnected())
		{
			Inputs.Add(&ShadingPathSwitchExp->Inputs[InShadingPath]);
			InputsFrequency.Add(InShaderFrequency);
		}
		else
		{
			Inputs.Add(&ShadingPathSwitchExp->Default);
			InputsFrequency.Add(InShaderFrequency);
		}
	}
	else if (InShaderFrequency != SF_NumFrequencies && (ShaderStageSwitchExp = Cast<UMaterialExpressionShaderStageSwitch>(InExpression)) != nullptr)
	{
		if (UMaterialExpressionShaderStageSwitch::ShouldUsePixelShaderInput(InShaderFrequency))
		{
			Inputs.Add(&ShaderStageSwitchExp->PixelShader);
			InputsFrequency.Add(InShaderFrequency);
		}
		else
		{
			Inputs.Add(&ShaderStageSwitchExp->VertexShader);
			InputsFrequency.Add(InShaderFrequency);
		}
	}
	else if ((MakeMaterialAttributesExp = Cast<UMaterialExpressionMakeMaterialAttributes>(InExpression)) != nullptr)
	{
		// MP_MAX means we want to follow all properties
		// MP_MaterialAttributes means we want to follow properties that are part of the material attributes, which, in the case of UMaterialExpressionMakeMaterialAttributes, means: every one of them
		if ((InProperty == MP_MAX) || (InProperty == MP_MaterialAttributes))
		{
			// If we're requested to return only the properties relevant for mobile, only follow up those: 
			if (bMobileOnly)
			{
				for (FMobileProperty MobileProperty : GMobileRelevantMaterialProperties)
				{
					FExpressionInput* Input = MakeMaterialAttributesExp->GetExpressionInput(MobileProperty.Property);
					if (Input != nullptr)
					{
						Inputs.Add(Input);
						InputsFrequency.Add(MobileProperty.Frequency);
					}
				}
			}
			else
			{
				// Follow all properties.
				Inputs.Empty(InExpression->CountInputs());
				for (FExpressionInputIterator It{ InExpression }; It; ++It)
				{
					Inputs.Push(It.Input);
				}

				InputsFrequency.Init(InShaderFrequency, Inputs.Num());
			}
		}
		else
		{
			// Only follow the specified InProperty.
			FExpressionInput* Input = MakeMaterialAttributesExp->GetExpressionInput(InProperty);
			if ((Input != nullptr) 
				&& (!bMobileOnly || UMaterial::IsPropertyRelevantForMobile(InProperty)))
			{
				Inputs.Add(Input);
				InputsFrequency.Add(InShaderFrequency);
			}
		}
	}
	else if ((SetMaterialAttributesExp = Cast<UMaterialExpressionSetMaterialAttributes>(InExpression)) != nullptr)
	{
		checkf(SetMaterialAttributesExp->GetInput(0) && (SetMaterialAttributesExp->GetInputValueType(0) == MCT_MaterialAttributes), TEXT("There must always be one input at least : the material attribute pin"));
		// Always add the material attribute input, so that we keep on traversing up the property chain : 
		Inputs.Add(SetMaterialAttributesExp->GetInput(0));
		InputsFrequency.Add(InShaderFrequency);

		TArray<EMaterialProperty> AttributeProperties;
		AttributeProperties.Reserve(SetMaterialAttributesExp->AttributeSetTypes.Num());
		Algo::Transform(SetMaterialAttributesExp->AttributeSetTypes, AttributeProperties, [](const FGuid& InAttributeID) { return FMaterialAttributeDefinitionMap::GetProperty(InAttributeID); });
		
		// MP_MAX means we want to follow all properties
		// MP_MaterialAttributes means we want to follow properties that are part of the material attributes, which, in the case of UMaterialExpressionSetMaterialAttributes, means: every one of them
		if ((InProperty == MP_MAX) || (InProperty == MP_MaterialAttributes))
		{
			// If we're requested to return only the properties relevant for mobile, only follow up those: 
			if (bMobileOnly)
			{
				for (FMobileProperty MobileProperty : GMobileRelevantMaterialProperties)
				{
					int32 FoundAttributeIndex = INDEX_NONE;
					if (AttributeProperties.Find(MobileProperty.Property, FoundAttributeIndex))
					{
						FExpressionInput* AttributeInput = SetMaterialAttributesExp->GetInput(FoundAttributeIndex + 1); // Need +1 for MaterialAttributes input pin.
						Inputs.Add(AttributeInput);
						InputsFrequency.Add(MobileProperty.Frequency);
					}
				}
			}
			else
			{
				// Follow all properties.
				Inputs.Empty(InExpression->CountInputs());
				for (FExpressionInputIterator It{ InExpression }; It; ++It)
				{
					Inputs.Push(It.Input);
				}
				InputsFrequency.Init(InShaderFrequency, Inputs.Num());
			}
		}
		else
		{
			// Only follow the specified InProperty.
			int32 FoundAttributeIndex = INDEX_NONE;
			if (AttributeProperties.Find(InProperty, FoundAttributeIndex))
			{
				FExpressionInput* AttributeInput = SetMaterialAttributesExp->GetInput(FoundAttributeIndex + 1); // Need +1 for MaterialAttributes input pin.
				if ((AttributeInput != nullptr)
					&& (!bMobileOnly || UMaterial::IsPropertyRelevantForMobile(InProperty)))
				{ 
					Inputs.Add(AttributeInput);
					InputsFrequency.Add(InShaderFrequency);
				}
			}
		}
	}
	else if ((RerouteUsageExp = Cast<UMaterialExpressionNamedRerouteUsage>(InExpression)) != nullptr)
	{
		// continue searching from the reroute declaration
		if (RerouteUsageExp->Declaration != nullptr)
		{
			RecursiveGetExpressionChain(RerouteUsageExp->Declaration, InOutProcessedInputs, OutExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, InShaderFrequency, InProperty, bInRecurseIntoMaterialFunctions);
		}
	}
	else if (bInRecurseIntoMaterialFunctions && (MaterialFunctionCallExp = Cast<UMaterialExpressionMaterialFunctionCall>(InExpression)) != nullptr)
	{
		// NOTE: we do the simple thing here, and assume that ALL of the MaterialFunction outputs are connected,
		// and that all of the inputs feed into each output.  This simplifies the problem enough that we don't need
		// to build another structure to track processed inputs within each MaterialFunctionCall separately.
		// However, it does mean that we may add some expression nodes (from inside MaterialFunction) to OutExpressions,
		// that would not be considered active by an analysis that traces actual connections into the MaterialFunction
		UMaterialFunctionInterface* MFI = MaterialFunctionCallExp->MaterialFunction.Get();
		if (MFI != nullptr)
		{
			TArray<FFunctionExpressionInput> FuncInputs;
			TArray<FFunctionExpressionOutput> FuncOutputs;
			MFI->GetInputsAndOutputs(FuncInputs, FuncOutputs);

			// here we assume ALL outputs of the MaterialFunctionCall are active
			for (FFunctionExpressionOutput& Out : FuncOutputs)
			{
				if (Out.ExpressionOutput)
				{
					Inputs.Add(&Out.ExpressionOutput->A);
					InputsFrequency.Add(InShaderFrequency);
				}
			}
		}

		// here we assume ALL inputs to the MaterialFunctionCall are active
		Inputs.Reserve(Inputs.Num() + InExpression->CountInputs());
		for (FExpressionInputIterator It{ InExpression }; It; ++It)
		{
			Inputs.Push(It.Input);
			InputsFrequency.Push(InShaderFrequency);
		}
	}
	else
	{
		Inputs.Empty(InExpression->CountInputs());
		for (FExpressionInputIterator It{ InExpression }; It; ++It)
		{
			Inputs.Push(It.Input);
		}

		InputsFrequency.Init(InShaderFrequency, Inputs.Num());
	}

	check(Inputs.Num() == InputsFrequency.Num());

	for (int32 InputIdx = 0; InputIdx < Inputs.Num(); InputIdx++)
	{
		FExpressionInput* InnerInput = Inputs[InputIdx];
		if (InnerInput != NULL)
		{
			if (!InOutProcessedInputs.Contains(InnerInput))
			{
				if (InnerInput->Expression)
				{
					bool bProcessInput = true;
					if (InStaticParameterSet != NULL)
					{
						// By default, static switches use B...
						// Is this a static switch parameter?
						//@todo. Handle Terrain weight map layer expression here as well!
						UMaterialExpressionStaticSwitchParameter* StaticSwitchExp = Cast<UMaterialExpressionStaticSwitchParameter>(InExpression);
						if (StaticSwitchExp != NULL)
						{
							bool bUseInputA = StaticSwitchExp->DefaultValue;
							FName StaticSwitchExpName = StaticSwitchExp->ParameterName;
							for (int32 CheckIdx = 0; CheckIdx < InStaticParameterSet->StaticSwitchParameters.Num(); CheckIdx++)
							{
								FStaticSwitchParameter& SwitchParam = InStaticParameterSet->StaticSwitchParameters[CheckIdx];
								if (SwitchParam.ParameterInfo.Name == StaticSwitchExpName)
								{
									// Found it...
									if (SwitchParam.bOverride == true)
									{
										bUseInputA = SwitchParam.Value;
										break;
									}
								}
							}

							if (bUseInputA == true)
							{
								if (InnerInput->Expression != StaticSwitchExp->A.Expression)
								{
									bProcessInput = false;
								}
							}
							else
							{
								if (InnerInput->Expression != StaticSwitchExp->B.Expression)
								{
									bProcessInput = false;
								}
							}
						}
					}

					if (bProcessInput == true)
					{
						InOutProcessedInputs.Add(InnerInput);
						RecursiveGetExpressionChain(InnerInput->Expression, InOutProcessedInputs, OutExpressions, InStaticParameterSet, InFeatureLevel, InQuality, InShadingPath, InputsFrequency[InputIdx], InProperty, bInRecurseIntoMaterialFunctions);
					}
				}
			}
		}
	}

	return true;
}
#endif // WITH_EDITOR

#if WITH_EDITOR
bool FMaterialBuildEngineData::CheckInValidStateForCompilation(class FMaterialCompiler* Compiler) const
{
	const UMaterial& Owner = GetOwner();

	// A material whose cached expression data was never built, such as one just made with NewObject, has no record of
	// duplicate parameters, so there is nothing to report.
	if (!Owner.CachedExpressionData)
	{
		return true;
	}

	bool bSuccess = true;

	// Check and report errors due to duplicate parameters set to distinct values.
	for (const auto& Param : Owner.CachedExpressionData->ParameterExpressionsAndValues)
	{
		const FString ParamName = Param.Key.ToString();
		const FMaterialCachedExpressionData::FParamExpressionsValues& ParameterExpressionsValues = Param.Value;
		if (ParameterExpressionsValues.bHasDuplicatesWithDifferentValues)
		{
			bSuccess = false;
			for (const auto& ExpressionsValues : ParameterExpressionsValues.ExpressionsValues)
			{
				UMaterialExpression* Expression = ExpressionsValues.Get<0>();
				const FString& ParamValue = ExpressionsValues.Get<1>();

				FString ErrorMessage = FString::Printf(TEXT("Parameter %s with default value %s from asset %s has duplicates with different default values."),
					*ParamName, *ParamValue, *Expression->GetAssetPathName());

				Compiler->AppendExpressionError(Expression,  *ErrorMessage);
			}
		}
	}
	return bSuccess;
}

#endif // WITH_EDITOR

namespace UE::Materials::Private
{

struct FMaterialBuildAccess
{
#if WITH_EDITOR
	static void GatherCustomOutputExpressions(const FMaterialResource& Resource, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs)
	{
		Resource.Material->GetPartial<FMaterialBuildEngineData>().GetAllCustomOutputExpressions(OutCustomOutputs);
	}

	static void GatherExpressionsForCustomInterpolators(const FMaterialResource& Resource, TArray<UMaterialExpression*>& OutExpressions)
	{
		Resource.Material->GetPartial<FMaterialBuildEngineData>().GetAllExpressionsForCustomInterpolators(OutExpressions);
	}

	static int32 CompilePropertyAndSetMaterialProperty(const FMaterialResource& Resource, EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime)
	{
	if (Compiler->ShouldStopTranslating())
	{
		return INDEX_NONE;
	}

	// needs to be called in this function!!
	// sets CurrentShaderFrequency
	Compiler->SetMaterialProperty(Property, OverrideShaderFrequency, bUsePreviousFrameTime);

	EShaderFrequency ShaderFrequency = Compiler->GetCurrentShaderFrequency();
	
	int32 SelectionColorIndex = INDEX_NONE;
	int32 SelectionColorToggle = INDEX_NONE;

	if (ShaderFrequency == SF_Pixel &&
		Resource.GetMaterialDomain() != MD_Volume &&
		Compiler->IsDevelopmentFeatureEnabled(NAME_SelectionColor))
	{
		// RGB stores SelectionColor value, A is toggle on/off switch for SelectionColor
		int32 SelectionColorVector = Compiler->VectorParameter(NAME_SelectionColor, FLinearColor::Transparent);
		SelectionColorIndex = Compiler->ComponentMask(SelectionColorVector, 1, 1, 1, 0);
		SelectionColorToggle = Compiler->ComponentMask(SelectionColorVector, 0, 0, 0, 1);
	}

	//Compile the material instance if we have one.
	UMaterialInterface* MaterialInterface = Resource.MaterialInstance ? static_cast<UMaterialInterface*>(Resource.MaterialInstance) : Resource.Material.Get();

	int32 Ret = INDEX_NONE;

	switch(Property)
	{
		case MP_EmissiveColor:
			if (SelectionColorIndex != INDEX_NONE)
			{
				// Alpha channel is used to as toggle between EmissiveColor and SelectionColor
				Ret = Compiler->Lerp(MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, MP_EmissiveColor, MFCF_ForceCast), SelectionColorIndex, SelectionColorToggle);
			}
			else
			{
				Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, MP_EmissiveColor);
			}
			break;

		case MP_DiffuseColor: 
			Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, MP_DiffuseColor, MFCF_ForceCast);
			break;

		case MP_BaseColor: 
			Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, MP_BaseColor, MFCF_ForceCast);
			break;

		case MP_Opacity:
		case MP_OpacityMask:
			// Force basic opaque surfaces to skip masked/translucent-only attributes.
			// Some features can force the material to create a masked variant which unintentionally runs this dormant code
			if (Resource.GetMaterialDomain() != MD_Surface || !IsOpaqueBlendMode(Resource.GetBlendMode()) || (Resource.GetShadingModels().IsLit() && !Resource.GetShadingModels().HasOnlyShadingModel(MSM_DefaultLit)))
			{
				Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, Property);
			}
			else
			{
				Ret = FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, Property);
			}
			break;
		case MP_ShadingModel:
			Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, Property);
			break;
		case MP_MaterialAttributes:
			Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, Property);
			break;

		default:
			Ret = MaterialInterface->GetPartial<FMaterialInterfaceBuildData>().CompileProperty(Compiler, Property);
	};
	
	EMaterialValueType AttributeType = FMaterialAttributeDefinitionMap::GetValueType(Property);

	if (Ret != INDEX_NONE)
	{
		FMaterialUniformExpression* Expression = Compiler->GetParameterUniformExpression(Ret);

		if (Expression && Expression->IsConstant())
		{
			// Where possible we want to preserve constant expressions allowing default value checks
			EMaterialValueType ResultType = Compiler->GetParameterType(Ret);
			EMaterialValueType ExactAttributeType = (AttributeType == MCT_Float) ? MCT_Float1 : AttributeType;
			EMaterialValueType ExactResultType = (ResultType == MCT_Float) ? MCT_Float1 : ResultType;

			if (ExactAttributeType == ExactResultType)
			{
				return Ret;
			}
			else if (ResultType == MCT_Float || (ExactAttributeType == MCT_Float1 && ResultType & MCT_Float))
			{
				return Compiler->ComponentMask(Ret, true, ExactAttributeType >= MCT_Float2, ExactAttributeType >= MCT_Float3, ExactAttributeType >= MCT_Float4);
			}
		}
	}

	// MaterialAttributes are expected to give a void statement, don't need to cast that
	if (Property != MP_MaterialAttributes)
	{
		// Output should always be the right type for this property
		Ret = Compiler->ForceCast(Ret, AttributeType);
	}
	return Ret;
	}

	static int32 CompileCustomAttribute(const FMaterialResource& Resource, const FGuid& AttributeID, FMaterialCompiler* Compiler)
	{
		return Resource.Material->GetPartial<FMaterialInterfaceBuildData>().CompilePropertyEx(Compiler, AttributeID);
	}

	// See IMaterialBuildEngineHost::ApplyPostPropagateFixups.
	static void ApplyPostPropagateFixups(UMaterial& Material)
	{
		const int32 FortMainVer = Material.GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID);

		if (Substrate::IsSubstrateEnabled())
		{
			FMaterialBuildEngineFixups::ConvertLegacySubstrateSlabs(Material, FortMainVer);

			// Substrate materials conversion needs to be done after expressions are cached, otherwise material function won't have
			// valid inputs in certain cases
			if (FMaterialBuildEngineFixups::ConvertToSubstrate(Material, true /*bAllowEmptyMaterialUpdate*/, false /*bRequestedByUser*/))
			{
				// Call PropagateDataToMaterialProxy in order to propagate Subsurface profiles and specular profiles data to the material proxy
				Material.PropagateDataToMaterialProxy();
			}
		}

		// Reads the material's expressions, so it runs after they are cached and converted above. The walk includes the layers
		// and blends of material attribute layers nodes.
		FMaterialBuildEngineData& BuildData = Material.GetPartial<FMaterialBuildEngineData>();
		Material.GetPartial<FMaterialEditorEvents>().UpdateUsedWithVolumetricCloud(Material.GetLinkerCustomVersion(FUE5MainStreamObjectVersion::GUID),
			[&BuildData](TFunctionRef<bool(UMaterialExpression*)> Predicate)
			{
				BuildData.ForEachExpressionInMaterialAndFunctions(Predicate);
			});
	}

	static void PostEditChangePropertyInternal(UMaterial& Material, FPropertyChangedEvent& PropertyChangedEvent, FMaterialBuildEngineData::EPostEditChangeEffectOnShaders EffectOnShaders)
	{
	// Native callers can skip PreEditChange. Record cancellation before callbacks can read modified source; preserve duplicate handling below.
	if (PropertyChangedEvent.ChangeType != EPropertyChangeType::Duplicate)
	{
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Material);
	}

	// PreEditChange is not enforced to be called before PostEditChange.
	// CacheResourceShadersForRendering if called will cause a rendering thread race condition with a debug mechanism (bDeletedThroughDeferredCleanup) if there is no flush or
	// FMaterialUpdateContext present.
	FlushRenderingCommands();

	Material.UMaterialInterface::PostEditChangeProperty(PropertyChangedEvent);

	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;

	// Duplicate notifications bypass recompilation below. Finish any remaining pending cache; edits that notified PreEditChange were already cancelled.
	if (PropertyChangedEvent.ChangeType == EPropertyChangeType::Duplicate)
	{
		Material.FinishPendingShaderMaps();
	}

	//Cancel any current compilation jobs that are in flight for this material.
	Material.CancelOutstandingCompilation();

	const UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();

	if (Substrate::IsSubstrateEnabled() && FMaterialBuildEngineFixups::ShouldAllowSubstrateReset(EditorOnly))
	{
		// If a modification is made to the material, revert the auto-conversion version, to mark the material as 'edited'
		const bool bResetConversionVersion = PropertyThatChanged != nullptr || PropertyChangedEvent.ChangeType != EPropertyChangeType::Unspecified;
		if (bResetConversionVersion && EditorOnly)
		{
			Material.GetEditorOnlyData()->ResetSubstrateConversionVersion();
		}

		// Apply Substrate material conversion if needed.
		// For imported materials, the conversion won't happen during the PostLoad() phase. 
		// Usually material importers create material by code, and then calls PostEditChange(), which calls PostEditChangeProperty()
		// This late conversion ensures that imported materials are converted properly with Substrate.
		if (!FMaterialBuildEngineFixups::IsMaterialAlreadyConvertedToSubstrate(&Material, EditorOnly))
		{
			FMaterialBuildEngineFixups::ConvertToSubstrate(Material, false /*bAllowEmptyMaterialUpdate*/, false /*bRequestedByUser*/);
		}
	}

	// Check for distortion in material 
	Material.bUsesDistortion = Material.RefractionMethod != RM_None;

	// If BLEND_TranslucentColoredTransmittance is selected while Substrate is not enabled, force BLEND_Translucent blend mode
	if (!Substrate::IsSubstrateEnabled() && Material.BlendMode == BLEND_TranslucentColoredTransmittance)
	{
		Material.BlendMode = BLEND_Translucent;
	}

	bool bRequiresCompilation = true;
	if( PropertyThatChanged ) 
	{
		// Don't recompile the material if we only changed the PhysMaterial property.
		if (PropertyThatChanged->GetName() == TEXT("PhysMaterial") || PropertyThatChanged->GetName() == TEXT("PhysMaterialMask") || PropertyThatChanged->GetName() == TEXT("PhysicalMaterialMap"))
		{
			bRequiresCompilation = false;
		}
	}

	Material.TranslucencyDirectionalLightingIntensity = FMath::Clamp(Material.TranslucencyDirectionalLightingIntensity, .1f, 10.0f);

	// Don't want to recompile after a duplicate because it's just been done by PostLoad, nor during interactive changes to prevent constant recompilation while spinning properties.
	if( PropertyChangedEvent.ChangeType == EPropertyChangeType::Duplicate || PropertyChangedEvent.ChangeType == EPropertyChangeType::Interactive )
	{
		bRequiresCompilation = false;
	}
	
	if (bRequiresCompilation)
	{
		Material.UpdateCachedExpressionData();

		// When redirecting an object pointer, we trust that the DDC hash will detect the change and that we don't need to force a recompile.
		const bool bRegenerateId = PropertyChangedEvent.ChangeType != EPropertyChangeType::Redirected && EffectOnShaders != FMaterialBuildEngineData::EPostEditChangeEffectOnShaders::DoesNotInvalidate;
		Material.CacheResourceShadersForRendering(bRegenerateId, EMaterialShaderPrecompileMode::None);

		// Ensure that the ReferencedTextureGuids array is up to date.
		if (GIsEditor)
		{
			Material.UpdateLightmassTextureTracking();
		}

		// Ensure that any components with static elements using this material have their render state recreated
		// so changes are propagated to them. The preview material is only applied to the preview mesh component,
		// and that reregister is handled by the material editor.
		if (!Material.bIsPreviewMaterial && !Material.bIsFunctionPreviewMaterial && !Material.bIsMaterialEditorStatsMaterial)
		{
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}
	}

	// The edit is done, unless interactive, so the caches its notifications cancelled can begin again: those of this material if it
	// did not recompile above, and those of its instances.
	if (PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive)
	{
		FMaterialAsyncCacheTracker::Get().RecacheCancelledFor(Material);
	}

	// needed for UMaterial as it doesn't have the InitResources() override where this is called
	Material.PropagateDataToMaterialProxy();

	// many property changes can require rebuild of graph so always mark as changed
	// not interested in PostEditChange calls though as the graph may have instigated it
	if (PropertyThatChanged && Material.GetPartial<FMaterialGraphData>().MaterialGraph)
	{
		UE::MaterialBuild::GetEngineHost().RebuildMaterialGraph(Material);
	}
	}

	static void AllMaterialsCacheResourceShadersForRendering(bool bUpdateProgressDialog, bool bCacheAllRemainingShaders)
	{
		FScopedSlowTask SlowTask(100.f, NSLOCTEXT("Engine", "CacheMaterialShadersMessage", "Caching material shaders"), true);
		if (bUpdateProgressDialog)
		{
			SlowTask.Visibility = ESlowTaskVisibility::ForceVisible;
			SlowTask.MakeDialog();
		}

		TArray<UObject*> MaterialArray;
		GetObjectsOfClass(UMaterial::StaticClass(), MaterialArray, true, RF_ClassDefaultObject, EInternalObjectFlags::None);
		float TaskIncrement = (float)100.0f / MaterialArray.Num();

		// ensure default materials are cached first. Default materials must be available to fallback to during async compile.
		MaterialArray.Sort([](const UObject& L, const UObject& R)
		{
			return ((const UMaterial&)L).IsDefaultMaterial() > ((const UMaterial&)R).IsDefaultMaterial();
		});

		// Default materials are cached completely first, then every other material begins so their translation DDC lookups overlap, and finishes as they complete.
		const EMaterialShaderPrecompileMode PrecompileMode = bCacheAllRemainingShaders ? EMaterialShaderPrecompileMode::Default : EMaterialShaderPrecompileMode::None;

		const int32 NumDefaultMaterials = (int32)Algo::CountIf(MaterialArray, [](const UObject* MaterialObj) { return ((const UMaterial*)MaterialObj)->IsDefaultMaterial(); });

		MaterialTranslation::CacheMaterialsForBulkRecompile(MaterialArray.Num(), NumDefaultMaterials,
			[&MaterialArray, PrecompileMode](int32 MaterialIndex)
			{
				((UMaterial*)MaterialArray[MaterialIndex])->BeginCacheResourceShadersForRendering(false, PrecompileMode);
			},
			[&MaterialArray, &SlowTask, bUpdateProgressDialog, TaskIncrement](int32 MaterialIndex)
			{
				((UMaterial*)MaterialArray[MaterialIndex])->FinishCacheResourceShadersForRendering();

				if (bUpdateProgressDialog)
				{
					SlowTask.EnterProgressFrame(TaskIncrement);
				}
			});
	}
#else
	static void AllMaterialsCacheResourceShadersForRendering(bool bCacheAllRemainingShaders)
	{
		TArray<UObject*> MaterialArray;
		GetObjectsOfClass(UMaterial::StaticClass(), MaterialArray, true, RF_ClassDefaultObject, EInternalObjectFlags::None);

		// ensure default materials are cached first. Default materials must be available to fallback to during async compile.
		MaterialArray.Sort([](const UObject& L, const UObject& R)
		{
			return ((const UMaterial&)L).IsDefaultMaterial() > ((const UMaterial&)R).IsDefaultMaterial();
		});

		for (UObject* MaterialObj : MaterialArray)
		{
			UMaterial* Material = (UMaterial*)MaterialObj;
			Material->CacheResourceShadersForRendering(false, bCacheAllRemainingShaders ? EMaterialShaderPrecompileMode::Default : EMaterialShaderPrecompileMode::None);
		}
	}
#endif // WITH_EDITOR
};

#if WITH_EDITOR
void FMaterialBuildEngineFixups::ApplyPostPropagateFixups(UMaterial& Material)
{
	FMaterialBuildAccess::ApplyPostPropagateFixups(Material);
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
#if WITH_EDITOR
void FMaterialResource_GatherCustomOutputExpressionsImpl(const FMaterialResource& Resource, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs)
{
	FMaterialBuildAccess::GatherCustomOutputExpressions(Resource, OutCustomOutputs);
}

void FMaterialResource_GatherExpressionsForCustomInterpolatorsImpl(const FMaterialResource& Resource, TArray<UMaterialExpression*>& OutExpressions)
{
	FMaterialBuildAccess::GatherExpressionsForCustomInterpolators(Resource, OutExpressions);
}
#endif // WITH_EDITOR

void Material_AddBuildDataReferencedObjectsImpl(UMaterial& Material, FReferenceCollector& Collector)
{
	Collector.AddReferencedObject(Material.GetPartial<FMaterialGraphData>().MaterialGraph, &Material);
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
int32 FMaterialResource_CompilePropertyAndSetMaterialPropertyImpl(const FMaterialResource& Resource, EMaterialProperty Property, FMaterialCompiler* Compiler, EShaderFrequency OverrideShaderFrequency, bool bUsePreviousFrameTime)
{
	return FMaterialBuildAccess::CompilePropertyAndSetMaterialProperty(Resource, Property, Compiler, OverrideShaderFrequency, bUsePreviousFrameTime);
}

int32 FMaterialResource_CompileCustomAttributeImpl(const FMaterialResource& Resource, const FGuid& AttributeID, FMaterialCompiler* Compiler)
{
	return FMaterialBuildAccess::CompileCustomAttribute(Resource, AttributeID, Compiler);
}

bool Material_CanEditChangeImpl(const UMaterial& Material, const FProperty* InProperty)
{
	return FMaterialBuildEngineFixups::CanEditChange(Material, InProperty);
}

void Material_PostEditChangePropertyImpl(UMaterial& Material, FPropertyChangedEvent& PropertyChangedEvent)
{
	FMaterialBuildAccess::PostEditChangePropertyInternal(Material, PropertyChangedEvent, FMaterialBuildEngineData::EPostEditChangeEffectOnShaders::Default);
}

// The root material inputs compiled with the property default: an inline constant where the property allows one, else
// the connected expression, else the attribute default cast to the input's type.
static int32 CompileRootInputWithDefault(FColorMaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	const bool bValidPropertyForInlineConstant = MaterialTranslation::IsValidPropertyForInlineConst(Property);

	if (Input.UseConstant && bValidPropertyForInlineConstant)
	{
		// TWOSIDEDFOLIAGE_SUBSURFACECOLOR_HACK
		// For TwoSidedFoliage we default SubsurfaceColor to (0,0,0).
		// When the inline constant is the generic SubsurfaceColor default (1,1,1) then apply the modified default value.
		if (Property == MP_SubsurfaceColor &&
			Compiler.GetCompiledShadingModels().HasShadingModel(MSM_TwoSidedFoliage) &&
			FLinearColor(Input.Constant.R, Input.Constant.G, Input.Constant.B, 0.f) == FLinearColor(FMaterialAttributeDefinitionMap::GetDefaultValue(MP_SubsurfaceColor)))
		{
			return Compiler.Constant3(0.f, 0.f, 0.f);
		}

		return Compiler.Constant3(Input.Constant.R, Input.Constant.G, Input.Constant.B);
	}
	else if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}

	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_Float3);
}

static int32 CompileRootInputWithDefault(FScalarMaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	const bool bValidPropertyForInlineConstant = MaterialTranslation::IsValidPropertyForInlineConst(Property);

	if (Input.UseConstant && bValidPropertyForInlineConstant)
	{
		return Compiler.Constant(Input.Constant);
	}
	else if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}

	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_Float1);
}

static int32 CompileRootInputWithDefault(FShadingModelMaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}

	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_ShadingModel, MFCF_ExactMatch);
}

static int32 CompileRootInputWithDefault(FSubstrateMaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}

	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_Substrate);
}

static int32 CompileRootInputWithDefault(FVectorMaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	const bool bValidPropertyForInlineConstant = MaterialTranslation::IsValidPropertyForInlineConst(Property);

	if (Input.UseConstant && bValidPropertyForInlineConstant)
	{
		return Compiler.Constant3(Input.Constant.X, Input.Constant.Y, Input.Constant.Z);
	}
	else if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}
	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_Float3);
}

static int32 CompileRootInputWithDefault(FVector2MaterialInput& Input, FMaterialCompiler& Compiler, EMaterialProperty Property)
{
	const bool bValidPropertyForInlineConstant = MaterialTranslation::IsValidPropertyForInlineConst(Property);

	if (Input.UseConstant && bValidPropertyForInlineConstant)
	{
		return Compiler.Constant2(Input.Constant.X, Input.Constant.Y);
	}
	else if (Input.Expression)
	{
		int32 ResultIndex = Input.Compile(&Compiler);
		if (ResultIndex != INDEX_NONE)
		{
			return ResultIndex;
		}
	}

	return Compiler.ForceCast(FMaterialAttributeDefinitionMap::CompileDefaultExpression(&Compiler, Property), MCT_Float2);
}

int32 Material_CompilePropertyExImpl(UMaterial& Material, FMaterialCompiler* Compiler, const FGuid& AttributeID)
{
	const EMaterialProperty Property = FMaterialAttributeDefinitionMap::GetProperty(AttributeID);
	UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();

	if( Material.bUseMaterialAttributes && MP_DiffuseColor != Property && MP_SpecularColor != Property && MP_FrontMaterial != Property)
	{
		return EditorOnly->MaterialAttributes.CompileWithDefault(Compiler, AttributeID);
	}

	switch (Property)
	{
		case MP_Opacity:				return CompileRootInputWithDefault(EditorOnly->Opacity, *Compiler, Property);
		case MP_OpacityMask:			return CompileRootInputWithDefault(EditorOnly->OpacityMask, *Compiler, Property);
		case MP_Metallic:				return CompileRootInputWithDefault(EditorOnly->Metallic, *Compiler, Property);
		case MP_Specular:				return CompileRootInputWithDefault(EditorOnly->Specular, *Compiler, Property);
		case MP_Roughness:				return CompileRootInputWithDefault(EditorOnly->Roughness, *Compiler, Property);
		case MP_Anisotropy:				return CompileRootInputWithDefault(EditorOnly->Anisotropy, *Compiler, Property);
		case MP_CustomData0:			return CompileRootInputWithDefault(EditorOnly->ClearCoat, *Compiler, Property);
		case MP_CustomData1:			return CompileRootInputWithDefault(EditorOnly->ClearCoatRoughness, *Compiler, Property);
		case MP_AmbientOcclusion:		return CompileRootInputWithDefault(EditorOnly->AmbientOcclusion, *Compiler, Property);
		case MP_Refraction:				return CompileRootInputWithDefault(EditorOnly->Refraction, *Compiler, Property);
		case MP_EmissiveColor:			return CompileRootInputWithDefault(EditorOnly->EmissiveColor, *Compiler, Property);
		case MP_BaseColor:				return CompileRootInputWithDefault(EditorOnly->BaseColor, *Compiler, Property);
		case MP_SubsurfaceColor:		return CompileRootInputWithDefault(EditorOnly->SubsurfaceColor, *Compiler, Property);
		case MP_Tangent:				return CompileRootInputWithDefault(EditorOnly->Tangent, *Compiler, Property);
		case MP_WorldPositionOffset:	return CompileRootInputWithDefault(EditorOnly->WorldPositionOffset, *Compiler, Property);
		case MP_Displacement:			return CompileRootInputWithDefault(EditorOnly->Displacement, *Compiler, Property);
		case MP_PixelDepthOffset:		return CompileRootInputWithDefault(EditorOnly->PixelDepthOffset, *Compiler, Property);
		case MP_ShadingModel:			return CompileRootInputWithDefault(EditorOnly->ShadingModelFromMaterialExpression, *Compiler, Property);
		case MP_SurfaceThickness:		return CompileRootInputWithDefault(EditorOnly->SurfaceThickness, *Compiler, Property);
		case MP_FrontMaterial:			return CompileRootInputWithDefault(EditorOnly->FrontMaterial, *Compiler, Property);

		case MP_Normal:
			// If material is not using tangent space normals, and nothing is connected to the normal pin,
			// instead of setting the normal to the constant use the vertex normal.
			if (!Material.bTangentSpaceNormal && EditorOnly->Normal.UseConstant)
			{
				return Compiler->VertexNormal();
			}
			return CompileRootInputWithDefault(EditorOnly->Normal, *Compiler, Property);

		default:
			if (Property >= MP_CustomizedUVs0 && Property <= MP_CustomizedUVs7)
			{
				const int32 TextureCoordinateIndex = Property - MP_CustomizedUVs0;

				if (TextureCoordinateIndex < Material.NumCustomizedUVs && EditorOnly->CustomizedUVs[TextureCoordinateIndex].Expression)
				{
					return CompileRootInputWithDefault(EditorOnly->CustomizedUVs[TextureCoordinateIndex], *Compiler, Property);
				}
				else
				{
					// The user did not customize this UV, pass through the vertex texture coordinates
					return Compiler->TextureCoordinate(TextureCoordinateIndex, false, false);
				}
			}
		
	}

	check(0);
	return INDEX_NONE;
}

void Material_PreSaveEditorImpl(UMaterial& Material, FObjectPreSaveContext ObjectSaveContext)
{
	// Saves the shader map derived data (e.g. Lightmass texture GUIDs), which is deferred while the shader map is pending.
	Material.FinishPendingShaderMaps();
	// Even where FinishPendingShaderMaps defers by design (inside a completion or recache), saving would persist stale data.
	FMaterialAsyncCacheTracker::Get().CheckFinished(Material, TEXT("PreSave"));
}
#endif // WITH_EDITOR

} // namespace UE::Materials::Private

void UE::Materials::FMaterialShaderRecache::CacheAllMaterials(bool bUpdateProgressDialog, bool bCacheAllRemainingShaders)
{
#if WITH_EDITOR
	Private::FMaterialBuildAccess::AllMaterialsCacheResourceShadersForRendering(bUpdateProgressDialog, bCacheAllRemainingShaders);
#else
	Private::FMaterialBuildAccess::AllMaterialsCacheResourceShadersForRendering(bCacheAllRemainingShaders);
#endif
}

#if WITH_EDITOR
// Materials and instances loaded while the process could not render cached no shaders for it.
static UE::RenderCore::FOnRenderingAvailableRegistration GMaterialShadersRenderingAvailable(ERenderingAvailablePhase::Resources, []()
{
	UE::Materials::FMaterialShaderRecache::CacheAllMaterials();
	UE::Materials::FMaterialShaderRecache::CacheAllMaterialInstances();
});
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
bool FMaterialEngineExtension::UpdateLightmassTextureTracking()
{
	UMaterial& Material = GetOwner();
	bool bTexturesHaveChanged = false;
	TArray<UTexture*> UsedTextures;
	TArray<FGuid>& ReferencedTextureGuids = Material.GetPartial<FMaterialBuildData>().ReferencedTextureGuids;

	Material.GetUsedTextures(UsedTextures);
	if (UsedTextures.Num() != ReferencedTextureGuids.Num())
	{
		bTexturesHaveChanged = true;
		// Just clear out all the guids and the code below will
		// fill them back in...
		ReferencedTextureGuids.Empty(UsedTextures.Num());
		ReferencedTextureGuids.AddZeroed(UsedTextures.Num());
	}

	for (int32 CheckIdx = 0; CheckIdx < UsedTextures.Num(); CheckIdx++)
	{
		UTexture* Texture = UsedTextures[CheckIdx];
		if (Texture)
		{
			if (ReferencedTextureGuids[CheckIdx] != Texture->GetLightingGuid())
			{
				ReferencedTextureGuids[CheckIdx] = Texture->GetLightingGuid();
				bTexturesHaveChanged = true;
			}
		}
		else
		{
			if (ReferencedTextureGuids[CheckIdx] != FGuid(0, 0, 0, 0))
			{
				ReferencedTextureGuids[CheckIdx] = FGuid(0, 0, 0, 0);
				bTexturesHaveChanged = true;
			}
		}
	}

	return bTexturesHaveChanged;
}

bool FMaterialEngineExtension::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
#if WITH_EDITOR
	// Without the editor a material has no function call or layer expressions to follow
	for (UMaterialExpression* Expression : GetOwner().GetPartial<FMaterialBuildData>().GetExpressions())
	{
		if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
		{
			if (!FunctionCall->IterateDependentFunctions(Predicate))
			{
				return false;
			}
		}
		else if (UMaterialExpressionMaterialAttributeLayers* Layers = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
		{
			if (!Layers->IterateDependentFunctions(Predicate))
			{
				return false;
			}
		}
	}
#endif // WITH_EDITOR
	return true;
}

bool FMaterialEngineExtension::IsFrontMaterialConnected(bool bCheckRefractionMismatch) const
{
#if WITH_EDITOR
	const UMaterial& Material = GetOwner();
	const UMaterialEditorOnlyData* EditorOnly = Material.GetEditorOnlyData();
	if (!EditorOnly)
	{
		return false;
	}
	if (bCheckRefractionMismatch)
	{
		ensureMsgf(!(EditorOnly->Refraction.IsConnected() && !Material.GetCachedExpressionData().IsPropertyConnected(MP_Refraction)),
			TEXT("GetCachedExpressionData() says refraction isn't connected, but GetEditorOnlyData() says it is"));
	}
	return EditorOnly->FrontMaterial.IsConnected();
#else
	return false;
#endif
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
bool FMaterialEngineExtension::GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures, TArray<FName>* OutTextureParamNames, FStaticParameterSet* InStaticParameterSet, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality)
{
	TArray<UMaterialExpression*> ChainExpressions;
	if (GetOwner().GetPartial<FMaterialBuildEngineData>().GetExpressionsInPropertyChain(InProperty, ChainExpressions, InStaticParameterSet, InFeatureLevel, InQuality) == true)
	{
		// Extract the texture and texture parameter expressions...
		for (int32 ExpressionIdx = 0; ExpressionIdx < ChainExpressions.Num(); ExpressionIdx++)
		{
			UMaterialExpression* MatExp = ChainExpressions[ExpressionIdx];
			if (MatExp != nullptr)
			{
				// Is it a texture sample or texture parameter sample?
				UMaterialExpressionTextureBase* TextureSampleExp = Cast<UMaterialExpressionTextureBase>(MatExp);
				if (TextureSampleExp != nullptr)
				{
					// Check the default texture...
					if (TextureSampleExp->Texture != nullptr)
					{
						OutTextures.Add(TextureSampleExp->Texture);
					}

					if (OutTextureParamNames != nullptr)
					{
						// If the expression is a parameter, add it's name to the texture names array
						UMaterialExpressionTextureSampleParameter* TextureSampleParamExp = Cast<UMaterialExpressionTextureSampleParameter>(MatExp);
						if (TextureSampleParamExp != nullptr)
						{
							OutTextureParamNames->AddUnique(TextureSampleParamExp->ParameterName);
						}
					}
				}
			}
		}

		return true;
	}

	return false;
}

bool FMaterialEngineExtension::SetMaterialUsageEditor(int32 UsageInt)
{
	UMaterial& Material = GetOwner();
	const EMaterialUsage Usage = static_cast<EMaterialUsage>(UsageInt);
	// For materials which do not have their bUsedWith____ correctly set the DefaultMaterial<type> should be used in game
	// Leaving this GIsEditor ensures that in game on PC will not look different than on the Consoles as we will not be compiling shaders on the fly
	//
	// Using FApp::IsGame is not enough, during UWorld::SendAllEndOfFrameUpdates() it returns false even it PIE is running.
	// Ideally, FApp::IsGame should be revisited, but to avoid causing regressions, we also check IsPlayingSessionInEditor.
	const bool bIsGame = FApp::IsGame() || UE::MaterialBuild::GetEngineHost().IsPlayingSessionInEditor();
	if (GIsEditor && !bIsGame && Material.bAutomaticallySetUsageInEditor)
	{
		check(IsInGameThread());
		//Do not warn the user during automation testing
		if (!GIsAutomationTesting)
		{
			UE_LOGF(LogMaterial, Display, "Material %ls needed to set usage flag %ls", *Material.GetPathName(), *Material.GetUsageName(Usage));
		}

		// No Modify or PreEditChange runs on this path, and the pending caches of the material and of its instances read the
		// cached expression data, the usage flag and the state id written below.
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Material);

		// Scripted graph edits (MaterialEditingLibrary) don't run PostEditChange, so the cached
		// expression data can be stale here — and it feeds the shader map id we're about to compile against.
		Material.UpdateCachedExpressionData();

		// Open a material update context so this material can be modified safely.
		{
			FMaterialUpdateScope UpdateContext(
				// We need to sync with the rendering thread but don't reregister components
				// because SetMaterialUsage may be called during registration!
				EMaterialUpdateOptions::SyncWithRenderingThread
			);
			UpdateContext.AddMaterial(&Material);

			// If the flag is missing in the editor, set it, and recompile shaders.
			Material.SetUsageByFlag(Usage, true);

			// Mutate the Id deterministically per usage, so an unsaved material keeps the same Id in every session
			FGuid UsageTransformationGuid(0x3BD47C08u, 0x91E25AF6u, 0x6A80D13Bu, 0xE49C72D5u);
			UsageTransformationGuid.D ^= static_cast<uint32>(Usage) * 0x9E3779B9u;
			Material.ReleaseResourcesAndMutateDDCKey(UsageTransformationGuid);
			Material.CacheResourceShadersForRendering(false);
		}

		// Mark the package dirty so that hopefully it will be saved with the new usage flag.
		// This is important because the only way an artist can fix an infinite 'compile on load' scenario is by saving with the new usage flag
		if (!Material.MarkPackageDirty())
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("Material"), FText::FromString(Material.GetPathName()));
			Arguments.Add(TEXT("Usage"), FText::FromString(*Material.GetUsageName(Usage)));
			TSharedRef<FTokenizedMessage> Message = FMessageLog("MapCheck").Warning()
				->AddToken(FUObjectToken::Create(&Material));

			const UPackage* Package = Material.GetPackage();
			if (Package && Package->bIsCookedForEditor)
			{
				// A cooked package can never be dirtied or saved, so a fix action would do nothing.
				Message->AddToken(FTextToken::Create(FText::Format(LOCTEXT("MapCheck_SetMaterialUsagePrebuilt", "Material {Material} is missing the usage flag {Usage}. This prebuilt asset cannot be edited or saved in this editor, so the flag applies to this session only and the material may not render correctly when run outside the editor."), Arguments)));
			}
			else
			{
				// Dirtying is refused during package load, undo/redo and reload; the fix action lets the user mark the package dirty afterwards.
				Message->AddToken(FTextToken::Create(FText::Format(LOCTEXT("MapCheck_SetMaterialUsage", "Material {Material} was missing the usage flag {Usage}. If the material asset is not re-saved, it may not render correctly when run outside the editor."), Arguments)))
					->AddToken(FActionToken::Create(LOCTEXT("MapCheck_FixMaterialUsage", "Fix"), LOCTEXT("MapCheck_FixMaterialUsage_Desc", "Click to set the usage flag correctly and mark the asset file as needing to be saved."), FOnActionTokenExecuted::CreateUObject(&Material, &UMaterial::FixupMaterialUsageAfterLoad), true));
			}
			FMessageLog("MapCheck").Open(EMessageSeverity::Warning);
		}

		// Notify any open material editors.
		UE::MaterialBuild::GetEngineHost().OnMaterialUsageFlagsChanged(Material, Usage);
		return true;
	}
	else
	{
		const uint32 UsageFlagBit = (1u << Usage);
		if ((Material.UsageFlagWarnings & UsageFlagBit) == 0)
		{
			UE_LOGF(LogMaterial, Warning, "Material %ls missing usage flag %ls! Default Material will be used in game.", *Material.GetPathName(), *Material.GetUsageName(Usage));

			if (Material.bAutomaticallySetUsageInEditor)
			{
				UE_LOGF(LogMaterial, Warning, "     The material will recompile every editor launch until resaved.");
			}

			Material.UsageFlagWarnings |= UsageFlagBit;
		}

		// Return failure if the flag is missing in game, since compiling shaders in game is not supported on some platforms.
		return false;
	}
}

void FMaterialEngineExtension::RebuildShadingModelField()
{
	GetOwner().GetPartial<FMaterialBuildEngineData>().RebuildShadingModelField();
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialInterfaceBuildData::CompilePropertyEx(FMaterialCompiler* Compiler, const FGuid& AttributeID)
{
	UMaterialInterface& Owner = GetOwner();
	if (UMaterial* Material = Cast<UMaterial>(&Owner))
	{
		return UE::Materials::Private::Material_CompilePropertyExImpl(*Material, Compiler, AttributeID);
	}
	if (UMaterialInstance* Instance = Cast<UMaterialInstance>(&Owner))
	{
		return Instance->Parent ? Instance->Parent->GetPartial<FMaterialInterfaceBuildData>().CompilePropertyEx(Compiler, AttributeID) : INDEX_NONE;
	}
	return INDEX_NONE;
}

void FMaterialInterfaceBuildData::AnalyzeMaterialProperty(EMaterialProperty InProperty, int32& OutNumTextureCoordinates, bool& bOutRequiresVertexData)
{
	FMaterialAnalysisResult Result;
	AnalyzeMaterialPropertyEx(InProperty, Result);

	OutNumTextureCoordinates = Result.TextureCoordinates.FindLast(true) + 1;
	bOutRequiresVertexData = Result.bRequiresVertexData;
}

void FMaterialInterfaceBuildData::AnalyzeMaterialPropertyEx(EMaterialProperty InProperty, FMaterialAnalysisResult& OutResult)
{
	OutResult = FMaterialAnalysisResult();

	MIR::FModule Module;
	if (MaterialTranslation::BuildMaterialModule(GetOwner(), GMaxRHIShaderPlatform, Module, /*bForceRecompileIfMissing=*/true))
	{
		MaterialTranslation::AnalyzeMaterialProperty(Module, InProperty, OutResult);
	}
}

void FMaterialInterfaceBuildData::AnalyzeMaterialCustomOutput(UMaterialExpressionCustomOutput* InCustomOutput, int32 InOutputIndex, FMaterialAnalysisResult& OutResult)
{
	OutResult = FMaterialAnalysisResult();
	if (!InCustomOutput)
	{
		return;
	}

	MIR::FModule Module;
	if (MaterialTranslation::BuildMaterialModule(GetOwner(), GMaxRHIShaderPlatform, Module, /*bForceRecompileIfMissing=*/true))
	{
		MaterialTranslation::AnalyzeMaterialCustomOutput(Module, InCustomOutput->GetFunctionName(), InOutputIndex, OutResult);
	}
}

bool FMaterialInterfaceBuildData::IsTextureReferencedByProperty(EMaterialProperty InProperty, const UTexture* InTexture)
{
	if (!InTexture)
	{
		return false;
	}

	UMaterialInterface& Material = GetOwner();
	MIR::FModule Module;
	if (!MaterialTranslation::BuildMaterialModule(Material, GMaxRHIShaderPlatform, Module))
	{
		return false;
	}

	return MaterialTranslation::IsTextureReferencedByProperty(Module, InProperty, InTexture, &Material);
}

bool FMaterialInterfaceBuildData::ShouldForcePlanePreview()
{
	return UE::Materials::Private::FMaterialBuildEngineFixups::ShouldForcePlanePreview(GetOwner());
}

bool FMaterialInterfaceBuildData::GetGroupSortPriority(const FString& InGroupName, int32& OutSortPriority) const
{
	const UMaterial* BaseMaterial = GetOwner().GetMaterial();
	const UMaterialEditorOnlyData* LocalData = BaseMaterial ? BaseMaterial->GetEditorOnlyData() : nullptr;
	if (LocalData)
	{
		const FParameterGroupData* ParameterGroupDataElement = LocalData->ParameterGroupData.FindByPredicate([&InGroupName](const FParameterGroupData& DataElement)
		{
			return InGroupName == DataElement.GroupName;
		});
		if (ParameterGroupDataElement != nullptr)
		{
			OutSortPriority = ParameterGroupDataElement->GroupSortPriority;
			return true;
		}
	}
	return false;
}

void FMaterialBuildEngineData::PostEditChangePropertyInternal(FPropertyChangedEvent& PropertyChangedEvent, EPostEditChangeEffectOnShaders EffectOnShaders)
{
	UE::Materials::Private::FMaterialBuildAccess::PostEditChangePropertyInternal(GetOwner(), PropertyChangedEvent, EffectOnShaders);
}
#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
