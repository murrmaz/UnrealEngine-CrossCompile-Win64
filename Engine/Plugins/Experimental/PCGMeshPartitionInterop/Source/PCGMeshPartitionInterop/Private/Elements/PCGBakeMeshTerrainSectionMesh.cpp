// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Elements/PCGBakeMeshTerrainSectionMesh.h"

#include "PCGMeshPartitionInteropModule.h"
#include "PCGDilate.h"
#include "PCGModule.h"
#include "PCGUnwrapMesh.h"
#include "Compute/PCGComputeCommon.h"
#include "Compute/PCGGPUTimingStat.h"
#include "Data/PCGMeshTerrainSectionData.h"
#include "Data/PCGTextureData.h"
#include "Utils/PCGLogErrors.h"

#include "MeshPartitionCompiledSection.h"

#if WITH_EDITOR
#include "MeshPartitionPreviewComponents.h"
#include "MeshPartitionPreviewSceneProxy.h"
#include "MeshPartitionPreviewSection.h"
#endif

#include "Engine/StaticMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "GameFramework/Actor.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "StaticMeshResources.h"

#define LOCTEXT_NAMESPACE "PCGBakeMeshTerrainSectionMeshElement"

namespace UE::MeshPartition
{

#if WITH_EDITOR
FText UPCGBakeMeshTerrainSectionMeshSettings::GetDefaultNodeTitle() const
{
	return LOCTEXT("NodeTitle", "Bake Mesh Terrain Section Mesh");
}

FText UPCGBakeMeshTerrainSectionMeshSettings::GetNodeTooltipText() const
{
	return LOCTEXT("NodeTooltip", "Renders a mesh terrain section into a texture by UV unwrap.");
}
#endif // WITH_EDITOR

FString UPCGBakeMeshTerrainSectionMeshSettings::GetAdditionalTitleInformation() const
{
	if (const UEnum* EnumPtr = StaticEnum<EPCGMeshAttribute>())
	{
		return EnumPtr->GetDisplayNameTextByValue(static_cast<int64>(BakeParams.Attribute)).ToString();
	}

	return FString();
}

TArray<FPCGPinProperties> UPCGBakeMeshTerrainSectionMeshSettings::InputPinProperties() const
{
	TArray<FPCGPinProperties> PinProperties;
	FPCGPinProperties& InputPin = PinProperties.Emplace_GetRef(PCGPinConstants::DefaultInputLabel, FPCGDataTypeInfoMeshTerrainSection::AsId(), /*bInAllowMultipleConnections=*/false, /*bAllowMultipleData=*/false);
	InputPin.SetRequiredPin();
	return PinProperties;
}

TArray<FPCGPinProperties> UPCGBakeMeshTerrainSectionMeshSettings::OutputPinProperties() const
{
	TArray<FPCGPinProperties> PinProperties;
	FPCGPinProperties& Pin = PinProperties.Emplace_GetRef(PCGPinConstants::DefaultOutputLabel, EPCGDataType::Texture);
	Pin.bAllowMultipleData = false;
	return PinProperties;
}

FPCGElementPtr UPCGBakeMeshTerrainSectionMeshSettings::CreateElement() const
{
	return MakeShared<FPCGBakeMeshTerrainSectionMeshElement>();
}

namespace PCGBakeMeshTerrainSectionMesh
{
	void CleanupPinnedLOD(FBakeContext& SharedContext)
	{
		if (SharedContext.bPinnedLOD0)
		{
			for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
			{
				// Only restore if the flag is still set. If something else explicitly unpinned the mesh while we were using it, preserve that intent rather than re-pinning.
				UStaticMesh* Mesh = PinnedMesh.Mesh.Get();
				if (Mesh && Mesh->bForceMiplevelsToBeResident)
				{
					Mesh->bForceMiplevelsToBeResident = PinnedMesh.bPrevForceMipsResident;
				}
			}
		}
	}

