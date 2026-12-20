// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Elements/PCGGetMeshTerrainSection.h"

#include "Data/PCGMeshTerrainSectionData.h"

#include "PCGGraphExecutionStateInterface.h"
#include "PCGModule.h"
#include "PCGPin.h"
#include "Elements/PCGActorSelector.h"

#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Math/UnrealMathUtility.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/TopLevelAssetPath.h"

#include "MeshPartition.h"
#include "MeshPartitionCompiledSection.h"
#include "MeshPartitionDefinition.h"
#include "MeshPartitionStaticMeshComponent.h"

#if WITH_EDITOR
#include "PCGMeshPartitionInteropModule.h"
#include "Data/PCGMeshPartitionSelectionKey.h"
#include "Helpers/PCGDynamicTrackingHelpers.h"
#include "MeshPartitionEditorComponent.h"
#include "MeshPartitionEditorSubsystem.h"
#include "MeshPartitionPreviewSection.h"
#endif

#define LOCTEXT_NAMESPACE "PCGGetMeshTerrainSectionElement"

namespace UE::MeshPartition
{

UPCGGetMeshTerrainSectionSettings::UPCGGetMeshTerrainSectionSettings()
{
	MeshPartitionActorSelector.ActorFilter = EPCGActorFilter::AllWorldActors;
	MeshPartitionActorSelector.ActorSelection = EPCGActorSelection::ByClass;
	MeshPartitionActorSelector.ActorSelectionClass = AMeshPartition::StaticClass();
	MeshPartitionActorSelector.bSelectMultiple = true;

	// The selection is always of mesh partition actors, and all of the matching ones are used.
	MeshPartitionActorSelector.bShowActorSelectionClass = false;
	MeshPartitionActorSelector.bShowSelectMultiple = false;
	MeshPartitionActorSelector.bShowIncludeChildren = false;
	MeshPartitionActorSelector.bShowIgnoreSelfAndChildren = false;

	// Sections are tested against the generation bounds themselves, so the mesh partition actors are not filtered by bounds.
	MeshPartitionActorSelector.bShowMustOverlapSelf = false;

	// Isolated actors are never mesh partitions, so including them cannot add to the selection.
	MeshPartitionActorSelector.bShowIncludeIsolatedActors = false;
}

#if WITH_EDITOR
FText UPCGGetMeshTerrainSectionSettings::GetDefaultNodeTitle() const
{
	return LOCTEXT("NodeTitle", "Get Mesh Terrain Section");
}

FText UPCGGetMeshTerrainSectionSettings::GetNodeTooltipText() const
{
	return LOCTEXT("NodeTooltip", "Emits one Mesh Terrain Section data per mesh terrain section that overlaps the generation volume.");
}

EPCGChangeType UPCGGetMeshTerrainSectionSettings::GetChangeTypeForProperty(FPropertyChangedEvent& PropertyChangedEvent) const
{
	EPCGChangeType ChangeType = Super::GetChangeTypeForProperty(PropertyChangedEvent);

	// Switching to or from the From Input actor filter adds or removes the input pin, which requires a graph recompilation.
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(UPCGGetMeshTerrainSectionSettings, MeshPartitionActorSelector)
		&& PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(FPCGActorSelectorSettings, ActorFilter))
	{
		ChangeType |= EPCGChangeType::Structural;
	}

	return ChangeType;
}
#endif // WITH_EDITOR

FPCGDataTypeIdentifier UPCGGetMeshTerrainSectionSettings::GetCurrentPinTypesID(const UPCGPin* InPin) const
{
	check(InPin);

	// The output type is always the declared one, whatever is connected to the optional actor input pin.
	return InPin->Properties.AllowedTypes;
}

