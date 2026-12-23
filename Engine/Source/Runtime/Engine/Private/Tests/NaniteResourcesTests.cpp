// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Containers/SharedString.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataCacheRecord.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataValue.h"
#include "Engine/RendererSettings.h"
#include "Engine/StaticMesh.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/ScopeExit.h"
#include "Nanite/NaniteMeshDataSection.h"
#include "Nanite/NaniteMeshDataStats.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/NaniteStreamingManager.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"
#include "Serialization/ArchiveSavePackageDataBuffer.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

namespace UE::Private::NaniteResourcesTest
{

constexpr int32 NumStreamablePageBytes = 4096;

uint8 StreamablePageByte(int32 Index)
{
	return uint8((Index * 31 + 7) & 0xFF);
}

/** Resources with one root page and two streaming pages, every serialized field set to a distinct value. Not real Nanite data. */
void FillTestResources(Nanite::FResources& Resources)
{
	Resources.RootData.SetNum(64);
	for (int32 Index = 0; Index < Resources.RootData.Num(); ++Index)
	{
		Resources.RootData[Index] = uint8(Index + 1);
	}

	Resources.StreamablePages.Lock(LOCK_READ_WRITE);
	uint8* Pages = (uint8*)Resources.StreamablePages.Realloc(NumStreamablePageBytes);
	for (int32 Index = 0; Index < NumStreamablePageBytes; ++Index)
	{
		Pages[Index] = StreamablePageByte(Index);
	}
	Resources.StreamablePages.Unlock();

	Resources.HierarchyNodes.SetNumZeroed(1);
	Nanite::FPackedHierarchyNode& Node = Resources.HierarchyNodes[0];
	for (uint32 Child = 0; Child < NANITE_MAX_BVH_NODE_FANOUT; ++Child)
	{
		Node.LODBounds[Child] = FVector4f(float(Child), 1.0f, 2.0f, 3.0f);
		Node.Misc0[Child].BoxBoundsCenter = FVector3f(4.0f, float(Child), 5.0f);
		Node.Misc0[Child].MinLODError_MaxParentLODError = 100 + Child;
		Node.Misc1[Child].BoxBoundsExtent = FVector3f(6.0f, 7.0f, float(Child));
		Node.Misc1[Child].ChildStartReference = 200 + Child;
		Node.Misc2[Child].ResourcePageRangeKey = 300 + Child;
		Node.Misc2[Child].GroupPartSize_AssemblyPartIndex = 400 + Child;
		Node.Misc2[Child].NumBones_BoneIndicesOffset = 500 + Child;
	}

	Resources.HierarchyRootOffsets = { 0u };
	Resources.PageStreamingStates.SetNumZeroed(3);
	for (int32 Page = 0; Page < Resources.PageStreamingStates.Num(); ++Page)
	{
		Nanite::FPageStreamingState& State = Resources.PageStreamingStates[Page];
		State.BulkOffset = Page == 0 ? 0u : uint32((Page - 1) * (NumStreamablePageBytes / 2));
		State.BulkSize = Page == 0 ? 0u : uint32(NumStreamablePageBytes / 2);
		State.PageSize = 1000u + Page;
		State.DependenciesStart = uint32(Page);
		State.DependenciesNum = uint16(Page == 0 ? 0 : 1);
		State.MaxHierarchyDepth = uint8(Page + 1);
		State.Flags = uint8(Page);
	}
	Resources.PageDependencies = { 0, 1 };
	Resources.BoneIndices = { 11u, 12u };
	Resources.PageRangeLookup = { Nanite::FPageRangeKey(1, 2, false, true) };
	Resources.MeshBounds = FBoxSphereBounds3f(FVector3f(1.0f, 2.0f, 3.0f), FVector3f(4.0f, 5.0f, 6.0f), 7.0f);
	Resources.NumRootPages = 1;
	Resources.PositionPrecision = 4;
	Resources.NormalPrecision = 8;
	Resources.NumInputTriangles = 12;
	Resources.NumInputVertices = 8;
	Resources.NumClusters = 3;
	Resources.VoxelMaterialsMask = 0x5;
	Resources.NumInputCurves = 0;
}

TArray<uint8> SaveResources(Nanite::FResources& Resources, bool bCooked, bool bCookStreamablePagesAsOptional)
{
	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
	Resources.Serialize(Writer, nullptr, bCooked, bCookStreamablePagesAsOptional);
	return Bytes;
}

void LoadResources(const TArray<uint8>& Bytes, Nanite::FResources& Resources)
{
	FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
	Resources.Serialize(Reader, nullptr, /*bCooked=*/ false, /*bCookStreamablePagesAsOptional=*/ false);
}

bool StreamablePagesMatch(const Nanite::FResources& Resources)
{
	if (Resources.StreamablePages.GetBulkDataSize() != NumStreamablePageBytes)
	{
		return false;
	}
	const uint8* Pages = (const uint8*)Resources.StreamablePages.LockReadOnly();
	bool bMatch = true;
	for (int32 Index = 0; Index < NumStreamablePageBytes && bMatch; ++Index)
	{
		bMatch = Pages[Index] == StreamablePageByte(Index);
	}
	Resources.StreamablePages.Unlock();
	return bMatch;
}

UE::DerivedData::FCacheKey MakeTestCacheKey()
{
	const FGuid Guid = FGuid::NewGuid();
	return UE::DerivedData::FCacheKey{ UE::DerivedData::FCacheBucket(ANSITEXTVIEW("NaniteResourcesTest")), FIoHash::HashBuffer(&Guid, sizeof(Guid)) };
}

/** What the streaming manager held for a resource, read on the render thread. */
struct FEditorInfoSnapshot
{
	bool bFound = false;
	FString Name;
	UE::DerivedData::FCacheKey Key;
	FIoHash RawHash;
};

/** Reads the editor info the streaming manager holds for RuntimeResourceID, after the render commands queued so far. */
FEditorInfoSnapshot ReadEditorInfo(uint32 RuntimeResourceID)
{
	FEditorInfoSnapshot Snapshot;
	ENQUEUE_RENDER_COMMAND(ReadNaniteResourceEditorInfo)(
		[&Snapshot, RuntimeResourceID](FRHICommandListImmediate&)
		{
			Nanite::FResources Probe;
			Probe.RuntimeResourceID = RuntimeResourceID;
			if (const Nanite::FResourceEditorInfo* Info = Nanite::GStreamingManager.FindResourceEditorInfo(Probe))
			{
				Snapshot.bFound = true;
				Snapshot.Name = Info->Name;
				Snapshot.Key = *Info->DDCKey.AsCacheKey();
				Snapshot.RawHash = Info->DDCRawHash;
			}
		});
	FlushRenderingCommands();
	return Snapshot;
}

/** Removes resources a test registered, so a test that returns early leaves no pointer to its stack in the streaming manager. */
void ReleaseIfRegistered(Nanite::FResources& Resources)
{
	if (Resources.RuntimeResourceID != INDEX_NONE && Nanite::ReleaseResources(Resources))
	{
		FlushRenderingCommands();
	}
}

/** Polls RebuildBulkDataFromCacheAsync until it completes or times out. Returns whether it completed. */
bool RebuildAndWait(FStaticMeshNaniteEditorData& EditorData, Nanite::FResources& Resources, const UObject* Owner, bool& bFailed)
{
	const double EndTime = FPlatformTime::Seconds() + 30.0;
	while (!EditorData.RebuildBulkDataFromCacheAsync(Resources, Owner, bFailed))
	{
		if (FPlatformTime::Seconds() > EndTime)
		{
			return false;
		}
		FPlatformProcess::Sleep(0.001f);
	}
	return true;
}

} // namespace UE::Private::NaniteResourcesTest

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNaniteResourcesSerializeTest,
	"System.Engine.Nanite.Resources.Serialize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNaniteResourcesSerializeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::NaniteResourcesTest;

	// Editor round trip: every field comes back, and saving the loaded resources gives the same bytes.
	{
		Nanite::FResources Source;
		FillTestResources(Source);
		const TArray<uint8> Bytes = SaveResources(Source, /*bCooked=*/ false, /*bCookStreamablePagesAsOptional=*/ false);

		Nanite::FResources Loaded;
		LoadResources(Bytes, Loaded);
		UTEST_EQUAL(TEXT("Root data"), Loaded.RootData, Source.RootData);
		UTEST_TRUE(TEXT("Streamable pages"), StreamablePagesMatch(Loaded));
		UTEST_EQUAL(TEXT("Hierarchy node count"), Loaded.HierarchyNodes.Num(), 1);
		UTEST_EQUAL(TEXT("Hierarchy node bytes"), FMemory::Memcmp(Loaded.HierarchyNodes.GetData(), Source.HierarchyNodes.GetData(), sizeof(Nanite::FPackedHierarchyNode)), 0);
		UTEST_EQUAL(TEXT("Page streaming state count"), Loaded.PageStreamingStates.Num(), 3);
		UTEST_EQUAL(TEXT("Page streaming state bytes"), FMemory::Memcmp(Loaded.PageStreamingStates.GetData(), Source.PageStreamingStates.GetData(), 3 * sizeof(Nanite::FPageStreamingState)), 0);
		UTEST_EQUAL(TEXT("Page dependencies"), Loaded.PageDependencies, Source.PageDependencies);
		UTEST_EQUAL(TEXT("Bone indices"), Loaded.BoneIndices, Source.BoneIndices);
		UTEST_EQUAL(TEXT("Page range lookup count"), Loaded.PageRangeLookup.Num(), Source.PageRangeLookup.Num());
		UTEST_EQUAL(TEXT("Page range lookup"), Loaded.PageRangeLookup[0].Value, Source.PageRangeLookup[0].Value);
		UTEST_TRUE(TEXT("Mesh bounds"), Loaded.MeshBounds.Origin == Source.MeshBounds.Origin && Loaded.MeshBounds.BoxExtent == Source.MeshBounds.BoxExtent && Loaded.MeshBounds.SphereRadius == Source.MeshBounds.SphereRadius);
		UTEST_EQUAL(TEXT("Root page count"), Loaded.NumRootPages, 1u);
		UTEST_EQUAL(TEXT("Position precision"), Loaded.PositionPrecision, 4);
		UTEST_EQUAL(TEXT("Cluster count"), Loaded.NumClusters, 3u);
		UTEST_EQUAL(TEXT("Voxel materials mask"), Loaded.VoxelMaterialsMask, uint64(0x5));
		UTEST_EQUAL(TEXT("Saving the loaded resources gives the same bytes"), SaveResources(Loaded, false, false), Bytes);
	}

	// Pages kept in the derived data cache: an editor save keeps the flag and writes no streamable pages.
	{
		Nanite::FResources Source;
		FillTestResources(Source);
		Source.ResourceFlags |= NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC;
		const TArray<uint8> Bytes = SaveResources(Source, /*bCooked=*/ false, false);

		Nanite::FResources Loaded;
		LoadResources(Bytes, Loaded);
		UTEST_TRUE(TEXT("The cache flag is kept in editor data"), (Loaded.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC) != 0u);
		UTEST_EQUAL(TEXT("No streamable pages are written for pages kept in the cache"), Loaded.StreamablePages.GetBulkDataSize(), int64(0));
		UTEST_EQUAL(TEXT("Root data is still written"), Loaded.RootData, Source.RootData);
	}

	// Cooked save: the cache flag is dropped and the pages are written inline.
	{
		Nanite::FResources Source;
		FillTestResources(Source);
		Source.ResourceFlags |= NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC;
		const TArray<uint8> Bytes = SaveResources(Source, /*bCooked=*/ true, /*bCookStreamablePagesAsOptional=*/ false);
		UTEST_TRUE(TEXT("Saving cooked data leaves the flag of the resources alone"), (Source.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC) != 0u);

		Nanite::FResources Loaded;
		LoadResources(Bytes, Loaded);
		UTEST_EQUAL(TEXT("Cooked data has no cache flag"), Loaded.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC, 0u);
		UTEST_TRUE(TEXT("Cooked data has the streamable pages"), StreamablePagesMatch(Loaded));
	}

	// The optional payload follows the bCookStreamablePagesAsOptional argument and is only set while saving.
	{
		Nanite::FResources Source;
		FillTestResources(Source);
		const uint32 FlagsBefore = Source.StreamablePages.GetBulkDataFlags();
		const TArray<uint8> RequiredBytes = SaveResources(Source, /*bCooked=*/ true, /*bCookStreamablePagesAsOptional=*/ false);
		const TArray<uint8> OptionalBytes = SaveResources(Source, /*bCooked=*/ true, /*bCookStreamablePagesAsOptional=*/ true);
		UTEST_EQUAL(TEXT("Bulk data flags are restored after an optional save"), Source.StreamablePages.GetBulkDataFlags(), FlagsBefore);
		UTEST_NOT_EQUAL(TEXT("An optional save writes other bulk data flags"), OptionalBytes, RequiredBytes);
		UTEST_EQUAL(TEXT("The argument is ignored for editor saves"), SaveResources(Source, /*bCooked=*/ false, true), SaveResources(Source, false, false));
	}

	// The Engine entry point serializes the same bytes as the resources (a memory archive has no cooking target).
	{
		Nanite::FResources Source;
		FillTestResources(Source);
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		Nanite::SerializeResources(Writer, Source, nullptr, /*bCooked=*/ false);
		UTEST_EQUAL(TEXT("SerializeResources writes the same bytes"), Bytes, SaveResources(Source, false, false));

		Nanite::FResources Loaded;
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		Nanite::SerializeResources(Reader, Loaded, nullptr, /*bCooked=*/ false);
		UTEST_TRUE(TEXT("SerializeResources loads the pages"), StreamablePagesMatch(Loaded));
	}

	// A cooked save through SerializeResources reads the renderer setting for the cooking target to choose the optional payload.
	{
		const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		UTEST_NOT_NULL(TEXT("Running target platform"), TargetPlatform);
		URendererSettings* RendererSettings = GetMutableDefault<URendererSettings>();
		const FPerPlatformBool SavedSetting = RendererSettings->bNaniteStreamableBulkDataOptional;
		ON_SCOPE_EXIT { RendererSettings->bNaniteStreamableBulkDataOptional = SavedSetting; };

		Nanite::FResources Source;
		FillTestResources(Source);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		auto SaveCooked = [&Source, &SavePackageData, RendererSettings](bool bOptionalSetting)
		{
			RendererSettings->bNaniteStreamableBulkDataOptional = FPerPlatformBool(bOptionalSetting);
			TArray<uint8> Bytes;
			FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
			Writer.SetSavePackageData(&SavePackageData);
			Nanite::SerializeResources(Writer, Source, nullptr, /*bCooked=*/ true);
			return Bytes;
		};
		const TArray<uint8> RequiredBytes = SaveCooked(false);
		const TArray<uint8> OptionalBytes = SaveCooked(true);
		UTEST_NOT_EQUAL(TEXT("The optional-pages setting of the cooking target changes the cooked bytes"), OptionalBytes, RequiredBytes);
		UTEST_EQUAL(TEXT("A cooked save with the setting off is repeatable"), SaveCooked(false), RequiredBytes);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNaniteResourcesStreamingManagerEditorInfoTest,
	"System.Engine.Nanite.Resources.StreamingManagerEditorInfo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNaniteResourcesStreamingManagerEditorInfoTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::NaniteResourcesTest;

	if (!FApp::CanEverRender() || !DoesPlatformSupportNanite(GMaxRHIShaderPlatform))
	{
		AddInfo(TEXT("Skipped: needs a renderer that supports Nanite."));
		return true;
	}

	UStaticMesh* Owner = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	const UE::DerivedData::FCacheKey Key = MakeTestCacheKey();
	const FIoHash RawHash = FIoHash::HashBuffer(TEXT("NaniteResourcesTest"), 8);

	// The render commands below run back to back: no frame is rendered between adding and removing the
	// resources, so the streaming manager never reads the test resources, which are not real Nanite data.

	// The running render data of a mesh passes the cache state of the Nanite editor data in its build data to the streaming manager.
	{
		Owner->SetRenderData(MakeUnique<FStaticMeshRenderData>());
		FStaticMeshRenderData& RenderData = *Owner->GetRenderData();
		FStaticMeshNaniteData& NaniteData = *RenderData.NaniteData;
		const FStaticMeshRenderDataBuildData* BuildData = Owner->GetPartial<FStaticMeshBuildEvents>().FindBuildData(RenderData);
		UTEST_NOT_NULL(TEXT("The running render data has build data"), BuildData);
		// Set what caching the render data through the derived data cache would write into its build data.
		FStaticMeshRenderDataBuildData& WritableBuildData = *const_cast<FStaticMeshRenderDataBuildData*>(BuildData);
		WritableBuildData.DerivedDataKey = TEXT("NaniteResourcesTest");
		FStaticMeshNaniteEditorData& EditorData = WritableBuildData.NaniteBuildData->EditorData;
		FillTestResources(NaniteData.Resources);
		EditorData.DDCKey = UE::DerivedData::FCacheKeyProxy(Key);
		EditorData.DDCRawHash = RawHash;

		UE::StaticMesh::FRenderDataEngine::InitResources(RenderData, Owner);
		FlushRenderingCommands();
		ON_SCOPE_EXIT { ReleaseIfRegistered(NaniteData.Resources); };
		const uint32 RuntimeResourceID = NaniteData.Resources.RuntimeResourceID;
		UTEST_NOT_EQUAL(TEXT("The resources are registered"), RuntimeResourceID, uint32(INDEX_NONE));

		const FEditorInfoSnapshot Added = ReadEditorInfo(RuntimeResourceID);
		UTEST_TRUE(TEXT("The streaming manager has editor info for the resources"), Added.bFound);
		UTEST_EQUAL(TEXT("Editor info name"), Added.Name, Owner->GetPathName());
		UTEST_TRUE(TEXT("Editor info cache key"), Added.Key == Key);
		UTEST_EQUAL(TEXT("Editor info raw hash"), Added.RawHash, RawHash);

		// Adding registered resources again keeps the first editor info.
		Nanite::InitResources(NaniteData.Resources, Owner, UE::DerivedData::FCacheKeyProxy(MakeTestCacheKey()), FIoHash::Zero);
		const FEditorInfoSnapshot Readded = ReadEditorInfo(RuntimeResourceID);
		UTEST_TRUE(TEXT("A second add keeps the editor info"), Readded.bFound && Readded.Key == Key && Readded.RawHash == RawHash);

		UE::StaticMesh::FRenderDataEngine::ReleaseResources(RenderData);
		FlushRenderingCommands();
		UTEST_EQUAL(TEXT("The resources are unregistered"), NaniteData.Resources.RuntimeResourceID, uint32(INDEX_NONE));
		UTEST_FALSE(TEXT("Removing the resources drops their editor info"), ReadEditorInfo(RuntimeResourceID).bFound);

		// The streaming manager keeps the cache state it got at InitResources, so a rebuild that changes it registers again.
		const UE::DerivedData::FCacheKey RebuiltKey = MakeTestCacheKey();
		EditorData.DDCKey = UE::DerivedData::FCacheKeyProxy(RebuiltKey);
		EditorData.DDCRawHash = RebuiltKey.Hash;
		UE::StaticMesh::FRenderDataEngine::InitResources(RenderData, Owner);
		FlushRenderingCommands();
		const FEditorInfoSnapshot Reregistered = ReadEditorInfo(NaniteData.Resources.RuntimeResourceID);
		UTEST_TRUE(TEXT("Registering again uses the current cache state"), Reregistered.bFound && Reregistered.Key == RebuiltKey && Reregistered.RawHash == RebuiltKey.Hash);
	}

	// A render data the mesh doesn't hold has no build data, so it registers without the cache state of the mesh's running render data.
	{
		FStaticMeshRenderData RenderData;
		FStaticMeshNaniteData& NaniteData = *RenderData.NaniteData;
		FillTestResources(NaniteData.Resources);

		UE::StaticMesh::FRenderDataEngine::InitResources(RenderData, Owner);
		FlushRenderingCommands();
		ON_SCOPE_EXIT { ReleaseIfRegistered(NaniteData.Resources); };
		const FEditorInfoSnapshot Added = ReadEditorInfo(NaniteData.Resources.RuntimeResourceID);
		UTEST_TRUE(TEXT("Editor info exists for an unowned render data"), Added.bFound);
		UTEST_TRUE(TEXT("An unowned render data has an empty cache key"), Added.Key.Hash.IsZero());
		UTEST_TRUE(TEXT("An unowned render data has an empty raw hash"), Added.RawHash.IsZero());

		UE::StaticMesh::FRenderDataEngine::ReleaseResources(RenderData);
		FlushRenderingCommands();
		// The stack local dies here: free the vertex factories InitResources made, now that the release has completed
		UE::StaticMesh::FRenderDataEngine::FreeVertexFactories(RenderData);
	}
	FlushRenderingCommands();
	Owner->SetRenderData(nullptr);

	// Resources added without cache state still get their name, with an empty key and hash.
	{
		Nanite::FResources Resources;
		FillTestResources(Resources);
		Nanite::InitResources(Resources, Owner);
		FlushRenderingCommands();
		ON_SCOPE_EXIT { ReleaseIfRegistered(Resources); };
		const uint32 RuntimeResourceID = Resources.RuntimeResourceID;
		UTEST_NOT_EQUAL(TEXT("The resources are registered"), RuntimeResourceID, uint32(INDEX_NONE));

		const FEditorInfoSnapshot Added = ReadEditorInfo(RuntimeResourceID);
		UTEST_TRUE(TEXT("Editor info exists without cache state"), Added.bFound);
		UTEST_EQUAL(TEXT("Editor info name without cache state"), Added.Name, Owner->GetPathName());
		UTEST_TRUE(TEXT("Empty cache key"), Added.Key.Hash.IsZero());
		UTEST_TRUE(TEXT("Empty raw hash"), Added.RawHash.IsZero());

		UTEST_TRUE(TEXT("ReleaseResources queues the removal"), Nanite::ReleaseResources(Resources));
		FlushRenderingCommands();
		UTEST_FALSE(TEXT("Removing the resources drops their editor info"), ReadEditorInfo(RuntimeResourceID).bFound);
	}

	// Resources without pages (stripped render data) are not registered.
	{
		Nanite::FResources Empty;
		Nanite::InitResources(Empty, Owner);
		FlushRenderingCommands();
		UTEST_EQUAL(TEXT("Resources without pages are not registered"), Empty.RuntimeResourceID, uint32(INDEX_NONE));
		UTEST_FALSE(TEXT("ReleaseResources skips resources without pages"), Nanite::ReleaseResources(Empty));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNaniteEditorDataRebuildFromCacheTest,
	"System.Engine.Nanite.EditorData.RebuildBulkDataFromCache",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNaniteEditorDataRebuildFromCacheTest::RunTest(const FString& Parameters)
{
	using namespace UE::DerivedData;
	using namespace UE::Private::NaniteResourcesTest;

	UStaticMesh* Owner = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);

	// Store the streamable pages in the cache the way the static mesh build does.
	Nanite::FResources Source;
	FillTestResources(Source);
	const FCacheKey Key = MakeTestCacheKey();
	FIoHash RawHash;
	{
		const FValue Value = FValue::Compress(FSharedBuffer::Clone(Source.StreamablePages.LockReadOnly(), NumStreamablePageBytes));
		Source.StreamablePages.Unlock();
		RawHash = Value.GetRawHash();

		FCacheRecordBuilder RecordBuilder(Key);
		RecordBuilder.AddValue(FValueId::FromName("NaniteStreamingData"), Value);
		const FCachePutRequest PutRequest{ UE::FSharedString(Owner->GetPathName()), RecordBuilder.Build() };

		bool bStored = false;
		FRequestOwner BlockingOwner(EPriority::Blocking);
		GetCache().Put(MakeArrayView(&PutRequest, 1), BlockingOwner, [&bStored](FCachePutResponse&& Response) { bStored = Response.Status == EStatus::Ok; });
		BlockingOwner.Wait();
		UTEST_TRUE(TEXT("The test record is stored"), bStored);
	}

	// DropBulkData keeps the pages of resources that do not keep them in the cache.
	{
		Nanite::FResources Resources;
		FillTestResources(Resources);
		Nanite::DropBulkData(Resources);
		UTEST_TRUE(TEXT("DropBulkData keeps pages not kept in the cache"), StreamablePagesMatch(Resources));

		FStaticMeshNaniteEditorData EditorData;
		bool bFailed = true;
		UTEST_TRUE(TEXT("Resources with their pages need no rebuild"), EditorData.RebuildBulkDataFromCacheAsync(Resources, Owner, bFailed));
		UTEST_FALSE(TEXT("No rebuild, no failure"), bFailed);
	}

	// Pages kept in the cache are dropped, then loaded back from the record.
	{
		Nanite::FResources Resources;
		FillTestResources(Resources);
		Resources.ResourceFlags |= NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC;
		Nanite::DropBulkData(Resources);
		UTEST_EQUAL(TEXT("DropBulkData drops pages kept in the cache"), Resources.StreamablePages.GetBulkDataSize(), int64(0));

		FStaticMeshNaniteEditorData EditorData;
		EditorData.DDCKey = FCacheKeyProxy(Key);
		EditorData.DDCRawHash = RawHash;
		bool bFailed = true;
		UTEST_TRUE(TEXT("The rebuild completes"), RebuildAndWait(EditorData, Resources, Owner, bFailed));
		UTEST_FALSE(TEXT("The rebuild succeeds"), bFailed);
		UTEST_TRUE(TEXT("The pages are loaded back from the cache"), StreamablePagesMatch(Resources));
		UTEST_FALSE(TEXT("A successful rebuild leaves no error"), EditorData.HasBuildFromDDCError());

		// Pages in memory: no new request.
		UTEST_TRUE(TEXT("Loaded pages need no rebuild"), EditorData.RebuildBulkDataFromCacheAsync(Resources, Owner, bFailed));
		UTEST_FALSE(TEXT("Loaded pages, no failure"), bFailed);
	}

	// A missing record fails the rebuild and records the error until it is cleared.
	{
		Nanite::FResources Resources;
		FillTestResources(Resources);
		Resources.ResourceFlags |= NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC;
		Nanite::DropBulkData(Resources);

		// A fresh key and raw hash: the cache can serve a chunk by its raw hash alone, so reusing RawHash would find the stored pages.
		FStaticMeshNaniteEditorData EditorData;
		const FCacheKey MissingKey = MakeTestCacheKey();
		EditorData.DDCKey = FCacheKeyProxy(MissingKey);
		EditorData.DDCRawHash = MissingKey.Hash;
		bool bFailed = false;
		UTEST_TRUE(TEXT("The failed rebuild completes"), RebuildAndWait(EditorData, Resources, Owner, bFailed));
		UTEST_TRUE(TEXT("A missing record fails the rebuild"), bFailed);
		UTEST_TRUE(TEXT("A failed rebuild records the error"), EditorData.HasBuildFromDDCError());

		EditorData.SetHasBuildFromDDCError(false);
		UTEST_FALSE(TEXT("The error can be cleared"), EditorData.HasBuildFromDDCError());
		EditorData.SetHasBuildFromDDCError(true);
		UTEST_TRUE(TEXT("The error can be set"), EditorData.HasBuildFromDDCError());
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshNaniteBuildDataTest,
	"System.Engine.Nanite.StaticMeshNaniteBuildData",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshNaniteBuildDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::NaniteResourcesTest;

	Nanite::FNaniteMeshDataStats Stats;
	Stats.Root.ClusterHeaders = 42;
	Stats.Root.NumClusters = 5;
	Stats.Streaming.NumPages = 3;
	Stats.HierarchyBytes = 7;

	// The build info of a Nanite cache record sets the estimates and the byte breakdown.
	{
		FCbWriter Writer;
		Writer.BeginObject();
		Writer.AddInteger(ANSITEXTVIEW("EstimatedTotalCompressedSize"), uint64(5000));
		Writer.AddInteger(ANSITEXTVIEW("EstimatedStreamingCompressedSize"), uint64(3000));
		Writer.AddBinary(ANSITEXTVIEW("MeshDataStats"), FMemoryView(&Stats, sizeof(Stats)));
		Writer.EndObject();

		FStaticMeshNaniteBuildData BuildData;
		BuildData.ReadBuildInfo(Writer.Save().AsObject());
		UTEST_EQUAL(TEXT("Total estimate"), BuildData.EstimatedNaniteTotalCompressedSize, uint64(5000));
		UTEST_EQUAL(TEXT("Streaming estimate"), BuildData.EstimatedNaniteStreamingCompressedSize, uint64(3000));
		UTEST_TRUE(TEXT("Byte breakdown"), FMemory::Memcmp(&BuildData.NaniteMeshDataStats, &Stats, sizeof(Stats)) == 0);
	}

	// A breakdown of another size (an older record or another layout) reads as empty, and missing fields read as 0.
	{
		FCbWriter Writer;
		Writer.BeginObject();
		Writer.AddBinary(ANSITEXTVIEW("MeshDataStats"), FMemoryView(&Stats, sizeof(Stats) - 1));
		Writer.EndObject();

		FStaticMeshNaniteBuildData BuildData;
		BuildData.EstimatedNaniteTotalCompressedSize = 1;
		BuildData.NaniteMeshDataStats = Stats;
		BuildData.ReadBuildInfo(Writer.Save().AsObject());
		UTEST_EQUAL(TEXT("A missing total estimate reads as 0"), BuildData.EstimatedNaniteTotalCompressedSize, uint64(0));
		UTEST_TRUE(TEXT("A breakdown of another size reads as empty"), BuildData.NaniteMeshDataStats.IsEmpty());
	}

	// Resetting the Nanite data of the render data drops the build output in its build data with it, the cache error included.
	{
		FStaticMeshRenderData RenderData;
		FStaticMeshRenderDataBuildData BuildData;
		UTEST_TRUE(TEXT("The build data makes its Nanite build data"), BuildData.NaniteBuildData.IsValid());
		FillTestResources(RenderData.NaniteData->Resources);
		RenderData.NaniteData->bHasNaniteFallbackMesh = true;
		BuildData.NaniteBuildData->EstimatedNaniteTotalCompressedSize = 5000;
		BuildData.NaniteBuildData->EstimatedNaniteStreamingCompressedSize = 3000;
		BuildData.NaniteBuildData->NaniteMeshDataStats = Stats;
		BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = true;
		BuildData.NaniteBuildData->EditorData.DDCRawHash = FIoHash::HashBuffer("Discarded", 9);
		BuildData.NaniteBuildData->EditorData.SetHasBuildFromDDCError(true);
		BuildData.DerivedDataKey = TEXT("Kept");

		UE::StaticMesh::FRenderDataEngine::ResetNaniteData(RenderData, BuildData);
		UTEST_TRUE(TEXT("Nanite data after the reset"), RenderData.NaniteData.IsValid() && BuildData.NaniteBuildData.IsValid());
		UTEST_FALSE(TEXT("The resources are empty"), RenderData.HasValidNaniteData());
		UTEST_FALSE(TEXT("The fallback flag is reset"), RenderData.NaniteData->bHasNaniteFallbackMesh);
		UTEST_EQUAL(TEXT("The total estimate is reset"), BuildData.NaniteBuildData->EstimatedNaniteTotalCompressedSize, uint64(0));
		UTEST_EQUAL(TEXT("The streaming estimate is reset"), BuildData.NaniteBuildData->EstimatedNaniteStreamingCompressedSize, uint64(0));
		UTEST_TRUE(TEXT("The byte breakdown is reset"), BuildData.NaniteBuildData->NaniteMeshDataStats.IsEmpty());
		UTEST_FALSE(TEXT("The fallback setting is reset"), BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh);
		UTEST_TRUE(TEXT("The cache raw hash is reset"), BuildData.NaniteBuildData->EditorData.DDCRawHash.IsZero());
		UTEST_FALSE(TEXT("The cache error is reset"), BuildData.NaniteBuildData->EditorData.HasBuildFromDDCError());
		UTEST_EQUAL(TEXT("The rest of the build data stays"), BuildData.DerivedDataKey, FString(TEXT("Kept")));
	}

	// The editor emulates the fallback mesh from the platform and the setting in the build data of a cached render data, not
	// from the derived data's flag. A render data that wasn't cached through the derived data cache uses its own flag.
	{
		FStaticMeshRenderData RenderData;
		FStaticMeshRenderDataBuildData BuildData;
		BuildData.DerivedDataKey = TEXT("Cached");
		FillTestResources(RenderData.NaniteData->Resources);
		const EShaderPlatform Platform = GMaxRHIShaderPlatform;
		const bool bPlatformHasFallbacks = AreNaniteFallbackMeshesEnabledForPlatform(Platform);

		RenderData.NaniteData->bHasNaniteFallbackMesh = false;
		BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = true;
		UTEST_TRUE(TEXT("The fallback setting gives a fallback mesh"), UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, Platform, &BuildData));

		RenderData.NaniteData->bHasNaniteFallbackMesh = true;
		BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = false;
		UTEST_EQUAL(TEXT("Without the setting, the platform decides"), UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, Platform, &BuildData), bPlatformHasFallbacks);
		UTEST_TRUE(TEXT("The derived data keeps its own flag"), RenderData.NaniteData->HasNaniteFallbackMesh());

		// Not cached through the derived data cache (cooked for the editor): the setting in the build data is not used.
		RenderData.NaniteData->bHasNaniteFallbackMesh = false;
		BuildData.NaniteBuildData->bForceGenerateNaniteFallbackMesh = true;
		UTEST_EQUAL(TEXT("Without build data, the derived data's flag decides"), UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, Platform, nullptr), bPlatformHasFallbacks);
		BuildData.DerivedDataKey.Reset();
		UTEST_EQUAL(TEXT("Without a derived data key, the derived data's flag decides"), UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, Platform, &BuildData), bPlatformHasFallbacks);
		RenderData.NaniteData->bHasNaniteFallbackMesh = true;
		UTEST_TRUE(TEXT("Without a derived data key, a cooked fallback mesh is reported"), UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, Platform, &BuildData));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNaniteMeshDataSectionSkinningTest,
	"System.Engine.Nanite.MeshDataSectionSkinning",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNaniteMeshDataSectionSkinningTest::RunTest(const FString& Parameters)
{
	// A skeletal mesh section with every skinning field set to a distinct value.
	FSkelMeshSection SkelSection;
	SkelSection.MaterialIndex = 2;
	SkelSection.BaseIndex = 30;
	SkelSection.NumTriangles = 4;
	SkelSection.BaseVertexIndex = 10;
	SkelSection.NumVertices = 2;
	SkelSection.SoftVertices.SetNumZeroed(2);
	SkelSection.SoftVertices[0].Position = FVector3f(1.0f, 2.0f, 3.0f);
	SkelSection.SoftVertices[1].Position = FVector3f(4.0f, 5.0f, 6.0f);
	SkelSection.MaxBoneInfluences = 3;
	SkelSection.RecomputeTangentsVertexMaskChannel = ESkinVertexColorChannel::Green;
	SkelSection.OverlappingVertices.Add(0, { 1 });
	SkelSection.BoneMap = { 5, 7 };
	FMeshToMeshVertData ClothMapping;
	FMemory::Memzero(ClothMapping);
	ClothMapping.Weight = 0.5f;
	SkelSection.ClothMappingDataLODs.SetNum(1);
	SkelSection.ClothMappingDataLODs[0].Add(ClothMapping);
	SkelSection.ClothingData.AssetGuid = FGuid(1, 2, 3, 4);
	SkelSection.ClothingData.AssetLodIndex = 1;
	SkelSection.CorrespondClothAssetIndex = 6;
	SkelSection.GenerateUpToLodIndex = 2;
	SkelSection.OriginalDataSectionIndex = 8;
	SkelSection.ChunkedParentSectionIndex = 9;

	Nanite::FMeshDataSectionArray Sections = Nanite::BuildMeshSections(TConstArrayView<const FSkelMeshSection>(&SkelSection, 1));
	UTEST_EQUAL(TEXT("One section"), Sections.Num(), 1);
	UTEST_TRUE(TEXT("A section built from a skeletal mesh section has skinning data"), Sections[0].Skinning.IsValid());

	// A copy of a section owns its own skinning data: changing the copy leaves the original as it was.
	{
		Nanite::FMeshDataSectionArray Copy = Sections;
		UTEST_TRUE(TEXT("The copy has skinning data"), Copy[0].Skinning.IsValid());
		UTEST_NOT_EQUAL(TEXT("The copy has its own skinning data"), Copy[0].Skinning.Get(), Sections[0].Skinning.Get());
		Copy[0].Skinning->BoneMap.Add(11);
		Copy[0].Skinning->SoftVertices[0].Position = FVector3f(9.0f, 9.0f, 9.0f);
		UTEST_EQUAL(TEXT("The original keeps its bone map"), Sections[0].Skinning->BoneMap.Num(), 2);
		UTEST_EQUAL(TEXT("The original keeps its vertices"), Sections[0].Skinning->SoftVertices[0].Position, FVector3f(1.0f, 2.0f, 3.0f));
	}

	// Converting back gives the skinning data of the skeletal mesh section.
	FSkelMeshSectionArray RoundTrip = Nanite::BuildSkeletalMeshSections(Sections);
	UTEST_EQUAL(TEXT("One skeletal mesh section"), RoundTrip.Num(), 1);
	const FSkelMeshSection& Out = RoundTrip[0];
	UTEST_EQUAL(TEXT("NumVertices"), Out.NumVertices, 2);
	UTEST_EQUAL(TEXT("SoftVertices"), Out.SoftVertices.Num(), 2);
	UTEST_EQUAL(TEXT("SoftVertices[1]"), Out.SoftVertices[1].Position, FVector3f(4.0f, 5.0f, 6.0f));
	UTEST_EQUAL(TEXT("MaxBoneInfluences"), Out.MaxBoneInfluences, 3);
	UTEST_TRUE(TEXT("RecomputeTangentsVertexMaskChannel"), Out.RecomputeTangentsVertexMaskChannel == ESkinVertexColorChannel::Green);
	const TArray<int32> ExpectedOverlapping = { 1 };
	const TArray<FBoneIndexType> ExpectedBoneMap = { 5, 7 };
	UTEST_TRUE(TEXT("OverlappingVertices"), Out.OverlappingVertices.Num() == 1 && Out.OverlappingVertices.FindRef(0) == ExpectedOverlapping);
	UTEST_TRUE(TEXT("BoneMap"), Out.BoneMap == ExpectedBoneMap);
	UTEST_TRUE(TEXT("ClothMappingDataLODs"), Out.ClothMappingDataLODs.Num() == 1 && Out.ClothMappingDataLODs[0].Num() == 1 && Out.ClothMappingDataLODs[0][0] == ClothMapping);
	UTEST_EQUAL(TEXT("ClothingData.AssetGuid"), Out.ClothingData.AssetGuid, FGuid(1, 2, 3, 4));
	UTEST_EQUAL(TEXT("ClothingData.AssetLodIndex"), Out.ClothingData.AssetLodIndex, 1);
	UTEST_EQUAL(TEXT("CorrespondClothAssetIndex"), Out.CorrespondClothAssetIndex, int16(6));
	UTEST_EQUAL(TEXT("GenerateUpToLodIndex"), Out.GenerateUpToLodIndex, 2);
	UTEST_EQUAL(TEXT("OriginalDataSectionIndex"), Out.OriginalDataSectionIndex, 8);
	UTEST_EQUAL(TEXT("ChunkedParentSectionIndex"), Out.ChunkedParentSectionIndex, 9);

	// A section built from a static mesh section has no skinning data, and converts to a skeletal mesh section without any.
	{
		FStaticMeshSectionArray StaticSections;
		FStaticMeshSection& StaticSection = StaticSections.AddDefaulted_GetRef();
		StaticSection.MaterialIndex = 1;
		StaticSection.NumTriangles = 4;
		Nanite::FMeshDataSectionArray FromStatic = Nanite::BuildMeshSections(StaticSections);
		UTEST_EQUAL(TEXT("One section from the static mesh section"), FromStatic.Num(), 1);
		UTEST_FALSE(TEXT("A section built from a static mesh section has no skinning data"), FromStatic[0].Skinning.IsValid());

		FSkelMeshSectionArray FromStaticSkel = Nanite::BuildSkeletalMeshSections(FromStatic);
		UTEST_EQUAL(TEXT("One skeletal mesh section from the static section"), FromStaticSkel.Num(), 1);
		UTEST_EQUAL(TEXT("No vertices"), FromStaticSkel[0].SoftVertices.Num(), 0);
		UTEST_EQUAL(TEXT("No bones"), FromStaticSkel[0].BoneMap.Num(), 0);

		// The displaced mesh stores its sections as static mesh sections and converts them back when it loads
		FStaticMeshSectionArray BackToStatic = Nanite::BuildStaticMeshSections(FromStatic);
		UTEST_EQUAL(TEXT("One static mesh section back"), BackToStatic.Num(), 1);
		UTEST_EQUAL(TEXT("Material index back"), BackToStatic[0].MaterialIndex, 1);
		UTEST_EQUAL(TEXT("Triangle count back"), BackToStatic[0].NumTriangles, uint32(4));
		UTEST_TRUE(TEXT("Cast shadow back"), bool(BackToStatic[0].bCastShadow) == bool(StaticSection.bCastShadow));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
