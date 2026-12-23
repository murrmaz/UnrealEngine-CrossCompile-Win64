// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshBuildEvents.h"

#if WITH_EDITOR

#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "DistanceFieldAtlas.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "EngineLogs.h"
#include "HAL/LowLevelMemTracker.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MeshCardBuild.h"
#include "MeshCardRepresentation.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Rendering/NaniteResources.h"
#include "RenderingThread.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

FStaticMeshRenderData& FStaticMeshBuildEvents::GetPlatformStaticMeshRenderData(const ITargetPlatform* Platform)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::GetPlatformStaticMeshRenderData);

	UStaticMesh* Mesh = &GetOwner();
	check(Mesh && Mesh->GetRenderData());
	const FStaticMeshLODSettings& PlatformLODSettings = Platform->GetStaticMeshLODSettings();
	FString PlatformDerivedDataKey = UE::StaticMesh::Private::BuildStaticMeshDerivedDataKey(
		UE::StaticMesh::Private::BuildStaticMeshDerivedDataKeySuffix(Platform, Mesh, PlatformLODSettings.GetLODGroup(Mesh->GetLODGroup())));
	if (Mesh->IsLoadedFromCookedPackage())
	{
		return *Mesh->GetRenderData();
	}

	// The running render data comes first, then the render data cached for other platforms, the most recently cached first.
	auto MatchesPlatform = [Mesh, Platform, &PlatformDerivedDataKey](FStaticMeshRenderDataBuildData& BuildData) -> bool
	{
		if (BuildData.DerivedDataKey == PlatformDerivedDataKey)
		{
			BuildData.SupportedPlatforms.Add(Platform);
			return true;
		}

		if (BuildData.SupportedPlatforms.Contains(Platform) && IsRunningCookCommandlet())
		{
			UE_LOGF(LogStaticMesh, Error,
				"Indeterminism in GetPlatformStaticMeshRenderData call to BuildStaticMeshDerivedDataKey. Using the previously computed RenderData even though the key is now different."
				"\n\tStaticMesh=%ls, Platform=%ls"
				"\n\tPreviousKey=%ls"
				"\n\tCurrentKey =%ls",
				*Mesh->GetPathName(), *Platform->PlatformName(),
				*BuildData.DerivedDataKey, *PlatformDerivedDataKey);
			return true;
		}
		return false;
	};

	FStaticMeshRenderData* PlatformRenderData = nullptr;
	if (MatchesPlatform(RunningBuildData))
	{
		PlatformRenderData = Mesh->GetRenderData();
	}
	else
	{
		for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
		{
			if (MatchesPlatform(Cached.BuildData))
			{
				PlatformRenderData = Cached.RenderData.Get();
				break;
			}
		}
	}

	if (PlatformRenderData == nullptr)
	{
		const bool bIsInGameThread = IsInGameThread();

		if (!Mesh->HasCachedNaniteAssemblyReferences() &&
			ensureMsgf(bIsInGameThread, TEXT("Nanite Assembly references were not pre-cached on the game thread. Build will likely fail")))
		{
			Mesh->RecacheNaniteAssemblyReferences();
		}

		// Cache render data for this platform and keep it as the most recently cached one.
		FStaticMeshPlatformRenderData Cached;
		Cached.RenderData = MakeUnique<FStaticMeshRenderData>();
		UE::StaticMesh::CacheRenderData(*Cached.RenderData, Cached.BuildData, Platform, Mesh, PlatformLODSettings);
		check(Cached.BuildData.DerivedDataKey == PlatformDerivedDataKey);
		Cached.BuildData.SupportedPlatforms.Add(Platform);
		PlatformRenderData = Cached.RenderData.Get();
		CachedPlatformRenderData.Insert(MoveTemp(Cached), 0);
	}
	check(PlatformRenderData);
	return *PlatformRenderData;
}

