// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Compute/PCGMeshTerrainTileAnalysisDataInterface.h"

#include "PCGContext.h"
#include "PCGMeshPartitionInteropModule.h"
#include "PCGPin.h"
#include "PCGUnwrapMesh.h"
#include "Compute/PCGComputeCommon.h"
#include "Compute/PCGComputeKernel.h"
#include "Compute/PCGDataBinding.h"
#include "Compute/PCGDataDescription.h"
#include "Data/PCGMeshTerrainSectionData.h"
#include "Data/PCGTexture2DArrayData.h"

#include "MeshPartitionCompiledSection.h"

#if WITH_EDITOR
#include "MeshPartitionPreviewComponents.h"
#include "MeshPartitionPreviewSceneProxy.h"
#include "MeshPartitionPreviewSection.h"
#endif

#include "RenderGraphBuilder.h"
#include "RenderGraphResources.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "ShaderCompilerCore.h"
#include "ShaderParameterMetadataBuilder.h"
#include "StaticMeshResources.h"
#include "SystemTextures.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "Containers/Ticker.h"
#include "Misc/App.h"
#include "ComputeFramework/ShaderParamTypeDefinition.h"
#include "UObject/UObjectGlobals.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(PCGMeshTerrainTileAnalysisDataInterface)

#define LOCTEXT_NAMESPACE "PCGMeshTerrainTileAnalysisDataInterface"

namespace UE::MeshPartition
{

UComputeDataProvider* UPCGMeshTerrainTileAnalysisDataInterface::CreateDataProvider() const
{
	return NewObject<UPCGMeshTerrainTileAnalysisDataProvider>();
}

const TCHAR* UPCGMeshTerrainTileAnalysisDataInterface::GetClassName() const
{
	return TEXT("PCGMeshTerrainTileAnalysis");
}

void UPCGMeshTerrainTileAnalysisDataInterface::GetSupportedOutputs(TArray<FShaderFunctionDefinition>& OutFunctions) const
{
	PCGMeshTerrainSampler::GetSectionLayoutFunctions(TEXT(""), OutFunctions);

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("GetNumSections"))
		.AddReturnType(EShaderFundamentalType::Uint);

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("FindSection"))
		.AddReturnType(EShaderFundamentalType::Uint)
		.AddParam(EShaderFundamentalType::Uint); // InTileIndex

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("LoadPosition"))
		.AddReturnType(EShaderFundamentalType::Float, 4)
		.AddParam(EShaderFundamentalType::Int, 2) // InTexel
		.AddParam(EShaderFundamentalType::Uint); // InSection
}

BEGIN_SHADER_PARAMETER_STRUCT(FPCGMeshTerrainTileAnalysisDataInterfaceParameters,)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2DArray, Positions)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, Sections)
	SHADER_PARAMETER(uint32, NumSections)
END_SHADER_PARAMETER_STRUCT()

void UPCGMeshTerrainTileAnalysisDataInterface::GetShaderParameters(const TCHAR* UID, FShaderParametersMetadataBuilder& InOutBuilder, FShaderParametersMetadataAllocations& InOutAllocations) const
{
	InOutBuilder.AddNestedStruct<FPCGMeshTerrainTileAnalysisDataInterfaceParameters>(UID);
}

void UPCGMeshTerrainTileAnalysisDataInterface::GetHLSL(FString& OutHLSL, const FString& InDataInterfaceName) const
{
	const FString Source = TEXT(
		"Texture2DArray<float4> {DataInterfaceName}_Positions;\n"
		"ByteAddressBuffer {DataInterfaceName}_Sections;\n"
		"uint {DataInterfaceName}_NumSections;\n"
		"\n"
		"uint GetNumSections_{DataInterfaceName}() { return {DataInterfaceName}_NumSections; }\n"
		"float4 LoadPosition_{DataInterfaceName}(int2 Texel, uint Section) { return {DataInterfaceName}_Positions.Load(int4(Texel, Section, 0)); }\n");
	OutHLSL += Source.Replace(TEXT("{DataInterfaceName}"), *InDataInterfaceName);
	OutHLSL += PCGMeshTerrainSampler::GetSectionLayoutHLSL(TEXT(""), InDataInterfaceName, TEXT("Sections"));

	// Tile offsets increase with the section index, so the owner of a tile is the last section whose offset does not exceed it.
	const FString FindSection = TEXT(
		"uint FindSection_{DataInterfaceName}(uint TileIndex)\n"
		"{\n"
		"	uint Low = 0u;\n"
		"	uint High = {DataInterfaceName}_NumSections;\n"
		"	while (High - Low > 1u)\n"
		"	{\n"
		"		const uint Middle = (Low + High) / 2u;\n"
		"		if (GetTileOffset_{DataInterfaceName}(Middle) <= TileIndex)\n"
		"		{\n"
		"			Low = Middle;\n"
		"		}\n"
		"		else\n"
		"		{\n"
		"			High = Middle;\n"
		"		}\n"
		"	}\n"
		"	return Low;\n"
		"}\n");
	OutHLSL += FindSection.Replace(TEXT("{DataInterfaceName}"), *InDataInterfaceName);
}

