// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "ExecutionPhase.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/NameTypes.h"

#define UE_API EXECUTION_API

/**
* The three sub phases of a composite phase of any head kind (see TCompositeExecutionPhase).
* In a stand alone composite they live in its graph: a phase ordered before Main or Post must also run after Pre.
* Not an IExecutionPhase itself: the composite reaches that through its head interface.
*/
class ICompositeExecutionPhase
{
public:
	/** The entry sub phase; its Begin is the window's Begin. */
	virtual IExecutionPhase& GetPrePhase() = 0;
	/** The content sub phase; the outer phase for anything nested inside the window. */
	virtual IExecutionPhase& GetMainPhase() = 0;
	/** The exit sub phase; its End is the window's End. */
	virtual IExecutionPhase& GetPostPhase() = 0;

protected:
	// Never deleted through the interface: a composite goes through IExecutionPhase::Destroy
	virtual ~ICompositeExecutionPhase() = default;
};

/**
* A phase made of three chained sub phases, Pre, Main and Post, behind the head kind's interface.
* Registering through the composite registers into Main; Pre and Post take the work that runs ahead of or after it.
* The composite orders as a whole: chain after it through Post's End, before it through Pre's Begin.
*/
template<typename HeadType>
class TCompositeExecutionPhase final : public HeadType::InterfaceType, public ICompositeExecutionPhase
{
public:

	/**
	* Creates a composite phase.
	*
	* @param Name The composite's name, carried by Pre; Main and Post are named Name_Main and Name_Post
	* @param Dependencies RunAfterPhases and OuterPhase bind Pre, RunBeforePhases and OuterPhase bind Post
	*
	* @return The phase, registering into Main.
	*/
	[[nodiscard]] UE_API static TCompositeExecutionPhase* Create(FName Name, const FExecutionPhaseDependencies& Dependencies) requires (!HeadType::bStandAlone);

	/**
	* Creates a stand alone composite phase; the kind takes no phase dependencies (see IStandAloneExecutionPhase).
	*
	* @param Name The composite's name, carried by Pre; Main and Post are named Name_Main and Name_Post
	*
	* @return The phase, registering into Main.
	*/
	[[nodiscard]] UE_API static TCompositeExecutionPhase* Create(FName Name) requires (HeadType::bStandAlone);

	//~ Begin IExecutionRegistrar Interface
	[[nodiscard]] UE_API virtual FUpdateConnector RegisterSyncNode(FName InName, bool Signalable, const FUpdateDependencies& InDependencies = FUpdateDependencies()) override
	{
		return MainPhase->RegisterSyncNode(InName, Signalable, InDependencies);
	}

	using IExecutionRegistrar::RegisterFunction;
	[[nodiscard]] UE_API virtual FUpdateConnector RegisterFunction(FName InName, TExecuteFn Function, const FUpdateDependencies& InDependencies = FUpdateDependencies(), float Interval = 0.0f) override
	{
		return MainPhase->RegisterFunction(InName, MoveTemp(Function), InDependencies, Interval);
	}

	[[nodiscard]] UE_API virtual FUpdateConnector RegisterObjectFunction(UObject* Object, TUObjectExecuteFn Function, const FUpdateDependencies& InDependencies = FUpdateDependencies(), float Interval = 0.0f, uint8 MaxThreadWidth = 1) override
	{
		return MainPhase->RegisterObjectFunction(Object, Function, InDependencies, Interval, MaxThreadWidth);
	}

	[[nodiscard]] UE_API virtual FUpdateConnector RegisterGraphLink(FName InName, const FUpdateConnector& LinkedContinuation, const FUpdateDependencies& InDependencies = FUpdateDependencies()) override
	{
		return MainPhase->RegisterGraphLink(InName, LinkedContinuation, InDependencies);
	}
	//~ End IExecutionRegistrar Interface

	//~ Begin IExecutionPhase Interface
	UE_API virtual FUpdateConnectorWeak GetBegin() override
	{
		return PrePhase->GetBegin();
	}

	UE_API virtual FUpdateConnectorWeak GetEnd() override
	{
		return PostPhase->GetEnd();
	}

	UE_API virtual bool IsStandAlone() const override
	{
		return HeadType::bStandAlone;
	}

	UE_API virtual FName GetName() const override
	{
		return Name;
	}
	//~ End IExecutionPhase Interface

	//~ Begin ICompositeExecutionPhase Interface
	UE_API virtual TExecutionPhase<HeadType>& GetPrePhase() override
	{
		return *PrePhase;
	}

	UE_API virtual FExecutionPhase& GetMainPhase() override
	{
		return *MainPhase;
	}

	UE_API virtual FExecutionPhase& GetPostPhase() override
	{
		return *PostPhase;
	}
	//~ End ICompositeExecutionPhase Interface

private:
	UE_NONCOPYABLE(TCompositeExecutionPhase)
	TCompositeExecutionPhase() = default;
	// Destruction goes through IExecutionPhase::Destroy so the sub phases are destroyed first
	virtual ~TCompositeExecutionPhase() override = default;

	// Chains Main and Post after the Pre that Create built with the head kind. All three exist up front: dependents
	// resolve GetEnd() to Post's End at wiring time, and the distinct boundary nodes keep a gap between sub phases
	UE_API void InitializeSubPhases(TExecutionPhase<HeadType>* InPrePhase, FName InName, const FExecutionPhaseDependencies& Dependencies)
	{
		Name = InName;
		PrePhase = InPrePhase;

		FExecutionPhaseDependencies MainDependencies;
		MainDependencies.RunAfterPhases.Add(PrePhase);
		MainPhase = FExecutionPhase::Create(FName(InName.ToString() + TEXT("_Main")), MainDependencies);

		FExecutionPhaseDependencies PostDependencies;
		PostDependencies.OuterPhase = Dependencies.OuterPhase;
		PostDependencies.RunAfterPhases.Add(MainPhase);
		PostDependencies.RunBeforePhases = Dependencies.RunBeforePhases;
		PostPhase = FExecutionPhase::Create(FName(InName.ToString() + TEXT("_Post")), PostDependencies);

		// Dump only: the composite is boxed under its name, its sub phases' boxes inside
		FExecutionManager::Get().DeclareWindow(InName, PrePhase->GetBegin(), PostPhase->GetEnd());
	}

	// Dependents first: Post and Main chain after Pre
	UE_API virtual void UnregisterNodes(FExecutionManager& Manager) override
	{
		IExecutionPhase::Destroy(PostPhase, &Manager);
		IExecutionPhase::Destroy(MainPhase, &Manager);
		IExecutionPhase::Destroy(PrePhase, &Manager);
	}

	TExecutionPhase<HeadType>*	PrePhase = nullptr;
	FExecutionPhase*			MainPhase = nullptr;
	FExecutionPhase*			PostPhase = nullptr;
	FName						Name;
};

using FCompositeExecutionPhase				= TCompositeExecutionPhase<FRegularPhaseHead>;
using FContinuableCompositeExecutionPhase	= TCompositeExecutionPhase<FContinuablePhaseHead>;
using FStandAloneCompositeExecutionPhase	= TCompositeExecutionPhase<FStandAlonePhaseHead>;

// Defined and instantiated for the three head kinds in CompositeExecutionPhase.cpp; every member carries UE_API (see ExecutionPhase.h)
extern template class TCompositeExecutionPhase<FRegularPhaseHead>;
extern template class TCompositeExecutionPhase<FContinuablePhaseHead>;
extern template class TCompositeExecutionPhase<FStandAlonePhaseHead>;

#undef UE_API
