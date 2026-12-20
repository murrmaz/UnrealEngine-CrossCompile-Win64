// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionEditorSubsystem.h"

#include "Algo/Accumulate.h"
#include "Engine/StaticMesh.h"
#include "AsyncCompilationHelpers.h" // FAsyncCompilationNotification
#include "Editor/EditorEngine.h" // UEditorEngine
#include "Editor/EditorEngineDelegates.h"
//#include "HAL/IConsoleManager.h"
#include "MeshPartitionEditorModule.h" // LogMegaMeshEditor
#include "Subsystems/UnrealEditorSubsystem.h" // UUnrealEditorSubsystem
#include "EngineUtils.h" // TActorIterator
#include "MeshPartitionCluster.h" // MeshPartition::AMeshPartitionCluster
#include "MeshPartitionModifierComponent.h" // MeshPartition::UModifierComponent
#include "MeshPartitionWorldUpdater.h" // FMeshPartitionWorldUpdater
#include "MeshPartitionRuntimeCellTransformer.h" // MeshPartition::URuntimeCellTransformer
#include "WorldPartition/WorldPartition.h" // UWorldPartition
#include "Misc/App.h" // FApp::IsUnattended
#include "Misc/MessageDialog.h" // FMessageDialog
#include "Dialogs/Dialogs.h" // FSuppressableWarningDialog
#include "Features/IModularFeatures.h" // IModularFeatures
#include "MeshPartitionPreviewSection.h"
#include "Components/StaticMeshComponent.h"
#include "MeshPartitionEditorComponent.h"
#include "MeshPartition.h" // MeshPartition::AMeshPartition
#include "MeshPartitionCompiledSection.h" // MeshPartition::ACompiledSection
#include "Engine/Level.h" // ULevel
#include "Engine/World.h" // FWorldDelegates
#include "WorldPartition/WorldPartitionLevelStreamingDynamic.h" // UWorldPartitionLevelStreamingDynamic
#include "UObject/UObjectIterator.h" // TObjectRange

extern UNREALED_API UEditorEngine* GEditor;

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshPartitionEditorSubsystem)

