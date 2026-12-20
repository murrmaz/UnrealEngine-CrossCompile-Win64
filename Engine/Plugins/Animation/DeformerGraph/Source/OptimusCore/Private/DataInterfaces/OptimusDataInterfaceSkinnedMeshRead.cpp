// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "OptimusDataInterfaceSkinnedMeshRead.h"
#include "OptimusHostInterfaces.h"

#include "Components/ComponentInterfaces.h"
#include "Components/SkinnedMeshComponent.h"
#include "ComputeFramework/ShaderParamTypeDefinition.h"
#include "OptimusDataDomain.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "ShaderCompilerCore.h"
#include "ShaderParameterMetadataBuilder.h"
#include "SkeletalMeshDeformerHelpers.h"
#include "SkeletalRenderPublic.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "OptimusDeformerInstance.h"
#include "OptimusSkinnedMeshTrackingExtension.h"
#include "Animation/MeshDeformerInstance.h"
#include "ComputeFramework/ComputeKernelPermutationSet.h"


#include UE_INLINE_GENERATED_CPP_BY_NAME(OptimusDataInterfaceSkinnedMeshRead)

FString UOptimusSkinnedMeshReadDataInterface::GetDisplayName() const
{
	return TEXT("Read Skinned Mesh");
}

FName UOptimusSkinnedMeshReadDataInterface::GetCategory() const
{
	return CategoryName::DataInterfaces;
}

TArray<FOptimusCDIPinDefinition> UOptimusSkinnedMeshReadDataInterface::GetPinDefinitions() const
{
	TArray<FOptimusCDIPinDefinition> Defs;
	Defs.Add({ "Position", "ReadPosition", Optimus::DomainName::Vertex, "ReadNumVertices" });
	Defs.Add({ "TangentX", "ReadTangentX", Optimus::DomainName::Vertex, "ReadNumVertices" });
	Defs.Add({ "TangentZ", "ReadTangentZ", Optimus::DomainName::Vertex, "ReadNumVertices" });
	Defs.Add({ "Color", "ReadColor", Optimus::DomainName::Vertex, "ReadNumVertices" });
	return Defs;
}


TSubclassOf<UActorComponent> UOptimusSkinnedMeshReadDataInterface::GetRequiredComponentClass() const
{
	return USkinnedMeshComponent::StaticClass();
}

// Should be kept in sync with GetSupportedInput
enum class ESkinnedMeshReadDataInterfaceInputSelectorMask : uint64
{
	NumVertices = 1 << 0,
	Position = 1 << 1,
	TangentX = 1 << 2,
	TangentZ = 1 << 3,
	Color = 1 << 4,
};
ENUM_CLASS_FLAGS(ESkinnedMeshReadDataInterfaceInputSelectorMask);

void UOptimusSkinnedMeshReadDataInterface::GetSupportedInputs(TArray<FShaderFunctionDefinition>& OutFunctions) const
{
	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("ReadNumVertices"))
		.AddReturnType(EShaderFundamentalType::Uint);
	
	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("ReadPosition"))
		.AddReturnType(EShaderFundamentalType::Float, 3)
		.AddParam(EShaderFundamentalType::Uint);

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("ReadTangentX"))
		.AddReturnType(EShaderFundamentalType::Float, 4)
		.AddParam(EShaderFundamentalType::Uint);

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("ReadTangentZ"))
		.AddReturnType(EShaderFundamentalType::Float, 4)
		.AddParam(EShaderFundamentalType::Uint);

	OutFunctions.AddDefaulted_GetRef()
		.SetName(TEXT("ReadColor"))
		.AddReturnType(EShaderFundamentalType::Float, 4)
		.AddParam(EShaderFundamentalType::Uint);
}

void UOptimusSkinnedMeshReadDataInterface::GetShaderParameters(TCHAR const* UID, FShaderParametersMetadataBuilder& InOutBuilder, FShaderParametersMetadataAllocations& InOutAllocations) const
{
	InOutBuilder.AddNestedStruct<FSkinnedMeshReadDataInterfaceParameters>(UID);
}

TCHAR const* UOptimusSkinnedMeshReadDataInterface::TemplateFilePath = TEXT("/Plugin/Optimus/Private/DataInterfaceSkinnedMeshRead.ush");

