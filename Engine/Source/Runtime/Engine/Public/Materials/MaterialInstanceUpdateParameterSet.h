// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

// HEADER_UNIT_SKIP - Not included directly

#include "Materials/Material.h"
#if WITH_EDITOR
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#endif
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Cooker/CookDependency.h"
#include "Misc/App.h"
#include "Misc/Optional.h"
#include "Misc/PackageAccessTracking.h"
#include "Templates/SharedPointer.h"

#if WITH_EDITOR
namespace MaterialInstance_Private
{
	/** Workaround - Similar to base call but evaluates all expressions found, not just the first */
	template<typename ExpressionType>
	void FindClosestExpressionByGUIDRecursive(const FName& InName, const FGuid& InGUID, TConstArrayView<TObjectPtr<UMaterialExpression>> InMaterialExpression, ExpressionType*& OutExpression)
	{
		for (int32 ExpressionIndex = 0; ExpressionIndex < InMaterialExpression.Num(); ExpressionIndex++)
		{
			UMaterialExpression* ExpressionPtr = InMaterialExpression[ExpressionIndex];
			UMaterialExpressionMaterialFunctionCall* MaterialFunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(ExpressionPtr);
			UMaterialExpressionMaterialAttributeLayers* MaterialLayers = Cast<UMaterialExpressionMaterialAttributeLayers>(ExpressionPtr);

			if (ExpressionPtr && ExpressionPtr->GetParameterExpressionId() == InGUID)
			{
				check(ExpressionPtr->bIsParameterExpression);
				if (ExpressionType* ParamExpression = Cast<ExpressionType>(ExpressionPtr))
				{
					// UE-57086, workaround - To deal with duplicated parameters with matching GUIDs we walk
					// through every parameter rather than taking the first. Either we return the first matching GUID
					// we encounter (as before), or if we find another with the same name that can take precedence.
					// Only taking the first parameter means we can incorrectly treat the parameter as a rename and
					// lose/move data when we encounter an illegal GUID duplicate.
					// Properly fixing duplicate GUIDs is beyond the scope of a hotfix, see UE-47863 for more info.
					// NOTE: The case where a parameter in a function is renamed but another function in the material
					// contains a duplicate GUID is still broken and may lose the data. This still leaves us in a
					// more consistent state than 4.18 and should minimize the impact to a rarer occurrence.
					if (!OutExpression || InName == ParamExpression->ParameterName)
					{
						OutExpression = ParamExpression;
					}
				}
			}
			else if (MaterialFunctionCall && MaterialFunctionCall->MaterialFunction)
			{
				FindClosestExpressionByGUIDRecursive<ExpressionType>(InName, InGUID, MaterialFunctionCall->MaterialFunction->GetExpressions(), OutExpression);
			}
			else if (MaterialLayers)
			{
				const TArray<UMaterialFunctionInterface*>& Layers = MaterialLayers->GetLayers();
				const TArray<UMaterialFunctionInterface*>& Blends = MaterialLayers->GetBlends();

				for (const auto* Layer : Layers)
				{
					if (Layer)
					{
						FindClosestExpressionByGUIDRecursive<ExpressionType>(InName, InGUID, Layer->GetExpressions(), OutExpression);
					}
				}

				for (const auto* Blend : Blends)
				{
					if (Blend)
					{
						FindClosestExpressionByGUIDRecursive<ExpressionType>(InName, InGUID, Blend->GetExpressions(), OutExpression);
					}
				}
			}
		}
	}

