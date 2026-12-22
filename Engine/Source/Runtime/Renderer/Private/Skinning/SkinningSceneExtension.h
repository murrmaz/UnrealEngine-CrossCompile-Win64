// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Misc/EnumClassFlags.h"
#include "SpanAllocator.h"
#include "Containers/Map.h"
#include "Containers/Ticker.h"
#include "SceneExtensions.h"
#include "Skinning/SkinningTransformProvider.h"
#include "Skinning/SkinningCacheTypes.h"
#include "SkinningDefinitions.h"
#include "RendererPrivateUtils.h"
#include "InstanceCulling/InstanceCullingManager.h"
#include "Matrix3x4.h"
#include "Delegates/DelegateCombinations.h"
#include "Delegates/Delegate.h"
#include "SkeletalMeshUpdater.h"
#include "SceneRendering.h"

class FSkinningCacheScheduler;
class FSkinningDeformationInputs;
class FSkinningSceneParameters;
struct FGPUSceneWriteDelegateParams;

namespace UE::SkinnedGeometry
{
	class FReadbacks;
}

namespace UE::SkinningCache
{
	struct FPrimitiveDescInputs;
}

class FSkinnedSceneProxy;

// Resolves a monotonic FGameTime for scene-update passes that have no authoritative per-view-family
// time (e.g. changeset-less FScene::Update flushes, as issued by Movie Render Graph). When an
// authoritative time is supplied it is used directly and its time-dilation ratio is cached; otherwise
// the gap is estimated from measured wall-clock time and the last known ratio, so callers always see
// continuous, non-dropped elapsed time instead of a skipped or zeroed update.
class FSceneTimeTracker
{
public:
	FGameTime ResolveCurrentTime(const FGameTime* AuthoritativeTime)
	{
		const double NowRealSeconds = FPlatformTime::Seconds();
		const double RealDeltaSeconds = bHasPreviousUpdate ? (NowRealSeconds - PreviousRealSeconds) : 0.0;
		PreviousRealSeconds = NowRealSeconds;
		bHasPreviousUpdate = true;

		if (AuthoritativeTime != nullptr)
		{
			if (AuthoritativeTime->GetDeltaRealTimeSeconds() > 0.0f)
			{
				CachedTimeDilation = AuthoritativeTime->GetTimeDilation();
			}
			AccumulatedRealSeconds = AuthoritativeTime->GetRealTimeSeconds();
			AccumulatedWorldSeconds = AuthoritativeTime->GetWorldTimeSeconds();
			return *AuthoritativeTime;
		}

		const float EstimatedWorldDelta = (float)RealDeltaSeconds * CachedTimeDilation;
		AccumulatedRealSeconds += RealDeltaSeconds;
		AccumulatedWorldSeconds += EstimatedWorldDelta;

		return FGameTime::CreateDilated(AccumulatedRealSeconds, (float)RealDeltaSeconds, AccumulatedWorldSeconds, EstimatedWorldDelta);
	}

private:
	double PreviousRealSeconds = 0.0;
	double AccumulatedRealSeconds = 0.0;
	double AccumulatedWorldSeconds = 0.0;
	float CachedTimeDilation = 1.0f;
	bool bHasPreviousUpdate = false;
};

// Packed-offset buffers that can overflow their header bitfield.
enum class ESkinningBufferOverflow : uint8
{
	None        = 0,
	ObjectSpace = 1 << 0,
	Hierarchy   = 1 << 1,
	Transform   = 1 << 2,
};
ENUM_CLASS_FLAGS(ESkinningBufferOverflow);

class FSkinningSceneExtension : public ISceneExtension, public ISkinningSceneExtension
{
	DECLARE_SCENE_EXTENSION(RENDERER_API, FSkinningSceneExtension);
	struct FHeaderData;

public:
	class FUpdater;

	class FRenderer : public ISceneExtensionRenderer
	{
		DECLARE_SCENE_EXTENSION_RENDERER(FRenderer, FSkinningSceneExtension);
	
	public:
		FRenderer(FSceneRendererBase& InSceneRenderer, FSkinningSceneExtension& InSceneData)
			: ISceneExtensionRenderer(InSceneRenderer)
			, SceneData(&InSceneData)
		{}

