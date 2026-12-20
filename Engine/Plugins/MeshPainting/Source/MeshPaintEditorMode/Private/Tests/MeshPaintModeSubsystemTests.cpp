// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "MeshPaintHelpers.h"
#include "MeshPaintMode.h"
#include "MeshPaintModeHelpers.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

// The compatibility subsystems copy and paste vertex colors with no mesh paint mode open. They are deprecated, this covers
// them until they are removed.
PRAGMA_DISABLE_DEPRECATION_WARNINGS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshPaintModeSubsystemWithoutModeTest, "Editor.MeshPainting.EditorMode.Subsystem.PasteWithoutMode", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMeshPaintModeSubsystemWithoutModeTest::RunTest(const FString& Parameters)
{
	UWorld* World = (GEditor != nullptr) ? GEditor->GetEditorWorldContext().World() : nullptr;
	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UMeshPaintModeSubsystem* ModeSubsystem = (GEditor != nullptr) ? GEditor->GetEditorSubsystem<UMeshPaintModeSubsystem>() : nullptr;
	UMeshPaintingSubsystem* PaintingSubsystem = (GEngine != nullptr) ? GEngine->GetEngineSubsystem<UMeshPaintingSubsystem>() : nullptr;
	if (World == nullptr || CubeMesh == nullptr || ModeSubsystem == nullptr || PaintingSubsystem == nullptr)
	{
		AddInfo(TEXT("Skipped, there is no editor world, cube mesh or subsystem."));
		return true;
	}
	if (UMeshPaintMode::GetMeshPaintMode() != nullptr)
	{
		AddInfo(TEXT("Skipped, the mesh paint mode is open."));
		return true;
	}

	const bool bLevelWasDirty = World->GetOutermost()->IsDirty();
	FActorSpawnParameters SpawnParameters;
	SpawnParameters.ObjectFlags = RF_Transient;
	AStaticMeshActor* SourceActor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform::Identity, SpawnParameters);
	AStaticMeshActor* TargetActor = World->SpawnActor<AStaticMeshActor>(AStaticMeshActor::StaticClass(), FTransform(FVector(1000.0, 0.0, 0.0)), SpawnParameters);
	if (!TestNotNull(TEXT("Source actor spawned"), SourceActor) || !TestNotNull(TEXT("Target actor spawned"), TargetActor))
	{
		return false;
	}
	UStaticMeshComponent* Source = SourceActor->GetStaticMeshComponent();
	Source->SetMobility(EComponentMobility::Movable);
	Source->SetStaticMesh(CubeMesh);
	UStaticMeshComponent* Target = TargetActor->GetStaticMeshComponent();
	Target->SetMobility(EComponentMobility::Movable);
	Target->SetStaticMesh(CubeMesh);

	PaintingSubsystem->SetInstanceColorDataForLOD(Source, 0, FColor::Blue, FColor::White);

	TArray<FPerComponentVertexColorData> Copied;
	ModeSubsystem->CopyVertexColors({ Source }, Copied);
	ModeSubsystem->PasteVertexColors({ Target }, Copied);
	const TArray<FColor> SourceColors = PaintingSubsystem->GetInstanceColorDataForLOD(Source, 0);
	TestTrue(TEXT("The source has colors"), SourceColors.Num() > 0);
	TestTrue(TEXT("The subsystem pastes the copied colors without a mode"), SourceColors == PaintingSubsystem->GetInstanceColorDataForLOD(Target, 0));
	TestTrue(TEXT("The subsystem reads vertex positions without a mode"), PaintingSubsystem->GetVerticesForLOD(CubeMesh, 0).Num() == SourceColors.Num());

	World->DestroyActor(SourceActor);
	World->DestroyActor(TargetActor);
	World->GetOutermost()->SetDirtyFlag(bLevelWasDirty);
	return true;
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

#endif