TArray<FPCGPinProperties> UPCGGetMeshTerrainSectionSettings::InputPinProperties() const
{
	TArray<FPCGPinProperties> PinProperties;

	if (MeshPartitionActorSelector.ActorFilter == EPCGActorFilter::FromInput)
	{
		PinProperties.Emplace(PCGPinConstants::DefaultInputLabel,
			EPCGDataType::Any,
			/*bAllowMultipleConnections=*/true,
			/*bAllowMultipleData=*/true);
	}

	return PinProperties;
}

TArray<FPCGPinProperties> UPCGGetMeshTerrainSectionSettings::OutputPinProperties() const
{
	TArray<FPCGPinProperties> PinProperties;
	PinProperties.Emplace(PCGPinConstants::DefaultOutputLabel, FPCGDataTypeInfoMeshTerrainSection::AsId());
	return PinProperties;
}

FPCGElementPtr UPCGGetMeshTerrainSectionSettings::CreateElement() const
{
	return MakeShared<FPCGGetMeshTerrainSectionElement>();
}

double FPCGGetMeshTerrainSectionElement::GetOverlapScore(const FBox& InputBounds, const FBox& SectionBounds)
{
	if (!InputBounds.IsValid || !SectionBounds.IsValid)
	{
		return 0.0;
	}

	double OverlapScore = 1.0;
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		const double Overlap = FMath::Min(InputBounds.Max[Axis], SectionBounds.Max[Axis]) - FMath::Max(InputBounds.Min[Axis], SectionBounds.Min[Axis]);
		if (SectionBounds.Min[Axis] == SectionBounds.Max[Axis])
		{
			if (Overlap < 0.0)
			{
				return 0.0;
			}
		}
		else
		{
			// Roundoff at a shared grid boundary must not trigger a full unwrap of the neighbouring section.
			if (Overlap <= UE_DOUBLE_SMALL_NUMBER)
			{
				return 0.0;
			}

			OverlapScore *= Overlap / (InputBounds.Max[Axis] - InputBounds.Min[Axis]);
		}
	}

	return OverlapScore;
}

double FPCGGetMeshTerrainSectionElement::GetSectionOverlapScore(
	const FBox& InputBounds, TConstArrayView<TObjectPtr<UMeshPartitionStaticMeshComponent>> MeshComponents)
{
	FBox CombinedBounds(ForceInit);
	for (const UMeshPartitionStaticMeshComponent* Component : MeshComponents)
	{
		CombinedBounds += Component->GetMeshBoundsWithoutSkirt();
	}

	double Score = GetOverlapScore(InputBounds, CombinedBounds);
	if (Score > 0.0)
	{
		return Score;
	}

	// A section can contain several mesh components. Two flat meshes at Z=0 and Z=-100 have combined bounds with thickness.
	// A query starting at Z=0 only touches that combined box, so the positive-overlap rule rejects it. However, the mesh at Z=0
	// is flat and should qualify for contact on that axis. Check the components separately to recover these touching surfaces.
	// Keep the combined score when it already qualifies, preserving the existing ranking of overlapping sections.
	for (const UMeshPartitionStaticMeshComponent* Component : MeshComponents)
	{
		Score = FMath::Max(Score, GetOverlapScore(InputBounds, Component->GetMeshBoundsWithoutSkirt()));
	}

	return Score;
}

bool FPCGGetMeshTerrainSectionElement::PrepareDataInternal(FPCGContext* InContext) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPCGGetMeshTerrainSectionElement::PrepareDataInternal);

	const UPCGGetMeshTerrainSectionSettings* Settings = InContext->GetInputSettings<UPCGGetMeshTerrainSectionSettings>();
	check(Settings);

	if (Settings->MeshPartitionActorSelector.ActorFilter != EPCGActorFilter::FromInput)
	{
		return true;
	}

	FPCGLoadObjectsFromPathContext* Context = static_cast<FPCGLoadObjectsFromPathContext*>(InContext);
	return Context->InitializeAndRequestLoad(PCGPinConstants::DefaultInputLabel,
		Settings->MeshPartitionActorSelector.ActorReferenceSelector,
		{},
		/*bPersistAllData=*/false,
		/*bSilenceErrorOnEmptyObjectPath=*/true,
		/*bSynchronousLoad=*/false);
}

