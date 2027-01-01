// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshDerivedData.h"

#if WITH_EDITOR
#include "DerivedDataCacheKeyProxy.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "Engine/StaticMeshInternal.h"
#include "Engine/StaticMeshSourceData.h"
#include "HAL/LowLevelMemTracker.h"
#include "IO/IoHash.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Logging/StructuredLog.h"
#include "MeshLODCookDecisions.h"
#include "NaniteHelper.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderAssetsLogs.h"
#include "Rendering/NaniteResourceData.h"
#include "RenderingThread.h"
#include "RenderMath.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshBuildGlobals.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshLODResources.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshPrivateConstants.h"
#include "StaticMeshRenderData.h"
#include "StaticMeshRenderSceneResources.h"
#include "UObject/SoftObjectPath.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshDerivedData)

#if WITH_EDITOR
FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData()
	: NaniteBuildData(MakeUnique<FStaticMeshNaniteBuildData>())
{
}

FStaticMeshRenderDataBuildData::~FStaticMeshRenderDataBuildData() = default;
FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData(FStaticMeshRenderDataBuildData&&) = default;
FStaticMeshRenderDataBuildData& FStaticMeshRenderDataBuildData::operator=(FStaticMeshRenderDataBuildData&&) = default;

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

void FStaticMeshRenderDataBuildData::ResetNaniteData(FStaticMeshRenderData& RenderData)
{
	// The build data first: destroying it waits for a pending load of the streaming pages, which writes into the
	// resources of the old NaniteData.
	NaniteBuildData = MakeUnique<FStaticMeshNaniteBuildData>();
	RenderData.NaniteData = MakeUnique<FStaticMeshNaniteData>();
}

const FStaticMeshRenderDataBuildData* FStaticMeshDerivedData::FindBuildData(const FStaticMeshRenderData& RenderData) const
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

const FString& FStaticMeshDerivedData::GetRenderDataDerivedDataKey() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	static const FString NoKey;
	return GetOwner().GetRenderData() ? RunningBuildData.DerivedDataKey : NoKey;
}

uint64 FStaticMeshDerivedData::GetEstimatedCompressedSize() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	return GetOwner().GetRenderData() ? RunningBuildData.EstimatedCompressedSize : 0;
}

uint64 FStaticMeshDerivedData::GetEstimatedNaniteCompressedSize() const
{
	return GetOwner().GetRenderData() ? RunningBuildData.NaniteBuildData->EstimatedNaniteTotalCompressedSize : 0;
}

void FStaticMeshDerivedData::ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor)
{
	for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Visitor(*Cached.RenderData);
	}
}

bool FStaticMeshDerivedData::GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const
{
	if (const FStaticMeshRenderDataBuildData* BuildData = FindBuildData(RenderData))
	{
		OutKey = BuildData->NaniteBuildData->EditorData.DDCKey;
		OutRawHash = BuildData->NaniteBuildData->EditorData.DDCRawHash;
		return true;
	}
	return false;
}

void FStaticMeshDerivedData::GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	for (const FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Cached.RenderData->GetResourceSizeEx(CumulativeResourceSize);
	}
}

void FStaticMeshDerivedData::ResetRunningRenderDataBuildData()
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

bool FStaticMeshDerivedData::IsReadyForFinishDestroy()
{
	// We're being garbage collected and might still have async tasks pending
	if (!GetOwner().TryCancelAsyncTasks())
	{
		return false;
	}

	// No async build writes the build data anymore
	ResetRunningRenderDataBuildData();
	return true;
}

FStaticMeshRenderDataBuildData* FStaticMeshDerivedData::FindMutableBuildData(const FStaticMeshRenderData& RenderData)
{
	return const_cast<FStaticMeshRenderDataBuildData*>(FindBuildData(RenderData));
}

namespace UE::StaticMesh::Private
{
static int32 GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform, const UStaticMesh* StaticMesh)
{
	check(TargetPlatform && StaticMesh);
	return UE::MeshBuild::GetPlatformMinLODIdx(*TargetPlatform, StaticMesh->GetMinLOD(), StaticMesh->GetQualityLevelMinLOD(), StaticMesh->IsMinLodQualityLevelEnable());
}

