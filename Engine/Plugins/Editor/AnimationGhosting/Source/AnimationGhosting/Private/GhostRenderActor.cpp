// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GhostRenderActor.h"

#include "AnimationGhostingSettings.h"
#include "Components/PoseableMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/IConsoleManager.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/App.h"
#include "UObject/SoftObjectPath.h"
#include "Widgets/Notifications/SNotificationList.h"

#define LOCTEXT_NAMESPACE "AnimationGhosting"

DEFINE_LOG_CATEGORY_STATIC(LogAnimationGhosting, Log, All);

namespace UE::AnimationGhosting::Private
{

const FName GhostColorParamName("GhostColor");
const FName GhostOpacityParamName("GhostOpacity");
// M_GhostBase params; each component also writes one outline bit of custom-depth stencil (GetGhostOutlineBit)
// for the M_GhostOutlinePP outline. Graphs are authored by Content/Python/BuildGhostMaterials.py.

// Keep at most this many hidden components of each type around once the in-use count drops.
constexpr int32 MaxFreeStaticComponents = 64;
constexpr int32 MaxFreeSkeletalComponents = 32;

// Opacity of a highlighted overlay ghost.
constexpr float GhostHighlightOpacity = 0.5f;

// Number of LODs the ghost skin-cache override covers.
constexpr int32 MaxGhostSkinnedLODs = 8;

// Stencil write mask for an outline bit (0..7): ERSM_1 .. ERSM_128.
ERendererStencilMask GetGhostStencilWriteMask(int32 OutlineBit)
{
	return static_cast<ERendererStencilMask>(static_cast<uint8>(ERendererStencilMask::ERSM_1) + FMath::Clamp(OutlineBit, 0, 7));
}

} // namespace UE::AnimationGhosting::Private

FBoxSphereBounds UGhostPoseableMeshComponent::CalcBounds(const FTransform& LocalToWorld) const
{
	const USkinnedAsset* Asset = GetSkinnedAsset();
	const TArray<FTransform>& ComponentSpaceBones = GetComponentSpaceTransforms();
	if (!Asset || ComponentSpaceBones.IsEmpty())
	{
		return Super::CalcBounds(LocalToWorld);
	}

	FBox BoneBox(ForceInit);
	for (const FTransform& Bone : ComponentSpaceBones)
	{
		BoneBox += Bone.GetLocation();
	}

	// The asset's bounds radius is added around the posed bones to cover the skin.
	const double Padding = Asset->GetBounds().SphereRadius;
	return FBoxSphereBounds(BoneBox.ExpandBy(Padding)).TransformBy(LocalToWorld);
}

AGhostRenderActor::AGhostRenderActor()
{
	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	RootComponent = Root;

	bIsEditorOnlyActor = true;
	SetActorEnableCollision(false);
	SetActorHiddenInGame(true);
	ClearFlags(RF_Transactional);
}

