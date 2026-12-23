// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEngineRenderData.h"

#include "DistanceFieldAtlas.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshExtension.h"
#include "Engine/StaticMeshSourceData.h"
#include "EngineLogs.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "MeshCardBuild.h"
#include "MeshCardRepresentation.h"
#include "Misc/ConfigAccessTracking.h"
#include "PSOPrecache.h"
#include "RayTracingGeometryManagerInterface.h"
#include "Rendering/NaniteResources.h"
#include "RenderUtils.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshEngineRenderResources.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshPrivateConstants.h"
#include "StaticMeshResources.h"
#include "Streaming/StaticMeshUpdate.h"
#include "StripDataFlags.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "DataDrivenShaderPlatformInfo.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteBuildData.h"
#endif

static TAutoConsoleVariable<int32> CVarStripDistanceFieldDataDuringLoad(
	TEXT("r.StaticMesh.StripDistanceFieldDataDuringLoad"),
	0,
	TEXT("If non-zero, data for distance fields will be discarded on load. TODO: change to discard during cook!."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

/*-----------------------------------------------------------------------------
	FStaticMeshLODResources
-----------------------------------------------------------------------------*/

namespace UE::StaticMesh::Private
{
static int32 GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh)
{
#if WITH_EDITOR
	check(TargetPlatform && StaticMesh);
	if (StaticMesh->IsMinLodQualityLevelEnable())
	{
		// get all supported quality level from scalability + engine ini files
		return StaticMesh->GetQualityLevelMinLOD().GetValueForPlatform(TargetPlatform);
	}
	else
	{
		return StaticMesh->GetMinLOD().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
	
#else
	return 0;
#endif
}

/** Class data strip flags for one LOD of the mesh, decided by the cook settings. */
uint8 GenerateLODClassStripFlags(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index)
{
#if WITH_EDITOR
	const bool bWantToStripLOD = Ar.IsCooking()
		&& (CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0)
		&& OwnerStaticMesh
		&& GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh) > Index;
	const bool bSupportRayTracing = OwnerStaticMesh ? OwnerStaticMesh->bSupportRayTracing : false;
	const bool bWantToStripRayTracingResources = Ar.IsCooking() && (!UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget()) || !bSupportRayTracing);

	return FStaticMeshLODResources::GenerateClassStripFlags(bWantToStripLOD, bWantToStripRayTracingResources);
#else
	return 0;
#endif
}

static bool IsLODCookedOut(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh, bool bIsBelowMinLOD)
{
	check(StaticMesh);
#if WITH_EDITOR
	if (TargetPlatform && ShouldStripNaniteFallbackMesh(TargetPlatform, StaticMesh))
	{
		return true;
	}

	if (!bIsBelowMinLOD)
	{
		return false;
	}

	if (!TargetPlatform)
	{
		TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	}
	check(TargetPlatform);

	return !StaticMesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform);
#else
	return false;
#endif
}

static bool IsLODInlined(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh, int32 LODIdx, bool bIsBelowMinLOD)
{
	check(StaticMesh);
#if WITH_EDITOR
	if (!TargetPlatform)
	{
		TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	}
	check(TargetPlatform);

	if (!StaticMesh->GetPartial<FStaticMeshEditorData>().GetEnableLODStreaming(TargetPlatform))
	{
		return true;
	}

	if (bIsBelowMinLOD)
	{
		return false;
	}

	int32 MaxNumStreamedLODs = 0;
	const int32 NumStreamedLODsOverride = StaticMesh->GetNumStreamedLODs().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	if (NumStreamedLODsOverride >= 0)
	{
		MaxNumStreamedLODs = NumStreamedLODsOverride;
	}
	else
	{
		const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());
		MaxNumStreamedLODs = LODGroupSettings.GetDefaultMaxNumStreamedLODs();
	}
	
	FStaticMeshRenderData& PlatformRenderData = UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, TargetPlatform);
	const int32 NumLODs = PlatformRenderData.LODResources.Num();
	const int32 NumStreamedLODs = FMath::Min(MaxNumStreamedLODs, NumLODs - 1);
	const int32 InlinedLODStartIdx = NumStreamedLODs;
	return LODIdx >= InlinedLODStartIdx;
#else
	return false;
#endif
}

static int32 GetNumOptionalLODsAllowed(const ITargetPlatform* TargetPlatform, UStaticMesh* StaticMesh)
{
#if WITH_EDITOR
	check(TargetPlatform && StaticMesh);
	const FStaticMeshLODGroup& LODGroupSettings = TargetPlatform->GetStaticMeshLODSettings().GetLODGroup(StaticMesh->GetLODGroup());
	return LODGroupSettings.GetDefaultMaxNumOptionalLODs();
#else
	return 0;
#endif
}

