// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshRenderData.h"

#include "DistanceFieldVolumeData.h"
#include "Engine/StaticMaterial.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "MeshCardRepresentation.h"
#include "Misc/EnumClassFlags.h"
#include "ProfilingDebugging/IoStoreTrace.h"
#include "RHICommandList.h"
#include "RHIResourceReplace.h"
#include "RayTracingGeometryManagerInterface.h"
#include "RenderAssetsLogs.h"
#include "RenderUtils.h"
#include "Rendering/NaniteResourceData.h"
#include "RenderingThread.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshNaniteData.h"

TAutoConsoleVariable<int32> UE::StaticMesh::Private::CVarStaticMeshKeepMobileMinLODSettingOnDesktop(
	TEXT("r.StaticMesh.KeepMobileMinLODSettingOnDesktop"),
	0,
	TEXT("If non-zero, mobile setting for MinLOD will be stored in the cooked data for desktop platforms"));

/*------------------------------------------------------------------------------
	FStaticMeshRayTracingProxyLOD
------------------------------------------------------------------------------*/

FArchive& operator<<(FArchive& Ar, FStaticMeshSectionOpacityMicromapLink& SectionLink)
{
	Ar << SectionLink.IndexBufferOffset;
	Ar << SectionLink.BaseLocation;

	return Ar;
}

#if RHI_RAYTRACING
void FStaticMeshRayTracingProxyLOD::SetupRayTracingGeometryInitializer(FRayTracingGeometryInitializer& Initializer, const FDebugName& DebugName, const FName& OwnerName) const
{
	Initializer.DebugName = DebugName;
	Initializer.OwnerName = OwnerName;
	Initializer.IndexBuffer = IndexBuffer->IndexBufferRHI;
	Initializer.IndexBufferStride = IndexBuffer->Is32Bit() ? 4 : 2;
	Initializer.TotalPrimitiveCount = 0; // This is calculated below based on static mesh section data
	Initializer.GeometryType = RTGT_Triangles;
	Initializer.bFastBuild = false;

	{
		TArray<FRayTracingGeometrySegment> GeometrySections;
		GeometrySections.Reserve(Sections->Num());
		for (const FStaticMeshSection& Section : *Sections)
		{
			FRayTracingGeometrySegment Segment;
			Segment.VertexBuffer = VertexBuffers->PositionVertexBuffer.VertexBufferRHI;
			Segment.VertexBufferElementType = VET_Float3;
			Segment.VertexBufferStride = VertexBuffers->PositionVertexBuffer.GetStride();
			Segment.VertexBufferOffset = 0;
			Segment.MaxVertices = VertexBuffers->PositionVertexBuffer.GetNumVertices();
			Segment.FirstPrimitive = Section.FirstIndex / 3;
			Segment.NumPrimitives = Section.NumTriangles;
			Segment.bEnabled = Section.bVisibleInRayTracing;
			Segment.bForceOpaque = Section.bForceOpaque;

			GeometrySections.Add(Segment);

			Initializer.TotalPrimitiveCount += Section.NumTriangles;
		}
		Initializer.Segments = MoveTemp(GeometrySections);
	}

	if (AreOpacityMicromapsEnabled() && SectionOpacityMicromapLinks != nullptr && !SectionOpacityMicromapLinks->IsEmpty())
	{
		TArray<FRHIRayTracingGeometryOpacityMicromapLink> SegmentsOpacityMicromaps;
		SegmentsOpacityMicromaps.Reserve(SectionOpacityMicromapLinks->Num());
		for (const FStaticMeshSectionOpacityMicromapLink& SectionLink : *SectionOpacityMicromapLinks)
		{
			FRHIRayTracingGeometryOpacityMicromapLink OmmLink;
			if (SectionLink.BaseLocation != FStaticMeshSectionOpacityMicromapLink::InvalidBaseLocation)
			{
				if (OpacityMicromapArray != nullptr)
				{
					OmmLink.MicromapArray = OpacityMicromapArray->GetRHI();
				}

				if (OpacityMicromapIndexBuffer != nullptr)
				{
					OmmLink.IndexBuffer = OpacityMicromapIndexBuffer->IndexBufferRHI;
					OmmLink.IndexFormat = OpacityMicromapIndexBuffer->Is32Bit() ? ERHIOpacityMicromapIndexFormat::Uint32 : ERHIOpacityMicromapIndexFormat::Uint16;
					OmmLink.IndexBufferOffset = SectionLink.IndexBufferOffset;
				}

				OmmLink.BaseLocation = SectionLink.BaseLocation;
			}

			SegmentsOpacityMicromaps.Add(OmmLink);
		}
		Initializer.SegmentsOpacityMicromaps = MoveTemp(SegmentsOpacityMicromaps);
	}
}
#endif // RHI_RAYTRACING