TCHAR const* UOptimusSkinnedMeshReadDataInterface::GetShaderVirtualPath() const
{
	return TemplateFilePath;
}

void UOptimusSkinnedMeshReadDataInterface::GetShaderHash(FString& InOutKey) const
{
	GetShaderFileHashPlatformInvariant(TemplateFilePath).AppendString(InOutKey);
}

void UOptimusSkinnedMeshReadDataInterface::GetHLSL(FString& OutHLSL, FString const& InDataInterfaceName) const
{
	TMap<FString, FStringFormatArg> TemplateArgs =
	{
		{ TEXT("DataInterfaceName"), InDataInterfaceName },
	};

	FString TemplateFile;
	LoadShaderSourceFile(TemplateFilePath, EShaderPlatform::SP_PCD3D_SM5, &TemplateFile, nullptr);
	OutHLSL += FString::Format(*TemplateFile, TemplateArgs);
}

void UOptimusSkinnedMeshReadDataInterface::GetDefines(FComputeKernelDefinitionSet& OutDefinitionSet) const
{
	OutDefinitionSet.Defines.Add(FComputeKernelDefinition(
		TEXT("OPTIMUS_SKINNED_MESH_READ_POSITION"),
		FString::FromInt(static_cast<uint32>(EMeshDeformerOutputBuffer::SkinnedMeshPosition))));
	OutDefinitionSet.Defines.Add(FComputeKernelDefinition(
		TEXT("OPTIMUS_SKINNED_MESH_READ_TANGENTS"),
		FString::FromInt(static_cast<uint32>(EMeshDeformerOutputBuffer::SkinnedMeshTangents))));
	OutDefinitionSet.Defines.Add(FComputeKernelDefinition(
		TEXT("OPTIMUS_SKINNED_MESH_READ_COLOR"),
		FString::FromInt(static_cast<uint32>(EMeshDeformerOutputBuffer::SkinnedMeshVertexColor))));
}

UComputeDataProvider* UOptimusSkinnedMeshReadDataInterface::CreateDataProvider(TObjectPtr<UObject> InBinding, uint64 InInputMask, uint64 InOutputMask) const
{
	UOptimusSkinnedMeshReadDataProvider* Provider = NewObject<UOptimusSkinnedMeshReadDataProvider>();
	Provider->SkinnedMesh = InBinding;
	Provider->InputMask = InInputMask;
	return Provider;
}

FComputeDataProviderRenderProxy* UOptimusSkinnedMeshReadDataProvider::GetRenderProxy()
{
	bool bIsPrimary = true;
	FName ExecGroup;
	FOptimusGraphInvocation Invocation;

	if (WeakDeformerInstance.IsValid())
	{
		UOptimusDeformerInstance* Instance = WeakDeformerInstance.Get();
		bIsPrimary = (SkinnedMesh.Get() == Instance->GetHost());
		ExecGroup = Instance->CurrentExecutionGroupName;
		Invocation = Instance->CurrentGraphInvocation;
	}

	ISkinnedMeshComponent* SkinnedMeshComponent = Optimus::GetSkinnedMesh(SkinnedMesh.Get());
	return new FOptimusSkinnedMeshReadDataProviderProxy(SkinnedMeshComponent, InputMask, bIsPrimary, ExecGroup, Invocation);
}

void UOptimusSkinnedMeshReadDataProvider::SetDeformerInstance(UOptimusDeformerInstance* InInstance)
{
	WeakDeformerInstance = InInstance;
}

FOptimusSkinnedMeshReadDataProviderProxy::FOptimusSkinnedMeshReadDataProviderProxy(
	ISkinnedMeshComponent* InSkinnedMeshComponent,
	uint64 InInputMask,
	bool bInIsPrimaryComponent,
	FName InReaderExecutionGroup,
	FOptimusGraphInvocation InReader)
{
	IPrimitiveComponent* PrimitiveComponent = InSkinnedMeshComponent ? InSkinnedMeshComponent->GetPrimitiveComponentInterface() : nullptr;
	if (PrimitiveComponent && PrimitiveComponent->IsRegistered())
	{
		SceneInterface = PrimitiveComponent->GetScene();
		ComponentId = PrimitiveComponent->GetPrimitiveSceneId();
	}
	InputMask = InInputMask;
	bIsPrimaryComponent = bInIsPrimaryComponent;
	ReaderExecutionGroup = InReaderExecutionGroup;
	Reader = InReader;
}

