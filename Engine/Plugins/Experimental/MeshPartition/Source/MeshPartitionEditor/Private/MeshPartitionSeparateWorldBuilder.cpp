// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionSeparateWorldBuilder.h"

#include "MeshPartition.h"
#include "MeshPartitionChannelCollection.h"
#include "MeshPartitionCompiledSection.h"
#include "MeshPartitionCompiledSectionBuildPipeline.h"
#include "MeshPartitionDescriptorCache.h"
#include "MeshPartitionEditorComponent.h"
#include "MeshPartitionEditorModule.h"
#include "MeshPartitionEditorSubsystem.h"
#include "MeshPartitionMeshBuilder.h"
#include "MeshPartitionCluster.h"
#include "MeshPartitionModifierComponent.h"
#include "MeshPartitionModifierComponentDesc.h"
#include "EditorWorldUtils.h"
#include "EngineUtils.h"
#include "MaterialCache/MaterialCache.h"
#include "UObject/Package.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "WorldPartition/WorldPartitionHandle.h"
#include "WorldPartition/WorldPartitionLevelHelper.h"
#include "WorldPartition/WorldPartitionSubsystem.h"
#include "Misc/PackagePath.h"
#include "Editor/EditorEngine.h"
#include "WorldPartition/DataLayer/WorldDataLayers.h"
#include "WorldPartition/ContentBundle/ContentBundlePaths.h"
#include "UObject/UObjectGlobalsInternal.h"
#include "LevelInstance/LevelInstanceActor.h"
#include "LevelInstance/LevelInstanceSubsystem.h"
#include "Engine/LevelStreaming.h"
#include "WorldPartition/ActorDescContainerInstance.h"
#include "WorldPartition/WorldPartitionRuntimeCell.h"
#include "WorldPartition/WorldPartitionLevelStreamingDynamic.h"

extern UNREALED_API UEditorEngine* GEditor;

static TAutoConsoleVariable<bool> CVarFillModifiersToProcess(
	TEXT("MeshPartition.SeparateWorldBuilder.FillModifiersToProcess"),
	true,
	TEXT("When false, skips filling ModifiersToProcess during PIE build (debug only)."));

namespace UE::MeshPartition
{

// Resolver that remaps modifier paths from the editor world package to the transient
// BuilderPackage so that ResolveModifierPtrs finds the instanced actors loaded there.
class FBuilderPackageModifierResolver : public MeshPartition::IModifierResolver
{
public:
	FBuilderPackageModifierResolver(FName InOriginalPackageName, FName InBuilderPackageName)
		: OriginalPackageName(InOriginalPackageName)
		, BuilderPackageName(InBuilderPackageName)
	{}

	virtual MeshPartition::UModifierComponent* ResolveModifier(const MeshPartition::FModifierDesc& ModifierDesc) override
	{
		FSoftObjectPath RemappedPath = ModifierDesc.ModifierPath;
		FName OldPackageName = RemappedPath.GetAssetPath().GetPackageName();
		if (OldPackageName == OriginalPackageName)
		{
			RemappedPath.RemapPackage(OldPackageName, BuilderPackageName);
		}
		UObject* Resolved = RemappedPath.ResolveObject();
		return Cast<MeshPartition::UModifierComponent>(Resolved);
	}

private:
	FName OriginalPackageName;
	FName BuilderPackageName;
};

namespace MeshPartitionSeparateWorldBuilderLocals
{

static void ReleaseFinalizeBlocker(const TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>& InHeldLevelStreaming)
{
	if (UWorldPartitionLevelStreamingDynamic* HeldLevelStreaming = InHeldLevelStreaming.Get())
	{
		HeldLevelStreaming->RemoveFinalizeBlocker();
	}
}

// Walks every level-instance child container under InEditorWorldPartition and appends an FWorldPartitionRuntimeCellObjectMapping
// for each non-ALevelInstance actor desc. Clusters are mapped in alongside their members, which take their layer and order from
// the cluster once both are loaded into the same level. Clusters in the main container are left to the caller to locate.
static void GatherLevelInstanceActorMappings(
	UWorldPartition*                                 InEditorWorldPartition,
	FName                                            InOriginalPackageName,
	TArray<FWorldPartitionRuntimeCellObjectMapping>& InOutActorPackagesToLoad,
	TSet<FSoftObjectPath>&                           InOutClusterPathsToLoad)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::SeparateWorldBuilder::GatherLevelInstanceActorMappings);

	if (InEditorWorldPartition == nullptr)
	{
		return;
	}

	UActorDescContainerInstance* RootContainer = InEditorWorldPartition->GetActorDescContainerInstance();
	if (RootContainer == nullptr)
	{
		return;
	}

	TSet<FSoftObjectPath> GatheredClusterPaths;