void UPCGMeshTerrainTileAnalysisDataProvider::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	UPCGMeshTerrainTileAnalysisDataProvider* This = CastChecked<UPCGMeshTerrainTileAnalysisDataProvider>(InThis);

	for (PCGMeshTerrainTileAnalysis::FSectionSource& Source : This->Sources)
	{
		for (PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : Source.StaticMeshes)
		{
			Collector.AddReferencedObject(PinnedMesh.Mesh);
		}
#if WITH_EDITOR
		Collector.AddReferencedObject(Source.PreviewComponent);
#endif
	}

	Super::AddReferencedObjects(InThis, Collector);
}

bool UPCGMeshTerrainTileAnalysisDataProvider::PerformPreExecuteReadbacks_GameThread(UPCGDataBinding* InBinding)
{
	if (bComplete)
	{
		return true;
	}

	const UPCGComputeKernel* Kernel = GetProducerKernel();
	FPCGContext::FSharedContext<FPCGContext> SharedContext(InBinding->GetContextHandle());
	const TArray<int32> InputIndices = InBinding->GetPinInputDataIndices(Kernel, PCGPinConstants::DefaultInputLabel);

	auto GetSectionActor = [InBinding](int32 InInputIndex) -> AActor*
	{
		const UPCGMeshTerrainSectionData* Section = Cast<UPCGMeshTerrainSectionData>(InBinding->GetInputDataCollection().TaggedData[InInputIndex].Data);
		return Section ? Section->GetSectionActor() : nullptr;
	};

	if (!FApp::CanEverRender() || InputIndices.IsEmpty())
	{
		bComplete = true;
		return true;
	}

	if (!bHasLayout)
	{
		Layout = PCGMeshTerrainSampler::ComputeSamplerLayout(InBinding, Kernel, /*bLogErrors=*/true);
		Sources.SetNum(Layout.Sections.Num());
		bHasLayout = true;
	}

	bool bAllSourcesComplete = true;

	for (int32 SectionIndex = 0; SectionIndex < Sources.Num(); ++SectionIndex)
	{
		PCGMeshTerrainTileAnalysis::FSectionSource& Source = Sources[SectionIndex];

		if (!Source.bComplete)
		{
			bAllSourcesComplete &= PrepareSectionSource(SharedContext.Get(), Kernel->GetSettings(), GetSectionActor(Layout.Sections[SectionIndex].InputDataIndex), Source);
		}
	}

	bComplete = bAllSourcesComplete;
	return bComplete;
}

