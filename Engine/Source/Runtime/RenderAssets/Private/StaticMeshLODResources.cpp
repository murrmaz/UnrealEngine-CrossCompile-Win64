// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshLODResources.h"
#include "DistanceFieldVolumeData.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "MeshCardRepresentation.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RenderAssetsLogs.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StripDataFlags.h"
#include "UObject/Package.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"

DECLARE_MEMORY_STAT( TEXT( "StaticMesh Vertex Memory" ), STAT_StaticMeshVertexMemory, STATGROUP_MemoryStaticMesh );
DECLARE_MEMORY_STAT( TEXT( "StaticMesh VxColor Resource Mem" ), STAT_ResourceVertexColorMemory, STATGROUP_MemoryStaticMesh );
DECLARE_MEMORY_STAT( TEXT( "StaticMesh Index Memory" ), STAT_StaticMeshIndexMemory, STATGROUP_MemoryStaticMesh );

static TAutoConsoleVariable<int32> CVarSupportDepthOnlyIndexBuffers(
	TEXT("r.SupportDepthOnlyIndexBuffers"),
	0,
	TEXT("Enables depth-only index buffers. Saves a little time at the expense of doubling the size of index buffers."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarSupportReversedIndexBuffers(
	TEXT("r.SupportReversedIndexBuffers"),
	0,
	TEXT("Enables reversed index buffers. Saves a little time at the expense of doubling the size of index buffers."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

/*-----------------------------------------------------------------------------
	FStaticMeshSectionAreaWeightedTriangleSamplerBuffer
-----------------------------------------------------------------------------*/

FStaticMeshSectionAreaWeightedTriangleSamplerBuffer::FStaticMeshSectionAreaWeightedTriangleSamplerBuffer()
{
}

FStaticMeshSectionAreaWeightedTriangleSamplerBuffer::~FStaticMeshSectionAreaWeightedTriangleSamplerBuffer()
{
}

void FStaticMeshSectionAreaWeightedTriangleSamplerBuffer::InitRHI(FRHICommandListBase& RHICmdList)
{
	ReleaseRHI();

	if (Samplers && Samplers->Num() > 0)
	{
		// Count triangle count for all sections and required memory
		const uint32 AllSectionCount = Samplers->Num();
		uint32 TriangleCount = 0;
		for (uint32 i = 0; i < AllSectionCount; ++i)
		{
			TriangleCount += (*Samplers)[i].GetNumEntries();
		}
		const uint32 SizeByte = TriangleCount * sizeof(SectionTriangleInfo);

		const FRHIBufferCreateDesc Desc =
			FRHIBufferCreateDesc::CreateVertex<SectionTriangleInfo>(TEXT("StaticMeshSectionAreaWeightedTriangleSamplerBuffer"), TriangleCount)
			.AddUsage(BUF_Static | BUF_ShaderResource)
			.SetInitialState(ERHIAccess::VertexOrIndexBuffer | ERHIAccess::SRVMask)
			.SetInitActionInitializer();

		TRHIBufferInitializer<SectionTriangleInfo> Initializer = RHICmdList.CreateBufferInitializer(Desc);

		// Now compute the alias look up table for unifor; distribution for all section and all triangles
		for (uint32 SectionIndex = 0; SectionIndex < AllSectionCount; SectionIndex++)
		{
			const FStaticMeshSectionAreaWeightedTriangleSampler& TriangleSampler = (*Samplers)[SectionIndex];
			TConstArrayView<float> ProbTris = TriangleSampler.GetProb();
			TConstArrayView<int32> AliasTris = TriangleSampler.GetAlias();
			const uint32 NumTriangle = TriangleSampler.GetNumEntries();

			for (uint32 TriangleIndex = 0; TriangleIndex < NumTriangle; TriangleIndex++)
			{
				SectionTriangleInfo NewTriangleInfo = { ProbTris[TriangleIndex], (uint32)AliasTris[TriangleIndex] };
				Initializer[TriangleIndex] = NewTriangleInfo;
			}
		}
		BufferSectionTriangleRHI = Initializer.Finalize();
		BufferSectionTriangleSRV = RHICmdList.CreateShaderResourceView(
			BufferSectionTriangleRHI,
			FRHIViewDesc::CreateBufferSRV()
				.SetType(FRHIViewDesc::EBufferType::Typed)
				.SetFormat(PF_R32G32_UINT));
	}
}

void FStaticMeshSectionAreaWeightedTriangleSamplerBuffer::ReleaseRHI()
{
	BufferSectionTriangleSRV.SafeRelease();
	BufferSectionTriangleRHI.SafeRelease();
}


/*-----------------------------------------------------------------------------
	FStaticMeshLODResources
-----------------------------------------------------------------------------*/

uint8 FStaticMeshLODResources::GenerateClassStripFlags(bool bStripMinLodData, bool bStripRayTracingResources)
{
	return (bStripMinLodData ? CDSF_MinLodData : 0) | (bStripRayTracingResources ? CDSF_RayTracingResources : 0);
}

bool FStaticMeshLODResources::AreDepthOnlyIndexBuffersEnabled()
{
	return !!CVarSupportDepthOnlyIndexBuffers.GetValueOnAnyThread();
}

bool FStaticMeshLODResources::AreReversedIndexBuffersEnabled()
{
	return !!CVarSupportReversedIndexBuffers.GetValueOnAnyThread();
}

void FStaticMeshLODResources::AccumVertexBuffersSize(const FStaticMeshVertexBuffers& VertexBuffers, uint32& OutSize)
{
#if (WITH_EDITOR || DO_CHECK)
	const FPositionVertexBuffer& Pos = VertexBuffers.PositionVertexBuffer;
	const FStaticMeshVertexBuffer& TanTex = VertexBuffers.StaticMeshVertexBuffer;
	const FColorVertexBuffer& Color = VertexBuffers.ColorVertexBuffer;
	OutSize += Pos.GetNumVertices() * Pos.GetStride();
	OutSize += TanTex.GetResourceSize();
	OutSize += Color.GetNumVertices() * Color.GetStride();
#endif
}

void FStaticMeshLODResources::AccumIndexBufferSize(const FRawStaticIndexBuffer& IndexBuffer, uint32& OutSize)
{
#if (WITH_EDITOR || DO_CHECK)
	OutSize += IndexBuffer.GetIndexDataSize();
#endif
}

void FStaticMeshLODResources::AccumRayTracingGeometrySize(const FRayTracingGeometry& RayTracingGeometry, uint32& OutSize)
{
#if (WITH_EDITOR || DO_CHECK)
	OutSize += RayTracingGeometry.RawData.Num();
#endif
}

uint32 FStaticMeshLODResources::FStaticMeshBuffersSize::CalcBuffersSize() const
{
	// Assumes these two cvars don't change at runtime
	const bool bEnableDepthOnlyIndexBuffer = !!CVarSupportDepthOnlyIndexBuffers.GetValueOnAnyThread();
	const bool bEnableReversedIndexBuffer = !!CVarSupportReversedIndexBuffers.GetValueOnAnyThread();
	return SerializedBuffersSize
		- (bEnableDepthOnlyIndexBuffer ? 0 : DepthOnlyIBSize)
		- (bEnableReversedIndexBuffer ? 0 : ReversedIBsSize);
}

void FStaticMeshLODResources::SerializeBuffers(FArchive& Ar, bool bAllowCPUAccess, FName OwnerName, uint8 InStripFlags, FStaticMeshBuffersSize& OutBuffersSize)
{
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);

	// If the index buffers have already been initialized, do not change the behavior since the RHI resource pointer may have been cached somewhere already.
	const bool bEnableDepthOnlyIndexBuffer = bHasDepthOnlyIndices || !!CVarSupportDepthOnlyIndexBuffers.GetValueOnAnyThread();
	const bool bEnableReversedIndexBuffer = bHasReversedIndices || bHasReversedDepthOnlyIndices || !!CVarSupportReversedIndexBuffers.GetValueOnAnyThread();

	// See if the mesh wants to keep resources CPU accessible
	const bool bMeshCPUAcces = bAllowCPUAccess;

	// Note: this is all derived data, native versioning is not needed, but be sure to bump STATICMESH_DERIVEDDATA_VER when modifying!

	// On cooked platforms we never need the resource data.
	// TODO: Not needed in uncooked games either after PostLoad!
	bool bNeedsCPUAccess = !FPlatformProperties::RequiresCookedData() || bMeshCPUAcces;

	if (FPlatformProperties::RequiresCookedData())
	{
		if (bNeedsCPUAccess && !OwnerName.IsNone())
		{
			UE_LOGF(LogStaticMesh, Log, "[%ls] Mesh is marked for CPU read.", *OwnerName.ToString());
		}
	}

	FStripDataFlags StripFlags(Ar, InStripFlags);

	VertexBuffers.PositionVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
	VertexBuffers.StaticMeshVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
	VertexBuffers.ColorVertexBuffer.Serialize(Ar, bNeedsCPUAccess);
	OutBuffersSize.Clear();
	AccumVertexBuffersSize(VertexBuffers, OutBuffersSize.SerializedBuffersSize);

	IndexBuffer.Serialize(Ar, bNeedsCPUAccess);
	AccumIndexBufferSize(IndexBuffer, OutBuffersSize.SerializedBuffersSize);

	const bool bSerializeReversedIndexBuffer = !StripFlags.IsClassDataStripped(CDSF_ReversedIndexBuffer);
	const bool bSerializeWireframeIndexBuffer = !StripFlags.IsEditorDataStripped();
	const bool bSerializeRayTracingGeometry = !StripFlags.IsClassDataStripped(CDSF_RayTracingResources);

	if ((bSerializeReversedIndexBuffer && bEnableReversedIndexBuffer) || bSerializeWireframeIndexBuffer)
	{
		if (AdditionalIndexBuffers == nullptr)
		{
			AdditionalIndexBuffers = new FAdditionalStaticMeshIndexBuffers();
		}
	}

	// If the reversed index buffer feature is disabled, we serialize with dummy buffers (writes empty result if saving, reads and discards if loading).
	// The separate structure is used to avoid the need to dynamically allocate AdditionalIndexBuffers to hold a result we are discarding.
	FAdditionalStaticMeshIndexBuffers DummyBuffers;
	FAdditionalStaticMeshIndexBuffers* ReversedAdditionalIndexBuffers = bEnableReversedIndexBuffer ? AdditionalIndexBuffers : &DummyBuffers;

	if (bSerializeReversedIndexBuffer)
	{
		ReversedAdditionalIndexBuffers->ReversedIndexBuffer.Serialize(Ar, bNeedsCPUAccess);
		AccumIndexBufferSize(ReversedAdditionalIndexBuffers->ReversedIndexBuffer, OutBuffersSize.ReversedIBsSize);
		AccumIndexBufferSize(ReversedAdditionalIndexBuffers->ReversedIndexBuffer, OutBuffersSize.SerializedBuffersSize);
	}

	DepthOnlyIndexBuffer.Serialize(Ar, bNeedsCPUAccess);
	AccumIndexBufferSize(DepthOnlyIndexBuffer, OutBuffersSize.DepthOnlyIBSize);
	AccumIndexBufferSize(DepthOnlyIndexBuffer, OutBuffersSize.SerializedBuffersSize);
	if (!bEnableDepthOnlyIndexBuffer)
	{
		DepthOnlyIndexBuffer.Discard();
		DepthOnlyIndexBuffer.ClearMetaData();
	}

	if (bSerializeReversedIndexBuffer)
	{
		ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.Serialize(Ar, bNeedsCPUAccess);
		AccumIndexBufferSize(ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer, OutBuffersSize.ReversedIBsSize);
		AccumIndexBufferSize(ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer, OutBuffersSize.SerializedBuffersSize);
		if (!bEnableDepthOnlyIndexBuffer)
		{
			ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.Discard();
			ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.ClearMetaData();
		}
	}

	if (bSerializeWireframeIndexBuffer)
	{
		AdditionalIndexBuffers->WireframeIndexBuffer.Serialize(Ar, bNeedsCPUAccess);
		AccumIndexBufferSize(AdditionalIndexBuffers->WireframeIndexBuffer, OutBuffersSize.SerializedBuffersSize);
	}

	if (Ar.IsLoading() && Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::RemovingTessellation && !StripFlags.IsClassDataStripped(CDSF_AdjacencyData_DEPRECATED))
	{
		FRawStaticIndexBuffer AdjacencyIndexBuffer;
		AdjacencyIndexBuffer.Serialize(Ar, bNeedsCPUAccess);
	}

	if (bSerializeRayTracingGeometry)
	{
		FRayTracingGeometry DummyRayTracingGeometry;
		FRayTracingGeometry* SerializedRayTracingGeometry = RayTracingGeometry != nullptr ? RayTracingGeometry : &DummyRayTracingGeometry;

		Ar << SerializedRayTracingGeometry->RawDataHeader;
		SerializedRayTracingGeometry->RawData.BulkSerialize(Ar);
		AccumRayTracingGeometrySize(*SerializedRayTracingGeometry, OutBuffersSize.SerializedBuffersSize);

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			SerializedRayTracingGeometry->RawDataHeader = FRayTracingGeometryOfflineDataHeader();
			SerializedRayTracingGeometry->RawData.Discard();
		}
	}

	AreaWeightedSectionSamplers.SetNum(Sections.Num());
	for (FStaticMeshSectionAreaWeightedTriangleSampler& Sampler : AreaWeightedSectionSamplers)
	{
		Sampler.Serialize(Ar);
	}
	AreaWeightedSampler.Serialize(Ar);

	// Update metadata but only if serialization was successful. This needs to be done now because on cooked platform, indices are discarded after RHIInit.
	if (!Ar.IsError())
	{
		bHasWireframeIndices = AdditionalIndexBuffers && bSerializeWireframeIndexBuffer && AdditionalIndexBuffers->WireframeIndexBuffer.GetNumIndices() != 0;
		bHasDepthOnlyIndices = DepthOnlyIndexBuffer.GetNumIndices() != 0;
		bHasReversedIndices = AdditionalIndexBuffers && bSerializeReversedIndexBuffer && AdditionalIndexBuffers->ReversedIndexBuffer.GetNumIndices() != 0;
		bHasReversedDepthOnlyIndices = AdditionalIndexBuffers && bSerializeReversedIndexBuffer && AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.GetNumIndices() != 0;
		bHasColorVertexData = VertexBuffers.ColorVertexBuffer.GetNumVertices() > 0;
		DepthOnlyNumTriangles = DepthOnlyIndexBuffer.GetNumIndices() / 3;
	}
}

void FStaticMeshLODResources::SerializeAvailabilityInfo(FArchive& Ar)
{
	Ar.UsingCustomVersion(FUE5ReleaseStreamObjectVersion::GUID);
	bool bHasAdjacencyInfo = false;
	const bool bEnableDepthOnlyIndexBuffer = !!CVarSupportDepthOnlyIndexBuffers.GetValueOnAnyThread();
	const bool bEnableReversedIndexBuffer = !!CVarSupportReversedIndexBuffers.GetValueOnAnyThread();

	Ar << DepthOnlyNumTriangles;
	uint32 Packed;
#if WITH_EDITOR
	if (Ar.IsSaving())
	{
		Packed = (bHasDepthOnlyIndices << 1u)
			| (bHasReversedIndices << 2u)
			| (bHasReversedDepthOnlyIndices << 3u)
			| (bHasColorVertexData << 4u)
			| (bHasWireframeIndices << 5u);
		Ar << Packed;
	}
	else
#endif
	{
		Ar << Packed;
		DepthOnlyNumTriangles *= static_cast<uint32>(bEnableDepthOnlyIndexBuffer);
		bHasAdjacencyInfo = Packed & 1u;
		bHasDepthOnlyIndices = bEnableDepthOnlyIndexBuffer && !!(Packed & 2u);
		bHasReversedIndices = bEnableReversedIndexBuffer && !!(Packed & 4u);
		bHasReversedDepthOnlyIndices = bEnableReversedIndexBuffer && !!(Packed & 8u);
		bHasColorVertexData = (Packed >> 4u) & 1u;
		bHasWireframeIndices = (Packed >> 5u) & 1u;
	}

	VertexBuffers.StaticMeshVertexBuffer.SerializeMetaData(Ar);
	VertexBuffers.PositionVertexBuffer.SerializeMetaData(Ar);
	VertexBuffers.ColorVertexBuffer.SerializeMetaData(Ar);
	IndexBuffer.SerializeMetaData(Ar);

	if ((bHasReversedIndices && bEnableReversedIndexBuffer) || bHasWireframeIndices)
	{
		if (AdditionalIndexBuffers == nullptr)
		{
			AdditionalIndexBuffers = new FAdditionalStaticMeshIndexBuffers();
		}
	}

	// If the reversed index buffer or wireframe features are disabled, we serialize with dummy buffers.
	FAdditionalStaticMeshIndexBuffers DummyBuffers;
	FAdditionalStaticMeshIndexBuffers* ReversedAdditionalIndexBuffers = bHasReversedIndices && bEnableReversedIndexBuffer ? AdditionalIndexBuffers : &DummyBuffers;
	FAdditionalStaticMeshIndexBuffers* WireframeAdditionalIndexBuffers = bHasWireframeIndices ? AdditionalIndexBuffers : &DummyBuffers;

	ReversedAdditionalIndexBuffers->ReversedIndexBuffer.SerializeMetaData(Ar);
	if (!bHasReversedIndices && AdditionalIndexBuffers)
	{
		// Reversed indices are either stripped during cook or will be stripped on load.
		// In either case, clear CachedNumIndices to show that the buffer will be empty after actual loading
		AdditionalIndexBuffers->ReversedIndexBuffer.Discard();
		AdditionalIndexBuffers->ReversedIndexBuffer.ClearMetaData();
	}
	DepthOnlyIndexBuffer.SerializeMetaData(Ar);
	if (!bHasDepthOnlyIndices)
	{
		DepthOnlyIndexBuffer.Discard();
		DepthOnlyIndexBuffer.ClearMetaData();
	}
	ReversedAdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.SerializeMetaData(Ar);
	if (!bHasReversedDepthOnlyIndices && AdditionalIndexBuffers)
	{
		AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.Discard();
		AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.ClearMetaData();
	}
	WireframeAdditionalIndexBuffers->WireframeIndexBuffer.SerializeMetaData(Ar);
	if (!bHasWireframeIndices && AdditionalIndexBuffers)
	{
		AdditionalIndexBuffers->WireframeIndexBuffer.Discard();
		AdditionalIndexBuffers->WireframeIndexBuffer.ClearMetaData();
	}
	if (Ar.IsLoading() && Ar.CustomVer(FUE5ReleaseStreamObjectVersion::GUID) < FUE5ReleaseStreamObjectVersion::RemovingTessellation)
	{
		FRawStaticIndexBuffer AdjacencyIndexBuffer;
		AdjacencyIndexBuffer.SerializeMetaData(Ar);
	}

	{
		FRayTracingGeometry DummyRayTracingGeometry;
		FRayTracingGeometry* SerializedRayTracingGeometry = RayTracingGeometry != nullptr ? RayTracingGeometry : &DummyRayTracingGeometry;
		Ar << SerializedRayTracingGeometry->RawDataHeader;

		if (Ar.IsLoading() && RayTracing::ShouldForceRuntimeBLAS())
		{
			SerializedRayTracingGeometry->RawDataHeader = FRayTracingGeometryOfflineDataHeader();
		}
	}
}

void FStaticMeshLODResources::ClearAvailabilityInfo()
{
	DepthOnlyNumTriangles = 0;
	bHasDepthOnlyIndices = false;
	bHasReversedIndices = false;
	bHasReversedDepthOnlyIndices = false;
	bHasColorVertexData = false;
	bHasWireframeIndices = false;
	VertexBuffers.StaticMeshVertexBuffer.ClearMetaData();
	VertexBuffers.PositionVertexBuffer.ClearMetaData();
	VertexBuffers.ColorVertexBuffer.ClearMetaData();

	IndexBuffer.ClearMetaData();
	IndexBuffer.ClearMetaData();
	DepthOnlyIndexBuffer.ClearMetaData();

	if (AdditionalIndexBuffers)
	{
		AdditionalIndexBuffers->ReversedIndexBuffer.ClearMetaData();
		AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.ClearMetaData();
		AdditionalIndexBuffers->WireframeIndexBuffer.ClearMetaData();
	}

	delete AdditionalIndexBuffers;
	AdditionalIndexBuffers = nullptr;
}

void FStaticMeshLODResources::Serialize(FArchive& Ar, UObject* Owner, int32 Index, const FStaticMeshLODSerializeParams& Params)
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("FStaticMeshLODResources::Serialize"), STAT_StaticMeshLODResources_Serialize, STATGROUP_LoadTime);

	bool bUsingCookedEditorData = false;
#if WITH_EDITORONLY_DATA
	bUsingCookedEditorData = Owner->GetOutermost()->bIsCookedForEditor;
#endif

	// Actual flags used during serialization
	const uint8 ClassDataStripFlags = Params.ClassDataStripFlags;
	FStripDataFlags StripFlags(Ar, ClassDataStripFlags);

	// Editor-only fields follow the stream's own strip flags: a package saved with editor-only properties kept but editor
	// data stripped (an automatic optional package of a cook) has none, and is loaded unfiltered.
	bool bEditorOnlyFields = false;
#if WITH_EDITORONLY_DATA
	bEditorOnlyFields = !Ar.IsFilterEditorOnly() && !StripFlags.IsEditorDataStripped();
#endif

	SerializeStaticMeshSections(Ar, Sections, bEditorOnlyFields);
	Ar << SourceMeshBounds;
	Ar << MaxDeviation;

#if WITH_EDITORONLY_DATA
	if (bEditorOnlyFields)
	{
		check(Params.EditorData);
		Ar << Params.EditorData->WedgeMap;
	}
#endif // #if WITH_EDITORONLY_DATA

#if WITH_EDITOR
	const bool bIsBelowMinLOD = StripFlags.IsClassDataStripped(CDSF_MinLodData) || Params.bCookBelowMinLOD;
#else
	const bool bIsBelowMinLOD = false;
#endif
	bool bIsLODCookedOut = Params.bIsLODCookedOut;
	Ar << bIsLODCookedOut;

	bool bInlined = bIsLODCookedOut || Params.bInlined;
	Ar << bInlined;
	bBuffersInlined = bInlined;

	if (!StripFlags.IsAudioVisualDataStripped() && !bIsLODCookedOut)
	{
		{
			bool bHasRayTracingGeometry = (RayTracingGeometry != nullptr);

#if WITH_EDITOR
			if (Params.bStripRayTracingGeometry)
			{
				bHasRayTracingGeometry = false; // strip ray tracing geometry
			}
#endif

			Ar << bHasRayTracingGeometry;

			if (bHasRayTracingGeometry && RayTracingGeometry == nullptr)
			{
				checkf(Ar.IsLoading(), TEXT("bHasRayTracingGeometry unexpectedly changed even though we are not loading data."));
				RayTracingGeometry = new FRayTracingGeometry();
			}
		}

		FStaticMeshBuffersSize TmpBuffersSize;
		TArray<uint8> TmpBuff;

		if (bInlined)
		{
			SerializeBuffers(Ar, Params.bAllowCPUAccess, Params.OwnerName, ClassDataStripFlags, TmpBuffersSize);
			Ar << TmpBuffersSize;
			BuffersSize = TmpBuffersSize.CalcBuffersSize();
		}
		else if (FPlatformProperties::RequiresCookedData() || Ar.IsCooking() || bUsingCookedEditorData)
		{
#if WITH_EDITORONLY_DATA
			uint32 BulkDataSize = 0;
#endif

#if WITH_EDITOR
			if (Ar.IsSaving())
			{
#if UE_ENABLE_BULKDATA_PAYLOAD_TAGGING
			FBulkDataMetaDataScope TaggedMetaData(Ar);
			if (TaggedMetaData.IsActive())
			{
				TaggedMetaData.SetCallback([Index](TArray<FBulkDataMetaDataScope::FMetaData>& MetaData)
					{
						MetaData.Emplace(TEXT("LodIdx"), LexToString(Index));
					});
			}
#endif //UE_ENABLE_BULKDATA_PAYLOAD_TAGGING

				const bool bDiscardBulkData = Params.OptionalLODIdx > Params.MaxNumOptionalLODs;

				if (!bDiscardBulkData)
				{
					FMemoryWriter MemWriter(TmpBuff, true);
					MemWriter.SetSavePackageData(Ar.GetSavePackageData());
					MemWriter.SetByteSwapping(Ar.IsByteSwapping());
					SerializeBuffers(MemWriter, Params.bAllowCPUAccess, Params.OwnerName, ClassDataStripFlags, TmpBuffersSize);
				}

				bIsOptionalLOD = bIsBelowMinLOD;
				const uint32 BulkDataFlags = (bDiscardBulkData ? 0 : BULKDATA_Force_NOT_InlinePayload)
					| (bIsOptionalLOD ? BULKDATA_OptionalPayload : 0);
				check(Params.EditorData);
				FByteBulkData& BulkData = Params.EditorData->BulkData;
				const uint32 OldBulkDataFlags = BulkData.GetBulkDataFlags();
				BulkData.ClearBulkDataFlags(0xffffffffu);
				BulkData.SetBulkDataFlags(BulkDataFlags);
				if (TmpBuff.Num() > 0)
				{
					BulkData.Lock(LOCK_READ_WRITE);
					void* BulkDataMem = BulkData.Realloc(TmpBuff.Num());
					FMemory::Memcpy(BulkDataMem, TmpBuff.GetData(), TmpBuff.Num());
					BulkData.Unlock();
				}
				BulkData.Serialize(Ar, Owner, Index);
				BulkData.ClearBulkDataFlags(0xffffffffu);
				BulkData.SetBulkDataFlags(OldBulkDataFlags);
			}
			else
#endif
			{
				StreamingBulkData.Serialize(Ar, Owner, Index, false);
				bIsOptionalLOD = StreamingBulkData.IsOptional();

#if WITH_EDITORONLY_DATA
				BulkDataSize = (uint32)StreamingBulkData.GetBulkDataSize();

				// Streaming CPU data in editor build isn't supported yet because tools and utils need access
				if (bUsingCookedEditorData && BulkDataSize > 0)
				{
					TmpBuff.Empty(BulkDataSize);
					TmpBuff.AddUninitialized(BulkDataSize);
					void* Dest = TmpBuff.GetData();
					StreamingBulkData.GetCopy(&Dest);
				}
#endif
			}

			SerializeAvailabilityInfo(Ar);

			Ar << TmpBuffersSize;
			BuffersSize = TmpBuffersSize.CalcBuffersSize();

			if (Ar.IsLoading() && bIsOptionalLOD)
			{
				ClearAvailabilityInfo();
			}

#if WITH_EDITORONLY_DATA
			if (Ar.IsLoading() && bUsingCookedEditorData && BulkDataSize > 0)
			{
				ClearAvailabilityInfo();
				FMemoryReader MemReader(TmpBuff, true);
				MemReader.SetByteSwapping(Ar.IsByteSwapping());
				SerializeBuffers(MemReader, Params.bAllowCPUAccess, Params.OwnerName, ClassDataStripFlags, TmpBuffersSize);
			}
#endif
		}
	}
}

