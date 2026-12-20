// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Delegates/IDelegateInstance.h"
#include "EditorSubsystem.h"
#include "GhostTypes.h"
#include "Misc/Guid.h"
#include "UObject/ObjectPtr.h"
#include "AnimationGhostingSubsystem.generated.h"

#define UE_API ANIMATIONGHOSTING_API

class AGhostRenderActor;
class APostProcessVolume;
class UMaterialInstanceDynamic;
class UPrimitiveComponent;
class UWorld;

/**
 * Editor-wide service that draws ghost (onion-skin) copies of meshes. Tools register as clients
 * and submit their full ghost set each time it changes; the subsystem owns a pool of mesh
 * components per world and diffs submissions against the previous set so updates (e.g. scrubbing)
 * reuse components instead of recreating them. Render look (colors, opacity ramp, outline) comes
 * from UAnimationGhostingSettings and is applied here, not by clients.
 */
UCLASS(MinimalAPI)
class UAnimationGhostingSubsystem : public UEditorSubsystem
{
	GENERATED_BODY()

public:
	// UEditorSubsystem interface
	UE_API virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	UE_API virtual void Deinitialize() override;

	/** Register a tool that wants to draw ghosts. Each client owns an independent ghost set. */
	UE_API FGuid RegisterClient(FName DebugName);

	/** Remove a client and release all of its ghosts back to the pools. */
	UE_API void UnregisterClient(const FGuid& ClientId);

	/**
	 * Replace the client's ghost set. The pool matches new ghosts to the client's existing
	 * components by mesh so a typical update is transform/material-parameter sets only.
	 * An empty array (or render settings that draw nothing) clears the client's ghosts.
	 */
	UE_API void SetGhosts(const FGuid& ClientId, UWorld* World, TArrayView<const UE::AnimationGhosting::FGhostInstanceDesc> Ghosts);

	/** Release all of the client's ghosts in every world. */
	UE_API void ClearGhosts(const FGuid& ClientId);

	/** Re-apply render settings to all live ghost components; no client re-submission needed. */
	UE_API void RefreshRenderSettings();

	/** Resolves a clicked component to the selectable ghost it draws (client, owner and frame). */
	UE_API bool FindGhost(const UPrimitiveComponent* Component, FGuid& OutClientId, FGuid& OutOwnerId, FFrameNumber& OutFrame) const;

private:
	void OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

	AGhostRenderActor* FindOrCreatePool(UWorld* World);

	// Post-process outline: one shared dynamic material instance, applied per world through an
	// unbound post-process volume. The material edge-detects the ghost custom-depth stencil.
	UMaterialInstanceDynamic* GetOutlineMID();
	void UpdateOutlineMIDParams();
	APostProcessVolume* FindOrCreateOutlineVolume(UWorld* World);
	void UpdateOutline(UWorld* World);
	void UpdateAllOutlines();

	/** One transient, pooled render actor per world; entries drop when their world cleans up. */
	UPROPERTY()
	TMap<TObjectPtr<UWorld>, TObjectPtr<AGhostRenderActor>> WorldPools;

	/** One transient unbound post-process volume per world that injects the outline material. */
	UPROPERTY()
	TMap<TObjectPtr<UWorld>, TObjectPtr<APostProcessVolume>> OutlineVolumes;

	/** Shared dynamic instance of the post-process outline material. */
	UPROPERTY()
	TObjectPtr<UMaterialInstanceDynamic> OutlineMID;

	TMap<FGuid, FName> Clients;

	FDelegateHandle OnWorldCleanupHandle;
	FDelegateHandle OnSettingsChangedHandle;
};

#undef UE_API
