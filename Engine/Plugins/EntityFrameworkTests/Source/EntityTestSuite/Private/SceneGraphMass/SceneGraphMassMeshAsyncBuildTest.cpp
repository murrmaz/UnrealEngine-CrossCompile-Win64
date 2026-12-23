// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "Engine/World.h"
#include "EngineLogs.h"
#include "Entity.h"
#include "EntityMassHelper.h"
#include "EntityTestUtils.h"
#include "Mass/EntityView.h"
#include "MeshEntityComponent.h"
#include "Mesh/MassEngineMeshFragments.h"
#include "Mesh/MassPrimitiveRenderStateHelper.h"
#include "Mesh/MassRenderStateHelper.h"
#include "Misc/App.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "SceneGraphMassCVarNames.h"
#include "SceneGraphTestFixtures.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshEditorData.h"
#include "UObject/Package.h"

#define UE_TEST_NAME_ROOT "System.Engine.SceneGraph.Mass.Editor.MeshAsyncBuild"

namespace SceneGraphMassMeshAsyncBuildTests
{

using namespace SceneGraphTestFixtures;

/**
 * Collects the lines UStaticMesh::WaitUntilAsyncPropertyReleased logs when a game-thread read finishes an async build.
 * Each line names the locked property that was read.
 */
struct FForcedCompilationLog : public FOutputDevice
{
	FForcedCompilationLog()
		: PreviousVerbosity(LogStaticMesh.GetVerbosity())
	{
		LogStaticMesh.SetVerbosity(ELogVerbosity::Verbose);
		GLog->AddOutputDevice(this);
	}

	virtual ~FForcedCompilationLog() override
	{
		GLog->RemoveOutputDevice(this);
		LogStaticMesh.SetVerbosity(PreviousVerbosity);
	}

	virtual void Serialize(const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		if (Category == LogStaticMesh.GetCategoryName() && FCString::Strstr(Message, TEXT("will force it to be compiled")) != nullptr)
		{
			Lines.Emplace(Message);
		}
	}

	TArray<FString> Lines;
	ELogVerbosity::Type PreviousVerbosity;
};

/**
 * A mesh_component entity presented by Mass from a transient copy of the engine cube, with the passes of the render state.
 * The copy is rebuilt asynchronously by a build-setting edit, as the static mesh editor does.
 */
struct FMeshAsyncBuildScene
{
	bool Initialize(FAutomationTestBase& Test, const EWorldType::Type WorldType)
	{
		if (!Fixture.Initialize(Test, WorldType))
		{
			return false;
		}

		// The rebuild changes the mesh, so it runs on a transient copy rather than on the shared engine cube.
		UStaticMesh* EngineCube = LoadObject<UStaticMesh>(nullptr, CubeMeshAssetPath);
		if (!Test.TestNotNull(TEXT("The engine cube loads"), EngineCube))
		{
			return false;
		}
		const FName MeshName = MakeUniqueObjectName(GetTransientPackage(), UStaticMesh::StaticClass(), TEXT("AsyncRebuiltCube"));
		Mesh = DuplicateObject<UStaticMesh>(EngineCube, GetTransientPackage(), MeshName);
		Mesh->Build(/*bInSilent*/true);
		FStaticMeshCompilingManager::Get().FinishAllCompilation();
		if (!Test.TestTrue(TEXT("The copy has render data before the rebuild"), Mesh->AreRenderingResourcesInitialized()))
		{
			return false;
		}

		MeshComponent = Fixture.CreateDetachedChildWith<verse::mesh_component>(Test, MeshEntity);
		if (MeshComponent == nullptr || !BindStaticMesh(Test, MeshComponent, *Mesh->GetPathName()))
		{
			return false;
		}

		// Driven through the executor rather than world ticks: the test world does not tick.
		// The dirty pass exists before the rebuild so it is subscribed when a change signals the entity.
		// It is outered to the test world so its subscription targets the signal subsystem of that world.
		SetupProcessor = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassSetupRenderStateProcessor"));
		DirtyUpdateProcessor = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassRenderStateDirtyUpdateProcessor")
			, Fixture.WorldWrapper.GetTestWorld());
		CreateProcessor = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassCreateRenderStateProcessor"));
		return SetupProcessor != nullptr && DirtyUpdateProcessor != nullptr && CreateProcessor != nullptr;
	}