bool FPCGGetMeshTerrainSectionElement::ExecuteInternal(FPCGContext* InContext) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FPCGGetMeshTerrainSectionElement::ExecuteInternal);

	const UPCGGetMeshTerrainSectionSettings* Settings = InContext->GetInputSettings<UPCGGetMeshTerrainSectionSettings>();
	check(Settings);

	IPCGGraphExecutionSource* ExecutionSource = InContext->ExecutionSource.Get();
	if (!ExecutionSource)
	{
		return true;
	}

	const FBox InputBounds = ExecutionSource->GetExecutionState().GetBounds();
	if (!InputBounds.IsValid)
	{
		return true;
	}

	auto EmitSectionActor = [InContext](AActor* SectionActor)
	{
		UPCGMeshTerrainSectionData* OutData = FPCGContext::NewObject_AnyThread<UPCGMeshTerrainSectionData>(InContext);
		OutData->SetSectionActor(SectionActor);

		FPCGTaggedData& Output = InContext->OutputData.TaggedData.Emplace_GetRef();
		Output.Data = OutData;
	};

	TArray<AActor*> SectionsToEmit;
	double MaxOverlapScore = 0.0;

	auto ConsiderSection = [bEmitMultipleSections = Settings->bEmitMultipleSections, &SectionsToEmit, &MaxOverlapScore](AActor* SectionActor, double OverlapScore)
	{
		if (bEmitMultipleSections)
		{
			SectionsToEmit.Add(SectionActor);
		}
		else if (OverlapScore > MaxOverlapScore)
		{
			MaxOverlapScore = OverlapScore;
			if (SectionsToEmit.IsEmpty())
			{
				SectionsToEmit.Add(SectionActor);
			}
			else
			{
				SectionsToEmit[0] = SectionActor;
			}
		}
	};

	auto SelfIgnoreCheck = [](const AActor*) -> bool { return true; };

	TArray<AActor*> ActorsFromInput;
	if (Settings->MeshPartitionActorSelector.ActorFilter == EPCGActorFilter::FromInput)
	{
		const FPCGLoadObjectsFromPathContext* LoadContext = static_cast<const FPCGLoadObjectsFromPathContext*>(InContext);
		for (const TTuple<FSoftObjectPath, int32, int32>& Path : LoadContext->PathsToObjectsAndDataIndex)
		{
			if (AActor* Actor = Cast<AActor>(Path.Get<0>().ResolveObject()))
			{
				ActorsFromInput.AddUnique(Actor);
			}
		}
	}

	// A mesh partition actor's own bounds are not representative of its sections' bounds, so the selection is not filtered by bounds.
	// Each section is tested against the generation bounds instead.
	auto FindSelectedMeshPartitions = [Settings, ExecutionSource, &SelfIgnoreCheck, &ActorsFromInput]() -> TArray<AMeshPartition*>
	{
		auto BoundsCheck = [](const AActor*) -> bool { return true; };

		TArray<AMeshPartition*> MeshPartitions;
		for (AActor* Actor : PCGActorSelector::FindActors(Settings->MeshPartitionActorSelector, ExecutionSource, BoundsCheck, SelfIgnoreCheck, ActorsFromInput))
		{
			if (AMeshPartition* MeshPartition = Cast<AMeshPartition>(Actor))
			{
				MeshPartitions.Add(MeshPartition);
			}
		}

		return MeshPartitions;
	};

	// Compared by path, so the filter needs neither the definition nor a compiled section's parent mesh partition to be loaded.
	const FTopLevelAssetPath DefinitionPath = Settings->MeshPartitionDefinition.ToSoftObjectPath().GetAssetPath();
	const bool bFilterByDefinition = DefinitionPath.IsValid();

	UWorld* World = ExecutionSource->GetExecutionState().GetWorld();

	if (World && World->IsGameWorld())
	{
#if WITH_EDITOR
		// Sections built for play in editor have no meshes until their build finishes, and would be skipped by the bounds test. Check again next frame.
		const UMeshPartitionEditorSubsystem* EditorSubsystem = UMeshPartitionEditorSubsystem::Get();
		if (EditorSubsystem && EditorSubsystem->IsBuildingPlaceholderCompiledSections())
		{
			UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Compiled sections are still being built for play in editor; deferring.");
			InContext->PauseUntilNextFrame();
			return false;
		}
#endif // WITH_EDITOR

		// Runtime path: enumerate ACompiledSection actors directly.
		FPCGActorSelectorSettings CompiledSectionSelector;
		CompiledSectionSelector.ActorFilter = EPCGActorFilter::AllWorldActors;
		CompiledSectionSelector.ActorSelection = EPCGActorSelection::ByClass;
		CompiledSectionSelector.ActorSelectionClass = ACompiledSection::StaticClass();
		CompiledSectionSelector.bSelectMultiple = true;

		// Only source surfaces contribute to scattering. Render bounds also include skirts that cross cell boundaries.
		auto BoundsCheck = [&InputBounds](const AActor* Actor) -> bool
		{
			const ACompiledSection* Section = Cast<ACompiledSection>(Actor);
			return Section && GetSectionOverlapScore(InputBounds, Section->GetMeshComponents()) > 0.0;
		};

		// The default selection is every mesh partition in the world. Sections are then emitted without looking at their parent,
		// so they do not depend on the parent mesh partition actor being resolvable.
		const bool bSelectsEveryMeshPartition = Settings->MeshPartitionActorSelector.ActorFilter == EPCGActorFilter::AllWorldActors
			&& Settings->MeshPartitionActorSelector.ActorSelection == EPCGActorSelection::ByClass
			&& Settings->MeshPartitionActorSelector.IncludeIsolatedActors == EPCGIsolatedActorIncludeFlag::Ignore;
		const TArray<AMeshPartition*> SelectedMeshPartitions = bSelectsEveryMeshPartition ? TArray<AMeshPartition*>() : FindSelectedMeshPartitions();

		TArray<AActor*> CompiledSectionActors = PCGActorSelector::FindActors(CompiledSectionSelector, ExecutionSource, BoundsCheck, SelfIgnoreCheck);
		for (AActor* Actor : CompiledSectionActors)
		{
			if (ACompiledSection* CompiledSection = Cast<ACompiledSection>(Actor))
			{
				const bool bInSelected = Settings->SelectedBuildVariants.Contains(CompiledSection->GetBuildInfo().BuildVariantName);
				const bool bSkip = Settings->bExcludeSelectedBuildVariants ? bInSelected : !bInSelected;
				if (bSkip)
				{
					continue;
				}

				if (!bSelectsEveryMeshPartition && !SelectedMeshPartitions.Contains(CompiledSection->GetParentMegaMesh()))
				{
					continue;
				}

				if (bFilterByDefinition && CompiledSection->GetBuildInfo().MegaMeshDefinitionPath != DefinitionPath)
				{
					continue;
				}

				const double OverlapScore = GetSectionOverlapScore(InputBounds, CompiledSection->GetMeshComponents());
				ConsiderSection(CompiledSection, OverlapScore);
			}
		}
	}