void FStaticMeshLODResources::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("TexcoordBuffer and TangentBuffer"), VertexBuffers.StaticMeshVertexBuffer.GetResourceSize());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("PositionVertexBuffer"), VertexBuffers.PositionVertexBuffer.GetStride() * VertexBuffers.PositionVertexBuffer.GetNumVertices());
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("ColorVertexBuffer"), VertexBuffers.ColorVertexBuffer.GetStride() * VertexBuffers.ColorVertexBuffer.GetNumVertices());

	const int32 IndexStride = (IndexBuffer.Is32Bit() ? 4 : 2);
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("IndexBuffer"), IndexBuffer.GetNumIndices() * IndexStride);
	CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("DepthOnlyIndexBuffer"), DepthOnlyIndexBuffer.GetNumIndices() * IndexStride);

	if (AdditionalIndexBuffers)
	{
		CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("ReversedDepthOnlyIndexBuffer"), AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.GetNumIndices() * IndexStride);
		CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("ReversedIndexBuffer"), AdditionalIndexBuffers->ReversedIndexBuffer.GetNumIndices() * IndexStride);
		CumulativeResourceSize.AddUnknownMemoryBytes(TEXT("WireframeIndexBuffer"), AdditionalIndexBuffers->WireframeIndexBuffer.GetNumIndices() * IndexStride);
	}

	CumulativeResourceSize.AddUnknownMemoryBytes(Sections.GetAllocatedSize());
}

