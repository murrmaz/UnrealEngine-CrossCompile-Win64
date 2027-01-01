// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshRenderData.h"

#include "MeshUVChannelInfo.h"
#include "RayTracingGeometryManagerInterface.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/RenderCommandPipes.h"
#include "RenderingThread.h"
#include "SkeletalMeshLegacyCustomVersions.h"
#include "Templates/Function.h"
#include "UObject/Package.h"

#if WITH_EDITOR

void FSkeletalMeshRenderData::SyncUVChannelData(TArray<FMeshUVChannelInfo>&& InUVChannelDataPerMaterial)
{
	// SyncUVChannelData can be called from any thread during async skeletal mesh compilation.
	// There is currently multiple race conditions in ENQUEUE_RENDER_COMMAND making it unsafe to be called from
	// any other thread than rendering or game because of the render thread suspension mecanism.
	// We sidestep the issue here by avoiding a call to ENQUEUE_RENDER_COMMAND if the resource has not been initialized and is still unknown
	// to the render thread.
	if (bInitialized)
	{
		ENQUEUE_RENDER_COMMAND(SyncUVChannelData)(UE::RenderCommandPipe::SkeletalMesh, [this, UpdateData = MoveTemp(InUVChannelDataPerMaterial)]() mutable
		{
			Swap(UVChannelDataPerMaterial, UpdateData);
		});
	}
	else
	{
		UVChannelDataPerMaterial = MoveTemp(InUVChannelDataPerMaterial);
	}
}

#endif // WITH_EDITOR

FSkeletalMeshRenderData::FSkeletalMeshRenderData()
	: bReadyForStreaming(false)
	, NumInlinedLODs(0)
	, NumNonOptionalLODs(0)
	, CurrentFirstLODIdx(0)
	, PendingFirstLODIdx(0)
	, LODBiasModifier(0)
	, bSupportRayTracing(true)
	, bInitialized(false)
{
	ClearNaniteResources(NaniteResourcesPtr);
}

FSkeletalMeshRenderData::~FSkeletalMeshRenderData()
{
	FRenderResourceNameScope FatalScope(OwnerName);

	FSkeletalMeshLODRenderData** LODRenderDataArray = LODRenderData.GetData();
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		LODRenderDataArray[LODIndex]->Release();
		// Prevent the array from calling the destructor to handle correctly the refcount.
		// For compatibility reason, LODRenderDataArray is using ptr directly instead of TRefCountPtr.
		LODRenderDataArray[LODIndex] = nullptr;
	}
	LODRenderData.Empty();
}

int32 FSkeletalMeshRenderData::GetNumNonStreamingLODs() const
{
	int LODCount = 0;
	for (int32 Idx = LODRenderData.Num() - 1; Idx >= 0; --Idx)
	{
		if (LODRenderData[Idx].bStreamedDataInlined)
		{
			++LODCount;
		}
		else
		{
			break;
		}
	}

	if (LODCount == 0 && LODRenderData.Num())
	{
		return 1;
	}
	else
	{
		return LODCount;
	}
}

int32 FSkeletalMeshRenderData::GetNumNonOptionalLODs() const
{
	int LODCount = 0;
	for (int32 Idx = LODRenderData.Num() - 1; Idx >= 0; --Idx)
	{
		// Make sure GetNumNonOptionalLODs() is bigger than GetNumNonStreamingLODs().
		if (LODRenderData[Idx].bStreamedDataInlined || !LODRenderData[Idx].bIsLODOptional)
		{
			++LODCount;
		}
		else
		{
			break;
		}
	}

	if (LODCount == 0 && LODRenderData.Num())
	{
		return 1;
	}
	else
	{
		return LODCount;
	}
}