	TFunction<void(UActorDescContainerInstance*)> VisitContainer = [&](UActorDescContainerInstance* Container)
	{
		TSet<FGuid> ChildContainerActorGuids;
		for (const TPair<FGuid, TObjectPtr<UActorDescContainerInstance>>& Child : Container->GetChildContainerInstances())
		{
			ChildContainerActorGuids.Add(Child.Key);
			if (UActorDescContainerInstance* ChildContainer = Child.Value.Get())
			{
				VisitContainer(ChildContainer);
			}
		}

		// Skip the root — its actors are the parent world's own actors; the caller handles those
		// directly through AddActorToLoad.
		if (Container == RootContainer)
		{
			return;
		}

		const FActorContainerID& ContainerID = Container->GetContainerID();
		const FTransform ContainerTransform = Container->GetTransform();
		const FName ContainerPackage = Container->GetContainerPackage();

		for (UActorDescContainerInstance::TIterator<> It(Container); It; ++It)
		{
			FWorldPartitionActorDescInstance* DescInstance = *It;
			if (DescInstance == nullptr)
			{
				continue;
			}

			if (ChildContainerActorGuids.Contains(DescInstance->GetGuid()))
			{
				continue;
			}

			// Skip nested level instances. We don't need to handle them here as they will be
			// included in their parent's container map.
			UClass* NativeClass = DescInstance->GetActorNativeClass();
			if (NativeClass && NativeClass->IsChildOf(ALevelInstance::StaticClass()))
			{
				continue;
			}
			
			const bool bIsCluster = NativeClass && NativeClass->IsChildOf(MeshPartition::AMeshPartitionCluster::StaticClass());
			if (bIsCluster)
			{
				GatheredClusterPaths.Add(DescInstance->GetActorSoftPath());
			}

			// Only modifier clusters and actors with modifier components matter here
			bool bIsRelevantToMeshPartition = bIsCluster;

			if (!bIsCluster)
			{
				const FWorldPartitionActorDesc* ActorDesc = DescInstance->GetActorDesc();
				for (const TUniquePtr<FWorldPartitionComponentDesc>& ComponentDesc : ActorDesc->GetComponentDescs())
				{
					if (!ensure(ComponentDesc.IsValid()))
					{
						continue;
					}

					UClass* ComponentDescClass = ComponentDesc->GetComponentNativeClass();
					if (ComponentDescClass->IsChildOf<MeshPartition::UModifierComponent>())
					{
						bIsRelevantToMeshPartition = true;

						// The caller never sees modifiers inside level instances, so name their clusters here for it to load too.
						const MeshPartition::FWorldPartitionModifierComponentDesc* ModifierComponentDesc = static_cast<const MeshPartition::FWorldPartitionModifierComponentDesc*>(ComponentDesc.Get());
						if (!ModifierComponentDesc->ClusterPath.IsNull())
						{
							InOutClusterPathsToLoad.Add(ModifierComponentDesc->ClusterPath);
						}
					}
				}
			}
			
			if (!bIsRelevantToMeshPartition)
			{
				continue;
			}

			FWorldPartitionRuntimeCellObjectMapping Mapping(
				DescInstance->GetActorPackage(),
				FName(DescInstance->GetActorSoftPath().ToString()),
				DescInstance->GetBaseClass(),
				DescInstance->GetNativeClass(),
				ContainerID,
				ContainerTransform,
				FTransform::Identity,
				ContainerPackage,
				InOriginalPackageName,
				ContainerID.GetActorGuid(DescInstance->GetGuid()),
				false);

			TArray<FWorldPartitionRuntimeCellPropertyOverride> PropertyOverrides;
			Container->GetPropertyOverridesForActor(ContainerID, DescInstance->GetGuid(), PropertyOverrides);
			if (PropertyOverrides.Num())
			{
				Mapping.PropertyOverrides = MoveTemp(PropertyOverrides);
			}

			InOutActorPackagesToLoad.Add(MoveTemp(Mapping));
		}
	};

	VisitContainer(RootContainer);

	// Clusters found here are already mapped in above, so drop them from what the caller still has to locate itself.
	InOutClusterPathsToLoad = InOutClusterPathsToLoad.Difference(GatheredClusterPaths);
}

// Modifier actors of a batch of sections being loaded into a builder world. The async load points into it until it completes.
struct FModifierLoad
{
	TArray<FWorldPartitionRuntimeCellObjectMapping> ActorPackagesToLoad;
	FWorldPartitionLevelHelper::FPackageReferencer PackageReferencer;
	TArray<int32> AsyncLoadIDs;
	bool bLoaded = false; // set by the load's completion callback

	TSharedPtr<FBuilderPackageModifierResolver> ModifierResolver;

	FGuid MeshPartitionActorGuid;

	TSet<FGuid> SeenOwnerGuids;
};