		virtual void PreVisibilityTasks(FRDGBuilder& GraphBuilder) override;
		virtual void UpdateViewData(FRDGBuilder& GraphBuilder, const FRendererViewDataManager& ViewDataManager) override;
		virtual void PreRender(FRDGBuilder& GraphBuilder) override;
		virtual void PostRender(FRDGBuilder& GraphBuilder) override;

		virtual void UpdateSceneUniformBuffer(FRDGBuilder& GraphBuilder, FSceneUniformBuffer& Buffer) override;

	private:
		FSkinningSceneExtension* SceneData = nullptr;
		FRDGBufferSRVRef BatchAnimSlotUsageSRV = nullptr;
	};

	friend class FUpdater;

	explicit FSkinningSceneExtension(FScene& InScene);
	virtual ~FSkinningSceneExtension();

	virtual void InitExtension(FScene& InScene) override;

	virtual ISceneExtensionUpdater* CreateUpdater() override;
	virtual ISceneExtensionRenderer* CreateRenderer(FSceneRendererBase& InSceneRenderer, const FEngineShowFlags& EngineShowFlags) override;

	RENDERER_API void GetSkinnedPrimitives(TArray<FPrimitiveSceneInfo*>& OutPrimitives) const;

	/** Number of Nanite skinned primitives currently registered. */
	int32 GetNumNaniteHeaders() const { return NumNaniteHeaders; }

	/** Number of Nanite skinned primitives with at least one LOD0 section flagged with bRecomputeTangent. */
	int32 GetNumNaniteRecomputeTangentsHeaders() const { return NumNaniteRecomputeTangentsHeaders; }

	RENDERER_API static const FSkinningTransformProvider::FProviderId& GetRefPoseProviderId();
	RENDERER_API static const FSkinningTransformProvider::FProviderId& GetMeshObjectProviderId();

	//~ Begin ISkinningSceneExtension Interface
	virtual void RegisterUniqueAnimationCountOverride(const FSkinningAssetBatchKey& Key, uint32 NewCount) override;
	virtual void UnregisterUniqueAnimationCountOverride(const FSkinningAssetBatchKey& Key) override;
	virtual uint32 GetUniqueAnimationCount(const FSkinningAssetBatchKey& Key) const override;
	virtual FSkinningRayTracingView GetRayTracingView(const FSkeletalMeshObject* MeshObject) const override;
	virtual FSkinnedGeometry GetSkinnedGeometry(FRDGBuilder& GraphBuilder, const FSkeletalMeshObject& MeshObject) override;
	virtual void UseExternalBoneTransforms(FRDGBuilder& GraphBuilder) override;
	virtual bool GetSceneDeformationInputs(const FSkeletalMeshObject& MeshObject, FGPUSkinSceneDeformationInputs& OutInputs, TArray<FGPUSkinSceneClothPose>& OutClothPoses) override;
#if !UE_BUILD_SHIPPING
	virtual void RequestPoseReadback(const FSkeletalMeshObject* MeshObject, uint32 InstanceIndex, bool bRayTracing, TFunction<void(UE::SkinningCache::FPoseReadback&&)>&& OnReadback) override;
	virtual void RequestDeformationInputReadback(const FSkeletalMeshObject* MeshObject, bool bRayTracing, TFunction<void(UE::DeformationInputs::FReadback&&)>&& OnReadback) override;
	virtual void RequestSkinnedGeometryReadback(const FSkeletalMeshObject* MeshObject, TFunction<void(UE::SkinnedGeometry::FReadback&&)>&& OnReadback) override;
#endif
	//~ End ISkinningSceneExtension Interface

	const FSkinningCacheScheduler* GetSkinningCacheScheduler() const
	{
		return SkinningCacheScheduler.Get();
	}

	/**
	 * Declares work that reads whether skinned meshes draw inline or from their cached static meshes (view relevance): Prerequisites gets
	 * the current scene update's raster mode switch, after which the primitives the budget turned away draw inline.
	 */
	void DeclareRasterModeReadAccess(UE::Tasks::FTaskEvent& Prerequisites) const;

private:
	enum ETask : uint32
	{
		FreeBufferSpaceTask,
		InitHeaderDataTask,
		InitUpdateListTask,
		AllocBufferSpaceTask,
		UploadHeaderDataTask,
		UploadHierarchyDataTask,
		UploadTransformDataTask,
		VertexFactoryUploadTask,

		NumTasks
	};