	template <typename ParameterType, typename ExpressionType>
	bool UpdateParameter_FullTraversal(ParameterType& Parameter, UMaterial* ParentMaterial)
	{
		for (UMaterialExpression* Expression : ParentMaterial->GetPartial<FMaterialBuildData>().GetExpressions())
		{
			// Null entries are expressions whose class is missing.
			if (!Expression)
			{
				continue;
			}
			if (Expression->IsA<ExpressionType>())
			{
				ExpressionType* ParameterExpression = CastChecked<ExpressionType>(Expression);
				if (ParameterExpression->ParameterName == Parameter.ParameterInfo.Name)
				{
					Parameter.ExpressionGUID = ParameterExpression->ExpressionGUID;
					return true;
				}
			}
			else if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
			{
				if (FunctionCall->MaterialFunction && UE::MaterialBuild::UpdateParameterSet<ParameterType, ExpressionType>(*FunctionCall->MaterialFunction, Parameter))
				{
					return true;
				}
			}
			else if (UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
			{
				const TArray<UMaterialFunctionInterface*> Layers = LayersExpression->GetLayers();
				const TArray<UMaterialFunctionInterface*> Blends = LayersExpression->GetBlends();

				for (auto* Layer : Layers)
				{
					if (Layer && UE::MaterialBuild::UpdateParameterSet<ParameterType, ExpressionType>(*Layer, Parameter))
					{
						return true;
					}
				}

				for (auto* Blend : Blends)
				{
					if (Blend && UE::MaterialBuild::UpdateParameterSet<ParameterType, ExpressionType>(*Blend, Parameter))
					{
						return true;
					}
				}
			}
		}
		return false;
	}

	/** Parameter name -> ExpressionGUID of the expression that UpdateParameter_FullTraversal matches for that name. */
	using FParameterGuidsByName = TMap<FName, FGuid>;

	/** Whether by-name lookups may be memoized across UpdateParameterSet calls (cook.MICParameterLookupCache, cook commandlet, game thread only). */
	bool IsParameterLookupCacheEnabled();

	/** Whether the per-call GUID index for the cached-data scan is enabled (cook.MICParameterLookupCache). */
	bool IsParameterGuidIndexEnabled();

	/**
	 * Returns the memoized lookup for Material and ExpressionClass, or null if none is cached. bOutHasLayersExpression reports
	 * whether the stored traversal went through a MaterialAttributeLayers expression (see HasActiveLayersOverride).
	 */
	TSharedPtr<const FParameterGuidsByName> FindCachedParameterGuidsByName(const UMaterial* Material, const UClass* ExpressionClass, bool& bOutHasLayersExpression);

	void AddCachedParameterGuidsByName(const UMaterial* Material, const UClass* ExpressionClass, const TSharedRef<const FParameterGuidsByName>& Guids, bool bHasLayersExpression);

	/**
	 * An object still waiting for Serialize or PostLoad can change what the traversal sees
	 * (UMaterialExpression::PostLoad generates missing parameter GUIDs), so a lookup that visited one is not memoized.
	 */
	inline bool IsStableForParameterLookup(const UObject* Object)
	{
		return !Object->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad);
	}

	/** False while a translator's layer override is set, in which case GetLayers() and GetBlends() return the override. */
	inline bool UsesDefaultLayers(const UMaterialExpressionMaterialAttributeLayers* LayersExpression)
	{
		return static_cast<const void*>(&LayersExpression->GetLayers()) == static_cast<const void*>(&LayersExpression->DefaultLayers.Layers);
	}