SIZE_T FStaticMeshLODResources::GetCPUAccessMemoryOverhead() const
{
	int32 NumIndices = IndexBuffer.GetAllowCPUAccess() ? IndexBuffer.GetNumIndices() : 0;
	NumIndices += DepthOnlyIndexBuffer.GetAllowCPUAccess() ? DepthOnlyIndexBuffer.GetNumIndices() : 0;
	if (AdditionalIndexBuffers)
	{
		NumIndices += AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.GetAllowCPUAccess() ? AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.GetNumIndices() : 0;
		NumIndices += AdditionalIndexBuffers->ReversedIndexBuffer.GetAllowCPUAccess() ? AdditionalIndexBuffers->ReversedIndexBuffer.GetNumIndices() : 0;
		NumIndices += AdditionalIndexBuffers->WireframeIndexBuffer.GetAllowCPUAccess() ? AdditionalIndexBuffers->WireframeIndexBuffer.GetNumIndices() : 0;
	}
	return NumIndices * (IndexBuffer.Is32Bit() ? 4 : 2) +
		(VertexBuffers.StaticMeshVertexBuffer.GetAllowCPUAccess() ? VertexBuffers.StaticMeshVertexBuffer.GetResourceSize() : 0) +
		(VertexBuffers.PositionVertexBuffer.GetAllowCPUAccess() ? VertexBuffers.PositionVertexBuffer.GetStride() * VertexBuffers.PositionVertexBuffer.GetNumVertices() : 0) +
		(VertexBuffers.ColorVertexBuffer.GetAllowCPUAccess() ? VertexBuffers.ColorVertexBuffer.GetStride() * VertexBuffers.ColorVertexBuffer.GetNumVertices() : 0);
}

