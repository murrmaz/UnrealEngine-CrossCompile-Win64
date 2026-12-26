// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshRenderData.h"

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshRenderResources.h"
#include "Misc/App.h"
#include "RayTracingGeometryManagerInterface.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "Engine/StaticMeshBuildEditorEvents.h"
#endif

/*------------------------------------------------------------------------------
	FStaticMeshRayTracingProxyLOD
------------------------------------------------------------------------------*/

void FStaticMeshRenderData::InitRayTracingProxyLOD(FStaticMeshRayTracingProxyLOD& RayTracingLOD, UStaticMesh* Parent, int32 LODIndex)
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
			[&RayTracingLOD, LODIndex, RenderData = this, bHasStreamableData, DebugName = (Parent ? Parent->GetFName() : NAME_None), OwnerName](FRHICommandListImmediate& RHICmdList)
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

void FStaticMeshRenderData::InitRayTracingProxyResources(UStaticMesh* Owner)
{
	check(RayTracingProxy);
	for (int32 LODIndex = 0; LODIndex < RayTracingProxy->LODs.Num(); ++LODIndex)
	{
		// Skip LODs that have their render data stripped
		if (RayTracingProxy->LODs[LODIndex].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			InitRayTracingProxyLOD(RayTracingProxy->LODs[LODIndex], Owner, LODIndex);
		}
	}
}

void FStaticMeshRenderData::ReleaseRayTracingProxyResources()
{
	check(RayTracingProxy);
	for (int32 LODIndex = 0; LODIndex < RayTracingProxy->LODs.Num(); ++LODIndex)
	{
		if (RayTracingProxy->LODs[LODIndex].VertexBuffers->StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			RayTracingProxy->LODs[LODIndex].ReleaseResources();
		}
	}
}

/*------------------------------------------------------------------------------
	FStaticMeshRenderData
------------------------------------------------------------------------------*/

