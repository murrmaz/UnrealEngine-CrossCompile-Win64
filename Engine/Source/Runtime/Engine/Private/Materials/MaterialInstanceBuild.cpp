// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialInstance.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "HAL/LowLevelMemTracker.h"
#include "Interfaces/ITargetPlatform.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialBuildEngineFixups.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialInstanceUpdateParameterSet.h"
#include "Materials/MaterialShaderRecache.h"
#include "Materials/MaterialSharedPrivate.h"
#include "Misc/PathViews.h"
#include "Misc/ScopedSlowTask.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "ShaderCodeLibrary.h"
#include "Stats/StatsMisc.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UObjectThreadContext.h"

RENDERASSETS_API extern bool bEnableRestrictiveMaterialMode;

#if WITH_EDITORONLY_DATA
#include "Materials/MaterialInstanceBuildData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#endif

#if WITH_EDITOR
#include "MaterialAsyncCacheTracker.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/MaterialInterfaceEditorOnlyData.h"
#include "Materials/MaterialUpdateScope.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Misc/DataValidation.h"
#include "Misc/TransactionObjectEvent.h"
#include "ObjectCacheEventSink.h"
#include "String/ParseTokens.h"
#include "UObject/ObjectKey.h"
#include <atomic>
#endif

#if WITH_EDITOR
static bool GCleanupTextureOverrides = true;
static FAutoConsoleVariableRef CVarCleanupTextureOverrides(
	TEXT("r.Material.CleanupTextureOverrides"),
	GCleanupTextureOverrides,
	TEXT("If enabled, stale texture overrides whose parameter is unreachable (removed from the base material,"
		" or behind a disabled static switch branch) are removed on editor save.\n"));

static bool GMICParameterLookupCache = false;
static FAutoConsoleVariableRef CVarMICParameterLookupCache(
	TEXT("cook.MICParameterLookupCache"),
	GMICParameterLookupCache,
	TEXT("UMaterialInstance::UpdateParameters: hash the parent's cached parameter GUIDs for large parameter sets and, in the cook commandlet, ")
	TEXT("memoize the by-name expression search per base material and parameter type. Same results as the uncached search.\n"),
	ECVF_Default);

static int32 GMICParameterLookupCacheMinWork = 1024;
static FAutoConsoleVariableRef CVarMICParameterLookupCacheMinWork(
	TEXT("cook.MICParameterLookupCache.MinWork"),
	GMICParameterLookupCacheMinWork,
	TEXT("With cook.MICParameterLookupCache enabled, the minimum NumParameters * NumCachedParams product for which UMaterialInstance::UpdateParameters builds the cached parameter GUID hash index instead of using the linear scan.\n"),
	ECVF_Default);

DECLARE_CYCLE_STAT(TEXT("MaterialInstance CleanStaleTextureOverrides"), STAT_MaterialInstance_CleanStaleTextureOverrides, STATGROUP_Shaders);

namespace MaterialInstance_Private
{
	namespace ParameterLookupCache
	{
		struct FKey
		{
			FObjectKey Material;
			const UClass* ExpressionClass = nullptr;

			bool operator==(const FKey& Other) const
			{
				return Material == Other.Material && ExpressionClass == Other.ExpressionClass;
			}

			friend uint32 GetTypeHash(const FKey& Key)
			{
				return HashCombineFast(GetTypeHash(Key.Material), GetTypeHash(Key.ExpressionClass));
			}
		};

		static bool AffectsParameterLookup(const UObject* Object)
		{
			return Object && (Object->IsA<UMaterial>() || Object->IsA<UMaterialFunctionInterface>() || Object->IsA<UMaterialExpression>());
		}

		/**
		 * Memoized UpdateParameter_FullTraversal answers. Entries are read and written on the game thread only. An entry is only
		 * added once every object its traversal visited has finished loading; after that the graph changes only through editor
		 * operations, which broadcast the delegates below and drop the whole cache. Entries are keyed weakly and pruned after GC.
		 */
		class FCache
		{
		public:
			static FCache& Get()
			{
				// Leaked on purpose so the delegate bindings never outlive the cache during static destruction.
				static FCache* Instance = new FCache();
				return *Instance;
			}

			struct FEntry
			{
				TSharedRef<const FParameterGuidsByName> Guids;
				bool bHasLayersExpression = false;
			};

			TSharedPtr<const FParameterGuidsByName> Find(const FKey& Key, bool& bOutHasLayersExpression)
			{
				if (bInvalidatePending.exchange(false))
				{
					Entries.Reset();
				}
				const FEntry* Found = Entries.Find(Key);
				bOutHasLayersExpression = Found && Found->bHasLayersExpression;
				return Found ? TSharedPtr<const FParameterGuidsByName>(Found->Guids) : TSharedPtr<const FParameterGuidsByName>();
			}

			void Add(const FKey& Key, const TSharedRef<const FParameterGuidsByName>& Guids, bool bHasLayersExpression)
			{
				Entries.Add(Key, FEntry{ Guids, bHasLayersExpression });
			}

		private:
			FCache()
			{
				FCoreUObjectDelegates::GetPostGarbageCollect().AddRaw(this, &FCache::OnPostGarbageCollect);
				FCoreUObjectDelegates::OnObjectPropertyChanged.AddRaw(this, &FCache::OnObjectPropertyChanged);
				FCoreUObjectDelegates::OnObjectsReplaced.AddRaw(this, &FCache::OnObjectsReplaced);
				FCoreUObjectDelegates::OnPackageReloaded.AddRaw(this, &FCache::OnPackageReloaded);
			}

			void Invalidate()
			{
				// Resolvers hold shared references, so dropping entries never invalidates a lookup in progress.
				if (IsInGameThread())
				{
					Entries.Reset();
				}
				else
				{
					bInvalidatePending = true;
				}
			}

			void OnPostGarbageCollect()
			{
				for (TMap<FKey, FEntry>::TIterator It = Entries.CreateIterator(); It; ++It)
				{
					if (!It.Key().Material.ResolveObjectPtr())
					{
						It.RemoveCurrent();
					}
				}
			}

			void OnObjectPropertyChanged(UObject* Object, FPropertyChangedEvent& PropertyChangedEvent)
			{
				if (AffectsParameterLookup(Object))
				{
					Invalidate();
				}
			}

			void OnObjectsReplaced(const FCoreUObjectDelegates::FReplacementObjectMap& ReplacementMap)
			{
				for (const TPair<UObject*, UObject*>& Replacement : ReplacementMap)
				{
					if (AffectsParameterLookup(Replacement.Key))
					{
						Invalidate();
						return;
					}
				}
			}

			void OnPackageReloaded(EPackageReloadPhase Phase, FPackageReloadedEvent* Event)
			{
				Invalidate();
			}

			TMap<FKey, FEntry> Entries;
			std::atomic<bool> bInvalidatePending = false;
		};
	}

	bool IsParameterLookupCacheEnabled()
	{
		return GMICParameterLookupCache && IsRunningCookCommandlet() && IsInGameThread();
	}

	bool IsParameterGuidIndexEnabled()
	{
		return GMICParameterLookupCache;
	}

	bool FCachedParameterGuidIndex::IsWorthBuilding(int32 NumParameters, int32 NumCachedParams)
	{
		return int64(NumParameters) * int64(NumCachedParams) >= int64(GMICParameterLookupCacheMinWork);
	}

	TSharedPtr<const FParameterGuidsByName> FindCachedParameterGuidsByName(const UMaterial* Material, const UClass* ExpressionClass, bool& bOutHasLayersExpression)
	{
		check(IsInGameThread());
		return ParameterLookupCache::FCache::Get().Find(ParameterLookupCache::FKey{ FObjectKey(Material), ExpressionClass }, bOutHasLayersExpression);
	}

	void AddCachedParameterGuidsByName(const UMaterial* Material, const UClass* ExpressionClass, const TSharedRef<const FParameterGuidsByName>& Guids, bool bHasLayersExpression)
	{
		check(IsInGameThread());
		ParameterLookupCache::FCache::Get().Add(ParameterLookupCache::FKey{ FObjectKey(Material), ExpressionClass }, Guids, bHasLayersExpression);
	}
}

#endif // WITH_EDITOR


