// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "RendererModule.h"
#include "RenderingThread.h"
#include "ScenePrivate.h"
#include "SceneSystemTestUtils.h"
#if WITH_EDITOR
#include "ComponentReregisterContext.h"
#endif

namespace UE::Renderer::SceneOwningModuleTests
{
	constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI;

	/** Counts the module's scene removed broadcasts for one scene while it lives. */
	class FSceneRemovedCounter
	{
	public:
		FSceneRemovedCounter(FRendererModule& InModule, const FSceneInterface* InScene)
			: Module(InModule)
			, Scene(InScene)
		{
			Handle = Module.GetSceneRemovedEvent().AddLambda([this](FSceneInterface* RemovedScene)
			{
				if (RemovedScene == Scene)
				{
					++Count;
				}
			});
		}

		~FSceneRemovedCounter()
		{
			Module.GetSceneRemovedEvent().Remove(Handle);
		}

		FSceneRemovedCounter(const FSceneRemovedCounter&) = delete;
		FSceneRemovedCounter& operator=(const FSceneRemovedCounter&) = delete;

		int32 GetCount() const
		{
			return Count;
		}

	private:
		FRendererModule& Module;
		const FSceneInterface* Scene = nullptr;
		FDelegateHandle Handle;
		int32 Count = 0;
	};

	FRendererModule& GetRendererModuleImpl()
	{
		return static_cast<FRendererModule&>(GetRendererModule());
	}
}

#if WITH_EDITOR

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneOwningModuleWorldSceneRemovedOnceTest, "System.Renderer.SceneOwningModule.WorldSceneRemovedOnce", UE::Renderer::SceneOwningModuleTests::TestFlags)
bool FSceneOwningModuleWorldSceneRemovedOnceTest::RunTest(const FString& Parameters)
{
	using namespace UE::Renderer::SceneOwningModuleTests;
	using namespace UE::Renderer::Tests;
	if (!CanRunSceneSystemTests(*this))
	{
		return true;
	}
	FSceneSystemTestWorld World(*this);
	UTEST_TRUE(TEXT("The test world is valid"), World.IsValid());

	FRendererModule& Module = GetRendererModuleImpl();
	const FSceneInterface* OldScene = &World.GetScene();
	UTEST_TRUE(TEXT("The module tracks the world's scene"), Module.GetAllocatedScenes().Contains(OldScene));

	int32 RemovedCount = 0;
	{
		FSceneRemovedCounter Counter(Module, OldScene);
		// The world releases its scene and allocates a new one, as the editor does when the preview shader platform changes.
		{
			FGlobalComponentReregisterContext Reregister;
			World.GetWorld()->RecreateScene(false);
		}
		FlushRenderingCommands();
		RemovedCount = Counter.GetCount();
	}

	TestEqual(TEXT("The released world scene is reported removed once"), RemovedCount, 1);
	// The new scene can take the freed scene's address; the module tracks it then, rightly.
	if (World.GetWorld()->Scene != OldScene)
	{
		TestFalse(TEXT("The module no longer tracks the released scene"), Module.GetAllocatedScenes().Contains(OldScene));
	}
	return true;
}

#endif // WITH_EDITOR

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneOwningModuleDetachedSceneReleaseTest, "System.Renderer.SceneOwningModule.DetachedSceneReleasesWithoutModule", UE::Renderer::SceneOwningModuleTests::TestFlags)
bool FSceneOwningModuleDetachedSceneReleaseTest::RunTest(const FString& Parameters)
{
	using namespace UE::Renderer::SceneOwningModuleTests;
	if (!UE::Renderer::Tests::CanRunSceneSystemTests(*this))
	{
		return true;
	}
	FRendererModule& Module = GetRendererModuleImpl();
	FSceneInterface* SceneInterface = Module.AllocateScene(nullptr, false, false);
	FScene* Scene = SceneInterface ? SceneInterface->GetRenderScene() : nullptr;
	if (!Scene)
	{
		// Release whatever was allocated, so a failed run leaves no scene behind.
		if (SceneInterface)
		{
			SceneInterface->Release();
			FlushRenderingCommands();
		}
		AddError(TEXT("The module allocates a renderer scene"));
		return false;
	}
	TestTrue(TEXT("The module tracks the scene it allocates"), Module.GetAllocatedScenes().Contains(SceneInterface));

	// What module shutdown does to every scene still alive.
	Module.DetachScene(*Scene);
	TestFalse(TEXT("The module no longer tracks a detached scene"), Module.GetAllocatedScenes().Contains(SceneInterface));

	int32 RemovedCount = 0;
	{
		FSceneRemovedCounter Counter(Module, SceneInterface);
		SceneInterface->Release();
		FlushRenderingCommands();
		RemovedCount = Counter.GetCount();
	}
	TestEqual(TEXT("A detached scene's release does not report it to the module"), RemovedCount, 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