	/**
	 * Whether a MaterialAttributeLayers expression of Material currently returns a layer override. A memoized lookup describes
	 * the default layers, so it must not be served while this is true.
	 */
	inline bool HasActiveLayersOverride(UMaterial* Material)
	{
		for (UMaterialExpression* Expression : Material->GetPartial<FMaterialBuildData>().GetExpressions())
		{
			const UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression);
			if (LayersExpression && !UsesDefaultLayers(LayersExpression))
			{
				return true;
			}
		}
		return false;
	}

	/** Visits the expressions in the order UE::MaterialBuild::UpdateParameterSet does, so the memoized GUID for a name is the one a full traversal would pick. */
	template <typename ExpressionType>
	void GatherFunctionParameterGuidsByName(UMaterialFunctionInterface* MaterialFunction, FParameterGuidsByName& InOutGuids, bool& bInOutStable)
	{
		bInOutStable = bInOutStable && IsStableForParameterLookup(MaterialFunction);
		for (UMaterialFunctionInterface* Function : UE::MaterialBuild::GetDependenciesAndBaseFunction(*MaterialFunction))
		{
			bInOutStable = bInOutStable && IsStableForParameterLookup(Function);
			for (const TObjectPtr<UMaterialExpression>& FunctionExpression : Function->GetExpressions())
			{
				if (FunctionExpression)
				{
					bInOutStable = bInOutStable && IsStableForParameterLookup(FunctionExpression);
				}
				if (ExpressionType* ParameterExpression = Cast<ExpressionType>(FunctionExpression))
				{
					// FindOrAdd keeps the first expression seen for a name, which is the one the traversal returns on.
					InOutGuids.FindOrAdd(ParameterExpression->ParameterName, ParameterExpression->ExpressionGUID);
				}
			}
		}
	}

	/**
	 * Builds the answer UpdateParameter_FullTraversal gives for every parameter name at once. The traversal visits the same
	 * expression sequence for every name and returns on the first name match, so keeping the first GUID per name is equivalent.
	 * bOutStable is false if the result may differ once pending loads finish or while a layer graph override is active.
	 * bOutHasLayersExpression is true if the walk went through a MaterialAttributeLayers expression.
	 */
	template <typename ExpressionType>
	FParameterGuidsByName GatherParameterGuidsByName(UMaterial* ParentMaterial, bool& bOutStable, bool& bOutHasLayersExpression)
	{
		FParameterGuidsByName Guids;
		bOutStable = IsStableForParameterLookup(ParentMaterial);
		bOutHasLayersExpression = false;
		for (UMaterialExpression* Expression : ParentMaterial->GetPartial<FMaterialBuildData>().GetExpressions())
		{
			// Skip null entries (missing expression classes), as UpdateParameter_FullTraversal does.
			if (!Expression)
			{
				continue;
			}
			bOutStable = bOutStable && IsStableForParameterLookup(Expression);
			if (Expression->IsA<ExpressionType>())
			{
				ExpressionType* ParameterExpression = CastChecked<ExpressionType>(Expression);
				Guids.FindOrAdd(ParameterExpression->ParameterName, ParameterExpression->ExpressionGUID);
			}
			else if (UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Expression))
			{
				if (FunctionCall->MaterialFunction)
				{
					GatherFunctionParameterGuidsByName<ExpressionType>(FunctionCall->MaterialFunction, Guids, bOutStable);
				}
			}
			else if (UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
			{
				// GetLayers() returns a translator-owned override while a compile is in flight; never memoize that transient state.
				bOutStable = bOutStable && UsesDefaultLayers(LayersExpression);
				bOutHasLayersExpression = true;

				for (UMaterialFunctionInterface* Layer : LayersExpression->GetLayers())
				{
					if (Layer)
					{
						GatherFunctionParameterGuidsByName<ExpressionType>(Layer, Guids, bOutStable);
					}
				}

				for (UMaterialFunctionInterface* Blend : LayersExpression->GetBlends())
				{
					if (Blend)
					{
						GatherFunctionParameterGuidsByName<ExpressionType>(Blend, Guids, bOutStable);
					}
				}
			}
		}
		return Guids;
	}

	/**
	 * Answers UpdateParameter_FullTraversal for the parameters of one UpdateParameterSet call. With the lookup cache enabled the
	 * expression graph is walked at most once per (base material, expression type) instead of once per unmatched parameter.
	 */
	template <typename ParameterType, typename ExpressionType>
	class TParameterFullTraversalResolver
	{
	public:
		explicit TParameterFullTraversalResolver(UMaterial* InParentMaterial)
			: ParentMaterial(InParentMaterial)
			, bUseLookupCache(IsParameterLookupCacheEnabled())
		{
		}

		bool UpdateParameter(ParameterType& Parameter)
		{
			if (!bUseLookupCache)
			{
				return UpdateParameter_FullTraversal<ParameterType, ExpressionType>(Parameter, ParentMaterial);
			}

			if (!Guids.IsValid())
			{
				ResolveGuids();
			}

			if (const FGuid* Guid = Guids->Find(Parameter.ParameterInfo.Name))
			{
				Parameter.ExpressionGUID = *Guid;
				return true;
			}
			return false;
		}

	private:
		void ResolveGuids()
		{
			// The walk reads base-material inputs; recording them on whichever instance resolves first would depend on
			// load order. The base material declares them.
			UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();

			const UClass* ExpressionClass = ExpressionType::StaticClass();
			bool bCachedHasLayersExpression = false;
			TSharedPtr<const FParameterGuidsByName> Cached = FindCachedParameterGuidsByName(ParentMaterial, ExpressionClass, bCachedHasLayersExpression);
			if (Cached.IsValid() && !(bCachedHasLayersExpression && HasActiveLayersOverride(ParentMaterial)))
			{
				Guids = MoveTemp(Cached);
				return;
			}

			bool bStable = false;
			bool bHasLayersExpression = false;
			TSharedRef<FParameterGuidsByName> Gathered = MakeShared<FParameterGuidsByName>(GatherParameterGuidsByName<ExpressionType>(ParentMaterial, bStable, bHasLayersExpression));
			if (bStable && ParentMaterial->HasAnyFlags(RF_WasLoaded))
			{
				AddCachedParameterGuidsByName(ParentMaterial, ExpressionClass, Gathered, bHasLayersExpression);
			}
			Guids = MoveTemp(Gathered);
		}

		UMaterial* ParentMaterial;
		TSharedPtr<const FParameterGuidsByName> Guids;
		bool bUseLookupCache;
	};

	/**
	 * Replaces the per-parameter linear GUID scan of UpdateParameterSet_WithCachedData with a hash lookup when the scan would be
	 * large. GUIDs that occur more than once in the cached list (UE-57086) keep the original scan so its name tie-break is unchanged.
	 */
	class FCachedParameterGuidIndex
	{
	public:
		/** Returns true if indexing pays off for this many parameters scanned against this many cached entries (cook.MICParameterLookupCache.MinWork). */
		static bool IsWorthBuilding(int32 NumParameters, int32 NumCachedParams);

		explicit FCachedParameterGuidIndex(TConstArrayView<FGuid> CachedParamGuids)
		{
			FirstIndexByGuid.Reserve(CachedParamGuids.Num());
			for (int32 CachedParamIdx = 0; CachedParamIdx < CachedParamGuids.Num(); ++CachedParamIdx)
			{
				if (FirstIndexByGuid.FindOrAdd(CachedParamGuids[CachedParamIdx], CachedParamIdx) != CachedParamIdx)
				{
					DuplicatedGuids.Add(CachedParamGuids[CachedParamIdx]);
				}
			}
		}

		/** Returns false if the GUID is duplicated and the caller must scan. Otherwise OutIndex is its only index, or INDEX_NONE. */
		bool TryFindUniqueIndex(const FGuid& Guid, int32& OutIndex) const
		{
			if (DuplicatedGuids.Contains(Guid))
			{
				return false;
			}
			const int32* FoundIndex = FirstIndexByGuid.Find(Guid);
			OutIndex = FoundIndex ? *FoundIndex : INDEX_NONE;
			return true;
		}

	private:
		TMap<FGuid, int32> FirstIndexByGuid;
		TSet<FGuid> DuplicatedGuids;
	};

	template <typename ParameterType, typename ExpressionType>
	bool UpdateParameterSet_FullTraversal(TArray<ParameterType>& Parameters, UMaterial* ParentMaterial)
	{
		bool bChanged = false;

		// Loop through all of the parameters and try to either establish a reference to the 
		// expression the parameter represents, or check to see if the parameter's name has changed.
		for (int32 ParameterIdx = 0; ParameterIdx < Parameters.Num(); ParameterIdx++)
		{
			bool bTryToFindByName = true;

			ParameterType& Parameter = Parameters[ParameterIdx];

			if (Parameter.ExpressionGUID.IsValid())
			{
				ExpressionType* Expression = nullptr;
				FindClosestExpressionByGUIDRecursive<ExpressionType>(Parameter.ParameterInfo.Name, Parameter.ExpressionGUID, ParentMaterial->GetPartial<FMaterialBuildData>().GetExpressions(), Expression);

				// Check to see if the parameter name was changed.
				if (Expression)
				{
					bTryToFindByName = false;

					if (Parameter.ParameterInfo.Name != Expression->ParameterName)
					{
						Parameter.ParameterInfo.Name = Expression->ParameterName;
						bChanged = true;
					}
				}
			}

			// No reference to the material expression exists, so try to find one in the material expression's array if we are in the editor.
			if (bTryToFindByName && GIsEditor && !FApp::IsGame())
			{
				if (UpdateParameter_FullTraversal<ParameterType, ExpressionType>(Parameter, ParentMaterial))
				{
					bChanged = true;
				}
			}
		}

		return bChanged;
	}


	template <typename ParameterType, typename ExpressionType>
	bool UpdateParameterSet_WithCachedData(EMaterialParameterType ParamTypeEnum, TArray<ParameterType>& Parameters, UMaterial* ParentMaterial)
	{
		bool bChanged = false;

		TArray<FMaterialParameterInfo> CachedParamInfos;
		TArray<FGuid> CachedParamGuids;
		ParentMaterial->GetAllParameterInfoOfType(ParamTypeEnum, CachedParamInfos, CachedParamGuids);
		int32 NumCachedParams = CachedParamGuids.Num();
		check(NumCachedParams == CachedParamInfos.Num());

		TOptional<FCachedParameterGuidIndex> CachedParamGuidIndex;
		if (IsParameterGuidIndexEnabled() && FCachedParameterGuidIndex::IsWorthBuilding(Parameters.Num(), NumCachedParams))
		{
			CachedParamGuidIndex.Emplace(CachedParamGuids);
		}
		TParameterFullTraversalResolver<ParameterType, ExpressionType> FullTraversalResolver(ParentMaterial);

		// Loop through all of the parameters and try to either establish a reference to the 
		// expression the parameter represents, or check to see if the parameter's name has changed.
		for (int32 ParameterIdx = 0; ParameterIdx < Parameters.Num(); ParameterIdx++)
		{
			bool bTryToFindByName = true;

			ParameterType& Parameter = Parameters[ParameterIdx];

			if (Parameter.ExpressionGUID.IsValid())
			{
				int32 CachedParamCandidate = INDEX_NONE;
				if (!CachedParamGuidIndex.IsSet() || !CachedParamGuidIndex->TryFindUniqueIndex(Parameter.ExpressionGUID, CachedParamCandidate))
				{
					for (int32 CachedParamIdx = 0; CachedParamIdx < NumCachedParams; ++CachedParamIdx)
					{
						if (CachedParamGuids[CachedParamIdx] == Parameter.ExpressionGUID)
						{
							// UE-57086, workaround - To deal with duplicated parameters with matching GUIDs we walk
							// through every parameter rather than taking the first. Either we return the first matching GUID
							// we encounter (as before), or if we find another with the same name that can take precedence.
							// Only taking the first parameter means we can incorrectly treat the parameter as a rename and
							// lose/move data when we encounter an illegal GUID duplicate.
							// Properly fixing duplicate GUIDs is beyond the scope of a hotfix, see UE-47863 for more info.
							// NOTE: The case where a parameter in a function is renamed but another function in the material
							// contains a duplicate GUID is still broken and may lose the data. This still leaves us in a
							// more consistent state than 4.18 and should minimize the impact to a rarer occurrence.
							if ((CachedParamCandidate == INDEX_NONE) || Parameter.ParameterInfo.Name == CachedParamInfos[CachedParamIdx].Name)
							{
								CachedParamCandidate = CachedParamIdx;
							}
						}
					}
				}

				// Check to see if the parameter name was changed.
				if (CachedParamCandidate != INDEX_NONE)
				{
					const FMaterialParameterInfo& CandidateParamInfo = CachedParamInfos[CachedParamCandidate];
					bTryToFindByName = false;

					if (Parameter.ParameterInfo.Name != CandidateParamInfo.Name)
					{
						Parameter.ParameterInfo.Name = CandidateParamInfo.Name;
						bChanged = true;
					}
				}
			}

			// No reference to the material expression exists, so try to find one in the material expression's array if we are in the editor.
			if (bTryToFindByName && GIsEditor && !FApp::IsGame())
			{
				// A parameter held inside an expression, e.g. a parameter of a UMSL expression (see
				// UMaterialExpression::GetInnerParameters), which the cached data lists with its GUID and association. It
				// is looked up before the traversal, which matches the name only, e.g. of a global parameter for a layer's.
				const int32 CachedParamIdx = CachedParamInfos.IndexOfByKey(Parameter.ParameterInfo);
				if (CachedParamIdx != INDEX_NONE && CachedParamGuids[CachedParamIdx].IsValid())
				{
					Parameter.ExpressionGUID = CachedParamGuids[CachedParamIdx];
					bChanged = true;
				}
				else if (FullTraversalResolver.UpdateParameter(Parameter))
				{
					bChanged = true;
				}
			}
		}

		return bChanged;
	}
}

