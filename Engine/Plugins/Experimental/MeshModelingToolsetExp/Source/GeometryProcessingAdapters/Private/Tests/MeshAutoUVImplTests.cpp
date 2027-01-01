// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshAutoUVSkippedTrianglesTest, "Plugins.GeometryProcessing.MeshAutoUV.SkippedTrianglesReceiveValidUVs", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshAutoUVSkippedTrianglesTest::RunTest(const FString& Parameters)
{
	FMeshDescription MeshDescription;
	FStaticMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	TVertexAttributesRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
	TVertexInstanceAttributesRef<FVector2f> VertexInstanceUVs = Attributes.GetVertexInstanceUVs();
	TVertexInstanceAttributesRef<FVector3f> VertexInstanceNormals = Attributes.GetVertexInstanceNormals();

	const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();

	// Build a 3x3 vertex grid in the XY plane
	const int32 GridSize = 3;
	TArray<FVertexID> GridVertices;
	for (int32 Y = 0; Y < GridSize; ++Y)
	{
		for (int32 X = 0; X < GridSize; ++X)
		{
			const FVertexID VertexID = MeshDescription.CreateVertex();
			VertexPositions[VertexID] = FVector3f(X * 100.0f, Y * 100.0f, 0.0f);
			GridVertices.Add(VertexID);
		}
	}

	auto MakeTriangle = [&MeshDescription, &VertexInstanceUVs, &VertexInstanceNormals, PolygonGroupID](const FVertexID VertexID0, const FVertexID VertexID1, const FVertexID VertexID2, const FVector2f& BaseUV, const FVector3f& Normal) -> FTriangleID
	{
		TArray<FVertexInstanceID> Instances;
		const FVertexID TriangleVertices[3] = { VertexID0, VertexID1, VertexID2 };
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(TriangleVertices[Corner]);
			VertexInstanceUVs.Set(InstanceID, 0, BaseUV + FVector2f(Corner * 0.1f, Corner * 0.05f));
			VertexInstanceNormals[InstanceID] = Normal;
			Instances.Add(InstanceID);
		}
		return MeshDescription.CreateTriangle(PolygonGroupID, Instances);
	};

	// Two triangles per grid cell, front facing, with original UVs inside the unit range
	TArray<FTriangleID> BaseTriangles;
	for (int32 Y = 0; Y < GridSize - 1; ++Y)
	{
		for (int32 X = 0; X < GridSize - 1; ++X)
		{
			const FVertexID V00 = GridVertices[Y * GridSize + X];
			const FVertexID V10 = GridVertices[Y * GridSize + X + 1];
			const FVertexID V01 = GridVertices[(Y + 1) * GridSize + X];
			const FVertexID V11 = GridVertices[(Y + 1) * GridSize + X + 1];
			const FVector2f BaseUV(X * 0.4f, Y * 0.4f);
			BaseTriangles.Add(MakeTriangle(V00, V10, V11, BaseUV, FVector3f(0.0f, 0.0f, 1.0f)));
			BaseTriangles.Add(MakeTriangle(V00, V11, V01, BaseUV, FVector3f(0.0f, 0.0f, 1.0f)));
		}
	}

	// Coincident duplicated triangles reusing the same vertices with reversed winding, as
	// found in double-sided source geometry. Each duplicate directly follows its twin, while
	// all the twin's edges still border a single triangle, which is the configuration the
	// DynamicMesh conversion rejects as a duplicate rather than recovering as non-manifold.
	// Their original UVs sit far outside the unit range so the test can detect when they
	// leak through UV generation untouched.
	TArray<TPair<FTriangleID, FTriangleID>> DoubledTriangles;
	for (int32 Index = 0; Index < 2; ++Index)
	{
		const float OffsetX = 1000.0f + Index * 500.0f;
		const FVertexID VertexID0 = MeshDescription.CreateVertex();
		const FVertexID VertexID1 = MeshDescription.CreateVertex();
		const FVertexID VertexID2 = MeshDescription.CreateVertex();
		VertexPositions[VertexID0] = FVector3f(OffsetX, 0.0f, 0.0f);
		VertexPositions[VertexID1] = FVector3f(OffsetX + 200.0f, 0.0f, 0.0f);
		VertexPositions[VertexID2] = FVector3f(OffsetX, 200.0f, 0.0f);
		const FTriangleID KeptTriangleID = MakeTriangle(VertexID0, VertexID1, VertexID2, FVector2f(0.2f, 0.2f), FVector3f(0.0f, 0.0f, 1.0f));
		const FTriangleID BackFaceID = MakeTriangle(VertexID2, VertexID1, VertexID0, FVector2f(5.0f, 6.0f), FVector3f(0.0f, 0.0f, -1.0f));
		DoubledTriangles.Emplace(BackFaceID, KeptTriangleID);
	}

	FStaticMeshOperations::FGenerateUVOptions GenerateUVOptions;
	GenerateUVOptions.TextureResolution = 512;
	GenerateUVOptions.bMergeTrianglesWithIdenticalAttributes = false;
	GenerateUVOptions.UVMethod = FStaticMeshOperations::EGenerateUVMethod::PatchBuilder;

	TArray<FVector2D> TexCoords;
	const bool bSuccess = FStaticMeshOperations::GenerateUV(MeshDescription, GenerateUVOptions, TexCoords);
	if (!TestTrue(TEXT("GenerateUV succeeded"), bSuccess))
	{
		return false;
	}
	if (!TestEqual(TEXT("One texture coordinate per vertex instance"), TexCoords.Num(), MeshDescription.VertexInstances().Num()))
	{
		return false;
	}

	// Every triangle, including the coincident back faces, must end up inside the packed layout
	for (int32 Index = 0; Index < TexCoords.Num(); ++Index)
	{
		const FVector2D& UV = TexCoords[Index];
		if (!FMath::IsFinite(UV.X) || !FMath::IsFinite(UV.Y) || UV.X < -0.01 || UV.X > 1.01 || UV.Y < -0.01 || UV.Y > 1.01)
		{
			AddError(FString::Printf(TEXT("Vertex instance %d has out-of-layout UV (%f, %f)"), Index, UV.X, UV.Y));
		}
	}

	// Back faces are coincident with their kept twin and must share its texture coordinates
	for (const TPair<FTriangleID, FTriangleID>& Pair : DoubledTriangles)
	{
		TArrayView<const FVertexID> BackVertices = MeshDescription.GetTriangleVertices(Pair.Key);
		TArrayView<const FVertexInstanceID> BackInstances = MeshDescription.GetTriangleVertexInstances(Pair.Key);
		TArrayView<const FVertexID> KeptVertices = MeshDescription.GetTriangleVertices(Pair.Value);
		TArrayView<const FVertexInstanceID> KeptInstances = MeshDescription.GetTriangleVertexInstances(Pair.Value);
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			for (int32 KeptCorner = 0; KeptCorner < 3; ++KeptCorner)
			{
				if (KeptVertices[KeptCorner] == BackVertices[Corner])
				{
					const FVector2D BackUV = TexCoords[BackInstances[Corner].GetValue()];
					const FVector2D KeptUV = TexCoords[KeptInstances[KeptCorner].GetValue()];
					if (!BackUV.Equals(KeptUV, 0.0001))
					{
						AddError(FString::Printf(TEXT("Back face triangle %d corner %d UV (%f, %f) does not match its coincident twin's UV (%f, %f)"), Pair.Key.GetValue(), Corner, BackUV.X, BackUV.Y, KeptUV.X, KeptUV.Y));
					}
					break;
				}
			}
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
