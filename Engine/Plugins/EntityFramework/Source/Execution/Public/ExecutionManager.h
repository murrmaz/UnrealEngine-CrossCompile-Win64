// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Concepts/DerivedFrom.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/ChunkedArray.h"
#include "Containers/Set.h"
#include "Delegates/Delegate.h"
#include "Engine/EngineBaseTypes.h"
#include "Templates/UniquePtr.h"
#include "ProfilingDebugging/CsvProfilerConfig.h"
#include "UObject/Object.h"
#include "ExecutionSubsystem.h"
#include "UpdateConnector.h"

#define UE_API EXECUTION_API

EXECUTION_API DECLARE_LOG_CATEGORY_EXTERN(LogExecutionManager, Log, All);

// The EndFrame execution phase runs past every tick group, at the end of the world tick.
// This is its key for whoever keys the phases by ETickingGroup:
// one past the engine's groups, a value no tick function can be registered in
constexpr ETickingGroup TG_EndFrame = TG_MAX;

#define UE_ENABLE_EXECUTIONMANAGER_CAPTURE (!UE_BUILD_SHIPPING)
#define UE_EXECUTION_NODES_NAMES	1

class FExecutionManager;
class FExecutionCaptureRecorder;
class FExecutionCapturePlayer;
struct FExecutionSubGraph;

template <class T, template <class...> class ContainerType>
class TUpdateDependencies
{
public:
	void Clear()
	{
		RunBefore.Empty();
		RunAfter.Empty();
		Signaling.Empty();
		SignaledBy.Empty();
	}

	bool IsEmpty() const
	{
		return RunBefore.IsEmpty() && RunAfter.IsEmpty() && Signaling.IsEmpty() && SignaledBy.IsEmpty();
	}
	
	SIZE_T GetAllocatedSize() const
	{
		return RunBefore.GetAllocatedSize() + RunAfter.GetAllocatedSize() + Signaling.GetAllocatedSize() + SignaledBy.GetAllocatedSize();
	}

	// Ordering dependencies, they merge the linked nodes into the same execution graph
	ContainerType<T> RunBefore;
	ContainerType<T> RunAfter;
	// Signal propagation dependencies, not ordering dependencies: the linked nodes can live in separate
	// graphs and Signal() propagates across them. Signal edges must originate from signalable nodes.
	// Nodes this node is signaling (its signal propagates to them)
	ContainerType<T> Signaling;
	// Nodes this node is signaled by (a node with signal sources only runs when signaled)
	ContainerType<T> SignaledBy;
};

using FUpdateDependencies			= TUpdateDependencies<FUpdateConnectorWeak, TArray>;
using TExecuteFn					= TFunction<void(float)>;
using TUObjectExecuteFn				= TMemFunPtrType<false, UObject, void(float)>::Type;
using FResolvedUpdateDependencies	= TUpdateDependencies<FUpdateNodeBase*, TSet>;

#pragma region ExecutionManagerNodeTypes
struct FUpdateNodeBase
{
	enum NodeType : uint8
	{
		Sync,
		Function,
		Object,
		Continuation,
		GraphLink,
		Invalid
	};

	bool							bRunonGameThread:1 = true;
	bool							bSignalable:1 = false;		// marked signalable by the system user
	bool							bIsSignalable:1 = false;		// marked or became Signalable by virtue of being in a signalable chain
	bool							bPendingFinishRegister:1 = false;
	bool							bPendingRemove:1 = false;	// logically removed; pool slot is recycled by FlushPendingRemovals
	// Slot of this node's pending entry in FExecutionManager::SignaledConnectors, INDEX_NONE when
	// none. Back-index for O(1) dedup/removal/membership of deferred signals (no linear scans).
	int32							DeferredSignalIndex = INDEX_NONE;
	// Slot of this node in FExecutionManager::UnassignedNodes, INDEX_NONE when placed or untracked.
	// Back-index for O(1) dedup/removal when an unassigned node is released before AssignSubGraphs.
	int32							UnassignedIndex = INDEX_NONE;
	// Stamp of the last signal event delivered to this node, directly or through propagation; 0 = never signaled.
	// Monotonic and never consumed by execution: readers compare it against a stored value to detect
	// new signals (FExecutionManager::GetSignalSerial).
	// Doubles as the per-event visited guard letting repeat signals re-stamp signaled subtrees.
	uint64							SignalSerial = 0;
	NodeType						Type = Invalid;