#if WITH_EDITOR
template <typename ParameterType>
static void TrimToOverriddenOnlyBuild(TArray<ParameterType>& Parameters)
{
	for (int32 ParameterIndex = Parameters.Num() - 1; ParameterIndex >= 0; ParameterIndex--)
	{
		if (!Parameters[ParameterIndex].bOverride)
		{
			Parameters.RemoveAt(ParameterIndex);
		}
	}
}

static void SanitizeBlendModeBuild(TEnumAsByte<EBlendMode>& InBlendMode)
{
	if (InBlendMode == BLEND_TranslucentColoredTransmittance)
	{
		InBlendMode = BLEND_Translucent;
	}
}

static void CancelPendingStaticPermutationCachesBuild(TConstArrayView<FMaterialResource*> Resources)
{
	for (FMaterialResource* Resource : Resources)
	{
		if (Resource)
		{
			Resource->CancelSupersededPendingCache();
		}
	}
}

namespace MaterialInstance_Private
{
	/** The index of the layer a layer or blend parameter value belongs to, INDEX_NONE for other parameters. A blend belongs to the layer above it. */
	static int32 GetLayerIndexOfParameter(FMaterialParameterInfo const& InParameterInfo)
	{
		if (InParameterInfo.Association == LayerParameter)
		{
			return InParameterInfo.Index;
		}
		if (InParameterInfo.Association == BlendParameter)
		{
			return InParameterInfo.Index + 1;
		}
		return INDEX_NONE;
	}

	/** Points a layer or blend parameter value at the layer InLayerIndex. False if it can't be, the base layer has no blend. */
	static bool SetLayerIndexOfParameter(FMaterialParameterInfo& InOutParameterInfo, int32 InLayerIndex)
	{
		if (InLayerIndex == INDEX_NONE)
		{
			return false;
		}
		if (InOutParameterInfo.Association == LayerParameter)
		{
			InOutParameterInfo.Index = InLayerIndex;
			return true;
		}
		if (InOutParameterInfo.Association == BlendParameter && InLayerIndex > 0)
		{
			InOutParameterInfo.Index = InLayerIndex - 1;
			return true;
		}
		return false;
	}

	static int32 FindLayerByGuid(TArray<FGuid> const& InLayerGuids, FGuid const& InLayerGuid)
	{
		return InLayerGuid.IsValid() ? InLayerGuids.Find(InLayerGuid) : INDEX_NONE;
	}

	/**
	 * Moves the layer and blend parameter values of InOutParameters from the layers of InFromLayerGuids to the same layers of
	 * InToLayerGuids. Values of a layer InToLayerGuids lacks become dormant: they move to InOutDormantParameters, keyed by
	 * InOutDormantLayerGuids, and dormant values of a layer InToLayerGuids has come back unless a value took their place.
	 */
	template <typename ParameterType>
	static void RekeyLayerParameters(
		TArray<ParameterType>& InOutParameters,
		TArray<ParameterType>& InOutDormantParameters,
		TArray<FGuid> const& InFromLayerGuids,
		TArray<FGuid> const& InToLayerGuids,
		TArray<FGuid>& InOutDormantLayerGuids)
	{
		for (int32 ParameterIndex = InOutParameters.Num() - 1; ParameterIndex >= 0; --ParameterIndex)
		{
			ParameterType& Parameter = InOutParameters[ParameterIndex];
			const int32 LayerIndex = GetLayerIndexOfParameter(Parameter.ParameterInfo);
			if (LayerIndex == INDEX_NONE)
			{
				continue;
			}

			const FGuid LayerGuid = InFromLayerGuids.IsValidIndex(LayerIndex) ? InFromLayerGuids[LayerIndex] : FGuid();
			if (SetLayerIndexOfParameter(Parameter.ParameterInfo, FindLayerByGuid(InToLayerGuids, LayerGuid)))
			{
				continue;
			}

			if (LayerGuid.IsValid())
			{
				// The first entry is never a layer, so a dormant blend value has an index to be keyed by
				if (InOutDormantLayerGuids.IsEmpty())
				{
					InOutDormantLayerGuids.Add(FGuid());
				}
				ParameterType DormantParameter = Parameter;
				if (SetLayerIndexOfParameter(DormantParameter.ParameterInfo, InOutDormantLayerGuids.AddUnique(LayerGuid)))
				{
					InOutDormantParameters.RemoveAll([&DormantParameter](ParameterType const& InParameter) { return InParameter.ParameterInfo == DormantParameter.ParameterInfo; });
					InOutDormantParameters.Add(MoveTemp(DormantParameter));
				}
			}
			InOutParameters.RemoveAt(ParameterIndex);
		}

		for (int32 ParameterIndex = InOutDormantParameters.Num() - 1; ParameterIndex >= 0; --ParameterIndex)
		{
			ParameterType Parameter = InOutDormantParameters[ParameterIndex];
			const int32 DormantLayerIndex = GetLayerIndexOfParameter(Parameter.ParameterInfo);
			const FGuid LayerGuid = InOutDormantLayerGuids.IsValidIndex(DormantLayerIndex) ? InOutDormantLayerGuids[DormantLayerIndex] : FGuid();
			if (!SetLayerIndexOfParameter(Parameter.ParameterInfo, FindLayerByGuid(InToLayerGuids, LayerGuid)))
			{
				continue;
			}

			const bool bHasNewerValue = InOutParameters.ContainsByPredicate([&Parameter](ParameterType const& InParameter) { return InParameter.ParameterInfo == Parameter.ParameterInfo; });
			if (!bHasNewerValue)
			{
				InOutParameters.Add(MoveTemp(Parameter));
			}
			InOutDormantParameters.RemoveAt(ParameterIndex);
		}
	}

