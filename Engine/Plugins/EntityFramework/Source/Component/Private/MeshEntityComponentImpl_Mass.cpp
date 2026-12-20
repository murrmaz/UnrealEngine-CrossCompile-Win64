// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshEntityComponentImpl_Mass.h"

#include "Assets/AssetTypes.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSocket.h"
#include "Engine/World.h"
#include "MassEngineTypes.h"
#include "EntityMassHelper.h"
#include "Mass/EntityView.h"
#if WITH_EDITOR
#include "Mass/EntityManager.h"
#include "MassEntitySubsystem.h"
#endif // WITH_EDITOR
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshEntityComponent.h"
#include "MeshMassPresentation.h"
#include "MeshMassVisualization.h"
#include "MetaData/MeshComponentMetaData.h"
#include "Mesh/MassEngineMeshFragments.h"
#include "Mesh/MassRenderTransformFragments.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "SceneGraphMassCVarNames.h"
#include "SceneGraphMassEditorPresentation.h"
#include "StaticMeshEngineData.h"
#include "VerseVM/VVMNames.h"

DEFINE_LOG_CATEGORY_STATIC(LogMeshEntityComponentMass, Log, All);

namespace UE::SceneGraphConfig
{
	static bool bMassAutoISMRenderingEnabled = false;
	static FAutoConsoleVariableRef CVarMassAutoISMRenderingEnabled(
		MassAutoISMRenderingEnabledCVarName, bMassAutoISMRenderingEnabled,
		TEXT("Whether to enable mass auto instanced static mesh rendering or not which will create one scene proxy per entity.")
	);

	static bool bMassCustomPrimitiveDataEnabled = true;
	static FAutoConsoleVariableRef CVarMassCustomPrimitiveDataEnabled(
		MassCustomPrimitiveDataEnabledCVarName, bMassCustomPrimitiveDataEnabled,
		TEXT("Kill switch for the Mass mesh impl custom primitive data support. When false the impl exposes no custom primitive data store and flushes nothing.")
	);
} // UE::SceneGraphConfig

namespace UE::SceneGraphMass
{
	// Custom primitive data is delivered per primitive, which an ISM group cannot represent per entity,
	// so a mesh that uses it opts out of ISM batching.
	// The kill switch gates the opt-out too: with support disabled nothing can be delivered, so the mesh keeps ISM batching.
	// A MeshDrawCommandStats category is reported per proxy and the ISM group descriptor does not carry it,
	// so a categorized mesh opts out too.
	// The rule itself, on plain values: a loaded mesh component and a mesh presented from its metadata (AddMeshToDetachedEntity) both ask it.
	static bool IsEligibleForISMBatching(const bool bIsStaticMesh, const bool bVisible, const bool bHasMeshDrawCommandStatsCategory, const bool bHasCustomPrimitiveData)
	{
		if (!UE::SceneGraphConfig::bMassAutoISMRenderingEnabled || !bIsStaticMesh || !bVisible || bHasMeshDrawCommandStatsCategory)
		{
			return false;
		}
		const bool bUsesCustomPrimitiveData = UE::SceneGraphConfig::bMassCustomPrimitiveDataEnabled && bHasCustomPrimitiveData;
		return !bUsesCustomPrimitiveData;
	}

	static bool IsEligibleForISMBatching(const verse::mesh_component& Component, const bool bHasMeshDrawCommandStatsCategory)
	{
		return IsEligibleForISMBatching(Cast<UStaticMesh>(Component.GetUEAsset()) != nullptr, Component.IsVisible(), bHasMeshDrawCommandStatsCategory,
			!Component.GetCustomPrimitiveData().Data.IsEmpty());
	}
} // UE::SceneGraphMass