/** Reads the settings that decide how the mesh's LODs are serialized. TargetPlatform is CookingTarget, or the running platform when that is null because nothing cooks. */
static UE::MeshBuild::FMeshLODCookSettings GetLODCookSettings(bool bIsCooking, const ITargetPlatform* CookingTarget, const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh)
{
	UE::MeshBuild::FMeshLODCookSettings Settings;
	Settings.bIsCooking = bIsCooking;
	Settings.MinLODIdx = bIsCooking ? GetPlatformMinLODIdx(CookingTarget, StaticMesh) : 0;
	Settings.bEnableLODStreaming = StaticMesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform);
	Settings.bAlwaysCookOut = CookingTarget && ShouldStripNaniteFallbackMesh(CookingTarget, StaticMesh);
	if (Settings.bEnableLODStreaming)
	{
		const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());
		const int32 NumStreamedLODsOverride = StaticMesh->GetNumStreamedLODs().GetValueForPlatform(*TargetPlatform->IniPlatformName());
		Settings.MaxNumStreamedLODs = NumStreamedLODsOverride >= 0 ? NumStreamedLODsOverride : LODGroupSettings.GetDefaultMaxNumStreamedLODs();
		Settings.MaxNumOptionalLODs = LODGroupSettings.GetDefaultMaxNumOptionalLODs();
	}
	return Settings;
}

/**
 * Calculates the view distance that a mesh should be displayed at.
 * @param MaxDeviation - The maximum surface-deviation between the reduced geometry and the original. This value should be acquired from Simplygon
 * @returns The calculated view distance
 */
static float CalculateViewDistance(float MaxDeviation, float AllowedPixelError)
{
	// We want to solve for the depth in world space given the screen space distance between two pixels
	//
	// Assumptions:
	//   1. There is no scaling in the view matrix.
	//   2. The horizontal FOV is 90 degrees.
	//   3. The backbuffer is 1920x1080.
	//
	// If we project two points at (X,Y,Z) and (X',Y,Z) from view space, we get their screen
	// space positions: (X/Z, Y'/Z) and (X'/Z, Y'/Z) where Y' = Y * AspectRatio.
	//
	// The distance in screen space is then sqrt( (X'-X)^2/Z^2 + (Y'-Y')^2/Z^2 )
	// or (X'-X)/Z. This is in clip space, so PixelDist = 1280 * 0.5 * (X'-X)/Z.
	//
	// Solving for Z: ViewDist = (X'-X * 640) / PixelDist

	const float ViewDistance = (MaxDeviation * 960.0f) / FMath::Max(AllowedPixelError, UStaticMesh::MinimumAutoLODPixelError);
	return ViewDistance;
}
} // namespace UE::StaticMesh::Private

void FStaticMeshDerivedData::GetLODSerializeParams(FArchive& Ar, int32 LODIndex, FStaticMeshLODSerializeParams& InOutParams)
{
	using namespace UE::StaticMesh::Private;

	UStaticMesh* Mesh = &GetOwner();
	const ITargetPlatform* CookingTarget = Ar.CookingTarget();
	const ITargetPlatform* TargetPlatform = CookingTarget ? CookingTarget : GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(TargetPlatform);

	// When loading, the archive's cooked-out and inlined values replace the ones computed here.
	UE::MeshBuild::DecideLODSerializeParams(LODIndex, GetLODCookSettings(Ar.IsCooking(), CookingTarget, TargetPlatform, Mesh),
		[Mesh, TargetPlatform] { return UStaticMesh::GetPlatformStaticMeshRenderData(Mesh, TargetPlatform).LODResources.Num(); }, InOutParams);

	const bool bPlatformUsesRayTracing = Ar.IsCooking() && UStaticMesh::DoesTargetPlatformUseRayTracing(CookingTarget);
	InOutParams.bStripRayTracingGeometry = Ar.IsCooking() && !bPlatformUsesRayTracing;
	InOutParams.ClassDataStripFlags = FStaticMeshLODResources::GenerateClassStripFlags(
		InOutParams.bCookBelowMinLOD && CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0,
		Ar.IsCooking() && (!bPlatformUsesRayTracing || !Mesh->bSupportRayTracing));
}

bool FStaticMeshDerivedData::GetCookedMobileMinLODIdx(const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx) const
{
	using namespace UE::StaticMesh::Private;

	if (!UE::MeshBuild::ShouldCookMobileMinLOD(TargetPlatform->GetPlatformInfo().PlatformGroupName,
		CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0,
		CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() != 0))
	{
		return false;
	}

	// Serialize 0 value when per quality level properties are used
	const UStaticMesh& Mesh = GetOwner();
	OutMinMobileLODIdx = 0;
	if (!Mesh.IsMinLodQualityLevelEnable())
	{
		OutMinMobileLODIdx = UE::MeshBuild::GetRelativeMobileMinLODIdx(Mesh.GetMinLOD().GetValueForPlatform(TEXT("Mobile")), GetPlatformMinLODIdx(TargetPlatform, &Mesh));
	}
	return true;
}

