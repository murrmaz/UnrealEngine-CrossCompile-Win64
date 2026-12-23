// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Nanite/NaniteFixupChunk.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "Rendering/NaniteResourceData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshNaniteData.h"
#include "TestHarness.h"

namespace UE::RenderAssets::Tests
{

// Nanite::FResources moved from Engine to RenderAssets for layer 1. Its bytes are in every saved and cooked Nanite mesh,
// and only the Nanite DDC key versions them, so these tests write the expected bytes out by hand, field by field.
// This executable links RenderAssets without Engine.

// Saving bulk data needs the editor-side bulk data; runtime bulk data only loads
#if !USE_RUNTIME_BULKDATA

namespace NaniteResourceData
{

void PutU8(TArray<uint8>& Bytes, uint8 Value)
{
	Bytes.Add(Value);
}

void PutU16(TArray<uint8>& Bytes, uint16 Value)
{
	PutU8(Bytes, uint8(Value));
	PutU8(Bytes, uint8(Value >> 8));
}

void PutU32(TArray<uint8>& Bytes, uint32 Value)
{
	PutU16(Bytes, uint16(Value));
	PutU16(Bytes, uint16(Value >> 16));
}

void PutU64(TArray<uint8>& Bytes, uint64 Value)
{
	PutU32(Bytes, uint32(Value));
	PutU32(Bytes, uint32(Value >> 32));
}

void PutFloat(TArray<uint8>& Bytes, float Value)
{
	uint32 Bits;
	FMemory::Memcpy(&Bits, &Value, sizeof(Bits));
	PutU32(Bytes, Bits);
}

TArray<uint8> Slice(const TArray<uint8>& Bytes, int32 Start, int32 Num)
{
	return TArray<uint8>(Bytes.GetData() + Start, Num);
}

void SetStreamablePages(Nanite::FResources& Resources, const TArray<uint8>& Pages)
{
	Resources.StreamablePages.Lock(LOCK_READ_WRITE);
	FMemory::Memcpy(Resources.StreamablePages.Realloc(Pages.Num()), Pages.GetData(), Pages.Num());
	Resources.StreamablePages.Unlock();
}

TArray<uint8> GetStreamablePages(const Nanite::FResources& Resources)
{
	const int64 Size = Resources.StreamablePages.GetBulkDataSize();
	TArray<uint8> Pages;
	Pages.SetNumUninitialized(int32(Size));
	FMemory::Memcpy(Pages.GetData(), Resources.StreamablePages.LockReadOnly(), Size);
	Resources.StreamablePages.Unlock();
	return Pages;
}

// The archives are persistent, like the derived data cache and package archives: bulk data is skipped otherwise.

TArray<uint8> Save(Nanite::FResources& Resources, bool bCooked)
{
	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true);
	Resources.Serialize(Writer, nullptr, bCooked, /*bCookStreamablePagesAsOptional*/ false);
	return Bytes;
}

void Load(const TArray<uint8>& Bytes, Nanite::FResources& Resources)
{
	FMemoryReader Reader(Bytes, /*bIsPersistent*/ true);
	Resources.Serialize(Reader, nullptr, /*bCooked*/ false, /*bCookStreamablePagesAsOptional*/ false);
	// Loading reads exactly what saving wrote, so whatever follows the resources in a package still lines up
	CHECK(Reader.Tell() == Bytes.Num());
}

/**
 * What a standalone bulk data holding Pages writes at Offset in an archive, which is what FResources must write in its place.
 * The bulk data records where its payload is in the archive, so the offset must match.
 */
TArray<uint8> SaveBulkData(const TArray<uint8>& Pages, int32 Offset)
{
	Nanite::FResources Holder;
	SetStreamablePages(Holder, Pages);
	TArray<uint8> Bytes;
	Bytes.SetNumZeroed(Offset);
	FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true, /*bSetOffset*/ true);
	Holder.StreamablePages.Serialize(Writer, nullptr, 0);
	return Slice(Bytes, Offset, Bytes.Num() - Offset);
}