bool UPCGMeshTerrainTileAnalysisDataProvider::PrepareSectionSource(const FPCGContext* InContext, const UPCGSettings* InSettings, AActor* InActor, PCGMeshTerrainTileAnalysis::FSectionSource& InOutSource)
{
	// A slice without a source stays cleared, so its section produces no points.
	if (!InActor)
	{
		InOutSource.bComplete = true;
		return true;
	}

	// Resolve the source meshes. Either the section's static meshes or, for preview sections without any, the preview mesh component.
	if (!InOutSource.bSourceMeshSelected)
	{
		auto CollectNonNullMeshes = [&InOutSource](TConstArrayView<TObjectPtr<UStaticMesh>> Meshes)
		{
			for (const TObjectPtr<UStaticMesh>& Mesh : Meshes)
			{
				if (Mesh)
				{
					InOutSource.StaticMeshes.Add({ .Mesh = Mesh });
				}
			}
		};

		if (ACompiledSection* Compiled = Cast<ACompiledSection>(InActor))
		{
			CollectNonNullMeshes(Compiled->GetStaticMeshes());
		}
#if WITH_EDITOR
		else if (APreviewSection* Preview = Cast<APreviewSection>(InActor))
		{
			CollectNonNullMeshes(Preview->GetMeshes());

			if (InOutSource.StaticMeshes.IsEmpty())
			{
				UPreviewMeshComponent* Component = Preview->GetPreviewMeshComponent();
				TSharedPtr<const FMeshData> PreviewMeshData = Component ? Component->GetMeshData() : nullptr;

				if (PreviewMeshData.IsValid() && PreviewMeshData->VertexCount() > 0)
				{
					InOutSource.PreviewComponent = Component;
				}
			}
		}
#endif

		bool bHasAnySource = !InOutSource.StaticMeshes.IsEmpty();
#if WITH_EDITOR
		bHasAnySource |= InOutSource.PreviewComponent != nullptr;
#endif

		if (!bHasAnySource)
		{
			UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' has no mesh source available; nothing to sample.", *InActor->GetName());
			InOutSource.bComplete = true;
			return true;
		}

		InOutSource.bSourceMeshSelected = true;
	}

#if WITH_EDITOR
	if (InOutSource.PreviewComponent)
	{
		TSharedPtr<const FMeshData> PreviewMeshData = InOutSource.PreviewComponent->GetMeshData();
		if (!PreviewMeshData.IsValid())
		{
			InOutSource.bComplete = true;
			return true;
		}

		const uint32 NumTris = static_cast<uint32>(PreviewMeshData->TriangleCount());
		const uint32 NumTexCoords = static_cast<uint32>(PreviewMeshData->GetNumUVChannels());

		if (NumTris == 0)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("PreviewZeroTris", "Section '{0}' preview mesh has zero triangles."), FText::FromString(InActor->GetName())));
			InOutSource.bComplete = true;
			return true;
		}
		else if (NumTexCoords == 0)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("PreviewNoUVs", "Section '{0}' preview mesh has no UV channels."), FText::FromString(InActor->GetName())));
			InOutSource.bComplete = true;
			return true;
		}

		FMegaMeshCustomPreviewSceneProxy* PreviewSceneProxy = InOutSource.PreviewComponent->GetCustomSceneProxy();
		if (!PreviewSceneProxy)
		{
			UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' preview mesh component has no scene proxy yet; deferring.", *InActor->GetName());
			return false;
		}

		// Scene proxies are deleted by render commands queued from the game thread, so the proxy is still alive when this command runs but may be gone by the time the compute graph draws the unwrap. Take references to its buffers here.
		InOutSource.PreviewMeshBuffers = MakeShared<PCGUnwrapMesh::FUnwrapMeshBuffers, ESPMode::ThreadSafe>();
		ENQUEUE_RENDER_COMMAND(PCGMeshTerrainCapturePreviewBuffers)([PreviewSceneProxy, MeshBuffers = InOutSource.PreviewMeshBuffers](FRHICommandListImmediate& RHICmdList)
		{
			MeshBuffers->PositionBufferRHI = PreviewSceneProxy->GetPositionVertexBufferRHI();
			MeshBuffers->TexCoordBufferRHI = PreviewSceneProxy->GetTexCoordVertexBufferRHI();
			MeshBuffers->IndexBufferRHI = PreviewSceneProxy->GetIndexBufferRHI();
			MeshBuffers->bFullPrecisionUVs = PreviewSceneProxy->GetUseFullPrecisionUVs();
			MeshBuffers->NumVerts = PreviewSceneProxy->GetNumVertices();
			MeshBuffers->NumTris = PreviewSceneProxy->GetNumTriangles();
			MeshBuffers->NumTexCoords = PreviewSceneProxy->GetNumTexCoords();
		});

		InOutSource.bComplete = true;
		return true;
	}
#endif

	for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : InOutSource.StaticMeshes)
	{
		UStaticMesh* Mesh = PinnedMesh.Mesh.Get();
		if (!Mesh)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("MeshDestroyed", "A static mesh of section '{0}' was destroyed before it could be sampled."), FText::FromString(InActor->GetName())));
			InOutSource.bComplete = true;
			return true;
		}

#if WITH_EDITOR
		if (Mesh->IsCompiling())
		{
			UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls' is still compiling; deferring.", *InActor->GetName(), *Mesh->GetName());
			return false;
		}