void FSkeletalMeshRenderData::Serialize(
	FArchive& Ar,
	UObject* Owner,
	const FSkeletalMeshRenderDataSerializeParams& Params,
	TFunctionRef<FSkeletalMeshLODSerializeParams(int32 LODIndex)> GetLODParams,
	TFunctionRef<void(int32 LODIndex, FSkinWeightProfilesData& SkinWeightProfilesData)> OnSkinWeightProfilesLoaded)
{
	DECLARE_SCOPE_CYCLE_COUNTER(TEXT("FSkeletalMeshRenderData::Serialize"), STAT_SkeletalMeshRenderData_Serialize, STATGROUP_LoadTime);
	Ar.UsingCustomVersion(FSkeletalMeshCustomVersion::GUID);

#if PLATFORM_DESKTOP
	if (Ar.IsFilterEditorOnly() && Params.bSerializeMobileMinLOD)
	{
		int32 MobileMinLODBias = Params.MobileMinLODBias;
		Ar << MobileMinLODBias;

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
		if (Ar.IsLoading())
#else
		if (Ar.IsLoading() && GMaxRHIFeatureLevel == ERHIFeatureLevel::ES3_1)
#endif
		{
			LODBiasModifier = MobileMinLODBias;
		}
	}
#endif // PLATFORM_DESKTOP

	// Writes the format of a serialized TIndirectArray, which can't pass on the LODs' parameters.
	LODRenderData.CountBytes(Ar);
	int32 NumLODs = LODRenderData.Num();
	Ar << NumLODs;
	if (Ar.IsLoading())
	{
		LODRenderData.Empty(NumLODs);
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			LODRenderData.Add(new FSkeletalMeshLODRenderData);
		}
	}
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		LODRenderData[LODIndex].Serialize(Ar, Owner, LODIndex, GetLODParams(LODIndex),
			[&OnSkinWeightProfilesLoaded, LODIndex](FSkinWeightProfilesData& SkinWeightProfilesData)
			{
				OnSkinWeightProfilesLoaded(LODIndex, SkinWeightProfilesData);
			});
	}

	if (Ar.IsLoading())
	{
		InitUnifiedBoneMapFromLODs();
	}

	check(NaniteResourcesPtr.IsValid());
	Nanite::SerializeResources(Ar, *NaniteResourcesPtr, Owner, false /* bCooked */);

#if WITH_EDITOR
	if (Ar.IsSaving())
	{
		NumInlinedLODs = GetNumNonStreamingLODs();
		NumNonOptionalLODs = GetNumNonOptionalLODs();
	}
#endif
	Ar << NumInlinedLODs << NumNonOptionalLODs;
#if WITH_EDITOR
	//Recompute on load because previously we were storing NumOptionalLODs, which is less convenient because it includes first LODs (and can be stripped by MinMip).
	if (Ar.IsLoading())
	{
		NumInlinedLODs = GetNumNonStreamingLODs();
		NumNonOptionalLODs = GetNumNonOptionalLODs();
	}
#endif
	ensure(LODRenderData.Num() >= NumInlinedLODs);

#if WITH_EDITORONLY_DATA
	const bool bUsingCookedEditorData = Owner->GetOutermost()->bIsCookedForEditor;
	if (bUsingCookedEditorData && Ar.IsLoading())
	{
		CurrentFirstLODIdx = Params.MinLODIndex;
	}
	else
#endif
	{
		CurrentFirstLODIdx = LODRenderData.Num() - NumInlinedLODs;
	}

	PendingFirstLODIdx = CurrentFirstLODIdx;

	bSupportRayTracing = Params.bSupportRayTracing;
}

void FSkeletalMeshRenderData::InitLODResources(bool bNeedsVertexColors, FName DebugName, TFunctionRef<FName(int32 LODIndex)> GetLODOwnerName)
{
	if (!bInitialized)
	{
#if RHI_RAYTRACING
		if (IsRayTracingAllowed())
		{
			ENQUEUE_RENDER_COMMAND(SkeletalMeshInitRayTracingGeometryGroup)(UE::RenderCommandPipe::SkeletalMesh,
				[this, NumLODs = LODRenderData.Num()]
				{
					check(RayTracingGeometryGroupHandle.IsNull());
					RayTracingGeometryGroupHandle = GRayTracingGeometryManager->RegisterRayTracingGeometryGroup(NumLODs, CurrentFirstLODIdx);
				});
		}
#endif

		// initialize resources for each lod
		for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); LODIndex++)
		{
			FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];

			if(RenderData.GetNumVertices() > 0)
			{
				RenderData.InitResources(bNeedsVertexColors, LODIndex, GetLODOwnerName(LODIndex), DebugName);
			}
		}

		ENQUEUE_RENDER_COMMAND(CmdSetSkeletalMeshReadyForStreaming)(UE::RenderCommandPipe::SkeletalMesh,
			[this]
		{
			bReadyForStreaming = true;
		});

		bInitialized = true;
	}
}

