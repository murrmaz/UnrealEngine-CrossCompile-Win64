// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AnimationGhostingSubsystem.h"

#include "AnimationGhostingSettings.h"
#include "Components/PrimitiveComponent.h"
#include "Engine/Level.h"
#include "Engine/PostProcessVolume.h"
#include "Engine/Scene.h"
#include "Engine/World.h"
#include "GhostRenderActor.h"
#include "GhostTypes.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "UObject/SoftObjectPath.h"

namespace UE::AnimationGhosting::Private
{
	const FName OutlineEnabledParamName("OutlineEnabled");
	const FName FillOpacityParamName("FillOpacity");
	const FName OutlineWidthParamName("OutlineWidth");
	const FName OutlineStartOpacityParamName("OutlineStartOpacity");
	const FName OutlineEndOpacityParamName("OutlineEndOpacity");
	const FName GhostBitFadesLowParamName("GhostBitFadesLow");
	const FName GhostBitFadesHighParamName("GhostBitFadesHigh");
	const FName GhostBitFillsLowParamName("GhostBitFillsLow");
	const FName GhostBitFillsHighParamName("GhostBitFillsHigh");
	const FName GhostBitOutlinesLowParamName("GhostBitOutlinesLow");
	const FName GhostBitOutlinesHighParamName("GhostBitOutlinesHigh");

	// Vector parameter holding the color of one outline stencil bit: GhostBitColor_0..7.
	FName GetGhostBitColorParamName(int32 Bit)
	{
		return FName(TEXT("GhostBitColor"), Bit + 1);
	}
}

void UAnimationGhostingSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	OnWorldCleanupHandle = FWorldDelegates::OnWorldCleanup.AddUObject(this, &UAnimationGhostingSubsystem::OnWorldCleanup);
	OnSettingsChangedHandle = UAnimationGhostingSettings::Get()->OnGhostRenderPropertyChanged.AddLambda(
		[this](FName PropertyName)
		{
			RefreshRenderSettings();
		});
}

void UAnimationGhostingSubsystem::Deinitialize()
{
	FWorldDelegates::OnWorldCleanup.Remove(OnWorldCleanupHandle);
	OnWorldCleanupHandle.Reset();

	// The settings CDO may already be gone at engine shutdown (same caveat as the motion trail
	// options CDO) - only unbind if the object is still reachable.
	if (UObjectInitialized())
	{
		if (UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get())
		{
			Settings->OnGhostRenderPropertyChanged.Remove(OnSettingsChangedHandle);
		}
	}
	OnSettingsChangedHandle.Reset();

	Super::Deinitialize();
}

FGuid UAnimationGhostingSubsystem::RegisterClient(FName DebugName)
{
	const FGuid ClientId = FGuid::NewGuid();
	Clients.Add(ClientId, DebugName);
	return ClientId;
}

void UAnimationGhostingSubsystem::UnregisterClient(const FGuid& ClientId)
{
	ClearGhosts(ClientId);
	Clients.Remove(ClientId);
}

void UAnimationGhostingSubsystem::SetGhosts(const FGuid& ClientId, UWorld* World, TArrayView<const UE::AnimationGhosting::FGhostInstanceDesc> Ghosts)
{
	if (!Clients.Contains(ClientId) || !World)
	{
		return;
	}

	// A client draws in one world at a time; drop anything it had elsewhere (e.g. after a map change).
	for (const TPair<TObjectPtr<UWorld>, TObjectPtr<AGhostRenderActor>>& Pair : WorldPools)
	{
		if (Pair.Key != World && Pair.Value)
		{
			Pair.Value->ReleaseAllForClient(ClientId);
		}
	}

	if (Ghosts.Num() == 0)
	{
		if (const TObjectPtr<AGhostRenderActor>* Pool = WorldPools.Find(World))
		{
			if (IsValid(*Pool))
			{
				(*Pool)->ReleaseAllForClient(ClientId);
			}
		}
		UpdateAllOutlines();
		return;
	}

	if (AGhostRenderActor* Pool = FindOrCreatePool(World))
	{
		Pool->SetGhostsForClient(ClientId, Ghosts);
	}
	UpdateAllOutlines();
}

