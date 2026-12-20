// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Delegates/Delegate.h"

class UNiagaraGraph;
struct FEdGraphEditAction;

namespace UE::Niagara::AssetOperations
{
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnGraphChanged, const UNiagaraGraph&, const FEdGraphEditAction&);

	/** Published by Niagara graph notifications; listeners filter against their current graphs. */
	FOnGraphChanged& OnGraphChanged();

	/** Published by one graph's notifications after OnGraphChanged, so the many listeners that each follow one graph only hear about that graph. */
	FOnGraphChanged& OnGraphChanged(const UNiagaraGraph& Graph);

	/** Publishes a graph's change to OnGraphChanged and then to the graph's own listeners. */
	void BroadcastGraphChanged(const UNiagaraGraph& Graph, const FEdGraphEditAction& Action);

	/** Drops a destroyed graph's own listeners. */
	void ReleaseGraphListeners(const UNiagaraGraph& Graph);
}