/** Resources with every persistent field set to a distinct value: one root page and one streaming page. */
Nanite::FResources MakeFullResources()
{
	Nanite::FResources Resources;
	SetStreamablePages(Resources, { 0xA1, 0xA2, 0xA3 });
	Resources.RootData = { 1, 2, 3, 4 };
	Resources.PageStreamingStates.Add({ 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17 });
	Resources.PageStreamingStates.Add({ 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27 });
	Nanite::FPackedHierarchyNode& Node = Resources.HierarchyNodes.AddZeroed_GetRef();
	for (uint32 i = 0; i < NANITE_MAX_BVH_NODE_FANOUT; ++i)
	{
		Node.LODBounds[i] = FVector4f(float(i + 1), float(i + 2), float(i + 3), float(i + 4));
		Node.Misc0[i].BoxBoundsCenter = FVector3f(float(10 + i), float(11 + i), float(12 + i));
		Node.Misc0[i].MinLODError_MaxParentLODError = 100 + i;
		Node.Misc1[i].BoxBoundsExtent = FVector3f(float(20 + i), float(21 + i), float(22 + i));
		Node.Misc1[i].ChildStartReference = 200 + i;
		Node.Misc2[i].ResourcePageRangeKey = 300 + i;
		Node.Misc2[i].GroupPartSize_AssemblyPartIndex = 400 + i;
		Node.Misc2[i].NumBones_BoneIndicesOffset = 500 + i;
	}
	Resources.HierarchyRootOffsets = { 7, 8 };
	Resources.PageDependencies = { 0x0102 };
	FMatrix3x4& Transform = Resources.AssemblyTransforms.AddZeroed_GetRef();
	for (int32 Row = 0; Row < 3; ++Row)
	{
		for (int32 Column = 0; Column < 4; ++Column)
		{
			Transform.M[Row][Column] = float(Row * 4 + Column) + 0.5f;
		}
	}
	Resources.AssemblyBoneAttachmentData = { 0x31 };
	Resources.BoneIndices = { 0x41, 0x42 };
	Resources.PageRangeLookup = { Nanite::FPageRangeKey(0x51) };
	Resources.MeshBounds = FBoxSphereBounds3f(FVector3f(1.0f, 2.0f, 3.0f), FVector3f(4.0f, 5.0f, 6.0f), 7.0f);
	Resources.NumRootPages = 1;
	Resources.PositionPrecision = -3;
	Resources.NormalPrecision = 8;
	Resources.TangentPrecision = 9;
	Resources.NumInputTriangles = 0x61;
	Resources.NumInputCurves = 0x62;
	Resources.NumInputVertices = 0x63;
	Resources.NumClusters = 0x64;
	Resources.VoxelMaterialsMask = 0x0102030405060708ull;
	return Resources;
}