	void AddReferencedObjects(FBakeContext& SharedContext, FReferenceCollector& Collector)
	{
		for (PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
		{
			Collector.AddReferencedObject(PinnedMesh.Mesh);
		}
#if WITH_EDITOR
		Collector.AddReferencedObject(SharedContext.PreviewComponent);
#endif
		Collector.AddReferencedObject(SharedContext.OutputTextureData);
	}
}

FPCGBakeMeshTerrainSectionMeshContext::~FPCGBakeMeshTerrainSectionMeshContext()
{
	PCGBakeMeshTerrainSectionMesh::CleanupPinnedLOD(BakeContext);
}

void FPCGBakeMeshTerrainSectionMeshContext::AddExtraStructReferencedObjects(FReferenceCollector& Collector)
{
	PCGBakeMeshTerrainSectionMesh::AddReferencedObjects(BakeContext, Collector);
}

namespace PCGBakeMeshTerrainSectionMesh
{
	FBakeResult BakeMeshTerrainSection(FPCGContext* Context, FBakeContext& SharedContext, const UPCGMeshTerrainSectionData* SectionData, const FPCGBakeMeshAttributesParams& BakeParams)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PCGBakeMeshTerrainSectionMesh::BakeMeshTerrainSection);
		check(Context);
		check(SectionData);

		AActor* Actor = SectionData->GetSectionActor();
		if (!Actor)
		{
			PCGLog::LogWarningOnGraph(LOCTEXT("InvalidActor", "Input section actor is no longer valid."), Context);
			return { .bComplete = true };
		}

		// Resolve the source meshes. Either the section's static meshes or, for preview sections without any, the preview mesh component.
		if (!SharedContext.bSourceMeshSelected)
		{
			auto CollectNonNullMeshes = [&SharedContext](TConstArrayView<TObjectPtr<UStaticMesh>> Meshes)
			{
				for (const TObjectPtr<UStaticMesh>& Mesh : Meshes)
				{
					if (Mesh)
					{
						SharedContext.StaticMeshes.Add({ .Mesh = Mesh });
					}
				}
			};

			if (ACompiledSection* Compiled = Cast<ACompiledSection>(Actor))
			{
				CollectNonNullMeshes(Compiled->GetStaticMeshes());
			}
#if WITH_EDITOR
			else if (APreviewSection* Preview = Cast<APreviewSection>(Actor))
			{
				CollectNonNullMeshes(Preview->GetMeshes());

				if (SharedContext.StaticMeshes.IsEmpty())
				{
					UPreviewMeshComponent* PreviewComponent = Preview->GetPreviewMeshComponent();
					TSharedPtr<const FMeshData> PreviewMeshData = PreviewComponent ? PreviewComponent->GetMeshData() : nullptr;

					if (PreviewMeshData.IsValid() && PreviewMeshData->VertexCount() > 0)
					{
						SharedContext.PreviewComponent = PreviewComponent;
					}
				}
			}
#endif

			bool bHasAnySource = !SharedContext.StaticMeshes.IsEmpty();
#if WITH_EDITOR
			bHasAnySource |= SharedContext.PreviewComponent != nullptr;
#endif

			if (!bHasAnySource)
			{
				UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' has no mesh source available; nothing to bake.", *Actor->GetName());
				return { .bComplete = true };
			}

			SharedContext.bSourceMeshSelected = true;
		}