// Starts loading the mesh partition actor and the owners of the modifiers of InModifierGroups into the builder world.
static bool StartLoadingModifiers(
	const TSharedRef<FModifierLoad>& InLoad,
	TConstArrayView<const MeshPartition::FModifierGroup*> InModifierGroups,
	const FSoftObjectPath& InMeshPartitionPath,
	UPackage* InBuilderPackage,
	UWorld* InBuilderWorld)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FSeparateWorldBuilder::StartLoadingModifiers);

	UWorld* EditorWorld = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	check(EditorWorld);

	const FName OriginalPackageName = EditorWorld->GetPackage()->GetFName();
	const FName BuilderPackageName = InBuilderPackage->GetFName();
	InLoad->ModifierResolver = MakeShared<FBuilderPackageModifierResolver>(OriginalPackageName, BuilderPackageName);

	UWorldPartition* WorldPartition = EditorWorld->GetWorldPartition();
	if (!WorldPartition)
	{
		return false;
	}
	

	// Gather actor packages for each unique modifier owner from the editor world's WorldPartition.
	TArray<FWorldPartitionRuntimeCellObjectMapping>& ActorPackagesToLoad = InLoad->ActorPackagesToLoad;

	auto AddActorDescToLoad = [&OriginalPackageName, &ActorPackagesToLoad](const FWorldPartitionActorDescInstance* ActorDescInstance)
	{
		check(ActorDescInstance);

		const UActorDescContainerInstance* Container = ActorDescInstance->GetContainerInstance();
		if (!Container)
		{
			UE_LOGF(LogMegaMeshEditor, Warning, "No actor descriptor container found for actor: %ls", *ActorDescInstance->GetActorSoftPath().ToString());
			return;
		}
		const FActorContainerID& ContainerID = Container->GetContainerID();

		FWorldPartitionRuntimeCellObjectMapping Mapping = FWorldPartitionRuntimeCellObjectMapping(
			ActorDescInstance->GetActorPackage(),
			FName(ActorDescInstance->GetActorSoftPath().ToString()),
			ActorDescInstance->GetBaseClass(),
			ActorDescInstance->GetNativeClass(),
			ContainerID,
			Container->GetTransform(),
			FTransform::Identity,
			Container->GetPackage()->GetFName(),
			OriginalPackageName,
			ContainerID.GetActorGuid(ActorDescInstance->GetGuid()),
			false
		);

		// Note: We do not need to set up any property overrides on the FWPRuntimeCellObjectMapping for actors not inside of level instances.

		ActorPackagesToLoad.Add(MoveTemp(Mapping));
	};

	// Modifier owners are actors in this same world, so resolving them by actor GUID is unambiguous.
	auto AddActorToLoad = [WorldPartition, &AddActorDescToLoad](const FGuid& ActorGuid)
	{
		const FWorldPartitionActorDescInstance* ActorDescInstance = WorldPartition->GetActorDescInstance(ActorGuid);
		if (ActorDescInstance == nullptr)
		{
			UE_LOGF(LogMegaMeshEditor, Warning, "No actor descriptor found for modifier owner guid: %ls", *ActorGuid.ToString());
			return;
		}

		AddActorDescToLoad(ActorDescInstance);
	};

	// The mesh partition actor is resolved by PATH, not by the GUID recorded on the compiled section: the path is fixed up when a
	// map is duplicated / saved-as while the recorded GUID goes stale, so a GUID lookup would fail for every section in a copied map.
	// (Note that UActorDescContainer::GetActorDescByPath matches on the actor's object name, which duplication preserves.)
	const FWorldPartitionActorDescInstance* MeshPartitionDescInstance = WorldPartition->GetActorDescInstanceByPath(InMeshPartitionPath);
	if (MeshPartitionDescInstance == nullptr)
	{
		// nothing can be built without the mesh partition actor, so bail out rather than proceeding with a partial load
		UE_LOGF(LogMegaMeshEditor, Warning, "No actor descriptor found for mesh partition '%ls' in world '%ls'", *InMeshPartitionPath.ToString(), *OriginalPackageName.ToString());
		return false;
	}

	// the actor GUID of the mesh partition in THIS world (the one recorded on the compiled section may be stale)
	InLoad->MeshPartitionActorGuid = MeshPartitionDescInstance->GetGuid();

	AddActorDescToLoad(MeshPartitionDescInstance);

	// seeded with the mesh partition actor, which we just added, and which may itself own modifiers
	TSet<FGuid>& SeenOwnerGuids = InLoad->SeenOwnerGuids;
	SeenOwnerGuids.Add(InLoad->MeshPartitionActorGuid);

	// Separate from SeenOwnerGuids: an actor can be both a modifier owner and some member's cluster.
	TSet<FGuid> QueuedActorGuids;
	QueuedActorGuids.Add(InLoad->MeshPartitionActorGuid);

	TSet<FSoftObjectPath> ClusterPathsToLoad;

	for (const MeshPartition::FModifierGroup* ModifierGroup : InModifierGroups)
	{
		for (const MeshPartition::FModifierDesc& ModifierDesc : ModifierGroup->AllModifierDescs())
		{
			if (!ModifierDesc.ClusterPath.IsNull())
			{
				ClusterPathsToLoad.Add(ModifierDesc.ClusterPath);
			}

			SeenOwnerGuids.Add(ModifierDesc.OwnerGuid);

			bool bAlreadyQueued = false;
			QueuedActorGuids.Add(ModifierDesc.OwnerGuid, &bAlreadyQueued);
			if (!bAlreadyQueued)
			{
				AddActorToLoad(ModifierDesc.OwnerGuid);
			}
		}
	}

	// Remap the package and into the BuilderPackage so they are instanced and loaded actors resolve under our transient world.
	FLinkerInstancingContext InstancingContext;
	InstancingContext.SetSoftObjectPathRemappingEnabled(false);
	InstancingContext.AddPackageMapping(OriginalPackageName, BuilderPackageName);

	GatherLevelInstanceActorMappings(WorldPartition, OriginalPackageName, ActorPackagesToLoad, ClusterPathsToLoad);

	for (const FSoftObjectPath& ClusterPath : ClusterPathsToLoad)
	{
		const FWorldPartitionActorDescInstance* ClusterDescInstance = WorldPartition->GetActorDescInstanceByPath(ClusterPath);
		if (ClusterDescInstance == nullptr) // common for cluster paths to not have a desc, e.g. if the cluster was deleted
		{
			continue;
		}

		bool bAlreadyQueued = false;
		QueuedActorGuids.Add(ClusterDescInstance->GetGuid(), &bAlreadyQueued);
		if (!bAlreadyQueued)
		{
			AddActorDescToLoad(ClusterDescInstance);
		}
	}

	for (const FWorldPartitionRuntimeCellObjectMapping& Mapping : ActorPackagesToLoad)
	{
		if (ContentBundlePaths::IsAContentBundlePath(Mapping.ContainerPackage.ToString()) ||
			FExternalDataLayerHelper::IsExternalDataLayerPath(Mapping.ContainerPackage.ToString()))
		{
			check(Mapping.ContainerPackage != Mapping.WorldPackage);
			if (InstancingContext.RemapPackage(Mapping.ContainerPackage) == Mapping.ContainerPackage)
			{
				InstancingContext.AddPackageMapping(Mapping.ContainerPackage, BuilderPackageName);
			}
		}
	}

	// Load actors with DestLevel=nullptr so the helper leaves each actor in its instanced external package.
	// Without this, the actors would load into the main world package and end up getting trashed on subsequent loads.
	// This mirrors what happens during streaming generation.
	FWorldPartitionLevelHelper::LoadActors(
		FWorldPartitionLevelHelper::FLoadActorsParams()
			.SetOuterWorld(InBuilderWorld)
			.SetDestLevel(nullptr)
			.SetActorPackages(ActorPackagesToLoad)
			.SetPackageReferencer(&InLoad->PackageReferencer)
			.SetLoadAsync(true, &InLoad->AsyncLoadIDs)
			.SetCompletionCallback([InLoad](bool) { InLoad->bLoaded = true; })
			.SetInstancingContext(MoveTemp(InstancingContext)));

	return true;
}

