// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Annotations/AnnotationSceneExtension.h"
#include "Engine/World.h"
#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/Optional.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "RenderUtils.h"
#include "RHI.h"
#include "SceneData.h"
#include "ScenePrivate.h"
#include "StateStream/Annotation/AnnotationComponents.h"
#include "StateStream/Annotation/AnnotationEntity.h"
#include "StateStream/RenderStateStreamConsumer.h"
#include "StateStream/StateStreamGameInterface.h"
#include "StateStream/StateStreamRenderInterface.h"
#include "StateStream/StateStreamSubsystem.h"
#include "StateStreamProducer.h"
#include "StateStreamTypeId.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#define UE_ANNOTATION_STATE_STREAM_TEST_ROOT "System.Renderer.Annotations.StateStream"

// The test produces annotation entities on the game thread, a scene update mirrors them into FAnnotationSceneExtension's SceneData arrays
// in a task that declares its read of the consumer frame, and garbage collection is a task ordered after it. The world is never rendered,
// so each step closes the producer tick and runs the scene update itself.
namespace AnnotationStateStreamTests
{

constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI;

/** Source type of the test's entities. */
struct FAnnotationMirrorTestSource
{
};

/** What the extension mirrored of one annotation with a sprite, read back on the render thread. */
struct FMirroredSprite
{
	int32 Tag = INDEX_NONE;
	FVector Location = FVector::ZeroVector;
	float Scale = 0.0f;
	bool bHasTransform = false;
};

} // namespace AnnotationStateStreamTests

struct FAnnotationSceneExtensionTestAccess
{
	/** Render thread, between scene updates. */
	static TArray<AnnotationStateStreamTests::FMirroredSprite> ReadSprites(const FAnnotationSceneExtension& Extension)
	{
		TArray<AnnotationStateStreamTests::FMirroredSprite> Sprites;

		const auto SpriteView = Extension.Sprites.GetReadView();
		const auto TransformView = Extension.Transforms.GetReadView();
		const auto SpriteFilter = Extension.AnnotationData.MakeFilter().All(Extension.Sprites);
		for (const SceneData::FAnnotationId AnnotationId : Extension.AnnotationData.GetIdView(SpriteFilter))
		{
			if (!Extension.AnnotationData.IsValidIndex(AnnotationId))
			{
				continue;
			}

			AnnotationStateStreamTests::FMirroredSprite& Sprite = Sprites.AddDefaulted_GetRef();
			Sprite.Tag = SpriteView[AnnotationId].SpriteCategoryIndex;
			Sprite.Scale = SpriteView[AnnotationId].Scale;
			Sprite.bHasTransform = TransformView.Contains(AnnotationId);
			if (Sprite.bHasTransform)
			{
				Sprite.Location = TransformView[AnnotationId].Transform.GetLocation();
			}
		}
		return Sprites;
	}

	/** Between scene updates, with the render thread idle. */
	static void SetMirrorTaskTestHook(FAnnotationSceneExtension& Extension, TFunction<void()> Hook)
	{
		Extension.MirrorTaskTestHook = MoveTemp(Hook);
	}
};

namespace AnnotationStateStreamTests
{

struct FAnnotationWorld
{
	static constexpr int32 MaxAnnotations = 4;

