// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoneIndices.h"
#include "Misc/StringBuilder.h"
#include "Misc/RWSpinLock.h"
#include "RHIGPUReadback.h"
#include "Rendering/SkinWeightProfileStack.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "RenderingThread.h"
#include "String/Join.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"
#include "UObject/PerPlatformProperties.h"
#include <utility>

#include "SkinWeightProfile.generated.h"

#define UE_API RENDERASSETS_API

/** Structure storing user facing properties, and is used to identify profiles at the SkeletalMesh level*/
USTRUCT(ScriptPackage=Engine)
struct FSkinWeightProfileInfo
{
	GENERATED_BODY()

	/** Name of the Skin Weight Profile*/
	UPROPERTY(EditAnywhere, Category = SkinWeights)
	FName Name;
	
	/** Whether or not this Profile should be considered the Default loaded for specific LODs rather than the original Skin Weights of the Skeletal Mesh */
	UPROPERTY(EditAnywhere, Category = SkinWeights)
	FPerPlatformBool DefaultProfile;

	/** When DefaultProfile is set any LOD below this LOD Index will override the Skin Weights of the Skeletal Mesh with the Skin Weights from this Profile */
	UPROPERTY(EditAnywhere, Category = SkinWeights, meta=(EditCondition="DefaultProfile", ClampMin=0, DisplayName = "Default Profile from LOD Index"))
	FPerPlatformInt DefaultProfileFromLODIndex;
	
#if WITH_EDITORONLY_DATA
	UPROPERTY(VisibleAnywhere, Category = SkinWeights)
	TMap<int32, FString> PerLODSourceFiles;
#endif
};

/** Runtime structure containing the set of override weights and the associated vertex indices */
struct FRuntimeSkinWeightProfileData
{
	/** Structure containing per Skin Weight offset and length */
	struct FSkinWeightOverrideInfo
	{
		/** Offset into FRuntimeSkinWeightOverrideData.Weights */
		uint32 InfluencesOffset;
#if WITH_EDITORONLY_DATA
		/** Number of influences to be read from FRuntimeSkinWeightOverrideData.Weights */
		uint8 NumInfluences_DEPRECATED;
#endif
		friend FArchive& operator<<(FArchive& Ar, FSkinWeightOverrideInfo& OverrideInfo);
	};

	// Writes the weights of the profile into a buffer that holds the base weights. FSkinWeightProfilesData calls these, they are exported for the tests.
	UE_API void ApplyOverrides(FSkinWeightVertexBuffer* OverrideBuffer) const;
	UE_API void ApplyDefaultOverride(FSkinWeightVertexBuffer* Buffer) const;
	void ApplyOverridesToVariableLayout(FSkinWeightVertexBuffer& Buffer) const;

#if WITH_EDITORONLY_DATA
	/** Per skin weight offset into Weights array and number of weights stored */
	TArray<FSkinWeightOverrideInfo> OverridesInfo_DEPRECATED;
	/** Bulk data containing all Weights, stored as bone id in upper and weight in lower (8) bits */
	TArray<uint16> Weights_DEPRECATED;	
#endif 

	// Either contains FBoneIndexType or uint8 bone indices
	TArray<uint8> BoneIDs;
	TArray<uint8> BoneWeights;
	/** Map between Vertex Indices and the influence offset into BoneIDs/BoneWeights (DEPRECATED and entries of OverridesInfo) */
	TMap<uint32, uint32> VertexIndexToInfluenceOffset;

	uint8 NumWeightsPerVertex = 0;

	friend FArchive& operator<<(FArchive& Ar, FRuntimeSkinWeightProfileData& OverrideData);
};

struct FSkinWeightReadbackData
{
	mutable FCriticalSection Mutex;

	TUniquePtr<FRHIGPUBufferReadback> BufferReadback;
	TArray<uint8> ReadbackData;

	// Read back with the weights when the base buffer has variable bones per vertex.
	TUniquePtr<FRHIGPUBufferReadback> LookupBufferReadback;
	TArray<uint8> LookupReadbackData;

	uint32 ReadbackFinishedFrameIndex = std::numeric_limits<uint32>::max();

	// Source VB size snapshotted at EnqueueCopy; mismatch vs ReadbackData.Num() means LOD restreamed mid-readback.
	// 0 = no readback in flight.
	uint32 CapturedSize = 0;
	uint32 CapturedLookupSize = 0;

