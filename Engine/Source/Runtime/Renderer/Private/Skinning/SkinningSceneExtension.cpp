// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkinningSceneExtension.h"
#include "ShowFlags/EditorShowFlags.h"
#include "ShowFlags/PrimitiveShowFlags.h"
#include "Skinning/SkinningCache.h"
#include "Skinning/SkinningCacheScheduler.h"
#include "Skinning/SkinningDeformationInputs.h"
#include "Skinning/SkinnedGeometryReadback.h"
#include "Algo/AnyOf.h"
#include "RayTracingDynamicGeometryUpdateManager.h"
#include "ViewDefinitions.h"
#include "ScenePrivate.h"
#include "SceneRendering.h"
#include "ScreenPass.h"
#include "ScenePrimitiveDataRenderer.h"
#include "SpanAllocatorStatsSceneContext.h"
#include "RenderUtils.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GPUSkinCache.h"
#include "SkinnedAssetEngineFunctions.h"
#include "SkinningSceneExtensionInterface.h"
#include "SkeletalRenderPublic.h"
#include "SkinningDefinitions.h"
#include "ViewData.h"
#include "SceneCulling/SceneCullingRenderer.h"
#include "UnifiedBuffer.h"
#include "Animation/Skeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkinningSceneExtensionProxy.h"
#include "ComputeTaskSceneExtension.h"
#include "ComputeWorkerInterface.h"
#include "InstanceDataSceneProxy.h"
#include "GPUSceneWriter.h"
#include "GPUScene.h"
#include "InstanceCulling/InstanceLODOverrides.h"
#include "LogRenderer.h"
#include "ProfilingDebugging/CsvProfiler.h"

DEFINE_LOG_CATEGORY_STATIC(LogSkinningSceneExtension, Log, All);

DECLARE_STATS_GROUP(TEXT("SkinningSceneExtension"), STATGROUP_SkinningSceneExtension, STATCAT_Advanced);

DECLARE_DWORD_COUNTER_STAT(TEXT("Num Primitives"), STAT_SkinningSceneExtension_NumPrimitives, STATGROUP_SkinningSceneExtension);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num Allocations"), STAT_SkinningSceneExtension_NumAllocations, STATGROUP_SkinningSceneExtension);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num Updates"), STAT_SkinningSceneExtension_NumUpdates, STATGROUP_SkinningSceneExtension);

#if STATS
#define DECLARE_SKINNING_MEMORY_STAT(CounterName,StatId,GroupId) \
	DECLARE_STAT(CounterName,StatId,GroupId,EStatDataType::ST_int64, EStatFlags::ClearEveryFrame, FPlatformMemory::MCR_Physical); \
	static DEFINE_STAT(StatId)

#else
#define DECLARE_SKINNING_MEMORY_STAT(CounterName,StatId,GroupId)
#endif

DECLARE_SKINNING_MEMORY_STAT(TEXT("Header Buffer Size"), STAT_SkinningSceneExtension_HeaderBufferSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Transform Buffer Size"), STAT_SkinningSceneExtension_BoneTransformBufferSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Map Buffer Size"), STAT_SkinningSceneExtension_BoneMapBufferSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Hierarchy Buffer Size"), STAT_SkinningSceneExtension_BoneHierarchyBufferSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Object Space Buffer Size"), STAT_SkinningSceneExtension_BoneObjectSpaceBufferSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Transform Upload Size"), STAT_SkinningSceneExtension_BoneTransformUploadSize, STATGROUP_SkinningSceneExtension);
DECLARE_SKINNING_MEMORY_STAT(TEXT("Bone Transform Allocator Size"), STAT_SkinningSceneExtension_BoneTransformAllocatorSize, STATGROUP_SkinningSceneExtension);

static int32 GSkinningBuffersTransformDataMinSizeBytes = 4 * 1024;
static FAutoConsoleVariableRef CVarSkinningBuffersTransformDataMinSizeBytes(
	TEXT("r.Skinning.Buffers.TransformDataMinSizeBytes"),
	GSkinningBuffersTransformDataMinSizeBytes,
	TEXT("The smallest size (in bytes) of the bone transform data buffer."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe
);

static int32 GSkinningBuffersHeaderDataMinSizeBytes = 4 * 1024;
static FAutoConsoleVariableRef CVarSkinningBuffersHeaderDataMinSizeBytes(
	TEXT("r.Skinning.Buffers.HeaderDataMinSizeBytes"),
	GSkinningBuffersHeaderDataMinSizeBytes,
	TEXT("The smallest size (in bytes) of the per-primitive skinning header data buffer."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe
);

static bool GSkinningBuffersAsyncUpdate = true;
static FAutoConsoleVariableRef CVarSkinningBuffersAsyncUpdates(
	TEXT("r.Skinning.Buffers.AsyncUpdate"),
	GSkinningBuffersAsyncUpdate,
	TEXT("When non-zero, skinning data buffer updates are updated asynchronously."),
	ECVF_RenderThreadSafe
);

static int32 GSkinningBuffersForceFullUpload = 0;
static FAutoConsoleVariableRef CVarSkinningBuffersForceFullUpload(
	TEXT("r.Skinning.Buffers.ForceFullUpload"),
	GSkinningBuffersForceFullUpload,
	TEXT("0: Do not force a full upload.\n")
	TEXT("1: Force one full upload on the next update.\n")
	TEXT("2: Force a full upload every frame."),
	ECVF_RenderThreadSafe
);

static bool GSkinningBuffersDefrag = true;
static FAutoConsoleVariableRef CVarSkinningBuffersDefrag(
	TEXT("r.Skinning.Buffers.Defrag"),
	GSkinningBuffersDefrag,
	TEXT("Whether or not to allow defragmentation of the skinning buffers."),
	ECVF_RenderThreadSafe
);

static int32 GSkinningBuffersForceDefrag = 0;
static FAutoConsoleVariableRef CVarSkinningBuffersForceDefrag(
	TEXT("r.Skinning.Buffers.Defrag.Force"),
	GSkinningBuffersForceDefrag,
	TEXT("0: Do not force a full defrag.\n")
	TEXT("1: Force one full defrag on the next update.\n")
	TEXT("2: Force a full defrag every frame."),
	ECVF_RenderThreadSafe
);

static float GSkinningBuffersDefragLowWatermark = 0.375f;
static FAutoConsoleVariableRef CVarSkinningBuffersDefragLowWatermark(
	TEXT("r.Skinning.Buffers.Defrag.LowWatermark"),
	GSkinningBuffersDefragLowWatermark,
	TEXT("Ratio of used to allocated memory at which to decide to defrag the skinning buffers."),
	ECVF_RenderThreadSafe
);

#if !UE_BUILD_SHIPPING
static bool GSkinningBuffersDebugForceTransformOverflow = false;
static FAutoConsoleVariableRef CVarSkinningBuffersDebugForceTransformOverflow(
	TEXT("r.Skinning.Buffers.Debug.ForceTransformOverflow"),
	GSkinningBuffersDebugForceTransformOverflow,
	TEXT("Treats every transform allocation made from now on as overflowed (reference pose fallback)."),
	ECVF_RenderThreadSafe
);
#endif

static bool GSkinningTransformProviders = true;
static FAutoConsoleVariableRef CVarSkinningTransformProviders(
	TEXT("r.Skinning.TransformProviders"),
	GSkinningTransformProviders,
	TEXT("When set, transform providers are enabled (if registered)."),
	ECVF_RenderThreadSafe
);

static float GSkinningDefaultAnimationMinScreenSize = 0.1f;

/**
 * Builds the per-primitive material masks consumed by the Nanite recompute tangents passes (NaniteRecomputeTangents.cpp).
 * Nanite skeletal meshes are built from LOD0 and every triangle keeps the material index of its source section,
 * so bit N is set when material index N (clamped to 31) belongs to a LOD0 section flagged with bRecomputeTangent.
 * OutVertexMask holds the section's RecomputeTangentsVertexMaskChannel per material index (2 bits: 0 none, 1 red, 2 green, 3 blue);
 * shading blends from the skinned to the recomputed normal by that vertex color channel, like the skin cache.
 */
static uint32 ComputeNaniteRecomputeTangentsMaterialMask(const FSkeletalMeshObject& MeshObject, uint32 OutVertexMask[2])
{
	OutVertexMask[0] = 0u;
	OutVertexMask[1] = 0u;

	const FSkeletalMeshRenderData& RenderData = MeshObject.GetSkeletalMeshRenderData();
	if (RenderData.LODRenderData.IsEmpty())
	{
		return 0u;
	}

	// Nanite triangles only keep their material index, so sections sharing a material slot (or material indices above 31)
	// share one setting: the slot recomputes if any of its sections requests it, and the first masked section picks the channel.
	uint32 Mask = 0u;
	uint32 NonRecomputeMask = 0u;
	bool bConflict = false;
	for (const FSkelMeshRenderSection& Section : RenderData.LODRenderData[0].RenderSections)
	{
		const uint32 MaterialIndex = FMath::Min<uint32>(Section.MaterialIndex, 31u);
		if (!Section.bRecomputeTangent)
		{
			NonRecomputeMask |= 1u << MaterialIndex;
			continue;
		}

		Mask |= 1u << MaterialIndex;

		const uint32 Code = (Section.RecomputeTangentsVertexMaskChannel < ESkinVertexColorChannel::None) ? uint32(Section.RecomputeTangentsVertexMaskChannel) + 1u : 0u;
		const uint32 Shift = (MaterialIndex & 15u) * 2u;
		const uint32 ExistingCode = (OutVertexMask[MaterialIndex >> 4u] >> Shift) & 3u;
		if (ExistingCode == 0u)
		{
			OutVertexMask[MaterialIndex >> 4u] |= Code << Shift;
		}
		else if (Code != ExistingCode)
		{
			bConflict = true;
		}
	}
	bConflict |= (Mask & NonRecomputeMask) != 0u;

	if (bConflict)
	{
		static FCriticalSection WarnedLock;
		static TSet<FName> WarnedAssets;
		const FName AssetName = MeshObject.GetDebugName();
		bool bAlreadyWarned = false;
		{
			FScopeLock Lock(&WarnedLock);
			WarnedAssets.Add(AssetName, &bAlreadyWarned);
		}
		if (!bAlreadyWarned)
		{
			UE_LOGF(LogSkinningSceneExtension, Warning, "Nanite recompute tangents: LOD0 sections of %ls share a material slot (or use material indices above 31) with different Recompute Tangent settings or vertex color mask channels. Nanite applies one setting per material slot.", *AssetName.ToString());
		}
	}
	return Mask;
}

static int32 GSkinningBatchAnimSlotUsage = 1;
static FAutoConsoleVariableRef CVarSkinningBatchAnimSlotUsage(
	TEXT("r.Skinning.BatchAnimSlotUsage"),
	GSkinningBatchAnimSlotUsage,
	TEXT("0 = animation-slot usage producer off (identity).\n"
	     "1 (default) = enable per-primitive animation-slot usage mask in the Nanite view-data pass, consumed\n"
	     "    by batched Providers to cull unreferenced shared animations.\n"
	     "Requires the DIM_ANIM_SLOT_USAGE permutation on the view-data compute shader."),
	ECVF_RenderThreadSafe);

static FAutoConsoleVariableRef CVarSkinningDefaultAnimationMinScreenSize(
	TEXT("r.Skinning.DefaultAnimationMinScreenSize"),
	GSkinningDefaultAnimationMinScreenSize,
	TEXT("Default animation screen size to stop animating at, applies when the per-component value is 0.0."),
	ECVF_RenderThreadSafe
);

BEGIN_UNIFORM_BUFFER_STRUCT(FSkinningSceneParameters, RENDERER_API)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, Headers)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneMap)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneHierarchy)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, BoneObjectSpace)
	SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_SRV(BoneTransforms)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, SkinningCacheVertexBuffer)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, DeformationInputs)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NaniteDeformationAtlas)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NaniteDeformationNormalAtlas)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NaniteDeformationPreviousAtlas)
	SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float>, NaniteDeformationCurvature)
	SHADER_PARAMETER(uint32, NaniteDeformationAtlasTileSize)
	SHADER_PARAMETER(float, NaniteDeformationLODErrorScale)
	SHADER_PARAMETER(uint32, FrameNumber)	// Of the frame being rendered, to tell whether deformation inputs were updated this frame
END_UNIFORM_BUFFER_STRUCT()

DECLARE_SCENE_UB_STRUCT(FSkinningSceneParameters, Skinning, RENDERER_API)

// Blackboard struct to cache the result of FinishSkinningBufferUpload.
// Avoids redundant buffer uploads when the function is called multiple
// times within the same RDG builder (PreGPUSceneUpdate + UpdateSceneUniformBuffer).
struct FSkinningBufferUploadResult
{
	FSkinningSceneParameters Parameters;
};
RDG_REGISTER_BLACKBOARD_STRUCT(FSkinningBufferUploadResult)

// The scene update whose skinning cache plan its render launches at PreVisibilityTasks, between the scene update's mesh update and skinning.
struct FSkinningPendingPlan
{
	FSkinningSceneExtension::FUpdater* Updater = nullptr;
};
RDG_REGISTER_BLACKBOARD_STRUCT(FSkinningPendingPlan)

// Reference pose transform provider
struct FTransformBlockHeader
{
	uint32 BlockLocalIndex;
	uint32 BlockTransformCount;
	uint32 BlockTransformOffset;
};

class FRefPoseTransformProviderCS : public FGlobalShader
{
public:
	static constexpr uint32 TransformsPerGroup = 64u;

private:
	DECLARE_GLOBAL_SHADER(FRefPoseTransformProviderCS);
	SHADER_USE_PARAMETER_STRUCT(FRefPoseTransformProviderCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
		SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_UAV(TransformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FTransformBlockHeader>, HeaderBuffer)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return true;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);

		OutEnvironment.SetDefine(TEXT("TRANSFORMS_PER_GROUP"), TransformsPerGroup);
	}
};

IMPLEMENT_GLOBAL_SHADER(FRefPoseTransformProviderCS, "/Engine/Private/Skinning/TransformProviders.usf", "RefPoseProviderCS", SF_Compute);

struct FCopyTransformsHeader
{
	uint32 SrcByteOffset;
	uint32 DstByteOffset;
	uint32 Count;
	uint32 _Pad0;
};

class FCopyPreviousTransformsCS : public FGlobalShader
{
public:
	static constexpr uint32 ThreadGroupSize = 64u;

	class FUseStagingBuffer : SHADER_PERMUTATION_BOOL("USE_STAGING_BUFFER");
	using FPermutationDomain = TShaderPermutationDomain<FUseStagingBuffer>;

private:
	DECLARE_GLOBAL_SHADER(FCopyPreviousTransformsCS);
	SHADER_USE_PARAMETER_STRUCT(FCopyPreviousTransformsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_UAV(DstTransformBuffer)
		SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_SRV(SrcTransformBuffer)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FCopyTransformsHeader>, CopyHeaders)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return true;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.CompilerFlags.Add(CFLAG_AllowTypedUAVLoads);
		OutEnvironment.SetDefine(TEXT("COPY_THREAD_GROUP_SIZE"), ThreadGroupSize);
	}
};

IMPLEMENT_GLOBAL_SHADER(FCopyPreviousTransformsCS, "/Engine/Private/Skinning/CopyPreviousTransforms.usf", "CopyPreviousTransformsCS", SF_Compute);

static constexpr FGuid RefPoseProviderId(REF_POSE_TRANSFORM_PROVIDER_GUID);
static constexpr FGuid MeshObjectProviderId(ANIM_MESH_OBJECT_TRANSFORM_PROVIDER_GUID);

static void GetDefaultSkinningParameters(FSkinningSceneParameters& OutParameters, FRDGBuilder& GraphBuilder)
{
	auto DefaultBuffer = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
	OutParameters.Headers			= DefaultBuffer;
	OutParameters.BoneMap			= DefaultBuffer;
	OutParameters.BoneHierarchy		= DefaultBuffer;
	OutParameters.BoneObjectSpace	= DefaultBuffer;
	OutParameters.BoneTransforms	= GetCompressedBoneTransformSRV(GraphBuilder, (GetDefaultCompressedBoneTransformBuffer(GraphBuilder)));
	OutParameters.SkinningCacheVertexBuffer = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
	OutParameters.DeformationInputs = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
	// Default textures made on demand, like the buffers above: the system textures don't exist in programs that never start the renderer
	OutParameters.NaniteDeformationAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
	OutParameters.NaniteDeformationNormalAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
	OutParameters.NaniteDeformationPreviousAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
	OutParameters.NaniteDeformationCurvature = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_R32_FLOAT, 0.0f);
	OutParameters.NaniteDeformationAtlasTileSize = 1;
	OutParameters.NaniteDeformationLODErrorScale = 0.0f;
	OutParameters.FrameNumber		= GFrameCounterRenderThread;
}

IMPLEMENT_SCENE_EXTENSION(FSkinningSceneExtension);


FSkinningSceneExtension::FSkinningSceneExtension(FScene& InScene)
:	ISceneExtension(InScene)
{
	WorldRef = InScene.GetWorld();
	UpdateTimerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FSkinningSceneExtension::Tick));

	// Register with the SpanAllocator.Stats.* overlay, tagged by world so preview scenes can be filtered out.
	// Strides: bone map + uint32 hierarchy are 4 bytes, object-space is floats, transforms are FCompressedBoneTransform.
	FName SceneContext;
	bool bPrimaryScene;
	SpanAllocatorStats::GetSceneContext(InScene, SceneContext, bPrimaryScene);
	BoneMapAllocator.RegisterForStats(TEXT("Skinning.BoneMap"), sizeof(uint32), SceneContext, bPrimaryScene);
	BoneHierarchyAllocator.RegisterForStats(TEXT("Skinning.BoneHierarchy"), sizeof(uint32), SceneContext, bPrimaryScene);
	ObjectSpaceAllocator.RegisterForStats(TEXT("Skinning.ObjectSpace"), sizeof(float), SceneContext, bPrimaryScene);
	TransformAllocator.RegisterForStats(TEXT("Skinning.Transform"), sizeof(FCompressedBoneTransform), SceneContext, bPrimaryScene);
}

FSkinningSceneExtension::~FSkinningSceneExtension()
{
	FTSTicker::RemoveTicker(UpdateTimerHandle);
}

void FSkinningSceneExtension::InitExtension(FScene& InScene)
{
	// Register animation runtime and reference pose transform providers
	FSkinningTransformProvider& TransformProvider = Scene.GetExtension<FSkinningTransformProvider>();

	TransformProvider.RegisterProvider(
		GetRefPoseProviderId(),
		FSkinningTransformProvider::FOnProvideTransforms::CreateStatic(&FSkinningSceneExtension::ProvideRefPoseTransforms),
		false /* Use skeleton batching */
	);

	TransformProvider.RegisterProvider(
		GetMeshObjectProviderId(),
		FSkinningTransformProvider::FOnProvideTransforms::CreateStatic(&FSkinningSceneExtension::ProvideMeshObjectTransforms),
		false /* Use skeleton batching */
	);

	Buffers = MakeUnique<FBuffers>();

	// The scheduler describes primitives from their headers in its plan's tasks (after the header allocation).
	SkinningCacheScheduler = MakeUnique<FSkinningCacheScheduler>(InScene,
		[this](int32 ScenePrimitiveId)
		{
			const bool bHasHeader = HeaderDatas.IsValidIndex(ScenePrimitiveId);
			return bHasHeader ? TOptional<UE::SkinningCache::FPrimitiveDesc>(UE::SkinningCache::MakePrimitiveDesc(GetPrimitiveDescInputs(HeaderDatas[ScenePrimitiveId]))) : TOptional<UE::SkinningCache::FPrimitiveDesc>();
		},
		[this](int32 ScenePrimitiveId)
		{
			const bool bHasHeader = HeaderDatas.IsValidIndex(ScenePrimitiveId);
			return bHasHeader ? HeaderDatas[ScenePrimitiveId].SingleMeshPose : UE::SkinningCache::FSingleMeshPose();
		},
		[this](int32 ScenePrimitiveId, FSkinningActiveSlotBits& OutActiveSlots)
		{
			const FHeaderData* Header = HeaderDatas.IsValidIndex(ScenePrimitiveId) ? &HeaderDatas[ScenePrimitiveId] : nullptr;
			if (!Header || Header->bRefPoseFallback || Header->UniqueAnimationCount == 0)
			{
				return false;
			}

			const FSkinningTransformProvider& ActiveSlotsProvider = Scene.GetExtension<FSkinningTransformProvider>();
			OutActiveSlots.Init(false, int32(Header->UniqueAnimationCount));
			return ActiveSlotsProvider.QueryActiveSlots(Header->ProviderId, *Header->Proxy, OutActiveSlots);
		});
}

ISceneExtensionUpdater* FSkinningSceneExtension::CreateUpdater()
{
	return new FUpdater(*this);
}

ISceneExtensionRenderer* FSkinningSceneExtension::CreateRenderer(FSceneRendererBase& InSceneRenderer, const FEngineShowFlags& EngineShowFlags)
{
	if (!InSceneRenderer.GetViewFamily())
	{
		return nullptr;
	}

	return new FRenderer(InSceneRenderer, *this);
}

