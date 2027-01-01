// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshEntityComponentImpl_Skinned.h"

#include "ActorPosePublisher.h"
#include "ActorPosePublisherOutputAdapter.h"

#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "SkeletalMeshDefaultModifierStackUserData.h"
#include "VerseModifierStack.h"
#include "HAL/IConsoleManager.h"

#include "AnimationRuntime.h"
#include "EntityMassHelper.h"
#include "Mass/ExecutionContext.h"
#include "MeshComponentHelper.h"
#include "MeshEntityComponent.h"
#include "Mass/EntityFragments.h"
#include "Mesh/MassEngineMeshFragments.h"
#include "ObjectCacheEventSink.h"
#include "PSOPrecache.h"
#include "SceneGraph.has_skeletal_animation.gen.h"
#include "SceneInterface.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalRenderPublic.h"
#include "SkinnedAssetEngineFunctions.h"
#include "SkinnedMeshComponentHelper.h"
#include "SkinnedMeshSceneProxyDesc.h"
#include "EntitySkeletalAnimation.h"
#include "ModifierStack/EntitySkeletonModifierStackImpl.h"
#include "AI/Navigation/NavigationElement.h"
#include "Assets/AssetTypes.h"
#include "VerseVM/VVMNames.h"
#include "Engine/SkinnedAsset.h"
#include "Graph/AnimNext_LODPose.h"
#include "Graph/UAFSystemOutputComponent.h"
#include "Module/ModuleEvents.h"
#include "Module/ModuleTaskContext.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "Engine/SkeletalMeshSocket.h"
#include "SpatialMath/Transform.h"

#if WITH_EDITORONLY_DATA
#include "MetaData/MeshMaterialSlots.h"
#endif // WITH_EDITORONLY_DATA

FEntitySkinnedAssetImplFragment::FEntitySkinnedAssetImplFragment(TNotNull<verse::mesh_component*> InOwner)
	: OwnerComponent(InOwner)
{
}

FMeshEntityComponentImpl_Skinned* FEntitySkinnedAssetImplFragment::GetImplementation() const
{
	verse::mesh_component* Owner = OwnerComponent.Get();
	return Owner ? Owner->GetImplementationAs<FMeshEntityComponentImpl_Skinned>() : nullptr;
}

FEntitySkinnedAssetFragment::FEntitySkinnedAssetFragment(TNotNull<const USkinnedAsset*> InAsset)
	: Asset(InAsset)
{
}

UMeshEntityComponentImpl_SkinnedLODProcessor::UMeshEntityComponentImpl_SkinnedLODProcessor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, EntityQuery(*this)
{
	bRequiresGameThreadExecution = false;
	ExecutionFlags = static_cast<int32>(EProcessorExecutionFlags::Standalone | EProcessorExecutionFlags::Client | EProcessorExecutionFlags::Editor);
}

void UMeshEntityComponentImpl_SkinnedLODProcessor::ConfigureQueries(const TSharedRef<FMassEntityManager>& EntityManager)
{
	EntityQuery.AddRequirement<FEntitySkinnedAssetImplFragment>(EMassFragmentAccess::ReadOnly);
}

void UMeshEntityComponentImpl_SkinnedLODProcessor::Execute(FMassEntityManager& EntityManager, FMassExecutionContext& ExecutionContext)
{
	const UObject* EntityManagerOwner = ExecutionContext.GetEntityManagerChecked().GetOwner();
	check(EntityManagerOwner);

	EntityQuery.ForEachEntityChunk(ExecutionContext,
		[](FMassExecutionContext& Context)
		{
			const TConstArrayView<FEntitySkinnedAssetImplFragment> ImplFragments = Context.GetFragmentView<FEntitySkinnedAssetImplFragment>();
			for (const FEntitySkinnedAssetImplFragment& ImplFragment : ImplFragments)
			{
				FMeshEntityComponentImpl_Skinned* Impl = ImplFragment.GetImplementation();
				if (Impl == nullptr)
				{
					continue;
				}

				Impl->ComputePredictedLODLevel();
			}
		});
}

void FMeshEntityComponentImpl_Skinned::OnOwnerBeginDestroy()
{
	Super::OnOwnerBeginDestroy();

#if WITH_EDITOR
	FObjectCacheEventSink::NotifySkinnedMeshChanged_Concurrent(this);
#endif
}

void FMeshEntityComponentImpl_Skinned::AddReferencedObjects(FReferenceCollector& Collector)
{
	Super::AddReferencedObjects(Collector);
	Collector.AddReferencedObject(ModifierStackImpl);
	DeformerHost.AddReferencedObjects(Collector);
}

#if WITH_EDITOR
void FMeshEntityComponentImpl_Skinned::PostAssetCompilation()
{
	if (IsAddedToWorld())
	{
		// The default deformer and the LOD count can change with the asset
		DeformerHost.CreateInstances();
	}
	RecreateRenderState();
}

void FMeshEntityComponentImpl_Skinned::PostSkeletalHierarchyChange()
{
	RecreateRenderState();
}
#endif

USkinnedAsset* FMeshEntityComponentImpl_Skinned::GetSkinnedAsset() const
{
	verse::mesh_component* MeshComponent = GetMeshComponent();
	return MeshComponent ? Cast<USkinnedAsset>(MeshComponent->GetUEAsset()) : nullptr;
}

IPrimitiveComponent* FMeshEntityComponentImpl_Skinned::GetPrimitiveComponentInterface()
{
	return this;
}

void FMeshEntityComponentImpl_Skinned::CreateRenderState(FRegisterComponentContext* Context)
{
	PrimitiveSceneDesc.PrimitiveComponentInterface = GetPrimitiveComponentInterface();

#if WITH_EDITOR
	FObjectCacheEventSink::NotifySkinnedMeshChanged_Concurrent(this);
#endif

	// Initialize local bounds prior to create render state.
	// CreateRenderState needs to have valid bound for correctly registering the scene primitive. 
	// However the local bounds are only updated during the render proxy creation. So we 
	// initialize the bounds here using the reference pose, not the current pose. If this turns out to 
	// not be sufficient in the future, we would need to evaluate the full UAF pose in order to compute 
	// the actual bound (costly)
	InitializeBounds();

	Super::CreateRenderState(Context);
}

void FMeshEntityComponentImpl_Skinned::DestroyRenderState()
{
	DestroyMeshObject();
	CachedComponentSpacePose.Reset();
	CachedComponentSpacePoseValidBones.Reset();

#if WITH_EDITOR
	FObjectCacheEventSink::NotifySkinnedMeshChanged_Concurrent(this);
#endif

	Super::DestroyRenderState();
}

void FMeshEntityComponentImpl_Skinned::InitializeMass(TNotNull<verse::entity*> Entity)
{
	FEntitySkinnedAssetImplFragment ImplFragment(GetMeshComponentChecked());
	UE::SceneGraphAPI::Mass::AddInitializationFragment(Entity, TConstStructView<FMassFragment>(ImplFragment));
	USkinnedAsset* SkinnedAsset = GetSkinnedAsset();
	check(SkinnedAsset);
	UE::SceneGraphAPI::Mass::AddConstFragmentToShare(Entity, FInstancedStruct::Make(FEntitySkinnedAssetFragment(SkinnedAsset)));
	UE::SceneGraphAPI::Mass::AddInitializationSignal(Entity, UE::Mass::Signals::MeshChanged);
}