	uint32							AllocIndex = INDEX_NONE;
	// Pool-slot generation, bumped by TChunkedPool::Release when the slot is recycled. Connectors
	// are stamped with it at creation so stale handles self-invalidate (see FUpdateConnector::IsActive)
	uint32							Serial = 0;
	uint32							Index = INDEX_NONE;
	uint32							SubGraphIndex = 0;			// index into FExecutionSubGraph::Nodes (unordered)
	int32							TopologicalIndex = INDEX_NONE;	// index into FExecutionSubGraph::UpdateNodeList (sorted)
	FExecutionSubGraph* SubGraph = nullptr;
	FResolvedUpdateDependencies		Dependencies;
	UE_API virtual ~FUpdateNodeBase();
	virtual void Run(float DT) = 0;
	UE_API virtual void ModifiedDependencies(FExecutionManager* Owner);	
	virtual void DisableUpdate(const FUpdateConnector& Connector) = 0;
	UE_API virtual SIZE_T GetAllocatedSize() const;

	bool IsValid() { return Type != Invalid && Index != INDEX_NONE && !bPendingRemove; }

	// Signalable regardless of predecessor chain: marked signalable by the system user, or
	// signal-gated (a node with signal sources only runs when signaled)
	bool IsInherentlySignalable() const { return bSignalable || Dependencies.SignaledBy.Num() > 0; }

#if UE_EXECUTION_NODES_NAMES
	FString							NodeName;
	const FString&					GetName() const { return NodeName; }
#else	
	UE_API const FString& GetName() const;
#endif

	// Callbacks passed to ForAll/ForAllOutgoing may return EIteration to stop the
	// iteration early, or return void to visit every neighbour.
	template<typename T>
	void ForAllOutgoing(T&& Function);

	template<typename T>
	void ForAll(T&& Function);
};

// Defined here rather than in UpdateConnector.h: both need the full FUpdateNodeBase definition.
inline FUpdateConnector::FUpdateConnector(FUpdateNodeBase& Node, UObject* InObject)
	: UpdateNode(&Node), Object(InObject), SerialNumber(Node.Serial)
{
}

inline bool FUpdateConnector::IsActive() const
{
	return UpdateNode != nullptr && UpdateNode->Serial == SerialNumber;
}

struct FNodeUpdateInterval
{
	float Interval = 0.0f;
	float UpdateIntervalRemainder = 0.0f;
	float SkippedUpdateTime = 0.0f;

	UE_API void Set(float InInterval);
	UE_API float UpdateInterval(float DeltaSeconds);
};

struct FUpdateObjectInfo
{
	TWeakObjectPtr<UObject>		Object;
	FNodeUpdateInterval			Interval;
	bool						UpdateDisabled = false;
};

struct FUObjectUpdateNode : public FUpdateNodeBase
{	
	uint8 						MaxThreadWidth = 1;
	TUObjectExecuteFn 			Function;
	TArray<FUpdateObjectInfo> 	Objects;
	uint64	         			HashSeed = 0;
	uint64	         			Hash = 0;

	UE_API void UpdateHash();
	UE_API virtual void Run(float DT) override;
	UE_API virtual void ModifiedDependencies(FExecutionManager* Owner) override;
	UE_API virtual void DisableUpdate(const FUpdateConnector& Connector) override;
	UE_API virtual SIZE_T GetAllocatedSize() const override;
};

struct FUpdateSyncNode : public FUpdateNodeBase
{
	// UE-TODO!!! Decide whether we use FName or FString
	FName Name;

	UE_API virtual void Run(float DT) override;
	UE_API virtual void DisableUpdate(const FUpdateConnector& Connector) override;
};

// Single call to the function per node
struct FUpdateNode : public FUpdateNodeBase
{
	TExecuteFn		 		Function;
	FNodeUpdateInterval		Interval;
	bool					UpdateDisabled = false;

	UE_API virtual void Run(float DT) override;
	UE_API virtual void DisableUpdate(const FUpdateConnector& Connector) override;	
};

//@todo-ec This kind of node exists to stop the execution of the UpdateGraph so that we can pass 
// control around, either for tests or for initial integration where the FExecutionManager will 
// not be coordinating the whole engine
// Ideally these would be choke points with clear interops with Unreal
struct FContinuationNode : FUpdateNodeBase
{
	// UE-TODO!!! Decide whether we use FName or FString
	FName Name;

	// The generated graph under this node must start with it (validated after graph generation),
	// allowing Continue() to enter the graph at any time in the frame
	bool bStandAlone = false;

	UE_API virtual void Run(float DT) override;
	UE_API virtual void DisableUpdate(const FUpdateConnector& Connector) override;
};

// Auto-continue link: when execution reaches this node, the manager runs the linked stand alone
// graph inline (from its continuation) before proceeding with the current graph
struct FGraphLinkNode : FUpdateNodeBase
{
	// UE-TODO!!! Decide whether we use FName or FString
	FName Name;