FStaticMeshRayTracingProxyLOD::~FStaticMeshRayTracingProxyLOD()
{
	if (bOwnsRayTracingGeometry)
	{
		delete RayTracingGeometry;

		delete OpacityMicromapArray;
		delete OpacityMicromapIndexBuffer;
		delete SectionOpacityMicromapLinks;
	}

	if (bOwnsBuffers)
	{
		delete VertexBuffers;
		delete IndexBuffer;
		delete Sections;
	}
}

void FStaticMeshRayTracingProxyLOD::ReleaseResources()
{
	if (bOwnsRayTracingGeometry)
	{
		BeginReleaseResource(RayTracingGeometry);

		if (OpacityMicromapArray)
		{
			BeginReleaseResource(OpacityMicromapArray);
		}

		if (OpacityMicromapIndexBuffer)
		{
			BeginReleaseResource(OpacityMicromapIndexBuffer);
		}
	}

	if (bOwnsBuffers)
	{
		BeginReleaseResource(IndexBuffer);

		BeginReleaseResource(&VertexBuffers->StaticMeshVertexBuffer);
		BeginReleaseResource(&VertexBuffers->PositionVertexBuffer);
		BeginReleaseResource(&VertexBuffers->ColorVertexBuffer);
	}
}

void FStaticMeshRayTracingProxyLOD::DiscardCPUData()
{
	if (bOwnsRayTracingGeometry)
	{
		RayTracingGeometry->RawData.Discard();

		if (OpacityMicromapArray)
		{
			OpacityMicromapArray->DiscardCPUData();
		}

		if (OpacityMicromapIndexBuffer)
		{
			OpacityMicromapIndexBuffer->Discard();
		}
	}

	if (bOwnsBuffers)
	{
		VertexBuffers->StaticMeshVertexBuffer.CleanUp();
		VertexBuffers->PositionVertexBuffer.CleanUp();
		VertexBuffers->ColorVertexBuffer.CleanUp();
		IndexBuffer->Discard();
	}
}

// Bits packed into the dword that data predating opacity micromaps serialized as the bOwnsRayTracingGeometry UBOOL.
// FArchive writes bool as a 4-byte 0/1 value, so bit 0 keeps the original meaning and every other bit reads as zero in existing data.
// This is what lets new flags be added here without bumping STATICMESH_DERIVEDDATA_VER.
enum class EStaticMeshRayTracingProxyLODFlags : uint32
{
	None = 0,
	OwnsRayTracingGeometry = 1u << 0,
	HasOpacityMicromapArray = 1u << 1,
	HasOpacityMicromapIndexBuffer = 1u << 2,
};
ENUM_CLASS_FLAGS(EStaticMeshRayTracingProxyLODFlags);

// The width is load bearing: it has to match the 4-byte legacy UBOOL this dword replaced,
// or every existing derived data entry and cooked package misreads from here on.
static_assert(sizeof(EStaticMeshRayTracingProxyLODFlags) == 4, "Ray tracing proxy LOD flags must stay 4 bytes wide to match the legacy bool layout.");