void FStaticMeshRenderData::InitResources(UStaticMesh* Owner)
{
	// TODO: This check is disabled because in some cases we end up calling InitResources(...) on already initialized RenderData
	// due to an issue with PostEditUndo + async builds (UE-365996)
	//check(!bIsInitialized);

#if WITH_EDITOR
	// Init the section info only for uncooked editor.
	// Cooked packages don't need this and don't want any LOD screen size changes that it applies.
	if (Owner && !Owner->GetPackage()->HasAnyPackageFlags(PKG_FilterEditorOnly))
	{
		IStaticMeshBuildEditorEvents::Get(Owner).ResolveSectionInfo(*this);
	}
#endif // #if WITH_EDITOR

	checkf(FApp::CanEverRender() || !FPlatformProperties::RequiresCookedData(), TEXT("RenderData should not initialize resources in headless cooked runs"));

#if RHI_RAYTRACING
	// RayTracingGeometryGroup has to be registered ahead of the per-LOD resource init below.
	if (IsRayTracingAllowed() && RayTracingProxy != nullptr)
	{
		checkf(!Owner || Owner->bSupportRayTracing, TEXT("Unexpected RayTracingProxy on '%s' (support ray tracing is disabled on this UStaticMesh)."), *GetPathNameSafe(Owner));

		ENQUEUE_RENDER_COMMAND(RegisterStaticMeshRayTracingGeometryGroup)(
			[RenderData = this](FRHICommandListImmediate&)
			{
				const FStaticMeshRayTracingProxyLODArray& RayTracingLODs = RenderData->RayTracingProxy->LODs;

				check(!RenderData->RayTracingProxy->bUsingRenderingLODs || RayTracingLODs.Num() == RenderData->LODResources.Num());

				if (RenderData->RayTracingGeometryGroupHandle.IsNull()) // workaround for FStaticMeshRenderData::InitResources(...) being called on already initialized RenderData due to bug with PostEditUndo + async build (UE-365996)
				{
					RenderData->RayTracingGeometryGroupHandle = GRayTracingGeometryManager->RegisterRayTracingGeometryGroup(RayTracingLODs.Num(), RenderData->RayTracingProxy->bUsingRenderingLODs ? RenderData->CurrentFirstLODIdx : 0);
				}
			});
	}
#endif // RHI_RAYTRACING

	for (int32 LODIndex = 0; LODIndex < LODResources.Num(); ++LODIndex)
	{
		// Skip LODs that have their render data stripped
		if (LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			FStaticMeshLODInitParams LODParams;
			LODParams.OwnerName = UStaticMesh::GetLODPathName(Owner, LODIndex);
			LODParams.DebugName = Owner ? Owner->GetFName() : NAME_None;
			LODParams.LODIndex = LODIndex;
			LODParams.bSupportGpuUniformlyDistributedSampling = Owner && Owner->bSupportGpuUniformlyDistributedSampling && Owner->bSupportUniformlyDistributedSampling;
			LODParams.bSupportRayTracing = !Owner || Owner->bSupportRayTracing;
#if RHI_RAYTRACING
			LODParams.bIsStreamableLOD = LODIndex < LODResources.Num() - NumInlinedLODs;
			LODParams.CurrentFirstLODIdx = &CurrentFirstLODIdx;
			LODParams.RayTracingGeometryGroupHandle = &RayTracingGeometryGroupHandle;
#endif
			LODResources[LODIndex].InitResources(LODParams);
		}
	}

	// The vertex factories and the Nanite resources, once the buffers they read are initialized. Without the mesh's render resources
	// partial there are none: the render data has buffers only.
	IStaticMeshRenderResources* RenderResources = Cast<IStaticMeshRenderResources>(Owner);
	if (RenderResources)
	{
		RenderResources->InitLODRenderResources(*this);
	}

	if (RayTracingProxy != nullptr)
	{
		InitRayTracingProxyResources(Owner);
		if (RenderResources)
		{
			RenderResources->InitRayTracingProxyRenderResources(*this);
		}
	}

	ENQUEUE_RENDER_COMMAND(CmdSetStaticMeshReadyForStreaming)(
		[RenderData = this](FRHICommandListImmediate&)
	{
		RenderData->bReadyForStreaming = true;
	});
	bIsInitialized = true;
}

void FStaticMeshRenderData::ReleaseResources(UStaticMesh* Owner)
{
	const bool bWasInitialized = bIsInitialized;

	bIsInitialized = false;

	// The vertex factories, before the buffers they reference. Without the mesh's render resources partial, InitResources made none.
	IStaticMeshRenderResources* RenderResources = Cast<IStaticMeshRenderResources>(Owner);
	if (RenderResources)
	{
		RenderResources->ReleaseVertexFactoryResources(*this);
	}
	else
	{
		checkf(LODVertexFactories == nullptr, TEXT("'%s' has vertex factories but no render resources partial to release them."), *GetPathNameSafe(Owner));
	}

	if (RayTracingProxy != nullptr)
	{
		ReleaseRayTracingProxyResources();
	}

	for (int32 LODIndex = 0; LODIndex < LODResources.Num(); ++LODIndex)
	{
		if (LODResources[LODIndex].VertexBuffers.StaticMeshVertexBuffer.GetNumVertices() > 0)
		{
			LODResources[LODIndex].ReleaseResources();
		}
	}

#if RHI_RAYTRACING
	if (bWasInitialized && IsRayTracingAllowed())
	{
		ENQUEUE_RENDER_COMMAND(CmdReleaseRayTracingGeometryGroup)(
			[RenderData = this](FRHICommandListImmediate&)
			{
				if (!RenderData->RayTracingGeometryGroupHandle.IsNull())
				{
					GRayTracingGeometryManager->ReleaseRayTracingGeometryGroup(RenderData->RayTracingGeometryGroupHandle);
					RenderData->RayTracingGeometryGroupHandle = {};
				}
			});
	}
#endif

	if (RenderResources)
	{
		RenderResources->ReleaseNaniteRenderResources(*this);
	}
}
