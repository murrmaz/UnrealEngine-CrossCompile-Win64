// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkinWeightProfile.h"

#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CoreStats.h"
#include "Misc/ScopeRWLock.h"
#include "RenderAssetsLogs.h"
#include "RenderDeferredCleanup.h"
#include "Rendering/RenderCommandPipes.h"
#include "RenderingThread.h"
#include "UObject/ObjectVersion.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SkinWeightProfile)

static int32 GAllowCPU = 1;
static FAutoConsoleVariableRef CVarAllowCPU(
	TEXT("r.SkinWeightProfile.AllowCPU"),
	GAllowCPU,
	TEXT("Whether or not to allow cpu buffer generation"),
	ECVF_Cheat
);

static int32 GResetReadbackOnSizeMismatch = 1;
static FAutoConsoleVariableRef CVarResetReadbackOnSizeMismatch(
	TEXT("r.SkinWeightProfile.ResetReadbackOnSizeMismatch"),
	GResetReadbackOnSizeMismatch,
	TEXT("1 = reset and re-enqueue GPU readback on staging/dst size mismatch (default). 0 = zero dst buffer and mark readback finished."),
	ECVF_Default
);

static int32 GHandleDelayedLoads = 1;
static FAutoConsoleVariableRef CHandleDelayedLoads(
	TEXT("r.SkinWeightProfile.HandleDelayedLoads"),
	GHandleDelayedLoads,
	TEXT("Whether or not to handle skeletal meshes that are severely delayed in loading"),
	ECVF_Cheat
);

static int32 GSkipGPUReadbackOfStreamedOutLODs = 1;
static FAutoConsoleVariableRef CVarSkipGPUReadbackOfStreamedOutLODs(
	TEXT("r.SkinWeightProfile.SkipGPUReadbackOfStreamedOutLODs"),
	GSkipGPUReadbackOfStreamedOutLODs,
	TEXT("Skip the GPU readback of a LOD the render thread already streamed out.\n")
	TEXT("Its buffer keeps its size until the RHI thread runs the stream-out replace, so the readback would copy from an emptied buffer."),
	ECVF_Default | ECVF_RenderThreadSafe
);

static bool GSkinWeightProfileDeferredCleanUp = false;
static FAutoConsoleVariableRef CVarSkinWeightProfileDeferredCleanUp(
	TEXT("r.SkinWeightProfile.DeferredCleanUp"),
	GSkinWeightProfileDeferredCleanUp,
	TEXT("When true, defer FSkinWeightVertexBuffer cleanup to the next GT tick after the RT release command runs. ")
	TEXT("This avoids races with in-flight RHI cmd lists that hold raw FRHIBuffer* (from cached MDCs' SetStreamSource). ")
	TEXT("When false (default), BeginCleanup() is called directly from the RT release command."),
	ECVF_Default
);

namespace UE::SkinWeightProfile::Private
{
	/** The RHI thread empties a streamed-out LOD's buffers after the render thread records the replace, so their size still looks valid here. */
	static bool TryDropStreamedOutLODReadback(FSkinWeightReadbackData& Data)
	{
		if (!GSkipGPUReadbackOfStreamedOutLODs || Data.bLODStreamedIn_RenderThread)
		{
			return false;
		}

		// Leave no readback behind, so the manager starts a new one once the LOD streams back in.
		Data.BufferReadback.Reset();
		Data.ReadbackData.Empty();
		Data.CapturedSize = 0;
		Data.LookupBufferReadback.Reset();
		Data.LookupReadbackData.Empty();
		Data.CapturedLookupSize = 0;
		Data.ReadbackFinishedFrameIndex = INDEX_NONE;
		return true;
	}

	/** Enqueues the weight readback and, for variable bones per vertex, the lookup readback. Returns false when a source buffer isn't streamed in yet or its LOD was streamed out. */
	static bool EnqueueReadbackCopies(FRHICommandListImmediate& RHICmdList, FSkinWeightReadbackData& Data, const FSkinWeightVertexBuffer& SkinWeightBuffer)
	{
		if (TryDropStreamedOutLODReadback(Data))
		{
			return false;
		}

		static const FName ReadbackName("ReadbackSkinWeightBuffer");
		static const FName LookupReadbackName("ReadbackSkinWeightLookupBuffer");

		const bool bHasVariableBonesPerVertex = SkinWeightBuffer.GetVariableBonesPerVertex();
		FRHIBuffer* VB = SkinWeightBuffer.GetDataVertexBuffer()->VertexBufferRHI;
		FRHIBuffer* LookupVB = bHasVariableBonesPerVertex ? SkinWeightBuffer.GetLookupVertexBuffer()->VertexBufferRHI.GetReference() : nullptr;

		const bool bHasWeights = VB && VB->GetSize();
		const bool bHasLookup = !bHasVariableBonesPerVertex || (LookupVB && LookupVB->GetSize());
		if (!bHasWeights || !bHasLookup)
		{
			Data.CapturedSize = 0;
			Data.CapturedLookupSize = 0;
			return false;
		}

		Data.BufferReadback.Reset(new FRHIGPUBufferReadback(ReadbackName));
		Data.BufferReadback->EnqueueCopy(RHICmdList, VB);
		Data.CapturedSize = VB->GetSize();

		Data.LookupBufferReadback.Reset();
		Data.CapturedLookupSize = 0;
		if (bHasVariableBonesPerVertex)
		{
			Data.LookupBufferReadback.Reset(new FRHIGPUBufferReadback(LookupReadbackName));
			Data.LookupBufferReadback->EnqueueCopy(RHICmdList, LookupVB);
			Data.CapturedLookupSize = LookupVB->GetSize();
		}

		return true;
	}
}

/** Redirection for old CVars **/

static FAutoConsoleVariableDeprecated CVarHandleDelayedLoadsDeprecated(
	TEXT("SkinWeightProfileManager.HandleDelayedLoads"),
	TEXT("r.SkinWeightProfile.HandleDelayedLoads"),
	TEXT("5.8"),
	EShadowCVarBehavior::Warn,
	EShadowCVarBehavior::Ensure,
	TEXT("Use r.SkinWeightProfile.HandleDelayedLoads instead")
);