		// UStaticMesh path: defer until every mesh has finished compiling and streaming.
		for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
		{
			UStaticMesh* Mesh = PinnedMesh.Mesh.Get();
			if (!Mesh)
			{
				PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("MeshDestroyed", "A static mesh of section '{0}' was destroyed during the bake."), FText::FromString(Actor->GetName())), Context);
				return { .bComplete = true };
			}

#if WITH_EDITOR
			if (Mesh->IsCompiling())
			{
				UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls' is still compiling; deferring.", *Actor->GetName(), *Mesh->GetName());
				Context->PauseUntilNextFrame();
				return { .bComplete = false };
			}
#endif
		}

		// Pin LOD0 resident on the streamer. The saved values are restored by CleanupPinnedLOD when the context is destroyed (success, error and cancel paths alike).
		if (!SharedContext.bPinnedLOD0)
		{
			for (PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
			{
				PinnedMesh.bPrevForceMipsResident = PinnedMesh.Mesh->bForceMiplevelsToBeResident;
				PinnedMesh.Mesh->bForceMiplevelsToBeResident = true;
			}
			SharedContext.bPinnedLOD0 = true;
		}

		for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
		{
			UStaticMesh* Mesh = PinnedMesh.Mesh.Get();

			if (Mesh->HasPendingInitOrStreaming())
			{
				UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls' has GPU resources still initializing or streaming; deferring.", *Actor->GetName(), *Mesh->GetName());
				Context->PauseUntilNextFrame();
				return { .bComplete = false };
			}

			if (const FStaticMeshRenderData* RenderData = Mesh->GetRenderData())
			{
				const int32 CurrentFirstLOD = RenderData->GetCurrentFirstLODIdx(/*MinLODIdx=*/0);
				if (CurrentFirstLOD != 0)
				{
					UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls': LOD0 not resident yet (current first LOD=%d); deferring.", *Actor->GetName(), *Mesh->GetName(), CurrentFirstLOD);
					Context->PauseUntilNextFrame();
					return { .bComplete = false };
				}
			}
		}

		if (!SharedContext.bEnqueuedRenderCommand)
		{
			PCGUnwrapMesh::FUnwrapParams UnwrapParams;
			bool bPreviewPath = false;
			// Holds the static mesh LODs by ref-count across the GT->RT hop.
			TArray<TRefCountPtr<const FStaticMeshLODResources>> LODRefs;
#if WITH_EDITOR
			bPreviewPath = SharedContext.PreviewComponent != nullptr;
			FMegaMeshCustomPreviewSceneProxy* PreviewSceneProxy = nullptr;
#endif

			UnwrapParams.UVChannelIndex = BakeParams.UVChannelIndex;
			UnwrapParams.Attribute = static_cast<PCGUnwrapMesh::EMeshAttribute>(BakeParams.Attribute);
			UnwrapParams.Resolution = BakeParams.Resolution;

#if WITH_EDITOR
			if (bPreviewPath)
			{
				TSharedPtr<const FMeshData> PreviewMeshData = SharedContext.PreviewComponent->GetMeshData();
				if (!PreviewMeshData.IsValid())
				{
					return { .bComplete = true };
				}

				const uint32 NumTris = static_cast<uint32>(PreviewMeshData->TriangleCount());
				const uint32 NumTexCoords = static_cast<uint32>(PreviewMeshData->GetNumUVChannels());

				if (NumTris == 0)
				{
					PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("PreviewZeroTris", "Section '{0}' preview mesh has zero triangles."), FText::FromString(Actor->GetName())), Context);
					return { .bComplete = true };
				}
				else if (NumTexCoords == 0)
				{
					PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("PreviewNoUVs", "Section '{0}' preview mesh has no UV channels."), FText::FromString(Actor->GetName())), Context);
					return { .bComplete = true };
				}
				else if (static_cast<uint32>(BakeParams.UVChannelIndex) >= NumTexCoords)
				{
					PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("PreviewUVChannelOutOfRange", "Section '{0}' preview mesh has {1} UV channel(s); requested UVChannelIndex {2} is out of range."), FText::FromString(Actor->GetName()), NumTexCoords, BakeParams.UVChannelIndex), Context);
					return { .bComplete = true };
				}

				PreviewSceneProxy = SharedContext.PreviewComponent->GetCustomSceneProxy();
				if (!PreviewSceneProxy)
				{
					UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' preview mesh component has no scene proxy yet; deferring.", *Actor->GetName());
					Context->PauseUntilNextFrame();
					return { .bComplete = false };
				}
			}
			else