	/**
	 * Rekeys every layer and blend parameter value of InOutInstance from the stack its values are keyed by to the stack
	 * InToLayerGuids, which becomes the stack they are keyed by. See FMaterialInstanceLayerValueKeys.
	 */
	static void RekeyLayerParameterValues(UMaterialInstance& InOutInstance, TArray<FGuid> const& InFromLayerGuids, TArray<FGuid> const& InToLayerGuids)
	{
		FMaterialInstanceLayerValueKeys& Keys = InOutInstance.GetPartial<FMaterialInstanceBuildData>().LayerValueKeys;
		RekeyLayerParameters(InOutInstance.ScalarParameterValues, Keys.ScalarParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.VectorParameterValues, Keys.VectorParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.DoubleVectorParameterValues, Keys.DoubleVectorParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.TextureParameterValues, Keys.TextureParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.TextureCollectionParameterValues, Keys.TextureCollectionParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.ParameterCollectionParameterValues, Keys.ParameterCollectionParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.RuntimeVirtualTextureParameterValues, Keys.RuntimeVirtualTextureParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.SparseVolumeTextureParameterValues, Keys.SparseVolumeTextureParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.FontParameterValues, Keys.FontParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.ToonProfileParameterValues, Keys.ToonProfileParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		RekeyLayerParameters(InOutInstance.MaterialCacheFieldParameterValues, Keys.MaterialCacheFieldParameterValues, InFromLayerGuids, InToLayerGuids, Keys.DormantLayerGuids);
		Keys.LayerValueGuids = InToLayerGuids;
	}
}

namespace MaterialInstance_Private
{
	/**
	 * The layer guids of the stack InMaterial would have if no instance were final: the nearest stack stored or stashed up the
	 * parent chain. It is the stack the layer values of an instance that inherits its stack from InMaterial were authored against.
	 */
	static TArray<FGuid> GetAuthoredLayerGuids(UMaterialInterface const* InMaterial)
	{
		// Bounded walk, a corrupt parent chain can loop
		TArray<UMaterialInterface const*, TInlineAllocator<8>> Visited;
		while (UMaterialInstance const* Instance = Cast<UMaterialInstance>(InMaterial))
		{
			if (Visited.Contains(Instance))
			{
				return TArray<FGuid>();
			}
			Visited.Add(Instance);

			const FMaterialInstanceFinalStash& InstanceFinalStash = Instance->GetPartial<FMaterialInstanceBuildData>().FinalStash;
			if (InstanceFinalStash.bValid && InstanceFinalStash.StaticParametersRuntime.bHasMaterialLayers)
			{
				return InstanceFinalStash.StaticParameters.MaterialLayers.LayerGuids;
			}
			if (Instance->GetStaticParameters().bHasMaterialLayers)
			{
				break;
			}
			InMaterial = Instance->Parent;
		}

		FMaterialLayersFunctions Layers;
		if (InMaterial && InMaterial->GetMaterialLayers(Layers))
		{
			return Layers.EditorOnly.LayerGuids;
		}
		return TArray<FGuid>();
	}
}


namespace MaterialInstance_Private
{
	/**
	 * Enforces the final rule on every loaded strict descendant of InInstance after its final flag or parent changed, then recomputes
	 * their static permutations. Their overrides are stashed or put back, and the load time warning is repeated.
	 * Open instance editors are rebuilt so their override rows lock or unlock.
	 */
	static void RefreshDescendantStaticPermutationRules(UMaterialInstance& InInstance)
	{
		struct FDescendant
		{
			UMaterialInstance* Instance = nullptr;
			int32 Depth = 0;
		};
		TArray<FDescendant> Descendants;

		for (TObjectIterator<UMaterialInstance> It(RF_ClassDefaultObject); It; ++It)
		{
			UMaterialInstance* Candidate = *It;
			// Cooked instances have no editor only static parameters to recompute, their cooked state applies at load
			if (Candidate == &InInstance || !Candidate->GetEditorOnlyData() || Candidate->GetPackage()->HasAnyPackageFlags(PKG_FilterEditorOnly))
			{
				continue;
			}

			// Bounded walk, a corrupt parent chain can loop
			TArray<UMaterialInstance const*, TInlineAllocator<8>> Visited;
			for (UMaterialInstance const* Ancestor = Cast<UMaterialInstance>(Candidate->Parent); Ancestor && !Visited.Contains(Ancestor); Ancestor = Cast<UMaterialInstance>(Ancestor->Parent))
			{
				Visited.Add(Ancestor);
				if (Ancestor == &InInstance)
				{
					Descendants.Add({ Candidate, Visited.Num() });
					break;
				}
			}
		}

		// A default update context flushes rendering and recreates the render state of every component
		if (Descendants.IsEmpty())
		{
			return;
		}

		// Parents first, a child caches its base properties from its parent's
		Descendants.Sort([](FDescendant const& A, FDescendant const& B) { return A.Depth < B.Depth; });

		// EnforceFinal rewrites inherited inputs before UpdateStaticPermutation can observe the change.
		FMaterialAsyncCacheTracker::Get().CancelForEdit(InInstance);

		{
			FMaterialUpdateScope UpdateContext;
			for (FDescendant const& Descendant : Descendants)
			{
				// Parents first matters here too, a descendant inherits the layer stack its parent is left with
				const bool bEnforcedFinal = Descendant.Instance->EnforceFinal();

				// Not forced, a forced update gives an instance a permutation even when it has no overrides
				FMaterialInstanceBasePropertyOverrides DescendantOverrides = Descendant.Instance->BasePropertyOverrides;
				Descendant.Instance->UpdateStaticPermutation(Descendant.Instance->GetStaticParameters(), DescendantOverrides, false, UpdateContext.GetContext());
				Descendant.Instance->ValidateStaticPermutationAllowed();

				// The update above only sees a change of permutation, the layer parameter values can have been rekeyed without one
				if (bEnforcedFinal)
				{
					Descendant.Instance->UpdateCachedData();
					Descendant.Instance->RecacheUniformExpressions(true);
					UpdateContext.AddMaterialInstance(Descendant.Instance);
				}
			}
		}

		UE::MaterialBuild::GetEngineHost().RebuildMaterialInstanceEditors(InInstance.GetMaterial());
	}
}

#endif // WITH_EDITOR

namespace UE::Materials::Private
{

struct FMaterialInstanceBuildAccess
{
#if WITH_EDITORONLY_DATA
	static bool ConsumeLegacySavedCachedDataFlag(UMaterialInstance& Instance)
	{
		FMaterialInstanceBuildData& BuildData = Instance.GetPartial<FMaterialInstanceBuildData>();
		if (BuildData.bSavedCachedData_DEPRECATED)
		{
			BuildData.bSavedCachedData_DEPRECATED = false;
			return true;
		}
		return false;
	}

	static void SerializeLegacyOverrideFlag(UMaterialInstance& Instance, FArchive& Ar)
	{
		Ar << Instance.GetPartial<FMaterialInstanceBuildData>().bOverrideBaseProperties_DEPRECATED;
	}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	static void SerializeEditor(UMaterialInstance& Instance, FArchive& Ar)
	{
		FMaterialInstanceBuildData& BuildData = Instance.GetPartial<FMaterialInstanceBuildData>();
		if (Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::MaterialLayerStacksAreNotParameters)
		{
			BuildData.StaticParameters_DEPRECATED.UpdateLegacyMaterialLayersData();
		}

		if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::TerrainLayerWeightsAreNotParameters)
		{
			BuildData.StaticParameters_DEPRECATED.UpdateLegacyTerrainLayerWeightData();
		}

		if (Ar.IsLoading() && !BuildData.StaticParameters_DEPRECATED.IsEmpty())
		{
			Instance.StaticParametersRuntime = MoveTemp(BuildData.StaticParameters_DEPRECATED.GetRuntime());
			Instance.GetEditorOnlyData()->StaticParameters = MoveTemp(BuildData.StaticParameters_DEPRECATED.EditorOnly);
			BuildData.StaticParameters_DEPRECATED.Empty();
		}
	}

	static void SerializeLegacyStaticParameters(UMaterialInstance& Instance, FArchive& Ar)
	{
		FStaticParameterSet& StaticParametersDeprecated = Instance.GetPartial<FMaterialInstanceBuildData>().StaticParameters_DEPRECATED;
		StaticParametersDeprecated.SerializeLegacy(Ar);
		Instance.StaticParametersRuntime = MoveTemp(StaticParametersDeprecated.GetRuntime());
		Instance.GetEditorOnlyData()->StaticParameters = MoveTemp(StaticParametersDeprecated.EditorOnly);
	}

	static bool SetMaterialLayers(UMaterialInstance& Instance, const FMaterialLayersFunctions& LayersValue)
	{
		// Changes the shader map ids of this instance and of the instances inheriting from it, see FMaterialAsyncCacheTracker::CancelForEdit.
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Instance);

		UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData();
		check(EditorOnly);

		// A final ancestor does not allow the instance its own stack. Refused here, like the editor's layer tree.
		if (!Instance.bIsStaticMeshUsagePreview && Instance.FindFinalAncestor())
		{
			return false;
		}

		bool bUpdatedLayers = false;
		if (!Instance.StaticParametersRuntime.bHasMaterialLayers ||
			Instance.StaticParametersRuntime.MaterialLayers != LayersValue.GetRuntime() ||
			EditorOnly->StaticParameters.MaterialLayers != LayersValue.EditorOnly)
		{
			bool bMatchesParentLayers = false;
			if (Instance.Parent)
			{
				FMaterialLayersFunctions ParentLayers;
				if (Instance.Parent->GetMaterialLayers(ParentLayers))
				{
					bMatchesParentLayers = LayersValue.MatchesParent(ParentLayers);
				}
			}

			if (bMatchesParentLayers)
			{
				bUpdatedLayers = Instance.StaticParametersRuntime.bHasMaterialLayers;
				Instance.StaticParametersRuntime.bHasMaterialLayers = false;
				Instance.StaticParametersRuntime.MaterialLayers.Empty();
				EditorOnly->StaticParameters.MaterialLayers.Empty();
			}
			else
			{
				bUpdatedLayers = true;
				Instance.StaticParametersRuntime.bHasMaterialLayers = true;
				Instance.StaticParametersRuntime.MaterialLayers = LayersValue.GetRuntime();
				EditorOnly->StaticParameters.MaterialLayers = LayersValue.EditorOnly;
			}
			FStaticParameterSet::Validate(Instance.StaticParametersRuntime, EditorOnly->StaticParameters);
		}
		return bUpdatedLayers;
	}

	static bool ClearStashedStaticPermutationOverrides(UMaterialInstance& Instance)
	{
		if (!Instance.HasStashedStaticPermutationOverrides())
		{
			return false;
		}

		Instance.Modify();
		Instance.GetPartial<FMaterialInstanceBuildData>().FinalStash = FMaterialInstanceFinalStash();
		return true;
	}

