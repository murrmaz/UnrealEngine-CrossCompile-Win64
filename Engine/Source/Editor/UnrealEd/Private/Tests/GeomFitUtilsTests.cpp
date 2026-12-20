// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_AUTOMATION_TESTS

#include "Engine/StaticMesh.h"
#include "GeomFitUtils.h"
#include "MeshDescription.h"
#include "PhysicsEngine/BodySetup.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"
#include "Templates/UniquePtr.h"
#include "UObject/Package.h"

namespace UE::GeomFitUtils::Tests
{
	static UStaticMesh* NewTransientStaticMesh()
	{
		return NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	}

	static TArray<FVector> KDop10XDirections()
	{
		return TArray<FVector>(KDopDir10X, static_cast<int32>(UE_ARRAY_COUNT(KDopDir10X)));
	}

	static int32 GetSimpleCollisionCount(const UStaticMesh* StaticMesh)
	{
		const UBodySetup* BodySetup = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
		return BodySetup ? BodySetup->AggGeom.GetElementCount() : 0;
	}

	// Vertex instance and a triangle per vertex so that no vertex is orphaned
	static void ReferenceVertex(FMeshDescription& MeshDescription, FPolygonGroupID PolygonGroupID, FVertexID VertexID,
		FVertexID OtherA, FVertexID OtherB)
	{
		const FVertexInstanceID Triangle[3] = {
			MeshDescription.CreateVertexInstance(VertexID),
			MeshDescription.CreateVertexInstance(OtherA),
			MeshDescription.CreateVertexInstance(OtherB) };
		MeshDescription.CreateTriangle(PolygonGroupID, Triangle);
	}

	// Unbuilt LOD 0 mesh description holding the corners of a 100 unit cube around the origin, IDs 0 to 7, each used by a triangle
	static FMeshDescription* AddCubeMeshDescription(UStaticMesh* StaticMesh)
	{
		FStaticMeshEditorData& EditorData = StaticMesh->GetPartial<FStaticMeshEditorData>();
		EditorData.AddSourceModel();
		FMeshDescription* MeshDescription = EditorData.CreateMeshDescription(0);
		if (MeshDescription)
		{
			TVertexAttributesRef<FVector3f> VertexPositions = MeshDescription->GetVertexPositions();
			for (int32 Corner = 0; Corner < 8; ++Corner)
			{
				const FVertexID VertexID = MeshDescription->CreateVertex();
				VertexPositions[VertexID] = FVector3f((Corner & 1) ? 50.0f : -50.0f, (Corner & 2) ? 50.0f : -50.0f, (Corner & 4) ? 50.0f : -50.0f);
			}
			const FPolygonGroupID PolygonGroupID = MeshDescription->CreatePolygonGroup();
			for (int32 Corner = 0; Corner < 8; ++Corner)
			{
				ReferenceVertex(*MeshDescription, PolygonGroupID, FVertexID(Corner), FVertexID((Corner + 1) % 8), FVertexID((Corner + 2) % 8));
			}
		}
		return MeshDescription;
	}