void FStaticMeshBuildEvents::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	UStaticMesh& Mesh = GetOwner();

	if (!IsRunningCookCommandlet())
	{
		// Drop bulk data after serialization as editor streams from DDC and doesn't need it to be resident.
		// When running the cook commandlet multiple platforms might share the same FStaticMeshRenderData,
		// so we defer the dropping to ClearAllCachedCookedPlatformData.
		FStaticMeshRenderData& PlatformRenderData = GetPlatformStaticMeshRenderData(TargetPlatform);
		Nanite::DropBulkData(*PlatformRenderData.GetNaniteResources());
	}
}

void FStaticMeshBuildEvents::ClearAllCachedCookedPlatformData()
{
	UStaticMesh& Mesh = GetOwner();

	// The render data of the cached platforms die with the array: free their vertex factories first
	for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		if (Cached.RenderData)
		{
			UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(*Cached.RenderData);
		}
	}
	CachedPlatformRenderData.Empty();
	Nanite::DropBulkData(*Mesh.GetRenderData()->GetNaniteResources());
	RunningBuildData.NumCacheAttempts = 0;
}

bool FStaticMeshBuildEvents::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	UStaticMesh& Mesh = GetOwner();

	if (Mesh.IsCompiling())
	{
		return false;
	}

	if ((GDistanceFieldAsyncQueue != nullptr && GDistanceFieldAsyncQueue->GetNumOutstandingTasks(&Mesh) > 0) ||
		(GCardRepresentationAsyncQueue != nullptr && GCardRepresentationAsyncQueue->GetNumOutstandingTasks(&Mesh) > 0))
	{
		return false;
	}

	FStaticMeshRenderData& PlatformRenderData = GetPlatformStaticMeshRenderData(TargetPlatform);

	FStaticMeshRenderDataBuildData* PlatformBuildDataPtr = FindBuildDataForWrite(PlatformRenderData);
	check(PlatformBuildDataPtr); // GetPlatformStaticMeshRenderData returns the running render data or a cached one, both of which have build data.
	FStaticMeshRenderDataBuildData& PlatformBuildData = *PlatformBuildDataPtr;

	bool bFailed = false;
	if (!PlatformBuildData.NaniteBuildData->EditorData.RebuildBulkDataFromCacheAsync(PlatformRenderData.NaniteData->Resources, &Mesh, bFailed))
	{
		return false;
	}

	if (bFailed)
	{
		if (PlatformBuildData.NumCacheAttempts >= 2)
		{
			UE_LOGF(LogStaticMesh, Error,
				"Failed to recover Nanite streaming from DDC for '%ls', even after multiple attempts. "
				"Abandoning the attempt to build the static mesh renderdata; the mesh will be broken at runtime.", *Mesh.GetPathName());
			return true;
		}
		UE_LOGF(LogStaticMesh, Log, "Failed to recover Nanite streaming from DDC for '%ls'. Rebuilding and retrying.", *Mesh.GetPathName());

		// This should be a very rare event. For simplicity, rebuild the entire render data, but keep the build data that
		// the next attempt needs.
		FStaticMeshRenderDataBuildData RetryBuildData;
		RetryBuildData.CopyCacheRetryData(PlatformBuildData);
		PlatformBuildData = MoveTemp(RetryBuildData);

		UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(PlatformRenderData);
		PlatformRenderData.~FStaticMeshRenderData();
		new (&PlatformRenderData) FStaticMeshRenderData();

		PlatformBuildData.NaniteBuildData->EditorData.SetHasBuildFromDDCError(true);
		UE::StaticMesh::CacheRenderData(PlatformRenderData, PlatformBuildData, TargetPlatform, &Mesh, TargetPlatform->GetStaticMeshLODSettings());
		return false;
	}

	return true;
}

void FStaticMeshBuildEvents::CacheDerivedData()
{
	UStaticMesh& Mesh = GetOwner();

	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::CacheDerivedData);
	LLM_SCOPE_BYNAME(TEXT("AssetCompilation/StaticMesh"));

	const bool bIsInGameThread = IsInGameThread();