void FSkinningSceneExtension::FinishSkinningBufferUpload(FRDGBuilder& GraphBuilder, FSkinningSceneParameters* OutParams, bool bUpdateStats)
{
	// If we've already uploaded this builder, just return the cached parameters.
	if (const FSkinningBufferUploadResult* Cached = GraphBuilder.Blackboard.Get<FSkinningBufferUploadResult>())
	{
		if (OutParams)
		{
			*OutParams = Cached->Parameters;
		}
		return;
	}

	FRDGBufferRef HeaderBuffer = nullptr;
	FRDGBufferRef PrimitiveToBatchBuffer = nullptr;
	FRDGBufferRef BoneMapBuffer = nullptr;
	FRDGBufferRef BoneHierarchyBuffer = nullptr;
	FRDGBufferRef BoneObjectSpaceBuffer = nullptr;
	FRDGBufferRef TransformBuffer = nullptr;

	// Sync on upload tasks
	UE::Tasks::Wait(
		MakeArrayView(
			{
				TaskHandles[UploadHeaderDataTask],
				TaskHandles[UploadHierarchyDataTask],
				TaskHandles[UploadTransformDataTask]
			}
		)
	);

	const uint32 MinHeaderDataSize = (HeaderDatas.GetMaxIndex() + 1);
	const uint32 MinTransformDataSize = TransformAllocator.GetMaxSize();
	const uint32 MinBoneMapDataSize = BoneMapAllocator.GetMaxSize();
	const uint32 MinBoneHierarchyDataSize = BoneHierarchyAllocator.GetMaxSize();
	const uint32 MinObjectSpaceDataSize = ObjectSpaceAllocator.GetMaxSize();

	RDG_GPU_MASK_SCOPE(GraphBuilder, FRHIGPUMask::All());

	if (Uploader.IsValid())
	{
		HeaderBuffer = Uploader->HeaderDataUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->HeaderDataBuffer,
			MinHeaderDataSize
		);

		PrimitiveToBatchBuffer = Uploader->PrimitiveToBatchUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->PrimitiveToBatchBuffer,
			MinHeaderDataSize
		);

		BoneMapBuffer = Uploader->BoneMapUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->BoneMapBuffer,
			MinBoneMapDataSize
		);

		BoneHierarchyBuffer = Uploader->BoneHierarchyUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->BoneHierarchyBuffer,
			MinBoneHierarchyDataSize
		);

		BoneObjectSpaceBuffer = Uploader->BoneObjectSpaceUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->BoneObjectSpaceBuffer,
			MinObjectSpaceDataSize
		);

		TransformBuffer = Uploader->TransformDataUploader.ResizeAndUploadTo(
			GraphBuilder,
			Buffers->TransformDataBuffer,
			MinTransformDataSize
		);

		Uploader = nullptr;
	}
	else
	{
		HeaderBuffer			= Buffers->HeaderDataBuffer.ResizeBufferIfNeeded(GraphBuilder, MinHeaderDataSize);
		PrimitiveToBatchBuffer	= Buffers->PrimitiveToBatchBuffer.ResizeBufferIfNeeded(GraphBuilder, MinHeaderDataSize);
		BoneMapBuffer			= Buffers->BoneMapBuffer.ResizeBufferIfNeeded(GraphBuilder, MinBoneMapDataSize);
		BoneHierarchyBuffer		= Buffers->BoneHierarchyBuffer.ResizeBufferIfNeeded(GraphBuilder, MinBoneHierarchyDataSize);
		BoneObjectSpaceBuffer	= Buffers->BoneObjectSpaceBuffer.ResizeBufferIfNeeded(GraphBuilder, MinObjectSpaceDataSize);
		TransformBuffer			= Buffers->TransformDataBuffer.ResizeBufferIfNeeded(GraphBuilder, MinTransformDataSize);
	}

	if (bUpdateStats)
	{
		INC_DWORD_STAT_BY(STAT_SkinningSceneExtension_NumPrimitives, HeaderDatas.Num());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_HeaderBufferSize, HeaderBuffer->Desc.GetSize());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneTransformBufferSize, TransformBuffer->Desc.GetSize());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneMapBufferSize, BoneMapBuffer->Desc.GetSize());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneHierarchyBufferSize, BoneHierarchyBuffer->Desc.GetSize());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneObjectSpaceBufferSize, BoneObjectSpaceBuffer->Desc.GetSize());
		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneTransformAllocatorSize, MinTransformDataSize * sizeof(FCompressedBoneTransform));
	}

	if (!Buffers->TransformDataBufferRHI || Buffers->TransformDataBufferRHI != TransformBuffer->GetRHIUnchecked())
	{
		Buffers->TransformDataBufferRHI = TransformBuffer->GetRHIUnchecked();
		Buffers->TransformDataBufferSRV = GraphBuilder.GetPooledBuffer(TransformBuffer)->GetOrCreateSRV(GraphBuilder.RHICmdList, FRHIBufferSRVCreateInfo(COMPRESSED_BONE_TRANSFORM_PIXEL_FORMAT));
		bVertexFactoryFullUpload = true;
	}

	// Cache the result in the blackboard so subsequent calls within the same RDG builder can skip the upload work entirely.
	if (OutParams != nullptr)
	{
		FSkinningBufferUploadResult& CachedResult = GraphBuilder.Blackboard.Create<FSkinningBufferUploadResult>();
		CachedResult.Parameters.Headers			= GraphBuilder.CreateSRV(HeaderBuffer);
		CachedResult.Parameters.BoneMap			= GraphBuilder.CreateSRV(BoneMapBuffer);
		CachedResult.Parameters.BoneHierarchy	= GraphBuilder.CreateSRV(BoneHierarchyBuffer);
		CachedResult.Parameters.BoneObjectSpace	= GraphBuilder.CreateSRV(BoneObjectSpaceBuffer);
		CachedResult.Parameters.BoneTransforms	= GetCompressedBoneTransformSRV(GraphBuilder, TransformBuffer);
		CachedResult.Parameters.SkinningCacheVertexBuffer = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
		CachedResult.Parameters.DeformationInputs = GraphBuilder.CreateSRV(GSystemTextures.GetDefaultByteAddressBuffer(GraphBuilder, 4u));
		CachedResult.Parameters.NaniteDeformationAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
		CachedResult.Parameters.NaniteDeformationNormalAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
		CachedResult.Parameters.NaniteDeformationPreviousAtlas = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_FloatRGBA, FVector4f::Zero());
		CachedResult.Parameters.NaniteDeformationCurvature = GSystemTextures.GetDefaultTexture2D(GraphBuilder, PF_R32_FLOAT, 0.0f);
		CachedResult.Parameters.NaniteDeformationAtlasTileSize = 1;
		CachedResult.Parameters.NaniteDeformationLODErrorScale = 0.0f;
		CachedResult.Parameters.FrameNumber		= GFrameCounterRenderThread;

		*OutParams = CachedResult.Parameters;
	}
}

bool FSkinningSceneExtension::HasProvidersForPhase(ESkinningProviderPhase Phase)
{
	return Scene.GetExtension<FSkinningTransformProvider>().HasProviders(Phase);
}

void FSkinningSceneExtension::PerformSkinning(
	FSkinningSceneParameters& Parameters,
	FRDGBuilder& GraphBuilder,
	const FGameTime& CurrentTime,
	FRDGBufferSRVRef InBatchAnimSlotUsageSRV,
	ESkinningProviderPhase Phase,
	bool bIncludeActiveSlotProviders,
	const UE::Tasks::FTask& SkeletalMeshUploadTask)
{
	FRDGScatterUploadBuilder& ScatterUploadBuilder = *FRDGScatterUploadBuilder::Create(GraphBuilder);

	ON_SCOPE_EXIT
	{
		bool bUploadsVertexFactories = false;

		// Vertex factories are updated prior to rendering regardless of whether the skinning is actually executed. They could
		// technically be part of the updater but a command list task is expensive, so it's batched together with other skinning work.
		if (!VertexFactoryUpdateList.IsEmpty() || bVertexFactoryFullUpload)
		{
			const bool bFullUpload = bVertexFactoryFullUpload;
			bVertexFactoryFullUpload = false;

			const auto ForEachVertexFactoryHeader = [this](bool bInFullUpload, const TArray<int32>& InUpdateList, auto&& Func)
			{
				if (bInFullUpload)
				{
					for (FHeaderData& Data : HeaderDatas)
					{
						Func(Data);
					}
				}
				else
				{
					for (int32 HeaderDataIndex : InUpdateList)
					{
						Func(HeaderDatas[HeaderDataIndex]);
					}
				}
			};

			// Update immediately on the render thread so the mesh object has the latest header information for querying. The uniform
			// buffer update is scheduled into a task below.
			ForEachVertexFactoryHeader(bFullUpload, VertexFactoryUpdateList, [this](FHeaderData& Data)
			{
				Data.MeshObject->UpdateSceneExtensionHeader(Data.Pack(), Buffers->TransformDataBufferSRV);
			});

			// The uniform buffers bind the mesh objects' morph target buffers, which the skeletal mesh updater's upload writes.
			ScatterUploadBuilder.AddPrerequisiteTask(SkeletalMeshUploadTask);
			ScatterUploadBuilder.AddPrerequisiteTask(FSkinningDeformationInputs::GetGatherTask(GraphBuilder));
			ScatterUploadBuilder.AddFunction([this, bFullUpload, ForEachVertexFactoryHeader, TaskVertexFactoryUpdateList = MoveTemp(VertexFactoryUpdateList)] (FRHICommandListBase& RHICmdList)
			{
				TArray<FGPUSkinSceneClothPose> ClothPoses;

				ForEachVertexFactoryHeader(bFullUpload, TaskVertexFactoryUpdateList, [this, &RHICmdList, &ClothPoses](FHeaderData& Data)
				{
					UpdateVertexFactoryUniformBuffers(RHICmdList, Data, ClothPoses);
					Data.bVertexFactoryDirty = false;
				});
			});

			VertexFactoryUpdateList.Reset();
			bUploadsVertexFactories = true;
		}

		RDG_EVENT_SCOPE(GraphBuilder, "ScatterUpload");
		const UE::Tasks::FTask UploadTask = ScatterUploadBuilder.Execute(GraphBuilder);

		if (bUploadsVertexFactories)
		{
			TaskHandles[VertexFactoryUploadTask] = UploadTask;
		}
	};

	if (!GSkinningTransformProviders)
	{
		return;
	}

	if (HeaderDatas.Num() == 0)
	{
		return;
	}

	FSkinningTransformProvider& TransformProvider = Scene.GetExtension<FSkinningTransformProvider>();

	// Nothing to broadcast for this phase (e.g. Renderer phase when no dynamic-wind provider is registered).
	// The ON_SCOPE_EXIT above still runs any pending vertex-factory header update for the SceneUpdate phase.
	if (!TransformProvider.HasProviders(Phase))
	{
		return;
	}

	// A scene update earlier in the graph may have left the transforms readable outside the graph; the providers write them.
	FRDGBufferRef TransformBuffer = Parameters.BoneTransforms->GetParent();
	GraphBuilder.UseInternalAccessMode(TransformBuffer);

	const TArray<FGuid> SkeletonProviderIds = TransformProvider.GetSkeletonProviderIds(Phase);
	const TArray<FGuid> PrimitiveProviderIds = TransformProvider.GetPrimitiveProviderIds(Phase);

	checkf((SkeletonProviderIds.Num() + PrimitiveProviderIds.Num()) < 256, TEXT("The number of provider ids exceeds storage capacity for PrimitivesToRangeIndex."));

	auto ResetRanges = [](const TArray<FGuid>& Providers, TArray<FSkinningTransformProvider::FProviderRange, TInlineAllocator<8>>& Ranges)
	{
		Ranges.Reset();
		for (const FGuid& ProviderId : Providers)
		{
			FSkinningTransformProvider::FProviderRange& Range = Ranges.Emplace_GetRef();
			Range.Id = ProviderId;
			Range.Count = 0;
			Range.Offset = 0;
		}
	};

	// TODO: Optimize further (incremental tracking of primitives within provider extension?)
	// The current assumption is that skinned primitive counts should be fairly low, and heavy
	// instancing would be used. If we need a ton of primitives, revisit this algorithm.

	struct FOffsets
	{
		uint32 CurrentTransformOffset;
		uint32 PreviousTransformOffset;
		uint32 BoneMapOffset;
		EDirtyBoneTransforms DirtyBoneTransforms;
	};

	// Skeleton
	if (BatchHeaderDatas.Num() > 0)
	{
		TArray<FSkinningTransformProvider::FProviderRange, TInlineAllocator<8>> SkeletonRanges;
		SkeletonRanges.Reserve(SkeletonProviderIds.Num());
		ResetRanges(SkeletonProviderIds, SkeletonRanges);

		TArrayView<FSkeletonBatch> Batches = GraphBuilder.AllocPODArrayView<FSkeletonBatch>(BatchHeaderDatas.Num());
		TArrayView<FOffsets> Offsets = GraphBuilder.AllocPODArrayView<FOffsets>(BatchHeaderDatas.Num());

		uint32 TotalOffset = 0;
		uint32 TotalBatches = 0;

		for (auto& [BatchKey, BatchEntry] : BatchHeaderDatas)
		{
			const FHeaderData& Header = BatchEntry.HeaderData;
			const FGuid ProviderId = BatchEntry.HeaderData.ProviderId;

			if (!SkeletonProviderIds.Contains(ProviderId))
			{
				continue;
			}

			for (FSkinningTransformProvider::FProviderRange& Range : SkeletonRanges)
			{
				if (ProviderId == Range.Id)
				{
					++Range.Count;
					break;
				}
			}

			Batches[TotalBatches] = FSkeletonBatch
			{
				.BatchKey             = BatchKey,
				.MaxBoneTransforms    = Header.MaxTransformCount,
				.UniqueAnimationCount = Header.UniqueAnimationCount,
				.BatchIndex           = BatchEntry.BatchIndex
			};

			Offsets[TotalBatches].CurrentTransformOffset  = Header.TransformBufferOffset + ( Header.CurrentTransformSlot * Header.MaxTransformCount);
			Offsets[TotalBatches].PreviousTransformOffset = Header.TransformBufferOffset + (!Header.CurrentTransformSlot * Header.MaxTransformCount);
			Offsets[TotalBatches].BoneMapOffset = Header.BoneMapBufferOffset;
			Offsets[TotalBatches].DirtyBoneTransforms = Header.DirtyBoneTransforms;

			++TotalBatches;
		}

		uint32 IndirectionCount = 0;

		for (FSkinningTransformProvider::FProviderRange& Range : SkeletonRanges)
		{
			Range.Offset = IndirectionCount;
			IndirectionCount += Range.Count;
			Range.Count = 0;
		}

		uint32 TotalBatchIndices = 0;

		TArrayView<FSkinningTransformProvider::FProviderIndirection> BatchIndices = GraphBuilder.AllocPODArrayView<FSkinningTransformProvider::FProviderIndirection>(IndirectionCount);
		for (auto& [HeaderDataCacheKey, BatchEntry] : BatchHeaderDatas)
		{
			const FGuid ProviderId = BatchEntry.HeaderData.ProviderId;

			if (!SkeletonProviderIds.Contains(ProviderId))
			{
				continue;
			}

			BatchEntry.HeaderData.DirtyBoneTransforms = EDirtyBoneTransforms::None;

			for (FSkinningTransformProvider::FProviderRange& Range : SkeletonRanges)
			{
				if (ProviderId == Range.Id)
				{
					BatchIndices[Range.Offset + Range.Count] = FSkinningTransformProvider::FProviderIndirection(
						TotalBatchIndices,
						Offsets[TotalBatchIndices].CurrentTransformOffset  * sizeof(FCompressedBoneTransform),
						Offsets[TotalBatchIndices].PreviousTransformOffset * sizeof(FCompressedBoneTransform),
						Offsets[TotalBatchIndices].BoneMapOffset != INDEX_NONE ? Offsets[TotalBatchIndices].BoneMapOffset * sizeof(uint32) : INDEX_NONE,
						Offsets[TotalBatchIndices].DirtyBoneTransforms
					);
					++Range.Count;
					break;
				}
			}

			++TotalBatchIndices;
		}

		if (!ensure(TotalBatches == TotalBatchIndices))
		{
			return;
		}

		FSkinningTransformProvider::FProviderContext Context(
			TConstArrayView<FPrimitiveSceneInfo*>{},
			TConstArrayView<FSkinningSceneExtensionProxy*>{},
			BatchIndices,
			Batches,
			CurrentTime,
			GraphBuilder,
			ScatterUploadBuilder,
			TransformBuffer,
			Parameters.BoneMap,
			InBatchAnimSlotUsageSRV
		);

		TransformProvider.Broadcast(SkeletonRanges, Context);
	}

	// Primitive
	if (AllocatedHeaderDataIndices.Num() > 0)
	{
		TArray<uint8, FConcurrentLinearArrayAllocator> PrimitivesToRangeIndex;
		PrimitivesToRangeIndex.AddUninitialized(HeaderDatas.Num());

		TArray<FSkinningTransformProvider::FProviderRange, TInlineAllocator<8>> PrimitiveRanges;
		PrimitiveRanges.Reserve(PrimitiveProviderIds.Num());
		ResetRanges(PrimitiveProviderIds, PrimitiveRanges);

		TArrayView<FPrimitiveSceneInfo*> Primitives = GraphBuilder.AllocPODArrayView<FPrimitiveSceneInfo*>(AllocatedHeaderDataIndices.Num());
		TArrayView<FSkinningSceneExtensionProxy*> Proxies = GraphBuilder.AllocPODArrayView<FSkinningSceneExtensionProxy*>(AllocatedHeaderDataIndices.Num());
		TArrayView<FOffsets> Offsets = GraphBuilder.AllocPODArrayView<FOffsets>(AllocatedHeaderDataIndices.Num());

		// The skinning cache queries the active slots of reporting providers in renders with views, where their transforms are written.
		// Scene updates without views leave those primitives dirty for the next render.
		TArray<bool, TInlineAllocator<8>> RangeReportsActiveSlots;

#if RHI_RAYTRACING
		if (Phase == ESkinningProviderPhase::SceneUpdate)
		{
			for (const FSkinningTransformProvider::FProviderRange& Range : PrimitiveRanges)
			{
				RangeReportsActiveSlots.Add(TransformProvider.ReportsActiveSlots(Range.Id));
			}
		}
#endif

		uint32 TotalOffset = 0;

		uint32 PrimitiveCount = 0;
		for (const int32 HeaderDataIndex : AllocatedHeaderDataIndices)
		{
			FHeaderData& Header = HeaderDatas[HeaderDataIndex];
			Header.Validate();

			int32 RangeIndex = 0;

			if (!EnumHasAnyFlags(Header.DirtyBoneTransforms, EDirtyBoneTransforms::All))
			{
				continue;
			}

			if (!PrimitiveProviderIds.Contains(Header.ProviderId))
			{
				continue;
			}

			for (; RangeIndex < PrimitiveRanges.Num(); ++RangeIndex)
			{
				if (Header.ProviderId == PrimitiveRanges[RangeIndex].Id)
				{
					break;
				}
			}

			check(RangeIndex != PrimitiveRanges.Num());

			const bool bReportsActiveSlots = RangeReportsActiveSlots.IsValidIndex(RangeIndex) && RangeReportsActiveSlots[RangeIndex];
			if (bReportsActiveSlots && !bIncludeActiveSlotProviders)
			{
				continue;
			}

			++PrimitiveRanges[RangeIndex].Count;
			PrimitivesToRangeIndex[PrimitiveCount] = RangeIndex;
			Primitives[PrimitiveCount] = Header.PrimitiveSceneInfo;
			Proxies[PrimitiveCount] = Header.Proxy;

			Offsets[PrimitiveCount].CurrentTransformOffset  = Header.TransformBufferOffset + ( Header.CurrentTransformSlot * Header.MaxTransformCount);
			Offsets[PrimitiveCount].PreviousTransformOffset = Header.TransformBufferOffset + (!Header.CurrentTransformSlot * Header.MaxTransformCount);
			Offsets[PrimitiveCount].BoneMapOffset = Header.BoneMapBufferOffset;
			Offsets[PrimitiveCount].DirtyBoneTransforms = Header.DirtyBoneTransforms;

			Header.DirtyBoneTransforms = EDirtyBoneTransforms::None;

			++PrimitiveCount;
		}

		uint32 IndirectionCount = 0;

		for (FSkinningTransformProvider::FProviderRange& Range : PrimitiveRanges)
		{
			Range.Offset = IndirectionCount;
			IndirectionCount += Range.Count;
			Range.Count = 0;
		}

		TArrayView<FSkinningTransformProvider::FProviderIndirection> PrimitiveIndices = GraphBuilder.AllocPODArrayView<FSkinningTransformProvider::FProviderIndirection>(IndirectionCount);
		for (uint32 PrimitiveIndex = 0; PrimitiveIndex < PrimitiveCount; ++PrimitiveIndex)
		{
			FSkinningTransformProvider::FProviderRange& Range = PrimitiveRanges[PrimitivesToRangeIndex[PrimitiveIndex]];
			PrimitiveIndices[Range.Offset + Range.Count] = FSkinningTransformProvider::FProviderIndirection(
				PrimitiveIndex,
				Offsets[PrimitiveIndex].CurrentTransformOffset * sizeof(FCompressedBoneTransform),
				Offsets[PrimitiveIndex].PreviousTransformOffset * sizeof(FCompressedBoneTransform),
				Offsets[PrimitiveIndex].BoneMapOffset != INDEX_NONE ? Offsets[PrimitiveIndex].BoneMapOffset * sizeof(uint32) : INDEX_NONE,
				Offsets[PrimitiveIndex].DirtyBoneTransforms
			);
			++Range.Count;
		}

		FSkinningTransformProvider::FProviderContext Context(
			Primitives,
			Proxies,
			PrimitiveIndices,
			TConstArrayView<FSkeletonBatch>(),
			CurrentTime,
			GraphBuilder,
			ScatterUploadBuilder,
			TransformBuffer,
			Parameters.BoneMap
		);

		TransformProvider.Broadcast(PrimitiveRanges, Context);
	}
}

void FSkinningSceneExtension::RegisterUniqueAnimationCountOverride(const FSkinningAssetBatchKey& Key, uint32 NewCount)
{
	check(IsInRenderingThread());
	UniqueAnimationCountOverrides.Add(Key, NewCount);
}

void FSkinningSceneExtension::UnregisterUniqueAnimationCountOverride(const FSkinningAssetBatchKey& Key)
{
	check(IsInRenderingThread());
	UniqueAnimationCountOverrides.Remove(Key);
}

FSkinningRayTracingView FSkinningSceneExtension::GetRayTracingView(const FSkeletalMeshObject* MeshObject) const
{
#if RHI_RAYTRACING
	// The ray tracing gather waits for the frame's plan (UE::SkinningCache::GetPlanTask).
	if (SkinningCacheScheduler)
	{
		return SkinningCacheScheduler->GetCache().GetRayTracingView(MeshObject->SkinningSceneExtensionPrivateData.CachedPrimitiveIndex, MeshObject);
	}
#endif
	return {};
}

uint32 FSkinningSceneExtension::GetUniqueAnimationCount(const FSkinningAssetBatchKey& Key) const
{
	check(IsInRenderingThread());
	// The batch's currently-applied count (what the transform region actually resized to). Absent
	// until the batch is built; callers gate on this so they never lead the region's resize.
	if (const FBatchHeaderEntry* Entry = BatchHeaderDatas.Find(Key))
	{
		return Entry->HeaderData.UniqueAnimationCount;
	}
	return 0u;
}