	static bool IsStaticParameterStashedForFinal(const UMaterialInstance& Instance, const FMaterialParameterInfo& InParameterInfo)
	{
		const FMaterialInstanceBuildData& BuildData = Instance.GetPartial<FMaterialInstanceBuildData>();
		const FMaterialInstanceFinalStash& FinalStash = BuildData.FinalStash;
		if (!FinalStash.bValid)
		{
			return false;
		}

		// The static parameters stashed are keyed by the layer stack stashed with them
		FMaterialParameterInfo StashedParameterInfo = InParameterInfo;
		const int32 LayerIndex = MaterialInstance_Private::GetLayerIndexOfParameter(InParameterInfo);
		if (LayerIndex != INDEX_NONE && FinalStash.StaticParametersRuntime.bHasMaterialLayers)
		{
			const FMaterialInstanceLayerValueKeys& LayerValueKeys = BuildData.LayerValueKeys;
			const FGuid LayerGuid = LayerValueKeys.LayerValueGuids.IsValidIndex(LayerIndex) ? LayerValueKeys.LayerValueGuids[LayerIndex] : FGuid();
			if (!MaterialInstance_Private::SetLayerIndexOfParameter(StashedParameterInfo, MaterialInstance_Private::FindLayerByGuid(FinalStash.StaticParameters.MaterialLayers.LayerGuids, LayerGuid)))
			{
				return false;
			}
		}

		return FinalStash.StaticParametersRuntime.StaticSwitchParameters.ContainsByPredicate([&StashedParameterInfo](FStaticSwitchParameter const& InParameter)
				{
					return InParameter.bOverride && InParameter.ParameterInfo == StashedParameterInfo;
				})
			|| FinalStash.StaticParameters.StaticComponentMaskParameters.ContainsByPredicate([&StashedParameterInfo](FStaticComponentMaskParameter const& InParameter)
				{
					return InParameter.bOverride && InParameter.ParameterInfo == StashedParameterInfo;
				});
	}