void FMeshEntityComponentImpl_Skinned::OnInitialized()
{
	// Find a reference to our animation stack impl
	verse::mesh_component* MeshComponent = GetMeshComponent();

	// TInterfaceInstance check()s the interface, and bare mesh_component subclasses don't implement it
	bHasSkeletalAnimation = MeshComponent->GetClass()->ImplementsInterface(verse::has_skeletal_animation::StaticClass());
	if (!bHasSkeletalAnimation)
	{
		ModifierStackImpl = nullptr;
		return;
	}

	TInterfaceInstance<verse::has_skeletal_animation> HasSkeletalAnimation(MeshComponent);
	TIfNoRuntimeError<TNonNullPtr<verse::modifier_stack>> ModifierStack = HasSkeletalAnimation->GetSkeletalAnimation(verse::FExecutionContext::GetActiveContext());
	if (ModifierStack.GetNativeCallResult() == EVerseNativeCallResult::Valid)
	{
		// Rename to ensure replication outer - this can vary between old and new VM (old -> entity, new -> simulation_entity)
		if ((*ModifierStack)->GetOuter() != MeshComponent)
		{
			(*ModifierStack)->Rename(*(*ModifierStack)->GetName(), MeshComponent, REN_DoNotDirty | REN_DontCreateRedirectors);
		}
		(*ModifierStack)->SetImplClass(UEntitySkeletonModifierStackImpl::StaticClass());
		ModifierStackImpl = (*ModifierStack)->GetImplChecked<UEntitySkeletonModifierStackImpl>();
	}
}

void FMeshEntityComponentImpl_Skinned::BeginSimulation()
{
	Super::BeginSimulation();

	if (HasModifierStack())
	{
		ModifierStackImpl->OnBeginSimulation();
	}
}

void FMeshEntityComponentImpl_Skinned::EndSimulation()
{
	if (HasModifierStack())
	{
		ModifierStackImpl->OnEndSimulation();
	}

	Super::EndSimulation();
}

void FMeshEntityComponentImpl_Skinned::RegisterRenderProxyUpdate()
{
	Super::RegisterRenderProxyUpdate();

	// This will (in editor) run any initial pose generation so it is ready for the first render proxy update
	if (HasModifierStack())
	{
		ModifierStackImpl->MeshImpl = this;
		ModifierStackImpl->OnAddedToWorld();

		// TEMPORARY BRIDGE until constructor-seeded state is the override baseline (virtual_class):
		// seed the mesh asset's authored default modifiers onto the stack.
		static const IConsoleVariable* CVarEnable =
			IConsoleManager::Get().FindConsoleVariable(TEXT("Valkyrie.EnableSkeletalMeshDefaultModifiers"));
		if (CVarEnable != nullptr && CVarEnable->GetBool())
		{
			verse::modifier_stack* Stack = ModifierStackImpl->GetStack();
			if (Stack != nullptr && Stack->GetNumStackEntries() == 0 && verse::SkeletalAnimation::IsOutputObservable(Stack))
			{
				if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(GetSkinnedAsset()))
				{
					if (const USkeletalMeshDefaultModifierStackUserData* Defaults =
							SkeletalMesh->GetAssetUserData<USkeletalMeshDefaultModifierStackUserData>())
					{
						Defaults->WriteToStack(Stack);
					}
				}
			}
		}
	}
}

void FMeshEntityComponentImpl_Skinned::AddToWorld()
{
	// Before Super: the mesh object decides at creation whether each LOD is skinned by the deformer
	DeformerHost.CreateInstances();

	Super::AddToWorld();
}

void FMeshEntityComponentImpl_Skinned::RemoveFromWorld()
{
	if (HasModifierStack())
	{
		ModifierStackImpl->OnRemoveFromWorld();
		ModifierStackImpl->MeshImpl = nullptr;
	}

	Super::RemoveFromWorld();

	DeformerHost.DestroyInstances();
}

FBoxSphereBounds FMeshEntityComponentImpl_Skinned::ComputeBounds(const FTransform& LocalToWorld) const
{
	return LocalBounds.TransformBy(LocalToWorld);
}

FBoxSphereBounds FMeshEntityComponentImpl_Skinned::ComputeLocalBounds() const
{
	return LocalBounds;
}

bool FMeshEntityComponentImpl_Skinned::ShouldCreateRenderState() const
{
	// It is especially important to avoid creating a render state for an invalid or compiling skinned asset.
	// The shader compiler might try to replace materials on a component that has a render state but doesn't
	// even have a render proxy which would cause huge game-thread stalls in render state recreation code that
	// doesn't have to be run in the first place.
	if (GetSkinnedAsset() == nullptr)
	{
		UE_LOGF(LogSkeletalMesh, Verbose, "ShouldCreateRenderState returned false for %ls (SkinnedAsset is null)", *GetFullName());
		return false;
	}

	// The render state will be recreated after compilation finishes in case it is skipped here.
	if (GetSkinnedAsset()->IsCompiling())
	{
		UE_LOGF(LogSkeletalMesh, Verbose, "ShouldCreateRenderState returned false for %ls (SkinnedAsset is not ready)", *GetFullName());
		return false;
	}

	return true;
}

void FMeshEntityComponentImpl_Skinned::OnRenderAssetFirstLodChange(const UStreamableRenderAsset* RenderAsset, int32 FirstLodIndex)
{
	if (PredictedLODLevel < FirstLodIndex)
	{
		// ue-todo - The streamer has forced the LOD down and we need to recreate our proxy with that info.
		//           This implementation appears to create first and then set its own lod level afterwards.
		PredictedLODLevel = FirstLodIndex;
		MarkRenderStateDirty();
	}
}

void FMeshEntityComponentImpl_Skinned::GetStreamingRenderAssetInfo(FStreamingTextureLevelContext& LevelContext, TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamingRenderAssets) const
{
	USkinnedAsset* SkinnedAsset = GetSkinnedAsset();

	if (!SkinnedAsset)
	{
		return;
	}

	const FBoxSphereBounds& Bounds = GetBounds();

	const int32 NumMaterials = SkinnedAsset->GetMaterials().Num();
	for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials; ++MaterialIndex)
	{
		FPrimitiveMaterialInfo MaterialData;
		MaterialData.Material = FSkinnedMeshComponentHelper::GetMaterial(*this, MaterialIndex);
		MaterialData.UVChannelData = SkinnedAsset->GetUVChannelData(MaterialIndex);
		MaterialData.PackedRelativeBox = PackedRelativeBox_Identity;

		if (MaterialData.IsValid())
		{
			LevelContext.ProcessMaterial(Bounds, MaterialData, 1.0f, OutStreamingRenderAssets, false);
		}
	}

	if (SkinnedAsset->IsStreamable())
	{
		const float TexelFactor = Bounds.SphereRadius * 2.f;

		OutStreamingRenderAssets.Emplace(SkinnedAsset, Bounds, TexelFactor, PackedRelativeBox_Identity, false, false);
	}
}

