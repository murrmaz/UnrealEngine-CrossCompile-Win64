// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"

#include "Engine/StaticMesh.h"
#include "Logging/StructuredLog.h"
#include "ProfilingDebugging/CookStats.h"
#include "ProfilingDebugging/IoStoreTrace.h"
#include "Rendering/NaniteResourceData.h"
#include "RenderUtils.h"
#include "Serialization/LargeMemoryWriter.h"
#include "Serialization/MemoryReader.h"
#include "StaticMeshDescription.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshRenderData.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataRequestOwner.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/StaticMeshSourceData.h"
#include "Interfaces/ITargetPlatform.h"
#include "NaniteHelper.h"
#include "Serialization/CompactBinary.h"
#include "StaticMeshBuild/IStaticMeshBuildHost.h"
#include "StaticMeshBuildGlobals.h"
#include "StaticMeshBuildParameters.h"
#include "StaticMeshDescriptionCache.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODCache.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteCacheIds.h"
#include "StaticMeshRenderDataBuildData.h"
#include "StaticMeshRenderSceneResources.h"
#include "Streaming/UVChannelDensity.h"
#endif // WITH_EDITOR

#if WITH_EDITOR

/** Computes the UV densities and weights of every section of the render data's LODs, from the source mesh where the Nanite settings ask for it. */
static void ComputeUVDensities(FStaticMeshRenderData& RenderData, UStaticMesh* Mesh)
{
#if WITH_EDITORONLY_DATA
	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
	{
		FStaticMeshLODResources& LODModel = RenderData.LODResources[LODIndex];
		const int32 NumTexCoords = FMath::Min<int32>(LODModel.GetNumTexCoords(), MAX_STATIC_TEXCOORDS);

		for (FStaticMeshSection& SectionInfo : LODModel.Sections)
		{
			FMemory::Memzero(SectionInfo.UVDensities);
			FMemory::Memzero(SectionInfo.Weights);

			bool bComputedFromSourceModel = false;
			if (LODIndex == 0 && UE::MeshBuild::FNaniteBuildSettings::ShouldUseSourceMeshForUVDensity(Mesh->GetNaniteSettings()))
			{
				if (FMeshDescription* MeshDescription = EditorData.GetMeshDescription(0))
				{
					const TArray<FStaticMaterial>& MeshMaterials = Mesh->GetStaticMaterials();
					if (MeshMaterials.IsValidIndex(SectionInfo.MaterialIndex))
					{
						const FName MaterialSlotName = MeshMaterials[SectionInfo.MaterialIndex].ImportedMaterialSlotName;
						FUVDensityAccumulatorSourceMesh Accumulator(*MeshDescription);
						bComputedFromSourceModel |= Accumulator.AccumulateDensitiesForMaterial(
							MaterialSlotName,
							MakeArrayView(SectionInfo.UVDensities, UE_ARRAY_COUNT(SectionInfo.UVDensities)),
							MakeArrayView(SectionInfo.Weights, UE_ARRAY_COUNT(SectionInfo.Weights)));
					}
				}

				if (Mesh->IsNaniteAssembly())
				{
					check(Mesh->HasCachedNaniteAssemblyReferences());
					const TArray<FNaniteAssemblyPart>& AssemblyParts = Mesh->GetNaniteSettings().NaniteAssemblyData.Parts;
					for (int32 PartIndex = 0; PartIndex < AssemblyParts.Num(); ++PartIndex)
					{
						UStaticMesh* PartMesh = Mesh->GetCachedNaniteAssemblyReferences()[PartIndex];
						if (PartMesh == nullptr)
						{
							continue;
						}

						FMeshDescription* MeshDescription = PartMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
						if (MeshDescription == nullptr)
						{
							continue;
						}

						const TArray<FStaticMaterial>& PartMaterials = PartMesh->GetStaticMaterials();
						const TArray<int32>& MaterialRemap = AssemblyParts[PartIndex].MaterialRemap;
						TArray<int32, TInlineAllocator<4>> PartMaterialIndices;
						if (MaterialRemap.Num() > 0)
						{
							for (int32 i = 0, N = FMath::Min(PartMaterials.Num(), MaterialRemap.Num()); i < N; ++i)
							{
								if (MaterialRemap[i] == SectionInfo.MaterialIndex)
								{
									PartMaterialIndices.Add(i);
								}
							}
						}
						else if (PartMaterials.IsValidIndex(SectionInfo.MaterialIndex))
						{
							PartMaterialIndices.Add(SectionInfo.MaterialIndex);
						}

						if (PartMaterialIndices.Num() == 0)
						{
							continue;
						}

						TArray<float> InstanceScales;
						for (const FNaniteAssemblyNode& Node : Mesh->GetNaniteSettings().NaniteAssemblyData.Nodes)
						{
							if (Node.PartIndex == PartIndex)
							{
								InstanceScales.Add(Node.Transform.GetScale3D().GetMax());
							}
						}

						if (InstanceScales.Num() == 0)
						{
							continue;
						}

						FUVDensityAccumulatorSourceMesh Accumulator(*MeshDescription, MoveTemp(InstanceScales));
						for (int32 MaterialIndexInPart : PartMaterialIndices)
						{
							if (PartMaterials.IsValidIndex(MaterialIndexInPart))
							{
								const FName MaterialSlotName = PartMaterials[MaterialIndexInPart].ImportedMaterialSlotName;
								bComputedFromSourceModel |= Accumulator.AccumulateDensitiesForMaterial(
									MaterialSlotName,
									MakeArrayView(SectionInfo.UVDensities, UE_ARRAY_COUNT(SectionInfo.UVDensities)),
									MakeArrayView(SectionInfo.Weights, UE_ARRAY_COUNT(SectionInfo.Weights)));
							}
						}
					}
				}
			}

			if (!bComputedFromSourceModel)
			{
				FUVDensityAccumulator UVDensityAccs[MAX_STATIC_TEXCOORDS];
				for (int32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
				{
					UVDensityAccs[UVIndex].Reserve(SectionInfo.NumTriangles);
				}

				FIndexArrayView IndexBuffer = LODModel.IndexBuffer.GetArrayView();

				for (uint32 TriangleIndex = 0; TriangleIndex < SectionInfo.NumTriangles; ++TriangleIndex)
				{
					const int32 Index0 = IndexBuffer[SectionInfo.FirstIndex + TriangleIndex * 3 + 0];
					const int32 Index1 = IndexBuffer[SectionInfo.FirstIndex + TriangleIndex * 3 + 1];
					const int32 Index2 = IndexBuffer[SectionInfo.FirstIndex + TriangleIndex * 3 + 2];

					const float Area = FUVDensityAccumulator::GetTriangleArea(
						LODModel.VertexBuffers.PositionVertexBuffer.VertexPosition(Index0),
						LODModel.VertexBuffers.PositionVertexBuffer.VertexPosition(Index1),
						LODModel.VertexBuffers.PositionVertexBuffer.VertexPosition(Index2));

					if (Area > UE_SMALL_NUMBER)
					{
						for (int32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
						{
							const float UVArea = FUVDensityAccumulator::GetUVChannelArea(
								LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(Index0, UVIndex),
								LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(Index1, UVIndex),
								LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(Index2, UVIndex));

							UVDensityAccs[UVIndex].PushTriangle(Area, UVArea);
						}
					}
				}

				for (int32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
				{
					UVDensityAccs[UVIndex].AccumulateDensity(SectionInfo.UVDensities[UVIndex], SectionInfo.Weights[UVIndex]);
				}
			}

			// Normalize the densities
			for (int32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
			{
				if (SectionInfo.Weights[UVIndex] > UE_SMALL_NUMBER)
				{
					SectionInfo.UVDensities[UVIndex] /= SectionInfo.Weights[UVIndex];
				}
			}
		}
	}
#endif // WITH_EDITORONLY_DATA
}

UE_TRACE_EVENT_BEGIN(Cpu, StaticMeshCache, NoSync)
UE_TRACE_EVENT_FIELD(UE::Trace::WideString, KeySuffix)
UE_TRACE_EVENT_END()

/** Commits the section info maps a render data build produced back onto the mesh. */
static void ApplyBuildOutputs(UStaticMesh& Mesh, const FStaticMeshBuildOutputs& BuildOutputs)
{
	if (BuildOutputs.bSectionInfoMapModified)
	{
		// The build's working maps are seeded from the live maps and only gain entries, so merging
		// them in commits the section info the build produced for generated/reduced LODs.
		Mesh.GetSectionInfoMap().CopyFrom(BuildOutputs.SectionInfoMap);
		Mesh.GetOriginalSectionInfoMap().CopyFrom(BuildOutputs.OriginalSectionInfoMap);
	}
}

bool UE::StaticMesh::Private::CacheRenderDataBuild(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings)
{
	UE_LOG_CONTEXT("StaticMesh", FSoftObjectPath(Owner));
	if (Owner->IsLoadedFromCookedPackage())
	{
		// Don't cache for cooked packages
		return false;
	}

	if (Owner->IsNaniteAssembly() && !NaniteAssembliesSupported())
	{
		// Pop up a notification to warn the user about assembly support
		IStaticMeshBuildHost::Get().ShowNaniteAssembliesDisabledWarning();
	}

	check(RenderData.NaniteData.IsValid());
	Nanite::FResources& NaniteResources = RenderData.NaniteData->Resources;

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UE::StaticMesh::CacheRenderData);
		LLM_SCOPE_BYNAME(TEXT("AssetCompilation/StaticMesh"));

		COOK_STAT(auto Timer = StaticMeshCookStats::UsageStats.TimeSyncWork());
		double T0 = FPlatformTime::Seconds();
		FStaticMeshEditorData& EditorData = Owner->GetPartial<FStaticMeshEditorData>();
		int32 NumLODs = EditorData.GetNumSourceModels();
		const FStaticMeshLODGroup& LODGroup = LODSettings.GetLODGroup(Owner->GetLODGroup());
		UE::DerivedData::FCacheKey NaniteMeshKey;
		const FString KeySuffix = UE::StaticMesh::Private::BuildStaticMeshDerivedDataKeySuffix(TargetPlatform, Owner, LODGroup, &NaniteMeshKey);
#if CPUPROFILERTRACE_ENABLED
		UE_TRACE_LOG_SCOPED_T(Cpu, StaticMeshCache, CpuChannel)
			<< StaticMeshCache.KeySuffix(*KeySuffix);
#endif
		UE_LOG_CONTEXT("StaticMeshKeySuffix", KeySuffix);
		FString NewDerivedDataKey = UE::StaticMesh::Private::BuildStaticMeshDerivedDataKey(KeySuffix);
		if (BuildData.NumCacheAttempts == 0 || !IsRunningCookCommandlet())
		{
			BuildData.DerivedDataKey = MoveTemp(NewDerivedDataKey);
		}
		else if (BuildData.DerivedDataKey != NewDerivedDataKey)
		{
			UE_LOGF(LogStaticMesh, Error,
				"Indeterminism in UE::StaticMesh::CacheRenderData call to BuildStaticMeshDerivedDataKey. Using the previously computed RenderData even though the key is now different."
				"\n\tStaticMesh=%ls, Platform=%ls"
				"\n\tPreviousKey=%ls"
				"\n\tCurrentKey =%ls",
				*Owner->GetPathName(), *TargetPlatform->PlatformName(),
				*BuildData.DerivedDataKey, *NewDerivedDataKey);
		}
		++BuildData.NumCacheAttempts;

		// HasNaniteFallbackMesh emulates the fallback mesh in the editor from the mesh's setting at the time it was cached.
		const bool bForceGenerateNaniteFallbackMesh = Owner->GetNaniteSettings().GenerateFallback == ENaniteGenerateFallback::Enabled;
		BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = bForceGenerateNaniteFallbackMesh;

		using namespace UE;
		using namespace UE::DerivedData;

		static const FValueId MeshDataId = FValueId::FromName("MeshData");
		static const double DDCSizeToEstimateFactor = 0.9;	// Hack: DDC uses fast compression. Compressed data is typically at least 10% smaller in shipped build, so use that as our estimate.

		FCacheKey CacheKey;
		CacheKey.Bucket = FCacheBucket(TEXT("StaticMesh"));
		CacheKey.Hash = FIoHash::HashBuffer(MakeMemoryView(FTCHARToUTF8(BuildData.DerivedDataKey)));

		const bool bUsesNaniteBuild = !NaniteMeshKey.Hash.IsZero();

		uint64 EstimatedMeshDataCompressedSize = 0;
		FSharedBuffer MeshDataBuffer;
		FSharedBuffer NaniteResourcesBuffer;
		FSharedBuffer NaniteBuildInfoBuffer;
		FIoHash NaniteStreamingDataHash;

		bool bTryLoadingFromDDC = !BuildData.NaniteBuildData->EditorData.HasBuildFromDDCError();
		if (bTryLoadingFromDDC)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(GetDDC);

			// Batch the render data record and the Nanite build record into one request: a hit
			// needs both, since the uncooked MeshData stream does not contain the Nanite resources.
			TArray<FCacheGetRequest, TInlineAllocator<2>> Requests;
			{
				FCacheRecordPolicyBuilder PolicyBuilder(ECachePolicy::Default | ECachePolicy::KeepAlive);
				FCacheGetRequest& Request = Requests.AddDefaulted_GetRef();
				Request.Name = Owner->GetPathName();
				Request.Key = CacheKey;
				Request.Policy = PolicyBuilder.Build();
				Request.UserData = 0;
			}
			if (bUsesNaniteBuild)
			{
				// Only the resources and metadata are needed here; the fallback values are
				// builder inputs and the streaming pages are chunk-fetched by the streamer.
				FCacheRecordPolicyBuilder PolicyBuilder(ECachePolicy::Default | ECachePolicy::KeepAlive);
				PolicyBuilder.AddValuePolicy(UE::StaticMesh::GetNaniteStreamingDataValueId(), ECachePolicy::Default | ECachePolicy::SkipData);
				PolicyBuilder.AddValuePolicy(UE::StaticMesh::GetNaniteFallbackMeshValueId(), ECachePolicy::Default | ECachePolicy::SkipData);
				PolicyBuilder.AddValuePolicy(UE::StaticMesh::GetNaniteRayTracingFallbackMeshValueId(), ECachePolicy::Default | ECachePolicy::SkipData);
				FCacheGetRequest& Request = Requests.AddDefaulted_GetRef();
				Request.Name = Owner->GetPathName();
				Request.Key = NaniteMeshKey;
				Request.Policy = PolicyBuilder.Build();
				Request.UserData = 1;
			}

			FRequestOwner RequestOwner(EPriority::Blocking);
			GetCache().Get(Requests, RequestOwner,
				[&MeshDataBuffer, &EstimatedMeshDataCompressedSize, &NaniteResourcesBuffer, &NaniteBuildInfoBuffer, &NaniteStreamingDataHash](FCacheGetResponse&& Response)
				{
					if (Response.Status != EStatus::Ok)
					{
						return;
					}

					if (Response.UserData == 0)
					{
						const FCompressedBuffer& CompressedBuffer = Response.Record.GetValue(MeshDataId).GetData();
						MeshDataBuffer = CompressedBuffer.Decompress();
						EstimatedMeshDataCompressedSize = uint64(CompressedBuffer.GetCompressedSize() * DDCSizeToEstimateFactor);
					}
					else
					{
						const FCompressedBuffer& ResourcesData = Response.Record.GetValue(UE::StaticMesh::GetNaniteResourcesValueId()).GetData();
						if (!ResourcesData.IsNull())
						{
							NaniteResourcesBuffer = ResourcesData.Decompress();
						}
						const FCompressedBuffer& BuildInfoData = Response.Record.GetValue(UE::StaticMesh::GetNaniteBuildInfoValueId()).GetData();
						if (!BuildInfoData.IsNull())
						{
							NaniteBuildInfoBuffer = BuildInfoData.Decompress();
						}
						NaniteStreamingDataHash = Response.Record.GetValue(UE::StaticMesh::GetNaniteStreamingDataValueId()).GetRawHash();
					}
				});
			RequestOwner.Wait();
		}

		if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
		{
			return false;
		}

		// A render data hit with an incomplete or independently evicted Nanite record falls
		// through to a rebuild, which re-puts both records.
		const bool bNaniteRecordComplete = !bUsesNaniteBuild || (!NaniteResourcesBuffer.IsNull() && !NaniteBuildInfoBuffer.IsNull());

		bool bLoadedFromCache = false;

		// An LOD0 without sections is only legitimate when the source LOD0 has no triangles either, and a Nanite
		// mesh always needs its fallback. Render data violating this is neither trusted from the cache nor
		// written to it. The count cache is populated before key computation (EnsureMeshDescriptionCountCache)
		// and stays unknown when the source payload could not be read; a payload that exists is then assumed to hold geometry.
		const uint32 SourceLOD0Triangles = EditorData.GetNumSourceModels() > 0 ? EditorData.GetSourceModel(0).CacheMeshDescriptionTrianglesCount : 0;
		const bool bSourceLOD0HasTriangles = SourceLOD0Triangles == MAX_uint32 ? EditorData.IsMeshDescriptionValid(0) : SourceLOD0Triangles > 0;
		auto IsEmptyLOD0Rejected = [&RenderData, bUsesNaniteBuild, bSourceLOD0HasTriangles]()
		{
			return (RenderData.LODResources.IsEmpty() || RenderData.LODResources[0].Sections.IsEmpty()) && (bUsesNaniteBuild || bSourceLOD0HasTriangles);
		};
		// Returns to the empty state a fresh miss starts from, so neither a discarded cache record nor a
		// partially built LOD set survives into the render data the asset ends up with.
		auto ResetRenderData = [&RenderData, &BuildData, bForceGenerateNaniteFallbackMesh]()
		{
			// The vertex factories first (the render data's and the proxy's): FreeLODResources and the proxy delete don't free them
			FStaticMeshRenderResources::DeleteVertexFactories(RenderData);
			RenderData.FreeLODResources();
			if (RenderData.RayTracingProxy != nullptr)
			{
				delete RenderData.RayTracingProxy;
				RenderData.RayTracingProxy = nullptr;
			}
			// Replaces the object the NaniteResources reference was bound to; the rebuild path
			// below must use NaniteData->Resources rather than that now-stale reference. The build
			// output goes with it, so the discarded record's estimates and cache state do not survive.
			BuildData.ResetNaniteData(RenderData);
			BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = bForceGenerateNaniteFallbackMesh;
		};
		bool bDiscardedEmptyLOD0 = false;
		if (!MeshDataBuffer.IsNull() && bNaniteRecordComplete)
		{
			FMemoryReaderView Ar(MeshDataBuffer.GetView(), /*bIsPersistent=*/ true);
			RenderData.Serialize(Ar, Owner, /*bCooked=*/ false);

			if (bUsesNaniteBuild)
			{
				FMemoryReaderView ResourcesAr(NaniteResourcesBuffer.GetView(), /*bIsPersistent=*/ true);
				NaniteResources.Serialize(ResourcesAr, Owner, /*bCooked=*/ false, /*bCookStreamablePagesAsOptional=*/ false);

				BuildData.NaniteBuildData->ReadBuildInfo(FCbObject(NaniteBuildInfoBuffer));
			}

			// Reconstruct EstimatedCompressedSize
			// It is not serialized as it is not known before the serialized data has been compressed and we don't want to compress twice.
			BuildData.EstimatedCompressedSize = EstimatedMeshDataCompressedSize + BuildData.NaniteBuildData->EstimatedNaniteStreamingCompressedSize;

			check(NaniteResources.StreamablePages.GetBulkDataSize() == 0);
			if (NaniteResources.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC)
			{
				BuildData.NaniteBuildData->EditorData.DDCKey = FCacheKeyProxy(NaniteMeshKey);
				BuildData.NaniteBuildData->EditorData.DDCRawHash = NaniteStreamingDataHash;
			}

			// Load the non-inlined LODs' render buffers. In per-LOD framing each lives in its own
			// record (keyed by its per-LOD derived data key); the composition stream above does not
			// carry them. A record missing to independent eviction makes this an incomplete hit, so
			// the deserialized render data is discarded and the build below re-puts everything.
			bool bAllLODRecordsComplete = true;
			const bool bPerLODRecords = UE::StaticMesh::Private::CVarStaticMeshPerLODCacheRecords.GetValueOnAnyThread();
			if (bPerLODRecords)
			{
				TArray<int32, TInlineAllocator<MAX_STATIC_MESH_LODS>> NonInlinedLODs;
				TArray<FCacheGetRequest, TInlineAllocator<MAX_STATIC_MESH_LODS>> LODRequests;
				for (int32 LODIdx = 0; LODIdx < RenderData.LODResources.Num(); ++LODIdx)
				{
					if (RenderData.LODResources[LODIdx].bBuffersInlined)
					{
						break;
					}
					RenderData.LODEditorData[LODIdx].DerivedDataKey = UE::StaticMesh::Private::BuildStaticMeshLODDerivedDataKey(KeySuffix, LODIdx);
					FCacheGetRequest& LODRequest = LODRequests.AddDefaulted_GetRef();
					LODRequest.Name = Owner->GetPathName();
					LODRequest.Key = UE::StaticMesh::MakeStaticMeshLODCacheKey(RenderData.LODEditorData[LODIdx].DerivedDataKey);
					LODRequest.Policy = ECachePolicy::Default | ECachePolicy::KeepAlive;
					LODRequest.UserData = (uint64)NonInlinedLODs.Num();
					NonInlinedLODs.Add(LODIdx);
				}

				TArray<FSharedBuffer, TInlineAllocator<MAX_STATIC_MESH_LODS>> LODBufferPayloads;
				LODBufferPayloads.SetNum(NonInlinedLODs.Num());
				if (LODRequests.Num() > 0)
				{
					FRequestOwner LODGetOwner(EPriority::Blocking);
					GetCache().Get(LODRequests, LODGetOwner,
						[&LODBufferPayloads](FCacheGetResponse&& Response)
						{
							if (Response.Status == EStatus::Ok)
							{
								const FCompressedBuffer& Data = Response.Record.GetValue(UE::StaticMesh::GetStaticMeshLODBuffersValueId()).GetData();
								if (!Data.IsNull())
								{
									LODBufferPayloads[Response.UserData] = Data.Decompress();
								}
							}
						});
					LODGetOwner.Wait();
				}

				for (int32 RecordIndex = 0; RecordIndex < NonInlinedLODs.Num() && bAllLODRecordsComplete; ++RecordIndex)
				{
					bAllLODRecordsComplete = !LODBufferPayloads[RecordIndex].IsNull();
				}

				if (bAllLODRecordsComplete)
				{
					for (int32 RecordIndex = 0; RecordIndex < NonInlinedLODs.Num(); ++RecordIndex)
					{
						FStaticMeshLODResources& LODResource = RenderData.LODResources[NonInlinedLODs[RecordIndex]];
						FMemoryReaderView LODAr(LODBufferPayloads[RecordIndex].GetView(), /*bIsPersistent=*/ true);
						typename FStaticMeshLODResources::FStaticMeshBuffersSize LODBuffersSize;
						LODResource.SerializeBuffers(LODAr, Owner->bAllowCPUAccess, Owner->GetFName(), 0, LODBuffersSize);
						LODResource.BuffersSize = LODBuffersSize.CalcBuffersSize();
					}
				}
			}
			else
			{
				for (int32 LODIdx = 0; LODIdx < RenderData.LODResources.Num(); ++LODIdx)
				{
					FStaticMeshLODResources& LODResource = RenderData.LODResources[LODIdx];
					if (LODResource.bBuffersInlined)
					{
						break;
					}
					RenderData.LODEditorData[LODIdx].DerivedDataKey = UE::StaticMesh::Private::BuildStaticMeshLODDerivedDataKey(KeySuffix, LODIdx);
					typename FStaticMeshLODResources::FStaticMeshBuffersSize DummyBuffersSize;
					LODResource.SerializeBuffers(Ar, Owner->bAllowCPUAccess, Owner->GetFName(), 0, DummyBuffersSize);
					typename FStaticMeshLODResources::FStaticMeshBuffersSize LODBuffersSize;
					Ar << LODBuffersSize;
					LODResource.BuffersSize = LODBuffersSize.CalcBuffersSize();
					check(LODResource.BuffersSize == DummyBuffersSize.CalcBuffersSize());
				}
			}

			bDiscardedEmptyLOD0 = IsEmptyLOD0Rejected();
			UE_CLOGF(bDiscardedEmptyLOD0, LogStaticMesh, Warning, "Discarding cached render data with an empty LOD0 for '%ls' (source LOD0 triangles: %u). Rebuilding.", *Owner->GetPathName(), SourceLOD0Triangles);
			if (bAllLODRecordsComplete && !bDiscardedEmptyLOD0)
			{
				COOK_STAT(Timer.AddHit(MeshDataBuffer.GetSize()));

				int32 T1 = FPlatformTime::Cycles();
				UE_LOGF(LogStaticMesh,Verbose,"Static mesh found in DDC [%fms] %ls",
					FPlatformTime::ToMilliseconds(T1-T0),
					*Owner->GetPathName()
					);
				FPlatformAtomics::InterlockedAdd(&StaticMeshDerivedDataTimings::GetCycles, T1 - T0);
				bLoadedFromCache = true;
			}
			else
			{
				// Incomplete per-LOD records: discard the deserialized render data so the build
				// below starts from a clean (empty) render data, as a fresh miss would.
				ResetRenderData();
			}
		}

		if (!bLoadedFromCache)
		{
			// Discard any fetched data so the post-put reconciliation below starts clean.
			MeshDataBuffer.Reset();
			NaniteResourcesBuffer.Reset();
			NaniteBuildInfoBuffer.Reset();
			EstimatedMeshDataCompressedSize = 0;

			FFormatNamedArguments Args;
			Args.Add(TEXT("StaticMeshName"), FText::FromString( Owner->GetName() ) );
			Args.Add(TEXT("EstimatedMemory"), FText::FromString( FString::SanitizeFloat(double(EditorData.GetBuildRequiredMemoryEstimate()) / (1024.0 * 1024.0), 3) ));
			UE::StaticMesh::Private::FStaticMeshStatusMessageContext StatusContext( FText::Format( NSLOCTEXT("Engine", "BuildingStaticMeshStatus", "Building static mesh {StaticMeshName} (Required Memory Estimate: {EstimatedMemory} MB)..."), Args ) );

			checkf(!Owner->HasAnyFlags(RF_NeedLoad), TEXT("StaticMesh %s being PostLoaded before having been serialized - this suggests an async loading problem."), *GetPathNameSafe(Owner));
			if (!EditorData.IsMeshDescriptionValid(0))
			{
				UE_LOGF(LogStaticMesh, Error, "Bad MeshDescription on %ls", *GetPathNameSafe(Owner));
				return false;
			}

			if (Owner->bDoFastBuild)
			{
				// If the mesh is built via the FastBuild path, just build it each time here instead of using the DDC as a cache.
				const int32 NumSourceModels = EditorData.GetNumSourceModels();
				RenderData.AllocateLODResources(NumSourceModels);
				for (int32 LodIndex = 0; LodIndex < NumSourceModels; LodIndex++)
				{
					if (EditorData.IsMeshDescriptionValid(LodIndex))
					{
						if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
						{
							return false;
						}

						const FMeshDescription* MeshDescription = EditorData.GetMeshDescription(LodIndex);
						if (MeshDescription == nullptr)
						{
							UE_LOGF(LogStaticMesh, Error, "Cannot build static mesh %ls: the LOD %d source mesh description could not be read. See previous line(s) for details.", *GetPathNameSafe(Owner), LodIndex);
							ResetRenderData();
							return false;
						}
						Owner->BuildFromMeshDescription(*MeshDescription, RenderData.LODResources[LodIndex]);
					}
					else
					{
						UE_LOGF(LogStaticMesh, Error, "Bad MeshDescription at lod index %d on %ls", LodIndex, *GetPathNameSafe(Owner));
					}
				}

				// Safe to call since checked above, init bounds
				RenderData.Bounds = EditorData.GetMeshDescription(0)->GetBounds();

#if RHI_RAYTRACING
				if (Owner->bSupportRayTracing && UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform))
				{
					RenderData.InitializeRayTracingRepresentationFromRenderingLODs();
				}
#endif // RHI_RAYTRACING
			}
			else
			{
				FStaticMeshBuildOutputs BuildOutputs;
				FStaticMeshBuildParameters BuildParameters(Owner, TargetPlatform, LODGroup);
				BuildParameters.BuildOutputs = &BuildOutputs;
				BuildParameters.NaniteBuildData = BuildData.NaniteBuildData.Get();
				BuildParameters.NaniteMeshCacheKey = bUsesNaniteBuild ? &NaniteMeshKey : nullptr;
				if (!GetEditorMeshBuilderProvider()->BuildMesh(TargetPlatform, RenderData, BuildParameters))
				{
					if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
					{
						return false;
					}

					UE_LOGF(LogStaticMesh, Error, "Failed to build static mesh. See previous line(s) for details.");
					ResetRenderData();
					return false;
				}

				// Commit asset-facing build outputs before anything observes the asset again: the
				// DDC put below serializes through ResolveSectionInfo(Owner), which reads the live
				// section info map, and any subsequent key computation must see the same state.
				ApplyBuildOutputs(*Owner, BuildOutputs);

				ComputeUVDensities(RenderData, Owner);

				if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
				{
					return false;
				}

				if(Owner->bSupportUniformlyDistributedSampling)
				{
					RenderData.BuildAreaWeighedSamplingData();
				}

				// Store the source mesh descriptions as content-addressed cache records. The build
				// just loaded them, so this costs no extra I/O when the records don't exist yet.
				// Skipped for determinism tests, mirroring the render data put suppression below.
				if (!(GIsAutomationTesting && Owner->BuildCacheAutomationTestGuid.IsValid()))
				{
					FRequestOwner MeshDescriptionPutOwner(EPriority::Normal);
					const FSharedString OwnerName(Owner->GetPathName());
					for (int32 LodIndex = 0; LodIndex < EditorData.GetNumSourceModels(); ++LodIndex)
					{
						UE::StaticMesh::PutMeshDescriptionCacheRecord(MeshDescriptionPutOwner, OwnerName, EditorData.GetSourceModel(LodIndex));
					}
					UE::StaticMesh::PutMeshDescriptionCacheRecord(MeshDescriptionPutOwner, OwnerName, EditorData.GetHiResSourceModel());
					MeshDescriptionPutOwner.KeepAlive();
				}
			}

			int64 TotalPushedBytes = 0;
			FCacheRecordBuilder RecordBuilder(CacheKey);

			// The Nanite resources, streaming pages, and size estimates were stored as the
			// NaniteMesh record by the builder (whether built fresh or fetched); only the
			// fallback availability flag derives from them here.
			if (RenderData.NaniteData->HasValidNaniteData())
			{
				RenderData.NaniteData->bHasNaniteFallbackMesh = true;
			}

			if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
			{
				return false;
			}

			RenderData.bLODsShareStaticLighting = EditorData.CanLODsShareStaticLighting();
			FLargeMemoryWriter Ar(0, /*bIsPersistent=*/ true);
			RenderData.Serialize(Ar, Owner, /*bCooked=*/ false);

			// In per-LOD-record framing each non-inlined LOD's buffers are stored in their own
			// record (keyed by the per-LOD derived data key, which the framing token folds into
			// the composition key); the composition stream above already carries only LOD metadata
			// and inlined buffers. The legacy framing appends the streamed buffers to the
			// composition stream. The two are never confused because the framing token re-keys.
			const bool bRejectEmptyLOD0 = IsEmptyLOD0Rejected();
			const bool bPerLODRecords = UE::StaticMesh::Private::CVarStaticMeshPerLODCacheRecords.GetValueOnAnyThread();
			const bool bSuppressLODRecordPut = (GIsAutomationTesting && Owner->BuildCacheAutomationTestGuid.IsValid()) || bRejectEmptyLOD0;
			// The cached LOD buffers are uncooked: nothing is stripped from them.
			const uint8 UncookedLODClassStripFlags = FStaticMeshLODResources::GenerateClassStripFlags(/*bStripMinLodData=*/ false, /*bStripRayTracingResources=*/ false);
			FRequestOwner LODRecordPutOwner(EPriority::Normal);
			for (int32 LODIdx = 0; LODIdx < RenderData.LODResources.Num(); ++LODIdx)
			{
				FStaticMeshLODResources& LODResource = RenderData.LODResources[LODIdx];
				if (LODResource.bBuffersInlined)
				{
					break;
				}
				FString& LODDerivedDataKey = RenderData.LODEditorData[LODIdx].DerivedDataKey;
				LODDerivedDataKey = UE::StaticMesh::Private::BuildStaticMeshLODDerivedDataKey(KeySuffix, LODIdx);

				if (bPerLODRecords)
				{
					FLargeMemoryWriter LODAr(0, /*bIsPersistent=*/ true);
					const uint8 LODStripFlags = UncookedLODClassStripFlags;
					typename FStaticMeshLODResources::FStaticMeshBuffersSize LODBuffersSize;
					LODResource.SerializeBuffers(LODAr, Owner->bAllowCPUAccess, Owner->GetFName(), LODStripFlags, LODBuffersSize);
					LODResource.BuffersSize = LODBuffersSize.CalcBuffersSize();

					if (!bSuppressLODRecordPut)
					{
						UE::StaticMesh::PutStaticMeshLODCacheRecord(LODRecordPutOwner, FSharedString(Owner->GetPathName()),
							LODDerivedDataKey,
							FSharedBuffer::MakeView(LODAr.GetData(), LODAr.TotalSize()),
							LODBuffersSize.SerializedBuffersSize, LODBuffersSize.DepthOnlyIBSize, LODBuffersSize.ReversedIBsSize);
					}
				}
				else
				{
					typename FStaticMeshLODResources::FStaticMeshBuffersSize LODBuffersSize;
					const uint8 LODStripFlags = UncookedLODClassStripFlags;
					LODResource.SerializeBuffers(Ar, Owner->bAllowCPUAccess, Owner->GetFName(), LODStripFlags, LODBuffersSize);
					Ar << LODBuffersSize;
				}
			}
			LODRecordPutOwner.KeepAlive();

			bool bSaveDDC = true;
#if WITH_EDITOR
			//Do not save ddc when we are forcing the regeneration of ddc in automation test
			//No need to take more space in the ddc.
			if (GIsAutomationTesting && Owner->BuildCacheAutomationTestGuid.IsValid() && !RenderData.NaniteData->Resources.HasStreamingData())
			{
				bSaveDDC = false;
			}
#endif
			if (bSaveDDC && bRejectEmptyLOD0 && !bUsesNaniteBuild)
			{
				UE_LOGFMT(LogStaticMesh, Warning, "Not saving render data with an empty LOD0 to DDC: the source LOD0 has {Triangles} triangles. Asset: {Asset}. Cache Key: {CacheKey}", SourceLOD0Triangles, UE::FAssetLog(Owner), CacheKey);
				bSaveDDC = false;
			}
			if (bSaveDDC && bRejectEmptyLOD0)
			{
				UE_LOGFMT(LogStaticMesh, Warning, "Not saving render data with an empty LOD0 for a Nanite mesh to DDC. Asset: {Asset}. Cache Key: {CacheKey}", UE::FAssetLog(Owner), CacheKey);

				TStringBuilder<256> LODDetails;
				for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
				{
					LODDetails.Appendf(TEXT("[LOD%d: %d sections, %u vertices] "), LODIndex, RenderData.LODResources[LODIndex].Sections.Num(), RenderData.LODResources[LODIndex].GetNumVertices());
				}
				ensureMsgf(false, TEXT("Empty Nanite fallback LOD0 for '%s' (Platform: %s, GameThread: %d, HasValidNaniteData: %d, NaniteInputTriangles: %u) %s"),
					*Owner->GetPathName(), (TargetPlatform != nullptr) ? *TargetPlatform->PlatformName() : TEXT("None"), IsInGameThread(), RenderData.NaniteData->HasValidNaniteData(), RenderData.NaniteData->Resources.NumInputTriangles, LODDetails.ToString());

				bSaveDDC = false;
			}

			bool bSavedToDDC = false;
			if (bSaveDDC)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(SaveDDC);

				FValue Value = FValue::Compress(FSharedBuffer::MakeView(Ar.GetData(), Ar.TotalSize()));
				RecordBuilder.AddValue(MeshDataId, Value);
				TotalPushedBytes += Ar.TotalSize();
				EstimatedMeshDataCompressedSize = uint64(Value.GetData().GetCompressedSize() * DDCSizeToEstimateFactor);

				FCacheRecordPolicyBuilder PolicyBuilder(ECachePolicy::Default | ECachePolicy::SkipData | ECachePolicy::KeepAlive);
				PolicyBuilder.AddValuePolicy(MeshDataId, ECachePolicy::Default);

				FRequestOwner RequestOwner(UE::DerivedData::EPriority::Blocking);
				const FCachePutRequest PutRequest = { FSharedString(Owner->GetPathName()), RecordBuilder.Build(), PolicyBuilder.Build() };
				GetCache().Put(MakeArrayView(&PutRequest, 1), RequestOwner,
					[&bSavedToDDC, &PutRequest, &MeshDataBuffer, &EstimatedMeshDataCompressedSize](FCachePutResponse&& Response)
					{
						if (Response.Status == EStatus::Ok)
						{
							bSavedToDDC = true;

							const FValueWithId& ResponseMeshValue = Response.Record.GetValue(MeshDataId);
							if (ResponseMeshValue != PutRequest.Record.GetValue(MeshDataId))
							{
								// The request and response differ, so we're going to reserialize with what is actually in the cache
								const FCompressedBuffer& CompressedBuffer = ResponseMeshValue.GetData();
								MeshDataBuffer = CompressedBuffer.Decompress();
								EstimatedMeshDataCompressedSize = uint64(CompressedBuffer.GetCompressedSize() * DDCSizeToEstimateFactor);
							}
						}
					});

				RequestOwner.Wait();

				if (bSavedToDDC)
				{
					BuildData.NaniteBuildData->EditorData.SetHasBuildFromDDCError(false);

					// Streaming pages were committed to the NaniteMesh record by the builder;
					// outside of cooks, drop them from memory now that they can be streamed.
					// DropBulkData is a no-op unless NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC
					// was set by a successful record put.
					if (!IsRunningCookCommandlet())
					{
						Nanite::DropBulkData(RenderData.NaniteData->Resources);
					}

					if (!MeshDataBuffer.IsNull() && !bDiscardedEmptyLOD0)
					{
						// The mesh data record in cache differs from what we tried to put, so we'll override it with what's in the cache.
						// The uncooked stream does not contain the Nanite resources, so this cannot disturb the Nanite state.
						UE_LOGFMT(LogStaticMesh, Display,
							"StaticMesh data saved to DDC mismatched the data that was already in the cache. Serializing from cached data. Asset: {Asset}. Cache Key: {CacheKey}",
							UE::FAssetLog(Owner), CacheKey);

						FMemoryReaderView ReadAr(MeshDataBuffer.GetView(), /*bIsPersistent=*/ true);
						RenderData.Serialize(ReadAr, Owner, /*bCooked=*/ false);

						if (RenderData.NaniteData->HasValidNaniteData() && (RenderData.LODResources.IsEmpty() || RenderData.LODResources[0].Sections.IsEmpty()))
						{
							UE_LOGFMT(LogStaticMesh, Warning, "Cached render data has an empty Nanite fallback LOD0, keeping the freshly built data instead. Asset: {Asset}. Cache Key: {CacheKey}", UE::FAssetLog(Owner), CacheKey);
							FMemoryReaderView FreshAr(MakeMemoryView(Ar.GetData(), Ar.TotalSize()), /*bIsPersistent=*/ true);
							RenderData.Serialize(FreshAr, Owner, /*bCooked=*/ false);
						}
					}
				}

				BuildData.EstimatedCompressedSize = EstimatedMeshDataCompressedSize + BuildData.NaniteBuildData->EstimatedNaniteStreamingCompressedSize;
			}

			double T1 = FPlatformTime::Seconds();
			UE_LOGF(LogStaticMesh,Log,"Built static mesh [%.2fs] %ls",
				T1-T0,
				*Owner->GetPathName()
				);
			FPlatformAtomics::InterlockedAdd(&StaticMeshDerivedDataTimings::BuildCycles, T1 - T0);
			COOK_STAT(Timer.AddMiss(TotalPushedBytes));
		}
	}

	// If the engine is exiting and is waiting on us to finish this pending task, exit asap and don't start any other work.
	if (IsEngineExitRequested())
	{
		return false;
	}

	if (Owner->IsNaniteLandscape())
	{
		// Do not launch any distance field or mesh card representation tasks for this mesh
		return false;
	}

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return false;
	}

	return true;
}

#endif // WITH_EDITOR