	// The stand alone continuation of the graph to run when this node is reached
	FUpdateConnectorWeak LinkedContinuation;

	UE_API virtual void Run(float DT) override;
	UE_API virtual void DisableUpdate(const FUpdateConnector& Connector) override;
};

#pragma endregion

#pragma region  HelperTemplates
template <typename T>
class TChunkedPool : public TChunkedArray<T>
{
	TArray<uint32>		FreeObjectIndices;
	using Base = TChunkedArray<T>;
	using ChunkType = typename TChunkedArray<T>::FChunk;

	public:

	T& Allocate()
	{
		// Check for free elements for reuse
		if (FreeObjectIndices.Num())
		{
			const uint32 ElementIndex = FreeObjectIndices.Pop();
			check(ElementIndex != INDEX_NONE);
			T& Result = (*this)[ElementIndex];
			Result.AllocIndex = ElementIndex;
			return Result;
		}

		// Get a new Index
		const uint32 ElementIndex = (*this).Add(1);
		check(ElementIndex != INDEX_NONE);
		T& Result = (*this)[ElementIndex];
		Result.AllocIndex = ElementIndex;
		return Result;
	}

	void Release(T& InElement)
	{
		const uint32 Index = InElement.AllocIndex;
		check(Index != INDEX_NONE);
		// The generation serial survives the reset and invalidates every connector still stamped
		// with the old generation (see FUpdateConnector::IsActive)
		const uint32 NextSerial = InElement.Serial + 1;
		(*this)[Index] = T();
		(*this)[Index].Serial = NextSerial;
		FreeObjectIndices.Add(Index);
	}

	SIZE_T GetAllocatedSize() const
	{
		return Base::GetAllocatedSize() + FreeObjectIndices.GetAllocatedSize();
	}
};

class FIndexPool
{
	uint32								CurrentIndex = 0;
	TArray<uint32>						FreeIndices;

	public:

		uint32	GetMaxIndex() 
		{ 
			return CurrentIndex; 
		}

		uint32	AcquireIndex()
		{	
			if (FreeIndices.Num())
			{
				uint32 Index = FreeIndices.Pop();
				return Index;
			}

			uint32 Index = CurrentIndex;
			CurrentIndex++;
			return Index;
		}

		void ReleaseIndex(uint32 InIndexToRelease)
		{
			FreeIndices.Add(InIndexToRelease);
		}

		SIZE_T GetAllocatedSize() const
		{
			return FreeIndices.GetAllocatedSize();
		}

};

#pragma endregion

/**
* The shared registration surface of the execution system, implemented natively by the global FExecutionManager
* and, as a window-anchoring facade over it, by the phases (IExecutionPhase): TExecutionPhase anchors content inside
* its own window, TCompositeExecutionPhase forwards it into its Main sub phase.
* The UWorldExecutionSubsystem phase-or-global resolvers return it,
* so call sites register the same way whether or not a world execution window is reachable.
*/
class IExecutionRegistrar
{
protected:
	// Never deleted through the interface: phases go through IExecutionPhase::Destroy, the manager belongs to its subsystem
	virtual ~IExecutionRegistrar() = default;

public:

	/**
	 * Creates and adds a sync node in the implementor's registration scope.
	 *
	 * Sync nodes have no callbacks, but can be signalable (must be signaled manually) and can be used as dependencies.
	 *
	 * @param Name The name of the node for debugging purposes
	 * @param Signalable Indicates this node (and nodes exclusively gated on this node) must be signaled manually
	 * @param Dependencies The set of dependent nodes associated with this node
	 *
	 * @return The connector that can be used to setup dependencies & unregister the update
	 */
	[[nodiscard]] virtual FUpdateConnector RegisterSyncNode(FName Name, bool Signalable, const FUpdateDependencies& Dependencies = FUpdateDependencies()) = 0;

	/**
	 * Creates and adds a function node in the implementor's registration scope.
	 *
	 * Function nodes are invoked depending on their dependencies and their interval.
	 *
	 * @param Name The node name for debugging purposes; when none, the implementor derives one
	 * @param Function The function to call
	 * @param Dependencies The set of dependent nodes associated with this node
	 * @param Interval The interval at which the function will be called.
	 *
	 * @return The connector that can be used to setup dependencies & unregister the update
	 */
	[[nodiscard]] virtual FUpdateConnector RegisterFunction(FName Name, TExecuteFn Function, const FUpdateDependencies& Dependencies = FUpdateDependencies(), float Interval = 0.0f) = 0;