/** Decides how one LOD of the mesh is serialized. */
static FStaticMeshLODSerializeParams MakeLODSerializeParams(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index)
{
	FStaticMeshLODSerializeParams Params;
	Params.OwnerName = OwnerStaticMesh ? OwnerStaticMesh->GetFName() : NAME_None;
	Params.ClassDataStripFlags = GenerateLODClassStripFlags(Ar, OwnerStaticMesh, Index);
	Params.bAllowCPUAccess = OwnerStaticMesh ? OwnerStaticMesh->bAllowCPUAccess : false;

	// When saving, a stripped min LOD always means cooking below the min LOD, so this matches the strip flag.
	// When loading, the archive's cooked-out and inlined values replace the ones computed here.
	bool bIsBelowMinLOD = false;
#if WITH_EDITOR
	Params.bCookBelowMinLOD = Ar.IsCooking() && OwnerStaticMesh && Index < GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh);
	bIsBelowMinLOD = Params.bCookBelowMinLOD;
	Params.bStripRayTracingGeometry = Ar.IsCooking() && !UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget());
#endif
	Params.bIsLODCookedOut = IsLODCookedOut(Ar.CookingTarget(), OwnerStaticMesh, bIsBelowMinLOD);
	Params.bInlined = Params.bIsLODCookedOut || IsLODInlined(Ar.CookingTarget(), OwnerStaticMesh, Index, bIsBelowMinLOD);
#if WITH_EDITOR
	// Only the cooked bulk data path of a streamed LOD uses these.
	if (Ar.IsCooking() && !Params.bInlined)
	{
		Params.MaxNumOptionalLODs = GetNumOptionalLODsAllowed(Ar.CookingTarget(), OwnerStaticMesh);
		Params.OptionalLODIdx = GetPlatformMinLODIdx(Ar.CookingTarget(), OwnerStaticMesh) - Index;
	}
#endif
	return Params;
}
} // namespace UE::StaticMesh::Private

/*------------------------------------------------------------------------------
	FStaticMeshRayTracingProxyLOD
------------------------------------------------------------------------------*/

void UE::StaticMesh::FRenderDataEngine::InitResources(FStaticMeshRayTracingProxyLOD& RayTracingLOD, UStaticMesh* Parent, int32 LODIndex, FStaticMeshRenderData* RenderData)
{
	const FName OwnerName = UStaticMesh::GetLODPathName(Parent, LODIndex);

	if (RayTracingLOD.bOwnsBuffers)
	{
		BeginInitResource(OwnerName, RayTracingLOD.IndexBuffer);

		BeginInitResource(OwnerName, &RayTracingLOD.VertexBuffers->StaticMeshVertexBuffer);
		BeginInitResource(OwnerName, &RayTracingLOD.VertexBuffers->PositionVertexBuffer);
		BeginInitResource(OwnerName, &RayTracingLOD.VertexBuffers->ColorVertexBuffer);
	}

	if (Parent && !Parent->bSupportRayTracing)
	{
		checkf(RayTracingLOD.RayTracingGeometry == nullptr, TEXT("Unexpected RayTracingGeometry on '%s' ray tracing proxy LOD:%d (ray tracing support is disabled on this UStaticMesh)."), *GetPathNameSafe(Parent), LODIndex);
	}

#if RHI_RAYTRACING
	const bool bHasStreamableData = RayTracingLOD.StreamableData.GetBulkDataSize() > 0 && RayTracingLOD.GetRequestSize() > 0;
	if (bHasStreamableData)
	{
		checkf(RayTracingLOD.bOwnsRayTracingGeometry, TEXT("Unexpected StreamableData on '%s' (StreamableData is only expected when ray tracing proxy owns the geometry)."), *GetPathNameSafe(Parent));
		checkf(!RayTracingLOD.bBuffersInlined, TEXT("RayTracing LOD with streamable data shouldn't have buffers inlined"));
	}

	if (IsRayTracingAllowed() && RayTracingLOD.RayTracingGeometry != nullptr && RayTracingLOD.bOwnsRayTracingGeometry)
	{
		if (AreOpacityMicromapsEnabled())
		{
			if (RayTracingLOD.OpacityMicromapArray)
			{
				BeginInitResource(OwnerName, RayTracingLOD.OpacityMicromapArray);
			}

			if (RayTracingLOD.OpacityMicromapIndexBuffer)
			{
				BeginInitResource(OwnerName, RayTracingLOD.OpacityMicromapIndexBuffer);
			}
		}

		if (RayTracingLOD.RayTracingGeometry->RawDataHeader.IsValid() && !RayTracingLOD.bOfflineBVHMetadataApplied)
		{
			// The serialized offset/size locates the offline BVH blob inside StreamableData;
			// the blob's own header tells us where the BVH payload starts within it, so the two have to be combined.
			const FRayTracingAccelerationStructureOfflineMetadata OfflineMetadata = RHIGetRayTracingGeometryOfflineMetadata(RayTracingLOD.RayTracingGeometry->RawDataHeader);

			RayTracingLOD.OfflineBVHOffset += OfflineMetadata.SerializedOffset;
			RayTracingLOD.OfflineBVHSize = OfflineMetadata.SerializedSize;

			// InitResources(...) can run more than once on the same LOD (already-initialized render data (UE-365996) and release/re-init cycles), and the offset adjustment above is not idempotent.
			RayTracingLOD.bOfflineBVHMetadataApplied = true;
		}

		ENQUEUE_RENDER_COMMAND(InitStaticMeshRayTracingGeometry)(
			[&RayTracingLOD, LODIndex, RenderData, bHasStreamableData, DebugName = (Parent ? Parent->GetFName() : NAME_None), OwnerName](FRHICommandListImmediate& RHICmdList)
			{
				// Without streamable data, a LOD that mirrors a streamable rendering LOD is streamed by the geometry manager (runtime build) as the rendering LOD streams.
				const bool bIsStreamableRenderingLOD = !bHasStreamableData
					&& RenderData->RayTracingProxy->bUsingRenderingLODs
					&& LODIndex < RenderData->LODResources.Num() - RenderData->NumInlinedLODs;

				{
					FRayTracingGeometryInitializer Initializer;
					RayTracingLOD.SetupRayTracingGeometryInitializer(Initializer, DebugName, OwnerName);

					const FRayTracingGeometry::EStreamingState StreamingState = (bHasStreamableData || LODIndex < RenderData->CurrentFirstLODIdx) ? FRayTracingGeometry::EStreamingState::StreamedOut
						: bIsStreamableRenderingLOD ? FRayTracingGeometry::EStreamingState::StreamedIn
						: FRayTracingGeometry::EStreamingState::NotStreamable;

					RayTracingLOD.RayTracingGeometry->SetInitializer(Initializer, StreamingState);
				}

				RayTracingLOD.RayTracingGeometry->GroupHandle = RenderData->RayTracingGeometryGroupHandle;
				RayTracingLOD.RayTracingGeometry->LODIndex = LODIndex;

				RayTracingLOD.RayTracingGeometry->InitResource(RHICmdList);

				if (bHasStreamableData)
				{
					GRayTracingGeometryManager->SetRayTracingGeometryStreamingData(RayTracingLOD.RayTracingGeometry, RayTracingLOD);
				}
			}
		);
	}
#endif // RHI_RAYTRACING
}

