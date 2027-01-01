// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// MeshBuild's skeletal mesh import data. The tests are here because MeshBuild's own tests build without editor code.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "Engine/SkeletalMeshBuildSettings.h"
#include "MeshDescription.h"
#include "Rendering/SkeletalMeshLODImporterData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshAttributes.h"
#include "TestHarness.h"

namespace UE::MeshBuild::Tests
{

namespace SkeletalMeshImportDataTest
{

/** A quad in the XZ plane, with a material for each of its two triangles, a root and a tip bone, and the tip bound to the top points. */
FSkeletalMeshImportData MakeQuad(const TCHAR* FirstMaterial = TEXT("Body"), const TCHAR* SecondMaterial = TEXT("Head"))
{
	FSkeletalMeshImportData Data;
	Data.NumTexCoords = 1;
	Data.MaxMaterialIndex = 1;
	Data.Points = { { -50.0f, 0.0f, 0.0f }, { 50.0f, 0.0f, 0.0f }, { 50.0f, 0.0f, 100.0f }, { -50.0f, 0.0f, 100.0f } };
	Data.PointToRawMap = { 0, 1, 2, 3 };

	for (const TCHAR* Name : { FirstMaterial, SecondMaterial })
	{
		Data.Materials.AddDefaulted_GetRef().MaterialImportName = Name;
	}

	const uint32 CornerPoints[] = { 0, 1, 2, 0, 2, 3 };
	for (int32 WedgeIndex = 0; WedgeIndex < UE_ARRAY_COUNT(CornerPoints); ++WedgeIndex)
	{
		SkeletalMeshImportData::FVertex& Wedge = Data.Wedges.AddDefaulted_GetRef();
		const FVector3f& Point = Data.Points[CornerPoints[WedgeIndex]];
		Wedge.VertexIndex = CornerPoints[WedgeIndex];
		Wedge.UVs[0] = FVector2f((Point.X + 50.0f) / 100.0f, Point.Z / 100.0f);
		Wedge.MatIndex = uint8(WedgeIndex / 3);
	}
	for (int32 FaceIndex = 0; FaceIndex < 2; ++FaceIndex)
	{
		SkeletalMeshImportData::FTriangle& Face = Data.Faces.AddZeroed_GetRef();
		Face.MatIndex = uint16(FaceIndex);
		Face.SmoothingGroups = 1;
		Face.PolygonId = INDEX_NONE;
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			Face.WedgeIndex[Corner] = FaceIndex * 3 + Corner;
		}
	}

	for (int32 BoneIndex = 0; BoneIndex < 2; ++BoneIndex)
	{
		SkeletalMeshImportData::FBone& Bone = Data.RefBonesBinary.AddZeroed_GetRef();
		Bone.Name = BoneIndex == 0 ? TEXT("Root") : TEXT("Tip");
		Bone.NumChildren = 1 - BoneIndex;
		Bone.ParentIndex = BoneIndex - 1;
		Bone.BonePos.Transform = FTransform3f(FVector3f(0.0f, 0.0f, 50.0f * BoneIndex));
	}
	for (int32 PointIndex = 0; PointIndex < Data.Points.Num(); ++PointIndex)
	{
		Data.Influences.Add({ 1.0f, PointIndex, PointIndex / 2 });
	}
	return Data;
}

/** Adds a morph target that moves the third point by Delta. */
void AddMorphTarget(FSkeletalMeshImportData& Data, const TCHAR* Name, const FVector3f& Delta)
{
	Data.MorphTargetNames.Add(Name);
	Data.MorphTargets.AddDefaulted_GetRef().Points.Add(Data.Points[2] + Delta);
	Data.MorphTargetModifiedPoints.AddDefaulted_GetRef().Add(2);
}

TArray<FName> GetGroupNames(const FMeshDescription& MeshDescription)
{
	const FSkeletalMeshConstAttributes Attributes(MeshDescription);
	TArray<FName> Names;
	for (const FPolygonGroupID GroupID : MeshDescription.PolygonGroups().GetElementIDs())
	{
		Names.Add(Attributes.GetPolygonGroupMaterialSlotNames()[GroupID]);
	}
	return Names;
}

/** The slot name of each triangle's polygon group. */
TArray<FName> GetTriangleGroupNames(const FMeshDescription& MeshDescription)
{
	const FSkeletalMeshConstAttributes Attributes(MeshDescription);
	TArray<FName> Names;
	for (const FTriangleID TriangleID : MeshDescription.Triangles().GetElementIDs())
	{
		Names.Add(Attributes.GetPolygonGroupMaterialSlotNames()[MeshDescription.GetTrianglePolygonGroup(TriangleID)]);
	}
	return Names;
}

} // namespace SkeletalMeshImportDataTest