void FStaticMeshRayTracingProxyLOD::Serialize(FArchive& Ar, UObject* Owner, int32 Index, bool bAdoptFallbackMesh)
{
	bool bHasOpacityMicromapArray = OpacityMicromapArray != nullptr;
	bool bHasOpacityMicromapIndexBuffer = OpacityMicromapIndexBuffer != nullptr;

	// Checked before the adopt-fallback block below forces ownership on, so that it sees the real state.
	checkf((!bHasOpacityMicromapArray && !bHasOpacityMicromapIndexBuffer) || bOwnsRayTracingGeometry, TEXT("Opacity micromap data is owned alongside the ray tracing geometry, so it cannot be present on a LOD that does not own it."));

	const bool bOwnsBuffersBackup = bOwnsBuffers;
	const bool bOwnsRayTracingGeometryBackup = bOwnsRayTracingGeometry;

	if (bAdoptFallbackMesh)
	{
		bOwnsBuffers = true;
		bOwnsRayTracingGeometry = true;
	}

	bool bTmpOwnsBuffers = bOwnsBuffers;
	Ar << bTmpOwnsBuffers;
	bOwnsBuffers = bTmpOwnsBuffers;

	if (bOwnsBuffers)
	{
		if (VertexBuffers == nullptr)
		{
			check(Ar.IsLoading());
			VertexBuffers = new FStaticMeshVertexBuffers();
		}

		if (IndexBuffer == nullptr)
		{
			check(Ar.IsLoading());
			IndexBuffer = new FRawStaticIndexBuffer();
		}

		if (Sections == nullptr)
		{
			check(Ar.IsLoading());
			Sections = new FStaticMeshSectionArray();
		}

		Ar << *Sections;
	}

	EStaticMeshRayTracingProxyLODFlags RayTracingFlags = EStaticMeshRayTracingProxyLODFlags::None;
	if (!Ar.IsLoading())
	{
		if (bOwnsRayTracingGeometry)
		{
			RayTracingFlags |= EStaticMeshRayTracingProxyLODFlags::OwnsRayTracingGeometry;
		}

		if (bHasOpacityMicromapArray)
		{
			RayTracingFlags |= EStaticMeshRayTracingProxyLODFlags::HasOpacityMicromapArray;
		}

		if (bHasOpacityMicromapIndexBuffer)
		{
			RayTracingFlags |= EStaticMeshRayTracingProxyLODFlags::HasOpacityMicromapIndexBuffer;
		}
	}

	// Serialized directly rather than through operator<< so the bytes match the legacy UBOOL path exactly.
	Ar.Serialize(&RayTracingFlags, sizeof(RayTracingFlags));

	if (Ar.IsLoading())
	{
		bOwnsRayTracingGeometry = EnumHasAnyFlags(RayTracingFlags, EStaticMeshRayTracingProxyLODFlags::OwnsRayTracingGeometry);
		bHasOpacityMicromapArray = EnumHasAnyFlags(RayTracingFlags, EStaticMeshRayTracingProxyLODFlags::HasOpacityMicromapArray);
		bHasOpacityMicromapIndexBuffer = EnumHasAnyFlags(RayTracingFlags, EStaticMeshRayTracingProxyLODFlags::HasOpacityMicromapIndexBuffer);

		// The two bits come from the same dword, so data that sets one without the other is corrupt and would desync the stream at the links read below.
		checkf((!bHasOpacityMicromapArray && !bHasOpacityMicromapIndexBuffer) || bOwnsRayTracingGeometry, TEXT("Loaded ray tracing proxy LOD claims opacity micromap data without owning the ray tracing geometry."));
	}

	if (bOwnsRayTracingGeometry)
	{
		if (RayTracingGeometry == nullptr)
		{
			check(Ar.IsLoading());
			RayTracingGeometry = new FRayTracingGeometry();
		}

		if (bHasOpacityMicromapArray && OpacityMicromapArray == nullptr)
		{
			check(Ar.IsLoading());
			OpacityMicromapArray = new RayTracing::FOpacityMicromapArray();
		}

		if (bHasOpacityMicromapIndexBuffer && OpacityMicromapIndexBuffer == nullptr)
		{
			check(Ar.IsLoading());
			OpacityMicromapIndexBuffer = new FRawStaticIndexBuffer();
		}

		if (bHasOpacityMicromapArray || bHasOpacityMicromapIndexBuffer)
		{
			if (SectionOpacityMicromapLinks == nullptr)
			{
				check(Ar.IsLoading());
				SectionOpacityMicromapLinks = new FStaticMeshSectionOpacityMicromapLinkArray();
			}

			Ar << *SectionOpacityMicromapLinks;
		}

		// Opacity micromap data isn't streamed, so it's always serialized inline even when the buffers and offline BVH go to StreamableData.
		if (OpacityMicromapArray != nullptr)
		{
			OpacityMicromapArray->Serialize(Ar);
		}

		if (OpacityMicromapIndexBuffer != nullptr)
		{
			OpacityMicromapIndexBuffer->Serialize(Ar, /*bNeedsCPUAccess=*/ false);
		}
	}

	// TODO: Support DDC streaming in editor
	bool bTmpBuffersInlined = !Ar.IsCooking();
	Ar << bTmpBuffersInlined;
	bBuffersInlined = bTmpBuffersInlined;

	if (bBuffersInlined)
	{
		SerializeBuffers(Ar, 0);
		SerializeRayTracingGeometry(Ar, 0);
		SerializeMetaData(Ar);
	}
	else
	{
#if WITH_EDITOR
		if (Ar.IsSaving())
		{
			checkf(Ar.IsCooking(), TEXT("Only expected to serialize buffers to FByteBulkData when cooking."));

			TArray<uint8> TmpBuff;

			{
				FMemoryWriter MemWriter(TmpBuff, /*bIsPersistent=*/ true);
				MemWriter.SetSavePackageData(Ar.GetSavePackageData());
				MemWriter.SetByteSwapping(Ar.IsByteSwapping());

				SerializeBuffers(MemWriter, 0);
				SerializeRayTracingGeometry(MemWriter, 0);
			}

			if(!TmpBuff.IsEmpty())
			{
				StreamableData.Lock(LOCK_READ_WRITE);

				void* Ptr = StreamableData.Realloc(TmpBuff.Num());
				FMemory::Memcpy(Ptr, TmpBuff.GetData(), TmpBuff.Num());

				StreamableData.Unlock();
				StreamableData.SetBulkDataFlags(BULKDATA_Force_NOT_InlinePayload); // TODO: Support inline LOD
			}
		}
#endif

		StreamableData.Serialize(Ar, Owner, Index);

		SerializeMetaData(Ar);
	}

	if (bAdoptFallbackMesh)
	{
		// revert back to original state to prevent issues with ownership
		bOwnsBuffers = bOwnsBuffersBackup;
		bOwnsRayTracingGeometry = bOwnsRayTracingGeometryBackup;
	}
}

