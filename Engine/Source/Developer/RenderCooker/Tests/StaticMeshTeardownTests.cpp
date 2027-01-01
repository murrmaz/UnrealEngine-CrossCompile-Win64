// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The destruction of a static mesh whose async build is still running, without Engine. The tests are here and not in MeshBuild
// because the derived data of a mesh is editor code, which the tests of MeshBuild build without.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR && !WITH_ENGINE

#include "Engine/StaticMesh.h"
#include "Misc/QueuedThreadPool.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshRenderData.h"
#include "StaticMeshRenderDataBuildData.h"
#include "TestHarness.h"
#include "UObject/Package.h"
#include "UObject/WeakObjectPtrTemplates.h"

namespace UE::Cook::Tests
{

namespace
{
	/** A pool whose only work has always started: it can't be retracted, and it ends when the test says so. */
	class FStartedWorkPool final : public FQueuedThreadPool
	{
	public:
		void FinishWork()
		{
			if (IQueuedWork* Started = Work)
			{
				Work = nullptr;
				Started->DoThreadedWork();
			}
		}

		virtual bool Create(uint32, uint32, EThreadPriority, const TCHAR*) override { return true; }
		virtual void Destroy() override {}
		virtual void AddQueuedWork(IQueuedWork* InQueuedWork, EQueuedWorkPriority) override
		{
			check(!Work);
			Work = InQueuedWork;
		}
		virtual bool RetractQueuedWork(IQueuedWork*) override { return false; }
		virtual int32 GetNumThreads() const override { return 1; }

	private:
		IQueuedWork* Work = nullptr;
	};
}

TEST_CASE("RenderCooker::StaticMeshTeardown::A mesh waits for its async build and drops its build data before its render data", "[RenderCooker][StaticMesh]")
{
	// Start from a completed purge, so the incremental one below has only the mesh to destroy
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);

	UStaticMesh* Mesh = NewObject<UStaticMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->SetRenderData(MakeUnique<FStaticMeshRenderData>());
	const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
	REQUIRE(RenderData);

	// Set what caching the render data through the derived data cache would write into its build data
	const FString Key(TEXT("StaticMeshTeardownTest"));
	const FStaticMeshRenderDataBuildData* BuildData = Mesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*RenderData);
	REQUIRE(BuildData);
	const_cast<FStaticMeshRenderDataBuildData*>(BuildData)->DerivedDataKey = Key;

	FStartedWorkPool Pool;
	Mesh->AsyncTask = MakeUnique<FStaticMeshAsyncBuildTask>(Mesh, TUniquePtr<FStaticMeshBuildContext>());
	Mesh->AsyncTask->StartBackgroundTask(&Pool);

	const TWeakObjectPtr<UStaticMesh> WeakMesh = Mesh;
	Mesh->MarkAsGarbage();
	// A full purge would wait for the build, so begin the destruction with a purge that has a time limit
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, /*bPerformFullPurge*/ false);
	while (IsIncrementalUnhashPending())
	{
		IncrementalPurgeGarbage(/*bUseTimeLimit*/ true, /*TimeLimit*/ 0.0);
	}
	REQUIRE(Mesh->HasAnyFlags(RF_BeginDestroyed));

	// The build may still write the render data and the build data, so both have to stay
	CHECK_FALSE(Mesh->IsReadyForFinishDestroy());
	CHECK(Mesh->AsyncTask.IsValid());
	CHECK(BuildData->DerivedDataKey == Key);

	Pool.FinishWork();

	// The render data is freed once the mesh is ready. The build data may be loading Nanite pages into it, so it is gone by then.
	CHECK(Mesh->IsReadyForFinishDestroy());
	CHECK_FALSE(Mesh->AsyncTask.IsValid());
	CHECK(BuildData->DerivedDataKey.IsEmpty());
	CHECK(Mesh->GetRenderData() == RenderData);

	// A mesh that didn't wait still has the task, which can't be destroyed before it has been synchronized
	Mesh->TryCancelAsyncTasks();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	CHECK_FALSE(WeakMesh.IsValid(/*bEvenIfGarbage*/ true));
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR && !WITH_ENGINE
