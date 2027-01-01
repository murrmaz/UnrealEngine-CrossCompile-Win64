// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkinnedMeshComponentScopes.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Tests/AutomationCommon.h"

namespace UE::SkinnedMesh::ComponentScopesTests
{
namespace
{
	/** A world with two components that use one mesh and a third that uses another mesh, which the scopes must leave alone. */
	struct FScopesTestScene
	{
		FTestWorldWrapper WorldWrapper;
		USkeletalMesh* Mesh = nullptr;
		USkeletalMesh* OtherMesh = nullptr;
		USkeletalMeshComponent* First = nullptr;
		USkeletalMeshComponent* Second = nullptr;
		USkeletalMeshComponent* Other = nullptr;

		~FScopesTestScene()
		{
			// The world owns the components directly, without an actor, so destroying the world doesn't unregister them.
			for (USkeletalMeshComponent* Component : { First, Second, Other })
			{
				if (Component)
				{
					Component->DestroyComponent();
				}
			}
		}

		bool Create(FAutomationTestBase& Test)
		{
			Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
			OtherMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EditorMeshes/SkeletalMesh/DefaultSkeletalMesh.DefaultSkeletalMesh"));
			if (!Test.TestNotNull(TEXT("The mesh loads"), Mesh) || !Test.TestNotNull(TEXT("The other mesh loads"), OtherMesh)
				|| !Test.TestTrue(TEXT("The test world is created"), WorldWrapper.CreateTestWorld(EWorldType::EditorPreview)))
			{
				return false;
			}

			First = AddComponent(*Mesh);
			Second = AddComponent(*Mesh);
			Other = AddComponent(*OtherMesh);
			return Test.TestTrue(TEXT("The components start with render state"), First->IsRenderStateCreated() && Second->IsRenderStateCreated() && Other->IsRenderStateCreated());
		}

		void TestRestored(FAutomationTestBase& Test, const TCHAR* ScopeName) const
		{
			for (const USkeletalMeshComponent* Component : { First, Second, Other })
			{
				Test.TestTrue(FString::Printf(TEXT("%s: every component is registered afterwards"), ScopeName), Component->IsRegistered());
				Test.TestTrue(FString::Printf(TEXT("%s: every component has render state afterwards"), ScopeName), Component->IsRenderStateCreated());
			}
		}

	private:
		USkeletalMeshComponent* AddComponent(USkeletalMesh& InMesh) const
		{
			UWorld* World = WorldWrapper.GetTestWorld();
			USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(World, NAME_None, RF_Transient);
			Component->SetSkeletalMeshAsset(&InMesh);
			Component->RegisterComponentWithWorld(World);
			return Component;
		}
	};