void UAnimationGhostingSubsystem::ClearGhosts(const FGuid& ClientId)
{
	for (const TPair<TObjectPtr<UWorld>, TObjectPtr<AGhostRenderActor>>& Pair : WorldPools)
	{
		if (Pair.Value)
		{
			Pair.Value->ReleaseAllForClient(ClientId);
		}
	}
	UpdateAllOutlines();
}

bool UAnimationGhostingSubsystem::FindGhost(const UPrimitiveComponent* Component, FGuid& OutClientId, FGuid& OutOwnerId, FFrameNumber& OutFrame) const
{
	if (!Component)
	{
		return false;
	}

	if (const TObjectPtr<AGhostRenderActor>* Pool = WorldPools.Find(Component->GetWorld()))
	{
		return IsValid(*Pool) && (*Pool)->FindGhost(Component, OutClientId, OutOwnerId, OutFrame);
	}
	return false;
}

void UAnimationGhostingSubsystem::RefreshRenderSettings()
{
	for (const TPair<TObjectPtr<UWorld>, TObjectPtr<AGhostRenderActor>>& Pair : WorldPools)
	{
		if (Pair.Value)
		{
			Pair.Value->RefreshRenderSettings();
		}
	}
	UpdateOutlineMIDParams();
	UpdateAllOutlines();
}

void UAnimationGhostingSubsystem::OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	// The pool actor and outline volume die with their world; clients re-submit on their next update.
	WorldPools.Remove(World);
	OutlineVolumes.Remove(World);
}

AGhostRenderActor* UAnimationGhostingSubsystem::FindOrCreatePool(UWorld* World)
{
	if (const TObjectPtr<AGhostRenderActor>* Existing = WorldPools.Find(World))
	{
		if (IsValid(*Existing))
		{
			return *Existing;
		}
	}

	FActorSpawnParameters SpawnParameters;
	SpawnParameters.ObjectFlags = RF_Transient | RF_DuplicateTransient;
	SpawnParameters.bHideFromSceneOutliner = true;
	SpawnParameters.OverrideLevel = World->PersistentLevel;
	AGhostRenderActor* Pool = World->SpawnActor<AGhostRenderActor>(SpawnParameters);
	if (Pool)
	{
		WorldPools.Add(World, Pool);
	}
	return Pool;
}

UMaterialInstanceDynamic* UAnimationGhostingSubsystem::GetOutlineMID()
{
	// Created on first use, and again once its base material was deleted, which leaves it without a parent.
	if (!OutlineMID || !OutlineMID->Parent)
	{
		// No sensible default for a post-process material; until the asset is authored the outline
		// simply doesn't draw.
		if (UMaterialInterface* Base = Cast<UMaterialInterface>(
			FSoftObjectPath(TEXT("/AnimationGhosting/Materials/M_GhostOutlinePP.M_GhostOutlinePP")).TryLoad()))
		{
			OutlineMID = UMaterialInstanceDynamic::Create(Base, this);
			UpdateOutlineMIDParams();
		}
	}
	return OutlineMID;
}

void UAnimationGhostingSubsystem::UpdateOutlineMIDParams()
{
	using namespace UE::AnimationGhosting;
	using namespace UE::AnimationGhosting::Private;

	if (!OutlineMID)
	{
		return;
	}

	const UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get();
	OutlineMID->SetScalarParameterValue(OutlineWidthParamName, Settings->OutlineWidth);
	// Each ghost's opacity runs from start to end; the fill is a fraction of it.
	OutlineMID->SetScalarParameterValue(OutlineStartOpacityParamName, Settings->StartingOpacity);
	OutlineMID->SetScalarParameterValue(OutlineEndOpacityParamName, Settings->EndOpacity);
}