/** The bytes MakeFullResources writes after its streamable pages, in the order FResources writes them. */
TArray<uint8> ExpectedFullResourcesTail()
{
	TArray<uint8> Bytes;
	// RootData
	PutU32(Bytes, 4); PutU8(Bytes, 1); PutU8(Bytes, 2); PutU8(Bytes, 3); PutU8(Bytes, 4);
	// PageStreamingStates: BulkOffset, BulkSize, PageSize, DependenciesStart, DependenciesNum (16 bits), MaxHierarchyDepth and Flags (8 bits)
	PutU32(Bytes, 2);
	for (uint32 Base : { 0x10u, 0x20u })
	{
		PutU32(Bytes, Base + 1); PutU32(Bytes, Base + 2); PutU32(Bytes, Base + 3); PutU32(Bytes, Base + 4);
		PutU16(Bytes, uint16(Base + 5)); PutU8(Bytes, uint8(Base + 6)); PutU8(Bytes, uint8(Base + 7));
	}
	// HierarchyNodes: one child slot after the other, not in the struct's memory order
	PutU32(Bytes, 1);
	for (uint32 i = 0; i < NANITE_MAX_BVH_NODE_FANOUT; ++i)
	{
		PutFloat(Bytes, float(i + 1)); PutFloat(Bytes, float(i + 2)); PutFloat(Bytes, float(i + 3)); PutFloat(Bytes, float(i + 4));
		PutFloat(Bytes, float(10 + i)); PutFloat(Bytes, float(11 + i)); PutFloat(Bytes, float(12 + i));
		PutU32(Bytes, 100 + i);
		PutFloat(Bytes, float(20 + i)); PutFloat(Bytes, float(21 + i)); PutFloat(Bytes, float(22 + i));
		PutU32(Bytes, 200 + i);
		PutU32(Bytes, 300 + i); PutU32(Bytes, 400 + i); PutU32(Bytes, 500 + i);
	}
	// HierarchyRootOffsets
	PutU32(Bytes, 2); PutU32(Bytes, 7); PutU32(Bytes, 8);
	// PageDependencies
	PutU32(Bytes, 1); PutU16(Bytes, 0x0102);
	// AssemblyTransforms: 3 rows of 4 floats
	PutU32(Bytes, 1);
	for (int32 Element = 0; Element < 12; ++Element)
	{
		PutFloat(Bytes, float(Element) + 0.5f);
	}
	// AssemblyBoneAttachmentData, BoneIndices, PageRangeLookup
	PutU32(Bytes, 1); PutU32(Bytes, 0x31);
	PutU32(Bytes, 2); PutU32(Bytes, 0x41); PutU32(Bytes, 0x42);
	PutU32(Bytes, 1); PutU32(Bytes, 0x51);
	// MeshBounds: origin, box extent, sphere radius
	for (float Value : { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f })
	{
		PutFloat(Bytes, Value);
	}
	// NumRootPages, PositionPrecision, NormalPrecision (TangentPrecision isn't written), NumInputTriangles, NumInputVertices,
	// NumClusters, VoxelMaterialsMask, NumInputCurves
	PutU32(Bytes, 1);
	PutU32(Bytes, uint32(-3));
	PutU32(Bytes, 8);
	PutU32(Bytes, 0x61);
	PutU32(Bytes, 0x63);
	PutU32(Bytes, 0x64);
	PutU64(Bytes, 0x0102030405060708ull);
	PutU32(Bytes, 0x62);
	return Bytes;
}

} // namespace NaniteResourceData