void FMeshEntityComponentImpl_Mass::AddToWorld()
{
	verse::mesh_component* Component = GetMeshComponentChecked();
	verse::entity* Entity = Component->GetEntity();
	if (!Entity)
	{
		return;
	}

	// World entry publishes both fragments again, so neither flag carries over from an earlier stay.
	bRenderTransformOverridePublished = false;
	bCustomPrimitiveDataPublished = false;

	// Publishes everything RemoveFromWorld strips, so a mesh re-entering the world after a Disable renders again.
	if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Component->GetUEAsset()))
	{
		FMassStaticMeshFragment StaticMeshFragment(StaticMesh);
		UE::SceneGraphAPI::Mass::AddConstFragmentToShare(Entity, FInstancedStruct::Make(StaticMeshFragment));

#if WITH_EDITOR
		// Publish at world entry regardless of visibility so a mesh that starts hidden already carries the entity's typed element when shown.
		UE::SceneGraphMass::EditorPresentation::PublishTypedElement(Entity);
#endif // WITH_EDITOR

		if (UE::SceneGraph::MeshVisualization::ShouldPublishMassVisualization(*Component))
		{
			// The creation reads the fragments, so there is no change to signal.
			SetupVisualizationMeshFragment(Entity, Component, UE::SceneGraphAPI::Mass::NoSignalOnChange);

#if WITH_EDITOR
			SetupEditorVisualizationMeshFragment(Entity);
#endif // WITH_EDITOR
		}
	}

	// The store is delivered on world entry, mirroring FMeshEntityComponentImpl, which reads it at every proxy creation.
	if (UE::SceneGraphConfig::bMassCustomPrimitiveDataEnabled && !Component->GetCustomPrimitiveData().Data.IsEmpty())
	{
		FMassCustomPrimitiveDataFragment Fragment;
		Fragment.Data = Component->GetCustomPrimitiveData();
		UE::SceneGraphAPI::Mass::AddFragmentInstance(Entity, FConstStructView::Make(Fragment));
		bCustomPrimitiveDataPublished = true;
	}

	// The custom primitive data usage signal is a non-empty component store;
	// CPD-driving siblings reserve their slots during entity initialization,
	// so the decision runs here, after every sibling initialized, and still inside the deferred Mass creation window.
	if (UE::SceneGraphMass::IsEligibleForISMBatching(*Component, HasMeshDrawCommandStatsCategory()))
	{
		UE::SceneGraphAPI::Mass::AddTag<FMassRenderISMCandidateTag>(Entity);
	}

	// RemoveFromWorld strips the override with the other presentation fragments, and the render state built next reads it.
	PublishRenderTransformOverride();

	bAddedToWorld = true;
}

void FMeshEntityComponentImpl_Mass::RemoveFromWorld()
{
	verse::mesh_component* Component = GetMeshComponentChecked();
	bAddedToWorld = false;

	// The fragments are stripped below with the other presentation fragments.
	bRenderTransformOverridePublished = false;
	bCustomPrimitiveDataPublished = false;

	UE::SceneGraphAPI::Mass::RemoveElements(Component->GetEntity(),
		{ FMassStaticMeshFragment::StaticStruct()
		, FMassVisualizationMeshFragment::StaticStruct()
		, FMassOverrideMaterialsFragment::StaticStruct()
		, FMassCustomPrimitiveDataFragment::StaticStruct()
		, FMassMeshRenderTransformOverrideFragment::StaticStruct()
#if WITH_EDITOR
		// Not the typed element fragment: it is the entity's, and a light on the same entity publishes it on initialization too.
		, FMassEditorVisualizationFragment::StaticStruct()
#endif // WITH_EDITOR
		, FMassRenderISMCandidateTag::StaticStruct()
		});
}

void FMeshEntityComponentImpl_Mass::BeginSimulation()
{
	// Nothing to do
}

void FMeshEntityComponentImpl_Mass::EndSimulation()
{
	// Nothing to do
}

UBodySetup* FMeshEntityComponentImpl_Mass::GetBodySetup() const
{
	verse::mesh_component* Component = GetMeshComponentChecked();

	if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Component->GetUEAsset()))
	{
		return StaticMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
	}
	return nullptr;
}

