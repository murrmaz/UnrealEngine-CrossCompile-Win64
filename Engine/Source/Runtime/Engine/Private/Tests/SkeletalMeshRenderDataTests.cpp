// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Async/ParallelFor.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "GPUSkinCache.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Serialization/ArchiveSavePackageDataBuffer.h"
#include "SkinnedAssetCompiler.h"

extern int32 GStripSkeletalMeshLodsDuringCooking;
#endif

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRenderDataStaticRayTracingRefsThreadSafeTest,
	"System.Engine.SkinnedMesh.RenderData.StaticRayTracingRefsThreadSafe",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshRenderDataStaticRayTracingRefsThreadSafeTest::RunTest(const FString& Parameters)
{
#if RHI_RAYTRACING
	USkeletalMesh* SkeletalMesh = IsRayTracingEnabled() ? LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube")) : nullptr;
	FSkeletalMeshRenderData* RenderData = SkeletalMesh ? SkeletalMesh->GetResourceForRendering() : nullptr;
	if (!RenderData || RenderData->LODRenderData.IsEmpty())
	{
		AddInfo(TEXT("Skipped: needs ray tracing and the engine skeletal cube's render data."));
		return true;
	}

	// Render states of components sharing a mesh are created and destroyed in parallel. The held reference keeps the parallel ones from releasing the geometry.
	const int32 LODIndex = 0;
	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];
	RenderData->InitStaticRayTracingGeometry(LODIndex);
	FlushRenderingCommands();

	// Other reference pose users of the shared engine mesh hold references too.
	const int32 BaselineRefs = LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread;
	TestTrue(TEXT("The held reference counts"), BaselineRefs >= 1);

	const int32 NumTasks = 8;
	const int32 NumIterations = 2000;
	ParallelFor(NumTasks, [RenderData, LODIndex, NumIterations](int32)
	{
		for (int32 Iteration = 0; Iteration < NumIterations; ++Iteration)
		{
			RenderData->InitStaticRayTracingGeometry(LODIndex);
			RenderData->ReleaseStaticRayTracingGeometry(LODIndex);
		}
	});

	FlushRenderingCommands();
	TestEqual(TEXT("Parallel references lose no update"), LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread, BaselineRefs);
	TestTrue(TEXT("The held reference keeps the geometry initialized"), LODData.StaticRayTracingGeometry.IsInitialized());

	RenderData->ReleaseStaticRayTracingGeometry(LODIndex);
	FlushRenderingCommands();
#else
	AddInfo(TEXT("Skipped: needs ray tracing."));
#endif

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRenderDataStaticRayTracingRefsReorderedListsTest,
	"System.Engine.SkinnedMesh.RenderData.StaticRayTracingRefsReorderedLists",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshRenderDataStaticRayTracingRefsReorderedListsTest::RunTest(const FString& Parameters)
{
#if RHI_RAYTRACING
	USkeletalMesh* SkeletalMesh = IsRayTracingEnabled() ? LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube")) : nullptr;
	FSkeletalMeshRenderData* RenderData = SkeletalMesh ? SkeletalMesh->GetResourceForRendering() : nullptr;
	if (!RenderData || RenderData->LODRenderData.IsEmpty())
	{
		AddInfo(TEXT("Skipped: needs ray tracing and the engine skeletal cube's render data."));
		return true;
	}

	const int32 LODIndex = 0;
	FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];
	RenderData->InitStaticRayTracingGeometry(LODIndex);
	FlushRenderingCommands();
	ON_SCOPE_EXIT
	{
		RenderData->ReleaseStaticRayTracingGeometry(LODIndex);
		FlushRenderingCommands();
	};

	if (LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread != 1)
	{
		AddInfo(TEXT("Skipped: other users of the engine skeletal cube hold static ray tracing references, so the count can't cross zero."));
		return true;
	}

	// Parallel end of frame updates record into one list per task, and the lists are submitted in task order, not reference order.
	FRenderCommandList* InitCommandList = FRenderCommandList::Create();
	FRenderCommandList* ReleaseCommandList = FRenderCommandList::Create();
	{
		FRenderCommandList::FRecordScope RecordScope(ReleaseCommandList, FRenderCommandList::EStopRecordingAction::Close);
		RenderData->ReleaseStaticRayTracingGeometry(LODIndex);
	}
	{
		FRenderCommandList::FRecordScope RecordScope(InitCommandList, FRenderCommandList::EStopRecordingAction::Close);
		RenderData->InitStaticRayTracingGeometry(LODIndex);
	}

	FRenderCommandDispatcher::Submit(InitCommandList);
	FRenderCommandDispatcher::Submit(ReleaseCommandList);
	FlushRenderingCommands();

	TestTrue(TEXT("The geometry referenced again stays initialized when its release runs last"), LODData.StaticRayTracingGeometry.IsInitialized());
	// The count only changes in render commands captured by reference, which static analysis can't follow past the guard above.
	TestEqual(TEXT("Streaming still sees the geometry as referenced"), LODData.NumReferencingStaticSkeletalMeshObjects_RenderThread, 1); //-V547