#endif
	}

	// Pin LOD0 resident on the streamer until the compute graph has drawn the unwrap. The saved values are restored when transient resources are released.
	if (!InOutSource.bPinnedLOD0)
	{
		for (PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : InOutSource.StaticMeshes)
		{
			PinnedMesh.bPrevForceMipsResident = PinnedMesh.Mesh->bForceMiplevelsToBeResident;
			PinnedMesh.Mesh->bForceMiplevelsToBeResident = true;
		}
		InOutSource.bPinnedLOD0 = true;
	}

	for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : InOutSource.StaticMeshes)
	{
		UStaticMesh* Mesh = PinnedMesh.Mesh.Get();

		if (Mesh->HasPendingInitOrStreaming())
		{
			UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls' has GPU resources still initializing or streaming; deferring.", *InActor->GetName(), *Mesh->GetName());
			return false;
		}

		// Meshes without render data are reported by the validation below.
		if (const FStaticMeshRenderData* RenderData = Mesh->GetRenderData(); RenderData && !RenderData->LODResources.IsEmpty())
		{
			const int32 CurrentFirstLOD = RenderData->GetCurrentFirstLODIdx(/*MinLODIdx=*/0);
			if (CurrentFirstLOD != 0)
			{
				UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Section '%ls' static mesh '%ls': LOD0 not resident yet (current first LOD=%d); deferring.", *InActor->GetName(), *Mesh->GetName(), CurrentFirstLOD);
				return false;
			}
		}
	}

	// Every mesh must be valid. Unwrapping the rest would leave a hole in the surface that reads as uncovered.
	TArray<TRefCountPtr<const FStaticMeshLODResources>> ValidLODs;
	ValidLODs.Reserve(InOutSource.StaticMeshes.Num());
	for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : InOutSource.StaticMeshes)
	{
		UStaticMesh* Mesh = PinnedMesh.Mesh.Get();

		const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
		if (!RenderData || RenderData->LODResources.IsEmpty())
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("NoRenderData", "Static mesh '{0}' has no render data."), FText::FromName(Mesh->GetFName())));
			break;
		}

		const FStaticMeshLODResources& LOD = RenderData->LODResources[0];
		if (LOD.GetNumTriangles() == 0)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("ZeroTris", "Static mesh '{0}' LOD0 has zero triangles (Nanite coarse fallback may be missing)."), FText::FromName(Mesh->GetFName())));
			break;
		}
		else if (LOD.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords() == 0)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("NoUVs", "Static mesh '{0}' has no UV channels."), FText::FromName(Mesh->GetFName())));
			break;
		}
		// A non-resident or stripped LOD can report triangles in its metadata while its vertex buffer GPU storage is empty.
		else if (LOD.GetNumVertices() == 0 || LOD.BuffersSize == 0)
		{
			PCG_KERNEL_VALIDATION_ERR(InContext, InSettings, FText::Format(LOCTEXT("LODNotResident", "Static mesh '{0}' LOD0 buffers are not resident (NumVerts={1}, BuffersSize={2}). Likely streamed-out or stripped."), FText::FromName(Mesh->GetFName()), LOD.GetNumVertices(), LOD.BuffersSize));
			break;
		}

		ValidLODs.Emplace(&LOD);
	}

	if (ValidLODs.Num() == InOutSource.StaticMeshes.Num())
	{
		InOutSource.LODResources = MoveTemp(ValidLODs);
	}

	InOutSource.bComplete = true;
	return true;
}

void UPCGMeshTerrainTileAnalysisDataProvider::ReleaseTransientResources(const TCHAR* InReason)
{
	for (const PCGMeshTerrainTileAnalysis::FSectionSource& Source : Sources)
	{
		if (!Source.bPinnedLOD0)
		{
			continue;
		}

		for (const PCGMeshTerrainHelpers::FPinnedMesh& PinnedMesh : Source.StaticMeshes)
		{
			// Only restore if the flag is still set. If something else explicitly unpinned the mesh while we were using it, preserve that intent rather than re-pinning.
			UStaticMesh* Mesh = PinnedMesh.Mesh.Get();
			if (Mesh && Mesh->bForceMiplevelsToBeResident)
			{
				Mesh->bForceMiplevelsToBeResident = PinnedMesh.bPrevForceMipsResident;
			}
		}
	}

	Layout = {};
	Sources.Reset();
	bHasLayout = false;
	bComplete = false;
}

void UPCGMeshTerrainTileAnalysisDataProvider::Reset()
{
	ReleaseTransientResources();
	Super::Reset();
}