TEST_CASE("MeshBuild::SkeletalMeshImportData::SparseTriangles", "[MeshBuild][SkeletalMesh]")
{
	FMeshDescription MeshDescription;
	FSkeletalMeshAttributes Attributes(MeshDescription);
	Attributes.Register();

	const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
	Attributes.GetPolygonGroupMaterialSlotNames()[PolygonGroupID] = TEXT("Body");
	const FVector3f Corners[] = { { -50.0f, 0.0f, 0.0f }, { 50.0f, 0.0f, 0.0f }, { 50.0f, 0.0f, 100.0f }, { -50.0f, 0.0f, 100.0f } };
	TArray<FVertexInstanceID> VertexInstanceIDs;
	for (const FVector3f& Corner : Corners)
	{
		const FVertexID VertexID = MeshDescription.CreateVertex();
		Attributes.GetVertexPositions()[VertexID] = Corner;
		VertexInstanceIDs.Add(MeshDescription.CreateVertexInstance(VertexID));
	}
	MeshDescription.CreateTriangle(PolygonGroupID, { VertexInstanceIDs[0], VertexInstanceIDs[1], VertexInstanceIDs[2] });
	MeshDescription.CreateTriangle(PolygonGroupID, { VertexInstanceIDs[0], VertexInstanceIDs[2], VertexInstanceIDs[3] });
	const FTriangleID DeletedTriangleID = MeshDescription.CreateTriangle(PolygonGroupID, { VertexInstanceIDs[1], VertexInstanceIDs[2], VertexInstanceIDs[3] });
	MeshDescription.DeletePolygon(MeshDescription.GetTrianglePolygon(DeletedTriangleID));
	// The triangle IDs have a gap
	REQUIRE(MeshDescription.Triangles().GetArraySize() > MeshDescription.Triangles().Num());

	const FSkeletalMeshImportData ImportData = FSkeletalMeshImportData::CreateFromMeshDescription(MeshDescription);
	CHECK(ImportData.Faces.Num() == MeshDescription.Triangles().Num());
	CHECK(ImportData.Wedges.Num() == ImportData.Faces.Num() * 3);
	TSet<uint32> WedgeIndices;
	for (const SkeletalMeshImportData::FTriangle& Face : ImportData.Faces)
	{
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			CHECK(ImportData.Wedges.IsValidIndex(Face.WedgeIndex[Corner]));
			WedgeIndices.Add(Face.WedgeIndex[Corner]);
		}
	}
	// Each face has its own wedges
	CHECK(WedgeIndices.Num() == ImportData.Wedges.Num());
}

