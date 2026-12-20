// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkyLightTestUtils.h"
#include "ShowFlags/LightingShowFlags.h"
#include "ShowFlags/PostProcessShowFlags.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Components/DirectionalLightComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/SkyLight.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/TextureCube.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "LegacyScreenPercentageDriver.h"
#include "Lumen/LumenSceneData.h"
#include "Lumen/LumenSceneExtension.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "PathTracing.h"
#include "ReflectionEnvironment.h"
#include "ReflectionEnvironmentSceneExtension.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHIGPUReadback.h"
#include "ScenePrivate.h"
#include "SceneView.h"
#include "SkyLightSceneExtension.h"
#include "StateStream/StateStreamGameInterface.h"
#include "Tests/SceneSystemTestUtils.h"
#include "TextureResource.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialShaderRecache.h"
#include "ShaderCompiler.h"
#include "StaticMeshCompiler.h"
#include "TextureCompiler.h"
#endif

namespace UE::Renderer::Private::SkyLightTests
{

namespace
{
	const FName CVarOverrideTag(TEXT("SkyLightTest"));
	constexpr int32 RenderTargetSize = 64;
}

FSkyLightCVarScope::FSkyLightCVarScope()
{
	Set(TEXT("r.SkyAtmosphere"), 1);
	Set(TEXT("r.SkylightUpdateEveryFrame"), 0);
	Set(TEXT("r.SkylightIntensityMultiplier"), 1.0f);
	Set(TEXT("r.SkyLight.RealTimeReflectionCapture"), 1);
	Set(TEXT("r.SkyLight.CubemapMaxResolution"), -1);
	Set(TEXT("r.SkyLight.RealTimeReflectionCapture.TimeSlice"), 1);
	Set(TEXT("r.SkyLight.RealTimeReflectionCapture.TimeSlice.SkyCloudCubeFacePerFrame"), 2);
	Set(TEXT("r.SkyLight.RealTimeReflectionCapture.TimeSlice.FrameInterval"), 1);
	Set(TEXT("r.SkyLight.RealTimeReflectionCapture.ResolutionOverride"), 0);
	FlushRenderingCommands();
}

FSkyLightCVarScope::~FSkyLightCVarScope()
{
	for (const FOverride& Override : Overrides)
	{
		if (Override.OriginalSetBy > ECVF_SetByTemp)
		{
			Override.CVar->Set(*Override.OriginalValue, Override.OriginalSetBy);
		}
		else
		{
			Override.CVar->Unset(ECVF_SetByTemp, CVarOverrideTag);
		}
	}
	FlushRenderingCommands();
}

void FSkyLightCVarScope::Set(const TCHAR* Name, int32 Value)
{
	SetString(Name, FString::FromInt(Value));
}

void FSkyLightCVarScope::Set(const TCHAR* Name, float Value)
{
	// Same format as IConsoleVariable::GetString, so SetString can detect an unchanged value.
	SetString(Name, FString::Printf(TEXT("%g"), Value));
}

void FSkyLightCVarScope::SetString(const TCHAR* Name, const FString& Value)
{
	IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name);
	if (!ensureMsgf(CVar, TEXT("Missing cvar %s"), Name))
	{
		return;
	}
	const FOverride* Override = Overrides.FindByPredicate([CVar](const FOverride& Entry) { return Entry.CVar == CVar; });
	// Setting a cvar runs its change callback even for an unchanged value, and one of these re-creates every sky light of every world.
	if (!Override && CVar->GetString() == Value)
	{
		return;
	}
	if (!Override)
	{
		Override = &Overrides.Add_GetRef(FOverride{ CVar, CVar->GetString(), EConsoleVariableFlags(CVar->GetFlags() & ECVF_SetByMask) });
	}
	// A value set above SetByTemp (console, code) would win over a temp override, so it is overwritten at its own priority and written back.
	if (Override->OriginalSetBy > ECVF_SetByTemp)
	{
		CVar->Set(*Value, Override->OriginalSetBy);
	}
	else
	{
		CVar->Set(*Value, ECVF_SetByTemp, CVarOverrideTag);
	}
}