	struct FHeaderData
	{
		FPrimitiveSceneInfo* PrimitiveSceneInfo	= nullptr;
		FSkinningSceneExtensionProxy* Proxy     = nullptr;
		const FSkeletalMeshObject* MeshObject   = nullptr;
		FGuid ProviderId;
		FSkinningAssetBatchKey BatchKey;
		UE::SkinningCache::FSingleMeshPose SingleMeshPose;
		uint32 UpdateCounter                     = 0;
		uint32 BoneMapBufferOffset               = INDEX_NONE;
		uint32 BoneMapBufferCount                = 0;
		uint32 ObjectSpaceBufferOffset           = INDEX_NONE;
		uint32 ObjectSpaceBufferCount            = 0;
		uint32 HierarchyBufferOffset             = INDEX_NONE;
		uint32 HierarchyBufferCount              = 0;
		uint32 TransformBufferOffset             = INDEX_NONE;
		uint32 TransformBufferCount              = 0;
		uint32 PreviousTransformBufferOffset     = INDEX_NONE;
		uint32 PreviousTransformBufferCount      = 0;
		uint32 UniqueAnimationCount              = 1;
		uint32 RecomputeTangentsMaterialMask     = 0;
		uint32 RecomputeTangentsVertexMask[2]    = { 0, 0 };
		uint32 NaniteClothRecordOffset           = INDEX_NONE; // Byte offset in the deformation input storage, set at header upload
		uint32 NaniteDeformationTile             = INDEX_NONE; // Tile of the Nanite deformation atlas, set at header upload
		float  NaniteDeformationMaxDelta         = 0.0f;
		uint32 NaniteDeformationUVChannel        = 0;
		uint32 NaniteDeformationPreviousFrame    = 0;          // See FSkinningHeader, set at header upload
		uint16 MaxTransformCount                 = 0;
		uint16 MaxBoneMapCount                   = 0;
		uint16 MaxBoneHierarchyCount             = 0;
		uint16 MaxObjectSpaceCount               = 0;
		EDirtyBoneTransforms DirtyBoneTransforms = EDirtyBoneTransforms::All;
		uint8  MaxInfluenceCount                 = 0;
		uint8  bVertexFactoryDirty               = false; // Separate byte due to write by task
		uint8  bHasScale : 1                     = false;
		uint8  bIsBatched : 1                    = false;
		uint8  bIsInstanced : 1                  = false;
		uint8  bIsRefPose : 1                    = false;
		uint8  bIsNanite : 1                     = false;
		uint8  CurrentTransformSlot : 1          = 0;
		uint8  bRefPoseFallback : 1             = false;

		FSkinningAssetBatchKey GetBatchKey() const
		{
			return BatchKey;
		}

		FSkinningHeader Pack() const
		{
			Validate();

			FSkinningHeader Output;

			if (bRefPoseFallback)
			{
				FMemory::Memzero(&Output, sizeof(Output));
				Output.HierarchyBufferOffset	= SKINNING_BUFFER_HIERARCHY_OFFSET_INVALID;
				Output.TransformBufferOffset	= SKINNING_BUFFER_TRANSFORM_OFFSET_INVALID;
				Output.ObjectSpaceBufferOffset	= SKINNING_BUFFER_OBJECT_SPACE_OFFSET_INVALID;
				Output.bIsRefPose				= true;
				Output.RecomputeTangentsMaterialMask = RecomputeTangentsMaterialMask;
				Output.RecomputeTangentsVertexMask0 = RecomputeTangentsVertexMask[0];
				Output.RecomputeTangentsVertexMask1 = RecomputeTangentsVertexMask[1];
				Output.bHasNaniteCloth			= NaniteClothRecordOffset != INDEX_NONE;
				Output.NaniteClothRecordOffset	= NaniteClothRecordOffset != INDEX_NONE ? NaniteClothRecordOffset : 0;
				PackNaniteDeformation(Output);
				return Output;
			}

			Output.HierarchyBufferOffset	= HierarchyBufferOffset;
			Output.TransformBufferOffset	= TransformBufferOffset;
			Output.ObjectSpaceBufferOffset	= ObjectSpaceBufferOffset != INDEX_NONE ? ObjectSpaceBufferOffset : 0;
			Output.MaxTransformCount		= MaxTransformCount;
			Output.MaxInfluenceCount		= MaxInfluenceCount;
			Output.bHasScale				= bHasScale;
			Output.bIsRefPose				= bIsRefPose;
			Output.CurrentTransformSlot		= CurrentTransformSlot;
			Output.Unused					= 0;
			Output.RecomputeTangentsMaterialMask = RecomputeTangentsMaterialMask;
			Output.RecomputeTangentsVertexMask0 = RecomputeTangentsVertexMask[0];
			Output.RecomputeTangentsVertexMask1 = RecomputeTangentsVertexMask[1];
			Output.bHasNaniteCloth			= NaniteClothRecordOffset != INDEX_NONE;
			Output.NaniteClothRecordOffset	= NaniteClothRecordOffset != INDEX_NONE ? NaniteClothRecordOffset : 0;
			PackNaniteDeformation(Output);
			return Output;
		}