/**
 * This function takes a array of parameter structs and attempts to establish a reference to the expression object each parameter represents.
 * If a reference exists, the function checks to see if the parameter has been renamed.
 *
 * @param Parameters		Array of parameters to operate on.
 * @param ParentMaterial	Parent material to search in for expressions.
 *
 * @return Returns whether or not any of the parameters was changed.
 */
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<ParameterType>& Parameters, UMaterial* ParentMaterial) { return MaterialInstance_Private::UpdateParameterSet_FullTraversal<ParameterType, ExpressionType>(Parameters, ParentMaterial); }

/**
 * Overloads for UpdateParameterSet to use cached data for types that can leverage it 
 */
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FScalarParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FScalarParameterValue, ExpressionType>(EMaterialParameterType::Scalar, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FVectorParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FVectorParameterValue, ExpressionType>(EMaterialParameterType::Vector, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FDoubleVectorParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FDoubleVectorParameterValue, ExpressionType>(EMaterialParameterType::DoubleVector, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FTextureParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FTextureParameterValue, ExpressionType>(EMaterialParameterType::Texture, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FTextureCollectionParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FTextureCollectionParameterValue, ExpressionType>(EMaterialParameterType::TextureCollection, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FFontParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FFontParameterValue, ExpressionType>(EMaterialParameterType::Font, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FRuntimeVirtualTextureParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FRuntimeVirtualTextureParameterValue, ExpressionType>(EMaterialParameterType::RuntimeVirtualTexture, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FSparseVolumeTextureParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FSparseVolumeTextureParameterValue, ExpressionType>(EMaterialParameterType::SparseVolumeTexture, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FToonProfileParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FToonProfileParameterValue, ExpressionType>(EMaterialParameterType::ToonProfile, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FMaterialCacheFieldParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FMaterialCacheFieldParameterValue, ExpressionType>(EMaterialParameterType::MaterialCacheField, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FStaticSwitchParameter>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FStaticSwitchParameter, ExpressionType>(EMaterialParameterType::StaticSwitch, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FStaticComponentMaskParameter>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FStaticComponentMaskParameter, ExpressionType>(EMaterialParameterType::StaticComponentMask, Parameters, ParentMaterial);
}
template <typename ParameterType, typename ExpressionType>
bool UpdateParameterSet(TArray<FParameterCollectionParameterValue>& Parameters, UMaterial* ParentMaterial)
{
	return MaterialInstance_Private::UpdateParameterSet_WithCachedData<FParameterCollectionParameterValue, ExpressionType>(EMaterialParameterType::ParameterCollection, Parameters, ParentMaterial);
}

#endif // WITH_EDITOR
