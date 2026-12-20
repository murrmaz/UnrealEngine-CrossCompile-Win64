// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Application/ThrottleManager.h"
#include "CapsuleLightEntityComponent.h"
#include "DragAndDrop/Widgets/PreviewWidgetDropHandler.h"
#include "Editor.h"
#include "Elements/Framework/TypedElementHandle.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityMassHelper.h"
#include "EntityTypedElementSupport.h"
#include "FileHelpers.h"
#include "HAL/IConsoleManager.h"
#include "HitProxies.h"
#include "InstancedStaticMeshSceneProxyDesc.h"
#include "Light/MassEngineLightFragments.h"
#include "LightEntityComponent.h"
#include "Mass/EntityManager.h"
#include "Mass/EntityView.h"
#include "Mesh/MassEngineMeshFragments.h"
#include "Mesh/MassPrimitiveRenderStateHelper.h"
#include "MeshEntityComponent.h"
#include "MeshEntityComponentBaseImpl.h"
#include "Misc/App.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Misc/PackageName.h"
#include "PrimitiveSceneProxyDesc.h"
#include "RectLightEntityComponent.h"
#include "SceneGraphMassCVarNames.h"
#include "SceneGraphTestFixtures.h"
#include "SphereLightEntityComponent.h"
#include "SpotLightEntityComponent.h"
#include "StaticMeshSceneProxyDesc.h"
#include "Templates/RefCounting.h"
#include "TransformEntityComponent.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

/**
 * The editor flow that leaked a scene proxy, run once per kind of render state SceneGraph presents through Mass.
 * A Mass entity in the level editor world is moved through the editor transform path,
 * which removes and re-adds the entity and recreates its Mass entity each time.
 * The level is then replaced with the entity still in it.
 * FScene's destructor checks that no primitive remains,
 * so under a rendering RHI a leaked primitive proxy is fatal within the next frames.
 * NullRHI never creates a proxy.
 */
namespace SceneGraphMassEditorTests
{
	using namespace SceneGraphTestFixtures;

	/** What the entity under test carries, one complex test case per value. */
	enum class EEntityKind : uint8
	{
		/** The sphere light the level places, switched to the Mass path by its first re-add. */
		LevelLight,
		SphereLight,
		SpotLight,
		RectLight,
		CapsuleLight,
		/** A static mesh through the per-entity primitive proxy. */
		StaticMesh,
		/** A static mesh through the automatic instanced static mesh path. */
		AutoISMMesh,
		/** A primitive proxy and a light proxy on one entity. */
		MeshAndSphereLight,
		Num,
	};

	static const TCHAR* const EntityKindNames[] =
	{
		TEXT("LevelLight"),
		TEXT("SphereLight"),
		TEXT("SpotLight"),
		TEXT("RectLight"),
		TEXT("CapsuleLight"),
		TEXT("StaticMesh"),
		TEXT("AutoISMMesh"),
		TEXT("MeshAndSphereLight"),
	};
	static_assert(UE_ARRAY_COUNT(EntityKindNames) == static_cast<SIZE_T>(EEntityKind::Num), "Every entity kind needs a test case name");

	/** Whether this kind presents a light through Mass in an editor world. */
	static bool PresentsLightThroughMass(const EEntityKind Kind)
	{
		switch (Kind)
		{
		case EEntityKind::LevelLight:
		case EEntityKind::SphereLight:
		case EEntityKind::MeshAndSphereLight:
			return UE::SceneGraphLights::UsesEditorLightIcon(ESceneGraphLightType::Sphere);
		case EEntityKind::SpotLight:
			return UE::SceneGraphLights::UsesEditorLightIcon(ESceneGraphLightType::Spot);
		case EEntityKind::RectLight:
			return UE::SceneGraphLights::UsesEditorLightIcon(ESceneGraphLightType::Rect);
		case EEntityKind::CapsuleLight:
			return UE::SceneGraphLights::UsesEditorLightIcon(ESceneGraphLightType::Capsule);
		default:
			return false;
		}
	}

	static bool CarriesMesh(const EEntityKind Kind)
	{
		return Kind == EEntityKind::StaticMesh || Kind == EEntityKind::AutoISMMesh || Kind == EEntityKind::MeshAndSphereLight;
	}

	/**
	 * State the latent steps share.
	 * The entity is owned by the editor world, so it is held weakly.
	 * The console overrides live here rather than on the test's stack
	 * because they start in a latent step, after the level load.
	 */
	struct FState
	{
		EEntityKind Kind = EEntityKind::Num;
		TWeakObjectPtr<verse::entity> Entity;
		TOptional<FScopedBoolCVar> MassLights;
		TOptional<FScopedBoolCVar> MassRendering;
		TOptional<FScopedBoolCVar> AutoISM;
	};

	/**
	 * The VersePrototypes levels the leak was seen with.
	 * A project without them runs the flow on its current editor world.
	 */
	static const TCHAR* LightMapPackage = TEXT("/VerseContent/Levels/LightTest");
	static const TCHAR* NextMapPackage = TEXT("/CoreEntityPrototype/PrefabsPrototype");

	/**
	 * Loads the map through the editor command the level menu uses, which does not prompt for unsaved changes.
	 * Returns false when the project has no such map.
	 */
	static bool LoadMapIfPresent(const TCHAR* PackageName)
	{
		FString Filename;
		if (!FPackageName::DoesPackageExist(PackageName, &Filename))
		{
			return false;
		}
		return GEditor->Exec(nullptr, *FString::Printf(TEXT("MAP LOAD FILE=\"%s\" TEMPLATE=0 SHOWPROGRESS=0"), *Filename));
	}

	/** A sphere light entity already in the given world, as a level places it. */
	static verse::entity* FindSceneLightEntity(const TNotNull<UWorld*> World)
	{
		for (TObjectIterator<verse::sphere_light_component> It; It; ++It)
		{
			verse::entity* Entity = It->GetEntity();
			if (Entity && Entity->GetWorld() == World && Entity->IsInScene())
			{
				return Entity;
			}
		}
		return nullptr;
	}

	/**
	 * An entity carrying the kind's components,
	 * created under the world's root simulation entity and added to the scene.
	 */
	static verse::entity* CreateSceneEntity(FAutomationTestBase& Test, const TNotNull<UWorld*> World, const EEntityKind Kind)
	{
		verse::simulation_entity* Root = ResolveRootSimulationEntity(Test, World);
		verse::entity* Child = Root ? CreateDetachedChildUnder(Test, Root) : nullptr;
		if (!Child)
		{
			return nullptr;
		}

		if (CarriesMesh(Kind))
		{
			verse::mesh_component* MeshComponent = Child->GetOrCreateComponentByType<verse::mesh_component>();
			if (!MeshComponent || !BindCubeMesh(Test, MeshComponent))
			{
				return nullptr;
			}
		}
		switch (Kind)
		{
		case EEntityKind::SphereLight:
		case EEntityKind::MeshAndSphereLight:
			Child->GetOrCreateComponentByType<verse::sphere_light_component>();
			break;
		case EEntityKind::SpotLight:
			Child->GetOrCreateComponentByType<verse::spot_light_component>();
			break;
		case EEntityKind::RectLight:
			Child->GetOrCreateComponentByType<verse::rect_light_component>();
			break;
		case EEntityKind::CapsuleLight:
			Child->GetOrCreateComponentByType<verse::capsule_light_component>();
			break;
		default:
			break;
		}

		if (!Root->AddEntitiesNative({ Child }))
		{
			Test.AddError(TEXT("Adding the entity to the scene failed"));
			return nullptr;
		}
		return Child;
	}