#if WITH_EDITOR
	else
	{
		// Editor path: preview sections are owned by the partition's editor component, not top-level world actors.
		TArray<AMeshPartition*> MeshPartitions = FindSelectedMeshPartitions();
		if (bFilterByDefinition)
		{
			MeshPartitions.RemoveAll([&DefinitionPath](const AMeshPartition* MeshPartition)
			{
				return FTopLevelAssetPath(MeshPartition->GetMeshPartitionDefinition()) != DefinitionPath;
			});
		}

		// While a partition's preview sections are rebuilding, the existing actors are still valid but queued for destruction once the new build completes.
		// Emitting them now would feed downstream consumers actors that go null mid-execution. Check again next tick.
		for (AMeshPartition* MeshPartition : MeshPartitions)
		{
			UMeshPartitionEditorComponent* EditorComponent = Cast<UMeshPartitionEditorComponent>(MeshPartition->GetMeshPartitionComponent());
			if (EditorComponent && EditorComponent->IsAnyPreviewSectionBuildActive())
			{
				UE_LOGF(LogPCGMegaMeshInterop, Verbose, "Mesh partition '%ls' has an active preview section build; deferring.", *MeshPartition->GetName());

				InContext->bIsPaused = true;

				FPCGModule::GetPCGModuleChecked().ExecuteNextTick([ContextHandle = InContext->GetOrCreateHandle()]()
				{
					FPCGContext::FSharedContext<FPCGContext> SharedContext(ContextHandle);
					if (FPCGContext* ContextPtr = SharedContext.Get())
					{
						ContextPtr->bIsPaused = false;
					}
				});

				return false;
			}
		}

		const bool bSelectsByTag = Settings->MeshPartitionActorSelector.ActorFilter == EPCGActorFilter::AllWorldActors
			&& Settings->MeshPartitionActorSelector.ActorSelection == EPCGActorSelection::ByTag;

		FPCGDynamicTrackingHelper DynamicTracking;
		DynamicTracking.EnableAndInitialize(InContext, /*NumKeysPerActor=*/2 * MeshPartitions.Num() + (bSelectsByTag ? 1 : 0));

		if (bSelectsByTag)
		{
			// Tagging or untagging an actor changes which mesh partitions are selected.
			DynamicTracking.AddToTracking(FPCGSelectionKey(Settings->MeshPartitionActorSelector), /*bIsCulled=*/false);
		}

		for (AMeshPartition* MeshPartition : MeshPartitions)
		{
			UMeshPartitionEditorComponent* EditorComponent = Cast<UMeshPartitionEditorComponent>(MeshPartition->GetMeshPartitionComponent());
			if (!EditorComponent)
			{
				continue;
			}

			// Modifier changes emit FPCGLayerSelectionKey(Final); bounds-only changes emit FPCGGlobalSelectionKey.
			// Register both so per-modifier and global notifications both reach this node.
			FPCGSelectionKey GlobalKey = FPCGSelectionKey::CreateFromObjectPtr(MeshPartition);
			FPCGSelectionKey FinalKey(GlobalKey);

			FinalKey.CustomKey.InitializeAs<FPCGLayerSelectionKey>(EPCGQueryType::Final, /*LayerName=*/ NAME_None, /*SubPriority=*/0, /*bIsFromPrevious=*/false, EPCGLayerSelectionKeyType::Listener);
			DynamicTracking.AddToTracking(MoveTemp(FinalKey), /*bIsCulled=*/true);

			GlobalKey.CustomKey.InitializeAs<FPCGGlobalSelectionKey>();
			DynamicTracking.AddToTracking(MoveTemp(GlobalKey), /*bIsCulled=*/true);

			EditorComponent->ForAllPreviewSections([&ConsiderSection, &InputBounds](APreviewSection* PreviewSection)
			{
				if (!PreviewSection)
				{
					return true;
				}

				const FBox PreviewBounds = PreviewSection->GetPreviewMeshBounds();
				if (!PreviewBounds.IsValid)
				{
					return true;
				}

				const double OverlapScore = GetOverlapScore(InputBounds, PreviewBounds);
				if (OverlapScore <= 0.0)
				{
					return true;
				}

				ConsiderSection(PreviewSection, OverlapScore);
				return true;
			});
		}

		DynamicTracking.Finalize(InContext);
	}
#endif // WITH_EDITOR

	for (AActor* SectionActor : SectionsToEmit)
	{
		EmitSectionActor(SectionActor);
	}

	return true;
}

} // namespace UE::MeshPartition

#undef LOCTEXT_NAMESPACE
