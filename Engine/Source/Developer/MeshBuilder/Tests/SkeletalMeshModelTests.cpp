// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// MeshBuild's imported skeletal mesh model. The tests are here because MeshBuild's own tests build without editor code.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SoftSkinVertex.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"
#include "UObject/Package.h"

namespace UE::MeshBuild::Tests
{

namespace SkeletalMeshModelTest
{

/** Adds a LOD with the given number of sections. Each section is a triangle that is bound to its own bone. */
void AddLOD(FSkeletalMeshModel& Model, int32 NumSections)
{
	FSkeletalMeshLODModel& LODModel = *new FSkeletalMeshLODModel();
	Model.LODModels.Add(&LODModel);
	LODModel.NumTexCoords = 1;
	for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
	{
		FSkelMeshSection& Section = LODModel.Sections.AddDefaulted_GetRef();
		Section.MaterialIndex = uint16(SectionIndex);
		Section.OriginalDataSectionIndex = SectionIndex;
		Section.BaseIndex = SectionIndex * 3;
		Section.NumTriangles = 1;
		Section.BaseVertexIndex = SectionIndex * 3;
		Section.NumVertices = 3;
		Section.BoneMap.Add(FBoneIndexType(SectionIndex));
		LODModel.ActiveBoneIndices.Add(FBoneIndexType(SectionIndex));
		LODModel.RequiredBones.Add(FBoneIndexType(SectionIndex));
		for (int32 Corner = 0; Corner < 3; ++Corner)
		{
			FSoftSkinVertex& Vertex = Section.SoftVertices.AddZeroed_GetRef();
			Vertex.Position = FVector3f(float(SectionIndex), float(Corner), 1.0f);
			Vertex.TangentX = FVector3f(1.0f, 0.0f, 0.0f);
			Vertex.TangentY = FVector3f(0.0f, 1.0f, 0.0f);
			Vertex.TangentZ = FVector4f(0.0f, 0.0f, 1.0f, 1.0f);
			Vertex.UVs[0] = FVector2f(float(Corner), 0.5f);
			Vertex.Color = FColor(10, 20, 30, uint8(Corner));
			Vertex.InfluenceWeights[0] = MAX_uint16;
			LODModel.IndexBuffer.Add(SectionIndex * 3 + Corner);
		}
	}
	LODModel.NumVertices = NumSections * 3;
	LODModel.MaxImportVertex = NumSections * 3 - 1;
	LODModel.SyncronizeUserSectionsDataArray();
	Model.InlineReductionCacheDatas.AddDefaulted_GetRef().SetCacheGeometryInfo(LODModel);
}

TArray<uint8> Save(FSkeletalMeshModel& Model)
{
	TArray<uint8> Bytes;
	FMemoryWriter Ar(Bytes, /*bIsPersistent=*/ true);
	Model.Serialize(Ar, GetTransientPackage(), {});
	return Bytes;
}

} // namespace SkeletalMeshModelTest

TEST_CASE("MeshBuild::SkeletalMeshModel::A loaded model is the same as the saved one", "[MeshBuild][SkeletalMesh]")
{
	using namespace SkeletalMeshModelTest;

	FSkeletalMeshModel Model;
	AddLOD(Model, 2);
	AddLOD(Model, 1);
	Model.GenerateNewGUID();
	const TArray<uint8> Saved = Save(Model);

	FSkeletalMeshModel Loaded;
	FMemoryReader Ar(Saved, /*bIsPersistent=*/ true);
	Loaded.Serialize(Ar, GetTransientPackage(), {});
	CHECK_FALSE(Ar.IsError());
	CHECK(Ar.AtEnd());

	CHECK(Loaded.SkeletalMeshModelGUID == Model.SkeletalMeshModelGUID);
	CHECK_FALSE(Loaded.bGuidIsHash);
	CHECK(Loaded.GetIdString() == Model.GetIdString());
	CHECK(Loaded.GetLODModelIdString() == Model.GetLODModelIdString());

	REQUIRE(Loaded.LODModels.Num() == 2);
	REQUIRE(Loaded.InlineReductionCacheDatas.Num() == 2);
	for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
	{
		const FSkeletalMeshLODModel& LODModel = Loaded.LODModels[LODIndex];
		const int32 NumSections = 2 - LODIndex;
		CHECK(LODModel.NumVertices == uint32(NumSections * 3));
		CHECK(LODModel.NumTexCoords == 1);
		CHECK(LODModel.MaxImportVertex == NumSections * 3 - 1);
		CHECK(LODModel.IndexBuffer == Model.LODModels[LODIndex].IndexBuffer);
		CHECK(LODModel.ActiveBoneIndices == Model.LODModels[LODIndex].ActiveBoneIndices);
		CHECK(LODModel.RequiredBones == Model.LODModels[LODIndex].RequiredBones);
		CHECK(LODModel.UserSectionsData.Num() == NumSections);
		CHECK(Loaded.InlineReductionCacheDatas[LODIndex].CacheLODVertexCount == uint32(NumSections * 3));
		CHECK(Loaded.InlineReductionCacheDatas[LODIndex].CacheLODTriCount == uint32(NumSections));

		REQUIRE(LODModel.Sections.Num() == NumSections);
		for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
			CHECK(Section.MaterialIndex == SectionIndex);
			CHECK(Section.BoneMap == Model.LODModels[LODIndex].Sections[SectionIndex].BoneMap);
			REQUIRE(Section.SoftVertices.Num() == 3);
			const FSoftSkinVertex& Vertex = Section.SoftVertices[2];
			CHECK(Vertex.Position == FVector3f(float(SectionIndex), 2.0f, 1.0f));
			CHECK(Vertex.UVs[0] == FVector2f(2.0f, 0.5f));
			CHECK(Vertex.Color == FColor(10, 20, 30, 2));
			CHECK(Vertex.GetMaximumWeight() == MAX_uint16);
		}
	}

	CHECK(Save(Loaded) == Saved);
}

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