#endif
			{
				LODRefs.Reserve(SharedContext.StaticMeshes.Num());
				for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : SharedContext.StaticMeshes)
				{
					UStaticMesh* Mesh = PinnedMesh.Mesh.Get();
					check(Mesh);

					const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
					if (!RenderData || RenderData->LODResources.IsEmpty())
					{
						PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("NoRenderData", "Static mesh '{0}' has no render data."), FText::FromName(Mesh->GetFName())), Context);
						return { .bComplete = true };
					}

					const FStaticMeshLODResources& LOD = RenderData->LODResources[0];
					const uint32 NumTris = LOD.GetNumTriangles();
					const uint32 NumTexCoords = LOD.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();

					if (NumTris == 0)
					{
						PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("ZeroTris", "Static mesh '{0}' LOD0 has zero triangles (Nanite coarse fallback may be missing)."), FText::FromName(Mesh->GetFName())), Context);
						return { .bComplete = true };
					}
					else if (NumTexCoords == 0)
					{
						PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("NoUVs", "Static mesh '{0}' has no UV channels."), FText::FromName(Mesh->GetFName())), Context);
						return { .bComplete = true };
					}
					else if (static_cast<uint32>(BakeParams.UVChannelIndex) >= NumTexCoords)
					{
						PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("UVChannelOutOfRange", "Static mesh '{0}' has {1} UV channel(s); requested UVChannelIndex {2} is out of range."), FText::FromName(Mesh->GetFName()), NumTexCoords, BakeParams.UVChannelIndex), Context);
						return { .bComplete = true };
					}
					// Defensive check: a non-resident or stripped LOD can have NumTriangles > 0 in metadata while VertexBuffer GPU storage is 0 bytes.
					else if (LOD.GetNumVertices() == 0 || LOD.BuffersSize == 0)
					{
						PCGLog::LogErrorOnGraph(FText::Format(LOCTEXT("LODNotResident", "Static mesh '{0}' LOD0 buffers are not resident (NumVerts={1}, BuffersSize={2}). Likely streamed-out or stripped."), FText::FromName(Mesh->GetFName()), LOD.GetNumVertices(), LOD.BuffersSize), Context);
						return { .bComplete = true };
					}

					// Capture the LOD by ref-count; RHI buffer refs are pulled on the render thread (see lambda below).
					LODRefs.Emplace(&LOD);
				}
			}

			const int32 PaddingIterations = (BakeParams.Attribute == EPCGMeshAttribute::Mask) ? 0 : BakeParams.Padding;
			const bool bRenormalizePadding = PCGUnwrapMesh::IsDirectionAttribute(UnwrapParams.Attribute);
			const EPixelFormat PixelFormat = GetPixelFormatFromRenderTargetFormat(PCGComputeHelpers::GetCompatibleRenderTargetFormat(BakeParams.Format.GetValue()));

			Context->bIsPaused = true;

#if HAS_GPU_STATS && PCG_PROFILING_ENABLED
			TUniquePtr<TPromise<FPCGGPUTimingData>> TimingPromise = Context->CreateGPUTimingPromise();