void FMeshEntityComponentImpl_Skinned::InitializeSceneProxyDescDynamicProperties()
{
	Super::InitializeSceneProxyDescDynamicProperties();

	// Destroy any existing mesh object
	DestroyMeshObject();

	GetMaterialsFromComponent(OverrideMaterials);
	EnsureOverrideMaterialsReady();
	SceneProxyDesc.SetOverrideMaterials(OverrideMaterials);
	SceneProxyDesc.SkinCacheUsage = {};
	SceneProxyDesc.MaterialRelevance = GetMaterialRelevance(GetScene()->GetShaderPlatform());
	SceneProxyDesc.SkinnedAsset = GetSkinnedAsset();
	SceneProxyDesc.MinLODLevel = FSkinnedMeshComponentHelper::ComputeMinLOD(*this);
	SceneProxyDesc.bPerBoneMotionBlur = true;
	if (const verse::mesh_component* MeshComponent = GetMeshComponent())
	{
		SceneProxyDesc.bEvaluateWorldPositionOffset = MeshComponent->GetEvaluateWorldPositionOffset();
		SceneProxyDesc.WorldPositionOffsetDisableDistance = MeshComponent->GetWorldPositionOffsetDisableDistance();
	}

	// Process hidden materials
	const bool bSkipHiddenMaterialProcessing = HiddenMaterialSlotNames.IsEmpty() && HideableComponentLODInfo.IsEmpty();
	if (!bSkipHiddenMaterialProcessing)
	{
		// Rebuild owned per-LOD component-LOD-info from the current hidden-slot set
		RebuildHiddenMaterialsLODInfo();
		SceneProxyDesc.SetLODInfo(MakeArrayView(HideableComponentLODInfo));
	}

	// Create mesh object
	SceneProxyDesc.MeshDeformerInstances = &DeformerHost.GetInstances();
	MeshObject = CreateMeshObject();
	SceneProxyDesc.MeshObject = MeshObject;
}

FPrimitiveSceneProxy* FMeshEntityComponentImpl_Skinned::CreateSceneProxy()
{
	FSceneInterface* Scene = GetWorldChecked()->Scene;
	check(Scene);	// See if we need to support this case

	if (USkinnedAsset* SkinnedAsset = GetSkinnedAsset())
	{
		// Prevent accessing the RenderData during async compilation. The RenderState will be recreated when compilation finishes.
		if (SkinnedAsset->IsCompiling())
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "Skipping CreateSceneProxy for UMeshEntityComponentImpl_Skinned %ls (SkinnedAsset is not ready)", *GetFullName());
			return nullptr;
		}

		if (SkinnedAsset->GetResourceForRendering() == nullptr)
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "Skipping CreateSceneProxy for UMeshEntityComponentImpl_Skinned %ls (RenderData is null)", *GetFullName());
			return nullptr;
		}

		if (!SkinnedAsset->GetResourceForRendering()->IsInitialized())
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "Skipping CreateSceneProxy for UMeshEntityComponentImpl_Skinned %ls (RenderData is not initialized)", *GetFullName());
			return nullptr;
		}

#if !WITH_EDITOR && UE_WITH_PSO_PRECACHING
		if (CheckPSOPrecachingAndBoostPriority() && GetPSOPrecacheProxyCreationStrategy() == EPSOPrecacheProxyCreationStrategy::DelayUntilPSOPrecached)
		{
			UE_LOGF(LogSkeletalMesh, Verbose, "Skipping CreateSceneProxy for UMeshEntityComponentImpl_Skinned %ls (component PSOs are still compiling)", *GetFullName());
			return nullptr;
		}
#endif

		InitializeSceneProxyDescDynamicProperties();

		FSkeletalMeshRenderData* SkelMeshRenderData = FSkinnedMeshComponentHelper::GetSkeletalMeshRenderData(*this);
		check(SkelMeshRenderData);
		check(SkelMeshRenderData->IsInitialized());

		check(SceneProxyDesc.Scene);
		check(SceneProxyDesc.Scene == Scene);
		check(SceneProxyDesc.World == Scene->GetWorld());
		check(SceneProxyDesc.FeatureLevel == Scene->GetFeatureLevel());
		check(SceneProxyDesc.ComponentId == PrimitiveSceneData.PrimitiveSceneId);
		check(SceneProxyDesc.MeshObject);

		LLM_SCOPE(ELLMTag::SkeletalMesh);

		PrimitiveSceneData.SceneProxy =  FSkinnedMeshSceneProxyDesc::CreateSceneProxy(SceneProxyDesc, bHideSkin);

		ComputePredictedLODLevel();
		InitializeSkinning();

		return PrimitiveSceneData.SceneProxy;
	}

	return nullptr;
}

int32 FMeshEntityComponentImpl_Skinned::FindSkinnedAssetSlotIndex(const USkinnedAsset& InAsset, FName InSlotName)
{
	const TArray<FSkeletalMaterial>& MaterialsArray = InAsset.GetMaterials();
	for (int32 MaterialIndex = 0; MaterialIndex < MaterialsArray.Num(); ++MaterialIndex)
	{
		if (InSlotName == MaterialsArray[MaterialIndex].MaterialSlotName)
		{
			return MaterialIndex;
		}
	}
	return INDEX_NONE;
}

#if WITH_EDITORONLY_DATA
UE::SceneGraph::MeshMaterialSlots::FSlotReader FMeshEntityComponentImpl_Skinned::MakeMaterialSlotReader()
{
	UE::SceneGraph::MeshMaterialSlots::FSlotReader SlotReader;
	SlotReader.GetNumSlots = [](const UObject& Asset) -> int32
	{
		const USkinnedAsset* SkinnedAsset = Cast<USkinnedAsset>(&Asset);
		return SkinnedAsset != nullptr ? SkinnedAsset->GetMaterials().Num() : 0;
	};
	SlotReader.GetSlotIndex = [](const UObject& Asset, FName SlotName) -> int32
	{
		const USkinnedAsset* SkinnedAsset = Cast<USkinnedAsset>(&Asset);
		return SkinnedAsset != nullptr ? FindSkinnedAssetSlotIndex(*SkinnedAsset, SlotName) : int32(INDEX_NONE);
	};
	SlotReader.GetSlotMaterial = [](const UObject& Asset, int32 SlotIndex) -> UMaterialInterface*
	{
		const USkinnedAsset* SkinnedAsset = Cast<USkinnedAsset>(&Asset);
		if (SkinnedAsset == nullptr)
		{
			return nullptr;
		}
		const TArray<FSkeletalMaterial>& MaterialsArray = SkinnedAsset->GetMaterials();
		return MaterialsArray.IsValidIndex(SlotIndex) ? MaterialsArray[SlotIndex].MaterialInterface.Get() : nullptr;
	};
	return SlotReader;
}
#endif // WITH_EDITORONLY_DATA

int32 FMeshEntityComponentImpl_Skinned::GetMaterialSlotIndex(FName InMaterialSlotName) const
{
	USkinnedAsset* SkinnedAsset = GetSkinnedAsset();
	return SkinnedAsset != nullptr ? FindSkinnedAssetSlotIndex(*SkinnedAsset, InMaterialSlotName) : INDEX_NONE;
}

void FMeshEntityComponentImpl_Skinned::SetMaterialSlotHidden(FName InMaterialSlotName, bool bHidden)
{
	if (bHidden)
	{
		HiddenMaterialSlotNames.Add(InMaterialSlotName);
	}
	else
	{
		HiddenMaterialSlotNames.Remove(InMaterialSlotName);
	}

	MarkRenderStateDirty();
}