namespace UE::AnimationGhosting::Private
{

// The custom stencil notification, while it is open.
TWeakPtr<SNotificationItem> CustomStencilNotification;

// Sets r.CustomDepth to 3 for the session.
void EnableCustomStencil()
{
	if (IConsoleVariable* CustomDepthVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.CustomDepth")))
	{
		CustomDepthVariable->Set(3, ECVF_SetByConsole);
	}
}

void CloseCustomStencilNotification()
{
	if (const TSharedPtr<SNotificationItem> Notification = CustomStencilNotification.Pin())
	{
		Notification->SetCompletionState(SNotificationItem::CS_None);
		Notification->ExpireAndFadeout();
	}
	CustomStencilNotification.Reset();
}

void ShowCustomStencilNotification(int32 CustomDepth)
{
	FNotificationInfo Info(LOCTEXT("CustomStencilTitle", "Ghosts need the Custom Depth-Stencil Pass"));
	Info.SubText = FText::Format(
		LOCTEXT("CustomStencilMessage", "Ghosts draw through the custom depth stencil, which needs r.CustomDepth=3 (Enabled with Stencil); it is {0}.\nTo set it for the project, add r.CustomDepth=3 under [/Script/Engine.RendererSettings] in DefaultEngine.ini, or set Project Settings > Rendering > Custom Depth-Stencil Pass to Enabled with Stencil.\nTurn it on now for this session?"),
		FText::AsNumber(CustomDepth));
	Info.bFireAndForget = false;
	Info.bUseLargeFont = false;
	Info.WidthOverride = 480.0f;

	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("CustomStencilTurnOn", "Turn On Now"),
		LOCTEXT("CustomStencilTurnOnTooltip", "Set r.CustomDepth to 3 for this editor session"),
		FSimpleDelegate::CreateLambda([]()
			{
				EnableCustomStencil();
				CloseCustomStencilNotification();
			}),
		SNotificationItem::CS_None));
	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("CustomStencilAlways", "Always Turn On"),
		LOCTEXT("CustomStencilAlwaysTooltip", "Set r.CustomDepth to 3 now and whenever ghosts are shown. This is the Auto Enable Custom Stencil setting in the Ghosts menu."),
		FSimpleDelegate::CreateLambda([]()
			{
				UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get();
				Settings->bAutoEnableCustomStencil = true;
				Settings->SaveConfig();
				EnableCustomStencil();
				CloseCustomStencilNotification();
			}),
		SNotificationItem::CS_None));
	Info.ButtonDetails.Add(FNotificationButtonInfo(
		LOCTEXT("CustomStencilNotNow", "Not Now"),
		LOCTEXT("CustomStencilNotNowTooltip", "Leave r.CustomDepth as it is; ghosts will not draw"),
		FSimpleDelegate::CreateStatic(&CloseCustomStencilNotification),
		SNotificationItem::CS_None));

	CustomStencilNotification = FSlateNotificationManager::Get().AddNotification(Info);
}

} // namespace UE::AnimationGhosting::Private

void AGhostRenderActor::EnsureCustomStencilEnabled()
{
	using namespace UE::AnimationGhosting::Private;

	const IConsoleVariable* CustomDepthVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.CustomDepth"));
	const int32 CustomDepth = CustomDepthVariable ? CustomDepthVariable->GetInt() : 0;
	if (CustomDepth == 3)
	{
		return;
	}

	if (UAnimationGhostingSettings::Get()->bAutoEnableCustomStencil)
	{
		EnableCustomStencil();
		return;
	}

	static bool bAskedThisSession = false;
	if (bAskedThisSession)
	{
		return;
	}
	bAskedThisSession = true;

	UE_LOGF(LogAnimationGhosting, Warning, "Ghosts need r.CustomDepth 3 (Enabled with Stencil) to draw; it is %d.", CustomDepth);
	if (FSlateApplication::IsInitialized() && !FApp::IsUnattended())
	{
		ShowCustomStencilNotification(CustomDepth);
	}
}

void AGhostRenderActor::SetGhostsForClient(const FGuid& ClientId, TArrayView<const UE::AnimationGhosting::FGhostInstanceDesc> Ghosts)
{
	using namespace UE::AnimationGhosting;

	const UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get();
	if (Ghosts.Num() == 0)
	{
		ReleaseAllForClient(ClientId);
		return;
	}

	TArray<int32>& UsedSlots = InUseByClient.FindOrAdd(ClientId);

	// Index the client's current slots by asset so matching ghosts reuse them.
	TMultiMap<const UObject*, int32> ReusableByAsset;
	for (const int32 SlotIndex : UsedSlots)
	{
		if (PooledComponents[SlotIndex])
		{
			ReusableByAsset.Add(GetSlotAsset(SlotIndex), SlotIndex);
		}
	}

	TArray<int32> NewUsedSlots;
	NewUsedSlots.Reserve(Ghosts.Num());
	for (const FGhostInstanceDesc& Desc : Ghosts)
	{
		const UObject* Asset = nullptr;
		if (Desc.MeshType == EGhostMeshType::StaticMesh)
		{
			Asset = Desc.StaticMesh.Get();
		}
		else if (Desc.MeshType == EGhostMeshType::SkeletalPose && Desc.BoneSpaceTransforms.IsValid())
		{
			Asset = Desc.SkeletalMesh.Get();
		}
		// Ghosts with both their fill and outline off are not drawn.
		const bool bShowsObject = Desc.RenderOverride.IsSet() ? Desc.RenderOverride->bShowGhostedObject : Settings->bShowGhostedObject;
		const bool bShowsOutline = Desc.RenderOverride.IsSet() ? Desc.RenderOverride->bShowOutline : Settings->bShowOutline;
		if (!Asset || (!bShowsObject && !bShowsOutline))
		{
			continue;
		}

		// Prefer the slot that showed this asset at the same frame, then any slot with the asset.
		int32 SlotIndex = INDEX_NONE;
		TArray<int32, TInlineAllocator<16>> Candidates;
		ReusableByAsset.MultiFind(Asset, Candidates);
		for (const int32 Candidate : Candidates)
		{
			if (SlotStates[Candidate].Frame == Desc.Frame)
			{
				SlotIndex = Candidate;
				break;
			}
		}
		if (SlotIndex == INDEX_NONE && Candidates.Num() > 0)
		{
			SlotIndex = Candidates[0];
		}

		if (SlotIndex != INDEX_NONE)
		{
			ReusableByAsset.RemoveSingle(Asset, SlotIndex);
		}
		else
		{
			SlotIndex = AcquireSlot(Desc.MeshType);
		}

		SlotStates[SlotIndex].ClientId = ClientId;
		ApplySlot(SlotIndex, Desc, Settings);
		NewUsedSlots.Add(SlotIndex);
	}

	// Release slots that no new ghost matched.
	for (const TPair<const UObject*, int32>& Surplus : ReusableByAsset)
	{
		ReleaseSlot(Surplus.Value);
	}

	UsedSlots = MoveTemp(NewUsedSlots);
	TrimPool();
}