void FStaticMeshDerivedData::ResolveSectionInfo(FStaticMeshRenderData& RenderData)
{
	UStaticMesh& Mesh = GetOwner();
	int32 LODIndex = 0;
	int32 MaxLODs = RenderData.LODResources.Num();
	check(MaxLODs <= MAX_STATIC_MESH_LODS);
	FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();
	for (; LODIndex < MaxLODs; ++LODIndex)
	{
		FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];

		// The builder seeds generated-LOD entries in the shared SectionInfoMap only on a DDC miss, so
		// these flags otherwise depend on cook order / DDC warmth; inherit the base LOD's instead
		// (dropping any per-generated-LOD override).
		const bool bIsGeneratedLOD = LODIndex > 0 && (!EditorData.IsMeshDescriptionValid(LODIndex) || EditorData.IsReductionActive(LODIndex));

		for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
		{
			FMeshSectionInfo Info = Mesh.GetSectionInfoMap().Get(LODIndex, SectionIndex);
			FStaticMeshSection& Section = LOD.Sections[SectionIndex];
			Section.MaterialIndex = Info.MaterialIndex;

			const FMeshSectionInfo FlagInfo = bIsGeneratedLOD ? Mesh.GetSectionInfoMap().Get(0, SectionIndex) : Info;
			Section.bEnableCollision = FlagInfo.bEnableCollision;
			Section.bCastShadow = FlagInfo.bCastShadow;
			Section.bVisibleInRayTracing = FlagInfo.bVisibleInRayTracing;
			Section.bAffectDistanceFieldLighting = FlagInfo.bAffectDistanceFieldLighting;
			Section.bForceOpaque = FlagInfo.bForceOpaque;
		}

		if (Mesh.GetAutoComputeLODScreenSize())
		{
			using namespace UE::StaticMesh::Private;

			if (LODIndex == 0)
			{
				RenderData.ScreenSize[LODIndex].Default = Constants::LOD0ScreenSize;
			}
			else if (LOD.MaxDeviation <= 0.0f)
			{
				RenderData.ScreenSize[LODIndex].Default = FMath::Pow(Constants::AutoComputeLODPowerBase, LODIndex);
			}
			else
			{
				const float PixelError = EditorData.IsSourceModelValid(LODIndex) ? EditorData.GetSourceModel(LODIndex).ReductionSettings.PixelError : UStaticMesh::MinimumAutoLODPixelError;
				const float ViewDistance = CalculateViewDistance(LOD.MaxDeviation, PixelError);

				// Generate a projection matrix.
				// ComputeBoundsScreenSize only uses (0, 0) and (1, 1) of this matrix.
				const float HalfFOV = UE_PI * 0.25f;
				const float ScreenWidth = 1920.0f;
				const float ScreenHeight = 1080.0f;
				const FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);

				// Note we offset ViewDistance by SphereRadius here because the MaxDeviation is known to be somewhere in the bounds of the mesh.
				// It won't necessarily be at the origin. Before adding this factor for very high poly meshes it would calculate a very small deviation
				// for LOD1 which translates to a very small ViewDistance and a large (larger than 1) ScreenSize. This meant you could clip the camera
				// into the mesh but unless you were near its origin it wouldn't switch to LOD0. Adding SphereRadius to ViewDistance makes it so that
				// the distance is to the bounds which corrects the problem.
				RenderData.ScreenSize[LODIndex].Default = ComputeBoundsScreenSize(FVector::ZeroVector, RenderData.Bounds.SphereRadius, FVector(0.0f, 0.0f, ViewDistance + RenderData.Bounds.SphereRadius), ProjMatrix);
			}

			//We must enforce screen size coherence between LOD when we autocompute the LOD screensize
			//This case can happen if we mix auto generate LOD with custom LOD
			if (LODIndex > 0 && RenderData.ScreenSize[LODIndex].Default > RenderData.ScreenSize[LODIndex - 1].Default)
			{
				RenderData.ScreenSize[LODIndex].Default = RenderData.ScreenSize[LODIndex - 1].Default / 2.0f;
			}
		}
		else if (EditorData.IsSourceModelValid(LODIndex))
		{
			RenderData.ScreenSize[LODIndex] = EditorData.GetSourceModel(LODIndex).ScreenSize;
		}
		else
		{
			// No valid source model and we're not auto-generating. Auto-generate in this case
			// because we have nothing else to go on.
			check(LODIndex > 0);
			RenderData.ScreenSize[LODIndex].Default = UStaticMesh::ComputeLODScreenSize(LODIndex, RenderData.ScreenSize[LODIndex - 1].Default);
		}
	}
	for (; LODIndex < MAX_STATIC_MESH_LODS; ++LODIndex)
	{
		RenderData.ScreenSize[LODIndex].Default = 0.0f;
	}
}