		void PackNaniteDeformation(FSkinningHeader& Output) const
		{
			const bool bHasNaniteDeformation = NaniteDeformationTile != INDEX_NONE;

			Output.bHasNaniteDeformation     = bHasNaniteDeformation;
			Output.NaniteDeformationPreviousFrame = NaniteDeformationPreviousFrame;
			Output.NaniteDeformationTile     = bHasNaniteDeformation ? NaniteDeformationTile : 0;
			Output.NaniteDeformationUVChannel = bHasNaniteDeformation ? NaniteDeformationUVChannel : 0;
			// Culling extends bounds by this distance: the half float must not round below it
			// and has to stay finite, as culling takes the bound through bone transforms
			Output.NaniteDeformationMaxDelta = bHasNaniteDeformation
				? FFloat16(FMath::Min(NaniteDeformationMaxDelta * 1.001f + UE_KINDA_SMALL_NUMBER, FFloat16::MaxF16Float)).Encoded
				: 0;
		}

		void Validate() const
		{
			if (bRefPoseFallback)
			{
				// Offsets were released; Pack emits a zeroed header, so there is nothing to validate.
				return;
			}

			check(TransformBufferOffset	<= SKINNING_BUFFER_TRANSFORM_OFFSET_MAX);
			check(HierarchyBufferOffset == INDEX_NONE || HierarchyBufferOffset <= SKINNING_BUFFER_HIERARCHY_OFFSET_MAX);
			check(ObjectSpaceBufferOffset == INDEX_NONE || ObjectSpaceBufferOffset <= SKINNING_BUFFER_OBJECT_SPACE_OFFSET_MAX);
			check(MaxInfluenceCount		<= SKINNING_BUFFER_INFLUENCE_MAX);
		}
	};

	/** Header data stored densely and looked up by scene primitive id; removal moves the last header into the freed element. */
	class FHeaderDataTable
	{
	public:
		bool IsValidIndex(int32 PrimitiveId) const
		{
			return DenseIndices.IsValidIndex(PrimitiveId) && DenseIndices[PrimitiveId] != INDEX_NONE;
		}

		FHeaderData& operator[](int32 PrimitiveId)
		{
			return Headers[DenseIndices[PrimitiveId]];
		}

		const FHeaderData& operator[](int32 PrimitiveId) const
		{
			return Headers[DenseIndices[PrimitiveId]];
		}

		void EmplaceAt(int32 PrimitiveId, const FHeaderData& Header);
		void RemoveAt(int32 PrimitiveId);

		int32 Num() const
		{
			return Headers.Num();
		}

		/** One past the highest primitive id ever stored; never shrinks. */
		int32 GetMaxIndex() const
		{
			return DenseIndices.Num();
		}

		FHeaderData* begin()
		{
			return Headers.GetData();
		}

		FHeaderData* end()
		{
			return Headers.GetData() + Headers.Num();
		}

		const FHeaderData* begin() const
		{
			return Headers.GetData();
		}

		const FHeaderData* end() const
		{
			return Headers.GetData() + Headers.Num();
		}

	private:
		TArray<FHeaderData> Headers;
		TArray<int32> PrimitiveIds;
		TArray<int32> DenseIndices;
	};

	class FBuffers
	{
	public:
		FBuffers();