void FMeshEntityComponentImpl_Skinned::RebuildHiddenMaterialsLODInfo()
{
	HideableComponentLODInfo.Reset();

	USkinnedAsset* SkinnedAsset = GetSkinnedAsset();
	if (!SkinnedAsset)
	{
		return;
	}


	FSkeletalMeshRenderData* RenderData = SkinnedAsset->GetResourceForRendering();
	const int32 NumLODs = RenderData ? RenderData->LODRenderData.Num() : SkinnedAsset->GetLODNum();
	const int32 NumMaterials = SkinnedAsset->GetMaterials().Num();
	HideableComponentLODInfo.SetNum(NumLODs);

	// 1. Resolve hidden slot names to material indices. 
	TSet<int32> HiddenIndices;
	for (const FName& SlotName : HiddenMaterialSlotNames)
	{
		const int32 Index = GetMaterialSlotIndex(SlotName);
		if (Index != INDEX_NONE)
		{
			HiddenIndices.Add(Index);
		}
	}

	// 2. For each LOD:
	//   * Resolve mesh section to material index
	//   * Check if that material index is visible/hidden 
	for (int32 LODIdx = 0; LODIdx < NumLODs; LODIdx++)
	{
		TArray<bool>& HiddenMaterials = HideableComponentLODInfo[LODIdx].HiddenMaterials;
		HiddenMaterials.Init(false, NumMaterials);

		if (!RenderData || !RenderData->LODRenderData.IsValidIndex(LODIdx))
		{
			continue;
		}

		const FSkeletalMeshLODInfo* LODInfo = SkinnedAsset->GetLODInfo(LODIdx);
		const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIdx];

		for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); ++SectionIndex)
		{
			const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];

			// Match the proxy's remap: start from Section.MaterialIndex, then override via LODMaterialMap if present and valid.
			int32 UseMaterialIndex = Section.MaterialIndex;
			if (LODInfo && SectionIndex < LODInfo->LODMaterialMap.Num() && SkinnedAsset->IsValidMaterialIndex(LODInfo->LODMaterialMap[SectionIndex]))
			{
				UseMaterialIndex = LODInfo->LODMaterialMap[SectionIndex];
			}

			if (HiddenMaterials.IsValidIndex(UseMaterialIndex) && HiddenIndices.Contains(UseMaterialIndex))
			{
				HiddenMaterials[UseMaterialIndex] = true;
			}
		}
	}
}

void FMeshEntityComponentImpl_Skinned::SetParameterFromProperty(const FProperty* InProperty)
{
	if (const FObjectProperty* ObjectProperty = CastField<FObjectProperty>(InProperty))
	{
		verse::mesh_component* MeshComponent = GetMeshComponent();
		if (verse::material* Material = Cast<verse::material>(ObjectProperty->GetObjectPropertyValue_InContainer(MeshComponent)))
		{
			if (int32 SlotIndex = GetMaterialSlotIndex(Verse::Names::UEPropToVerseFName(ObjectProperty->GetFName())); SlotIndex != INDEX_NONE)
			{
				MeshComponent->SetMaterial(Material, SlotIndex);
			}
		}
	}
}

void FMeshEntityComponentImpl_Skinned::UpdateRenderProxy(float DeltaTime)
{
	const bool bHadDirtyTransform = bRenderTransformDirty;
	UpdateSkinning();

	if (bHadDirtyTransform || bRenderTransformDirty)
	{
		// A transform or pose update after render-state creation must let the EndFrame post-phase re-enqueue the deformer with the new state.
		DeformerHost.InvalidateLastEnqueuedFrame();
	}

	Super::UpdateRenderProxy(DeltaTime);
}

IMaterial* FMeshEntityComponentImpl_Skinned::GetMaterial(int32 MaterialIndex) const
{
	return FSkinnedMeshComponentHelper::GetMaterial(*this, MaterialIndex);
}

int32 FMeshEntityComponentImpl_Skinned::GetNumMaterials() const
{
	if (USkinnedAsset* SkinnedAsset = GetSkinnedAsset())
	{
		return SkinnedAsset->GetMaterials().Num();
	}
	return 0;
}

void FMeshEntityComponentImpl_Skinned::GetMaterialSlotsOverlayMaterial(TArray<TObjectPtr<UMaterialInterface>>& OutMaterialSlotOverlayMaterials) const
{
	FMeshComponentHelper::GetMaterialSlotsOverlayMaterial(*this, OutMaterialSlotOverlayMaterials);
}

FMaterialRelevance FMeshEntityComponentImpl_Skinned::GetMaterialRelevance(EShaderPlatform InShaderPlatform) const
{
	return FMeshComponentHelper::GetMaterialRelevance(*this, InShaderPlatform);
}

UMaterialInterface* FMeshEntityComponentImpl_Skinned::GetOverlayMaterial() const
{
	return SceneProxyDesc.OverlayMaterial;
}

const TArray<TObjectPtr<UMaterialInterface>>& FMeshEntityComponentImpl_Skinned::GetComponentMaterialSlotsOverlayMaterial() const
{
	return SceneProxyDesc.MaterialSlotsOverlayMaterial;
}

void FMeshEntityComponentImpl_Skinned::GetDefaultMaterialSlotsOverlayMaterial(TArray<TObjectPtr<UMaterialInterface>>& AssetMaterialSlotOverlayMaterials) const
{
	FSkinnedMeshComponentHelper::GetDefaultMaterialSlotsOverlayMaterial(*this, AssetMaterialSlotOverlayMaterials);
}

void FMeshEntityComponentImpl_Skinned::GetUsedMaterials(TArray<UMaterialInterface*>& OutMaterials, bool bGetDebugMaterials) const
{
	FSkinnedMeshComponentHelper::GetUsedMaterials(*this, OutMaterials, bGetDebugMaterials);
}

FMeshEntityComponentImpl_Skinned::~FMeshEntityComponentImpl_Skinned()
{
	while (!BoundPosePublishers.IsEmpty())
	{
		UnbindPosePublisher(*BoundPosePublishers.Last());
	}
}

void FMeshEntityComponentImpl_Skinned::UnbindPosePublisher(UE::EntitySkeletalAnimation::FActorPosePublisher& InPublisher)
{
	if (InPublisher.OutputAdapter != nullptr)
	{
		InPublisher.OutputAdapter->ClearTarget();
	}
	InPublisher.BoundTargetImpl = nullptr;
	BoundPosePublishers.RemoveSingleSwap(&InPublisher);
}

UE::UAF::ISystemOutputAdapter::FInputData FMeshEntityComponentImpl_Skinned::GetInputData() const
{
	// This function is called on a worker thread but we are good to access the properties because:
	// - GetSkinnedAsset() accesses data that never changes after construction
	// - PredictedLODLevel can be mutated at any point, but we read it atomically and deal with variance of LOD results when we generate render data
	return UE::UAF::ISystemOutputAdapter::FInputData(Cast<USkeletalMesh>(GetSkinnedAsset()), PredictedLODLevel);
}

void FMeshEntityComponentImpl_Skinned::SignalOutputWritten(const UE::UAF::FModuleTaskContext& InContext)
{
	// Nothing to do here. We signal the render thread in SignalOutputFinalized below.
}

