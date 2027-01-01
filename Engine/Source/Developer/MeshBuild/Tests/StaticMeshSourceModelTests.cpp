// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/MeshBuildSettings.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "TestHarness.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#if WITH_EDITOR
#include "RawMesh.h"
#endif

namespace UE::MeshBuild::Tests
{

// Saved static meshes, Blueprints and their pins name the build settings by their Engine path.
TEST_CASE("MeshBuild::StaticMeshSourceModel::BuildSettingsScriptPath", "[MeshBuild][StaticMeshSourceModel]")
{
	const UScriptStruct* const Struct = FMeshBuildSettings::StaticStruct();
	REQUIRE(Struct);
	CHECK(Struct->GetPathName() == TEXT("/Script/Engine.MeshBuildSettings"));
	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/Engine.MeshBuildSettings")) == Struct);
	CHECK(FindObject<UScriptStruct>(nullptr, TEXT("/Script/MeshBuild.MeshBuildSettings")) == nullptr);

	const FObjectPropertyBase* const ReplacementMeshProperty = CastField<FObjectPropertyBase>(Struct->FindPropertyByName(TEXT("DistanceFieldReplacementMesh")));
	REQUIRE(ReplacementMeshProperty);
	CHECK(ReplacementMeshProperty->PropertyClass == UStaticMesh::StaticClass());
#if WITH_METADATA
	// Blueprints make and break the build settings
	CHECK(Struct->HasMetaData(TEXT("BlueprintType")));
#endif
}

// The static mesh build and its derived data key read these defaults for every source model that was never edited.
TEST_CASE("MeshBuild::StaticMeshSourceModel::BuildSettingsDefaults", "[MeshBuild][StaticMeshSourceModel]")
{
	const FMeshBuildSettings Settings;
	CHECK(Settings.bUseMikkTSpace);
	CHECK(Settings.bRecomputeNormals);
	CHECK(Settings.bRecomputeTangents);
	CHECK_FALSE(Settings.bComputeWeightedNormals);
	CHECK(Settings.bRemoveDegenerates);
	CHECK(Settings.bBuildReversedIndexBuffer);
	CHECK_FALSE(Settings.bUseHighPrecisionTangentBasis);
	CHECK_FALSE(Settings.bUseFullPrecisionUVs);
	CHECK_FALSE(Settings.bUseBackwardsCompatibleF16TruncUVs);
	CHECK(Settings.bGenerateLightmapUVs);
	CHECK_FALSE(Settings.bGenerateDistanceFieldAsIfTwoSided);
	CHECK_FALSE(Settings.bSupportFaceRemap);
	CHECK(Settings.MinLightmapResolution == 64);
	CHECK(Settings.SrcLightmapIndex == 0);
	CHECK(Settings.DstLightmapIndex == 1);
	CHECK(Settings.BuildScale_DEPRECATED == 1.0f);
	CHECK(Settings.BuildScale3D == FVector(1.0, 1.0, 1.0));
	CHECK(Settings.DistanceFieldResolutionScale == 1.0f);
	CHECK(Settings.DistanceFieldReplacementMesh == nullptr);
	CHECK(Settings.MaxLumenMeshCards == 12);
}

// The mesh editor compares build settings to tell whether a LOD needs rebuilding.
TEST_CASE("MeshBuild::StaticMeshSourceModel::BuildSettingsEquality", "[MeshBuild][StaticMeshSourceModel]")
{
	const FMeshBuildSettings Default;
	CHECK(Default == FMeshBuildSettings());
	CHECK_FALSE(Default != FMeshBuildSettings());

	const auto Differs = [&Default](TFunctionRef<void(FMeshBuildSettings&)> Change)
	{
		FMeshBuildSettings Changed;
		Change(Changed);
		return Changed != Default && !(Changed == Default);
	};
	CHECK(Differs([](FMeshBuildSettings& S) { S.bRecomputeNormals = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bRecomputeTangents = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bComputeWeightedNormals = true; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bUseMikkTSpace = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bRemoveDegenerates = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bBuildReversedIndexBuffer = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bUseHighPrecisionTangentBasis = true; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bUseFullPrecisionUVs = true; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bUseBackwardsCompatibleF16TruncUVs = true; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bGenerateLightmapUVs = false; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.MinLightmapResolution = 128; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.SrcLightmapIndex = 1; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.DstLightmapIndex = 2; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.BuildScale3D = FVector(2.0, 1.0, 1.0); }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.DistanceFieldResolutionScale = 2.0f; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.bGenerateDistanceFieldAsIfTwoSided = true; }));
	CHECK(Differs([](FMeshBuildSettings& S) { S.MaxLumenMeshCards = 4; }));
}