		TPersistentByteAddressBuffer<FSkinningHeader> HeaderDataBuffer;
		TPersistentByteAddressBuffer<uint32> PrimitiveToBatchBuffer;
		TPersistentByteAddressBuffer<uint32> BoneMapBuffer;
		TPersistentByteAddressBuffer<uint32> BoneHierarchyBuffer;
		TPersistentByteAddressBuffer<float> BoneObjectSpaceBuffer;
		FPersistentCompressedBoneTransformBuffer TransformDataBuffer;
		FRHIBuffer* TransformDataBufferRHI = nullptr;
		TRefCountPtr<FRHIShaderResourceView> TransformDataBufferSRV;
	};
	
	class FUploader
	{
	public:
		TByteAddressBufferScatterUploader<FSkinningHeader> HeaderDataUploader;
		TByteAddressBufferScatterUploader<uint32> PrimitiveToBatchUploader;
		TByteAddressBufferScatterUploader<uint32> BoneMapUploader;
		TByteAddressBufferScatterUploader<uint32> BoneHierarchyUploader;
		TByteAddressBufferScatterUploader<float> BoneObjectSpaceUploader;
		FCompressedBoneTransformBufferScatterUploader TransformDataUploader;
	};

	void FinishSkinningBufferUpload(
		FRDGBuilder& GraphBuilder,
		FSkinningSceneParameters* OutParams = nullptr,
		bool bUpdateStats = false
	);

	void PerformSkinning(
		FSkinningSceneParameters& Parameters,
		FRDGBuilder& GraphBuilder,
		const FGameTime& CurrentTime,
		FRDGBufferSRVRef BatchAnimSlotUsageSRV,
		ESkinningProviderPhase Phase,
		bool bIncludeActiveSlotProviders,
		const UE::Tasks::FTask& SkeletalMeshUploadTask
	);

	bool HasProvidersForPhase(ESkinningProviderPhase Phase);

	/** Makes the transforms and deformation inputs readable by views the graph doesn't track. */
	void UseExternalAccessMode(FRDGBuilder& GraphBuilder, const FSkinningSceneParameters& Parameters) const;

	void ResolveAttachments(FRDGBuilder& GraphBuilder);

	bool ProcessBufferDefragmentation();

	UWorld* GetWorld() const;

	// Wait for tasks that modify HeaderData - after this the size and main fields do not change.
	void WaitForHeaderDataUpdateTasks() const;

	bool HasUpdatedThisFrame() const
	{
		return LastUpdateFrameNumber == GFrameNumberRenderThread;
	}

private:
	bool GetHeaderFromMeshObject(const FSkeletalMeshObject* MeshObject, FHeaderData*& OutHeaderData, int32& OutPrimitiveIndex);

	void ApplyVertexFactoryChanges();

	/** Launches the switch of the draws of primitives this graph's plan moved to inline skinning, after the plan committed. */
	UE::Tasks::FTask LaunchInlineSwitch(FRDGBuilder& GraphBuilder, const UE::Tasks::FTask& SkeletalMeshUploadTask);

	void UpdateVertexFactoryUniformBuffers(FRHICommandListBase& RHICmdList, const FHeaderData& Data, TArray<FGPUSkinSceneClothPose>& ClothPoses) const;

	FSkinningSpanAllocator BoneMapAllocator;
	FSkinningSpanAllocator BoneHierarchyAllocator;
	FSkinningSpanAllocator ObjectSpaceAllocator;
	FSkinningSpanAllocator TransformAllocator;
	FSkinningSpanAllocator BatchIndexAllocator;
	FHeaderDataTable HeaderDatas;
	int32 NumNaniteHeaders = 0;
	int32 NumNaniteRecomputeTangentsHeaders = 0;
	TSet<int32> AllocatedHeaderDataIndices;
	TSet<int32> UnbatchedInstancedHeaderDataIndices;
	struct FBatchHeaderEntry
	{
		FHeaderData    HeaderData;
		TArray<int32>  PrimitiveIndices;
		uint32         BatchIndex = INDEX_NONE;
	};
	TMap<FSkinningAssetBatchKey, FBatchHeaderEntry> BatchHeaderDatas;
	TMap<FSkinningAssetBatchKey, uint32> UniqueAnimationCountOverrides;

	void ResizeBatchAnimationCount(FBatchHeaderEntry& Entry, uint32 NewCount);

	void ValidateDrawsFromCache() const;

	TUniquePtr<FBuffers> Buffers;
	TUniquePtr<FUploader> Uploader;
	TUniquePtr<FSkinningCacheScheduler> SkinningCacheScheduler;
	TUniquePtr<FSkinningDeformationInputs> DeformationInputs;
#if !UE_BUILD_SHIPPING
	TUniquePtr<UE::SkinnedGeometry::FReadbacks> SkinnedGeometryReadbacks;
#endif