int32 FStaticMeshLODResources::GetNumTriangles() const
{
	int32 NumTriangles = 0;
	for(int32 SectionIndex = 0;SectionIndex < Sections.Num();SectionIndex++)
	{
		NumTriangles += Sections[SectionIndex].NumTriangles;
	}
	return NumTriangles;
}

int32 FStaticMeshLODResources::GetNumVertices() const
{
	return VertexBuffers.StaticMeshVertexBuffer.GetNumVertices();
}

int32 FStaticMeshLODResources::GetNumTexCoords() const
{
	return VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
}

FStaticMeshSectionAreaWeightedTriangleSampler::FStaticMeshSectionAreaWeightedTriangleSampler()
	: Owner(nullptr)
	, SectionIdx(INDEX_NONE)
{
}

void FStaticMeshSectionAreaWeightedTriangleSampler::Init(FStaticMeshLODResources* InOwner, int32 InSectionIdx)
{
	Owner = InOwner;
	SectionIdx = InSectionIdx;
	Initialize();
}

float FStaticMeshSectionAreaWeightedTriangleSampler::GetWeights(TArray<float>& OutWeights)
{
	//If these hit, you're trying to get weights on a sampler that's not been initialized.
	check(Owner);
	check(SectionIdx != INDEX_NONE);
	check(Owner->Sections.IsValidIndex(SectionIdx));
	FIndexArrayView Indicies = Owner->IndexBuffer.GetArrayView();
	FStaticMeshSection& Section = Owner->Sections[SectionIdx];

	int32 First = Section.FirstIndex;
	int32 Last = First + Section.NumTriangles * 3;
	float Total = 0.0f;
	OutWeights.Empty(Indicies.Num() / 3);
	for (int32 i = First; i < Last; i+=3)
	{
		FVector3f V0 = Owner->VertexBuffers.PositionVertexBuffer.VertexPosition(Indicies[i]);
		FVector3f V1 = Owner->VertexBuffers.PositionVertexBuffer.VertexPosition(Indicies[i + 1]);
		FVector3f V2 = Owner->VertexBuffers.PositionVertexBuffer.VertexPosition(Indicies[i + 2]);

		float Area = ((V1 - V0) ^ (V2 - V0)).Size() * 0.5f;
		OutWeights.Add(Area);
		Total += Area;
	}
	return Total;
}