void FStaticMeshRayTracingProxyLOD::SerializeBuffers(FArchive& Ar, uint8 InStripFlags)
{
	if (bOwnsBuffers)
	{
		const int64 BeforeOffset = Ar.Tell();

		VertexBuffers->PositionVertexBuffer.Serialize(Ar, false);
		VertexBuffers->StaticMeshVertexBuffer.Serialize(Ar, false);
		VertexBuffers->ColorVertexBuffer.Serialize(Ar, false);

		IndexBuffer->Serialize(Ar, false);

		const int64 AfterOffset = Ar.Tell();

		if (Ar.IsSaving())
		{
			BuffersSize = AfterOffset - BeforeOffset;
		}
	}
}

void FStaticMeshRayTracingProxyLOD::SerializeRayTracingGeometry(FArchive& Ar, uint8 InStripFlags)
{
	if (bOwnsRayTracingGeometry)
	{
		// logic similar to TArray::BulkSerialize(...)
		// but want to track specific offset of RawData to be able to stream-in specific chunks based on FRayTracingAccelerationStructureOfflineMetadata

		uint32 RawDataNum = RayTracingGeometry->RawData.Num();
		Ar << RawDataNum;

		if (Ar.IsLoading())
		{
			RayTracingGeometry->RawData.Empty(RawDataNum);
			RayTracingGeometry->RawData.AddUninitialized(RawDataNum);
		}

		const int64 BeforeOffset = Ar.Tell();

		Ar.Serialize(RayTracingGeometry->RawData.GetData(), RawDataNum * RayTracingGeometry->RawData.GetTypeSize());

		const int64 AfterOffset = Ar.Tell();

		if (Ar.IsSaving())
		{
			OfflineBVHOffset = BeforeOffset;
			OfflineBVHSize = AfterOffset - BeforeOffset;
		}

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			RayTracingGeometry->RawData.Discard();
		}
	}
}

void FStaticMeshRayTracingProxyLOD::SerializeMetaData(FArchive& Ar)
{
	if (bOwnsBuffers)
	{
		Ar << BuffersSize;

		VertexBuffers->PositionVertexBuffer.SerializeMetaData(Ar);
		VertexBuffers->StaticMeshVertexBuffer.SerializeMetaData(Ar);
		VertexBuffers->ColorVertexBuffer.SerializeMetaData(Ar);

		IndexBuffer->SerializeMetaData(Ar);
	}

	if (bOwnsRayTracingGeometry)
	{
		Ar << OfflineBVHOffset;
		Ar << OfflineBVHSize;

		bOfflineBVHMetadataApplied = false;

		Ar << RayTracingGeometry->RawDataHeader;

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			RayTracingGeometry->RawDataHeader = FRayTracingGeometryOfflineDataHeader();
		}
	}
}

uint32 FStaticMeshRayTracingProxyLOD::GetRequestSize() const
{
	const uint32 RequestSize = BuffersSize + OfflineBVHSize;
	check(RequestSize < StreamableData.GetBulkDataSize());
	return RequestSize;
}

uint32 FStaticMeshRayTracingProxyLOD::GetRequestSizeBVH() const
{
	const uint32 RequestSize = OfflineBVHSize;
	check(RequestSize < StreamableData.GetBulkDataSize());
	return RequestSize;
}