/*------------------------------------------------------------------------------
	FStaticMeshRayTracingProxy
------------------------------------------------------------------------------*/

void UE::StaticMesh::FRenderDataEngine::InitResources(FStaticMeshRayTracingProxy& RayTracingProxy, UStaticMesh* Owner, FStaticMeshRenderData* RenderData)
{
	for (int32 LODIndex = 0; LODIndex < RayTracingProxy.LODs.Num(); ++LODIndex)
	{
		// Skip LODs that have their render data stripped
		if (RayTracingProxy.LODs[LODIndex].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			InitResources(RayTracingProxy.LODs[LODIndex], Owner, LODIndex, RenderData);
		}
	}
}

void UE::StaticMesh::FRenderDataEngine::ReleaseResources(FStaticMeshRayTracingProxy& RayTracingProxy)
{
	for (int32 LODIndex = 0; LODIndex < RayTracingProxy.LODs.Num(); ++LODIndex)
	{
		if (RayTracingProxy.LODs[LODIndex].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			RayTracingProxy.LODs[LODIndex].ReleaseResources();
		}
	}
}

void UE::StaticMesh::FRenderDataEngine::Serialize(FStaticMeshRayTracingProxy& RayTracingProxy, FArchive& Ar, UObject* Owner, FStaticMeshRenderData* RenderData, bool bCooked)
{
	FStripDataFlags StripFlags(Ar);

	UStaticMesh* OwnerStaticMesh = Cast<UStaticMesh>(Owner);

#if WITH_EDITOR
	// if the ray tracing proxy is using the fallback mesh but it will be stripped from the cooked build
	// the ray tracing proxy needs to adopt the fallback mesh
	const bool bAdoptFallbackMesh = UE::StaticMesh::Private::ShouldStripNaniteFallbackMesh(Ar.CookingTarget(), OwnerStaticMesh);
#else
	const bool bAdoptFallbackMesh = false;
#endif

	// Saved through a copy: a cook save of a live mesh must not flip the member, which render-thread readers of its vertex factories branch on
	bool bTmpUsingRenderingLODs = bAdoptFallbackMesh ? false : RayTracingProxy.bUsingRenderingLODs;
	Ar << bTmpUsingRenderingLODs;

	if (Ar.IsLoading())
	{
		RayTracingProxy.bUsingRenderingLODs = bTmpUsingRenderingLODs;

		// A proxy reused by a reload may hold vertex factories for its previous LODs: free them, so InitResources makes them for the loaded ones
		FreeVertexFactories(RayTracingProxy);
	}

	if (!StripFlags.IsAudioVisualDataStripped())
	{
		// TIndirectArray::Serialize, with bAdoptFallbackMesh passed to the LODs
		RayTracingProxy.LODs.CountBytes(Ar);
		if (Ar.IsLoading())
		{
			int32 NewNum = 0;
			Ar << NewNum;
			RayTracingProxy.LODs.Empty(NewNum);
			for (int32 Index = 0; Index < NewNum; Index++)
			{
				RayTracingProxy.LODs.Add(new FStaticMeshRayTracingProxyLOD);
			}
			for (int32 Index = 0; Index < NewNum; Index++)
			{
				RayTracingProxy.LODs[Index].Serialize(Ar, Owner, Index, bAdoptFallbackMesh);
			}
		}
		else
		{
			int32 Num = RayTracingProxy.LODs.Num();
			Ar << Num;
			for (int32 Index = 0; Index < Num; Index++)
			{
				RayTracingProxy.LODs[Index].Serialize(Ar, Owner, Index, bAdoptFallbackMesh);
			}
		}

		if (Ar.IsLoading())
		{
			if (RayTracingProxy.bUsingRenderingLODs)
			{
				FStaticMeshLODResourcesArray& LODResources = RenderData->LODResources;
				check(RayTracingProxy.LODs.Num() == LODResources.Num());

				for (int32 Index = 0; Index < RayTracingProxy.LODs.Num(); ++Index)
				{
					FStaticMeshRayTracingProxyLOD& RayTracingLOD = RayTracingProxy.LODs[Index];

					checkf(RayTracingLOD.bOwnsBuffers == false, TEXT("FStaticMeshRayTracingProxyLOD shouldn't own VB/IB/etc when bUsingRenderingLODs since they're owned by FStaticMeshLODResources"));

					RayTracingLOD.Sections = &LODResources[Index].Sections;
					RayTracingLOD.VertexBuffers = &LODResources[Index].VertexBuffers;
					RayTracingLOD.IndexBuffer = &LODResources[Index].IndexBuffer;

					if (!RayTracingLOD.bOwnsRayTracingGeometry)
					{
						RayTracingLOD.RayTracingGeometry = LODResources[Index].RayTracingGeometry;
					}
				}
			}
			// The proxy's own vertex factories, when it has its own LODs, are made by InitResources
		}
	}
}