	/** False, after reporting or skipping, when the world cannot carry stream annotations. */
	bool Initialize(FAutomationTestBase& Test)
	{
		if (!GIsRHIInitialized || !GDynamicRHI || GUsingNullRHI || !FApp::CanEverRender())
		{
			Test.AddInfo(TEXT("Skipped: the annotation state stream needs rendering and a non-null RHI."));
			return false;
		}

		// Own package: CleanupWorld clears RF_Standalone on everything in the world's package.
		World.Reset(NewObject<UWorld>(CreatePackage(*MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/AnnotationStateStreamTests")).ToString()), NAME_None, RF_Transient));
		World->WorldType = EWorldType::EditorPreview;
		World->InitializeNewWorld(UWorld::InitializationValues()
			.AllowAudioPlayback(false)
			.CreatePhysicsScene(false)
			.CreateNavigation(false)
			.CreateAISystem(false)
			.ShouldSimulatePhysics(false)
			.CreateFXSystem(false)
			.SetTransactional(false));

		Scene = World->Scene ? World->Scene->GetRenderScene() : nullptr;
		if (!Scene)
		{
			Test.AddError(TEXT("The test world has no renderer scene"));
			return false;
		}
		if (!UE::StateStream::GetGameProducer(World.Get()))
		{
			Test.AddError(TEXT("The test world has no state stream producer"));
			return false;
		}
		if (!Scene->GetExtensionPtr<FAnnotationSceneExtension>())
		{
			Test.AddInfo(TEXT("Skipped: the scene has no annotation extension."));
			return false;
		}

		// The extension's subscription is claimed on the render thread.
		FlushRenderingCommands();
		return true;
	}

	~FAnnotationWorld()
	{
		for (UE::StateStream::Annotation::FAnnotationHandle& Handle : Handles)
		{
			if (Handle.IsHandleValid())
			{
				Handle.ReleaseEntityData();
			}
		}
		if (World)
		{
			World->CleanupWorld();
			if (World->Scene)
			{
				World->Scene->Release();
				World->Scene = nullptr;
			}
			FlushRenderingCommands();
		}
	}

	/** Creates the annotation in slot Tag, a sprite tagged with its slot through the sprite category. False when the stream made no entity. */
	bool Create(const int32 Tag, const FVector& Location, const float Scale)
	{
		using namespace UE::StateStream::Annotation;

		UE::StateStream::FStateStreamProducer* GameProducer = UE::StateStream::GetGameProducer(World.Get());
		if (!GameProducer)
		{
			return false;
		}

		FAnnotationHandle& Handle = Handles[Tag];
		GameProducer->CreateEntityData(Handle, FAnnotationEntity(), UE::StateStream::GetSourceTypeId<FAnnotationMirrorTestSource>(), UE::StateStream::EEntityMobility::Dynamic);
		if (!Handle.IsHandleValid())
		{
			return false;
		}

		FSpriteComponent Sprite;
		Sprite.SpriteCategoryIndex = Tag;
		Sprite.Scale = Scale;
		Handle.SetComponentData(FTransformComponent{ FTransform(Location) });
		Handle.SetComponentData(FVisibilityComponent());
		Handle.SetComponentData(MoveTemp(Sprite));
		return true;
	}

	void Move(const int32 Tag, const FVector& Location, const float Scale)
	{
		using namespace UE::StateStream::Annotation;

		FSpriteComponent Sprite;
		Sprite.SpriteCategoryIndex = Tag;
		Sprite.Scale = Scale;
		Handles[Tag].SetComponentData(FTransformComponent{ FTransform(Location) });
		Handles[Tag].SetComponentData(MoveTemp(Sprite));
	}

	void Release(const int32 Tag)
	{
		Handles[Tag].ReleaseEntityData();
	}

	/** Ends a game frame at Time: its writes close in a tick stamped with it, which the next scene update consumes with any later ones. */
	void CloseTick(const double Time)
	{
		World->TimeSeconds = Time;
		World->SendAllEndOfFrameUpdates();
		if (UStateStreamSubsystem* Subsystem = World->GetSubsystem<UStateStreamSubsystem>())
		{
			Subsystem->SubmitProducerTicks();
		}
	}

	/** The next scene update interpolates at Time instead of landing on the newest tick. */
	void RequestInterpolationTime(const double Time)
	{
		ENQUEUE_RENDER_COMMAND(AnnotationStateStreamTestInterpolationTime)([SceneToUpdate = Scene, Time](FRHICommandListImmediate&)
		{
			if (UE::StateStream::FRenderStateStreamConsumer* Consumer = UE::StateStream::GetRenderConsumer(SceneToUpdate))
			{
				Consumer->RequestInterpolationTime(Time);
			}
		});
	}

	/** One render frame's scene update, inside a sync scope as the renderer runs it: the mirror and garbage collection tasks finish in it. */
	void UpdateScene(FEvent* UpdateReturned = nullptr)
	{
		World->SendAllEndOfFrameUpdates();

		UE::RenderCommandPipe::FSyncScope SyncScope;
		FScene* SceneToUpdate = Scene;
		ENQUEUE_SCENE_UPDATE(AnnotationStateStreamTestUpdate, World->Scene)([SceneToUpdate, UpdateReturned](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList);
			SceneData::FSyncScope SceneDataSyncScope(SceneData::FDependencyManager::GetGlobal());
			SceneToUpdate->UpdateAllPrimitiveSceneInfos(GraphBuilder, EUpdateAllPrimitiveSceneInfosAsyncOps::None);
			if (UpdateReturned)
			{
				UpdateReturned->Trigger();
			}
			GraphBuilder.Execute();
		});
		FlushRenderingCommands();
	}

	/**
	 * A scene update whose mirror task is held until the update has launched garbage collection, and a little longer.
	 * Only the declared read of the consumer frame keeps garbage collection from closing the frame under the held mirror.
	 * Returns the interpolation time the held mirror then sees: the frame's while it is open, the published time once it closed. Unset when the update itself waited on the mirror, so the hold timed out.
	 */
	TOptional<double> UpdateSceneHoldingMirror()
	{
		FEventRef UpdateReturned(EEventMode::ManualReset);
		std::atomic<bool> bHoldTimedOut = false;
		std::atomic<double> HeldMirrorTime = 0.0;

		FScene* SceneToHold = Scene;
		FAnnotationSceneExtensionTestAccess::SetMirrorTaskTestHook(Scene->GetExtension<FAnnotationSceneExtension>(), [&UpdateReturned, &bHoldTimedOut, &HeldMirrorTime, SceneToHold]
		{
			if (!UpdateReturned->Wait(FTimespan::FromSeconds(2.0)))
			{
				bHoldTimedOut = true;
				return;
			}
			FPlatformProcess::Sleep(0.05f);
			HeldMirrorTime = UE::StateStream::GetRenderConsumer(SceneToHold)->GetInterpolationTime();
		});

		UpdateScene(UpdateReturned.Get());
		FAnnotationSceneExtensionTestAccess::SetMirrorTaskTestHook(Scene->GetExtension<FAnnotationSceneExtension>(), nullptr);
		if (bHoldTimedOut)
		{
			return {};
		}
		return HeldMirrorTime.load();
	}

	TArray<FMirroredSprite> ReadSprites() const
	{
		TArray<FMirroredSprite> Sprites;
		const FScene* SceneToRead = Scene;
		ENQUEUE_RENDER_COMMAND(AnnotationStateStreamTestRead)([SceneToRead, &Sprites](FRHICommandListImmediate&)
		{
			Sprites = FAnnotationSceneExtensionTestAccess::ReadSprites(SceneToRead->GetExtension<FAnnotationSceneExtension>());
		});
		FlushRenderingCommands();
		return Sprites;
	}

	TStrongObjectPtr<UWorld> World;
	FScene* Scene = nullptr;
	UE::StateStream::Annotation::FAnnotationHandle Handles[MaxAnnotations];
};

const FMirroredSprite* FindSprite(const TArray<FMirroredSprite>& Sprites, const int32 Tag)
{
	return Sprites.FindByPredicate([Tag](const FMirroredSprite& Sprite) { return Sprite.Tag == Tag; });
}

} // namespace AnnotationStateStreamTests

// Several render frames per game tick: each frame's mirror task reads the consumer frame under a declared read, and the frame's garbage
// collection task waits for it. The mirrored sprite must match the transform and scale interpolated at each frame's time.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnnotationStateStreamMirrorTest, UE_ANNOTATION_STATE_STREAM_TEST_ROOT ".Mirror", AnnotationStateStreamTests::TestFlags)
bool FAnnotationStateStreamMirrorTest::RunTest(const FString& Parameters)
{
	using namespace AnnotationStateStreamTests;

	constexpr int32 TagA = 0;
	constexpr int32 TagB = 1;
	constexpr int32 TagC = 2;
	constexpr int32 TagD = 3;

	FAnnotationWorld AnnotationWorld;
	if (!AnnotationWorld.Initialize(*this))
	{
		return !HasAnyErrors();
	}

	// Inline tasks run in launch order, so holding the mirror would only stall the render thread.
	const bool bCanHoldMirror = ShouldUseParallelRendererTasks() || SceneData::FDependencyManager::bForceParallelTasks;
	if (!bCanHoldMirror)
	{
		AddInfo(TEXT("SceneData tasks run inline: the mirror-to-garbage-collection ordering is not checked."));
	}

	UTEST_TRUE(TEXT("The stream creates A"), AnnotationWorld.Create(TagA, FVector::ZeroVector, 1.0f));
	UTEST_TRUE(TEXT("The stream creates B"), AnnotationWorld.Create(TagB, FVector(0.0, 100.0, 0.0), 1.0f));
	AnnotationWorld.CloseTick(1.0);
	AnnotationWorld.UpdateScene();

	TArray<FMirroredSprite> Sprites = AnnotationWorld.ReadSprites();
	UTEST_EQUAL(TEXT("Both annotations are mirrored"), Sprites.Num(), 2);
	const FMirroredSprite* SpriteA = FindSprite(Sprites, TagA);
	const FMirroredSprite* SpriteB = FindSprite(Sprites, TagB);
	UTEST_NOT_NULL(TEXT("A is mirrored"), SpriteA);
	UTEST_NOT_NULL(TEXT("B is mirrored"), SpriteB);
	TestTrue(TEXT("A is mirrored with its transform"), SpriteA->bHasTransform && SpriteA->Location.Equals(FVector::ZeroVector));
	TestTrue(TEXT("B is mirrored with its transform"), SpriteB->bHasTransform && SpriteB->Location.Equals(FVector(0.0, 100.0, 0.0)));

	AnnotationWorld.Move(TagA, FVector(100.0, 0.0, 0.0), 3.0f);
	AnnotationWorld.CloseTick(2.0);
	for (const double FrameTime : { 1.25, 1.5, 1.75 })
	{
		const double Factor = FrameTime - 1.0;
		AnnotationWorld.RequestInterpolationTime(FrameTime);
		if (bCanHoldMirror)
		{
			const TOptional<double> HeldMirrorTime = AnnotationWorld.UpdateSceneHoldingMirror();
			if (!HeldMirrorTime.IsSet())
			{
				AddError(FString::Printf(TEXT("At %.2f the scene update waited on the held mirror task"), FrameTime));
			}
			else
			{
				TestEqual(FString::Printf(TEXT("At %.2f garbage collection waits for the held mirror task"), FrameTime), HeldMirrorTime.GetValue(), FrameTime, 1.e-6);
			}
		}
		else
		{
			AnnotationWorld.UpdateScene();
		}
		Sprites = AnnotationWorld.ReadSprites();
		UTEST_EQUAL(FString::Printf(TEXT("At %.2f both annotations are mirrored"), FrameTime), Sprites.Num(), 2);
		SpriteA = FindSprite(Sprites, TagA);
		SpriteB = FindSprite(Sprites, TagB);
		UTEST_NOT_NULL(FString::Printf(TEXT("At %.2f A is mirrored"), FrameTime), SpriteA);
		UTEST_NOT_NULL(FString::Printf(TEXT("At %.2f B is mirrored"), FrameTime), SpriteB);
		TestTrue(FString::Printf(TEXT("At %.2f A's location blends"), FrameTime), SpriteA->Location.Equals(FVector(100.0 * Factor, 0.0, 0.0), 1.e-3));
		TestEqual(FString::Printf(TEXT("At %.2f A's sprite scale blends"), FrameTime), SpriteA->Scale, static_cast<float>(1.0 + 2.0 * Factor), 1.e-4f);
		TestTrue(FString::Printf(TEXT("At %.2f B stays put"), FrameTime), SpriteB->Location.Equals(FVector(0.0, 100.0, 0.0)));
	}

	AnnotationWorld.UpdateScene();
	Sprites = AnnotationWorld.ReadSprites();
	SpriteA = FindSprite(Sprites, TagA);
	UTEST_NOT_NULL(TEXT("At the newer tick A is mirrored"), SpriteA);
	TestTrue(TEXT("At the newer tick A is at the tick's location"), SpriteA->Location.Equals(FVector(100.0, 0.0, 0.0)));
	TestEqual(TEXT("At the newer tick A has the tick's sprite scale"), SpriteA->Scale, 3.0f);

	// A release, a create, a move and a create-release before any scene update, in one tick.
	AnnotationWorld.Release(TagB);
	UTEST_TRUE(TEXT("The stream creates C"), AnnotationWorld.Create(TagC, FVector(0.0, 0.0, 100.0), 2.0f));
	UTEST_TRUE(TEXT("The stream creates D"), AnnotationWorld.Create(TagD, FVector(0.0, 0.0, 300.0), 1.0f));
	AnnotationWorld.Release(TagD);
	AnnotationWorld.Move(TagA, FVector(200.0, 0.0, 0.0), 3.0f);
	AnnotationWorld.CloseTick(3.0);

	AnnotationWorld.RequestInterpolationTime(2.5);
	AnnotationWorld.UpdateScene();
	Sprites = AnnotationWorld.ReadSprites();
	TestNull(TEXT("The released annotation is no longer mirrored"), FindSprite(Sprites, TagB));
	TestNull(TEXT("The annotation created and released in one tick is never mirrored"), FindSprite(Sprites, TagD));
	SpriteA = FindSprite(Sprites, TagA);
	const FMirroredSprite* SpriteC = FindSprite(Sprites, TagC);
	UTEST_NOT_NULL(TEXT("Mid-blend A is mirrored"), SpriteA);
	UTEST_NOT_NULL(TEXT("Mid-blend the created annotation is mirrored"), SpriteC);
	TestTrue(TEXT("Mid-blend A's location blends"), SpriteA->Location.Equals(FVector(150.0, 0.0, 0.0), 1.e-3));
	TestTrue(TEXT("The created annotation starts at its first tick's transform"), SpriteC->bHasTransform && SpriteC->Location.Equals(FVector(0.0, 0.0, 100.0)));
	TestEqual(TEXT("Only A and C are mirrored"), Sprites.Num(), 2);

	AnnotationWorld.UpdateScene();
	Sprites = AnnotationWorld.ReadSprites();
	SpriteA = FindSprite(Sprites, TagA);
	UTEST_NOT_NULL(TEXT("At the newest tick A is mirrored"), SpriteA);
	TestTrue(TEXT("At the newest tick A is at the tick's location"), SpriteA->Location.Equals(FVector(200.0, 0.0, 0.0)));

	AnnotationWorld.Release(TagA);
	AnnotationWorld.Release(TagC);
	AnnotationWorld.CloseTick(4.0);
	AnnotationWorld.UpdateScene();
	TestEqual(TEXT("Releasing every annotation leaves no sprite"), AnnotationWorld.ReadSprites().Num(), 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