APostProcessVolume* UAnimationGhostingSubsystem::FindOrCreateOutlineVolume(UWorld* World)
{
	APostProcessVolume* Volume = nullptr;
	if (const TObjectPtr<APostProcessVolume>* Existing = OutlineVolumes.Find(World))
	{
		Volume = IsValid(*Existing) ? ToRawPtr(*Existing) : nullptr;
	}

	if (!Volume)
	{
		FActorSpawnParameters SpawnParameters;
		SpawnParameters.ObjectFlags = RF_Transient | RF_DuplicateTransient;
		SpawnParameters.bHideFromSceneOutliner = true;
		SpawnParameters.OverrideLevel = World->PersistentLevel;
		Volume = World->SpawnActor<APostProcessVolume>(SpawnParameters);
		if (Volume)
		{
			Volume->bUnbound = true;      // apply everywhere, independent of camera position
			Volume->BlendWeight = 1.0f;
			Volume->Priority = 1000.0f;   // win over any level post-process volumes
		}
		OutlineVolumes.Add(World, Volume);
	}

	// The current outline material instance is the volume's only blendable; it is attached when missing
	// (e.g. the material asset was authored after the volume was created) or when the instance was recreated.
	if (Volume)
	{
		UMaterialInstanceDynamic* MID = GetOutlineMID();
		TArray<FWeightedBlendable>& Blendables = Volume->Settings.WeightedBlendables.Array;
		if (MID && (Blendables.Num() != 1 || Blendables[0].Object.Get() != MID))
		{
			Blendables.Reset();
			Blendables.Add(FWeightedBlendable(1.0f, MID));
		}
	}
	return Volume;
}

void UAnimationGhostingSubsystem::UpdateOutline(UWorld* World)
{
	if (!World)
	{
		return;
	}

	using namespace UE::AnimationGhosting;
	using namespace UE::AnimationGhosting::Private;

	const UAnimationGhostingSettings* Settings = UAnimationGhostingSettings::Get();
	const TObjectPtr<AGhostRenderActor>* Pool = WorldPools.Find(World);
	FGhostOutlineBits Bits;
	if (Pool && IsValid(*Pool) && (*Pool)->HasAnyGhosts())
	{
		Bits = (*Pool)->GetOutlineBits(Settings);
	}

	if (!Bits.bAnyFill && !Bits.bAnyOutline)
	{
		if (const TObjectPtr<APostProcessVolume>* Volume = OutlineVolumes.Find(World))
		{
			if (IsValid(*Volume))
			{
				(*Volume)->bEnabled = false;
			}
		}
		return;
	}

	UpdateOutlineMIDParams();
	if (UMaterialInstanceDynamic* MID = GetOutlineMID())
	{
		// Per-bit fades, colors, fills and outlines of this world's ghosts drive each ghost's outline and fill.
		auto MakeVector = [](const float* Values)
		{
			return FLinearColor(Values[0], Values[1], Values[2], Values[3]);
		};
		float Fills[NumGhostOutlineBits];
		float Outlines[NumGhostOutlineBits];
		for (int32 Bit = 0; Bit < NumGhostOutlineBits; ++Bit)
		{
			Fills[Bit] = Bits.bFill[Bit] ? 1.0f : 0.0f;
			Outlines[Bit] = Bits.bOutline[Bit] ? 1.0f : 0.0f;
			MID->SetVectorParameterValue(GetGhostBitColorParamName(Bit), Bits.Colors[Bit]);
		}
		MID->SetScalarParameterValue(OutlineEnabledParamName, Bits.bAnyOutline ? 1.0f : 0.0f);
		MID->SetScalarParameterValue(FillOpacityParamName, Bits.bAnyFill ? Settings->FillOpacity : 0.0f);
		MID->SetVectorParameterValue(GhostBitFadesLowParamName, MakeVector(Bits.Fades));
		MID->SetVectorParameterValue(GhostBitFadesHighParamName, MakeVector(Bits.Fades + 4));
		MID->SetVectorParameterValue(GhostBitFillsLowParamName, MakeVector(Fills));
		MID->SetVectorParameterValue(GhostBitFillsHighParamName, MakeVector(Fills + 4));
		MID->SetVectorParameterValue(GhostBitOutlinesLowParamName, MakeVector(Outlines));
		MID->SetVectorParameterValue(GhostBitOutlinesHighParamName, MakeVector(Outlines + 4));
	}
	AGhostRenderActor::EnsureCustomStencilEnabled();
	if (APostProcessVolume* Volume = FindOrCreateOutlineVolume(World))
	{
		Volume->bEnabled = true;
	}
}

void UAnimationGhostingSubsystem::UpdateAllOutlines()
{
	TArray<TObjectPtr<UWorld>> Worlds;
	WorldPools.GenerateKeyArray(Worlds);
	for (const TObjectPtr<UWorld>& World : Worlds)
	{
		UpdateOutline(World);
	}
}