namespace UE::MeshPartition
{
TAutoConsoleVariable<bool> CVarMeshPartitionPIECreateMissing(TEXT("MeshPartition.PIE.CreateMissingSections"),
	true,
	TEXT("Whether to create any missing (or stripped) compiled sections when playing in editor."));

TAutoConsoleVariable<bool> CVarMeshPartitionPIEHoldLevels(TEXT("MeshPartition.PIE.HoldLevelsForPlaceholderBuilds"),
	true,
	TEXT("When playing in editor, hold World Partition cells containing placeholder compiled sections in the loading state until those sections are built, ")
	TEXT("so World Partition doesn't report them as loaded or activated (IsStreamingCompleted) before their compiled sections exists. ")
	TEXT("When false, such cells load and become visible right away and their sections are filled in once built."));

TAutoConsoleVariable<int32> CVarGCTriangleThreshold(TEXT("MeshPartition.Preview.GCTriangleThreshold"),
	20 * 1000 * 1000,
	TEXT("Threshold of accumulated triangles from replaced preview sections before we require a garbage collection.")
);

static TAutoConsoleVariable<bool> CVarRebuildOnPreviewPlatformChange(TEXT("MeshPartition.Preview.RebuildOnPreviewPlatformChange"),
	true,
	TEXT("Whether to clear the mesh builder cache and rebuild the preview sections of every Mesh Partition ")
	TEXT("when the editor's preview platform changes. When false, preview sections lose their channel weights ")
	TEXT("on such a change, as it recreates the resource of their channel textures."));

static FAutoConsoleCommand CmdClearCache(
	TEXT("MegaMesh.Cache.Clear"),
	TEXT("Clears all data stored in the MegaMesh build caches"),
	FConsoleCommandDelegate::CreateStatic(&UMeshPartitionEditorSubsystem::ClearCaches)
);

static FAutoConsoleCommand CmdCacheLogUsage(
	TEXT("MegaMesh.Cache.Usage"),
	TEXT("Logs the current memory usage of the cache in MB"),
	FConsoleCommandDelegate::CreateLambda([]()
		{
			if (MeshPartition::FModifierGraphCache* Cache = UMeshPartitionEditorSubsystem::GetGraphCache())
			{
				UE_LOGF(LogMegaMeshEditor, Log, "MegaMesh Modifier View Cache contains %.3lf MB of data", Cache->GetViewCacheMemoryUsageMB());
				UE_LOGF(LogMegaMeshEditor, Log, "MegaMesh Modifier Merged Base Cache contains %.3lf MB of data", Cache->GetMergedBaseCacheMemoryUsageMB());
			}

			if (MeshPartition::FMeshBuilder* Builder = UMeshPartitionEditorSubsystem::GetMeshBuilder())
			{
				UE_LOGF(LogMegaMeshEditor, Log, "MegaMesh Builder Cache contains %.3lf MB of data", Builder->GetCacheTotalMemoryUsageMB());
			}
		})
);

void UMeshPartitionEditorSubsystem::ClearCaches()
{
	UMeshPartitionEditorSubsystem* Instance = UMeshPartitionEditorSubsystem::Get();
	if (!Instance)
	{
		return;
	}

	UE_LOGF(LogMegaMeshEditor, Log, "Freed %.3lf MB from the MegaMesh Preview build cache", Instance->GraphCache.GetTotalMemoryUsageMB());
	Instance->GraphCache.Clear();
	ensure(Instance->GraphCache.GetTotalMemoryUsageMB() == 0.);

	UE_LOGF(LogMegaMeshEditor, Log, "Freed %.3lf MB from the MegaMesh Builder cache", Instance->MeshBuilder.GetCacheTotalMemoryUsageMB());
	Instance->MeshBuilder.ClearCache();
	ensure(Instance->MeshBuilder.GetCacheTotalMemoryUsageMB() == 0.);
}

UMeshPartitionEditorSubsystem::UMeshPartitionEditorSubsystem()
{
	bIsTickable = !IsTemplate();
}

void UMeshPartitionEditorSubsystem::Tick(float InDeltaSeconds)
{
	CompilingGarbageStaticMeshes.RemoveAllSwap([](const TObjectPtr<UStaticMesh>& StaticMesh)
	{
		return (StaticMesh == nullptr) || !StaticMesh->IsCompiling();
	});

	// Wait until no meshes are held and all sections can be freed.
	if (bCollectGarbageOnNextTick && CompilingGarbageStaticMeshes.IsEmpty())
	{
		bCollectGarbageOnNextTick = false;
		CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	}

	// Updates the notifications in case we are above the time threshold to be sure to display them.
	if (PreviewSectionBuildNotification.IsValid() && (TotalPreviewSectionBuildNumber > 0))
	{
		PreviewSectionBuildNotification->Update(TotalPreviewSectionBuildNumber);
	}

	SeparateWorldBuilder.Tick();

	uint32 TotalInteractiveSectionBuildNumber = GetTotalInteractiveSectionBuildNumber();

	if (InteractiveSectionBuildNotification.IsValid() && (TotalInteractiveSectionBuildNumber > 0))
	{
		InteractiveSectionBuildNotification->Update(TotalInteractiveSectionBuildNumber);
	}

	MeshBuilder.EnforceMemoryBudget();
}

TStatId UMeshPartitionEditorSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UMeshPartitionEditorSubsystem, STATGROUP_Tickables);
}

void UMeshPartitionEditorSubsystem::Initialize(FSubsystemCollectionBase& InCollection)
{
	Super::Initialize(InCollection);
	PreviewSectionBuildNotification = MakeUnique<FAsyncCompilationNotification>(GetPreviewSectionNameFormat());
	InteractiveSectionBuildNotification = MakeUnique<FAsyncCompilationNotification>(GetInteractiveSectionNameFormat());
	if (bIsTickable)
	{
		MeshPartition::IMeshPartitionCompilerInterface::RegisterMegaMeshCompiler(this);
		IModularFeatures::Get().RegisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), this);

		UE::Editor::PIE::OnStart.AddUObject(this, &UMeshPartitionEditorSubsystem::OnStartPIE);
		UE::Editor::PIE::OnEnd.AddUObject(this, &UMeshPartitionEditorSubsystem::EndPIE);
		UE::Editor::PIE::OnShutdown.AddUObject(this, &UMeshPartitionEditorSubsystem::ShutdownPIE);
		UE::Editor::PIE::OnCancel.AddUObject(this, &UMeshPartitionEditorSubsystem::CancelPIE);