void FSkinningSceneExtension::ResizeBatchAnimationCount(FBatchHeaderEntry& Entry, uint32 NewCount)
{
	NewCount = FMath::Max(1u, NewCount);

	FHeaderData& BatchHeader = Entry.HeaderData;
	if (BatchHeader.UniqueAnimationCount == NewCount)
	{
		return;
	}

	const uint32 NewTransformCount = NewCount * BatchHeader.MaxTransformCount * 2u;

	// Allocate the new range BEFORE freeing the old one. FSpanAllocator::Allocate may run
	// Consolidate() internally on a free-list miss, which would migrate the just-freed span
	// into FreeSpans and let it be returned by the second SearchFreeList — producing a
	// new offset that aliases (or coalesces with) the old range. PreGPUSceneUpdate's copy
	// pass would then either skip the migration (equality guard) or issue a self-overlapping
	// Src→Dst copy on the same buffer. Holding both spans live across Allocate makes
	// disjointness a structural invariant.
	const uint32 OldOffset = BatchHeader.TransformBufferOffset;
	const uint32 OldCount  = BatchHeader.TransformBufferCount;

	const uint32 NewOffset = NewTransformCount > 0 ? TransformAllocator.Allocate(NewTransformCount) : INDEX_NONE;

	if (NewOffset != INDEX_NONE && NewOffset > SKINNING_BUFFER_TRANSFORM_OFFSET_MAX)
	{
		TransformAllocator.Free(NewOffset, NewTransformCount);
		const ESkinningBufferOverflow NewlyOverflowed = ESkinningBufferOverflow::Transform & ~(OverflowedBuffers | PreviousOverflowedBuffers);
		OverflowedBuffers |= ESkinningBufferOverflow::Transform;

		if (EnumHasAnyFlags(NewlyOverflowed, ESkinningBufferOverflow::Transform))
		{
			UE_LOGF(LogSkinningSceneExtension, Error, "Transform skinning buffer reached max capacity while resizing a skeleton batch. Dynamic animation slots will remain at the previous count.");
		}

		return;
	}

	if (OldCount > 0)
	{
		TransformAllocator.Free(OldOffset, OldCount);
	}

	// Stash the existing allocation in Previous* on the batch header. PreGPUSceneUpdate's
	// copy pass iterates BatchHeaderDatas and migrates the buffer contents from the old
	// allocation to the new one so motion-vector-relevant prior-frame data survives.
	if (BatchHeader.PreviousTransformBufferOffset == INDEX_NONE)
	{
		BatchHeader.PreviousTransformBufferOffset = OldOffset;
		BatchHeader.PreviousTransformBufferCount  = OldCount;
	}

	BatchHeader.TransformBufferOffset = NewOffset;
	BatchHeader.TransformBufferCount  = NewTransformCount;
	BatchHeader.UniqueAnimationCount  = NewCount;
	BatchHeader.DirtyBoneTransforms |= EDirtyBoneTransforms::Current;


	// Propagate the new offsets to every primitive in this batch + sync each proxy's stored count so a
	// later BatchCreate/AllocSpaceForPrimitive reads the grown size. The caller's batch loop Emplaces
	// these primitives into the update list, so we don't here.
	for (int32 PrimitiveIndex : Entry.PrimitiveIndices)
	{
		FHeaderData& Data = HeaderDatas[PrimitiveIndex];

		Data.TransformBufferOffset = BatchHeader.TransformBufferOffset;
		Data.TransformBufferCount  = BatchHeader.TransformBufferCount;
		Data.UniqueAnimationCount  = BatchHeader.UniqueAnimationCount;
		Data.MaxTransformCount     = BatchHeader.MaxTransformCount;
		Data.DirtyBoneTransforms   = EDirtyBoneTransforms::All;

		if (Data.Proxy && Data.Proxy->UseInstancing())
		{
			static_cast<FInstancedSkinningSceneExtensionProxy*>(Data.Proxy)->SetUniqueAnimationCount(NewCount);
		}
	}
}

bool FSkinningSceneExtension::ProcessBufferDefragmentation()
{
    if (HasUpdatedThisFrame())
    {
        return false;
    }

	// Consolidate spans
	ObjectSpaceAllocator.Consolidate();
	BoneMapAllocator.Consolidate();
	BoneHierarchyAllocator.Consolidate();
	TransformAllocator.Consolidate();

	// Decide to defragment the buffer when the used size dips below a certain multiple of the max used size.
	// Since the buffer allocates in powers of two, we pick the mid point between 1/4 and 1/2 in hopes to prevent
	// thrashing when usage is close to a power of 2.
	//
	// NOTES:
	//	* We only currently use the state of the transform buffer's fragmentation to decide to defrag all buffers
	//	* Rather than trying to minimize number of moves/uploads, we just realloc and re-upload everything. This
	//	  could be implemented in a more efficient manner if the current method proves expensive.

	const bool bAllowDefrag = GSkinningBuffersDefrag;
	static const int32 MinTransformBufferCount = GSkinningBuffersTransformDataMinSizeBytes / sizeof(FCompressedBoneTransform);
	const float LowWaterMarkRatio = GSkinningBuffersDefragLowWatermark;
	const int32 EffectiveMaxSize = FMath::RoundUpToPowerOfTwo(TransformAllocator.GetMaxSize());
	const int32 LowWaterMark = uint32(EffectiveMaxSize * LowWaterMarkRatio);
	const int32 UsedSize = TransformAllocator.GetSparselyAllocatedSize();

	const ESkinningBufferOverflow OverflowedSinceLastUpdate = OverflowedBuffers;
	PreviousOverflowedBuffers = OverflowedBuffers;
	OverflowedBuffers = ESkinningBufferOverflow::None;

	if (!bAllowDefrag)
	{
		return false;
	}

	// Check to force a defrag
	bool bForceDefrag = GSkinningBuffersForceDefrag != 0;
	if (GSkinningBuffersForceDefrag == 1)
	{
		GSkinningBuffersForceDefrag = 0;
	}

	if (!bForceDefrag)
	{
		// Check to force a defrag for fragmented buffers that have primitives that failed to allocate from them
		auto BufferHasHoles = [](const FSkinningSpanAllocator& Allocator) { return Allocator.GetNumFreeSpans() > 0; };
		bForceDefrag =
			(EnumHasAnyFlags(OverflowedSinceLastUpdate, ESkinningBufferOverflow::ObjectSpace) && BufferHasHoles(ObjectSpaceAllocator)) ||
			(EnumHasAnyFlags(OverflowedSinceLastUpdate, ESkinningBufferOverflow::Hierarchy)   && BufferHasHoles(BoneHierarchyAllocator)) ||
			(EnumHasAnyFlags(OverflowedSinceLastUpdate, ESkinningBufferOverflow::Transform)   && BufferHasHoles(TransformAllocator));
	}
	
	if (!bForceDefrag && (EffectiveMaxSize <= MinTransformBufferCount || UsedSize > LowWaterMark))
	{
		// No need to defragment
		return false;
	}

	ObjectSpaceAllocator.Reset();
	BoneMapAllocator.Reset();
	BoneHierarchyAllocator.Reset();
	TransformAllocator.Reset();
	BatchIndexAllocator.Reset();
	BatchHeaderDatas.Reset();
	AllocatedHeaderDataIndices.Reset();

	for (auto& Data : HeaderDatas)
	{
		if (Data.TransformBufferOffset != INDEX_NONE)
		{
			Data.PreviousTransformBufferOffset = Data.TransformBufferOffset;
			Data.PreviousTransformBufferCount  = Data.TransformBufferCount;

			Data.TransformBufferOffset = INDEX_NONE;
			Data.TransformBufferCount = 0;
		}

		if (Data.BoneMapBufferOffset != INDEX_NONE)
		{
			Data.BoneMapBufferOffset = INDEX_NONE;
			Data.BoneMapBufferCount = 0;
		}

		if (Data.HierarchyBufferOffset != INDEX_NONE)
		{
			Data.HierarchyBufferOffset = INDEX_NONE;
			Data.HierarchyBufferCount = 0;
		}

		if (Data.ObjectSpaceBufferOffset != INDEX_NONE)
		{
			Data.ObjectSpaceBufferOffset = INDEX_NONE;
			Data.ObjectSpaceBufferCount = 0;
		}

		Data.CurrentTransformSlot = !Data.CurrentTransformSlot;
	}

	return true;
}

bool FSkinningSceneExtension::Tick(float InDeltaTime)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::Tick);

	FVector NewCameraLocation = FVector::ZeroVector;
	if (UWorld* World = GetWorld())
	{
		if (auto PlayerController = World->GetFirstPlayerController<APlayerController>())
		{
			FRotator CameraRotation;
			PlayerController->GetPlayerViewPoint(NewCameraLocation, CameraRotation);
		}
		else
		{
			FVector LocationSum = FVector::Zero();
			if (World->ViewLocationsRenderedLastFrame.Num() > 0)
			{
				for (const auto& Location : World->ViewLocationsRenderedLastFrame)
				{
					LocationSum += Location;
				}

				NewCameraLocation = LocationSum / World->ViewLocationsRenderedLastFrame.Num();
			}
		}
	}

	// Takes a reference to keep the timer around since the update happens on the GT timeline.
	ENQUEUE_RENDER_COMMAND(FTickSkinningSceneExtension)
	([TickState = TickState, NewCameraLocation](FRHICommandListImmediate& RHICmdList)
	{
		TickState->CameraLocation = NewCameraLocation;
	});
	return true;
}

UWorld* FSkinningSceneExtension::GetWorld() const
{
	return WorldRef.Get();
}

void FSkinningSceneExtension::WaitForHeaderDataUpdateTasks() const
{
	UE::Tasks::Wait(MakeArrayView( { TaskHandles[FreeBufferSpaceTask], TaskHandles[InitHeaderDataTask] } ));
}

void FSkinningSceneExtension::FHeaderDataTable::EmplaceAt(int32 PrimitiveId, const FHeaderData& Header)
{
	check(PrimitiveId >= 0 && !IsValidIndex(PrimitiveId));

	DenseIndices.PadToNum(PrimitiveId + 1, INDEX_NONE);
	DenseIndices[PrimitiveId] = Headers.Add(Header);
	PrimitiveIds.Add(PrimitiveId);
}

void FSkinningSceneExtension::FHeaderDataTable::RemoveAt(int32 PrimitiveId)
{
	check(IsValidIndex(PrimitiveId));

	const int32 DenseIndex = DenseIndices[PrimitiveId];
	DenseIndices[PrimitiveId] = INDEX_NONE;
	Headers.RemoveAtSwap(DenseIndex);
	PrimitiveIds.RemoveAtSwap(DenseIndex);

	if (DenseIndex < Headers.Num())
	{
		DenseIndices[PrimitiveIds[DenseIndex]] = DenseIndex;
	}
}

FSkinningSceneExtension::FBuffers::FBuffers()
: HeaderDataBuffer(GSkinningBuffersHeaderDataMinSizeBytes >> 2u, TEXT("Skinning.HeaderData"))
, PrimitiveToBatchBuffer(GSkinningBuffersHeaderDataMinSizeBytes >> 2u, TEXT("Skinning.PrimitiveToBatch"))
, BoneMapBuffer(GSkinningBuffersTransformDataMinSizeBytes >> 2u, TEXT("Skinning.BoneMap"))
, BoneHierarchyBuffer(GSkinningBuffersTransformDataMinSizeBytes >> 2u, TEXT("Skinning.BoneHierarchy"))
, BoneObjectSpaceBuffer(GSkinningBuffersTransformDataMinSizeBytes >> 2u, TEXT("Skinning.BoneObjectSpace"))
, TransformDataBuffer(GSkinningBuffersTransformDataMinSizeBytes >> 2u, TEXT("Skinning.BoneTransforms"))
{
	TransformDataBuffer.SetExtraUsage(EBufferUsageFlags::SourceCopy);
}

FSkinningSceneExtension::FUpdater::FUpdater(FSkinningSceneExtension& InSceneData)
: SceneData(&InSceneData)
, bEnableAsync(GSkinningBuffersAsyncUpdate)
{
	SceneData->UpdateCounter++;
}

void FSkinningSceneExtension::FUpdater::End()
{
	UE::Tasks::Wait(TaskHandles);
}

void FSkinningSceneExtension::FUpdater::PreSceneUpdate(FRDGBuilder& GraphBuilder, const FScenePreUpdateChangeSet& ChangeSet)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::FUpdater::PreSceneUpdate);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);
	CSV_SCOPED_TIMING_STAT(SkinningRasterCache, SceneUpdateRenderThread);

	bHasRenderViews = ChangeSet.ViewUpdateChangeSet && !ChangeSet.ViewUpdateChangeSet->Views.IsEmpty();

	// A scene update with rendered views is the frame's render update. Renders of thumbnails only do not update the skinning cache; views
	// out of focus update it without selecting LODs.
	if (ChangeSet.ViewUpdateChangeSet)
	{
		for (const FViewInfo* View : ChangeSet.ViewUpdateChangeSet->Views)
		{
			const FSceneViewFamily& Family = *View->Family;
			const bool bIsRayTraced = IsRayTracingEnabled() && View->IsRayTracingAllowedForView();

#if RHI_RAYTRACING
			if (bIsRayTraced)
			{
				RayTracedViews.Add(View);
			}
#endif

			if (Family.bThumbnailRendering)
			{
				continue;
			}

			UE::SkinningCache::Views::FViewSnapshots& Views = RenderViews.IsSet() ? RenderViews.GetValue() : RenderViews.Emplace();
			if (!Family.GetIsInFocus())
			{
				continue;
			}

			UE::SkinningCache::Views::FViewSnapshot& Snapshot = Views.AddDefaulted_GetRef();
			Snapshot.ViewOrigin = View->ViewMatrices.GetViewOrigin();
			Snapshot.ViewToClip = View->ViewMatrices.GetViewToClip();
			Snapshot.Frustum = View->ViewFrustum;
			Snapshot.bIsRayTraced = bIsRayTraced;
			Snapshot.bIsLODSelectionView = Family.EngineShowFlags.As<FPrimitiveShowFlags>().LOD;
		}
	}

	SceneData->SkinningCacheScheduler->RemovePrimitives(ChangeSet.RemovedPrimitiveIds);

	for (SceneData::FPrimitiveId ScenePrimitiveId : ChangeSet.RemovedPrimitiveIds)
	{
		if (SceneData->DeformationInputs)
		{
			SceneData->DeformationInputs->RemovePrimitive(ScenePrimitiveId.Index);
		}
	}

	if (HasPlanViews())
	{
		SceneData->ApplyVertexFactoryChanges();
	}

	SetTaskHandle(FreeBufferSpaceTask, GraphBuilder.AddSetupTask(
		[this, RemovedList = ChangeSet.RemovedPrimitiveIds]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::FreeBufferSpace);

			// Remove and free transform data for removed primitives
			// NOTE: Using the ID list instead of the primitive list since we're in an async task
			for (SceneData::FPrimitiveId ScenePrimitiveId : RemovedList)
			{
				if (SceneData->HeaderDatas.IsValidIndex(ScenePrimitiveId.Index))
				{
					FSkinningSceneExtension::FHeaderData& Data = SceneData->HeaderDatas[ScenePrimitiveId.Index];

					auto FreeAllocatorSlots = [this](const FHeaderData& FreeData)
					{
						if (FreeData.ObjectSpaceBufferOffset != INDEX_NONE)
						{
							SceneData->ObjectSpaceAllocator.Free(FreeData.ObjectSpaceBufferOffset, FreeData.ObjectSpaceBufferCount);
						}

						if (FreeData.BoneMapBufferOffset != INDEX_NONE)
						{
							SceneData->BoneMapAllocator.Free(FreeData.BoneMapBufferOffset, FreeData.BoneMapBufferCount);
						}

						if (FreeData.HierarchyBufferOffset != INDEX_NONE)
						{
							SceneData->BoneHierarchyAllocator.Free(FreeData.HierarchyBufferOffset, FreeData.HierarchyBufferCount);
						}

						if (FreeData.TransformBufferOffset != INDEX_NONE)
						{
							SceneData->TransformAllocator.Free(FreeData.TransformBufferOffset, FreeData.TransformBufferCount);
						}
					};

					if (Data.bIsBatched)
					{
						const FSkinningAssetBatchKey BatchKey = Data.GetBatchKey();

						if (FBatchHeaderEntry* BatchEntry = SceneData->BatchHeaderDatas.Find(BatchKey))
						{
							check(BatchEntry->PrimitiveIndices.Num() > 0);
							BatchEntry->PrimitiveIndices.RemoveSingleSwap(ScenePrimitiveId.Index);

							if (BatchEntry->PrimitiveIndices.IsEmpty())
							{
								SceneData->BatchIndexAllocator.Free(BatchEntry->BatchIndex, 1);
								FreeAllocatorSlots(BatchEntry->HeaderData);
								SceneData->BatchHeaderDatas.Remove(BatchKey);
							}
						}
					}
					else
					{
						FreeAllocatorSlots(Data);

						SceneData->AllocatedHeaderDataIndices.Remove(ScenePrimitiveId.Index);

						if (Data.bIsInstanced)
						{
							SceneData->UnbatchedInstancedHeaderDataIndices.Remove(ScenePrimitiveId.Index);
						}
					}

					if (Data.bVertexFactoryDirty)
					{
						SceneData->VertexFactoryUpdateList.Remove(ScenePrimitiveId.Index);
					}

					SceneData->NumNaniteHeaders -= Data.bIsNanite ? 1 : 0;
					check(SceneData->NumNaniteHeaders >= 0);
					SceneData->NumNaniteRecomputeTangentsHeaders -= Data.RecomputeTangentsMaterialMask != 0 ? 1 : 0;
					check(SceneData->NumNaniteRecomputeTangentsHeaders >= 0);

					SceneData->HeaderDatas.RemoveAt(ScenePrimitiveId.Index);
				}
			}

			// Check to force a full upload by CVar
			// NOTE: Doesn't currently discern which scene to affect
			bForceFullUpload = GSkinningBuffersForceFullUpload != 0;
			if (GSkinningBuffersForceFullUpload == 1)
			{
				GSkinningBuffersForceFullUpload = 0;
			}

			bDefragging = SceneData->ProcessBufferDefragmentation();
			bForceFullUpload |= bDefragging;
		},
		MakeArrayView({ UE::SkinningCache::GetPlanTask(GraphBuilder) }),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));
}