	/**
	 * Whether every kind's create pass has run on the entity, which under NullRHI is all that can be observed.
	 * The automatic instanced path carries no created tag.
	 */
	static bool HasRunCreatePasses(FAutomationTestBase& Test, const TNotNull<verse::entity*> Entity, const EEntityKind Kind)
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		if (!View.IsValid())
		{
			Test.AddError(TEXT("The entity has no Mass representation after the editor moves"));
			return false;
		}
		bool bCreated = true;
		if (PresentsLightThroughMass(Kind) && !View.HasTag<FMassLightSceneProxyCreatedTag>())
		{
			Test.AddError(TEXT("The light's create pass has not run after the editor moves"));
			bCreated = false;
		}
		if (!PresentsLightThroughMass(Kind) && View.HasTag<FMassLightSceneProxyCreatedTag>())
		{
			Test.AddError(TEXT("A Mass light proxy was created when the entity should not present a light through Mass"));
			bCreated = false;
		}
		if ((Kind == EEntityKind::StaticMesh || Kind == EEntityKind::MeshAndSphereLight) && !View.HasTag<FMassSceneProxyCreatedTag>())
		{
			Test.AddError(TEXT("The mesh's create pass has not run after the editor moves"));
			bCreated = false;
		}
		return bCreated;
	}

	/** The three per-entity mesh render-state processors and a helper to run them in pipeline order. */
	struct FMeshRenderStateProcessors
	{
		UMassProcessor* Setup = nullptr;
		UMassProcessor* DirtyUpdate = nullptr;
		UMassProcessor* Create = nullptr;

		/** Creates all three processors against Fixture; returns false after reporting if any fails. */
		bool Initialize(FAutomationTestBase& Test, FSceneGraphGameWorldFixture& Fixture)
		{
			Setup = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassSetupRenderStateProcessor"));
			DirtyUpdate = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassRenderStateDirtyUpdateProcessor")
				, Fixture.WorldWrapper.GetTestWorld());
			Create = CreateProcessorByPath(Test, Fixture, TEXT("/Script/MassEngine.MassCreateRenderStateProcessor"));
			return Setup != nullptr && DirtyUpdate != nullptr && Create != nullptr;
		}

		/** Runs the setup, dirty-update, and create passes in order. */
		void RunAll(FSceneGraphGameWorldFixture& Fixture) const
		{
			RunProcessor(Fixture, Setup);
			RunProcessor(Fixture, DirtyUpdate);
			RunProcessor(Fixture, Create);
		}
	};

	/**
	 * Resolves the AutoISM group's FMassRenderISMFragment linked from InstanceView.
	 * Reports a test error and returns nullptr when the instance has no valid link or group fragment.
	 */
	static const FMassRenderISMFragment* ResolveLinkedISMFragment(FAutomationTestBase& Test
		, const FMassEntityManager& EntityManager, const FMassEntityView& InstanceView, const TCHAR* Context)
	{
		const FMassRenderISMLinkFragment* LinkFragment = InstanceView.GetConstSharedFragmentDataPtr<FMassRenderISMLinkFragment>();
		if (!LinkFragment)
		{
			Test.AddError(FString::Printf(TEXT("%s: has ISM link fragment"), Context));
			return nullptr;
		}
		if (!EntityManager.IsEntityValid(LinkFragment->LinkedEntityHandle))
		{
			Test.AddError(FString::Printf(TEXT("%s: linked ISM group entity is valid"), Context));
			return nullptr;
		}
		const FMassEntityView GroupView(EntityManager, LinkFragment->LinkedEntityHandle);
		const FMassRenderISMFragment* ISMFragment = GroupView.GetFragmentDataPtr<FMassRenderISMFragment>();
		if (!ISMFragment)
		{
			Test.AddError(FString::Printf(TEXT("%s: ISM group has render ISM fragment"), Context));
			return nullptr;
		}
		return ISMFragment;
	}

	/** Expected editor visualization fragment and scene proxy descriptor fields for a Mass mesh. */
	struct FExpectedEditorVisualizationState
	{
		bool bSelected = false;
		bool bHiddenInEditor = false;
		bool bLevelInstanceEditing = false;
		FColor OverlayColor = FColor(ForceInitToZero);
	};

	/**
	 * Verifies that EntityView carries an FMassEditorVisualizationFragment matching Expected.
	 * Returns false after reporting the first mismatch.
	 */
	static bool VerifyEditorVisualizationFragment(FAutomationTestBase& Test, const FMassEntityView& EntityView
		, const FExpectedEditorVisualizationState& Expected, const TCHAR* Context)
	{
		if (!Test.TestTrue(FString::Printf(TEXT("%s: Mass entity is valid"), Context), EntityView.IsValid()))
		{
			return false;
		}
		const FMassEditorVisualizationFragment* EditorFragment = EntityView.GetConstSharedFragmentDataPtr<FMassEditorVisualizationFragment>();
		if (!EditorFragment)
		{
			Test.AddError(FString::Printf(TEXT("%s: editor visualization fragment is published"), Context));
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: fragment bShouldRenderSelected matches"), Context)
			, static_cast<bool>(EditorFragment->bShouldRenderSelected), Expected.bSelected))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: fragment bHiddenInEditor matches"), Context)
			, static_cast<bool>(EditorFragment->bHiddenInEditor), Expected.bHiddenInEditor))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: fragment bLevelInstanceEditingState matches"), Context)
			, static_cast<bool>(EditorFragment->bLevelInstanceEditingState), Expected.bLevelInstanceEditing))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: fragment OverlayColor matches"), Context)
			, EditorFragment->OverlayColor, Expected.OverlayColor))
		{
			return false;
		}
		return true;
	}

	/**
	 * Verifies that a scene proxy descriptor's editor visualization fields match Expected.
	 * Returns false after reporting the first mismatch.
	 */
	static bool VerifySceneProxyDescEditorState(FAutomationTestBase& Test, const FPrimitiveSceneProxyDesc* ProxyDesc
		, const FExpectedEditorVisualizationState& Expected, const TCHAR* Context)
	{
		if (!ProxyDesc)
		{
			Test.AddError(FString::Printf(TEXT("%s: scene proxy desc exists"), Context));
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc bShouldRenderSelected matches"), Context)
			, static_cast<bool>(ProxyDesc->bShouldRenderSelected), Expected.bSelected))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc bSelected matches"), Context)
			, static_cast<bool>(ProxyDesc->bSelected), Expected.bSelected))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc bIsVisibleEditor matches"), Context)
			, static_cast<bool>(ProxyDesc->bIsVisibleEditor), !Expected.bHiddenInEditor))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc bLevelInstanceEditingState matches"), Context)
			, static_cast<bool>(ProxyDesc->bLevelInstanceEditingState), Expected.bLevelInstanceEditing))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc OverlayColor matches"), Context)
			, ProxyDesc->OverlayColor, Expected.OverlayColor))
		{
			return false;
		}
		if (!Test.TestEqual(FString::Printf(TEXT("%s: proxy desc bWantsEditorEffects matches overlay alpha"), Context)
			, static_cast<bool>(ProxyDesc->bWantsEditorEffects), Expected.OverlayColor.A != 0))
		{
			return false;
		}
		return true;
	}
} // namespace SceneGraphMassEditorTests

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FSceneGraphMassEditorMoveThenLevelChangeTest, "System.Engine.SceneGraph.Mass.Editor.MoveThenLevelChangeReleasesRenderState"
	, SceneGraphTestFixtures::EditorWorldTestFlags)