#endif // HAS_GPU_STATS && PCG_PROFILING_ENABLED

			ENQUEUE_RENDER_COMMAND(PCGBakeMeshTerrainSectionMesh)(
				[ContextHandle = Context->GetOrCreateHandle()
				, UnwrapParams
				, LODRefs = MoveTemp(LODRefs)
				, PaddingIterations
				, bRenormalizePadding
				, PixelFormat
#if WITH_EDITOR
				, PreviewSceneProxy
#endif
#if HAS_GPU_STATS && PCG_PROFILING_ENABLED
				, TimingPromise = MoveTemp(TimingPromise)
#endif
				](FRHICommandListImmediate& RHICmdList) mutable
				{
#if HAS_GPU_STATS && PCG_PROFILING_ENABLED
					// TPromise asserts in its destructor if never set. Fulfil empty on any early-out; the GPU stat below takes ownership otherwise.
					ON_SCOPE_EXIT
					{
						if (TimingPromise)
						{
							TimingPromise->SetValue(FPCGGPUTimingData{});
						}
					};
#endif // HAS_GPU_STATS && PCG_PROFILING_ENABLED

					FPCGContext::FSharedContext<FPCGBakeMeshTerrainSectionMeshContext> SharedCTX(ContextHandle);
					FPCGBakeMeshTerrainSectionMeshContext* LocalContext = SharedCTX.Get();
					if (!LocalContext)
					{
						return;
					}

					ON_SCOPE_EXIT
					{
						LocalContext->bIsPaused = false;
					};

#if WITH_EDITOR
					if (PreviewSceneProxy)
					{
						PCGUnwrapMesh::FUnwrapMeshBuffers& Mesh = UnwrapParams.Meshes.AddDefaulted_GetRef();
						Mesh.PositionBufferRHI = PreviewSceneProxy->GetPositionVertexBufferRHI();
						Mesh.TexCoordBufferRHI = PreviewSceneProxy->GetTexCoordVertexBufferRHI();
						Mesh.TangentBufferRHI = PreviewSceneProxy->GetTangentVertexBufferRHI();
						Mesh.IndexBufferRHI = PreviewSceneProxy->GetIndexBufferRHI();
						Mesh.bFullPrecisionUVs = PreviewSceneProxy->GetUseFullPrecisionUVs();
						Mesh.bHighPrecisionTangents = PreviewSceneProxy->GetUseHighPrecisionTangentBasis();
						Mesh.NumVerts = PreviewSceneProxy->GetNumVertices();
						Mesh.NumTris = PreviewSceneProxy->GetNumTriangles();
						Mesh.NumTexCoords = PreviewSceneProxy->GetNumTexCoords();
					}
					else
#endif
					{
						check(!LODRefs.IsEmpty());
						UnwrapParams.Meshes.Reserve(LODRefs.Num());
						for (const TRefCountPtr<const FStaticMeshLODResources>& LODRef : LODRefs)
						{
							UnwrapParams.Meshes.Emplace(*LODRef);
						}
					}

					if (!PCGUnwrapMesh::ValidateParams(UnwrapParams))
					{
						return;
					}

					FRDGBuilder GraphBuilder(RHICmdList);

					{
#if HAS_GPU_STATS && PCG_PROFILING_ENABLED
						UE::RHI::GPUProfiler::FGPUStat* GPUStat = nullptr;
						if (TimingPromise)
						{
							GPUStat = new FPCGGPUTimingStat(TEXT("PCGBakeMeshTerrainSectionMesh"), TEXT("PCG Bake Mesh Terrain Section Mesh"), MoveTemp(*TimingPromise));
							TimingPromise.Reset();
						}
						const ERDGScopeFlags ScopeFlags = GPUStat ? ERDGScopeFlags::Stat : ERDGScopeFlags::None;
						RDG_EVENT_SCOPE_IMPL(GraphBuilder, true, ScopeFlags, GPUStat, TEXT("PCGBakeMeshTerrainSectionMesh"), nullptr);
#else
						RDG_EVENT_SCOPE(GraphBuilder, "PCGBakeMeshTerrainSectionMesh");
#endif // HAS_GPU_STATS && PCG_PROFILING_ENABLED

						// Pooled output; the unwrap pass binds with a clear load action, so empty texels end up (0,0,0,0).
						const FRDGTextureDesc OutputDesc = FRDGTextureDesc::Create2D(UnwrapParams.Resolution, PixelFormat, FClearValueBinding(FLinearColor::Transparent), TexCreate_ShaderResource | TexCreate_RenderTargetable);
						FRDGTextureRef RDGOutput = GraphBuilder.CreateTexture(OutputDesc, TEXT("PCGBakeMeshTerrainSectionMesh.Output"));

						bool bUnwrapAdded = false;
						{
							RDG_EVENT_SCOPE(GraphBuilder, "UnwrapMesh");
							bUnwrapAdded = PCGUnwrapMesh::AddUnwrapMeshPass(GraphBuilder, RDGOutput, UnwrapParams);
						}

						if (bUnwrapAdded)
						{
							RDG_EVENT_SCOPE(GraphBuilder, "Dilate");
							PCGDilate::AddDilatePass(GraphBuilder, RDGOutput, PaddingIterations, bRenormalizePadding);

							LocalContext->BakeContext.OutputTextureHandle = GraphBuilder.ConvertToExternalTexture(RDGOutput);
							GraphBuilder.SetTextureAccessFinal(RDGOutput, ERHIAccess::SRVMask);
						}
						else
						{
							PCGLog::LogErrorOnGraph(LOCTEXT("UnwrapPassFailed", "Failed to add unwrap mesh pass."), LocalContext);
						}
					}

					GraphBuilder.Execute();
				});

			SharedContext.bEnqueuedRenderCommand = true;
			return { .bComplete = false };
		}

		// Render command finished. No handle means the unwrap failed (already logged).
		if (!SharedContext.OutputTextureHandle)
		{
			return { .bComplete = true };
		}

		if (!SharedContext.OutputTextureData)
		{
			SharedContext.OutputTextureData = FPCGContext::NewObject_AnyThread<UPCGTextureData>(Context);
			// Local surface [-1,1] spans 2 units; use max resolution to avoid dropping texels on non-square output.
			SharedContext.OutputTextureData->TexelSize = 2.0f / FMath::Max3(1, BakeParams.Resolution.X, BakeParams.Resolution.Y);
		}

		const bool bInitialized = SharedContext.OutputTextureData->Initialize(SharedContext.OutputTextureHandle, /*InTextureIndex=*/0, FTransform::Identity);
		if (!bInitialized)
		{
			Context->PauseUntilNextFrame();
			return { .bComplete = false };
		}

		return { .bComplete = true, .OutputData = SharedContext.OutputTextureData.Get() };
	}
}