	/**
	 * RegisterFunction without a caller-supplied node name: the implementor derives one.
	 *
	 * @param Function The function to call
	 * @param Dependencies The set of dependent nodes associated with this node
	 * @param Interval The interval at which the function will be called.
	 *
	 * @return The connector that can be used to setup dependencies & unregister the update
	 */
	[[nodiscard]] FUpdateConnector RegisterFunction(TExecuteFn Function, const FUpdateDependencies& Dependencies = FUpdateDependencies(), float Interval = 0.0f)
	{
		return RegisterFunction(FName(), MoveTemp(Function), Dependencies, Interval);
	}

	/**
	 * Creates and adds an object delegate node in the implementor's registration scope.
	 *
	 * Object nodes are invoked depending on their dependencies and their interval, but have batching/multithreading behaviors
	 * that differentiate them from function nodes: all registrations which only differ by their object are merged into a single
	 * node managed as a single unit, whose invocation is batched and can go wide over several threads.
	 * Due to this merging behavior, Object updates can't be modified by RunAfter/RunBefore post registration.
	 *
	 * @param Object The object on which to invoke the function
	 * @param Function The delegate to invoke
	 * @param Dependencies The set of dependent nodes associated with this node
	 * @param Interval The interval at which the function will be called.
	 * @param MaxThreadWidth The maximum number of threads who can concurrently invoke this function on a list of objects.
	 *
	 * @return The connector that can be used to setup dependencies & unregister the update
	 */
	[[nodiscard]] virtual FUpdateConnector RegisterObjectFunction(UObject* Object, TUObjectExecuteFn Function, const FUpdateDependencies& Dependencies = FUpdateDependencies(), float Interval = 0.0f, uint8 MaxThreadWidth = 1) = 0;

	/**
	 * Typed version of RegisterObjectFunction: registers a member function on a UObject-derived class.
	 *
	 * @param Object The object on which to invoke the function
	 * @param Function The member function to invoke, of signature void(float DeltaTime)
	 * @param Dependencies The set of dependent nodes associated with this node
	 * @param Interval The interval at which the function will be called.
	 * @param MaxThreadWidth The maximum number of threads who can concurrently invoke this function on a list of objects.
	 *
	 * @return The connector that can be used to setup dependencies & unregister the update
	 */
	template <UE::CDerivedFrom<UObject> UserClass>
	[[nodiscard]] FUpdateConnector RegisterObject(UserClass* Object,
		typename TMemFunPtrType<false, UserClass, void(float)>::Type Function,
		const FUpdateDependencies& Dependencies, float Interval = 0.0f, uint8 MaxThreadWidth = 1)
	{
		return RegisterObjectFunction(Object, (TUObjectExecuteFn)Function, Dependencies, Interval, MaxThreadWidth);
	}

	/**
	 * Creates and adds a graph link node in the implementor's registration scope.
	 *
	 * When execution reaches the link, the stand alone graph behind the given continuation runs inline
	 * before the current graph proceeds.
	 * The caller owns the link and unregisters it before the linked continuation
	 * and before the nodes it is anchored to (see FExecutionManager::RunLinkedGraph).
	 *
	 * @param Name The name of the node for debugging purposes
	 * @param LinkedContinuation The stand alone continuation to run when the link is reached, a stand alone phase's Begin
	 * @param Dependencies The set of dependent nodes placing the link
	 *
	 * @return The link connector, to unregister the link
	 */
	[[nodiscard]] virtual FUpdateConnector RegisterGraphLink(FName Name, const FUpdateConnector& LinkedContinuation, const FUpdateDependencies& Dependencies = FUpdateDependencies()) = 0;

	/**
	 * Unregisters an update, whichever registrar registered it: it will not be called anymore and its dependents are disconnected from it.
	 * Nodes belong to the manager, so the default forwards there; a registrar that is gone does not take its content with it.
	 *
	 * @param Connector The connector that was returned from a registration.
	 */
	UE_API virtual void Unregister(FUpdateConnector& Connector);
};

class FExecutionManager final : public IExecutionRegistrar
{
public:

	// Registration & Unregistration

	//~ Begin IExecutionRegistrar Interface
	[[nodiscard]] UE_API FUpdateConnector RegisterSyncNode(FName Name, bool Signalable, const FUpdateDependencies& Dependencies/*, float Interval = 0.0f*/) override;
	using IExecutionRegistrar::RegisterFunction;
	[[nodiscard]] UE_API FUpdateConnector RegisterFunction(FName name, TExecuteFn Function, const FUpdateDependencies& Dependencies, float Interval = 0.0f) override;
	// @todo-ec Object node merging is still tentative: a handle-based connector could support merging/unmerging at the node level, at a memory cost
	[[nodiscard]] UE_API FUpdateConnector RegisterObjectFunction(UObject* Object, TUObjectExecuteFn Function, const FUpdateDependencies& Dependencies, float Interval = 0.0f, uint8 MaxThreadWidth = 1) override;
	// Placed by its dependencies alone
	[[nodiscard]] UE_API FUpdateConnector RegisterGraphLink(FName Name, const FUpdateConnector& LinkedContinuation, const FUpdateDependencies& Dependencies) override;
	UE_API void Unregister(FUpdateConnector& Connector) override;
	//~ End IExecutionRegistrar Interface