/*------------------------------------------------------------------------------
	FStaticMeshRenderData
------------------------------------------------------------------------------*/

#if WITH_EDITOR
void UE::StaticMesh::FRenderDataEngine::ResetNaniteData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData)
{
	// The build data first: destroying it waits for a pending load of the streaming pages, which writes into the
	// resources of the old NaniteData.
	BuildData.NaniteBuildData = MakeUnique<FStaticMeshNaniteBuildData>();
	RenderData.NaniteData = MakeUnique<FStaticMeshNaniteData>();
}
#endif

#if WITH_EDITOR
bool UE::StaticMesh::FRenderDataEngine::KeepsCardRepresentationData(const ITargetPlatform* TargetPlatform)
{
	// The config reads behind this are cached, so UStaticMesh::OnCookEvent records the result as a cook dependency instead of the reads.
	UE::ConfigAccessTracking::FIgnoreScope IgnoreConfigTrackingScope;
	return TargetPlatform && TargetPlatform->SupportsFeature(ETargetPlatformFeatures::LumenGI);
}
#endif

void UE::StaticMesh::FRenderDataEngine::SerializeInlineDataRepresentations(FStaticMeshRenderData& RenderData, FArchive& Ar, UStaticMesh* Owner)
{
	// Defined class flags for possible stripping
	const uint8 CardRepresentationDataStripFlag = 2;

	// Actual flags used during serialization
	uint8 ClassDataStripFlags = 0;

#if WITH_EDITOR
	const bool bWantToStripCardRepresentationData = Ar.IsCooking() && !KeepsCardRepresentationData(Ar.CookingTarget());
	ClassDataStripFlags |= (bWantToStripCardRepresentationData ? CardRepresentationDataStripFlag : 0);
#endif

	FStripDataFlags StripFlags(Ar, ClassDataStripFlags);
	if (!StripFlags.IsAudioVisualDataStripped() && !StripFlags.IsClassDataStripped(CardRepresentationDataStripFlag))
	{
		if (Ar.IsSaving())
		{
			GCardRepresentationAsyncQueue->BlockUntilBuildComplete(Owner, false);
		}

		for (int32 ResourceIndex = 0; ResourceIndex < RenderData.LODResources.Num(); ResourceIndex++)
		{
			FStaticMeshLODResources& LOD = RenderData.LODResources[ResourceIndex];

			bool bValid = (LOD.CardRepresentationData != nullptr);

			Ar << bValid;

			if (bValid)
			{
				if (LOD.CardRepresentationData == nullptr)
				{
					check(Ar.IsLoading());
					LOD.CardRepresentationData = new FCardRepresentationData();
				}

#if !UE_BUILD_SHIPPING
				if (Ar.IsSaving() && LOD.CardRepresentationData->ContainsNaN())
				{
					UE_LOGF(LogStaticMesh, Display, "FStaticMeshRenderData::SerializeInlineDataRepresentations found NaN when saving CardRepresentationData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
				}
#endif // UE_BUILD_SHIPPING

				Ar << *(LOD.CardRepresentationData);
				
#if !UE_BUILD_SHIPPING
				if (Ar.IsLoading() && LOD.CardRepresentationData->ContainsNaN())
				{
					UE_LOGF(LogStaticMesh, Display, "FStaticMeshRenderData::SerializeInlineDataRepresentations found NaN when loading CardRepresentationData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
				}
#endif // UE_BUILD_SHIPPING
			}
		}
	}
}

void UE::StaticMesh::FRenderDataEngine::Serialize(FStaticMeshRenderData& RenderData, FArchive& Ar, UStaticMesh* Owner, bool bCooked)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshRenderData::Serialize);

	DECLARE_SCOPE_CYCLE_COUNTER( TEXT("FStaticMeshRenderData::Serialize"), STAT_StaticMeshRenderData_Serialize, STATGROUP_LoadTime );

	// Note: this is all derived data, native versioning is not needed, but be sure to bump STATICMESH_DERIVEDDATA_VER when modifying!
#if WITH_EDITOR
	const bool bHasEditorData = !Owner->GetOutermost()->bIsCookedForEditor;
	if (Ar.IsSaving() && bHasEditorData)
	{
		ResolveSectionInfo(RenderData, Owner);
	}
#endif
#if WITH_EDITORONLY_DATA
	if (!bCooked)
	{
		// NOTE: The Nanite size estimates live in the NaniteMesh cache record's BuildInfo value, not
		// in this stream; Cache()/the builder restore them onto NaniteData.
		Ar << RenderData.MaterialIndexToImportIndex;
	}

#endif // #if WITH_EDITORONLY_DATA

#if PLATFORM_DESKTOP
	if (bCooked)
	{
		int32 MinMobileLODIdx = 0;
		bool bShouldSerialize = UE::StaticMesh::Private::CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() != 0;
#if WITH_EDITOR
		if (Ar.IsSaving())
		{
			if (Ar.CookingTarget()->GetPlatformInfo().PlatformGroupName == TEXT("Desktop")
				&& UE::StaticMesh::Private::CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0
				&& UE::StaticMesh::Private::CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() != 0)
			{
				// Serialize 0 value when per quality level properties are used
				if (!Owner->IsMinLodQualityLevelEnable())
				{
					MinMobileLODIdx = Owner->GetMinLOD().GetValueForPlatform(TEXT("Mobile")) - UE::StaticMesh::Private::GetPlatformMinLODIdx(Ar.CookingTarget(), Owner);
					// Will be cast to uint8 when applying LOD bias. Also, make sure it's not < 0,
					// which can happen if the desktop min LOD is higher than the mobile setting
					MinMobileLODIdx = FMath::Clamp(MinMobileLODIdx, 0, 255);
				}
			}
			else
			{
				bShouldSerialize = false;
			}
		}
#endif

		if (bShouldSerialize)
		{
			Ar << MinMobileLODIdx;

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
			if (Ar.IsLoading())
#else
			if (Ar.IsLoading() && GMaxRHIFeatureLevel == ERHIFeatureLevel::ES3_1)
#endif
			{
				RenderData.LODBiasModifier = MinMobileLODIdx;
			}
		}
	}
#endif // PLATFORM_DESKTOP

	if (Ar.IsLoading())
	{
		// Made for the old LODs by InitResources: freed before the LODs they point to, and before FreeLODResources, which ensures they are gone.
		FreeVertexFactories(RenderData);
		if (!RenderData.LODResources.IsEmpty())
		{
			RenderData.FreeLODResources();
		}
	}
	// The LOD count, then each LOD: the format TIndirectArray::Serialize writes, which saved packages use.
	{
		RenderData.LODResources.CountBytes(Ar);
		int32 NumLODs = RenderData.LODResources.Num();
		Ar << NumLODs;
		if (Ar.IsLoading())
		{
			RenderData.LODResources.Empty(NumLODs);
#if WITH_EDITORONLY_DATA
			RenderData.LODEditorData.Empty(NumLODs);
#endif
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				RenderData.LODResources.Add(new FStaticMeshLODResources);
#if WITH_EDITORONLY_DATA
				RenderData.LODEditorData.Add(new FStaticMeshLODEditorData);
#endif
			}
		}
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			FStaticMeshLODSerializeParams LODParams = UE::StaticMesh::Private::MakeLODSerializeParams(Ar, Owner, LODIndex);
#if WITH_EDITORONLY_DATA
			LODParams.EditorData = &RenderData.LODEditorData[LODIndex];
#endif
			RenderData.LODResources[LODIndex].Serialize(Ar, Owner, LODIndex, LODParams);
		}
	}