	bool AddEntityToScene(FAutomationTestBase& Test)
	{
		return Test.TestTrue(TEXT("Adding the entity to the scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ MeshEntity }));
	}

	void RunRenderStatePasses()
	{
		RunProcessor(Fixture, SetupProcessor);
		RunProcessor(Fixture, DirtyUpdateProcessor);
		RunProcessor(Fixture, CreateProcessor);
	}

	/** The build-setting edit of the static mesh editor, without waiting for the build. */
	bool StartAsyncRebuild(FAutomationTestBase& Test)
	{
		Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
		Mesh->PostEditChange();
		return Test.TestTrue(TEXT("The mesh compiles asynchronously after the edit"), Mesh->IsCompiling());
	}

	/**
	 * Runs the passes while the mesh compiles and checks that they left the build alone.
	 * Nothing ticks the compiling manager here, so only a read of a locked property can end the build during the passes.
	 */
	void RunRenderStatePassesDuringBuild(FAutomationTestBase& Test)
	{
		{
			FForcedCompilationLog ForcedCompilationLog;
			RunRenderStatePasses();
			for (const FString& Line : ForcedCompilationLog.Lines)
			{
				Test.AddInfo(Line);
			}
			Test.TestEqual(TEXT("The render state passes read no locked property of the compiling mesh"), ForcedCompilationLog.Lines.Num(), 0);
		}
		Test.TestTrue(TEXT("The mesh is still compiling after the render state passes"), Mesh->IsCompiling());
	}

	bool HasCreatedTag() const
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(MeshEntity);
		return View.IsValid() && View.HasTag<FMassSceneProxyCreatedTag>();
	}

	/** The created tag alone does not tell: the create pass also tags an entity its gate left without a render state. */
	bool HasRenderState() const
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(MeshEntity);
		const FMassPrimitiveRenderStateFragment* RenderStateFragment = View.IsValid() ? View.GetFragmentDataPtr<FMassPrimitiveRenderStateFragment>() : nullptr;
		return RenderStateFragment != nullptr && RenderStateFragment->HasRenderStateHelper()
			&& RenderStateFragment->GetRenderStateHelper<FMassPrimitiveRenderStateHelper>().IsRenderStateCreated();
	}

	/** The local bounds the setup pass or a refresh wrote, unset while the entity has no render primitive fragment. */
	TOptional<FBoxSphereBounds> GetPublishedLocalBounds() const
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(MeshEntity);
		const FMassRenderPrimitiveFragment* RenderPrimitiveFragment = View.IsValid() ? View.GetFragmentDataPtr<FMassRenderPrimitiveFragment>() : nullptr;
		return RenderPrimitiveFragment != nullptr ? TOptional<FBoxSphereBounds>(RenderPrimitiveFragment->LocalBounds) : TOptional<FBoxSphereBounds>();
	}

	FScopedBoolCVar MassRendering{UE::SceneGraphConfig::MassRenderingEnabledCVarName, true};
	// Pinned so the mesh takes the per-entity primitive path.
	FScopedBoolCVar AutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, false};
	FSceneGraphGameWorldFixture Fixture;
	UStaticMesh* Mesh = nullptr;
	verse::entity* MeshEntity = nullptr;
	verse::mesh_component* MeshComponent = nullptr;
	UMassProcessor* SetupProcessor = nullptr;
	UMassProcessor* DirtyUpdateProcessor = nullptr;
	UMassProcessor* CreateProcessor = nullptr;
};

/** True, after an info line, when the test cannot run here for lack of a rendering RHI or of asynchronous static mesh compilation. */
static bool ShouldSkipMeshAsyncBuildTest(FAutomationTestBase& Test, const FEntityTestHelpers::FScopedAsyncStaticMeshCompilation& AsyncCompilation)
{
	if (!FApp::CanEverRender())
	{
		Test.AddInfo(TEXT("No rendering RHI: no render state is ever created, so the test is skipped"));
		return true;
	}
	if (!AsyncCompilation.IsActive())
	{
		Test.AddInfo(TEXT("Static mesh compilation cannot run asynchronously here, so there is no rebuild in flight and the test is skipped"));
		return true;
	}
	return false;
}

} // namespace SceneGraphMassMeshAsyncBuildTests

