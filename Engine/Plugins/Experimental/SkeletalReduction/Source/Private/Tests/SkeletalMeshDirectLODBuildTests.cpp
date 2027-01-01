// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/AnimSequence.h"
#include "Animation/MorphTarget.h"
#include "BoneContainer.h"
#include "ClothingAsset.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "CoreTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "IMeshReduction.h"
#include "IMeshReductionManagerModule.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "LODUtilities.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "ReferenceSkeleton.h"
#include "Rendering/MorphTargetVertexInfoBuffers.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshOperations.h"
#include "SkeletalMeshReductionSettings.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedMeshComponentScopes.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshOperations.h"
#include "Templates/Tuple.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace SkeletalSimplifier::Tests
{
	constexpr EAutomationTestFlags DirectLODBuildTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	constexpr int32 NumTestLODs = 4;

	static int32 GetNumLODTriangles(const USkeletalMesh& SkeletalMesh, const int32 LODIndex)
	{
		int32 NumTriangles = 0;
		for (const FSkelMeshSection& Section : SkeletalMesh.GetImportedModel()->LODModels[LODIndex].Sections)
		{
			NumTriangles += Section.NumTriangles;
		}
		return NumTriangles;
	}

	static void RebuildAndWait(USkeletalMesh& SkeletalMesh)
	{
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(&SkeletalMesh);
			SkeletalMesh.InvalidateDeriveDataCacheGUID();
		}

		USkinnedAsset* SkinnedAssets[] = { &SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	}

	// The reducer stops as soon as it is at or below its target, so it lands on the target give or take a few triangles.
	static bool IsNearTriangleTarget(const int32 NumTriangles, const double TargetNumTriangles)
	{
		return FMath::Abs(NumTriangles - TargetNumTriangles) <= FMath::Max(8.0, 0.05 * TargetNumTriangles);
	}

	// Joins pairs of neighboring triangles into quads, so that the mesh has polygon outlines that differ from its triangle edges.
	static void PolygonizeIntoQuads(FMeshDescription& MeshDescription)
	{
		FStaticMeshAttributes Attributes(MeshDescription);
		Attributes.RegisterTrianglePolygonAssociationAttribute();
		TTriangleAttributesRef<int32> PolygonAssociation = Attributes.GetPolygonAssociation();

		int32 NextPolygonIndex = 0;
		for (const FTriangleID TriangleID : MeshDescription.Triangles().GetElementIDs())
		{
			if (PolygonAssociation[TriangleID] != INDEX_NONE)
			{
				continue;
			}
			PolygonAssociation[TriangleID] = NextPolygonIndex;

			for (const FEdgeID EdgeID : MeshDescription.GetTriangleEdges(TriangleID))
			{
				TArrayView<const FTriangleID> ConnectedTriangleIDs = MeshDescription.GetEdgeConnectedTriangleIDs(EdgeID);
				if (ConnectedTriangleIDs.Num() != 2)
				{
					continue;
				}

				const FTriangleID NeighborTriangleID = ConnectedTriangleIDs[0] == TriangleID ? ConnectedTriangleIDs[1] : ConnectedTriangleIDs[0];
				if (PolygonAssociation[NeighborTriangleID] == INDEX_NONE
					&& MeshDescription.GetTrianglePolygonGroup(NeighborTriangleID) == MeshDescription.GetTrianglePolygonGroup(TriangleID))
				{
					PolygonAssociation[NeighborTriangleID] = NextPolygonIndex;
					break;
				}
			}

			++NextPolygonIndex;
		}

		MeshDescription.PolygonizeMesh(MeshAttribute::Triangle::PolygonAssociation);
		Attributes.UnregisterTrianglePolygonAssociationAttribute();
	}

	// A line of the polygon wireframe, as the positions it runs between. The two builds don't weld the vertices of the mesh in
	// the same way or order, so the lines can't be compared by vertex index.
	using FWireLine = TPair<FVector3f, FVector3f>;

	static bool IsPositionOrderedBefore(const FVector3f& A, const FVector3f& B)
	{
		if (A.X != B.X)
		{
			return A.X < B.X;
		}
		if (A.Y != B.Y)
		{
			return A.Y < B.Y;
		}
		return A.Z < B.Z;
	}

	// Returns false if the wireframe data of the LOD model is not consistent with its sections.
	static bool GetPolygonWireframe(const FSkeletalMeshLODModel& LODModel, TSet<FWireLine>& OutWireLines)
	{
		TArray<FSoftSkinVertex> Vertices;
		LODModel.GetVertices(Vertices);

		uint32 NumWireLines = 0;
		for (const FSkelMeshSection& Section : LODModel.Sections)
		{
			if (Section.NumWireLines == 0)
			{
				continue;
			}
			if (Section.WireframeBaseIndex + Section.NumWireLines * 2 > static_cast<uint32>(LODModel.WireframeIndexBuffer.Num()))
			{
				return false;
			}

			for (uint32 WireLineIndex = 0; WireLineIndex < Section.NumWireLines; ++WireLineIndex)
			{
				const uint32 VertexIndexA = LODModel.WireframeIndexBuffer[Section.WireframeBaseIndex + WireLineIndex * 2];
				const uint32 VertexIndexB = LODModel.WireframeIndexBuffer[Section.WireframeBaseIndex + WireLineIndex * 2 + 1];
				for (const uint32 VertexIndex : { VertexIndexA, VertexIndexB })
				{
					if (VertexIndex < Section.BaseVertexIndex || VertexIndex >= Section.BaseVertexIndex + static_cast<uint32>(Section.NumVertices))
					{
						return false;
					}
				}

				const FVector3f& PositionA = Vertices[VertexIndexA].Position;
				const FVector3f& PositionB = Vertices[VertexIndexB].Position;
				if (IsPositionOrderedBefore(PositionA, PositionB))
				{
					OutWireLines.Add(FWireLine(PositionA, PositionB));
				}
				else
				{
					OutWireLines.Add(FWireLine(PositionB, PositionA));
				}
			}
			NumWireLines += Section.NumWireLines;
		}

		return NumWireLines * 2 == static_cast<uint32>(LODModel.WireframeIndexBuffer.Num());
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectLODBuildTest, "System.SkeletalMeshReduction.DirectLODBuild", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectLODBuildTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	const int32 NumSourceTriangles = GetNumLODTriangles(*SkeletalMesh, 0);
	if (!TestTrue(TEXT("The source mesh has triangles to reduce"), NumSourceTriangles > 1000))
	{
		return false;
	}

	// Load and commit LOD 0 to bring the mesh up to the latest build version, which enables direct conversion.
	if (!TestNotNull(TEXT("LOD 0 has a mesh description"), SkeletalMesh->GetMeshDescription(0)))
	{
		return false;
	}
	USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bUpdateBuildVersion = true;
	SkeletalMesh->CommitMeshDescription(0, CommitParams);

	if (!TestTrue(TEXT("The mesh uses direct conversion"), SkeletalMesh->ShouldUseDirectConversion()))
	{
		return false;
	}

	constexpr bool bRegenerateEvenIfImported = true;
	constexpr bool bGenerateBaseLOD = false;
	FLODUtilities::RegenerateLOD(SkeletalMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumTestLODs, bRegenerateEvenIfImported, bGenerateBaseLOD);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	if (!TestEqual(TEXT("LOD count"), SkeletalMesh->GetLODNum(), NumTestLODs))
	{
		return false;
	}

	// The last bone that LOD 0 is weighted to has no weighted children, so removing it only moves its own weights.
	const TArray<FBoneIndexType>& ActiveBoneIndices = SkeletalMesh->GetImportedModel()->LODModels[0].ActiveBoneIndices;
	if (!TestTrue(TEXT("The mesh is weighted to more than the root"), ActiveBoneIndices.Num() > 1))
	{
		return false;
	}
	const FBoneIndexType RemovedBoneIndex = ActiveBoneIndices.Last();
	const FName RemovedBoneName = SkeletalMesh->GetRefSkeleton().GetBoneName(RemovedBoneIndex);

	// LOD 0 is reduced in place, LOD 1 and 3 are generated from LOD 0, and LOD 2 from LOD 1.
	constexpr float TrianglePercentages[NumTestLODs] = { 0.8f, 0.3f, 0.5f, 0.05f };
	constexpr int32 BaseLODIndices[NumTestLODs] = { 0, 0, 1, 0 };
	for (int32 LODIndex = 0; LODIndex < NumTestLODs; ++LODIndex)
	{
		FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
		LODInfo->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
		LODInfo->ReductionSettings.NumOfTrianglesPercentage = TrianglePercentages[LODIndex];
		LODInfo->ReductionSettings.BaseLOD = BaseLODIndices[LODIndex];
	}
	SkeletalMesh->GetLODInfo(1)->ReductionSettings.bInterpolateSkinWeights = true;
	SkeletalMesh->GetLODInfo(1)->BonesToRemove.Add(FBoneReference(RemovedBoneName));

	RebuildAndWait(*SkeletalMesh);

	int32 NumTriangles[NumTestLODs];
	for (int32 LODIndex = 0; LODIndex < NumTestLODs; ++LODIndex)
	{
		NumTriangles[LODIndex] = GetNumLODTriangles(*SkeletalMesh, LODIndex);
		AddInfo(FString::Printf(TEXT("LOD %d has %d triangles (source has %d)"), LODIndex, NumTriangles[LODIndex], NumSourceTriangles));

		TestTrue(*FString::Printf(TEXT("LOD %d is marked as simplified"), LODIndex), SkeletalMesh->GetLODInfo(LODIndex)->bHasBeenSimplified);
	}

	TestTrue(TEXT("LOD 0 is reduced in place from its mesh description"), IsNearTriangleTarget(NumTriangles[0], TrianglePercentages[0] * NumSourceTriangles));
	TestTrue(TEXT("LOD 1 is reduced from the reduced LOD 0"), IsNearTriangleTarget(NumTriangles[1], TrianglePercentages[1] * NumTriangles[0]));
	TestTrue(TEXT("LOD 2 is reduced from the reduced LOD 1"), IsNearTriangleTarget(NumTriangles[2], TrianglePercentages[2] * NumTriangles[1]));
	TestTrue(TEXT("LOD 3 is reduced from the reduced LOD 0"), IsNearTriangleTarget(NumTriangles[3], TrianglePercentages[3] * NumTriangles[0]));

	const FSkeletalMeshModel* SkeletalMeshModel = SkeletalMesh->GetImportedModel();
	TestTrue(TEXT("LOD 0 keeps the bone that LOD 1 removes"), SkeletalMeshModel->LODModels[0].ActiveBoneIndices.Contains(RemovedBoneIndex));
	TestFalse(TEXT("LOD 1 is not weighted to the bone it removes"), SkeletalMeshModel->LODModels[1].ActiveBoneIndices.Contains(RemovedBoneIndex));
	TestFalse(TEXT("LOD 2 is generated from LOD 1 and so is not weighted to the bone that LOD 1 removes"), SkeletalMeshModel->LODModels[2].ActiveBoneIndices.Contains(RemovedBoneIndex));

	// Reducing in place starts over from the mesh description each time, rather than from the reduced LOD.
	RebuildAndWait(*SkeletalMesh);
	for (int32 LODIndex = 0; LODIndex < NumTestLODs; ++LODIndex)
	{
		TestEqual(*FString::Printf(TEXT("LOD %d has the same triangle count when built again"), LODIndex), GetNumLODTriangles(*SkeletalMesh, LODIndex), NumTriangles[LODIndex]);
	}

	// The skin weight setting is only part of the build key of meshes that are built directly.
	FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(1);
	const FGuid InterpolatedDirectKey = LODInfo->ComputeDeriveDataCacheKey(nullptr, true);
	const FGuid InterpolatedKey = LODInfo->ComputeDeriveDataCacheKey(nullptr, false);
	LODInfo->ReductionSettings.bInterpolateSkinWeights = false;
	TestNotEqual(TEXT("The skin weight setting changes the build key of a directly built mesh"), LODInfo->ComputeDeriveDataCacheKey(nullptr, true), InterpolatedDirectKey);
	TestEqual(TEXT("The skin weight setting leaves the build key of other meshes alone"), LODInfo->ComputeDeriveDataCacheKey(nullptr, false), InterpolatedKey);

	return true;
}

// Regenerating dependent LODs reduces them in parallel, and collects the LOD models they replace from all of the reductions.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshRegenerateDependentLODsTest, "System.SkeletalMeshReduction.RegenerateDependentLODs", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshRegenerateDependentLODsTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	const ITargetPlatform* TargetPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	constexpr int32 NumLODs = 8;
	constexpr bool bRegenerateEvenIfImported = true;
	constexpr bool bGenerateBaseLOD = false;
	FLODUtilities::RegenerateLOD(SkeletalMesh, TargetPlatform, NumLODs, bRegenerateEvenIfImported, bGenerateBaseLOD);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	if (!TestEqual(TEXT("LOD count"), SkeletalMesh->GetLODNum(), NumLODs))
	{
		return false;
	}

	const int32 NumSourceTriangles = GetNumLODTriangles(*SkeletalMesh, 0);
	constexpr int32 NumPasses = 4;
	for (int32 PassIndex = 0; PassIndex < NumPasses; ++PassIndex)
	{
		// Every LOD is reduced from LOD 0, so all of them are reduced at the same time. The targets differ in each pass, so that
		// a LOD that is left as it was does not go unnoticed.
		float TrianglePercentages[NumLODs] = {};
		for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
		{
			TrianglePercentages[LODIndex] = 0.8f - 0.08f * ((LODIndex + PassIndex * 2) % NumLODs);
			FSkeletalMeshOptimizationSettings& Settings = SkeletalMesh->GetLODInfo(LODIndex)->ReductionSettings;
			Settings.TerminationCriterion = SMTC_NumOfTriangles;
			Settings.NumOfTrianglesPercentage = TrianglePercentages[LODIndex];
			Settings.BaseLOD = 0;
		}

		FLODUtilities::RegenerateDependentLODs(SkeletalMesh, 0, TargetPlatform);
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
		{
			TestTrue(*FString::Printf(TEXT("LOD %d is reduced to its new target in pass %d"), LODIndex, PassIndex),
				IsNearTriangleTarget(GetNumLODTriangles(*SkeletalMesh, LODIndex), TrianglePercentages[LODIndex] * NumSourceTriangles));
		}
	}

	// The reduction hands the replaced LOD model over to its caller, once, and leaves it alive.
	const IMeshReductionManagerModule& ReductionModule = FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>("MeshReductionInterface");
	IMeshReduction* MeshReduction = ReductionModule.GetSkeletalMeshReductionInterface();
	if (!TestNotNull(TEXT("There is a skeletal mesh reduction"), MeshReduction))
	{
		return false;
	}

	// LOD 1 is reduced from LOD 0 first, and then in place, where the replaced LOD model is also the source of the reduction.
	constexpr int32 ReducedLODIndex = 1;
	for (int32 BaseLOD = 0; BaseLOD <= ReducedLODIndex; ++BaseLOD)
	{
		SkeletalMesh->GetLODInfo(ReducedLODIndex)->ReductionSettings.BaseLOD = BaseLOD;

		const FSkeletalMeshLODModel* OldLODModel = &SkeletalMesh->GetImportedModel()->LODModels[ReducedLODIndex];
		const int32 NumOldVertices = OldLODModel->NumVertices;
		TArray<FSkeletalMeshLODModel*> ReplacedLODModels;
		const bool bReduced = MeshReduction->ReduceSkeletalMesh(SkeletalMesh, ReducedLODIndex, TargetPlatform, [&ReplacedLODModels](FSkeletalMeshLODModel* LODModel)
		{
			ReplacedLODModels.Add(LODModel);
		});
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		TestTrue(*FString::Printf(TEXT("The LOD is reduced from LOD %d"), BaseLOD), bReduced);
		if (TestEqual(*FString::Printf(TEXT("One LOD model is handed over when reducing from LOD %d"), BaseLOD), ReplacedLODModels.Num(), 1))
		{
			TestTrue(*FString::Printf(TEXT("It is the one that was replaced when reducing from LOD %d"), BaseLOD), ReplacedLODModels[0] == OldLODModel);
			TestEqual(*FString::Printf(TEXT("It still has its vertices when reducing from LOD %d"), BaseLOD), static_cast<int32>(ReplacedLODModels[0]->NumVertices), NumOldVertices);
		}
		for (FSkeletalMeshLODModel* LODModel : ReplacedLODModels)
		{
			delete LODModel;
		}
	}

	return true;
}