	/** How the skinning cache serves the primitive: eligibility from its header, proxy settings and transform provider. */
	UE::SkinningCache::FPrimitiveDescInputs GetPrimitiveDescInputs(const FHeaderData& Data) const;

	TStaticArray<UE::Tasks::FTask, NumTasks> TaskHandles;
	uint32 UpdateCounter = 0;
	uint32 LastUpdateFrameNumber = 0;
	ESkinningBufferOverflow OverflowedBuffers = ESkinningBufferOverflow::None;
	ESkinningBufferOverflow PreviousOverflowedBuffers = ESkinningBufferOverflow::None;
	int32 VertexFactoryUpdateRequests = 0;
	TArray<int32> VertexFactoryUpdateList;
	bool bVertexFactoryFullUpload = false;

	bool Tick(float DeltaTime);

	struct FTickState : public FRefCountedObject
	{
		FVector CameraLocation = FVector::ZeroVector;
	};

	TRefCountPtr<FTickState> TickState{ new FTickState };
	FTSTicker::FDelegateHandle UpdateTimerHandle;

	TWeakObjectPtr<UWorld> WorldRef;
	FSceneTimeTracker SkinningTimeTracker;

public:
	RENDERER_API static void ProvideRefPoseTransforms(FSkinningTransformProvider::FProviderContext& Context);
	RENDERER_API static void ProvideMeshObjectTransforms(FSkinningTransformProvider::FProviderContext& Context);
};

class FSkinningSceneExtension::FUpdater : public ISceneExtensionUpdater
{
	DECLARE_SCENE_EXTENSION_UPDATER(FUpdater, FSkinningSceneExtension);

public:
	FUpdater(FSkinningSceneExtension& InSceneData);

	virtual void End() override;
	virtual void PreSceneUpdate(FRDGBuilder& GraphBuilder, const FScenePreUpdateChangeSet& ChangeSet) override;
	virtual void PostSceneUpdate(FRDGBuilder& GraphBuilder, const FScenePostUpdateChangeSet& ChangeSet) override;
	virtual void PostGPUSceneUpdate(FRDGBuilder& GraphBuilder) override;

	void PostMeshUpdate(
		FRDGBuilder& GraphBuilder,
		const TConstArrayView<FPrimitiveSceneInfo*>& SceneInfosWithStaticDrawListUpdate,
		const FSkeletalMeshUpdater::FSubmitData* SkeletalMeshSubmitData);

	void PerformSkinningSceneUpdate(FRDGBuilder& GraphBuilder, const FGameTime* CurrentTime);

	/** Launches the skinning cache's plan for the update's views (empty on an unrendered tick). */
	void LaunchPlan(FRDGBuilder& GraphBuilder);

private:
	void AddHeaderUpdate(FHeaderData& HeaderData, int32 PrimitiveIndex);

	bool HasPlanViews() const
	{
		return RenderViews.IsSet();
	}

	FSkinningSceneExtension* SceneData = nullptr;
	TOptional<UE::SkinningCache::Views::FViewSnapshots> RenderViews;
#if RHI_RAYTRACING
	/** The plan reads their ray tracing culling at launch, after view extensions' late camera updates, like visibility does. */
	TArray<const FViewInfo*, TInlineAllocator<4>> RayTracedViews;
#endif
	TArray<int32, FSceneRenderingArrayAllocator> AllocationUpdateList;
	TArray<int32, FSceneRenderingArrayAllocator> HeaderDataUpdateList;

	/** The skeletal mesh updater's buffer upload (morph target buffers) for this scene update. */
	UE::Tasks::FTask SkeletalMeshUploadTask;

	const bool bEnableAsync = true;
	bool bForceFullUpload = false;
	bool bDefragging = false;
	bool bHasRenderViews = false;

	TStaticArray<UE::Tasks::FTask, FSkinningSceneExtension::ETask::NumTasks> TaskHandles;

	void SetTaskHandle(ETask TaskType, const UE::Tasks::FTask& Task)
	{
		SceneData->TaskHandles[TaskType] = Task;
		TaskHandles[TaskType] = Task;
	}

	friend FSkinningSceneExtension;
};