static FAutoConsoleVariableDeprecated CVarAllowCPUDeprecated(
	TEXT("SkinWeightProfileManager.AllowCPU"),
	TEXT("r.SkinWeightProfile.AllowCPU"),
	TEXT("5.8"),
	EShadowCVarBehavior::Warn,
	EShadowCVarBehavior::Ensure,
	TEXT("Use r.SkinWeightProfile.AllowCPU instead")
);

/** End redirection for old CVars **/

FArchive& operator<<(FArchive& Ar, FRuntimeSkinWeightProfileData& OverrideData)
{
#if WITH_EDITOR
	if (Ar.UEVer() < VER_UE4_SKINWEIGHT_PROFILE_DATA_LAYOUT_CHANGES)
	{
		Ar << OverrideData.OverridesInfo_DEPRECATED;
		Ar << OverrideData.Weights_DEPRECATED;
	}
	else
#endif
	{	
		Ar << OverrideData.BoneIDs;
		Ar << OverrideData.BoneWeights;
		Ar << OverrideData.NumWeightsPerVertex;
	}
	
	Ar << OverrideData.VertexIndexToInfluenceOffset;


	return Ar;
}

FArchive& operator<<(FArchive& Ar, FSkinWeightProfilesData& LODData)
{
	FScopeLock ScopeLock(&LODData.OverrideDataLock);
	
	Ar << LODData.OverrideData;

	return Ar;
}

FArchive& operator<<(FArchive& Ar, FRuntimeSkinWeightProfileData::FSkinWeightOverrideInfo& OverrideInfo)
{
#if WITH_EDITOR
	Ar << OverrideInfo.InfluencesOffset;
	Ar << OverrideInfo.NumInfluences_DEPRECATED;
#endif

	return Ar;
}

// A helper class to ensure that the vertex buffers are only deleted once all render commands have been completed at the end of the
// engine loop.
struct FSkinWeightVertexBuffersDeleter : FDeferredCleanupInterface
{
	explicit FSkinWeightVertexBuffersDeleter(TArray<FSkinWeightVertexBuffer*>&& InBuffers) :
		Buffers(MoveTemp(InBuffers))
	{ }
			
	~FSkinWeightVertexBuffersDeleter() override
	{
		for (FSkinWeightVertexBuffer* Buffer: Buffers)
		{
			delete Buffer;
		}
	}
			
	TArray<FSkinWeightVertexBuffer*> Buffers;
};


void FSkinWeightProfilesData::Init(FSkinWeightVertexBuffer* InBaseBuffer) 
{
	BaseBuffer = InBaseBuffer;
}

FSkinWeightProfilesData::~FSkinWeightProfilesData()
{
	ReleaseResources();
}

#if !WITH_EDITOR
void FSkinWeightProfilesData::OverrideBaseBuffer(const FName& ProfileName)
{
	FScopeLock ScopeLock(&OverrideDataLock);

	if (const FRuntimeSkinWeightProfileData* ProfilePtr = OverrideData.Find(ProfileName))
	{
		ProfilePtr->ApplyDefaultOverride(BaseBuffer);
	}

	bDefaultOverridden = true;
	bStaticOverridden = true;
	DefaultProfileStack = FSkinWeightProfileStack{ProfileName};
}
#endif

void FSkinWeightProfilesData::CreateDefaultOverrideBuffer(const FName& ProfileName, const FName& OwnerName)
{
	check(BaseBuffer);
	if (!ensure(BaseBuffer->GetDataVertexBuffer()->GetWeightData()))
	{
		return;
	}

	FScopeLock ScopeLock(&OverrideDataLock);

	if (!OverrideData.Contains(ProfileName))
	{
		return;
	}

	const FSkinWeightProfileStack ProfileStack(ProfileName);
	FSkinWeightVertexBuffer* OverrideBuffer = new FSkinWeightVertexBuffer();

	{
		UE::TWriteScopeLock Lock(ProfileBufferMapLock);
		ProfileStackToBuffer.Add(ProfileStack, OverrideBuffer);
	}

	ApplyOverrideProfileStack(ProfileStack, OverrideBuffer);

	DefaultOverrideSkinWeightBuffer = OverrideBuffer;
	bDefaultOverridden = true;
	DefaultProfileStack = ProfileStack;

#if RHI_ENABLE_RESOURCE_INFO
	OverrideBuffer->SetOwnerName(OwnerName);
#endif
	OverrideBuffer->BeginInitResources();
}

void FSkinWeightProfilesData::ClearDefaultProfileStack()
{
	if (bDefaultOverridden)
	{
		if (DefaultOverrideSkinWeightBuffer != nullptr)
		{
#if !WITH_EDITOR
			// Only release when not in Editor, as any other viewport / editor could be relying on this buffer
			ReleaseBuffer(DefaultProfileStack, true);
#endif // !WITH_EDITOR
			DefaultOverrideSkinWeightBuffer = nullptr;
		}

		bDefaultOverridden = false;
		DefaultProfileStack = {};		
	}
}

void FSkinWeightProfilesData::SetDefaultProfileStack(const FSkinWeightProfileStack& InProfileStack)
{
	bDefaultOverridden = true;
	DefaultProfileStack = InProfileStack;

	UE::TReadScopeLock Lock(ProfileBufferMapLock);
	if (ProfileStackToBuffer.Contains(DefaultProfileStack) && !bStaticOverridden)
	{
		DefaultOverrideSkinWeightBuffer = ProfileStackToBuffer.FindChecked(DefaultProfileStack);
	}
}

bool FSkinWeightProfilesData::ContainsProfile(const FName& ProfileName) const
{
	FScopeLock ScopeLock(&OverrideDataLock);
	
	return OverrideData.Contains(ProfileName);
}