#if WITH_EDITOR
	if (Ar.IsSaving())
	{
		RenderData.NumInlinedLODs = RenderData.GetNumNonStreamingLODs();
	}
#endif
	Ar << RenderData.NumInlinedLODs;

#if WITH_EDITOR
	if (bCooked && Ar.IsLoading())
	{
		RenderData.CurrentFirstLODIdx = Owner->GetMinLODIdx();
	}
	else
#endif
	{
		RenderData.CurrentFirstLODIdx = RenderData.LODResources.Num() - RenderData.NumInlinedLODs;
	}

	check(RenderData.NaniteData.IsValid());
	if (bCooked)
	{
		// Cooked packages inline the Nanite resources; uncooked render data does not carry them —
		// they live in the NaniteMesh cache record, fetched and attached by Cache().
		Nanite::SerializeResources(Ar, RenderData.NaniteData->Resources, Owner, bCooked);
	}

	{
		bool bHasRayTracingProxy = (RenderData.RayTracingProxy != nullptr);

#if WITH_EDITOR
		if (Ar.IsCooking() && !UStaticMesh::DoesTargetPlatformUseRayTracing(Ar.CookingTarget()))
		{
			bHasRayTracingProxy = false; // strip ray tracing proxy
		}
#endif

		Ar << bHasRayTracingProxy;

		if (bHasRayTracingProxy)
		{
			if (RenderData.RayTracingProxy == nullptr)
			{
				checkf(Ar.IsLoading(), TEXT("bHasRayTracingProxy unexpectedly changed even though we are not loading data."));
				RenderData.RayTracingProxy = new FStaticMeshRayTracingProxy();
			}

			Serialize(*RenderData.RayTracingProxy, Ar, Owner, &RenderData, bCooked);
		}
		else if (RenderData.RayTracingProxy != nullptr)
		{
			FreeVertexFactories(*RenderData.RayTracingProxy);
			delete RenderData.RayTracingProxy;
			RenderData.RayTracingProxy = nullptr;
		}
	}

	// Inline the distance field derived data for cooked builds
	if (bCooked)
	{
		SerializeInlineDataRepresentations(RenderData, Ar, Owner);

		// Defined class flags for possible stripping
		const uint8 DistanceFieldDataStripFlag = 1;

		// Actual flags used during serialization
		uint8 ClassDataStripFlags = 0;

#if WITH_EDITOR
		const bool bWantToStripDistanceFieldData = Ar.IsCooking() 
			&& (!Ar.CookingTarget()->SupportsFeature(ETargetPlatformFeatures::DistanceFieldAO) || !Ar.CookingTarget()->UsesDistanceFields());

		ClassDataStripFlags |= (bWantToStripDistanceFieldData ? DistanceFieldDataStripFlag : 0);
#endif

		FStripDataFlags StripFlags(Ar, ClassDataStripFlags);
		if (!StripFlags.IsAudioVisualDataStripped() && !StripFlags.IsClassDataStripped(DistanceFieldDataStripFlag))
		{
			if (Ar.IsSaving())
			{
				GDistanceFieldAsyncQueue->BlockUntilBuildComplete(Owner, false);
			}

			for (int32 ResourceIndex = 0; ResourceIndex < RenderData.LODResources.Num(); ResourceIndex++)
			{
				FStaticMeshLODResources& LOD = RenderData.LODResources[ResourceIndex];

				bool bValid = (LOD.DistanceFieldData != nullptr);

				Ar << bValid;

				if (bValid)
				{
#if WITH_EDITOR
					if (Ar.IsCooking() && Ar.IsSaving())
					{
						check(LOD.DistanceFieldData != nullptr);

						float Divider = Ar.CookingTarget()->GetDownSampleMeshDistanceFieldDivider();

						if (Divider > 1)
						{
							//@todo - strip mips
							LOD.DistanceFieldData->Serialize(Ar, Owner);
						}
						else
						{
							LOD.DistanceFieldData->Serialize(Ar, Owner);
						}
					}
					else
#endif
					{
						if (LOD.DistanceFieldData == nullptr)
						{
							LOD.DistanceFieldData = new FDistanceFieldVolumeData();
							LOD.DistanceFieldData->AssetName = Owner->GetFName();
						}

#if !UE_BUILD_SHIPPING
						if (LOD.DistanceFieldData->LocalSpaceMeshBounds.ContainsNaN())
						{
							UE_LOGF(LogStaticMesh, Warning, "FStaticMeshRenderData::Serialize found NaN in DistanceFieldData of '%ls'. LOD:%d", *GetPathNameSafe(Owner), ResourceIndex);
						}
#endif // UE_BUILD_SHIPPING
						LOD.DistanceFieldData->Serialize(Ar, Owner);
					}
				}
			}
		}
	}

	Ar << RenderData.Bounds;

