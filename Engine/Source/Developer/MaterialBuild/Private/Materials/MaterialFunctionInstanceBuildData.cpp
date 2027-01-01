// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInstanceBuildData.h"

#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticComponentMaskParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "RenderAssetsLogs.h"
#include "UObject/UObjectIterator.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionInstanceBuildData)

#if WITH_EDITOR
namespace MaterialFunctionInstanceBuildData_Private
{
	/** Returns InInstance if it is final, else its nearest final function instance ancestor, else null. */
	static UMaterialFunctionInstance const* FindFinalInstance(UMaterialFunctionInstance const* InInstance)
	{
		// Bounded walk, a corrupt parent chain can loop
		TArray<UMaterialFunctionInstance const*, TInlineAllocator<8>> Visited;
		for (UMaterialFunctionInstance const* Instance = InInstance; Instance && !Visited.Contains(Instance); Instance = Cast<UMaterialFunctionInstance>(Instance->Parent))
		{
			if (Instance->bFinal)
			{
				return Instance;
			}
			Visited.Add(Instance);
		}
		return nullptr;
	}

	/** Moves the entries of InOutParameters flagged as overrides to OutStashedParameters, or removes them when it is null. */
	template <typename ParameterType>
	static void RemoveStaticOverrides(TArray<ParameterType>& InOutParameters, TArray<ParameterType>* OutStashedParameters)
	{
		for (int32 ParameterIndex = InOutParameters.Num() - 1; ParameterIndex >= 0; --ParameterIndex)
		{
			if (!InOutParameters[ParameterIndex].bOverride)
			{
				continue;
			}
			if (OutStashedParameters)
			{
				OutStashedParameters->Insert(MoveTemp(InOutParameters[ParameterIndex]), 0);
			}
			InOutParameters.RemoveAt(ParameterIndex);
		}
	}

	/** Moves InOutStashedParameters back, replacing the entries InOutParameters has for the same parameters. */
	template <typename ParameterType>
	static void RestoreStaticOverrides(TArray<ParameterType>& InOutParameters, TArray<ParameterType>& InOutStashedParameters)
	{
		for (ParameterType& StashedParameter : InOutStashedParameters)
		{
			InOutParameters.RemoveAll([&StashedParameter](ParameterType const& InParameter) { return InParameter.ParameterInfo == StashedParameter.ParameterInfo; });
			InOutParameters.Add(MoveTemp(StashedParameter));
		}
		InOutStashedParameters.Reset();
	}
}

void FMaterialFunctionInstanceBuildData::OverrideMaterialInstanceParameterValues(UMaterialInstance* Instance) const
{
	const UMaterialFunctionInstance& Owner = GetOwner();

	// Dynamic parameters
	Instance->ScalarParameterValues = Owner.ScalarParameterValues;
	Instance->VectorParameterValues = Owner.VectorParameterValues;
	Instance->DoubleVectorParameterValues = Owner.DoubleVectorParameterValues;
	Instance->TextureParameterValues = Owner.TextureParameterValues;
	Instance->TextureCollectionParameterValues = Owner.TextureCollectionParameterValues;
	Instance->RuntimeVirtualTextureParameterValues = Owner.RuntimeVirtualTextureParameterValues;
	Instance->SparseVolumeTextureParameterValues = Owner.SparseVolumeTextureParameterValues;
	Instance->ToonProfileParameterValues = Owner.ToonProfileParameterValues;
	Instance->FontParameterValues = Owner.FontParameterValues;

	// Static parameters
	FStaticParameterSet StaticParametersOverride = Instance->GetStaticParameters();
	StaticParametersOverride.StaticSwitchParameters = Owner.StaticSwitchParameterValues;
	StaticParametersOverride.EditorOnly.StaticComponentMaskParameters = Owner.StaticComponentMaskParameterValues;
	Instance->UpdateStaticPermutation(StaticParametersOverride);
}

bool FMaterialFunctionInstanceBuildData::HasStaticPermutationOverrides() const
{
	// Only entries flagged as overrides change shader code
	const UMaterialFunctionInstance& Instance = GetOwner();
	return Instance.StaticSwitchParameterValues.ContainsByPredicate([](FStaticSwitchParameter const& InParameter) { return InParameter.bOverride; })
		|| Instance.StaticComponentMaskParameterValues.ContainsByPredicate([](FStaticComponentMaskParameter const& InParameter) { return InParameter.bOverride; });
}

bool FMaterialFunctionInstanceBuildData::IsFinalOrHasFinalAncestor() const
{
	return MaterialFunctionInstanceBuildData_Private::FindFinalInstance(&GetOwner()) != nullptr;
}

UMaterialFunctionInstance const* FMaterialFunctionInstanceBuildData::FindFinalAncestor() const
{
	return MaterialFunctionInstanceBuildData_Private::FindFinalInstance(Cast<UMaterialFunctionInstance>(GetOwner().Parent));
}

