// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ExecutionPhase.h"

bool IContinuableExecutionPhase::Continue(float DT)
{
	// This defensive setup will be removed once we decide what to do with Worlds being manually ticked outside of BeginFrame/EndFrame.
	FExecutionManager& ExecutionManager = FExecutionManager::Get();
	if (ExecutionManager.CanBeContinued(GetBegin()))
	{
		ExecutionManager.Continue(GetBegin(), DT);
		return true;
	}

	checkf(ExecutionManager.ContinuationIsEmpty(GetBegin()), TEXT("Execution phase '%s' can't be continued (its graph is suspended elsewhere, or already completed without a stand alone entry) and can't be skipped over since its window has updates to run."), *GetName().ToString());
	return false;
}

bool IContinuableExecutionPhase::CanBeContinued()
{
	return FExecutionManager::Get().CanBeContinued(GetBegin());
}

bool IContinuableExecutionPhase::ContinuationIsEmpty()
{
	return FExecutionManager::Get().ContinuationIsEmpty(GetBegin());
}

bool IStandAloneExecutionPhase::Run(float DT)
{
	FExecutionManager& ExecutionManager = FExecutionManager::Get();
	if (!ExecutionManager.CanBeContinued(GetBegin()))
	{
		return false;
	}

	ExecutionManager.RunStandAloneGraph(GetBegin(), DT);
	return true;
}

template <typename HeadType>
TExecutionPhase<HeadType>* TExecutionPhase<HeadType>::Create(FName Name, const FExecutionPhaseDependencies& Dependencies) requires (!HeadType::bStandAlone)
{
	TExecutionPhase* Phase = new TExecutionPhase();
	Phase->InitializePhase(Name, Dependencies);
	return Phase;
}

template <typename HeadType>
TExecutionPhase<HeadType>* TExecutionPhase<HeadType>::Create(FName Name) requires (HeadType::bStandAlone)
{
	TExecutionPhase* Phase = new TExecutionPhase();
	Phase->InitializePhase(Name, FExecutionPhaseDependencies());
	return Phase;
}

template <typename HeadType>
FUpdateConnector TExecutionPhase<HeadType>::RegisterSyncNode(FName InName, bool Signalable, const FUpdateDependencies& InDependencies)
{
	return FExecutionManager::Get().RegisterSyncNode(InName, Signalable, WindowDependencies(InDependencies));
}

template <typename HeadType>
FUpdateConnector TExecutionPhase<HeadType>::RegisterFunction(FName InName, TExecuteFn Function, const FUpdateDependencies& InDependencies,
	float Interval)
{
	const FName NodeName = InName.IsNone() ? FName(Name.ToString() + "_Function") : InName;
	return FExecutionManager::Get().RegisterFunction(NodeName, MoveTemp(Function), WindowDependencies(InDependencies), Interval);
}

template <typename HeadType>
FUpdateConnector TExecutionPhase<HeadType>::RegisterObjectFunction(UObject* Object, TUObjectExecuteFn Function,
	const FUpdateDependencies& InDependencies, float Interval, uint8 MaxThreadWidth)
{
	return FExecutionManager::Get().RegisterObjectFunction(Object, Function, WindowDependencies(InDependencies), Interval, MaxThreadWidth);
}

template <typename HeadType>
FUpdateConnector TExecutionPhase<HeadType>::RegisterGraphLink(FName InName, const FUpdateConnector& LinkedContinuation, const FUpdateDependencies& InDependencies)
{
	return FExecutionManager::Get().RegisterGraphLink(InName, LinkedContinuation, WindowDependencies(InDependencies));
}

template <typename HeadType>
bool TExecutionPhase<HeadType>::IsStandAlone() const
{
	return HeadType::bStandAlone;
}

template <typename HeadType>
void TExecutionPhase<HeadType>::InitializePhase(FName InName, const FExecutionPhaseDependencies& Dependencies)
{
	Name = InName;

	FUpdateDependencies	BeginPhaseDeps;
	FUpdateDependencies	EndPhaseDeps;

	if (Dependencies.OuterPhase)
	{
		BeginPhaseDeps.RunAfter.Add(Dependencies.OuterPhase->GetBegin());
		EndPhaseDeps.RunBefore.Add(Dependencies.OuterPhase->GetEnd());
	}

	for (IExecutionPhase* PhaseDep : Dependencies.RunAfterPhases)
	{
		BeginPhaseDeps.RunAfter.Add(PhaseDep->GetEnd());
	}

	for (IExecutionPhase* PhaseDep : Dependencies.RunBeforePhases)
	{
		// Nothing can be ordered ahead of a stand alone continuation
		checkf(!PhaseDep->IsStandAlone(), TEXT("Phase '%s' cannot run before a stand alone phase"), *InName.ToString());
		EndPhaseDeps.RunBefore.Add(PhaseDep->GetBegin());
	}

	if constexpr (HeadType::bContinuationBegin)
	{
		// The phase entry is a continuation node: execution suspends when the containing graph reaches
		// the phase (or, for stand alone phases, the graph can be entered here at any time) and
		// Continue runs the phase window
		BeginConnector = FExecutionManager::Get().RegisterContinuation(InName, BeginPhaseDeps, HeadType::bStandAlone);
	}
	else
	{
		BeginConnector = FExecutionManager::Get().RegisterSyncNode(FName(InName.ToString() + "_Begin"), false, BeginPhaseDeps);
	}

	EndPhaseDeps.RunAfter.Add(BeginConnector);
	EndConnector = FExecutionManager::Get().RegisterSyncNode(FName(InName.ToString() + "_End"), false, EndPhaseDeps);

	// Dump only: the window is boxed under the phase name
	FExecutionManager::Get().DeclareWindow(InName, BeginConnector, EndConnector);

	// @ec-todo!!! higher level validation before we try creating the connectors
}

template <typename HeadType>
void TExecutionPhase<HeadType>::UnregisterNodes(FExecutionManager& Manager)
{
	Manager.Unregister(BeginConnector);
	Manager.Unregister(EndConnector);
}

template <typename HeadType>
FUpdateDependencies TExecutionPhase<HeadType>::WindowDependencies(const FUpdateDependencies& InDependencies) const
{
	FUpdateDependencies Dependencies = InDependencies;
	Dependencies.RunAfter.Add(BeginConnector);
	Dependencies.RunBefore.Add(EndConnector);
	return Dependencies;
}

// The exported instantiations declared extern in ExecutionPhase.h
template class TExecutionPhase<FRegularPhaseHead>;
template class TExecutionPhase<FContinuablePhaseHead>;
template class TExecutionPhase<FStandAlonePhaseHead>;
