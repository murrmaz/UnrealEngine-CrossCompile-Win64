// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "PCGCommon.h"
#include "Containers/ArrayView.h"
#include "Misc/NotNull.h"
#include "Templates/NonNullPointer.h"
#include "Templates/SubclassOf.h"

class IPCGGraphExecutionSource;
class UStaticMesh;
class UWorld;
struct FVerseTagTypeInfoContainer;

namespace verse
{
	class entity;
	class mesh_component;
	class simulation_entity;
}

namespace PCGEntityHelpers
{
	verse::entity* GetEntity(const IPCGGraphExecutionSource* InExecutionSource);
	verse::simulation_entity* GetSimulationEntity(const IPCGGraphExecutionSource* InExecutionSource);
	TArray<TNonNullPtr<verse::entity>> FindEntitiesByTag(const IPCGGraphExecutionSource* InExecutionSource, const FVerseTagTypeInfoContainer& InTags);

	/** The Verse mesh_component class generated for InMesh, or null when the mesh has none (outside the editor, only loaded classes are considered). */
	TSubclassOf<verse::mesh_component> FindMeshComponentClassForMesh(const UStaticMesh* InMesh);

	/**
	 * Adds entities constructed under ParentEntity to it, and returns the ones it accepted. In an editor world they get
	 * their external packages and overrides recorded (AddConstructedEntities); a game world's generated entities have neither.
	 * Each entity is kept local first when its output must not replicate (ApplyReplicationSetting),
	 * and made transient first when the execution source's output is not saved (ApplyTransientSetting).
	 */
	TArray<TNonNullPtr<verse::entity>> AddConstructedEntitiesForWorld(const IPCGGraphExecutionSource* InExecutionSource, const UWorld& World, TNotNull<verse::entity*> ParentEntity, TConstArrayView<TNonNullPtr<verse::entity>> Entities);

	/** In a game world, keeps a new generated entity from replicating on a client or when the execution source's output must not replicate. Call before the entity is in the scene. */
	void ApplyReplicationSetting(const IPCGGraphExecutionSource* InExecutionSource, const UWorld& World, verse::entity& InEntity);

	/** Makes a new generated entity transient when the execution source's output is not saved. Call before the entity is in the scene. */
	void ApplyTransientSetting(const IPCGGraphExecutionSource* InExecutionSource, verse::entity& InEntity);
}