TEST_CASE("RenderAssets::Nanite::Resources serialize field by field in a fixed order", "[RenderAssets][Nanite]")
{
	using namespace NaniteResourceData;

	Nanite::FResources Resources = MakeFullResources();
	REQUIRE(Resources.HasStreamingData());
	const TArray<uint8> Bytes = Save(Resources, /*bCooked*/ false);

	// The strip flags, then ResourceFlags
	TArray<uint8> ExpectedHead;
	PutU8(ExpectedHead, 0);
	PutU8(ExpectedHead, 0);
	PutU32(ExpectedHead, 0);
	// Then the streamable pages, as a bulk data writes them. The bulk data format isn't Nanite's, so only its place is pinned.
	const TArray<uint8> ExpectedBulkData = SaveBulkData({ 0xA1, 0xA2, 0xA3 }, ExpectedHead.Num());
	const TArray<uint8> ExpectedTail = ExpectedFullResourcesTail();
	REQUIRE(Bytes.Num() == ExpectedHead.Num() + ExpectedBulkData.Num() + ExpectedTail.Num());
	CHECK(Slice(Bytes, 0, ExpectedHead.Num()) == ExpectedHead);
	CHECK(Slice(Bytes, ExpectedHead.Num(), ExpectedBulkData.Num()) == ExpectedBulkData);
	CHECK(Slice(Bytes, ExpectedHead.Num() + ExpectedBulkData.Num(), ExpectedTail.Num()) == ExpectedTail);

	// Loading gives back every persistent field
	Nanite::FResources Loaded;
	Load(Bytes, Loaded);
	CHECK(GetStreamablePages(Loaded) == TArray<uint8>({ 0xA1, 0xA2, 0xA3 }));
	CHECK(Loaded.RootData == Resources.RootData);
	REQUIRE(Loaded.PageStreamingStates.Num() == 2);
	CHECK(FMemory::Memcmp(Loaded.PageStreamingStates.GetData(), Resources.PageStreamingStates.GetData(), 2 * sizeof(Nanite::FPageStreamingState)) == 0);
	REQUIRE(Loaded.HierarchyNodes.Num() == 1);
	CHECK(FMemory::Memcmp(&Loaded.HierarchyNodes[0], &Resources.HierarchyNodes[0], sizeof(Nanite::FPackedHierarchyNode)) == 0);
	CHECK(Loaded.HierarchyRootOffsets == Resources.HierarchyRootOffsets);
	CHECK(Loaded.PageDependencies == Resources.PageDependencies);
	REQUIRE(Loaded.AssemblyTransforms.Num() == 1);
	CHECK(FMemory::Memcmp(Loaded.AssemblyTransforms[0].M, Resources.AssemblyTransforms[0].M, sizeof(Resources.AssemblyTransforms[0].M)) == 0);
	CHECK(Loaded.AssemblyBoneAttachmentData == Resources.AssemblyBoneAttachmentData);
	CHECK(Loaded.BoneIndices == Resources.BoneIndices);
	CHECK(Loaded.PageRangeLookup == Resources.PageRangeLookup);
	CHECK(Loaded.MeshBounds.Origin == Resources.MeshBounds.Origin);
	CHECK(Loaded.MeshBounds.BoxExtent == Resources.MeshBounds.BoxExtent);
	CHECK(Loaded.MeshBounds.SphereRadius == Resources.MeshBounds.SphereRadius);
	CHECK(Loaded.NumRootPages == 1);
	CHECK(Loaded.PositionPrecision == -3);
	CHECK(Loaded.NormalPrecision == 8);
	CHECK(Loaded.TangentPrecision == 0);
	CHECK(Loaded.NumInputTriangles == 0x61);
	CHECK(Loaded.NumInputCurves == 0x62);
	CHECK(Loaded.NumInputVertices == 0x63);
	CHECK(Loaded.NumClusters == 0x64);
	CHECK(Loaded.VoxelMaterialsMask == 0x0102030405060708ull);
	CHECK(Loaded.ResourceFlags == 0);
	CHECK(Loaded.AssemblyPartFirstClusters.IsEmpty());
}

TEST_CASE("RenderAssets::Nanite::Resources write the assembly part layout only with its flag", "[RenderAssets][Nanite]")
{
	using namespace NaniteResourceData;

	Nanite::FResources WithLayout;
	WithLayout.ResourceFlags = NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT;
	WithLayout.AssemblyPartFirstClusters = { 0, 5 };
	WithLayout.AssemblyPartFirstTransforms = { 0, 2 };
	const TArray<uint8> WithLayoutBytes = Save(WithLayout, /*bCooked*/ false);

	Nanite::FResources WithoutLayout;
	const TArray<uint8> WithoutLayoutBytes = Save(WithoutLayout, /*bCooked*/ false);

	// The two arrays follow NumInputCurves, at the end
	TArray<uint8> ExpectedLayout;
	PutU32(ExpectedLayout, 2); PutU32(ExpectedLayout, 0); PutU32(ExpectedLayout, 5);
	PutU32(ExpectedLayout, 2); PutU32(ExpectedLayout, 0); PutU32(ExpectedLayout, 2);
	REQUIRE(WithLayoutBytes.Num() == WithoutLayoutBytes.Num() + ExpectedLayout.Num());
	CHECK(Slice(WithLayoutBytes, WithoutLayoutBytes.Num(), ExpectedLayout.Num()) == ExpectedLayout);

	Nanite::FResources Loaded;
	Load(WithLayoutBytes, Loaded);
	CHECK(Loaded.HasAssemblyPartLayout());
	CHECK(Loaded.AssemblyPartFirstClusters == WithLayout.AssemblyPartFirstClusters);
	CHECK(Loaded.AssemblyPartFirstTransforms == WithLayout.AssemblyPartFirstTransforms);

	// Data saved without the flag, which is most saved data, loads with no layout even over resources that had one
	Load(WithoutLayoutBytes, Loaded);
	CHECK(!Loaded.HasAssemblyPartLayout());
	CHECK(Loaded.AssemblyPartFirstClusters.IsEmpty());
	CHECK(Loaded.AssemblyPartFirstTransforms.IsEmpty());
}