	static bool CanEditChange(const UMaterialInstance& Instance, const FProperty* InProperty)
	{
		if (InProperty && InProperty->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialInstance, bFinal) && !Instance.bFinal)
		{
			return Instance.CanBeFinal();
		}
		return true;
	}

	static bool IsStaticPermutationAllowedForCandidateParent(const UMaterialInstance& Instance, UMaterialInterface* CandidateParent)
	{
		if (!CandidateParent)
		{
			return true;
		}

		UMaterialInstance const* CandidateInstance = Cast<UMaterialInstance>(CandidateParent);
		if (CandidateInstance && CandidateInstance->IsFinalOrHasFinalAncestor())
		{
			return false;
		}

		if (!bEnableRestrictiveMaterialMode)
		{
			return true;
		}

		UPackage* Package = Instance.GetPackage();

		if (Package->HasAnyPackageFlags(PKG_Cooked)
			|| Package == GetTransientPackage())
		{
			return true;
		}

		UMaterialInstance* ParentAsInstance = Cast<UMaterialInstance>(CandidateParent);
		if (ParentAsInstance && !IsStaticPermutationAllowedForCandidateParent(Instance, ParentAsInstance->Parent))
		{
			UE_LOGF(LogMaterial, Warning,
				"MaterialInstance '%ls' cannot allow static parameter permutations because its parent '%ls' ultimately derives from a restricted material.",
				*Instance.GetName(),
				*CandidateParent->GetName());

			return false;
		}

		if (CandidateParent->bIncludedInBaseGame)
		{
			return true;
		}

		UMaterial* ParentAsMaterial = Cast<UMaterial>(CandidateParent);
		if (ParentAsMaterial && ParentAsMaterial->bUsedAsSpecialEngineMaterial)
		{
			return true;
		}

		const TOptional<bool> bIsUserModulePackage = UE::MaterialBuild::GetEngineHost().IsUserModulePackage(CandidateParent->GetPackage());
		if (bIsUserModulePackage.IsSet())
		{
			if (*bIsUserModulePackage)
			{
				const FNameBuilder PackageName(Package->GetFName());
				const FNameBuilder ParentPackageName(CandidateParent->GetPackage()->GetFName());
				if (FPathViews::GetMountPointNameFromPath(PackageName) != FPathViews::GetMountPointNameFromPath(ParentPackageName))
				{
					return false;
				}

				return true;
			}
		}

		return !CandidateParent->GetPackage()->HasAnyPackageFlags(PKG_Cooked);
	}

	static void RemovePermutationOverrides(UMaterialInstance& Instance)
	{
		Instance.Modify();

		Instance.StaticParametersRuntime.Empty();
		if (UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData())
		{
			EditorOnly->StaticParameters.Empty();
		}

		Instance.BasePropertyOverrides = FMaterialInstanceBasePropertyOverrides();
		Instance.UpdateOverridableBaseProperties();
	}

	static TSoftObjectPtr<UObject> GetEnumerationObject(const UMaterialInstance& Instance, int32 Index)
	{
		const TArray<TSoftObjectPtr<UObject>>& EnumerationObjects = Instance.GetPartial<FMaterialInstanceBuildData>().EnumerationObjects;
		if (EnumerationObjects.IsValidIndex(Index) && !EnumerationObjects[Index].IsNull())
		{
			return EnumerationObjects[Index];
		}
		if (UMaterialInstance* ParentInstance = Cast<UMaterialInstance>(Instance.Parent))
		{
			return GetEnumerationObject(*ParentInstance, Index);
		}
		return TSoftObjectPtr<UObject>();
	}

	static void UpdateCachedData(UMaterialInstance& Instance)
	{
		Instance.CacheTexturesSamplingInfo();
	}

	static void UpdateParameterNames(UMaterialInstance& Instance)
	{
		// The pending caches of this instance and of the instances derived from it read the parameter names and layer
		// indices written below.
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Instance);

		bool bDirty = Instance.UpdateParameters();
		if (bDirty)
		{
			Instance.InitResources();
		}
	}

	static void CleanupTextureOverrides(UMaterialInstance& Instance)
	{
		SCOPE_CYCLE_COUNTER(STAT_MaterialInstance_CleanStaleTextureOverrides)

		if (!UE::MaterialBuild::GetEngineHost().CanGetReachableMaterialParameters() || Instance.GetClass() != UMaterialInstanceConstant::StaticClass())
		{
			return;
		}

		TArray<UMaterialInstance const*, TInlineAllocator<8>> VisitedInstances;
		for (UMaterialInstance const* Cur = &Instance; Cur && !VisitedInstances.Contains(Cur); Cur = Cast<UMaterialInstance>(Cur->Parent))
		{
			VisitedInstances.Add(Cur);
			if (Cur->HasStashedStaticPermutationOverrides())
			{
				return;
			}
		}

		bool bHasTextureOverride = false;
		for (const FTextureParameterValue& Param : Instance.TextureParameterValues)
		{
			if (Param.ParameterValue)
			{
				bHasTextureOverride = true;
				break;
			}
		}

		if (!bHasTextureOverride)
		{
			return;
		}

		UMaterial* BaseMaterial = Instance.GetMaterial();
		if (!BaseMaterial || BaseMaterial->IsDefaultMaterial())
		{
			return;
		}

		TArray<FMaterialParameterInfo> ReachableParameters;
		UE::MaterialBuild::GetEngineHost().GetReachableMaterialParameters(BaseMaterial, Instance, ReachableParameters);

		Instance.TextureParameterValues.RemoveAll([&Instance, &ReachableParameters](const FTextureParameterValue& Param)
		{
			const bool bStale = Param.ParameterValue
				&& Param.ParameterInfo.Association == EMaterialParameterAssociation::GlobalParameter
				&& !ReachableParameters.Contains(Param.ParameterInfo);

			if (bStale)
			{
				UE_LOGF(LogMaterial, Display, "%ls: removing stale texture override '%ls' (-> %ls) on save.",
					*Instance.GetPathName(), *Param.ParameterInfo.Name.ToString(), *Param.ParameterValue->GetPathName());
			}

			return bStale;
		});
	}

	static void PreEditChange(UMaterialInstance& Instance, FProperty* PropertyAboutToChange)
	{
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Instance);
		if (PropertyAboutToChange != nullptr && PropertyAboutToChange->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialInstance, Parent))
		{
			Instance.ParentBeforeEdit = Instance.Parent;
		}
	}

	static void PostEditChangeProperty(UMaterialInstance& Instance, FPropertyChangedEvent& PropertyChangedEvent)
	{
		// Compared by property, the material instance editor forwards events for its own bFinal copy, which it applies through CopyToSourceInstance
		if (PropertyChangedEvent.MemberProperty && PropertyChangedEvent.MemberProperty == UMaterialInstance::StaticClass()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(UMaterialInstance, bFinal)))
		{
			MaterialInstance_Private::RefreshDescendantStaticPermutationRules(Instance);
		}

		// Ensure that the ReferencedTextureGuids array is up to date.
		if (GIsEditor)
		{
			Instance.UpdateLightmassTextureTracking();
		}

		if (PropertyChangedEvent.MemberProperty != nullptr && PropertyChangedEvent.MemberProperty->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterial, NaniteOverrideMaterial))
		{
			// Update primitives that might depend on the nanite override material.
			UE::Materials::GetMaterialHost().OnAllMaterialRenderStateInvalidated();
		}

		if (PropertyChangedEvent.MemberProperty != nullptr && PropertyChangedEvent.MemberProperty->GetFName() == GET_MEMBER_NAME_CHECKED(UMaterialInstance, Parent))
		{
			Instance.ValidateStaticPermutationAllowed();
			if (Instance.bDisallowStaticParameterPermutations && Instance.bHasStaticPermutationResource)
			{
				UE_LOGF(LogMaterial, Warning,
					"Material instance '%ls': removed static switch/base property/usage flag overrides because parent '%ls' does not allow new shader permutations.",
					*Instance.GetName(), *GetPathNameSafe(Instance.Parent));

				RemovePermutationOverrides(Instance);
			}
		}

		// If BLEND_TranslucentColoredTransmittance is selected while Substrate is not enabled, force BLEND_Translucent blend mode
		if (!Substrate::IsSubstrateEnabled())
		{
			SanitizeBlendModeBuild(Instance.BlendMode);
			SanitizeBlendModeBuild(Instance.BasePropertyOverrides.BlendMode);
		}

		Instance.PropagateDataToMaterialProxy();

		Instance.InitResources();

		// Force UpdateStaticPermutation when change type is Redirected as this probably means a Material or MaterialInstance parent asset was deleted.
		const bool bForceStaticPermutationUpdate = Instance.IsA(UMaterialInstanceConstant::StaticClass()) && PropertyChangedEvent.ChangeType == EPropertyChangeType::Redirected;
		if (bForceStaticPermutationUpdate)
		{
			// This can run before UMaterial::PostEditChangeProperty has a chance to run, so explicitly call UpdateCachedExpressionData here
			UMaterial* BaseMaterial = Instance.GetMaterial();
			if (BaseMaterial && !BaseMaterial->GetPackage()->HasAnyPackageFlags(PKG_Cooked))
			{
				BaseMaterial->UpdateCachedExpressionData();
			}
		}
		Instance.UpdateStaticPermutation(Instance.GetStaticParameters(), Instance.BasePropertyOverrides, bForceStaticPermutationUpdate);

		// To avoid unnecessary work, don't apply to child instances and RVT during interactive edits.
		if ((PropertyChangedEvent.ChangeType & EPropertyChangeType::Interactive) == 0)
		{
			RecacheMaterialInstanceUniformExpressions(&Instance, false);

			if (GIsEditor)
			{
				// Brute force all flush virtual textures if this material writes to any runtime virtual texture.
				if (Instance.WritesToRuntimeVirtualTexture() || Instance.GetCachedExpressionData().bHasMaterialCacheOutput)
				{
					ENQUEUE_RENDER_COMMAND(FlushVTCommand)([](FRHICommandListImmediate& RHICmdList)
					{
						UE::MaterialBuild::GetEngineHost().FlushVirtualTextureCache();
					});
				}
			}

			// The edit is done, so the caches its notifications cancelled can begin again: those of this instance if UpdateStaticPermutation
			// did not recache them, and those of the instances inheriting from it.
			FMaterialAsyncCacheTracker::Get().RecacheCancelledFor(Instance);
		}

		Instance.UpdateCachedData();
	}

	static void ApplyParentBeforeEdit(UMaterialInstance& Instance)
	{
		if (Instance.ParentBeforeEdit.IsSet())
		{
			UMaterialInterface* RequestedParent = Instance.Parent;
			UMaterialInterface* PreviousParent = Instance.ParentBeforeEdit.GetValue();
			Instance.ParentBeforeEdit.Reset();

			if (RequestedParent != PreviousParent && !GIsTransacting)
			{
				Instance.Parent = PreviousParent;

				FMaterialUpdateScope UpdateContext;
				if (UMaterialInstanceConstant* InstanceConstant = Cast<UMaterialInstanceConstant>(&Instance))
				{
					InstanceConstant->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(RequestedParent);
				}
				else
				{
					Instance.SetParentInternal(RequestedParent, true);
				}
			}
		}
	}

	static void PostEditUndo(UMaterialInstance& Instance)
	{
		TOptional<UMaterialInstance::FStaticStateBeforeUndo> StaticStateBefore = MoveTemp(Instance.StaticStateBeforeUndo);
		Instance.StaticStateBeforeUndo.Reset();

		// Note: Super::PostEditUndo() is called by UMaterialInstance::PostEditUndo() before delegating here,
		// Wait — in the original code, StaticStateBefore was moved BEFORE Super::PostEditUndo().
		// Let's preserve exact order: UMaterialInstance::PostEditUndo calls Super::PostEditUndo() after saving?
		// No, Super::PostEditUndo() doesn't touch StaticStateBeforeUndo, so moving it here or there is identical.
		const FStaticParameterSet RestoredStaticParameters = Instance.GetStaticParameters();
		if (StaticStateBefore.IsSet()
			&& (StaticStateBefore->StaticParameters != RestoredStaticParameters
				|| StaticStateBefore->StaticParameters.EditorOnly.MaterialLayers.LayerGuids != RestoredStaticParameters.EditorOnly.MaterialLayers.LayerGuids
				|| StaticStateBefore->BasePropertyOverrides != Instance.BasePropertyOverrides))
		{
			FMaterialUpdateScope UpdateContext;
			Instance.InitStaticPermutation(EMaterialShaderPrecompileMode::None);
			Instance.RecacheUniformExpressions(true);
			Instance.UpdateLightmassTextureTracking();
			UpdateContext.AddMaterialInstance(&Instance);
		}
	}

	static void PostTransacted(UMaterialInstance& Instance, const FTransactionObjectEvent& TransactionEvent)
	{
		if (TransactionEvent.GetEventType() != ETransactionObjectEventType::UndoRedo)
		{
			return;
		}
		TArray<FName> const& ChangedProperties = TransactionEvent.GetChangedProperties();
		if (ChangedProperties.Contains(GET_MEMBER_NAME_CHECKED(UMaterialInstance, bFinal)) || ChangedProperties.Contains(GET_MEMBER_NAME_CHECKED(UMaterialInstance, Parent)))
		{
			MaterialInstance_Private::RefreshDescendantStaticPermutationRules(Instance);
		}
	}

	static void AllMaterialsCacheResourceShadersForRendering(bool bUpdateProgressDialog, bool bCacheAllRemainingShaders)
	{
		FScopedSlowTask SlowTask(100.f, NSLOCTEXT("Engine", "CacheMaterialInstanceShadersMessage", "Caching material instance shaders"), true);
		if (bUpdateProgressDialog)
		{
			SlowTask.Visibility = ESlowTaskVisibility::ForceVisible;
			SlowTask.MakeDialog();
		}

		TArray<UObject*> MaterialInstanceArray;
		GetObjectsOfClass(UMaterialInstance::StaticClass(), MaterialInstanceArray, true, RF_ClassDefaultObject, EInternalObjectFlags::None);
		float TaskIncrement = (float)100.0f / MaterialInstanceArray.Num();

		// Begin every instance first so their translation DDC lookups overlap, then finish them as the lookups complete.
		const EMaterialShaderPrecompileMode PrecompileMode = bCacheAllRemainingShaders ? EMaterialShaderPrecompileMode::Default : EMaterialShaderPrecompileMode::None;
		TArray<FMaterialResourceDeferredDeletionArray> ResourcesToFree;
		ResourcesToFree.SetNum(MaterialInstanceArray.Num());

		MaterialTranslation::CacheMaterialsForBulkRecompile(MaterialInstanceArray.Num(), 0,
			[&MaterialInstanceArray, &ResourcesToFree, PrecompileMode](int32 InstanceIndex)
			{
				((UMaterialInstance*)MaterialInstanceArray[InstanceIndex])->BeginCacheResourceShadersForRendering(PrecompileMode, ResourcesToFree[InstanceIndex]);
			},
			[&MaterialInstanceArray, &ResourcesToFree, &SlowTask, bUpdateProgressDialog, TaskIncrement](int32 InstanceIndex)
			{
				((UMaterialInstance*)MaterialInstanceArray[InstanceIndex])->FinishCacheResourceShadersForRendering();
				FMaterial::DeferredDeleteArray(ResourcesToFree[InstanceIndex]);

				if (bUpdateProgressDialog)
				{
					SlowTask.EnterProgressFrame(TaskIncrement);
				}
			});
	}

	static void PreSaveEditor(UMaterialInstance& Instance, FObjectPreSaveContext ObjectSaveContext)
	{
		// Clean up on user commands only
		if (GCleanupTextureOverrides
			&& !ObjectSaveContext.IsProceduralSave()
			&& !ObjectSaveContext.IsFromAutoSave())
		{
			CleanupTextureOverrides(Instance);
		}

		// Saves the shader map derived data (e.g. Lightmass texture GUIDs), which is deferred while the shader map is pending.
		Instance.FinishPendingShaderMaps();
		// Even where FinishPendingShaderMaps defers by design (inside a completion or recache), saving would persist stale data.
		FMaterialAsyncCacheTracker::Get().CheckFinished(Instance, TEXT("PreSave"));
	}
