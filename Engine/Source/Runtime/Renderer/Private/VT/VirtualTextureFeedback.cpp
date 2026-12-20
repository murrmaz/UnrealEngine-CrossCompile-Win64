// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VT/VirtualTextureFeedback.h"

#include "ProfilingDebugging/CountersTrace.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "VirtualTexturing.h"

int32 GVirtualTextureFeedbackLatency = 3;
static FAutoConsoleVariableRef CVarVirtualTextureFeedbackLatency(
	TEXT("r.vt.FeedbackLatency"),
	GVirtualTextureFeedbackLatency,
	TEXT("How much latency to allow in the GPU feedback pipeline before we start mapping multiple buffers to catch up."),
	ECVF_RenderThreadSafe);

TRACE_DECLARE_INT_COUNTER(VTFeedbackPending, TEXT("VirtualTexturing/Feedback/Pending"));
TRACE_DECLARE_INT_COUNTER(VTFeedbackBuffersRead, TEXT("VirtualTexturing/Feedback/BuffersRead"));
TRACE_DECLARE_INT_COUNTER(VTFeedbackPagesRead, TEXT("VirtualTexturing/Feedback/PagesRead"));
TRACE_DECLARE_INT_COUNTER(VTFeedbackPagesLost, TEXT("VirtualTexturing/Feedback/PagesLost"));
/** Running total of feedback buffers dropped because no transfer slot was free. */
TRACE_DECLARE_INT_COUNTER(VTFeedbackLostBuffers, TEXT("VirtualTexturing/Feedback/LostBuffers"));

/** Container for GPU fences. */
class FFeedbackGPUFencePool
{
public:
	TArray<FGPUFenceRHIRef> Fences;

	FFeedbackGPUFencePool(int32 NumFences)
	{
		Fences.AddDefaulted(NumFences);
	}

	void InitRHI(FRHICommandListBase& RHICmdList)
	{
	}

	void ReleaseRHI()
	{
		for (int i = 0; i < Fences.Num(); ++i)
		{
			Fences[i].SafeRelease();
		}
	}

	void Allocate(int32 Index)
	{
		if (!Fences[Index])
		{
			Fences[Index] = RHICreateGPUFence(FName());
		}
		Fences[Index]->Clear();
	}

	bool Poll(FRHICommandList& RHICmdList, int32 Index)
	{
		return Fences[Index]->Poll(RHICmdList.GetGPUMask());
	}

	FRHIGPUFence* GetMapFence(int32 Index) const
	{
		return Fences[Index];
	}
};


FVirtualTextureFeedback::FVirtualTextureFeedback()
	: NumPending(0)
	, WriteIndex(0)
	, ReadIndex(0)
{
	Fences = new FFeedbackGPUFencePool(MaxTransfers);
}

FVirtualTextureFeedback::~FVirtualTextureFeedback()
{
	delete Fences;
}

void FVirtualTextureFeedback::InitRHI(FRHICommandListBase& RHICmdList)
{
	for (int32 Index = 0; Index < MaxTransfers; ++Index)
	{
		FeedbackItems[Index].StagingBuffer = RHICreateStagingBuffer();
	}

	Fences->InitRHI(RHICmdList);
}

void FVirtualTextureFeedback::ReleaseRHI()
{
	for (int32 Index = 0; Index < MaxTransfers; ++Index)
	{
		FeedbackItems[Index].StagingBuffer.SafeRelease();
	}

	Fences->ReleaseRHI();
}

