// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Nanite/NaniteMeshDataStats.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderUtils.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedMeshComponentScopes.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA

/**
 * A skeletal mesh build that builds Nanite resources fills the render data's diagnostic byte breakdown, and a build
 * without Nanite leaves it unset. The breakdown is held through a pointer, so a build that stops making it would
 * otherwise go unnoticed until someone dumps the stats.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshNaniteMeshDataStatsTest, "Editor.Meshes.SkeletalMesh.NaniteMeshDataStats", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

namespace UE::Private::SkeletalMeshNaniteMeshDataStatsTest
{

// Builds the mesh from its source data. A new derived data GUID makes the build miss the cache, so the render data
// is the one the builder filled rather than one read back from the cache, which never carries the breakdown.
void RebuildAndWait(USkeletalMesh& SkeletalMesh)
{
	{
		FScopedSkeletalMeshPostEditChange ScopedPostEditChange(&SkeletalMesh);
		SkeletalMesh.InvalidateDeriveDataCacheGUID();
	}

	USkinnedAsset* SkinnedAssets[] = { &SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
}

void SetNaniteEnabled(USkeletalMesh& SkeletalMesh, bool bEnabled)
{
	FMeshNaniteSettings NaniteSettings = SkeletalMesh.GetNaniteSettings();
	NaniteSettings.bEnabled = bEnabled;
	SkeletalMesh.SetNaniteSettings(NaniteSettings);
}

} // namespace UE::Private::SkeletalMeshNaniteMeshDataStatsTest

bool FSkeletalMeshNaniteMeshDataStatsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Private::SkeletalMeshNaniteMeshDataStatsTest;

	// The skeletal mesh build leaves the Nanite resources out for a platform without Nanite (unless the fallback is reduced).
	if (!DoesTargetPlatformSupportNanite(GetTargetPlatformManagerRef().GetRunningTargetPlatform()))
	{
		AddInfo(TEXT("The running platform doesn't support Nanite; nothing to check."));
		return true;
	}

	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("The source mesh loads"), SourceMesh))
	{
		return false;
	}

	// The copy must not keep the asset's standalone flag, or it would outlive the test.
	USkeletalMesh* SkeletalMesh = DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage());
	SkeletalMesh->ClearFlags(RF_Standalone | RF_Public);
	SkeletalMesh->SetFlags(RF_Transient);
	ON_SCOPE_EXIT { SkeletalMesh->MarkAsGarbage(); };
	USkinnedAsset* SkinnedAssets[] = { SkeletalMesh };
	FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);

	// With Nanite on, the build fills the breakdown with the clusters it built.
	SetNaniteEnabled(*SkeletalMesh, true);
	RebuildAndWait(*SkeletalMesh);
	{
		const FSkeletalMeshRenderData* RenderData = SkeletalMesh->GetResourceForRendering();
		if (!TestNotNull(TEXT("The Nanite build makes render data"), RenderData))
		{
			return false;
		}
		const Nanite::FResources* Resources = RenderData->NaniteResourcesPtr.Get();
		if (!TestTrue(TEXT("The Nanite build makes Nanite resources"), Resources && Resources->RootData.Num() > 0))
		{
			return false;
		}

		const Nanite::FNaniteMeshDataStats* Stats = RenderData->NaniteMeshDataStats.Get();
		if (!TestNotNull(TEXT("The Nanite build fills the byte breakdown"), Stats))
		{
			return false;
		}
		TestFalse(TEXT("The byte breakdown is not empty"), Stats->IsEmpty());
		TestTrue(TEXT("The byte breakdown counts clusters"), Stats->Root.NumClusters + Stats->Streaming.NumClusters > 0);
		TestTrue(TEXT("The byte breakdown counts cluster headers"), Stats->Root.ClusterHeaders + Stats->Streaming.ClusterHeaders > 0);
	}

	// With Nanite off, a fresh build leaves the breakdown unset.
	SetNaniteEnabled(*SkeletalMesh, false);
	RebuildAndWait(*SkeletalMesh);
	{
		const FSkeletalMeshRenderData* RenderData = SkeletalMesh->GetResourceForRendering();
		if (!TestNotNull(TEXT("The build without Nanite makes render data"), RenderData))
		{
			return false;
		}
		TestNull(TEXT("A build without Nanite leaves the byte breakdown unset"), RenderData->NaniteMeshDataStats.Get());
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITORONLY_DATA