FStaticMeshRenderData& FStaticMeshDerivedData::GetPlatformStaticMeshRenderData(const ITargetPlatform* Platform)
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
		using EMatch = FMeshPlatformRenderDataKey::EMatch;

		const EMatch Match = BuildData.Match(*Platform, PlatformDerivedDataKey, IsRunningCookCommandlet());
		if (Match == EMatch::KeyChanged)
		{
			UE_LOGF(LogStaticMesh, Error,
				"Indeterminism in GetPlatformStaticMeshRenderData call to BuildStaticMeshDerivedDataKey. Using the previously computed RenderData even though the key is now different."
				"\n\tStaticMesh=%ls, Platform=%ls"
				"\n\tPreviousKey=%ls"
				"\n\tCurrentKey =%ls",
				*Mesh->GetPathName(), *Platform->PlatformName(),
				*BuildData.DerivedDataKey, *PlatformDerivedDataKey);
		}
		return Match != EMatch::None;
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

		if (!Cast<IStaticMeshBuildEditorEvents>(Mesh))
		{
			CheckSectionInfoForCook(*PlatformRenderData);
		}
	}
	check(PlatformRenderData);
	return *PlatformRenderData;
}

void FStaticMeshDerivedData::ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
	if (!IsRunningCookCommandlet() && GetOwner().GetRenderData())
	{
		// Drop bulk data after serialization as editor streams from DDC and doesn't need it to be resident.
		// When running the cook commandlet multiple platforms might share the same FStaticMeshRenderData,
		// so we defer the dropping to ClearAllCachedCookedPlatformData.
		FStaticMeshRenderData& PlatformRenderData = GetPlatformStaticMeshRenderData(TargetPlatform);
		Nanite::DropBulkData(*PlatformRenderData.GetNaniteResources());
	}
}

void FStaticMeshDerivedData::ClearAllCachedCookedPlatformData()
{
	UStaticMesh& Mesh = GetOwner();

	// The render data of the cached platforms die with the array: free their vertex factories first
	for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		if (Cached.RenderData)
		{
			FStaticMeshRenderResources::DeleteVertexFactories(*Cached.RenderData);
		}
	}
	CachedPlatformRenderData.Empty();
	if (FStaticMeshRenderData* RenderData = Mesh.GetRenderData())
	{
		Nanite::DropBulkData(*RenderData->GetNaniteResources());
	}
	RunningBuildData.NumCacheAttempts = 0;
}

bool FStaticMeshDerivedData::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	UStaticMesh& Mesh = GetOwner();

	if (Mesh.IsCompiling())
	{
		return false;
	}

	if (IStaticMeshBuildEditorEvents::Get(&Mesh).HasOutstandingDistanceFieldOrCardBuilds())
	{
		return false;
	}

	if (!Mesh.GetRenderData())
	{
		return true; // The save logs the error; false would make the cooker wait for it forever
	}

	FStaticMeshRenderData& PlatformRenderData = GetPlatformStaticMeshRenderData(TargetPlatform);

	FStaticMeshRenderDataBuildData* PlatformBuildDataPtr = FindMutableBuildData(PlatformRenderData);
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

		FStaticMeshRenderResources::DeleteVertexFactories(PlatformRenderData);
		PlatformRenderData.~FStaticMeshRenderData();
		new (&PlatformRenderData) FStaticMeshRenderData();

		PlatformBuildData.NaniteBuildData->EditorData.SetHasBuildFromDDCError(true);
		UE::StaticMesh::CacheRenderData(PlatformRenderData, PlatformBuildData, TargetPlatform, &Mesh, TargetPlatform->GetStaticMeshLODSettings());
		return false;
	}

	return true;
}