FVirtualTextureFeedback::FTransfer FVirtualTextureFeedback::ReserveTransfer(FRHIGPUMask CurrentGPUMask, FVirtualTextureFeedbackBufferDesc const& Desc)
{
	FTransfer Transfer;

	// Validate that we don't have an empty buffer.
	if (!ensure(Desc.BufferSize > 0))
	{
		return Transfer;
	}

	// Drop the new transfer when the ring is full: the pending transfers' passes may not have recorded yet, so their fences and staging buffers must stay alive.
	if (NumPending >= MaxTransfers)
	{
		TRACE_COUNTER_INCREMENT(VTFeedbackLostBuffers);
		return Transfer;
	}

	FFeedbackItem& FeedbackItem = FeedbackItems[WriteIndex];
	FeedbackItem.Desc = Desc;
	FeedbackItem.RecordTask = {};

	// We only need to transfer 1 copy of the data, so restrict mask to the first active GPU.
	FeedbackItem.GPUMask = FRHIGPUMask::FromIndex(CurrentGPUMask.GetFirstIndex());

	Fences->Allocate(WriteIndex);

	const uint32 FeedbackStride = Desc.bPageAndCount ? 2 : 1;
	Transfer.StagingBuffer = FeedbackItem.StagingBuffer;
	Transfer.Fence = Fences->GetMapFence(WriteIndex);
	Transfer.GPUMask = FeedbackItem.GPUMask;
	Transfer.NumBytes = Desc.BufferSize * FeedbackStride * sizeof(uint32);

	// Increment the ring buffer write position.
	WriteIndex = (WriteIndex + 1) % MaxTransfers;
	++NumPending;

	return Transfer;
}

void FVirtualTextureFeedback::RecordTransfer(FRHICommandList& RHICmdList, FRHIBuffer* SourceBuffer, const FTransfer& Transfer)
{
	SCOPED_GPU_MASK(RHICmdList, Transfer.GPUMask);
	RHICmdList.CopyToStagingBuffer(SourceBuffer, Transfer.StagingBuffer, 0, Transfer.NumBytes);
	RHICmdList.WriteGPUFence(Transfer.Fence);
}

bool FVirtualTextureFeedback::IsTransferReady(FRHICommandList& RHICmdList, int32 Index) const
{
	const FFeedbackItem& FeedbackItem = FeedbackItems[Index];

	if (!FeedbackItem.RecordTask.IsCompleted())
	{
		return false;
	}

	SCOPED_GPU_MASK(RHICmdList, FeedbackItem.GPUMask);
	return Fences->Poll(RHICmdList, Index);
}

void FVirtualTextureFeedback::TransferGPUToCPU(FRHICommandList& RHICmdList, FBufferRHIRef const& Buffer, FVirtualTextureFeedbackBufferDesc const& Desc)
{
	const FTransfer Transfer = ReserveTransfer(RHICmdList.GetGPUMask(), Desc);

	if (Transfer.NumBytes > 0)
	{
		RecordTransfer(RHICmdList, Buffer, Transfer);
	}
}

BEGIN_SHADER_PARAMETER_STRUCT(FVirtualTextureFeedbackCopyParameters, )
	RDG_BUFFER_ACCESS(Input, ERHIAccess::CopySrc)
END_SHADER_PARAMETER_STRUCT()

void FVirtualTextureFeedback::TransferGPUToCPU(FRDGBuilder& GraphBuilder, FRDGBuffer* Buffer, FVirtualTextureFeedbackBufferDesc const& Desc)
{
	const uint32 SlotIndex = WriteIndex;
	const FTransfer Transfer = ReserveTransfer(GraphBuilder.RHICmdList.GetGPUMask(), Desc);

	if (Transfer.NumBytes == 0)
	{
		return;
	}

	FVirtualTextureFeedbackCopyParameters* Parameters = GraphBuilder.AllocParameters<FVirtualTextureFeedbackCopyParameters>();
	Parameters->Input = Buffer;

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("VirtualTextureFeedbackCopy"),
		Parameters,
		ERDGPassFlags::Readback,
		[Buffer, Transfer](FRDGAsyncTask, FRHICommandList& InRHICmdList)
	{
		RecordTransfer(InRHICmdList, Buffer->GetRHI(), Transfer);
	});

	GraphBuilder.AddPostExecuteCallback([this, SlotIndex]
	{
		FeedbackItems[SlotIndex].RecordTask = FRDGBuilder::GetAsyncExecuteTask();
	});
}