void FMeshEntityComponentImpl_Skinned::SignalOutputFinalized(const UE::UAF::FModuleTaskContext& InContext)
{
	// Signal on the GT that the pose is complete (this function is called on a worker thread)
	InContext.QueueOutputTraitEvent(
		MakeTraitEvent<FAnimNextModule_ActionEvent>([WeakOwner = TWeakObjectPtr<verse::mesh_component>(GetMeshComponent())]()
		{
			// Resolve the current render impl from the owner; never touch a stale impl pointer (the impl can
			// be reset/replaced while the owner stays alive).
			verse::mesh_component* Owner = WeakOwner.Get();
			if (FMeshEntityComponentImpl* MeshImpl = Owner ? Owner->GetImplementationAs<FMeshEntityComponentImpl>() : nullptr)
			{
				MeshImpl->SignalRenderProxyUpdate();
			}
		})
	);
}

UPhysicsAsset* FMeshEntityComponentImpl_Skinned::GetPhysicsAsset() const
{
	if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(GetSkinnedAsset()))
	{
		return SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset();
	}

	return nullptr;
}

UBodySetup* FMeshEntityComponentImpl_Skinned::GetBodySetup() const
{
	if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(GetSkinnedAsset()))
	{
		return SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetBodySetup();
	}

	return nullptr;
}

FSkeletalMeshObject* FMeshEntityComponentImpl_Skinned::CreateMeshObject() const
{
	return FSkinnedMeshSceneProxyDesc::CreateMeshObject(SceneProxyDesc);
}

void FMeshEntityComponentImpl_Skinned::DestroyMeshObject()
{
	DeformerHost.ReleaseResources();
	RenderLODIndex = INDEX_NONE;

	if (MeshObject)
	{
		MeshObject->ReleaseResources();
		BeginCleanup(MeshObject);
		MeshObject = nullptr;
	}
}

void FMeshEntityComponentImpl_Skinned::InitializeSkinning()
{
	WriteSerialNumber = 0;
	LastRenderOutputSystemRef = FUAFWeakSystemReference();
	UpdateSkinning(true);
}

void FMeshEntityComponentImpl_Skinned::InitializeBounds()
{
	USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(GetSkinnedAsset());
	check(SkeletalMesh);

	LocalBounds = SkeletalMesh->GetBounds();
}

verse::modifier_stack* FMeshEntityComponentImpl_Skinned::GetModifierStack() const
{
	return ModifierStackImpl ? ModifierStackImpl->GetStack().Get() : nullptr;
}

bool FMeshEntityComponentImpl_Skinned::HasModifierStack() const
{
	// has_skeletal_animation owners always get a stack in OnInitialized, so a missing one is a bug
	return bHasSkeletalAnimation ? ensure(ModifierStackImpl != nullptr) : false;
}

bool FMeshEntityComponentImpl_Skinned::IsPoseOutputObservable() const
{
	if (HasModifierStack())
	{
		return verse::SkeletalAnimation::IsOutputObservable(ModifierStackImpl->GetStack());
	}

	const verse::mesh_component* MeshComponent = GetMeshComponent();
	return MeshComponent != nullptr && verse::SkeletalAnimation::IsOutputObservable(MeshComponent->GetWorld());
}

FUAFWeakSystemReference FMeshEntityComponentImpl_Skinned::ResolveRenderOutputSystem() const
{
	if (!IsPoseOutputObservable())
	{
		return FUAFWeakSystemReference();
	}

	// FActorPosePublisher's external output takes precedence over the stack
	if (ExternalRenderOutputSystemRef.IsValid())
	{
		return ExternalRenderOutputSystemRef;
	}

	return HasModifierStack() ? ModifierStackImpl->GetRenderOutputSystemRef() : FUAFWeakSystemReference();
}