#if WITH_EDITOR
		UWorldPartition::OnPrepareEditorGameWorldForPIE.AddUObject(this, &UMeshPartitionEditorSubsystem::OnPrepareEditorGameWorldForPIE);
		UWorldPartition::OnShutdownEditorGameWorldForPIE.AddUObject(this, &UMeshPartitionEditorSubsystem::OnShutdownEditorGameWorldForPIE);
#endif // WITH_EDITOR

		UWorldPartitionLevelStreamingDynamic::OnPreFinalizeRuntimeLevel.AddUObject(this, &UMeshPartitionEditorSubsystem::OnPreFinalizeRuntimeLevel);

		if (GEditor)
		{
			GEditor->OnPreviewShaderPlatformChanged().AddUObject(this, &UMeshPartitionEditorSubsystem::OnPreviewShaderPlatformChanged);
		}
	}

	FCoreUObjectDelegates::GetPostGarbageCollect().AddUObject(this, &UMeshPartitionEditorSubsystem::OnPostGC);
	FWorldDelegates::OnPostWorldCleanup.AddUObject(this, &UMeshPartitionEditorSubsystem::OnPostWorldCleanup);
}

void UMeshPartitionEditorSubsystem::Deinitialize()
{
	FCoreUObjectDelegates::GetPostGarbageCollect().RemoveAll(this);
	FWorldDelegates::OnPostWorldCleanup.RemoveAll(this);

	if (bIsTickable)
	{
		UE::Editor::PIE::OnStart.RemoveAll(this);
		UE::Editor::PIE::OnPostStarted.RemoveAll(this);

		UE::Editor::PIE::OnEnd.RemoveAll(this);
		UE::Editor::PIE::OnShutdown.RemoveAll(this);
		UE::Editor::PIE::OnCancel.RemoveAll(this);

#if WITH_EDITOR
		UWorldPartition::OnPrepareEditorGameWorldForPIE.RemoveAll(this);
		UWorldPartition::OnShutdownEditorGameWorldForPIE.RemoveAll(this);
#endif // WITH_EDITOR

		UWorldPartitionLevelStreamingDynamic::OnPreFinalizeRuntimeLevel.RemoveAll(this);

		if (GEditor)
		{
			GEditor->OnPreviewShaderPlatformChanged().RemoveAll(this);
		}

		SeparateWorldBuilder.ClearRequests();

		MeshPartition::IMeshPartitionCompilerInterface::UnregisterMegaMeshCompiler(this);
		IModularFeatures::Get().UnregisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), this);
	}
	InteractiveSectionBuildNotification.Reset();
	PreviewSectionBuildNotification.Reset();
	CompilingGarbageStaticMeshes.Reset();
	Super::Deinitialize();
}

UMeshPartitionEditorSubsystem* UMeshPartitionEditorSubsystem::Get()
{
	return GEditor ? GEditor->GetEditorSubsystem<UMeshPartitionEditorSubsystem>() : nullptr;
}

void UMeshPartitionEditorSubsystem::BuildPlaceholderCompiledSection(MeshPartition::ACompiledSection* CompiledSection)
{
	// Called while the section's level is being added to the world (placeholders outside World Partition runtime cells, see
	// ACompiledSection::PreRegisterAllComponents): queue it, the build runs asynchronously over the following ticks.
	SeparateWorldBuilder.RequestCompiledSectionBuild(CompiledSection);
}

bool UMeshPartitionEditorSubsystem::IsBuildingPlaceholderCompiledSections() const
{
	return SeparateWorldBuilder.HasPendingBuilds();
}