// Blocks until the load started by StartLoadingModifiers has completed, i.e. until its completion callback has set bLoaded.
// Only used when cancelling builds (ClearRequests).
static bool WaitForModifiersLoaded(FModifierLoad& InOutLoad)
{
	// If the modifiers were not yet fully loaded, flush their async loading now:
	if (!InOutLoad.bLoaded)
	{
		FlushAsyncLoading(InOutLoad.AsyncLoadIDs);
	}
	// The first flush may fail, because loading modifiers may trigger additioanl async load requests which we do not
	// get a chance to capture loading ids for (specifically in some niche cases with level instances). In such a scenario,
	// we run a global flush as a backup which is less performant so we don't do this initially.
	if (!InOutLoad.bLoaded)
	{
		FlushAsyncLoading();
	}

	return InOutLoad.bLoaded;
}

// Once its actors are loaded, moves them into the builder world's level and initializes their modifiers.
// Outputs the modifiers that came in from level instances, for ResolveModifiers to add to the relevant sections' groups.
static bool InitializeModifiers(const FModifierLoad& InLoad, UWorld* InBuilderWorld, TArray<MeshPartition::UModifierComponent*>& OutLevelInstanceModifiers)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FSeparateWorldBuilder::InitializeModifiers);
	check(InLoad.bLoaded);

	const FGuid MeshPartitionActorGuid = InLoad.MeshPartitionActorGuid;

	// Migrate loaded actors from their instanced external packages into the builder world's persistent level.
	// Collapses the external packages and trashes them when empty.
	TArray<UPackage*> ModifiedPackages;
	FWorldPartitionLevelHelper::MoveExternalActorsToLevel(InLoad.ActorPackagesToLoad, InBuilderWorld->PersistentLevel, ModifiedPackages);

	// UpdateWorldComponents allows component registration which is required to initialize modifier components to a valid state (eg. ComponentToWorld transform).
	InBuilderWorld->UpdateWorldComponents(false, true);

	AMeshPartition* BuilderMeshPartition = nullptr;
	for (AMeshPartition* MeshPartition : TActorRange<AMeshPartition>(InBuilderWorld))
	{
		if (MeshPartition->GetActorGuid() == MeshPartitionActorGuid)
		{
			BuilderMeshPartition = MeshPartition;
			break;
		}
	}
	
	if (!ensure(BuilderMeshPartition && InBuilderWorld->PersistentLevel))
	{
		return false;
	}

	// Discover modifiers that came in from level-instance actors.
	// Those actors are now in BuilderWorld->PersistentLevel because GatherLevelInstanceActorMappings added them to
	// ActorPackagesToLoad above. Collect them here: ResolveModifiers adds the relevant ones to each section's group.
	{
		for (AActor* Actor : InBuilderWorld->PersistentLevel->Actors)
		{
			if (Actor == nullptr)
			{
				continue;
			}
			
			TInlineComponentArray<MeshPartition::UModifierComponent*> ActorModifiers(Actor);
			for (MeshPartition::UModifierComponent* Modifier : ActorModifiers)
			{
				// All modifiers must point to the same affected mesh partition, otherwise they would not have been loaded.
				// Since their affected mesh partition pointer is currently assigned to the mesh partition in the PIE world,
				// (or null in the case of modifiers in level instances), reassign it here so we are in a consistent world state.
				Modifier->SetAffectedMeshPartition(BuilderMeshPartition);

				// Skip actors whose modifiers are already in the groups, leaving the ones that came in alongside them from level instances.
				if (!InLoad.SeenOwnerGuids.Contains(Actor->GetActorGuid()))
				{
					OutLevelInstanceModifiers.Add(Modifier);
				}
			}
		}
	}

	CastChecked<UMeshPartitionEditorComponent>(BuilderMeshPartition->GetMeshPartitionComponent())->UpdateModifierList();

	return true;
}

// Adds the level-instance modifiers relevant to a section to its group, then resolves the group against the builder world.
static void ResolveModifiers(
	MeshPartition::FModifierGroup&                       InOutModifierGroup,
	TConstArrayView<MeshPartition::UModifierComponent*> InLevelInstanceModifiers,
	TConstArrayView<FName>                               InModifierTypePriorities,
	const TSharedPtr<FBuilderPackageModifierResolver>&   InModifierResolver)
{
	const FBox BaseBounds = InOutModifierGroup.ComputeBaseBounds();

	for (MeshPartition::UModifierComponent* Modifier : InLevelInstanceModifiers)
	{
		if (!Modifier->IntersectsAnyBounds({ BaseBounds }))
		{
			continue;
		}

		if (Modifier->IsBase())
		{
			UE_LOGF(LogMegaMeshEditor, Warning, "Modifier %ls on actor %ls is a BaseModifier and will be ignored; base modifiers are not supported inside level instances.",
				*Modifier->GetName(), *GetNameSafe(Modifier->GetOwner()));
			continue;
		}

		InOutModifierGroup.AddModifierSorted(InModifierTypePriorities, MeshPartition::FModifierDesc(*Modifier));
	}

	InOutModifierGroup.SetModifierResolver(InModifierResolver);
	InOutModifierGroup.RemoveDisabledModifiers();
	InOutModifierGroup.ProgressToState(MeshPartition::FModifierGroup::EState::ModifiersResolved);
}

} // namespace MeshPartitionSeparateWorldBuilderLocals

// ---------------------------------------------------------------------------
// FSeparateWorldBuilder
// ---------------------------------------------------------------------------

