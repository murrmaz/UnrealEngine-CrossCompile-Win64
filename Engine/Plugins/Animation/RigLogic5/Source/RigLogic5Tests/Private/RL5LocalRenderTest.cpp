// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR && RIGLOGIC5TESTS_WITH_DNA3EDITOR

#include "RL5LocalImport.h"

#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "RL5AnimInstance.h"
#include "RL5PreviewUserData.h"

#include "CoreMinimal.h"
#include "AssetCompilingManager.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/SkeletalMeshActor.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Engine/DirectionalLight.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/EngineTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/MemStack.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "ShaderCompiler.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Casts.h"
#include "TextureResource.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace UE::RL5Developer::Tests
{
	static constexpr int32 ShotSize = 1024;

	static bool SaveShot(const FString& Directory, const TCHAR* Name, const TArray<FColor>& Pixels)
	{
		TArray64<uint8> Compressed;
		FImageUtils::PNGCompressImageArray(ShotSize, ShotSize, TArrayView64<const FColor>(Pixels.GetData(), Pixels.Num()), Compressed);
		return FFileHelper::SaveArrayToFile(Compressed, *FPaths::Combine(Directory, Name));
	}

	// Linear scene color to 8 bits under one scale, so that every shot of a run is comparable.
	static TArray<FColor> ToDisplay(const TArray<FLinearColor>& Linear, float Scale)
	{
		TArray<FColor> Pixels;
		Pixels.Reserve(Linear.Num());
		for (const FLinearColor& Color : Linear)
		{
			FColor Pixel = FLinearColor(Color.R * Scale, Color.G * Scale, Color.B * Scale, 1.0f).ToFColorSRGB();
			Pixel.A = 255;
			Pixels.Add(Pixel);
		}
		return Pixels;
	}

	// The per-pixel difference of two shots, the largest channel's, four times amplified in the image;
	// its maximum and mean in 8-bit levels.
	static TArray<FColor> Difference(const TArray<FColor>& A, const TArray<FColor>& B, int32& OutMaximum, double& OutMean)
	{
		TArray<FColor> Pixels;
		Pixels.Reserve(A.Num());
		int64 Sum = 0;
		OutMaximum = 0;
		for (int32 Index = 0; Index < A.Num() && Index < B.Num(); ++Index)
		{
			const int32 Level = FMath::Max3(FMath::Abs(A[Index].R - B[Index].R), FMath::Abs(A[Index].G - B[Index].G), FMath::Abs(A[Index].B - B[Index].B));
			OutMaximum = FMath::Max(OutMaximum, Level);
			Sum += Level;
			const uint8 Shown = static_cast<uint8>(FMath::Min(Level * 4, 255));
			Pixels.Add(FColor(Shown, Shown, Shown, 255));
		}
		OutMean = A.Num() > 0 ? static_cast<double>(Sum) / A.Num() : 0.0;
		return Pixels;
	}
}