#if WITH_EDITORONLY_DATA
	// Pre-build asset normalization. This block is the only sanctioned place on the build path
	// that may mutate the asset: it must run before the derived data key is computed below and
	// must be deterministic. The build itself (FStaticMeshBuilder::Build) must treat the asset
	// as read-only so that repeated builds from identical source data produce identical keys
	// and payloads.
	Mesh.ConvertLegacySourceData();
	FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();

	// Populate the triangle/vertex count caches consumed by IsReductionActive() here, with the
	// canonical computation, so reduction decisions don't depend on which code path populated
	// them lazily.
	for (int32 LodIndex = 0; LodIndex < EditorData.GetNumSourceModels(); ++LodIndex)
	{
		EditorData.GetSourceModel(LodIndex).EnsureMeshDescriptionCountCache();
	}

	if (!Mesh.HasCachedNaniteAssemblyReferences() &&
		ensureMsgf(bIsInGameThread, TEXT("Nanite Assembly references were not pre-cached on the game thread. Build will likely fail")))
	{
		Mesh.RecacheNaniteAssemblyReferences();
	}
#endif
	// Cache derived data for the running platform.
	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	check(RunningPlatform);
	const FStaticMeshLODSettings& LODSettings = RunningPlatform->GetStaticMeshLODSettings();

	TUniquePtr<class FStaticMeshRenderData> OldMeshRenderData;
	if (Mesh.GetRenderData())
	{
		// This is the responsibility of the caller to ensure this has been called
		// on the main thread when calling CacheDerivedData() from another thread.
		if (bIsInGameThread)
		{
			// Cancel any previous async builds before modifying RenderData
			// This can happen during import as the mesh is rebuilt redundantly
			if (GDistanceFieldAsyncQueue)
			{
				GDistanceFieldAsyncQueue->CancelBuild(&Mesh);
			}

			if (GCardRepresentationAsyncQueue)
			{
				GCardRepresentationAsyncQueue->CancelBuild(&Mesh);
			}
		}

		if (Mesh.AreRenderingResourcesInitialized())
		{
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			OldMeshRenderData = MoveTemp(Mesh.RenderData);
			PRAGMA_ENABLE_DEPRECATION_WARNINGS
		}
	}

	Mesh.SetRenderData(MakeUnique<FStaticMeshRenderData>());
	CacheRunningRenderData(RunningPlatform, LODSettings);

	// If the render data was initialized on the render thread, we need to clean it up
	if (OldMeshRenderData)
	{
		// on the game thread, this might use batching but on any other thread
		// it will send render commands to release the resource
		UE::StaticMesh::FRenderDataEngine::ReleaseResources(*OldMeshRenderData);

		if (IsInGameThread())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(OldMeshRenderDataFence);
			// On the game thread, it's currently hard to know if batching is being used
			// so we need to use a fence and wait.
			Mesh.ReleaseResourcesFence.BeginFence();
			Mesh.ReleaseResourcesFence.Wait();

			// The release has completed: free the vertex factories before the render data is destroyed
			UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(*OldMeshRenderData);
		}
		else
		{
			// when batching isn't used, we can avoid the wait by just queueing the deletion
			// on the render thread.
			ENQUEUE_RENDER_COMMAND(DestroyOldMeshRenderData)(
				[OldMeshRenderData = MoveTemp(OldMeshRenderData)](FRHICommandListBase&) mutable
				{
					// Runs after the release commands queued above: free the vertex factories before the render data is destroyed
					UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(*OldMeshRenderData);
				});
		}
	}
}

void FStaticMeshBuildEvents::PrepareDerivedDataForActiveTargetPlatforms()
{
	UStaticMesh& Mesh = GetOwner();

	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::PrepareDerivedDataForActiveTargetPlatforms);

	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	const TArray<ITargetPlatform*>& TargetPlatforms = TargetPlatformManager.GetActiveTargetPlatforms();
	for (int32 PlatformIndex = 0; PlatformIndex < TargetPlatforms.Num(); ++PlatformIndex)
	{
		ITargetPlatform* Platform = TargetPlatforms[PlatformIndex];
		if (Platform != RunningPlatform)
		{
			GetPlatformStaticMeshRenderData(Platform);
		}
	}

	// Now that they are in local DDC cache, clear them to save memory
	// next time they are read it will be fast anyway.
	Mesh.ClearAllCachedCookedPlatformData();
}