uint32 FStaticMeshRayTracingProxyLOD::GetRequestSizeBuffers() const
{
	const uint32 RequestSize = BuffersSize;
	check(RequestSize < StreamableData.GetBulkDataSize());
	return RequestSize;
}

bool FStaticMeshRayTracingProxyLOD::AreBuffersStreamedIn() const
{
	return bBuffersStreamedIn;
}

bool FStaticMeshRayTracingProxyLOD::IsBVHStreamedIn() const
{
	return bRayTracingGeometryStreamedIn;
}

void FStaticMeshRayTracingProxyLOD::IssueRequest(FBulkDataBatchRequest& Request, FIoBuffer& RequestBuffer, EAsyncIOPriorityAndFlags Priority, bool bBuffersOnly, uint32 ExtraIOLatencyMs)
{
	checkf(!StreamableData.IsBulkDataLoaded(), TEXT("Bulk data should not be loaded yet!"));
	checkf(StreamableData.CanLoadFromDisk(), TEXT("Bulk data is not loaded and cannot be loaded from disk!"));
	check(!StreamableData.IsStoredCompressedOnDisk()); // We do not support compressed Bulkdata for this system. Limitation of the streaming request/bulk data

	const bool bRequestBuffers = BuffersSize > 0;
	const bool bRequestOfflineBVH = OfflineBVHSize > 0 && !bBuffersOnly;

	uint32 BatchSize = 0;
	BatchSize += bRequestBuffers ? 1 : 0;
	BatchSize += bRequestOfflineBVH ? 1 : 0;

	// TODO: We're currently using a single batch per request so we can individually cancel and wait on requests.
	// This isn't ideal and should be revisited in the future.
	TRACE_IOSTORE_METADATA_SCOPE_TAG("StaticMeshRayTracingProxyLOD");
	FBulkDataBatchRequest::FScatterGatherBuilder Batch = FBulkDataBatchRequest::ScatterGather(BatchSize);
	if (bRequestBuffers)
	{
		Batch.Read(StreamableData, 0, BuffersSize);
	}
	if (bRequestOfflineBVH)
	{
		Batch.Read(StreamableData, OfflineBVHOffset, OfflineBVHSize);
	}
	Batch.Issue(RequestBuffer, Priority, [ExtraIOLatencyMs](UE::UnifiedError::FResult&&)
		{
			// On some platforms the IO is too fast to test cancellation requests timing issues. Always 0 in shipping builds.
			if (ExtraIOLatencyMs > 0)
			{
				FPlatformProcess::Sleep(ExtraIOLatencyMs * .001f); // Slow down the streaming.
			}
		}, Request);
}

void FStaticMeshRayTracingProxyLOD::InitWithStreamedData(FRHICommandListBase& RHICmdList, FMemoryView StreamedData, bool bBuffersOnly)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshRayTracingProxyLOD::InitWithStreamedData);

	FMemoryReaderView Ar(StreamedData, /*bIsPersistent=*/ true);

	SerializeBuffers(Ar, /*InStripFlags*/0);

	if (bOwnsRayTracingGeometry && OfflineBVHSize > 0 && !bBuffersOnly)
	{
		RayTracingGeometry->RawData.Empty(OfflineBVHSize);
		RayTracingGeometry->RawData.AddUninitialized(OfflineBVHSize);
		Ar.Serialize(RayTracingGeometry->RawData.GetData(), OfflineBVHSize);

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			RayTracingGeometry->RawData.Discard();
		}
	}

	check(!Ar.IsError());

	if (bOwnsBuffers)
	{
		FStaticMeshVertexBuffers& VBs = *VertexBuffers;
		FBufferRHIRef TangentsVertexBuffer = VBs.StaticMeshVertexBuffer.CreateTangentsRHIBuffer(RHICmdList);
		FBufferRHIRef TexCoordVertexBuffer = VBs.StaticMeshVertexBuffer.CreateTexCoordRHIBuffer(RHICmdList);
		FBufferRHIRef PositionVertexBuffer = VBs.PositionVertexBuffer.CreateRHIBuffer(RHICmdList);
		FBufferRHIRef ColorVertexBuffer = VBs.ColorVertexBuffer.CreateRHIBuffer(RHICmdList);
		FBufferRHIRef IndexBufferRHI = IndexBuffer->CreateRHIBuffer(RHICmdList);

		FRHIResourceReplaceBatcher Batcher(RHICmdList, 1);

		VBs.StaticMeshVertexBuffer.InitRHIForStreaming(TangentsVertexBuffer, TexCoordVertexBuffer, Batcher);
		VBs.PositionVertexBuffer.InitRHIForStreaming(PositionVertexBuffer, Batcher);
		VBs.ColorVertexBuffer.InitRHIForStreaming(ColorVertexBuffer, Batcher);
		IndexBuffer->InitRHIForStreaming(IndexBufferRHI, Batcher);

		bBuffersStreamedIn = true;
	}