void UMeshPartitionEditorSubsystem::OnPreFinalizeRuntimeLevel(UWorldPartitionLevelStreamingDynamic& InLevelStreaming, ULevel& InRuntimeLevel)
{
	// Called once the cell's actors are loaded, before its runtime level is finalized: a finalize blocker added here keeps the
	// level streaming in the Loading state until released.
	const UWorld* World = InLevelStreaming.GetWorld();
	if (!PIEWorldUpdater.IsValid() || (World == nullptr) || !World->IsPlayInEditor())
	{
		return;
	}

	UWorldPartitionLevelStreamingDynamic* LevelStreamingToHold = CVarMeshPartitionPIEHoldLevels.GetValueOnGameThread() ? &InLevelStreaming : nullptr;

	for (AActor* Actor : InRuntimeLevel.Actors)
	{
		MeshPartition::ACompiledSection* CompiledSection = Cast<MeshPartition::ACompiledSection>(Actor);
		if ((CompiledSection != nullptr) && CompiledSection->IsPlaceholder())
		{
			SeparateWorldBuilder.RequestCompiledSectionBuild(CompiledSection, LevelStreamingToHold);
		}
	}
}

uint32 UMeshPartitionEditorSubsystem::GetTotalPreviewSectionBuildNumber() const
{
	return Algo::Accumulate(EditorComponentToPreviewSectionBuildNumber, 0, [](uint32 Result, const TPair<TWeakObjectPtr<UMeshPartitionEditorComponent>, uint32>& Pair)
	{
		return Pair.Key.IsValid() ? Result + Pair.Value : Result;
	});
}

uint32 UMeshPartitionEditorSubsystem::GetTotalInteractiveSectionBuildNumber() const
{
	return InteractiveEditorComponents.Num();
}

void UMeshPartitionEditorSubsystem::SetPreviewSectionBuildNumber(UMeshPartitionEditorComponent* InMegaMeshEditorComponent, uint32 InPreviewSectionBuildNumber)
{
	// Remove stale entries
	for (auto It = EditorComponentToPreviewSectionBuildNumber.CreateIterator(); It; ++It)
	{
		if (!It->Key.IsValid())
		{
			It.RemoveCurrent();
		}
	}

	uint32& Value = EditorComponentToPreviewSectionBuildNumber.FindOrAdd(InMegaMeshEditorComponent, 0);
	Value = InPreviewSectionBuildNumber;

	TotalPreviewSectionBuildNumber = GetTotalPreviewSectionBuildNumber();

	if (PreviewSectionBuildNotification.IsValid())
	{
		PreviewSectionBuildNotification->Update(TotalPreviewSectionBuildNumber);
	}
}

void UMeshPartitionEditorSubsystem::SetInteractiveSectionBuild(UMeshPartitionEditorComponent* InMegaMeshEditorComponent, const bool bInIsBuilding)
{
	if (bInIsBuilding)
	{
		InteractiveEditorComponents.Emplace(InMegaMeshEditorComponent);
	}
	else
	{
		InteractiveEditorComponents.Remove(InMegaMeshEditorComponent);
	}

	uint32 TotalInteractiveSectionBuildNumber = GetTotalInteractiveSectionBuildNumber();

	if (InteractiveSectionBuildNotification.IsValid())
	{
		InteractiveSectionBuildNotification->Update(TotalInteractiveSectionBuildNumber);
	}
}

FTextFormat UMeshPartitionEditorSubsystem::GetPreviewSectionNameFormat() const
{
	return NSLOCTEXT("MegaMeshEditorSubsystem", "PreviewSectionNameFormat", "{0}|plural(one=Preview Section,other=Preview Sections)");
}

FTextFormat UMeshPartitionEditorSubsystem::GetInteractiveSectionNameFormat() const
{
	return NSLOCTEXT("MegaMeshEditorSubsystem", "InteractiveSectionNameFormat", "{0}|plural(one=Interactive Section,other=Interactive Sections)");
}

int32 UMeshPartitionEditorSubsystem::CountMeshPartitions(UWorld* World)
{
	int32 MeshPartitionCount = 0;
	for (TActorIterator<AMeshPartition> It(World); It; ++It)
	{
		if (IsValid(*It))
		{
			++MeshPartitionCount;
		}
	}
	return MeshPartitionCount;
}