// The bake poses and the bones to remove of a LOD are kept when a mesh is saved, loaded, and saved and loaded again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshReductionSettingsSaveLoadTest, "System.SkeletalMeshReduction.SettingsSaveAndLoad", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshReductionSettingsSaveLoadTest::RunTest(const FString& Parameters)
{
	const TCHAR* BakePosePath = TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/Tutorial_Idle.Tutorial_Idle");
	const TCHAR* BakePoseOverridePath = TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/Tutorial_Walk_Fwd.Tutorial_Walk_Fwd");

	// The editor doesn't validate the assets that are saved under /Temp/.
	const FString ObjectName = TEXT("SKM_ReductionSettings");
	const FString PackagePath = FString::Printf(TEXT("/Temp/SkeletalReductionSettingsTest_%s/%s"), *FGuid::NewGuid().ToString(), *ObjectName);
	const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
	ON_SCOPE_EXIT
	{
		// The loaded package keeps its file open.
		if (UPackage* Package = FindObject<UPackage>(nullptr, *PackagePath))
		{
			ResetLoaders(Package);
		}
		IFileManager::Get().DeleteDirectory(*FPaths::GetPath(PackageFilename), /*RequireExists*/ false, /*Tree*/ true);
	};

	FName RemovedBoneName;

	// The first round saves a new mesh, the second one saves the mesh that was loaded.
	constexpr int32 NumRounds = 2;
	for (int32 RoundIndex = 0; RoundIndex < NumRounds; ++RoundIndex)
	{
		{
			USkeletalMesh* SkeletalMesh = nullptr;
			if (RoundIndex == 0)
			{
				USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
				UAnimSequence* BakePose = LoadObject<UAnimSequence>(nullptr, BakePosePath);
				UAnimSequence* BakePoseOverride = LoadObject<UAnimSequence>(nullptr, BakePoseOverridePath);
				if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh)
					|| !TestNotNull(TEXT("The bake pose loads"), BakePose)
					|| !TestNotNull(TEXT("The bake pose override loads"), BakePoseOverride))
				{
					return false;
				}

				SkeletalMesh = Cast<USkeletalMesh>(StaticDuplicateObject(SourceMesh, CreatePackage(*PackagePath), *ObjectName));
				SkeletalMesh->SetFlags(RF_Public | RF_Standalone);
				USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
				FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

				RemovedBoneName = SkeletalMesh->GetRefSkeleton().GetBoneName(SkeletalMesh->GetRefSkeleton().GetNum() - 1);
				FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(0);
				LODInfo->BakePose = BakePose;
				LODInfo->BakePoseOverride = BakePoseOverride;
				LODInfo->BonesToRemove = { FBoneReference(RemovedBoneName) };
			}
			else
			{
				SkeletalMesh = FindObject<USkeletalMesh>(nullptr, *(PackagePath + TEXT(".") + ObjectName));
			}

			UPackage* Package = SkeletalMesh->GetPackage();
			Package->MarkAsFullyLoaded();
			const bool bSaved = UPackage::SavePackage(Package, SkeletalMesh, *PackageFilename, FSavePackageArgs());
			SkeletalMesh->ClearFlags(RF_Standalone);
			if (!TestTrue(TEXT("The mesh saves"), bSaved))
			{
				return false;
			}
		}

		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		if (!TestNull(TEXT("The saved mesh is gone before it is loaded"), FindObject<UPackage>(nullptr, *PackagePath)))
		{
			return false;
		}

		USkeletalMesh* LoadedMesh = LoadObject<USkeletalMesh>(nullptr, *(PackagePath + TEXT(".") + ObjectName));
		if (!TestNotNull(TEXT("The mesh loads"), LoadedMesh))
		{
			return false;
		}
		USkinnedAsset* LoadedAssets[] = { LoadedMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(LoadedAssets);

		const FSkeletalMeshLODInfo* LODInfo = LoadedMesh->GetLODInfo(0);
		TestEqual(*FString::Printf(TEXT("The bake pose is kept in round %d"), RoundIndex), GetPathNameSafe(LODInfo->BakePose), FString(BakePosePath));
		TestEqual(*FString::Printf(TEXT("The bake pose override is kept in round %d"), RoundIndex), GetPathNameSafe(LODInfo->BakePoseOverride), FString(BakePoseOverridePath));
		if (TestEqual(*FString::Printf(TEXT("There is one bone to remove in round %d"), RoundIndex), LODInfo->BonesToRemove.Num(), 1))
		{
			TestEqual(*FString::Printf(TEXT("The bone to remove is kept in round %d"), RoundIndex), LODInfo->BonesToRemove[0].BoneName, RemovedBoneName);
		}
		if (RoundIndex == NumRounds - 1)
		{
			LoadedMesh->ClearFlags(RF_Standalone);
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectBuildPolygonWireframeTest, "System.SkeletalMeshReduction.DirectBuildPolygonWireframe", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectBuildPolygonWireframeTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	FMeshDescription* MeshDescription = SkeletalMesh->GetMeshDescription(0);
	if (!TestNotNull(TEXT("LOD 0 has a mesh description"), MeshDescription))
	{
		return false;
	}

	PolygonizeIntoQuads(*MeshDescription);
	if (!TestTrue(TEXT("The mesh has polygons of more than one triangle"), MeshDescription->Polygons().Num() < MeshDescription->Triangles().Num()))
	{
		return false;
	}

	// Committing also brings the mesh up to the latest build version (polygon wireframes and direct conversion).
	SkeletalMesh->CommitMeshDescription(0);

	// First build via the legacy path using the global override CVar to get the reference wireframe.
	TSet<FWireLine> ExpectedWireLines;
	{
		IConsoleVariable* DirectConversionOverrideCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkeletalMesh.DirectConversionOverride"));
		if (!TestNotNull(TEXT("DirectConversionOverride CVar exists"), DirectConversionOverrideCVar))
		{
			return false;
		}
		const int32 PreviousOverride = DirectConversionOverrideCVar->GetInt();
		ON_SCOPE_EXIT
		{
			DirectConversionOverrideCVar->Set(PreviousOverride);
		};

		DirectConversionOverrideCVar->Set(0);
		const FString LegacyOverrideKey = SkeletalMesh->GetDerivedDataKey();
		RebuildAndWait(*SkeletalMesh);

		TestTrue(TEXT("The wireframe of the mesh is consistent with its sections"), GetPolygonWireframe(SkeletalMesh->GetImportedModel()->LODModels[0], ExpectedWireLines));
		if (!TestTrue(TEXT("The mesh has a polygon wireframe"), !ExpectedWireLines.IsEmpty()))
		{
			return false;
		}

		// Verify the override CVar produces distinct DDC keys from the non-overridden asset key.
		DirectConversionOverrideCVar->Set(1);
		const FString DirectOverrideKey = SkeletalMesh->GetDerivedDataKey();
		DirectConversionOverrideCVar->Set(-1);
		const FString DefaultKey = SkeletalMesh->GetDerivedDataKey();
		TestNotEqual(TEXT("Legacy override DDC key differs from default key"), LegacyOverrideKey, DefaultKey);
		TestNotEqual(TEXT("Direct override DDC key differs from default key"), DirectOverrideKey, DefaultKey);
		TestNotEqual(TEXT("Legacy and direct override DDC keys differ"), LegacyOverrideKey, DirectOverrideKey);
	}

	// Now build via the direct path (driven by BuildVersion >= DirectMeshDescriptionConversion).
	RebuildAndWait(*SkeletalMesh);

	TSet<FWireLine> DirectWireLines;
	TestTrue(TEXT("The wireframe of the directly built mesh is consistent with its sections"), GetPolygonWireframe(SkeletalMesh->GetImportedModel()->LODModels[0], DirectWireLines));

	AddInfo(FString::Printf(TEXT("%d wire lines, %d when built directly"), ExpectedWireLines.Num(), DirectWireLines.Num()));
	TestEqual(TEXT("Wire lines missing from the directly built mesh"), ExpectedWireLines.Difference(DirectWireLines).Num(), 0);
	TestEqual(TEXT("Wire lines only on the directly built mesh"), DirectWireLines.Difference(ExpectedWireLines).Num(), 0);

	// The reducer makes what is left of each source polygon a polygon again, so a reduced LOD has outlines too.
	constexpr int32 NumLODs = 2;
	constexpr bool bRegenerateEvenIfImported = true;
	constexpr bool bGenerateBaseLOD = false;
	FLODUtilities::RegenerateLOD(SkeletalMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumLODs, bRegenerateEvenIfImported, bGenerateBaseLOD);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	if (!TestEqual(TEXT("LOD count"), SkeletalMesh->GetLODNum(), NumLODs))
	{
		return false;
	}

	FSkeletalMeshLODInfo* ReducedLODInfo = SkeletalMesh->GetLODInfo(1);
	ReducedLODInfo->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
	ReducedLODInfo->ReductionSettings.NumOfTrianglesPercentage = 0.5f;
	ReducedLODInfo->ReductionSettings.BaseLOD = 0;
	RebuildAndWait(*SkeletalMesh);

	const int32 NumReducedTriangles = GetNumLODTriangles(*SkeletalMesh, 1);
	TSet<FWireLine> ReducedWireLines;
	TestTrue(TEXT("The wireframe of the reduced LOD is consistent with its sections"), GetPolygonWireframe(SkeletalMesh->GetImportedModel()->LODModels[1], ReducedWireLines));

	AddInfo(FString::Printf(TEXT("The reduced LOD has %d wire lines and %d triangles"), ReducedWireLines.Num(), NumReducedTriangles));
	TestTrue(TEXT("The reduced LOD is reduced"), NumReducedTriangles < GetNumLODTriangles(*SkeletalMesh, 0));
	TestTrue(TEXT("The reduced LOD has a polygon wireframe"), !ReducedWireLines.IsEmpty());

	return true;
}

namespace SkeletalSimplifier::Tests
{
	// Verifies that FSkeletalMeshLODModel::VertexToVertexInstanceMap and MeshToImportVertexMap map every vertex
	// returned by GetVertices() back to a valid element in SourceMeshDescription, preserving the instance->vertex
	// relationship. When bCheckExactAttributes is true (unreduced LODs), also checks that position, UVs, and color match.
	static bool VerifyLODModelVertexMaps(
		FAutomationTestBase& Test,
		const FString& Label,
		const FSkeletalMeshLODModel& LODModel,
		const FMeshDescription& SourceMeshDescription,
		const bool bCheckExactAttributes)
	{
		TArray<FSoftSkinVertex> Vertices;
		LODModel.GetVertices(Vertices);

		const int32 NumVertices = Vertices.Num();
		bool bOk = true;
		bOk &= Test.TestTrue(*FString::Printf(TEXT("%s: has vertices"), *Label), NumVertices > 0);
		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: VertexToVertexInstanceMap size matches GetVertices()"), *Label),
			LODModel.VertexToVertexInstanceMap.Num(), NumVertices);
		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: MeshToImportVertexMap size matches GetVertices()"), *Label),
			LODModel.MeshToImportVertexMap.Num(), NumVertices);

		if (!bOk)
		{
			return false;
		}

		const FSkeletalMeshConstAttributes SourceAttributes(SourceMeshDescription);
		const TVertexAttributesConstRef<FVector3f> SourcePositions = SourceAttributes.GetVertexPositions();
		const TVertexInstanceAttributesConstRef<FVector2f> SourceUVs = SourceAttributes.GetVertexInstanceUVs();
		const TVertexInstanceAttributesConstRef<FVector4f> SourceColors = SourceAttributes.GetVertexInstanceColors();
		const int32 NumUVChannels = SourceUVs.IsValid() ? FMath::Min<int32>(SourceUVs.GetNumChannels(), MAX_TEXCOORDS) : 0;

		int32 InvalidVertexIDs = 0;
		int32 InvalidInstanceIDs = 0;
		int32 MismatchedParents = 0;
		int32 PositionMismatches = 0;
		int32 UVMismatches = 0;
		int32 ColorMismatches = 0;
		int32 ExpectedMaxImportVertex = INDEX_NONE;

		for (int32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			const FVertexID SourceVertexID(LODModel.MeshToImportVertexMap[VertexIndex]);
			const FVertexInstanceID SourceInstanceID(LODModel.VertexToVertexInstanceMap[VertexIndex]);

			ExpectedMaxImportVertex = FMath::Max(ExpectedMaxImportVertex, SourceVertexID.GetValue());

			const bool bValidVert = SourceMeshDescription.Vertices().IsValid(SourceVertexID);
			const bool bValidInst = SourceMeshDescription.VertexInstances().IsValid(SourceInstanceID);
			if (!bValidVert)
			{
				++InvalidVertexIDs;
			}
			if (!bValidInst)
			{
				++InvalidInstanceIDs;
			}
			if (!bValidVert || !bValidInst)
			{
				continue;
			}

			if (SourceMeshDescription.GetVertexInstanceVertex(SourceInstanceID) != SourceVertexID)
			{
				++MismatchedParents;
			}

			if (bCheckExactAttributes)
			{
				const FSoftSkinVertex& RenderVert = Vertices[VertexIndex];
				if (!RenderVert.Position.Equals(SourcePositions[SourceVertexID], UE_KINDA_SMALL_NUMBER))
				{
					++PositionMismatches;
				}
				for (int32 UVIndex = 0; UVIndex < NumUVChannels; ++UVIndex)
				{
					if (!RenderVert.UVs[UVIndex].Equals(SourceUVs.Get(SourceInstanceID, UVIndex), UE_KINDA_SMALL_NUMBER))
					{
						++UVMismatches;
						break;
					}
				}
				if (SourceColors.IsValid())
				{
					const FColor ExpectedColor = FLinearColor(SourceColors[SourceInstanceID]).ToFColor(/*bSRGB*/ false);
					if (RenderVert.Color != ExpectedColor)
					{
						++ColorMismatches;
					}
				}
			}
		}

		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: invalid MeshToImportVertexMap IDs"), *Label), InvalidVertexIDs, 0);
		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: invalid VertexToVertexInstanceMap IDs"), *Label), InvalidInstanceIDs, 0);
		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: instance->vertex parent mismatches"), *Label), MismatchedParents, 0);
		bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: MaxImportVertex matches max(MeshToImportVertexMap)"), *Label),
			LODModel.MaxImportVertex, ExpectedMaxImportVertex);

		if (bCheckExactAttributes)
		{
			bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: position mismatches"), *Label), PositionMismatches, 0);
			bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: UV mismatches"), *Label), UVMismatches, 0);
			bOk &= Test.TestEqual(*FString::Printf(TEXT("%s: color mismatches"), *Label), ColorMismatches, 0);
		}

		return bOk;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectBuildVertexMapsTest, "System.SkeletalMeshReduction.DirectBuildVertexMaps", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectBuildVertexMapsTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	// 1. Unreduced direct build (also verify DDC round-trip preserves VertexToVertexInstanceMap and MeshToImportVertexMap).
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("Unreduced: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}
		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);
		if (!TestTrue(TEXT("Unreduced: uses direct conversion"), SkeletalMesh->ShouldUseDirectConversion()))
		{
			return false;
		}

		RebuildAndWait(*SkeletalMesh);
		VerifyLODModelVertexMaps(*this, TEXT("Unreduced"), SkeletalMesh->GetImportedModel()->LODModels[0], *SourceMD, /*bCheckExactAttributes*/ true);

		// Reload from DDC (without invalidating the DDC GUID) to verify serialization of VertexToVertexInstanceMap.
		const TArray<int32> BuiltVertToInst = SkeletalMesh->GetImportedModel()->LODModels[0].VertexToVertexInstanceMap;
		const TArray<int32> BuiltVertToImport = SkeletalMesh->GetImportedModel()->LODModels[0].MeshToImportVertexMap;
		SkeletalMesh->ReleaseResources();
		SkeletalMesh->ReleaseResourcesFence.Wait();
		SkeletalMesh->Build();
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
		TestEqual(TEXT("DDC round-trip: VertexToVertexInstanceMap preserved"),
			SkeletalMesh->GetImportedModel()->LODModels[0].VertexToVertexInstanceMap, BuiltVertToInst);
		TestEqual(TEXT("DDC round-trip: MeshToImportVertexMap preserved"),
			SkeletalMesh->GetImportedModel()->LODModels[0].MeshToImportVertexMap, BuiltVertToImport);
	}

	// 2. Sparse FMeshDescription (deleted polygons/vertices/instances leaving holes in element IDs, plus MikkTSpace compaction).
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("Sparse: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}

		// Delete a handful of early polygons (and their orphaned vertices/instances/edges) to create ID holes without compacting.
		TArray<FPolygonID> PolygonsToDelete;
		int32 PolyIdx = 0;
		for (const FPolygonID PolyID : SourceMD->Polygons().GetElementIDs())
		{
			if (PolyIdx < 20 && (PolyIdx % 2) == 0)
			{
				PolygonsToDelete.Add(PolyID);
			}
			++PolyIdx;
		}
		SourceMD->DeletePolygons(PolygonsToDelete);

		TestTrue(TEXT("Sparse: source mesh has holes (NeedsCompact)"), SourceMD->NeedsCompact());

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		// Force normal/tangent recomputation so MikkTSpace compacts its working copy while maps stay anchored to the sparse source mesh.
		SkeletalMesh->GetLODInfo(0)->BuildSettings.bRecomputeNormals = true;
		SkeletalMesh->GetLODInfo(0)->BuildSettings.bRecomputeTangents = true;
		RebuildAndWait(*SkeletalMesh);

		VerifyLODModelVertexMaps(*this, TEXT("Sparse"), SkeletalMesh->GetImportedModel()->LODModels[0], *SourceMD, /*bCheckExactAttributes*/ true);
	}

	// 3. Chunked / split sections (forced via r.SkeletalMesh.MaxBonesPerSectionOverride).
	{
		IConsoleVariable* MaxBonesCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkeletalMesh.MaxBonesPerSectionOverride"));
		if (!TestNotNull(TEXT("Chunked: MaxBonesPerSectionOverride CVar exists"), MaxBonesCVar))
		{
			return false;
		}
		const int32 PreviousMaxBones = MaxBonesCVar->GetInt();
		ON_SCOPE_EXIT
		{
			MaxBonesCVar->Set(PreviousMaxBones);
		};
		MaxBonesCVar->Set(16);

		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("Chunked: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}
		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		RebuildAndWait(*SkeletalMesh);

		const FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[0];
		bool bHasChunkedSection = false;
		for (const FSkelMeshSection& Section : LODModel.Sections)
		{
			if (Section.ChunkedParentSectionIndex != INDEX_NONE)
			{
				bHasChunkedSection = true;
				break;
			}
		}
		TestTrue(TEXT("Chunked: at least one section was split into chunks"), bHasChunkedSection);
		VerifyLODModelVertexMaps(*this, TEXT("Chunked"), LODModel, *SourceMD, /*bCheckExactAttributes*/ true);
	}

	// 4. In-place reduced LOD 0, generated LOD 1 (from LOD 0), and chained generated LOD 2 (from LOD 1).
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("Reduced: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}
		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		constexpr int32 NumReducedLODs = 3;
		FLODUtilities::RegenerateLOD(SkeletalMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumReducedLODs, /*bRegenerateEvenIfImported*/ true, /*bGenerateBaseLOD*/ false);
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
		if (!TestEqual(TEXT("Reduced: LOD count"), SkeletalMesh->GetLODNum(), NumReducedLODs))
		{
			return false;
		}

		constexpr float Percentages[NumReducedLODs] = { 0.8f, 0.4f, 0.5f };
		constexpr int32 BaseLODs[NumReducedLODs] = { 0, 0, 1 };
		for (int32 LODIndex = 0; LODIndex < NumReducedLODs; ++LODIndex)
		{
			FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
			LODInfo->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
			LODInfo->ReductionSettings.NumOfTrianglesPercentage = Percentages[LODIndex];
			LODInfo->ReductionSettings.BaseLOD = BaseLODs[LODIndex];
		}

		RebuildAndWait(*SkeletalMesh);

		for (int32 LODIndex = 0; LODIndex < NumReducedLODs; ++LODIndex)
		{
			const FString Label = FString::Printf(TEXT("Reduced LOD %d"), LODIndex);
			VerifyLODModelVertexMaps(*this, Label, SkeletalMesh->GetImportedModel()->LODModels[LODIndex], *SourceMD, /*bCheckExactAttributes*/ false);
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectLODMaterialMapTest, "System.SkeletalMeshReduction.DirectLODMaterialMap", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectLODMaterialMapTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	if (!TestNotNull(TEXT("LOD 0 has a mesh description"), SkeletalMesh->GetMeshDescription(0)))
	{
		return false;
	}

	// Add extra material slots so generated LOD sections can override to distinct slot indices.
	const int32 OverrideSlotLOD1 = SkeletalMesh->GetMaterials().Add(FSkeletalMaterial(nullptr, true, false, FName("OverrideLOD1"), FName("OverrideLOD1")));
	const int32 OverrideSlotLOD2 = SkeletalMesh->GetMaterials().Add(FSkeletalMaterial(nullptr, true, false, FName("OverrideLOD2"), FName("OverrideLOD2")));

	USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bUpdateBuildVersion = true;
	SkeletalMesh->CommitMeshDescription(0, CommitParams);

	constexpr int32 NumLODs = 3;
	FLODUtilities::RegenerateLOD(SkeletalMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumLODs, /*bRegenerateEvenIfImported*/ true, /*bGenerateBaseLOD*/ false);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	if (!TestEqual(TEXT("LOD count"), SkeletalMesh->GetLODNum(), NumLODs))
	{
		return false;
	}

	for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
	{
		FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
		LODInfo->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
		LODInfo->ReductionSettings.NumOfTrianglesPercentage = (LODIndex == 1) ? 0.5f : 0.25f;
		LODInfo->ReductionSettings.BaseLOD = 0;
	}
	RebuildAndWait(*SkeletalMesh);

	FSkeletalMeshModel* ImportedModel = SkeletalMesh->GetImportedModel();
	if (!TestTrue(TEXT("LOD 1 and LOD 2 have sections"), !ImportedModel->LODModels[1].Sections.IsEmpty() && !ImportedModel->LODModels[2].Sections.IsEmpty()))
	{
		return false;
	}

	// Case 1: Modern LODMaterialMap override (Section.MaterialIndex stays the base LOD's material index).
	FSkeletalMeshLODInfo* LOD1Info = SkeletalMesh->GetLODInfo(1);
	LOD1Info->LODMaterialMap.Init(INDEX_NONE, ImportedModel->LODModels[1].Sections.Num());
	LOD1Info->LODMaterialMap[0] = OverrideSlotLOD1;

	// Case 2: Legacy reconstructed LODMaterialMap override (PostLoadRecoverConvertLODModelsToMeshDescription
	// populates LODMaterialMap from a serialized generated LODModel whose Section.MaterialIndex was itself set
	// to the overridden slot index).
	FSkeletalMeshLODInfo* LOD2Info = SkeletalMesh->GetLODInfo(2);
	LOD2Info->LODMaterialMap.Init(INDEX_NONE, ImportedModel->LODModels[2].Sections.Num());
	LOD2Info->LODMaterialMap[0] = OverrideSlotLOD2;
	ImportedModel->LODModels[2].Sections[0].MaterialIndex = static_cast<uint16>(OverrideSlotLOD2);

	RebuildAndWait(*SkeletalMesh);

	TestTrue(TEXT("Modern generated LOD preserves LODMaterialMap"), LOD1Info->LODMaterialMap.IsValidIndex(0));
	if (LOD1Info->LODMaterialMap.IsValidIndex(0))
	{
		TestEqual(TEXT("Modern generated LOD keeps override slot"), LOD1Info->LODMaterialMap[0], OverrideSlotLOD1);
	}

	TestTrue(TEXT("Legacy reconstructed generated LOD preserves LODMaterialMap"), LOD2Info->LODMaterialMap.IsValidIndex(0));
	if (LOD2Info->LODMaterialMap.IsValidIndex(0))
	{
		TestEqual(TEXT("Legacy reconstructed generated LOD keeps override slot"), LOD2Info->LODMaterialMap[0], OverrideSlotLOD2);
	}

	// Case 3: Dropped base section on a generated LOD with explicit identity LODMaterialMap entries and preserved
	// UserSectionsData across rebuild and package save/reload.
	{
		const FString UniqueSuffix = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		const FString MountRoot = FString::Printf(TEXT("/DirectLODMaterialMapTest_%s/"), *UniqueSuffix);
		const FString MountDir = FPaths::AutomationTransientDir() / FString::Printf(TEXT("DirectLODMaterialMapTest_%s/"), *UniqueSuffix);
		IFileManager::Get().DeleteDirectory(*MountDir, /*RequireExists*/ false, /*Tree*/ true);
		IFileManager::Get().MakeDirectory(*MountDir, /*Tree*/ true);
		FPackageName::RegisterMountPoint(MountRoot, MountDir);
		ON_SCOPE_EXIT
		{
			FPackageName::UnRegisterMountPoint(MountRoot, MountDir);
			IFileManager::Get().DeleteDirectory(*MountDir, /*RequireExists*/ false, /*Tree*/ true);
		};

		const FString PackagePath = MountRoot + TEXT("SKM_DroppedSectionIdentityMap");
		const FString ObjectName = TEXT("SKM_DroppedSectionIdentityMap");
		const FString ObjectPath = PackagePath + TEXT(".") + ObjectName;
		const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());

		FString SavedDerivedDataKey;
		TArray<int32> ExpectedLOD1MaterialMap;
		int32 ExpectedLOD1UserSectionCount = 0;

		{
			UPackage* TempPackage = CreatePackage(*PackagePath);
			USkeletalMesh* TestMesh = Cast<USkeletalMesh>(StaticDuplicateObject(SourceMesh, TempPackage, *ObjectName));
			if (!TestNotNull(TEXT("DroppedSection: duplicated mesh into temp package"), TestMesh))
			{
				return false;
			}
			TestMesh->SetFlags(RF_Public | RF_Standalone);
			ON_SCOPE_EXIT
			{
				TestMesh->ClearFlags(RF_Standalone);
			};
			USkinnedAsset* TestSkinnedAssets[] = { TestMesh };
			FSkinnedAssetCompilingManager::Get().FinishCompilation(TestSkinnedAssets);

			FMeshDescription* LOD0Mesh = TestMesh->GetMeshDescription(0);
			if (!TestNotNull(TEXT("DroppedSection: LOD 0 has a mesh description"), LOD0Mesh))
			{
				return false;
			}

			// Split LOD 0 into 3 distinct material sections so excluding section 0 leaves 2 surviving sections {1, 2} on LOD 1.
			while (TestMesh->GetMaterials().Num() < 3)
			{
				const int32 NewSlotIndex = TestMesh->GetMaterials().Num();
				const FName SlotName(*FString::Printf(TEXT("ExtraSlot_%d"), NewSlotIndex));
				TestMesh->GetMaterials().Add(FSkeletalMaterial(nullptr, true, false, SlotName, SlotName));
			}

			{
				FSkeletalMeshAttributes MeshAttributes(*LOD0Mesh);
				TPolygonGroupAttributesRef<FName> GroupSlotNames = MeshAttributes.GetPolygonGroupMaterialSlotNames();
				while (LOD0Mesh->PolygonGroups().Num() < 3)
				{
					LOD0Mesh->CreatePolygonGroup();
				}
				TArray<FPolygonGroupID, TInlineAllocator<4>> GroupIDs;
				for (const FPolygonGroupID ExistingGroupID : LOD0Mesh->PolygonGroups().GetElementIDs())
				{
					if (GroupIDs.Num() < 3)
					{
						GroupSlotNames[ExistingGroupID] = TestMesh->GetMaterials()[GroupIDs.Num()].ImportedMaterialSlotName;
						GroupIDs.Add(ExistingGroupID);
					}
				}
				TArray<FPolygonID> AllPolygons;
				AllPolygons.Reserve(LOD0Mesh->Polygons().Num());
				for (const FPolygonID PolyID : LOD0Mesh->Polygons().GetElementIDs())
				{
					AllPolygons.Add(PolyID);
				}
				int32 PolyCounter = 0;
				for (const FPolygonID PolyID : AllPolygons)
				{
					const int32 TargetBucket = (PolyCounter < 24) ? 0 : ((PolyCounter % 2 == 0) ? 1 : 2);
					LOD0Mesh->SetPolygonPolygonGroup(PolyID, GroupIDs[TargetBucket]);
					++PolyCounter;
				}
			}

			TestMesh->CommitMeshDescription(0, CommitParams);

			FLODUtilities::RegenerateLOD(TestMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), /*NewLODCount*/ 2, /*bRegenerateEvenIfImported*/ true, /*bGenerateBaseLOD*/ false);
			FSkinnedAssetCompilingManager::Get().FinishCompilation(TestSkinnedAssets);

			FSkeletalMeshLODInfo* TestLOD0Info = TestMesh->GetLODInfo(0);
			FSkeletalMeshLODInfo* TestLOD1Info = TestMesh->GetLODInfo(1);
			TestLOD0Info->LODMaterialMap = { 0, 1, 2 };
			TestLOD1Info->LODMaterialMap = { 0, 1, 2 };
			TestLOD1Info->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
			TestLOD1Info->ReductionSettings.NumOfTrianglesPercentage = 0.8f;
			TestLOD1Info->ReductionSettings.BaseLOD = 0;
			RebuildAndWait(*TestMesh);

			FSkeletalMeshModel* TestModel = TestMesh->GetImportedModel();
			if (!TestEqual(TEXT("DroppedSection: initial LOD 0 section count"), TestModel->LODModels[0].Sections.Num(), 3)
				|| !TestEqual(TEXT("DroppedSection: initial LOD 1 section count"), TestModel->LODModels[1].Sections.Num(), 3))
			{
				return false;
			}

			// Give each LOD 1 UserSectionsData entry a distinct setting so we can verify surviving sections stay bound
			// to their original UserSectionsData keys {1, 2} (rather than shifting onto dropped key 0) across rebuilds and reload.
			TestModel->LODModels[1].UserSectionsData.FindOrAdd(0).bCastShadow = false;
			TestModel->LODModels[1].UserSectionsData.FindOrAdd(1).bCastShadow = true;
			TestModel->LODModels[1].UserSectionsData.FindOrAdd(2).bCastShadow = false;

			// Exclude section 0 after LOD 0 so LOD 1 drops MaterialIndex 0 while retaining all 3 UserSectionsData entries.
			TestModel->LODModels[0].Sections[0].GenerateUpToLodIndex = 0;
			TestModel->LODModels[0].UserSectionsData.FindOrAdd(0).GenerateUpToLodIndex = 0;
			RebuildAndWait(*TestMesh);

			ExpectedLOD1MaterialMap = { 1, 2 };
			ExpectedLOD1UserSectionCount = 3;
			TestEqual(TEXT("DroppedSection: LOD 1 has 2 surviving sections after exclusion"), TestModel->LODModels[1].Sections.Num(), 2);
			TestEqual(TEXT("DroppedSection: LOD 1 retains 3 UserSectionsData entries"), TestModel->LODModels[1].UserSectionsData.Num(), ExpectedLOD1UserSectionCount);
			TestEqual(TEXT("DroppedSection: LOD 1 keeps identity LODMaterialMap {1, 2} after first rebuild"), TestLOD1Info->LODMaterialMap, ExpectedLOD1MaterialMap);
			if (TestModel->LODModels[1].Sections.Num() == 2)
			{
				TestEqual(TEXT("DroppedSection: LOD 1 section 0 keeps OriginalDataSectionIndex 1 after first rebuild"), TestModel->LODModels[1].Sections[0].OriginalDataSectionIndex, 1);
				TestEqual(TEXT("DroppedSection: LOD 1 section 1 keeps OriginalDataSectionIndex 2 after first rebuild"), TestModel->LODModels[1].Sections[1].OriginalDataSectionIndex, 2);
			}

			// A second rebuild must keep the exact same identity LODMaterialMap, UserSectionsData count, section key bindings,
			// and LODModel DDC ID, with pre-build DerivedDataKey matching post-build GetDerivedDataKey().
			const FString LODModelIdBeforeSecondRebuild = TestModel->GetLODModelIdString();
			RebuildAndWait(*TestMesh);
			const FString LODModelIdAfterSecondRebuild = TestModel->GetLODModelIdString();
			const FString KeyAfterSecondRebuild = TestMesh->GetDerivedDataKey();

			TestEqual(TEXT("DroppedSection: LOD 1 keeps identity LODMaterialMap {1, 2} on second rebuild"), TestLOD1Info->LODMaterialMap, ExpectedLOD1MaterialMap);
			TestEqual(TEXT("DroppedSection: LOD 1 UserSectionsData count does not grow on second rebuild"), TestModel->LODModels[1].UserSectionsData.Num(), ExpectedLOD1UserSectionCount);
			if (TestModel->LODModels[1].Sections.Num() == 2)
			{
				TestEqual(TEXT("DroppedSection: LOD 1 section 0 keeps OriginalDataSectionIndex 1 on second rebuild"), TestModel->LODModels[1].Sections[0].OriginalDataSectionIndex, 1);
				TestEqual(TEXT("DroppedSection: LOD 1 section 1 keeps OriginalDataSectionIndex 2 on second rebuild"), TestModel->LODModels[1].Sections[1].OriginalDataSectionIndex, 2);
				TestTrue(TEXT("DroppedSection: LOD 1 section 0 keeps bCastShadow=true on second rebuild"), TestModel->LODModels[1].UserSectionsData.FindChecked(1).bCastShadow);
				TestFalse(TEXT("DroppedSection: LOD 1 section 1 keeps bCastShadow=false on second rebuild"), TestModel->LODModels[1].UserSectionsData.FindChecked(2).bCastShadow);
			}
			TestEqual(TEXT("DroppedSection: GetLODModelIdString is stable across rebuild"), LODModelIdAfterSecondRebuild, LODModelIdBeforeSecondRebuild);
			if (TestNotNull(TEXT("DroppedSection: RenderData exists after second rebuild"), TestMesh->GetResourceForRendering()))
			{
				TestEqual(TEXT("DroppedSection: pre-build and post-build DDC keys match"), KeyAfterSecondRebuild, TestMesh->GetResourceForRendering()->DerivedDataKey);
			}

			SavedDerivedDataKey = KeyAfterSecondRebuild;
			TempPackage->MarkAsFullyLoaded();
			if (!TestTrue(TEXT("DroppedSection: temp package saves"), UPackage::SavePackage(TempPackage, TestMesh, *PackageFilename, FSavePackageArgs())))
			{
				return false;
			}
		}

		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		if (!TestNull(TEXT("DroppedSection: temp package collected before reload"), FindObject<UPackage>(nullptr, *PackagePath)))
		{
			return false;
		}

		USkeletalMesh* ReloadedMesh = LoadObject<USkeletalMesh>(nullptr, *ObjectPath);
		if (!TestNotNull(TEXT("DroppedSection: saved mesh reloads"), ReloadedMesh))
		{
			return false;
		}
		ON_SCOPE_EXIT
		{
			ReloadedMesh->ClearFlags(RF_Standalone);
		};
		USkinnedAsset* ReloadedAssets[] = { ReloadedMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(ReloadedAssets);

		TestEqual(TEXT("DroppedSection: reloaded mesh preserves saved DDC key"), ReloadedMesh->GetDerivedDataKey(), SavedDerivedDataKey);
		const FSkeletalMeshLODModel& ReloadedLOD1Model = ReloadedMesh->GetImportedModel()->LODModels[1];
		TestEqual(TEXT("DroppedSection: reloaded LOD 1 preserves 3 UserSectionsData entries across PostLoad"),
			ReloadedLOD1Model.UserSectionsData.Num(), ExpectedLOD1UserSectionCount);
		if (ReloadedLOD1Model.Sections.Num() == 2)
		{
			TestEqual(TEXT("DroppedSection: reloaded LOD 1 section 0 keeps OriginalDataSectionIndex 1"), ReloadedLOD1Model.Sections[0].OriginalDataSectionIndex, 1);
			TestEqual(TEXT("DroppedSection: reloaded LOD 1 section 1 keeps OriginalDataSectionIndex 2"), ReloadedLOD1Model.Sections[1].OriginalDataSectionIndex, 2);
		}
		TestEqual(TEXT("DroppedSection: reloaded LOD 1 preserves identity LODMaterialMap {1, 2}"),
			ReloadedMesh->GetLODInfo(1)->LODMaterialMap, ExpectedLOD1MaterialMap);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectBuildNormalsAndCacheOrderTest, "System.SkeletalMeshReduction.DirectBuildNormalsAndCacheOrder", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectBuildNormalsAndCacheOrderTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	// 1. Cache-optimized vertex reordering: vertices in each section must appear in first-use order of the index buffer,
	//    and all per-vertex maps / wireframe edges must stay consistent with SoftVertices.
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("CacheOrder: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}
		PolygonizeIntoQuads(*SourceMD);

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);
		RebuildAndWait(*SkeletalMesh);

		const FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[0];
		for (int32 SectionIdx = 0; SectionIdx < LODModel.Sections.Num(); ++SectionIdx)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIdx];
			uint32 MaxSeen = 0;
			bool bHaveSeen = false;
			bool bInFirstUseOrder = true;
			for (uint32 TriCorner = 0; TriCorner < Section.NumTriangles * 3; ++TriCorner)
			{
				const uint32 LocalVertIdx = LODModel.IndexBuffer[Section.BaseIndex + TriCorner] - Section.BaseVertexIndex;
				if (!bHaveSeen)
				{
					bInFirstUseOrder &= (LocalVertIdx == 0);
					MaxSeen = LocalVertIdx;
					bHaveSeen = true;
				}
				else if (LocalVertIdx > MaxSeen)
				{
					bInFirstUseOrder &= (LocalVertIdx == MaxSeen + 1);
					MaxSeen = LocalVertIdx;
				}
			}
			TestTrue(FString::Printf(TEXT("CacheOrder: section %d vertices are in first-use order of the cache-optimized index buffer"), SectionIdx), bInFirstUseOrder);
		}
		VerifyLODModelVertexMaps(*this, TEXT("CacheOrder"), LODModel, *SourceMD, /*bCheckExactAttributes*/ true);
	}

	// 2. Partial invalid normals with bRecomputeNormals = false: valid authored normals must be preserved
	//    while the single zeroed normal is repaired.
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("PartialInvalidNormals: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*SourceMD);
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		FVertexInstanceID ZeroedInstanceID(INDEX_NONE);
		const FVector3f AuthoredNormal(1.0f, 0.0f, 0.0f);
		for (const FVertexInstanceID InstanceID : SourceMD->VertexInstances().GetElementIDs())
		{
			if (ZeroedInstanceID == INDEX_NONE)
			{
				Normals[InstanceID] = FVector3f::ZeroVector;
				ZeroedInstanceID = InstanceID;
			}
			else
			{
				Normals[InstanceID] = AuthoredNormal;
			}
		}

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(0);
		LODInfo->BuildSettings.bRecomputeNormals = false;
		LODInfo->BuildSettings.bRecomputeTangents = true;
		RebuildAndWait(*SkeletalMesh);

		const FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[0];
		int32 PreservedCount = 0;
		int32 RepairedCount = 0;
		for (const FSkelMeshSection& Section : LODModel.Sections)
		{
			for (int32 LocalVertIdx = 0; LocalVertIdx < Section.SoftVertices.Num(); ++LocalVertIdx)
			{
				const int32 GlobalVertIdx = Section.BaseVertexIndex + LocalVertIdx;
				const FVector3f& BuiltNormal = Section.SoftVertices[LocalVertIdx].TangentZ;
				if (LODModel.VertexToVertexInstanceMap[GlobalVertIdx] == ZeroedInstanceID.GetValue())
				{
					if (!BuiltNormal.IsNearlyZero() && !BuiltNormal.ContainsNaN())
					{
						++RepairedCount;
					}
				}
				else if (BuiltNormal.Equals(AuthoredNormal, 1e-2f))
				{
					++PreservedCount;
				}
			}
		}
		TestTrue(TEXT("PartialInvalidNormals: zeroed normal was repaired"), RepairedCount > 0);
		TestEqual(TEXT("PartialInvalidNormals: all non-zero authored normals were preserved"), PreservedCount, LODModel.NumVertices - RepairedCount);
	}

	// 3. Authored morph target normal deltas with missing base normals: custom morph normal deltas must be
	//    preserved when base normals are computed from geometry rather than overwriting existing authored normals.
	{
		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("CustomMorphNormals: LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*SourceMD);
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		for (const FVertexInstanceID InstanceID : SourceMD->VertexInstances().GetElementIDs())
		{
			Normals[InstanceID] = FVector3f::ZeroVector;
		}

		const FName MorphName(TEXT("CustomNormalMorph"));
		Attributes.RegisterMorphTargetAttribute(MorphName, /*bIncludeNormals*/ true);
		TVertexAttributesRef<FVector3f> MorphPosDeltas = Attributes.GetVertexMorphPositionDelta(MorphName);
		TVertexInstanceAttributesRef<FVector3f> MorphNormalDeltas = Attributes.GetVertexInstanceMorphNormalDelta(MorphName);
		const FVector3f CustomNormalDelta(0.0f, 0.0f, 0.5f);
		for (const FVertexID VertexID : SourceMD->Vertices().GetElementIDs())
		{
			MorphPosDeltas[VertexID] = FVector3f(1.0f, 0.0f, 0.0f);
		}
		for (const FVertexInstanceID InstanceID : SourceMD->VertexInstances().GetElementIDs())
		{
			MorphNormalDeltas[InstanceID] = CustomNormalDelta;
		}

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(0);
		LODInfo->BuildSettings.bRecomputeNormals = true;
		LODInfo->BuildSettings.bRecomputeTangents = true;
		RebuildAndWait(*SkeletalMesh);

		const FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[0];
		const FMorphTargetLODModel* MorphLODModel = LODModel.MorphTargets.Find(MorphName);
		if (TestNotNull(TEXT("CustomMorphNormals: morph target exists on LOD 0"), MorphLODModel))
		{
			TestTrue(TEXT("CustomMorphNormals: morph target has deltas"), !MorphLODModel->Vertices.IsEmpty());
			int32 MatchingNormals = 0;
			for (const FMorphTargetDelta& Delta : MorphLODModel->Vertices)
			{
				if (Delta.TangentZDelta.Equals(CustomNormalDelta, 1e-2f))
				{
					++MatchingNormals;
				}
			}
			TestEqual(TEXT("CustomMorphNormals: authored morph normal deltas were preserved"), MatchingNormals, MorphLODModel->Vertices.Num());
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshDirectBuildMorphTargetsTest, "System.SkeletalMeshReduction.DirectBuildMorphTargets", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshDirectBuildMorphTargetsTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
	if (!TestNotNull(TEXT("LOD 0 has a mesh description"), SourceMD))
	{
		return false;
	}

	const FName ActiveMorphName("DirectMorph_Active");
	const FName SecondMorphName("DirectMorph_Secondary");
	const FName EmptyMorphName("DirectMorph_Zero");

	{
		FSkeletalMeshAttributes Attributes(*SourceMD);
		Attributes.Register();
		Attributes.RegisterMorphTargetAttribute(ActiveMorphName, /*bIncludeNormals*/ true);
		Attributes.RegisterMorphTargetAttribute(SecondMorphName, /*bIncludeNormals*/ false);
		Attributes.RegisterMorphTargetAttribute(EmptyMorphName, /*bIncludeNormals*/ false);

		TVertexAttributesRef<FVector3f> ActivePos = Attributes.GetVertexMorphPositionDelta(ActiveMorphName);
		TVertexInstanceAttributesRef<FVector3f> ActiveNorm = Attributes.GetVertexInstanceMorphNormalDelta(ActiveMorphName);
		TVertexAttributesRef<FVector3f> SecondPos = Attributes.GetVertexMorphPositionDelta(SecondMorphName);
		TVertexAttributesRef<FVector3f> ZeroPos = Attributes.GetVertexMorphPositionDelta(EmptyMorphName);
		const TVertexInstanceAttributesConstRef<FVector3f> BaseNormals = Attributes.GetVertexInstanceNormals();

		for (const FVertexID VertexID : SourceMD->Vertices().GetElementIDs())
		{
			ActivePos[VertexID] = FVector3f(3.0f, -2.0f, 5.0f);
			SecondPos[VertexID] = (VertexID.GetValue() % 2 == 0) ? FVector3f(0.0f, 4.0f, 0.0f) : FVector3f::ZeroVector;
			ZeroPos[VertexID] = FVector3f::ZeroVector;

			for (const FVertexInstanceID InstanceID : SourceMD->GetVertexVertexInstanceIDs(VertexID))
			{
				const FVector3f UnitBase = BaseNormals[InstanceID].GetSafeNormal();
				const FVector3f Perturbed = (UnitBase + FVector3f(0.0f, 0.0f, 0.35f)).GetSafeNormal();
				ActiveNorm[InstanceID] = Perturbed - UnitBase;
			}
		}
	}

	USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
	CommitParams.bUpdateMorphTargets = true;
	CommitParams.bUpdateBuildVersion = true;
	SkeletalMesh->CommitMeshDescription(0, CommitParams);

	if (!TestTrue(TEXT("The mesh uses direct conversion"), SkeletalMesh->ShouldUseDirectConversion()))
	{
		return false;
	}

	constexpr bool bRegenerateEvenIfImported = true;
	constexpr bool bGenerateBaseLOD = false;
	FLODUtilities::RegenerateLOD(SkeletalMesh, GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumTestLODs, bRegenerateEvenIfImported, bGenerateBaseLOD);
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	if (!TestEqual(TEXT("LOD count"), SkeletalMesh->GetLODNum(), NumTestLODs))
	{
		return false;
	}

	// LOD 0: reduced in place; LOD 1: generated from LOD 0 (bRemapMorphTargets=true);
	// LOD 2: chained from LOD 1 (bRemapMorphTargets=true); LOD 3: generated from LOD 0 (bRemapMorphTargets=false).
	constexpr float TrianglePercentages[NumTestLODs] = { 0.8f, 0.4f, 0.5f, 0.25f };
	constexpr int32 BaseLODIndices[NumTestLODs] = { 0, 0, 1, 0 };
	constexpr bool bRemapMorphs[NumTestLODs] = { true, true, true, false };
	for (int32 LODIndex = 0; LODIndex < NumTestLODs; ++LODIndex)
	{
		FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex);
		LODInfo->ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
		LODInfo->ReductionSettings.NumOfTrianglesPercentage = TrianglePercentages[LODIndex];
		LODInfo->ReductionSettings.BaseLOD = BaseLODIndices[LODIndex];
		LODInfo->ReductionSettings.bRemapMorphTargets = bRemapMorphs[LODIndex];
	}

	RebuildAndWait(*SkeletalMesh);

	const TConstArrayView<FName> BuiltNames = SkeletalMesh->GetMorphTargetNames();
	const int32 ActiveMorphIndex = SkeletalMesh->FindMorphTargetIndex(ActiveMorphName);
	const int32 SecondMorphIndex = SkeletalMesh->FindMorphTargetIndex(SecondMorphName);
	const int32 ZeroMorphIndex = SkeletalMesh->FindMorphTargetIndex(EmptyMorphName);
	TestEqual(TEXT("Registered SourceModel morph target count on mesh"), BuiltNames.Num(), 3);
	TestTrue(TEXT("Active morph is present"), ActiveMorphIndex != INDEX_NONE);
	TestTrue(TEXT("Secondary morph without authored normals is present"), SecondMorphIndex != INDEX_NONE);
	TestTrue(TEXT("SourceModel-registered all-zero morph retains slot index"), ZeroMorphIndex != INDEX_NONE);

	const FSkeletalMeshModel* SkelModel = SkeletalMesh->GetImportedModel();
	const FSkeletalMeshRenderData* RenderData = SkeletalMesh->GetResourceForRendering();
	if (!TestNotNull(TEXT("RenderData exists"), RenderData) || !TestEqual(TEXT("RenderData LOD count"), RenderData->LODRenderData.Num(), NumTestLODs))
	{
		return false;
	}

	for (int32 LODIndex = 0; LODIndex < 3; ++LODIndex)
	{
		const FSkeletalMeshLODModel& LODModel = SkelModel->LODModels[LODIndex];
		const FMorphTargetLODModel* ActiveModel = LODModel.MorphTargets.Find(ActiveMorphName);
		const FMorphTargetLODModel* SecondModel = LODModel.MorphTargets.Find(SecondMorphName);
		TestNotNull(*FString::Printf(TEXT("LOD %d has ActiveMorph on LODModel"), LODIndex), ActiveModel);
		TestNotNull(*FString::Printf(TEXT("LOD %d has SecondMorph on LODModel"), LODIndex), SecondModel);
		TestFalse(*FString::Printf(TEXT("LOD %d omits all-zero morph from LODModel.MorphTargets"), LODIndex), LODModel.MorphTargets.Contains(EmptyMorphName));
		if (ActiveModel)
		{
			TestTrue(*FString::Printf(TEXT("LOD %d ActiveMorph has deltas"), LODIndex), !ActiveModel->Vertices.IsEmpty());
			TestEqual(*FString::Printf(TEXT("LOD %d ActiveMorph bGeneratedByEngine"), LODIndex), ActiveModel->bGeneratedByEngine, LODIndex > 0);
		}

		const FSkeletalMeshLODRenderData& LODRender = RenderData->LODRenderData[LODIndex];
		TestEqual(*FString::Printf(TEXT("LOD %d MorphTargetMetadata count"), LODIndex), LODRender.MorphTargetMetadata.Num(), BuiltNames.Num());
		if (ActiveMorphIndex != INDEX_NONE && SecondMorphIndex != INDEX_NONE && ZeroMorphIndex != INDEX_NONE)
		{
			TestTrue(*FString::Printf(TEXT("LOD %d ActiveMorph has render metadata"), LODIndex), LODRender.HasMorphTargetData(ActiveMorphIndex));
			TestTrue(*FString::Printf(TEXT("LOD %d SecondMorph has render metadata"), LODIndex), LODRender.HasMorphTargetData(SecondMorphIndex));
			TestFalse(*FString::Printf(TEXT("LOD %d ZeroMorph has empty render metadata"), LODIndex), LODRender.HasMorphTargetData(ZeroMorphIndex));
			if (static_cast<uint32>(ZeroMorphIndex) < LODRender.MorphTargetVertexInfoBuffers.GetNumMorphs())
			{
				TestEqual(*FString::Printf(TEXT("LOD %d ZeroMorph has 0 batches"), LODIndex), LODRender.MorphTargetVertexInfoBuffers.GetNumBatches(static_cast<uint32>(ZeroMorphIndex)), 0u);
			}
		}
		TestTrue(*FString::Printf(TEXT("LOD %d morph buffer initialized with batches"), LODIndex), LODRender.MorphTargetVertexInfoBuffers.GetNumBatches() > 0);
	}

	TestEqual(TEXT("LOD 3 (bRemapMorphTargets=false) has empty LODModel.MorphTargets"), SkelModel->LODModels[3].MorphTargets.Num(), 0);
	TestEqual(TEXT("LOD 3 (bRemapMorphTargets=false) has 0 morph batches"), RenderData->LODRenderData[3].MorphTargetVertexInfoBuffers.GetNumBatches(), 0u);

	// Warm DDC reload round-trip without invalidating DDC GUID.
	const FMorphTargetLODModel* BuiltLOD1Active = SkelModel->LODModels[1].MorphTargets.Find(ActiveMorphName);
	const FMorphTargetLODModel* BuiltLOD2Second = SkelModel->LODModels[2].MorphTargets.Find(SecondMorphName);
	if (!TestNotNull(TEXT("LOD 1 ActiveMorph exists before DDC round-trip"), BuiltLOD1Active)
		|| !TestNotNull(TEXT("LOD 2 SecondMorph exists before DDC round-trip"), BuiltLOD2Second))
	{
		return false;
	}
	const int32 BuiltLOD1ActiveDeltas = BuiltLOD1Active->Vertices.Num();
	const int32 BuiltLOD2SecondDeltas = BuiltLOD2Second->Vertices.Num();
	SkeletalMesh->ReleaseResources();
	SkeletalMesh->ReleaseResourcesFence.Wait();
	SkeletalMesh->Build();
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	TestEqual(TEXT("DDC round-trip preserves MorphTargetNames"), SkeletalMesh->GetMorphTargetNames().Num(), 3);
	TestFalse(TEXT("DDC round-trip keeps all-zero morph out of LOD 0 MorphTargets"),
		SkeletalMesh->GetImportedModel()->LODModels[0].MorphTargets.Contains(EmptyMorphName));
	const FMorphTargetLODModel* ReloadedLOD1Active = SkeletalMesh->GetImportedModel()->LODModels[1].MorphTargets.Find(ActiveMorphName);
	const FMorphTargetLODModel* ReloadedLOD2Second = SkeletalMesh->GetImportedModel()->LODModels[2].MorphTargets.Find(SecondMorphName);
	if (TestNotNull(TEXT("LOD 1 ActiveMorph exists after DDC round-trip"), ReloadedLOD1Active))
	{
		TestEqual(TEXT("DDC round-trip preserves LOD 1 ActiveMorph delta count"), ReloadedLOD1Active->Vertices.Num(), BuiltLOD1ActiveDeltas);
	}
	if (TestNotNull(TEXT("LOD 2 SecondMorph exists after DDC round-trip"), ReloadedLOD2Second))
	{
		TestEqual(TEXT("DDC round-trip preserves LOD 2 SecondMorph delta count"), ReloadedLOD2Second->Vertices.Num(), BuiltLOD2SecondDeltas);
	}
	TestEqual(TEXT("DDC round-trip keeps LOD 3 morphs empty"), SkeletalMesh->GetImportedModel()->LODModels[3].MorphTargets.Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshMorphNormalsDegenerateTopologyTest, "System.SkeletalMeshReduction.MorphNormalsDegenerateTopology", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshMorphNormalsDegenerateTopologyTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	// 1. Collapsed-vertex degenerate triangle sharing a smooth edge with a valid triangle, plus an isolated all-degenerate triangle:
	//    neither Full nor Fill mode may assert on TriInfoMap lookups, and separating the degenerate vertex in the morph must not
	//    pollute the valid neighbor's morphed normal.
	{
		auto BuildQuadMesh = [](FMeshDescription& OutMesh, bool bAddDegenerateTriangles)
		{
			FSkeletalMeshAttributes Attributes(OutMesh);
			Attributes.Register();
			TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
			TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
			UVs.SetNumChannels(1);

			const FVector3f QuadPositions[4] =
			{
				FVector3f(0.0f, 0.0f, 0.0f),
				FVector3f(0.0f, 10.0f, 0.0f),
				FVector3f(10.0f, 0.0f, 0.0f),
				FVector3f(10.0f, 10.0f, 0.0f)
			};

			FVertexID QuadVertices[4];
			for (int32 Index = 0; Index < 4; ++Index)
			{
				QuadVertices[Index] = OutMesh.CreateVertex();
				Positions[QuadVertices[Index]] = QuadPositions[Index];
			}

			const FPolygonGroupID PolygonGroupID = OutMesh.CreatePolygonGroup();
			auto AddTriangle = [&OutMesh, &UVs, PolygonGroupID](FVertexID V0, FVertexID V1, FVertexID V2)
			{
				FVertexInstanceID Instances[3] =
				{
					OutMesh.CreateVertexInstance(V0),
					OutMesh.CreateVertexInstance(V1),
					OutMesh.CreateVertexInstance(V2)
				};
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					UVs.Set(Instances[Corner], 0, FVector2f::ZeroVector);
				}
				OutMesh.CreateTriangle(PolygonGroupID, Instances);
			};

			AddTriangle(QuadVertices[0], QuadVertices[1], QuadVertices[2]);
			AddTriangle(QuadVertices[2], QuadVertices[1], QuadVertices[3]);

			if (bAddDegenerateTriangles)
			{
				// Shares smooth edge (QuadVertices[0], QuadVertices[1]) with the first triangle while CollapsedVert coincides with QuadVertices[1].
				const FVertexID CollapsedVert = OutMesh.CreateVertex();
				Positions[CollapsedVert] = QuadPositions[1];
				AddTriangle(QuadVertices[0], QuadVertices[1], CollapsedVert);

				// Isolated vertex neighborhood whose incident triangles are all base-pose degenerate.
				const FVertexID IsoV0 = OutMesh.CreateVertex();
				const FVertexID IsoV1 = OutMesh.CreateVertex();
				const FVertexID IsoV2 = OutMesh.CreateVertex();
				Positions[IsoV0] = FVector3f(50.0f, 0.0f, 0.0f);
				Positions[IsoV1] = FVector3f(50.0f, 0.0f, 0.0f);
				Positions[IsoV2] = FVector3f(60.0f, 0.0f, 0.0f);
				AddTriangle(IsoV0, IsoV1, IsoV2);
			}

			FStaticMeshOperations::ComputeTriangleTangentsAndNormals(OutMesh, 0.0f);
			FStaticMeshOperations::ComputeTangentsAndNormals(OutMesh, EComputeNTBsFlags::Normals | EComputeNTBsFlags::WeightedNTBs);

			const FName FullMorphName("DegenerateFullMorph");
			const FName FillMorphName("DegenerateFillMorph");
			Attributes.RegisterMorphTargetAttribute(FullMorphName, /*bIncludeNormals*/ false);
			Attributes.RegisterMorphTargetAttribute(FillMorphName, /*bIncludeNormals*/ true);

			TVertexAttributesRef<FVector3f> FullPos = Attributes.GetVertexMorphPositionDelta(FullMorphName);
			TVertexAttributesRef<FVector3f> FillPos = Attributes.GetVertexMorphPositionDelta(FillMorphName);
			TVertexInstanceAttributesRef<FVector3f> FillNorm = Attributes.GetVertexInstanceMorphNormalDelta(FillMorphName);
			const TVertexInstanceAttributesConstRef<FVector3f> BaseNormals = Attributes.GetVertexInstanceNormals();

			FullPos[QuadVertices[2]] = FVector3f(0.0f, 0.0f, 5.0f);
			FillPos[QuadVertices[2]] = FVector3f(0.0f, 0.0f, 5.0f);
			if (bAddDegenerateTriangles)
			{
				// Separate the collapsed vertex in the morph to verify base-pose degenerate triangles stay excluded from morphed face normals.
				FullPos[FVertexID(4)] = FVector3f(0.0f, -10.0f, 7.0f);
				FillPos[FVertexID(4)] = FVector3f(0.0f, -10.0f, 7.0f);
				FullPos[FVertexID(5)] = FVector3f(0.0f, 0.0f, 3.0f);
				FillPos[FVertexID(5)] = FVector3f(0.0f, 0.0f, 3.0f);
			}

			for (const FVertexInstanceID InstanceID : OutMesh.VertexInstances().GetElementIDs())
			{
				// Cancels BaseNormal so RecomputeMorphTargetNormals selects Fill mode.
				FillNorm[InstanceID] = -BaseNormals[InstanceID];
			}
		};

		FMeshDescription CleanMesh;
		FMeshDescription DegenerateMesh;
		BuildQuadMesh(CleanMesh, /*bAddDegenerateTriangles*/ false);
		BuildQuadMesh(DegenerateMesh, /*bAddDegenerateTriangles*/ true);

		FSkeletalMeshOperations::RecomputeMorphTargetNormals(CleanMesh, /*bComputeWeightedNormals*/ true, /*bForceFullRebuild*/ false);
		FSkeletalMeshOperations::RecomputeMorphTargetNormals(DegenerateMesh, /*bComputeWeightedNormals*/ true, /*bForceFullRebuild*/ false);

		FSkeletalMeshConstAttributes CleanAttrs(CleanMesh);
		FSkeletalMeshConstAttributes DegenerateAttrs(DegenerateMesh);
		const FName FullMorphName("DegenerateFullMorph");
		const FName FillMorphName("DegenerateFillMorph");
		const TVertexInstanceAttributesConstRef<FVector3f> CleanFullNorm = CleanAttrs.GetVertexInstanceMorphNormalDelta(FullMorphName);
		const TVertexInstanceAttributesConstRef<FVector3f> DegenFullNorm = DegenerateAttrs.GetVertexInstanceMorphNormalDelta(FullMorphName);
		const TVertexInstanceAttributesConstRef<FVector3f> CleanFillNorm = CleanAttrs.GetVertexInstanceMorphNormalDelta(FillMorphName);
		const TVertexInstanceAttributesConstRef<FVector3f> DegenFillNorm = DegenerateAttrs.GetVertexInstanceMorphNormalDelta(FillMorphName);

		for (int32 InstanceIdx = 0; InstanceIdx < 6; ++InstanceIdx)
		{
			const FVertexInstanceID InstanceID(InstanceIdx);
			TestTrue(TEXT("Valid triangle morph normal delta is non-zero"), !CleanFullNorm[InstanceID].IsNearlyZero());
			TestTrue(TEXT("Full mode ignores base-pose degenerate neighbor"), DegenFullNorm[InstanceID].Equals(CleanFullNorm[InstanceID], 1e-5f));
			TestTrue(TEXT("Fill mode ignores base-pose degenerate neighbor"), DegenFillNorm[InstanceID].Equals(CleanFillNorm[InstanceID], 1e-5f));
		}

		for (int32 InstanceIdx = 6; InstanceIdx < 12; ++InstanceIdx)
		{
			const FVertexInstanceID InstanceID(InstanceIdx);
			TestFalse(TEXT("Degenerate instance Full normal delta is finite"), DegenFullNorm[InstanceID].ContainsNaN());
			TestTrue(TEXT("Degenerate instance Full normal delta is zero"), DegenFullNorm[InstanceID].IsNearlyZero());
			TestFalse(TEXT("Degenerate instance Fill normal delta is finite"), DegenFillNorm[InstanceID].ContainsNaN());
			TestTrue(TEXT("Degenerate instance Fill normal delta is zero"), DegenFillNorm[InstanceID].IsNearlyZero());
		}
	}

	// 2. Collinear zero-area sliver triangle bridging two non-degenerate triangles at a shared vertex:
	//    smooth edges across the sliver must keep both valid triangles in one smoothing group (matching ComputeTangentsAndNormals),
	//    whereas marking a sliver edge hard must split them into separate groups.
	for (const bool bHardEdgeOnSliver : { false, true })
	{
		FMeshDescription SliverMesh;
		FSkeletalMeshAttributes Attributes(SliverMesh);
		Attributes.Register();
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		UVs.SetNumChannels(1);
		TEdgeAttributesRef<bool> EdgeHardnesses = Attributes.GetEdgeHardnesses();

		const FVertexID V0 = SliverMesh.CreateVertex();
		const FVertexID V1 = SliverMesh.CreateVertex();
		const FVertexID V2 = SliverMesh.CreateVertex();
		const FVertexID V3 = SliverMesh.CreateVertex();
		const FVertexID V4 = SliverMesh.CreateVertex();

		// V0, V3, V1 are strictly collinear along +Y outside PositionThreshold, making (V0, V1, V3) a zero-area sliver between Left and Right.
		Positions[V0] = FVector3f(0.0f, 0.0f, 0.0f);
		Positions[V1] = FVector3f(0.0f, 10.0f, 0.0f);
		Positions[V2] = FVector3f(-10.0f, 10.0f, 0.0f);
		Positions[V3] = FVector3f(0.0f, 5.0f, 0.0f);
		Positions[V4] = FVector3f(10.0f, 5.0f, 0.0f);

		const FPolygonGroupID PolygonGroupID = SliverMesh.CreatePolygonGroup();
		auto AddFanTriangle = [&SliverMesh, &UVs, PolygonGroupID](FVertexID A, FVertexID B, FVertexID C) -> FVertexInstanceID
		{
			FVertexInstanceID Instances[3] =
			{
				SliverMesh.CreateVertexInstance(A),
				SliverMesh.CreateVertexInstance(B),
				SliverMesh.CreateVertexInstance(C)
			};
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				UVs.Set(Instances[Corner], 0, FVector2f::ZeroVector);
			}
			SliverMesh.CreateTriangle(PolygonGroupID, Instances);
			return Instances[0];
		};

		const FVertexInstanceID LeftV0Instance = AddFanTriangle(V0, V2, V1);
		AddFanTriangle(V0, V1, V3);
		const FVertexInstanceID RightV0Instance = AddFanTriangle(V0, V3, V4);

		if (bHardEdgeOnSliver)
		{
			const FEdgeID SharedLeftEdge = SliverMesh.GetVertexPairEdge(V0, V1);
			if (TestTrue(TEXT("Sliver shared edge exists"), SharedLeftEdge != INDEX_NONE))
			{
				EdgeHardnesses[SharedLeftEdge] = true;
			}
		}

		FStaticMeshOperations::ComputeTriangleTangentsAndNormals(SliverMesh, 0.0f);
		FStaticMeshOperations::ComputeTangentsAndNormals(SliverMesh, EComputeNTBsFlags::Normals | EComputeNTBsFlags::WeightedNTBs);

		const FName SliverMorphName("SliverBridgeMorph");
		Attributes.RegisterMorphTargetAttribute(SliverMorphName, /*bIncludeNormals*/ false);
		Attributes.GetVertexMorphPositionDelta(SliverMorphName)[V2] = FVector3f(0.0f, 0.0f, 5.0f);

		FSkeletalMeshOperations::RecomputeMorphTargetNormals(SliverMesh, /*bComputeWeightedNormals*/ true, /*bForceFullRebuild*/ false);

		const TVertexInstanceAttributesConstRef<FVector3f> MorphNormalDeltas = Attributes.GetVertexInstanceMorphNormalDelta(SliverMorphName);
		TestTrue(TEXT("Left triangle corner at V0 receives morph normal delta"), !MorphNormalDeltas[LeftV0Instance].IsNearlyZero());
		if (!bHardEdgeOnSliver)
		{
			TestTrue(TEXT("Smooth sliver bridges Left and Right into the same smoothing group at V0"),
				MorphNormalDeltas[RightV0Instance].Equals(MorphNormalDeltas[LeftV0Instance], 1e-5f));
		}
		else
		{
			TestTrue(TEXT("Hard sliver edge keeps Right in a separate unmoved smoothing group at V0"),
				MorphNormalDeltas[RightV0Instance].IsNearlyZero());
		}
	}

	// 3. End-to-end direct USkeletalMesh build with a base-pose degenerate triangle sharing a smooth edge and a morph target without normals.
	{
		USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
		if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
		{
			return false;
		}

		USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		FMeshDescription* SourceMD = SkeletalMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("LOD 0 has a mesh description"), SourceMD))
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*SourceMD);
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		const TEdgeAttributesConstRef<bool> EdgeHardnesses = Attributes.GetEdgeHardnesses();

		bool bCreatedDegenerateNeighbor = false;
		for (const FEdgeID EdgeID : SourceMD->Edges().GetElementIDs())
		{
			TArrayView<const FTriangleID> ConnectedTris = SourceMD->GetEdgeConnectedTriangleIDs(EdgeID);
			if (!EdgeHardnesses[EdgeID] && ConnectedTris.Num() == 2)
			{
				const FVertexID EdgeV0 = SourceMD->GetEdgeVertex(EdgeID, 0);
				const FVertexID EdgeV1 = SourceMD->GetEdgeVertex(EdgeID, 1);
				for (const FVertexInstanceID InstanceID : SourceMD->GetTriangleVertexInstances(ConnectedTris[0]))
				{
					const FVertexID TriVert = SourceMD->GetVertexInstanceVertex(InstanceID);
					if (TriVert != EdgeV0 && TriVert != EdgeV1)
					{
						Positions[TriVert] = Positions[EdgeV1];
						bCreatedDegenerateNeighbor = true;
						break;
					}
				}
				if (bCreatedDegenerateNeighbor)
				{
					break;
				}
			}
		}
		TestTrue(TEXT("Collapsed a triangle across a smooth interior edge on TutorialTPP"), bCreatedDegenerateNeighbor);

		const FName DegenerateBuildMorph("DirectBuildDegenerateMorph");
		Attributes.RegisterMorphTargetAttribute(DegenerateBuildMorph, /*bIncludeNormals*/ false);
		TVertexAttributesRef<FVector3f> MorphPosDeltas = Attributes.GetVertexMorphPositionDelta(DegenerateBuildMorph);
		for (const FVertexID VertexID : SourceMD->Vertices().GetElementIDs())
		{
			MorphPosDeltas[VertexID] = (VertexID.GetValue() % 3 == 0) ? FVector3f(1.5f, -1.0f, 2.0f) : FVector3f::ZeroVector;
		}

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateMorphTargets = true;
		CommitParams.bUpdateBuildVersion = true;
		SkeletalMesh->CommitMeshDescription(0, CommitParams);

		RebuildAndWait(*SkeletalMesh);

		const FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[0];
		const FMorphTargetLODModel* MorphLODModel = LODModel.MorphTargets.Find(DegenerateBuildMorph);
		if (TestNotNull(TEXT("Direct build with degenerate smooth neighbor produced morph target"), MorphLODModel))
		{
			TestTrue(TEXT("Built morph target has non-empty vertex deltas"), !MorphLODModel->Vertices.IsEmpty());
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshPostLoadRecoverSectionSanitizationTest, "System.SkeletalMeshReduction.PostLoadRecoverSectionSanitization", SkeletalSimplifier::Tests::DirectLODBuildTestFlags)
bool FSkeletalMeshPostLoadRecoverSectionSanitizationTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}
	{
		USkinnedAsset* SourceAssets[] = { SourceMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SourceAssets);
	}

	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("Running target platform is available"), RunningPlatform))
	{
		return false;
	}

	auto ClearLOD0SourceData = [this](USkeletalMesh* Mesh) -> bool
	{
		const int32 NumLODs = Mesh->GetImportedModel()->LODModels.Num();
		Mesh->SetNumSourceModels(0);
		Mesh->SetNumSourceModels(NumLODs);
		return TestFalse(TEXT("LOD 0 has no MeshDescription before PostLoad recovery"), Mesh->HasMeshDescription(0));
	};

	// Case 1: Legacy recovered LOD with uninitialized OriginalDataSectionIndex == INDEX_NONE and UserSectionsData = { -1 }.
	{
		USkeletalMesh* TestMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		if (!ClearLOD0SourceData(TestMesh))
		{
			return false;
		}

		FSkeletalMeshLODModel& LODModel = TestMesh->GetImportedModel()->LODModels[0];
		LODModel.UserSectionsData.Empty();
		LODModel.UserSectionsData.Add(INDEX_NONE, FSkelMeshSourceSectionUserData());
		for (FSkelMeshSection& Section : LODModel.Sections)
		{
			Section.OriginalDataSectionIndex = INDEX_NONE;
			Section.ChunkedParentSectionIndex = INDEX_NONE;
		}

		TestMesh->PostLoad();
		USkinnedAsset* SkinnedAssets[] = { TestMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FString PreBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(TestMesh);
		}
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FSkeletalMeshLODModel& BuiltLODModel = TestMesh->GetImportedModel()->LODModels[0];
		TestFalse(TEXT("Case 1: stale INDEX_NONE key removed from UserSectionsData"), BuiltLODModel.UserSectionsData.Contains(INDEX_NONE));
		TestEqual(TEXT("Case 1: UserSectionsData count matches built sections"), BuiltLODModel.UserSectionsData.Num(), BuiltLODModel.Sections.Num());
		for (int32 SectionIdx = 0; SectionIdx < BuiltLODModel.Sections.Num(); ++SectionIdx)
		{
			TestEqual(TEXT("Case 1: section OriginalDataSectionIndex is contiguous"), BuiltLODModel.Sections[SectionIdx].OriginalDataSectionIndex, SectionIdx);
		}
		const FString PostBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		TestEqual(TEXT("Case 1: pre-build DerivedDataKey matches post-build BuildDerivedDataKey"), PreBuildKey, PostBuildKey);
		TestEqual(TEXT("Case 1: cached DerivedDataKey matches post-build BuildDerivedDataKey"), TestMesh->GetDerivedDataKey(), PostBuildKey);
	}

	// Case 2: Legacy 75-bone-chunked cloth sections promoted to separate parent sections on a non-trailing material,
	// followed by another material with custom UserSectionsData (bCastShadow = false).
	{
		USkeletalMesh* TestMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		{
			USkinnedAsset* InitAssets[] = { TestMesh };
			FSkinnedAssetCompilingManager::Get().FinishCompilation(InitAssets);
		}

		const int32 Mat1Index = TestMesh->GetMaterials().Add(
			FSkeletalMaterial(nullptr, true, false, FName("SanitizeTestMat1"), FName("SanitizeTestMat1")));
		const int32 Mat2Index = TestMesh->GetMaterials().Add(
			FSkeletalMaterial(nullptr, true, false, FName("SanitizeTestMat2"), FName("SanitizeTestMat2")));

		// Build a valid 3-section LODModel (Mat 0, Mat 1, Mat 2) so SoftVertices / BaseVertexIndex / IndexBuffer are consistent.
		FMeshDescription* SourceMD = TestMesh->GetMeshDescription(0);
		if (!TestNotNull(TEXT("Case 2: LOD 0 has a mesh description to split"), SourceMD))
		{
			return false;
		}
		FSkeletalMeshAttributes MeshAttrs(*SourceMD);
		TPolygonGroupAttributesRef<FName> SlotNames = MeshAttrs.GetPolygonGroupMaterialSlotNames();
		while (SourceMD->PolygonGroups().Num() <= Mat2Index)
		{
			const FPolygonGroupID NewPG = SourceMD->CreatePolygonGroup();
			const int32 PGIdx = NewPG.GetValue();
			if (TestMesh->GetMaterials().IsValidIndex(PGIdx))
			{
				SlotNames[NewPG] = TestMesh->GetMaterials()[PGIdx].ImportedMaterialSlotName;
			}
		}

		TArray<FPolygonID> AllPolygons;
		AllPolygons.Reserve(SourceMD->Polygons().Num());
		for (const FPolygonID PolyID : SourceMD->Polygons().GetElementIDs())
		{
			AllPolygons.Add(PolyID);
		}
		const int32 ThirdPolys = AllPolygons.Num() / 3;
		for (int32 PolyIdx = ThirdPolys; PolyIdx < ThirdPolys * 2; ++PolyIdx)
		{
			SourceMD->SetPolygonPolygonGroup(AllPolygons[PolyIdx], FPolygonGroupID(Mat1Index));
		}
		for (int32 PolyIdx = ThirdPolys * 2; PolyIdx < AllPolygons.Num(); ++PolyIdx)
		{
			SourceMD->SetPolygonPolygonGroup(AllPolygons[PolyIdx], FPolygonGroupID(Mat2Index));
		}
		TestMesh->CommitMeshDescription(0);
		RebuildAndWait(*TestMesh);

		FSkeletalMeshLODModel& LODModel = TestMesh->GetImportedModel()->LODModels[0];
		if (!TestEqual(TEXT("Case 2: built 3 disjoint sections before simulating legacy chunking"), LODModel.Sections.Num(), 3))
		{
			return false;
		}

		// Create a minimal valid clothing asset and bind it to section 0.
		UClothingAssetCommon* ClothAsset = NewObject<UClothingAssetCommon>(TestMesh);
		if (FStructProperty* AssetGuidProp = FindFProperty<FStructProperty>(ClothAsset->GetClass(), TEXT("AssetGuid")))
		{
			*AssetGuidProp->ContainerPtrToValuePtr<FGuid>(ClothAsset) = FGuid::NewGuid();
		}
		if (!TestTrue(TEXT("Case 2: synthetic cloth asset has valid AssetGuid"), ClothAsset->GetAssetGuid().IsValid()))
		{
			return false;
		}
		ClothAsset->UsedBoneNames.Add(TestMesh->GetRefSkeleton().GetBoneName(0));
		ClothAsset->UsedBoneIndices.Add(0);
		ClothAsset->ReferenceBoneIndex = 0;

		FClothLODDataCommon& ClothLOD = ClothAsset->LodData.AddDefaulted_GetRef();
		ClothLOD.PhysicalMeshData.Vertices = {
			FVector3f(0.0f, 0.0f, 0.0f),
			FVector3f(10.0f, 0.0f, 0.0f),
			FVector3f(0.0f, 10.0f, 0.0f)
		};
		ClothLOD.PhysicalMeshData.Normals = {
			FVector3f(0.0f, 0.0f, 1.0f),
			FVector3f(0.0f, 0.0f, 1.0f),
			FVector3f(0.0f, 0.0f, 1.0f)
		};
		ClothLOD.PhysicalMeshData.Indices = { 0, 1, 2 };
		ClothLOD.PhysicalMeshData.MaxBoneWeights = 1;
		ClothLOD.PhysicalMeshData.NumFixedVerts = 1;
		ClothLOD.PhysicalMeshData.BoneData.SetNum(3);
		for (FClothVertBoneData& BoneData : ClothLOD.PhysicalMeshData.BoneData)
		{
			BoneData.NumInfluences = 1;
			BoneData.BoneIndices[0] = 0;
			BoneData.BoneWeights[0] = 1.0f;
		}
		ClothLOD.PhysicalMeshData.AddWeightMap(0);
		ClothLOD.PhysicalMeshData.FindWeightMap(0)->Values = { 0.0f, 10.0f, 10.0f };

		bool bBoundCloth = false;
		{
			FScopedSkeletalMeshPostEditChange ScopedBind(TestMesh);
			LODModel.Sections[2].bCastShadow = false;
			LODModel.UserSectionsData.FindOrAdd(2).bCastShadow = false;
			TestMesh->GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets().Add(ClothAsset);
			bBoundCloth = ClothAsset->BindToSkeletalMesh(TestMesh, 0, 0, 0);
			if (bBoundCloth)
			{
				LODModel.UserSectionsData.FindOrAdd(0).ClothingData = LODModel.Sections[0].ClothingData;
				LODModel.UserSectionsData.FindOrAdd(0).CorrespondClothAssetIndex = LODModel.Sections[0].CorrespondClothAssetIndex;
			}
		}
		if (!TestTrue(TEXT("Case 2: synthetic cloth asset binds to section 0"), bBoundCloth))
		{
			return false;
		}
		{
			USkinnedAsset* BindAssets[] = { TestMesh };
			FSkinnedAssetCompilingManager::Get().FinishCompilation(BindAssets);
		}

		// Simulate legacy 75-bone-chunked cloth promoted to parent sections: sections 0 and 1 both use MaterialIndex 0
		// with cloth bound, followed by section 2 (Mat2Index) with bCastShadow = false.
		LODModel.Sections[1].MaterialIndex = 0;
		LODModel.Sections[1].ChunkedParentSectionIndex = INDEX_NONE;
		LODModel.Sections[1].OriginalDataSectionIndex = 1;
		LODModel.Sections[1].ClothingData = LODModel.Sections[0].ClothingData;
		LODModel.Sections[1].CorrespondClothAssetIndex = LODModel.Sections[0].CorrespondClothAssetIndex;
		LODModel.Sections[1].ClothMappingDataLODs = LODModel.Sections[0].ClothMappingDataLODs;

		LODModel.UserSectionsData.FindOrAdd(0).ClothingData = LODModel.Sections[0].ClothingData;
		LODModel.UserSectionsData.FindOrAdd(0).CorrespondClothAssetIndex = LODModel.Sections[0].CorrespondClothAssetIndex;
		LODModel.UserSectionsData.FindOrAdd(1).ClothingData = LODModel.Sections[0].ClothingData;
		LODModel.UserSectionsData.FindOrAdd(1).CorrespondClothAssetIndex = LODModel.Sections[0].CorrespondClothAssetIndex;

		// Clear MeshDescription so PostLoad runs recovery + SanitizeRecoveredLODModelSections with ClothAsset still owned by TestMesh.
		if (!ClearLOD0SourceData(TestMesh))
		{
			return false;
		}

		TestMesh->PostLoad();
		USkinnedAsset* SkinnedAssets[] = { TestMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FString PreBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(TestMesh);
		}
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FSkeletalMeshLODModel& BuiltLODModel = TestMesh->GetImportedModel()->LODModels[0];
		if (TestEqual(TEXT("Case 2: collapsed sections merged down to 2 unique materials"), BuiltLODModel.Sections.Num(), 2))
		{
			TestEqual(TEXT("Case 2: UserSectionsData pruned to merged section count"), BuiltLODModel.UserSectionsData.Num(), 2);
			TestEqual(TEXT("Case 2: merged section 0 preserves cloth AssetGuid"),
				BuiltLODModel.Sections[0].ClothingData.AssetGuid,
				ClothAsset->GetAssetGuid());
			TestTrue(TEXT("Case 2: merged section 0 has populated cloth mapping data"), BuiltLODModel.Sections[0].HasClothingData());
			TestFalse(TEXT("Case 2: shifted section 1 does not inherit cloth binding"),
				BuiltLODModel.Sections[1].ClothingData.AssetGuid.IsValid());
			TestFalse(TEXT("Case 2: shifted section 1 preserves original bCastShadow=false"),
				BuiltLODModel.Sections[1].bCastShadow);
		}
		const FString PostBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		TestEqual(TEXT("Case 2: pre-build DerivedDataKey matches post-build BuildDerivedDataKey"), PreBuildKey, PostBuildKey);
		TestEqual(TEXT("Case 2: cached DerivedDataKey matches post-build BuildDerivedDataKey"), TestMesh->GetDerivedDataKey(), PostBuildKey);
	}

	// Case 3: Healthy recovered LOD is left untouched with stable DDC key.
	{
		USkeletalMesh* TestMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
		if (!ClearLOD0SourceData(TestMesh))
		{
			return false;
		}

		FSkeletalMeshLODModel& LODModel = TestMesh->GetImportedModel()->LODModels[0];
		const int32 ExpectedSectionCount = LODModel.Sections.Num();
		LODModel.Sections[0].bCastShadow = false;
		LODModel.UserSectionsData.FindOrAdd(0).bCastShadow = false;

		TestMesh->PostLoad();
		USkinnedAsset* SkinnedAssets[] = { TestMesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FString PreBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(TestMesh);
		}
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

		const FSkeletalMeshLODModel& BuiltLODModel = TestMesh->GetImportedModel()->LODModels[0];
		TestEqual(TEXT("Case 3: healthy section count preserved"), BuiltLODModel.Sections.Num(), ExpectedSectionCount);
		TestEqual(TEXT("Case 3: healthy UserSectionsData count preserved"), BuiltLODModel.UserSectionsData.Num(), ExpectedSectionCount);
		TestFalse(TEXT("Case 3: healthy UserSectionsData[0].bCastShadow preserved"), BuiltLODModel.Sections[0].bCastShadow);
		const FString PostBuildKey = TestMesh->BuildDerivedDataKey(RunningPlatform);
		TestEqual(TEXT("Case 3: pre-build DerivedDataKey matches post-build BuildDerivedDataKey"), PreBuildKey, PostBuildKey);
		TestEqual(TEXT("Case 3: cached DerivedDataKey matches post-build BuildDerivedDataKey"), TestMesh->GetDerivedDataKey(), PostBuildKey);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