	bool CanRunScopesTest(FAutomationTestBase& Test)
	{
		if (!FApp::CanEverRender())
		{
			Test.AddInfo(TEXT("Skipped: this process doesn't render, so components have no render state."));
			return false;
		}
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkinnedMeshRecreateRenderStateScopeTest,
	"System.Engine.SkinnedMesh.ComponentScopes.RecreateRenderState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkinnedMeshRecreateRenderStateScopeTest::RunTest(const FString& Parameters)
{
	if (!CanRunScopesTest(*this))
	{
		return true;
	}

	FScopesTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	int32 NumMeshComponents = 0;
	{
		const FSkinnedMeshComponentRecreateRenderStateContext Scope(Scene.Mesh);
		NumMeshComponents = Scope.NumComponents();
		TestTrue(TEXT("One mesh: both of its components are gathered"), NumMeshComponents >= 2);
		TestFalse(TEXT("One mesh: the first component has no render state in the scope"), Scene.First->IsRenderStateCreated());
		TestFalse(TEXT("One mesh: the second component has no render state in the scope"), Scene.Second->IsRenderStateCreated());
		TestTrue(TEXT("One mesh: the components stay registered"), Scene.First->IsRegistered() && Scene.Second->IsRegistered());
		TestTrue(TEXT("One mesh: the component of the other mesh keeps its render state"), Scene.Other->IsRenderStateCreated());
	}
	Scene.TestRestored(*this, TEXT("One mesh"));

	{
		USkinnedAsset* Meshes[] = { Scene.Mesh, Scene.OtherMesh };
		const FSkinnedMeshComponentRecreateRenderStateContext Scope(Meshes);
		TestTrue(TEXT("Two meshes: the component of the other mesh is gathered too"), Scope.NumComponents() > NumMeshComponents);
		TestFalse(TEXT("Two meshes: the component of the first mesh has no render state in the scope"), Scene.First->IsRenderStateCreated());
		TestFalse(TEXT("Two meshes: the component of the other mesh has no render state in the scope"), Scene.Other->IsRenderStateCreated());
	}
	Scene.TestRestored(*this, TEXT("Two meshes"));

	{
		const FSkinnedMeshComponentRecreateRenderStateContext Scope(nullptr);
		TestFalse(TEXT("No mesh: the component of the first mesh has no render state in the scope"), Scene.First->IsRenderStateCreated());
		TestFalse(TEXT("No mesh: the component of the other mesh has no render state in the scope"), Scene.Other->IsRenderStateCreated());
	}
	Scene.TestRestored(*this, TEXT("No mesh"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshReregisterScopeTest,
	"System.Engine.SkinnedMesh.ComponentScopes.Reregister",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshReregisterScopeTest::RunTest(const FString& Parameters)
{
	if (!CanRunScopesTest(*this))
	{
		return true;
	}

	FScopesTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	{
		const FScopedSkeletalMeshReregisterContexts Scope(Scene.Mesh);
		TestFalse(TEXT("The first component is unregistered in the scope"), Scene.First->IsRegistered());
		TestFalse(TEXT("The second component is unregistered in the scope"), Scene.Second->IsRegistered());
		TestTrue(TEXT("The component of the other mesh stays registered"), Scene.Other->IsRegistered());
	}
	Scene.TestRestored(*this, TEXT("Reregister"));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshPostEditChangeScopeTest,
	"System.Engine.SkinnedMesh.ComponentScopes.PostEditChange",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshPostEditChangeScopeTest::RunTest(const FString& Parameters)
{
	if (!CanRunScopesTest(*this))
	{
		return true;
	}

	FScopesTestScene Scene;
	if (!Scene.Create(*this))
	{
		return false;
	}

	// The mesh isn't changed, so it doesn't need a PostEditChange that rebuilds it.
	constexpr bool bCallPostEditChange = false;
	{
		constexpr bool bReregisterComponents = true;
		FScopedSkeletalMeshPostEditChange Scope(nullptr, bCallPostEditChange, bReregisterComponents);
		TestTrue(TEXT("The components stay registered while the scope has no mesh"), Scene.First->IsRegistered());

		Scope.SetSkeletalMesh(Scene.Mesh);
		TestFalse(TEXT("The first component is unregistered in the scope"), Scene.First->IsRegistered());
		TestFalse(TEXT("The second component is unregistered in the scope"), Scene.Second->IsRegistered());
		TestTrue(TEXT("The component of the other mesh stays registered"), Scene.Other->IsRegistered());

		{
			const FScopedSkeletalMeshPostEditChange InnerScope(Scene.Mesh, bCallPostEditChange, bReregisterComponents);
		}
		TestFalse(TEXT("The end of an inner scope doesn't register the components"), Scene.First->IsRegistered());
	}
	Scene.TestRestored(*this, TEXT("PostEditChange"));

	{
		constexpr bool bReregisterComponents = false;
		const FScopedSkeletalMeshPostEditChange Scope(Scene.Mesh, bCallPostEditChange, bReregisterComponents);
		TestTrue(TEXT("The components stay registered when the scope doesn't reregister them"), Scene.First->IsRegistered() && Scene.First->IsRenderStateCreated());
	}
	Scene.TestRestored(*this, TEXT("PostEditChange without reregistering"));

	return true;
}

} // namespace UE::SkinnedMesh::ComponentScopesTests

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