	// Every generator returns INDEX_NONE with its error logged and adds no shape; the bounding box is empty
	static void TestGeneratorsCreateNothing(FAutomationTestBase& Test, UStaticMesh* StaticMesh)
	{
		Test.AddExpectedMessagePlain(TEXT("Couldn't find a valid MeshDescription for LOD 0"), ELogVerbosity::Error,
			EAutomationExpectedMessageFlags::Contains, 3);
		Test.AddExpectedMessagePlain(TEXT("Couldn't find a valid RenderData or MeshDescription"), ELogVerbosity::Error,
			EAutomationExpectedMessageFlags::Contains, 1);

		Test.TestEqual(TEXT("Box"), GenerateBoxAsSimpleCollision(StaticMesh, false), INDEX_NONE);
		Test.TestEqual(TEXT("Sphere"), GenerateSphereAsSimpleCollision(StaticMesh, false), INDEX_NONE);
		Test.TestEqual(TEXT("Capsule"), GenerateSphylAsSimpleCollision(StaticMesh, false), INDEX_NONE);
		Test.TestEqual(TEXT("k-DOP"), GenerateKDopAsSimpleCollision(StaticMesh, KDop10XDirections(), false), INDEX_NONE);
		Test.TestEqual(TEXT("No simple collision added"), GetSimpleCollisionCount(StaticMesh), 0);

		// Sentinels, the call must write both
		FVector Center(1.0);
		FVector Extents(1.0);
		ComputeBoundingBox(StaticMesh, Center, Extents);
		Test.TestEqual(TEXT("Bounding box center"), Center, FVector::ZeroVector);
		Test.TestEqual(TEXT("Bounding box extents"), Extents, FVector::ZeroVector);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithoutSourceModelTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithoutSourceModel", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithoutSourceModelTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	UTEST_NULL(TEXT("A new static mesh has no LOD 0 mesh description"), StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0));
	UTEST_NULL(TEXT("A new static mesh has no render data"), StaticMesh->GetRenderData());

	TestGeneratorsCreateNothing(*this, StaticMesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithFailedBuildTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithFailedBuild", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithFailedBuildTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	// A source model without data and render data without LODs, what a build without a valid mesh description leaves
	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	FStaticMeshEditorData& EditorData = StaticMesh->GetPartial<FStaticMeshEditorData>();
	EditorData.SetNumSourceModels(1);
	StaticMesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
	UTEST_NULL(TEXT("No LOD 0 mesh description"), EditorData.GetMeshDescription(0));
	UTEST_NOT_NULL(TEXT("Render data"), StaticMesh->GetRenderData());
	UTEST_EQUAL(TEXT("Render data without LODs"), StaticMesh->GetRenderData()->LODResources.Num(), 0);

	TestGeneratorsCreateNothing(*this, StaticMesh);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithMeshDescriptionTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithMeshDescription", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithMeshDescriptionTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	FMeshDescription* MeshDescription = AddCubeMeshDescription(StaticMesh);
	UTEST_NOT_NULL(TEXT("LOD 0 mesh description"), MeshDescription);
	UTEST_NULL(TEXT("No render data"), StaticMesh->GetRenderData());

	UTEST_EQUAL(TEXT("Box index"), GenerateBoxAsSimpleCollision(StaticMesh, false), 0);
	UTEST_EQUAL(TEXT("Sphere index"), GenerateSphereAsSimpleCollision(StaticMesh, false), 0);
	UTEST_EQUAL(TEXT("Capsule index"), GenerateSphylAsSimpleCollision(StaticMesh, false), 0);
	UTEST_EQUAL(TEXT("k-DOP index"), GenerateKDopAsSimpleCollision(StaticMesh, KDop10XDirections(), false), 0);

	const FKAggregateGeom& AggGeom = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom;
	const FKBoxElem& BoxElem = AggGeom.BoxElems[0];
	TestEqual(TEXT("Box center"), BoxElem.Center, FVector::ZeroVector, 0.01f);
	TestEqual(TEXT("Box size X"), BoxElem.X, 100.0f, 0.01f);
	TestEqual(TEXT("Box size Y"), BoxElem.Y, 100.0f, 0.01f);
	TestEqual(TEXT("Box size Z"), BoxElem.Z, 100.0f, 0.01f);
	// Smallest sphere around the corners, sqrt(3) * 50
	TestEqual(TEXT("Sphere center"), AggGeom.SphereElems[0].Center, FVector::ZeroVector, 0.01f);
	TestEqual(TEXT("Sphere radius"), AggGeom.SphereElems[0].Radius, 86.6025f, 0.01f);
	// No long axis on a cube: the radius lies between half the size and half the face diagonal, sqrt(2) * 50
	const float CapsuleRadius = AggGeom.SphylElems[0].Radius;
	TestTrue(TEXT("Capsule radius"), CapsuleRadius > 50.0f && CapsuleRadius <= 70.72f);
	// The 10-DOP of a cube is the cube, within the fit's plane inflation
	const FBox& HullBox = AggGeom.ConvexElems[0].ElemBox;
	TestTrue(TEXT("k-DOP hull max"), HullBox.Max.Equals(FVector(50.0), 0.5));
	TestTrue(TEXT("k-DOP hull min"), HullBox.Min.Equals(FVector(-50.0), 0.5));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithFailedBuildAndMeshDescriptionTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithFailedBuildAndMeshDescription", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithFailedBuildAndMeshDescriptionTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	// Render data without LODs next to a usable LOD 0 mesh description
	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	FMeshDescription* MeshDescription = AddCubeMeshDescription(StaticMesh);
	UTEST_NOT_NULL(TEXT("LOD 0 mesh description"), MeshDescription);
	StaticMesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
	UTEST_EQUAL(TEXT("Render data without LODs"), StaticMesh->GetRenderData()->LODResources.Num(), 0);

	UTEST_EQUAL(TEXT("k-DOP index"), GenerateKDopAsSimpleCollision(StaticMesh, KDop10XDirections(), false), 0);
	// The hull comes from the mesh description, the cube within the fit's plane inflation
	const FBox& HullBox = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.ConvexElems[0].ElemBox;
	TestTrue(TEXT("k-DOP hull max"), HullBox.Max.Equals(FVector(50.0), 0.5));
	TestTrue(TEXT("k-DOP hull min"), HullBox.Min.Equals(FVector(-50.0), 0.5));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithVertexIdHolesTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithVertexIdHoles", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithVertexIdHolesTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	// Cube moved to X 150..250, away from the origin that a deleted vertex's position resets to;
	// a scratch vertex at ID 8 deleted for the hole, the top vertex above the cube at the highest ID 9
	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	FMeshDescription* MeshDescription = AddCubeMeshDescription(StaticMesh);
	UTEST_NOT_NULL(TEXT("LOD 0 mesh description"), MeshDescription);
	TVertexAttributesRef<FVector3f> VertexPositions = MeshDescription->GetVertexPositions();
	for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
	{
		VertexPositions[VertexID] += FVector3f(200.0f, 0.0f, 0.0f);
	}
	const FVertexID ScratchVertexID = MeshDescription->CreateVertex();
	const FVertexID TopVertexID = MeshDescription->CreateVertex();
	VertexPositions[TopVertexID] = FVector3f(200.0f, 0.0f, 150.0f);
	ReferenceVertex(*MeshDescription, MeshDescription->PolygonGroups().GetFirstValidID(), TopVertexID, FVertexID(0), FVertexID(1));
	MeshDescription->DeleteVertex(ScratchVertexID);
	UTEST_EQUAL(TEXT("Live vertices"), MeshDescription->Vertices().Num(), 9);
	UTEST_EQUAL(TEXT("Vertex ID range"), MeshDescription->Vertices().GetArraySize(), 10);

	UTEST_EQUAL(TEXT("k-DOP index"), GenerateKDopAsSimpleCollision(StaticMesh, KDop10XDirections(), false), 0);
	const FBox& HullBox = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.ConvexElems[0].ElemBox;
	TestEqual(TEXT("k-DOP hull reaches the top vertex"), HullBox.Max.Z, 150.0, 0.5);
	TestEqual(TEXT("k-DOP hull excludes the deleted vertex"), HullBox.Min.X, 150.0, 0.5);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeomFitUtilsMeshWithBuildScaleTest, "System.Editor.UnrealEd.GeomFitUtils.MeshWithBuildScale", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGeomFitUtilsMeshWithBuildScaleTest::RunTest(const FString& Parameters)
{
	using namespace UE::GeomFitUtils::Tests;

	// Body setup already in a build scale of 2
	UStaticMesh* StaticMesh = NewTransientStaticMesh();
	FMeshDescription* MeshDescription = AddCubeMeshDescription(StaticMesh);
	UTEST_NOT_NULL(TEXT("LOD 0 mesh description"), MeshDescription);
	StaticMesh->GetPartial<FStaticMeshEngineData>().CreateBodySetup();
	StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->BuildScale3D = FVector(2.0);

	UTEST_EQUAL(TEXT("Box index"), GenerateBoxAsSimpleCollision(StaticMesh, false), 0);
	UTEST_EQUAL(TEXT("k-DOP index"), GenerateKDopAsSimpleCollision(StaticMesh, KDop10XDirections(), false), 0);
	const FKAggregateGeom& AggGeom = StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom;
	TestEqual(TEXT("Box size"), AggGeom.BoxElems[0].X, 200.0f, 0.01f);
	// The hull and the box share the build scale
	TestTrue(TEXT("k-DOP hull max"), AggGeom.ConvexElems[0].ElemBox.Max.Equals(FVector(100.0), 0.5));
	TestTrue(TEXT("k-DOP hull min"), AggGeom.ConvexElems[0].ElemBox.Min.Equals(FVector(-100.0), 0.5));
	return true;
}

#endif // WITH_AUTOMATION_TESTS