void FMeshEntityComponentImpl_Skinned::UpdateSkinning(bool bInRenderStateRecreating)
{
	if(MeshObject)
	{
		FTaskTagScope TaskTagScope(ETaskTag::EParallelGameThread);

		// Bring the modifier_stack(skeleton) up to date before reading the pose.
		if (ModifierStackImpl)
		{
			if (bInRenderStateRecreating)
			{
				// Recreating the render state is an 'I need a pose now' request: if none can be read we fall back to
				// uploading the reference pose below, which shows as a one-frame T-pose. Force a full reconcile rather
				// than trusting the dirty flag, so the UAF systems are built and initially ticked before the read even
				// if this stack is not currently flagged as invalidated.
				ModifierStackImpl->ReconcileModifierSystems();
			}
			else
			{
				// The per-frame path. This runs for every skinned mesh every frame, so it must stay cheap:
				// ReconcilePendingStructure is a single bool test unless the stack was actually invalidated.
				ModifierStackImpl->ReconcilePendingStructure();
			}
		}

		// Here we attempt to read the pose from the UAF pose component that we assume is attached to our modifier stack
		// This will check the serial number (key) that we pass into FUAFSystemOutputComponent::GenerateRenderData
		// against the internal component's serial, and if they differ will call back into the ReadOutputPose lambda.
		// If no pose has been written, then we assume no buffer update needs to occur.

		bool bPoseWasRead = false;

		// Motion-vector pose serial numnbers for this upload, advanced once per anim tick via FUAFSystemOutputComponent
		uint32 CurrentPoseSerialNumber = 0;
		uint32 PreviousPoseSerialNumber = 0;

		// A new render-output system's serials don't continue the previous system's, so its first pose resets the bone history.
		bool bHasNewRenderOutputSystem = false;

		auto ReadOutputPose = [this, bInRenderStateRecreating, &CurrentPoseSerialNumber, &PreviousPoseSerialNumber, &bHasNewRenderOutputSystem](uint32 InSerialNumber, const FAnimNextGraphLODPose& InPose, const FAnimNextGraphReferencePose& InRefPose)
		{
			WriteSerialNumber = InSerialNumber;

			USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(GetSkinnedAsset());
			check(SkeletalMesh);
			const int32 MeshLOD = PredictedLODLevel;

			FMemMark MemMark(FMemStack::Get());

			// Build render matrices from pose
			const UE::UAF::FReferencePose& ReferencePose = InPose.LODPose.GetRefPose();
			const TArray<FMatrix44f>& RefBasesInvMatrix = SkeletalMesh->GetRefBasesInvMatrix();

			const TArrayView<const FBoneIndexType> MeshBoneIndexToParentMeshBoneIndexMap = ReferencePose.GetMeshBoneIndexToParentMeshBoneIndexMap();
			const TArrayView<const FBoneIndexType> LODBoneIndexToMeshBoneIndexMap = ReferencePose.GetLODBoneIndexToMeshBoneIndexMap(InPose.LODPose.LODLevel);

			checkf(LODBoneIndexToMeshBoneIndexMap.Num() == InPose.LODPose.GetNumBones(), TEXT("Buffer mismatch: %d:%d"), LODBoneIndexToMeshBoneIndexMap.Num(), InPose.LODPose.GetNumBones());

			// Built directly into the cache read by bone/socket transform queries.
			TArray<FMatrix44f, TMemStackAllocator<>> ReferenceToLocalMatrices;
			CachedComponentSpacePose.SetNumUninitialized(MeshBoneIndexToParentMeshBoneIndexMap.Num(), EAllowShrinking::No);
			CachedComponentSpacePoseValidBones.Init(false, MeshBoneIndexToParentMeshBoneIndexMap.Num());
			ReferenceToLocalMatrices.SetNumUninitialized(MeshBoneIndexToParentMeshBoneIndexMap.Num());

			const int32 NumPoseLODBones = InPose.LODPose.GetNumBones();
			const FBoneIndexType* RESTRICT MeshBoneIndexToParentMeshBoneIndexMapPtr = MeshBoneIndexToParentMeshBoneIndexMap.GetData();
			const FBoneIndexType* RESTRICT LODBoneIndexToMeshBoneIndexMapPtr = LODBoneIndexToMeshBoneIndexMap.GetData();
			FTransform* RESTRICT ComponentSpaceData = CachedComponentSpacePose.GetData();

			// First bone (if we have one) is always root bone, and it doesn't have a parent.
			{
				check(LODBoneIndexToMeshBoneIndexMap[0] == 0);
				ComponentSpaceData[0] = InPose.LODPose.LocalTransformsView[0];
				CachedComponentSpacePoseValidBones[0] = true;
				checkSlow(ComponentSpaceData[0].IsRotationNormalized());
				checkSlow(!ComponentSpaceData[0].ContainsNaN());
				const FMatrix44f ReferenceToLocal = (FMatrix44f)ComponentSpaceData[0].ToMatrixWithScale();
				VectorMatrixMultiply(&ReferenceToLocalMatrices[0], &RefBasesInvMatrix[0], &ReferenceToLocal);
			}

			for (int32 LODBoneIndex = 1; LODBoneIndex < NumPoseLODBones; ++LODBoneIndex)
			{
				const FBoneIndexType MeshBoneIndex = LODBoneIndexToMeshBoneIndexMapPtr[LODBoneIndex];

				// Skip virtual bones.
				if (MeshBoneIndex >= RefBasesInvMatrix.Num())
				{
					ensureMsgf(SkeletalMesh->GetRefSkeleton().GetRequiredVirtualBones().Num() > 0, TEXT("Trying to reference bone %d in skeletal mesh [%s] with %d bones and no virtual bones."), MeshBoneIndex, *GetNameSafe(SkeletalMesh), RefBasesInvMatrix.Num());
					ComponentSpaceData[MeshBoneIndex] = FTransform::Identity;
					continue;
				}

				const FTransform LocalSpaceTransform = InPose.LODPose.LocalTransformsView[LODBoneIndex];

				const FBoneIndexType ParentMeshBoneIndex = MeshBoneIndexToParentMeshBoneIndexMapPtr[MeshBoneIndex];

				const FTransform* RESTRICT ParentComponentSpaceTransform = ComponentSpaceData + ParentMeshBoneIndex;

				FTransform* RESTRICT ComponentSpaceTransform = ComponentSpaceData + MeshBoneIndex;

				FTransform::Multiply(ComponentSpaceTransform, &LocalSpaceTransform, ParentComponentSpaceTransform);
				CachedComponentSpacePoseValidBones[MeshBoneIndex] = true;

				ComponentSpaceTransform->NormalizeRotation();

				checkSlow(ComponentSpaceTransform->IsRotationNormalized());
				checkSlow(!ComponentSpaceTransform->ContainsNaN());

				const FMatrix44f ReferenceToLocal = (FMatrix44f)ComponentSpaceTransform->ToMatrixWithScale();
				VectorMatrixMultiply(&ReferenceToLocalMatrices[MeshBoneIndex], &RefBasesInvMatrix[MeshBoneIndex], &ReferenceToLocal);
			}

			if (MeshLOD < InPose.LODPose.LODLevel)
			{
				// If we evaluate the animation with lower quality than the visual mesh, we might
				// have some transforms that we didn't compute. We'll grab the reference pose for them.
				const TArrayView<const FBoneIndexType> LODBoneIndexToMeshBoneIndexMapForMeshLOD = ReferencePose.GetLODBoneIndexToMeshBoneIndexMap(MeshLOD);

				const int32 NumMeshLODBones = LODBoneIndexToMeshBoneIndexMapForMeshLOD.Num();
				check(NumPoseLODBones <= NumMeshLODBones);

				const FBoneIndexType* RESTRICT LODBoneIndexToMeshBoneIndexMapForMeshLODPtr = LODBoneIndexToMeshBoneIndexMapForMeshLOD.GetData();

				for (int32 LODBoneIndex = NumPoseLODBones; LODBoneIndex < NumMeshLODBones; ++LODBoneIndex)
				{
					const FBoneIndexType MeshBoneIndex = LODBoneIndexToMeshBoneIndexMapForMeshLODPtr[LODBoneIndex];

					// Skip virtual bones.
					if (MeshBoneIndex >= RefBasesInvMatrix.Num())
					{
						ComponentSpaceData[MeshBoneIndex] = FTransform::Identity;
						continue;
					}

					const FTransform LocalSpaceTransform = ReferencePose.GetRefPoseTransform(LODBoneIndex);

					const FBoneIndexType ParentMeshBoneIndex = MeshBoneIndexToParentMeshBoneIndexMapPtr[MeshBoneIndex];

					const FTransform* RESTRICT ParentComponentSpaceTransform = ComponentSpaceData + ParentMeshBoneIndex;

					FTransform* RESTRICT ComponentSpaceTransform = ComponentSpaceData + MeshBoneIndex;

					FTransform::Multiply(ComponentSpaceTransform, &LocalSpaceTransform, ParentComponentSpaceTransform);
					CachedComponentSpacePoseValidBones[MeshBoneIndex] = true;

					ComponentSpaceTransform->NormalizeRotation();

					checkSlow(ComponentSpaceTransform->IsRotationNormalized());
					checkSlow(!ComponentSpaceTransform->ContainsNaN());

					const FMatrix44f ReferenceToLocal = (FMatrix44f)ComponentSpaceTransform->ToMatrixWithScale();
					VectorMatrixMultiply(&ReferenceToLocalMatrices[MeshBoneIndex], &RefBasesInvMatrix[MeshBoneIndex], &ReferenceToLocal);
				}
			}

			// Calc bounds
			auto CalcMeshBound = [this, SkeletalMesh](TConstArrayView<FTransform> InComponentTransforms, FBoxSphereBounds& OutLocalBounds)
			{
				const UPhysicsAsset* PhysicsAsset = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset();

				if(PhysicsAsset != nullptr && PhysicsAsset->SkeletalBodySetups.Num())
				{
					FBox LocalBox;
					
					auto CalcBoundsFromPhysicsAsset = [this, SkeletalMesh](const UPhysicsAsset* InPhysicAsset, TConstArrayView<FTransform> InComponentTransforms, FBox& OutLocalBounds)
					{
						OutLocalBounds = FBox(ForceInit);

						const FReferenceSkeleton& RefSkeleton = SkeletalMesh->GetRefSkeleton();
						TConstArrayView<int32> BodyIndexRefs = InPhysicAsset->BoundsBodies;
						TConstArrayView<TObjectPtr<USkeletalBodySetup>> SkeletalBodySetups = InPhysicAsset->SkeletalBodySetups;

						// Then iterate over bodies we want to consider, calculating bounding box for each
						const int32 BodySetupNum = BodyIndexRefs.Num();
						for(int32 BodySetupIndex = 0; BodySetupIndex < BodySetupNum; ++BodySetupIndex)
						{
							const int32 BodyIndex = BodyIndexRefs[BodySetupIndex];
							const UBodySetup* BodySetup = SkeletalBodySetups[BodyIndex];

							if (BodySetupIndex + 1 < BodySetupNum)
							{
								int32 NextIndex = BodyIndexRefs[BodySetupIndex + 1];
								FPlatformMisc::Prefetch(SkeletalBodySetups[NextIndex]);
								FPlatformMisc::Prefetch(SkeletalBodySetups[NextIndex], PLATFORM_CACHE_LINE_SIZE);
							}

							const int32 BoneIndex = RefSkeleton.FindBoneIndex(BodySetup->BoneName);
							if (IsCachedBoneValid(BoneIndex))
							{
								FBox BodySetupLocalBounds = BodySetup->AggGeom.CalcAABB(InComponentTransforms[BoneIndex]);

								auto SanitizeScaledBounds = [](FBox& InBounds)
								{
									if (InBounds.Min.X > InBounds.Max.X)
									{
										Swap(InBounds.Min.X, InBounds.Max.X);
									}

									if (InBounds.Min.Y > InBounds.Max.Y)
									{
										Swap(InBounds.Min.Y, InBounds.Max.Y);
									}

									if (InBounds.Min.Z > InBounds.Max.Z)
									{
										Swap(InBounds.Min.Z, InBounds.Max.Z);
									}
								};

								SanitizeScaledBounds(BodySetupLocalBounds);

								OutLocalBounds += BodySetupLocalBounds;
							}
						};

						// No bounds body on a posed bone: the mesh's reference bounds, carried by the root
						if (!OutLocalBounds.IsValid)
						{
							// Matrices: FTransform composition is not exact with rotation and non-uniform scale
							const FMatrix RefToPosedRoot = RefSkeleton.GetRefBonePose()[0].ToInverseMatrixWithScale() * InComponentTransforms[0].ToMatrixWithScale();
							OutLocalBounds = SkeletalMesh->GetBounds().GetBox().TransformBy(RefToPosedRoot);
							return;
						}

						auto SanitizeZeroBounds = [](FBox& InBox)
						{
							const float MinBoundSize = 1.f;
							const FVector BoxSize = InBox.GetSize();

							if(BoxSize.GetMin() < MinBoundSize)
							{
								const FVector ExpandByDelta ( FMath::Max<FVector::FReal>(0, MinBoundSize - BoxSize.X), FMath::Max<FVector::FReal>(0, MinBoundSize - BoxSize.Y), FMath::Max<FVector::FReal>(0, MinBoundSize - BoxSize.Z) );
								InBox = InBox.ExpandBy(ExpandByDelta * 0.5f);	//expand by applies to both directions with GetSize applies to total size so divide by 2
							}
						};

						SanitizeZeroBounds(OutLocalBounds);
					};

					CalcBoundsFromPhysicsAsset(PhysicsAsset, InComponentTransforms, LocalBox);
					OutLocalBounds = FBoxSphereBounds(LocalBox);
				}
				// Fallback is to use the one from the skeletal mesh.
				// Usually pretty bad in terms of accuracy of where the SkelMesh Bounds are located (i.e. usually bigger than it needs to be)
				else
				{
					OutLocalBounds = SkeletalMesh->GetBounds();
				}
			};

			CalcMeshBound(CachedComponentSpacePose, LocalBounds);

			FSkinnedMeshSceneProxyDynamicData DynamicData;
			DynamicData.Name = GetMeshComponent()->GetFName();
			DynamicData.ComponentWorldTransform = GetTransform();
			DynamicData.CurrentBoneTransformFrame = GFrameCounter;
			DynamicData.CurrentBoneTransformRevisionNumber = CurrentPoseSerialNumber;
			DynamicData.PreviousBoneTransformRevisionNumber = PreviousPoseSerialNumber;
			DynamicData.ReferenceToLocalMatrices = ReferenceToLocalMatrices;
			DynamicData.NumLODs = FSkinnedMeshComponentHelper::GetNumLODs(*this);
			DynamicData.bUseReferenceToLocalMatrices = true;
			DynamicData.bRenderStateRecreating = bInRenderStateRecreating;
			DynamicData.MeshDeformerInstances = &DeformerHost.GetInstances();
			DynamicData.bHasMeshDeformerInstance = DeformerHost.GetInstance() != nullptr;

			MeshObject->Update(
				MeshLOD,
				DynamicData,
				PrimitiveSceneData.SceneProxy,
				GetSkinnedAsset(),
				FMorphTargetWeightMap(),
				TArray<float>(),
				bHasNewRenderOutputSystem ? EPreviousBoneTransformUpdateMode::DuplicateCurrentToPrevious : EPreviousBoneTransformUpdateMode::None,
				FExternalMorphWeightData()
			);

			MeshObject->bHasBeenUpdatedAtLeastOnce = true;
			RenderLODIndex = MeshLOD;

			// Mark render transform dirty as bounds may have changed, but skip this if we are recreating the render state already.
			// (it is an assumed invariant that the render transform is not dirty when the render state has just been recreated)
			if (!bInRenderStateRecreating)
			{
				bRenderTransformDirty = true;
			}
		};

		// Skip any pose calculations for non-observable animation
		if (IsPoseOutputObservable())
		{
			// The source-change check below also covers swapping between the external output and the stack.
			const FUAFWeakSystemReference RenderOutputRef = ResolveRenderOutputSystem();

			// PoseSerialNumber is the render-output system's own counter. When that system changes (e.g. an entry was
			// added/removed on top of the stack), the previous system's serial is meaningless against the new system's
			// independent counter -- a coincidental match would make GenerateRenderData skip the read and leave the mesh
			// on a stale pose. Detect the source change and force a read (serial 0) so the new pose is always picked up,
			// uploaded as a bone history reset. The change stays pending until a pose of the new system was read.
			bHasNewRenderOutputSystem = (RenderOutputRef != LastRenderOutputSystemRef);
			const uint32 LocalWriteSerialNumber = bHasNewRenderOutputSystem ? 0u : WriteSerialNumber;

			auto ReadOutputPoseComponent = [LocalWriteSerialNumber = LocalWriteSerialNumber, &bPoseWasRead, &CurrentPoseSerialNumber, &PreviousPoseSerialNumber, &ReadOutputPose](TConstStructView<FUAFSystemOutputComponent> InComponent)
			{
				const FUAFSystemOutputComponent& OutputComponent = InComponent.Get<FUAFSystemOutputComponent>();
				CurrentPoseSerialNumber = OutputComponent.GetCurrentPoseSerialNumber();
				PreviousPoseSerialNumber = OutputComponent.GetPreviousPoseSerialNumber();
				bPoseWasRead = OutputComponent.GenerateRenderData(LocalWriteSerialNumber, ReadOutputPose);
			};

			// An empty modifier stack has no render-output system (GetRenderOutputSystemRef returns an invalid
			// reference); there is nothing to read
			if (RenderOutputRef.IsValid())
			{
				ensure(RenderOutputRef.ReadComponent<FUAFSystemOutputComponent>(ReadOutputPoseComponent));
			}

			if (bPoseWasRead)
			{
				LastRenderOutputSystemRef = RenderOutputRef;
			}
		}

		// If pose wasnt read, fill with ref-pose as a fallback if we require our dynamic data to be present on render state recreation
		if (!bPoseWasRead && bInRenderStateRecreating)
		{
			TArray<FTransform> ComponentSpaceRefPose;
			FAnimationRuntime::FillUpComponentSpaceTransforms(GetSkinnedAsset()->GetRefSkeleton(), GetSkinnedAsset()->GetRefSkeleton().GetRefBonePose(), ComponentSpaceRefPose);

			// Cache ref-pose as the component-space pose for Verse bone/socket transform queries.
			CachedComponentSpacePose = ComponentSpaceRefPose;
			CachedComponentSpacePoseValidBones.Init(true, ComponentSpaceRefPose.Num());

			FSkinnedMeshSceneProxyDynamicData DynamicData;
			DynamicData.Name = GetMeshComponent()->GetFName();
			DynamicData.ComponentWorldTransform = GetTransform();
			DynamicData.CurrentBoneTransformFrame = GFrameCounter;
			DynamicData.CurrentBoneTransformRevisionNumber = CurrentPoseSerialNumber;
			DynamicData.PreviousBoneTransformRevisionNumber = PreviousPoseSerialNumber;
			DynamicData.ComponentSpaceTransforms = ComponentSpaceRefPose;
			DynamicData.PreviousComponentSpaceTransforms = ComponentSpaceRefPose;
			DynamicData.NumLODs = FSkinnedMeshComponentHelper::GetNumLODs(*this);
			DynamicData.bRenderStateRecreating = bInRenderStateRecreating;
			DynamicData.MeshDeformerInstances = &DeformerHost.GetInstances();
			DynamicData.bHasMeshDeformerInstance = DeformerHost.GetInstance() != nullptr;

			const int32 MeshLOD = PredictedLODLevel;
			MeshObject->Update(
				MeshLOD,
				DynamicData,
				PrimitiveSceneData.SceneProxy,
				GetSkinnedAsset(),
				FMorphTargetWeightMap(),
				TArray<float>(),
				EPreviousBoneTransformUpdateMode::UpdatePrevious,
				FExternalMorphWeightData()
			);
			RenderLODIndex = MeshLOD;

			LocalBounds = GetSkinnedAsset()->GetBounds();
		}

		// The deformer runs every frame from its own update. Render state creation also runs it for the first frame.
		if (bInRenderStateRecreating)
		{
			DeformerHost.EnqueueWork(true);
		}
	}
}