// The polygon groups follow the mesh's material slots only if each import material has a slot of its own
TEST_CASE("MeshBuild::SkeletalMeshImportData::MaterialSlots", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	const FSkeletalMeshBuildSettings BuildSettings;
	const FName Body(TEXT("Body"));
	const FName Head(TEXT("Head"));
	const FName Extra(TEXT("Extra"));
	FMeshDescription MeshDescription;

	// Slots in another order, with one that no import material uses
	REQUIRE(MakeQuad().GetMeshDescription(nullptr, { Head, Extra, Body }, &BuildSettings, MeshDescription));
	CHECK(GetGroupNames(MeshDescription) == TArray<FName>({ Head, Extra, Body }));
	CHECK(GetTriangleGroupNames(MeshDescription) == TArray<FName>({ Body, Head }));

	// No slots
	REQUIRE(MakeQuad().GetMeshDescription(nullptr, {}, &BuildSettings, MeshDescription));
	CHECK(GetGroupNames(MeshDescription) == TArray<FName>({ Body, Head }));
	CHECK(GetTriangleGroupNames(MeshDescription) == TArray<FName>({ Body, Head }));

	// An import material without a slot
	REQUIRE(MakeQuad().GetMeshDescription(nullptr, { Head, Extra }, &BuildSettings, MeshDescription));
	CHECK(GetGroupNames(MeshDescription) == TArray<FName>({ Body, Head }));

	// Two import materials with the same slot
	REQUIRE(MakeQuad(TEXT("Body"), TEXT("Body")).GetMeshDescription(nullptr, { Head, Body }, &BuildSettings, MeshDescription));
	CHECK(GetGroupNames(MeshDescription) == TArray<FName>({ Body, Body }));

	// No geometry
	CHECK(!FSkeletalMeshImportData().GetMeshDescription(nullptr, { Body }, &BuildSettings, MeshDescription));
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::MorphTargets", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	FSkeletalMeshImportData Data = MakeQuad();
	AddMorphTarget(Data, TEXT("Smile"), FVector3f(0.0f, 10.0f, 0.0f));
	AddMorphTarget(Data, TEXT("Broken"), FVector3f(0.0f, 20.0f, 0.0f));
	Data.MorphTargets.Last().Points.Add(FVector3f::ZeroVector);

	FMeshDescription MeshDescription;
	REQUIRE(Data.GetMeshDescription(nullptr, {}, nullptr, MeshDescription));

	// A morph target whose positions don't match its modified points is dropped
	const FSkeletalMeshConstAttributes Attributes(MeshDescription);
	CHECK(Attributes.GetMorphTargetNames() == TArray<FName>({ FName(TEXT("Smile")) }));
	const TVertexAttributesConstRef<FVector3f> Deltas = Attributes.GetVertexMorphPositionDelta(TEXT("Smile"));
	REQUIRE(Deltas.IsValid());
	CHECK(Deltas[FVertexID(1)] == FVector3f::ZeroVector);
	CHECK(Deltas[FVertexID(2)] == FVector3f(0.0f, 10.0f, 0.0f));
}

// Meshes saved before mesh descriptions store their import data like this, and the content hash is part of their build key
TEST_CASE("MeshBuild::SkeletalMeshImportData::RawMeshRoundTrip", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	FSkeletalMeshImportData Data = MakeQuad();
	AddMorphTarget(Data, TEXT("Smile"), FVector3f(0.0f, 10.0f, 0.0f));
	Data.AlternateInfluenceProfileNames.Add(TEXT("Stiff"));
	Data.AlternateInfluences.Add(MakeQuad());
	Data.VertexAttributeNames.Add(TEXT("Mask"));
	Data.VertexAttributes.Emplace(TArray<float>({ 0.0f, 0.25f, 0.5f, 1.0f }), 1);

	FRawSkeletalMeshBulkData BulkData;
	CHECK(BulkData.IsEmpty());
	BulkData.SaveRawMesh(Data);
	CHECK(!BulkData.IsEmpty());
	CHECK(BulkData.GetIdString() == TEXT("87B93C797379E14E86E8D69953FABB14"));

	FSkeletalMeshImportData Loaded;
	BulkData.LoadRawMesh(Loaded);
	CHECK(Loaded.Points == Data.Points);
	CHECK(Loaded.PointToRawMap == Data.PointToRawMap);
	CHECK(Loaded.Wedges == Data.Wedges);
	REQUIRE(Loaded.Faces.Num() == 2);
	CHECK(Loaded.Faces[1].MatIndex == 1);
	CHECK(Loaded.Faces[1].WedgeIndex[2] == 5);
	REQUIRE(Loaded.Materials.Num() == 2);
	CHECK(Loaded.Materials[1].MaterialImportName == TEXT("Head"));
	REQUIRE(Loaded.RefBonesBinary.Num() == 2);
	CHECK(Loaded.RefBonesBinary[1].Name == TEXT("Tip"));
	CHECK(Loaded.Influences.Num() == 4);
	CHECK(Loaded.MorphTargetNames == Data.MorphTargetNames);
	REQUIRE(Loaded.MorphTargets.Num() == 1);
	CHECK(Loaded.MorphTargets[0].Points == Data.MorphTargets[0].Points);
	CHECK(Loaded.AlternateInfluenceProfileNames == Data.AlternateInfluenceProfileNames);
	REQUIRE(Loaded.AlternateInfluences.Num() == 1);
	CHECK(Loaded.AlternateInfluences[0].Points == Data.Points);
	REQUIRE(Loaded.VertexAttributes.Num() == 1);
	CHECK(Loaded.VertexAttributes[0].AttributeValues == Data.VertexAttributes[0].AttributeValues);

	// The same data saves to the same bytes
	FRawSkeletalMeshBulkData LoadedBulkData;
	LoadedBulkData.SaveRawMesh(Loaded);
	CHECK(LoadedBulkData.GetIdString() == BulkData.GetIdString());
}