void UMeshPartitionEditorSubsystem::TrackGarbagePreviewSection(MeshPartition::APreviewSection* InGarbagePreviewSection)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UMeshPartitionEditorSubsystem::TrackGarbagePreviewSection);

	// Until its static meshes are built, the section's mesh data is its preview mesh and that mesh's collision
	const TSharedPtr<const MeshPartition::FMeshData> PreviewMesh = InGarbagePreviewSection->GetPreviewMesh();
	int64 TriangleCount = PreviewMesh.IsValid() ? PreviewMesh->TriangleCount() : 0;
	if (TriangleCount == 0)
	{
		for (UStaticMesh* StaticMesh : InGarbagePreviewSection->GetMeshes())
		{
			if (StaticMesh && 
				// Guard since querying tri counts while compiling would stall (but we typically won't be compiling here, as we only clear the preview mesh after compiling is finished)
				!StaticMesh->IsCompiling())
			{
				TriangleCount += FMath::Max<int64>(StaticMesh->GetNumNaniteTriangles(), StaticMesh->GetNumTriangles(0));
			}
		}
	}

	// Keep compiling meshes reachable until their builds end, to avoid the GC hanging the editor while waiting for compile to finish.
	TArray<TObjectPtr<UStaticMesh>> SectionStaticMeshes = InGarbagePreviewSection->GetMeshes();
	SectionStaticMeshes.Add(InGarbagePreviewSection->GetFarFieldMesh());
	for (UStaticMesh* StaticMesh : SectionStaticMeshes)
	{
		if (StaticMesh && StaticMesh->IsCompiling())
		{
			CompilingGarbageStaticMeshes.Add(StaticMesh);
		}
	}

	// Collect on the next tick, once the section is destroyed
	GarbagePreviewSectionTriangleCount += TriangleCount;
	bCollectGarbageOnNextTick |= GarbagePreviewSectionTriangleCount > CVarGCTriangleThreshold.GetValueOnGameThread();
}

void UMeshPartitionEditorSubsystem::OnPostGC()
{
	// A collection can't free sections whose meshes are held. Keep the count and trigger until they are released.
	if (CompilingGarbageStaticMeshes.IsEmpty())
	{
		GarbagePreviewSectionTriangleCount = 0;
		bCollectGarbageOnNextTick = false;
	}
}

void UMeshPartitionEditorSubsystem::OnPostWorldCleanup(UWorld* InWorld, bool bInSessionEnded, bool bInCleanupResources)
{
	// Held meshes keep their sections' world reachable. Release them before the world is collected.
	CompilingGarbageStaticMeshes.RemoveAllSwap([InWorld](const TObjectPtr<UStaticMesh>& StaticMesh)
	{
		return (StaticMesh == nullptr) || StaticMesh->IsIn(InWorld);
	});
}

void UMeshPartitionEditorSubsystem::OnPreviewShaderPlatformChanged(EShaderPlatform /*InNewShaderPlatform*/)
{
	if (!CVarRebuildOnPreviewPlatformChange.GetValueOnGameThread())
	{
		return;
	}

	// The editor recreates the resource of every texture on this change, and the channel weights of a preview section only exist
	// in that resource. Builds made before the change have lost them, so none of them may be served from the cache again.
	const double FreedMemoryMB = MeshBuilder.GetCacheTotalMemoryUsageMB();
	MeshBuilder.ClearCache();

	int32 NumMeshPartitions = 0;
	for (UMeshPartitionEditorComponent* EditorComponent : TObjectRange<UMeshPartitionEditorComponent>())
	{
		// Not every preview platform change re-registers the components, which is what otherwise queues a rebuild.
		// The new builds also replace the ones still in flight, which may already have rendered their channel texture.
		if (EditorComponent->IsRegistered())
		{
			EditorComponent->ForceRebuildAllSections(EChangeType::TransientChange);
			++NumMeshPartitions;
		}
	}

	UE_LOGF(LogMegaMeshEditor, Log, "Preview platform changed: freed %.3lf MB from the mesh builder cache, rebuilding %d Mesh Partition(s)",
		FreedMemoryMB, NumMeshPartitions);
}

