// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The setup of a static mesh's description before its render mesh is built. The mesh only gives names for the log and the
// lightmap UV version.

#if WITH_LOW_LEVEL_TESTS && !WITH_ENGINE

#include "MeshDescriptionSetup.h"

#include "Engine/MeshBuildSettings.h"
#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "OverlappingCorners.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#include "TestHarness.h"

#include <catch2/generators/catch_generators.hpp>

namespace UE::MeshBuild::Tests
{

namespace MeshDescriptionSetupTest
{

/** Two triangles that form a square of 100 in the XY plane. They share no vertices: the second triangle's are Gap higher. */
FMeshDescription MakeSquare(int32 NumUVChannels, float Gap = 0.0f)
{
	FMeshDescription Description;
	FStaticMeshAttributes Attributes(Description);
	Attributes.Register();
	Attributes.GetVertexInstanceUVs().SetNumChannels(NumUVChannels);

	const FPolygonGroupID PolygonGroup = Description.CreatePolygonGroup();
	const FVector2f Corners[2][3] =
	{
		{ FVector2f(0.0f, 0.0f), FVector2f(0.0f, 1.0f), FVector2f(1.0f, 1.0f) },
		{ FVector2f(0.0f, 0.0f), FVector2f(1.0f, 1.0f), FVector2f(1.0f, 0.0f) },
	};
	for (int32 TriangleIndex = 0; TriangleIndex < 2; ++TriangleIndex)
	{
		TArray<FVertexInstanceID> Instances;
		for (const FVector2f& Corner : Corners[TriangleIndex])
		{
			const FVertexID Vertex = Description.CreateVertex();
			Attributes.GetVertexPositions()[Vertex] = FVector3f(Corner.X * 100.0f, Corner.Y * 100.0f, Gap * TriangleIndex);
			const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
			for (int32 Channel = 0; Channel < NumUVChannels; ++Channel)
			{
				Attributes.GetVertexInstanceUVs().Set(Instance, Channel, Corner);
			}
			Instances.Add(Instance);
		}
		Description.CreateTriangle(PolygonGroup, Instances);
	}
	return Description;
}

void Setup(FMeshBuildSettings& Settings, FMeshDescription& Description, FOverlappingCorners& OutCorners, bool bForNanite = false, bool bNeedTangents = true)
{
	TStrongObjectPtr<UStaticMesh> Mesh(NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient));
	REQUIRE(Mesh);
	SetupRenderMeshDescription(Settings, Mesh.Get(), Description, bForNanite, bNeedTangents, OutCorners);
}

} // namespace MeshDescriptionSetupTest