bool FVirtualTextureFeedback::CanMap(FRHICommandListImmediate& RHICmdList)
{
	if (NumPending > 0u)
	{
		return IsTransferReady(RHICmdList, ReadIndex);
	}
	else
	{
		return false;
	}
}

static void FeedbackCopyAndInterleave(FUintPoint* RESTRICT InDest, uint32 const* RESTRICT InSource, int32 InElementCount, bool bIsPreInterleaved)
{
	if (bIsPreInterleaved)
	{
		FMemory::Memcpy(InDest, InSource, InElementCount * sizeof(FUintPoint));
	}
	else
	{
		// Legacy path for readback buffers without interleaved counts is slower. But we pay the cost now when filling the buffer rather than when parsing the buffer.
		for (int32 Index = 0; Index < InElementCount; ++Index)
		{
			*(InDest++) = FUintPoint(*(InSource++), 1);
		}
	}
}

FVirtualTextureFeedback::FMapResult FVirtualTextureFeedback::Map(FRHICommandListImmediate& RHICmdList, int32 MaxTransfersToMap)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureFeedback::Map);

	FVirtualTextureFeedback::FMapResult MapResult;
	uint32 NumPagesLost = 0u;

	// Calculate number and size of available results.
	int32 NumResults = 0;
	uint32 TotalReadSize = 0;
	for (int32 ResultIndex = 0; ResultIndex < MaxTransfersToMap && ResultIndex < NumPending; ++ResultIndex)
	{
		const int32 FeedbackIndex = (ReadIndex + ResultIndex) % MaxTransfers;
		if (!IsTransferReady(RHICmdList, FeedbackIndex))
		{
			break;
		}

		NumResults ++;
		TotalReadSize += FeedbackItems[FeedbackIndex].Desc.BufferSize;
	}

	// Fetch the valid results.
	if (NumResults > 0)
	{
		// Get a FMapResources object to store anything that will need cleaning up on Unmap()
		MapResult.MapHandle = FreeMapResources.Num() ? FreeMapResources.Pop() : MapResources.AddDefaulted();

		if (NumResults == 1 && FeedbackItems[ReadIndex].Desc.bPageAndCount)
		{
			// If there is only one target and it is already interleaved page/count pairs, then fast path is to return the locked buffer.
			const int32 FeedbackIndex = ReadIndex;
			FVirtualTextureFeedbackBufferDesc const& FeedbackItemDesc = FeedbackItems[FeedbackIndex].Desc;
			FRHIGPUMask GPUMask = FeedbackItems[FeedbackIndex].GPUMask;
			FStagingBufferRHIRef StagingBuffer = FeedbackItems[FeedbackIndex].StagingBuffer;
			
			SCOPED_GPU_MASK(RHICmdList, GPUMask);
			MapResult.Data = (FUintPoint*)RHICmdList.LockStagingBuffer(StagingBuffer, Fences->GetMapFence(FeedbackIndex), 0, FeedbackItemDesc.BufferSize * sizeof(FUintPoint));
			MapResult.Size = FeedbackItemDesc.BufferSize;

			if (FeedbackItemDesc.bSizeInHeader)
			{
				const uint32 BufferWriteCount = MapResult.Data->X;
				MapResult.Data += 1;
				MapResult.Size = FMath::Min(BufferWriteCount, FeedbackItemDesc.BufferSize - 1);

				NumPagesLost += BufferWriteCount - MapResult.Size;
			}

			// Store index so that we can unlock staging buffer when we call Unmap().
			MapResources[MapResult.MapHandle].FeedbackItemToUnlockIndex = FeedbackIndex;
		}
		else
		{
			// Concatenate the results to a single buffer (stored in the MapResources) and return that.
			MapResources[MapResult.MapHandle].ResultData.SetNumUninitialized(TotalReadSize, EAllowShrinking::No);
			MapResult.Data = MapResources[MapResult.MapHandle].ResultData.GetData();
			MapResult.Size = 0;

			for (int32 ResultIndex = 0; ResultIndex < NumResults; ++ResultIndex)
			{
				const int32 FeedbackIndex = (ReadIndex + ResultIndex) % MaxTransfers;
				FVirtualTextureFeedbackBufferDesc const& FeedbackItemDesc = FeedbackItems[FeedbackIndex].Desc;
				const int32 FeedbackStride = FeedbackItemDesc.bPageAndCount ? 2 : 1;
				FRHIGPUMask GPUMask = FeedbackItems[FeedbackIndex].GPUMask;
				FStagingBufferRHIRef StagingBuffer = FeedbackItems[FeedbackIndex].StagingBuffer;

				SCOPED_GPU_MASK(RHICmdList, GPUMask);
				uint32 const* Data = (uint32*)RHICmdList.LockStagingBuffer(StagingBuffer, Fences->GetMapFence(FeedbackIndex), 0, FeedbackItemDesc.BufferSize * sizeof(uint32) * FeedbackStride);

				if (!FeedbackItemDesc.bSizeInHeader)
				{
					FeedbackCopyAndInterleave(MapResult.Data + MapResult.Size, Data, FeedbackItemDesc.BufferSize, FeedbackItemDesc.bPageAndCount);
					MapResult.Size += FeedbackItemDesc.BufferSize;
				}
				else
				{
					const uint32 BufferWriteCount = *Data;
					Data += FeedbackStride;
					const int32 BufferSize = FMath::Min(BufferWriteCount, FeedbackItemDesc.BufferSize - 1);
					FeedbackCopyAndInterleave(MapResult.Data + MapResult.Size, Data, BufferSize, FeedbackItemDesc.bPageAndCount);
					MapResult.Size += BufferSize;

					NumPagesLost += BufferWriteCount - BufferSize;
				}

				RHICmdList.UnlockStagingBuffer(StagingBuffer);
			}
		}

		check(MapResult.Size <= TotalReadSize)

		// Increment the ring buffer read position.
		NumPending -= NumResults;
		ReadIndex = (ReadIndex + NumResults) % MaxTransfers;
	}

	TRACE_COUNTER_SET_ALWAYS(VTFeedbackBuffersRead, NumResults);
	TRACE_COUNTER_SET_ALWAYS(VTFeedbackPagesRead, MapResult.Size);
	TRACE_COUNTER_SET_ALWAYS(VTFeedbackPagesLost, NumPagesLost);

	return MapResult;
}