#if RHI_RAYTRACING
	if (bOwnsRayTracingGeometry && !bBuffersOnly)
	{
		{
			FRHIResourceReplaceBatcher Batcher(RHICmdList, 1);
			FRayTracingGeometryInitializer IntermediateInitializer = RayTracingGeometry->GetInitializer();

			if (RayTracingGeometry->HasOfflineData())
			{
				IntermediateInitializer.OfflineData = &RayTracingGeometry->RawData;
			}
			else if (!RayTracingGeometry->RawData.IsEmpty())
			{
				UE_LOGF(LogStaticMesh, Error, "Offline ray tracing BVH for '%ls' failed integrity validation (corrupt or stale streamed data); building the BLAS at runtime.", *IntermediateInitializer.DebugName.ToString());
			}

			FRayTracingGeometryRHIRef IntermediateRayTracingGeometry = RHICmdList.CreateRayTracingGeometry(IntermediateInitializer);

			RayTracingGeometry->SetRequiresBuild(IntermediateInitializer.OfflineData == nullptr || IntermediateRayTracingGeometry->IsCompressed());

			RayTracingGeometry->InitRHIForStreaming(IntermediateRayTracingGeometry, Batcher);

			// When Batcher goes out of scope it will add commands to copy the BLAS buffers on RHI thread.
			// We need to do it before we build the current geometry (also on RHI thread).
		}

		if (!RayTracingGeometry->GetRequiresBuild())
		{
			// only need to request here if no build will be requested since build path already requests update as necessary
			GRayTracingGeometryManager->RequestUpdateCachedRenderState(RayTracingGeometry->GroupHandle);
		}

		RayTracingGeometry->RequestBuildIfNeeded(RHICmdList, ERTAccelerationStructureBuildPriority::Normal);

		bRayTracingGeometryStreamedIn = true;
	}
#endif // RHI_RAYTRACING
}

void FStaticMeshRayTracingProxyLOD::ReleaseForStreaming(FRHIResourceReplaceBatcher& Batcher)
{
	ReleaseBVHForStreaming(Batcher);
	ReleaseBuffersForStreaming(Batcher);
}

void FStaticMeshRayTracingProxyLOD::ReleaseBVHForStreaming(FRHIResourceReplaceBatcher& Batcher)
{
#if RHI_RAYTRACING
	if (bOwnsRayTracingGeometry && bRayTracingGeometryStreamedIn)
	{
		RayTracingGeometry->ReleaseRHIForStreaming(Batcher);

		bRayTracingGeometryStreamedIn = false;
	}
#endif // RHI_RAYTRACING
}

void FStaticMeshRayTracingProxyLOD::ReleaseBuffersForStreaming(FRHIResourceReplaceBatcher& Batcher)
{
	if (bOwnsBuffers && bBuffersStreamedIn)
	{
		VertexBuffers->PositionVertexBuffer.ReleaseRHIForStreaming(Batcher);
		VertexBuffers->StaticMeshVertexBuffer.ReleaseRHIForStreaming(Batcher);
		VertexBuffers->ColorVertexBuffer.ReleaseRHIForStreaming(Batcher);

		IndexBuffer->ReleaseRHIForStreaming(Batcher);

		bBuffersStreamedIn = false;
	}
}

/*------------------------------------------------------------------------------
	FStaticMeshRayTracingProxy
------------------------------------------------------------------------------*/

FStaticMeshRayTracingProxy::~FStaticMeshRayTracingProxy()
{
	ensureMsgf(LODVertexFactories == nullptr, TEXT("The mesh's render resources partial frees the ray tracing proxy's vertex factories (IStaticMeshRenderResources::FreeVertexFactories) before the proxy is destroyed"));
}

/*------------------------------------------------------------------------------
	FStaticMeshRenderData
------------------------------------------------------------------------------*/

FStaticMeshRenderData::FStaticMeshRenderData()
	: Bounds(ForceInitToZero)
	, bLODsShareStaticLighting(false)
	, bReadyForStreaming(false)
	, NumInlinedLODs(0)
	, CurrentFirstLODIdx(0)
	, LODBiasModifier(0)
{
	for (int32 LODIndex = 0; LODIndex < MAX_STATIC_MESH_LODS; ++LODIndex)
	{
		ScreenSize[LODIndex] = 0.0f;
	}

	NaniteData = MakeUnique<FStaticMeshNaniteData>();
}