FStaticMeshAreaWeightedSectionSampler::FStaticMeshAreaWeightedSectionSampler()
	: Owner(nullptr)
{
}

void FStaticMeshAreaWeightedSectionSampler::Init(const FStaticMeshLODResources* InOwner)
{
	Owner = InOwner;
	Initialize();
}

float FStaticMeshAreaWeightedSectionSampler::GetWeights(TArray<float>& OutWeights)
{
	float Total = 0.0f;

	if (Owner)
	{
		//If this hits, you're trying to get weights on a sampler that's not been initialized.
		OutWeights.Empty(Owner->Sections.Num());
		for (int32 i = 0; i < Owner->Sections.Num(); ++i)
		{
			float T = Owner->AreaWeightedSectionSamplers[i].GetTotalWeight();
			OutWeights.Add(T);
			Total += T;
		}

		// Release the reference to the LODresource to avoid blocking stream out operations.
		Owner.SafeRelease();
	}

	return Total;
}

FStaticMeshLODResources::FStaticMeshLODResources(bool bAddRef)
	: CardRepresentationData(nullptr)
	, MaxDeviation(0.0f)
	, bHasDepthOnlyIndices(false)
	, bHasReversedIndices(false)
	, bHasReversedDepthOnlyIndices(false)
	, bHasColorVertexData(false)
	, bHasWireframeIndices(false)
	, bBuffersInlined(false)
	, bIsOptionalLOD(false)
	, DepthOnlyNumTriangles(0)
	, BuffersSize(0)