FSeparateWorldBuilder::FBuilderWorldScope::FBuilderWorldScope(const FString& InWorldPackageName)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::SeparateWorldBuilder::FBuilderWorldScope);

	check(GEditor);

	const FName PackageName = MakeUniqueObjectName(nullptr, UPackage::StaticClass(), TEXT("/Temp/MeshPartitionBuilderPackage"));

	BuilderPackage = TStrongObjectPtr<UPackage>(CreatePackage(*PackageName.ToString()));

	UWorld* EditorWorld = GEditor->GetEditorWorldContext().World();

	// Create a World + PersistentLevel inside the BuilderPackage so the actor outer
	// chain (Package.WorldName:PersistentLevel.ActorName) resolves during loading.
	UWorld::InitializationValues IVS;
	IVS.InitializeScenes(false)
		.CreateWorldPartition(true)
		.AllowAudioPlayback(false)
		.RequiresHitProxies(false)
		.CreatePhysicsScene(false)
		.CreateNavigation(false)
		.CreateAISystem(false)
		.ShouldSimulatePhysics(false)
		.EnableTraceCollision(false)
		.CreateFXSystem(false);
	
	BuilderWorld = TStrongObjectPtr<UWorld>(UWorld::CreateWorld(EWorldType::Inactive, /*bInformEngineOfWorld*/false, *InWorldPackageName, BuilderPackage.Get(), /*bAddToRoot*/false, EditorWorld->GetShaderPlatform(), &IVS, /*bInSkipInitWorld*/false));
	
	check(BuilderWorld.Get());
	BuilderWorld->SetFlags(RF_Public | RF_Transient);

	FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Inactive);
	WorldContext.SetCurrentWorld(BuilderWorld.Get());
}

FSeparateWorldBuilder::FBuilderWorldScope::~FBuilderWorldScope()
{
	if (!ensure(BuilderWorld))
	{
		return;
	}

	BuilderWorld->DestroyWorld(false /*bBroadcastWorldDestroyedEvent*/);
	GEngine->DestroyWorldContext(BuilderWorld.Get());

	TrashObject(BuilderPackage.Get());
}

// Sections pending the modifier load before we can launch their builds
struct FSeparateWorldBuilder::FPendingSectionBuild
{
	TWeakObjectPtr<MeshPartition::ACompiledSection> Section;
	TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic> HeldLevelStreaming;
	MeshPartition::FCompiledSectionBuildInfo BuildInfo;
	MeshPartition::FModifierGroup ModifierGroup;
	TWeakObjectPtr<UMeshPartitionEditorComponent> EditorComponent;
	FTransform MeshPartitionTransform;
	FBox CutBounds = FBox(ForceInit);
};

struct FSeparateWorldBuilder::FSeparateWorldBuildBatch
{
	// Declared first so the modifier world outlives the pipelines during destruction.
	TUniquePtr<FBuilderWorldScope> WorldScope;
	TSharedRef<MeshPartitionSeparateWorldBuilderLocals::FModifierLoad> ModifierLoad = MakeShared<MeshPartitionSeparateWorldBuilderLocals::FModifierLoad>();
	TArray<FPendingSectionBuild> PendingSections;

	struct FLaunchedSectionBuild
	{
		FLaunchedSectionBuild(MeshPartition::FCompiledSectionBuildPipeline::FParams&& InParams, const TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>& InHeldLevelStreaming)
			: Pipeline(MoveTemp(InParams))
			, HeldLevelStreaming(InHeldLevelStreaming)
		{}

		MeshPartition::FCompiledSectionBuildPipeline Pipeline;
		TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic> HeldLevelStreaming;
	};
	TArray<FLaunchedSectionBuild> LaunchedBuilds;
};

bool FSeparateWorldBuilder::PrepareCompiledSectionBuild(MeshPartition::ACompiledSection* InCompiledSection, const TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>& InHeldLevelStreaming, FSeparateWorldBuildBatch& InOutBatch)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::SeparateWorldBuilder::PrepareCompiledSectionBuild);

	check(InCompiledSection);

	// While a held runtime level waits to be finalized, it still belongs to the cell's own transient world: ULevel::OwningWorld is only
	// repointed at the level streaming's world by SetLoadedLevel, in FinalizeRuntimeLevel. The section's GetWorld() is thus not the PIE world
	// (which holds the parent mesh partition) yet, so take the world the level is being loaded into from its level streaming instead.
	const UWorldPartitionLevelStreamingDynamic* HeldLevelStreaming = InHeldLevelStreaming.Get();
	UWorld* CompiledSectionWorld = HeldLevelStreaming ? HeldLevelStreaming->GetWorld() : InCompiledSection->GetWorld();

	if (CompiledSectionWorld == nullptr)
	{
		// The compiled section's level may have been streamed out. The actor is still
		// reachable via weak pointer but its world is gone — skip it.
		UE_LOGF(LogMegaMeshEditor, Warning, "PrepareCompiledSectionBuild: compiled section %ls has no world — skipping (likely streamed out).", *InCompiledSection->GetActorNameOrLabel());
		return false;
	}

	MeshPartition::FCompiledSectionBuildInfo BuildInfo = InCompiledSection->GetBuildInfo();

	// Fix PIE paths early so that all downstream uses (cache keys, modifier group building, and world naming) operate on consistent editor-world paths.
	{
		MeshPartition::EditorUtils::FPIEPathFixer& PIEPathFixer = UMeshPartitionEditorSubsystem::GetPIEPathFixer();
		PIEPathFixer.FixInPlace(BuildInfo.MegaMeshPath);
		for (FSoftObjectPath& ModifierPath : BuildInfo.BaseModifierPaths)
		{
			PIEPathFixer.FixInPlace(ModifierPath);
		}
	}

	MeshPartition::FModifierDescriptorCache* DescriptorCache = UMeshPartitionEditorSubsystem::GetDescriptorCache();

	check(DescriptorCache);

	// We search by path, not by GUID: the path identifies the mesh partition this section was actually built for, even after
	// the map was duplicated (which regenerates actor GUIDs).  PIE mangling was already stripped from MegaMeshPath above.
	TSharedPtr<const MeshPartition::FCachedDescriptors> Descriptors = DescriptorCache->GetCachedDescriptorsByPath(BuildInfo.MegaMeshPath);

	if (!Descriptors.IsValid())
	{
		UE_LOGF(LogMegaMeshEditor, Warning, "Failed to build compiled section: no cached descriptors for MeshPartition '%ls'", *BuildInfo.MegaMeshPath.ToString());
		return false;
	}

	// find the mesh partition actor by GUID (NOTE: we can't find it by path, unless we use the PIE world path, otherwise it will get the mesh partition actor in the main editor world)
	FGuid MeshPartitionActorGUID = Descriptors->GetMeshPartitionGUID();
	const AMeshPartition* MeshPartitionActor = nullptr;

	for (AMeshPartition* MeshPartitionActorIt : TActorRange<AMeshPartition>(CompiledSectionWorld))
	{
		if (MeshPartitionActorIt && (MeshPartitionActorIt->GetActorGuid() == MeshPartitionActorGUID))
		{
			MeshPartitionActor = MeshPartitionActorIt;
			break;
		}
	}

	if (MeshPartitionActor == nullptr)
	{
		UE_LOGF(LogMegaMeshEditor, Warning, "Failed to build compiled section: could not find parent MeshPartition actor %ls in World %ls", *MeshPartitionActorGUID.ToString(), *CompiledSectionWorld->GetName());
		return false;
	}

	UMeshPartitionEditorComponent* MeshPartitionEditorComponent = Cast<UMeshPartitionEditorComponent>(MeshPartitionActor->GetMeshPartitionComponent());

	check(MeshPartitionEditorComponent);
	check(MeshPartitionEditorComponent->GetWorld() == CompiledSectionWorld);

	MeshPartition::FModifierGroup ModifierGroup = Descriptors->BuildModifierGroupForBaseModifierPaths(BuildInfo.BaseModifierPaths);

	if (!ensure(BuildInfo.MegaMeshPath.IsValid()))
	{
		return false;
	}

	InOutBatch.PendingSections.Add({ InCompiledSection, InHeldLevelStreaming, BuildInfo, MoveTemp(ModifierGroup), MeshPartitionEditorComponent, MeshPartitionActor->GetActorTransform(), InCompiledSection->GetPlaceholderCutBounds() });

	return true;
}