Nanite::FResources* FStaticMeshRenderData::GetNaniteResources()
{
	return &NaniteData->Resources;
}

const Nanite::FResources* FStaticMeshRenderData::GetNaniteResources() const
{
	return &NaniteData->Resources;
}

FStaticMeshRenderData::~FStaticMeshRenderData()
{
	ensureMsgf(LODVertexFactories == nullptr, TEXT("The mesh's render resources partial frees the vertex factories (IStaticMeshRenderResources::FreeVertexFactories) before the render data is destroyed"));

	FreeLODResources();

	if (RayTracingProxy != nullptr)
	{
		delete RayTracingProxy;
	}
}

void FStaticMeshRenderData::FreeLODResources()
{
	ensureMsgf(LODVertexFactories == nullptr, TEXT("Engine frees the vertex factories before the LOD resources they were made from"));

	FStaticMeshLODResources** LODResourcesArray = LODResources.GetData();
	for (int32 LODIndex = 0; LODIndex < LODResources.Num(); ++LODIndex)
	{
		LODResourcesArray[LODIndex]->Release();
		// Prevent the array from calling the destructor to handle correctly the refcount.
		// For compatibility reason, LODResourcesArray is using ptr directly instead of TRefCountPtr.
		LODResourcesArray[LODIndex] = nullptr;
	}
	LODResources.Empty();
#if WITH_EDITORONLY_DATA
	LODEditorData.Empty();
#endif
}

int32 FStaticMeshRenderData::GetNumNonStreamingLODs() const
{
	int32 Tmp = 0;
	for (int32 Idx = LODResources.Num() - 1; Idx >= 0; --Idx)
	{
		if (!LODResources[Idx].bBuffersInlined)
		{
			break;
		}
		++Tmp;
	}

	if (Tmp == 0 && LODResources.Num())
	{
		return 1;
	}
	else
	{
		return Tmp;
	}
}

int32 FStaticMeshRenderData::GetNumNonOptionalLODs() const
{
	int32 NumNonOptionalLODs = 0;
	for (int32 Idx = LODResources.Num() - 1; Idx >= 0; --Idx)
	{
		const FStaticMeshLODResources& Resource = LODResources[Idx];
		if (!Resource.bIsOptionalLOD)
		{
			++NumNonOptionalLODs;
		}
		else // Stop at the first optional LOD
		{
			break;
		}
	}

	if (NumNonOptionalLODs == 0 && LODResources.Num())
	{
		return 1;
	}
	else
	{
		return NumNonOptionalLODs;
	}
}

void FStaticMeshRenderData::AllocateLODResources(int32 NumLODs)
{
	check(LODResources.Num() == 0);
	ensureMsgf(LODVertexFactories == nullptr, TEXT("The mesh's render resources partial frees the vertex factories (IStaticMeshRenderResources::FreeVertexFactories) before the LOD resources are allocated"));
	LODResources.Reserve(NumLODs);
#if WITH_EDITORONLY_DATA
	check(LODEditorData.Num() == 0);
	LODEditorData.Reserve(NumLODs);
#endif
	while (LODResources.Num() < NumLODs)
	{
		LODResources.Add(new FStaticMeshLODResources);
#if WITH_EDITORONLY_DATA
		LODEditorData.Add(new FStaticMeshLODEditorData);
#endif
	}
}

void FStaticMeshRenderData::InitializeRayTracingRepresentationFromRenderingLODs()
{
	const int32 NumLODs = LODResources.Num();

	checkf(RayTracingProxy == nullptr, TEXT("RayTracingProxy expected to be null. Was the static mesh ray tracing representation already initialized?"));
	RayTracingProxy = new FStaticMeshRayTracingProxy();
	RayTracingProxy->bUsingRenderingLODs = true;

	TIndirectArray<FStaticMeshRayTracingProxyLOD>& RayTracingLODs = RayTracingProxy->LODs;
	check(RayTracingLODs.IsEmpty());
	RayTracingLODs.Reserve(NumLODs);

	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FStaticMeshLODResources& LODModel = LODResources[LODIndex];

		FStaticMeshRayTracingProxyLOD* RayTracingLOD = new FStaticMeshRayTracingProxyLOD;

		RayTracingLOD->bOwnsRayTracingGeometry = true;
		RayTracingLOD->RayTracingGeometry = RayTracingLOD->bOwnsRayTracingGeometry ? new FRayTracingGeometry() : LODModel.RayTracingGeometry;

		RayTracingLOD->Sections = &LODModel.Sections;
		RayTracingLOD->VertexBuffers = &LODModel.VertexBuffers;
		RayTracingLOD->IndexBuffer = &LODModel.IndexBuffer;
		RayTracingLOD->bOwnsBuffers = false;

		RayTracingLODs.Add(RayTracingLOD);
	}
}