void FSkinningSceneExtension::FUpdater::PostSceneUpdate(FRDGBuilder& GraphBuilder, const FScenePostUpdateChangeSet& ChangeSet)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::FUpdater::PostSceneUpdate);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);

	// The primitives already in the scene whose instance data changed: instance updates, GPU scene writers and defrag relocations.
	FScenePrimitiveDataRenderer& ScenePrimitiveData = SceneData->Scene.PrimitiveData;
	for (SceneData::FPrimitiveId ScenePrimitiveId : ScenePrimitiveData.GetIdView(ScenePrimitiveData.MakeFilter().Dirty(ScenePrimitiveData.InstanceData)))
	{
		// The added ones, whose instance data is dirty too, are set up below
		if (ScenePrimitiveData.DirtyState.IsAdded(ScenePrimitiveId))
		{
			continue;
		}
		SceneData->SkinningCacheScheduler->InvalidateInstances(ScenePrimitiveId.Index);
	}

	for (const FPrimitiveSceneInfo* PrimitiveSceneInfo : ChangeSet.AddedPrimitiveSceneInfos)
	{
		if (!PrimitiveSceneInfo->Proxy->IsSkinnedMesh())
		{
			continue;
		}

		const FSkinningSceneExtensionProxy* Proxy = PrimitiveSceneInfo->Proxy->GetSkinningSceneExtensionProxy();
		if (!Proxy)
		{
			continue;
		}

		// Before the mesh batches are built (AddStaticMeshes), so the first ones already carry the bounds index.
		const FSkeletalMeshObject* MeshObject = Proxy->GetMeshObject();
		const UE::SkinningCache::EMeshKind MeshKind = Proxy->UseInstancing() ? UE::SkinningCache::EMeshKind::Instanced : UE::SkinningCache::EMeshKind::Single;
		const bool bStartsDemotable = MeshObject
			&& MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheUsed
			&& !MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheRequired;

		const FPrimitiveSceneProxy& SceneProxy = *PrimitiveSceneInfo->Proxy;
		UE::SkinningCache::ERayTracingCullingFlags RayTracingCullingFlags = UE::SkinningCache::ERayTracingCullingFlags::None;
		if (SceneProxy.IsRayTracingFarField())
		{
			RayTracingCullingFlags |= UE::SkinningCache::ERayTracingCullingFlags::FarField;
		}

		if (SceneProxy.GetRayTracingGroupId() != FPrimitiveSceneProxy::InvalidRayTracingGroupId)
		{
			RayTracingCullingFlags |= UE::SkinningCache::ERayTracingCullingFlags::Grouped;
		}

		const int32 DynamicMeshBoundsIndex = SceneData->SkinningCacheScheduler->AddPrimitive(PrimitiveSceneInfo->GetSceneDataId().Index, MeshObject, MeshKind, RayTracingCullingFlags, bStartsDemotable);

		if (MeshObject)
		{
			MeshObject->SkinningSceneExtensionPrivateData.FirstDynamicMeshBoundsIndex = DynamicMeshBoundsIndex;
		}

		if (SceneData->DeformationInputs)
		{
			continue;
		}

		if (MeshObject && MeshObject->SkinningSceneExtensionPrivateData.HasSceneDeformationInputs())
		{
			SceneData->DeformationInputs = MakeUnique<FSkinningDeformationInputs>(SceneData->Scene.GetShaderPlatform());
		}
	}

	// Kick off a task to initialize added transform ranges
	if (!ScenePrimitiveData.DirtyState.AddedMask.IsEmpty())
	{
		auto Params = ScenePrimitiveData.MakeParameters()
			.Read(ScenePrimitiveData.SceneInfos)
			.Read(ScenePrimitiveData.PrimitiveSceneProxies);

		SetTaskHandle(InitHeaderDataTask, ::SceneData::AddSetupTask(GraphBuilder, Params,
			{
				.Prerequisites = { TaskHandles[FreeBufferSpaceTask] },
				.Priority = UE::Tasks::ETaskPriority::Normal,
				.bCondition = bEnableAsync
			},
			[this]
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::InitHeaderData);

				FScenePrimitiveDataRenderer& PrimitiveData = SceneData->Scene.PrimitiveData;
				const auto SceneInfos = PrimitiveData.SceneInfos.GetReadView();
				const auto Proxies = PrimitiveData.PrimitiveSceneProxies.GetReadView();

				for (SceneData::FPrimitiveId ScenePrimitiveId : PrimitiveData.GetIdView(PrimitiveData.MakeFilter().IncludeAdded()))
				{
					if (!Proxies[ScenePrimitiveId]->IsSkinnedMesh())
					{
						continue;
					}

					FSkinningSceneExtensionProxy* Proxy = Proxies[ScenePrimitiveId]->GetSkinningSceneExtensionProxy();
					if (!Proxy)
					{
						continue;
					}

					const FSkeletalMeshObject* MeshObject = Proxy->GetMeshObject();

					FPrimitiveSceneInfo* PrimitiveSceneInfo = SceneInfos[ScenePrimitiveId];
					const int32 PersistentIndex = ScenePrimitiveId.Index;

					FHeaderData NewHeader;
					NewHeader.ProviderId                  = Proxy->GetTransformProviderIdWithFallback();
					NewHeader.PrimitiveSceneInfo          = PrimitiveSceneInfo;
					NewHeader.Proxy                       = Proxy;
					NewHeader.MeshObject                  = MeshObject;
					NewHeader.MaxTransformCount           = Proxy->GetMaxBoneTransformCount();
					NewHeader.MaxBoneMapCount             = Proxy->GetMaxBoneMapCount();
					NewHeader.MaxBoneHierarchyCount       = Proxy->GetMaxBoneHierarchyCount();
					NewHeader.MaxObjectSpaceCount         = Proxy->GetMaxBoneObjectSpaceCount();
					NewHeader.MaxInfluenceCount           = Proxy->GetMaxBoneInfluenceCount();
					NewHeader.UniqueAnimationCount        = Proxy->GetUniqueAnimationCount();
					NewHeader.bIsBatched                  = Proxy->UseSkeletonBatching();
					NewHeader.bIsInstanced                = Proxy->UseInstancing();
					NewHeader.bIsRefPose                  = NewHeader.ProviderId == RefPoseProviderId;
					NewHeader.bHasScale                   = Proxy->HasScale();
					NewHeader.bIsNanite                   = MeshObject->IsNaniteMesh();
					if (NewHeader.bIsNanite)
					{
						NewHeader.RecomputeTangentsMaterialMask = ComputeNaniteRecomputeTangentsMaterialMask(*MeshObject, NewHeader.RecomputeTangentsVertexMask);
					}

					if (NewHeader.bIsBatched)
					{
						FInstancedSkinningSceneExtensionProxy* InstancedProxy = static_cast<FInstancedSkinningSceneExtensionProxy*>(Proxy);
						NewHeader.BatchKey = InstancedProxy->GetBatchKey();

						if (const uint32* Override = SceneData->UniqueAnimationCountOverrides.Find(NewHeader.BatchKey))
						{
							NewHeader.UniqueAnimationCount = *Override;
							InstancedProxy->SetUniqueAnimationCount(*Override);
						}

					}

					MeshObject->SkinningSceneExtensionPrivateData.CachedPrimitiveIndex = PersistentIndex;

					SceneData->HeaderDatas.EmplaceAt(PersistentIndex, NewHeader);

					SceneData->NumNaniteHeaders += NewHeader.bIsNanite ? 1 : 0;
					SceneData->NumNaniteRecomputeTangentsHeaders += NewHeader.RecomputeTangentsMaterialMask != 0 ? 1 : 0;

					if (NewHeader.bIsInstanced && !NewHeader.bIsBatched)
					{
						SceneData->UnbatchedInstancedHeaderDataIndices.Emplace(PersistentIndex);
					}
				}
			}
		));
	}
}

void FSkinningSceneExtension::ApplyVertexFactoryChanges()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::ApplyVertexFactoryChanges);

	// The uniform buffer upload clears bVertexFactoryDirty; setting it while the upload runs could lose a change.
	check(TaskHandles[VertexFactoryUploadTask].IsCompleted());

	for (const FSkinningCache::FVertexFactoryChange& Change : SkinningCacheScheduler->TakeVertexFactoryChanges())
	{
		const bool bIsRasterCacheUsed = (Change.RasterMode == UE::SkinningCache::ERasterMode::Cache);
		ensureMsgf(bIsRasterCacheUsed || !Change.MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheUsed, TEXT("Skinning cache: a plan that could not turn primitives away moved primitive %d to inline skinning; its draws were not switched."), Change.PrimitiveIndex);

		Change.MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheUsed = bIsRasterCacheUsed;
		Change.MeshObject->SkinningSceneExtensionPrivateData.bNeedsStaticMeshRebuild = false;
		Scene.RequestStaticMeshRebuild(SceneData::FPrimitiveId{ Change.PrimitiveIndex });

		FHeaderData* HeaderData = HeaderDatas.IsValidIndex(Change.PrimitiveIndex) ? &HeaderDatas[Change.PrimitiveIndex] : nullptr;
		if (HeaderData && !HeaderData->bVertexFactoryDirty)
		{
			HeaderData->bVertexFactoryDirty = 1;
			VertexFactoryUpdateList.Emplace(Change.PrimitiveIndex);
		}
	}
}

void FSkinningSceneExtension::UpdateVertexFactoryUniformBuffers(FRHICommandListBase& RHICmdList, const FHeaderData& Data, TArray<FGPUSkinSceneClothPose>& ClothPoses) const
{
	const bool bReadsSceneDeformationInputs = !Data.bIsInstanced && Data.MeshObject->SkinningSceneExtensionPrivateData.HasSceneDeformationInputs();

	FGPUSkinSceneDeformationInputs SceneDeformationInputs;
	if (bReadsSceneDeformationInputs)
	{
		check(DeformationInputs);
		SceneDeformationInputs = DeformationInputs->GetVertexFactoryInputs(Data.PrimitiveSceneInfo->GetSceneDataId().Index, ClothPoses);
	}

	Data.MeshObject->UpdateSceneExtensionUniformBuffers(RHICmdList, Data.Pack(), Buffers->TransformDataBufferSRV, bReadsSceneDeformationInputs ? &SceneDeformationInputs : nullptr);
}


UE::Tasks::FTask FSkinningSceneExtension::LaunchInlineSwitch(FRDGBuilder& GraphBuilder, const UE::Tasks::FTask& SkeletalMeshUploadTask)
{
	/*
	 * Switches primitives that lost their cache entries to inline skinning within this frame.
	 *
	 * When storage exceeds its budget, the plan drops the entries of some primitives.
	 * Their draws would then read storage that no longer holds their vertices.
	 * Vertex factory changes normally take effect at the next scene update, when cached mesh draw commands are rebuilt.
	 * That is a frame too late here, so this task applies the switch immediately:
	 * - it flips the mesh objects to inline skinning;
	 * - it refreshes their inline vertex factory uniform buffers, which are not updated while a primitive draws from the cache.
	 * Until the next scene update rebuilds their cached draw commands, which still bind the cache vertex factory,
	 * these primitives draw through the dynamic path.
	 *
	 * Switches from inline to the cache are not urgent, because inline drawing stays correct.
	 * They wait for the next scene update.
	 */
	// Mesh command caching reads which meshes draw from the cache.
	TArray<UE::Tasks::FTask, TInlineAllocator<6>> Prerequisites =
	{
		UE::SkinningCache::GetPlanTask(GraphBuilder),
		Scene.GetCacheMeshDrawCommandsTask(),
		TaskHandles[VertexFactoryUploadTask],
		SkeletalMeshUploadTask,
		FSkinningDeformationInputs::GetGatherTask(GraphBuilder)
	};

#if RHI_RAYTRACING
	Prerequisites.Add(Scene.GetCacheRayTracingPrimitivesTask());
#endif

	return GraphBuilder.AddCommandListSetupTask([this](FRHICommandList& RHICmdList)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::SwitchDrawsToInline);

		TArray<FGPUSkinSceneClothPose> ClothPoses;
		for (const FSkinningCache::FVertexFactoryChange& Change : SkinningCacheScheduler->GetCache().GetVertexFactoryChanges())
		{
			if (Change.RasterMode != UE::SkinningCache::ERasterMode::Inline)
			{
				continue;
			}

			const FHeaderData* Data = HeaderDatas.IsValidIndex(Change.PrimitiveIndex) ? &HeaderDatas[Change.PrimitiveIndex] : nullptr;
			if (!Data || Data->MeshObject != Change.MeshObject)
			{
				continue;
			}

			Change.MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheUsed = false;
			Change.MeshObject->SkinningSceneExtensionPrivateData.bNeedsStaticMeshRebuild = true;
			UpdateVertexFactoryUniformBuffers(RHICmdList, *Data, ClothPoses);
		}

		ValidateDrawsFromCache();
	},
	Prerequisites);
}

bool FSkinningSceneExtension::GetHeaderFromMeshObject(const FSkeletalMeshObject* MeshObject, FHeaderData*& OutHeaderData, int32& OutPrimitiveIndex)
{
	// This skeletal mesh is not tracked by the scene extension.
	if (MeshObject->SkinningSceneExtensionPrivateData.CachedPrimitiveIndex == INDEX_NONE)
	{
		return false;
	}

	const int32 PrimitiveIndex = MeshObject->SkinningSceneExtensionPrivateData.CachedPrimitiveIndex;
	if (!HeaderDatas.IsValidIndex(PrimitiveIndex))
	{
		return false;
	}

	// We are unable to reset the mesh object primitive index on removal (the lifetimes of mesh objects don't match primitives,
	// so it's unsafe to dereference it inside of the PreSceneUpdate on removal), so instead verify that the pointers match here.
	// This avoids cases where the primitive gets removed from the scene but the mesh object is still valid and updating with a
	// stale index. An explicit map would be cleaner but it's significantly slower and these updates are frequent.
	FHeaderData& HeaderData = HeaderDatas[PrimitiveIndex];
	if (HeaderData.MeshObject != MeshObject)
	{
		return false;
	}

	OutPrimitiveIndex = PrimitiveIndex;
	OutHeaderData = &HeaderData;
	return true;
}