bool FSeparateWorldBuilder::LaunchCompiledSectionBuild(FPendingSectionBuild& InOutPendingSection, FSeparateWorldBuildBatch& InOutBatch, TConstArrayView<MeshPartition::UModifierComponent*> InLevelInstanceModifiers)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::SeparateWorldBuilder::LaunchCompiledSectionBuild);

	// The section may have streamed out, or been built by another request, while its modifiers were loading.
	MeshPartition::ACompiledSection* InCompiledSection = InOutPendingSection.Section.Get();
	UMeshPartitionEditorComponent* MeshPartitionEditorComponent = InOutPendingSection.EditorComponent.Get();

	if ((InCompiledSection == nullptr) || !InCompiledSection->IsPlaceholder() || (MeshPartitionEditorComponent == nullptr))
	{
		return false;
	}

	MeshPartition::FCompiledSectionBuildInfo& BuildInfo = InOutPendingSection.BuildInfo;
	MeshPartition::FModifierGroup& ModifierGroup = InOutPendingSection.ModifierGroup;

	// Get the mesh partition definition.  Note that the compiled section is in a streaming cell, and it's parent mesh partition may not be loaded
	// So instead we make sure to grab the definition from the path stored on the buildinfo
	FSoftObjectPath MeshPartitionDefinitionPath(BuildInfo.MegaMeshDefinitionPath);
	TSoftObjectPtr<UMeshPartitionDefinition> MeshPartitionDefinition(MeshPartitionDefinitionPath);
	UMeshPartitionDefinition* Definition = MeshPartitionDefinition.Get();

	if (Definition == nullptr)
	{
		Definition = UMeshPartitionDefinition::StaticClass()->GetDefaultObject<UMeshPartitionDefinition>();
	}

	const MeshPartition::FCompiledSectionBuildVariant& BuildVariant = Definition->GetCompiledSectionBuildVariantByName(BuildInfo.BuildVariantName);

	MeshPartition::FMeshBuilder* Builder = UMeshPartitionEditorSubsystem::GetMeshBuilder();

	if (Builder == nullptr)
	{
		return false;
	}

	MeshPartitionSeparateWorldBuilderLocals::ResolveModifiers(ModifierGroup, InLevelInstanceModifiers, Definition->GetModifierTypePriorities(), InOutBatch.ModifierLoad->ModifierResolver);

	FGuid GroupHash = ModifierGroup.UpdateAndComputeModifierGroupHash();
	BuildInfo.ModifiersHash = GroupHash;

	InCompiledSection->SetBuildInfo(BuildInfo);

	MeshPartition::FBuilderSettings BuilderSettings;
	{
		BuilderSettings.BuildType = MeshPartition::EBuildType::CompiledSection;
		BuilderSettings.Transform = InOutPendingSection.MeshPartitionTransform;

		// Fill out modifiers to process
		BuilderSettings.ModifiersToProcess.Empty();

		if (CVarFillModifiersToProcess.GetValueOnGameThread())
		{
			ModifierGroup.ForAllModifiers([&BuilderSettings](MeshPartition::UModifierComponent* InModifierComponent)
			{
				if (ensure(InModifierComponent != nullptr))
				{
					BuilderSettings.ModifiersToProcess.Add(InModifierComponent);
				}

				return true;
			});
		}

		BuilderSettings.SetDefinitionSettings(*Definition);
		if (InOutPendingSection.CutBounds.IsValid)
		{
			BuilderSettings.FilterBounds = { Geometry::FOrientedBox3d(FBox3d(InOutPendingSection.CutBounds)) };
		}
		BuilderSettings.FilterBoundsMode = MeshPartition::EFilterBoundsMode::InclusiveCut;
		BuilderSettings.MaxSectionComplexity = BuildVariant.MaxSectionComplexity;
		BuilderSettings.bRecomputeNormals = true;
		BuilderSettings.bRecomputeTangents = false;		// not yet supported
		BuilderSettings.bCacheResult = true;
		BuilderSettings.bBuildSpatial = false;
		BuilderSettings.bAllowDDCRead = true;			// Should builds with these settings be allowed to use the DDC cache to avoid processing.
		BuilderSettings.bAllowDDCWrite = true;			// Should builds produced with these settings be allowed to store their results in DDC.
		BuilderSettings.TexcoordGenerationOptions = FChannelCollectionUVLayoutOptions::GetFromDefinition(Definition);

		if (BuildVariant.bBuildChannelResources)
		{
			BuilderSettings.ChannelRenderSettings.Emplace(MeshPartition::FBuilderSettings::FChannelRenderSettings::GetFromDefinition(*Definition));
		}
	}

	constexpr bool bShouldEverAllowDDC = true;

	MeshPartition::FCompiledSectionBuildPipeline::FParams PipelineParams;
	PipelineParams.EditorComponent = MeshPartitionEditorComponent;
	PipelineParams.SectionToUse = InCompiledSection;
	PipelineParams.BuildInfo = BuildInfo;
	PipelineParams.ModifierGroup = MoveTemp(ModifierGroup);
	PipelineParams.bClaimChannelTextureOwnership = false;

	PipelineParams.MeshBuildTask = Builder->Build(BuilderSettings, PipelineParams.ModifierGroup, bShouldEverAllowDDC);

	InOutBatch.LaunchedBuilds.Emplace(MoveTemp(PipelineParams), InOutPendingSection.HeldLevelStreaming);

	return true;
}