int32 FStaticMeshRenderData::GetFirstValidLODIdx(int32 MinIdx) const
{
	const int32 LODCount = LODResources.Num();
	int32 LODIndex = INDEX_NONE;
	if (LODCount > 0)
	{
		LODIndex = FMath::Clamp<int32>(MinIdx, 0, LODCount - 1);

		while (LODIndex < LODCount && (LODResources[LODIndex].GetNumVertices() == 0 || LODResources[LODIndex].BuffersSize == 0))
		{
			++LODIndex;
		}

		if (LODIndex >= LODCount)
		{
			LODIndex = INDEX_NONE;
		}
	}

	return LODIndex;
}

bool FStaticMeshRenderData::HasValidNaniteData() const
{
	return NaniteData->HasValidNaniteData();
}

#if !WITH_EDITOR
bool FStaticMeshRenderData::HasNaniteFallbackMesh(EShaderPlatform ShaderPlatform) const
{
	return NaniteData->HasNaniteFallbackMesh();
}
#endif

#if WITH_EDITORONLY_DATA
void FStaticMeshRenderData::SyncUVChannelData(const TArray<FStaticMaterial>& ObjectData)
{
	TUniquePtr< TArray<FMeshUVChannelInfo> > UpdateData = MakeUnique< TArray<FMeshUVChannelInfo> >();
	UpdateData->Empty(ObjectData.Num());

	for (const FStaticMaterial& StaticMaterial : ObjectData)
	{
		UpdateData->Add(StaticMaterial.UVChannelData);
	}

	// SyncUVChannelData can be called from any thread during async mesh compilation.
	// There is currently multiple race conditions in ENQUEUE_RENDER_COMMAND making it unsafe to be called from
	// any other thread than rendering or game because of the render thread suspension mecanism.
	// We sidestep the issue here by avoiding a call to ENQUEUE_RENDER_COMMAND if the resource has not been initialized and is still unknown
	// to the render thread.
	if (bIsInitialized)
	{
		ENQUEUE_RENDER_COMMAND(SyncUVChannelData)([this, UpdateData = MoveTemp(UpdateData)](FRHICommandListImmediate& RHICmdList)
		{
			Swap(UVChannelDataPerMaterial, *UpdateData.Get());
		});
	}
	else
	{
		Swap(UVChannelDataPerMaterial, *UpdateData.Get());
	}
}
#endif // WITH_EDITORONLY_DATA

void FStaticMeshRenderData::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(*this));

	// Count dynamic arrays.
	CumulativeResourceSize.AddUnknownMemoryBytes(LODResources.GetAllocatedSize());

	for(int32 LODIndex = 0;LODIndex < LODResources.Num();LODIndex++)
	{
		const FStaticMeshLODResources& LODRenderData = LODResources[LODIndex];

		LODResources[LODIndex].GetResourceSizeEx(CumulativeResourceSize);

		if (LODRenderData.DistanceFieldData)
		{
			LODRenderData.DistanceFieldData->GetResourceSizeEx(CumulativeResourceSize);
		}

		if (LODRenderData.CardRepresentationData)
		{
			LODRenderData.CardRepresentationData->GetResourceSizeEx(CumulativeResourceSize);
		}
	}

	NaniteData->GetResourceSizeEx(CumulativeResourceSize);
}

SIZE_T FStaticMeshRenderData::GetCPUAccessMemoryOverhead() const
{
	SIZE_T Result = 0;

	for (int32 LODIndex = 0; LODIndex < LODResources.Num(); ++LODIndex)
	{
		Result += LODResources[LODIndex].GetCPUAccessMemoryOverhead();
	}

	return Result;
}

void FStaticMeshRenderData::BuildAreaWeighedSamplingData()
{
	for (FStaticMeshLODResources& LODModel : LODResources)
	{
		for (FStaticMeshSection& SectionInfo : LODModel.Sections)
		{
			LODModel.AreaWeightedSectionSamplers.SetNum(LODModel.Sections.Num());
			for (int32 i = 0; i < LODModel.Sections.Num(); ++i)
			{
				LODModel.AreaWeightedSectionSamplers[i].Init(&LODModel, i);
			}
			LODModel.AreaWeightedSampler.Init(&LODModel);
		}
	}
}
