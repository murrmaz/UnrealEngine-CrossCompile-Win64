// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "Engine/MeshNaniteSettings.h"
#include "NaniteBuilder.h"
#include "NaniteDefinitions.h"
#include "Rendering/NaniteResourceData.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"
#include "UObject/DevObjectVersion.h"

namespace Nanite::BuilderTests
{

/** Makes a wavy grid of NumQuads x NumQuads quads. */
static IBuilderModule::FInputMeshData MakeGrid(int32 NumQuads)
{
	IBuilderModule::FInputMeshData Mesh;
	Mesh.DebugName = TEXT("Grid");
	Mesh.NumTexCoords = 1;
	Mesh.Vertices.UVs.SetNum(1);

	const int32 NumVertsPerSide = NumQuads + 1;
	for (int32 Y = 0; Y < NumVertsPerSide; ++Y)
	{
		for (int32 X = 0; X < NumVertsPerSide; ++X)
		{
			const FVector3f Position(X * 10.0f, Y * 10.0f, float((X * X + Y * 3) % 7));
			Mesh.Vertices.Position.Add(Position);
			Mesh.Vertices.TangentX.Add(FVector3f(1.0f, 0.0f, 0.0f));
			Mesh.Vertices.TangentY.Add(FVector3f(0.0f, 1.0f, 0.0f));
			Mesh.Vertices.TangentZ.Add(FVector3f(0.0f, 0.0f, 1.0f));
			Mesh.Vertices.UVs[0].Add(FVector2f(float(X) / NumQuads, float(Y) / NumQuads));
			Mesh.VertexBounds += Position;
		}
	}

	for (int32 Y = 0; Y < NumQuads; ++Y)
	{
		for (int32 X = 0; X < NumQuads; ++X)
		{
			const uint32 V = Y * NumVertsPerSide + X;
			Mesh.TriangleIndices.Append({ V, V + NumVertsPerSide, V + 1, V + 1, V + NumVertsPerSide, V + NumVertsPerSide + 1 });
		}
	}

	const uint32 NumTriangles = Mesh.TriangleIndices.Num() / 3;
	Mesh.TriangleCounts.Add(NumTriangles);
	Mesh.MaterialIndices.Init(0, NumTriangles);

	FMeshDataSection& Section = Mesh.Sections.AddDefaulted_GetRef();
	Section.MaterialIndex = 0;
	Section.FirstIndex = 0;
	Section.NumTriangles = NumTriangles;
	Section.MinVertexIndex = 0;
	Section.MaxVertexIndex = Mesh.Vertices.Position.Num() - 1;
	return Mesh;
}

static TArray<uint8> BuildGridBytes()
{
	constexpr int32 NumQuads = 64;
	constexpr uint32 NumTriangles = NumQuads * NumQuads * 2;

	// The builder may free its input, so each build gets its own.
	IBuilderModule::FInputMeshData Mesh = MakeGrid(NumQuads);
	FMeshNaniteSettings Settings;
	Settings.bEnabled = true;

	FResources Resources;
	REQUIRE(IBuilderModule::Get().Build(Resources, Mesh, nullptr, nullptr, nullptr, Settings));
	CHECK(Resources.NumInputTriangles == NumTriangles);
	// The source triangles fill about this many clusters, and each simplified level has about half as many as the one before it.
	constexpr uint32 NumSourceClusters = NumTriangles / NANITE_MAX_CLUSTER_TRIANGLES;
	CHECK(Resources.NumClusters > NumSourceClusters + NumSourceClusters / 2);
	CHECK(Resources.NumRootPages > 0);

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
	Resources.Serialize(Writer, nullptr, /*bCooked=*/ true, /*bCookStreamablePagesAsOptional=*/ false);

	// The comparison only covers the whole mesh if the pages that stream in are in the bytes too.
	CHECK(Resources.StreamablePages.GetBulkDataSize() > 0);
	CHECK(Bytes.Num() > Resources.StreamablePages.GetBulkDataSize() + Resources.RootData.Num());
	return Bytes;
}

// Catches: a build that fails, has no simplified levels, or gives output that depends on thread timing.
TEST_CASE("NaniteBuilder::The same mesh gives the same bytes", "[NaniteBuilder][Nanite]")
{
	const TArray<uint8> First = BuildGridBytes();
	const TArray<uint8> Second = BuildGridBytes();
	CHECK(First == Second);
}

// Catches: a loaded module with an empty or partly made version string. Derived data keys with it would miss a version change.
TEST_CASE("NaniteBuilder::The version string has its versions", "[NaniteBuilder][Nanite]")
{
	const FString& Version = IBuilderModule::Get().GetVersionString();
	const FGuid DerivedDataVersion = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().NANITE_DERIVEDDATA_VER);

	INFO(Version);
	// With default settings no optional part is in the string, and the last number is the fallback triangle threshold.
	CHECK(Version.StartsWith(DerivedDataVersion.ToString(EGuidFormats::DigitsWithHyphens) + TEXT("_CONSTRAINED_METIS_")));
#if PLATFORM_CPU_ARM_FAMILY
	CHECK(Version.EndsWith(TEXT("0_arm64")));
#else
	CHECK(Version.EndsWith(TEXT("0")));
#endif
}

} // namespace Nanite::BuilderTests

#endif