void FSeparateWorldBuilder::RequestCompiledSectionBuild(MeshPartition::ACompiledSection* InCompiledSection, UWorldPartitionLevelStreamingDynamic* InLevelStreamingToHold)
{
	if (ensure(InCompiledSection->IsPlaceholder()))
	{
		check(IsInGameThread());
		if (!CompiledSectionsToBuild.Contains(InCompiledSection))
		{
			TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>& HeldLevelStreaming = CompiledSectionsToBuild.Add(InCompiledSection);

			if (InLevelStreamingToHold && InLevelStreamingToHold->AddFinalizeBlocker())
			{
				HeldLevelStreaming = InLevelStreamingToHold;
			}
		}
	}
}

void FSeparateWorldBuilder::Tick()
{
	check(IsInGameThread());
	MeshPartition::EditorUtils::FPIEPathFixer& PIEPathFixer = UMeshPartitionEditorSubsystem::GetPIEPathFixer();

	// Take the queue before processing it: releasing finalize blockers can finalize levels, which can lead to new
	// RequestCompiledSectionBuild calls. Those are picked up on the next Tick.
	TMap<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>> SectionsToBuild = MoveTemp(CompiledSectionsToBuild);
	CompiledSectionsToBuild.Reset();

	// Bucket sections by their MeshPartition asset path so sections for the same
	// MeshPartition can be built in one transient BuilderWorld.
	TMap<FSoftObjectPath, TArray<TPair<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>>>> SectionsByMeshPartition;
	int32 TotalSections = 0;

	for (TPair<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>>& SectionToBuild : SectionsToBuild)
	{
		MeshPartition::ACompiledSection* CompiledSection = SectionToBuild.Key.Get();

		if ((CompiledSection == nullptr) || !CompiledSection->IsPlaceholder())
		{
			// Filter non-placeholders here so a bucket of all-stale sections never
			// pays the BuilderWorld init+teardown cost (CollectGarbage etc.).
			MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(SectionToBuild.Value);
			continue;
		}

		FSoftObjectPath MeshPartitionPath = CompiledSection->GetBuildInfo().MegaMeshPath;

		if (!ensure(MeshPartitionPath.IsValid()))
		{
			UE_LOGF(LogMegaMeshEditor, Error, "Compiled section %ls has invalid MeshPartition path in BuildInfo — skipping build.", *CompiledSection->GetActorNameOrLabel());
			MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(SectionToBuild.Value);
			continue;
		}

		// PIE-fix during gather so sections from different PIE prefixes for the same
		// editor asset bucket together (cache reuse correct by construction, not by
		// the prose assumption that all sections in a Tick share one PIE prefix).
		PIEPathFixer.FixInPlace(MeshPartitionPath);

		SectionsByMeshPartition.FindOrAdd(MeshPartitionPath).Add(MoveTemp(SectionToBuild));
		++TotalSections;
	}

	int32 SectionIndex = 0;

	for (const TPair<FSoftObjectPath, TArray<TPair<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>>>>& Bucket : SectionsByMeshPartition)
	{
		FSeparateWorldBuildBatch& Batch = *BuildBatches.Add_GetRef(MakeShared<FSeparateWorldBuildBatch>());
		Batch.WorldScope = MakeUnique<FBuilderWorldScope>(Bucket.Key.GetAssetPath().GetAssetName().ToString());
		Batch.PendingSections.Reserve(Bucket.Value.Num());

		for (const TPair<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>>& SectionToBuild : Bucket.Value)
		{
			UE_LOGF(LogMegaMeshEditor, Verbose, "Preparing build for Placeholder Compiled Section (%d/%d) ...", SectionIndex, TotalSections);

			// Checked to be a placeholder when bucketed above
			MeshPartition::ACompiledSection* CompiledSection = SectionToBuild.Key.Get();
			if ((CompiledSection == nullptr) || !PrepareCompiledSectionBuild(CompiledSection, SectionToBuild.Value, Batch))
			{
				MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(SectionToBuild.Value);
			}

			++SectionIndex;
		}

		// Load the modifiers of all of the batch's sections into its builder world at once.
		TArray<const MeshPartition::FModifierGroup*> ModifierGroups;
		for (const FPendingSectionBuild& PendingSection : Batch.PendingSections)
		{
			ModifierGroups.Add(&PendingSection.ModifierGroup);
		}

		if (!ModifierGroups.IsEmpty() && !MeshPartitionSeparateWorldBuilderLocals::StartLoadingModifiers(Batch.ModifierLoad, ModifierGroups, Bucket.Key, Batch.WorldScope->GetBuilderPackage(), Batch.WorldScope->GetBuilderWorld()))
		{
			for (FPendingSectionBuild& PendingSection : Batch.PendingSections)
			{
				MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(PendingSection.HeldLevelStreaming);
			}
			Batch.PendingSections.Empty();
		}
	}

	// Launch the builds of the batches whose modifiers are loaded.
	for (const TSharedPtr<FSeparateWorldBuildBatch>& Batch : BuildBatches)
	{
		if (Batch->PendingSections.IsEmpty() || !Batch->ModifierLoad->bLoaded)
		{
			continue;
		}

		TArray<MeshPartition::UModifierComponent*> LevelInstanceModifiers;
		const bool bModifiersInitialized = MeshPartitionSeparateWorldBuilderLocals::InitializeModifiers(*Batch->ModifierLoad, Batch->WorldScope->GetBuilderWorld(), LevelInstanceModifiers);

		Batch->LaunchedBuilds.Reserve(Batch->PendingSections.Num());
		for (FPendingSectionBuild& PendingSection : Batch->PendingSections)
		{
			if (!bModifiersInitialized || !LaunchCompiledSectionBuild(PendingSection, *Batch, LevelInstanceModifiers))
			{
				MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(PendingSection.HeldLevelStreaming);
			}
		}
		Batch->PendingSections.Empty();
	}

	for (const TSharedPtr<FSeparateWorldBuildBatch>& Batch : BuildBatches)
	{
		for (FSeparateWorldBuildBatch::FLaunchedSectionBuild& LaunchedBuild : Batch->LaunchedBuilds)
		{
			LaunchedBuild.Pipeline.AdvanceToState(MeshPartition::FCompiledSectionBuildPipeline::EState::TransformersInFlight, MeshPartition::FCompiledSectionBuildPipeline::EAdvanceMode::Poll);
		}
	}

	// track if any batches have been completed to trigger GC after
	bool bCompletedBatches = false;

	for (int32 BatchIndex = 0; BatchIndex < BuildBatches.Num();)
	{
		FSeparateWorldBuildBatch& Batch = *BuildBatches[BatchIndex];

		bool bBatchCompleted = Batch.PendingSections.IsEmpty();
		for (FSeparateWorldBuildBatch::FLaunchedSectionBuild& LaunchedBuild : Batch.LaunchedBuilds)
		{
			bBatchCompleted &= (LaunchedBuild.Pipeline.AdvanceToState(MeshPartition::FCompiledSectionBuildPipeline::EState::Completed, MeshPartition::FCompiledSectionBuildPipeline::EAdvanceMode::Poll) == MeshPartition::FCompiledSectionBuildPipeline::EState::Completed);
		}

		if (!bBatchCompleted)
		{
			++BatchIndex;
			continue;
		}

		for (const FSeparateWorldBuildBatch::FLaunchedSectionBuild& LaunchedBuild : Batch.LaunchedBuilds)
		{
			const MeshPartition::FCompiledSectionBuildPipeline& Pipeline = LaunchedBuild.Pipeline;
			UE_CLOGF(!Pipeline.GetErrorMessage().IsEmpty(), LogMegaMeshEditor, Warning, "Placeholder Compiled Section %ls not built: %ls", *GetNameSafe(Pipeline.GetSection()), *Pipeline.GetErrorMessage());
			UE_LOGF(LogMegaMeshEditor, Verbose, "BUILT Placeholder Compiled Section %ls", *GetNameSafe(Pipeline.GetSection()));
			MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(LaunchedBuild.HeldLevelStreaming);
		}

		BuildBatches.RemoveAt(BatchIndex);
		bCompletedBatches = true;
	}

	if (bCompletedBatches && BuildBatches.IsEmpty() && GEngine)
	{
		// Note: Forces a gc the next time it would run, doesn't immediately block the GT.
		GEngine->ForceGarbageCollection();
	}
}