#if STATS
	, StaticMeshIndexMemory(0)
#endif
{
	if (bAddRef)
	{
		AddRef();
	}
}

FStaticMeshLODResources::~FStaticMeshLODResources()
{
	check(GetRefCount() == 0);
	delete DistanceFieldData;
	delete CardRepresentationData;
	delete AdditionalIndexBuffers;
	delete RayTracingGeometry;
}

template <bool bIncrement>
void FStaticMeshLODResources::UpdateIndexMemoryStats()
{
#if STATS
	if (bIncrement)
	{
		StaticMeshIndexMemory = IndexBuffer.GetAllocatedSize();
		StaticMeshIndexMemory += DepthOnlyIndexBuffer.GetAllocatedSize();

		if (AdditionalIndexBuffers)
		{
			StaticMeshIndexMemory += AdditionalIndexBuffers->WireframeIndexBuffer.GetAllocatedSize();
			StaticMeshIndexMemory += AdditionalIndexBuffers->ReversedIndexBuffer.GetAllocatedSize();
			StaticMeshIndexMemory += AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.GetAllocatedSize();
		}

		INC_DWORD_STAT_BY(STAT_StaticMeshIndexMemory, StaticMeshIndexMemory);
	}
	else
	{
		DEC_DWORD_STAT_BY(STAT_StaticMeshIndexMemory, StaticMeshIndexMemory);
	}
#endif
}