void UMeshPartitionEditorSubsystem::OnPrepareEditorGameWorldForPIE(UWorldPartition* WorldPartition)
{
	UWorld* World = WorldPartition->GetWorld();
	UE_LOGF(LogMegaMeshEditor, Verbose, "OnPrepareEditorGameWorldForPIE (World: %p %ls, PIE: %d, ExistingPIE: %p)", World, *World->GetPathName(), World->IsPlayInEditor(), PIEWorldUpdater ? PIEWorldUpdater->GetPlaceholderWorld() : nullptr);

	// Check if we have any Mesh Partitions
	if (CountMeshPartitions(World) > 0)
	{
		// create a new PIE session info -- but first check if we already have one
		// NOTE: since the separate builder world is also a PIE world, we will get calls here when world partition initializes streaming in it.  We avoid doing anything in that case because there should already be a PIE World Updater present for the PIE world.
		if (!PIEWorldUpdater.IsValid())
		{
			// Check and warn if there are any in-memory changes to Mesh Partition components, as these will not show up in PIE.
			// This must happen before constructing the WorldUpdater, because unsaved MeshPartitions won't have
			// serialized descriptors and will be skipped during the update. Give the user a chance to cancel first.
			// TODO [chris.tchou] : (until we build the code to copy changes to the separate builder world)
			{
				int32 PotentiallyDirtyModifiersCount = 0;
				int32 PotentiallyDirtyClustersCount = 0;
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					AActor* Actor = *It;
					if (!Actor->GetPackage()->IsDirty())
					{
						continue;
					}

					TInlineComponentArray<MeshPartition::UModifierComponent*> Modifiers(Actor, false);
					PotentiallyDirtyModifiersCount += Modifiers.Num();

					// A cluster hands its members their priority layer from its saved descriptor, so an unsaved cluster
					// builds with the old layer even when every member is saved.
					if (Actor->IsA<MeshPartition::AMeshPartitionCluster>())
					{
						PotentiallyDirtyClustersCount++;
					}
				}
				if (PotentiallyDirtyModifiersCount > 0 || PotentiallyDirtyClustersCount > 0)
				{
					UE_LOGF(LogMegaMeshEditor, Warning, "Your editor world contains %d dirty Mesh Partition modifiers and %d dirty clusters.  Any changes will not be reflected in PIE until you save them.",
						PotentiallyDirtyModifiersCount, PotentiallyDirtyClustersCount);

					FText WarningMessage;
					if (PotentiallyDirtyModifiersCount > 0 && PotentiallyDirtyClustersCount > 0)
					{
						WarningMessage = FText::Format(
							NSLOCTEXT("MeshPartitionEditor", "DirtyModifiersAndClusters_Message", "Your editor world contains {0} unsaved Mesh Partition {0}|plural(one=modifier,other=modifiers) and {1} unsaved {1}|plural(one=cluster,other=clusters). Any changes will not be reflected in PIE until you save them."),
							PotentiallyDirtyModifiersCount, PotentiallyDirtyClustersCount);
					}
					else if (PotentiallyDirtyClustersCount > 0)
					{
						WarningMessage = FText::Format(
							NSLOCTEXT("MeshPartitionEditor", "DirtyClusters_Message", "Your editor world contains {0} unsaved Mesh Partition {0}|plural(one=cluster,other=clusters). Their members will build with the last saved priority layer until you save them."),
							PotentiallyDirtyClustersCount);
					}
					else
					{
						WarningMessage = FText::Format(
							NSLOCTEXT("MeshPartitionEditor", "DirtyModifiers_Message", "Your editor world contains {0} unsaved Mesh Partition {0}|plural(one=modifier,other=modifiers). Any changes will not be reflected in PIE until you save them."),
							PotentiallyDirtyModifiersCount);
					}
					
					if (FApp::IsUnattended() || IsRunningCommandlet() || UE::IsRunningUnattendedScript())
					{
						UE_LOGF(LogMegaMeshEditor, Warning, "Running unattended - proceeding without prompting (dialog suppressed): %ls", *WarningMessage.ToString());
					}
					else
					{
						const FText WarningTitle = NSLOCTEXT("MeshPartitionEditor", "DirtyModifiers_Title", "Unsaved Mesh Partition Changes");

						FSuppressableWarningDialog::FSetupInfo SetupInfo(WarningMessage, WarningTitle, TEXT("MeshPartition_DirtyModifiersOrClustersPIEWarning"));
						SetupInfo.ConfirmText = NSLOCTEXT("MeshPartitionEditor", "DirtyModifiers_OK", "OK");
						SetupInfo.CancelText = NSLOCTEXT("MeshPartitionEditor", "DirtyModifiers_Cancel", "Cancel");
						SetupInfo.bDefaultToSuppressInTheFuture = false;

						FSuppressableWarningDialog DirtyModifiersWarning(SetupInfo);
						if (DirtyModifiersWarning.ShowModal() == FSuppressableWarningDialog::Cancel)
						{
							bCancelPIE = true;
							return;
						}
					}
				}
			}

			SeparateWorldBuilder.ClearRequests();
			PIEPathFixer.Reset();
			PIEWorldUpdater = MakeShared<FMeshPartitionWorldUpdater>(World, FMeshPartitionWorldUpdater::EUpdateMode::ForPIE);
			PIEOriginalEditorWorldPath = FSoftObjectPath(World);

			if (!bCancelPIE)
			{
				// create placeholders INTO EDITOR WORLD, so they get duplicated into PIE world(s)
				const bool bCreatePlaceholders = CVarMeshPartitionPIECreateMissing.GetValueOnGameThread();
				if (bCreatePlaceholders)
				{
					FMeshPartitionWorldUpdater* PIEUpdater = PIEWorldUpdater.Get();
					int32 CreatedCount = PIEUpdater->CreatePlaceholderActors(World);
					UE_LOGF(LogMegaMeshEditor, Verbose, "OnPrepareEditorGameWorldForPIE -- Created %d placeholders", CreatedCount);
				}
			}
		}
	}
}