void FMeshEntityComponentImpl_Skinned::ComputePredictedLODLevel()
{
	USkinnedAsset* SkinnedAsset = GetSkinnedAsset();
	if (SkinnedAsset == nullptr)
	{
		PredictedLODLevel = 0;
		return;
	}

	const int32 OldPredictedLODLevel = PredictedLODLevel;
	int32 NewPredictedLODLevel = OldPredictedLODLevel;
	const int32 MinLODIndex = FSkinnedMeshComponentHelper::ComputeMinLOD(*this);
	const int32 NumLODs = FSkinnedMeshComponentHelper::GetNumLODs(*this);
	const int32 MaxLODIndex = FMath::Max(NumLODs - 1, MinLODIndex);

	if (MeshObject)
	{
		NewPredictedLODLevel = FMath::Clamp(MeshObject->MinDesiredLODLevel, 0, MaxLODIndex);
	}
	// If no MeshObject - just reuse old predicted LOD.
	else
	{
		NewPredictedLODLevel = FMath::Clamp(OldPredictedLODLevel, MinLODIndex, MaxLODIndex);
	}

	// now check to see if we have a MinLODLevel and apply it
	if (MinLODIndex > 0)
	{
		if(MinLODIndex <= MaxLODIndex)
		{
			NewPredictedLODLevel = FMath::Clamp(NewPredictedLODLevel, MinLODIndex, MaxLODIndex);
		}
		else
		{
			NewPredictedLODLevel = MaxLODIndex;
		}
	}

	if (MeshObject && SkinnedAsset->IsStreamable())
	{
		// LOD streaming is enabled for this mesh, so clamp the predicted LOD to the best LOD
		// that is loaded and is not waiting to be streamed out.
		const FSkeletalMeshRenderData& RenderData = MeshObject->GetSkeletalMeshRenderData();
		NewPredictedLODLevel = FMath::Max<int32>(NewPredictedLODLevel, RenderData.PendingFirstLODIdx);
		NewPredictedLODLevel = FMath::Max<int32>(NewPredictedLODLevel, RenderData.CurrentFirstLODIdx);
	}

	PredictedLODLevel = NewPredictedLODLevel;
}