void FSkinningSceneExtension::FUpdater::PostMeshUpdate(
	FRDGBuilder& GraphBuilder,
	const TConstArrayView<FPrimitiveSceneInfo*>& UpdatedSceneInfoList,
	const FSkeletalMeshUpdater::FSubmitData* SkeletalMeshSubmitData)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::FUpdater::PostMeshUpdate);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);

	check(SkeletalMeshSubmitData);
	SkeletalMeshUploadTask = SkeletalMeshSubmitData->GetUploadTask();

	FSkinningDeformationInputs* SceneDeformationInputs = SceneData->DeformationInputs.Get();
	UE::DeformationInputs::FUpdatePacket* DeformationInputsUpdate = SceneDeformationInputs ? &SceneDeformationInputs->CreateUpdate(GraphBuilder) : nullptr;

	const uint32 FrameNumber = GFrameCounterRenderThread;

	SetTaskHandle(InitUpdateListTask, GraphBuilder.AddSetupTask([this, UpdatedSceneInfoList, SkeletalMeshSubmitData, SceneDeformationInputs, DeformationInputsUpdate, FrameNumber]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::InitUpdateList);

			int32 NumUpdates = 0;
			int32 NumAllocations = 0;

			const auto UpdateLambda = [this, &NumAllocations, &NumUpdates] (FHeaderData& HeaderData, int32 PrimitiveIndex, int32 LODIndex, bool bFlipTransformSlots)
			{
				HeaderData.UpdateCounter        = SceneData->UpdateCounter;
				HeaderData.DirtyBoneTransforms |= EDirtyBoneTransforms::Current;

				if (bFlipTransformSlots && !HeaderData.bIsBatched)
				{
					HeaderData.CurrentTransformSlot = !HeaderData.CurrentTransformSlot;
				}

				const bool bIsSingleMesh = !HeaderData.bIsInstanced;
				if (bIsSingleMesh)
				{
					const FSkeletalMeshObject* MeshObject = HeaderData.MeshObject;
					UE::SkinningCache::FSingleMeshPose& Pose = HeaderData.SingleMeshPose;
					Pose.LODIndex = int8((LODIndex != INDEX_NONE) ? LODIndex : MeshObject->GetLOD());
					Pose.ScreenRadiusSquared = MeshObject->MaxDistanceFactor;
				}

				const bool bUploadRequested             = LODIndex != INDEX_NONE ? HeaderData.Proxy->SetLOD(LODIndex) : false;
				const bool bUniqueAnimationCountChanged = HeaderData.UniqueAnimationCount != HeaderData.Proxy->GetUniqueAnimationCount();

				if (bUploadRequested || bUniqueAnimationCountChanged)
				{
					NumAllocations += bUploadRequested ? 1 : 0;
					HeaderData.UniqueAnimationCount  = HeaderData.Proxy->GetUniqueAnimationCount();
					HeaderData.MaxTransformCount     = HeaderData.Proxy->GetMaxBoneTransformCount();
					HeaderData.MaxBoneMapCount       = HeaderData.Proxy->GetMaxBoneMapCount();
					HeaderData.MaxBoneHierarchyCount = HeaderData.Proxy->GetMaxBoneHierarchyCount();
					HeaderData.MaxObjectSpaceCount   = HeaderData.Proxy->GetMaxBoneObjectSpaceCount();
					HeaderData.ProviderId            = HeaderData.Proxy->GetTransformProviderIdWithFallback();
					HeaderData.bIsRefPose            = HeaderData.ProviderId == RefPoseProviderId;

					AllocationUpdateList.Emplace(PrimitiveIndex);
				}

				HeaderDataUpdateList.Emplace(PrimitiveIndex);
				NumUpdates++;
			};

			TConstArrayView<FSkeletalMeshUpdateEvent> UpdateEvents = SkeletalMeshSubmitData->GetUpdateEvents();
			AllocationUpdateList.Reserve(UpdatedSceneInfoList.Num() + UpdateEvents.Num());
			HeaderDataUpdateList.Reserve(UpdatedSceneInfoList.Num() + UpdateEvents.Num());

			// Process update events from the skeletal mesh updater first, including LOD change events.
			for (FSkeletalMeshUpdateEvent UpdateEvent : UpdateEvents)
			{
				FHeaderData* HeaderData = nullptr;
				int32 PrimitiveIndex;
				if (SceneData->GetHeaderFromMeshObject(UpdateEvent.MeshObject, HeaderData, PrimitiveIndex))
				{
					const bool bFlipTransformSlots = true;
					UpdateLambda(*HeaderData, PrimitiveIndex, UpdateEvent.LODIndex, bFlipTransformSlots);
					HeaderData->UpdateCounter = SceneData->UpdateCounter;

					const FSkeletalMeshObject& MeshObject = *UpdateEvent.MeshObject;
					const bool bIsSingleMesh = !HeaderData->bIsInstanced;
					const bool bUpdatesDeformationInputs = DeformationInputsUpdate && MeshObject.SkinningSceneExtensionPrivateData.HasSceneDeformationInputs();
					if (!bIsSingleMesh && !bUpdatesDeformationInputs)
					{
						continue;
					}

					FSkeletalMeshObject::FDeformationInputs MeshDeformationInputs;
					MeshObject.GetDeformationInputs(MeshDeformationInputs);

					if (bIsSingleMesh)
					{
						const FSkeletalMeshObject::FBoneTransforms BoneTransforms = MeshObject.GetBoneTransforms();

						const bool bHasBoneTransforms = !BoneTransforms.CurrentTransforms.IsEmpty();
						const bool bCanDeformWithoutBones = UE::DeformationInputs::CanDeformWithoutBones(MeshDeformationInputs);

						const UE::SkinningCache::FBoneUpdate BoneUpdate =
						{
							  .PoseKey = UE::SkinningCache::GetPoseKey(BoneTransforms.CurrentRevisionNumber, UpdateEvent.LODIndex, BoneTransforms.FrameNumber, FrameNumber, bHasBoneTransforms, bCanDeformWithoutBones)
							, .bResetsHistory = (BoneTransforms.UpdateMode == EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious)
						};

						UE::SkinningCache::AdvanceSingleMeshPose(HeaderData->SingleMeshPose, BoneUpdate);
					}

					if (bUpdatesDeformationInputs)
					{
						SceneDeformationInputs->AddUpdate(*DeformationInputsUpdate, MeshObject, PrimitiveIndex, MoveTemp(MeshDeformationInputs));
					}
				}
			}

			// Update all unbatched instanced meshes that didn't otherwise receive an LOD update. These don't receive update events
			// from the skeletal mesh updater in the same fashion, so they are manually ticked. Only do this once per frame as we might
			// received multiple back-to-back scene updates from the high level.
			if (!SceneData->HasUpdatedThisFrame())
			{
				for (int32 PrimitiveIndex : SceneData->UnbatchedInstancedHeaderDataIndices)
				{
					FHeaderData& HeaderData = SceneData->HeaderDatas[PrimitiveIndex];

					if (HeaderData.UpdateCounter != SceneData->UpdateCounter)
					{
						const bool bFlipTransformSlots = true;

						// Instanced proxies on the GPU-instance-LOD path have their component tick disabled, so they
						// never receive LOD update events from the skeletal mesh updater - the proxy LOD would otherwise
						// freeze at its first-update value. Pull the current LOD straight off the mesh object instead.
						// GetLOD() is render-thread-derived under bUseGpuLodSelection, and Proxy->SetLOD() returns false when the
						// LOD is unchanged, so this only does work on an actual LOD transition. On first update this also seeds a valid LOD so GetLOD() readers don't assert.
						UpdateLambda(HeaderData, PrimitiveIndex, HeaderData.MeshObject->GetLOD(), bFlipTransformSlots);
					}
				}

				for (auto& BatchPair : SceneData->BatchHeaderDatas)
				{
					FBatchHeaderEntry& Entry = BatchPair.Value;
					FHeaderData& BatchHeader = Entry.HeaderData;

					if (BatchHeader.UpdateCounter == SceneData->UpdateCounter)
					{
						continue;
					}

					if (const uint32* Override = SceneData->UniqueAnimationCountOverrides.Find(BatchPair.Key))
					{
						if (*Override != BatchHeader.UniqueAnimationCount)
						{
							SceneData->ResizeBatchAnimationCount(Entry, *Override);
						}
					}

					BatchHeader.CurrentTransformSlot = !BatchHeader.CurrentTransformSlot;
					BatchHeader.DirtyBoneTransforms |= EDirtyBoneTransforms::Current;
					BatchHeader.UpdateCounter        = SceneData->UpdateCounter;

					for (int32 PrimitiveIndex : Entry.PrimitiveIndices)
					{
						FHeaderData& Data = SceneData->HeaderDatas[PrimitiveIndex];
						Data.CurrentTransformSlot = BatchHeader.CurrentTransformSlot;
						Data.UpdateCounter        = SceneData->UpdateCounter;
						HeaderDataUpdateList.Emplace(PrimitiveIndex);
					}
				}
			}

			// Finally, update meshes that are new to the scene or were invalidated for other reasons.
			for (FPrimitiveSceneInfo* PrimitiveSceneInfo : UpdatedSceneInfoList)
			{
				const int32 PrimitiveIndex = PrimitiveSceneInfo->GetSceneDataId().Index;
				if (SceneData->HeaderDatas.IsValidIndex(PrimitiveIndex))
				{
					FHeaderData& HeaderData = SceneData->HeaderDatas[PrimitiveIndex];

					if (HeaderData.UpdateCounter != SceneData->UpdateCounter)
					{
						const bool bFlipTransformSlots = false;

						// Pull the current LOD from the mesh object. Only primitives that received no updater event
						// this frame reach here (the UpdateCounter check skips the rest), and SetLOD no-ops when the
						// LOD is unchanged, so this is cheap. On first update it also seeds a valid LOD.
						const int32 LODIndex = HeaderData.MeshObject->GetLOD();
						UpdateLambda(HeaderData, PrimitiveIndex, LODIndex, bFlipTransformSlots);
					}
				}
			}

			INC_DWORD_STAT_BY(STAT_SkinningSceneExtension_NumUpdates, NumUpdates);
			INC_DWORD_STAT_BY(STAT_SkinningSceneExtension_NumAllocations, NumAllocations);

			if (DeformationInputsUpdate)
			{
				SceneDeformationInputs->Gather(*DeformationInputsUpdate);
			}
		},
		MakeArrayView(
			{
				TaskHandles[FreeBufferSpaceTask],
				TaskHandles[InitHeaderDataTask],
				SkeletalMeshSubmitData->GetFilterTask()
			}
		),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));

	if (DeformationInputsUpdate)
	{
		SceneDeformationInputs->SetGatherTask(*DeformationInputsUpdate, TaskHandles[InitUpdateListTask]);
	}

	// Gets the information needed from the primitive for skinning and allocates the appropriate space in the buffer
	// for the primitive's bone transforms
	auto AllocSpaceForPrimitive = [this](const int32 HeaderDataIndex)
	{
		FHeaderData& Data = SceneData->HeaderDatas[HeaderDataIndex];
		Data.DirtyBoneTransforms = Data.bIsInstanced ? EDirtyBoneTransforms::Current : EDirtyBoneTransforms::All;
		Data.bRefPoseFallback = false; // Re-set below only if this allocation overflows.

		if (Data.Proxy->UseSkeletonBatching())
		{
			const FSkinningAssetBatchKey BatchKey = Data.GetBatchKey();

			if (FBatchHeaderEntry* BatchEntry = SceneData->BatchHeaderDatas.Find(BatchKey))
			{
				check(Data.bIsBatched == Data.Proxy->UseSkeletonBatching());

				const FHeaderData& SrcHeaderData = BatchEntry->HeaderData;
				// AddUnique: this primitive can re-enter the batch on LOD/animation count changes, and duplicates would leak the batch's shared allocations.
				BatchEntry->PrimitiveIndices.AddUnique(HeaderDataIndex);
				Data.bRefPoseFallback			= SrcHeaderData.bRefPoseFallback;
				Data.ObjectSpaceBufferOffset	= SrcHeaderData.ObjectSpaceBufferOffset;
				Data.ObjectSpaceBufferCount		= SrcHeaderData.ObjectSpaceBufferCount;
				Data.BoneMapBufferOffset		= SrcHeaderData.BoneMapBufferOffset;
				Data.BoneMapBufferCount			= SrcHeaderData.BoneMapBufferCount;
				Data.HierarchyBufferOffset		= SrcHeaderData.HierarchyBufferOffset;
				Data.HierarchyBufferCount		= SrcHeaderData.HierarchyBufferCount;
				Data.TransformBufferOffset		= SrcHeaderData.TransformBufferOffset;
				Data.TransformBufferCount		= SrcHeaderData.TransformBufferCount;
				Data.UniqueAnimationCount		= SrcHeaderData.UniqueAnimationCount;
				Data.MaxTransformCount			= SrcHeaderData.MaxTransformCount;
				Data.CurrentTransformSlot		= SrcHeaderData.CurrentTransformSlot;

			#if DO_CHECK
				{
					const FString SkinnedAssetName = Data.Proxy->GetSkinnedAsset()->GetName();
					const FString SkeletonName = Data.Proxy->GetSkinnedAsset()->GetPartial<FSkinnedAssetEngineFunctions>().GetSkeleton()->GetName();

					const uint32 ObjectSpaceFloatCount = Data.Proxy->GetObjectSpaceFloatCount();

					checkf(Data.ObjectSpaceBufferCount == (Data.MaxObjectSpaceCount * ObjectSpaceFloatCount),
						TEXT("Mismatch between ObjectSpaceBufferCount=%d and (MaxObjectSpaceCount * ObjectSpaceFloatCount)=%d for mesh %s with skeleton %s."),
						Data.ObjectSpaceBufferCount, (Data.MaxObjectSpaceCount * ObjectSpaceFloatCount),
						*SkinnedAssetName, *SkeletonName);

					checkf(Data.BoneMapBufferCount == Data.MaxBoneMapCount,
						TEXT("Mismatch between BoneMapBufferCount=%d and MaxBoneMapCount=%d for mesh %s with skeleton %s."),
						Data.BoneMapBufferCount, Data.MaxBoneMapCount,
						*SkinnedAssetName, *SkeletonName);

					checkf(Data.HierarchyBufferCount == Data.MaxBoneHierarchyCount,
						TEXT("Mismatch between HierarchyBufferCount=%d and MaxBoneHierarchyCount=%d for mesh %s with skeleton %s."),
						Data.HierarchyBufferCount, Data.MaxBoneHierarchyCount,
						*SkinnedAssetName, *SkeletonName);

					checkf(Data.TransformBufferCount == (Data.UniqueAnimationCount * Data.MaxTransformCount * 2u),
						TEXT("Mismatch between TransformBufferCount=%d and (Data.UniqueAnimationCount * Data.MaxTransformCount * 2u)=%d for mesh %s with skeleton %s."),
						Data.TransformBufferCount, (Data.UniqueAnimationCount * Data.MaxTransformCount * 2u),
						*SkinnedAssetName, *SkeletonName);
				}
			#endif

				return;
			}
		}

		bool bRequireUpload = false;

		const uint32 ObjectSpaceNeededSize = Data.MaxObjectSpaceCount * Data.Proxy->GetObjectSpaceFloatCount();
		if (ObjectSpaceNeededSize != Data.ObjectSpaceBufferCount)
		{
			if (Data.ObjectSpaceBufferCount > 0)
			{
				SceneData->ObjectSpaceAllocator.Free(Data.ObjectSpaceBufferOffset, Data.ObjectSpaceBufferCount);
			}

			Data.ObjectSpaceBufferOffset = ObjectSpaceNeededSize > 0 ? SceneData->ObjectSpaceAllocator.Allocate(ObjectSpaceNeededSize) : INDEX_NONE;
			Data.ObjectSpaceBufferCount = ObjectSpaceNeededSize;

			if (!bForceFullUpload)
			{
				bRequireUpload = true;
			}
		}

		const uint32 BoneMapNeededSize = Data.MaxBoneMapCount;
		if (BoneMapNeededSize != Data.BoneMapBufferCount)
		{
			if (Data.BoneMapBufferCount > 0)
			{
				SceneData->BoneMapAllocator.Free(Data.BoneMapBufferOffset, Data.BoneMapBufferCount);
			}

			Data.BoneMapBufferOffset = BoneMapNeededSize > 0 ? SceneData->BoneMapAllocator.Allocate(BoneMapNeededSize) : INDEX_NONE;
			Data.BoneMapBufferCount = BoneMapNeededSize;

			if (!bForceFullUpload)
			{
				bRequireUpload = true;
			}
		}

		const uint32 HierarchyNeededSize = Data.MaxBoneHierarchyCount;
		if (HierarchyNeededSize != Data.HierarchyBufferCount)
		{
			if (Data.HierarchyBufferCount > 0)
			{
				SceneData->BoneHierarchyAllocator.Free(Data.HierarchyBufferOffset, Data.HierarchyBufferCount);
			}

			Data.HierarchyBufferOffset = HierarchyNeededSize > 0 ? SceneData->BoneHierarchyAllocator.Allocate(HierarchyNeededSize) : INDEX_NONE;
			Data.HierarchyBufferCount = HierarchyNeededSize;

			if (!bForceFullUpload)
			{
				bRequireUpload = true;
			}
		}

		const uint32 TransformNeededSize = Data.UniqueAnimationCount * Data.MaxTransformCount * 2u; // Current and Previous
		if (bRequireUpload || (TransformNeededSize != Data.TransformBufferCount))
		{
			const uint32 OldOffset = Data.TransformBufferOffset;
			const uint32 OldCount  = Data.TransformBufferCount;

			const uint32 NewOffset = TransformNeededSize > 0 ? SceneData->TransformAllocator.Allocate(TransformNeededSize) : INDEX_NONE;

			if (OldCount > 0)
			{
				SceneData->TransformAllocator.Free(OldOffset, OldCount);
			}

			// Don't overwrite if already set (e.g. by ProcessBufferDefragmentation)
			if (Data.PreviousTransformBufferOffset == INDEX_NONE)
			{
				Data.PreviousTransformBufferOffset = OldOffset;
				Data.PreviousTransformBufferCount  = OldCount;
			}

			Data.TransformBufferOffset = NewOffset;
			Data.TransformBufferCount  = TransformNeededSize;

			// First allocation — no previous data to copy, provider must write both slots
			if (Data.PreviousTransformBufferOffset == INDEX_NONE)
			{
				Data.DirtyBoneTransforms = EDirtyBoneTransforms::All;
			}

			if (!bForceFullUpload)
			{
				bRequireUpload = true;
			}
		}

		check(Data.UniqueAnimationCount * Data.MaxTransformCount * 2u == Data.TransformBufferCount);

		// A packed offset past its bitfield limit would index garbage on the GPU; release the allocations and fall back to ref pose.
		ESkinningBufferOverflow Overflowed = ESkinningBufferOverflow::None;
		if (Data.ObjectSpaceBufferOffset != INDEX_NONE && Data.ObjectSpaceBufferOffset > SKINNING_BUFFER_OBJECT_SPACE_OFFSET_MAX) { Overflowed |= ESkinningBufferOverflow::ObjectSpace; }
		if (Data.HierarchyBufferOffset   != INDEX_NONE && Data.HierarchyBufferOffset   > SKINNING_BUFFER_HIERARCHY_OFFSET_MAX)   { Overflowed |= ESkinningBufferOverflow::Hierarchy; }
		if (Data.TransformBufferOffset   != INDEX_NONE && Data.TransformBufferOffset   > SKINNING_BUFFER_TRANSFORM_OFFSET_MAX)   { Overflowed |= ESkinningBufferOverflow::Transform; }
#if !UE_BUILD_SHIPPING
		const bool bIsOverflowForced = GSkinningBuffersDebugForceTransformOverflow && Data.TransformBufferOffset != INDEX_NONE;
#else
		const bool bIsOverflowForced = false;
#endif

		if (Overflowed != ESkinningBufferOverflow::None || bIsOverflowForced)
		{
			// Log a buffer only on its first overflow (this pass or last) to avoid per-primitive spam.
			const ESkinningBufferOverflow NewlyOverflowed = Overflowed & ~(SceneData->OverflowedBuffers | SceneData->PreviousOverflowedBuffers);
			if (EnumHasAnyFlags(NewlyOverflowed, ESkinningBufferOverflow::ObjectSpace))
			{
				UE_LOGF(LogSkinningSceneExtension, Error, "Object-space skinning buffer reached max capacity. Some skinned meshes may render in ref pose until space becomes available.");
			}
			if (EnumHasAnyFlags(NewlyOverflowed, ESkinningBufferOverflow::Hierarchy))
			{
				UE_LOGF(LogSkinningSceneExtension, Error, "Bone hierarchy skinning buffer reached max capacity. Some skinned meshes may render in ref pose until space becomes available.");
			}
			if (EnumHasAnyFlags(NewlyOverflowed, ESkinningBufferOverflow::Transform))
			{
				UE_LOGF(LogSkinningSceneExtension, Error, "Transform skinning buffer reached max capacity. Some skinned meshes may render in ref pose until space becomes available.");
			}

			SceneData->OverflowedBuffers |= Overflowed;

			if (Data.ObjectSpaceBufferCount > 0) { SceneData->ObjectSpaceAllocator.Free(Data.ObjectSpaceBufferOffset, Data.ObjectSpaceBufferCount); }
			if (Data.BoneMapBufferCount > 0)     { SceneData->BoneMapAllocator.Free(Data.BoneMapBufferOffset, Data.BoneMapBufferCount); }
			if (Data.HierarchyBufferCount > 0)   { SceneData->BoneHierarchyAllocator.Free(Data.HierarchyBufferOffset, Data.HierarchyBufferCount); }
			if (Data.TransformBufferCount > 0)   { SceneData->TransformAllocator.Free(Data.TransformBufferOffset, Data.TransformBufferCount); }

			Data.ObjectSpaceBufferOffset       = INDEX_NONE; Data.ObjectSpaceBufferCount = 0;
			Data.BoneMapBufferOffset           = INDEX_NONE; Data.BoneMapBufferCount     = 0;
			Data.HierarchyBufferOffset         = INDEX_NONE; Data.HierarchyBufferCount   = 0;
			Data.TransformBufferOffset         = INDEX_NONE; Data.TransformBufferCount   = 0;			
			Data.PreviousTransformBufferOffset = INDEX_NONE; Data.PreviousTransformBufferCount = 0;
			Data.DirtyBoneTransforms           = EDirtyBoneTransforms::None;
			Data.bRefPoseFallback             = true;

			// Drop from the skinning sets so no provider runs against the released allocations.
			SceneData->AllocatedHeaderDataIndices.Remove(HeaderDataIndex);
			if (Data.bIsInstanced)
			{
				SceneData->UnbatchedInstancedHeaderDataIndices.Remove(HeaderDataIndex);
			}

			return;
		}

		if (Data.Proxy->UseSkeletonBatching())
		{
			const FSkinningAssetBatchKey BatchKey = Data.GetBatchKey();

			FBatchHeaderEntry NewEntry;
			NewEntry.HeaderData = Data;
			NewEntry.PrimitiveIndices.Add(HeaderDataIndex);
			NewEntry.BatchIndex = SceneData->BatchIndexAllocator.Allocate(1);
			SceneData->BatchHeaderDatas.Add(BatchKey, MoveTemp(NewEntry));
		}
		else
		{
			SceneData->AllocatedHeaderDataIndices.Add(HeaderDataIndex);
		}
	};

	// Kick off the allocate task (synced just prior to header uploads)
	SetTaskHandle(AllocBufferSpaceTask, GraphBuilder.AddSetupTask(
		[this, AllocSpaceForPrimitive]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::AllocBufferSpace);
			bool bHasUpdates = false;

			// Allocated headers change the skinning cache's descriptors.
			FSkinningCacheScheduler& Scheduler = *SceneData->SkinningCacheScheduler;

			if (bDefragging)
			{
				for (auto& Data : SceneData->HeaderDatas)
				{
					const int32 HeaderDataIndex = Data.PrimitiveSceneInfo->GetSceneDataId().Index;
					if (SceneData->HeaderDatas.IsValidIndex(HeaderDataIndex))
					{
						AllocSpaceForPrimitive(HeaderDataIndex);
						Scheduler.InvalidatePrimitive(HeaderDataIndex);
					}
				}
			}
			else
			{
				// Only check to reallocate space for primitives that have requested an update
				for (int32 ScenePrimitiveId : AllocationUpdateList)
				{
					AllocSpaceForPrimitive(ScenePrimitiveId);
					Scheduler.InvalidatePrimitive(ScenePrimitiveId);
					bHasUpdates = true;
				}
			}

			// Only create a new uploader here if one of the two dependent upload tasks will use it
			if (bForceFullUpload || HeaderDataUpdateList.Num() > 0 || bHasUpdates)
			{
				SceneData->Uploader = MakeUnique<FUploader>();
			}
		},
		MakeArrayView(
			{
				TaskHandles[InitUpdateListTask]
			}
		),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));

	auto UploadHeaderData = [this](FHeaderData& Data)
	{
		const int32 ScenePrimitiveId = Data.PrimitiveSceneInfo->GetSceneDataId().Index;

		// Catch when/if no transform buffer data is allocated for a primitive we're tracking.
		// This should be indicative of a bug (ref-pose fallback primitives intentionally have none).
		ensure(Data.bRefPoseFallback || Data.TransformBufferCount != 0);

		// Nanite cloth records and deformation atlas tiles are allocated by the deformation input gather, which completed with the update list
		if (Data.bIsNanite)
		{
			Data.NaniteClothRecordOffset = SceneData->DeformationInputs ? SceneData->DeformationInputs->GetNaniteClothRecordOffset(ScenePrimitiveId) : INDEX_NONE;
			bool bHasPreviousNaniteDeformation = false;
			Data.NaniteDeformationTile = SceneData->DeformationInputs
				? SceneData->DeformationInputs->GetNaniteDeformationTile(
					ScenePrimitiveId,
					Data.NaniteDeformationMaxDelta,
					bHasPreviousNaniteDeformation,
					Data.NaniteDeformationUVChannel)
				: INDEX_NONE;

			// Renders of this frame read the previous atlas; a frame number they never see makes the others read the atlas instead
			const uint32 FrameNumber = GFrameCounterRenderThread;
			Data.NaniteDeformationPreviousFrame = bHasPreviousNaniteDeformation ? FrameNumber : FrameNumber - 1;
		}

		check(SceneData->Uploader.IsValid()); // Sanity check
		SceneData->Uploader->HeaderDataUploader.Add(Data.Pack(), ScenePrimitiveId);

		uint32 BatchIdx = 0xFFFFFFFFu;
		if (Data.bIsBatched)
		{
			if (auto* BatchEntry = SceneData->BatchHeaderDatas.Find(Data.GetBatchKey()))
			{
				BatchIdx = BatchEntry->BatchIndex;
			}
		}
		SceneData->Uploader->PrimitiveToBatchUploader.Add(BatchIdx, ScenePrimitiveId);

		if (!Data.bVertexFactoryDirty)
		{
			Data.bVertexFactoryDirty = 1;
			SceneData->VertexFactoryUpdateList.Emplace(ScenePrimitiveId);
		}
	};

	// Kick off the header data upload task (synced when accessing the buffer)
	SetTaskHandle(UploadHeaderDataTask, GraphBuilder.AddSetupTask(
		[this, UploadHeaderData]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::UploadHeaderData);

			if (bForceFullUpload)
			{
				for (FHeaderData& Data : SceneData->HeaderDatas)
				{
					UploadHeaderData(Data);
				}

				SceneData->VertexFactoryUpdateRequests = SceneData->HeaderDatas.Num();
			}
			else
			{
				for (int32 PersistentIndex : HeaderDataUpdateList)
				{
					check(SceneData->HeaderDatas.IsValidIndex(PersistentIndex));
					UploadHeaderData(SceneData->HeaderDatas[PersistentIndex]);
				}

				SceneData->VertexFactoryUpdateRequests = HeaderDataUpdateList.Num();
			}
		},
		MakeArrayView(
			{
				TaskHandles[AllocBufferSpaceTask]
			}
		),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));

	auto UploadHierarchyData = [this](const FHeaderData& Data)
	{
		// Allocations were released for ref-pose fallback; there is nothing to upload.
		if (Data.bRefPoseFallback)
		{
			return;
		}

		// Bone Map
		if (Data.MaxBoneMapCount > 0)
		{
			TConstArrayView<uint16> BoneMap = Data.Proxy->GetBoneMap();
			check(BoneMap.Num() == Data.MaxBoneMapCount);
			check(Data.BoneMapBufferCount == Data.MaxBoneMapCount);
			check(SceneData->Uploader.IsValid());

			auto UploadData = SceneData->Uploader->BoneMapUploader.AddMultiple_GetRef(
				Data.BoneMapBufferOffset,
				Data.BoneMapBufferCount
			);

			uint32* DstBoneMapPtr = UploadData.GetData();
			for (int32 BoneIndex = 0; BoneIndex < Data.MaxBoneMapCount; ++BoneIndex)
			{
				DstBoneMapPtr[BoneIndex] = BoneMap[BoneIndex];
			}
		}

		// Bone Hierarchy
		if (Data.MaxBoneHierarchyCount > 0)
		{
			TConstArrayView<uint32> BoneHierarchy = Data.Proxy->GetBoneHierarchy();
			check(BoneHierarchy.Num() == Data.MaxBoneHierarchyCount);
			check(Data.HierarchyBufferCount == Data.MaxBoneHierarchyCount);
			check(SceneData->Uploader.IsValid());

			auto UploadData = SceneData->Uploader->BoneHierarchyUploader.AddMultiple_GetRef(
				Data.HierarchyBufferOffset,
				Data.HierarchyBufferCount
			);

			uint32* DstBoneHierarchyPtr = UploadData.GetData();
			for (int32 BoneIndex = 0; BoneIndex < Data.MaxBoneHierarchyCount; ++BoneIndex)
			{
				DstBoneHierarchyPtr[BoneIndex] = BoneHierarchy[BoneIndex];
			}
		}

		// Bone Object Space
		if (Data.MaxObjectSpaceCount > 0)
		{
			TConstArrayView<float> BoneObjectSpace = Data.Proxy->GetBoneObjectSpace();
			const uint32 FloatCount = Data.Proxy->GetObjectSpaceFloatCount();
			check(BoneObjectSpace.Num() == Data.MaxObjectSpaceCount * FloatCount);
			check(Data.ObjectSpaceBufferCount == Data.MaxObjectSpaceCount * FloatCount);

			auto UploadData = SceneData->Uploader->BoneObjectSpaceUploader.AddMultiple_GetRef(
				Data.ObjectSpaceBufferOffset,
				Data.ObjectSpaceBufferCount
			);

			float* DstBoneObjectSpacePtr = UploadData.GetData();
			for (uint32 BoneFloatIndex = 0; BoneFloatIndex < (Data.MaxObjectSpaceCount * FloatCount); ++BoneFloatIndex)
			{
				DstBoneObjectSpacePtr[BoneFloatIndex] = BoneObjectSpace[BoneFloatIndex];
			}
		}
	};

	auto UploadTransformData = [this](const FHeaderData& Data, bool bProvidersEnabled)
	{
		// Allocations were released for ref-pose fallback; there is nothing to upload.
		if (Data.bRefPoseFallback)
		{
			return;
		}

		if (bProvidersEnabled && Data.Proxy->GetTransformProviderIdWithFallback().IsValid())
		{
			return;
		}

		// NOTE: This path is purely for debugging now - should also set "r.Skinning.Buffers.ForceFullUpload 2" to avoid caching artifacts

		check(SceneData->Uploader.IsValid());
		auto UploadData = SceneData->Uploader->TransformDataUploader.AddMultiple_GetRef(
			Data.TransformBufferOffset,
			Data.TransformBufferCount
		);

		check(Data.UniqueAnimationCount * Data.MaxTransformCount * 2u == Data.TransformBufferCount);

		FCompressedBoneTransform* DstCurrentBoneTransformsPtr = UploadData.GetData();
		FCompressedBoneTransform* DstPreviousBoneTransformsPtr = DstCurrentBoneTransformsPtr + Data.MaxTransformCount;
		const uint32 StridedPtrStep = Data.MaxTransformCount * 2u;

		for (uint32 UniqueAnimation = 0; UniqueAnimation < Data.UniqueAnimationCount; ++UniqueAnimation)
		{
			for (int32 TransformIndex = 0; TransformIndex < Data.MaxTransformCount; ++TransformIndex)
			{
				SetCompressedBoneTransformIdentity(DstCurrentBoneTransformsPtr[TransformIndex]);
				SetCompressedBoneTransformIdentity(DstPreviousBoneTransformsPtr[TransformIndex]);
			}

			DstCurrentBoneTransformsPtr += StridedPtrStep;
			DstPreviousBoneTransformsPtr += StridedPtrStep;
		}
	};

	// Kick off the hierarchy data upload task (synced when accessing the buffer)
	SetTaskHandle(UploadHierarchyDataTask, GraphBuilder.AddSetupTask(
		[this, UploadHierarchyData]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::UploadHierarchyData);

			if (bForceFullUpload)
			{
				for (auto& Data : SceneData->HeaderDatas)
				{
					UploadHierarchyData(Data);
				}
			}
			else
			{
				for (int32 PersistentIndex : AllocationUpdateList)
				{
					UploadHierarchyData(SceneData->HeaderDatas[PersistentIndex]);
				}
			}
		},
		MakeArrayView({ TaskHandles[AllocBufferSpaceTask] }),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));

	// Kick off the transform data upload task (synced when accessing the buffer)
	SetTaskHandle(UploadTransformDataTask, GraphBuilder.AddSetupTask(
		[this, UploadTransformData]
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::UploadTransformData);

			const bool bProvidersEnabled = GSkinningTransformProviders;

			if (bForceFullUpload)
			{
				for (auto& Data : SceneData->HeaderDatas)
				{
					UploadTransformData(Data, bProvidersEnabled);
				}
			}
			else
			{
				for (int32 PersistentIndex : AllocationUpdateList)
				{
					UploadTransformData(SceneData->HeaderDatas[PersistentIndex], bProvidersEnabled);
				}
			}
		},
		MakeArrayView({ TaskHandles[AllocBufferSpaceTask] }),
		UE::Tasks::ETaskPriority::Normal,
		bEnableAsync
	));

	GraphBuilder.AddPostExecuteCallback([SceneData = SceneData]
	{
		SceneData->LastUpdateFrameNumber = GFrameNumberRenderThread;
	});

	if (HasPlanViews())
	{
		GraphBuilder.Blackboard.GetOrCreate<FSkinningPendingPlan>().Updater = this;
	}
}

class FNaniteSkinningUpdateViewDataCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNaniteSkinningUpdateViewDataCS);
	SHADER_USE_PARAMETER_STRUCT(FNaniteSkinningUpdateViewDataCS, FGlobalShader)

	class FAnimSlotUsageDim : SHADER_PERMUTATION_BOOL("DIM_ANIM_SLOT_USAGE");
	using FPermutationDomain = TShaderPermutationDomain<FAnimSlotUsageDim>;

public:
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneResourceParameters, GPUScene)
		SHADER_PARAMETER_STRUCT_INCLUDE(RendererViewData::FWriterParameters, ViewDataParametersWriter)
		SHADER_PARAMETER_STRUCT_INCLUDE(FInstanceHierarchyParameters, InstanceHierarchyParameters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FUintVector2>, InstanceWorkGroups)
		SHADER_PARAMETER(float, DefaultAnimationMinScreenSize)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, PrimitiveToBatch)
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWStructuredBuffer<uint>, OutBatchAnimSlotUsage)
		RDG_BUFFER_ACCESS(IndirectArgs, ERHIAccess::IndirectArgs)
	END_SHADER_PARAMETER_STRUCT()

	static constexpr int ThreadGroupSize = 64;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportNanite(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREAD_GROUP_SIZE"), ThreadGroupSize);
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
		OutEnvironment.SetDefine(TEXT("USE_GLOBAL_GPU_SCENE_DATA"), 1);
		OutEnvironment.SetDefine(TEXT("VIEW_DATA_ACCESS_MODE"), VIEW_DATA_ACCESS_RW);
		// Don't access the global Scene uniform buffer but map to indivdual UBs for each used module.
		OutEnvironment.SetDefine(TEXT("USE_EXPLICIT_SCENE_UB_MODULES"), 1);

		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
	}
};
IMPLEMENT_GLOBAL_SHADER(FNaniteSkinningUpdateViewDataCS, "/Engine/Private/Nanite/NaniteSkinningUpdateViewData.usf", "NaniteSkinningUpdateViewDataCS", SF_Compute);

class FNaniteSkinningUpdateChunkCullCS : public FGlobalShader
{
	DECLARE_GLOBAL_SHADER(FNaniteSkinningUpdateChunkCullCS);
	SHADER_USE_PARAMETER_STRUCT(FNaniteSkinningUpdateChunkCullCS, FGlobalShader)

public:
	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(RendererViewData::FWriterParameters, ViewDataParametersWriter)
		SHADER_PARAMETER_STRUCT_INCLUDE( FInstanceHierarchyParameters, InstanceHierarchyParameters )
		SHADER_PARAMETER_RDG_BUFFER_UAV( RWStructuredBuffer< FUintVector2 >, OutInstanceWorkGroups )
		SHADER_PARAMETER_RDG_BUFFER_UAV( RWBuffer< uint >, OutInstanceWorkArgs )

		SHADER_PARAMETER(float, DefaultAnimationMinScreenSize)		
	END_SHADER_PARAMETER_STRUCT()

	static constexpr int ThreadGroupSize = 64;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportNanite(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREAD_GROUP_SIZE"), ThreadGroupSize);
		OutEnvironment.SetDefine(TEXT("VIEW_DATA_ACCESS_MODE"), VIEW_DATA_ACCESS_RW);
		// Don't access the global Scene uniform buffer but map to indivdual UBs for each used module.
		OutEnvironment.SetDefine(TEXT("USE_EXPLICIT_SCENE_UB_MODULES"), 1);

		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
	}
};
IMPLEMENT_GLOBAL_SHADER(FNaniteSkinningUpdateChunkCullCS, "/Engine/Private/Nanite/NaniteSkinningUpdateViewData.usf", "NaniteSkinningUpdateChunkCullCS", SF_Compute);

namespace UE::InstanceLODOverrides::Private
{
	const FSkinningCacheScheduler* FindScheduler(const FScene* Scene)
	{
		return Scene ? Scene->GetExtension<FSkinningSceneExtension>().GetSkinningCacheScheduler() : nullptr;
	}

	struct FInstancesInViewUAV
	{
		const FRDGPooledBuffer* Buffer = nullptr;
		FRDGBufferUAVRef UAV = nullptr;
	};

	struct FDiscardedInstancesInView
	{
		FRDGBufferUAVRef UAV = nullptr;
	};
}
RDG_REGISTER_BLACKBOARD_STRUCT(UE::InstanceLODOverrides::Private::FInstancesInViewUAV)
RDG_REGISTER_BLACKBOARD_STRUCT(UE::InstanceLODOverrides::Private::FDiscardedInstancesInView)

UE::InstanceLODOverrides::FOverrides UE::InstanceLODOverrides::Get(const FScene& Scene)
{
	const FSkinningCacheScheduler* Scheduler = Private::FindScheduler(&Scene);
	return FOverrides{ .LODRanges = Scheduler ? Scheduler->GetInstanceLODRanges().GetReadView() : FScenePrimitiveData::TReadViewDirect<FRange>() };
}

void UE::InstanceLODOverrides::DeclareReadAccess(const FScene& Scene, SceneData::FParameters& Parameters)
{
	if (const FSkinningCacheScheduler* Scheduler = Private::FindScheduler(&Scene))
	{
		Parameters.Read(Scheduler->GetInstanceLODRanges());
	}
}

void UE::InstanceLODOverrides::ModifyCompilationEnvironment(EShaderPlatform Platform, FShaderCompilerEnvironment& OutEnvironment)
{
	OutEnvironment.SetDefine(TEXT("INSTANCE_LOD_OVERRIDES"), UE::SkinningCache::IsEnabled(Platform) ? 1 : 0);
}

FRDGBufferUAVRef UE::InstanceLODOverrides::GetInstancesInViewUAV(FRDGBuilder& GraphBuilder, const FScene* Scene)
{
	const FSkinningCacheScheduler* Scheduler = Private::FindScheduler(Scene);
	const TRefCountPtr<FRDGPooledBuffer>* Feedback = Scheduler ? &Scheduler->GetCache().GetInstances().GetVisibilityFeedbackBuffer() : nullptr;

	if (Feedback && Feedback->IsValid())
	{
		// One UAV per feedback buffer per graph (SkipBarrier: culling passes do not wait on each other); a resize replaces the buffer.
		Private::FInstancesInViewUAV* Cached = GraphBuilder.Blackboard.GetMutable<Private::FInstancesInViewUAV>();
		if (Cached && Cached->Buffer == Feedback->GetReference())
		{
			return Cached->UAV;
		}

		FRDGBufferUAVRef UAV = GraphBuilder.CreateUAV(GraphBuilder.RegisterExternalBuffer(*Feedback), PF_R32_UINT, ERDGUnorderedAccessViewFlags::SkipBarrier);
		if (Cached)
		{
			*Cached = Private::FInstancesInViewUAV{ .Buffer = Feedback->GetReference(), .UAV = UAV };
		}
		else
		{
			GraphBuilder.Blackboard.Create<Private::FInstancesInViewUAV>(Private::FInstancesInViewUAV{ .Buffer = Feedback->GetReference(), .UAV = UAV });
		}
		return UAV;
	}

	// No states are bound either (GetParameters keys on the same scene), so the shaders never write this.
	if (const Private::FDiscardedInstancesInView* Discarded = GraphBuilder.Blackboard.Get<Private::FDiscardedInstancesInView>())
	{
		return Discarded->UAV;
	}

	FRDGBufferRef Buffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(sizeof(uint32), 1), TEXT("InstanceLODOverrides.InstancesInViewDiscarded"));
	FRDGBufferUAVRef UAV = GraphBuilder.CreateUAV(Buffer, PF_R32_UINT, ERDGUnorderedAccessViewFlags::SkipBarrier);
	GraphBuilder.Blackboard.Create<Private::FDiscardedInstancesInView>(Private::FDiscardedInstancesInView{ .UAV = UAV });
	return UAV;
}

FInstanceLODOverrideParameters UE::InstanceLODOverrides::GetParameters(FRDGBuilder& GraphBuilder, const FScene* Scene)
{
	FInstanceLODOverrideParameters Parameters;

	const FSkinningCacheScheduler* Scheduler = Private::FindScheduler(Scene);
	const FSkinningCacheInstances::FStateBuffers States = Scheduler ? Scheduler->GetCache().GetInstances().GetStateBuffers(GraphBuilder) : FSkinningCacheInstances::FStateBuffers();
	if (!States.InstanceStates)
	{
		GetDefaultParameters(Parameters, GraphBuilder);
		return Parameters;
	}

	Parameters.InstanceStates = States.InstanceStates;
	Parameters.NumInstanceStates = States.NumInstanceStates;
	return Parameters;
}

void FSkinningSceneExtension::DeclareRasterModeReadAccess(UE::Tasks::FTaskEvent& Prerequisites) const
{
	Prerequisites.AddPrerequisites(SkinningCacheScheduler->GetRasterModeTask());
}

void FSkinningSceneExtension::FRenderer::PreVisibilityTasks(FRDGBuilder& GraphBuilder)
{
	// Launched after view extensions' late camera updates, where visibility takes its culling; it still overlaps the GPU scene update.
	const FSkinningPendingPlan* PendingPlan = GraphBuilder.Blackboard.Get<FSkinningPendingPlan>();
	if (PendingPlan && PendingPlan->Updater)
	{
		PendingPlan->Updater->LaunchPlan(GraphBuilder);
	}
}

void FSkinningSceneExtension::FRenderer::PreRender(FRDGBuilder& GraphBuilder)
{
	// Graphics work before the first draw doesn't wait for the skin pass.
	SceneData->SkinningCacheScheduler->GetCache().UseExternalAccessMode(GraphBuilder);
}

void FSkinningSceneExtension::FRenderer::PostRender(FRDGBuilder& GraphBuilder)
{
	SceneData->SkinningCacheScheduler->CaptureVisibilityFeedback(GraphBuilder);

	if (UE::SkinningCache::IsVisualizationEnabled(*ViewFamily) && !ViewFamily->bThumbnailRendering && !ViewFamily->EngineShowFlags.As<FEditorShowFlags>().HitProxies)
	{
		if (FRDGTextureRef Output = TryCreateViewFamilyTexture(GraphBuilder, *ViewFamily))
		{
			for (const FViewInfo& View : Views)
			{
				UE::SkinningCache::AddVisualizationPass(GraphBuilder, View, Output, SceneData->SkinningCacheScheduler->GetCache(), SceneData->DeformationInputs.Get(), SceneData->Scene);
			}
		}
	}
}

void FSkinningSceneExtension::FRenderer::UpdateViewData(FRDGBuilder& GraphBuilder, const FRendererViewDataManager& ViewDataManager)
{
	SCOPED_NAMED_EVENT(FSkinningSceneExtension_FRenderer_UpdateViewData, FColor::Silver);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);

	// The header tasks write the Nanite header count and the batch headers.
	SceneData->TaskHandles[AllocBufferSpaceTask].Wait();

	const bool bHasViewDataWork = (SceneData->NumNaniteHeaders > 0) || !SceneData->BatchHeaderDatas.IsEmpty();
	if (!bHasViewDataWork)
	{
		return;
	}

	FSceneCullingRenderer* SceneCullingRenderer = GetSceneRenderer().GetSceneExtensionsRenderers().GetRendererPtr<FSceneCullingRenderer>();
	if (!SceneCullingRenderer || !SceneCullingRenderer->IsEnabled())
	{
		return;
	}

	FInstanceHierarchyParameters InstanceHierarchyParameters = SceneCullingRenderer->GetShaderParameters(GraphBuilder);
	int32 NumAllocatedChunks = InstanceHierarchyParameters.NumAllocatedChunks;
	// Create a buffer with enough space for all chunks
	FRDGBufferRef InstanceWorkGroupsRDG = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateStructuredDesc(sizeof(FUintVector2), NumAllocatedChunks), TEXT("Skinning.UpdateViewData.WorkGroups"));
	const EShaderPlatform ShaderPlatform = SceneData->Scene.GetShaderPlatform();
	FRDGBufferRef InstanceWorkArgsRDG = CreateAndClearIndirectDispatchArgs1D(GraphBuilder, ShaderPlatform, TEXT("Skinning.UpdateViewData.IndirectArgs"));
	{
		FNaniteSkinningUpdateChunkCullCS::FParameters* PassParameters = GraphBuilder.AllocParameters< FNaniteSkinningUpdateChunkCullCS::FParameters >();
		PassParameters->InstanceHierarchyParameters = InstanceHierarchyParameters;
		PassParameters->DefaultAnimationMinScreenSize = GSkinningDefaultAnimationMinScreenSize;

		PassParameters->OutInstanceWorkGroups = GraphBuilder.CreateUAV(InstanceWorkGroupsRDG);
		PassParameters->OutInstanceWorkArgs = GraphBuilder.CreateUAV(InstanceWorkArgsRDG);
		PassParameters->ViewDataParametersWriter = ViewDataManager.GetWriterShaderParameters(GraphBuilder);

		auto ComputeShader = GetGlobalShaderMap(SceneData->Scene.GetShaderPlatform())->GetShader<FNaniteSkinningUpdateChunkCullCS>();
		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME( "NaniteSkinningUpdateViewDataChunks" ),
			ComputeShader,
			PassParameters,
			FComputeShaderUtils::GetGroupCount(NumAllocatedChunks, 64)
		);
	}

	{
		const bool bAnimSlotUsageEnabled = GSkinningBatchAnimSlotUsage != 0;

		FNaniteSkinningUpdateViewDataCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteSkinningUpdateViewDataCS::FParameters>();
		PassParameters->GPUScene = SceneData->Scene.GPUScene.GetShaderParameters(GraphBuilder);
		PassParameters->ViewDataParametersWriter = ViewDataManager.GetWriterShaderParameters(GraphBuilder);
		PassParameters->InstanceHierarchyParameters = InstanceHierarchyParameters;
		PassParameters->DefaultAnimationMinScreenSize = GSkinningDefaultAnimationMinScreenSize;
		PassParameters->IndirectArgs = InstanceWorkArgsRDG;
		PassParameters->InstanceWorkGroups = GraphBuilder.CreateSRV(InstanceWorkGroupsRDG);

		if (bAnimSlotUsageEnabled)
		{
			SceneData->FinishSkinningBufferUpload(GraphBuilder, nullptr, /*bUpdateStats*/false);

			const uint32 NumBatches = FMath::Max(1u, uint32(SceneData->BatchIndexAllocator.GetMaxSize()));
			FRDGBufferRef OutBatchAnimSlotUsage = GraphBuilder.CreateBuffer(
				FRDGBufferDesc::CreateStructuredDesc(sizeof(uint32), NumBatches),
				TEXT("Skinning.OutBatchAnimSlotUsage"));

			FRDGBufferUAVRef OutBatchAnimSlotUsageUAV = GraphBuilder.CreateUAV(OutBatchAnimSlotUsage);
			AddClearUAVPass(GraphBuilder, OutBatchAnimSlotUsageUAV, 0u);

			PassParameters->OutBatchAnimSlotUsage = OutBatchAnimSlotUsageUAV;
			BatchAnimSlotUsageSRV = GraphBuilder.CreateSRV(OutBatchAnimSlotUsage);

			FRDGBufferRef PrimitiveToBatchRDG = SceneData->Buffers->PrimitiveToBatchBuffer.Register(GraphBuilder);
			PassParameters->PrimitiveToBatch = GraphBuilder.CreateSRV(PrimitiveToBatchRDG);
		}

		FNaniteSkinningUpdateViewDataCS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FNaniteSkinningUpdateViewDataCS::FAnimSlotUsageDim>(bAnimSlotUsageEnabled);
		auto ComputeShader = GetGlobalShaderMap(SceneData->Scene.GetShaderPlatform())->GetShader<FNaniteSkinningUpdateViewDataCS>(PermutationVector);

		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME( "NaniteSkinningUpdateViewData" ),
			ComputeShader,
			PassParameters,
			PassParameters->IndirectArgs,
			0
		);
	}
}

UE::SkinningCache::FPrimitiveDescInputs FSkinningSceneExtension::GetPrimitiveDescInputs(const FHeaderData& Data) const
{
	using UE::SkinningCache::EMeshKind;

	if (!Data.MeshObject)
	{
		return {};
	}

	UE::SkinningCache::FPrimitiveDescInputs Inputs;
	Inputs.MeshObject = Data.MeshObject;

#if RHI_RAYTRACING
	const FPrimitiveSceneProxy& SceneProxy = *Data.PrimitiveSceneInfo->Proxy;
	const bool bHasDynamicRayTracing = SceneProxy.HasRayTracingRepresentation() && !SceneProxy.IsRayTracingStaticRelevant();
	const bool bCanRayTraceCache = IsRayTracingEnabled() && SkinningCacheScheduler->GetCache().SupportsRayTracing() && !Data.bRefPoseFallback
		&& bHasDynamicRayTracing;
#else
	const bool bCanRayTraceCache = false;
#endif

	const FSkeletalMeshObject::FSkinningSceneExtensionPrivateData& PrivateData = Data.MeshObject->SkinningSceneExtensionPrivateData;
	Inputs.RasterMode = PrivateData.bIsRasterCacheUsed ? UE::SkinningCache::ERasterMode::Cache : UE::SkinningCache::ERasterMode::Inline;
	Inputs.bIsRequired = PrivateData.bIsRasterCacheRequired;

	if (!Data.bIsInstanced)
	{
		Inputs.MeshKind = EMeshKind::Single;
		Inputs.PreviousMeshObject = PrivateData.PreviousMeshObject;
		Inputs.RasterLODMask = PrivateData.RasterLODMask;
		Inputs.Eligibility = PrivateData.SkinningCacheEligibility;
		Inputs.bUsesWorldPositionOffset = PrivateData.bUsesWorldPositionOffset;
		if (!bCanRayTraceCache)
		{
			EnumRemoveFlags(Inputs.Eligibility, ESkinningCacheEligibility::RayTracing);
		}

		return Inputs;
	}

	const FInstancedSkinningCacheState& CacheState = static_cast<const FInstancedSkinningSceneExtensionProxy&>(*Data.Proxy).GetSkinningCacheState();
	Inputs.PreviousMeshObject = CacheState.PreviousMeshObject;
	Inputs.NumUniqueAnimations = Data.UniqueAnimationCount;
	Inputs.bIsBatched = Data.bIsBatched;
	Inputs.Eligibility = (CacheState.bUsesInstanceLODs ? ESkinningCacheEligibility::Raster : ESkinningCacheEligibility::None)
		| (bCanRayTraceCache ? ESkinningCacheEligibility::RayTracing : ESkinningCacheEligibility::None);
	Inputs.bHasActiveSlotProvider = Scene.GetExtension<FSkinningTransformProvider>().ReportsActiveSlots(Data.ProviderId);
	return Inputs;
}