void FMeshEntityComponentImpl_Mass::SetParameterFromProperty(const FProperty* InProperty)
{
	if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(InProperty))
	{
		verse::mesh_component* MeshComponent = GetMeshComponentChecked();
		if (verse::material* Material = Cast<verse::material>(ObjectProperty->GetObjectPropertyValue_InContainer(MeshComponent)))
		{
			if (int32 SlotIndex = GetMaterialSlotIndex(Verse::Names::UEPropToVerseFName(ObjectProperty->GetFName())); SlotIndex != INDEX_NONE)
			{
				MeshComponent->SetMaterial(Material, SlotIndex);
			}
		}
	}
}

void FMeshEntityComponentImpl_Mass::OnVisualPropertyChanged()
{
	verse::mesh_component* Component = GetMeshComponentChecked();
	verse::entity* Entity = Component->GetEntity();

	// Outside the world nothing is published, and AddToWorld reads every flag when it publishes.
	if (!IsAddedToWorld())
	{
		return;
	}

	if (UE::SceneGraph::MeshVisualization::ShouldPublishMassVisualization(*Component))
	{
		// The signal sends a batched instance down the dirty processor's slow path (teardown and re-key), so a same-value write must not raise it.
		// The bridge raises it where each fragment's write runs and changed the value.
		// A write made while Mass is processing only knows that at the flush.
		SetupVisualizationMeshFragment(Entity, Component, UE::Mass::Signals::MeshVisualPropertyChanged);

#if WITH_EDITOR
		// The editor hides an invisible mesh through bHiddenInEditor, so that flag follows Visible.
		// A mesh that entered the world hidden has no editor fragment yet, so this publishes one with the stored state.
		// SwapConstFragmentToShare runs the compare and signal where the write executes (at command flush when deferred while Mass is processing),
		// comparing against the value queued writes leave rather than a stale live read, and absorbing same-value updates without signalling.
		UpdateEditorVisualizationMeshFragment(UE::Mass::Signals::MeshVisualPropertyChanged);
#endif // WITH_EDITOR
	}
	else
	{
		// Strip the mesh visualization fragments when invisible without hidden shadow or hidden indirect lighting.
		// Entity-owned FMassTypeElementFragment and any FMassEditorVisualizationFragment stay on the entity.
		// Removing the visualization fragments dispatches the render-state destroy observers, so nothing is left to signal.
		UE::SceneGraphAPI::Mass::RemoveElements<FMassVisualizationMeshFragment, FMassOverrideMaterialsFragment>(Entity);
	}

	// A visibility flip reconciles the candidacy AddToWorld decided.
	// A mesh turning invisible leaves ISM batching, and the ISM destroy observer tombstones its live instance on the tag removal.
	// A mesh turning visible re-enters under the AddToWorld eligibility.
	const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
	const bool bWasCandidate = View.IsValid() && View.HasTag<FMassRenderISMCandidateTag>();
	const bool bShouldBeCandidate = UE::SceneGraphMass::IsEligibleForISMBatching(*Component, HasMeshDrawCommandStatsCategory());
	if (bShouldBeCandidate)
	{
		UE::SceneGraphAPI::Mass::AddTag<FMassRenderISMCandidateTag>(Entity);
	}
	else
	{
		UE::SceneGraphAPI::Mass::RemoveTag<FMassRenderISMCandidateTag>(Entity);
	}
	if (!View.IsValid() || bWasCandidate != bShouldBeCandidate)
	{
		UE::SceneGraphAPI::Mass::Signal(Entity, UE::Mass::Signals::MeshVisualPropertyChanged);
	}
}

#if MESH_DRAW_COMMAND_STATS
void FMeshEntityComponentImpl_Mass::SetMeshDrawCommandStatsCategory(const FName InCategory)
{
	if (MeshDrawCommandStatsCategory == InCategory)
	{
		return;
	}

	MeshDrawCommandStatsCategory = InCategory;

	// Outside the world, AddToWorld stages the category with the first fragment.
	OnVisualPropertyChanged();
}
#endif // MESH_DRAW_COMMAND_STATS