void AGhostRenderActor::ReleaseAllForClient(const FGuid& ClientId)
{
	TArray<int32> UsedSlots;
	if (InUseByClient.RemoveAndCopyValue(ClientId, UsedSlots))
	{
		for (const int32 SlotIndex : UsedSlots)
		{
			ReleaseSlot(SlotIndex);
		}
		TrimPool();
	}
}

bool AGhostRenderActor::HasGhostsForClient(const FGuid& ClientId) const
{
	const TArray<int32>* UsedSlots = InUseByClient.Find(ClientId);
	return UsedSlots && UsedSlots->Num() > 0;
}

bool AGhostRenderActor::HasAnyGhosts() const
{
	for (const TPair<FGuid, TArray<int32>>& Client : InUseByClient)
	{
		if (Client.Value.Num() > 0)
		{
			return true;
		}
	}
	return false;
}

void AGhostRenderActor::RefreshRenderSettings()
{
	const UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get();

	for (const TPair<FGuid, TArray<int32>>& Client : InUseByClient)
	{
		for (const int32 SlotIndex : Client.Value)
		{
			ApplyRenderState(SlotIndex, Settings);
		}
	}
}

UE::AnimationGhosting::FGhostRenderOverride AGhostRenderActor::GetSlotLook(const FGhostSlotState& State, const UAnimationGhostingSettings* Settings)
{
	if (State.RenderOverride.IsSet())
	{
		return State.RenderOverride.GetValue();
	}

	UE::AnimationGhosting::FGhostRenderOverride Look;
	Look.bShowGhostedObject = Settings->bShowGhostedObject;
	Look.bUseOriginalMaterials = Settings->bUseOriginalMaterials;
	Look.bShowOutline = Settings->bShowOutline;
	Look.PreColor = Settings->PreColor;
	Look.PostColor = Settings->PostColor;
	return Look;
}

TArray<int32>& AGhostRenderActor::GetFreeSlots(UE::AnimationGhosting::EGhostMeshType MeshType)
{
	return MeshType == UE::AnimationGhosting::EGhostMeshType::SkeletalPose ? FreeSkeletalSlots : FreeStaticSlots;
}