void UMeshPartitionEditorSubsystem::OnShutdownEditorGameWorldForPIE(UWorldPartition* WorldPartition)
{
	UWorld* World = WorldPartition->GetWorld();
	UE_LOGF(LogMegaMeshEditor, Verbose, "OnShutdownEditorGameWorldForPIE (World: %p %ls, PIE: %d, ExistingPIE: %p)", World, *World->GetPathName(), World->IsPlayInEditor(), PIEWorldUpdater ? PIEWorldUpdater->GetPlaceholderWorld() : nullptr);
	if (PIEWorldUpdater.IsValid())
	{
		int32 RemovedCount = PIEWorldUpdater->RemovePlaceholderActors();
		UE_LOGF(LogMegaMeshEditor, Verbose, "OnShutdownEditorGameWorldForPIE -- Removed %d placeholders", RemovedCount);
	}

	// this should be cleared already by EndPIE/ShutdownPIE/CancelPIE, but just in case
	bCancelPIE = false;

	// NOTE: we don't clear the PIE world updater here because this is called after the first PIE world is exited,
	// however, PIE may re-enter that world later within the same PIE session, so we keep the updater until PIE ends
}

void UMeshPartitionEditorSubsystem::OnStartPIE(const bool bIsSimulating)
{
	UWorld* EditorWorld = GEditor->GetEditorSubsystem<UUnrealEditorSubsystem>()->GetEditorWorld();
	UE_LOGF(LogMegaMeshEditor, Verbose, "OnStartPIE  (%p %ls, PIE: %d)", EditorWorld, *EditorWorld->GetName(), EditorWorld->IsPlayInEditor());

	bCancelPIE = false;

	SeparateWorldBuilder.ClearRequests();
	PIEPathFixer.Reset();

	// Check if we have any Mesh Partitions
	if (CountMeshPartitions(EditorWorld) > 0)
	{
		// Double check that we have a world partition, and that it has a Mesh Partition RuntimeCellTransformer installed
		if (UWorldPartition* WorldPartition = EditorWorld->GetWorldPartition())
		{
			// if we don't have the required cell transformer, add it
			if (!WorldPartition->HasRuntimeCellTransformerOfType(MeshPartition::URuntimeCellTransformer::StaticClass()))
			{
				WorldPartition->AddRuntimeCellTransformerOfType(TSubclassOf<UWorldPartitionRuntimeCellTransformer>(MeshPartition::URuntimeCellTransformer::StaticClass()));
			}
		}
		else
		{
			UE_LOGF(LogMegaMeshEditor, Error, "MegaMesh requires a world-partitioned level, please convert this level to world-partition if you wish to use MegaMesh at runtime");

			const static FText MessageTitle = FText::FromString("Mesh Partition requires World Partition!");
			FString MessageString = FString::Printf(TEXT("World Partition is not enabled for the level, and Mesh Partition will not work at runtime in this level. Conversion to World Partition is available via \"Tools > Convert Level...\"."));
			FText MessageText = FText::FromString(MessageString);
			EAppReturnType::Type Result = FMessageDialog::Open(EAppMsgCategory::Warning, EAppMsgType::OkCancel, EAppReturnType::Ok, MessageText, MessageTitle);

			if (Result == EAppReturnType::Cancel)
			{
				bCancelPIE = true;
				return;
			}
		}
	}
}