	//@todo-ec :  implement if we feel having the ability to hook tick functions directly is a useful thing
	//FUpdateConnector RegisterTickFunction(FTickFunction Tick, const FUpdateDependencies& Dependencies, float Interval = 0.0f);

	/**
	 * Creates and adds a continuation node.
	 *
	 * @todo-ec: Internal to the integration of the update manager in UE to allow external stop/start points.
	 *
	 * @param Name The name of the node for debugging purposes
	 * @param Dependencies The set of dependent nodes associated with this node
	 * @param bStandAlone The generated graph under this node must start with it (validated after graph generation), allowing Continue() to enter the graph at any time in the frame
	 */
	[[nodiscard]] UE_API FUpdateConnector RegisterContinuation(FName Name, const FUpdateDependencies& Dependencies, bool bStandAlone = false);


	// Order modifications & signals

	/**
	 * Modifies an update node so that it'll run after a specified node.
	 *
	 * @param Node The connector that'll be modified 
	 * @param RunAfter The connector that node will run after
	 */
	UE_API void RunAfter(FUpdateConnector& Node, FUpdateConnector& RunAfter);

	/**
	 * Modifies an update node so that it'll run before a specified node.
	 *
	 * @param Node The connector that'll be modified
	 * @param RunBefore The connector that node will run before
	 */
	UE_API void RunBefore(FUpdateConnector& Node, FUpdateConnector& RunBefore);

	/**
	 * Indicates that a manually scheduled/signaled update node is to be updated in the next execution. 
	 *
	 * @param Connector The node that is to be signaled. 	 
	 */
	UE_API void Signal(FUpdateConnector& Connector);

	/**
	 * Whether a poller that last processed the node's signals at LastSignalSerial needs to
	 * update again. True in two cases:
	 * - A signalable update: a signal event newer than LastSignalSerial reached the node -
	 *   directly, through propagation, or still pending upstream of an unplaced node.
	 * - A dependency the node was signaled by unregistered: no serial moves for that, the node
	 *   free-runs at the next Execute, and serial comparison alone can no longer dedupe - the
	 *   poller must refresh (typically re-registering or dropping its connector along the way).
	 *   The unregistration is observed from the pending-removal flush at the next Execute.
	 * A registration still pending (registered during Execute, dependencies wired at the next drain)
	 * has no gating to lose and is judged by its serial alone.
	 * False for a disconnected connector: nothing can signal it.
	 *
	 * @param Connector The node whose pending update state is queried.
	 * @param LastSignalSerial The serial the poller captured when it last processed the node.
	 *        Defaults to 0 - never processed: any signal ever delivered to the node counts as
	 *        a pending update.
	 * @param OutSignalSerial Optional receiver for the serial the query read, so a caller acting
	 *        on the answer does not walk again.
	 */
	UE_API bool NeedsUpdate(const FUpdateConnector& Connector, uint64 LastSignalSerial = 0, uint64* OutSignalSerial = nullptr) const;

	/**
	 * Whether the node still waits for an Execute to place it in its graph: registered between two Executes or
	 * from a running node and not drained yet, or staged in a subgraph that is not materialized. Until then
	 * neither Run nor Continue reaches it, so a caller that must act on the node this frame has to do so itself.
	 * False for a disconnected connector, for a stale copy of a released one, and for a node pending removal.
	 *
	 * @param Connector The node whose placement state is queried.
	 */
	UE_API bool IsAwaitingPlacement(const FUpdateConnector& Connector) const;

	/**
	 * Returns the serial of the last signal event delivered to a node, 0 if it was never signaled
	 * (or the connector is disconnected). The serial moves on every Signal() reaching the node,
	 * directly or through propagation, including signals on an already-signaled node, and is
	 * never reset by execution - comparing it against the value read at the last processing
	 * detects only NEW signals (edge-triggered).
	 *
	 * A placed node reads its own stamp (delivery stamps placed nodes transitively). A node
	 * not yet placed (or staging) inherits a still-pending upstream serial through its
	 * ordering/signal sources, so a node polled before its first placement still observes a
	 * deferred upstream signal.
	 *
	 * @param Connector The node whose last signal serial is queried.
	 */
	UE_API uint64 GetSignalSerial(const FUpdateConnector& Connector) const;