bool FPCGBakeMeshTerrainSectionMeshElement::ExecuteInternal(FPCGContext* InContext) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPCGBakeMeshTerrainSectionMeshElement::ExecuteInternal);
	check(InContext);

	FPCGBakeMeshTerrainSectionMeshContext* Context = static_cast<FPCGBakeMeshTerrainSectionMeshContext*>(InContext);
	const UPCGBakeMeshTerrainSectionMeshSettings* Settings = Context->GetInputSettings<UPCGBakeMeshTerrainSectionMeshSettings>();
	check(Settings);

	const TArray<FPCGTaggedData> Inputs = Context->InputData.GetInputsByPin(PCGPinConstants::DefaultInputLabel);
	if (Inputs.IsEmpty())
	{
		return true;
	}

	if (Inputs.Num() > 1)
	{
		PCGLog::InputOutput::LogFirstInputOnlyWarning(PCGPinConstants::DefaultInputLabel, Context);
	}

	const UPCGMeshTerrainSectionData* SectionData = Cast<UPCGMeshTerrainSectionData>(Inputs[0].Data.Get());
	if (!SectionData)
	{
		return true;
	}

	const PCGBakeMeshTerrainSectionMesh::FBakeResult Result = PCGBakeMeshTerrainSectionMesh::BakeMeshTerrainSection(Context, Context->BakeContext, SectionData, Settings->BakeParams);

	if (Result.OutputData)
	{
		FPCGTaggedData& Output = Context->OutputData.TaggedData.Emplace_GetRef();
		Output.Data = Result.OutputData;
		Output.Pin = PCGPinConstants::DefaultOutputLabel;
	}

	return Result.bComplete;
}

} // namespace UE::MeshPartition

#undef LOCTEXT_NAMESPACE
