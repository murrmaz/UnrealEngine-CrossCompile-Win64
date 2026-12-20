// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AssetOperations/NiagaraGraphAssetOperations.h"

#include "Containers/Map.h"
#include "NiagaraGraph.h"
#include "Templates/SharedPointer.h"
#include "UObject/ObjectKey.h"

namespace NiagaraGraphAssetOperations
{
	// Shared so a broadcast keeps its delegate while listeners subscribe to other graphs or the graph is released.
	TMap<TObjectKey<UNiagaraGraph>, TSharedRef<UE::Niagara::AssetOperations::FOnGraphChanged>>& GetGraphListeners()
	{
		static TMap<TObjectKey<UNiagaraGraph>, TSharedRef<UE::Niagara::AssetOperations::FOnGraphChanged>> Listeners;
		return Listeners;
	}
}

namespace UE::Niagara::AssetOperations
{
	FOnGraphChanged& OnGraphChanged()
	{
		static FOnGraphChanged Delegate;
		return Delegate;
	}

	FOnGraphChanged& OnGraphChanged(const UNiagaraGraph& Graph)
	{
		check(IsInGameThread());
		TMap<TObjectKey<UNiagaraGraph>, TSharedRef<FOnGraphChanged>>& Listeners = NiagaraGraphAssetOperations::GetGraphListeners();
		if (const TSharedRef<FOnGraphChanged>* Found = Listeners.Find(&Graph))
		{
			return Found->Get();
		}
		return Listeners.Add(&Graph, MakeShared<FOnGraphChanged>()).Get();
	}

	void BroadcastGraphChanged(const UNiagaraGraph& Graph, const FEdGraphEditAction& Action)
	{
		OnGraphChanged().Broadcast(Graph, Action);
		if (const TSharedRef<FOnGraphChanged>* Found = NiagaraGraphAssetOperations::GetGraphListeners().Find(&Graph))
		{
			const TSharedRef<FOnGraphChanged> Listeners = *Found;
			Listeners->Broadcast(Graph, Action);
		}
	}

	void ReleaseGraphListeners(const UNiagaraGraph& Graph)
	{
		NiagaraGraphAssetOperations::GetGraphListeners().Remove(&Graph);
	}
}