int32 AGhostRenderActor::AcquireSlot(UE::AnimationGhosting::EGhostMeshType MeshType)
{
	using namespace UE::AnimationGhosting;
	using namespace UE::AnimationGhosting::Private;

	TArray<int32>& FreeSlots = GetFreeSlots(MeshType);
	if (FreeSlots.Num() > 0)
	{
		return FreeSlots.Pop();
	}

	UMeshComponent* Component = nullptr;
	if (MeshType == EGhostMeshType::SkeletalPose)
	{
		// Poses are pushed on demand, so the component never ticks and skins with fixed-function GPU skinning.
		UPoseableMeshComponent* PoseableComponent = NewObject<UGhostPoseableMeshComponent>(this, NAME_None, RF_Transient);
		PoseableComponent->PrimaryComponentTick.bCanEverTick = false;
		PoseableComponent->bDisallowNanite = true;
		PoseableComponent->bVisibleInRayTracing = false;
		PoseableComponent->SkinCacheUsage.Init(ESkinCacheUsage::Disabled, MaxGhostSkinnedLODs);
		PoseableComponent->SetMeshDeformer(nullptr);
		Component = PoseableComponent;
	}
	else
	{
		// Nanite exports custom stencil without honoring write masks, so ghosts use the fallback mesh.
		UStaticMeshComponent* StaticComponent = NewObject<UStaticMeshComponent>(this, NAME_None, RF_Transient);
		StaticComponent->bDisallowNanite = true;
		Component = StaticComponent;
	}

	Component->ClearFlags(RF_Transactional);
	Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Component->SetCanEverAffectNavigation(false);
	Component->CastShadow = false;
	// Ghosts kept out of the main pass write no scene depth.
	Component->bRenderInDepthPass = false;
	Component->bSelectable = false;
	// Picking setup matching control rig shape actors; bSelectable is toggled per ghost in ApplySlot.
#if WITH_EDITOR
	Component->bAlwaysAllowTranslucentSelect = true;
#endif
#if WITH_EDITORONLY_DATA
	Component->HitProxyPriority = HPP_Wireframe;
#endif
	Component->SetupAttachment(RootComponent);
	Component->RegisterComponent();

	PooledComponents.Add(Component);
	GhostMIDs.Add(nullptr);
	OriginalMIDs.Add(nullptr);
	OriginalFadeMaterials.AddDefaulted();
	SlotTypes.Add(MeshType);
	SlotStates.AddDefaulted();
	return PooledComponents.Num() - 1;
}

void AGhostRenderActor::ReleaseSlot(int32 SlotIndex)
{
	if (UMeshComponent* Component = PooledComponents[SlotIndex])
	{
		Component->SetVisibility(false);
	}
	GetFreeSlots(SlotTypes[SlotIndex]).Add(SlotIndex);
}

const UObject* AGhostRenderActor::GetSlotAsset(int32 SlotIndex) const
{
	if (const UStaticMeshComponent* StaticComponent = Cast<UStaticMeshComponent>(PooledComponents[SlotIndex]))
	{
		return StaticComponent->GetStaticMesh();
	}
	if (const UPoseableMeshComponent* PoseableComponent = Cast<UPoseableMeshComponent>(PooledComponents[SlotIndex]))
	{
		return PoseableComponent->GetSkinnedAsset();
	}
	return nullptr;
}