TValueOrError<bool, FText> UMeshPartitionEditorSubsystem::IsPIEAuthorizedInternal(bool bIsSimulateInEditor) const
{
	if (bCancelPIE)
	{
		return MakeError(NSLOCTEXT("MeshPartitionEditor", "PIECancelled", "Cancelled due to unsaved Mesh Partition changes."));
	}
	return MakeValue(true);
}

void UMeshPartitionEditorSubsystem::EndPIE(const bool bIsSimulating)
{
	bCancelPIE = false;
	if (PIEWorldUpdater.IsValid())
	{
		int32 RemovedCount = PIEWorldUpdater->RemovePlaceholderActors();
		UE_LOGF(LogMegaMeshEditor, Verbose, "EndPIE -- Removed %d placeholders", RemovedCount);
		SeparateWorldBuilder.ClearRequests();
		PIEWorldUpdater.Reset();
		PIEPathFixer.Reset();
	}
}

void UMeshPartitionEditorSubsystem::ShutdownPIE(const bool bIsSimulating)
{
	// cleanup _should_ be done in EndPIE, but just in case, let's also clean up here
	bCancelPIE = false;
	if (!ensure(!PIEWorldUpdater.IsValid()))
	{
		int32 RemovedCount = PIEWorldUpdater->RemovePlaceholderActors();
		UE_LOGF(LogMegaMeshEditor, Warning, "ShutdownPIE -- Removed %d placeholders that were not cleaned up properly", RemovedCount);
		SeparateWorldBuilder.ClearRequests();
		PIEWorldUpdater.Reset();
		PIEPathFixer.Reset();
	}
}

void UMeshPartitionEditorSubsystem::CancelPIE()
{
	// cleanup _should_ be done in EndPIE, but just in case, let's also clean up here
	bCancelPIE = false;
	if (!ensure(!PIEWorldUpdater.IsValid()))
	{
		int32 RemovedCount = PIEWorldUpdater->RemovePlaceholderActors();
		UE_LOGF(LogMegaMeshEditor, Warning, "CancelPIE -- Removed %d placeholders that were not cleaned up properly", RemovedCount);
		SeparateWorldBuilder.ClearRequests();
		PIEWorldUpdater.Reset();
		PIEPathFixer.Reset();
	}
}

TSharedPtr<FMeshPartitionWorldUpdater> UMeshPartitionEditorSubsystem::GetPIEWorldUpdaterForWorld(UWorld* World)
{
	// WorldPath may be a PIE path -- we need to fix it to get the NonPIE package name
	FSoftObjectPath WorldPath(World);
	PIEPathFixer.FixInPlace(WorldPath);
	if (WorldPath == PIEOriginalEditorWorldPath)
	{
		return PIEWorldUpdater;
	}
	else
	{
		UE_LOGF(LogMegaMeshEditor, Warning, "Failed to get PIE World Updater for PIE World '%ls' when world updater was built for World '%ls'",
			*WorldPath.ToString(), *PIEOriginalEditorWorldPath.ToString())
		return nullptr;
	}
}

} // namespace UE::MeshPartition