void UPCGMeshTerrainTileAnalysisDataProvider::BeginDestroy()
{
	ReleaseTransientResources();
	Super::BeginDestroy();
}

FComputeDataProviderRenderProxy* UPCGMeshTerrainTileAnalysisDataProvider::GetRenderProxy()
{
	return new FPCGMeshTerrainTileAnalysisDataProviderProxy(*this);
}

FPCGMeshTerrainTileAnalysisDataProviderProxy::FPCGMeshTerrainTileAnalysisDataProviderProxy(UPCGMeshTerrainTileAnalysisDataProvider& Provider)
	: Layout(Provider.Layout)
	, ExportMode(Provider.GetExportMode())
	, PinDesc(Provider.GetPinDescription())
	, OutputPinLabel(Provider.GetOutputPinLabel())
	, OutputPinLabelAlias(Provider.GetOutputPinLabelAlias())
	, OriginatingGenerationCount(Provider.GetGenerationCounter())
	, DataProviderWeakPtr_GT(&Provider)
{
	LODResources.Reserve(Provider.Sources.Num());
#if WITH_EDITOR
	PreviewMeshBuffers.Reserve(Provider.Sources.Num());
#endif

	for (const PCGMeshTerrainTileAnalysis::FSectionSource& Source : Provider.Sources)
	{
		LODResources.Add(Source.LODResources);
#if WITH_EDITOR
		PreviewMeshBuffers.Add(Source.PreviewMeshBuffers);
#endif
	}
}

bool FPCGMeshTerrainTileAnalysisDataProviderProxy::IsValid(const FValidationData& InValidationData) const
{
	return InValidationData.ParameterStructSize == sizeof(FParameters);
}

void FPCGMeshTerrainTileAnalysisDataProviderProxy::AllocateResources(FRDGBuilder& GraphBuilder, const FAllocationData& InAllocationData)
{
	TArray<uint32> PackedSectionLayouts = PCGMeshTerrainSampler::PackSectionLayouts(Layout);

	if (PackedSectionLayouts.IsEmpty())
	{
		PackedSectionLayouts.SetNumZeroed(PCGMeshTerrainSampler::PackedSectionLayoutStride);
	}

	SectionsSRV = GraphBuilder.CreateSRV(CreateByteAddressBuffer(GraphBuilder, TEXT("PCGMeshTerrainTileAnalysis.Sections"), MakeConstArrayView(PackedSectionLayouts)));

	// Without a description there is no texture to export. No tiles are described either, so no analysis group reads the dummy.
	const FPCGDataDesc* PositionsDesc = PinDesc && !PinDesc->GetDataDescriptions().IsEmpty() ? &PinDesc->GetDataDescriptions()[0] : nullptr;
	if (!PositionsDesc)
	{
		PositionsRDG = GSystemTextures.GetBlackArrayDummy(GraphBuilder);

		if (ExportMode != EPCGExportMode::NoExport)
		{
			ExportPositions(nullptr);
		}

		return;
	}

	// The unwraps draw straight into the exported texture and the analysis kernel only reads it, so it never needs a UAV.
	// Each section is drawn into its own slice, which needs a render target view per slice.
	const FRDGTextureDesc Desc = FRDGTextureDesc::Create2DArray(
		FIntPoint(PositionsDesc->GetElementCount().X, PositionsDesc->GetElementCount().Y),
		PCGComputeHelpers::GetPixelFormatFromPCGRenderTargetFormat(PositionsDesc->GetRenderTargetFormat()),
		FClearValueBinding(FLinearColor::Transparent),
		TexCreate_ShaderResource | TexCreate_RenderTargetable | TexCreate_TargetArraySlicesIndependently,
		PositionsDesc->GetTextureArraySize());
	PositionsRDG = GraphBuilder.CreateTexture(Desc, TEXT("PCGMeshTerrainTileAnalysis.Positions"));

	RDG_EVENT_SCOPE(GraphBuilder, "PCGMeshTerrainUnwrap");

	// Texels outside the UV charts, outside a section smaller than its slice, and in the slices of sections without a mesh stay (0,0,0,0) and read as uncovered.
	FRDGTextureClearInfo ClearInfo;
	ClearInfo.NumSlices = Desc.ArraySize;
	AddClearRenderTargetPass(GraphBuilder, PositionsRDG, ClearInfo);

	// Nothing is drawn unless the description still matches the layout. An empty layout is described by a single texel, and a section actor that became invalid after the layout was computed leaves the description with fewer slices, which no longer line up with the layout's sections.
	const int32 NumSections = Layout.SliceResolution == Desc.Extent && Layout.Sections.Num() == Desc.ArraySize ? Layout.Sections.Num() : 0;

	for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
	{
		PCGUnwrapMesh::FUnwrapParams UnwrapParams;

#if WITH_EDITOR
		if (PreviewMeshBuffers[SectionIndex])
		{
			UnwrapParams.Meshes.Add(*PreviewMeshBuffers[SectionIndex]);
		}
		else
#endif
		{
			UnwrapParams.Meshes.Reserve(LODResources[SectionIndex].Num());
			for (const TRefCountPtr<const FStaticMeshLODResources>& LOD : LODResources[SectionIndex])
			{
				UnwrapParams.Meshes.Emplace(*LOD);
			}
		}

		if (UnwrapParams.Meshes.IsEmpty() || !PCGUnwrapMesh::ValidateParams(UnwrapParams))
		{
			continue;
		}

		const PCGMeshTerrainSampler::FSectionLayout& Section = Layout.Sections[SectionIndex];
		UnwrapParams.Attribute = PCGUnwrapMesh::EMeshAttribute::LocalPosition;
		// The section occupies the low corner of its slice, so its texels keep the coordinates they would have in a texture of its own.
		UnwrapParams.Resolution = Section.Resolution;
		UnwrapParams.PositionOffset = Section.PositionOffset;
		UnwrapParams.OutputArraySlice = static_cast<int16>(SectionIndex);
		UnwrapParams.bClearOutput = false;
		PCGUnwrapMesh::AddUnwrapMeshPass(GraphBuilder, PositionsRDG, UnwrapParams);
	}

	if (ExportMode != EPCGExportMode::NoExport)
	{
		ExportPositions(GraphBuilder.ConvertToExternalTexture(PositionsRDG));
	}
}