// Catches: render data without a texcoord buffer, and normals computed on a description with holes, which stops the program.
TEST_CASE("MeshBuild::MeshDescriptionSetup::A mesh with holes and no UVs gets one zeroed UV channel", "[MeshBuild][MeshDescriptionSetup]")
{
	using namespace MeshDescriptionSetupTest;

	FMeshDescription Description = MakeSquare(0);
	Description.CreateVertex();
	const FVertexID LastVertex = Description.CreateVertex();
	Description.DeleteVertex(FVertexID(LastVertex.GetValue() - 1));
	REQUIRE(Description.NeedsCompact());

	FMeshBuildSettings Settings;
	Settings.bGenerateLightmapUVs = false;
	FOverlappingCorners Corners;
	Setup(Settings, Description, Corners);

	CHECK_FALSE(Description.NeedsCompact());
	const FStaticMeshAttributes Attributes(Description);
	REQUIRE(Attributes.GetVertexInstanceUVs().GetNumChannels() == 1);
	for (const FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
	{
		CHECK(Attributes.GetVertexInstanceUVs().Get(Instance, 0) == FVector2f::ZeroVector);
		CHECK(FMath::Abs(Attributes.GetVertexInstanceNormals()[Instance].Z) > 0.99f);
	}
}

// Catches: lightmap UVs read from or written to a channel the mesh doesn't have. The corrected indices go back to the caller,
// because the render data stores the lightmap channel.
TEST_CASE("MeshBuild::MeshDescriptionSetup::Lightmap UV indices are corrected to channels that exist", "[MeshBuild][MeshDescriptionSetup]")
{
	using namespace MeshDescriptionSetupTest;

	FMeshBuildSettings Settings;
	Settings.bGenerateLightmapUVs = true;
	Settings.SrcLightmapIndex = 5;
	int32 ExpectedNumChannels = 0;

	SECTION("The next channel")
	{
		Settings.DstLightmapIndex = 1;
		ExpectedNumChannels = 2;
	}
	SECTION("A channel past the next one")
	{
		Settings.DstLightmapIndex = 3;
		ExpectedNumChannels = 4;
	}
	SECTION("A channel past the last one a mesh can have")
	{
		Settings.DstLightmapIndex = MAX_MESH_TEXTURE_COORDS_MD + 10;
		ExpectedNumChannels = MAX_MESH_TEXTURE_COORDS_MD;
	}

	FMeshDescription Description = MakeSquare(1);
	FOverlappingCorners Corners;
	Setup(Settings, Description, Corners);

	CHECK(Settings.SrcLightmapIndex == 0);
	CHECK(Settings.DstLightmapIndex == 1);
	const FStaticMeshAttributes Attributes(Description);
	REQUIRE(Attributes.GetVertexInstanceUVs().GetNumChannels() == ExpectedNumChannels);

	// The generated UVs cover an area inside the unit square
	FBox2f Bounds(ForceInit);
	for (const FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
	{
		Bounds += Attributes.GetVertexInstanceUVs().Get(Instance, 1);
	}
	CHECK(Bounds.GetArea() > 0.0f);
	CHECK(Bounds.Min.GetMin() >= 0.0f);
	CHECK(Bounds.Max.GetMax() <= 1.0f);
}

// Catches: a Nanite mesh whose small details are welded, or a mesh that keeps the seams its build settings ask to weld.
TEST_CASE("MeshBuild::MeshDescriptionSetup::Close corners overlap unless the mesh is Nanite or keeps degenerates", "[MeshBuild][MeshDescriptionSetup]")
{
	using namespace MeshDescriptionSetupTest;

	FMeshBuildSettings Settings;
	Settings.bGenerateLightmapUVs = false;
	bool bForNanite = false;
	bool bExpectOverlap = false;

	SECTION("Default settings")
	{
		bExpectOverlap = true;
	}
	SECTION("Nanite")
	{
		bForNanite = true;
	}
	SECTION("Degenerates kept")
	{
		Settings.bRemoveDegenerates = false;
	}

	FMeshDescription Description = MakeSquare(1, THRESH_POINTS_ARE_SAME * 0.5f);
	FOverlappingCorners Corners;
	Setup(Settings, Description, Corners, bForNanite);

	// Corner 0 of both triangles is at the origin
	CHECK(Corners.FindIfOverlapping(0) == (bExpectOverlap ? TArray<int32>({ 0, 3 }) : TArray<int32>()));
}

// Catches: imported tangents replaced for a caller that doesn't need tangents, or kept when the settings ask to recompute them.
TEST_CASE("MeshBuild::MeshDescriptionSetup::Tangents are recomputed only for a caller that needs them", "[MeshBuild][MeshDescriptionSetup]")
{
	using namespace MeshDescriptionSetupTest;

	const bool bNeedTangents = GENERATE(false, true);

	// The square's U axis is X, so a computed tangent is along X
	const FVector3f ImportedTangent(0.0f, 1.0f, 0.0f);
	FMeshDescription Description = MakeSquare(1);
	FStaticMeshAttributes Attributes(Description);
	for (const FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
	{
		Attributes.GetVertexInstanceNormals()[Instance] = FVector3f(0.0f, 0.0f, 1.0f);
		Attributes.GetVertexInstanceTangents()[Instance] = ImportedTangent;
		Attributes.GetVertexInstanceBinormalSigns()[Instance] = 1.0f;
	}

	FMeshBuildSettings Settings;
	Settings.bGenerateLightmapUVs = false;
	Settings.bRecomputeNormals = false;
	Settings.bRecomputeTangents = true;
	FOverlappingCorners Corners;
	Setup(Settings, Description, Corners, false, bNeedTangents);

	for (const FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
	{
		const FVector3f Tangent = Attributes.GetVertexInstanceTangents()[Instance];
		CHECK(Attributes.GetVertexInstanceNormals()[Instance].Equals(FVector3f(0.0f, 0.0f, 1.0f)));
		CHECK((bNeedTangents ? FMath::Abs(Tangent.X) > 0.99f : Tangent.Equals(ImportedTangent)));
	}
}

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && !WITH_ENGINE