FSkinWeightVertexBuffer* FSkinWeightProfilesData::GetOverrideBuffer(const FSkinWeightProfileStack& InProfileStack) const
{
	SCOPED_NAMED_EVENT(FSkinWeightProfilesData_GetOverrideBuffer, FColor::Red);

	FSkinWeightProfileStack ProfileStack{InProfileStack.Normalized()};
	
	// In case we have overridden the default skin weight buffer we do not need to create an override buffer, if it was statically overridden we cannot load any other profile
	if (bDefaultOverridden && (ProfileStack == DefaultProfileStack || bStaticOverridden))
	{	
		return nullptr;
	}

	if (BaseBuffer)
	{
		check(BaseBuffer->GetNumVertices() > 0);

		UE::TReadScopeLock Lock(ProfileBufferMapLock);
		if (FSkinWeightVertexBuffer* const* BufferPtr = ProfileStackToBuffer.Find(ProfileStack))
		{
			return *BufferPtr;
		}
	}

	return nullptr;
}


bool FSkinWeightProfilesData::ContainsOverrideBuffer(const FSkinWeightProfileStack& InProfileStack) const
{
	UE::TReadScopeLock Lock(ProfileBufferMapLock);
	return ProfileStackToBuffer.Contains(InProfileStack.Normalized());
}

bool FSkinWeightProfilesData::IsCurrentOverrideBuffer(const FSkinWeightProfileStack& InProfileStack, const FSkinWeightVertexBuffer* InBuffer) const
{
	if (!InBuffer)
	{
		return false;
	}

	UE::TReadScopeLock Lock(ProfileBufferMapLock);
	FSkinWeightVertexBuffer* const* BufferPtr = ProfileStackToBuffer.Find(InProfileStack.Normalized());
	return BufferPtr && *BufferPtr == InBuffer;
}


const FRuntimeSkinWeightProfileData* FSkinWeightProfilesData::GetOverrideData(const FName& ProfileName) const
{
	FScopeLock ScopeLock(&OverrideDataLock);
	return OverrideData.Find(ProfileName);
}

FRuntimeSkinWeightProfileData& FSkinWeightProfilesData::AddOverrideData(const FName& ProfileName)
{
	FScopeLock ScopeLock(&OverrideDataLock);
	return OverrideData.FindOrAdd(ProfileName);
}


void FSkinWeightProfilesData::ReleaseBuffer(const FSkinWeightProfileStack& InProfileStack, bool bForceRelease /*= false*/)
{
	FSkinWeightProfileStack ProfileStack{InProfileStack.Normalized()};
	
	UE::TWriteScopeLock Lock(ProfileBufferMapLock);
	if (ProfileStackToBuffer.Contains(ProfileStack) && (!bDefaultOverridden || ProfileStack != DefaultProfileStack || bForceRelease))
	{
		FSkinWeightVertexBuffer* Buffer = nullptr;
		ProfileStackToBuffer.RemoveAndCopyValue(ProfileStack, Buffer);

		if (Buffer)
		{
			DEC_DWORD_STAT_BY(STAT_SkeletalMeshVertexMemory, Buffer->GetVertexDataSize());
			if (GSkinWeightProfileDeferredCleanUp)
			{
				ENQUEUE_RENDER_COMMAND(ReleaseSkinSkinWeightProfilesDataBufferCommand)(
					UE::RenderCommandPipe::SkeletalMesh,
					[Buffer](FRHICommandList& RHICmdList)
				{
					Buffer->ReleaseResources();

					// Two-stage deferral: release RHI on RT, then BeginCleanup() the wrapper
					// next GT tick. Calling BeginCleanup() directly races in-flight RHI cmd
					// lists that hold raw FRHIBuffer* (from cached MDCs' SetStreamSource).
					FTSTicker::GetCoreTicker().AddTicker(
						TEXT("SkinWeightProfileBufferCleanup"),
						0.0f,
						[Buffer](float) -> bool
						{
							BeginCleanup(new FSkinWeightVertexBuffersDeleter({ Buffer }));
							return false;
						});
				});
			}
			else
			{
				ENQUEUE_RENDER_COMMAND(ReleaseSkinSkinWeightProfilesDataBufferCommand)(
					UE::RenderCommandPipe::SkeletalMesh,
					[Buffer](FRHICommandList& RHICmdList)
				{
					Buffer->ReleaseResources();
				});

				BeginCleanup(new FSkinWeightVertexBuffersDeleter({ Buffer }));
			}
		}
	}
}

void FSkinWeightProfilesData::ReleaseResources()
{
	TArray<FSkinWeightVertexBuffer*> Buffers;

	{
		UE::TWriteScopeLock Lock(ProfileBufferMapLock);
		ProfileStackToBuffer.GenerateValueArray(Buffers);
		ProfileStackToBuffer.Empty();

		// Never release a default _dynamic_ buffer
		if (bDefaultOverridden && !bStaticOverridden)
		{
			ensure(DefaultOverrideSkinWeightBuffer != nullptr);
			Buffers.Remove(DefaultOverrideSkinWeightBuffer);
			ProfileStackToBuffer.Add(DefaultProfileStack, DefaultOverrideSkinWeightBuffer);
		}

		Buffers.Remove(nullptr);
	}

	ResetGPUReadback();

	if (Buffers.Num())
	{
		if (GSkinWeightProfileDeferredCleanUp)
		{
			ENQUEUE_RENDER_COMMAND(ReleaseSkinSkinWeightProfilesDataBufferCommand)(
				UE::RenderCommandPipe::SkeletalMesh,
				[LambdaBuffers = MoveTemp(Buffers)](FRHICommandList& RHICmdList) mutable
			{
				for (FSkinWeightVertexBuffer* Buffer : LambdaBuffers)
				{
					Buffer->ReleaseResources();
				}

				// Two-stage deferral: release RHI on RT, then BeginCleanup() the wrapper
				// next GT tick. Calling BeginCleanup() directly races in-flight RHI cmd
				// lists that hold raw FRHIBuffer* (from cached MDCs' SetStreamSource).
				FTSTicker::GetCoreTicker().AddTicker(
					TEXT("SkinWeightProfileBufferCleanup"),
					0.0f,
					[Buffers = MoveTemp(LambdaBuffers)](float) mutable -> bool
					{
						BeginCleanup(new FSkinWeightVertexBuffersDeleter(MoveTemp(Buffers)));
						return false;
					});
			});
		}
		else
		{
			ENQUEUE_RENDER_COMMAND(ReleaseSkinSkinWeightProfilesDataBufferCommand)(
				UE::RenderCommandPipe::SkeletalMesh,
				[Buffers](FRHICommandList& RHICmdList)
			{
				for (FSkinWeightVertexBuffer* Buffer : Buffers)
				{
					Buffer->ReleaseResources();
				}
			});

			BeginCleanup(new FSkinWeightVertexBuffersDeleter(MoveTemp(Buffers)));
		}
	}
}