FSkyLightTestWorld::FSkyLightTestWorld(FAutomationTestBase& InTest)
	: Test(InTest)
{
	// Its own package: in the editor CleanupWorld clears RF_Standalone on every object of the world's package.
	UPackage* Package = NewObject<UPackage>(nullptr, MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/SkyLightTestWorld")), RF_Transient);
	World.Reset(NewObject<UWorld>(Package, NAME_None, RF_Transient));
	World->WorldType = EWorldType::EditorPreview;

#if WITH_EDITOR
	const bool bMobileRenderer = FParse::Param(FCommandLine::Get(), TEXT("SkyLightTestsES31"));
	if (bMobileRenderer)
	{
		// The shaders the editor's preview platform switch compiles, once per process.
		static bool bMobileShadersCached = false;
		if (!bMobileShadersCached)
		{
			bMobileShadersCached = true;
			UMaterialInterface::SetGlobalRequiredFeatureLevel(ERHIFeatureLevel::ES3_1, true);
			CompileGlobalShaderMap(ERHIFeatureLevel::ES3_1);
			GShaderCompilingManager->ProcessAsyncResults(false, true);
			UE::Materials::FMaterialShaderRecache::CacheAllMaterials();
			UE::Materials::FMaterialShaderRecache::CacheAllMaterialInstances();
			GShaderCompilingManager->ProcessAsyncResults(false, true);
		}
		// Only this world: its scene is created for the mobile shader platform.
		World->SetShaderPlatform(GShaderPlatformForFeatureLevel[ERHIFeatureLevel::ES3_1]);
	}
#endif

	World->InitializeNewWorld(UWorld::InitializationValues()
		.AllowAudioPlayback(false)
		.CreatePhysicsScene(false)
		.CreateNavigation(false)
		.CreateAISystem(false)
		.ShouldSimulatePhysics(false)
		.CreateFXSystem(false)
		.SetTransactional(false));
	// Actor destruction expects a world context.
	GEngine->CreateNewWorldContext(World->WorldType).SetCurrentWorld(World.Get());

	Scene = World->Scene ? World->Scene->GetRenderScene() : nullptr;
	Test.TestNotNull(TEXT("Test world has a renderer scene"), Scene);
#if WITH_EDITOR
	if (Scene && bMobileRenderer)
	{
		Test.TestTrue(TEXT("Test world renders at ES3.1"), Scene->GetFeatureLevel() == ERHIFeatureLevel::ES3_1);
	}
#endif
}

#if WITH_EDITOR
void FSkyLightTestWorld::PurgeScene()
{
	World->PurgeScene();
	Scene = World->Scene->GetRenderScene();
}

void FSkyLightTestWorld::RestoreScene()
{
	World->RestoreScene();
	Scene = World->Scene->GetRenderScene();
}
#endif

FSkyLightTestWorld::~FSkyLightTestWorld()
{
	// No flush first: Lifetime tears the world down with capture commands still queued.
	ViewState.Destroy();
	World->CleanupWorld();
	GEngine->DestroyWorldContext(World.Get());
	if (World->Scene)
	{
		World->Scene->Release();
		World->Scene = nullptr;
	}
	FlushRenderingCommands();
	Scene = nullptr;
	World.Reset();
	RenderTarget.Reset();
	// The capture queue only drops a component in BeginDestroy.
	CollectGarbage();
}

USkyLightComponent* FSkyLightTestWorld::SpawnLight(TFunctionRef<void(USkyLightComponent&)> Configure)
{
	ASkyLight* Actor = World->SpawnActor<ASkyLight>();
	USkyLightComponent* Light = Actor->GetLightComponent();
	Configure(*Light);
	Light->SamplesPerPixel = NextLightTag++;
	LightsByTag.Add(Light->SamplesPerPixel, Light);
	Light->MarkRenderStateDirty();
	return Light;
}

USkyLightComponent* FSkyLightTestWorld::SpawnCubemapLight(UTextureCube* Cubemap, EComponentMobility::Type Mobility)
{
	return SpawnLight([Cubemap, Mobility](USkyLightComponent& Light)
		{
			Light.SetMobility(Mobility);
			Light.SourceType = SLS_SpecifiedCubemap;
			Light.Cubemap = Cubemap;
			Light.CubemapResolution = 32;
		});
}

USkyLightComponent* FSkyLightTestWorld::SpawnCapturedLight(int32 GrayIndex)
{
	USkyLightComponent* Light = SpawnCubemapLight(LoadGrayCubemap(GrayIndex));
	CaptureAndPump();
	return Light;
}

USkyLightComponent* FSkyLightTestWorld::SpawnRealTimeLight()
{
	return SpawnLight([](USkyLightComponent& Light)
		{
			Light.SetMobility(EComponentMobility::Movable);
			Light.bRealTimeCapture = true;
			Light.CubemapResolution = 32;
		});
}

void FSkyLightTestWorld::DestroyLight(USkyLightComponent* Light)
{
	LightsByTag.Remove(Light->SamplesPerPixel);
	World->DestroyActor(Light->GetOwner());
}

void FSkyLightTestWorld::SpawnSky()
{
	World->SpawnActor<ASkyAtmosphere>();
	ADirectionalLight* SunActor = World->SpawnActor<ADirectionalLight>(FVector::ZeroVector, FRotator(-45.0, 0.0, 0.0));
	UDirectionalLightComponent* SunComponent = CastChecked<UDirectionalLightComponent>(SunActor->GetLightComponent());
	SunComponent->SetMobility(EComponentMobility::Movable);
	SunComponent->SetAtmosphereSunLight(true);
	Sun = SunActor;
}

void FSkyLightTestWorld::RotateSun(const FRotator& Rotation)
{
	Sun->SetActorRotation(Rotation);
}

void FSkyLightTestWorld::SpawnSphere()
{
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	if (!Test.TestNotNull(TEXT("Engine sphere mesh"), Mesh))
	{
		return;
	}
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetStaticMesh(Mesh);
#if WITH_EDITOR
	// Not FinishAllCompilation: it also waits on unrelated shader jobs.
	FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
#endif
}

void FSkyLightTestWorld::EndFrame()
{
	World->SendAllEndOfFrameUpdates();
}

void FSkyLightTestWorld::PumpScene()
{
	EndFrame();
	UpdateScene();
}

void FSkyLightTestWorld::UpdateScene() const
{
	UE::RenderCommandPipe::FSyncScope SyncScope;
	ENQUEUE_SCENE_UPDATE(SkyLightTestPumpScene, Scene)(
		[RenderScene = Scene](FRHICommandListImmediate& RHICmdList)
		{
			RenderScene->StartFrame();
			FRDGBuilder GraphBuilder(RHICmdList);
			SceneData::FSyncScope SceneDataSyncScope(SceneData::FDependencyManager::GetGlobal());
			RenderScene->UpdateAllPrimitiveSceneInfos(GraphBuilder, EUpdateAllPrimitiveSceneInfosAsyncOps::None);
			GraphBuilder.Execute();
		});
	FlushRenderingCommands();
}

void FSkyLightTestWorld::TickCaptures(bool bFlush)
{
	USkyLightComponent::UpdateSkyCaptureContents(World.Get());
	EndFrame();
	if (bFlush)
	{
		FlushRenderingCommands();
	}
}

void FSkyLightTestWorld::CaptureAndPump()
{
	TickCaptures();
	PumpScene();
}

void FSkyLightTestWorld::RenderFrame(const FRenderFrameOptions& Options)
{
	EndFrame();

	if (!RenderTarget.IsValid())
	{
		RenderTarget.Reset(NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient));
		RenderTarget->RenderTargetFormat = RTF_RGBA16f;
		RenderTarget->InitAutoFormat(RenderTargetSize, RenderTargetSize);
		RenderTarget->UpdateResourceImmediate(true);
	}

	FTextureRenderTargetResource* Resource = RenderTarget->GameThread_GetRenderTargetResource();

	FEngineShowFlags ShowFlags(ESFIM_Game);
	ShowFlags.AsMutable<FLightingShowFlags>().SetSkyLighting(Options.bSkyLighting);
	ShowFlags.AsMutable<FCoreShowFlags>().SetAtmosphere(Options.bAtmosphere);
	// Linear scene color in the target, no adaptation history.
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetPostProcessing(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetEyeAdaptation(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetMotionBlur(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetAntiAliasing(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetScreenPercentage(false);

	FSceneViewFamilyContext ViewFamily(FSceneViewFamily::ConstructionValues(Resource, Scene, ShowFlags)
		.SetTime(FGameTime::GetTimeSinceAppStart())
		.SetRealtimeUpdate(true));
	ViewFamily.SetScreenPercentageInterface(new FLegacyScreenPercentageDriver(ViewFamily, 1.0f));

	const FVector ViewOrigin(-300.0, 0.0, 0.0);
	FSceneViewInitOptions InitOptions;
	InitOptions.ViewFamily = &ViewFamily;
	InitOptions.SceneViewStateInterface = ViewState.GetForWorld(World.Get());
	InitOptions.SetViewRectangle(FIntRect(0, 0, RenderTargetSize, RenderTargetSize));
	InitOptions.ViewOrigin = ViewOrigin;
	// Looks down +X with Z up.
	InitOptions.ViewRotationMatrix = FMatrix(FPlane(0, 0, 1, 0), FPlane(1, 0, 0, 0), FPlane(0, 1, 0, 0), FPlane(0, 0, 0, 1));
	InitOptions.ProjectionMatrix = FReversedZPerspectiveMatrix(FMath::DegreesToRadians(30.0f), 1.0f, 1.0f, 10.0f);
	InitOptions.FOV = 60.0f;

	FSceneView* View = new FSceneView(InitOptions);
	ViewFamily.Views.Add(View);
	View->StartFinalPostprocessSettings(ViewOrigin);
	FPostProcessSettings Settings;
	Settings.bOverride_DynamicGlobalIlluminationMethod = true;
	Settings.DynamicGlobalIlluminationMethod = Options.bLumen ? EDynamicGlobalIlluminationMethod::Lumen : EDynamicGlobalIlluminationMethod::None;
	Settings.bOverride_ReflectionMethod = true;
	Settings.ReflectionMethod = Options.bLumen ? EReflectionMethod::Lumen : EReflectionMethod::None;
	View->OverridePostProcessSettings(Settings, 1.0f);
	View->EndFinalPostprocessSettings(InitOptions);

	FSceneViewFamily* ViewFamilies[] = { &ViewFamily };
	GetRendererModule().BeginRenderingViewFamilies(ViewFamilies);
	UE::Renderer::Tests::RestoreRenderTargetReadAccess(Resource);
	FlushRenderingCommands();
}

FSkyLightRenderState FSkyLightTestWorld::ReadState(bool bUpdateScene) const
{
	if (bUpdateScene)
	{
		UpdateScene();
	}

	FSkyLightRenderState State;
	ENQUEUE_RENDER_COMMAND(SkyLightTestReadState)(
		[RenderScene = Scene, &State, &Tags = LightsByTag](FRHICommandListImmediate&)
		{
			const FReflectionEnvironmentSceneExtension& ReflectionExtension = RenderScene->GetExtension<FReflectionEnvironmentSceneExtension>();
			const FSkyLightSceneData& SkyLightSceneData = ReflectionExtension.SkyLightSceneData;
			if (FSkyLightSceneProxy* Proxy = ReflectionExtension.GetSkyLight())
			{
				FSkyLightSnapshot& Light = State.Light;
				Light.BlendFraction = Proxy->BlendFraction;
				Light.SkyDistanceThreshold = Proxy->SkyDistanceThreshold;
				Light.BlendDestinationTexture = Proxy->BlendDestinationProcessedTexture;
				Light.bCastShadows = Proxy->bCastShadows;
				Light.bWantsStaticShadowing = Proxy->bWantsStaticShadowing;
				Light.bHasStaticLighting = Proxy->bHasStaticLighting;
				Light.bCastVolumetricShadow = Proxy->bCastVolumetricShadow;
				Light.CastRayTracedShadow = Proxy->CastRayTracedShadow.GetValue();
				Light.bAffectReflection = Proxy->bAffectReflection;
				Light.bAffectGlobalIllumination = Proxy->bAffectGlobalIllumination;
				Light.bTransmission = Proxy->bTransmission;
				Light.OcclusionCombineMode = Proxy->OcclusionCombineMode.GetValue();
				Light.AverageBrightness = Proxy->AverageBrightness;
				Light.IndirectLightingIntensity = Proxy->IndirectLightingIntensity;
				Light.VolumetricScatteringIntensity = Proxy->VolumetricScatteringIntensity;
				Light.IrradianceEnvironmentMap = Proxy->IrradianceEnvironmentMap;
				Light.OcclusionMaxDistance = Proxy->OcclusionMaxDistance;
				Light.Contrast = Proxy->Contrast;
				Light.OcclusionExponent = Proxy->OcclusionExponent;
				Light.MinOcclusion = Proxy->MinOcclusion;
				Light.OcclusionTint = Proxy->OcclusionTint;
				Light.bCloudAmbientOcclusion = Proxy->bCloudAmbientOcclusion;
				Light.CloudAmbientOcclusionExtent = Proxy->CloudAmbientOcclusionExtent;
				Light.CloudAmbientOcclusionStrength = Proxy->CloudAmbientOcclusionStrength;
				Light.CloudAmbientOcclusionMapResolutionScale = Proxy->CloudAmbientOcclusionMapResolutionScale;
				Light.CloudAmbientOcclusionApertureScale = Proxy->CloudAmbientOcclusionApertureScale;
				Light.bRealTimeCaptureEnabled = Proxy->bRealTimeCaptureEnabled;
				Light.CapturePosition = Proxy->CapturePosition;
				Light.CaptureCubeMapResolution = Proxy->CaptureCubeMapResolution;
				Light.LowerHemisphereColor = Proxy->LowerHemisphereColor;
				Light.bLowerHemisphereIsSolidColor = Proxy->bLowerHemisphereIsSolidColor;
				Light.SpecifiedCubemapColorScale = Proxy->SpecifiedCubemapColorScale;

				State.bHasLight = true;
				State.ActiveComponent = Tags.FindRef(Proxy->SamplesPerPixel);
				State.ProxyId = RenderScene->GetExtension<FSkyLightSceneExtension>().GetActiveSerial();
				State.EffectiveColor = Proxy->GetEffectiveLightColor();
				State.bMovable = Proxy->IsMovable();
#if WITH_EDITOR
				State.SecondsToNextIncompleteCapture = Proxy->SecondsToNextIncompleteCapture;
#endif
				if (const FTexture* Texture = Proxy->ProcessedTexture)
				{
					State.Texture = Texture;
					State.TextureSize = Texture->GetSizeX();
					State.TextureNumMips = Texture->TextureRHI ? Texture->TextureRHI->GetNumMips() : 0;
				}
			}

			const FRealTimeSlicedReflectionCapture& Capture = SkyLightSceneData.RealTimeSlicedReflectionCapture;
			State.FirstFrameState = int32(Capture.FirstFrameState);
			State.SliceState = Capture.State;
			State.SliceSubStep = Capture.StateSubStep;
			State.ReadyIndex = SkyLightSceneData.ConvolvedSkyRenderTargetReadyIndex;
			State.bCanSample = ReflectionExtension.CanSampleSkyLightRealTimeCaptureData();
			State.ConvolvedTargetSize = SkyLightSceneData.ConvolvedSkyRenderTarget[0] ? SkyLightSceneData.ConvolvedSkyRenderTarget[0]->GetDesc().Extent.X : 0;

			State.bCachedShouldRenderSkylightInBasePass = ReflectionExtension.bCachedShouldRenderSkylightInBasePass;
			State.bCachedSkyLightRealTimeCapture = ReflectionExtension.bCachedSkyLightRealTimeCapture;
			State.PathTracingInvalidationCounter = RenderScene->GetExtension<FPathTracingSceneExtension>().GetInvalidationCounter();
			if (const FLumenSceneData* LumenSceneData = RenderScene->GetExtension<FLumenSceneExtension>().DefaultLumenSceneData)
			{
				State.bLumenSupported = DoesPlatformSupportLumenGI(RenderScene->GetShaderPlatform());
				State.bLumenSkyLightValid = LumenSceneData->GlobalLightingState.bSkyLightValid;
				State.LumenSkyLightColor = LumenSceneData->GlobalLightingState.SkyLightColor;
			}
			State.FrameNumberRenderThread = GFrameNumberRenderThread;
		});
	FlushRenderingCommands();
	return State;
}

TArray<FVector4f> FSkyLightTestWorld::ReadSkyIrradianceBuffer() const
{
	TArray<FVector4f> Result;
	ENQUEUE_RENDER_COMMAND(SkyLightTestReadIrradiance)(
		[RenderScene = Scene, &Result](FRHICommandListImmediate& RHICmdList)
		{
			const TRefCountPtr<FRDGPooledBuffer>& SkyIrradianceEnvironmentMap = RenderScene->GetExtension<FReflectionEnvironmentSceneExtension>().SkyLightSceneData.SkyIrradianceEnvironmentMap;
			if (!SkyIrradianceEnvironmentMap.IsValid())
			{
				return;
			}
			const uint32 NumBytes = SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT * sizeof(FVector4f);
			FRHIGPUBufferReadback Readback(TEXT("SkyLightTest.IrradianceReadback"));
			FRDGBuilder GraphBuilder(RHICmdList);
			FRDGBuffer* Source = GraphBuilder.RegisterExternalBuffer(SkyIrradianceEnvironmentMap);
			// AddEnqueueCopyPass needs a SourceCopy buffer; the scene buffer is not one.
			FRDGBufferDesc CopyDesc = FRDGBufferDesc::CreateStructuredDesc(sizeof(FVector4f), SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT);
			CopyDesc.Usage |= EBufferUsageFlags::SourceCopy;
			FRDGBuffer* Copy = GraphBuilder.CreateBuffer(CopyDesc, TEXT("SkyLightTest.IrradianceCopy"));
			AddCopyBufferPass(GraphBuilder, Copy, Source);
			AddEnqueueCopyPass(GraphBuilder, &Readback, Copy, NumBytes);
			GraphBuilder.Execute();
			RHICmdList.SubmitAndBlockUntilGPUIdle();

			Result.SetNumUninitialized(SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT);
			FMemory::Memcpy(Result.GetData(), Readback.Lock(NumBytes), NumBytes);
			Readback.Unlock();
		});
	FlushRenderingCommands();
	return Result;
}

FLinearColor FSkyLightTestWorld::ReadCenterColor() const
{
	TArray<FLinearColor> Pixels;
	if (!RenderTarget.IsValid() || !RenderTarget->GameThread_GetRenderTargetResource()->ReadLinearColorPixels(Pixels))
	{
		return FLinearColor::Black;
	}
	// The sphere covers the center; the corners are sky.
	const int32 Min = RenderTargetSize * 3 / 8;
	const int32 Max = RenderTargetSize * 5 / 8;
	FLinearColor Sum(ForceInitToZero);
	for (int32 Y = Min; Y < Max; ++Y)
	{
		for (int32 X = Min; X < Max; ++X)
		{
			Sum += Pixels[Y * RenderTargetSize + X];
		}
	}
	return Sum / float((Max - Min) * (Max - Min));
}

void FSkyLightTestWorld::CollectGarbage()
{
	::CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FlushRenderingCommands();
}

void FSliceModel::Reset()
{
	FirstFrameState = FirstFrameInit;
	State = -1;
	SubStep = 0;
	NumFlips = 0;
}

void FSliceModel::RenderFrame(int32 FacesPerFrame)
{
	if (FirstFrameState == FirstFrameInit)
	{
		FirstFrameState = FirstFrameFirst;
		ReadyIndex = 0;
		State = -1;
		SubStep = 0;
		return;
	}
	FirstFrameState = FirstFrameBeyond;

	bool bFaceStepsDone = true;
	if (State == 0 || State == 1)
	{
		const int32 EndSubStep = FMath::Min(SubStep + FacesPerFrame, int32(CubeFace_MAX));
		bFaceStepsDone = EndSubStep >= CubeFace_MAX;
		SubStep = bFaceStepsDone ? 0 : EndSubStep;
	}
	if (bFaceStepsDone && ++State >= 12)
	{
		ReadyIndex = 1 - ReadyIndex;
		++NumFlips;
		State = 0;
		SubStep = 0;
	}
}

bool FSliceModel::Matches(const FSkyLightRenderState& RenderState) const
{
	return FirstFrameState == RenderState.FirstFrameState && State == RenderState.SliceState && SubStep == RenderState.SliceSubStep && ReadyIndex == RenderState.ReadyIndex;
}

FString FSliceModel::ToString() const
{
	return FString::Printf(TEXT("first %d state %d sub %d ready %d"), FirstFrameState, State, SubStep, ReadyIndex);
}

FString SliceToString(const FSkyLightRenderState& RenderState)
{
	return FString::Printf(TEXT("first %d state %d sub %d ready %d"), RenderState.FirstFrameState, RenderState.SliceState, RenderState.SliceSubStep, RenderState.ReadyIndex);
}

FSkyLightRenderState FFrameTest::RenderAndRead(const FRenderFrameOptions& Options)
{
	World.RenderFrame(Options);
	// The frame ran its scene update: one more would advance the scene's cached sky light flags.
	FSkyLightRenderState State = World.ReadState(/*bUpdateScene=*/false);
	if (State.FrameNumberRenderThread == LastRenderedFrameNumber)
	{
		Test.AddError(TEXT("Two RenderFrame calls in one render thread frame: time slicing does not advance"));
	}
	LastRenderedFrameNumber = State.FrameNumberRenderThread;
	return State;
}

DEFINE_LATENT_AUTOMATION_COMMAND_ONE_PARAMETER(FSkyLightFrameTestCommand, TSharedRef<FFrameTest>, FrameTest);

bool FSkyLightFrameTestCommand::Update()
{
	const bool bDone = FrameTest->Step(*FrameTest);
	++FrameTest->Frame;
	return bDone;
}

void RunFrameTest(FAutomationTestBase& Test, TFunction<bool(FFrameTest&)> Step)
{
	if (!CanRunRenderTests(Test))
	{
		return;
	}
	TSharedRef<FFrameTest> FrameTest = MakeShared<FFrameTest>(Test);
	if (!FrameTest->World.IsValid())
	{
		return;
	}
	FrameTest->Step = MoveTemp(Step);
	ADD_LATENT_AUTOMATION_COMMAND(FSkyLightFrameTestCommand(FrameTest));
}

bool CanRunRenderTests(FAutomationTestBase& Test)
{
	if (!GIsRHIInitialized || !GDynamicRHI || GUsingNullRHI || !FApp::CanEverRender())
	{
		Test.AddInfo(TEXT("Skipped: needs rendering and a non-null RHI."));
		return false;
	}
	return true;
}

UTextureCube* LoadGrayCubemap(int32 Index)
{
	static const TCHAR* const Paths[] =
	{
		TEXT("/Engine/EngineResources/GrayDarkTextureCube.GrayDarkTextureCube"),
		TEXT("/Engine/EngineResources/GrayTextureCube.GrayTextureCube"),
		TEXT("/Engine/EngineResources/GrayLightTextureCube.GrayLightTextureCube"),
	};
	UTextureCube* Cubemap = LoadObject<UTextureCube>(nullptr, Paths[Index]);
#if WITH_EDITOR
	if (Cubemap)
	{
		// A cubemap still compiling is the checkerboard placeholder, and its capture is deferred.
		FTextureCompilingManager::Get().FinishCompilation({ Cubemap });
	}
#endif
	return Cubemap;
}

UTextureCube* CreateFaceColorCubemap()
{
	constexpr int32 Size = 32;
	UTextureCube* Cubemap = UTextureCube::CreateTransient(Size, Size, PF_B8G8R8A8);
	Cubemap->SRGB = false;
	static const FColor FaceColors[CubeFace_MAX] =
	{
		FColor(255, 0, 0), FColor(0, 255, 0), FColor(0, 0, 255),
		FColor(255, 255, 0), FColor(0, 255, 255), FColor(255, 0, 255),
	};
	FTexture2DMipMap& Mip = Cubemap->GetPlatformData()->Mips[0];
	FColor* Texels = static_cast<FColor*>(Mip.BulkData.Lock(LOCK_READ_WRITE));
	for (int32 Face = 0; Face < CubeFace_MAX; ++Face)
	{
		for (int32 Texel = 0; Texel < Size * Size; ++Texel)
		{
			Texels[Face * Size * Size + Texel] = FaceColors[Face];
		}
	}
	Mip.BulkData.Unlock();
	Cubemap->UpdateResource();
	FlushRenderingCommands();
	return Cubemap;
}

UTextureCube* CreateFloat32Cubemap(float Value)
{
	constexpr int32 Size = 32;
	UTextureCube* Cubemap = UTextureCube::CreateTransient(Size, Size, PF_A32B32G32R32F);
	Cubemap->SRGB = false;
	FTexture2DMipMap& Mip = Cubemap->GetPlatformData()->Mips[0];
	FLinearColor* Texels = static_cast<FLinearColor*>(Mip.BulkData.Lock(LOCK_READ_WRITE));
	for (uint64 Texel = 0; Texel < uint64(CubeFace_MAX) * Size * Size; ++Texel)
	{
		Texels[Texel] = FLinearColor(Value, Value, Value, 1.0f);
	}
	Mip.BulkData.Unlock();
	Cubemap->UpdateResource();
	FlushRenderingCommands();
	return Cubemap;
}

void TestSameRenderData(FAutomationTestBase& Test, const FString& What, const FSkyLightRenderState& Actual, const FSkyLightRenderState& Expected)
{
	auto TestMember = [&Test, &What](const TCHAR* Member, bool bSame) { Test.TestTrue(FString::Printf(TEXT("%s: %s"), *What, Member), bSame); };
	const FSkyLightSnapshot& A = Actual.Light;
	const FSkyLightSnapshot& E = Expected.Light;
	TestMember(TEXT("HasLight"), Actual.HasLight() == Expected.HasLight());
	TestMember(TEXT("EffectiveColor"), Actual.EffectiveColor.Equals(Expected.EffectiveColor, 1.e-5f));
	TestMember(TEXT("bMovable"), Actual.bMovable == Expected.bMovable);
	TestMember(TEXT("Texture"), (Actual.Texture != nullptr) == (Expected.Texture != nullptr) && Actual.TextureSize == Expected.TextureSize && Actual.TextureNumMips == Expected.TextureNumMips);
	TestMember(TEXT("BlendDestinationTexture"), (A.BlendDestinationTexture != nullptr) == (E.BlendDestinationTexture != nullptr));
	TestMember(TEXT("BlendFraction"), A.BlendFraction == E.BlendFraction);
	TestMember(TEXT("SkyDistanceThreshold"), A.SkyDistanceThreshold == E.SkyDistanceThreshold);
	TestMember(TEXT("bCastShadows"), A.bCastShadows == E.bCastShadows);
	TestMember(TEXT("bWantsStaticShadowing"), A.bWantsStaticShadowing == E.bWantsStaticShadowing);
	TestMember(TEXT("bHasStaticLighting"), A.bHasStaticLighting == E.bHasStaticLighting);
	TestMember(TEXT("bCastVolumetricShadow"), A.bCastVolumetricShadow == E.bCastVolumetricShadow);
	TestMember(TEXT("CastRayTracedShadow"), A.CastRayTracedShadow == E.CastRayTracedShadow);
	TestMember(TEXT("bAffectReflection"), A.bAffectReflection == E.bAffectReflection);
	TestMember(TEXT("bAffectGlobalIllumination"), A.bAffectGlobalIllumination == E.bAffectGlobalIllumination);
	TestMember(TEXT("bTransmission"), A.bTransmission == E.bTransmission);
	TestMember(TEXT("OcclusionCombineMode"), A.OcclusionCombineMode == E.OcclusionCombineMode);
	TestMember(TEXT("AverageBrightness"), FMath::IsNearlyEqual(A.AverageBrightness, E.AverageBrightness, 1.e-5f));
	TestMember(TEXT("IndirectLightingIntensity"), A.IndirectLightingIntensity == E.IndirectLightingIntensity);
	TestMember(TEXT("VolumetricScatteringIntensity"), A.VolumetricScatteringIntensity == E.VolumetricScatteringIntensity);
	TestMember(TEXT("IrradianceEnvironmentMap"), IsNearlyEqual(A.IrradianceEnvironmentMap, E.IrradianceEnvironmentMap, 1.e-5f));
	TestMember(TEXT("OcclusionMaxDistance"), A.OcclusionMaxDistance == E.OcclusionMaxDistance);
	TestMember(TEXT("Contrast"), A.Contrast == E.Contrast);
	TestMember(TEXT("OcclusionExponent"), A.OcclusionExponent == E.OcclusionExponent);
	TestMember(TEXT("MinOcclusion"), A.MinOcclusion == E.MinOcclusion);
	TestMember(TEXT("OcclusionTint"), A.OcclusionTint == E.OcclusionTint);
	TestMember(TEXT("bCloudAmbientOcclusion"), A.bCloudAmbientOcclusion == E.bCloudAmbientOcclusion);
	TestMember(TEXT("CloudAmbientOcclusionExtent"), A.CloudAmbientOcclusionExtent == E.CloudAmbientOcclusionExtent);
	TestMember(TEXT("CloudAmbientOcclusionStrength"), A.CloudAmbientOcclusionStrength == E.CloudAmbientOcclusionStrength);
	TestMember(TEXT("CloudAmbientOcclusionMapResolutionScale"), A.CloudAmbientOcclusionMapResolutionScale == E.CloudAmbientOcclusionMapResolutionScale);
	TestMember(TEXT("CloudAmbientOcclusionApertureScale"), A.CloudAmbientOcclusionApertureScale == E.CloudAmbientOcclusionApertureScale);
	TestMember(TEXT("bRealTimeCaptureEnabled"), A.bRealTimeCaptureEnabled == E.bRealTimeCaptureEnabled);
	TestMember(TEXT("CapturePosition"), A.CapturePosition == E.CapturePosition);
	TestMember(TEXT("CaptureCubeMapResolution"), A.CaptureCubeMapResolution == E.CaptureCubeMapResolution);
	TestMember(TEXT("LowerHemisphereColor"), A.LowerHemisphereColor == E.LowerHemisphereColor);
	TestMember(TEXT("bLowerHemisphereIsSolidColor"), A.bLowerHemisphereIsSolidColor == E.bLowerHemisphereIsSolidColor);
	TestMember(TEXT("SpecifiedCubemapColorScale"), A.SpecifiedCubemapColorScale == E.SpecifiedCubemapColorScale);
}

TArray<FVector4f> PackSkyIrradiance(const FSHVectorRGB3& Irradiance, float AverageBrightness)
{
	TArray<FVector4f> Packed;
	Packed.SetNumZeroed(SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT);
	SetupSkyIrradianceEnvironmentMapConstantsFromSkyIrradiance(Packed.GetData(), Irradiance);
	Packed[7] = FVector4f(AverageBrightness, AverageBrightness, AverageBrightness, AverageBrightness);
	return Packed;
}

TArray<FVector4f> MakeZeroSkyIrradiance()
{
	TArray<FVector4f> Zero;
	Zero.SetNumZeroed(SKY_IRRADIANCE_ENVIRONMENT_MAP_VEC4_COUNT);
	return Zero;
}

bool IsNearlyEqual(const FSHVectorRGB3& A, const FSHVectorRGB3& B, float Tolerance)
{
	for (int32 Index = 0; Index < FSHVector3::MaxSHBasis; ++Index)
	{
		if (!FMath::IsNearlyEqual(A.R.V[Index], B.R.V[Index], Tolerance)
			|| !FMath::IsNearlyEqual(A.G.V[Index], B.G.V[Index], Tolerance)
			|| !FMath::IsNearlyEqual(A.B.V[Index], B.B.V[Index], Tolerance))
		{
			return false;
		}
	}
	return true;
}

bool IsNearlyEqual(const TArray<FVector4f>& A, const TArray<FVector4f>& B, float Tolerance)
{
	if (A.Num() != B.Num())
	{
		return false;
	}
	for (int32 Index = 0; Index < A.Num(); ++Index)
	{
		if (!A[Index].Equals(B[Index], Tolerance))
		{
			return false;
		}
	}
	return true;
}

float GetLuminance(const FSHVectorRGB3& Irradiance)
{
	return FLinearColor(Irradiance.R.V[0], Irradiance.G.V[0], Irradiance.B.V[0]).GetLuminance();
}

} // namespace UE::Renderer::Private::SkyLightTests

#endif // WITH_DEV_AUTOMATION_TESTS