bool FMeshEntityComponentImpl_Mass::HasMeshDrawCommandStatsCategory() const
{
#if MESH_DRAW_COMMAND_STATS
	return !MeshDrawCommandStatsCategory.IsNone();
#else
	return false;
#endif // MESH_DRAW_COMMAND_STATS
}

bool FMeshEntityComponentImpl_Mass::IsAddedToWorld() const
{
	return bAddedToWorld;
}

const FBoxSphereBounds& FMeshEntityComponentImpl_Mass::GetBounds() const
{
	CachedWorldBounds = ComputeBounds(GetMeshComponentChecked()->GetTransform());
	return CachedWorldBounds;
}

FBoxSphereBounds FMeshEntityComponentImpl_Mass::GetLocalBounds() const
{
	return ComputeBounds(FTransform::Identity);
}

FBoxSphereBounds FMeshEntityComponentImpl_Mass::ComputeBounds(const FTransform& LocalToWorld) const
{
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(GetMeshComponentChecked()->GetUEAsset()))
	{
		return StaticMesh->GetBounds().TransformBy(LocalToWorld);
	}
	return FBoxSphereBounds(LocalToWorld.GetLocation(), FVector::ZeroVector, 0.f);
}

void FMeshEntityComponentImpl_Mass::PrecachePSOs()
{
	// @Todo implement for mass
}

int32 FMeshEntityComponentImpl_Mass::GetNumMaterials() const
{
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(GetMeshComponentChecked()->GetUEAsset()))
	{
		return StaticMesh->GetStaticMaterials().Num();
	}
	return 0;
}

int32 FMeshEntityComponentImpl_Mass::GetMaterialSlotIndex(FName InMaterialSlotName) const
{
	if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(GetMeshComponentChecked()->GetUEAsset()))
	{
		return StaticMesh->GetMaterialIndex(InMaterialSlotName);
	}
	return INDEX_NONE;
}

bool FMeshEntityComponentImpl_Mass::GetSocketTransform(FName InSocketName, FTransform& OutTransform, bool bWorldSpace) const
{
	const verse::mesh_component* MeshComponent = GetMeshComponentChecked();
	const UStaticMesh* StaticMesh = Cast<UStaticMesh>(MeshComponent->GetUEAsset());
	const UStaticMeshSocket* Socket = StaticMesh ? StaticMesh->FindSocket(InSocketName) : nullptr;
	if (!Socket)
	{
		return false;
	}

	const FTransform SocketLocal(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale);
	OutTransform = bWorldSpace ? SocketLocal * MeshComponent->GetTransform() : SocketLocal;
	return true;
}

bool FMeshEntityComponentImpl_Mass::HasSocket(FName InSocketName) const
{
	const UStaticMesh* StaticMesh = Cast<UStaticMesh>(GetMeshComponentChecked()->GetUEAsset());
	return StaticMesh != nullptr && StaticMesh->FindSocket(InSocketName) != nullptr;
}

void FMeshEntityComponentImpl_Mass::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(sizeof(FMeshEntityComponentImpl_Mass));
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(OverrideMaterials.GetAllocatedSize());
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(PreviousOverrideMaterials.GetAllocatedSize());
}

void FMeshEntityComponentImpl_Mass::AddReferencedObjects(FReferenceCollector& Collector)
{
	Collector.AddReferencedObjects(OverrideMaterials);
	Collector.AddReferencedObjects(PreviousOverrideMaterials);
}