void FSkeletalMeshRenderData::ReleaseLODResources()
{
	if (bInitialized)
	{
		// release resources for each lod
		for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); LODIndex++)
		{
			LODRenderData[LODIndex].ReleaseResources();
		}

#if RHI_RAYTRACING
		if (IsRayTracingAllowed())
		{
			ENQUEUE_RENDER_COMMAND(SkeletalMeshReleaseRayTracingGeometryGroup)(UE::RenderCommandPipe::SkeletalMesh,
				[this]
				{
					GRayTracingGeometryManager->ReleaseRayTracingGeometryGroup(RayTracingGeometryGroupHandle);
					RayTracingGeometryGroupHandle = {};
				});
		}
#endif

		bInitialized = false;
	}
}

void FSkeletalMeshRenderData::InitStaticRayTracingGeometry(int32 LODIndex)
{
#if RHI_RAYTRACING
	FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];

	FPositionVertexBuffer* PositionVertexBufferPtr = &LODData.StaticVertexBuffers.PositionVertexBuffer;
	FRawStaticIndexBuffer16or32Interface* IndexBufferPtr = LODData.MultiSizeIndexContainer.GetIndexBuffer();
	const uint32 IndexBufferStride = LODData.MultiSizeIndexContainer.GetDataTypeSize();

	uint32 TrianglesCount = 0;
	for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); SectionIndex++)
	{
		const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
		TrianglesCount += Section.NumTriangles;
	}

	TArray<FSkelMeshRenderSection>* RenderSections = &LODData.RenderSections;
	ENQUEUE_RENDER_COMMAND(InitSkeletalRenderStaticRayTracingGeometry)(UE::RenderCommandPipe::SkeletalMesh,
		[PositionVertexBufferPtr, IndexBufferPtr, IndexBufferStride, TrianglesCount, RenderSections,
		LODIndex = LODIndex,
		SkelMeshRenderData = this,
		&RayTracingGeometry = LODData.StaticRayTracingGeometry,
		&SourceRayTracingGeometry = LODData.SourceRayTracingGeometry,
		&NumReferencingStaticSkeletalMeshObjects_RenderThread = LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread](FRHICommandList& RHICmdList)
		{
			// Parallel end of frame updates record into separate command lists, so a 1->0 release may run before this.
			if (NumReferencingStaticSkeletalMeshObjects_RenderThread != 0)
			{
				++NumReferencingStaticSkeletalMeshObjects_RenderThread;
				return;
			}

			FRayTracingGeometryInitializer Initializer;
			Initializer.IndexBuffer = IndexBufferPtr->IndexBufferRHI;
			Initializer.IndexBufferStride = IndexBufferStride;
			Initializer.TotalPrimitiveCount = TrianglesCount;
			Initializer.GeometryType = RTGT_Triangles;
			Initializer.bFastBuild = false;

			TArray<FRayTracingGeometrySegment> GeometrySections;
			GeometrySections.Reserve(RenderSections->Num());

			for (const FSkelMeshRenderSection& Section : *RenderSections)
			{
				FRayTracingGeometrySegment Segment;
				Segment.VertexBuffer = PositionVertexBufferPtr->VertexBufferRHI;
				Segment.VertexBufferElementType = VET_Float3;
				Segment.VertexBufferOffset = 0;
				Segment.VertexBufferStride = PositionVertexBufferPtr->GetStride();
				Segment.MaxVertices = PositionVertexBufferPtr->GetNumVertices();
				Segment.FirstPrimitive = Section.BaseIndex / 3;
				Segment.NumPrimitives = Section.NumTriangles;
				Segment.bEnabled = !Section.bDisabled && Section.bVisibleInRayTracing;
				GeometrySections.Add(Segment);
			}
			Initializer.Segments = GeometrySections;

			const bool bIsStreamableLOD = LODIndex < SkelMeshRenderData->LODRenderData.Num() - SkelMeshRenderData->NumInlinedLODs;
			const bool bIsResidentLOD = LODIndex >= SkelMeshRenderData->CurrentFirstLODIdx; // According to GetMeshElementsConditionallySelectable(), non-resident LODs should just be skipped

			const FRayTracingGeometry::EStreamingState StreamingState = !bIsResidentLOD ? FRayTracingGeometry::EStreamingState::StreamedOut
				: bIsStreamableLOD ? FRayTracingGeometry::EStreamingState::StreamedIn
				: FRayTracingGeometry::EStreamingState::NotStreamable;

			Initializer.SourceGeometry = SourceRayTracingGeometry.GetRHI();

			RayTracingGeometry.GroupHandle = SkelMeshRenderData->RayTracingGeometryGroupHandle;
			RayTracingGeometry.LODIndex = LODIndex;

			static const FName StaticRayTracingGeometryName("FSkeletalMeshLODRenderData.StaticRayTracingGeometry");
			static int32 DebugNumber = 0;
			Initializer.DebugName = FDebugName(StaticRayTracingGeometryName, DebugNumber++);
			Initializer.OwnerName = SkelMeshRenderData->OwnerName;

			RayTracingGeometry.SetInitializer(Initializer, StreamingState);

			RayTracingGeometry.SetResourceName(StaticRayTracingGeometryName);
			RayTracingGeometry.SetOwnerName(SkelMeshRenderData->OwnerName);

			RayTracingGeometry.InitResource(RHICmdList);
			++NumReferencingStaticSkeletalMeshObjects_RenderThread;
		}
	);