void AGhostRenderActor::AssignMaterials(int32 SlotIndex, const UAnimationGhostingSettings* Settings)
{
	UMeshComponent* Component = PooledComponents[SlotIndex];
	FGhostSlotState& State = SlotStates[SlotIndex];
	if (!Component)
	{
		return;
	}

	// Overlays always take the ghost material.
	const bool bUseOriginal = GetSlotLook(State, Settings).bUseOriginalMaterials && State.OriginalMaterials.Num() > 0
		&& State.Overlay == UE::AnimationGhosting::EGhostOverlay::None;
	// The ghost MID is stale when the base material was rebuilt (deleting it nulls the MID's parent).
	const bool bGhostMIDValid = GhostMIDs[SlotIndex] && GhostMIDs[SlotIndex]->Parent == GetGhostBaseMaterial();
	const bool bUnchanged = State.bMaterialsAssigned && State.bAssignedOriginal == bUseOriginal
		&& (bUseOriginal
			? (State.AssignedOriginalMaterials == State.OriginalMaterials && State.AssignedOriginalColorParameter == State.OriginalColorParameter)
			: bGhostMIDValid);
	if (bUnchanged)
	{
		return;
	}

	const int32 NumMaterials = Component->GetNumMaterials();
	if (!bUseOriginal)
	{
		// One ghost MID covers every material slot of the mesh.
		TObjectPtr<UMaterialInstanceDynamic>& GhostMID = GhostMIDs[SlotIndex];
		if (!bGhostMIDValid)
		{
			GhostMID = UMaterialInstanceDynamic::Create(GetGhostBaseMaterial(), this);
		}
		for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials; ++MaterialIndex)
		{
			Component->SetMaterial(MaterialIndex, GhostMID);
		}
	}
	else if (!State.OriginalColorParameter.IsNone() && State.OriginalMaterials[0].IsValid())
	{
		// An instance of the original material takes the color and opacity, applied to every slot (as control shapes do).
		UMaterialInterface* BaseMaterial = State.OriginalMaterials[0].Get();
		TObjectPtr<UMaterialInstanceDynamic>& OriginalMID = OriginalMIDs[SlotIndex];
		if (!OriginalMID || OriginalMID->Parent != BaseMaterial)
		{
			OriginalMID = UMaterialInstanceDynamic::Create(BaseMaterial, this);
		}
		for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials; ++MaterialIndex)
		{
			Component->SetMaterial(MaterialIndex, OriginalMID);
		}
	}
	else
	{
		// The source's materials slot by slot; ones with an opacity parameter get an instance so the ghost can fade.
		TArray<TObjectPtr<UMaterialInstanceDynamic>>& FadeMIDs = OriginalFadeMaterials[SlotIndex].FadeMIDs;
		FadeMIDs.SetNum(NumMaterials);
		State.OriginalOpacityParameters.Reset();
		State.OriginalOpacityParameters.SetNum(NumMaterials);
		for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials; ++MaterialIndex)
		{
			UMaterialInterface* Material = State.OriginalMaterials.IsValidIndex(MaterialIndex) ? State.OriginalMaterials[MaterialIndex].Get() : nullptr;
			const FName OpacityParameter = Material ? FindOpacityParameter(Material) : NAME_None;
			State.OriginalOpacityParameters[MaterialIndex] = OpacityParameter;
			if (OpacityParameter.IsNone())
			{
				Component->SetMaterial(MaterialIndex, Material);
				continue;
			}

			TObjectPtr<UMaterialInstanceDynamic>& FadeMID = FadeMIDs[MaterialIndex];
			if (!FadeMID || FadeMID->Parent != Material)
			{
				FadeMID = UMaterialInstanceDynamic::Create(Material, this);
			}
			Component->SetMaterial(MaterialIndex, FadeMID);
		}
	}

	State.bMaterialsAssigned = true;
	State.bAssignedOriginal = bUseOriginal;
	State.AssignedOriginalMaterials = State.OriginalMaterials;
	State.AssignedOriginalColorParameter = State.OriginalColorParameter;
}

void AGhostRenderActor::ApplySlot(int32 SlotIndex, const UE::AnimationGhosting::FGhostInstanceDesc& Desc, const UAnimationGhostingSettings* Settings)
{
	UMeshComponent* Component = PooledComponents[SlotIndex];
	if (!Component)
	{
		return;
	}

	if (UStaticMeshComponent* StaticComponent = Cast<UStaticMeshComponent>(Component))
	{
		UStaticMesh* Mesh = Desc.StaticMesh.Get();
		if (StaticComponent->GetStaticMesh() != Mesh)
		{
			StaticComponent->SetStaticMesh(Mesh);
			SlotStates[SlotIndex].bMaterialsAssigned = false;
		}
		StaticComponent->SetWorldTransform(Desc.WorldTransform);
	}
	else if (UPoseableMeshComponent* PoseableComponent = Cast<UPoseableMeshComponent>(Component))
	{
		USkeletalMesh* Mesh = Desc.SkeletalMesh.Get();
		if (PoseableComponent->GetSkinnedAsset() != Mesh)
		{
			PoseableComponent->SetSkinnedAssetAndUpdate(Mesh);
			SlotStates[SlotIndex].bMaterialsAssigned = false;
			SlotStates[SlotIndex].AppliedPose.Reset();
		}
		PoseableComponent->SetWorldTransform(Desc.WorldTransform);

		// Poses must match the reference skeleton size, otherwise the component resets to the ref pose.
		const TArray<FTransform>& Pose = *Desc.BoneSpaceTransforms;
		if (SlotStates[SlotIndex].AppliedPose == Desc.BoneSpaceTransforms)
		{
			// Same cached pose as last time; nothing to update.
		}
		else if (Mesh && Pose.Num() == Mesh->GetRefSkeleton().GetNum())
		{
			PoseableComponent->BoneSpaceTransforms = Pose;
			PoseableComponent->RefreshBoneTransforms();
			SlotStates[SlotIndex].AppliedPose = Desc.BoneSpaceTransforms;
		}
		else if (!bWarnedPoseMismatch)
		{
			bWarnedPoseMismatch = true;
			UE_LOGF(LogAnimationGhosting, Warning, "Ghost pose has %d bones but %ls has %d; skipping pose update.",
				Pose.Num(), *GetNameSafe(Mesh), Mesh ? Mesh->GetRefSkeleton().GetNum() : 0);
		}
	}

	FGhostSlotState& State = SlotStates[SlotIndex];
	State.Side = Desc.Side;
	State.FadeAlpha = Desc.FadeAlphaOverride.Get(Desc.FadeAlpha);
	State.OpacityScale = FMath::Clamp(Desc.OpacityScale, 0.0f, 1.0f);
	State.ColorOverride = Desc.ColorOverride;
	State.Frame = Desc.Frame;
	State.OutlineBit = UE::AnimationGhosting::GetGhostOutlineBit(Desc.OutlineGroup);
	State.OwnerId = Desc.OwnerId;
	State.bSelectable = Desc.bSelectable;
	State.Overlay = Desc.Overlay;
	State.RenderOverride = Desc.RenderOverride;
	State.OriginalMaterials = Desc.OriginalMaterials;
	State.OriginalColorParameter = Desc.OriginalColorParameter;
	State.OriginalColor = Desc.OriginalColor;

	// Selectable components draw hit proxies for viewport picking.
	if (Component->bSelectable != Desc.bSelectable)
	{
		Component->bSelectable = Desc.bSelectable;
		Component->MarkRenderStateDirty();
	}

	ApplyRenderState(SlotIndex, Settings);
	Component->SetVisibility(true);
}