void FMeshEntityComponentImpl_Mass::FlushCustomPrimitiveDataToScene()
{
	verse::entity* Entity = GetMeshComponentChecked()->GetEntity();
	// Outside the world AddToWorld delivers the store.
	if (!Entity || !IsAddedToWorld() || !UE::SceneGraphConfig::bMassCustomPrimitiveDataEnabled)
	{
		return;
	}

	// An ISM-batched entity shares one primitive with its group, so per-primitive custom data cannot reach it (UE-392781 tracks per-instance delivery).
	// The data is still staged below: it renders if the entity ever rebuilds on the per-entity-proxy path.
	if (!bWarnedCustomPrimitiveDataOnISM)
	{
		const FMassEntityView EntityView = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		if (EntityView.IsValid() && EntityView.HasTag<FMassRenderISMCandidateTag>())
		{
			bWarnedCustomPrimitiveDataOnISM = true;
			UE_LOGF(LogMeshEntityComponentMass, Warning,
				"Custom primitive data written to '%ls' will not render: the mesh is ISM-batched."
				" Stage custom primitive data before the entity enters the scene to opt out of ISM batching.",
				*GetNameSafe(GetMeshComponentChecked()));
		}
	}

	FMassCustomPrimitiveDataFragment Fragment;
	Fragment.Data = GetMeshComponentChecked()->GetCustomPrimitiveData();
	if (bCustomPrimitiveDataPublished)
	{
		// The entity carries the fragment, so the bridge writes and signals only when the data differs from what Mass holds.
		UE::SceneGraphAPI::Mass::SetFragmentsIfChanged(Entity, { { FConstStructView::Make(Fragment), UE::Mass::Signals::MeshVisualPropertyChanged } });
		return;
	}

	UE::SceneGraphAPI::Mass::AddFragmentInstance(Entity, FConstStructView::Make(Fragment));
	UE::SceneGraphAPI::Mass::Signal(Entity, UE::Mass::Signals::MeshVisualPropertyChanged);
	bCustomPrimitiveDataPublished = true;
}

void FMeshEntityComponentImpl_Mass::OnRenderTransformOverrideChanged()
{
	// Outside the world AddToWorld publishes the override, so only a presented mesh needs the fragment and the signal now.
	if (IsAddedToWorld())
	{
		PublishRenderTransformOverride();
	}
}

void FMeshEntityComponentImpl_Mass::PublishRenderTransformOverride()
{
	const verse::mesh_component* Component = GetMeshComponentChecked();
	verse::entity* Entity = Component->GetEntity();
	if (!Entity)
	{
		return;
	}

	// Before the Mass entity is built the pending fragment is enough: its render state is created from it.
	const bool bIsEntityBuilt = UE::SceneGraphAPI::Mass::GetEntityView(Entity).IsValid();

	const TOptional<FTransform>& RenderTransformOverride = Component->GetRenderTransformOverride();
	if (RenderTransformOverride.IsSet())
	{
		FMassMeshRenderTransformOverrideFragment Fragment;
		Fragment.Transform = RenderTransformOverride.GetValue();
		if (bRenderTransformOverridePublished)
		{
			// The entity carries the fragment, so the bridge writes and signals only when the transform differs from what Mass holds.
			const FName SignalOnChange = bIsEntityBuilt ? FName(UE::Mass::Signals::RenderTransformChanged) : FName(UE::SceneGraphAPI::Mass::NoSignalOnChange);
			UE::SceneGraphAPI::Mass::SetFragmentsIfChanged(Entity, { { FConstStructView::Make(Fragment), SignalOnChange } });
			return;
		}
		UE::SceneGraphAPI::Mass::AddFragmentInstance(Entity, FConstStructView::Make(Fragment));
	}
	else if (bRenderTransformOverridePublished)
	{
		UE::SceneGraphAPI::Mass::RemoveElements<FMassMeshRenderTransformOverrideFragment>(Entity);
	}
	else
	{
		return;
	}

	bRenderTransformOverridePublished = RenderTransformOverride.IsSet();
	if (bIsEntityBuilt)
	{
		UE::SceneGraphAPI::Mass::Signal(Entity, UE::Mass::Signals::RenderTransformChanged);
	}
}

#if WITH_EDITOR
FMassEditorVisualizationFragment FMeshEntityComponentImpl_Mass::BuildEditorVisualizationFragment() const
{
	FMassEditorVisualizationFragment EditorFragment;
	EditorFragment.bShouldRenderSelected = bRenderAsSelected;
	EditorFragment.bHiddenInEditor = bHiddenInEditor || !GetMeshComponentChecked()->IsVisible();
	EditorFragment.bLevelInstanceEditingState = bLevelInstanceEditingState;
	EditorFragment.OverlayColor = OverlayColor;
	return EditorFragment;
}