	// Debug: incremented each time a readback was skipped + retried due to size mismatch; logged on next successful readback.
	uint32 RetryCount = 0;

	// Cleared when a stream-out records the replace that empties this LOD's buffers, set again once the stream-in refilling them is submitted.
	bool bLODStreamedIn_RenderThread = true;
};

/** Runtime structure for keeping track of skin weight profile(s) and the associated buffer */
struct FSkinWeightProfilesData
{
	UE_API void Init(FSkinWeightVertexBuffer* InBaseBuffer);

	UE_API ~FSkinWeightProfilesData();

#if !WITH_EDITOR
	/**
	 * Writes the weights of a profile into the base buffer. No other profile can be used after that.
	 * Not in editor builds, where the changed base buffer could be saved into the asset.
	 */
	UE_API void OverrideBaseBuffer(const FName& ProfileName);
#endif
	/**
	 * Makes a buffer for a profile from the CPU copy of the base weights, and uses it instead of the base buffer.
	 * Does nothing if there is no data for the profile.
	 */
	UE_API void CreateDefaultOverrideBuffer(const FName& ProfileName, const FName& OwnerName);
	/** Uses the buffer of this stack instead of the base buffer. If the stack has no buffer yet, only the stack is stored. */
	UE_API void SetDefaultProfileStack(const FSkinWeightProfileStack& InProfileStack);
	/** Goes back to the base buffer, after CreateDefaultOverrideBuffer or SetDefaultProfileStack. */
	UE_API void ClearDefaultProfileStack();
	FSkinWeightVertexBuffer* GetDefaultOverrideBuffer() const { return DefaultOverrideSkinWeightBuffer; }

	// Buffer lookup for layered profiles.
	UE_API FSkinWeightVertexBuffer* GetOverrideBuffer(const FSkinWeightProfileStack& InProfileStack) const;
	UE_API bool ContainsOverrideBuffer(const FSkinWeightProfileStack& InProfileStack) const;
	/** Like ContainsOverrideBuffer, for a stack that is already normalized. */
	UE_API bool HasProfileStack(const FSkinWeightProfileStack& InProfileStack) const;

	/** Whether InBuffer is the buffer currently held for InProfileStack, a pointer comparison only valid at the time of the call. */
	UE_API bool IsCurrentOverrideBuffer(const FSkinWeightProfileStack& InProfileStack, const FSkinWeightVertexBuffer* InBuffer) const;

	// Lookups for individual profiles.
	UE_API bool ContainsProfile(const FName& ProfileName) const;
	UE_API const FRuntimeSkinWeightProfileData* GetOverrideData(const FName& ProfileName) const;
	UE_API FRuntimeSkinWeightProfileData& AddOverrideData(const FName& ProfileName);

	UE_API void ReleaseResources();

	UE_API SIZE_T GetResourcesSize() const;
	UE_API SIZE_T GetCPUAccessMemoryOverhead() const;

	friend UE_API FArchive& operator<<(FArchive& Ar, FSkinWeightProfilesData& OverrideData);

	UE_API void SerializeMetaData(FArchive& Ar);

	UE_API void ReleaseCPUResources();

	UE_API void CreateRHIBuffers(FRHICommandListBase& RHICmdList, TArray<TPair<FSkinWeightProfileStack, FSkinWeightRHIInfo>>& OutBuffers);

	UE_API void InitRHIForStreaming(const TArray<TPair<FSkinWeightProfileStack, FSkinWeightRHIInfo>>& IntermediateBuffers, FRHIResourceReplaceBatcher& Batcher);
	UE_API void ReleaseRHIForStreaming(FRHIResourceReplaceBatcher& Batcher);
	/** Render thread, once the command list of the stream-in that refills this LOD is submitted. */
	UE_API void MarkStreamedIn();

	bool IsDefaultOverridden() const { return bDefaultOverridden; }
	bool IsStaticOverridden() const { return bStaticOverridden; }
	FSkinWeightProfileStack GetDefaultProfileStack() const { return DefaultProfileStack; }

	/** True the first time it is called, so that the caller logs only once that the base buffer is overridden. */
	bool ShouldEmitOverrideWarning() { return !std::exchange(bEmittedOverrideWarning, true); }