SIZE_T FSkinWeightProfilesData::GetResourcesSize() const
{
	UE::TReadScopeLock Lock(ProfileBufferMapLock);

	SIZE_T SummedSize = 0;
	for (const TPair<FSkinWeightProfileStack, FSkinWeightVertexBuffer*>& Item : ProfileStackToBuffer)
	{
		SummedSize += Item.Value->GetVertexDataSize();
	}

	return SummedSize;
}

SIZE_T FSkinWeightProfilesData::GetCPUAccessMemoryOverhead() const
{
	UE::TReadScopeLock Lock(ProfileBufferMapLock);
	SIZE_T Result = 0;
	for (const TPair<FSkinWeightProfileStack, FSkinWeightVertexBuffer*>& Item : ProfileStackToBuffer)
	{
		Result += Item.Value->GetNeedsCPUAccess() ? Item.Value->GetVertexDataSize() : 0;
	}
	return Result;
}

void FSkinWeightProfilesData::SerializeMetaData(FArchive& Ar)
{
	FScopeLock ScopeLock(&OverrideDataLock);
	
	TArray<FName, TInlineAllocator<8>> ProfileNames;
	if (Ar.IsSaving())
	{
		OverrideData.GenerateKeyArray(ProfileNames);
		Ar << ProfileNames;
	}
	else
	{
		Ar << ProfileNames;
		OverrideData.Empty(ProfileNames.Num());
		for (int32 Idx = 0; Idx < ProfileNames.Num(); ++Idx)
		{
			OverrideData.Add(ProfileNames[Idx]);
		}
	}
}

void FSkinWeightProfilesData::ReleaseCPUResources()
{
	FScopeLock ScopeLock(&OverrideDataLock);
	for (TPair<FName, FRuntimeSkinWeightProfileData>& Item: OverrideData)
	{
		Item.Value = FRuntimeSkinWeightProfileData();
	}

	ResetGPUReadback();
}

void FSkinWeightProfilesData::CreateRHIBuffers(FRHICommandListBase& RHICmdList, TArray<TPair<FSkinWeightProfileStack, FSkinWeightRHIInfo>>& OutBuffers)
{
	// Write lock: ApplyOverrideProfileStack mutates each OverrideBuffer's WeightData / Data /
	// NumBoneWeights via delete + new + memcpy. Concurrent mutators (InitialiseProfileBuffer,
	// SetDefaultProfileStack) must be excluded from the buffer values, not just
	// the map, otherwise CreateRHIBuffer can read a torn / freed WeightData and produce a
	// null-InitialData buffer create (FORT-1093721 / similar stream-in crashes).
	UE::TWriteScopeLock Lock(ProfileBufferMapLock);

	const int32 NumActiveProfiles = ProfileStackToBuffer.Num();
	check(BaseBuffer || !NumActiveProfiles);
	OutBuffers.Empty(NumActiveProfiles);
	for (TPair<FSkinWeightProfileStack, FSkinWeightVertexBuffer*>& Item : ProfileStackToBuffer)
	{
		const FSkinWeightProfileStack& ProfileStack = Item.Key;
		FSkinWeightVertexBuffer* OverrideBuffer = Item.Value;
		ApplyOverrideProfileStack(ProfileStack, OverrideBuffer);

		OutBuffers.Emplace(ProfileStack, OverrideBuffer->CreateRHIBuffer(RHICmdList));
	}
}

bool FSkinWeightProfilesData::IsPendingReadback() const
{
	FScopeLock Lock(&ReadbackData.Mutex);
	
	return !ReadbackData.BufferReadback.IsValid();
}

bool FSkinWeightProfilesData::ShouldEnqueueGPUReadback() const
{
	if (!BaseBuffer)
	{
		return false;
	}

	const FSkinWeightDataVertexBuffer* DataVB = BaseBuffer->GetDataVertexBuffer();
	if (!DataVB || DataVB->GetVertexDataSize() == 0)
	{
		return false;
	}

	// EnqueueGPUReadback's non-delayed-loads branch additionally requires weight data to be valid.
	if (!HandleDelayedLoads() && !DataVB->IsWeightDataValid())
	{
		return false;
	}

	// CPU-side weights already available — caller should take the CPU path
	// (FSkinWeightProfilesData::InitialiseProfileBuffer) instead of paying for a GPU readback.

	if (AllowCPU())
	{
		const bool bHasCPUData =
			(HandleDelayedLoads() && DataVB->IsWeightDataValid())
			|| (!HandleDelayedLoads() && BaseBuffer->GetNeedsCPUAccess());
		if (bHasCPUData)
		{
			return false;
		}
	}

	const EReadbackStatus Status = GetReadbackStatus();
	if (Status == EReadbackStatus::BufferInitialized)
	{
		return false;
	}

	return true;
}

void FSkinWeightProfilesData::EnqueueGPUReadback()
{
	FScopeLock Lock(&ReadbackData.Mutex);

	ensure(!ReadbackData.BufferReadback.IsValid());
	SetReadbackStatus(EReadbackStatus::PendingGPUReadback);
	if (HandleDelayedLoads())
	{
		if (BaseBuffer && BaseBuffer->GetDataVertexBuffer()->GetVertexDataSize())
		{
			ENQUEUE_RENDER_COMMAND(FSkinWeightProfilesData_EnqueueGPUReadback)(
				[&Data=ReadbackData, SkinWeightBuffer=BaseBuffer, &Status = ReadbackStatus](FRHICommandListImmediate& RHICmdList)
			{
				FScopeLock Lock(&Data.Mutex);

				// If the mesh has not been streamed in, reset status so that callee knows to try readback again.
				const bool bIsEnqueued = UE::SkinWeightProfile::Private::EnqueueReadbackCopies(RHICmdList, Data, *SkinWeightBuffer);
				Status.Store((uint32)(bIsEnqueued ? EReadbackStatus::GPUReadbackEnqueued : EReadbackStatus::None));
			});
		}
	}
	else
	{
		if (BaseBuffer && BaseBuffer->GetDataVertexBuffer()->IsWeightDataValid() && BaseBuffer->GetDataVertexBuffer()->GetVertexDataSize())
		{
			ENQUEUE_RENDER_COMMAND(FSkinWeightProfilesData_EnqueueGPUReadback)(
				[&Data=ReadbackData, SkinWeightBuffer=BaseBuffer, &Status = ReadbackStatus](FRHICommandListImmediate& RHICmdList)
			{
				FScopeLock Lock(&Data.Mutex);

				const bool bIsEnqueued = UE::SkinWeightProfile::Private::EnqueueReadbackCopies(RHICmdList, Data, *SkinWeightBuffer);
				Status.Store((uint32)(bIsEnqueued ? EReadbackStatus::GPUReadbackEnqueued : EReadbackStatus::None));
			});
		}
	}
}