void FMeshEntityComponentImpl_Mass::SetupEditorVisualizationMeshFragment(const TNotNull<verse::entity*> Entity) const
{
	UE::SceneGraphMass::EditorPresentation::PublishVisualizationState(Entity
		, FInstancedStruct::Make(BuildEditorVisualizationFragment()), UE::SceneGraphAPI::Mass::NoSignalOnChange);
}

void FMeshEntityComponentImpl_Mass::UpdateEditorVisualizationMeshFragment(const FName SignalName) const
{
	// Outside the world RemoveFromWorld stripped the fragment; AddToWorld (or OnVisualPropertyChanged when a hidden mesh
	// becomes visualizable) publishes it from the current flags.
	if (!IsAddedToWorld())
	{
		return;
	}

	verse::entity* Entity = GetMeshComponentChecked()->GetEntity();
	UE::SceneGraphMass::EditorPresentation::PublishVisualizationState(Entity
		, FInstancedStruct::Make(BuildEditorVisualizationFragment()), SignalName);
}

void FMeshEntityComponentImpl_Mass::SetOverlayColor(FColor InOverlayColor)
{
	if (OverlayColor != InOverlayColor)
	{
		OverlayColor = InOverlayColor;

		UpdateEditorVisualizationMeshFragment(UE::Mass::Signals::MeshVisualPropertyChanged);
	}
}

void FMeshEntityComponentImpl_Mass::SetRenderAsSelected(bool bSelected)
{
	if (bRenderAsSelected != bSelected)
	{
		bRenderAsSelected = bSelected;

		UpdateEditorVisualizationMeshFragment(UE::Mass::Signals::SelectionChanged);
	}
}

void FMeshEntityComponentImpl_Mass::SetLevelInstanceEditingState(bool bInLevelInstanceEditingState)
{
	if (bLevelInstanceEditingState != bInLevelInstanceEditingState)
	{
		bLevelInstanceEditingState = bInLevelInstanceEditingState;

		UpdateEditorVisualizationMeshFragment(UE::Mass::Signals::LevelEditingStateChanged);
	}
}

void FMeshEntityComponentImpl_Mass::SetHiddenInEditor(bool bHidden)
{
	if (bHiddenInEditor != bHidden)
	{
		bHiddenInEditor = bHidden;

		UpdateEditorVisualizationMeshFragment(UE::Mass::Signals::MeshVisualPropertyChanged);
	}
}

bool FMeshEntityComponentImpl_Mass::IsHiddenInEditor() const
{
	return bHiddenInEditor;
}

void FMeshEntityComponentImpl_Mass::OnMeshAssetRedirected()
{
	if (!IsAddedToWorld())
	{
		return;
	}

	verse::mesh_component* Component = GetMeshComponentChecked();
	verse::entity* Entity = Component->GetEntity();
	if (!Entity)
	{
		return;
	}

	if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Component->GetUEAsset()))
	{
		// NotifyObservers queues deferred observer removals (render state, auto-ISM, navigation) for the old mesh.
		UE::SceneGraphAPI::Mass::SwapConstFragmentToShare(Entity, FInstancedStruct::Make(FMassStaticMeshFragment(StaticMesh))
			, UE::SceneGraphAPI::Mass::IgnoreChangedResult, EMassSharedFragmentSwapNotification::NotifyObservers
			, UE::Mass::Signals::MeshChanged);
	}
	else
	{
		RemoveFromWorld();
	}

	// Drain deferred observer removals before GC runs when Mass is not currently processing.
	if (UMassEntitySubsystem* EntitySubsystem = UWorld::GetSubsystem<UMassEntitySubsystem>(Entity->GetWorld()))
	{
		FMassEntityManager& EntityManager = EntitySubsystem->GetMutableEntityManager();
		if (!EntityManager.IsProcessing())
		{
			EntityManager.FlushCommands();
		}
	}
}
#endif // WITH_EDITOR