FVirtualTextureFeedback::FMapResult FVirtualTextureFeedback::Map(FRHICommandListImmediate& RHICmdList)
{
	// Note that this stat for pending could vary over the frame, particularly if we Map() more than once.
	TRACE_COUNTER_SET_ALWAYS(VTFeedbackPending, NumPending);

	// Allow some slack in the pipeline before we start mapping more than one buffer.
	// Otherwise we can get into an oscillating pattern of mapping 2 buffers, then 0 buffers, then 2 again etc.
	const uint32 MaxTransfersToMap = NumPending < GVirtualTextureFeedbackLatency ? 1 : MaxTransfers;

	return Map(RHICmdList, MaxTransfersToMap);
}

void FVirtualTextureFeedback::Unmap(FRHICommandListImmediate& RHICmdList, int32 MapHandle)
{
	if (MapHandle >= 0)
	{
		FMapResources& Resources = MapResources[MapHandle];

		// Do any required buffer Unlock.
		if (Resources.FeedbackItemToUnlockIndex >= 0)
		{
			SCOPED_GPU_MASK(RHICmdList, FeedbackItems[Resources.FeedbackItemToUnlockIndex].GPUMask);
			RHICmdList.UnlockStagingBuffer(FeedbackItems[Resources.FeedbackItemToUnlockIndex].StagingBuffer);
			Resources.FeedbackItemToUnlockIndex = -1;
		}

		// Reset any allocated data buffer.
		Resources.ResultData.Reset();

		// Return to free list.
		FreeMapResources.Add(MapHandle);
	}
}

TGlobalResource< FVirtualTextureFeedback > GVirtualTextureFeedback;
