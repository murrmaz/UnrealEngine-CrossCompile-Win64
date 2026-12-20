// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Misc/NotNull.h"
#include "UObject/NameTypes.h"

struct FInstancedStruct;

namespace verse
{
	class entity;
}

/**
 * Editor-only Mass presentation fragments shared by every actor-less SceneGraph component that must stay selectable
 * and visualizable in the editor without a proxy actor.
 *
 * Two ownership scopes:
 * - The typed element handle is the entity's.
 *   Any publisher may add it, none removes it: it lives until the entity's Mass state is destroyed.
 * - Visualization state (selected, hidden) is per publisher, in a fragment type per render kind
 *   (FMassEditorVisualizationFragment for a mesh).
 *   Each publisher strips only its own fragment on removal.
 * Publishers route through here so the composition and republish rules stay identical across component kinds.
 */
namespace UE::SceneGraphMass::EditorPresentation
{
	/**
	 * Publishes the entity's typed element handle, the value a hit proxy carries back to resolve a viewport click to this entity.
	 * Writes the live entity as well as a pending one, so a component added to an entity already in the scene gets it too.
	 * Idempotent across publishers: the handle is the entity's, so every publisher writes the same value.
	 */
	void PublishTypedElement(TNotNull<verse::entity*> Entity);

	/**
	 * Publishes one render kind's editor visualization state as a const shared fragment.
	 * Adds the fragment on the first publish and swaps the value on later ones; same-value publishes are absorbed where the write runs
	 * (including at command flush when deferred while Mass is processing), raising no signal.
	 * Raises SignalName once the entity is in the scene when the fragment was added or changed (pass NoSignalOnChange to raise nothing).
	 * Before scene entry the entity has no Mass state to signal, and its creation consumes the fragment as just published.
	 */
	void PublishVisualizationState(TNotNull<verse::entity*> Entity, FInstancedStruct&& State, FName SignalName);
}

#endif // WITH_EDITOR