TEST_CASE("RenderAssets::Nanite::Cooked resources never say their pages are in the cache", "[RenderAssets][Nanite]")
{
	using namespace NaniteResourceData;

	Nanite::FResources Resources;
	Resources.ResourceFlags = NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC | NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT;
	const TArray<uint8> Bytes = Save(Resources, /*bCooked*/ true);

	// The written flags drop the editor-only bit, and the resources keep it
	TArray<uint8> ExpectedHead;
	PutU8(ExpectedHead, 0);
	PutU8(ExpectedHead, 0);
	PutU32(ExpectedHead, NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT);
	REQUIRE(Bytes.Num() > ExpectedHead.Num());
	CHECK(Slice(Bytes, 0, ExpectedHead.Num()) == ExpectedHead);
	CHECK(Resources.ResourceFlags == (NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC | NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT));

	// So a game loads the pages from the package instead of asking for a cache it doesn't have
	Nanite::FResources Loaded;
	Load(Bytes, Loaded);
	CHECK(Loaded.ResourceFlags == NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT);
}

#endif // !USE_RUNTIME_BULKDATA

TEST_CASE("RenderAssets::Nanite::Page ranges, assembly parts and sizes", "[RenderAssets][Nanite]")
{
	using Nanite::FPageRangeKey;

	SECTION("Page range keys pack and drop root pages")
	{
		CHECK(FPageRangeKey().IsEmpty());

		const FPageRangeKey Key(3, 2, /*bMultiRange*/ false, /*bHasStreamingPages*/ true);
		CHECK(!Key.IsEmpty());
		CHECK(Key.GetStartIndex() == 3);
		CHECK(Key.GetNumPagesOrRanges() == 2);
		CHECK(!Key.IsMultiRange());
		CHECK(Key.HasStreamingPages());

		FPageRangeKey StartsInRoot(0, 3, false, true);
		CHECK(StartsInRoot.RemoveRootPages(2));
		CHECK(StartsInRoot.GetStartIndex() == 2);
		CHECK(StartsInRoot.GetNumPagesOrRanges() == 1);

		FPageRangeKey MultiRange(0, 2, true, true);
		CHECK(!MultiRange.RemoveRootPages(2));
		CHECK(MultiRange == FPageRangeKey(0, 2, true, true));
	}

	SECTION("Page ranges visit the right pages, and keys are checked against the resources")
	{
		// Pages 0 (root) to 3; a multi range that covers pages 0-1 and 3
		Nanite::FResources Resources;
		Resources.PageStreamingStates.SetNumZeroed(4);
		Resources.NumRootPages = 1;
		Resources.PageRangeLookup = { FPageRangeKey(0, 2, false, true), FPageRangeKey(3, 1, false, true) };
		const FPageRangeKey MultiRange(0, 2, true, true);

		TArray<uint32> Pages;
		Resources.ForEachPage(MultiRange, [&Pages](uint32 Page) { Pages.Add(Page); });
		CHECK(Pages == TArray<uint32>({ 0, 1, 3 }));

		Pages.Reset();
		Resources.ForEachPage(MultiRange, [&Pages](uint32 Page) { Pages.Add(Page); }, /*bStreamingPagesOnly*/ true);
		CHECK(Pages == TArray<uint32>({ 1, 3 }));

		Pages.Reset();
		CHECK(!Resources.TrueForAllPages(MultiRange, [&Pages](uint32 Page) { Pages.Add(Page); return Page != 1; }));
		CHECK(Pages == TArray<uint32>({ 0, 1 }));

		CHECK(Resources.IsValidPageRangeKey(FPageRangeKey()));
		CHECK(Resources.IsValidPageRangeKey(FPageRangeKey(2, 2, false, true)));
		CHECK(!Resources.IsValidPageRangeKey(FPageRangeKey(3, 2, false, true)));
		CHECK(Resources.IsValidPageRangeKey(MultiRange));
		CHECK(!Resources.IsValidPageRangeKey(FPageRangeKey(1, 2, true, true)));
		CHECK(!Resources.IsValidPageRangeKey(FPageRangeKey(2, 1, true, true)));
	}

	SECTION("Clusters find their assembly part, past empty parts")
	{
		using Nanite::FResources;

		// Base mesh clusters first, then part 0 from page 1, part 1 empty, part 2 from page 1 cluster 4, part 3 from page 2
		FResources Resources;
		Resources.ResourceFlags = NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT;
		Resources.AssemblyPartFirstClusters = {
			FResources::PackAssemblyPartClusterLocation(1, 0),
			FResources::PackAssemblyPartClusterLocation(1, 4),
			FResources::PackAssemblyPartClusterLocation(1, 4),
			FResources::PackAssemblyPartClusterLocation(2, 0) };
		CHECK(Resources.GetNumAssemblyParts() == 4);

		CHECK(Resources.GetAssemblyPartIndex(0, 5) == INDEX_NONE);
		CHECK(Resources.GetAssemblyPartIndex(1, 0) == 0);
		CHECK(Resources.GetAssemblyPartIndex(1, 3) == 0);
		CHECK(Resources.GetAssemblyPartIndex(1, 4) == 2);
		CHECK(Resources.GetAssemblyPartIndex(2, 7) == 3);
	}

	SECTION("Resources are created, recreated and cleared, and report their size")
	{
		TPimplPtr<Nanite::FResources> Resources;
		InitNaniteResources(Resources);
		REQUIRE(Resources.IsValid());
		Resources->NumClusters = 5;
		InitNaniteResources(Resources);
		CHECK(Resources->NumClusters == 5);
		InitNaniteResources(Resources, /*bRecreate*/ true);
		CHECK(Resources->NumClusters == 0);

		Resources->RootData.SetNumZeroed(64);
		Resources->PageStreamingStates.SetNumZeroed(2);
		const uint64 ExpectedSize = Resources->RootData.GetAllocatedSize() + Resources->PageStreamingStates.GetAllocatedSize();
		CHECK(GetNaniteResourcesSize(*Resources) == ExpectedSize);

		FResourceSizeEx Size(EResourceSizeMode::Exclusive);
		GetNaniteResourcesSizeEx(Resources, Size);
		CHECK(Size.GetDedicatedSystemMemoryBytes() == sizeof(Nanite::FResources) + ExpectedSize);

		ClearNaniteResources(Resources);
		REQUIRE(Resources.IsValid());
		CHECK(Resources->RootData.IsEmpty());
		CHECK(GetNaniteResourcesSize(*Resources) == 0);
	}
}