#else
	AddInfo(TEXT("Skipped: needs ray tracing."));
#endif

	return true;
}

#if WITH_EDITOR
namespace UE::SkeletalMeshRenderDataTests
{

static USkeletalMesh* MakeOwner(int32 NumLODs)
{
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		Mesh->AddLODInfo();
	}
	return Mesh;
}

/** Adds a LOD with one section, a single triangle. */
static void AddTriangleLOD(FSkeletalMeshRenderData& RenderData)
{
	const bool bNeedsCPUAccess = true;
	FSkeletalMeshLODRenderData* LOD = new FSkeletalMeshLODRenderData();
	RenderData.LODRenderData.Add(LOD);
	LOD->StaticVertexBuffers.PositionVertexBuffer.Init(TArray<FVector3f>{ FVector3f::ZeroVector, FVector3f::XAxisVector, FVector3f::YAxisVector }, bNeedsCPUAccess);
	LOD->StaticVertexBuffers.StaticMeshVertexBuffer.Init(3, 1, bNeedsCPUAccess);
	LOD->SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
	LOD->SkinWeightVertexBuffer.SetMaxBoneInfluences(1);

	TArray<FSkinWeightInfo> Weights;
	Weights.AddZeroed(3);
	for (FSkinWeightInfo& Weight : Weights)
	{
		Weight.InfluenceWeights[0] = MAX_uint16;
	}
	LOD->SkinWeightVertexBuffer = Weights;
	LOD->MultiSizeIndexContainer.RebuildIndexBuffer(sizeof(uint16), { 0, 1, 2 });

	FSkelMeshRenderSection& Section = LOD->RenderSections.AddDefaulted_GetRef();
	Section.NumTriangles = 1;
	Section.NumVertices = 3;
	Section.MaxBoneInfluences = 1;
	Section.BoneMap = FSkelMeshBoneMap(TArray<FBoneIndexType>{ 0 });
	LOD->RequiredBones = { 0 };
	LOD->ActiveBoneIndices = { 0 };
}

} // namespace UE::SkeletalMeshRenderDataTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRenderDataSerializeInputsTest,
	"System.Engine.SkinnedMesh.RenderData.SerializeInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshRenderDataSerializeInputsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshRenderDataTests;

	const bool bIsPersistent = true;
	USkeletalMesh* Owner = MakeOwner(3);

	FSkeletalMeshRenderData Source;
	AddTriangleLOD(Source);
	AddTriangleLOD(Source);
	AddTriangleLOD(Source);

	TArray<int32> LODsWithParams;
	TArray<int32> LODsWithLoadedProfiles;
	auto OnProfilesLoaded = [&LODsWithLoadedProfiles](int32 LODIndex, FSkinWeightProfilesData&)
	{
		LODsWithLoadedProfiles.Add(LODIndex);
	};

	// Saving takes its decisions from the inputs: LOD 0 is cooked out and only LOD 2 is inlined, whatever the owner's settings are.
	TArray<uint8> Bytes;
	{
		FMemoryWriter Writer(Bytes, bIsPersistent);
		Source.Serialize(Writer, Owner, FSkeletalMeshRenderDataSerializeParams(),
			[&LODsWithParams](int32 LODIndex)
			{
				LODsWithParams.Add(LODIndex);
				FSkeletalMeshLODSerializeParams Params;
				Params.bIsLODCookedOut = LODIndex == 0;
				Params.bInlined = LODIndex == 2;
				return Params;
			},
			OnProfilesLoaded);
	}
	TestEqual(TEXT("Saving asks for the inputs of each LOD once, in order"), LODsWithParams, TArray<int32>{ 0, 1, 2 });
	TestTrue(TEXT("Saving doesn't report loaded skin weight profiles"), LODsWithLoadedProfiles.IsEmpty());

	// Loading takes them from the archive, so other inputs must not win.
	FSkeletalMeshRenderData Loaded;
	{
		FSkeletalMeshRenderDataSerializeParams LoadParams;
		LoadParams.bSupportRayTracing = false;
		FMemoryReader Reader(Bytes, bIsPersistent);
		Loaded.Serialize(Reader, Owner, LoadParams,
			[](int32 LODIndex)
			{
				FSkeletalMeshLODSerializeParams Params;
				Params.bIsLODCookedOut = LODIndex == 1;
				Params.bInlined = true;
				Params.bNeedsCPUAccess = true;
				return Params;
			},
			OnProfilesLoaded);
		TestFalse(TEXT("Loading has no error"), Reader.IsError());
		TestEqual(TEXT("Loading reads all data"), Reader.Tell(), static_cast<int64>(Bytes.Num()));
	}
	if (TestEqual(TEXT("Loaded LOD count"), Loaded.LODRenderData.Num(), 3))
	{
		TestTrue(TEXT("The cooked out LOD has no sections"), Loaded.LODRenderData[0].RenderSections.IsEmpty());
		TestEqual(TEXT("The next LOD has its section"), Loaded.LODRenderData[1].RenderSections.Num(), 1);
		TestFalse(TEXT("The LOD that wasn't saved inline isn't inlined"), Loaded.LODRenderData[1].bStreamedDataInlined != 0);
		TestTrue(TEXT("The LOD that was saved inline is inlined"), Loaded.LODRenderData[2].bStreamedDataInlined != 0);
		TestEqual(TEXT("The last LOD has its vertices"), Loaded.LODRenderData[2].GetNumVertices(), 3u);
	}
	TestEqual(TEXT("One LOD is inlined"), static_cast<int32>(Loaded.NumInlinedLODs), 1);
	TestFalse(TEXT("Ray tracing support is an input"), Loaded.bSupportRayTracing);
	TestTrue(TEXT("Loading reports the skin weight profiles of a LOD with data"), LODsWithLoadedProfiles.Contains(2));
	TestFalse(TEXT("Loading reports none for the LOD that is cooked out"), LODsWithLoadedProfiles.Contains(0));

