// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneSystemTestUtils.h"
#include "ShowFlags/LightingShowFlags.h"
#include "ShowFlags/PostProcessShowFlags.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Components/DirectionalLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineModule.h"
#include "HAL/FileManager.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "LegacyScreenPercentageDriver.h"
#include "LightSceneInfo.h"
#include "Lights/LightSceneProxy.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "ScenePrivate.h"
#include "SceneView.h"
#include "ShaderCompiler.h"
#include "StateStream/RenderStateStreamConsumer.h"
#include "StateStream/StateStreamGameInterface.h"
#include "StateStream/StateStreamRenderInterface.h"
#include "StateStream/StateStreamSubsystem.h"
#include "TextureResource.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "AssetCompilingManager.h"
#endif

namespace UE::Renderer::Tests
{

FLightSceneInfo* FindLightSceneInfo(const FScene& Scene, const FLightComponentId LightComponentId)
{
	FLightSceneInfo* Found = nullptr;
	for (const FLightSceneInfoCompact& Compact : Scene.LightSceneData.LightSceneInfoCompact.GetReadView())
	{
		if (Compact.LightSceneInfo->Proxy->GetLightComponentId() == LightComponentId)
		{
			checkf(!Found, TEXT("The scene holds two lights for one component"));
			Found = Compact.LightSceneInfo;
		}
	}
	return Found;
}

int32 NumSceneLights(const FScene& Scene)
{
	int32 Num = 0;
	for (const FLightSceneInfoCompact& Compact : Scene.LightSceneData.LightSceneInfoCompact.GetReadView())
	{
		++Num;
	}
	return Num;
}

bool CanRunSceneSystemTests(FAutomationTestBase& Test)
{
	if (!GIsRHIInitialized || !GDynamicRHI || GUsingNullRHI || !FApp::CanEverRender())
	{
		Test.AddInfo(TEXT("Skipped: needs rendering and a non-null RHI."));
		return false;
	}
	return true;
}

void RestoreRenderTargetReadAccess(FTextureRenderTargetResource* Resource)
{
	ENQUEUE_RENDER_COMMAND(SceneSystemTestRestoreTargetAccess)(
		[Resource](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.Transition(FRHITransitionInfo(Resource->GetRenderTargetTexture(), ERHIAccess::RTV, ERHIAccess::SRVMask));
		});
}

void CloseStateStreamTick(UWorld& World)
{
	if (UStateStreamSubsystem* Subsystem = World.GetSubsystem<UStateStreamSubsystem>())
	{
		Subsystem->SubmitProducerTicks();
	}
}

void EndStateStreamTick(UWorld& World, const double Time)
{
	World.TimeSeconds = Time;
	World.SendAllEndOfFrameUpdates();
	CloseStateStreamTick(World);
}

void RequestStateStreamInterpolationTime(FScene& Scene, const double Time)
{
	ENQUEUE_RENDER_COMMAND(SceneSystemTestInterpolationTime)([RenderScene = &Scene, Time](FRHICommandListImmediate&)
	{
		if (UE::StateStream::FRenderStateStreamConsumer* Consumer = UE::StateStream::GetRenderConsumer(RenderScene))
		{
			Consumer->RequestInterpolationTime(Time);
		}
	});
}

FSceneSystemTestWorld::FSceneSystemTestWorld(FAutomationTestBase& InTest)
	: FSceneSystemTestWorld(InTest, EWorldType::EditorPreview)
{
}

FSceneSystemTestWorld::FSceneSystemTestWorld(FAutomationTestBase& InTest, EWorldType::Type InWorldType)
	: Test(InTest)
{
	// Its own package: in the editor CleanupWorld clears RF_Standalone on every object of the world's package.
	UPackage* Package = NewObject<UPackage>(nullptr, MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/SceneSystemTestWorld")), RF_Transient);
	World.Reset(NewObject<UWorld>(Package, NAME_None, RF_Transient));
	World->WorldType = InWorldType;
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
	Test.TestNotNull(TEXT("The test world has a renderer scene"), Scene);
}

FSceneSystemTestWorld::~FSceneSystemTestWorld()
{
	Destroy();
}

void FSceneSystemTestWorld::Destroy()
{
	if (!World.IsValid())
	{
		return;
	}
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
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FlushRenderingCommands();
}

void FSceneSystemTestWorld::UpdateScene() const
{
	World->SendAllEndOfFrameUpdates();
	UpdateSceneWithoutEndOfFrameUpdates();
}

void FSceneSystemTestWorld::UpdateSceneWithoutEndOfFrameUpdates() const
{
	UE::RenderCommandPipe::FSyncScope SyncScope;
	ENQUEUE_SCENE_UPDATE(SceneSystemTestUpdateScene, Scene)([RenderScene = Scene](FRHICommandListImmediate& RHICmdList)
	{
		FRDGBuilder GraphBuilder(RHICmdList);
		SceneData::FSyncScope SceneDataSyncScope(SceneData::FDependencyManager::GetGlobal());
		RenderScene->UpdateAllPrimitiveSceneInfos(GraphBuilder, EUpdateAllPrimitiveSceneInfosAsyncOps::None);
		GraphBuilder.Execute();
	});
	FlushRenderingCommands();
}

void FSceneSystemTestWorld::ReadRenderThread(TFunction<void(FScene&)> Read) const
{
	ENQUEUE_RENDER_COMMAND(SceneSystemTestRead)([RenderScene = Scene, &Read](FRHICommandListImmediate&)
	{
		Read(*RenderScene);
	});
	FlushRenderingCommands();
}

void FSceneSystemTestWorld::SpawnFloor(double Size)
{
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Plane.Plane"));
	if (!Test.TestNotNull(TEXT("Engine plane mesh"), Mesh))
	{
		return;
	}
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>();
	UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetStaticMesh(Mesh);
	Component->SetWorldScale3D(FVector(Size / 100.0, Size / 100.0, 1.0));
}

void FSceneSystemTestWorld::SpawnCube(const FVector& Location, double Size)
{
	UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (!Test.TestNotNull(TEXT("Engine cube mesh"), Mesh))
	{
		return;
	}
	AStaticMeshActor* Actor = World->SpawnActor<AStaticMeshActor>(Location, FRotator::ZeroRotator);
	UStaticMeshComponent* Component = Actor->GetStaticMeshComponent();
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetStaticMesh(Mesh);
	Component->SetWorldScale3D(FVector(Size / 100.0));
}

void FSceneSystemTestWorld::SpawnDirectionalLight(const FRotator& Rotation, float Intensity)
{
	ADirectionalLight* Actor = World->SpawnActor<ADirectionalLight>(FVector::ZeroVector, Rotation);
	UDirectionalLightComponent* Light = CastChecked<UDirectionalLightComponent>(Actor->GetLightComponent());
	Light->SetMobility(EComponentMobility::Movable);
	Light->SetCastShadows(false);
	Light->SetIntensity(Intensity);
}

void FSceneSystemTestWorld::FinishCompilation() const
{
#if WITH_EDITOR
	FAssetCompilingManager::Get().FinishAllCompilation();
#endif
	if (GShaderCompilingManager)
	{
		GShaderCompilingManager->FinishAllCompilation();
	}
}

void FFrameDifference::Accumulate(const FFrameDifference& Other)
{
	for (int32 Channel = 0; Channel < 3; ++Channel)
	{
		Mean.Component(Channel) = FMath::Max(Mean.Component(Channel), Other.Mean.Component(Channel));
		Max.Component(Channel) = FMath::Max(Max.Component(Channel), Other.Max.Component(Channel));
	}
}

bool FFrameDifference::IsWithin(const FFrameDifference& Bound) const
{
	for (int32 Channel = 0; Channel < 3; ++Channel)
	{
		if (Mean.Component(Channel) > Bound.Mean.Component(Channel) || Max.Component(Channel) > Bound.Max.Component(Channel))
		{
			return false;
		}
	}
	return true;
}

FString FFrameDifference::ToString() const
{
	return FString::Printf(TEXT("mean (%.4f, %.4f, %.4f) max (%.0f, %.0f, %.0f)"), Mean.R, Mean.G, Mean.B, Max.R, Max.G, Max.B);
}

FString FFrameDifference::ToJson() const
{
	return FString::Printf(TEXT("{ \"mean\": [%.6f, %.6f, %.6f], \"max\": [%.0f, %.0f, %.0f] }"), Mean.R, Mean.G, Mean.B, Max.R, Max.G, Max.B);
}

bool CompareFrames(FAutomationTestBase& Test, const FCapturedFrame& A, const FCapturedFrame& B, FFrameDifference& OutDifference)
{
	const uint64 NumPixels = uint64(A.Size.X) * uint64(A.Size.Y);
	if (NumPixels == 0 || A.Size != B.Size || uint64(A.Pixels.Num()) != NumPixels || uint64(B.Pixels.Num()) != NumPixels)
	{
		Test.AddError(FString::Printf(TEXT("Frames of %dx%d and %dx%d cannot be compared"), A.Size.X, A.Size.Y, B.Size.X, B.Size.Y));
		return false;
	}

	uint64 Sum[3] = {};
	uint8 Max[3] = {};
	for (uint64 Index = 0; Index < NumPixels; ++Index)
	{
		const FColor& PixelA = A.Pixels[Index];
		const FColor& PixelB = B.Pixels[Index];
		const uint8 Difference[3] = { uint8(FMath::Abs(PixelA.R - PixelB.R)), uint8(FMath::Abs(PixelA.G - PixelB.G)), uint8(FMath::Abs(PixelA.B - PixelB.B)) };
		for (int32 Channel = 0; Channel < 3; ++Channel)
		{
			Sum[Channel] += Difference[Channel];
			Max[Channel] = FMath::Max(Max[Channel], Difference[Channel]);
		}
	}

	OutDifference = FFrameDifference();
	for (int32 Channel = 0; Channel < 3; ++Channel)
	{
		OutDifference.Mean.Component(Channel) = float(double(Sum[Channel]) / double(NumPixels));
		OutDifference.Max.Component(Channel) = float(Max[Channel]);
	}
	return true;
}

FSceneFrameCapture::FSceneFrameCapture(const FSceneSystemTestWorld& InWorld, const FFrameCaptureSettings& InSettings)
	: World(InWorld)
	, Settings(InSettings)
{
	RenderTarget.Reset(NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient));
	RenderTarget->RenderTargetFormat = RTF_RGBA16f;
	RenderTarget->ClearColor = FLinearColor::Black;
	RenderTarget->InitAutoFormat(Settings.Size.X, Settings.Size.Y);
	RenderTarget->UpdateResourceImmediate(true);
}

FSceneFrameCapture::~FSceneFrameCapture()
{
	ViewState.Destroy();
	FlushRenderingCommands();
}

void FSceneFrameCapture::PinCVar(const TCHAR* Name, int32 Value)
{
	IntCVars.Add(MakeUnique<FScopedCVar<int32>>(Name, Value));
}

void FSceneFrameCapture::PinCVar(const TCHAR* Name, float Value)
{
	FloatCVars.Add(MakeUnique<FScopedCVar<float>>(Name, Value));
}

void FSceneFrameCapture::RenderFrame()
{
	if (Settings.bUpdateSceneBeforeRender)
	{
		World.UpdateScene();
	}
	else
	{
		World.GetWorld()->SendAllEndOfFrameUpdates();
	}

	FTextureRenderTargetResource* Resource = RenderTarget->GameThread_GetRenderTargetResource();

	FEngineShowFlags ShowFlags(ESFIM_Game);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetPostProcessing(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetEyeAdaptation(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetMotionBlur(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetAntiAliasing(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetTemporalAA(false);
	ShowFlags.AsMutable<FPostProcessShowFlags>().SetScreenPercentage(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetAmbientOcclusion(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetScreenSpaceAO(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetDistanceFieldAO(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetContactShadows(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetScreenSpaceReflections(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetGlobalIllumination(Settings.bGlobalIlluminationShowFlag);
	ShowFlags.AsMutable<FLightingShowFlags>().SetLumenGlobalIllumination(false);
	ShowFlags.AsMutable<FLightingShowFlags>().SetLumenReflections(false);

	FSceneViewFamilyContext ViewFamily(FSceneViewFamily::ConstructionValues(Resource, &World.GetScene(), ShowFlags)
		.SetTime(FGameTime::CreateUndilated(0.0, 0.0))
		.SetRealtimeUpdate(true));
	ViewFamily.SetScreenPercentageInterface(new FLegacyScreenPercentageDriver(ViewFamily, 1.0f));
	ViewFamily.RenderRequests = Settings.RenderRequests;

	const float HalfFOV = FMath::DegreesToRadians(Settings.HorizontalFOV) * 0.5f;
	FSceneViewInitOptions InitOptions;
	InitOptions.ViewFamily = &ViewFamily;
	InitOptions.SceneViewStateInterface = ViewState.GetForWorld(World.GetWorld());
	InitOptions.SetViewRectangle(FIntRect(FIntPoint::ZeroValue, Settings.Size));
	InitOptions.ViewOrigin = Settings.ViewLocation;
	// Engine view space: X right, Y up, Z forward.
	InitOptions.ViewRotationMatrix = FInverseRotationMatrix(Settings.ViewRotation) * FMatrix(FPlane(0, 0, 1, 0), FPlane(1, 0, 0, 0), FPlane(0, 1, 0, 0), FPlane(0, 0, 0, 1));
	InitOptions.ProjectionMatrix = FReversedZPerspectiveMatrix(HalfFOV, HalfFOV, 1.0f, float(Settings.Size.X) / float(Settings.Size.Y), GNearClippingPlane, GNearClippingPlane);
	InitOptions.FOV = Settings.HorizontalFOV;
	InitOptions.bIsReflectionCapture = Settings.bReflectionCapture;

	FSceneView* View = new FSceneView(InitOptions);
	ViewFamily.Views.Add(View);
	View->StartFinalPostprocessSettings(Settings.ViewLocation);
	FPostProcessSettings PostProcessSettings;
	PostProcessSettings.bOverride_AutoExposureMethod = true;
	PostProcessSettings.AutoExposureMethod = AEM_Manual;
	PostProcessSettings.bOverride_AutoExposureBias = true;
	PostProcessSettings.AutoExposureBias = 0.0f;
	PostProcessSettings.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	PostProcessSettings.AutoExposureApplyPhysicalCameraExposure = false;
	PostProcessSettings.bOverride_DynamicGlobalIlluminationMethod = true;
	PostProcessSettings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
	PostProcessSettings.bOverride_ReflectionMethod = true;
	PostProcessSettings.ReflectionMethod = EReflectionMethod::None;
	View->OverridePostProcessSettings(PostProcessSettings, 1.0f);
	View->EndFinalPostprocessSettings(InitOptions);

	FSceneViewFamily* ViewFamilies[] = { &ViewFamily };
	GetRendererModule().BeginRenderingViewFamilies(ViewFamilies);
	RestoreRenderTargetReadAccess(Resource);
	FlushRenderingCommands();
}

FCapturedFrame FSceneFrameCapture::Capture()
{
	if (!bWarmedUp)
	{
		// The first frame requests the shaders its materials miss; until they compile it draws fallback materials.
		World.UpdateScene();
		World.FinishCompilation();
		RenderFrame();
		World.FinishCompilation();
		for (int32 Frame = 0; Frame < Settings.NumWarmupFrames; ++Frame)
		{
			RenderFrame();
		}
		bWarmedUp = true;
	}
	RenderFrame();

	FCapturedFrame Frame;
	TArray<FLinearColor> LinearPixels;
	if (!RenderTarget->GameThread_GetRenderTargetResource()->ReadLinearColorPixels(LinearPixels) || LinearPixels.Num() != Settings.Size.X * Settings.Size.Y)
	{
		return Frame;
	}
	Frame.Size = Settings.Size;
	Frame.Pixels.Reserve(LinearPixels.Num());
	for (const FLinearColor& LinearPixel : LinearPixels)
	{
		FColor& Pixel = Frame.Pixels.Add_GetRef((LinearPixel * Settings.Exposure).ToFColorSRGB());
		Pixel.A = 255;
	}
	return Frame;
}

FFrameCaptureSession::FFrameCaptureSession(FAutomationTestBase& InTest, const FString& InSystem)
	: Test(InTest)
	, System(InSystem)
	, Variant(TEXT("Default"))
{
	FString RootDir = FPaths::Combine(FPaths::AutomationDir(), TEXT("FrameCaptures"));
	FParse::Value(FCommandLine::Get(), TEXT("FrameCaptureDir="), RootDir);
	FParse::Value(FCommandLine::Get(), TEXT("FrameCaptureVariant="), Variant);
	FParse::Value(FCommandLine::Get(), TEXT("FrameCaptureReference="), ReferenceDir);
	FParse::Value(FCommandLine::Get(), TEXT("FrameCaptureTolerance="), Tolerance);

	OutputDir = FPaths::ConvertRelativePathToFull(FPaths::Combine(RootDir, System, Variant));
	if (!IFileManager::Get().MakeDirectory(*OutputDir, true))
	{
		Test.AddError(FString::Printf(TEXT("Cannot create the capture directory %s"), *OutputDir));
	}
	Test.AddInfo(FString::Printf(TEXT("Frame captures of variant %s go to %s"), *Variant, *OutputDir));
}

void FFrameCaptureSession::Save(const FString& Configuration, const TCHAR* Take, const FCapturedFrame& Frame) const
{
	const FString Path = FPaths::Combine(OutputDir, FString::Printf(TEXT("%s_%s.png"), *Configuration, Take));
	if (Frame.Pixels.IsEmpty() || !FImageUtils::SaveImageAutoFormat(*Path, FImageView(Frame.Pixels.GetData(), Frame.Size.X, Frame.Size.Y)))
	{
		Test.AddError(FString::Printf(TEXT("Cannot write %s"), *Path));
	}
}

void FFrameCaptureSession::AddNoiseSample(const FString& Configuration, const FFrameDifference& Difference)
{
	NoiseFloor.Accumulate(Difference);
	Entries.Add({ Configuration, TEXT("noise"), Difference });
	Test.AddInfo(FString::Printf(TEXT("%s: two captures differ by %s"), *Configuration, *Difference.ToString()));
}

void FFrameCaptureSession::ExpectDifferent(const FString& Configuration, const FString& Other, const FFrameDifference& Difference, float MinMeanDifference)
{
	Entries.Add({ Configuration, Other, Difference });
	const float LargestMean = FMath::Max3(Difference.Mean.R, Difference.Mean.G, Difference.Mean.B);
	Test.TestTrue(FString::Printf(TEXT("%s differs from %s by %s, at least %.2f levels mean on a channel"), *Configuration, *Other, *Difference.ToString(), MinMeanDifference),
		LargestMean >= MinMeanDifference);
}

static FFrameDifference GetNoiseBound(FFrameDifference InNoiseFloor)
{
	// A driver can swap a shader mid-session for one that rounds differently (seen on D3D11): captures on either side of the swap differ by
	// one level on a few pixels, while takes on one side agree exactly.
	constexpr float MinMean = 0.002f;
	constexpr float MinMax = 1.0f;
	FFrameDifference Bound = InNoiseFloor;
	for (int32 Channel = 0; Channel < 3; ++Channel)
	{
		Bound.Mean.Component(Channel) = FMath::Max(Bound.Mean.Component(Channel), MinMean);
		Bound.Max.Component(Channel) = FMath::Max(Bound.Max.Component(Channel), MinMax);
	}
	return Bound;
}

void FFrameCaptureSession::ExpectWithinNoise(const FString& Configuration, const FString& Other, const FFrameDifference& Difference)
{
	Entries.Add({ Configuration, Other, Difference });
	const FFrameDifference Bound = GetNoiseBound(NoiseFloor);
	Test.TestTrue(FString::Printf(TEXT("%s is %s from %s, within the noise bound %s"), *Configuration, *Difference.ToString(), *Other, *Bound.ToString()), Difference.IsWithin(Bound));
}

void FFrameCaptureSession::CompareWithReference(const FString& Configuration, const FCapturedFrame& Frame, const TCHAR* Take)
{
	if (ReferenceDir.IsEmpty())
	{
		return;
	}
	const FString Path = FPaths::Combine(ReferenceDir, FString::Printf(TEXT("%s_A.png"), *Configuration));
	FImage Image;
	// Save writes 8-bit sRGB, which loads back as BGRA8.
	if (!FImageUtils::LoadImage(*Path, Image) || Image.Format != ERawImageFormat::BGRA8)
	{
		Test.AddError(FString::Printf(TEXT("Cannot read the reference %s as 8-bit"), *Path));
		return;
	}
	FCapturedFrame Reference;
	Reference.Size = FIntPoint(Image.SizeX, Image.SizeY);
	Reference.Pixels = TArray<FColor>(Image.AsBGRA8().GetData(), int32(Image.AsBGRA8().Num()));

	FFrameDifference Difference;
	if (!CompareFrames(Test, Frame, Reference, Difference))
	{
		return;
	}
	const FString Capture = FString::Printf(TEXT("%s_%s"), *Configuration, Take);
	Entries.Add({ Capture, TEXT("reference"), Difference });

	const FFrameDifference NoiseBound = GetNoiseBound(NoiseFloor);
	FFrameDifference Bound = NoiseBound;
	for (int32 Channel = 0; Channel < 3; ++Channel)
	{
		Bound.Mean.Component(Channel) += Tolerance;
		Bound.Max.Component(Channel) += Tolerance;
	}
	Test.TestTrue(FString::Printf(TEXT("%s is %s from the reference, within the noise bound %s plus %.2f"), *Capture, *Difference.ToString(), *NoiseBound.ToString(), Tolerance), Difference.IsWithin(Bound));
}

void FFrameCaptureSession::Finish() const
{
	FString Json = FString::Printf(TEXT("{\n\t\"system\": \"%s\",\n\t\"variant\": \"%s\",\n\t\"reference\": \"%s\",\n\t\"noiseFloor\": %s,\n\t\"noiseBound\": %s,\n\t\"comparisons\": [\n"),
		*System, *Variant, *ReferenceDir.ReplaceCharWithEscapedChar(), *NoiseFloor.ToJson(), *GetNoiseBound(NoiseFloor).ToJson());
	for (int32 Index = 0; Index < Entries.Num(); ++Index)
	{
		const FEntry& Entry = Entries[Index];
		Json += FString::Printf(TEXT("\t\t{ \"configuration\": \"%s\", \"against\": \"%s\", \"difference\": %s }%s\n"),
			*Entry.Configuration, *Entry.Against, *Entry.Difference.ToJson(), Index + 1 < Entries.Num() ? TEXT(",") : TEXT(""));
	}
	Json += TEXT("\t]\n}\n");

	const FString Path = FPaths::Combine(OutputDir, TEXT("noise.json"));
	if (!FFileHelper::SaveStringToFile(Json, *Path))
	{
		Test.AddError(FString::Printf(TEXT("Cannot write %s"), *Path));
	}
}

} // namespace UE::Renderer::Tests

#endif // WITH_DEV_AUTOMATION_TESTS