// The editor data partial moves source models when it resizes or replaces its array, so a move must keep every setting.
TEST_CASE("MeshBuild::StaticMeshSourceModel::MoveKeepsSettings", "[MeshBuild][StaticMeshSourceModel]")
{
	FStaticMeshSourceModel Source;
	CHECK(Source.ScreenSize.Default == 0.0f);
	CHECK(Source.LODDistance_DEPRECATED == 0.0f);
	CHECK(Source.CacheMeshDescriptionTrianglesCount == MAX_uint32);
	CHECK(Source.CacheMeshDescriptionVerticesCount == MAX_uint32);

	Source.BuildSettings.bRecomputeNormals = false;
	Source.BuildSettings.MinLightmapResolution = 256;
	Source.ReductionSettings.PercentTriangles = 0.25f;
	Source.ReductionSettings.BaseLODModel = 1;
	Source.ScreenSize.Default = 0.5f;
	Source.LODDistance_DEPRECATED = 1000.0f;
	Source.SourceImportFilename = TEXT("C:/Source/Cube.fbx");
#if WITH_EDITORONLY_DATA
	Source.bImportWithBaseMesh = true;
#endif
#if WITH_EDITOR
	FRawMeshBulkData* const RawMeshBulkData = Source.RawMeshBulkData;
	REQUIRE(RawMeshBulkData != nullptr);
#endif

	FStaticMeshSourceModel Moved(MoveTemp(Source));
	CHECK_FALSE(Moved.BuildSettings.bRecomputeNormals);
	CHECK(Moved.BuildSettings.MinLightmapResolution == 256);
	CHECK(Moved.ReductionSettings.PercentTriangles == 0.25f);
	CHECK(Moved.ReductionSettings.BaseLODModel == 1);
	CHECK(Moved.ScreenSize.Default == 0.5f);
	CHECK(Moved.LODDistance_DEPRECATED == 1000.0f);
	CHECK(Moved.SourceImportFilename == TEXT("C:/Source/Cube.fbx"));
#if WITH_EDITORONLY_DATA
	CHECK(Moved.bImportWithBaseMesh);
	CHECK(Moved.StaticMeshDescriptionBulkData == nullptr);
#endif
#if WITH_EDITOR
	// The raw mesh bulk data changes owner, so only one of the two deletes it
	CHECK(Moved.RawMeshBulkData == RawMeshBulkData);
	CHECK(Source.RawMeshBulkData == nullptr);
#endif

	FStaticMeshSourceModel Assigned;
	Assigned = MoveTemp(Moved);
	CHECK(Assigned.BuildSettings.MinLightmapResolution == 256);
	CHECK(Assigned.ScreenSize.Default == 0.5f);
	CHECK(Assigned.SourceImportFilename == TEXT("C:/Source/Cube.fbx"));
#if WITH_EDITOR
	CHECK(Assigned.RawMeshBulkData == RawMeshBulkData);
	CHECK(Moved.RawMeshBulkData == nullptr);
#endif

	// Moving a source model onto itself keeps it
	FStaticMeshSourceModel& Self = Assigned;
	Assigned = MoveTemp(Self);
	CHECK(Assigned.ScreenSize.Default == 0.5f);
	CHECK(Assigned.SourceImportFilename == TEXT("C:/Source/Cube.fbx"));
#if WITH_EDITOR
	CHECK(Assigned.RawMeshBulkData == RawMeshBulkData);
#endif
}

} // namespace UE::MeshBuild::Tests

#endif // WITH_LOW_LEVEL_TESTS