#if PLATFORM_DESKTOP
	// The min LOD of mobile leads the cooked data. Without LODs there is no bulk data, which needs a package to be saved to.
	for (const bool bSerializeMobileMinLOD : { false, true })
	{
		FSkeletalMeshRenderDataSerializeParams Params;
		Params.bSerializeMobileMinLOD = bSerializeMobileMinLOD;
		Params.MobileMinLODBias = 2;

		TArray<uint8> CookedBytes;
		FMemoryWriter Writer(CookedBytes, bIsPersistent);
		Writer.SetFilterEditorOnly(true);
		FSkeletalMeshRenderData NoLODs;
		NoLODs.Serialize(Writer, Owner, Params, [](int32) { return FSkeletalMeshLODSerializeParams(); }, OnProfilesLoaded);

		int32 FirstValue = INDEX_NONE;
		FMemoryReader Reader(CookedBytes, bIsPersistent);
		Reader << FirstValue;
		const int32 NumLODs = 0;
		TestEqual(TEXT("The mobile min LOD is saved only when the inputs say so"), FirstValue, bSerializeMobileMinLOD ? Params.MobileMinLODBias : NumLODs);
	}
#endif

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRenderDataOwnerInputsTest,
	"System.Engine.SkinnedMesh.RenderData.OwnerInputs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshRenderDataOwnerInputsTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshRenderDataTests;

	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("Windows"));
	if (!TargetPlatform)
	{
		AddInfo(TEXT("Skipped: needs the Windows target platform."));
		return true;
	}

	const bool bIsPersistent = true;
	const bool bNeedsCPUAccess = true;
	TArray<uint8> Bytes;
	FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
	FMemoryWriter CookWriter(Bytes, bIsPersistent);
	CookWriter.SetSavePackageData(&SavePackageData);
	CookWriter.SetFilterEditorOnly(true);

	USkeletalMesh* Owner = MakeOwner(3);
	Owner->SetMinLodIdx(1);
	Owner->SetOverrideLODStreamingSettings(true);
	Owner->SetSupportLODStreaming(FPerPlatformBool(false));
	Owner->SetMaxNumStreamedLODs(FPerPlatformInt(1));
	Owner->SetMaxNumOptionalLODs(FPerPlatformInt(1));
	Owner->GetLODInfo(1)->MorphTargetPositionErrorTolerance = 5.0f;

	auto GetParams = [&](const FArchive& Ar, int32 LODIndex)
	{
		return UE::SkeletalMeshRenderData::GetLODSerializeParams(Ar, *Owner, LODIndex, bNeedsCPUAccess);
	};

	// The console variable is part of the derived data key, which meshes that still compile in the background may be reading.
	FSkinnedAssetCompilingManager::Get().FinishAllCompilation();

	// Without streaming, the LOD below the min LOD is cooked out, and its data is stripped only when the console variable is set.
	for (const int32 bStrip : { 0, 1 })
	{
		TGuardValue<int32> StripGuard(GStripSkeletalMeshLodsDuringCooking, bStrip);
		const FSkeletalMeshLODSerializeParams BelowMinLOD = GetParams(CookWriter, 0);
		const FSkeletalMeshLODSerializeParams MinLOD = GetParams(CookWriter, 1);
		TestTrue(TEXT("The LOD below the min LOD is cooked out"), BelowMinLOD.bIsLODCookedOut);
		TestFalse(TEXT("The min LOD isn't cooked out"), MinLOD.bIsLODCookedOut);
		TestTrue(TEXT("The min LOD is inlined"), MinLOD.bInlined);
		TestEqual(TEXT("The LOD below the min LOD is stripped if asked for"), BelowMinLOD.ClassDataStripFlags != 0, bStrip != 0);
		TestEqual(TEXT("The min LOD is never stripped"), static_cast<int32>(MinLOD.ClassDataStripFlags), 0);
	}

	// Values that are copied from the owner and its LOD.
	const FSkeletalMeshLODSerializeParams CookParams = GetParams(CookWriter, 1);
	TestEqual(TEXT("The owner's name"), CookParams.OwnerName, Owner->GetFName());
	TestEqual(TEXT("The LOD's morph target tolerance"), CookParams.MorphTargetPositionErrorTolerance, 5.0f);
	TestTrue(TEXT("The CPU access is passed on"), CookParams.bNeedsCPUAccess);
	TestFalse(TEXT("No morph targets are saved for a mesh without any"), CookParams.bSaveMorphTargets);

	// What the shaders need depends on the shader formats that the project targets.
	bool bAnyDeformers = false;
	bool bAnyRecomputeTangents = false;
	TArray<FName> ShaderFormats;
	TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);
	for (FName ShaderFormat : ShaderFormats)
	{
		const EShaderPlatform ShaderPlatform = ShaderFormatToLegacyShaderPlatform(ShaderFormat);
		bAnyDeformers |= AreMeshDeformersAvailable(ShaderPlatform);
		bAnyRecomputeTangents |= IsGPUSkinCacheAvailable(ShaderPlatform) || UE::SkinningCache::IsRecomputeTangentsAvailable(ShaderPlatform);
	}
	TestEqual(TEXT("Half edges are cooked if a target has mesh deformers"), CookParams.bCookHalfEdgeBuffer, bAnyDeformers);
	TestEqual(TEXT("Duplicated vertices are cooked if a target can recompute tangents"), CookParams.Sections.bCookDuplicatedVertices, bAnyRecomputeTangents);

	// With streaming, the LOD below the min LOD is an optional one instead.
	Owner->SetSupportLODStreaming(FPerPlatformBool(true));
	if (Owner->GetEnableLODStreaming(TargetPlatform))
	{
		const FSkeletalMeshLODSerializeParams OptionalLOD = GetParams(CookWriter, 0);
		TestFalse(TEXT("An optional LOD isn't cooked out"), OptionalLOD.bIsLODCookedOut);
		TestFalse(TEXT("An optional LOD isn't inlined"), OptionalLOD.bInlined);
		TestTrue(TEXT("An optional LOD is below the min LOD"), OptionalLOD.bCookBelowMinLOD);
		TestEqual(TEXT("The first optional LOD"), OptionalLOD.OptionalLODIdx, 1);
		TestEqual(TEXT("The allowed optional LODs"), OptionalLOD.MaxNumOptionalLODs, Owner->GetMaxNumOptionalLODs(TargetPlatform));
		TestTrue(TEXT("The min LOD is inlined"), GetParams(CookWriter, 1).bInlined);
	}
	else
	{
		AddInfo(TEXT("Skipped the streamed LODs: mesh streaming is off."));
	}

	// Derived data has every LOD, whatever the min LOD is, and is the same for all targets.
	TArray<uint8> DerivedDataBytes;
	FMemoryWriter DerivedDataWriter(DerivedDataBytes, bIsPersistent);
	const FSkeletalMeshLODSerializeParams DerivedDataParams = GetParams(DerivedDataWriter, 0);
	TestFalse(TEXT("Derived data has the LOD below the min LOD"), DerivedDataParams.bIsLODCookedOut);
	TestFalse(TEXT("Derived data doesn't know which half edges a target needs"), DerivedDataParams.bCookHalfEdgeBuffer);
	TestFalse(TEXT("Derived data doesn't decide on duplicated vertices"), DerivedDataParams.Sections.bCookDuplicatedVertices);

	// A load reads the decisions from the archive.
	FMemoryReader Reader(Bytes, bIsPersistent);
	TestFalse(TEXT("A load decides nothing"), GetParams(Reader, 0).bIsLODCookedOut);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRenderDataInitAndReleaseTest,
	"System.Engine.SkinnedMesh.RenderData.InitAndRelease",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshRenderDataInitAndReleaseTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshRenderDataTests;

	USkeletalMesh* Owner = MakeOwner(1);
	FSkeletalMeshRenderData RenderData;
	AddTriangleLOD(RenderData);
	RenderData.LODRenderData[0].bStreamedDataInlined = true;

	const bool bNeedsVertexColors = false;
	const FRenderResource& Positions = RenderData.LODRenderData[0].StaticVertexBuffers.PositionVertexBuffer;

	// Twice, as an asset that is rebuilt inits the same render data again. A second call in a row must do nothing.
	for (int32 Iteration = 0; Iteration < 2; ++Iteration)
	{
		UE::SkeletalMeshRenderData::InitResources(RenderData, bNeedsVertexColors, *Owner);
		UE::SkeletalMeshRenderData::InitResources(RenderData, bNeedsVertexColors, *Owner);
		FlushRenderingCommands();
		TestTrue(TEXT("The render data is initialized"), RenderData.IsInitialized());
		TestTrue(TEXT("Streaming can start"), RenderData.bReadyForStreaming);
		TestTrue(TEXT("The vertex buffer is initialized"), Positions.IsInitialized());

		UE::SkeletalMeshRenderData::ReleaseResources(RenderData);
		UE::SkeletalMeshRenderData::ReleaseResources(RenderData);
		FlushRenderingCommands();
		TestFalse(TEXT("The render data is released"), RenderData.IsInitialized());
		TestFalse(TEXT("The vertex buffer is released"), Positions.IsInitialized());
	}

	return true;
}
#endif // WITH_EDITOR

#endif