void FSkinningSceneExtension::FUpdater::PostGPUSceneUpdate(FRDGBuilder& GraphBuilder)
{
	SCOPED_NAMED_EVENT(FSkinningSceneExtension_FUpdater_PostGPUSceneUpdate, FColor::Silver);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);

	// Wait on dependent tasks before iterating UnbatchedInstancedHeaderDataIndices.
	TaskHandles[AllocBufferSpaceTask].Wait();

	auto CountIfMoved = [](const FHeaderData& Data, int32& InOutCount)
	{
		if (Data.PreviousTransformBufferOffset != INDEX_NONE && Data.PreviousTransformBufferOffset != Data.TransformBufferOffset)
		{
			InOutCount++;
		}
	};

	int32 NumCopies = 0;
	for (int32 PersistentIndex : SceneData->UnbatchedInstancedHeaderDataIndices)
	{
		CountIfMoved(SceneData->HeaderDatas[PersistentIndex], NumCopies);
	}
	for (auto& BatchPair : SceneData->BatchHeaderDatas)
	{
		CountIfMoved(BatchPair.Value.HeaderData, NumCopies);
	}

	// Build copy commands for entries whose transform allocations moved. Collect before FinishSkinningBufferUpload since defrag may shrink the buffer.
	FRDGBufferRef DefragStagingBuffer = nullptr;
	TArrayView<FCopyTransformsHeader> CopyHeaders = GraphBuilder.AllocPODArrayView<FCopyTransformsHeader>(NumCopies);
	uint32 MaxElementsPerCopy = 0;
	int32 CopyIndex = 0;

	auto EmitCopyIfMoved = [&](FHeaderData& Data)
	{
		if (Data.PreviousTransformBufferOffset != INDEX_NONE && Data.PreviousTransformBufferOffset != Data.TransformBufferOffset)
		{
			const uint32 CopyCount = FMath::Min(Data.PreviousTransformBufferCount, Data.TransformBufferCount);
			CopyHeaders[CopyIndex++] =
			{
				.SrcByteOffset = Data.PreviousTransformBufferOffset * (uint32)sizeof(FCompressedBoneTransform),
				.DstByteOffset = Data.TransformBufferOffset * (uint32)sizeof(FCompressedBoneTransform),
				.Count         = CopyCount
			};
			MaxElementsPerCopy = FMath::Max(MaxElementsPerCopy, CopyCount);
			Data.DirtyBoneTransforms = EDirtyBoneTransforms::Current;
		}

		Data.PreviousTransformBufferOffset = INDEX_NONE;
		Data.PreviousTransformBufferCount = 0;
	};

	for (int32 PersistentIndex : SceneData->UnbatchedInstancedHeaderDataIndices)
	{
		EmitCopyIfMoved(SceneData->HeaderDatas[PersistentIndex]);
	}
	for (auto& BatchPair : SceneData->BatchHeaderDatas)
	{
		EmitCopyIfMoved(BatchPair.Value.HeaderData);
	}

	// For defrag, snapshot the transform buffer before FinishSkinningBufferUpload shrinks it.
	if (bDefragging && NumCopies > 0)
	{
		FRDGBufferRef OldTransformBuffer = SceneData->Buffers->TransformDataBuffer.Register(GraphBuilder);
		DefragStagingBuffer = GraphBuilder.CreateBuffer(OldTransformBuffer->Desc, TEXT("Skinning.DefragStagingBuffer"));

		FMemcpyResourceParams CopyParams;
		CopyParams.Count = OldTransformBuffer->Desc.GetSize() / OldTransformBuffer->Desc.BytesPerElement;
		CopyParams.SrcOffset = 0;
		CopyParams.DstOffset = 0;
		MemcpyResource(GraphBuilder, DefragStagingBuffer, OldTransformBuffer, CopyParams);
	}

	FSkinningSceneParameters Parameters;
	const bool bUpdateStats = true;
	SceneData->FinishSkinningBufferUpload(GraphBuilder, &Parameters, bUpdateStats);

	// Dispatch the copy shader
	if (NumCopies > 0)
	{
		RDG_EVENT_SCOPE(GraphBuilder, "CopyTransforms");

		FRDGBufferRef HeaderBuffer = CreateStructuredBuffer(
			GraphBuilder,
			TEXT("Skinning.CopyTransformsHeaders"),
			sizeof(FCopyTransformsHeader),
			FMath::RoundUpToPowerOfTwo(NumCopies),
			CopyHeaders.GetData(),
			sizeof(FCopyTransformsHeader) * NumCopies,
			ERDGInitialDataFlags::NoCopy
		);

		FRDGBufferRef TransformBuffer = Parameters.BoneTransforms->GetParent();
		GraphBuilder.UseInternalAccessMode(TransformBuffer);

		// When there's no defrag happening, the destination and source buffers are the same. This
		// is safe because the copy algorithm guarantees that no writes and reads overlap.
		// 
		// However, OpenGL ES 3.1 doesn't allow the buffer to be used for both reading and writing
		// like this, so on mobile (the bSelfAliasedOnMobile case) we create an additional UAV to 
		// get around this problem. There is no additional barrier, so the performance and memory 
		// overhead is minimal, but still worth the effort to avoid on other platforms.
		const bool bMobilePlatform = IsMobilePlatform(SceneData->Scene.GetShaderPlatform());
		const bool bUseStagingBuffer = (DefragStagingBuffer != nullptr) || bMobilePlatform;
		const bool bSelfAliasedOnMobile = bMobilePlatform && (DefragStagingBuffer == nullptr);

		FCopyPreviousTransformsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FCopyPreviousTransformsCS::FParameters>();
		if (bSelfAliasedOnMobile)
		{
			PassParameters->DstTransformBuffer = GraphBuilder.CreateUAV(TransformBuffer, COMPRESSED_BONE_TRANSFORM_PIXEL_FORMAT, ERDGUnorderedAccessViewFlags::SkipBarrier);
			PassParameters->SrcTransformBuffer = GetCompressedBoneTransformSRV(GraphBuilder, TransformBuffer);
		}
		else
		{
			PassParameters->DstTransformBuffer = GetCompressedBoneTransformUAV(GraphBuilder, TransformBuffer);
			PassParameters->SrcTransformBuffer = GetCompressedBoneTransformSRV(GraphBuilder, bUseStagingBuffer ? DefragStagingBuffer : GetDefaultCompressedBoneTransformBuffer(GraphBuilder));
		}
		PassParameters->CopyHeaders = GraphBuilder.CreateSRV(HeaderBuffer);

		FCopyPreviousTransformsCS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FCopyPreviousTransformsCS::FUseStagingBuffer>(bUseStagingBuffer);
		TShaderMapRef<FCopyPreviousTransformsCS> ComputeShader(GetGlobalShaderMap(GMaxRHIShaderPlatform), PermutationVector);

		const uint32 GroupSize = FCopyPreviousTransformsCS::ThreadGroupSize;
		const uint32 NumElementGroups = FMath::DivideAndRoundUp(MaxElementsPerCopy, GroupSize);
		FComputeShaderUtils::AddPass(
			GraphBuilder,
			RDG_EVENT_NAME("CopyTransforms (%d entries, %d max elements, %s)", NumCopies, MaxElementsPerCopy, bSelfAliasedOnMobile ? TEXT("self-aliased") : (bUseStagingBuffer ? TEXT("staged") : TEXT("direct"))),
			ComputeShader,
			PassParameters,
			FIntVector(NumElementGroups, NumCopies, 1)
		);
	}
}

void FSkinningSceneExtension::FUpdater::LaunchPlan(FRDGBuilder& GraphBuilder)
{
	FSkinningPendingPlan* PendingPlan = GraphBuilder.Blackboard.GetMutable<FSkinningPendingPlan>();
	if (PendingPlan && PendingPlan->Updater == this)
	{
		*PendingPlan = {};
	}

	if (!HasPlanViews())
	{
		return;
	}

	// View extensions may move the camera after the mesh update (PreRenderView_RenderThread), so the plan's ray tracing culling is taken at
	// launch, like visibility takes it.
#if RHI_RAYTRACING
	TArray<FRayTracingCullingParameters, TInlineAllocator<4>> RayTracingCullings;
	for (const FViewInfo* View : RayTracedViews)
	{
		RayTracingCullings.AddDefaulted_GetRef().Init(*View);
	}
	const TConstArrayView<FRayTracingCullingParameters> RayTracingCullingViews = RayTracingCullings;
#else
	const TConstArrayView<FRayTracingCullingParameters> RayTracingCullingViews;
#endif

	SceneData->SkinningCacheScheduler->LaunchPlan(GraphBuilder, MoveTemp(*RenderViews), RayTracingCullingViews, TaskHandles[AllocBufferSpaceTask], SceneData->DeformationInputs.Get(), bEnableAsync);
	RenderViews.Reset();
}

void FSkinningSceneExtension::FUpdater::PerformSkinningSceneUpdate(FRDGBuilder& GraphBuilder, const FGameTime* CurrentTime)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::FUpdater::PerformSkinningSceneUpdate);

	const bool bIsViewlessTick = !bHasRenderViews && CurrentTime != nullptr;
	if (bIsViewlessTick)
	{
		SceneData->ApplyVertexFactoryChanges();
		RenderViews.Emplace();
	}

	// Renders launch the plan at PreVisibilityTasks; scene updates without one launch it here.
	LaunchPlan(GraphBuilder);

	const bool bDeformationInputViewsChanged = SceneData->DeformationInputs && SceneData->DeformationInputs->AddPasses(GraphBuilder);
	if (bDeformationInputViewsChanged)
	{
		SceneData->bVertexFactoryFullUpload = true;
	}

	const FGameTime ResolvedTime = SceneData->SkinningTimeTracker.ResolveCurrentTime(CurrentTime);

	FSkinningSceneParameters Parameters;
	const bool bUpdateStats = false;
	SceneData->FinishSkinningBufferUpload(GraphBuilder, &Parameters, bUpdateStats);

	// Every scene update writes the transforms and mesh object headers of the meshes it updated: mesh deformers and other compute work
	// read them in the same update, with or without views.
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Skinning");
		const bool bIncludeActiveSlotProviders = bHasRenderViews || bIsViewlessTick;
		SceneData->PerformSkinning(Parameters, GraphBuilder, ResolvedTime, nullptr, ESkinningProviderPhase::SceneUpdate, bIncludeActiveSlotProviders, SkeletalMeshUploadTask);
	}

	// The frame's first scene update commits and dispatches the skinning cache's plan, so every renderer of the frame reads its entries.
	FSkinningCacheScheduler& Scheduler = *SceneData->SkinningCacheScheduler;
	UE::Tasks::FTask InlineSwitchTask;
	if (Scheduler.CommitPlan(GraphBuilder))
	{
		// Only a plan that can turn primitives away switches draws to inline; otherwise no draw changes before the next scene update.
		const bool bCanSwitchToInline = Scheduler.GetRasterModeTask().IsValid();
		if (bCanSwitchToInline)
		{
			InlineSwitchTask = SceneData->LaunchInlineSwitch(GraphBuilder, SkeletalMeshUploadTask);
		}
		else
		{
			SceneData->ValidateDrawsFromCache();
		}

		Scheduler.Dispatch(GraphBuilder, { .Headers = Parameters.Headers, .BoneTransforms = Parameters.BoneTransforms });
	}

	Scheduler.CompleteRasterModeTask(GraphBuilder, InlineSwitchTask);

	// Compute work of this update reads the transforms and deformation inputs through views the graph doesn't track. Without it, the renderers
	// switch them when they bind the scene uniform buffer, and earlier bone buffer reads switch them (FSkeletalMeshDeformerHelpers::GetBoneBufferForReading).
	const FComputeTaskSceneExtension& ComputeTasks = SceneData->Scene.GetExtension<FComputeTaskSceneExtension>();
	const bool bHasComputeReaders = ComputeTasks.HasComputeWork(ComputeTaskExecutionGroup::EndOfFrameUpdate) || ComputeTasks.HasComputeWork(ComputeTaskExecutionGroup::BeginInitViews);
	if (!bHasRenderViews || bHasComputeReaders)
	{
		SceneData->UseExternalAccessMode(GraphBuilder, Parameters);
	}
}

void FSkinningSceneExtension::FRenderer::UpdateSceneUniformBuffer(FRDGBuilder& GraphBuilder, FSceneUniformBuffer& SceneUniformBuffer)
{
	SCOPED_NAMED_EVENT(FSkinningSceneExtension_FRenderer_UpdateSceneUniformBuffer, FColor::Silver);
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(STAT_SkinningSceneExtension);
	FSkinningSceneParameters Parameters;
	const bool bUpdateStats = false;
	SceneData->FinishSkinningBufferUpload(GraphBuilder, &Parameters, bUpdateStats);
	{
		RDG_EVENT_SCOPE(GraphBuilder, "Skinning");
		if (SceneData->HasProvidersForPhase(ESkinningProviderPhase::Renderer))
		{
			const UE::Tasks::FTask NoSkeletalMeshUploadTask;
			const bool bIncludeActiveSlotProviders = true;
			SceneData->PerformSkinning(Parameters, GraphBuilder, ViewFamily->Time, BatchAnimSlotUsageSRV, ESkinningProviderPhase::Renderer, bIncludeActiveSlotProviders, NoSkeletalMeshUploadTask);
		}

		SceneData->ResolveAttachments(GraphBuilder);
	}

	FSkinningCacheScheduler& Scheduler = *SceneData->SkinningCacheScheduler;
	Scheduler.ReserveInstanceStates(GraphBuilder);

	SceneUniformBuffer.Set(SceneUB::InstanceLODOverrides, UE::InstanceLODOverrides::GetParameters(GraphBuilder, &SceneData->Scene));
	SceneUniformBuffer.Set(SceneUB::Skinning, Parameters);

	if (FRDGBufferRef VertexBuffer = Scheduler.GetCache().RegisterVertexBuffer(GraphBuilder))
	{
		Parameters.SkinningCacheVertexBuffer = GraphBuilder.CreateSRV(VertexBuffer);
		SceneUniformBuffer.Set(SceneUB::Skinning, Parameters);
	}

	// Nanite cloth reads its records and poses from the deformation input storage
	if (FRDGBufferRef DeformationInputsBuffer = SceneData->DeformationInputs ? SceneData->DeformationInputs->RegisterStorage(GraphBuilder) : nullptr)
	{
		Parameters.DeformationInputs = GraphBuilder.CreateSRV(DeformationInputsBuffer);
		Parameters.FrameNumber = GFrameCounterRenderThread;

		const UE::DeformationInputs::FNaniteDeformationAtlas NaniteDeformationAtlas = SceneData->DeformationInputs->RegisterNaniteDeformationAtlas(GraphBuilder);
		if (NaniteDeformationAtlas.Positions)
		{
			Parameters.NaniteDeformationAtlas = NaniteDeformationAtlas.Positions;
			Parameters.NaniteDeformationNormalAtlas = NaniteDeformationAtlas.Normals;
			Parameters.NaniteDeformationPreviousAtlas = NaniteDeformationAtlas.PreviousPositions;
			Parameters.NaniteDeformationCurvature = NaniteDeformationAtlas.Curvature;
			Parameters.NaniteDeformationAtlasTileSize = NaniteDeformationAtlas.TileSize;
			Parameters.NaniteDeformationLODErrorScale = NaniteDeformationAtlas.LODErrorScale;
		}

		SceneUniformBuffer.Set(SceneUB::Skinning, Parameters);
	}

#if !UE_BUILD_SHIPPING
	Scheduler.GetCache().ReadBackPoses(GraphBuilder, SceneData->Buffers->TransformDataBuffer.GetPooledBuffer(), [Extension = SceneData](const FSkeletalMeshObject* MeshObject)
	{
		FSkinningCache::FPoseReadbackSource Source;
		const bool bIsRegistered = Algo::AnyOf(Extension->HeaderDatas, [MeshObject](const FHeaderData& Header)
		{
			return Header.MeshObject == MeshObject;
		});
		FHeaderData* HeaderData = nullptr;
		int32 PrimitiveIndex = INDEX_NONE;
		if (!bIsRegistered || !Extension->GetHeaderFromMeshObject(MeshObject, HeaderData, PrimitiveIndex))
		{
			return Source;
		}

		Source.PrimitiveIndex = PrimitiveIndex;
		Source.TransformBufferOffset = HeaderData->TransformBufferOffset;
		Source.MaxTransformCount = HeaderData->MaxTransformCount;
		Source.CurrentTransformSlot = HeaderData->CurrentTransformSlot;
		Source.bIsReferencePose = HeaderData->bIsRefPose || HeaderData->bRefPoseFallback;
		return Source;
	});

	if (SceneData->SkinnedGeometryReadbacks)
	{
		const auto GetGeometry = [this, &GraphBuilder](const FSkeletalMeshObject* MeshObject) -> FSkinnedGeometry
		{
			for (const FHeaderData& HeaderData : SceneData->HeaderDatas)
			{
				if (HeaderData.MeshObject == MeshObject)
				{
					return SceneData->GetSkinnedGeometry(GraphBuilder, *MeshObject);
				}
			}

			return {};
		};

		SceneData->SkinnedGeometryReadbacks->Update(GraphBuilder, GetGeometry);
	}
#endif

	// Later passes read the transforms and deformation inputs through views the graph doesn't track.
	SceneData->UseExternalAccessMode(GraphBuilder, Parameters);
}

void FSkinningSceneExtension::UseExternalAccessMode(FRDGBuilder& GraphBuilder, const FSkinningSceneParameters& Parameters) const
{
	GraphBuilder.UseExternalAccessMode(Parameters.BoneTransforms->Desc.Buffer, ERHIAccess::SRVMask, ERHIPipeline::All);

	if (DeformationInputs)
	{
		DeformationInputs->UseExternalAccessMode(GraphBuilder);
	}
}

void FSkinningSceneExtension::UseExternalBoneTransforms(FRDGBuilder& GraphBuilder)
{
	FSkinningSceneParameters Parameters;
	FinishSkinningBufferUpload(GraphBuilder, &Parameters, /*bUpdateStats*/false);
	GraphBuilder.UseExternalAccessMode(Parameters.BoneTransforms->Desc.Buffer, ERHIAccess::SRVMask, ERHIPipeline::All);
}

void FSkinningSceneExtension::ValidateDrawsFromCache() const
{
#if !UE_BUILD_SHIPPING
	if (UE::SkinningInstanceLOD::IsValidationEnabled())
	{
		const FSkinningCache& Cache = SkinningCacheScheduler->GetCache();
		int32 NumBindPose = 0;
		for (const FHeaderData& Data : HeaderDatas)
		{
			const bool bIsRasterCacheEligible = !Data.bIsNanite && Data.MeshObject && (Data.bIsInstanced || Data.MeshObject->SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::Raster));
			if (!bIsRasterCacheEligible || !Data.MeshObject->SkinningSceneExtensionPrivateData.bIsRasterCacheUsed)
			{
				continue;
			}

			const int32 PrimitiveIndex = Data.PrimitiveSceneInfo->GetSceneDataId().Index;
			NumBindPose += Cache.IsRasterFromCache(PrimitiveIndex) ? 0 : 1;
		}

		CSV_CUSTOM_STAT(SkinningRasterCache, BindPosePrimitives, NumBindPose, ECsvCustomStatOp::Set);
		if (NumBindPose > 0)
		{
			UE_LOGF(LogRenderer, Error, "Skinning cache: %d primitives draw from the cache without raster entries this frame (bind pose).", NumBindPose);
		}
	}
#endif
}

#if !UE_BUILD_SHIPPING
void FSkinningSceneExtension::RequestPoseReadback(const FSkeletalMeshObject* MeshObject, uint32 InstanceIndex, bool bRayTracing, TFunction<void(UE::SkinningCache::FPoseReadback&&)>&& OnReadback)
{
	check(IsInRenderingThread());

	if (!SkinningCacheScheduler)
	{
		OnReadback({});
		return;
	}

	const UE::SkinningCache::EUse Use = bRayTracing ? UE::SkinningCache::EUse::RayTracing : UE::SkinningCache::EUse::Raster;
	SkinningCacheScheduler->GetCache().RequestPoseReadback(MeshObject, InstanceIndex, Use, MoveTemp(OnReadback));
}

void FSkinningSceneExtension::RequestSkinnedGeometryReadback(const FSkeletalMeshObject* MeshObject, TFunction<void(UE::SkinnedGeometry::FReadback&&)>&& OnReadback)
{
	check(IsInRenderingThread());

	if (!SkinnedGeometryReadbacks)
	{
		SkinnedGeometryReadbacks = MakeUnique<UE::SkinnedGeometry::FReadbacks>();
	}

	SkinnedGeometryReadbacks->Request(MeshObject, MoveTemp(OnReadback));
}

void FSkinningSceneExtension::RequestDeformationInputReadback(const FSkeletalMeshObject* MeshObject, bool bRayTracing, TFunction<void(UE::DeformationInputs::FReadback&&)>&& OnReadback)
{
	check(IsInRenderingThread());

	if (!DeformationInputs)
	{
		OnReadback({});
		return;
	}

	FHeaderData* HeaderData = nullptr;
	int32 PrimitiveIndex = INDEX_NONE;
	GetHeaderFromMeshObject(MeshObject, HeaderData, PrimitiveIndex);
	DeformationInputs->RequestDeformationInputReadback(PrimitiveIndex, bRayTracing, MoveTemp(OnReadback));
}
#endif

bool FSkinningSceneExtension::GetSceneDeformationInputs(const FSkeletalMeshObject& MeshObject, FGPUSkinSceneDeformationInputs& OutInputs, TArray<FGPUSkinSceneClothPose>& OutClothPoses)
{
	check(IsInParallelRenderingThread());

	if (!MeshObject.SkinningSceneExtensionPrivateData.HasSceneDeformationInputs())
	{
		return false;
	}

	FHeaderData* HeaderData = nullptr;
	int32 PrimitiveIndex = INDEX_NONE;
	if (!GetHeaderFromMeshObject(&MeshObject, HeaderData, PrimitiveIndex))
	{
		return false;
	}

	check(DeformationInputs);
	OutInputs = DeformationInputs->GetVertexFactoryInputs(PrimitiveIndex, OutClothPoses);
	return true;
}

void FSkinningSceneExtension::GetSkinnedPrimitives(TArray<FPrimitiveSceneInfo*>& OutPrimitives) const
{
	OutPrimitives.Reset();

	WaitForHeaderDataUpdateTasks();

	OutPrimitives.Reserve(HeaderDatas.Num());

	for (const FHeaderData& Header : HeaderDatas)
	{
		OutPrimitives.Add(Header.PrimitiveSceneInfo);
	}
}

const FSkinningTransformProvider::FProviderId& FSkinningSceneExtension::GetRefPoseProviderId()
{
	return RefPoseProviderId;
}

const FSkinningTransformProvider::FProviderId& FSkinningSceneExtension::GetMeshObjectProviderId()
{
	return MeshObjectProviderId;
}

void FSkinningSceneExtension::ProvideRefPoseTransforms(FSkinningTransformProvider::FProviderContext& Context)
{
	const uint32 TransformsPerGroup = FRefPoseTransformProviderCS::TransformsPerGroup;

	// TODO: Optimize further

	uint32 BlockCount = 0;
	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		const FSkinningSceneExtensionProxy* Proxy = Context.Proxies[Indirection.Index];
		const uint32 TransformCount = Proxy->GetMaxBoneTransformCount();
		const uint32 AnimationCount = Proxy->GetUniqueAnimationCount();
		BlockCount += FMath::DivideAndRoundUp(TransformCount * AnimationCount, TransformsPerGroup);
	}

	if (BlockCount == 0)
	{
		return;
	}

	FRDGBuilder& GraphBuilder = Context.GraphBuilder;
	FTransformBlockHeader* BlockHeaders = GraphBuilder.AllocPODArray<FTransformBlockHeader>(BlockCount);

	uint32 BlockWrite = 0;
	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		const FPrimitiveSceneInfo* Primitive = Context.Primitives[Indirection.Index];
		const FSkinningSceneExtensionProxy* Proxy = Context.Proxies[Indirection.Index];
		const uint32 TransformCount = Proxy->GetMaxBoneTransformCount();
		const uint32 AnimationCount = Proxy->GetUniqueAnimationCount();
		const uint32 TotalTransformCount = TransformCount * AnimationCount;
	
		uint32 TransformWrite =  Indirection.CurrentTransformOffset < Indirection.PreviousTransformOffset ? Indirection.CurrentTransformOffset : Indirection.PreviousTransformOffset;

		const uint32 FullBlockCount = TotalTransformCount / TransformsPerGroup;
		for (uint32 BlockIndex = 0; BlockIndex < FullBlockCount; ++BlockIndex)
		{
			BlockHeaders[BlockWrite].BlockLocalIndex = BlockIndex;
			BlockHeaders[BlockWrite].BlockTransformCount = TransformsPerGroup;
			BlockHeaders[BlockWrite].BlockTransformOffset = TransformWrite;
			++BlockWrite;

			TransformWrite += (TransformsPerGroup * 2 * sizeof(FCompressedBoneTransform));
		}

		const uint32 PartialTransformCount = TotalTransformCount - (FullBlockCount * TransformsPerGroup);
		if (PartialTransformCount > 0)
		{
			BlockHeaders[BlockWrite].BlockLocalIndex = FullBlockCount;
			BlockHeaders[BlockWrite].BlockTransformCount = PartialTransformCount;
			BlockHeaders[BlockWrite].BlockTransformOffset = TransformWrite;
			++BlockWrite;
		}
	}

	FRDGBufferRef BlockHeaderBuffer = CreateStructuredBuffer(
		GraphBuilder,
		TEXT("Skinning.RefPoseHeaders"),
		sizeof(FTransformBlockHeader),
		FMath::RoundUpToPowerOfTwo(FMath::Max(BlockCount, 1u)),
		BlockHeaders,
		sizeof(FTransformBlockHeader) * BlockCount,
		// The buffer data is allocated above on the RDG timeline
		ERDGInitialDataFlags::NoCopy
	);

	FRefPoseTransformProviderCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FRefPoseTransformProviderCS::FParameters>();
	PassParameters->TransformBuffer = GetCompressedBoneTransformUAV(GraphBuilder, Context.TransformBuffer);
	PassParameters->HeaderBuffer = GraphBuilder.CreateSRV(BlockHeaderBuffer);

	auto ComputeShader = GetGlobalShaderMap(GMaxRHIShaderPlatform)->GetShader<FRefPoseTransformProviderCS>();
	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("RefPoseProvider"),
		ComputeShader,
		PassParameters,
		FIntVector(BlockCount, 1, 1)
	);
}