template <bool bIncrement>
void FStaticMeshLODResources::UpdateVertexMemoryStats() const
{
#if STATS
	const uint32 StaticMeshVertexMemory =
		VertexBuffers.StaticMeshVertexBuffer.GetResourceSize() +
		VertexBuffers.PositionVertexBuffer.GetStride() * VertexBuffers.PositionVertexBuffer.GetNumVertices();
	const uint32 ResourceVertexColorMemory = VertexBuffers.ColorVertexBuffer.GetStride() * VertexBuffers.ColorVertexBuffer.GetNumVertices();

	if (bIncrement)
	{
		INC_DWORD_STAT_BY(STAT_StaticMeshVertexMemory, StaticMeshVertexMemory);
		INC_DWORD_STAT_BY(STAT_ResourceVertexColorMemory, ResourceVertexColorMemory);
	}
	else
	{
		DEC_DWORD_STAT_BY(STAT_StaticMeshVertexMemory, StaticMeshVertexMemory);
		DEC_DWORD_STAT_BY(STAT_ResourceVertexColorMemory, ResourceVertexColorMemory);
	}
#endif
}

void FStaticMeshLODResources::InitResources(const FStaticMeshLODInitParams& Params)
{
	const FName OwnerName = Params.OwnerName;
	const int32 LODIndex = Params.LODIndex;

	if (bBuffersInlined)
	{
		UpdateIndexMemoryStats<true>();
	}

	BeginInitResource(OwnerName, &IndexBuffer);

	if(bHasWireframeIndices)
	{
		BeginInitResource(OwnerName, &AdditionalIndexBuffers->WireframeIndexBuffer);
	}

	BeginInitResource(OwnerName, &VertexBuffers.StaticMeshVertexBuffer);
	BeginInitResource(OwnerName, &VertexBuffers.PositionVertexBuffer);

	if(bHasColorVertexData)
	{
		BeginInitResource(OwnerName, &VertexBuffers.ColorVertexBuffer);
	}

	if (bHasReversedIndices)
	{
		BeginInitResource(OwnerName, &AdditionalIndexBuffers->ReversedIndexBuffer);
	}

	if (bHasDepthOnlyIndices)
	{
		BeginInitResource(OwnerName, &DepthOnlyIndexBuffer);
	}

	if (bHasReversedDepthOnlyIndices)
	{
		BeginInitResource(OwnerName, &AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer);
	}

	if (Params.bSupportGpuUniformlyDistributedSampling && (AreaWeightedSampler.GetNumEntries() > 0))
	{
		AreaWeightedSectionSamplersBuffer.Init(&AreaWeightedSectionSamplers);
		BeginInitResource(OwnerName, &AreaWeightedSectionSamplersBuffer);
	}

	if (!Params.bSupportRayTracing)
	{
		checkf(RayTracingGeometry == nullptr, TEXT("Unexpected RayTracingGeometry on '%s' LOD:%d (ray tracing support is disabled on this UStaticMesh)."), *OwnerName.ToString(), LODIndex);
	}

#if RHI_RAYTRACING
	if (IsRayTracingAllowed() && RayTracingGeometry != nullptr)
	{
		ENQUEUE_RENDER_COMMAND(InitStaticMeshRayTracingGeometry)(
			[this, LODIndex, bIsStreamableLOD = Params.bIsStreamableLOD, CurrentFirstLODIdx = Params.CurrentFirstLODIdx, GroupHandle = Params.RayTracingGeometryGroupHandle, DebugName = Params.DebugName, OwnerName](FRHICommandListImmediate& RHICmdList)
			{
				check(CurrentFirstLODIdx && GroupHandle);
				const bool bIsResidentLOD = LODIndex >= *CurrentFirstLODIdx;

				{
					FRayTracingGeometryInitializer Initializer;
					SetupRayTracingGeometryInitializer(Initializer, DebugName, OwnerName);

					const FRayTracingGeometry::EStreamingState StreamingState = !bIsResidentLOD ? FRayTracingGeometry::EStreamingState::StreamedOut
						: bIsStreamableLOD ? FRayTracingGeometry::EStreamingState::StreamedIn
						: FRayTracingGeometry::EStreamingState::NotStreamable;

					RayTracingGeometry->SetInitializer(Initializer, StreamingState);
				}

				RayTracingGeometry->GroupHandle = *GroupHandle;
				RayTracingGeometry->LODIndex = LODIndex;

				RayTracingGeometry->InitResource(RHICmdList);
			}
		);
	}
#endif // RHI_RAYTRACING

#if STATS
	ENQUEUE_RENDER_COMMAND(UpdateMemoryStats)(
		[this](FRHICommandListImmediate&)
	{
		if (bBuffersInlined)
		{
			UpdateVertexMemoryStats<true>();
		}
	});
#endif

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	ENQUEUE_RENDER_COMMAND(NameRHIResources)(
		[this, DebugName = Params.DebugName](FRHICommandListImmediate& RHICmdList)
	{
		TStringBuilder<512> StringBuilder;
		auto SetDebugName = [&RHICmdList, &StringBuilder, DebugName](FRHIBuffer* RHIBuffer, const TCHAR* Extension)
		{
			if (RHIBuffer)
			{
				StringBuilder.Reset();
				DebugName.ToString(StringBuilder);
				StringBuilder.Append(Extension);
				RHICmdList.BindDebugLabelName(RHIBuffer, StringBuilder.ToString());
			}
		};
		SetDebugName(IndexBuffer.IndexBufferRHI, TEXT("_IB"));
		SetDebugName(VertexBuffers.PositionVertexBuffer.VertexBufferRHI, TEXT("_VB"));
		SetDebugName(VertexBuffers.StaticMeshVertexBuffer.TexCoordVertexBuffer.VertexBufferRHI, TEXT("_TC"));
		SetDebugName(VertexBuffers.StaticMeshVertexBuffer.TangentsVertexBuffer.VertexBufferRHI, TEXT("_TB"));
		SetDebugName(VertexBuffers.ColorVertexBuffer.VertexBufferRHI, TEXT("_CB"));

		SetDebugName(DepthOnlyIndexBuffer.IndexBufferRHI, TEXT("_IB_DepthOnly"));
		if (AdditionalIndexBuffers)
		{
			SetDebugName(AdditionalIndexBuffers->WireframeIndexBuffer.IndexBufferRHI, TEXT("_IB_WireFrame"));
			SetDebugName(AdditionalIndexBuffers->ReversedIndexBuffer.IndexBufferRHI, TEXT("_IB_Reversed"));
			SetDebugName(AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.IndexBufferRHI, TEXT("_IB_DepthOnly_Reversed"));
		}
		SetDebugName(AreaWeightedSectionSamplersBuffer.GetBufferRHI(), TEXT("_AreaWeightSectionSamplers"));
	});
#endif // !(UE_BUILD_SHIPPING || UE_BUILD_TEST)

}