#if !UE_BUILD_SHIPPING
	if (RenderData.Bounds.ContainsNaN())
	{
		UE_LOGF(LogStaticMesh, Warning, "FStaticMeshRenderData::Serialize found NaN in Bounds of '%ls'", *GetPathNameSafe(Owner));
	}
#endif // !UE_BUILD_SHIPPING

#if WITH_EDITORONLY_DATA
	if (RenderData.NaniteData->bHasNaniteFallbackMesh && Ar.IsCooking() && Ar.IsSaving())
	{
		RenderData.NaniteData->bHasNaniteFallbackMesh = (Owner->GetNaniteSettings().GenerateFallback == ENaniteGenerateFallback::Enabled || !Ar.CookingTarget()->ShouldStripNaniteFallbackMeshes());
	}
#endif // WITH_EDITORONLY_DATA

	// pack multiple flags into a single uint8
	static const uint8 LODsShareStaticLightingFlag = 1;
	static const uint8 HasNaniteFallbackMeshFlag = 2;

	uint8 bRenderDataFlags = 0;
	bRenderDataFlags |= RenderData.bLODsShareStaticLighting ? LODsShareStaticLightingFlag : 0;
	bRenderDataFlags |= RenderData.NaniteData->bHasNaniteFallbackMesh ? HasNaniteFallbackMeshFlag : 0;

	Ar << bRenderDataFlags;

	RenderData.bLODsShareStaticLighting = (bRenderDataFlags & LODsShareStaticLightingFlag) != 0;
	RenderData.NaniteData->bHasNaniteFallbackMesh = (bRenderDataFlags & HasNaniteFallbackMeshFlag) != 0;

	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::TextureStreamingMeshUVChannelData)
	{
		float DummyFactor;
		for (int32 TexCoordIndex = 0; TexCoordIndex < MAX_STATIC_TEXCOORDS; ++TexCoordIndex)
		{
			Ar << DummyFactor; // StreamingTextureFactors[TexCoordIndex];
		}
		Ar << DummyFactor; // MaxStreamingTextureFactor;
	}

	if (bCooked)
	{
		for (int32 LODIndex = 0; LODIndex < MAX_STATIC_MESH_LODS; ++LODIndex)
		{
			Ar << RenderData.ScreenSize[LODIndex];
		}
	}

	if (Ar.IsLoading() )
	{
		bool bStripDistanceFieldDataDuringLoad = (CVarStripDistanceFieldDataDuringLoad.GetValueOnAnyThread() == 1);
		if( bStripDistanceFieldDataDuringLoad )
		{
			for (int32 ResourceIndex = 0; ResourceIndex < RenderData.LODResources.Num(); ResourceIndex++)
			{
				FStaticMeshLODResources& LOD = RenderData.LODResources[ResourceIndex];
				if( LOD.DistanceFieldData != nullptr )
				{
					delete LOD.DistanceFieldData;
					LOD.DistanceFieldData = nullptr;
				}
			}
		}
	}