void AGhostRenderActor::ApplyRenderState(int32 SlotIndex, const UAnimationGhostingSettings* Settings)
{
	using namespace UE::AnimationGhosting;
	using namespace UE::AnimationGhosting::Private;

	UMeshComponent* Component = PooledComponents[SlotIndex];
	if (!Component)
	{
		return;
	}

	AssignMaterials(SlotIndex, Settings);
	const FGhostSlotState& State = SlotStates[SlotIndex];
	const FGhostRenderOverride Look = GetSlotLook(State, Settings);

	// The fill fades StartingOpacity (current frame) -> EndOpacity (far frame).
	const float FadeOpacity = FMath::Lerp(Settings->StartingOpacity, Settings->EndOpacity, FMath::Clamp(State.FadeAlpha, 0.0f, 1.0f)) * State.OpacityScale;

	if (State.bAssignedOriginal)
	{
		// Original materials keep their own color (or a client override); opacity goes in the color parameter's alpha.
		UMaterialInstanceDynamic* OriginalMID = OriginalMIDs[SlotIndex];
		if (OriginalMID && !State.OriginalColorParameter.IsNone())
		{
			FLinearColor Color = State.ColorOverride.IsSet() ? State.ColorOverride.GetValue() : State.OriginalColor;
			Color.A = FadeOpacity;
			OriginalMID->SetVectorParameterValue(State.OriginalColorParameter, Color);
		}
		else
		{
			// Materials with an opacity parameter fade through it; the rest draw solid.
			const TArray<TObjectPtr<UMaterialInstanceDynamic>>& FadeMIDs = OriginalFadeMaterials[SlotIndex].FadeMIDs;
			for (int32 MaterialIndex = 0; MaterialIndex < State.OriginalOpacityParameters.Num(); ++MaterialIndex)
			{
				const FName OpacityParameter = State.OriginalOpacityParameters[MaterialIndex];
				if (!OpacityParameter.IsNone() && FadeMIDs.IsValidIndex(MaterialIndex) && FadeMIDs[MaterialIndex])
				{
					FadeMIDs[MaterialIndex]->SetScalarParameterValue(OpacityParameter, FadeOpacity);
				}
			}
		}
	}
	else if (UMaterialInstanceDynamic* GhostMID = GhostMIDs[SlotIndex])
	{
		// The ghost material uses the pre/post side color (or a client override). It only draws in the main pass
		// for a highlighted overlay, and with original materials on for a ghost that has none.
		const FLinearColor SideColor = State.ColorOverride.IsSet()
			? State.ColorOverride.GetValue()
			: (State.Side == EGhostSide::Pre ? Look.PreColor : Look.PostColor);
		GhostMID->SetVectorParameterValue(GhostColorParamName, SideColor);
		GhostMID->SetScalarParameterValue(GhostOpacityParamName, State.Overlay == EGhostOverlay::Highlight ? GhostHighlightOpacity : FadeOpacity);
	}

	// Only original-material ghosts draw in the main pass; flat-fill ghosts draw into custom depth alone,
	// which also renders their hit proxies for viewport picking.
	// A highlighted overlay always draws its ghost material there, and a pick-only one never does.
	const bool bHighlighted = State.Overlay == EGhostOverlay::Highlight && !State.bAssignedOriginal;
	const bool bNormalMainPass = State.Overlay == EGhostOverlay::None && Look.bUseOriginalMaterials && Look.bShowGhostedObject;
	Component->SetRenderInMainPass(bHighlighted || bNormalMainPass);
	// Custom depth feeds both the outline and the flat fill.
	Component->SetRenderCustomDepth(Look.bShowOutline || (Look.bShowGhostedObject && !Look.bUseOriginalMaterials));
	// Overlays render in the depth pass, so their hit proxies draw when they are in neither the main pass nor custom depth.
	Component->SetRenderInDepthPass(State.Overlay != EGhostOverlay::None);
	// Writes only this ghost's outline bit, which masked stencil writes do even where the ghost is occluded.
	Component->SetCustomDepthStencilWriteMask(GetGhostStencilWriteMask(State.OutlineBit));
	Component->SetCustomDepthStencilValue(255);
}