void FSkinningSceneExtension::ProvideMeshObjectTransforms(FSkinningTransformProvider::FProviderContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::ProvideMeshObjectTransforms);
	RDG_EVENT_SCOPE(Context.GraphBuilder, "ProvideMeshObjectTransforms");

	uint32 GlobalTransformCount = 0;

	for (const FSkinningTransformProvider::FProviderIndirection Indirection : Context.Indirections)
	{
		const FSkinningSceneExtensionProxy* Proxy = Context.Proxies[Indirection.Index];
		const uint32 TransformCount = Proxy->GetMaxBoneTransformCount();
		GlobalTransformCount += TransformCount * 2; // Current and Previous
	}

	if (GlobalTransformCount == 0)
	{
		return;
	}

	FRDGBuilder& GraphBuilder = Context.GraphBuilder;
	FRDGAsyncScatterUploadBuffer& TransformUploadBuffer = *GraphBuilder.AllocObject<FRDGAsyncScatterUploadBuffer>();

	Context.ScatterUploadBuilder.AddPass(GraphBuilder, TransformUploadBuffer, Context.TransformBuffer, GlobalTransformCount, sizeof(FCompressedBoneTransform), TEXT("Skinning.AnimTransforms"),
		[Indirections = Context.Indirections, Proxies = Context.Proxies, GlobalTransformCount] (FRDGScatterUploader& ScatterUploader)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::ProvideMeshObjectTransformsTask);

		int64 NumBonesTotal = 0;

		for (const FSkinningTransformProvider::FProviderIndirection Indirection : Indirections)
		{
			const FSkinningSceneExtensionProxy* Proxy = Proxies[Indirection.Index];

			const uint32 MaxTransformCount = Proxy->GetMaxBoneTransformCount();
			const uint32 MaxTotalTransformCount = MaxTransformCount * 2u; // Current and Previous

			const FSkeletalMeshObject* MeshObject = Proxy->GetMeshObject();

			const FSkeletalMeshObject::FBoneTransforms Transforms = MeshObject->GetBoneTransforms();

			const int32 DstCurrentTransformIndex  = Indirection.CurrentTransformOffset  / sizeof(FCompressedBoneTransform);
			const int32 DstPreviousTransformIndex = Indirection.PreviousTransformOffset / sizeof(FCompressedBoneTransform);

			if (!Transforms.CurrentTransforms.IsEmpty())
			{
				const bool bUpdatePreviousTransforms = !Transforms.PreviousTransforms.IsEmpty() && (Transforms.UpdateMode != EPreviousBoneTransformUpdateMode::None || EnumHasAnyFlags(Indirection.DirtyBoneTransforms, EDirtyBoneTransforms::Previous));

				{
					TArrayView<FCompressedBoneTransform> DstCurrentTransforms = ScatterUploader.Add_GetRef<FCompressedBoneTransform>(DstCurrentTransformIndex, MaxTransformCount);
					uint32 DstTransformIndex = 0;

					if (Proxy->GetBoneTransformStorageMode() == EBoneTransformStorageMode::BoneMap)
					{
						for (uint32 SrcTransformIndex : Proxy->GetBoneMap())
						{
							StoreCompressedBoneTransform(&DstCurrentTransforms[DstTransformIndex], Transforms.CurrentTransforms[SrcTransformIndex]);
							DstTransformIndex++;
						}
					}
					else
					{
						for (; DstTransformIndex < MaxTransformCount; ++DstTransformIndex)
						{
							StoreCompressedBoneTransform(&DstCurrentTransforms[DstTransformIndex], Transforms.CurrentTransforms[DstTransformIndex]);
						}
					}

					NumBonesTotal += DstTransformIndex;
				}

				if (bUpdatePreviousTransforms)
				{
					TArrayView<FCompressedBoneTransform> DstPreviousTransforms = ScatterUploader.Add_GetRef<FCompressedBoneTransform>(DstPreviousTransformIndex, MaxTransformCount);
					uint32 DstTransformIndex = 0;

					if (Proxy->GetBoneTransformStorageMode() == EBoneTransformStorageMode::BoneMap)
					{
						for (uint32 SrcTransformIndex : Proxy->GetBoneMap())
						{
							StoreCompressedBoneTransform(&DstPreviousTransforms[DstTransformIndex], Transforms.PreviousTransforms[SrcTransformIndex]);
							DstTransformIndex++;
						}
					}
					else
					{
						for (; DstTransformIndex < MaxTransformCount; ++DstTransformIndex)
						{
							StoreCompressedBoneTransform(&DstPreviousTransforms[DstTransformIndex], Transforms.PreviousTransforms[DstTransformIndex]);
						}
					}

					NumBonesTotal += MaxTransformCount;
				}
			}
			else
			{
				FCompressedBoneTransform* DstCurrentTransforms = (FCompressedBoneTransform*)ScatterUploader.Add_GetRef(DstCurrentTransformIndex, MaxTransformCount);

				// Data is invalid, replace with reference pose
				for (uint32 TransformIndex = 0; TransformIndex < MaxTransformCount; ++TransformIndex)
				{
					SetCompressedBoneTransformIdentity(DstCurrentTransforms[TransformIndex]);
				}

				FCompressedBoneTransform* DstPreviousTransforms = (FCompressedBoneTransform*)ScatterUploader.Add_GetRef(DstPreviousTransformIndex, MaxTransformCount);

				// Data is invalid, replace with reference pose
				for (uint32 TransformIndex = 0; TransformIndex < MaxTransformCount; ++TransformIndex)
				{
					SetCompressedBoneTransformIdentity(DstPreviousTransforms[TransformIndex]);
				}

				NumBonesTotal += MaxTotalTransformCount;
			}
		}

		INC_MEMORY_STAT_BY(STAT_SkinningSceneExtension_BoneTransformUploadSize, NumBonesTotal * sizeof(FCompressedBoneTransform));
	});
}

// TODO: these are prototype macros for how we might expose SceneUB for direct binding. 
//       If this becomes the way we want to expose this, then we should move this to shared headers.
//       There's still some machinery we _could_ add to make it work nicely as an API, e.g., interface to get the associated sub-UB & register a provider (or something).

#define IMPLEMENT_STATIC_UNIFORM_BUFFER_SCENE_UB(StructType, MangledName) \
	IMPLEMENT_STATIC_UNIFORM_BUFFER_SLOT(MangledName)	\
	IMPLEMENT_STATIC_UNIFORM_BUFFER_STRUCT(StructType, #MangledName, MangledName);

/**
 * Implement a Scene UB sub-struct _with_ a global UB definition for binding stand-alone.
 */
#define IMPLEMENT_SCENE_UB_STRUCT_EX(StructType, FieldName, DefaultValueFactoryType) \
	TSceneUniformBufferMemberRegistration<StructType> SceneUB::FieldName { TEXT(#FieldName), DefaultValueFactoryType }; \
	IMPLEMENT_STATIC_UNIFORM_BUFFER_SCENE_UB(StructType, SceneUbEx##FieldName)

IMPLEMENT_SCENE_UB_STRUCT_EX(FSkinningSceneParameters, Skinning, GetDefaultSkinningParameters);

///////////////////////////////////////////////////////////////////////////////////////////////////
// Bone Attachment Resolve

class FResolveAttachmentsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FResolveAttachmentsCS);
	SHADER_USE_PARAMETER_STRUCT(FResolveAttachmentsCS, FGlobalShader);

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return true;
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
		OutEnvironment.SetDefine(TEXT("VF_SUPPORTS_PRIMITIVE_SCENE_DATA"), 1);
	}

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<UE::HLSL::FResolveAttachmentBlockHeader>, AttachmentBlockHeaderBuffer)
		SHADER_PARAMETER_RDG_COMPRESSED_BONE_TRANSFORM_SRV(SkinningTransformBuffer)
		SHADER_PARAMETER_STRUCT_INCLUDE(FGPUSceneWriterParameters, GPUSceneWriterParameters)
		SHADER_PARAMETER(uint32, NumAttachments)
	END_SHADER_PARAMETER_STRUCT()
};
IMPLEMENT_GLOBAL_SHADER(FResolveAttachmentsCS, "/Engine/Private/Skinning/ResolveAttachments.usf", "ResolveAttachmentsCS", SF_Compute);

void FSkinningSceneExtension::ResolveAttachments(FRDGBuilder& GraphBuilder)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::ResolveAttachments);

	RDG_EVENT_SCOPE(GraphBuilder, "ResolveAttachments");

	FGPUSceneWriteDelegateParams Params;
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Params.GPUSceneWriterUB = Scene.GPUScene.GetWriteParameters(GraphBuilder, &Params.GPUWriteParams);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	// Collect all attachments across all child instanced primitives.
	uint32 NumTotalAttachments = 0;

	for (const FHeaderData& Header : HeaderDatas)
	{
		if (Header.bIsInstanced && Header.Proxy)
		{
			const FInstancedSkinningSceneExtensionProxy* ChildProxy = static_cast<const FInstancedSkinningSceneExtensionProxy*>(Header.Proxy);
			if (ChildProxy->HasBoneAttachments())
			{
				for (FBoneAttachmentBinding Binding : ChildProxy->GetBoneAttachmentBindings())
				{
					if (Binding.IsAttached())
					{
						++NumTotalAttachments;
					}
				}
			}
		}
	}

	if (NumTotalAttachments == 0)
	{
		return;
	}

	// Allocate the block header buffer and lock for write.
	FRDGBuffer* AttachmentHeaderBuffer = GraphBuilder.CreateBuffer(
		FRDGBufferDesc::CreateStructuredDesc(sizeof(UE::HLSL::FResolveAttachmentBlockHeader), NumTotalAttachments),
		TEXT("SkinningSceneExtension.AttachmentHeaders"));

	GraphBuilder.ConvertToExternalBuffer(AttachmentHeaderBuffer);

	// Fill the headers asynchronously inside a command list setup task.
	// Lock/Unlock happens on the command list timeline inside the task.
	uint32& NumActualAttachments = *GraphBuilder.AllocPOD<uint32>();
	NumActualAttachments = 0;

	UE::Tasks::FTask FillTask = GraphBuilder.AddCommandListSetupTask(
		[this, AttachmentHeaderBuffer, NumTotalAttachments, &NumActualAttachments](FRHICommandList& RHICmdList)
	{
		auto* RawHeaderData = reinterpret_cast<UE::HLSL::FResolveAttachmentBlockHeader*>(
			RHICmdList.LockBuffer(AttachmentHeaderBuffer->GetRHIUnchecked(), 0,
				NumTotalAttachments * sizeof(UE::HLSL::FResolveAttachmentBlockHeader), RLM_WriteOnly));

		TRACE_CPUPROFILER_EVENT_SCOPE(FSkinningSceneExtension::FillAttachmentHeaders);

		uint32 AttachmentIndex = 0;
		TArray<uint16, SceneRenderingAllocator> ReverseBoneMap;

		// Iterate child proxies that have bone attachment parent sockets.
		for (const FHeaderData& ChildHeader : HeaderDatas)
		{
			if (!ChildHeader.bIsInstanced || !ChildHeader.Proxy)
			{
				continue;
			}

			const FInstancedSkinningSceneExtensionProxy* ChildProxy = static_cast<const FInstancedSkinningSceneExtensionProxy*>(ChildHeader.Proxy);
			if (!ChildProxy->HasBoneAttachments())
			{
				continue;
			}

			const FPrimitiveSceneInfo* ChildSceneInfo = ChildHeader.PrimitiveSceneInfo;
			if (!ChildSceneInfo)
			{
				continue;
			}

			// Pre-resolve each parent socket: find parent header, build reverse bone map, resolve transform bone index.
			struct FResolvedParentSocket
			{
				const FHeaderData* ParentHeader = nullptr;
				const FPrimitiveSceneInfo* ParentSceneInfo = nullptr;
				uint16 TransformBoneIndex = INVALID_BONE_INDEX;
			};
			TArray<FResolvedParentSocket, SceneRenderingAllocator> ResolvedSockets;
			ResolvedSockets.SetNum(ChildProxy->GetBoneAttachmentSockets().Num());

			for (int32 SocketIndex = 0; SocketIndex < ChildProxy->GetBoneAttachmentSockets().Num(); ++SocketIndex)
			{
				const FBoneAttachmentSocket& Socket = ChildProxy->GetBoneAttachmentSockets()[SocketIndex];
				FResolvedParentSocket& Resolved = ResolvedSockets[SocketIndex];

				if (!Socket.ParentComponentId.IsValid())
				{
					continue;
				}

				const FPrimitiveSceneInfo* ParentSceneInfo = Scene.GetPrimitiveSceneInfo(Socket.ParentComponentId);
				if (!ParentSceneInfo)
				{
					continue;
				}

				const int32 ParentScenePrimitiveId = ParentSceneInfo->GetSceneDataId().Index;
				if (!HeaderDatas.IsValidIndex(ParentScenePrimitiveId))
				{
					continue;
				}

				const FHeaderData& ParentHeader = HeaderDatas[ParentScenePrimitiveId];
				Resolved.ParentHeader = &ParentHeader;
				Resolved.ParentSceneInfo = ParentSceneInfo;

				// Build reverse bone map for this parent and resolve the bone index.
				TConstArrayView<uint16> ParentBoneMap = ParentHeader.Proxy ? ParentHeader.Proxy->GetBoneMap() : TConstArrayView<uint16>();
				Resolved.TransformBoneIndex = Socket.BoneIndex;

				if (!ParentBoneMap.IsEmpty() && ParentHeader.Proxy)
				{
					ReverseBoneMap.SetNumUninitialized(ParentHeader.Proxy->GetSkinnedAsset()->GetRefSkeleton().GetNum(), EAllowShrinking::No);
					FMemory::Memset(ReverseBoneMap.GetData(), 0xFF, ReverseBoneMap.Num() * sizeof(uint16));
					for (int32 BoneMapIndex = 0; BoneMapIndex < ParentBoneMap.Num(); ++BoneMapIndex)
					{
						if (ParentBoneMap[BoneMapIndex] < (uint16)ReverseBoneMap.Num())
						{
							ReverseBoneMap[ParentBoneMap[BoneMapIndex]] = (uint16)BoneMapIndex;
						}
					}

					Resolved.TransformBoneIndex = (Socket.BoneIndex < (uint16)ReverseBoneMap.Num())
						? ReverseBoneMap[Socket.BoneIndex]
						: INVALID_BONE_INDEX;
				}
			}

			// Iterate child instances and emit headers for attached ones.
			const int32 NumChildInstances = ChildProxy->GetNumBoneAttachmentBindings();
			const int32 ChildInstanceSceneDataOffset     = ChildSceneInfo->GetInstanceSceneDataOffset();
			const int32 ChildNumInstanceSceneDataEntries = ChildSceneInfo->GetNumInstanceSceneDataEntries();
			const int32 NumChildInstancesToResolve       = FMath::Min(NumChildInstances, ChildNumInstanceSceneDataEntries);

			for (int32 ChildInstanceIndex = 0; ChildInstanceIndex < NumChildInstancesToResolve; ++ChildInstanceIndex)
			{
				const FBoneAttachmentBinding Binding = ChildProxy->GetBoneAttachmentBindings()[ChildInstanceIndex];
				if (!Binding.IsAttached())
				{
					continue;
				}

				const uint8 ParentSocketIndex = Binding.GetSocketIndex();
				const FPrimitiveInstanceId ParentId = Binding.GetParentInstanceId();

				if (!ResolvedSockets.IsValidIndex(ParentSocketIndex) || !ResolvedSockets[ParentSocketIndex].ParentHeader)
				{
					continue;
				}

				const FResolvedParentSocket& Resolved = ResolvedSockets[ParentSocketIndex];
				const FHeaderData& ParentHeader = *Resolved.ParentHeader;
				const FBoneAttachmentSocket& Socket = ChildProxy->GetBoneAttachmentSockets()[ParentSocketIndex];

				// Skip attachments where the bone is not in the parent's skinning buffer (e.g., LOD-culled).
				if (Resolved.TransformBoneIndex == INVALID_BONE_INDEX)
				{
					continue;
				}

				const FInstanceIdIndexMap* ParentIdMap =
					(Resolved.ParentSceneInfo && Resolved.ParentSceneInfo->Proxy)
						? Resolved.ParentSceneInfo->Proxy->GetInstanceIdIndexMap()
						: nullptr;

				if (!ensureMsgf(ParentIdMap, TEXT("Bone-attachment parent exposes no instance id->index map; attachment dropped (GPU-only / unsupported parent instance data?).")))
				{
					continue;
				}

				if (!ParentIdMap->IsValidId(ParentId))
				{
					ensureMsgf(false, TEXT("ISKM bone attachment: a child instance is still attached to a parent instance that was removed. Detach or remove attached children before removing their parent instance."));

					UE::HLSL::FResolveAttachmentBlockHeader& ResetHeader = RawHeaderData[AttachmentIndex++];
					SetMaxTransformCountAndBoneIndex(ResetHeader, 0, 0);
					SetCurrentTransformSlotAndInstanceId(ResetHeader, 0, RESOLVE_ATTACHMENT_INVALID_PARENT_ID);
					ResetHeader.ChildInstanceId  = ChildInstanceSceneDataOffset + ChildInstanceIndex;
					ResetHeader.ChildPrimitiveId = ChildSceneInfo->GetSceneDataId().Index;
					continue;
				}

				const int32 ParentInstanceIndex = ParentIdMap->IdToIndex(ParentId);
				const int32 ParentInstanceOffset = Resolved.ParentSceneInfo->GetInstanceSceneDataOffset();
				const int32 ParentNumInstances   = Resolved.ParentSceneInfo->GetNumInstanceSceneDataEntries();

				if (ParentInstanceIndex < 0 || ParentInstanceIndex >= ParentNumInstances)
				{
					continue;
				}

				const uint32 ParentGpuInstanceId = ParentInstanceOffset + ParentInstanceIndex;
				const uint32 ChildGPUSceneInstanceId = ChildInstanceSceneDataOffset + ChildInstanceIndex;

				UE::HLSL::FResolveAttachmentBlockHeader& BlockHeader = RawHeaderData[AttachmentIndex++];
				BlockHeader.ParentTransformBufferOffset = ParentHeader.TransformBufferOffset;
				SetMaxTransformCountAndBoneIndex(BlockHeader, ParentHeader.MaxTransformCount, Resolved.TransformBoneIndex);
				SetCurrentTransformSlotAndInstanceId(BlockHeader, ParentHeader.CurrentTransformSlot, ParentGpuInstanceId);
				BlockHeader.ChildInstanceId = ChildGPUSceneInstanceId;
				BlockHeader.ChildPrimitiveId = ChildSceneInfo->GetSceneDataId().Index;

				BlockHeader.LocalOffsetTranslation[0] = Socket.Translation.X;
				BlockHeader.LocalOffsetTranslation[1] = Socket.Translation.Y;
				BlockHeader.LocalOffsetTranslation[2] = Socket.Translation.Z;

				BlockHeader.LocalOffsetRotation[0] = Socket.Rotation.X;
				BlockHeader.LocalOffsetRotation[1] = Socket.Rotation.Y;
				BlockHeader.LocalOffsetRotation[2] = Socket.Rotation.Z;
				BlockHeader.LocalOffsetRotation[3] = Socket.Rotation.W;

				FMemory::Memcpy(BlockHeader.BoneRefPoseRow0, Socket.RefPoseMatrix.M[0], sizeof(float) * 4);
				FMemory::Memcpy(BlockHeader.BoneRefPoseRow1, Socket.RefPoseMatrix.M[1], sizeof(float) * 4);
				FMemory::Memcpy(BlockHeader.BoneRefPoseRow2, Socket.RefPoseMatrix.M[2], sizeof(float) * 4);
			}
		}

		NumActualAttachments = AttachmentIndex;

		RHICmdList.UnlockBuffer(AttachmentHeaderBuffer->GetRHIUnchecked());
	});

	FResolveAttachmentsCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FResolveAttachmentsCS::FParameters>();
	PassParameters->AttachmentBlockHeaderBuffer = GraphBuilder.CreateSRV(AttachmentHeaderBuffer);

	// Re-register the persistent transform buffer with this GraphBuilder to get an RDG SRV.
	FRDGBufferRef TransformBuffer = GraphBuilder.RegisterExternalBuffer(Buffers->TransformDataBuffer.GetPooledBuffer());
	PassParameters->SkinningTransformBuffer = GetCompressedBoneTransformSRV(GraphBuilder, TransformBuffer);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	PassParameters->GPUSceneWriterParameters = Params.GPUWriteParams;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	TShaderMapRef<FResolveAttachmentsCS> ComputeShader(GetGlobalShaderMap(GMaxRHIShaderPlatform));

	FComputeShaderUtils::AddPass(
		GraphBuilder,
		RDG_EVENT_NAME("ResolveAttachments(%d)", NumTotalAttachments),
		ComputeShader,
		PassParameters,
		[PassParameters, &NumActualAttachments]() -> FIntVector
		{
			PassParameters->NumAttachments = NumActualAttachments;
			return FIntVector(FMath::DivideAndRoundUp(NumActualAttachments, 64u), 1, 1);
		}
	);
}