#if WITH_EDITORONLY_DATA
	// when cooking for a cooked cooker, we need to save extra data it may later need from its own cooked assets
	if (Ar.IsCooking())
	{
		FStripDataFlags StripFlags(Ar);
		if (!StripFlags.IsDataNeededForCookingStripped())
		{
			// if we need to keep data needed for cooking, the mesh's extension saves what it keeps for it
			check(Owner);
			Owner->SerializeExtension(Ar, EStaticMeshSerializePoint::CookedPlatformData);
		}
	}
#endif
	if (bCooked && Ar.IsLoading())
	{
		FStripDataFlags StripFlags(Ar);
#if WITH_EDITORONLY_DATA	// the below lines can only happen for a cooked cooker, which has editor data
		if (!StripFlags.IsDataNeededForCookingStripped())
		{
			if (!Owner)
			{
				UE_LOGF(LogStaticMesh, Fatal, "Cooked render data has data for cooking, which only the extension of a static mesh can read, and no mesh to read it.");
			}
			Owner->SerializeExtension(Ar, EStaticMeshSerializePoint::CookedPlatformData);
		}
#endif
	}
}

void UE::StaticMesh::FRenderDataEngine::InitResources(FStaticMeshRenderData& RenderData, UStaticMesh* Owner)
{
	// TODO: This check is disabled because in some cases we end up calling InitResources(...) on already initialized RenderData
	// due to an issue with PostEditUndo + async builds (UE-365996)
	//check(!bIsInitialized);

#if WITH_EDITOR
	// Init the section info only for uncooked editor.
	// Cooked packages don't need this and don't want any LOD screen size changes that it applies.
	if (Owner && !Owner->GetPackage()->HasAnyPackageFlags(PKG_FilterEditorOnly))
	{
		ResolveSectionInfo(RenderData, Owner);
	}
#endif // #if WITH_EDITOR

	checkf(FApp::CanEverRender() || !FPlatformProperties::RequiresCookedData(), TEXT("RenderData should not initialize resources in headless cooked runs"));

#if RHI_RAYTRACING
	// RayTracingGeometryGroup has to be registered ahead of the per-LOD resource init below.
	if (IsRayTracingAllowed() && RenderData.RayTracingProxy != nullptr)
	{
		checkf(!Owner || Owner->bSupportRayTracing, TEXT("Unexpected RayTracingProxy on '%s' (support ray tracing is disabled on this UStaticMesh)."), *GetPathNameSafe(Owner));

		ENQUEUE_RENDER_COMMAND(RegisterStaticMeshRayTracingGeometryGroup)(
			[&RenderData](FRHICommandListImmediate&)
			{
				const FStaticMeshRayTracingProxyLODArray& RayTracingLODs = RenderData.RayTracingProxy->LODs;

				check(!RenderData.RayTracingProxy->bUsingRenderingLODs || RayTracingLODs.Num() == RenderData.LODResources.Num());

				if (RenderData.RayTracingGeometryGroupHandle.IsNull()) // workaround for FStaticMeshRenderData::InitResources(...) being called on already initialized RenderData due to bug with PostEditUndo + async build (UE-365996)
				{
					RenderData.RayTracingGeometryGroupHandle = GRayTracingGeometryManager->RegisterRayTracingGeometryGroup(RayTracingLODs.Num(), RenderData.RayTracingProxy->bUsingRenderingLODs ? RenderData.CurrentFirstLODIdx : 0);
				}
			});
	}
#endif // RHI_RAYTRACING

	for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
	{
		// Skip LODs that have their render data stripped
		if (RenderData.LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			FStaticMeshLODInitParams LODParams;
			LODParams.OwnerName = UStaticMesh::GetLODPathName(Owner, LODIndex);
			LODParams.DebugName = Owner ? Owner->GetFName() : NAME_None;
			LODParams.LODIndex = LODIndex;
			LODParams.bSupportGpuUniformlyDistributedSampling = Owner && Owner->bSupportGpuUniformlyDistributedSampling && Owner->bSupportUniformlyDistributedSampling;
			LODParams.bSupportRayTracing = !Owner || Owner->bSupportRayTracing;
#if RHI_RAYTRACING
			LODParams.bIsStreamableLOD = LODIndex < RenderData.LODResources.Num() - RenderData.NumInlinedLODs;
			LODParams.CurrentFirstLODIdx = &RenderData.CurrentFirstLODIdx;
			LODParams.RayTracingGeometryGroupHandle = &RenderData.RayTracingGeometryGroupHandle;
#endif
			RenderData.LODResources[LODIndex].InitResources(LODParams);
		}
	}

	FStaticMeshRenderResources::InitVertexFactoriesAndNanite(RenderData, Owner);

	if (RenderData.RayTracingProxy != nullptr)
	{
		InitResources(*RenderData.RayTracingProxy, Owner, &RenderData);
		FStaticMeshRenderResources::InitVertexFactories(*RenderData.RayTracingProxy, Owner);
	}

	ENQUEUE_RENDER_COMMAND(CmdSetStaticMeshReadyForStreaming)(
		[&RenderData, Owner](FRHICommandListImmediate&)
	{
		RenderData.bReadyForStreaming = true;
	});
	RenderData.bIsInitialized = true;
}