	enum class EReadbackStatus : uint32
	{
		None = 0,
		PendingGPUReadback,
		GPUReadbackEnqueued,
		DataReadbackEnqueued,
		DataReadbackFinished,
		BufferInitialized
	};

	inline EReadbackStatus GetReadbackStatus() const { return (EReadbackStatus)ReadbackStatus.Load(); }
	inline const FSkinWeightProfileStack& GetPendingProfileStack() const { return PendingProfileStack; }
	inline void SetPendingProfileStack(FSkinWeightProfileStack InProfileStack) { PendingProfileStack = InProfileStack; }
	
	/** Makes the buffer of a normalized stack, from the CPU copy of the base weights or from a finished readback. */
	UE_API void InitialiseProfileBuffer(const FSkinWeightProfileStack& InProfileStack);

	// The steps of the GPU readback. PumpGPUReadback runs the next one.
	UE_API void PumpGPUReadback();
	UE_API bool IsPendingReadback() const;
	UE_API void EnqueueGPUReadback();
	UE_API bool IsGPUReadbackFinished() const;
	UE_API void EnqueueDataReadback();
	UE_API bool IsDataReadbackPending() const;
	UE_API bool IsDataReadbackFinished() const;
	UE_API void ResetGPUReadback();

	/**
	* @returns	True if a call to EnqueueGPUReadback would actually issue an RT command that
	*			produces a GPU readback (i.e. base buffer / weight data is available, and CPU
	*			data is not already a usable substitute). Use this to decide whether it is
	*			worth registering stream-out protection or otherwise paying the readback cost.
	*/
	UE_API bool ShouldEnqueueGPUReadback() const;

	/**
	* @returns	Returns true if GPU Readback data is ready and buffer has been initialized. Otherwise,
	*			returns false and ticks the GPU Readback pump. If true, it is safe to update the skin
	*			weight override buffer for given Skeletal Mesh LOD this Skin Weight Data is associated
	*			with.
	*/
	UE_API bool DoReadbackIfNeeded(const FSkinWeightProfileStack& InProfileStack);

	static UE_API bool AllowCPU();
	static UE_API bool HandleDelayedLoads();

private:
	inline void SetReadbackStatus(EReadbackStatus InStatus) { ReadbackStatus.Store((uint32)InStatus); }
	void ReleaseBuffer(const FSkinWeightProfileStack& InProfileStack, bool bForceRelease = false);

	void ApplyOverrideProfileStack(const FSkinWeightProfileStack& InProfileStack, FSkinWeightVertexBuffer* OverrideBuffer, const uint8* BaseBufferData = nullptr, const uint8* BaseLookupData = nullptr);

	FSkinWeightVertexBuffer* BaseBuffer = nullptr;
	FSkinWeightVertexBuffer* DefaultOverrideSkinWeightBuffer = nullptr;

	TMap<FSkinWeightProfileStack, FSkinWeightVertexBuffer*> ProfileStackToBuffer;

	// Guards both the ProfileStackToBuffer map structure AND the contents of the
	// FSkinWeightVertexBuffer values stored in it (WeightData, Data, NumBoneWeights,
	// VertexBufferRHI). Any code path that mutates buffer contents — Apply, Init,
	// CreateRHIBuffer, InitRHI/ReleaseRHIForStreaming — must hold the WRITE lock.
	// The READ lock is only valid for "look up a pointer and stop" — once any
	// member of the buffer is touched (mutate or read of mutable state), promote
	// to write. This is required because Apply performs delete + new on WeightData
	// and concurrent readers must not observe a torn buffer.
	mutable UE::FRWSpinLock ProfileBufferMapLock;
	
	TMap<FName, FRuntimeSkinWeightProfileData> OverrideData;

	bool bDefaultOverridden = false;
	bool bStaticOverridden = false;
	
	FSkinWeightProfileStack DefaultProfileStack;

	FSkinWeightReadbackData ReadbackData;

	// Atomic GPU readback status as this can be modified from within
	// the render thread
	TAtomic<uint32> ReadbackStatus = 0;

	FSkinWeightProfileStack PendingProfileStack;
	
	bool bEmittedOverrideWarning = false;
	
	mutable FCriticalSection OverrideDataLock;
};

#undef UE_API