	/**
	 * Triggers an execution run of the execution manager. If necessary the update node graphs will be
	 * rebuilt to allow for correct execution of the update nodes.
	 * 
	 * @param DT delta time of the current frame
	 * @return true if it successfully executed all nodes in the graphs and no suspension, if false will need to call Continue to finish execution
	 */
	UE_API bool Execute(float DT = 0.0f);

	/**
	 * Continue any suspended execution. Stand alone continuations (see RegisterContinuation) can also
	 * (re)enter their graph when it is not suspended, at any time in the frame.
	 * @param FromConnector Expected connector to resume execution
	 * @param DT delta time of the current frame
	 * @return true if it successfully executed all nodes in the graphs and no suspension, if false will need to call Continue again to finish execution
	 */
	UE_API bool Continue(const FUpdateConnector& FromConnector, float DT = 0.0f);

	/**
	 * Runs a stand alone graph inline from its continuation, and nothing else: unlike Continue, the frame's deferred
	 * signals are not delivered and no signaled graph is flushed, so a node registered this frame keeps its signal
	 * for the next Execute. This is what a graph link does when execution reaches it, made callable on demand.
	 * A graph that is not built yet or is suspended elsewhere is left alone; re-entering a graph that is already
	 * running, from one of its own nodes or through a cyclic link, is a programming error and asserts like Continue.
	 *
	 * @param StandAloneContinuation A stand alone phase's Begin (see RegisterContinuation)
	 * @param DT delta time of the current frame
	 */
	UE_API void RunStandAloneGraph(const FUpdateConnector& StandAloneContinuation, float DT = 0.0f);

	/**
	 * Determines if the execution graph can be continued from a specific connector. A stand alone
	 * continuation can be entered at any time in the frame once its graph is built, unless the graph
	 * is suspended elsewhere or is already running (e.g. Continue called from inside its own nodes).
	 *
	 * @param FromConnector Expected connector to resume execution
	 * @return true if the graph can be successfully continued from this connector, false otherwise
	 */
	UE_API bool CanBeContinued(const FUpdateConnector& FromConnector);

	/**
	 * Determines if continuing the execution graph from a specific connector would have executed
	 * any updates or just ran to the end of the graph/continuation. 
	 * 
	 * @param FromConnector Expected connector to resume execution
	 * @return true if continuation wouldn't have executed anything, false otherwise
	 */
	UE_API bool ContinuationIsEmpty(const FUpdateConnector& FromConnector);

	/**
	 * Declares, for the graph dump only, that Node is drawn after PrecedingNode: DumpGraphs writes a dashed edge between
	 * them that ranks Node below PrecedingNode, across graphs. No effect on execution. The declaration lapses when
	 * either node is unregistered.
	 *
	 * @param Node The node drawn below
	 * @param PrecedingNode The node drawn above
	 */
	UE_API void DeclareDrawnAfter(const FUpdateConnector& Node, const FUpdateConnector& PrecedingNode);

	/**
	 * Declares, for the graph dump only, the window Name running from Begin to End: DumpGraphs boxes the nodes ordered
	 * after Begin and before End under that name, nesting windows by containment. No effect on execution. The declaration
	 * lapses when either node is unregistered.
	 *
	 * @param Name The window name, the box label; a sub phase named after its composite is labeled by what its name adds
	 * @param Begin The window's first node
	 * @param End The window's last node
	 */
	UE_API void DeclareWindow(FName Name, const FUpdateConnector& Begin, const FUpdateConnector& End);

	/**
	 * Declares, for the graph dump only, one box named Name holding the graphs of Nodes, together with the graphs their
	 * links run and the graphs signaling into or out of them; the labels inside drop the name as a suffix. Each declaration
	 * is its own box, so two worlds of one name are two boxes. No effect on execution. The declaration lapses when any of
	 * the nodes is unregistered.
	 *
	 * @param Name The box name, e.g. the world name
	 * @param Detail Shown after the name in parentheses when not empty, e.g. the world kind
	 * @param Nodes One node of each graph the box starts from, e.g. a world's chain head and its EndFrame
	 */
	UE_API void DeclareGroup(FName Name, const FString& Detail, TConstArrayView<FUpdateConnectorWeak> Nodes);

	/** Returns total memory used for tracking purposes */
	UE_API SIZE_T GetAllocatedSize() const;

	UE_API FExecutionManager();
	UE_API ~FExecutionManager();

	static FExecutionManager& Get()
	{
		// This will crash if there is no active execution manager, so return the cached one
		return *UExecutionSubsystem::ActiveManager;
	}

	static FExecutionManager* TryGet()
	{
		UExecutionSubsystem* ExecutionSystem = UExecutionSubsystem::Get();
		return IsValid(ExecutionSystem) ? ExecutionSystem->TryGetManager() : nullptr;
	}

private:

	UE_API void LogNode(FUpdateNodeBase* Node, bool bLogDependencies = false, const TCHAR* Desc = nullptr, ELogVerbosity::Type Verbosity = ELogVerbosity::Log);
	UE_API void ConditionalValidate();
	void MarkSubGraphDirty(FExecutionSubGraph& Graph);
	UE_API void ValidateGraph();
	UE_API void ValidateGraphStructures();
	
	template<typename T>
	void ForAllNodes(T&& Functor);
	
	friend struct FUObjectUpdateNode;
	friend class FExecutionCaptureRecorder;
	friend class FExecutionCapturePlayer;
	UE_API void ObjectUpdateNodeModified(FUObjectUpdateNode& Node);
	UE_API void ResolveDependencies(const FUpdateDependencies& Dependencies, FResolvedUpdateDependencies& Resolved, FUpdateNodeBase& ForNode, bool bAllowExternalChanges = true);
	UE_API void ReOrderNodesAndBreakCycles();
	UE_API void AssignSubGraphs();
	UE_API void AssignTopologicalIndices(FExecutionSubGraph& Graph);
	UE_API void TryIncrementalInsert(FUpdateNodeBase& Node);
	UE_API void FinishRegisterNode(FUpdateNodeBase& Node, const FUpdateDependencies& Dependencies);
	UE_API void QueueDeferredInsert(FUpdateNodeBase& Node);
	UE_API void FlushPendingRemovals();
	UE_API void FlushPendingRemovalsIncremental();
	UE_API void ReleaseNodeResources(FUpdateNodeBase* Node);
	UE_API void DumpGraphs();
	UE_API void DumpState();
	bool IsConnectedToDefaultRootNode(const FUpdateConnector& Connector) const;
	void PropagateSignalability(FExecutionSubGraph& Graph);
	void PropagateSignalabilityFromInsert(FExecutionSubGraph& Graph, FUpdateNodeBase& Node);
	bool RecomputeNodeSignalability(FExecutionSubGraph& Graph, FUpdateNodeBase& GraphNode);
	void PropagateSignalabilityWorklist(FExecutionSubGraph& Graph, TArray<FUpdateNodeBase*, TInlineAllocator<8>>& Worklist);
	void UpdateGraphSignalability(FExecutionSubGraph& Graph, const TArray<FUpdateNodeBase*>* HeadNodes = nullptr);
	void ApplyGraphSignalability(FExecutionSubGraph& Graph);
	void RemoveDeferredSignalAt(int32 Index);
	void MaterializeStagingSubGraph(FExecutionSubGraph& Graph, FUpdateNodeBase* NodeBeingInserted = nullptr);
	UE_API void ExecutePendingOperations();
	// Sole writer of FExecutionSubGraph::SuspendedNode; keeps NumSuspendedGraphs in step.
	void SetSuspendedNode(FExecutionSubGraph& Graph, FUpdateNodeBase* Node);
	// Sole paths for mutating SubGraphs / SignaledGraphs / NonSignalableGraphs / UnassignedNodes while keeping back-indices in step.
	FExecutionSubGraph* AddSubGraph(TUniquePtr<FExecutionSubGraph> NewGraph);
	void DestroySubGraph(FExecutionSubGraph* Graph);
	void AddToSignaledGraphs(FExecutionSubGraph& Graph);
	void RemoveFromSignaledGraphs(FExecutionSubGraph& Graph);
	void AddToNonSignalableGraphs(FExecutionSubGraph& Graph);
	void RemoveFromNonSignalableGraphs(FExecutionSubGraph& Graph);
	void AddUnassignedNode(FUpdateNodeBase& Node);
	void RemoveUnassignedNode(FUpdateNodeBase& Node);
#if DO_CHECK
	void ValidateSuspendedGraphCount() const;
#endif
	UE_API bool RunGraph(FExecutionSubGraph& Graph, FUpdateNodeBase* FromNode, float DT);
	UE_API void RunLinkedGraph(FGraphLinkNode& LinkNode, float DT);
	UE_API void RunStandAloneGraphInternal(FUpdateNodeBase& ContinuationNode, const TCHAR* CallerName, float DT);
	UE_API void Signal(TNotNull<FUpdateNodeBase*> UpdateNode);
	void PropagateSignal(TNotNull<FUpdateNodeBase*> UpdateNode, uint64 EventSerial);
	uint64 GetSignalSerial(const FUpdateConnector& Connector, TSet<FUpdateNodeBase*>& VisitedNodes) const;