#endif // RHI_RAYTRACING
}

void FSkeletalMeshRenderData::ReleaseStaticRayTracingGeometry(int32 LODIndex)
{
#if RHI_RAYTRACING
	FSkeletalMeshLODRenderData& LODData = LODRenderData[LODIndex];

	ENQUEUE_RENDER_COMMAND(ReleaseSkeletalRenderStaticRayTracingGeometry)(UE::RenderCommandPipe::SkeletalMesh,
		[&RayTracingGeometry = LODData.StaticRayTracingGeometry,
		&NumReferencingStaticSkeletalMeshObjects_RenderThread = LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread]
		{
			--NumReferencingStaticSkeletalMeshObjects_RenderThread;
			if (NumReferencingStaticSkeletalMeshObjects_RenderThread == 0)
			{
				RayTracingGeometry.ReleaseResource();
			}
		});
#endif // RHI_RAYTRACING
}

uint32 FSkeletalMeshRenderData::GetNumBoneInfluences(int32 MinLODIndex) const
{
	uint32 NumBoneInfluences = 0;
	for (int32 LODIndex = MinLODIndex; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& Data = LODRenderData[LODIndex];
		NumBoneInfluences = FMath::Max(NumBoneInfluences, Data.GetVertexBufferMaxBoneInfluences());
	}

	return NumBoneInfluences;
}

uint32 FSkeletalMeshRenderData::GetNumBoneInfluences() const
{
	return GetNumBoneInfluences(0);
}

void FSkeletalMeshRenderData::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];
		RenderData.GetResourceSizeEx(CumulativeResourceSize);
	}

	GetNaniteResourcesSizeEx(NaniteResourcesPtr, CumulativeResourceSize);
}

SIZE_T FSkeletalMeshRenderData::GetCPUAccessMemoryOverhead() const
{
	SIZE_T Result = 0;
	for (int32 LODIndex = 0; LODIndex < LODRenderData.Num(); ++LODIndex)
	{
		const FSkeletalMeshLODRenderData& RenderData = LODRenderData[LODIndex];
		Result += RenderData.GetCPUAccessMemoryOverhead();
	}
	return Result;
}

bool FSkeletalMeshRenderData::AnyRenderSectionCastsShadows(int32 MinLODIdx) const
{
	for (int32 LODIndex = MinLODIdx; LODIndex < LODRenderData.Num(); LODIndex++)
	{
		for (const FSkelMeshRenderSection& RenderSection : LODRenderData[LODIndex].RenderSections)
		{
			if (RenderSection.bCastShadow)
			{
				return true;
			}
		}
	}

	return false;
}