void UE::StaticMesh::FRenderDataEngine::ReleaseResources(FStaticMeshRenderData& RenderData)
{
	const bool bWasInitialized = RenderData.bIsInitialized;

	RenderData.bIsInitialized = false;

	FStaticMeshRenderResources::ReleaseVertexFactories(RenderData);
	if (RenderData.RayTracingProxy != nullptr)
	{
		ReleaseResources(*RenderData.RayTracingProxy);
	}

	for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
	{
		if (RenderData.LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			RenderData.LODResources[LODIndex].ReleaseResources();
		}
	}

#if RHI_RAYTRACING
	if (bWasInitialized && IsRayTracingAllowed())
	{
		ENQUEUE_RENDER_COMMAND(CmdReleaseRayTracingGeometryGroup)(
			[&RenderData](FRHICommandListImmediate&)
			{
				if (!RenderData.RayTracingGeometryGroupHandle.IsNull())
				{
					GRayTracingGeometryManager->ReleaseRayTracingGeometryGroup(RenderData.RayTracingGeometryGroupHandle);
					RenderData.RayTracingGeometryGroupHandle = {};
				}
			});
	}
#endif

	FStaticMeshRenderResources::ReleaseNaniteResources(RenderData);
}

#if WITH_EDITOR
bool UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform, const FStaticMeshRenderDataBuildData* BuildData)
{
	checkf(RenderData.NaniteData->HasValidNaniteData(), TEXT("Should only call HasNaniteFallbackMesh(...) if HasValidNaniteData() returns true."));

	// fallback meshes are always available in editor
	// so here we emulate the value for the requested platform
	if (AreNaniteFallbackMeshesEnabledForPlatform(ShaderPlatform))
	{
		return true;
	}

	// A render data that isn't the mesh's has no fallback setting to emulate from, so its own derived data decides.
	return BuildData ? BuildData->EmulatesNaniteFallbackMesh(RenderData.NaniteData->HasNaniteFallbackMesh()) : RenderData.NaniteData->HasNaniteFallbackMesh();
}
#endif

#if WITH_EDITOR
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

void UE::StaticMesh::FRenderDataEngine::ResolveSectionInfo(FStaticMeshRenderData& RenderData, UStaticMesh* Owner)
{
	int32 LODIndex = 0;
	int32 MaxLODs = RenderData.LODResources.Num();
	check(MaxLODs <= MAX_STATIC_MESH_LODS);
	FStaticMeshEditorData& EditorData = Owner->GetPartial<FStaticMeshEditorData>();
	for (; LODIndex < MaxLODs; ++LODIndex)
	{
		FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];

		// The builder seeds generated-LOD entries in the shared SectionInfoMap only on a DDC miss, so
		// these flags otherwise depend on cook order / DDC warmth; inherit the base LOD's instead
		// (dropping any per-generated-LOD override).
		const bool bIsGeneratedLOD = LODIndex > 0 && (!EditorData.IsMeshDescriptionValid(LODIndex) || EditorData.IsReductionActive(LODIndex));

		for (int32 SectionIndex = 0; SectionIndex < LOD.Sections.Num(); ++SectionIndex)
		{
			FMeshSectionInfo Info = Owner->GetSectionInfoMap().Get(LODIndex,SectionIndex);
			FStaticMeshSection& Section = LOD.Sections[SectionIndex];
			Section.MaterialIndex = Info.MaterialIndex;

			const FMeshSectionInfo FlagInfo = bIsGeneratedLOD ? Owner->GetSectionInfoMap().Get(0, SectionIndex) : Info;
			Section.bEnableCollision = FlagInfo.bEnableCollision;
			Section.bCastShadow = FlagInfo.bCastShadow;
			Section.bVisibleInRayTracing = FlagInfo.bVisibleInRayTracing;
			Section.bAffectDistanceFieldLighting = FlagInfo.bAffectDistanceFieldLighting;
			Section.bForceOpaque = FlagInfo.bForceOpaque;
		}

		if (Owner->GetAutoComputeLODScreenSize())
		{
			using namespace UE::StaticMesh::Private;

			if (LODIndex == 0)
			{
				RenderData.ScreenSize[LODIndex].Default = Constants::LOD0ScreenSize;
			}
			else if(LOD.MaxDeviation <= 0.0f)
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
#endif // WITH_EDITOR