void FSceneGraphMassEditorMoveThenLevelChangeTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	using namespace SceneGraphMassEditorTests;

	// The level light case needs the level; without it the case would only repeat the sphere light one.
	const bool bHasLightMap = FPackageName::DoesPackageExist(LightMapPackage);
	for (int32 KindIndex = 0; KindIndex < static_cast<int32>(EEntityKind::Num); ++KindIndex)
	{
		if (KindIndex == static_cast<int32>(EEntityKind::LevelLight) && !bHasLightMap)
		{
			continue;
		}
		OutBeautifiedNames.Add(EntityKindNames[KindIndex]);
		OutTestCommands.Add(EntityKindNames[KindIndex]);
	}
}

bool FSceneGraphMassEditorMoveThenLevelChangeTest::RunTest(const FString& Parameters)
{
	using namespace SceneGraphMassEditorTests;

	// The map loads below replace the editor world without prompting, so a saved package with unsaved edits would lose them.
	// Packages not on disk yet (an untitled map) carry no work the load could lose.
	TArray<UPackage*> DirtyPackages;
	const auto IgnoreUnsavedPackages = [](UPackage* Package)
	{
		return !FPackageName::DoesPackageExist(Package->GetName());
	};
	FEditorFileUtils::GetDirtyWorldPackages(DirtyPackages, IgnoreUnsavedPackages);
	FEditorFileUtils::GetDirtyContentPackages(DirtyPackages, IgnoreUnsavedPackages);
	if (!DirtyPackages.IsEmpty())
	{
		AddWarning(FString::Printf(TEXT("Skipped: %d package(s) have unsaved edits (%s), and this test replaces the editor world without prompting")
			, DirtyPackages.Num(), *DirtyPackages[0]->GetName()));
		return true;
	}

	TSharedRef<FState> State = MakeShared<FState>();
	for (int32 KindIndex = 0; KindIndex < static_cast<int32>(EEntityKind::Num); ++KindIndex)
	{
		if (Parameters == EntityKindNames[KindIndex])
		{
			State->Kind = static_cast<EEntityKind>(KindIndex);
		}
	}
	UTEST_TRUE(TEXT("The test parameter names an entity kind"), State->Kind != EEntityKind::Num);

	UTEST_NOT_NULL(TEXT("Editor"), GEditor);

	// The level loads before the console variables are set,
	// so its light switches to the Mass path only on the first re-add.
	// A mesh component picks its implementation at scene entry, so the entity under test is created after the switch.
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([]()
	{
		LoadMapIfPresent(LightMapPackage);
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FEngineWaitLatentCommand(1.0f));
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]()
	{
		State->MassLights.Emplace(UE::SceneGraphConfig::MassLightsRenderingEnabledCVarName, true);
		State->MassRendering.Emplace(UE::SceneGraphConfig::MassRenderingEnabledCVarName, true);
		State->AutoISM.Emplace(UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, State->Kind == EEntityKind::AutoISMMesh);
		UWorld* World = GEditor->GetEditorWorldContext().World();
		if (!World || !World->Scene)
		{
			AddError(TEXT("The editor world has no scene"));
			return true;
		}
		verse::entity* Entity = nullptr;
		if (State->Kind == EEntityKind::LevelLight)
		{
			// No fallback: a fresh light would start on the Mass path and never cover the proxy-to-Mass switch this case exists for.
			Entity = FindSceneLightEntity(World);
			if (!Entity)
			{
				AddError(FString::Printf(TEXT("%s places no sphere light entity in the scene"), LightMapPackage));
			}
		}
		else
		{
			Entity = CreateSceneEntity(*this, World, State->Kind);
		}
		State->Entity = Entity;
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FEngineWaitLatentCommand(0.3f));

	// Drag steps through the editor path, each removing and re-adding the entity.
	// The editor loop runs the Mass simulation phases in between.
	// A headless editor draws no viewport, so each step and the check below send the end-of-frame updates themselves to run the pass at a known point of the step.
	for (int32 Step = 1; Step <= 3; ++Step)
	{
		ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State, Step]()
		{
			verse::entity* Entity = State->Entity.Get();
			verse::transform_component* TransformComponent = Entity ? Entity->GetComponentByType<verse::transform_component>() : nullptr;
			if (!TransformComponent)
			{
				AddError(FString::Printf(TEXT("The entity or its transform component is gone before move step %d"), Step));
				return true;
			}
			// Send the end-of-frame updates first, so the entity the previous step re-added has its render state before this move removes it again.
			if (UWorld* StepWorld = Entity->GetWorld())
			{
				StepWorld->SendAllEndOfFrameUpdates();
			}
			FTransform Moved = TransformComponent->GetGlobalFTransform();
			Moved.AddToTranslation(FVector(10.0 * Step, 0.0, 0.0));
			UE::SceneGraphAPI::SetGlobalTransformOnComponent(TransformComponent, Moved, ETransformElements::Translation);
			return true;
		}));
		ADD_LATENT_AUTOMATION_COMMAND(FEngineWaitLatentCommand(0.3f));
	}

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]()
	{
		verse::entity* Entity = State->Entity.Get();
		if (!Entity)
		{
			AddError(TEXT("The entity is gone after the editor moves"));
			return true;
		}
		if (UWorld* World = Entity->GetWorld())
		{
			World->SendAllEndOfFrameUpdates();
		}
		if (HasRunCreatePasses(*this, Entity, State->Kind))
		{
			AddInfo(FString::Printf(TEXT("Mass entity after the moves: %s"), *UE::SceneGraphAPI::Mass::GetEntityView(Entity).GetEntity().DebugGetDescription()));
		}
		return true;
	}));

	// Restored before the next level loads, so its components start on the default path.
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([State]()
	{
		State->AutoISM.Reset();
		State->MassRendering.Reset();
		State->MassLights.Reset();
		return true;
	}));

	// The world goes away with the entity still in it.
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([]()
	{
		if (!LoadMapIfPresent(NextMapPackage))
		{
			GEditor->NewMap();
		}
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FEngineWaitLatentCommand(0.5f));
	return true;
}