bool FSkinWeightProfilesData::IsGPUReadbackFinished() const
{
	FScopeLock Lock(&ReadbackData.Mutex);

	const bool bIsLookupReady = !ReadbackData.LookupBufferReadback.IsValid() || ReadbackData.LookupBufferReadback->IsReady();
	return !IsPendingReadback() && ReadbackData.BufferReadback->IsReady() && bIsLookupReady;
}

void FSkinWeightProfilesData::EnqueueDataReadback()
{
	if (GetReadbackStatus() >= EReadbackStatus::DataReadbackEnqueued)
	{
		return;
	}

	FScopeLock Lock(&ReadbackData.Mutex);

	// The render thread size-mismatch retry can reset the readback between the caller's checks and this lock; status is None again and the next pump restarts it.
	if (!ReadbackData.BufferReadback.IsValid() || !ReadbackData.BufferReadback->IsReady() || ReadbackData.ReadbackData.Num() != 0)
	{
		return;
	}

	if ( BaseBuffer )
	{
		SetReadbackStatus(EReadbackStatus::DataReadbackEnqueued);
		ReadbackData.ReadbackData.SetNumZeroed(BaseBuffer->GetDataVertexBuffer()->GetVertexDataSize());

		const uint32 LookupDataSize = BaseBuffer->GetVariableBonesPerVertex() ? BaseBuffer->GetLookupVertexBuffer()->GetVertexDataSize() : 0;
		ReadbackData.LookupReadbackData.SetNumZeroed(LookupDataSize);

		ENQUEUE_RENDER_COMMAND(FSkinWeightProfilesData_EnqueueDataReadback)(
				[&Data=ReadbackData, &Status = ReadbackStatus](FRHICommandListImmediate& )
		{
			FScopeLock Lock(&Data.Mutex);
		
			if (Data.BufferReadback.IsValid() && Data.CapturedSize != 0)
			{
				const uint32 CapturedSize = Data.CapturedSize;
				const uint32 ExpectedSize = static_cast<uint32>(Data.ReadbackData.Num());
				const uint32 ExpectedLookupSize = static_cast<uint32>(Data.LookupReadbackData.Num());
				const bool bHasLookupSizeMismatch = Data.CapturedLookupSize != ExpectedLookupSize;
				if (CapturedSize != ExpectedSize || bHasLookupSizeMismatch)
				{
					// Source VertexBufferRHI re-init'd between EnqueueGPUReadback and here.
					UE_LOGF(LogSkeletalMesh, Verbose, "SkinWeight readback size mismatch: expected %u, captured %u - %ls.", ExpectedSize, CapturedSize, GResetReadbackOnSizeMismatch ? TEXT("retrying") : TEXT("zeroing dst"));
					if (GResetReadbackOnSizeMismatch)
					{
						++Data.RetryCount;
						Data.BufferReadback.Reset();
						Data.ReadbackData.Empty();
						Data.CapturedSize = 0;
						Data.LookupBufferReadback.Reset();
						Data.LookupReadbackData.Empty();
						Data.CapturedLookupSize = 0;
						Data.ReadbackFinishedFrameIndex = INDEX_NONE;
						Status.Store((uint32)EReadbackStatus::None);
					}
					else
					{
						FMemory::Memzero(Data.ReadbackData.GetData(), Data.ReadbackData.Num());
						FMemory::Memzero(Data.LookupReadbackData.GetData(), Data.LookupReadbackData.Num());
						Data.ReadbackFinishedFrameIndex = GFrameNumberRenderThread;
						Status.Store((uint32)EReadbackStatus::DataReadbackFinished);
					}
				}
				else
				{
					ensure(Data.BufferReadback->IsReady());
					const void* BufferPtr = Data.BufferReadback->Lock(Data.ReadbackData.Num());
					FMemory::Memcpy(Data.ReadbackData.GetData(), BufferPtr, Data.ReadbackData.Num());
					Data.BufferReadback->Unlock();

					if (Data.LookupBufferReadback.IsValid())
					{
						ensure(Data.LookupBufferReadback->IsReady());
						const void* LookupBufferPtr = Data.LookupBufferReadback->Lock(Data.LookupReadbackData.Num());
						FMemory::Memcpy(Data.LookupReadbackData.GetData(), LookupBufferPtr, Data.LookupReadbackData.Num());
						Data.LookupBufferReadback->Unlock();
					}

					if (Data.RetryCount > 0)
					{
						UE_LOGF(LogSkeletalMesh, Verbose, "SkinWeight readback succeeded after %u retry(ies), size %u.", Data.RetryCount, ExpectedSize);
						Data.RetryCount = 0;
					}

					Data.ReadbackFinishedFrameIndex = GFrameNumberRenderThread;
					Status.Store((uint32)EReadbackStatus::DataReadbackFinished);
				}
			}
		});
	}
}

bool FSkinWeightProfilesData::IsDataReadbackPending() const
{
	FScopeLock Lock(&ReadbackData.Mutex);
	
	return ReadbackData.ReadbackData.Num() > 0;
}

bool FSkinWeightProfilesData::IsDataReadbackFinished() const
{
	FScopeLock Lock(&ReadbackData.Mutex);
	const EReadbackStatus Status = GetReadbackStatus();
	const bool bReadbackDone = Status == EReadbackStatus::DataReadbackFinished || Status == EReadbackStatus::BufferInitialized;
	return bReadbackDone || (!IsPendingReadback() && IsGPUReadbackFinished() && ReadbackData.ReadbackFinishedFrameIndex != INDEX_NONE && GFrameNumberRenderThread > ReadbackData.ReadbackFinishedFrameIndex);
}