#else
	static void AllMaterialsCacheResourceShadersForRendering(bool bCacheAllRemainingShaders)
	{
		TArray<UObject*> MaterialInstanceArray;
		GetObjectsOfClass(UMaterialInstance::StaticClass(), MaterialInstanceArray, true, RF_ClassDefaultObject, EInternalObjectFlags::None);
		for (UObject* MaterialInstanceObj : MaterialInstanceArray)
		{
			UMaterialInstance* MaterialInstance = (UMaterialInstance*)MaterialInstanceObj;
			MaterialInstance->CacheResourceShadersForRendering(bCacheAllRemainingShaders ? EMaterialShaderPrecompileMode::Default : EMaterialShaderPrecompileMode::None);
		}
	}
#endif // WITH_EDITOR
};

#if WITH_EDITORONLY_DATA
bool MaterialInstance_ConsumeLegacySavedCachedDataFlagImpl(UMaterialInstance& Instance)
{
	return FMaterialInstanceBuildAccess::ConsumeLegacySavedCachedDataFlag(Instance);
}

void MaterialInstance_SerializeLegacyOverrideFlagImpl(UMaterialInstance& Instance, FArchive& Ar)
{
	FMaterialInstanceBuildAccess::SerializeLegacyOverrideFlag(Instance, Ar);
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
void MaterialInstance_SerializeEditorImpl(UMaterialInstance& Instance, FArchive& Ar)
{
	FMaterialInstanceBuildAccess::SerializeEditor(Instance, Ar);
}

void MaterialInstance_SerializeLegacyStaticParametersImpl(UMaterialInstance& Instance, FArchive& Ar)
{
	FMaterialInstanceBuildAccess::SerializeLegacyStaticParameters(Instance, Ar);
}

bool MaterialInstance_CanEditChangeImpl(const UMaterialInstance& Instance, const FProperty* InProperty)
{
	return FMaterialInstanceBuildAccess::CanEditChange(Instance, InProperty);
}

void MaterialInstance_PostEditChangePropertyImpl(UMaterialInstance& Instance, FPropertyChangedEvent& PropertyChangedEvent)
{
	FMaterialInstanceBuildAccess::PostEditChangeProperty(Instance, PropertyChangedEvent);
}

void MaterialInstance_PreEditUndoImpl(UMaterialInstance& Instance)
{
	// Called from UMaterialInstance::PostEditChangeProperty while ParentBeforeEdit is set, so the parent it holds is applied
	// before anything else sees the edit. The static state before an undo is captured by UMaterialInstance::PreEditUndo.
	FMaterialInstanceBuildAccess::ApplyParentBeforeEdit(Instance);
}

void MaterialInstance_PostEditUndoImpl(UMaterialInstance& Instance)
{
	FMaterialInstanceBuildAccess::PostEditUndo(Instance);
}

void MaterialInstance_PostTransactedImpl(UMaterialInstance& Instance, const FTransactionObjectEvent& TransactionEvent)
{
	FMaterialInstanceBuildAccess::PostTransacted(Instance, TransactionEvent);
}

void MaterialInstance_PreSaveEditorImpl(UMaterialInstance& Instance, FObjectPreSaveContext ObjectSaveContext)
{
	FMaterialInstanceBuildAccess::PreSaveEditor(Instance, ObjectSaveContext);
}
#endif // WITH_EDITOR

} // namespace UE::Materials::Private

void UE::Materials::FMaterialShaderRecache::CacheAllMaterialInstances(bool bUpdateProgressDialog, bool bCacheAllRemainingShaders)
{
#if WITH_EDITOR
	Private::FMaterialInstanceBuildAccess::AllMaterialsCacheResourceShadersForRendering(bUpdateProgressDialog, bCacheAllRemainingShaders);
#else
	Private::FMaterialInstanceBuildAccess::AllMaterialsCacheResourceShadersForRendering(bCacheAllRemainingShaders);
#endif
}