namespace SceneGraphMassEditorTests
{
	/** Exposes the editor tick hold that the drag callbacks drive in production. */
	class FPreviewWidgetDropHandlerUnderTest final : public UE::Editor::FPreviewWidgetDropHandler
	{
	public:
		FPreviewWidgetDropHandlerUnderTest()
			: FPreviewWidgetDropHandler(nullptr)
		{
		}

		using FPreviewWidgetDropHandler::HoldEditorTick;
		using FPreviewWidgetDropHandler::ReleaseEditorTick;
	};
} // namespace SceneGraphMassEditorTests

// The mouse press that starts a drag keeps Slate in responsive mode until release, which stops the editor world tick.
// A drop preview handler lifts that for as long as it owns previews.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneGraphMassEditorDropPreviewHoldsEditorTickTest
	, "System.Engine.SceneGraph.Mass.Editor.DropPreviewHoldsEditorTick", SceneGraphTestFixtures::EditorWorldTestFlags)
bool FSceneGraphMassEditorDropPreviewHoldsEditorTickTest::RunTest(const FString& Parameters)
{
	FSlateThrottleManager& ThrottleManager = FSlateThrottleManager::Get();
	FThrottleRequest ResponsiveMode = ThrottleManager.EnterResponsiveMode();
	ON_SCOPE_EXIT
	{
		ThrottleManager.LeaveResponsiveMode(ResponsiveMode);
	};

	if (ThrottleManager.IsAllowingExpensiveTasks())
	{
		AddInfo(TEXT("Slate throttling is disabled in this session, so the hold has nothing to lift"));
		return true;
	}

	{
		SceneGraphMassEditorTests::FPreviewWidgetDropHandlerUnderTest Handler;
		Handler.HoldEditorTick();
		UTEST_TRUE(TEXT("A held handler lets the editor tick while a mouse press throttles Slate"), ThrottleManager.IsAllowingExpensiveTasks());

		Handler.HoldEditorTick();
		Handler.ReleaseEditorTick();
		UTEST_FALSE(TEXT("A second hold does not stack, so one release restores the throttle"), ThrottleManager.IsAllowingExpensiveTasks());

		Handler.ReleaseEditorTick();
		UTEST_FALSE(TEXT("A release without a hold changes nothing"), ThrottleManager.IsAllowingExpensiveTasks());

		Handler.HoldEditorTick();
		UTEST_TRUE(TEXT("The handler can hold again after a release"), ThrottleManager.IsAllowingExpensiveTasks());
	}
	UTEST_FALSE(TEXT("Destroying a holding handler releases its hold"), ThrottleManager.IsAllowingExpensiveTasks());

	return true;
}

// A Mass mesh_component publishes its entity's typed element at world entry even when it starts hidden.
// Viewport hit proxies resolve the entity once visible, and the fragment stays on the entity across visibility toggles.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneGraphMassEditorHiddenMeshTypedElementTest
	, "System.Engine.SceneGraph.Mass.Editor.HiddenMeshHasTypedElementAndBecomingVisibleIsSelectable", SceneGraphTestFixtures::EditorWorldTestFlags)