void FSkinWeightProfilesData::ResetGPUReadback()
{
	FScopeLock Lock(&ReadbackData.Mutex);
	
	ReadbackData.BufferReadback.Reset();
	ReadbackData.ReadbackData.Empty();
	ReadbackData.CapturedSize = 0;
	ReadbackData.LookupBufferReadback.Reset();
	ReadbackData.LookupReadbackData.Empty();
	ReadbackData.CapturedLookupSize = 0;
	ReadbackData.RetryCount = 0;
	ReadbackData.ReadbackFinishedFrameIndex = INDEX_NONE;
	SetReadbackStatus(EReadbackStatus::None);
}

void FSkinWeightProfilesData::PumpGPUReadback()
{
	// GPU readback work is mutex protected and profile buffer map
	// access is protected by a spin lock during this flow.

	const EReadbackStatus Status = GetReadbackStatus();
	ensure(Status != EReadbackStatus::BufferInitialized);

	bool bDataReady = (Status == EReadbackStatus::DataReadbackFinished);
	if (Status == EReadbackStatus::None)
	{
		EnqueueGPUReadback();
	}
	else if (!bDataReady)
	{
		if (IsGPUReadbackFinished() && !IsDataReadbackPending())
		{
			EnqueueDataReadback();
		}
		else if (IsDataReadbackFinished())
		{
			bDataReady = true;
		}
	}

	// Caller is expected to set this value. 
	ensure(!PendingProfileStack.IsEmpty());
	if (bDataReady)
	{
		InitialiseProfileBuffer(PendingProfileStack);
	}
}

bool FSkinWeightProfilesData::DoReadbackIfNeeded(const FSkinWeightProfileStack& InProfileStack)
{
	const EReadbackStatus Status = GetReadbackStatus();
	if (Status != EReadbackStatus::BufferInitialized)
	{
		const bool bIsCPUData =
			(AllowCPU() && HandleDelayedLoads() && BaseBuffer && BaseBuffer->GetDataVertexBuffer()->IsWeightDataValid()) ||
			(!HandleDelayedLoads() && BaseBuffer && BaseBuffer->GetNeedsCPUAccess());

		if (bIsCPUData)
		{
			InitialiseProfileBuffer(InProfileStack);

			if (GetReadbackStatus() == EReadbackStatus::BufferInitialized)
			{
				return true;
			}
		}
		// This path is only taken if weight data was not available on
		// the CPU side when the skin weight profile request was made.
		// Pump the GPU Readback work until buffer has been initialized. 
		SetPendingProfileStack(InProfileStack);
		PumpGPUReadback(); // Todo: Maybe pass profile stack here directly and remove class variable?
		return false;
	}

	// Buffer data is available, return true.
    return Status == EReadbackStatus::BufferInitialized;
}

bool FSkinWeightProfilesData::HandleDelayedLoads()
{
	return GHandleDelayedLoads != 0;
}

bool FSkinWeightProfilesData::AllowCPU()
{
	return GAllowCPU != 0;
}

bool FSkinWeightProfilesData::HasProfileStack(const FSkinWeightProfileStack& InProfileStack) const
{
	UE::TReadScopeLock Lock(ProfileBufferMapLock);
	check(InProfileStack == InProfileStack.Normalized());
	return ProfileStackToBuffer.Contains(InProfileStack);
}

void FSkinWeightProfilesData::InitialiseProfileBuffer(const FSkinWeightProfileStack& InProfileStack)
{
	LLM_SCOPE(ELLMTag::SkeletalMesh);

	// Have we already constructed this particular profile stack?
	if (HasProfileStack(InProfileStack))
	{
		return;
	}

	if (BaseBuffer)
	{
		const uint8* BaseBufferData;
		const uint8* BaseLookupData;

		const bool bIsCPUData =
			(AllowCPU() && HandleDelayedLoads() && BaseBuffer->GetDataVertexBuffer()->IsWeightDataValid()) ||
			(!HandleDelayedLoads() && BaseBuffer->GetNeedsCPUAccess());  

		// If we have the weight data, then just use that directly. Otherwise, assume that we've been called as a result of a successful
		// GPU readback.
		if (bIsCPUData)
		{
			BaseBufferData = BaseBuffer->GetDataVertexBuffer()->GetWeightData();
			BaseLookupData = BaseBuffer->GetLookupVertexBuffer()->GetLookupData();
		}
		else
		{
			// Make sure we have a lock on the readback data, in case ResetGPUReadback is called while trying to access the data.
			ReadbackData.Mutex.Lock();
			ensure(IsDataReadbackFinished());
			BaseBufferData = ReadbackData.ReadbackData.GetData();
			BaseLookupData = ReadbackData.LookupReadbackData.GetData();
		}

		const bool bHasLookupData = !BaseBuffer->GetVariableBonesPerVertex() || BaseLookupData != nullptr;
		if (ensure(BaseBufferData && bHasLookupData))
		{
			FSkinWeightVertexBuffer* OverrideBuffer = new FSkinWeightVertexBuffer();
			OverrideBuffer->SetNeedsCPUAccess(BaseBuffer->GetNeedsCPUAccess());

			// Hold the write lock across Add + Apply so concurrent readers (CreateRHIBuffers
			// on the streaming worker, GetSkinWeightVertexBuffer on the render thread) cannot
			// observe the entry while its WeightData / Data / NumBoneWeights are still being
			// populated. See CreateRHIBuffers for the full contract.
			{
				UE::TWriteScopeLock Lock(ProfileBufferMapLock);
				ProfileStackToBuffer.Add(InProfileStack, OverrideBuffer);
				ApplyOverrideProfileStack(InProfileStack, OverrideBuffer, BaseBufferData, BaseLookupData);
				SetReadbackStatus(EReadbackStatus::BufferInitialized);
			}

			if (!bIsCPUData)
			{
				// Unlock the readback data as soon as we're done with it.
				ReadbackData.Mutex.Unlock();
				PendingProfileStack = FSkinWeightProfileStack();
			}
			
#if RHI_ENABLE_RESOURCE_INFO
			const FName OwnerName = FName(InProfileStack.GetUniqueId() + TEXT("_FSkinWeightProfilesData"));
			OverrideBuffer->SetOwnerName(OwnerName);
#endif
			OverrideBuffer->BeginInitResources();
		}
		else if (!bIsCPUData)
		{
			// Unlock the readback data immediately in case of failure.
			ReadbackData.Mutex.Unlock();
		}

	}
}