bool FMaterialFunctionInstanceBuildData::EnforceFinal()
{
	using namespace MaterialFunctionInstanceBuildData_Private;

	UMaterialFunctionInstance& Instance = GetOwner();
	const bool bHasStash = HasStashedStaticPermutationOverrides();
	if (!FindFinalAncestor())
	{
		if (!bHasStash)
		{
			return false;
		}
		RestoreStaticOverrides(Instance.StaticSwitchParameterValues, FinalStashStaticSwitchParameterValues);
		RestoreStaticOverrides(Instance.StaticComponentMaskParameterValues, FinalStashStaticComponentMaskParameterValues);
		return true;
	}

	if (!HasStaticPermutationOverrides())
	{
		return false;
	}

	// With overrides already stashed these are new ones written past the editor's locks, they are dropped
	RemoveStaticOverrides(Instance.StaticSwitchParameterValues, bHasStash ? nullptr : &FinalStashStaticSwitchParameterValues);
	RemoveStaticOverrides(Instance.StaticComponentMaskParameterValues, bHasStash ? nullptr : &FinalStashStaticComponentMaskParameterValues);
	return true;
}

bool FMaterialFunctionInstanceBuildData::EnforceFinalOnDescendants()
{
	const UMaterialFunctionInstance* Owner = &GetOwner();
	bool bChanged = false;
	for (TObjectIterator<UMaterialFunctionInstance> It(RF_ClassDefaultObject); It; ++It)
	{
		UMaterialFunctionInstance* Candidate = *It;
		if (Candidate == Owner)
		{
			continue;
		}

		// Bounded walk, a corrupt parent chain can loop
		bool bBelowOwner = false;
		TArray<UMaterialFunctionInstance const*, TInlineAllocator<8>> Visited;
		for (UMaterialFunctionInstance const* Ancestor = Cast<UMaterialFunctionInstance>(Candidate->Parent); Ancestor && !bBelowOwner && !Visited.Contains(Ancestor); Ancestor = Cast<UMaterialFunctionInstance>(Ancestor->Parent))
		{
			Visited.Add(Ancestor);
			bBelowOwner = Ancestor == Owner;
		}
		if (!bBelowOwner)
		{
			continue;
		}

		FMaterialFunctionInstanceBuildData& CandidateData = Candidate->GetPartial<FMaterialFunctionInstanceBuildData>();
		const bool bHadStashedOverrides = CandidateData.HasStashedStaticPermutationOverrides();
		if (!CandidateData.EnforceFinal())
		{
			continue;
		}
		bChanged = true;

		if (CandidateData.HasStashedStaticPermutationOverrides())
		{
			UE_LOGF(LogMaterial, Warning, "Material function instance '%ls' derives from final '%ls', so its static parameter overrides are blocked.",
				*Candidate->GetPathName(), *GetPathNameSafe(CandidateData.FindFinalAncestor()));
		}
		else if (bHadStashedOverrides)
		{
			// Overrides that were put back missed the parameter renames made while they were stashed
			CandidateData.UpdateParameterSet();
		}
	}
	return bChanged;
}

bool FMaterialFunctionInstanceBuildData::HasStashedStaticPermutationOverrides() const
{
	return !FinalStashStaticSwitchParameterValues.IsEmpty() || !FinalStashStaticComponentMaskParameterValues.IsEmpty();
}

bool FMaterialFunctionInstanceBuildData::IsStaticParameterStashedForFinal(FName InParameterName) const
{
	return FinalStashStaticSwitchParameterValues.ContainsByPredicate([InParameterName](FStaticSwitchParameter const& InParameter) { return InParameter.ParameterInfo.Name == InParameterName; })
		|| FinalStashStaticComponentMaskParameterValues.ContainsByPredicate([InParameterName](FStaticComponentMaskParameter const& InParameter) { return InParameter.ParameterInfo.Name == InParameterName; });
}

bool FMaterialFunctionInstanceBuildData::ClearStashedStaticPermutationOverrides()
{
	if (!HasStashedStaticPermutationOverrides())
	{
		return false;
	}

	// No recompile, materials already compile this instance without them
	GetOwner().Modify();
	FinalStashStaticSwitchParameterValues.Reset();
	FinalStashStaticComponentMaskParameterValues.Reset();
	return true;
}