bool FOptimusSkinnedMeshReadDataProviderProxy::IsValid(FValidationData const& InValidationData) const
{
	if (InValidationData.ParameterStructSize != sizeof(FParameters))
	{
		return false;
	}

	FSkeletalMeshObject* SkeletalMeshObject = FSkeletalMeshDeformerHelpers::GetSkeletalMeshObject(SceneInterface, ComponentId);
	if (!SkeletalMeshObject)
	{
		return false;
	}

	if (FSkeletalMeshDeformerHelpers::GetIndexOfFirstAvailableSection(SkeletalMeshObject, SkeletalMeshObject->GetLOD()) == INDEX_NONE)
	{
		return false;
	}

	return true;
}

void FOptimusSkinnedMeshReadDataProviderProxy::AllocateResources(FRDGBuilder& GraphBuilder, FAllocationData const& InAllocationData)
{
	FSkeletalMeshObject* SkeletalMeshObject = FSkeletalMeshDeformerHelpers::GetSkeletalMeshObject(SceneInterface, ComponentId);

	// The graph allocates every provider, including ones no validated kernel reads, so an unused provider can have no mesh object.
	if (!SkeletalMeshObject)
	{
		return;
	}

	const int32 LodIndex = SkeletalMeshObject->GetLOD();
	FSkeletalMeshRenderData const& SkeletalMeshRenderData = SkeletalMeshObject->GetSkeletalMeshRenderData();
	FSkeletalMeshLODRenderData const* LodRenderData = &SkeletalMeshRenderData.LODRenderData[LodIndex];
	
	TangentsSRV = LodRenderData->StaticVertexBuffers.StaticMeshVertexBuffer.GetOrCreateTangentsSRV(GraphBuilder.RHICmdList);
	
	// Color SRV is either created by default or not available at all
	ColorsSRV = LodRenderData->StaticVertexBuffers.ColorVertexBuffer.GetColorComponentsSRV();

	// OpenGL ES does not support writing to RGBA16_SNORM images, instead pack data into SINT in the shader
	const EPixelFormat TangentsFormat = IsOpenGLPlatform(GMaxRHIShaderPlatform) ? PF_R16G16B16A16_SINT : PF_R16G16B16A16_SNORM;

	FRDGBuffer* White = GraphBuilder.RegisterExternalBuffer(GWhiteVertexBufferWithRDG->Buffer);
	WhitePositionBufferSRV = GraphBuilder.CreateSRV(White, PF_R32_FLOAT);
	WhiteTangentBufferSRV = GraphBuilder.CreateSRV(White, TangentsFormat);
	WhiteColorBufferSRV = GraphBuilder.CreateSRV(White, PF_R8G8B8A8);
}

void FOptimusSkinnedMeshReadDataProviderProxy::PostAllocateResources(FRDGBuilder& GraphBuilder, FAllocationData const& InAllocationData)
{
	FSkeletalMeshObject* SkeletalMeshObject = FSkeletalMeshDeformerHelpers::GetSkeletalMeshObject(SceneInterface, ComponentId);
	if (!SkeletalMeshObject)
	{
		return;
	}

	AllocationGraphBuilder = &GraphBuilder;

	const int32 LodIndex = SkeletalMeshObject->GetLOD();

	// Resolve deformed buffers after all write proxies have allocated or flipped them for this frame.
	// GatherDispatchData uses ReadableOutputBuffers to decide whether the shader reads these or falls back to static buffers.
	FRDGBuffer* DeformedPositionBuffer = (InputMask & static_cast<uint64>(ESkinnedMeshReadDataInterfaceInputSelectorMask::Position)) ?
		FSkeletalMeshDeformerHelpers::GetAllocatedPositionBuffer(GraphBuilder, SkeletalMeshObject, LodIndex) : nullptr;
	DeformedPositionBufferSRV = DeformedPositionBuffer ? GraphBuilder.CreateSRV(DeformedPositionBuffer, PF_R32_FLOAT) : nullptr;

	// OpenGL ES does not support writing to RGBA16_SNORM images, instead pack data into SINT in the shader
	const EPixelFormat TangentsFormat = IsOpenGLPlatform(GMaxRHIShaderPlatform) ? PF_R16G16B16A16_SINT : PF_R16G16B16A16_SNORM;

	FRDGBuffer* DeformedTangentBuffer = ((InputMask & static_cast<uint64>(ESkinnedMeshReadDataInterfaceInputSelectorMask::TangentX)) ||
										(InputMask & static_cast<uint64>(ESkinnedMeshReadDataInterfaceInputSelectorMask::TangentZ))) ?
		FSkeletalMeshDeformerHelpers::GetAllocatedTangentBuffer(GraphBuilder, SkeletalMeshObject, LodIndex) : nullptr;
	DeformedTangentBufferSRV = DeformedTangentBuffer ? GraphBuilder.CreateSRV(DeformedTangentBuffer, TangentsFormat) : nullptr;

	FRDGBuffer* DeformedColorBuffer = (InputMask & static_cast<uint64>(ESkinnedMeshReadDataInterfaceInputSelectorMask::Color)) ?
		FSkeletalMeshDeformerHelpers::GetAllocatedColorBuffer(GraphBuilder, SkeletalMeshObject, LodIndex) : nullptr;
	DeformedColorBufferSRV = DeformedColorBuffer ? GraphBuilder.CreateSRV(DeformedColorBuffer, PF_R8G8B8A8) : nullptr;
}

