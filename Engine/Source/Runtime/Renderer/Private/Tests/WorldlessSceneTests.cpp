// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "CapsuleShadowRendering.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DistanceField/DistanceFieldSceneExtension.h"
#include "Engine/Engine.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "HAL/IConsoleManager.h"
#include "LegacyScreenPercentageDriver.h"
#include "Lumen/LumenSceneData.h"
#include "Lumen/LumenSceneExtension.h"
#include "Misc/AutomationTest.h"
#include "RenderingThread.h"
#include "ScenePrivate.h"
#include "SceneSystemTestUtils.h"
#include "SceneView.h"
#include "SceneViewStateReference.h"
#include "ShaderCompiler.h"
#include "TextureResource.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::Renderer::WorldlessSceneTests
{
	/** What a scene's render thread readers see of the values its owner supplies. */
	struct FSceneState
	{
		float DefaultMaxDistanceFieldOcclusionDistance = 0.0f;
		float GlobalDistanceFieldViewDistance = 0.0f;
		float DynamicIndirectShadowsSelfShadowingIntensity = 0.0f;
		bool bLumenExtension = false;
		bool bLumenTracksAllPrimitives = false;
	};

	FSceneState ReadSceneState(const FScene& Scene)
	{
		FSceneState State;
		ENQUEUE_RENDER_COMMAND(WorldlessSceneTestRead)([ScenePtr = &Scene, &State](FRHICommandListBase&)
		{
			const FDistanceFieldSceneExtension& DistanceFieldExtension = ScenePtr->GetExtension<FDistanceFieldSceneExtension>();
			State.DefaultMaxDistanceFieldOcclusionDistance = DistanceFieldExtension.GetDefaultMaxDistanceFieldOcclusionDistance();
			State.GlobalDistanceFieldViewDistance = DistanceFieldExtension.GetGlobalDistanceFieldViewDistance();
			State.DynamicIndirectShadowsSelfShadowingIntensity = ScenePtr->GetExtension<FCapsuleShadowSceneExtension>().GetDynamicIndirectShadowsSelfShadowingIntensity();
			const FLumenSceneExtension* LumenExtension = ScenePtr->GetExtensionPtr<FLumenSceneExtension>();
			State.bLumenExtension = LumenExtension && LumenExtension->DefaultLumenSceneData;
			State.bLumenTracksAllPrimitives = State.bLumenExtension && LumenExtension->DefaultLumenSceneData->bTrackAllPrimitives;
		});
		FlushRenderingCommands();
		return State;
	}

	/** Whether Lumen would track every primitive of a scene that is not an editor preview, on this platform and with these cvars. */
	bool CanLumenTrackAllPrimitives(EShaderPlatform ShaderPlatform)
	{
		static const auto MeshCardCVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.MeshCardRepresentation"));
		return DoesPlatformSupportLumenGI(ShaderPlatform) && MeshCardCVar && MeshCardCVar->GetValueOnGameThread() != 0;
	}

	/** Renders one frame of Scene, with no world anywhere, into Target. */
	void RenderFrame(FScene& Scene, FTextureRenderTargetResource* Target, FSceneViewStateReference& ViewState, FIntPoint Size, double Time)
	{
		// Game show flags keep post processing, eye adaptation and Lumen, the passes that used to ask the scene for its world.
		FEngineShowFlags ShowFlags(ESFIM_Game);
		FSceneViewFamilyContext ViewFamily(FSceneViewFamily::ConstructionValues(Target, &Scene, ShowFlags)
			.SetTime(FGameTime::CreateUndilated(Time, 1.0f / 30.0f))
			.SetRealtimeUpdate(true));
		ViewFamily.SetScreenPercentageInterface(new FLegacyScreenPercentageDriver(ViewFamily, 1.0f));

		const float HalfFOV = FMath::DegreesToRadians(90.0f) * 0.5f;
		FSceneViewInitOptions InitOptions;
		InitOptions.ViewFamily = &ViewFamily;
		InitOptions.SceneViewStateInterface = ViewState.GetForWorld(nullptr);
		InitOptions.SetViewRectangle(FIntRect(FIntPoint::ZeroValue, Size));
		InitOptions.ViewOrigin = FVector::ZeroVector;
		// Engine view space: X right, Y up, Z forward.
		InitOptions.ViewRotationMatrix = FMatrix(FPlane(0, 0, 1, 0), FPlane(1, 0, 0, 0), FPlane(0, 1, 0, 0), FPlane(0, 0, 0, 1));
		InitOptions.ProjectionMatrix = FReversedZPerspectiveMatrix(HalfFOV, HalfFOV, 1.0f, float(Size.X) / float(Size.Y), GNearClippingPlane, GNearClippingPlane);
		InitOptions.FOV = 90.0f;

		FSceneView* View = new FSceneView(InitOptions);
		ViewFamily.Views.Add(View);
		View->StartFinalPostprocessSettings(InitOptions.ViewOrigin);
		FPostProcessSettings PostProcessSettings;
		PostProcessSettings.bOverride_AutoExposureMethod = true;
		PostProcessSettings.AutoExposureMethod = AEM_Histogram;
		PostProcessSettings.bOverride_DynamicGlobalIlluminationMethod = true;
		PostProcessSettings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::Lumen;
		PostProcessSettings.bOverride_ReflectionMethod = true;
		PostProcessSettings.ReflectionMethod = EReflectionMethod::Lumen;
		View->OverridePostProcessSettings(PostProcessSettings, 1.0f);
		View->EndFinalPostprocessSettings(InitOptions);

		FSceneViewFamily* ViewFamilies[] = { &ViewFamily };
		GetRendererModule().BeginRenderingViewFamilies(ViewFamilies);
		Tests::RestoreRenderTargetReadAccess(Target);
		FlushRenderingCommands();
	}

	/** An initialized world of WorldType with a renderer scene, torn down when it goes out of scope. */
	class FTestWorld
	{
	public:
		FTestWorld(EWorldType::Type WorldType, bool bAllowLumenPrimitiveTrackingInPreviewWorld)
		{
			UPackage* Package = NewObject<UPackage>(nullptr, MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/WorldlessSceneTestWorld")), RF_Transient);
			World.Reset(NewObject<UWorld>(Package, NAME_None, RF_Transient));
			World->WorldType = WorldType;
			World->InitializeNewWorld(UWorld::InitializationValues()
				.AllowAudioPlayback(false)
				.CreatePhysicsScene(false)
				.CreateNavigation(false)
				.CreateAISystem(false)
				.ShouldSimulatePhysics(false)
				.CreateFXSystem(false)
				.SetTransactional(false)
				.AllowLumenPrimitiveTrackingInPreviewWorld(bAllowLumenPrimitiveTrackingInPreviewWorld));
			GEngine->CreateNewWorldContext(World->WorldType).SetCurrentWorld(World.Get());
		}

		~FTestWorld()
		{
			World->CleanupWorld();
			GEngine->DestroyWorldContext(World.Get());
			if (World->Scene)
			{
				World->Scene->Release();
				World->Scene = nullptr;
			}
			FlushRenderingCommands();
			World.Reset();
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
		}

		FScene* GetScene() const
		{
			return World->Scene ? World->Scene->GetRenderScene() : nullptr;
		}

	private:
		TStrongObjectPtr<UWorld> World;
	};
}

/**
 * A renderer scene allocated without a world: it is a full scene, it keeps the defaults a world would otherwise supply, and it
 * renders frames with post processing, eye adaptation and Lumen on, none of which may ask it for a world.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWorldlessSceneRendersFrameTest, "System.Renderer.WorldlessScene.RendersFrame", EAutomationTestFlags::EngineFilter | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::NonNullRHI)
bool FWorldlessSceneRendersFrameTest::RunTest(const FString& Parameters)
{
	using namespace UE::Renderer::WorldlessSceneTests;

	if (!UE::Renderer::Tests::CanRunSceneSystemTests(*this))
	{
		return true;
	}

	FSceneInterface* SceneInterface = GetRendererModule().AllocateScene(nullptr, /*bInRequiresHitProxies*/ false, /*bCreateFXSystem*/ false);
	FScene* Scene = SceneInterface ? SceneInterface->GetRenderScene() : nullptr;
	if (!TestNotNull(TEXT("A scene allocated without a world is a renderer scene"), Scene))
	{
		if (SceneInterface)
		{
			SceneInterface->Release();
		}
		return false;
	}

	TestNull(TEXT("The scene has no world"), Scene->GetWorld());
	TestTrue(TEXT("The scene renders for the RHI's shader platform"), Scene->GetShaderPlatform() == GMaxRHIShaderPlatform);
	TestFalse(TEXT("A scene without a world is not an editor preview"), Scene->bIsEditorPreview);

	// No world settings exist, so no project config applies (Fortnite configures the capsule intensity): the scene keeps the
	// values of the AWorldSettings constructor rather than zero distances, which would turn the distance field effects off.
	const FSceneState State = ReadSceneState(*Scene);
	TestEqual(TEXT("Distance field occlusion distance is the AWorldSettings constructor value"), State.DefaultMaxDistanceFieldOcclusionDistance, 600.0f);
	TestEqual(TEXT("Global distance field view distance is the AWorldSettings constructor value"), State.GlobalDistanceFieldViewDistance, 20000.0f);
	TestEqual(TEXT("Capsule self shadowing intensity is the AWorldSettings constructor value"), State.DynamicIndirectShadowsSelfShadowingIntensity, 0.8f);
	TestTrue(TEXT("The scene has its Lumen scene data"), State.bLumenExtension);
	TestEqual(TEXT("Lumen tracks primitives as in a game scene"), State.bLumenTracksAllPrimitives, CanLumenTrackAllPrimitives(Scene->GetShaderPlatform()));

	const FIntPoint Size(64, 64);
	const FLinearColor ClearColor(1.0f, 0.0f, 1.0f, 1.0f);
	TStrongObjectPtr<UTextureRenderTarget2D> RenderTarget(NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient));
	RenderTarget->RenderTargetFormat = RTF_RGBA16f;
	RenderTarget->ClearColor = ClearColor;
	RenderTarget->InitAutoFormat(Size.X, Size.Y);
	RenderTarget->UpdateResourceImmediate(true);
	FTextureRenderTargetResource* Target = RenderTarget->GameThread_GetRenderTargetResource();

	// Pending shader compiles would skip passes and leave the target untouched.
	if (GShaderCompilingManager)
	{
		GShaderCompilingManager->FinishAllCompilation();
	}

	// The second frame has view state history: temporal upscaling, eye adaptation and Lumen read the first frame's results.
	FSceneViewStateReference ViewState;
	RenderFrame(*Scene, Target, ViewState, Size, 1.0);
	RenderFrame(*Scene, Target, ViewState, Size, 1.0 + 1.0 / 30.0);

	TArray<FLinearColor> Pixels;
	if (TestTrue(TEXT("The frame reads back"), Target->ReadLinearColorPixels(Pixels) && Pixels.Num() == Size.X * Size.Y))
	{
		// The scene is empty and black, so the renderer has written the target once no pixel keeps the clear colour.
		int32 NumClearPixels = 0;
		for (const FLinearColor& Pixel : Pixels)
		{
			NumClearPixels += Pixel.Equals(ClearColor, 0.01f) ? 1 : 0;
		}
		TestEqual(TEXT("The renderer wrote every pixel of the view family target"), NumClearPixels, 0);
	}

	ViewState.Destroy();
	SceneInterface->Release();
	FlushRenderingCommands();
	return true;
}