bool FSceneGraphMassEditorHiddenMeshTypedElementTest::RunTest(const FString& Parameters)
{
	using namespace SceneGraphTestFixtures;
	using namespace SceneGraphMassEditorTests;

	const FScopedBoolCVar EnableMassRendering{UE::SceneGraphConfig::MassRenderingEnabledCVarName, true};
	const FScopedBoolCVar DisableAutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, false};
	FSceneGraphGameWorldFixture Fixture;
	if (!Fixture.Initialize(*this, EWorldType::Editor))
	{
		return false;
	}

	FMeshRenderStateProcessors RenderStateProcessors;
	if (!RenderStateProcessors.Initialize(*this, Fixture))
	{
		return false;
	}

	const auto GetHelper = [](const TNotNull<verse::entity*> Entity) -> FMassPrimitiveRenderStateHelper*
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		FMassPrimitiveRenderStateFragment* RenderStateFragment = View.IsValid()
			? View.GetFragmentDataPtr<FMassPrimitiveRenderStateFragment>()
			: nullptr;
		return RenderStateFragment != nullptr && RenderStateFragment->HasRenderStateHelper()
			? &RenderStateFragment->GetRenderStateHelper<FMassPrimitiveRenderStateHelper>()
			: nullptr;
	};

	const auto CheckTypedElementFragment = [this](const TNotNull<verse::entity*> Entity, const TCHAR* Context) -> bool
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		UTEST_TRUE(FString::Printf(TEXT("%s: Mass entity is valid"), Context), View.IsValid());
		const FMassTypeElementFragment* TypeElementFragment = View.GetFragmentDataPtr<FMassTypeElementFragment>();
		UTEST_NOT_NULL(FString::Printf(TEXT("%s: typed element fragment is published"), Context), TypeElementFragment);

		const FTypedElementHandle EntityElement = UE::EntityTypedElementSupport::AcquireTypedElementHandle(Entity, /*bAllowCreate*/false);
		UTEST_TRUE(FString::Printf(TEXT("%s: entity typed element handle exists"), Context), EntityElement.IsSet());
		UTEST_TRUE(FString::Printf(TEXT("%s: fragment handle matches entity element"), Context)
			, TypeElementFragment->TypeElementHandle == EntityElement);
		return true;
	};

	const auto CheckTypedElementAndHitProxy = [this, &GetHelper, &CheckTypedElementFragment](
		const TNotNull<verse::entity*> Entity, const TCHAR* Context) -> bool
	{
		if (!CheckTypedElementFragment(Entity, Context))
		{
			return false;
		}
		const FTypedElementHandle EntityElement = UE::EntityTypedElementSupport::AcquireTypedElementHandle(Entity, /*bAllowCreate*/false);
		FMassPrimitiveRenderStateHelper* Helper = GetHelper(Entity);
		UTEST_NOT_NULL(FString::Printf(TEXT("%s: render state helper exists"), Context), Helper);
		TArray<TRefCountPtr<HHitProxy>> HitProxies;
		HHitProxy* HitProxy = Helper->CreatePrimitiveHitProxies(HitProxies);
		UTEST_NOT_NULL(FString::Printf(TEXT("%s: helper creates a hit proxy"), Context), HitProxy);
		UTEST_TRUE(FString::Printf(TEXT("%s: hit proxy resolves entity typed element"), Context), HitProxy->GetElementHandle() == EntityElement);
		return true;
	};

	// Case 1: mesh enters the world hidden without hidden shadow or indirect lighting, then toggles visible -> hidden -> visible.
	{
		verse::entity* Child = nullptr;
		verse::mesh_component* MeshComponent = Fixture.CreateDetachedMeshChild(*this, Child);
		if (!MeshComponent)
		{
			return false;
		}
		MeshComponent->SetIsVisible(Eaccessor{}, false);
		UTEST_TRUE(TEXT("Hidden mesh: adding entity to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));

		{
			const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
			UTEST_TRUE(TEXT("Hidden mesh: Mass entity is valid"), HiddenView.IsValid());
			UTEST_NULL(TEXT("Hidden mesh: no visualization fragment while hidden")
				, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
		}
		if (!CheckTypedElementFragment(Child, TEXT("Hidden mesh at world entry")))
		{
			return false;
		}

		MeshComponent->SetIsVisible(Eaccessor{}, true);
		RenderStateProcessors.RunAll(Fixture);
		if (!CheckTypedElementAndHitProxy(Child, TEXT("Hidden mesh turned visible")))
		{
			return false;
		}

		// Repeated toggles: hiding strips mesh visualization while keeping the entity-owned typed element for later picking.
		MeshComponent->SetIsVisible(Eaccessor{}, false);
		Fixture.EntityManager->FlushCommands();
		{
			const FMassEntityView RehiddenView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
			UTEST_NULL(TEXT("Hidden mesh re-hidden: visualization fragment removed")
				, RehiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
		}
		if (!CheckTypedElementFragment(Child, TEXT("Hidden mesh re-hidden")))
		{
			return false;
		}

		MeshComponent->SetIsVisible(Eaccessor{}, true);
		RenderStateProcessors.RunAll(Fixture);
		if (!CheckTypedElementAndHitProxy(Child, TEXT("Hidden mesh shown again")))
		{
			return false;
		}
	}

	// Case 2: mesh enters the world hidden with CastHiddenShadow and HiddenInGame, so its render state exists while hidden.
	// Turning visible leaves HiddenInGame unchanged, so only FMassEditorVisualizationFragment drives the proxy rebuild.
	{
		verse::entity* ShadowChild = nullptr;
		verse::mesh_component* ShadowMesh = Fixture.CreateDetachedMeshChild(*this, ShadowChild);
		if (!ShadowMesh)
		{
			return false;
		}
		ShadowMesh->SetIsVisible(Eaccessor{}, false);
		ShadowMesh->SetCastHiddenShadow(true);
		ShadowMesh->SetHiddenInGame(true);
		UTEST_TRUE(TEXT("Hidden-shadow mesh: adding entity to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ ShadowChild }));
		RenderStateProcessors.RunAll(Fixture);

		{
			const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(ShadowChild);
			UTEST_NOT_NULL(TEXT("Hidden-shadow mesh: visualization fragment exists while hidden")
				, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
			const FMassEditorVisualizationFragment* EditorFragment = HiddenView.GetConstSharedFragmentDataPtr<FMassEditorVisualizationFragment>();
			UTEST_NOT_NULL(TEXT("Hidden-shadow mesh: editor visualization fragment exists while hidden"), EditorFragment);
			UTEST_TRUE(TEXT("Hidden-shadow mesh: marked hidden in editor while invisible"), EditorFragment->bHiddenInEditor != 0);

			FMassPrimitiveRenderStateHelper* Helper = GetHelper(ShadowChild);
			UTEST_NOT_NULL(TEXT("Hidden-shadow mesh: render state helper exists while hidden"), Helper);
			const FMassRenderStaticMeshFragment* RenderMeshFragment = HiddenView.GetFragmentDataPtr<FMassRenderStaticMeshFragment>();
			UTEST_TRUE(TEXT("Hidden-shadow mesh: proxy desc hidden in editor while invisible")
				, RenderMeshFragment != nullptr
				&& RenderMeshFragment->StaticMeshSceneProxyDesc.IsValid()
				&& !RenderMeshFragment->StaticMeshSceneProxyDesc->bIsVisibleEditor);
			if (FApp::CanEverRender())
			{
				UTEST_TRUE(TEXT("Hidden-shadow mesh: live proxy exists while hidden"), Helper->IsRenderStateCreated());
			}
		}
		if (!CheckTypedElementFragment(ShadowChild, TEXT("Hidden-shadow mesh at world entry")))
		{
			return false;
		}

		ShadowMesh->SetIsVisible(Eaccessor{}, true);
		RunProcessor(Fixture, RenderStateProcessors.Setup);
		RunProcessor(Fixture, RenderStateProcessors.DirtyUpdate);
		{
			const FMassEntityView DirtyView = UE::SceneGraphAPI::Mass::GetEntityView(ShadowChild);
			const FMassEditorVisualizationFragment* EditorFragment = DirtyView.GetConstSharedFragmentDataPtr<FMassEditorVisualizationFragment>();
			UTEST_NOT_NULL(TEXT("Hidden-shadow mesh turned visible: editor visualization fragment exists"), EditorFragment);
			UTEST_FALSE(TEXT("Hidden-shadow mesh turned visible: no longer hidden in editor"), EditorFragment->bHiddenInEditor != 0);

			FMassPrimitiveRenderStateHelper* Helper = GetHelper(ShadowChild);
			UTEST_NOT_NULL(TEXT("Hidden-shadow mesh turned visible: render state helper exists"), Helper);
			const FMassRenderStaticMeshFragment* RenderMeshFragment = DirtyView.GetFragmentDataPtr<FMassRenderStaticMeshFragment>();
			UTEST_TRUE(TEXT("Hidden-shadow mesh turned visible: dirty pass updated proxy desc editor visibility")
				, RenderMeshFragment != nullptr
				&& RenderMeshFragment->StaticMeshSceneProxyDesc.IsValid()
				&& RenderMeshFragment->StaticMeshSceneProxyDesc->bIsVisibleEditor);
			if (FApp::CanEverRender())
			{
				UTEST_FALSE(TEXT("Hidden-shadow mesh turned visible: dirty pass tore down stale proxy"), Helper->IsRenderStateCreated());
				UTEST_FALSE(TEXT("Hidden-shadow mesh turned visible: dirty pass cleared created tag"), DirtyView.HasTag<FMassSceneProxyCreatedTag>());
			}
		}

		RunProcessor(Fixture, RenderStateProcessors.Create);
		if (FApp::CanEverRender())
		{
			FMassPrimitiveRenderStateHelper* Helper = GetHelper(ShadowChild);
			UTEST_TRUE(TEXT("Hidden-shadow mesh turned visible: create pass rebuilt live proxy")
				, Helper != nullptr && Helper->IsRenderStateCreated());
		}
		if (!CheckTypedElementAndHitProxy(ShadowChild, TEXT("Hidden-shadow mesh turned visible")))
		{
			return false;
		}
	}

	// Case 3: hidden mesh under AutoISM turns visible and batches into an ISM group whose per-instance hit proxy resolves its typed element.
	{
		const FScopedBoolCVar EnableAutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, true};
		UMassProcessor* BatchingProcessor = CreateProcessorByPath(*this, Fixture
			, TEXT("/Script/MassEngine.MassInstantiateStaticMeshAndCreateISMRenderStateProcessor"));
		if (!BatchingProcessor)
		{
			return false;
		}

		verse::entity* ISMChild = nullptr;
		verse::mesh_component* ISMMesh = Fixture.CreateDetachedMeshChild(*this, ISMChild);
		if (!ISMMesh)
		{
			return false;
		}
		ISMMesh->SetIsVisible(Eaccessor{}, false);
		UTEST_TRUE(TEXT("AutoISM hidden mesh: adding entity to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ ISMChild }));
		{
			const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
			UTEST_FALSE(TEXT("AutoISM hidden mesh: not an ISM candidate while hidden"), HiddenView.HasTag<FMassRenderISMCandidateTag>());
		}
		if (!CheckTypedElementFragment(ISMChild, TEXT("AutoISM hidden mesh at world entry")))
		{
			return false;
		}

		ISMMesh->SetIsVisible(Eaccessor{}, true);
		RunProcessor(Fixture, BatchingProcessor);
		const FMassEntityView VisibleView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
		UTEST_TRUE(TEXT("AutoISM hidden mesh turned visible: becomes an ISM candidate"), VisibleView.HasTag<FMassRenderISMCandidateTag>());
		const FMassRenderISMInstanceFragment* InstanceFragment = VisibleView.GetFragmentDataPtr<FMassRenderISMInstanceFragment>();
		UTEST_NOT_NULL(TEXT("AutoISM hidden mesh turned visible: has ISM instance fragment"), InstanceFragment);
		const FMassRenderISMFragment* ISMFragment = ResolveLinkedISMFragment(*this, *Fixture.EntityManager, VisibleView
			, TEXT("AutoISM hidden mesh turned visible"));
		if (!ISMFragment)
		{
			return false;
		}
		UTEST_TRUE(TEXT("AutoISM hidden mesh turned visible: ISM group has a hit proxy slot for the instance")
			, ISMFragment->PerInstanceHitProxy.IsValidIndex(InstanceFragment->HitProxyIndex));
		const HHitProxy* PerInstanceHitProxy = ISMFragment->PerInstanceHitProxy[InstanceFragment->HitProxyIndex].GetReference();
		UTEST_NOT_NULL(TEXT("AutoISM hidden mesh turned visible: ISM group owns a per-instance hit proxy"), PerInstanceHitProxy);
		const FTypedElementHandle EntityElement = UE::EntityTypedElementSupport::AcquireTypedElementHandle(ISMChild, /*bAllowCreate*/false);
		UTEST_TRUE(TEXT("AutoISM hidden mesh turned visible: entity element exists"), EntityElement.IsSet());
		UTEST_TRUE(TEXT("AutoISM hidden mesh turned visible: per-instance hit proxy resolves entity element")
			, PerInstanceHitProxy->GetElementHandle() == EntityElement);
	}

	UTEST_TRUE(TEXT("Destroying the world succeeds"), Fixture.WorldWrapper.DestroyTestWorld(false));
	return true;
}

// Editor visualization state (selection, level-instance editing state, overlay color) set on a hidden Mass mesh
// survives world entry, remove/re-add while hidden, and deferred Mass processing when the mesh is later shown.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSceneGraphMassEditorHiddenMeshVisualizationStateTest
	, "System.Engine.SceneGraph.Mass.Editor.HiddenMeshPreservesEditorVisualizationStateWhenShown", SceneGraphTestFixtures::EditorWorldTestFlags)
bool FSceneGraphMassEditorHiddenMeshVisualizationStateTest::RunTest(const FString& Parameters)
{
	using namespace SceneGraphTestFixtures;
	using namespace SceneGraphMassEditorTests;

	const FScopedBoolCVar EnableMassRendering{UE::SceneGraphConfig::MassRenderingEnabledCVarName, true};
	const FScopedBoolCVar DisableAutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, false};
	FSceneGraphGameWorldFixture Fixture;
	if (!Fixture.Initialize(*this, EWorldType::Editor))
	{
		return false;
	}

	FMeshRenderStateProcessors RenderStateProcessors;
	if (!RenderStateProcessors.Initialize(*this, Fixture))
	{
		return false;
	}

	// Verifies a per-entity mesh's FMassEditorVisualizationFragment and FStaticMeshSceneProxyDesc match Expected
	// (including explicit bHiddenInEditor / bIsVisibleEditor state) after the render-state passes have run.
	const auto VerifyEditorStateAndProxyDesc = [this](const TNotNull<verse::entity*> Entity
		, const FExpectedEditorVisualizationState& Expected
		, const TCHAR* Context) -> bool
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		if (!VerifyEditorVisualizationFragment(*this, View, Expected, Context))
		{
			return false;
		}
		const FMassRenderStaticMeshFragment* RenderMeshFragment = View.GetFragmentDataPtr<FMassRenderStaticMeshFragment>();
		UTEST_NOT_NULL(FString::Printf(TEXT("%s: render static mesh fragment exists"), Context), RenderMeshFragment);
		return VerifySceneProxyDescEditorState(*this, RenderMeshFragment->StaticMeshSceneProxyDesc.Get(), Expected, Context);
	};

	// Verifies an AutoISM instance's FMassEditorVisualizationFragment and its linked group's FInstancedStaticMeshSceneProxyDesc
	// match Expected (including explicit editor visibility) after the ISM batching pass has run.
	const auto VerifyISMEditorStateAndProxyDesc = [this, &Fixture](const TNotNull<verse::entity*> Entity
		, const FExpectedEditorVisualizationState& Expected
		, const TCHAR* Context) -> bool
	{
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		if (!VerifyEditorVisualizationFragment(*this, View, Expected, Context))
		{
			return false;
		}
		UTEST_TRUE(FString::Printf(TEXT("%s: entity is an ISM candidate"), Context), View.HasTag<FMassRenderISMCandidateTag>());
		const FMassRenderISMFragment* ISMFragment = ResolveLinkedISMFragment(*this, *Fixture.EntityManager, View, Context);
		if (!ISMFragment)
		{
			return false;
		}
		return VerifySceneProxyDescEditorState(*this, ISMFragment->InstancedStaticMeshSceneProxyDesc.Get(), Expected, Context);
	};

	// Case 1: hidden mesh enters the world with bRenderAsSelected already set, then becomes visible.
	{
		verse::entity* Child = nullptr;
		verse::mesh_component* MeshComponent = Fixture.CreateDetachedMeshChild(*this, Child);
		if (!MeshComponent)
		{
			return false;
		}
		MeshComponent->SetIsVisible(Eaccessor{}, false);
		MeshComponent->Disable();
		UTEST_TRUE(TEXT("Case 1: adding disabled hidden mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));

		// Set while initialized but not added to world, so AddToWorld runs with bRenderAsSelected already true.
		MeshComponent->SetRenderAsSelected(true);
		MeshComponent->Enable();
		MeshComponent->SetIsVisible(Eaccessor{}, true);
		RenderStateProcessors.RunAll(Fixture);

		const FExpectedEditorVisualizationState Expected{ .bSelected = true };
		if (!VerifyEditorStateAndProxyDesc(Child, Expected, TEXT("Hidden world entry with selection then shown")))
		{
			return false;
		}
	}

	// Case 2: hidden mesh enters the world with LevelInstanceEditingState and OverlayColor already set, then becomes visible.
	{
		verse::entity* Child = nullptr;
		verse::mesh_component* MeshComponent = Fixture.CreateDetachedMeshChild(*this, Child);
		if (!MeshComponent)
		{
			return false;
		}
		MeshComponent->SetIsVisible(Eaccessor{}, false);
		MeshComponent->Disable();
		UTEST_TRUE(TEXT("Case 2: adding disabled hidden mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));

		const FColor TestOverlayColor(12, 34, 56, 200);
		MeshComponent->SetLevelInstanceEditingState(true);
		FMeshEntityComponentBaseImpl* BaseImpl = MeshComponent->GetImplementationAs<FMeshEntityComponentBaseImpl>();
		UTEST_NOT_NULL(TEXT("Case 2: mesh component has a base impl"), BaseImpl);
		BaseImpl->SetOverlayColor(TestOverlayColor);
		MeshComponent->Enable();
		MeshComponent->SetIsVisible(Eaccessor{}, true);
		RenderStateProcessors.RunAll(Fixture);

		const FExpectedEditorVisualizationState Expected{ .bLevelInstanceEditing = true, .OverlayColor = TestOverlayColor };
		if (!VerifyEditorStateAndProxyDesc(Child, Expected, TEXT("Hidden world entry with level-instance state and overlay then shown")))
		{
			return false;
		}
	}

	// Case 3: selected while hidden, then removed and re-added while still hidden, then shown.
	{
		verse::entity* Child = nullptr;
		verse::mesh_component* MeshComponent = Fixture.CreateDetachedMeshChild(*this, Child);
		if (!MeshComponent)
		{
			return false;
		}
		MeshComponent->SetIsVisible(Eaccessor{}, false);
		UTEST_TRUE(TEXT("Case 3: adding hidden mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));

		MeshComponent->SetRenderAsSelected(true);
		MeshComponent->SetLevelInstanceEditingState(true);

		UTEST_TRUE(TEXT("Case 3: removing hidden mesh from scene succeeds"), Child->RemoveFromParentNative());
		UTEST_TRUE(TEXT("Case 3: re-adding hidden mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));

		MeshComponent->SetIsVisible(Eaccessor{}, true);
		RenderStateProcessors.RunAll(Fixture);

		const FExpectedEditorVisualizationState Expected{ .bSelected = true, .bLevelInstanceEditing = true };
		if (!VerifyEditorStateAndProxyDesc(Child, Expected, TEXT("Selected while hidden, removed and re-added hidden, then shown")))
		{
			return false;
		}
	}

	// Case 4: visible mesh hidden, then mutated (selection, level-instance editing state, overlay color, SetHiddenInEditor)
	// and shown within one Mass processing window, covering both per-entity and AutoISM paths.
	{
		const FScopedBoolCVar EnableDeferral{TEXT("SceneGraph.Mass.DeferWhileProcessing"), true};
		const FColor TestOverlayColor(12, 34, 56, 200);

		// Case 4a: per-entity path (AutoISM off).
		{
			verse::entity* Child = nullptr;
			verse::mesh_component* MeshComponent = Fixture.CreateDetachedMeshChild(*this, Child);
			if (!MeshComponent)
			{
				return false;
			}
			UTEST_TRUE(TEXT("Case 4a: adding visible mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ Child }));
			RenderStateProcessors.RunAll(Fixture);

			FMeshEntityComponentBaseImpl* BaseImpl = MeshComponent->GetImplementationAs<FMeshEntityComponentBaseImpl>();
			UTEST_NOT_NULL(TEXT("Case 4a: mesh component has a base impl"), BaseImpl);

			// Hide and flush: visualization fragment is stripped while the stale FMassEditorVisualizationFragment stays with bHiddenInEditor=false.
			MeshComponent->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();

			const FExpectedEditorVisualizationState InitialState{};
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a pre-scope: visualization fragment stripped after hide")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, InitialState
					, TEXT("Case 4a pre-scope: stale editor fragment keeps bHiddenInEditor=false")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				MeshComponent->SetRenderAsSelected(true);
				MeshComponent->SetLevelInstanceEditingState(true);
				BaseImpl->SetOverlayColor(TestOverlayColor);
				MeshComponent->SetIsVisible(Eaccessor{}, true);
			}

			// Verify writes stayed deferred until FlushCommands.
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a pre-flush: visualization fragment write is still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, InitialState
					, TEXT("Case 4a pre-flush: deferred editor visualization writes are still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RenderStateProcessors.RunAll(Fixture);

			const FExpectedEditorVisualizationState ExpectedShown
			{
				.bSelected = true,
				.bHiddenInEditor = false,
				.bLevelInstanceEditing = true,
				.OverlayColor = TestOverlayColor,
			};
			if (!VerifyEditorStateAndProxyDesc(Child, ExpectedShown
				, TEXT("Case 4a: hidden per-entity mesh mutated and shown during Mass processing")))
			{
				return false;
			}

			// Deferred SetHiddenInEditor(true) + show keeps the mesh hidden in editor on flush.
			MeshComponent->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a SetHiddenInEditor(true) pre-scope: visualization fragment stripped")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, ExpectedShown
					, TEXT("Case 4a SetHiddenInEditor(true) pre-scope: stale fragment keeps bHiddenInEditor=false")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				BaseImpl->SetHiddenInEditor(true);
				MeshComponent->SetIsVisible(Eaccessor{}, true);
			}
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a SetHiddenInEditor(true) pre-flush: visualization fragment still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, ExpectedShown
					, TEXT("Case 4a SetHiddenInEditor(true) pre-flush: writes still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RenderStateProcessors.RunAll(Fixture);

			FExpectedEditorVisualizationState ExpectedEditorHidden = ExpectedShown;
			ExpectedEditorHidden.bHiddenInEditor = true;
			if (!VerifyEditorStateAndProxyDesc(Child, ExpectedEditorHidden
				, TEXT("Case 4a: deferred SetHiddenInEditor(true) and show")))
			{
				return false;
			}

			// Deferred SetHiddenInEditor(false) + show restores editor visibility on flush.
			MeshComponent->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a SetHiddenInEditor(false) pre-scope: visualization fragment stripped")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, ExpectedEditorHidden
					, TEXT("Case 4a SetHiddenInEditor(false) pre-scope: fragment holds bHiddenInEditor=true")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				BaseImpl->SetHiddenInEditor(false);
				MeshComponent->SetIsVisible(Eaccessor{}, true);
			}
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(Child);
				UTEST_NULL(TEXT("Case 4a SetHiddenInEditor(false) pre-flush: visualization fragment still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, ExpectedEditorHidden
					, TEXT("Case 4a SetHiddenInEditor(false) pre-flush: writes still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RenderStateProcessors.RunAll(Fixture);

			if (!VerifyEditorStateAndProxyDesc(Child, ExpectedShown
				, TEXT("Case 4a: deferred SetHiddenInEditor(false) and show")))
			{
				return false;
			}
		}

		// Case 4b: AutoISM path (AutoISM on).
		{
			const FScopedBoolCVar EnableAutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, true};
			UMassProcessor* BatchingProcessor = CreateProcessorByPath(*this, Fixture
				, TEXT("/Script/MassEngine.MassInstantiateStaticMeshAndCreateISMRenderStateProcessor"));
			if (!BatchingProcessor)
			{
				return false;
			}

			verse::entity* ISMChild = nullptr;
			verse::mesh_component* ISMMesh = Fixture.CreateDetachedMeshChild(*this, ISMChild);
			if (!ISMMesh)
			{
				return false;
			}
			UTEST_TRUE(TEXT("Case 4b: adding visible AutoISM mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ ISMChild }));
			RunProcessor(Fixture, BatchingProcessor);

			const FExpectedEditorVisualizationState InitialState{};
			if (!VerifyISMEditorStateAndProxyDesc(ISMChild, InitialState, TEXT("Case 4b: initial batched AutoISM mesh")))
			{
				return false;
			}

			FMeshEntityComponentBaseImpl* ISMBaseImpl = ISMMesh->GetImplementationAs<FMeshEntityComponentBaseImpl>();
			UTEST_NOT_NULL(TEXT("Case 4b: AutoISM mesh component has a base impl"), ISMBaseImpl);

			ISMMesh->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b pre-scope: visualization fragment stripped after hide")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b pre-scope: ISM candidate tag removed after hide")
					, HiddenView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, InitialState
					, TEXT("Case 4b pre-scope: stale editor fragment keeps bHiddenInEditor=false")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				ISMMesh->SetRenderAsSelected(true);
				ISMMesh->SetLevelInstanceEditingState(true);
				ISMBaseImpl->SetOverlayColor(TestOverlayColor);
				ISMMesh->SetIsVisible(Eaccessor{}, true);
			}
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b pre-flush: visualization fragment write is still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b pre-flush: ISM candidate tag add is still pending")
					, PendingView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, InitialState
					, TEXT("Case 4b pre-flush: deferred editor visualization writes are still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RunProcessor(Fixture, BatchingProcessor);

			const FExpectedEditorVisualizationState ExpectedShown
			{
				.bSelected = true,
				.bHiddenInEditor = false,
				.bLevelInstanceEditing = true,
				.OverlayColor = TestOverlayColor,
			};
			if (!VerifyISMEditorStateAndProxyDesc(ISMChild, ExpectedShown
				, TEXT("Case 4b: hidden AutoISM mesh mutated and shown during Mass processing")))
			{
				return false;
			}

			// Deferred SetHiddenInEditor(true) + show updates the ISM group desc to editor-hidden.
			ISMMesh->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b SetHiddenInEditor(true) pre-scope: visualization fragment stripped")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b SetHiddenInEditor(true) pre-scope: ISM candidate tag removed")
					, HiddenView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, ExpectedShown
					, TEXT("Case 4b SetHiddenInEditor(true) pre-scope: stale fragment keeps bHiddenInEditor=false")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				ISMBaseImpl->SetHiddenInEditor(true);
				ISMMesh->SetIsVisible(Eaccessor{}, true);
			}
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b SetHiddenInEditor(true) pre-flush: visualization fragment still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b SetHiddenInEditor(true) pre-flush: ISM candidate tag still pending")
					, PendingView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, ExpectedShown
					, TEXT("Case 4b SetHiddenInEditor(true) pre-flush: writes still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RunProcessor(Fixture, BatchingProcessor);

			FExpectedEditorVisualizationState ExpectedEditorHidden = ExpectedShown;
			ExpectedEditorHidden.bHiddenInEditor = true;
			if (!VerifyISMEditorStateAndProxyDesc(ISMChild, ExpectedEditorHidden
				, TEXT("Case 4b: deferred SetHiddenInEditor(true) and show on AutoISM")))
			{
				return false;
			}

			// Deferred SetHiddenInEditor(false) + show restores the ISM group desc to editor-visible.
			ISMMesh->SetIsVisible(Eaccessor{}, false);
			Fixture.EntityManager->FlushCommands();
			{
				const FMassEntityView HiddenView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b SetHiddenInEditor(false) pre-scope: visualization fragment stripped")
					, HiddenView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b SetHiddenInEditor(false) pre-scope: ISM candidate tag removed")
					, HiddenView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, HiddenView, ExpectedEditorHidden
					, TEXT("Case 4b SetHiddenInEditor(false) pre-scope: fragment holds bHiddenInEditor=true")))
				{
					return false;
				}
			}

			{
				const FMassEntityManager::FScopedProcessing ProcessingScope = Fixture.EntityManager->NewProcessingScope();
				ISMBaseImpl->SetHiddenInEditor(false);
				ISMMesh->SetIsVisible(Eaccessor{}, true);
			}
			{
				const FMassEntityView PendingView = UE::SceneGraphAPI::Mass::GetEntityView(ISMChild);
				UTEST_NULL(TEXT("Case 4b SetHiddenInEditor(false) pre-flush: visualization fragment still pending")
					, PendingView.GetConstSharedFragmentDataPtr<FMassVisualizationMeshFragment>());
				UTEST_FALSE(TEXT("Case 4b SetHiddenInEditor(false) pre-flush: ISM candidate tag still pending")
					, PendingView.HasTag<FMassRenderISMCandidateTag>());
				if (!VerifyEditorVisualizationFragment(*this, PendingView, ExpectedEditorHidden
					, TEXT("Case 4b SetHiddenInEditor(false) pre-flush: writes still pending")))
				{
					return false;
				}
			}

			Fixture.EntityManager->FlushCommands();
			RunProcessor(Fixture, BatchingProcessor);

			if (!VerifyISMEditorStateAndProxyDesc(ISMChild, ExpectedShown
				, TEXT("Case 4b: deferred SetHiddenInEditor(false) and show on AutoISM")))
			{
				return false;
			}
		}
	}

	// Case 5: AutoISM hidden mesh selected while hidden, removed and re-added while hidden, then shown.
	{
		const FScopedBoolCVar EnableAutoISM{UE::SceneGraphConfig::MassAutoISMRenderingEnabledCVarName, true};
		UMassProcessor* BatchingProcessor = CreateProcessorByPath(*this, Fixture
			, TEXT("/Script/MassEngine.MassInstantiateStaticMeshAndCreateISMRenderStateProcessor"));
		if (!BatchingProcessor)
		{
			return false;
		}

		verse::entity* ISMChild = nullptr;
		verse::mesh_component* ISMMesh = Fixture.CreateDetachedMeshChild(*this, ISMChild);
		if (!ISMMesh)
		{
			return false;
		}
		ISMMesh->SetIsVisible(Eaccessor{}, false);
		UTEST_TRUE(TEXT("Case 5: adding AutoISM hidden mesh to scene succeeds"), Fixture.RootEntity->AddEntitiesNative({ ISMChild }));

		ISMMesh->SetRenderAsSelected(true);
		UTEST_TRUE(TEXT("Case 5: removing AutoISM hidden mesh succeeds"), ISMChild->RemoveFromParentNative());
		UTEST_TRUE(TEXT("Case 5: re-adding AutoISM hidden mesh succeeds"), Fixture.RootEntity->AddEntitiesNative({ ISMChild }));

		ISMMesh->SetIsVisible(Eaccessor{}, true);
		RunProcessor(Fixture, BatchingProcessor);

		const FExpectedEditorVisualizationState Expected{ .bSelected = true };
		if (!VerifyISMEditorStateAndProxyDesc(ISMChild, Expected
			, TEXT("Case 5: AutoISM mesh selected while hidden, removed and re-added hidden, then shown")))
		{
			return false;
		}
	}

	UTEST_TRUE(TEXT("Destroying the world succeeds"), Fixture.WorldWrapper.DestroyTestWorld(false));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