void FSkinWeightProfilesData::ApplyOverrideProfileStack(
	const FSkinWeightProfileStack& InProfileStack,
	FSkinWeightVertexBuffer* OverrideBuffer,
	const uint8* BaseBufferData,
	const uint8* BaseLookupData
	)
{
	if (!BaseBufferData)
	{
		BaseBufferData = BaseBuffer->GetDataVertexBuffer()->GetWeightData();
		BaseLookupData = BaseBuffer->GetLookupVertexBuffer()->GetLookupData();
	}
	
	OverrideBuffer->CopyMetaData(*BaseBuffer);
	OverrideBuffer->CopySkinWeightRawDataFromBuffer(BaseBufferData, BaseLookupData, BaseBuffer->GetNumVertices());
	
	for (int32 LayerIndex = 0; LayerIndex < FSkinWeightProfileStack::MaxLayerCount; ++LayerIndex)
	{
		if (FName ProfileName = InProfileStack.Layers[LayerIndex];
			!ProfileName.IsNone())
		{
			FScopeLock ScopeLock(&OverrideDataLock);
			
			if (const FRuntimeSkinWeightProfileData* ProfilePtr = OverrideData.Find(ProfileName))
			{
				// Only copy the base buffer's weights when applying the first layer.
				ProfilePtr->ApplyOverrides(OverrideBuffer);
			}	
		}
	}

}

void FSkinWeightProfilesData::InitRHIForStreaming(
	const TArray<TPair<FSkinWeightProfileStack, FSkinWeightRHIInfo>>& IntermediateBuffers,
	FRHIResourceReplaceBatcher& Batcher
	)
{
	// Write lock: publishing new VertexBufferRHI handles via the Batcher. Pair this with
	// the write lock taken by CreateRHIBuffers / ReleaseRHIForStreaming so the streaming
	// pipeline runs as one critical section per LOD.
	UE::TWriteScopeLock Lock(ProfileBufferMapLock);
	for (int32 Idx = 0; Idx < IntermediateBuffers.Num(); ++Idx)
	{
		const FSkinWeightProfileStack& ProfileStack = IntermediateBuffers[Idx].Key;
		const FSkinWeightRHIInfo& IntermediateBuffer = IntermediateBuffers[Idx].Value;

		// ReleaseResources on the game thread can remove the stack between CreateRHIBuffers and this call, its intermediate buffers are then dropped with the array.
		if (FSkinWeightVertexBuffer* const* BufferPtr = ProfileStackToBuffer.Find(ProfileStack))
		{
			(*BufferPtr)->InitRHIForStreaming(IntermediateBuffer, Batcher);
		}
		else
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "Skin weight profile stack %ls released during a LOD stream in, dropping its intermediate RHI buffers.", *ProfileStack.GetUniqueId());
		}
	}
}

void FSkinWeightProfilesData::ReleaseRHIForStreaming(FRHIResourceReplaceBatcher& Batcher)
{
	ReadbackData.bLODStreamedIn_RenderThread = false;

	// Write lock: nulling VertexBufferRHI handles via the Batcher. See CreateRHIBuffers
	// for the contract — buffer-content access (including RHI pointer publication) requires
	// the write lock so concurrent readers cannot observe a torn state.
	UE::TWriteScopeLock Lock(ProfileBufferMapLock);
	for (TPair<FSkinWeightProfileStack, FSkinWeightVertexBuffer*>& Item: ProfileStackToBuffer)
	{
		Item.Value->ReleaseRHIForStreaming(Batcher);
	}
}

void FSkinWeightProfilesData::MarkStreamedIn()
{
	ReadbackData.bLODStreamedIn_RenderThread = true;
}

void FRuntimeSkinWeightProfileData::ApplyOverrides(FSkinWeightVertexBuffer* OverrideBuffer) const
{
	if (OverrideBuffer && OverrideBuffer->GetVariableBonesPerVertex())
	{
		ApplyOverridesToVariableLayout(*OverrideBuffer);
		return;
	}

	if (OverrideBuffer)
	{
		uint8* TargetSkinWeightData = OverrideBuffer->GetDataVertexBuffer()->GetWeightData();

		const uint8 VertexStride = OverrideBuffer->GetConstantInfluencesVertexStride();
		const uint32 BoneIndexByteSize = OverrideBuffer->GetBoneIndexByteSize();
		const uint32 BoneWeightByteSize = OverrideBuffer->GetBoneWeightByteSize();
		const uint8 WeightDataOffset = BoneIndexByteSize * OverrideBuffer->GetMaxBoneInfluences();

		if (!ensureMsgf(BoneWeights.IsEmpty() || BoneIDs.Num() * BoneWeightByteSize == BoneWeights.Num() * BoneIndexByteSize,
			TEXT("Stale skin weight profile: BoneIDs packed at a different bone-index width than the runtime buffer (%u bytes). Skipping override."),
			BoneIndexByteSize))
		{
			return;
		}

		// Apply overrides
		for (auto VertexIndexOverridePair : VertexIndexToInfluenceOffset)
		{
			const uint32 VertexIndex = VertexIndexOverridePair.Key;
			const uint32 InfluenceOffset = VertexIndexOverridePair.Value;

			uint8* BoneData = TargetSkinWeightData + (VertexIndex * VertexStride);
			uint8* WeightData = BoneData + WeightDataOffset;

#if !UE_BUILD_SHIPPING
			uint32 VertexOffset = 0;
			uint32 VertexInfluenceCount = 0;
			OverrideBuffer->GetVertexInfluenceOffsetCount(VertexIndex, VertexOffset, VertexInfluenceCount);
			check(NumWeightsPerVertex <= VertexInfluenceCount);
			check((void*)(((uint8*)TargetSkinWeightData) + VertexOffset) == (void*)BoneData);
#endif
			// BoneIDs either contains FBoneIndexType entries spanning (2) uint8 values, or single uint8 bone indices (1)
			FMemory::Memcpy(BoneData, &BoneIDs[InfluenceOffset * NumWeightsPerVertex * BoneIndexByteSize], BoneIndexByteSize * NumWeightsPerVertex);
			FMemory::Memcpy(WeightData, &BoneWeights[InfluenceOffset * NumWeightsPerVertex * BoneWeightByteSize], BoneWeightByteSize * NumWeightsPerVertex);
		}
	}
}