void FStaticMeshBuildEvents::CacheRunningRenderData(const ITargetPlatform* TargetPlatform, const FStaticMeshLODSettings& LODSettings)
{
	UStaticMesh& Mesh = GetOwner();
	check(Mesh.GetRenderData());

	ResetRunningRenderDataBuildData();
	UE::StaticMesh::CacheRenderData(*Mesh.GetRenderData(), RunningBuildData, TargetPlatform, &Mesh, LODSettings);
}

FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData()
	: NaniteBuildData(MakeUnique<FStaticMeshNaniteBuildData>())
{
}

FStaticMeshRenderDataBuildData::~FStaticMeshRenderDataBuildData() = default;
FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData(FStaticMeshRenderDataBuildData&&) = default;
FStaticMeshRenderDataBuildData& FStaticMeshRenderDataBuildData::operator=(FStaticMeshRenderDataBuildData&&) = default;

namespace UE::StaticMesh::Private
{

constexpr int32 StaticMeshRayTracingSupportForCookVersion = 1;

void HashStaticMeshRayTracingSupportForCook(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	FCbFieldViewIterator ArgField(Args);
	const int32 Version = (ArgField++).AsInt32();
	if (Version != StaticMeshRayTracingSupportForCookVersion)
	{
		Context.LogError(FString::Printf(TEXT("Unsupported version %d."), Version));
		return;
	}
	const FString PlatformName((ArgField++).AsString());
	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(PlatformName);
	if (!TargetPlatform)
	{
		Context.LogError(FString::Printf(TEXT("Target platform %s is not available."), *PlatformName));
		return;
	}
	const bool bUsesRayTracing = UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform);
	Context.Update(&bUsesRayTracing, sizeof(bUsesRayTracing));
}

UE_COOK_DEPENDENCY_FUNCTION(HashStaticMeshRayTracingSupportForCook, HashStaticMeshRayTracingSupportForCook);

void RecordStaticMeshRayTracingSupportForCook(UE::Cook::FCookEventContext& CookContext)
{
	// Cooked static mesh data keeps or strips its ray tracing data based on the target platform's ray tracing
	// settings, and the reads of those settings are excluded from automatic config-access tracking (see
	// UStaticMesh::DoesTargetPlatformUseRayTracing), so record the dependency explicitly for the platform being
	// cooked.
	FCbWriter Writer;
	Writer << StaticMeshRayTracingSupportForCookVersion;
	Writer << CookContext.GetTargetPlatform()->PlatformName();
	CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::Function(
		UE_COOK_DEPENDENCY_FUNCTION_CALL(HashStaticMeshRayTracingSupportForCook), Writer.Save()));
}

void HashStaticMeshCardRepresentationForCook(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	FCbFieldViewIterator ArgField(Args);
	const int32 Version = (ArgField++).AsInt32();
	if (Version != StaticMeshCardRepresentationForCookVersion)
	{
		Context.LogError(FString::Printf(TEXT("Unsupported version %d."), Version));
		return;
	}
	const FString PlatformName((ArgField++).AsString());
	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(PlatformName);
	if (!TargetPlatform)
	{
		Context.LogError(FString::Printf(TEXT("Target platform %s is not available."), *PlatformName));
		return;
	}
	const bool bKeepsCards = FRenderDataEngine::KeepsCardRepresentationData(TargetPlatform);
	Context.Update(&bKeepsCards, sizeof(bKeepsCards));
}

UE_COOK_DEPENDENCY_FUNCTION(HashStaticMeshCardRepresentationForCook, HashStaticMeshCardRepresentationForCook);