bool AGhostRenderActor::FindGhost(const UPrimitiveComponent* Component, FGuid& OutClientId, FGuid& OutOwnerId, FFrameNumber& OutFrame) const
{
	if (!Component)
	{
		return false;
	}

	for (const TPair<FGuid, TArray<int32>>& Client : InUseByClient)
	{
		for (const int32 SlotIndex : Client.Value)
		{
			const FGhostSlotState& State = SlotStates[SlotIndex];
			if (PooledComponents[SlotIndex] == Component && State.bSelectable)
			{
				OutClientId = State.ClientId;
				OutOwnerId = State.OwnerId;
				OutFrame = State.Frame;
				return true;
			}
		}
	}
	return false;
}

UE::AnimationGhosting::FGhostOutlineBits AGhostRenderActor::GetOutlineBits(const UAnimationGhostingSettings* Settings) const
{
	using namespace UE::AnimationGhosting;

	// Each bit takes the most opaque of the in-use ghosts writing it, and that ghost's fade, color, fill and outline.
	// Among ghosts with the same opacity, one with a color override wins.
	FGhostOutlineBits Bits;
	bool bIsSet[NumGhostOutlineBits];
	bool bHasOverride[NumGhostOutlineBits];
	float Opacities[NumGhostOutlineBits];
	for (int32 Bit = 0; Bit < NumGhostOutlineBits; ++Bit)
	{
		bIsSet[Bit] = false;
		bHasOverride[Bit] = false;
		Opacities[Bit] = 0.0f;
	}
	for (const TPair<FGuid, TArray<int32>>& Client : InUseByClient)
	{
		for (const int32 SlotIndex : Client.Value)
		{
			const FGhostSlotState& State = SlotStates[SlotIndex];
			if (State.Overlay != EGhostOverlay::None)
			{
				continue;
			}

			// Ghosts with neither a flat fill nor an outline write no bit.
			const FGhostRenderOverride Look = GetSlotLook(State, Settings);
			const bool bFill = Look.bShowGhostedObject && !Look.bUseOriginalMaterials;
			if (!bFill && !Look.bShowOutline)
			{
				continue;
			}

			const int32 Bit = State.OutlineBit;
			const float Fade = FMath::Clamp(State.FadeAlpha, 0.0f, 1.0f);
			const float Opacity = FMath::Lerp(Settings->StartingOpacity, Settings->EndOpacity, Fade) * State.OpacityScale;
			const bool bOverride = State.ColorOverride.IsSet();
			if (!bIsSet[Bit] || Opacity > Opacities[Bit] || (Opacity == Opacities[Bit] && bOverride && !bHasOverride[Bit]))
			{
				bIsSet[Bit] = true;
				bHasOverride[Bit] = bOverride;
				Opacities[Bit] = Opacity;
				Bits.Fades[Bit] = Fade;
				Bits.Colors[Bit] = bOverride
					? State.ColorOverride.GetValue()
					: (State.Side == EGhostSide::Pre ? Look.PreColor : Look.PostColor);
				Bits.Colors[Bit].A = State.OpacityScale;
				Bits.bFill[Bit] = bFill;
				Bits.bOutline[Bit] = Look.bShowOutline;
			}
		}
	}
	for (int32 Bit = 0; Bit < NumGhostOutlineBits; ++Bit)
	{
		Bits.bAnyFill |= Bits.bFill[Bit];
		Bits.bAnyOutline |= Bits.bOutline[Bit];
	}
	return Bits;
}