void FSeparateWorldBuilder::ClearRequests()
{
	// Move out first: releasing blockers can finalize levels.
	TMap<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>> SectionsToBuild = MoveTemp(CompiledSectionsToBuild);
	CompiledSectionsToBuild.Reset();
	TArray<TSharedPtr<FSeparateWorldBuildBatch>> Batches = MoveTemp(BuildBatches);
	BuildBatches.Reset();

	for (const TPair<TWeakObjectPtr<MeshPartition::ACompiledSection>, TWeakObjectPtr<UWorldPartitionLevelStreamingDynamic>>& SectionToBuild : SectionsToBuild)
	{
		MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(SectionToBuild.Value);
	}

	for (const TSharedPtr<FSeparateWorldBuildBatch>& Batch : Batches)
	{
		if (!Batch->PendingSections.IsEmpty())
		{
			ensureMsgf(MeshPartitionSeparateWorldBuilderLocals::WaitForModifiersLoaded(*Batch->ModifierLoad), TEXT("Modifier load of a cancelled compiled section build did not complete - it will finish against a destroyed builder world"));

			for (FPendingSectionBuild& PendingSection : Batch->PendingSections)
			{
				MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(PendingSection.HeldLevelStreaming);
			}
		}

		for (FSeparateWorldBuildBatch::FLaunchedSectionBuild& LaunchedBuild : Batch->LaunchedBuilds)
		{
			// Waits for the pipeline's in-flight tasks, which reference the batch's builder world.
			LaunchedBuild.Pipeline.Cancel();
			MeshPartitionSeparateWorldBuilderLocals::ReleaseFinalizeBlocker(LaunchedBuild.HeldLevelStreaming);
		}
	}
}

bool FSeparateWorldBuilder::HasPendingBuilds() const
{
	return !CompiledSectionsToBuild.IsEmpty() || !BuildBatches.IsEmpty();
}

} // namespace UE::MeshPartition