void RecordStaticMeshCardRepresentationForCook(UE::Cook::FCookEventContext& CookContext)
{
	// Whether cooked meshes keep their cards, so incremental cooks recook them when that changes.
	FCbWriter Writer;
	Writer << StaticMeshCardRepresentationForCookVersion;
	Writer << CookContext.GetTargetPlatform()->PlatformName();
	CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::Function(
		UE_COOK_DEPENDENCY_FUNCTION_CALL(HashStaticMeshCardRepresentationForCook), Writer.Save()));
}

} // namespace UE::StaticMesh::Private

void FStaticMeshBuildEvents::RecordPlatformCookDependencies(UE::Cook::FCookEventContext& CookContext)
{
	UE::StaticMesh::Private::RecordStaticMeshRayTracingSupportForCook(CookContext);
	UE::StaticMesh::Private::RecordStaticMeshCardRepresentationForCook(CookContext);
}

bool FStaticMeshBuildEvents::GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const
{
	if (const FStaticMeshRenderDataBuildData* BuildData = FindBuildData(RenderData))
	{
		OutKey = BuildData->NaniteBuildData->EditorData.DDCKey;
		OutRawHash = BuildData->NaniteBuildData->EditorData.DDCRawHash;
		return true;
	}
	return false;
}

bool FStaticMeshRenderDataBuildData::EmulatesNaniteFallbackMesh(bool bDerivedDataHasFallbackMesh) const
{
	return DerivedDataKey.IsEmpty() ? bDerivedDataHasFallbackMesh : NaniteBuildData->bForceGenerateNaniteFallbackMesh;
}

void FStaticMeshRenderDataBuildData::CopyCacheRetryData(const FStaticMeshRenderDataBuildData& Other)
{
	DerivedDataKey = Other.DerivedDataKey;
	SupportedPlatforms = Other.SupportedPlatforms;
	NumCacheAttempts = Other.NumCacheAttempts;
}

void FStaticMeshBuildEvents::ResetRunningRenderDataBuildData()
{
	// Caching sets the key first, so build data without a key and without platform render data is still in its initial state;
	// skipping it saves an allocation on every SetRenderData and on each IsReadyForFinishDestroy poll.
	if (RunningBuildData.DerivedDataKey.IsEmpty() && CachedPlatformRenderData.IsEmpty())
	{
		return;
	}
	RunningBuildData = FStaticMeshRenderDataBuildData();
	CachedPlatformRenderData.Empty();
}

const FStaticMeshRenderDataBuildData* FStaticMeshBuildEvents::FindBuildData(const FStaticMeshRenderData& RenderData) const
{
	if (&RenderData == GetOwner().GetRenderData())
	{
		return &RunningBuildData;
	}
	for (const FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		if (Cached.RenderData.Get() == &RenderData)
		{
			return &Cached.BuildData;
		}
	}
	return nullptr;
}

FStaticMeshRenderDataBuildData* FStaticMeshBuildEvents::FindBuildDataForWrite(const FStaticMeshRenderData& RenderData)
{
	return const_cast<FStaticMeshRenderDataBuildData*>(FindBuildData(RenderData));
}

const FString& FStaticMeshBuildEvents::GetRenderDataDerivedDataKey() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	static const FString NoKey;
	return GetOwner().GetRenderData() ? RunningBuildData.DerivedDataKey : NoKey;
}

uint64 FStaticMeshBuildEvents::GetEstimatedCompressedSize() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	return GetOwner().GetRenderData() ? RunningBuildData.EstimatedCompressedSize : 0;
}

uint64 FStaticMeshBuildEvents::GetEstimatedNaniteCompressedSize() const
{
	return GetOwner().GetRenderData() ? RunningBuildData.NaniteBuildData->EstimatedNaniteTotalCompressedSize : 0;
}

void FStaticMeshBuildEvents::ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor)
{
	for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Visitor(*Cached.RenderData);
	}
}

void FStaticMeshBuildEvents::GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	for (const FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Cached.RenderData->GetResourceSizeEx(CumulativeResourceSize);
	}
}

#endif // WITH_EDITOR