// Pictures of a local face mesh, for a person to compare: at rest and at one time of an animation, each
// driven by the mesh's own post process anim blueprint (the rig node it holds) and by RigLogic 5 with
// that blueprint disabled, from one camera, with the engine's default material. The environment names
// the mesh, the animation, the rig file and its import system as the local import test's does, and
// RL5_TEST_SHOTS the directory the images go to; RL5_TEST_VIEW, "x,y,z", is the direction from the mesh
// to the camera, and RL5_TEST_TIME the animation's time in seconds. Needs a run that renders.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ALocalMeshIsRenderedUnderBothRigNodes,
	"RigLogic5.RL5.Render.ALocalMeshIsRenderedUnderBothRigNodes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRL5ALocalMeshIsRenderedUnderBothRigNodes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Developer::Tests;

	const FString MeshPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_MESH"));
	const FString AnimationPath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_ANIMATION"));
	const FString SourcePath = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SOURCE"));
	const FString System = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SYSTEM"));
	const FString Shots = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_SHOTS"));
	if (MeshPath.IsEmpty() || AnimationPath.IsEmpty() || SourcePath.IsEmpty() || Shots.IsEmpty())
	{
		AddWarning(TEXT("skipped: RL5_TEST_MESH, RL5_TEST_ANIMATION, RL5_TEST_SOURCE and RL5_TEST_SHOTS name a skeletal mesh, an animation, the mesh's rig file and the directory for the images"));
		return true;
	}
	if (!FApp::CanEverRender())
	{
		AddWarning(TEXT("skipped: this run does not render"));
		return true;
	}
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, *MeshPath);
	UAnimSequenceBase* Animation = LoadObject<UAnimSequenceBase>(nullptr, *AnimationPath);
	if (Mesh == nullptr || Animation == nullptr || Mesh->GetAssetUserData<UDNA3AssetUserData>() != nullptr || Mesh->GetAssetUserData<URL5PreviewUserData>() != nullptr)
	{
		AddError(TEXT("the mesh or the animation does not load, or the mesh already carries DNA3 or preview data"));
		return false;
	}
	const TStrongObjectPtr<UDNA3Asset> Asset(ImportLocalRig(*this, SourcePath, System));
	if (!Asset.IsValid())
	{
		return false;
	}
	URL5PreviewUserData* Preview = NewObject<URL5PreviewUserData>(Mesh, NAME_None, RF_Transient);
	Mesh->AddAssetUserData(Preview);

	UWorld* World = UWorld::CreateWorld(EWorldType::Editor, false);
	FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Editor);
	WorldContext.SetCurrentWorld(World);
	ASkeletalMeshActor* Actor = World->SpawnActor<ASkeletalMeshActor>();
	USkeletalMeshComponent* Component = Actor->GetSkeletalMeshComponent();
	Component->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
	Component->SetSkeletalMeshAsset(Mesh);
	Component->SetForcedLOD(1);
	// One plain material on every section: the pictures compare shapes, and it is always compiled.
	for (int32 Slot = 0; Slot < Component->GetNumMaterials(); ++Slot)
	{
		Component->SetMaterial(Slot, UMaterial::GetDefaultMaterial(MD_Surface));
	}
	FProperty* AnimClass = FindFProperty<FProperty>(USkeletalMeshComponent::StaticClass(), GET_MEMBER_NAME_CHECKED(USkeletalMeshComponent, AnimClass));
	Component->PreEditChange(AnimClass);
	Component->AnimClass = URL5AnimInstance::StaticClass();
	FPropertyChangedEvent AnimClassChanged(AnimClass);
	Component->PostEditChangeProperty(AnimClassChanged);
	Component->SetUpdateAnimationInEditor(true);

	const auto Tick = [World](int32 NumFrames, float DeltaSeconds)
	{
		for (int32 Frame = 0; Frame < NumFrames; ++Frame)
		{
			++GFrameCounter;
			World->Tick(LEVELTICK_ViewportsOnly, DeltaSeconds);
		}
	};
	// A world's tick takes at most 0.4 s and at least 0.0005 s: a longer time is advanced in steps.
	const auto Advance = [&Tick](double Seconds)
	{
		const int32 NumSteps = FMath::Max(FMath::CeilToInt32(Seconds / 0.4), 1);
		Tick(NumSteps, static_cast<float>(Seconds / NumSteps));
	};
	Tick(2, 0.033f);

	// The camera looks at the middle of the mesh's bounds from the view direction, a light beside it.
	FVector View(0.0, 1.0, 0.0);
	{
		TArray<FString> Parts;
		FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_VIEW")).ParseIntoArray(Parts, TEXT(","));
		if (Parts.Num() == 3)
		{
			View = FVector(FCString::Atod(*Parts[0]), FCString::Atod(*Parts[1]), FCString::Atod(*Parts[2]));
		}
	}
	View = View.GetSafeNormal(UE_SMALL_NUMBER, FVector(0.0, 1.0, 0.0));
	const FBoxSphereBounds Bounds = Component->CalcBounds(Component->GetComponentTransform());
	const FVector Camera = Bounds.Origin + View * Bounds.SphereRadius * 3.2;
	const FRotator Looking = (Bounds.Origin - Camera).Rotation();
	ADirectionalLight* Light = World->SpawnActor<ADirectionalLight>();
	Light->SetActorRotation(FRotator(Looking.Pitch - 25.0, Looking.Yaw + 30.0, 0.0));

	UTextureRenderTarget2D* Target = NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient);
	Target->RenderTargetFormat = RTF_RGBA16f;
	Target->ClearColor = FLinearColor::Black;
	Target->InitAutoFormat(ShotSize, ShotSize);
	Target->UpdateResourceImmediate(true);
	const TStrongObjectPtr<UTextureRenderTarget2D> KeepTarget(Target);
	USceneCaptureComponent2D* Capture = NewObject<USceneCaptureComponent2D>(Actor, NAME_None, RF_Transient);
	Capture->bCaptureEveryFrame = false;
	Capture->bCaptureOnMovement = false;
	Capture->CaptureSource = SCS_SceneColorHDR;
	Capture->FOVAngle = 30.0f;
	Capture->TextureTarget = Target;
	Capture->RegisterComponentWithWorld(World);
	Capture->SetWorldLocationAndRotation(Camera, Looking);

	const auto Shoot = [&](TArray<FLinearColor>& OutPixels)
	{
		Capture->CaptureScene();
		FlushRenderingCommands();
		FTextureRenderTargetResource* Resource = Target->GameThread_GetRenderTargetResource();
		return Resource != nullptr && Resource->ReadLinearColorPixels(OutPixels) && OutPixels.Num() == ShotSize * ShotSize;
	};
	// A first capture requests what the scene needs compiled; the pictures are taken after it is.
	TArray<FLinearColor> Discarded;
	Shoot(Discarded);
	if (GShaderCompilingManager != nullptr)
	{
		GShaderCompilingManager->FinishAllCompilation();
	}

	// The animation's time: the given one, or the whole second at which the bones are furthest from the
	// reference pose under the mesh's own post process anim blueprint.
	double Time = FCString::Atod(*FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_TIME")));
	if (Time <= 0.0)
	{
		const TArray<FTransform>& ReferencePose = Mesh->GetRefSkeleton().GetRefBonePose();
		double Furthest = -1.0;
		Preview->Animation = Animation;
		for (double Second = 1.0; Second < Animation->GetPlayLength(); Second += 1.0)
		{
			Advance(1.0);
			double Distance = 0.0;
			const TArrayView<const FTransform> BoneSpace = Component->GetBoneSpaceTransformsView();
			for (int32 Bone = 0; Bone < BoneSpace.Num() && Bone < ReferencePose.Num(); ++Bone)
			{
				Distance += FVector::Dist(BoneSpace[Bone].GetTranslation(), ReferencePose[Bone].GetTranslation());
			}
			if (Distance > Furthest)
			{
				Furthest = Distance;
				Time = Second;
			}
		}
	}

	// Rest, then the animation at Time, the same ticks for both nodes; the legacy one first, while the
	// mesh carries no DNA3 data and the RigLogic 5 node passes its source pose and curves through.
	TArray<FLinearColor> Linear[4];
	bool bShot = true;
	for (int32 Node = 0; Node < 2; ++Node)
	{
		if (Node == 1)
		{
			UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh, NAME_None, RF_Transient);
			UserData->DNA3Asset = Asset.Get();
			Mesh->AddAssetUserData(UserData);
		}
		Component->SetDisablePostProcessBlueprint(Node == 1);
		Preview->Animation = nullptr;
		// A world ticked by hand has no frame's end to take a rig its first tick claims: the engine's own
		// idiom finishes it.
		Tick(1, 0.033f);
		FAssetCompilingManager::Get().FinishAllCompilation();
		Tick(3, 0.033f);
		bShot = bShot && Shoot(Linear[Node * 2]);
		Preview->Animation = Animation;
		Advance(Time);
		Tick(2, 0.0005f);
		bShot = bShot && Shoot(Linear[Node * 2 + 1]);
	}
	const URL5AnimInstance* AnimInstance = Cast<URL5AnimInstance>(Component->GetAnimInstance());
	TestTrue(TEXT("the mesh has a post process anim blueprint to compare with"), Mesh->GetPartial<FSkeletalMeshEngineData>().GetPostProcessAnimBlueprint() != nullptr);
	TestTrue(TEXT("the component runs the RigLogic 5 anim instance on the mesh's rig"), AnimInstance != nullptr && AnimInstance->GetRigInstance() != nullptr);
	TestTrue(TEXT("four frames are rendered and read back"), bShot);

	if (bShot)
	{
		float Brightest = 0.0f;
		for (const FLinearColor& Color : Linear[0])
		{
			const float Luminance = Color.GetLuminance();
			Brightest = FMath::IsFinite(Luminance) ? FMath::Max(Brightest, Luminance) : Brightest;
		}
		const float Scale = Brightest > 0.0f ? 0.9f / Brightest : 1.0f;
		static const TCHAR* Names[4] = {TEXT("rest-legacy.png"), TEXT("anim-legacy.png"), TEXT("rest-rl5.png"), TEXT("anim-rl5.png")};
		static const TCHAR* DifferenceNames[2] = {TEXT("rest-diff.png"), TEXT("anim-diff.png")};
		TArray<FColor> Display[4];
		bool bSaved = IFileManager::Get().MakeDirectory(*Shots, true);
		for (int32 Shot = 0; Shot < 4; ++Shot)
		{
			Display[Shot] = ToDisplay(Linear[Shot], Scale);
			bSaved = bSaved && SaveShot(Shots, Names[Shot], Display[Shot]);
		}
		for (int32 Pair = 0; Pair < 2; ++Pair)
		{
			int32 Maximum = 0;
			double Mean = 0.0;
			const TArray<FColor> Pixels = Difference(Display[Pair], Display[Pair + 2], Maximum, Mean);
			bSaved = bSaved && SaveShot(Shots, DifferenceNames[Pair], Pixels);
			AddInfo(FString::Printf(TEXT("%s: the two nodes' pictures differ by at most %d and on average %.4f of 255 levels"), Pair == 0 ? TEXT("rest") : TEXT("animation"), Maximum, Mean));
		}
		AddInfo(FString::Printf(TEXT("animation time %.2f s; brightest scene luminance %g; bounds radius %.1f"), Time, Brightest, Bounds.SphereRadius));
		TestTrue(TEXT("the pictures are saved"), bSaved);
		TestTrue(TEXT("the pictures show something"), Brightest > 0.0f);
	}

	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);
	Mesh->RemoveUserDataOfClass(UDNA3AssetUserData::StaticClass());
	Mesh->RemoveUserDataOfClass(URL5PreviewUserData::StaticClass());
	return true;
}

#endif