	// SubGraphs owns the heap-allocated FExecutionSubGraph instances; SignaledGraphs and
	// NonSignalableGraphs are non-owning aliases (the same graph appears in both).
	TArray<TUniquePtr<FExecutionSubGraph>> SubGraphs;
	TArray<FExecutionSubGraph*> SignaledGraphs;
	TArray<FExecutionSubGraph*> NonSignalableGraphs;

	// Live nodes left unassigned (SubGraph == nullptr) by TryIncrementalInsert fallbacks, seeded
	// into AssignSubGraphs alongside dirty subgraph nodes to avoid scanning all pools.
	TArray<FUpdateNodeBase*> UnassignedNodes;

	// Exact count of subgraphs holding a suspension, so Unregister need not walk SubGraphs. Kept
	// exact by SetSuspendedNode plus DestroySubGraph; an over-count would make Unregister defer
	// every unregistration forever, so ValidateSuspendedGraphCount checks it per frame.
	int32 NumSuspendedGraphs = 0;

	// pending signals
	TArray<FUpdateConnectorWeak> SignaledConnectors;

	// Dump-only declarations (see DeclareDrawnAfter, DeclareWindow and DeclareGroup); entries whose node is gone are dropped at declare and dump time
	struct FDrawnAfterEdge
	{
		FUpdateConnectorWeak Node;
		FUpdateConnectorWeak PrecedingNode;
	};
	struct FDeclaredWindow
	{
		FName Name;
		FUpdateConnectorWeak Begin;
		FUpdateConnectorWeak End;
	};
	struct FDeclaredGroup
	{
		FName Name;
		FString Detail;
		TArray<FUpdateConnectorWeak> Nodes;
	};
	TArray<FDrawnAfterEdge> DrawnAfterEdges;
	TArray<FDeclaredWindow> DeclaredWindows;
	TArray<FDeclaredGroup> DeclaredGroups;
	void DropLapsedDumpDeclarations();

	// Monotonic count of Signal() events; each event stamps every node it reaches (see
	// FUpdateNodeBase::SignalSerial). Pre-incremented per event: stamps start at 1, so a node's
	// 0 always reads as "never signaled".
	uint64 SignalEventCounter = 0;

#if CSV_PROFILER_STATS
	// Per-frame run accounting, emitted as SceneGraphExecution/* CSV stats at the end of each Execute and Continue.
	struct FRunCounters
	{
		int32 NodeRuns = 0;
		int32 UnconditionalNodeRuns = 0;
		int32 SignalCalls = 0;
	};
	FRunCounters RunCounters;
	void EmitRunCounters();
#endif

	bool bIsExecuting;
	TArray<TFunction<void()>> PendingOperations;
	TArray<FUpdateNodeBase*> PendingRemovals;	// neighbour back-references stripped; own dependency sets retained until FlushPendingRemovals compaction

	// Counted as ops are queued; reset when the queue drains. NumPendingInsertOps drives the
	// bulk-drain heuristic, scaled against NumLiveNodes.
	int32 NumPendingInsertOps = 0;
	int32 NumPendingUnregisterOps = 0;
	int32 NumLiveNodes = 0;
	// True while draining a batch judged too large for per-op incremental inserts: everything was
	// dirtied up front and TryIncrementalInsert short-circuits, leaving placement to the single
	// ReOrderNodesAndBreakCycles that follows the drain.
	bool bBulkDrainActive = false;

	TMap<uint64, FUObjectUpdateNode*> ObjectUpdateNodes;
	bool bNeedReorder;

	// Set whenever a staging subgraph is created; lets the per-frame reorder skip walking SubGraphs when none can exist.
	bool bMayHaveStagingSubGraphs = false;
	bool bAllowContinuationReorders;
	// True while Execute/Continue iterate SignaledGraphs (their step 3): a nested Continue would
	// mutate the list under the live iterator, so Continue refuses re-entry during the flush
	bool bFlushingSignaledGraphs = false;
	bool bIncrementalInsert = true;		// set from EntityFrameWork.Execution.IncrementalNodeInserts at construction; false forces legacy full rebuild
	bool bIncrementalRemove = true;		// set from EntityFrameWork.Execution.IncrementalNodeRemovals at construction; false forces full rebuild on every removal

#if UE_ENABLE_EXECUTIONMANAGER_CAPTURE
	FExecutionCaptureRecorder* CaptureRecorder = nullptr;
#endif
	
	FIndexPool IndexPool;
		
	TChunkedPool<FUObjectUpdateNode> UObjectUpdateNodes;	
	TChunkedPool<FUpdateNode> UpdateNodes;	
	TChunkedPool<FUpdateSyncNode> SyncNodes;	
	TChunkedPool<FContinuationNode> ContinuationNodes;
	TChunkedPool<FGraphLinkNode> GraphLinkNodes;

	FUpdateConnector	Root;

};

#undef UE_API