bool FMeshEntityComponentImpl_Mass::NullOutUnassignedDefaultMaterials(TArray<TObjectPtr<UMaterialInterface>>& InOutOverrideMaterials)
{
	UMaterialInterface* UnassignedSlotDefault = UMaterial::GetDefaultMaterial(MD_Surface);

	bool bAnyExplicitOverride = false;
	for (TObjectPtr<UMaterialInterface>& SlotMaterial : InOutOverrideMaterials)
	{
		if (SlotMaterial == UnassignedSlotDefault)
		{
			SlotMaterial = nullptr;
		}
		bAnyExplicitOverride |= SlotMaterial != nullptr;
	}

	return bAnyExplicitOverride;
}

void FMeshEntityComponentImpl_Mass::BuildVisualizationMeshFragment(TNotNull<const verse::mesh_component*> Component,
	FMassVisualizationMeshFragment& OutFragment)
{
	UE::SceneGraph::MeshVisualization::BuildMassVisualization(*Component, OutFragment);
	// Collidable alone, as FMeshEntityComponentImpl_Static and the packed mesh render state use it.
	OutFragment.CollisionEnabled = Component->IsCollidable();
}

bool FMeshEntityComponentImpl_Mass::BuildOverrideMaterialsFragment(TNotNull<const verse::mesh_component*> Component,
	FMassOverrideMaterialsFragment& OutFragment)
{
	TArray<TObjectPtr<UMaterialInterface>> Materials;
	Component->GetUEMaterials(Materials);

	// The component snapshot is slot-aligned and includes untouched Verse field defaults; only explicitly
	// assigned slots become overrides.
	const bool bHasExplicitOverrides = NullOutUnassignedDefaultMaterials(Materials);

	OutFragment.OverrideMaterials.Reset(Materials.Num());
	OutFragment.OverrideMaterials.Append(Materials);
	return bHasExplicitOverrides;
}

void FMeshEntityComponentImpl_Mass::SetupVisualizationMeshFragment(const TNotNull<verse::entity*> Entity
	, const TNotNull<verse::mesh_component*> Component
	, const FName SignalOnChange)
{
	// Mesh parameters
	FMassVisualizationMeshFragment MeshFragment;
	BuildVisualizationMeshFragment(Component, MeshFragment);
#if MESH_DRAW_COMMAND_STATS
	MeshFragment.MeshDrawCommandStatsCategory = MeshDrawCommandStatsCategory;
#endif // MESH_DRAW_COMMAND_STATS

	// Materials information
	FMassOverrideMaterialsFragment OverrideMaterialsFragment;
	const bool bHasExplicitOverrides = BuildOverrideMaterialsFragment(Component, OverrideMaterialsFragment);

	// The fragment references the materials weakly; OverrideMaterials keeps them alive
	TArray<TObjectPtr<UMaterialInterface>> StagedMaterials;
	StagedMaterials.Reserve(OverrideMaterialsFragment.OverrideMaterials.Num());
	for (const TWeakObjectPtr<UMaterialInterface>& Material : OverrideMaterialsFragment.OverrideMaterials)
	{
		StagedMaterials.Add(Material.Get());
	}

	// Only a real change rotates the generations: a same-value setup (any other visual property) must not drop the
	// previous materials while the render state built from them may still be waiting for its rebuild
	if (StagedMaterials != OverrideMaterials)
	{
		PreviousOverrideMaterials = MoveTemp(OverrideMaterials);
		OverrideMaterials = MoveTemp(StagedMaterials);
	}

	// Swap replaces the value in a single archetype/chunk change on a live entity,
	// covers the pre-creation pending composition through the same call, and absorbs same-value calls internally.
	UE::SceneGraphAPI::Mass::SwapConstFragmentToShare(Entity, FInstancedStruct::Make(MeshFragment), UE::SceneGraphAPI::Mass::IgnoreChangedResult
		, EMassSharedFragmentSwapNotification::NotifyObservers, SignalOnChange);

	if (bHasExplicitOverrides)
	{
		UE::SceneGraphAPI::Mass::SwapConstFragmentToShare(Entity, FInstancedStruct::Make(OverrideMaterialsFragment)
			, UE::SceneGraphAPI::Mass::IgnoreChangedResult, EMassSharedFragmentSwapNotification::NotifyObservers, SignalOnChange);
	}
	else
	{
		// RemoveConstFragmentToShare cannot report a removal, so the change is read off the live entity beforehand.
		// While Mass is processing that read lags the writes queued in this window.
		// An override queued there and removed here goes unseen, and its own swap signals it.
		const FMassEntityView View = UE::SceneGraphAPI::Mass::GetEntityView(Entity);
		const bool bOverridesRemoved = !View.IsValid() || View.GetConstSharedFragmentDataPtr<FMassOverrideMaterialsFragment>() != nullptr;
		UE::SceneGraphAPI::Mass::RemoveConstFragmentToShare<FMassOverrideMaterialsFragment>(Entity);
		if (bOverridesRemoved && !SignalOnChange.IsNone())
		{
			UE::SceneGraphAPI::Mass::Signal(Entity, SignalOnChange);
		}
	}
}