// The first version of the format stored the influences as they were imported, so loading processes them
TEST_CASE("MeshBuild::SkeletalMeshImportData::FirstRawMeshVersion", "[MeshBuild][SkeletalMesh]")
{
	FSkeletalMeshImportData Data = SkeletalMeshImportDataTest::MakeQuad();
	Data.Faces.Empty();
	Data.Influences = { { 3.0f, 2, 1 }, { 1.0f, 0, 1 }, { 1.0f, 2, 0 } };

	TArray<uint8> Bytes;
	{
		FMemoryWriter Ar(Bytes, true /* bIsPersistent */);
		int32 Version = 0;
		int32 LicenseeVersion = 0;
		bool bUnused = false;
		Ar << Version << LicenseeVersion;
		Ar << bUnused << Data.bHasNormals << Data.bHasTangents << Data.bHasVertexColors << bUnused;
		Ar << Data.MaxMaterialIndex << Data.NumTexCoords;
		Ar << Data.Faces << Data.Influences << Data.Materials << Data.Points << Data.PointToRawMap << Data.RefBonesBinary << Data.Wedges;
	}

	FRawSkeletalMeshBulkData BulkData;
	FByteBulkData& Storage = BulkData.GetBulkData();
	Storage.Lock(LOCK_READ_WRITE);
	FMemory::Memcpy(Storage.Realloc(Bytes.Num()), Bytes.GetData(), Bytes.Num());
	Storage.Unlock();

	FSkeletalMeshImportData Loaded;
	BulkData.LoadRawMesh(Loaded);
	CHECK(Loaded.Points == Data.Points);
	CHECK(Loaded.Wedges == Data.Wedges);
	CHECK(Loaded.MorphTargets.IsEmpty());
	CHECK(Loaded.AlternateInfluences.IsEmpty());
	REQUIRE(Loaded.Influences.Num() == 4);
	CHECK(Loaded.Influences[1].VertexIndex == 1);
	CHECK(Loaded.Influences[2].Weight == 0.75f);
	CHECK(Loaded.Influences[3].Weight == 0.25f);
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::ProcessInfluences", "[MeshBuild][SkeletalMesh]")
{
	using FInfluence = SkeletalMeshImportData::FRawBoneInfluence;
	const auto Check = [](const FInfluence& Influence, const int32 VertexIndex, const int32 BoneIndex, const float Weight)
	{
		CHECK(Influence.VertexIndex == VertexIndex);
		CHECK(Influence.BoneIndex == BoneIndex);
		CHECK(Influence.Weight == Weight);
	};

	// Sorted by vertex and then by weight, normalized, without the zero weight, and with the root bone for vertex 1
	TArray<FInfluence> Influences = { { 1.0f, 2, 4 }, { 3.0f, 2, 5 }, { 0.0f, 0, 6 }, { 2.0f, 0, 7 } };
	SkeletalMeshImportData::ProcessImportMeshInfluences(4, Influences, TEXT("Test"));
	REQUIRE(Influences.Num() == 4);
	Check(Influences[0], 0, 7, 1.0f);
	Check(Influences[1], 1, 0, 1.0f);
	Check(Influences[2], 2, 5, 0.75f);
	Check(Influences[3], 2, 4, 0.25f);

	// Without influences, every vertex gets the root bone
	Influences.Empty();
	SkeletalMeshImportData::ProcessImportMeshInfluences(3, Influences, TEXT("Test"));
	REQUIRE(Influences.Num() == 3);
	for (int32 VertexIndex = 0; VertexIndex < 3; ++VertexIndex)
	{
		Check(Influences[VertexIndex], VertexIndex, 0, 1.0f);
	}
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::SkinWeightProfiles", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	// The profile's mesh has the bones in another order, and binds every point to its first one
	FSkeletalMeshImportData Profile = MakeQuad();
	Swap(Profile.RefBonesBinary[0].Name, Profile.RefBonesBinary[1].Name);
	for (SkeletalMeshImportData::FRawBoneInfluence& Influence : Profile.Influences)
	{
		Influence.BoneIndex = 0;
	}

	const auto CheckProfile = [&Profile]()
	{
		FSkeletalMeshImportData Data = MakeQuad();
		Data.AlternateInfluenceProfileNames.Add(TEXT("Stiff"));
		Data.AlternateInfluences.Add(Profile);
		FMeshDescription MeshDescription;
		REQUIRE(Data.GetMeshDescription(nullptr, {}, nullptr, MeshDescription));

		const FSkeletalMeshConstAttributes Attributes(MeshDescription);
		const FSkinWeightsVertexAttributesConstRef Default = Attributes.GetVertexSkinWeights();
		const FSkinWeightsVertexAttributesConstRef Stiff = Attributes.GetVertexSkinWeights(TEXT("Stiff"));
		REQUIRE(Default.IsValid());
		REQUIRE(Stiff.IsValid());
		for (int32 PointIndex = 0; PointIndex < 4; ++PointIndex)
		{
			const FVertexBoneWeightsConst DefaultWeights = Default.Get(FVertexID(PointIndex));
			REQUIRE(DefaultWeights.Num() == 1);
			CHECK(DefaultWeights[0].GetBoneIndex() == PointIndex / 2);
			const FVertexBoneWeightsConst StiffWeights = Stiff.Get(FVertexID(PointIndex));
			REQUIRE(StiffWeights.Num() == 1);
			CHECK(StiffWeights[0].GetBoneIndex() == 1);
		}
	};
	CheckProfile();

	// With other triangles, the weights come from the closest ones
	Swap(Profile.Faces[0], Profile.Faces[1]);
	CheckProfile();
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::ApplyRigToGeo", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	// One point is where the rig has no point
	FSkeletalMeshImportData Rig = MakeQuad();
	FSkeletalMeshImportData Geometry = MakeQuad();
	Geometry.Points[2].Z += 10.0f;
	Geometry.Influences.Empty();
	REQUIRE(Geometry.ApplyRigToGeo(Rig));

	REQUIRE(Geometry.Influences.Num() == 4);
	TSet<int32> BoundPoints;
	for (const SkeletalMeshImportData::FRawBoneInfluence& Influence : Geometry.Influences)
	{
		CHECK(Influence.BoneIndex == Influence.VertexIndex / 2);
		CHECK(Influence.Weight == 1.0f);
		BoundPoints.Add(Influence.VertexIndex);
	}
	CHECK(BoundPoints.Num() == 4);
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::SmoothingGroupsFromNormals", "[MeshBuild][SkeletalMesh]")
{
	FSkeletalMeshImportData Data = SkeletalMeshImportDataTest::MakeQuad();
	Data.ComputeSmoothGroupFromNormals();
	CHECK((Data.Faces[0].SmoothingGroups & Data.Faces[1].SmoothingGroups) != 0);

	// The normals differ along the shared edge
	for (FVector3f& Normal : Data.Faces[1].TangentZ)
	{
		Normal = FVector3f::UpVector;
	}
	Data.ComputeSmoothGroupFromNormals();
	CHECK(Data.Faces[0].SmoothingGroups != 0);
	CHECK(Data.Faces[1].SmoothingGroups != 0);
	CHECK((Data.Faces[0].SmoothingGroups & Data.Faces[1].SmoothingGroups) == 0);
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::PartialCopies", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	FSkeletalMeshImportData Data = MakeQuad();
	AddMorphTarget(Data, TEXT("Smile"), FVector3f(0.0f, 10.0f, 0.0f));
	Data.bHasNormals = true;

	FSkeletalMeshImportData MorphTarget;
	Data.CopyDataNeedByMorphTargetImport(MorphTarget);
	CHECK(MorphTarget.Points == Data.Points);
	CHECK(MorphTarget.PointToRawMap == Data.PointToRawMap);
	CHECK(MorphTarget.Faces.Num() == 2);
	CHECK(MorphTarget.bHasNormals);
	CHECK(MorphTarget.Wedges.IsEmpty());
	CHECK(MorphTarget.Influences.IsEmpty());

	TArray<FVector3f> Points;
	TArray<SkeletalMeshImportData::FMeshWedge> Wedges;
	TArray<SkeletalMeshImportData::FMeshFace> Faces;
	TArray<SkeletalMeshImportData::FVertInfluence> Influences;
	TArray<int32> PointToRawMap;
	Data.CopyLODImportData(Points, Wedges, Faces, Influences, PointToRawMap);
	CHECK(Points == Data.Points);
	CHECK(PointToRawMap == Data.PointToRawMap);
	REQUIRE(Wedges.Num() == 6);
	CHECK(Wedges[5].iVertex == 3);
	CHECK(Wedges[5].UVs[0] == Data.Wedges[5].UVs[0]);
	REQUIRE(Faces.Num() == 2);
	CHECK(Faces[1].iWedge[2] == 5);
	CHECK(Faces[1].MeshMaterialIndex == 1);
	REQUIRE(Influences.Num() == 4);
	CHECK(Influences[3].VertIndex == 3);
	CHECK(Influences[3].BoneIndex == 1);

	Data.KeepAlternateSkinningBuildDataOnly();
	CHECK(Data.Points.Num() == 4);
	CHECK(Data.Influences.Num() == 4);
	CHECK(Data.RefBonesBinary.Num() == 2);
	CHECK(Data.Materials.IsEmpty());
	CHECK(Data.PointToRawMap.IsEmpty());
	CHECK(Data.MorphTargets.IsEmpty());
	CHECK(Data.MorphTargetNames.IsEmpty());

	CHECK(FSkeletalMeshImportData::FixupBoneName(TEXT("  Left Upper Arm ")) == TEXT("Left-Upper-Arm"));
}

TEST_CASE("MeshBuild::SkeletalMeshImportData::RawMeshArray", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshImportDataTest;

	// An empty LOD between two with data
	TArray<TSharedRef<FRawSkeletalMeshBulkData>> Saved;
	for (int32 LODIndex = 0; LODIndex < 3; ++LODIndex)
	{
		Saved.Add(MakeShared<FRawSkeletalMeshBulkData>());
	}
	FSkeletalMeshImportData LOD0 = MakeQuad();
	FSkeletalMeshImportData LOD2 = MakeQuad(TEXT("Coat"));
	Saved[0]->SaveRawMesh(LOD0);
	Saved[2]->SaveRawMesh(LOD2);

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes, true /* bIsPersistent */);
	FRawSkeletalMeshBulkData::Serialize(Writer, Saved, nullptr);

	TArray<TSharedRef<FRawSkeletalMeshBulkData>> Loaded;
	FMemoryReader Reader(Bytes, true /* bIsPersistent */);
	FRawSkeletalMeshBulkData::Serialize(Reader, Loaded, nullptr);

	REQUIRE(Loaded.Num() == 3);
	CHECK(Loaded[1]->IsEmpty());
	CHECK(Loaded[2]->GetIdString() == Saved[2]->GetIdString());
	FSkeletalMeshImportData LoadedLOD2;
	Loaded[2]->LoadRawMesh(LoadedLOD2);
	REQUIRE(LoadedLOD2.Materials.Num() == 2);
	CHECK(LoadedLOD2.Materials[0].MaterialImportName == TEXT("Coat"));
	CHECK(LoadedLOD2.Points == LOD2.Points);
}

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