// A static mesh's Nanite render data is what a cooked game streams and draws, so these run without Engine.
TEST_CASE("RenderAssets::Nanite::Static mesh Nanite data", "[RenderAssets][Nanite]")
{
	FStaticMeshNaniteData Data;

	SECTION("Data is valid only once it has streaming pages")
	{
		// A mesh whose Nanite build produced nothing keeps an empty container; treating it as valid would draw it as Nanite
		CHECK(!Data.HasValidNaniteData());
		Data.Resources.PageStreamingStates.SetNumZeroed(1);
		CHECK(Data.HasValidNaniteData());
	}

	SECTION("The fallback answer is the cooked flag")
	{
		// The cooked flag is the only source of the answer in a game; losing it would drop the fallback mesh
		Data.Resources.PageStreamingStates.SetNumZeroed(1);
		CHECK(!Data.HasNaniteFallbackMesh());
		Data.bHasNaniteFallbackMesh = true;
		CHECK(Data.HasNaniteFallbackMesh());
	}

	SECTION("The size counts the Nanite resources")
	{
		// Memory reports read the render data's size through this; it must count what the resources hold
		Data.Resources.RootData.SetNumZeroed(64);
		Data.Resources.PageStreamingStates.SetNumZeroed(2);
		FResourceSizeEx Size(EResourceSizeMode::Exclusive);
		Data.GetResourceSizeEx(Size);
		CHECK(Size.GetDedicatedSystemMemoryBytes() >= sizeof(Data.Resources) + Data.Resources.RootData.GetAllocatedSize() + Data.Resources.PageStreamingStates.GetAllocatedSize());
	}
}