void FMaterialFunctionInstanceBuildData::UpdateParameterSet()
{
	UMaterialFunctionInstance& Instance = GetOwner();

	// Renames the value of the parameter whose GUID is Guid, if any, to Name.
	auto RenameValue = [](auto& Values, const FGuid& Guid, FName Name)
	{
		for (auto& Value : Values)
		{
			if (Value.ExpressionGUID == Guid)
			{
				Value.ParameterInfo.Name = Name;
				break;
			}
		}
	};

	if (UMaterialFunction* BaseFunction = Instance.GetBaseFunction())
	{
		// Loop through all contained parameters and update names as needed
		for (UMaterialFunctionInterface* Function : UE::MaterialBuild::GetDependenciesAndBaseFunction(*BaseFunction))
		{
			for (UMaterialExpression* FunctionExpression : Function->GetExpressions())
			{
				if (const UMaterialExpressionScalarParameter* ScalarParameter = Cast<const UMaterialExpressionScalarParameter>(FunctionExpression))
				{
					RenameValue(Instance.ScalarParameterValues, ScalarParameter->ExpressionGUID, ScalarParameter->ParameterName);
				}
				else if (const UMaterialExpressionVectorParameter* VectorParameter = Cast<const UMaterialExpressionVectorParameter>(FunctionExpression))
				{
					RenameValue(Instance.VectorParameterValues, VectorParameter->ExpressionGUID, VectorParameter->ParameterName);
				}
				else if (const UMaterialExpressionDoubleVectorParameter* DoubleVectorParameter = Cast<const UMaterialExpressionDoubleVectorParameter>(FunctionExpression))
				{
					RenameValue(Instance.DoubleVectorParameterValues, DoubleVectorParameter->ExpressionGUID, DoubleVectorParameter->ParameterName);
				}
				else if (const UMaterialExpressionTextureSampleParameter* TextureParameter = Cast<const UMaterialExpressionTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(Instance.TextureParameterValues, TextureParameter->ExpressionGUID, TextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionTextureCollectionParameter* TextureCollectionParameter = Cast<const UMaterialExpressionTextureCollectionParameter>(FunctionExpression))
				{
					RenameValue(Instance.TextureCollectionParameterValues, TextureCollectionParameter->ExpressionGUID, TextureCollectionParameter->ParameterName);
				}
				else if (const UMaterialExpressionRuntimeVirtualTextureSampleParameter* RuntimeVirtualTextureParameter = Cast<const UMaterialExpressionRuntimeVirtualTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(Instance.RuntimeVirtualTextureParameterValues, RuntimeVirtualTextureParameter->ExpressionGUID, RuntimeVirtualTextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionSparseVolumeTextureSampleParameter* SparseVolumeTextureParameter = Cast<const UMaterialExpressionSparseVolumeTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(Instance.SparseVolumeTextureParameterValues, SparseVolumeTextureParameter->ExpressionGUID, SparseVolumeTextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionSubstrateToonProfileParameter* ToonBSDFParameter = Cast<const UMaterialExpressionSubstrateToonProfileParameter>(FunctionExpression))
				{
					RenameValue(Instance.ToonProfileParameterValues, ToonBSDFParameter->ExpressionGUID, ToonBSDFParameter->ParameterName);
				}
				else if (const UMaterialExpressionFontSampleParameter* FontParameter = Cast<const UMaterialExpressionFontSampleParameter>(FunctionExpression))
				{
					RenameValue(Instance.FontParameterValues, FontParameter->ExpressionGUID, FontParameter->ParameterName);
				}
				else if (const UMaterialExpressionStaticBoolParameter* StaticSwitchParameter = Cast<const UMaterialExpressionStaticBoolParameter>(FunctionExpression))
				{
					RenameValue(Instance.StaticSwitchParameterValues, StaticSwitchParameter->ExpressionGUID, StaticSwitchParameter->ParameterName);
				}
				else if (const UMaterialExpressionStaticComponentMaskParameter* StaticComponentMaskParameter = Cast<const UMaterialExpressionStaticComponentMaskParameter>(FunctionExpression))
				{
					RenameValue(Instance.StaticComponentMaskParameterValues, StaticComponentMaskParameter->ExpressionGUID, StaticComponentMaskParameter->ParameterName);
				}
				else if (FunctionExpression)
				{
					// The parameters an expression declares besides a single one, e.g. those of a UMSL expression.
					TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
					FunctionExpression->GetInnerParameters(InnerParameters);
					for (const TPair<FName, FMaterialParameterMetadata>& Declared : InnerParameters)
					{
						const FGuid& Guid = Declared.Value.ExpressionGuid;
						switch (Declared.Value.Value.Type)
						{
							case EMaterialParameterType::Scalar:
								RenameValue(Instance.ScalarParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Vector:
								RenameValue(Instance.VectorParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::DoubleVector:
								RenameValue(Instance.DoubleVectorParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Texture:
								RenameValue(Instance.TextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::TextureCollection:
								RenameValue(Instance.TextureCollectionParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::ParameterCollection:
								RenameValue(Instance.ParameterCollectionParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Font:
								RenameValue(Instance.FontParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::RuntimeVirtualTexture:
								RenameValue(Instance.RuntimeVirtualTextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::SparseVolumeTexture:
								RenameValue(Instance.SparseVolumeTextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::ToonProfile:
								RenameValue(Instance.ToonProfileParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::MaterialCacheField:
								RenameValue(Instance.MaterialCacheFieldParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::StaticSwitch:
								RenameValue(Instance.StaticSwitchParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::StaticComponentMask:
								RenameValue(Instance.StaticComponentMaskParameterValues, Guid, Declared.Key);
								break;
							default:
								break;
						}
					}
				}
			}
		}
	}
}
#endif // WITH_EDITOR