#if WITH_EDITORONLY_DATA
bool FMaterialInstanceEngineExtension::UpdateLightmassTextureTracking()
{
#if WITH_EDITOR
	UMaterialInstance& Instance = GetOwner();
	// Instances loaded before the engine object exists keep their texture GUIDs until their next update.
	if (!GEngine)
	{
		return false;
	}

	bool bTexturesHaveChanged = false;
	TArray<UTexture*> UsedTextures;
	TArray<FGuid>& ReferencedTextureGuids = Instance.GetPartial<FMaterialInstanceBuildData>().ReferencedTextureGuids;

	Instance.GetUsedTextures(UsedTextures);
	if (UsedTextures.Num() != ReferencedTextureGuids.Num())
	{
		bTexturesHaveChanged = true;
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
#else
	return false;
#endif
}

void FMaterialInstanceEngineExtension::ClearFinalStash()
{
	UMaterialInstance& Instance = GetOwner();
	Instance.GetPartial<FMaterialInstanceBuildData>().FinalStash = FMaterialInstanceFinalStash();
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
bool FMaterialInstanceEngineExtension::SetMaterialUsageEditor(int32 Usage)
{
	UMaterialInstance& UsageTarget = GetOwner();

	// No Modify or PreEditChange runs on this path, and the pending caches of the instance and of the instances derived from
	// it read the usage flag written below.
	FMaterialAsyncCacheTracker::Get().CancelForEdit(UsageTarget);

	// Open a material update context so this material can be modified safely.
	{
		FMaterialUpdateScope UpdateContext(
			// We need to sync with the rendering thread but don't reregister components
			// because SetMaterialUsage may be called during registration!
			EMaterialUpdateOptions::SyncWithRenderingThread
		);
		UpdateContext.AddMaterialInstance(&UsageTarget);

		// If the flag is missing in the editor, set it, and recompile shaders.
		UsageTarget.SetUsageByFlag(static_cast<EMaterialUsage>(Usage), true);

		// Compile and force the Id to be regenerated, since we changed the material in a way that changes compilation
		UsageTarget.CacheResourceShadersForRendering(EMaterialShaderPrecompileMode::None);
	}

	// Mark the package dirty so that hopefully it will be saved with the new usage flag.
	UsageTarget.MarkPackageDirty();

	// Rebuild any open material instance editors.
	UE::MaterialBuild::GetEngineHost().RebuildMaterialInstanceEditors(UsageTarget.GetMaterial());
	return true;
}

bool FMaterialInstanceEngineExtension::UpdateParameters()
{
	UMaterialInstance& Instance = GetOwner();
	bool bDirty = false;
	UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData();
	if (Instance.IsTemplate(RF_ClassDefaultObject) == false && EditorOnly)
	{
		// Get a pointer to the parent material.
		UMaterial* ParentMaterial = NULL;
		UMaterialInstance* ParentInst = &Instance;
		while (ParentInst && ParentInst->Parent)
		{
			if (ParentInst->Parent->IsA(UMaterial::StaticClass()))
			{
				ParentMaterial = Cast<UMaterial>(ParentInst->Parent);
				break;
			}
			else
			{
				ParentInst = Cast<UMaterialInstance>(ParentInst->Parent);
			}
		}

		if (ParentMaterial)
		{
			bDirty = UE::Materials::Private::FMaterialBuildEngineFixups::UpdateParameterSets(Instance, ParentMaterial);
		}

		if (Instance.StaticParametersRuntime.bHasMaterialLayers && Instance.Parent)
		{
			FMaterialLayersFunctions ParentLayers;
			if (Instance.Parent->GetMaterialLayers(ParentLayers))
			{
				TArray<int32> RemapLayerIndices;
				if (FMaterialLayersFunctions::ResolveParent(ParentLayers,
					ParentLayers.EditorOnly,
					Instance.StaticParametersRuntime.MaterialLayers,
					EditorOnly->StaticParameters.MaterialLayers,
					RemapLayerIndices))
				{
					Instance.RemapLayerParameterIndices(RemapLayerIndices);
					bDirty = true;
				}
			}
		}

		if (bDirty)
		{
			FObjectCacheEventSink::NotifyMaterialChanged_Concurrent(&Instance);
		}
	}
	return bDirty;
}

bool FMaterialInstanceEngineExtension::HasStashedStaticPermutationOverrides() const
{
	const UMaterialInstance& Instance = GetOwner();
	return Instance.GetPartial<FMaterialInstanceBuildData>().FinalStash.bValid;
}

bool FMaterialInstanceEngineExtension::EnforceFinal()
{
	UMaterialInstance& Instance = GetOwner();
	UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData();
	if (!EditorOnly || Instance.bIsStaticMeshUsagePreview || Instance.IsA<UMaterialInstanceDynamic>() || Instance.GetPackage()->HasAnyPackageFlags(PKG_FilterEditorOnly))
	{
		return false;
	}

	FMaterialInstanceBuildData& BuildData = Instance.GetPartial<FMaterialInstanceBuildData>();
	FMaterialInstanceFinalStash& Stash = BuildData.FinalStash;
	FMaterialInstanceLayerValueKeys& LayerValueKeys = BuildData.LayerValueKeys;
	const bool bBelowFinal = Instance.FindFinalAncestor() != nullptr;

	FMaterialLayersFunctions ParentLayers;
	if (Instance.Parent)
	{
		Instance.Parent->GetMaterialLayers(ParentLayers);
	}
	const bool bParentHasLayerGuids = ParentLayers.EditorOnly.LayerGuids.Num() == ParentLayers.Layers.Num() && !ParentLayers.Layers.IsEmpty();

	bool bChanged = false;

	if (Stash.bValid && !bBelowFinal)
	{
		if (Stash.StaticParametersRuntime.bHasMaterialLayers)
		{
			MaterialInstance_Private::RekeyLayerParameterValues(Instance, LayerValueKeys.LayerValueGuids, Stash.StaticParameters.MaterialLayers.LayerGuids);
			LayerValueKeys = FMaterialInstanceLayerValueKeys();
		}

		Instance.StaticParametersRuntime = MoveTemp(Stash.StaticParametersRuntime);
		EditorOnly->StaticParameters = MoveTemp(Stash.StaticParameters);
		Instance.BasePropertyOverrides.CopyPermutingOverrides(Stash.BasePropertyOverrides);
		Stash = FMaterialInstanceFinalStash();
		bChanged = true;

		if (GIsEditor && Instance.Parent && !FUObjectThreadContext::Get().IsRoutingPostLoad)
		{
			Instance.UpdateParameters();
		}
	}

	if (bBelowFinal && Instance.HasStaticPermutationOverrides())
	{
		if (!Stash.bValid)
		{
			Stash.bValid = true;
			Stash.StaticParametersRuntime = Instance.StaticParametersRuntime;
			Stash.StaticParameters = EditorOnly->StaticParameters;
			Stash.BasePropertyOverrides = Instance.BasePropertyOverrides;

			if (Instance.StaticParametersRuntime.bHasMaterialLayers)
			{
				TArray<FGuid> const& OwnLayerGuids = EditorOnly->StaticParameters.MaterialLayers.LayerGuids;
				TArray<FGuid> InheritedLayerGuids;
				if (bParentHasLayerGuids)
				{
					InheritedLayerGuids = ParentLayers.EditorOnly.LayerGuids;
				}
				else if (Instance.StaticParametersRuntime.MaterialLayers == ParentLayers.GetRuntime())
				{
					InheritedLayerGuids = OwnLayerGuids;
				}
				MaterialInstance_Private::RekeyLayerParameterValues(Instance, OwnLayerGuids, InheritedLayerGuids);
			}
		}

		Instance.StaticParametersRuntime.Empty();
		EditorOnly->StaticParameters.Empty();
		Instance.BasePropertyOverrides.ClearPermutingOverrides();
		bChanged = true;
	}

	if (!Instance.StaticParametersRuntime.bHasMaterialLayers && bParentHasLayerGuids && (bBelowFinal || !LayerValueKeys.LayerValueGuids.IsEmpty()))
	{
		const TArray<FGuid> KeyedByLayerGuids = LayerValueKeys.LayerValueGuids.IsEmpty() ? MaterialInstance_Private::GetAuthoredLayerGuids(Instance.Parent) : LayerValueKeys.LayerValueGuids;
		if (!KeyedByLayerGuids.IsEmpty() && KeyedByLayerGuids != ParentLayers.EditorOnly.LayerGuids)
		{
			MaterialInstance_Private::RekeyLayerParameterValues(Instance, KeyedByLayerGuids, ParentLayers.EditorOnly.LayerGuids);
			bChanged = true;
		}

		if (bBelowFinal)
		{
			LayerValueKeys.LayerValueGuids = ParentLayers.EditorOnly.LayerGuids;
		}
		else
		{
			LayerValueKeys = FMaterialInstanceLayerValueKeys();
		}
	}

	return bChanged;
}

EDataValidationResult FMaterialInstanceEngineExtension::IsBuildDataValid(FDataValidationContext& Context) const
{
	const UMaterialInstance& Instance = GetOwner();
	if (Instance.HasStashedStaticPermutationOverrides())
	{
		Context.AddError(FText::Format(NSLOCTEXT("MaterialInstance", "StaticPermutationUnderFinal", "{0} derives from final {1}, so its overrides that generate shader permutations are blocked. Clear them with Clear Blocked Overrides in the material instance editor."),
			FText::FromString(Instance.GetPathName()), FText::FromString(GetPathNameSafe(Instance.FindFinalAncestor()))));
		return EDataValidationResult::Invalid;
	}
	return EDataValidationResult::NotValidated;
}

void FMaterialInstanceEngineExtension::ValidateStaticPermutationAllowed()
{
	UMaterialInstance& Instance = GetOwner();
	const bool bOldDisallowStaticParameterPermutations = Instance.bDisallowStaticParameterPermutations;
	Instance.bDisallowStaticParameterPermutations = !UE::Materials::Private::FMaterialInstanceBuildAccess::IsStaticPermutationAllowedForCandidateParent(Instance, Instance.Parent);

	if (!bOldDisallowStaticParameterPermutations && Instance.bDisallowStaticParameterPermutations && Instance.GetPackage() != GetTransientPackage())
	{
		if (Instance.HasStashedStaticPermutationOverrides())
		{
			UE_LOGF(LogMaterial, Warning,
				"Material instance '%ls' derives from final '%ls', so its overrides that generate shader permutations are blocked.",
				*Instance.GetPathName(), *GetPathNameSafe(Instance.FindFinalAncestor()));
		}
		else if (Instance.bHasStaticPermutationResource)
		{
			UE_LOGF(LogMaterial, Warning,
				"Material instance '%ls' has overrides that generate shader permutations, but parent '%ls' does not allow them.",
				*Instance.GetPathName(), *GetPathNameSafe(Instance.Parent));
		}
	}
}

void FMaterialInstanceEngineExtension::UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialInstanceBasePropertyOverrides& NewBasePropertyOverrides, bool bForceStaticPermutationUpdate, FMaterialUpdateContext* MaterialUpdateContext)
{
	UMaterialInstance& Instance = GetOwner();
	UMaterialInstanceEditorOnlyData* EditorOnly = Instance.GetEditorOnlyData();
	FStaticParameterSet CompareParameters = NewParameters;

	TrimToOverriddenOnlyBuild(CompareParameters.StaticSwitchParameters);
	TrimToOverriddenOnlyBuild(CompareParameters.EditorOnly.StaticComponentMaskParameters);

	if (CompareParameters.bHasMaterialLayers && Instance.Parent)
	{
		FMaterialLayersFunctions ParentLayers;
		if (Instance.Parent->GetMaterialLayers(ParentLayers))
		{
			if (FMaterialLayersFunctions::MatchesParent(
				CompareParameters.MaterialLayers,
				CompareParameters.EditorOnly.MaterialLayers,
				ParentLayers,
				ParentLayers.EditorOnly))
			{
				CompareParameters.bHasMaterialLayers = false;
				CompareParameters.MaterialLayers.Empty();
			}
		}
	}

	const FStaticParameterSet CurrentParameters = Instance.GetStaticParameters();
	const FMaterialInstanceBasePropertyOverrides CurrentBasePropertyOverrides = Instance.BasePropertyOverrides;
	const bool bShouldEnforceFinal = EditorOnly && !Instance.bIsStaticMeshUsagePreview && (Instance.FindFinalAncestor() || Instance.GetPartial<FMaterialInstanceBuildData>().FinalStash.bValid);

	if (CurrentParameters != CompareParameters || CurrentBasePropertyOverrides != NewBasePropertyOverrides || bForceStaticPermutationUpdate || bShouldEnforceFinal)
	{
		FMaterialAsyncCacheTracker::Get().CancelForEdit(Instance);
	}

	bool bEnforcedFinal = false;
	if (bShouldEnforceFinal)
	{
		Instance.StaticParametersRuntime = CompareParameters.GetRuntime();
		EditorOnly->StaticParameters = CompareParameters.EditorOnly;
		Instance.BasePropertyOverrides = NewBasePropertyOverrides;
		bEnforcedFinal = Instance.EnforceFinal();
		CompareParameters = Instance.GetStaticParameters();
	}
	else
	{
		Instance.BasePropertyOverrides = NewBasePropertyOverrides;
	}

	const bool bParamsHaveChanged = CurrentParameters != CompareParameters;
	const bool bBasePropertyOverridesHaveChanged = CurrentBasePropertyOverrides != Instance.BasePropertyOverrides;

	Instance.UpdateOverridableBaseProperties();

	const bool bHasBasePropertyOverrides = Instance.HasOverridenBaseProperties();

	const bool bWantsStaticPermutationResource = Instance.Parent && (!CompareParameters.IsEmpty() || bHasBasePropertyOverrides);
	const bool bRecacheShaders = (Instance.bHasStaticPermutationResource != bWantsStaticPermutationResource) || bParamsHaveChanged || (bBasePropertyOverridesHaveChanged && bWantsStaticPermutationResource) || bForceStaticPermutationUpdate || bEnforcedFinal;

	if (bRecacheShaders)
	{
		FMaterialAsyncCacheTracker::FResourceCacheScope ResourceCacheScope(Instance);
		FMaterialAsyncCacheTracker::Get().PrepareForResourceCache(Instance);

		FlushRenderingCommands();

		CancelPendingStaticPermutationCachesBuild(Instance.StaticPermutationMaterialResources);

		Instance.bHasStaticPermutationResource = bWantsStaticPermutationResource || (bForceStaticPermutationUpdate && (Instance.bIsStaticMeshUsagePreview || !Instance.FindFinalAncestor()));
		Instance.StaticParametersRuntime = CompareParameters.GetRuntime();
		if (EditorOnly)
		{
			EditorOnly->StaticParameters = CompareParameters.EditorOnly;
		}

		if (!Instance.GetInstanceRenderProxy() && Instance.Parent && !Instance.IsRenderRedundant() && Instance.InitializeRenderProxy(UMaterialInstance::ERenderProxyInitMode::Deferred))
		{
			Instance.FlushFallbackProxyDependents();
		}

		Instance.UpdateCachedData();
		Instance.CacheResourceShadersForRendering(EMaterialShaderPrecompileMode::None);
		Instance.RecacheUniformExpressions(true);

		Instance.ValidateStaticPermutationAllowed();
	}

	const bool bAddToUpdateContext = bRecacheShaders || bBasePropertyOverridesHaveChanged;

	if (bAddToUpdateContext)
	{
		if (MaterialUpdateContext != nullptr)
		{
			UE::MaterialBuild::GetEngineHost().AddMaterialInstanceToUpdate(*MaterialUpdateContext, Instance);
		}
		else
		{
			FMaterialUpdateScope LocalMaterialUpdateContext(EMaterialUpdateOptions::RecreateRenderStates);
			LocalMaterialUpdateContext.AddMaterialInstance(&Instance);
		}
	}
}

void FMaterialInstanceEngineExtension::AppendReferencedTextureGuids(TArray<FGuid>& OutGuids) const
{
	const UMaterialInstance& Instance = GetOwner();
	Instance.FinishPendingShaderMaps();
	OutGuids.Append(Instance.GetPartial<FMaterialInstanceBuildData>().ReferencedTextureGuids);
}

void FMaterialInstanceEngineExtension::OnParentChangedEditor()
{
	MaterialInstance_Private::RefreshDescendantStaticPermutationRules(GetOwner());
}

void FMaterialInstanceEngineExtension::ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode)
{
	UMaterialInstance& Instance = GetOwner();
	FMaterialAsyncCacheTracker::FResourceCacheScope ResourceCacheScope(Instance);
	FMaterialAsyncCacheTracker::Get().PrepareForResourceCache(Instance);
	// The pending caches of the instances derived from this one read the cached data replaced below.
	FMaterialAsyncCacheTracker::Get().CancelForEdit(Instance);
	CancelPendingStaticPermutationCachesBuild(Instance.StaticPermutationMaterialResources);
	Instance.UpdateCachedData();
	Instance.CacheResourceShadersForRendering(CompileMode);
}