// The builder writes packed clusters and fixup chunks into streaming pages; a cooked game's streaming manager and shaders read
// them back with the same layout, so a changed bit position or struct size breaks every cooked Nanite mesh.
TEST_CASE("RenderAssets::Nanite::Page data layout", "[RenderAssets][Nanite]")
{
	SECTION("A packed cluster is the float4s the shaders read, with the flags word where the streaming manager patches it")
	{
		static_assert(sizeof(Nanite::FPackedCluster) == NANITE_NUM_PACKED_CLUSTER_FLOAT4S * 16, "The shaders read a packed cluster as this many float4s");

		// The streaming manager sets the ray tracing leaf bit in the flags word, the w component of the fifth float4
		CHECK(STRUCT_OFFSET(Nanite::FPackedCluster, Flags_NumClusterBoneInfluences) == 4 * 16 + 12);
	}

	SECTION("Fixup chunk parts follow the header in order")
	{
		// Header 24 bytes, group fixups 16, part fixups 12, parent fixups 10, hierarchy locations 4, reconsider pages 2, cluster indices 1.
		// An even number of parent fixups keeps the hierarchy locations after them 4-byte aligned.
		const uint32 NumGroupFixups = 1, NumPartFixups = 2, NumParentFixups = 2, NumHierarchyLocations = 3, NumReconsiderPages = 2, NumClusterIndices = 5;
		const uint32 Size = Nanite::FFixupChunk::GetSize(NumGroupFixups, NumPartFixups, NumParentFixups, NumHierarchyLocations, NumReconsiderPages, NumClusterIndices);
		CHECK(Size == 24 + 1 * 16 + 2 * 12 + 2 * 10 + 3 * 4 + 2 * 2 + 5 * 1);

		TArray<uint8> Bytes;
		Bytes.SetNumZeroed(Size);
		Nanite::FFixupChunk& Chunk = *reinterpret_cast<Nanite::FFixupChunk*>(Bytes.GetData());
		Chunk.Header.NumGroupFixups = NumGroupFixups;
		Chunk.Header.NumPartFixups = NumPartFixups;
		Chunk.Header.NumParentFixups = NumParentFixups;
		Chunk.Header.NumHierarchyLocations = NumHierarchyLocations;
		Chunk.Header.NumReconsiderPages = NumReconsiderPages;
		Chunk.Header.NumClusterIndices = NumClusterIndices;
		CHECK(Chunk.GetSize() == Size);

		const uint8* Base = Bytes.GetData();
		CHECK(reinterpret_cast<const uint8*>(&Chunk.GetGroupFixup(0)) == Base + 24);
		CHECK(reinterpret_cast<const uint8*>(&Chunk.GetPartFixup(1)) == Base + 24 + 16 + 12);
		CHECK(reinterpret_cast<const uint8*>(&Chunk.GetParentFixup(1)) == Base + 24 + 16 + 24 + 10);
		CHECK(reinterpret_cast<const uint8*>(&Chunk.GetHierarchyLocation(2)) == Base + 24 + 16 + 24 + 20 + 8);
		CHECK(reinterpret_cast<const uint8*>(&Chunk.GetReconsiderPageIndex(1)) == Base + 24 + 16 + 24 + 20 + 12 + 2);
		CHECK(&Chunk.GetClusterIndex(NumClusterIndices - 1) == Base + Size - 1);

		// The streaming manager reads the child index from the low bits and the node index above them
		Nanite::FFixupChunk::FHierarchyLocation Location;
		Location.ChildIndex_NodeIndex = (1234u << NANITE_MAX_BVH_NODE_FANOUT_BITS) | (NANITE_MAX_BVH_NODE_FANOUT - 1);
		CHECK(Location.GetNodeIndex() == 1234);
		CHECK(Location.GetChildIndex() == NANITE_MAX_BVH_NODE_FANOUT - 1);
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