/** Where nothing renders (dedicated servers, commandlets, the null RHI) a scene allocated without a world is the no-op scene. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWorldlessNullSceneTest, "System.Renderer.WorldlessScene.NullScene", EAutomationTestFlags::EngineFilter | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ServerContext | EAutomationTestFlags::CommandletContext)
bool FWorldlessNullSceneTest::RunTest(const FString& Parameters)
{
	FSceneInterface* Scene = CreateNullScene(nullptr, /*bCreateFXSystem*/ true);
	if (!TestNotNull(TEXT("A null scene can be created without a world"), Scene))
	{
		return false;
	}
	TestNull(TEXT("The null scene has no world"), Scene->GetWorld());
	TestNull(TEXT("The null scene is not a renderer scene"), Scene->GetRenderScene());
	Scene->Release();
	FlushRenderingCommands();
	return true;
}

/** A scene created for a world takes its settings from the world's type and from how the world was initialized. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWorldlessSceneSettingsFromWorldTest, "System.Renderer.WorldlessScene.SettingsFromWorld", EAutomationTestFlags::EngineFilter | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::NonNullRHI)
bool FWorldlessSceneSettingsFromWorldTest::RunTest(const FString& Parameters)
{
	using namespace UE::Renderer::WorldlessSceneTests;

	if (!UE::Renderer::Tests::CanRunSceneSystemTests(*this))
	{
		return true;
	}

	struct FCase
	{
		const TCHAR* Name;
		EWorldType::Type WorldType;
		bool bAllowLumenPrimitiveTracking;
		bool bExpectEditorPreview;
		bool bExpectLumenTracking;
	};
	const FCase Cases[] =
	{
		{ TEXT("Game preview"), EWorldType::GamePreview, false, false, true },
		{ TEXT("Editor preview"), EWorldType::EditorPreview, false, true, false },
		{ TEXT("Editor preview that allows Lumen tracking"), EWorldType::EditorPreview, true, true, true },
	};

	for (const FCase& Case : Cases)
	{
		FTestWorld World(Case.WorldType, Case.bAllowLumenPrimitiveTracking);
		const FScene* Scene = World.GetScene();
		if (!TestNotNull(FString::Printf(TEXT("%s: the world has a renderer scene"), Case.Name), Scene))
		{
			continue;
		}

		TestEqual(FString::Printf(TEXT("%s: editor preview"), Case.Name), Scene->bIsEditorPreview, Case.bExpectEditorPreview);
		TestEqual(FString::Printf(TEXT("%s: Lumen tracking allowed in a preview"), Case.Name), Scene->bAllowLumenPrimitiveTrackingInPreview, Case.bAllowLumenPrimitiveTracking);

		const FSceneState State = ReadSceneState(*Scene);
		TestEqual(FString::Printf(TEXT("%s: Lumen tracks every primitive"), Case.Name), State.bLumenTracksAllPrimitives, Case.bExpectLumenTracking && CanLumenTrackAllPrimitives(Scene->GetShaderPlatform()));
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