FRDGBufferSRV* FOptimusSkinnedMeshReadDataProviderProxy::CreateSnapshotSRV(FRDGBufferSRV* DeformedBufferSRV) const
{
	// The deformed views and the builder are both set in PostAllocateResources.
	check(AllocationGraphBuilder);

	FRDGBuffer* DeformedBuffer = DeformedBufferSRV->GetParent();
	FRDGBuffer* Snapshot = AllocationGraphBuilder->CreateBuffer(DeformedBuffer->Desc, TEXT("OptimusSkinnedMeshReadSnapshot"));
	AddCopyBufferPass(*AllocationGraphBuilder, Snapshot, DeformedBuffer);
	return AllocationGraphBuilder->CreateSRV(Snapshot, DeformedBufferSRV->Desc.Format);
}

void FOptimusSkinnedMeshReadDataProviderProxy::GatherDispatchData(FDispatchData const& InDispatchData)
{
	FSkeletalMeshObject* SkeletalMeshObject = FSkeletalMeshDeformerHelpers::GetSkeletalMeshObject(SceneInterface, ComponentId);

	const int32 LodIndex = SkeletalMeshObject->GetLOD();
	FSkeletalMeshRenderData const& SkeletalMeshRenderData = SkeletalMeshObject->GetSkeletalMeshRenderData();
	FSkeletalMeshLODRenderData const* LodRenderData = &SkeletalMeshRenderData.LODRenderData[LodIndex];

	// Query tracking extension for which deformed buffers are readable at this point in dispatch order.
	// SkinnedMeshWrite's PostSubmit calls MarkDeformed after each kernel dispatch in sorted order,
	// so this sees only outputs from kernels that have already dispatched.
	EMeshDeformerOutputBuffer ReadableBuffers = FOptimusSkinnedMeshTrackingExtension::GetReadableDeformedBuffers(
		SceneInterface, ComponentId, ReaderExecutionGroup, bIsPrimaryComponent, Reader);

	// Another graph's fallback can reset the mesh's deformed buffers after this graph's writer allocated them.
	// The shader must then read the static buffers, not index the white buffer bound in their place.
	if (DeformedPositionBufferSRV == nullptr)
	{
		EnumRemoveFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshPosition);
	}
	if (DeformedTangentBufferSRV == nullptr)
	{
		EnumRemoveFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshTangents);
	}
	if (DeformedColorBufferSRV == nullptr)
	{
		EnumRemoveFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshVertexColor);
	}

	FRHIShaderResourceView* NullSRVBinding = GWhiteVertexBufferWithSRV->ShaderResourceViewRHI.GetReference();

	// Unreadable buffers bind white so RDG doesn't order this graph after a write it won't read.
	const bool bIsDeformedPositionReadable = EnumHasAnyFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshPosition);
	const bool bIsDeformedTangentReadable = EnumHasAnyFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshTangents);
	const bool bIsDeformedColorReadable = EnumHasAnyFlags(ReadableBuffers, EMeshDeformerOutputBuffer::SkinnedMeshVertexColor);
	FRDGBufferSRV* ReadPositionBufferSRV = bIsDeformedPositionReadable ? DeformedPositionBufferSRV : WhitePositionBufferSRV;
	FRDGBufferSRV* ReadTangentBufferSRV = bIsDeformedTangentReadable ? DeformedTangentBufferSRV : WhiteTangentBufferSRV;
	FRDGBufferSRV* ReadColorBufferSRV = bIsDeformedColorReadable ? DeformedColorBufferSRV : WhiteColorBufferSRV;

	// A kernel that deforms the mesh in place writes the buffer it reads. One pass can't have a buffer both as SRV and UAV,
	// so the kernel reads a copy of what the earlier kernels and graphs wrote.
	const EMeshDeformerOutputBuffer KernelOutputs = FOptimusSkinnedMeshTrackingExtension::GetDispatchingKernelOutputs(SceneInterface, ComponentId);
	if (bIsDeformedPositionReadable && DeformedPositionBufferSRV && EnumHasAnyFlags(KernelOutputs, EMeshDeformerOutputBuffer::SkinnedMeshPosition))
	{
		ReadPositionBufferSRV = CreateSnapshotSRV(DeformedPositionBufferSRV);
	}
	if (bIsDeformedTangentReadable && DeformedTangentBufferSRV && EnumHasAnyFlags(KernelOutputs, EMeshDeformerOutputBuffer::SkinnedMeshTangents))
	{
		ReadTangentBufferSRV = CreateSnapshotSRV(DeformedTangentBufferSRV);
	}
	if (bIsDeformedColorReadable && DeformedColorBufferSRV && EnumHasAnyFlags(KernelOutputs, EMeshDeformerOutputBuffer::SkinnedMeshVertexColor))
	{
		ReadColorBufferSRV = CreateSnapshotSRV(DeformedColorBufferSRV);
	}

	const TStridedView<FParameters> ParameterArray = MakeStridedParameterView<FParameters>(InDispatchData);
	for (int32 InvocationIndex = 0; InvocationIndex < ParameterArray.Num(); ++InvocationIndex)
	{
		FParameters& Parameters = ParameterArray[InvocationIndex];
		Parameters.NumVertices = LodRenderData->GetNumVertices();

		Parameters.PositionBufferSRV = ReadPositionBufferSRV;
		Parameters.TangentBufferSRV = ReadTangentBufferSRV;
		Parameters.ColorBufferSRV = ReadColorBufferSRV;
		
		FRHIShaderResourceView* MeshVertexBufferSRV = LodRenderData->StaticVertexBuffers.PositionVertexBuffer.GetSRV();
		FRHIShaderResourceView* MeshTangentBufferSRV = TangentsSRV;
		FRHIShaderResourceView* MeshColorBufferSRV = ColorsSRV;

		Parameters.PositionStaticBuffer = MeshVertexBufferSRV != nullptr ? MeshVertexBufferSRV : NullSRVBinding;
		Parameters.TangentStaticBuffer = MeshTangentBufferSRV != nullptr ? MeshTangentBufferSRV : NullSRVBinding;
		Parameters.ColorStaticBuffer = MeshColorBufferSRV != nullptr ? MeshColorBufferSRV : NullSRVBinding;
		
		// Basically when we are accessing GWhiteVertexBufferWithSRV(NullSRVBinding),
		// we should not access beyond index 0 since the buffer is only a few bytes
		
		// See FGPUSkinPassthroughVertexFactory::UpdateUniformBuffer() and LocalVertexFactory.ush :: GetVertexFactoryIntermediates()
		// Ideally we should be getting this value from the GPUBaseSkinVertexFactory but the need for
		// section index make it tricky when we are doing unified dispatch
		// The mask follows the shader's branch: the deformed buffer when it's readable, else the static one.
		const bool bHasColorBuffer = bIsDeformedColorReadable ? DeformedColorBufferSRV != nullptr : MeshColorBufferSRV != nullptr;
		Parameters.ColorIndexMask = bHasColorBuffer ? ~0u : 0;

		Parameters.ReadableOutputBuffers = static_cast<uint32>(ReadableBuffers);;
	}
}
