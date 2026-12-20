// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "IMeshPaintComponentAdapter.h"
#include "MeshPaintComponentAdapterFactory.h"
#include "MeshPaintHelpers.h"
#include "MeshPaintStaticMeshAdapter.h"
#include "Misc/ScopeExit.h"
#include "MeshPaintSelection.h"
#include "MeshPaintSession.h"
#include "MeshPaintStrokeUtils.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::MeshPaintingToolset::Tests
{
	/** A cube actor in the editor world. Not transient: the selection skips transient components. */
	class FSelectionTestScene
	{
	public:
		FSelectionTestScene()
		{
			World = (GEditor != nullptr) ? GEditor->GetEditorWorldContext().World() : nullptr;
			UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
			if (World == nullptr || CubeMesh == nullptr)
			{
				return;
			}
			bLevelWasDirty = World->GetOutermost()->IsDirty();
			Actor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform::Identity);
			if (Actor != nullptr)
			{
				Component = Actor->GetStaticMeshComponent();
				Component->SetMobility(EComponentMobility::Movable);
				Component->SetStaticMesh(CubeMesh);
			}
		}

		~FSelectionTestScene()
		{
			if (World == nullptr)
			{
				return;
			}
			if (IsValid(Actor))
			{
				World->DestroyActor(Actor);
			}
			World->GetOutermost()->SetDirtyFlag(bLevelWasDirty);
		}

		UWorld* World = nullptr;
		AStaticMeshActor* Actor = nullptr;
		UStaticMeshComponent* Component = nullptr;

	private:
		bool bLevelWasDirty = false;
	};

	/** What an adapter's OnAdded changes on its component and OnRemoved gives back, as the geometry collection adapter does with bone colors. */
	struct FHookState
	{
		bool bShown = true;
		int32 NumAdded = 0;
		int32 NumRemoved = 0;
	};

	class FHookCountingAdapter final : public FMeshPaintStaticMeshComponentAdapter
	{
	public:
		explicit FHookCountingAdapter(FHookState& InOutState)
			: State(InOutState)
		{
		}

		virtual void OnAdded() override
		{
			++State.NumAdded;
			bSavedShown = State.bShown;
			State.bShown = false;
		}

		virtual void OnRemoved() override
		{
			++State.NumRemoved;
			State.bShown = bSavedShown;
			bSavedShown = false;
		}

	private:
		FHookState& State;
		bool bSavedShown = false;
	};

	/** Builds FHookCountingAdapter for components tagged HookTestTag, nothing for the others. */
	class FHookCountingAdapterFactory final : public IMeshPaintComponentAdapterFactory
	{
	public:
		static inline const FName HookTestTag = TEXT("MeshPaintHookTest");

		explicit FHookCountingAdapterFactory(FHookState& InOutState)
			: State(InOutState)
		{
		}

		virtual TSharedPtr<IMeshPaintComponentAdapter> Construct(UMeshComponent* InComponent, int32 InMeshLODIndex) const override
		{
			if (InComponent == nullptr || !InComponent->ComponentHasTag(HookTestTag))
			{
				return nullptr;
			}
			TSharedRef<FHookCountingAdapter> Adapter = MakeShared<FHookCountingAdapter>(State);
			if (!Adapter->Construct(InComponent, InMeshLODIndex))
			{
				return nullptr;
			}
			return Adapter;
		}

		virtual void InitializeAdapterGlobals() override {}
		virtual void AddReferencedObjectsGlobals(FReferenceCollector& Collector) override {}
		virtual void CleanupGlobals() override {}

	private:
		FHookState& State;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintSelectionForcedLODTest, "Editor.MeshPainting.Toolset.Selection.ForcedLODRestore", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintSelectionForcedLODTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingToolset;

	Tests::FSelectionTestScene Scene;
	if (Scene.Component == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	// ForcedLodModel is 0 for none, else the LOD plus one. Caching the selection for LOD 0 forces 1.
	const int32 OriginalSetting = 3;
	UMeshComponent* Components[] = { Scene.Component };

	auto Cache = [&](FMeshPaintSelection& InOutSelection)
	{
		Scene.Component->SetForcedLodModel(OriginalSetting);
		InOutSelection.AddSelectedComponents(Components);
		InOutSelection.CacheSelectionData(0);
		TestEqual(TEXT("Caching the selection forces the paint LOD"), Scene.Component->ForcedLodModel, 1);
		TestEqual(TEXT("The component is paintable"), InOutSelection.GetPaintableComponents().Num(), 1);
	};

	{
		FMeshPaintSelection Selection;
		Cache(Selection);
		Selection.Refresh();
		TestEqual(TEXT("Refresh restores the forced LOD"), Scene.Component->ForcedLodModel, OriginalSetting);
	}
	{
		FMeshPaintSelection Selection;
		Cache(Selection);
		Selection.Reset();
		TestEqual(TEXT("Reset restores the forced LOD"), Scene.Component->ForcedLodModel, OriginalSetting);
	}
	{
		FMeshPaintSelection Selection;
		Cache(Selection);
		Selection.ClearPaintableComponents();
		TestEqual(TEXT("Clearing the paintable components restores the forced LOD"), Scene.Component->ForcedLodModel, OriginalSetting);
	}
	{
		{
			FMeshPaintSelection Selection;
			Cache(Selection);
		}
		TestEqual(TEXT("Destroying the selection restores the forced LOD"), Scene.Component->ForcedLodModel, OriginalSetting);
	}

	Scene.Component->SetForcedLodModel(0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintSelectionSharedAdapterTest, "Editor.MeshPainting.Toolset.Selection.SharedAdapter", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintSelectionSharedAdapterTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingToolset;

	Tests::FSelectionTestScene Scene;
	if (Scene.Component == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	FMeshPaintSelection Selection;
	UMeshComponent* Components[] = { Scene.Component };
	Selection.AddSelectedComponents(Components);
	Selection.CacheSelectionData(0);

	const TSharedPtr<IMeshPaintComponentAdapter> Adapter = Selection.GetAdapterForComponent(Scene.Component);
	TestTrue(TEXT("The selection has an adapter for the paintable component"), Adapter.IsValid());
	TestTrue(TEXT("Strokes on the selection's session get the same adapter"), Selection.GetSession().GetAdapterCache().FindOrCreate(Scene.Component, 0) == Adapter);
	TestFalse(TEXT("A cached selection needs no recache"), Selection.NeedsRecache());

	Selection.Refresh();
	TestFalse(TEXT("Refresh drops the selection's adapters"), Selection.GetAdapterForComponent(Scene.Component).IsValid());
	TestTrue(TEXT("Refresh drops the session's adapters"), Selection.GetSession().GetAdapterCache().FindOrCreate(Scene.Component, 0) != Adapter);
	TestTrue(TEXT("Refresh asks for a recache"), Selection.NeedsRecache());

	Scene.Component->SetForcedLodModel(0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintSelectionSupportStateFreshAdapterTest, "Editor.MeshPainting.Toolset.Selection.SupportStateBuildsFreshAdapters", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintSelectionSupportStateFreshAdapterTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingToolset;

	Tests::FSelectionTestScene Scene;
	if (Scene.Component == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	// A component that was unpaintable once, here while it had no mesh, is supported once it can be painted.
	UStaticMesh* CubeMesh = Scene.Component->GetStaticMesh();
	Scene.Component->SetStaticMesh(nullptr);
	FMeshPaintSelection Selection;
	TestFalse(TEXT("No adapter without a mesh"), Selection.GetSession().GetAdapterCache().FindOrCreate(Scene.Component, 0).IsValid());

	Scene.Component->SetStaticMesh(CubeMesh);
	UMeshComponent* Components[] = { Scene.Component };
	Selection.AddSelectedComponents(Components);
	Selection.UpdatePaintSupportState();
	TestTrue(TEXT("The support state builds a fresh adapter"), Selection.GetAdapterForComponent(Scene.Component).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintSelectionBalancedHooksTest, "Editor.MeshPainting.Toolset.Selection.BalancedAdapterHooks", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintSelectionBalancedHooksTest::RunTest(const FString& Parameters)
{
	using namespace UE::MeshPaintingToolset;

	Tests::FSelectionTestScene Scene;
	if (Scene.Component == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world or no cube mesh."));
		return true;
	}

	Tests::FHookState State;
	const TSharedRef<IMeshPaintComponentAdapterFactory> Factory = MakeShared<Tests::FHookCountingAdapterFactory>(State);
	UE::MeshPaintingCore::RegisterAdapterFactory(Factory);
	Scene.Component->ComponentTags.Add(Tests::FHookCountingAdapterFactory::HookTestTag);
	ON_SCOPE_EXIT
	{
		UE::MeshPaintingCore::UnregisterAdapterFactory(Factory);
		Scene.Component->ComponentTags.Remove(Tests::FHookCountingAdapterFactory::HookTestTag);
		Scene.Component->SetForcedLodModel(0);
	};

	UMeshComponent* Components[] = { Scene.Component };
	{
		// A selection change recaches without a refresh, as UMeshPaintMode::UpdateSelectedMeshes does.
		FMeshPaintSelection Selection;
		Selection.AddSelectedComponents(Components);
		Selection.CacheSelectionData(0);
		TestFalse(TEXT("OnAdded changed the component"), State.bShown);
		Selection.Reset();
		Selection.AddSelectedComponents(Components);
		Selection.CacheSelectionData(0);
		Selection.Refresh();
		TestEqual(TEXT("Every OnAdded has its OnRemoved"), State.NumRemoved, State.NumAdded);
		TestTrue(TEXT("The component gets back what it had after a recache and a refresh"), State.bShown);
	}

	State = Tests::FHookState();
	{
		// The support state builds adapters it never adds, so they get no OnRemoved.
		FMeshPaintSelection Selection;
		Selection.AddSelectedComponents(Components);
		Selection.UpdatePaintSupportState();
		Selection.Refresh();
		TestEqual(TEXT("An adapter that was never added is not removed"), State.NumRemoved, 0);
		TestTrue(TEXT("The support state leaves the component as it was"), State.bShown);
	}

	State = Tests::FHookState();
	{
		{
			FMeshPaintSelection Selection;
			Selection.AddSelectedComponents(Components);
			Selection.CacheSelectionData(0);
		}
		TestTrue(TEXT("Destroying the selection gives the component back what it had"), State.bShown);
		TestEqual(TEXT("Destroying the selection removes what it added"), State.NumRemoved, State.NumAdded);
	}
	return true;
}

// The subsystem is deprecated, this covers it until it is removed.
PRAGMA_DISABLE_DEPRECATION_WARNINGS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintSelectionSubsystemWithoutSelectionTest, "Editor.MeshPainting.Toolset.Selection.SubsystemWithoutSelection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintSelectionSubsystemWithoutSelectionTest::RunTest(const FString& Parameters)
{
	UMeshPaintingSubsystem* Subsystem = (GEngine != nullptr) ? GEngine->GetEngineSubsystem<UMeshPaintingSubsystem>() : nullptr;
	if (Subsystem == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no mesh painting subsystem."));
		return true;
	}
	if (UE::MeshPaintingToolset::FMeshPaintSelection::GetActive() != nullptr)
	{
		AddInfo(TEXT("Skipped, the mesh paint mode is open."));
		return true;
	}

	UE::MeshPaintingToolset::Tests::FSelectionTestScene Scene;
	Subsystem->Refresh();
	Subsystem->ResetState();
	Subsystem->CacheSelectionData(0, 0);
	Subsystem->UpdatePaintSupportState();
	if (Scene.Component != nullptr)
	{
		Subsystem->AddSelectedMeshComponents({ Scene.Component });
		TestFalse(TEXT("No adapter without a selection"), Subsystem->GetAdapterForComponent(Scene.Component).IsValid());
	}
	TestEqual(TEXT("No selected components without a selection"), Subsystem->GetSelectedMeshComponents().Num(), 0);
	TestEqual(TEXT("No paintable components without a selection"), Subsystem->GetPaintableMeshComponents().Num(), 0);
	TestFalse(TEXT("No vertex paint support without a selection"), Subsystem->GetSelectionSupportsVertexPaint());
	return true;
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

#endif