#if WITH_EDITORONLY_DATA
namespace UE::SceneGraphMass
{
	bool IsMeshInWorld(const FEntityMetaDataMeshComponentValues& Values)
	{
		return UE::SceneGraph::MeshVisualization::ShouldAddToWorld(Values);
	}

	void AddMeshToDetachedEntity(const FEntityMetaDataMeshComponentValues& Values, const FEntityMetaDataMeshComponentCollision& Collision,
		const UStaticMesh& StaticMesh, TConstArrayView<TObjectPtr<UMaterialInterface>> OverrideMaterials,
		UE::SceneGraphAPI::Mass::FDetachedMassEntitySharedDesc& InOutDesc)
	{
		InOutDesc.ConstSharedFragments.Add(FInstancedStruct::Make(FMassStaticMeshFragment(&StaticMesh)));

		if (UE::SceneGraph::MeshVisualization::ShouldPublishMassVisualization(Values))
		{
			FMassVisualizationMeshFragment MeshFragment;
			UE::SceneGraph::MeshVisualization::BuildMassVisualization(Values, MeshFragment);
			// Collidable alone, as FMeshEntityComponentImpl_Mass::BuildVisualizationMeshFragment sets it for a loaded mesh
			MeshFragment.CollisionEnabled = Collision.IsCollidable();
			InOutDesc.ConstSharedFragments.Add(FInstancedStruct::Make(MeshFragment));

			if (!OverrideMaterials.IsEmpty())
			{
				FMassOverrideMaterialsFragment OverrideMaterialsFragment;
				OverrideMaterialsFragment.OverrideMaterials.Reserve(OverrideMaterials.Num());
				for (const TObjectPtr<UMaterialInterface>& Material : OverrideMaterials)
				{
					OverrideMaterialsFragment.OverrideMaterials.Emplace(Material.Get());
				}
				InOutDesc.ConstSharedFragments.Add(FInstancedStruct::Make(OverrideMaterialsFragment));
			}

#if WITH_EDITOR
			// Neither selected nor hidden by the editor, which only a loaded entity can be: hidden like an invisible mesh is
			FMassEditorVisualizationFragment EditorFragment;
			EditorFragment.bHiddenInEditor = !Values.IsVisible();
			InOutDesc.ConstSharedFragments.Add(FInstancedStruct::Make(EditorFragment));
#endif // WITH_EDITOR
		}

		// Neither a stats category nor custom primitive data, which only a loaded component gets
		if (IsEligibleForISMBatching(/*bIsStaticMesh*/ true, Values.IsVisible(), /*bHasMeshDrawCommandStatsCategory*/ false, /*bHasCustomPrimitiveData*/ false))
		{
			InOutDesc.Tags.Add(FMassRenderISMCandidateTag::StaticStruct());
		}
	}
} // UE::SceneGraphMass
#endif // WITH_EDITORONLY_DATA