int32 FMeshEntityComponentImpl_Skinned::GetRenderLODIndex() const
{
	return MeshObject ? RenderLODIndex : INDEX_NONE;
}

#if !WITH_EDITOR && UE_WITH_PSO_PRECACHING
void FMeshEntityComponentImpl_Skinned::CollectPSOPrecacheData(const FPSOPrecacheParams& BasePrecachePSOParams, FMaterialInterfacePSOPrecacheParamsList& OutParams)
{
	// TODO
}

void FMeshEntityComponentImpl_Skinned::SetupPrecachePSOParams(FPSOPrecacheParams& Params)
{
	Super::SetupPrecachePSOParams(Params);

	Params.bSkinnedMesh = true;
}
#endif

bool FMeshEntityComponentImpl_Skinned::GetSocketTransform(
	FName InSocketName,
	FTransform& OutTransform,
	bool bWorldSpace) const
{
	if (CachedComponentSpacePose.IsEmpty())
	{
		return false;
	}

	const USkinnedAsset* SkinnedAsset = GetSkinnedAsset();
	if (!SkinnedAsset)
	{
		return false;
	}

	const FReferenceSkeleton& RefSkel = SkinnedAsset->GetRefSkeleton();
	FTransform ComponentSpaceTransform = FTransform::Identity;
	bool bFound = false;

	// 1. Try socket lookup first (sockets carry a local offset relative to their bone).
	if (const USkeletalMeshSocket* Socket = SkinnedAsset->GetPartial<FSkinnedAssetEngineFunctions>().FindSocket(InSocketName))
	{
		const int32 BoneIndex = RefSkel.FindBoneIndex(Socket->BoneName);
		if (!IsCachedBoneValid(BoneIndex))
		{
			return false;
		}

		const FTransform SocketLocal(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale);
		ComponentSpaceTransform = SocketLocal * CachedComponentSpacePose[BoneIndex];
		bFound = true;
	}

	// 2. Fall back to bare bone name.
	if (!bFound)
	{
		const int32 BoneIndex = RefSkel.FindBoneIndex(InSocketName);
		if (IsCachedBoneValid(BoneIndex))
		{
			ComponentSpaceTransform = CachedComponentSpacePose[BoneIndex];
			bFound = true;
		}
	}

	if (bFound)
	{
		OutTransform = bWorldSpace
			? ComponentSpaceTransform * GetTransform()
			: ComponentSpaceTransform;
	}
	return bFound;
}

bool FMeshEntityComponentImpl_Skinned::HasSocket(FName InSocketName) const
{
	if (const USkinnedAsset* SkinnedAsset = GetSkinnedAsset())
	{
		return SkinnedAsset->GetPartial<FSkinnedAssetEngineFunctions>().FindSocket(InSocketName) != nullptr || SkinnedAsset->GetRefSkeleton().FindBoneIndex(InSocketName) != INDEX_NONE;
	}
	return false;
}