int32 FSkeletalMeshRenderData::GetFirstValidLODIdx(int32 MinIdx) const
{
	const int32 LODCount = LODRenderData.Num();
	if (LODCount == 0)
	{
		return INDEX_NONE;
	}

	int32 LODIndex = FMath::Clamp<int32>(MinIdx, 0, LODCount - 1);
	while (LODIndex < LODCount && !LODRenderData[LODIndex].GetNumVertices())
	{
		++LODIndex;
	}
	return (LODIndex < LODCount) ? LODIndex : INDEX_NONE;
}

int32 FSkeletalMeshRenderData::GetLastValidLODIdx() const
{
	for (int32 LODIndex = LODRenderData.Num() - 1; LODIndex >= 0; --LODIndex)
	{
		if (LODRenderData[LODIndex].GetNumVertices() > 0)
		{
			return LODIndex;
		}
	}

	return INDEX_NONE;
}

bool FSkeletalMeshRenderData::HasValidNaniteData() const
{
	return NaniteResourcesPtr->PageStreamingStates.Num() > 0;
}

bool FSkeletalMeshRenderData::IsLODDataReady() const
{
	bool bIsReady = true;
	for (const FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		bIsReady = bIsReady && LODData.IsDataReady();
	}

	return bIsReady;
}

void FSkeletalMeshRenderData::InitUnifiedBoneMapFromLODs()
{
	FSkelMeshBoneMap SharedBoneMap;
	bool bAllShared = true;

	for (const FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
		{
			if (!Section.bUnifiedBoneMap || Section.BoneMap.IsEmpty())
			{
				UnifiedBoneMap.Reset();
				return;
			}

			if (SharedBoneMap.IsEmpty())
			{
				SharedBoneMap = Section.BoneMap;
			}
			else if (!Section.BoneMap.IsSharedWith(SharedBoneMap))
			{
				bAllShared = false;
				if (Section.BoneMap != SharedBoneMap)
				{
					UnifiedBoneMap.Reset();
					return;
				}
			}
		}
	}

	UnifiedBoneMap = SharedBoneMap;
	if (!UnifiedBoneMap.IsEmpty() && !bAllShared)
	{
		for (FSkeletalMeshLODRenderData& LODData : LODRenderData)
		{
			for (FSkelMeshRenderSection& Section : LODData.RenderSections)
			{
				Section.BoneMap = UnifiedBoneMap;
			}
		}
	}
}

void FSkeletalMeshRenderData::RemapBoneMaps(TFunctionRef<FBoneIndexType(FBoneIndexType)> RemapFunc)
{
	FSkelMeshBoneMap RemappedUnifiedBoneMap;
	if (!UnifiedBoneMap.IsEmpty())
	{
		TArray<FBoneIndexType> RemappedBones;
		RemappedBones.SetNumUninitialized(UnifiedBoneMap.Num());
		for (int32 Index = 0; Index < UnifiedBoneMap.Num(); ++Index)
		{
			RemappedBones[Index] = RemapFunc(UnifiedBoneMap[Index]);
		}

		RemappedUnifiedBoneMap = FSkelMeshBoneMap(MoveTemp(RemappedBones));
	}

	for (FSkeletalMeshLODRenderData& LODData : LODRenderData)
	{
		for (FSkelMeshRenderSection& Section : LODData.RenderSections)
		{
			if (Section.BoneMap.IsSharedWith(UnifiedBoneMap))
			{
				Section.BoneMap = RemappedUnifiedBoneMap;
			}
			else
			{
				TArray<FBoneIndexType> RemappedSectionBones;
				RemappedSectionBones.SetNumUninitialized(Section.BoneMap.Num());
				for (int32 Index = 0; Index < Section.BoneMap.Num(); ++Index)
				{
					RemappedSectionBones[Index] = RemapFunc(Section.BoneMap[Index]);
				}

				Section.BoneMap = FSkelMeshBoneMap(MoveTemp(RemappedSectionBones));
			}
		}
	}

	UnifiedBoneMap = MoveTemp(RemappedUnifiedBoneMap);
}