/**
 * The rebuild destroys the render state of the entities that use the mesh, so the next dirty and create passes run while the mesh compiles.
 * Those passes must leave the build to finish on its own, and the entity gets its render state back from the rebuilt mesh.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneGraphMassMeshAsyncBuildTest, UE_TEST_NAME_ROOT ".PerEntityPrimitive"
	, SceneGraphTestFixtures::EditorWorldTestFlags)
bool FSceneGraphMassMeshAsyncBuildTest::RunTest(const FString& Parameters)
{
	using namespace SceneGraphMassMeshAsyncBuildTests;

	const FEntityTestHelpers::FScopedAsyncStaticMeshCompilation AsyncCompilation;
	if (ShouldSkipMeshAsyncBuildTest(*this, AsyncCompilation))
	{
		return true;
	}
	FMeshAsyncBuildScene Scene;
	if (!Scene.Initialize(*this, EWorldType::Editor) || !Scene.AddEntityToScene(*this))
	{
		return false;
	}
	Scene.RunRenderStatePasses();
	if (!TestTrue(TEXT("The create pass gave the mesh a render state before the rebuild"), Scene.HasRenderState()))
	{
		return false;
	}

	const TOptional<FBoxSphereBounds> BoundsBeforeRebuild = Scene.GetPublishedLocalBounds();
	if (!TestTrue(TEXT("The entity has local bounds before the rebuild"), BoundsBeforeRebuild.IsSet()) || !Scene.StartAsyncRebuild(*this))
	{
		return false;
	}
	Scene.RunRenderStatePassesDuringBuild(*this);
	// A worker that already released the bounds lets a refresh read them without a wait, so the log check alone could miss it.
	const TOptional<FBoxSphereBounds> BoundsDuringBuild = Scene.GetPublishedLocalBounds();
	TestTrue(TEXT("The dirty pass left the local bounds of the entity alone while the mesh compiles")
		, BoundsDuringBuild.IsSet() && BoundsDuringBuild->BoxExtent.Equals(BoundsBeforeRebuild->BoxExtent, UE_KINDA_SMALL_NUMBER));

	FStaticMeshCompilingManager::Get().FinishCompilation({ Scene.Mesh });
	Scene.RunRenderStatePasses();
	// The change left for later while the mesh compiled is taken by the first create pass after the build.
	TestTrue(TEXT("The create pass gave the mesh a render state again once the build was done"), Scene.HasRenderState());
	const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Scene.MeshEntity);
	if (TestTrue(TEXT("The entity still has its Mass entity after the build"), View.IsValid()))
	{
		const FBoxSphereBounds RebuiltBounds = Scene.Mesh->GetBounds();
		TestFalse(TEXT("The rebuild changed the bounds of the mesh"), RebuiltBounds.BoxExtent.Equals(BoundsBeforeRebuild->BoxExtent, UE_KINDA_SMALL_NUMBER));
		const FBoxSphereBounds& PublishedBounds = View.GetFragmentData<FMassRenderPrimitiveFragment>().LocalBounds;
		TestTrue(TEXT("The local bounds of the entity are the ones of the rebuilt mesh"), PublishedBounds.BoxExtent.Equals(RebuiltBounds.BoxExtent, UE_KINDA_SMALL_NUMBER));
	}

	TestTrue(TEXT("Destroying the world succeeds"), Scene.Fixture.WorldWrapper.DestroyTestWorld(false));
	return !HasAnyErrors();
}

/**
 * An entity hidden in game has no render state in a game world: the create pass tagged it and left it out.
 * Shown while its mesh compiles, it must get its render state once the build is done.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneGraphMassMeshAsyncBuildShownDuringBuildTest, UE_TEST_NAME_ROOT ".HiddenEntityShownDuringBuild"
	, SceneGraphTestFixtures::WorldTestFlags)
bool FSceneGraphMassMeshAsyncBuildShownDuringBuildTest::RunTest(const FString& Parameters)
{
	using namespace SceneGraphMassMeshAsyncBuildTests;

	const FEntityTestHelpers::FScopedAsyncStaticMeshCompilation AsyncCompilation;
	if (ShouldSkipMeshAsyncBuildTest(*this, AsyncCompilation))
	{
		return true;
	}
	FMeshAsyncBuildScene Scene;
	if (!Scene.Initialize(*this, EWorldType::Game))
	{
		return false;
	}
	Scene.MeshComponent->SetHiddenInGame(true);
	if (!Scene.AddEntityToScene(*this))
	{
		return false;
	}
	Scene.RunRenderStatePasses();
	if (!TestTrue(TEXT("The create pass tagged the hidden entity"), Scene.HasCreatedTag())
		|| !TestFalse(TEXT("The hidden entity has no render state before the rebuild"), Scene.HasRenderState()))
	{
		return false;
	}

	if (!Scene.StartAsyncRebuild(*this))
	{
		return false;
	}
	Scene.MeshComponent->SetHiddenInGame(false);
	// The first run takes the stale render fragments off the entity, the second one runs the setup pass on it.
	Scene.RunRenderStatePassesDuringBuild(*this);
	Scene.RunRenderStatePassesDuringBuild(*this);
	TestFalse(TEXT("The setup pass left the shown entity without render fragments while its mesh compiles"), Scene.GetPublishedLocalBounds().IsSet());
	TestFalse(TEXT("The shown entity has no render state while its mesh compiles"), Scene.HasRenderState());

	FStaticMeshCompilingManager::Get().FinishCompilation({ Scene.Mesh });
	Scene.RunRenderStatePasses();
	TestTrue(TEXT("The shown entity has a render state once the build is done"), Scene.HasRenderState());

	TestTrue(TEXT("Destroying the world succeeds"), Scene.Fixture.WorldWrapper.DestroyTestWorld(false));
	return !HasAnyErrors();
}

#undef UE_TEST_NAME_ROOT

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