void AGhostRenderActor::TrimPool()
{
	using namespace UE::AnimationGhosting;
	using namespace UE::AnimationGhosting::Private;

	auto IsOverLimit = [this](EGhostMeshType MeshType)
	{
		return MeshType == EGhostMeshType::SkeletalPose
			? FreeSkeletalSlots.Num() > MaxFreeSkeletalComponents
			: FreeStaticSlots.Num() > MaxFreeStaticComponents;
	};

	// Only trim free slots sitting at the end of the parallel arrays so slot indices stay stable.
	while (PooledComponents.Num() > 0)
	{
		const int32 LastSlot = PooledComponents.Num() - 1;
		const EGhostMeshType LastType = SlotTypes[LastSlot];
		TArray<int32>& FreeSlots = GetFreeSlots(LastType);
		const int32 FreeIndex = FreeSlots.IndexOfByKey(LastSlot);
		if (FreeIndex == INDEX_NONE || !IsOverLimit(LastType))
		{
			break;
		}

		FreeSlots.RemoveAtSwap(FreeIndex);
		if (UMeshComponent* Component = PooledComponents[LastSlot])
		{
			Component->DestroyComponent();
		}
		PooledComponents.Pop();
		GhostMIDs.Pop();
		OriginalMIDs.Pop();
		OriginalFadeMaterials.Pop();
		SlotTypes.Pop();
		SlotStates.Pop();
	}
}

FName AGhostRenderActor::FindOpacityParameter(UMaterialInterface* Material)
{
	if (const FName* Cached = OpacityParameterCache.Find(Material))
	{
		return *Cached;
	}

	// Opacity needs a translucent blend mode and a scalar parameter to drive it.
	FName OpacityParameter = NAME_None;
	if (!IsTranslucentBlendMode(*Material))
	{
		UE_LOGF(LogAnimationGhosting, Warning, "Ghost uses original material %ls with blend mode %ls; it can't fade (needs a translucent blend mode with an Opacity or Alpha scalar parameter).",
			*Material->GetPathName(), *UEnum::GetValueAsString(Material->GetBlendMode()));
	}
	else
	{
		static const FName CandidateNames[] = { FName("Opacity"), FName("Alpha"), FName("Transparency"), FName("Fade") };
		TArray<FMaterialParameterInfo> ParameterInfos;
		TArray<FGuid> ParameterIds;
		Material->GetAllScalarParameterInfo(ParameterInfos, ParameterIds);
		for (const FName& CandidateName : CandidateNames)
		{
			if (ParameterInfos.ContainsByPredicate([&CandidateName](const FMaterialParameterInfo& Info) { return Info.Name == CandidateName; }))
			{
				OpacityParameter = CandidateName;
				break;
			}
		}
		if (OpacityParameter.IsNone())
		{
			UE_LOGF(LogAnimationGhosting, Warning, "Ghost uses original material %ls, which is translucent but has no Opacity or Alpha scalar parameter; it can't fade.",
				*Material->GetPathName());
		}
	}

	OpacityParameterCache.Add(Material, OpacityParameter);
	return OpacityParameter;
}

UMaterialInterface* AGhostRenderActor::GetGhostBaseMaterial()
{
	// Reloads when the asset was deleted (reference nulled) or wasn't authored at the last attempt.
	if (!GhostBaseMaterial || GhostBaseMaterial == UMaterial::GetDefaultMaterial(MD_Surface))
	{
		GhostBaseMaterial = Cast<UMaterialInterface>(
			FSoftObjectPath(TEXT("/AnimationGhosting/Materials/M_GhostBase.M_GhostBase")).TryLoad());
		if (!GhostBaseMaterial)
		{
			// Material asset not authored yet; the default material has no ghost params but
			// keeps the pool testable.
			GhostBaseMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
		}
	}
	return GhostBaseMaterial;
}

#undef LOCTEXT_NAMESPACE