void FPCGMeshTerrainTileAnalysisDataProviderProxy::ExportPositions(TRefCountPtr<IPooledRenderTarget> ExportedPositions) const
{
	ExecuteOnGameThread(UE_SOURCE_LOCATION, [ExportedPositions = MoveTemp(ExportedPositions), DataProviderWeakPtr = DataProviderWeakPtr_GT, PinDesc = PinDesc, ExportMode = ExportMode, OutputPinLabel = OutputPinLabel, OutputPinLabelAlias = OutputPinLabelAlias, GenerationCount = OriginatingGenerationCount]()
	{
		// A graph cancellation can destroy the provider before this runs.
		UPCGMeshTerrainTileAnalysisDataProvider* DataProvider = DataProviderWeakPtr.Get();
		if (!DataProvider || DataProvider->GetGenerationCounter() != GenerationCount)
		{
			return;
		}

		UPCGDataBinding* Binding = DataProvider->GetDataBinding();
		if (ExportedPositions && Binding && PinDesc && !PinDesc->GetDataDescriptions().IsEmpty())
		{
			const FPCGDataDesc& PositionsDesc = PinDesc->GetDataDescriptions()[0];

			FPCGTexture2DArrayDataInitParams InitParams;
			InitParams.Transform = PositionsDesc.GetTextureTransform();
			InitParams.Filter = PositionsDesc.GetTextureFilter();

			UPCGTexture2DArrayData* ExportedData = NewObject<UPCGTexture2DArrayData>();
			ExportedData->Initialize(ExportedPositions, InitParams);

			Binding->ReceiveDataFromGPU_GameThread(ExportedData, DataProvider->GetProducerSettings(), ExportMode, OutputPinLabel, OutputPinLabelAlias, PositionsDesc);
		}

		DataProvider->OnDataExported_GameThread().Broadcast();
	});
}

void FPCGMeshTerrainTileAnalysisDataProviderProxy::GatherDispatchData(const FDispatchData& InDispatchData)
{
	const TStridedView<FParameters> ParameterArray = MakeStridedParameterView<FParameters>(InDispatchData);
	for (FParameters& Parameters : ParameterArray)
	{
		Parameters.Positions = PositionsRDG;
		Parameters.Sections = SectionsSRV;
		Parameters.NumSections = static_cast<uint32>(Layout.Sections.Num());
	}
}
}

#undef LOCTEXT_NAMESPACE