uint32 FMaterialInstanceEngineExtension::AppendParameterStateIdCRC(uint32 CurrentCRC) const
{
	const UMaterialInstanceConstant* Constant = Cast<UMaterialInstanceConstant>(&GetOwner());
	return Constant ? FCrc::TypeCrc32(Constant->GetPartial<FMaterialInstanceConstantBuildData>().ParameterStateId, CurrentCRC) : CurrentCRC;
}
#endif // WITH_EDITOR

#if WITH_EDITOR
bool FMaterialInstanceBuildData::SetMaterialLayers(const FMaterialLayersFunctions& LayersValue)
{
	return UE::Materials::Private::FMaterialInstanceBuildAccess::SetMaterialLayers(GetOwner(), LayersValue);
}

bool FMaterialInstanceBuildData::IsStaticPermutationAllowedForCandidateParent(UMaterialInterface* CandidateParent) const
{
	return UE::Materials::Private::FMaterialInstanceBuildAccess::IsStaticPermutationAllowedForCandidateParent(GetOwner(), CandidateParent);
}

bool FMaterialInstanceBuildData::IsStaticParameterStashedForFinal(const FMaterialParameterInfo& InParameterInfo) const
{
	return UE::Materials::Private::FMaterialInstanceBuildAccess::IsStaticParameterStashedForFinal(GetOwner(), InParameterInfo);
}

bool FMaterialInstanceBuildData::ClearStashedStaticPermutationOverrides()
{
	return UE::Materials::Private::FMaterialInstanceBuildAccess::ClearStashedStaticPermutationOverrides(GetOwner());
}

void FMaterialInstanceBuildData::RefreshDescendantsAfterFinalChange()
{
	MaterialInstance_Private::RefreshDescendantStaticPermutationRules(GetOwner());
}

TSoftObjectPtr<UObject> FMaterialInstanceBuildData::GetEnumerationObject(int32 Index) const
{
	return UE::Materials::Private::FMaterialInstanceBuildAccess::GetEnumerationObject(GetOwner(), Index);
}

void FMaterialInstanceBuildData::UpdateParameterNames()
{
	UE::Materials::Private::FMaterialInstanceBuildAccess::UpdateParameterNames(GetOwner());
}
#endif // WITH_EDITOR