void FStaticMeshDerivedData::PrepareSourceForBuild()
{
#if WITH_EDITORONLY_DATA
	UStaticMesh& Mesh = GetOwner();

	// Pre-build asset normalization. This function is the only sanctioned place on the build path
	// that may mutate the asset: it must run before the derived data key is computed and must be
	// deterministic. The build itself (FStaticMeshBuilder::Build) must treat the asset as read-only
	// so that repeated builds from identical source data produce identical keys and payloads.
	FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();
	EditorData.ConvertLegacySourceData();

	// Populate the triangle/vertex count caches consumed by IsReductionActive() here, with the
	// canonical computation, so reduction decisions don't depend on which code path populated
	// them lazily.
	for (int32 LodIndex = 0; LodIndex < EditorData.GetNumSourceModels(); ++LodIndex)
	{
		EditorData.GetSourceModel(LodIndex).EnsureMeshDescriptionCountCache();
	}

	if (!Mesh.HasCachedNaniteAssemblyReferences() &&
		ensureMsgf(IsInGameThread(), TEXT("Nanite Assembly references were not pre-cached on the game thread. Build will likely fail")))
	{
		Mesh.RecacheNaniteAssemblyReferences();
	}
#endif
}

void FStaticMeshDerivedData::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	// The build partial adds the version before its own ones, and the order is part of the hash
	if (!UStaticMesh::StaticClass()->ImplementsInterface(UStaticMeshBuildEditorEvents::StaticClass()))
	{
		const FString& Version = GetStaticMeshDerivedDataVersion();
		Context.Update(*Version, Version.Len() * sizeof(**Version));
	}
}

void FStaticMeshDerivedData::CacheDerivedData()
{
	UStaticMesh& Mesh = GetOwner();

	TRACE_CPUPROFILER_EVENT_SCOPE(UStaticMesh::CacheDerivedData);
	LLM_SCOPE_BYNAME(TEXT("AssetCompilation/StaticMesh"));

	const bool bIsInGameThread = IsInGameThread();

	PrepareSourceForBuild();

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
			IStaticMeshBuildEditorEvents::Get(&Mesh).CancelDistanceFieldAndCardBuilds();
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
		OldMeshRenderData->ReleaseResources(&Mesh);

		if (IsInGameThread())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(OldMeshRenderDataFence);
			// On the game thread, it's currently hard to know if batching is being used
			// so we need to use a fence and wait.
			Mesh.ReleaseResourcesFence.BeginFence();
			Mesh.ReleaseResourcesFence.Wait();

			// The release has completed: free the vertex factories before the render data is destroyed
			FStaticMeshRenderResources::DeleteVertexFactories(*OldMeshRenderData);
		}
		else
		{
			// when batching isn't used, we can avoid the wait by just queueing the deletion
			// on the render thread.
			ENQUEUE_RENDER_COMMAND(DestroyOldMeshRenderData)(
				[OldMeshRenderData = MoveTemp(OldMeshRenderData)](FRHICommandListBase&) mutable
				{
					// Runs after the release commands queued above: free the vertex factories before the render data is destroyed
					FStaticMeshRenderResources::DeleteVertexFactories(*OldMeshRenderData);
				});
		}
	}
}

void FStaticMeshDerivedData::PrepareDerivedDataForActiveTargetPlatforms()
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

void FStaticMeshDerivedData::CacheRunningRenderData(const ITargetPlatform* TargetPlatform, const FStaticMeshLODSettings& LODSettings)
{
	UStaticMesh& Mesh = GetOwner();
	check(Mesh.GetRenderData());

	ResetRunningRenderDataBuildData();
	UE::StaticMesh::CacheRenderData(*Mesh.GetRenderData(), RunningBuildData, TargetPlatform, &Mesh, LODSettings);
}

void UE::StaticMesh::CacheRenderData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings)
{
	UE_LOG_CONTEXT("StaticMesh", FSoftObjectPath(Owner));

	// The distance fields and mesh cards have their own cache entries, so what is cached here is complete without Engine
	if (UE::StaticMesh::Private::CacheRenderDataBuild(RenderData, BuildData, TargetPlatform, Owner, LODSettings))
	{
		IStaticMeshBuildEditorEvents::Get(Owner).BeginDistanceFieldAndCardBuilds(RenderData, TargetPlatform);
	}
}
#endif // WITH_EDITOR