#if RHI_RAYTRACING
void FStaticMeshLODResources::SetupRayTracingGeometryInitializer(FRayTracingGeometryInitializer& Initializer, const FDebugName& DebugName, const FName& OwnerName) const
{
	Initializer.DebugName = DebugName;
	Initializer.OwnerName = OwnerName;
	Initializer.IndexBuffer = IndexBuffer.IndexBufferRHI;
	Initializer.IndexBufferStride = IndexBuffer.Is32Bit() ? 4 : 2;
	Initializer.TotalPrimitiveCount = 0; // This is calculated below based on static mesh section data
	Initializer.GeometryType = RTGT_Triangles;
	Initializer.bFastBuild = false;

	TArray<FRayTracingGeometrySegment> GeometrySections;
	GeometrySections.Reserve(Sections.Num());
	for (const FStaticMeshSection& Section : Sections)
	{
		FRayTracingGeometrySegment Segment;
		Segment.VertexBuffer = VertexBuffers.PositionVertexBuffer.VertexBufferRHI;
		Segment.VertexBufferElementType = VET_Float3;
		Segment.VertexBufferStride = VertexBuffers.PositionVertexBuffer.GetStride();
		Segment.VertexBufferOffset = 0;
		Segment.MaxVertices = VertexBuffers.PositionVertexBuffer.GetNumVertices();
		Segment.FirstPrimitive = Section.FirstIndex / 3;
		Segment.NumPrimitives = Section.NumTriangles;
		Segment.bEnabled = Section.bVisibleInRayTracing;
		Segment.bForceOpaque = Section.bForceOpaque;
		GeometrySections.Add(Segment);
		Initializer.TotalPrimitiveCount += Section.NumTriangles;
	}
	Initializer.Segments = GeometrySections;
}
#endif // RHI_RAYTRACING

void FStaticMeshLODResources::ReleaseResources()
{
	UpdateVertexMemoryStats<false>();
	UpdateIndexMemoryStats<false>();

	// Release the vertex and index buffers.



	BeginReleaseResource(&IndexBuffer);

	BeginReleaseResource(&VertexBuffers.StaticMeshVertexBuffer);
	BeginReleaseResource(&VertexBuffers.PositionVertexBuffer);
	BeginReleaseResource(&VertexBuffers.ColorVertexBuffer);
	BeginReleaseResource(&DepthOnlyIndexBuffer);
	BeginReleaseResource(&AreaWeightedSectionSamplersBuffer);

	if (AdditionalIndexBuffers)
	{
		// These may not be initialized at this time, but it is safe to release it anyway.
		// The bInitialized flag will be safely checked in the render thread.
		// This avoids a race condition regarding releasing this resource.
		BeginReleaseResource(&AdditionalIndexBuffers->ReversedIndexBuffer);
		BeginReleaseResource(&AdditionalIndexBuffers->WireframeIndexBuffer);
		BeginReleaseResource(&AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer);
	}

#if RHI_RAYTRACING
	if (RayTracingGeometry)
	{
		BeginReleaseResource(RayTracingGeometry);
	}
#endif // RHI_RAYTRACING
}

void FStaticMeshLODResources::IncrementMemoryStats()
{
	UpdateIndexMemoryStats<true>();
	UpdateVertexMemoryStats<true>();
}

void FStaticMeshLODResources::DecrementMemoryStats()
{
	UpdateVertexMemoryStats<false>();
	UpdateIndexMemoryStats<false>();
}

void FStaticMeshLODResources::DiscardCPUData()
{
	VertexBuffers.StaticMeshVertexBuffer.CleanUp();
	VertexBuffers.PositionVertexBuffer.CleanUp();
	VertexBuffers.ColorVertexBuffer.CleanUp();
	IndexBuffer.Discard();
	DepthOnlyIndexBuffer.Discard();

	if (AdditionalIndexBuffers)
	{
		AdditionalIndexBuffers->ReversedIndexBuffer.Discard();
		AdditionalIndexBuffers->ReversedDepthOnlyIndexBuffer.Discard();
		AdditionalIndexBuffers->WireframeIndexBuffer.Discard();
	}

#if RHI_RAYTRACING
	if (RayTracingGeometry != nullptr)
	{
		RayTracingGeometry->RawData.Discard();
	}
#endif
}