void FRuntimeSkinWeightProfileData::ApplyDefaultOverride(FSkinWeightVertexBuffer* Buffer) const
{
	if (Buffer && Buffer->GetVariableBonesPerVertex())
	{
		ApplyOverridesToVariableLayout(*Buffer);
		return;
	}

	if (Buffer)
	{
		const int32 ExpectedNumVerts = Buffer->GetNumVertices();
		if (ExpectedNumVerts)
		{
			uint8* TargetSkinWeightData = (uint8*)Buffer->GetDataVertexBuffer()->GetWeightData();

			const uint8 VertexStride = Buffer->GetConstantInfluencesVertexStride();
			const uint32 BoneIndexByteSize = Buffer->GetBoneIndexByteSize();
			const uint32 BoneWeightByteSize = Buffer->GetBoneWeightByteSize();
			const uint8 WeightDataOffset = BoneIndexByteSize * Buffer->GetMaxBoneInfluences();

			if (!ensureMsgf(BoneWeights.IsEmpty() || BoneIDs.Num() * BoneWeightByteSize == BoneWeights.Num() * BoneIndexByteSize,
				TEXT("Stale skin weight profile: BoneIDs packed at a different bone-index width than the runtime buffer (%u bytes). Skipping override."),
				BoneIndexByteSize))
			{
				return;
			}

			for (auto VertexIndexOverridePair : VertexIndexToInfluenceOffset)
			{
				const uint32 VertexIndex = VertexIndexOverridePair.Key;
				const uint32 InfluenceOffset = VertexIndexOverridePair.Value;

				const uint8* BoneData = TargetSkinWeightData + (VertexIndex * VertexStride);
				const uint8* WeightData = BoneData + WeightDataOffset;

#if !UE_BUILD_SHIPPING
				uint32 VertexOffset = 0;
				uint32 VertexInfluenceCount = 0;
				Buffer->GetVertexInfluenceOffsetCount(VertexIndex, VertexOffset, VertexInfluenceCount);
				check(NumWeightsPerVertex <= VertexInfluenceCount);
				check((void*)(((uint8*)TargetSkinWeightData) + VertexOffset) == (void*)BoneData);
#endif
				// BoneIDs either contains FBoneIndexType entries spanning (2) uint8 values, or single uint8 bone indices (1)
				FMemory::Memcpy((void*)BoneData, &BoneIDs[InfluenceOffset * NumWeightsPerVertex * BoneIndexByteSize], BoneIndexByteSize * NumWeightsPerVertex);
				FMemory::Memcpy((void*)WeightData, &BoneWeights[InfluenceOffset * NumWeightsPerVertex * BoneWeightByteSize], BoneWeightByteSize * NumWeightsPerVertex);
			}
		}
	}
}

void FRuntimeSkinWeightProfileData::ApplyOverridesToVariableLayout(FSkinWeightVertexBuffer& Buffer) const
{
	const uint32 BoneIndexByteSize = Buffer.GetBoneIndexByteSize();
	const uint32 BoneWeightByteSize = Buffer.GetBoneWeightByteSize();

	if (!ensureMsgf(BoneWeights.IsEmpty() || BoneIDs.Num() * BoneWeightByteSize == BoneWeights.Num() * BoneIndexByteSize,
		TEXT("Stale skin weight profile: BoneIDs packed at a different bone-index width than the runtime buffer (%u bytes). Skipping override."),
		BoneIndexByteSize))
	{
		return;
	}

	// An override can change a vertex's influence count, so the weights are decoded, overridden and packed again.
	TArray<FSkinWeightInfo> VertexWeights;
	Buffer.GetSkinWeights(VertexWeights);

	const int32 NumInfluences = FMath::Min<int32>(NumWeightsPerVertex, MAX_TOTAL_INFLUENCES);
	for (const TPair<uint32, uint32>& VertexIndexOverridePair : VertexIndexToInfluenceOffset)
	{
		const int32 VertexIndex = static_cast<int32>(VertexIndexOverridePair.Key);
		if (!VertexWeights.IsValidIndex(VertexIndex))
		{
			continue;
		}

		FSkinWeightInfo& Weights = VertexWeights[VertexIndex];
		FMemory::Memzero(Weights);

		const uint32 FirstInfluence = VertexIndexOverridePair.Value * NumWeightsPerVertex;
		for (int32 InfluenceIndex = 0; InfluenceIndex < NumInfluences; ++InfluenceIndex)
		{
			const uint8* BoneID = &BoneIDs[(FirstInfluence + InfluenceIndex) * BoneIndexByteSize];
			const uint8* BoneWeight = &BoneWeights[(FirstInfluence + InfluenceIndex) * BoneWeightByteSize];

			if (BoneIndexByteSize == sizeof(FBoneIndexType))
			{
				FMemory::Memcpy(&Weights.InfluenceBones[InfluenceIndex], BoneID, sizeof(FBoneIndexType));
			}
			else
			{
				Weights.InfluenceBones[InfluenceIndex] = *BoneID;
			}

			// 8-bit weights expand to 16 bits the same way the buffer reads them, so packing restores them exactly.
			if (BoneWeightByteSize == sizeof(uint16))
			{
				FMemory::Memcpy(&Weights.InfluenceWeights[InfluenceIndex], BoneWeight, sizeof(uint16));
			}
			else
			{
				Weights.InfluenceWeights[InfluenceIndex] = static_cast<uint16>((*BoneWeight << 8) | *BoneWeight);
			}
		}
	}

	Buffer = VertexWeights;
}
