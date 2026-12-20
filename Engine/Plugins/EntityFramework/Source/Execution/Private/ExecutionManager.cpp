// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ExecutionManager.h"
#include "ExecutionSubGraph.h"
#include "Misc/ScopeExit.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "Misc/HashBuilder.h"
#include "Containers/BitArray.h"
#include "Templates/Function.h"
#include "Templates/NonNullPointer.h"
#include "Algo/RemoveIf.h"
#include "HAL/FileManager.h"
#include "Misc/Iteration.h"

#if UE_ENABLE_EXECUTIONMANAGER_CAPTURE 
#include "ExecutionManagerCapture.h"
#endif

#if UE_ENABLE_EXECUTIONMANAGER_CAPTURE
#define UE_EXEC_CAPTURE(Expr) \
		if (CaptureRecorder) { CaptureRecorder->Expr; }
	
#define UE_EXEC_CAPTURE_SCOPED(OnEnter, OnExit) \
		if (CaptureRecorder) { CaptureRecorder->OnEnter; } \
		ON_SCOPE_EXIT { if (CaptureRecorder) { CaptureRecorder->OnExit; } };
#else
#define UE_EXEC_CAPTURE(Expr)
#define UE_EXEC_CAPTURE_SCOPED(OnEnter, OnExit)
#endif

#if !UE_EXECUTION_NODES_NAMES
const FString& FUpdateNodeBase::GetName() const
{
	static FString Empty;
	return Empty;
}
#endif

static int32 GDumpExecutionGraphs = 0;
static FAutoConsoleVariableRef CVarDumpExecutionGraphs(
	TEXT("EntityFrameWork.Execution.DumpGraphs"),
	GDumpExecutionGraphs,
	TEXT("Force a dump of the execution graph when it's updated."),
	ECVF_Default);

static int32 GDumpExecutionGraphsOnCycleDetection = 0;
static FAutoConsoleVariableRef CVarDumpExecutionGraphsOnCycleDetection(
	TEXT("EntityFrameWork.Execution.DumpGraphsOnCycleDetection"),
	GDumpExecutionGraphsOnCycleDetection,
	TEXT("Force a dump of the execution graph when a cycle is detected during it's update."),
	ECVF_Default);

static int32 GDumpExecutionGraphsEmbedLinkedGraphs = 1;
static FAutoConsoleVariableRef CVarDumpExecutionGraphsEmbedLinkedGraphs(
	TEXT("EntityFrameWork.Execution.DumpGraphs.EmbedLinkedGraphs"),
	GDumpExecutionGraphsEmbedLinkedGraphs,
	TEXT("Dump a stand alone graph nested at the graph link that runs it (1) or as its own top level graph (0)."),
	ECVF_Default);

static int32 GDumpExecutionState = 0;
static FAutoConsoleVariableRef CVarDumpExecutionState(
	TEXT("EntityFrameWork.Execution.DumpState"),
	GDumpExecutionState,
	TEXT("Dump ExecutionState.dot after each graph rebuild. Includes per-node topological index, bSignalable, bIsSignalable, and per-subgraph signalability classification."),
	ECVF_Default);

static int32 GValidateExecutionGraphsOnRegistration = 0;
static FAutoConsoleVariableRef CVarValidateExecutionGraphsOnRegistration(
	TEXT("EntityFrameWork.Execution.ValidateOnRegistration"),
	GValidateExecutionGraphsOnRegistration,
	TEXT("Force a validation of the execution graph when nodes are added/removed."),
	ECVF_Default);

static int32 GIncrementalNodeInserts = 1;
static FAutoConsoleVariableRef CVarGIncrementalNodeInserts(
	TEXT("EntityFrameWork.Execution.IncrementalNodeInserts"),
	GIncrementalNodeInserts,
	TEXT("Attempt to insert registered execution nodes incrementally in the graph, avoid rebuilding the graph for all Register/Unregister calls. Read once at manager creation; set via ini or command line."),
	ECVF_Default);

static int32 GIncrementalNodeRemovals = 1;
static FAutoConsoleVariableRef CVarIncrementalNodeRemovals(
	TEXT("EntityFrameWork.Execution.IncrementalNodeRemovals"),
	GIncrementalNodeRemovals,
	TEXT("Compact subgraphs incrementally on node removal instead of triggering a full rebuild each time. Read once at manager creation; set via ini or command line."),
	ECVF_Default);

static int32 GBulkInsertThreshold = 128;
static FAutoConsoleVariableRef CVarBulkInsertThreshold(
	TEXT("EntityFrameWork.Execution.BulkInsertThreshold"),
	GBulkInsertThreshold,
	TEXT("Pending-insert count above which an Execute drain abandons per-op incremental inserts and performs a single full rebuild instead (0 disables). The count must also exceed BulkInsertFraction of the live node count."),
	ECVF_Default);

static float GBulkInsertFraction = 0.05f;
static FAutoConsoleVariableRef CVarBulkInsertFraction(
	TEXT("EntityFrameWork.Execution.BulkInsertFraction"),
	GBulkInsertFraction,
	TEXT("Fraction of live nodes the pending-insert count must also exceed before the bulk-drain fallback triggers."),
	ECVF_Default);

static int32 GAllowDisconnectedSubGraphs = 1;
static FAutoConsoleVariableRef CVarAllowDisconnectedSubGraphs(
	TEXT("EntityFrameWork.Execution.AllowDisconnectedSubGraphs"),
	GAllowDisconnectedSubGraphs,
	TEXT("Keep a subgraph whole when node removal disconnects it internally (self-containment, not connectivity, is the correctness invariant; components re-partition naturally at the next rebuild). Set 0 to run a BFS split check on removal and dirty the subgraph for a full rebuild when it disconnects."),
	ECVF_Default);

static int32 GOptimizedGraphRun = 1;
static FAutoConsoleVariableRef CVarOptimizedGraphRun(
	TEXT("EntityFrameWork.Execution.OptimizedGraphRun"),
	GOptimizedGraphRun,
	TEXT("Graph runs. 0: every run walks every node of the run order. 1: runs visit only the signaled nodes and the nodes that run unsignaled, found through the graph's bitsets. 2: runs walk every node as in 0 while checking that every node that runs or suspends the run is one the walk of 1 would have visited; a failed check names the node (checkf, so where checks compile out 2 runs as 0)."),
	ECVF_Default);

static int32 GDeliverDeferredSignalsBeforeGraphs = 1;
static FAutoConsoleVariableRef CVarDeliverDeferredSignalsBeforeGraphs(
	TEXT("EntityFrameWork.Execution.DeliverDeferredSignalsBeforeGraphs"),
	GDeliverDeferredSignalsBeforeGraphs,
	TEXT("Execute delivers the signals deferred for nodes awaiting placement before any graph runs (1), or after the non signalable graphs ran (0, Execute's previous order, kept as a fallback)."),
	ECVF_Default);

#if DO_CHECK
static int32 GValidateDeferredSignalsInContinue = 0;
static FAutoConsoleVariableRef CVarValidateDeferredSignalsInContinue(
	TEXT("EntityFrameWork.Execution.ValidateDeferredSignalsInContinue"),
	GValidateDeferredSignalsInContinue,
	TEXT("Continue ensures that every deferred signal still targets a node awaiting placement (1), or skips the check (0). DO_CHECK builds only. Inactive while DeliverDeferredSignalsBeforeGraphs is 0."),
	ECVF_Default);
#endif // DO_CHECK




CSV_DEFINE_CATEGORY(SceneGraphExecution, true);

// Disable sharing of nodes until we move to an indirect system that allows this to happen without the returned FUpdateConnector needing to be changed
const bool GIsAllowObjectNodeSharing = false;

DEFINE_LOG_CATEGORY(LogExecutionManager);

//----------------------------------------------------------------------//
// FUpdateNodeBase
//----------------------------------------------------------------------//

FUpdateNodeBase::~FUpdateNodeBase()
{
}

void FUpdateNodeBase::ModifiedDependencies(FExecutionManager* Owner)
{
}

SIZE_T FUpdateNodeBase::GetAllocatedSize(void) const
{
	SIZE_T AllocatedSize = 0;
#if UE_EXECUTION_NODES_NAMES
	AllocatedSize = NodeName.GetAllocatedSize();
#endif
	return AllocatedSize + Dependencies.GetAllocatedSize();
}

// Adapter so ForAll/ForAllOutgoing accept both void-returning callbacks (visit every
// neighbour) and EIteration-returning ones (may Break out early).
template<typename T>
static EIteration InvokeCallback(T& Function, FUpdateNodeBase& Node)
{
	if constexpr (std::is_void_v<decltype(Function(Node))>)
	{
		Function(Node);
		return EIteration::Continue;
	}
	else
	{
		return Function(Node);
	}
}

template<typename T>
void FUpdateNodeBase::ForAllOutgoing(T&& Function)
{
	// Signal propagation edges (Signaling/SignaledBy) are intentionally not iterated: they are
	// not ordering edges and must not merge graphs.
	for (FUpdateNodeBase* Node : Dependencies.RunBefore)
	{
		if (InvokeCallback(Function, *Node) == EIteration::Break)
		{
			return;
		}
	}
}


template<typename T>
void FUpdateNodeBase::ForAll(T&& Function)
{
	// Signal propagation edges (Signaling/SignaledBy) are intentionally not iterated: they are
	// not ordering edges and must not merge graphs.
	for (FUpdateNodeBase* Node : Dependencies.RunBefore)
	{
		if (InvokeCallback(Function, *Node) == EIteration::Break)
		{
			return;
		}
	}

	for (FUpdateNodeBase* Node : Dependencies.RunAfter)
	{
		if (InvokeCallback(Function, *Node) == EIteration::Break)
		{
			return;
		}
	}
}

//----------------------------------------------------------------------//
// FUpdateNodeInterval
//----------------------------------------------------------------------//

void FNodeUpdateInterval::Set(float InInterval)
{
	Interval = InInterval;
	UpdateIntervalRemainder = 0.0f;
}

float FNodeUpdateInterval::UpdateInterval(float DeltaSeconds)
{
	if (Interval > 0)
	{
		SkippedUpdateTime += DeltaSeconds;

		UpdateIntervalRemainder -= DeltaSeconds;
		if (UpdateIntervalRemainder <= 0)
		{
			UpdateIntervalRemainder += Interval;
			float UpdateDeltaSeconds = SkippedUpdateTime;
			SkippedUpdateTime = 0;
			return UpdateDeltaSeconds;
		}

		return -1;
	}
	else
	{
		return DeltaSeconds;
	}
}

//----------------------------------------------------------------------//
// FUpdateSyncNode
//----------------------------------------------------------------------//

void FUpdateSyncNode::Run(float DeltaSeconds)
{
	// Nothing to do
}

void FUpdateSyncNode::DisableUpdate(const FUpdateConnector& Connector)
{
}


//----------------------------------------------------------------------//
// FUpdateNode
//----------------------------------------------------------------------//

void FUpdateNode::Run(float DeltaSeconds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FUpdateNode::Run);

	float IntervalDeltaSeconds = Interval.UpdateInterval(DeltaSeconds);
	if (IntervalDeltaSeconds >= 0 && !UpdateDisabled)
	{
		if (!Function)
		{
			UE_LOGF(LogExecutionManager, Error, "FUpdateNode.Function with name (%ls) is null.", *GetName());
			return;
		}
		Function(IntervalDeltaSeconds);
	}
}

void FUpdateNode::DisableUpdate(const FUpdateConnector& Connector)
{
	UpdateDisabled = true;
}

//----------------------------------------------------------------------//
// FUObjectUpdateNode
//----------------------------------------------------------------------//

void FUObjectUpdateNode::Run(float DeltaSeconds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FUObjectUpdateNode::Run);

	for (FUpdateObjectInfo& ObjectInfo : Objects)
	{
		if (UObject* Object = ObjectInfo.Object.Get())
		{
			TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(Object->GetClass()->GetFName());
			const float IntervalDeltaSeconds = ObjectInfo.Interval.UpdateInterval(DeltaSeconds);
			if (IntervalDeltaSeconds >= 0 && !ObjectInfo.UpdateDisabled )
			{
				(Object->*Function)(IntervalDeltaSeconds);
			}
		}
	}
}

void FUObjectUpdateNode::DisableUpdate(const FUpdateConnector& Connector)
{
	for(FUpdateObjectInfo& Info : Objects)
	{
		if (Info.Object.HasSameIndexAndSerialNumber(Connector.Object))
		{
			//@todo-ec: Consider storing index in connector
			Info.UpdateDisabled = true;
			break;
		}
	}
}

void FUObjectUpdateNode::UpdateHash()
{
	Hash = HashSeed;
	Hash = CityHash64WithSeed((char*)&Function, sizeof(Function), Hash);
	Hash = CityHash64WithSeed((char*)&MaxThreadWidth, sizeof(MaxThreadWidth), Hash);
	for (auto& Value : Dependencies.RunBefore)
	{
		Hash = CityHash64WithSeed((char*)&Value, sizeof(Value), Hash);
	}
	for (auto& Value : Dependencies.Signaling)
	{
		Hash = CityHash64WithSeed((char*)&Value, sizeof(Value), Hash);
	}
	for (auto& Value : Dependencies.SignaledBy)
	{
		Hash = CityHash64WithSeed((char*)&Value, sizeof(Value), Hash);
	}
	for (auto& Value : Dependencies.RunAfter)
	{
		Hash = CityHash64WithSeed((char*)&Value, sizeof(Value), Hash);
	}
}

void FUObjectUpdateNode::ModifiedDependencies(FExecutionManager* Owner)
{
	Owner->ObjectUpdateNodeModified(*this);
}

SIZE_T FUObjectUpdateNode::GetAllocatedSize(void) const
{
	return FUpdateNodeBase::GetAllocatedSize() + Objects.GetAllocatedSize();
}

//----------------------------------------------------------------------//
// FContinuationNode
//----------------------------------------------------------------------//

void FContinuationNode::Run(float DT)
{
	// @todo-ec: no implementation yet
}

void FContinuationNode::DisableUpdate(const FUpdateConnector& Connector)
{
}

//----------------------------------------------------------------------//
// FGraphLinkNode
//----------------------------------------------------------------------//

void FGraphLinkNode::Run(float DT)
{
	// The linked graph run is handled by the execution manager: RunGraph dispatches graph links
	// to RunLinkedGraph and must never fall through to Run
	checkNoEntry();
}

void FGraphLinkNode::DisableUpdate(const FUpdateConnector& Connector)
{
}

//----------------------------------------------------------------------//
// FExecutionManager
//----------------------------------------------------------------------//

FExecutionManager::FExecutionManager()
{
	bNeedReorder = false;
	bIsExecuting = false;
	bAllowContinuationReorders = false;
	bIncrementalInsert = !!GIncrementalNodeInserts;
	bIncrementalRemove = !!GIncrementalNodeRemovals;

	// Create the default root node to group all loose nodes in a graph and avoid management costs
	Root = RegisterSyncNode(FName("Root"), false, FUpdateDependencies{});
}

// Defaulted here (rather than in the header) because FExecutionSubGraph is forward-declared
// in the header and TUniquePtr<FExecutionSubGraph>'s destructor needs the complete type.
FExecutionManager::~FExecutionManager()
{
#if UE_ENABLE_EXECUTIONMANAGER_CAPTURE
	if (CaptureRecorder)
	{
		CaptureRecorder->DetachFromManager();
		CaptureRecorder = nullptr;
	}
#endif
	Unregister(Root);
}


// Registration & UnReregistration

// Shared tail of every node registration: wires dependencies and places the node, deferring
// each step as the current phase requires.
//
// Outside Execute, dependencies are wired immediately (dependency-level queries like GetSignalSerial
// must behave exactly as in non-incremental mode) but incremental mode defers placement to the
// next Execute's pending-operation drain: subgraph shape must only change when no execution is
// in flight, never between a suspend and its Continue(). Placing inline into an already-signaled
// subgraph would let the new node run in the same frame it was registered, whereas
// non-incremental nodes only become runnable at the next Execute's rebuild, an observable
// timing divergence.
//
// During Execute, both steps are queued; the dependency snapshot is copied into the op.
void FExecutionManager::FinishRegisterNode(FUpdateNodeBase& Node, const FUpdateDependencies& Dependencies)
{
	if (bIsExecuting || bIncrementalInsert)
	{
		++NumPendingInsertOps;
	}

	if (bIsExecuting)
	{
		Node.bPendingFinishRegister = true;
		PendingOperations.Add([this, InDependencies = Dependencies, &Node]() mutable
			{
				Node.bPendingFinishRegister = false;
				// Unregistered while the registration was still pending: the queued Unregister op
				// right behind this one releases the slot, so skip the wiring and placement.
				if (Node.bPendingRemove)
				{
					return;
				}
				ResolveDependencies(InDependencies, Node.Dependencies, Node);
				TryIncrementalInsert(Node);
			});
		return;
	}

	ResolveDependencies(Dependencies, Node.Dependencies, Node);

	if (bIncrementalInsert)
	{
		QueueDeferredInsert(Node);
	}
	else
	{
		TryIncrementalInsert(Node);
	}
}

// Queue placement for the next Execute's drain. Split out so RegisterObjectFunction can use it
// directly for a freshly created node whose dependencies are already wired.
void FExecutionManager::QueueDeferredInsert(FUpdateNodeBase& Node)
{
	Node.bPendingFinishRegister = true;
	PendingOperations.Add([this, &Node]()
		{
			Node.bPendingFinishRegister = false;
			// Unregistered while the placement was still pending: the queued Unregister op
			// right behind this one releases the slot, so skip the placement.
			if (!Node.bPendingRemove)
			{
				TryIncrementalInsert(Node);
			}
		});
}

FUpdateConnector FExecutionManager::RegisterSyncNode(FName Name, bool bSignalable, const FUpdateDependencies& Dependencies)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::RegisterSyncNode);

	FUpdateSyncNode& SyncNode = SyncNodes.Allocate();
	check(SyncNode.AllocIndex != INDEX_NONE);
	SyncNode.Type = FUpdateNodeBase::Sync;
	SyncNode.Name = Name;
	SyncNode.Index = IndexPool.AcquireIndex();
	SyncNode.bSignalable = bSignalable;
	++NumLiveNodes;
	//SyncNode.Interval.Set(Interval);

#if UE_EXECUTION_NODES_NAMES
	SyncNode.NodeName = Name.ToString();
#endif

	FinishRegisterNode(SyncNode, Dependencies);

	ConditionalValidate();

	FUpdateConnector Result(SyncNode);
	UE_EXEC_CAPTURE(OnRegisterSyncNode(Name, bSignalable, Dependencies, Result));
	return Result;
}

FUpdateConnector FExecutionManager::RegisterFunction(FName Name, TExecuteFn Function, const FUpdateDependencies& Dependencies, float Interval /*= 0.0f*/)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::RegisterFunction);

	// Make sure the function is valid, avoid discovery of an unbound TFunction later on
	check(Function);

	FUpdateNode& UpdateNode = UpdateNodes.Allocate();
	check(UpdateNode.AllocIndex != INDEX_NONE);
	UpdateNode.Type = FUpdateNodeBase::Function;
	UpdateNode.Interval.Set(Interval);
	UpdateNode.Function = Function;
	UpdateNode.Index = IndexPool.AcquireIndex();
	++NumLiveNodes;

#if UE_EXECUTION_NODES_NAMES
	UpdateNode.NodeName = Name.ToString();
#endif

	FinishRegisterNode(UpdateNode, Dependencies);

	ConditionalValidate();

	FUpdateConnector Result(UpdateNode);
	UE_EXEC_CAPTURE(OnRegisterFunction(Name, Dependencies, Interval, Result));
	return Result;
}

FUpdateConnector FExecutionManager::RegisterObjectFunction(UObject* Object, TUObjectExecuteFn Function, const FUpdateDependencies& Dependencies, float Interval /*= 0.0f*/, uint8 MaxThreadWidth /*= 1*/)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::RegisterObjectFunction);

	// This is simply not possible at the moment since the FUpdateConnector returned should be the right one
	// with dynamic discovery of similar instances sharing the same function/dependencies we just can't
	check (!bIsExecuting || !GIsAllowObjectNodeSharing);

	FUObjectUpdateNode& ObjectUpdateNode = UObjectUpdateNodes.Allocate();
	check(ObjectUpdateNode.AllocIndex != INDEX_NONE);
	ObjectUpdateNode.Type = FUpdateNodeBase::Object;
	ObjectUpdateNode.MaxThreadWidth = MaxThreadWidth;
	ObjectUpdateNode.Function = Function;

	// In this mode we'll never not use this node no need to defer acquiring the index
	if (!GIsAllowObjectNodeSharing)
	{
		ObjectUpdateNode.Index = IndexPool.AcquireIndex();
		ObjectUpdateNode.HashSeed = (int64)((uintptr_t)&ObjectUpdateNode);
	}
	++NumLiveNodes;
	if (bIsExecuting || bIncrementalInsert)
	{
		++NumPendingInsertOps;
	}

	auto FinishRegistration = [this, InDependencies = Dependencies, &ObjectUpdateNode, Function](bool bInsert) -> FUObjectUpdateNode*
	{
		ResolveDependencies(InDependencies, ObjectUpdateNode.Dependencies, ObjectUpdateNode, false);
		ObjectUpdateNode.UpdateHash();

		if (GIsAllowObjectNodeSharing)
		{
			if (FUObjectUpdateNode** ExistingNode = ObjectUpdateNodes.Find(ObjectUpdateNode.Hash))
			{
				checkf((*ExistingNode)->Function == Function, TEXT("Detected a hash collision!"));
				// update existing node to add object
				// so we release this node
				check(ObjectUpdateNode.Index == INDEX_NONE);
				UObjectUpdateNodes.Release(ObjectUpdateNode);
				return *ExistingNode;
			}
		}
		else
		{
			// keep new node
			if (ObjectUpdateNode.Index == INDEX_NONE)
			{
				ObjectUpdateNode.Index = IndexPool.AcquireIndex();
			}

			verify(ObjectUpdateNodes.Add(ObjectUpdateNode.Hash, &ObjectUpdateNode) == &ObjectUpdateNode);
			ResolveDependencies(InDependencies, ObjectUpdateNode.Dependencies, ObjectUpdateNode, true);
			if (bInsert)
			{
				TryIncrementalInsert(ObjectUpdateNode);
			}
			return &ObjectUpdateNode;
		}
	};

	FUObjectUpdateNode* Node = nullptr;


	if (bIsExecuting)
	{
		check(!bAllowContinuationReorders);


		// defer resolve until later
		ObjectUpdateNode.bPendingFinishRegister = true;
		PendingOperations.Add([FinishRegistration, &ObjectUpdateNode]()  mutable
		{
			ObjectUpdateNode.bPendingFinishRegister = false;
			if (ObjectUpdateNode.bPendingRemove)
			{
				return;
			}
			FinishRegistration(true);
		});

		Node = &ObjectUpdateNode;
	}
	else
	{
		// Incremental mode wires dependencies at registration but defers placement; see RegisterSyncNode.
		if (bIncrementalInsert)
		{
			Node = FinishRegistration(false);
			// Only the freshly registered node needs a deferred insert; a shared pre-existing node
			// is already placed.
			if (Node == &ObjectUpdateNode)
			{
				QueueDeferredInsert(ObjectUpdateNode);
			}
		}
		else
		{
			Node = FinishRegistration(true);
		}
	}
	check(Node);

	FUpdateObjectInfo ObjInfo;
	ObjInfo.Object = Object;
	ObjInfo.Interval.Set(Interval);
	Node->Objects.Add(ObjInfo);

	ConditionalValidate();

	FUpdateConnector Result(*Node, Object);
	UE_EXEC_CAPTURE(OnRegisterObjectFunction(FName(), Dependencies, Interval, MaxThreadWidth, Result));
	return Result;
}

FUpdateConnector FExecutionManager::RegisterContinuation(FName Name, const FUpdateDependencies& Dependencies, bool bStandAlone /*= false*/)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::RegisterContinuation);

	FContinuationNode& ContinuationNode = ContinuationNodes.Allocate();
	check(ContinuationNode.AllocIndex != INDEX_NONE);
	ContinuationNode.Type = FUpdateNodeBase::Continuation;
	ContinuationNode.Name = Name;
	ContinuationNode.bStandAlone = bStandAlone;
	ContinuationNode.Index = IndexPool.AcquireIndex();
	++NumLiveNodes;

#if UE_EXECUTION_NODES_NAMES
	ContinuationNode.NodeName = Name.ToString();
#endif

	FinishRegisterNode(ContinuationNode, Dependencies);

	ConditionalValidate();

	FUpdateConnector Result(ContinuationNode);
	UE_EXEC_CAPTURE(OnRegisterContinuation(Name, bStandAlone, Dependencies, Result));
	return Result;
}

FUpdateConnector FExecutionManager::RegisterGraphLink(FName Name, const FUpdateConnector& LinkedContinuation, const FUpdateDependencies& Dependencies)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::RegisterGraphLink);

	FUpdateNodeBase* LinkedNode = LinkedContinuation.UpdateNode;
	checkf(LinkedContinuation.IsActive() && LinkedNode->IsValid(), TEXT("Expecting a live registered connector to link to"));
	checkf(LinkedNode->Type == FUpdateNodeBase::Continuation && ((FContinuationNode*)LinkedNode)->bStandAlone, TEXT("Graph links can only target stand alone continuations"));

	FGraphLinkNode& LinkNode = GraphLinkNodes.Allocate();
	check(LinkNode.AllocIndex != INDEX_NONE);
	LinkNode.Type = FUpdateNodeBase::GraphLink;
	LinkNode.Name = Name;
	LinkNode.LinkedContinuation = LinkedContinuation;
	LinkNode.Index = IndexPool.AcquireIndex();
	++NumLiveNodes;

#if UE_EXECUTION_NODES_NAMES
	LinkNode.NodeName = Name.ToString();
#endif

	FinishRegisterNode(LinkNode, Dependencies);

	ConditionalValidate();

	FUpdateConnector Result(LinkNode);
	UE_EXEC_CAPTURE(OnRegisterGraphLink(Name, LinkedContinuation, Dependencies, Result));
	return Result;
}

void FExecutionManager::ResolveDependencies(const FUpdateDependencies& Dependencies, FResolvedUpdateDependencies& Resolved, FUpdateNodeBase& ForNode, bool bAllowExternalChanges)
{
	checkf(ForNode.IsValid(), TEXT("Expecting a valid connector"));

	TArray<FUpdateNodeBase*>	ModifiedNodes;

	auto ClearRootNodeConnection = [this, &ModifiedNodes](const FUpdateConnector& ForNode)
	{
		// detect/clear default connections to root node
		if (IsConnectedToDefaultRootNode(ForNode))
		{
			// Only dirty when the node is already in a non-staging subgraph (i.e. it survived a
			// prior Execute and was incrementally inserted). Removing the Root auto-edge severs
			// it from the rest of that clean subgraph, so dirty it to force repartitioning.
			// Also dirty all staging subgraphs: they may carry RunAfter edges into the dirtied
			// non-staging subgraph; leaving them clean would create a cross-graph edge from a
			// clean node into a nil-SubGraph node, violating AssignSubGraphs's self-containment
			// assumption.
			//
			// Skip the dirty when the node is in a staging subgraph: Strategy C/D will place
			// this node and its new caller together during the same registration pass. Dirtying
			// a staging subgraph here would cause Strategy E to fire and leave the caller with
			// SubGraph==nullptr, while Strategy D later materialises the staging subgraph and
			// clears bNeedReorder, producing a clean subgraph with an unplaced neighbour.
			if (ForNode.UpdateNode->SubGraph && !ForNode.UpdateNode->SubGraph->bStaging)
			{
				MarkSubGraphDirty(*ForNode.UpdateNode->SubGraph);
				for (TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
				{
					if (OwnedGraph->bStaging)
					{
						MarkSubGraphDirty(*OwnedGraph);
					}
				}
			}

			// clear dependency to root node
			ForNode.UpdateNode->Dependencies.RunAfter.Empty();

			Root.UpdateNode->Dependencies.RunBefore.Remove(ForNode.UpdateNode);

			ModifiedNodes.Add(Root.UpdateNode);
		}
	};

	const bool bStandAloneContinuation = ForNode.Type == FUpdateNodeBase::Continuation && ((FContinuationNode&)ForNode).bStandAlone;

	// Adding nodes without dependencies automatically connects them to the root node to avoid creating a ton of single node groups (will be undone if other nodes are connected to the node)
	// Root itself must not take the auto-edge: its own resolve is deferred in incremental mode, and
	// by the time it runs the Root connector is already assigned; a self-loop would leave the root
	// subgraph headless and permanently dormant (zero heads classifies as signalable, never signaled).
	// Signalable nodes must not take it either: under Root's non-signalable head the graph never
	// classifies signalable, so their signals would never take effect. They stay heads
	// of their own signalable graph until a dependent connects to them.
	// Stand alone continuations must not take it either: they are graph re-entry points that must
	// stay the first node of their graph, and the auto-edge puts Root ahead of them.
	if (Dependencies.IsEmpty() && !ForNode.bSignalable && !bStandAloneContinuation && Root.IsConnected() && Root.UpdateNode != &ForNode)
	{
		Resolved.RunAfter.Add(Root.UpdateNode);
		if (bAllowExternalChanges)
		{
			Root.UpdateNode->Dependencies.RunBefore.Add(&ForNode);
			ModifiedNodes.Add(Root.UpdateNode);
		}		
	}
	
	// Continuations run through Continue() and graph links, not the signal gate: a signal-gated
	// continuation flips its graph's classification to signalable, which CanBeContinued refuses,
	// wedging the phase.
	checkf(ForNode.Type != FUpdateNodeBase::Continuation || Dependencies.SignaledBy.IsEmpty(),
		TEXT("Continuation '%s' cannot be signal-gated (SignaledBy)"), *ForNode.GetName());

	for (const FUpdateConnector& Connector : Dependencies.SignaledBy)
	{
		checkf(Connector.UpdateNode, TEXT("Expecting a registered connector"));

		// Deferred resolves can run after a dep was unregistered in the same frame; its pool slot
		// is released right after the pending-operation drain, so linking would leave dangling edges.
		// Checked before IsValid(), which reports pending-remove nodes as invalid.
		if (Connector.UpdateNode->bPendingRemove)
		{
			continue;
		}

		checkf(Connector.UpdateNode->IsValid(), TEXT("Expecting a valid connector"));
		checkf(Connector.UpdateNode->IsInherentlySignalable(), TEXT("Expecting a signalable node as a signal source"));

		// Signal propagation dependency: the connector is a signal source of ForNode. This adds no
		// ordering edge, so the linked nodes can live in separate graphs and the signal propagates
		// across them.
		Resolved.SignaledBy.Add(Connector.UpdateNode);

		if (bAllowExternalChanges)
		{
			bool bWasAlreadyInSet;
			Connector.UpdateNode->Dependencies.Signaling.Add(&ForNode, &bWasAlreadyInSet);

			if (!bWasAlreadyInSet)
			{
				check(Connector.UpdateNode->IsValid());
				ModifiedNodes.Add(Connector.UpdateNode);
			}
		}
	}

	for (const FUpdateConnector& Connector : Dependencies.Signaling)
	{
		checkf(Connector.UpdateNode, TEXT("Expecting a registered connector"));

		if (Connector.UpdateNode->bPendingRemove)
		{
			continue;
		}

		checkf(Connector.UpdateNode->IsValid(), TEXT("Expecting a valid connector"));

		// Continuations are not signal targets; see the SignaledBy rule above.
		checkf(Connector.UpdateNode->Type != FUpdateNodeBase::Continuation,
			TEXT("Cannot signal continuation '%s' through a Signaling edge"), *Connector.UpdateNode->GetName());

		// Resolved.SignaledBy can be smaller than the declared set (pending-remove sources are
		// skipped above); the declared set still proves the caller registered a signal-gated node.
		checkf(ForNode.bSignalable || Resolved.SignaledBy.Num() > 0 || Dependencies.SignaledBy.Num() > 0, TEXT("Expecting a signalable node as a signal source"));

		// Signal propagation dependency: the connector is a signal target of ForNode
		Resolved.Signaling.Add(Connector.UpdateNode);

		if (bAllowExternalChanges)
		{
			bool bWasAlreadyInSet;
			Connector.UpdateNode->Dependencies.SignaledBy.Add(&ForNode, &bWasAlreadyInSet);

			if (!bWasAlreadyInSet)
			{
				check(Connector.UpdateNode->IsValid());
				ModifiedNodes.Add(Connector.UpdateNode);

				// The target may have just become signalable purely through this source: an
				// already-placed target must be reclassified (bIsSignalable and its graph's head
				// counter) or it keeps running unconditionally, so rebuild its graph.
				// Staging/dirty graphs reclassify at materialisation/rebuild anyway.
				// @todo-ec: signal edges never change the topological order, so a targeted update
				// of the subgraph's signalability flags and head counter would avoid the reorder.
				if (Connector.UpdateNode->IsInherentlySignalable() && !Connector.UpdateNode->bIsSignalable &&
					Connector.UpdateNode->SubGraph && !Connector.UpdateNode->SubGraph->bStaging && !Connector.UpdateNode->SubGraph->bNeedReorder)
				{
					MarkSubGraphDirty(*Connector.UpdateNode->SubGraph);
				}
			}
		}
	}

	for (const FUpdateConnector& Connector : Dependencies.RunBefore)
	{
		checkf(Connector.UpdateNode, TEXT("Expecting a registered connector"));

		if (Connector.UpdateNode->bPendingRemove)
		{
			continue;
		}

		checkf(Connector.UpdateNode->IsValid(), TEXT("Expecting a valid connector"));

		// Nothing can be ordered ahead of a stand alone continuation (see the RunAfter rule above)
		checkf(Connector.UpdateNode->Type != FUpdateNodeBase::Continuation || !((FContinuationNode*)Connector.UpdateNode)->bStandAlone,
			TEXT("Cannot run before stand alone continuation '%s', it must stay the first node of its graph"), *Connector.UpdateNode->GetName());

		if (bAllowExternalChanges)
		{
			ClearRootNodeConnection(Connector);

			//@todo-ec : check if we have an object and make sure the node is dissociated from it it's node into a new node?
			bool bWasAlreadyInSet;
			Connector.UpdateNode->Dependencies.RunAfter.Add(&ForNode, &bWasAlreadyInSet);

			if (!bWasAlreadyInSet)
			{
				check(Connector.UpdateNode->IsValid());
				ModifiedNodes.Add(Connector.UpdateNode);
			}
		}

		//linking the nodes without dissociating will work but might introduce unnecessary ordering constraints in a threaded environment
		Resolved.RunBefore.Add(Connector.UpdateNode);
	}

	// A stand alone continuation is a graph re-entry point and must stay the first node of its
	// graph; it cannot be ordered after anything.
	checkf(!bStandAloneContinuation || Dependencies.RunAfter.IsEmpty(),
		TEXT("Stand alone continuation '%s' cannot be registered with RunAfter dependencies, it must stay the first node of its graph"), *ForNode.GetName());

	for (const FUpdateConnector& Connector : Dependencies.RunAfter)
	{
		checkf(Connector.UpdateNode, TEXT("Expecting a registered connector"));

		if (Connector.UpdateNode->bPendingRemove)
		{
			continue;
		}

		checkf(Connector.UpdateNode->IsValid(), TEXT("Expecting a valid connector"));

		if (bAllowExternalChanges)
		{
			ClearRootNodeConnection(Connector);

			//linking the nodes without dissociating will work but might introduce unnecessary ordering constraints in a threaded environment
			bool bWasAlreadyInSet;
			Connector.UpdateNode->Dependencies.RunBefore.Add(&ForNode, &bWasAlreadyInSet);

			if (!bWasAlreadyInSet)
			{
				check(Connector.UpdateNode->IsValid());
				ModifiedNodes.Add(Connector.UpdateNode);
			}
		}

		Resolved.RunAfter.Add(Connector.UpdateNode);
	}

	for (FUpdateNodeBase* Node : ModifiedNodes)
	{
		Node->ModifiedDependencies(this);
	}
	
	if (bAllowExternalChanges)
	{
		ConditionalValidate();
	}
}


bool FExecutionManager::IsConnectedToDefaultRootNode(const FUpdateConnector& Connector) const
{
	// Only ordering edges matter here: the auto-edge exists to give dep-free nodes an ordering
	// home, and signal propagation edges are not ordering edges. A node whose only ordering
	// dependency is the Root auto-edge must be severable regardless of its signal edges, or the
	// new dependent's graph gets merged into Root's.
	return Connector.UpdateNode->Dependencies.RunBefore.IsEmpty() &&
		Connector.UpdateNode->Dependencies.RunAfter.Num() == 1 &&
		Connector.UpdateNode->Dependencies.RunAfter.Contains(Root.UpdateNode);
}

// The GatedNode bit of a node (see FExecutionSubGraph::GatedNode)
static bool IsSignalGatedNode(const FUpdateNodeBase& Node)
{
	return Node.bIsSignalable && Node.Type != FUpdateNodeBase::Continuation;
}

// A node signaled while its graph runs from its bitsets is scheduled for the run in progress
// if the cursor has not passed it yet (see RunGraph)
static void SetNodeSignaled(FExecutionSubGraph& Graph, const FUpdateNodeBase& Node)
{
	Graph.SignaledNode[Node.SubGraphIndex] = true;
	if (Graph.ScheduledNodeMask)
	{
		(*Graph.ScheduledNodeMask)[Node.TopologicalIndex] = true;
	}
}

// Full re-propagation of bIsSignalable in topological order. Used where stored values may be
// wholesale stale (staging materialisation, full rebuild). Incremental mutations use the
// change-driven worklist variants instead (PropagateSignalabilityFromInsert, and the removal
// maintenance block in Unregister).
void FExecutionManager::PropagateSignalability(FExecutionSubGraph& Graph)
{
	for (FUpdateNodeBase* GraphNode : Graph.UpdateNodeList)
	{
		RecomputeNodeSignalability(Graph, *GraphNode);
	}
}

// Targeted bIsSignalable propagation for a single-node insert (Strategies B and D). An insert
// can only change values through the edges it added, so a change-driven worklist over in-graph
// RunBefore edges visits exactly the affected sub-DAG, unlike the indexed PropagateSignalability
// which pays an O(graph) bitset init plus a tail scan per insert.
// Recomputes GraphNode's bIsSignalable from its in-graph predecessors (same value rule as the
// indexed PropagateSignalability loop); returns whether the value changed.
bool FExecutionManager::RecomputeNodeSignalability(FExecutionSubGraph& Graph, FUpdateNodeBase& GraphNode)
{
	const bool bOldIsSignalable = GraphNode.bIsSignalable;
	GraphNode.bIsSignalable = GraphNode.IsInherentlySignalable();
	if (!GraphNode.bIsSignalable)
	{
		bool bPredecessorChainSignalable = false;
		for (FUpdateNodeBase* PrevNode : GraphNode.Dependencies.RunAfter)
		{
			// Pending-insert predecessors (wired at registration, not yet placed) cannot signal
			// through until placed; ignore them, matching PropagateSignalability.
			if (PrevNode->SubGraph != &Graph)
			{
				continue;
			}
			if (!PrevNode->bIsSignalable)
			{
				// Any unconditional in-graph predecessor makes this node unconditional
				bPredecessorChainSignalable = false;
				break;
			}
			else
			{
				bPredecessorChainSignalable = true;
			}
		}
		GraphNode.bIsSignalable = bPredecessorChainSignalable;
	}
	// Every placement path recomputes the node after its graph's bitsets are sized, so the bit is kept here.
	// Staging graphs have no bitsets yet and get the pass that follows their materialisation.
	if (!Graph.bStaging && Graph.GatedNode.IsValidIndex(GraphNode.SubGraphIndex))
	{
		Graph.GatedNode[GraphNode.SubGraphIndex] = IsSignalGatedNode(GraphNode);
	}
	return GraphNode.bIsSignalable != bOldIsSignalable;
}

// Drains a change-driven worklist over in-graph RunBefore edges; converges to the same fixpoint
// as the topological scan (values are pure functions of predecessors on a DAG; cyclic graphs
// fall back to rebuild).
void FExecutionManager::PropagateSignalabilityWorklist(FExecutionSubGraph& Graph, TArray<FUpdateNodeBase*, TInlineAllocator<8>>& Worklist)
{
	while (Worklist.Num() > 0)
	{
		FUpdateNodeBase* Changed = Worklist.Pop(EAllowShrinking::No);
		for (FUpdateNodeBase* Succ : Changed->Dependencies.RunBefore)
		{
			if (Succ->SubGraph == &Graph && RecomputeNodeSignalability(Graph, *Succ))
			{
				Worklist.Add(Succ);
			}
		}
	}
}

void FExecutionManager::PropagateSignalabilityFromInsert(FExecutionSubGraph& Graph, FUpdateNodeBase& Node)
{
	RecomputeNodeSignalability(Graph, Node);

	TArray<FUpdateNodeBase*, TInlineAllocator<8>> Worklist;
	for (FUpdateNodeBase* Succ : Node.Dependencies.RunBefore)
	{
		if (Succ->SubGraph == &Graph && RecomputeNodeSignalability(Graph, *Succ))
		{
			Worklist.Add(Succ);
		}
	}
	PropagateSignalabilityWorklist(Graph, Worklist);
}

// When HeadNodes is provided, uses it directly (e.g. ReOrderNodesAndBreakCycles already has
// it pre-built). Otherwise scans UpdateNodeList for head nodes (no in-graph RunAfter
// predecessor; cross-graph edges do not count).
void FExecutionManager::UpdateGraphSignalability(FExecutionSubGraph& Graph, const TArray<FUpdateNodeBase*>* HeadNodes)
{
	// Full recompute of the head-counter classification (see FExecutionSubGraph::
	// NumNonSignalableHeads). The insert strategies and MaterializeStagingSubGraph maintain the
	// counter incrementally; this scan is the source of truth wherever a delta is not cheaply
	// computable (rebuild, removal compaction, cycle fallbacks).
	int32 NumNonSignalableHeads = 0;
	if (HeadNodes)
	{
		for (FUpdateNodeBase* Node : *HeadNodes)
		{
			if (!Node->IsInherentlySignalable())
			{
				++NumNonSignalableHeads;
			}
		}
	}
	else
	{
		for (FUpdateNodeBase* Node : Graph.UpdateNodeList)
		{
			// Staging subgraphs carry cross-graph RunAfter edges; only same-subgraph
			// predecessors count for head detection, not RunAfter.IsEmpty().
			bool bHasInGraphPredecessor = false;
			for (FUpdateNodeBase* Dep : Node->Dependencies.RunAfter)
			{
				if (Dep->SubGraph == &Graph)
				{
					bHasInGraphPredecessor = true;
					break;
				}
			}
			if (!bHasInGraphPredecessor && !Node->IsInherentlySignalable())
			{
				++NumNonSignalableHeads;
			}
		}
	}
	Graph.NumNonSignalableHeads = NumNonSignalableHeads;
	ApplyGraphSignalability(Graph);
}

// Application of the head-counter classification: derives bIsSignalable and maintains the
// signaled/non-signalable list memberships. Callers must have NumNonSignalableHeads up to date
// (incrementally adjusted, or recomputed via UpdateGraphSignalability).
void FExecutionManager::ApplyGraphSignalability(FExecutionSubGraph& Graph)
{
	const bool bSignalable = Graph.NumNonSignalableHeads == 0;

	// This runs on every incremental insert and removal, so skip the list reshuffle when the
	// graph is already listed under the same classification (nearly always). The one state that
	// can still need repair without a classification change is a signalable graph carrying freshly
	// transferred pending-signal state (a D-merge absorbing a signaled source); ensure its
	// SignaledGraphs membership in O(1) via SignaledGraphIndex.
	if (Graph.bListed && Graph.bIsSignalable == bSignalable)
	{
		if (bSignalable && Graph.bIsSignaled)
		{
			AddToSignaledGraphs(Graph);
		}
		return;
	}

	Graph.bListed = true;
	Graph.bIsSignalable = bSignalable;
	if (bSignalable)
	{
		RemoveFromNonSignalableGraphs(Graph);
		if (Graph.bIsSignaled)
		{
			AddToSignaledGraphs(Graph);
		}
	}
	else
	{
		RemoveFromSignaledGraphs(Graph);
		AddToNonSignalableGraphs(Graph);
		Graph.bIsSignaled = false;
	}
}

void FExecutionManager::MaterializeStagingSubGraph(FExecutionSubGraph& Graph, FUpdateNodeBase* NodeBeingInserted)
{
	check(Graph.bStaging);
	const int32 StagingNodeCount = Graph.Nodes.Num();
	Graph.UpdateNodeList.Reserve(StagingNodeCount);

	TArray<int32, TInlineAllocator<16>> InDegree;
	InDegree.SetNumZeroed(StagingNodeCount);
	for (FUpdateNodeBase* Node : Graph.Nodes)
	{
		for (FUpdateNodeBase* Succ : Node->Dependencies.RunBefore)
		{
			if (Succ->SubGraph == &Graph)
			{
				InDegree[Succ->SubGraphIndex]++;
			}
		}
	}

	TArray<FUpdateNodeBase*, TInlineAllocator<16>> Queue;
	int32 NumNonSignalableHeads = 0;
	for (FUpdateNodeBase* Node : Graph.Nodes)
	{
		if (InDegree[Node->SubGraphIndex] == 0)
		{
			Queue.Add(Node);
			if (!Node->IsInherentlySignalable())
			{
				++NumNonSignalableHeads;
			}
		}
	}
	// Kahn's zero-in-degree seeds are exactly the head set; record the classification counter here so
	// Strategy D can seed the merged graph's counter from its sources without rescanning.
	Graph.NumNonSignalableHeads = NumNonSignalableHeads;

	while (Queue.Num() > 0)
	{
		FUpdateNodeBase* StagingNode = Queue.Pop(EAllowShrinking::No);
		StagingNode->TopologicalIndex = Graph.UpdateNodeList.Num();
		Graph.UpdateNodeList.Add(StagingNode);
		for (FUpdateNodeBase* Succ : StagingNode->Dependencies.RunBefore)
		{
			if (Succ->SubGraph == &Graph && --InDegree[Succ->SubGraphIndex] == 0)
			{
				Queue.Add(Succ);
			}
		}
	}

	// Cycle fallback: append any node Kahn's algorithm could not reach.
	// All such nodes are part of a cycle; the order here is arbitrary and must be fixed
	// by ReOrderNodesAndBreakCycles before the next Execute.
	bool bHasCycle = false;
	for (FUpdateNodeBase* Node : Graph.Nodes)
	{
		if (Node->TopologicalIndex == INDEX_NONE)
		{
			Node->TopologicalIndex = Graph.UpdateNodeList.Num();
			Graph.UpdateNodeList.Add(Node);
			bHasCycle = true;
		}
	}

	Graph.SignaledNode.Init(false, StagingNodeCount);
	Graph.GatedNode.Init(false, StagingNodeCount);
	Graph.bStaging = false;
	if (bHasCycle)
	{
		// Arbitrary order is not a valid topological sort. Mark dirty so ReOrderNodesAndBreakCycles
		// runs on the next Execute and TryIncrementalInsert's Strategy D guard rejects this graph.
		// MarkSubGraphDirty sets both Graph.bNeedReorder and the manager-level bNeedReorder.
		MarkSubGraphDirty(Graph);
	}
	else
	{
		bool bHasUnplacedExternalDep = false;
		for (FUpdateNodeBase* Node : Graph.Nodes)
		{
			Node->ForAll([&bHasUnplacedExternalDep, NodeBeingInserted](FUpdateNodeBase& Dep) -> EIteration
			{
				// NodeBeingInserted has SubGraph=null by design: it is the node whose
				// TryIncrementalInsert triggered this D1 materialization. It will be placed
				// into the merged graph by D4 in the same call, so it is not a genuine
				// unplaced dep.
				//
				// A bPendingFinishRegister neighbour is exempt too: its insert op is still
				// queued behind this one, and the materialised graph will be in its touched
				// set through this very edge, so its own drain slot places it or dirties us
				// (the "will place themselves" contract of TryIncrementalInsert's dep scan).
				// Only a CONSUMED-and-deferred neighbour (flag cleared, SubGraph still null)
				// has no future op to honour the edge; committing clean next to one would
				// break self-containment.
				if (!Dep.SubGraph && &Dep != NodeBeingInserted && !Dep.bPendingFinishRegister)
				{
					bHasUnplacedExternalDep = true;
					return EIteration::Break;
				}
				return EIteration::Continue;
			});
			if (bHasUnplacedExternalDep)
			{
				break;
			}
		}

		if (bHasUnplacedExternalDep)
		{
			// An unplaced neighbour (in any edge list) means a prior registration landed in a dirty
			// chain that hasn't been flood-filled yet. Marking this graph clean now would let
			// TryIncrementalInsert treat it as a stable anchor, but AssignSubGraphs would
			// later flood-fill from the unplaced dep into a node already assigned here,
			// tripping the cross-subgraph invariant check. Defer instead.
			MarkSubGraphDirty(Graph);
		}
		else
		{
#if DO_CHECK
			// Validate stand alone continuations on the clean path (no full rebuild follows):
			// their generated graph must start with them so that Continue can enter the graph
			// at any time in the frame
			for (FUpdateNodeBase* Node : Graph.UpdateNodeList)
			{
				if (Node->Type == FUpdateNodeBase::Continuation && ((FContinuationNode*)Node)->bStandAlone)
				{
					checkf(Graph.UpdateNodeList[0] == Node, TEXT("Stand alone continuation '%s' must be the first node of its graph, another node is linked ahead of it through an ordering dependency"), *((FContinuationNode*)Node)->Name.ToString());
				}
			}
#endif

			Graph.bNeedReorder = false;
		}
	}
	// Signal migration is deferred to after PropagateSignalability so bIsSignalable is
	// valid when Signal(Node) is called. See the D1 loop in TryIncrementalInsert.
}

void IExecutionRegistrar::Unregister(FUpdateConnector& Connector)
{
	if (FExecutionManager* Manager = FExecutionManager::TryGet())
	{
		Manager->Unregister(Connector);
	}
}

void FExecutionManager::Unregister(FUpdateConnector& Connector)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Unregister);

	UE_LOGF(LogExecutionManager, Verbose, "The connector %p (%p, %p) is being unregistered", &Connector, Connector.Object.Get(), Connector.UpdateNode);

	UE_EXEC_CAPTURE(OnUnregister(Connector));

	FUpdateNodeBase* UpdateNode = Connector.UpdateNode;

	//@todo-ec : Decide if we allow unregistration on unconnected connectors
	if (!Connector.IsConnected())
	{
		return;
	}

	checkf(!Connector.UpdateNode->bPendingRemove, TEXT("Attempting to unregister a node that is already pending removal"));

	// If executing or in between continuation calls we must defer unregistration since we don't rebuild the
	// graph on continue and doing the unregistration will leave a zombie node in the list to be called  (or
	// we rebuild the graph at the next continue but that seems abusive)
	if (bIsExecuting || UpdateNode->bPendingFinishRegister || (NumSuspendedGraphs > 0 && !bAllowContinuationReorders))
	{
		// prevent updates from being called (from the node) so
		UpdateNode->DisableUpdate(Connector);

		// A node whose insert is still pending has never been placed in a graph: mark it logically
		// removed right away so IsValid() goes false the moment Unregister returns and nothing can
		// wire new edges against a slot that is about to be recycled. The deferred insert op skips
		// pending-remove nodes; the queued operation below clears the flag again so the synchronous
		// path can run its normal course at the drain.
		const bool bMarkRemovedEarly = UpdateNode->bPendingFinishRegister;
		if (bMarkRemovedEarly)
		{
			RemoveUnassignedNode(*UpdateNode);
			UpdateNode->bPendingRemove = true;
		}

		++NumPendingUnregisterOps;
		PendingOperations.Add([this, bMarkRemovedEarly, InConnector= FUpdateConnectorWeak(Connector)]()  mutable
		{
			if (bMarkRemovedEarly && ((FUpdateConnector&)InConnector).UpdateNode)
			{
				((FUpdateConnector&)InConnector).UpdateNode->bPendingRemove = false;
			}
			Unregister(InConnector);
		});

		Connector.Reset();
		return;
	}

	// Always remove from SignaledConnectors: a node signaled while unplaced/staging (directly or
	// through signal propagation, where signal-gated nodes are not bSignalable/bIsSignalable yet)
	// and then unregistered would otherwise leave a dangling entry; a node signaled while staging
	// and then materialized into a real subgraph may also still have a live entry here.
	if (Connector.UpdateNode->DeferredSignalIndex != INDEX_NONE)
	{
		RemoveDeferredSignalAt(Connector.UpdateNode->DeferredSignalIndex);
		Connector.UpdateNode->DeferredSignalIndex = INDEX_NONE;
	}

	if (Connector.UpdateNode->bSignalable || Connector.UpdateNode->bIsSignalable)
	{
		if (Connector.UpdateNode->SubGraph && !Connector.UpdateNode->SubGraph->bStaging)
		{
			Connector.UpdateNode->SubGraph->SignaledNode[Connector.UpdateNode->SubGraphIndex] = false;

			// note that the subgraph will keep being signaled since to be able to clear this flag we'd need
			// to refcount it
		}
	}

	if (UpdateNode->Type == FUpdateNodeBase::Object)
	{
		// remove object from list
		FUObjectUpdateNode& Node = *(FUObjectUpdateNode*)UpdateNode;

		Node.Objects.SetNum(Algo::RemoveIf(Node.Objects, [&Connector](FUpdateObjectInfo& Info)
			{
				return Info.Object.HasSameIndexAndSerialNumber(Connector.Object);
			}));

		if (Node.Objects.Num() > 0)
		{
			Connector.Reset();
			return;
		}
	}

	// A stand alone continuation must outlive the graph links targeting it (see RunLinkedGraph): a link left behind
	// is a teardown-order bug at the caller, named here once instead of on every reach. Runs at the actual removal,
	// so links unregistered ahead of the continuation are already gone when their removal was deferred.
	if (UpdateNode->Type == FUpdateNodeBase::Continuation && ((FContinuationNode*)UpdateNode)->bStandAlone)
	{
		for (FGraphLinkNode& Link : GraphLinkNodes)
		{
			if (Link.IsValid() && Link.LinkedContinuation.IsActive() && Link.LinkedContinuation.UpdateNode == UpdateNode)
			{
				UE_LOGF(LogExecutionManager, Warning, "Unregistering stand alone continuation '%ls' while graph link '%ls' still targets it", *UpdateNode->GetName(), *Link.Name.ToString());
			}
		}
	}

	// Strip back-references from neighbours immediately so dep edges are always consistent.
	for (FUpdateNodeBase* Node : UpdateNode->Dependencies.RunAfter)
	{
		Node->Dependencies.RunBefore.Remove(UpdateNode);
	}
	for (FUpdateNodeBase* Node : UpdateNode->Dependencies.RunBefore)
	{
		// A scheduled graph link losing a RunAfter anchor is a teardown-order bug: the orphaned
		// link becomes a graph head and fires its linked graph at an arbitrary point every frame.
		// Unregister links (or destroy their owning stand alone phase) before the nodes that
		// place them; losing a RunBefore successor is normal content churn around an entry link.
		ensureMsgf(Node->Type != FUpdateNodeBase::GraphLink || Node->bPendingRemove,
			TEXT("Unregistering '%s' strips an ordering anchor off scheduled graph link '%s'"),
			*UpdateNode->GetName(), *((FGraphLinkNode*)Node)->Name.ToString());
		Node->Dependencies.RunAfter.Remove(UpdateNode);
	}
	for (FUpdateNodeBase* Node : UpdateNode->Dependencies.SignaledBy)
	{
		Node->Dependencies.Signaling.Remove(UpdateNode);
	}
	for (FUpdateNodeBase* Node : UpdateNode->Dependencies.Signaling)
	{
		Node->Dependencies.SignaledBy.Remove(UpdateNode);

		// The target may have been signalable purely through this source: with the edge gone its
		// classification (and its graph's head counter) can be stale. Cheapest correct answer on
		// this rare event is a rebuild of that graph; staging/dirty graphs reclassify anyway.
		// @todo-ec: signal edges never change the topological order, so a targeted update of the
		// subgraph's signalability flags and head counter would avoid the reorder entirely.
		if (!Node->IsInherentlySignalable() && Node->bIsSignalable &&
			Node->SubGraph && !Node->SubGraph->bStaging && !Node->SubGraph->bNeedReorder)
		{
			MarkSubGraphDirty(*Node->SubGraph);
		}

		// A target that lost its last signal source no longer defers signals; its pending entry
		// goes with the edge
		if (!Node->IsInherentlySignalable() && Node->DeferredSignalIndex != INDEX_NONE)
		{
			RemoveDeferredSignalAt(Node->DeferredSignalIndex);
			Node->DeferredSignalIndex = INDEX_NONE;
		}
	}

	// Signalability maintenance in lockstep with the strips above (see NumNonSignalableHeads):
	// the head counter still matches the pre-strip head set and the dying node is already absent
	// from its neighbours' edge lists, so the deltas are exact, including chains of same-frame
	// removals (each Unregister updates before the next one strips). Staging/dirty graphs and
	// the non-incremental path recompute at rebuild instead; the flush is pure compaction.
	FExecutionSubGraph* const RemovalGraph = UpdateNode->SubGraph;
	if (bIncrementalRemove && RemovalGraph && !RemovalGraph->bStaging && !RemovalGraph->bNeedReorder)
	{
		// The dying node leaves the head set iff nothing in-graph precedes it; its own dep list
		// is intact except for previously-peeled same-frame removals.
		if (!UpdateNode->IsInherentlySignalable())
		{
			bool bWasHead = true;
			for (FUpdateNodeBase* Dep : UpdateNode->Dependencies.RunAfter)
			{
				if (Dep->SubGraph == RemovalGraph)
				{
					bWasHead = false;
					break;
				}
			}
			if (bWasHead)
			{
				--RemovalGraph->NumNonSignalableHeads;
			}
		}

		// Surviving in-graph successors: promote new heads (we were just stripped from their
		// RunAfter; if nothing in-graph remains they head the graph now) and recompute their
		// chain signalability, propagating only actual changes. RunBefore is a set, so each
		// successor is visited exactly once.
		TArray<FUpdateNodeBase*, TInlineAllocator<8>> Worklist;
		for (FUpdateNodeBase* Succ : UpdateNode->Dependencies.RunBefore)
		{
			if (Succ->SubGraph != RemovalGraph)
			{
				continue;
			}

			if (!Succ->IsInherentlySignalable())
			{
				bool bNowHead = true;
				for (FUpdateNodeBase* Dep : Succ->Dependencies.RunAfter)
				{
					if (Dep->SubGraph == RemovalGraph)
					{
						bNowHead = false;
						break;
					}
				}
				if (bNowHead)
				{
					++RemovalGraph->NumNonSignalableHeads;
				}
			}

			if (RecomputeNodeSignalability(*RemovalGraph, *Succ))
			{
				Worklist.Add(Succ);
			}
		}
		PropagateSignalabilityWorklist(*RemovalGraph, Worklist);
		ApplyGraphSignalability(*RemovalGraph);
	}

	if (!bIncrementalRemove)
	{
		// Non-incremental: perform subgraph bookkeeping immediately at the call site, matching the
		// TryIncrementalInsert pattern where bIncrementalInsert=false triggers dirty-marking without
		// deferring to a batch pass. Pool release is still deferred via PendingRemovals to prevent
		// ABA pool-slot recycling before the next Execute.
		if (UpdateNode->SubGraph)
		{
			if (UpdateNode->SubGraph->bStaging)
			{
				const int32 RemovedIdx = UpdateNode->SubGraphIndex;
				UpdateNode->SubGraph->Nodes.RemoveSingleSwap(UpdateNode);
				UpdateNode->SubGraph->NumberOfNodes--;
				if (UpdateNode->SubGraph->Nodes.IsEmpty())
				{
					DestroySubGraph(UpdateNode->SubGraph);
				}
				else if (RemovedIdx < UpdateNode->SubGraph->Nodes.Num())
				{
					UpdateNode->SubGraph->Nodes[RemovedIdx]->SubGraphIndex = RemovedIdx;
				}
			}
			else
			{
				// Remove from Nodes so AssignSubGraphs does not dereference the pending-release node.
				UpdateNode->SubGraph->Nodes.RemoveSingleSwap(UpdateNode);
				UpdateNode->SubGraph->NumberOfNodes--;
				MarkSubGraphDirty(*UpdateNode->SubGraph);
			}
			UpdateNode->SubGraph = nullptr;
		}
	}

	// Defer pool release to FlushPendingRemovals. For the incremental path this also defers subgraph
	// compaction; for the non-incremental path the subgraph bookkeeping above is already complete.
	RemoveUnassignedNode(*UpdateNode);
	UpdateNode->bPendingRemove = true;
	PendingRemovals.Add(UpdateNode);

	Connector.Reset();
}

void FExecutionManager::RunAfter(FUpdateConnector& Node, FUpdateConnector& RunAfter)
{
	UE_EXEC_CAPTURE(OnRunAfter(Node, RunAfter));

	if (bIsExecuting)
	{
		PendingOperations.Add([this, InNode= FUpdateConnectorWeak(Node), InRunAfter= FUpdateConnectorWeak(RunAfter)]() mutable
		{
			this->RunAfter(InNode, InRunAfter);
		});

		return;
	}

	// detect/clear default connections to root node
	if (IsConnectedToDefaultRootNode(Node))
	{
		// clear dependency to root node
		Node.UpdateNode->Dependencies.RunAfter.Empty();
		Root.UpdateNode->Dependencies.RunBefore.Remove(Node.UpdateNode);

		if (Root.UpdateNode->SubGraph)
			MarkSubGraphDirty(*Root.UpdateNode->SubGraph);
	}

	if (IsConnectedToDefaultRootNode(RunAfter))
	{
		// clear dependency to root node
		RunAfter.UpdateNode->Dependencies.RunAfter.Empty();
		Root.UpdateNode->Dependencies.RunBefore.Remove(RunAfter.UpdateNode);

		if (Root.UpdateNode->SubGraph)
			MarkSubGraphDirty(*Root.UpdateNode->SubGraph);
	}


	//@todo-ec : Modification of dependencies on object callback nodes requires rehashing/registration
	// both node and runafter may end up being modified if this happens
	check(Node.UpdateNode->IsValid());
	check(RunAfter.UpdateNode->IsValid());
	check(!GIsAllowObjectNodeSharing || !Node.Object.IsValid());
	check(!GIsAllowObjectNodeSharing || !RunAfter.Object.IsValid());

	// A stand alone continuation is a graph re-entry point and must stay the first node of its
	// graph; refuse giving it a predecessor (RunBefore delegates here, so this covers both APIs)
	checkf(Node.UpdateNode->Type != FUpdateNodeBase::Continuation || !((FContinuationNode*)Node.UpdateNode)->bStandAlone,
		TEXT("Cannot order stand alone continuation '%s' after another node, it must stay the first node of its graph"), *Node.UpdateNode->GetName());

	Node.UpdateNode->Dependencies.RunAfter.Add(RunAfter.UpdateNode);
	RunAfter.UpdateNode->Dependencies.RunBefore.Add(Node.UpdateNode);

	if (Node.UpdateNode->SubGraph)
	{
		MarkSubGraphDirty(*Node.UpdateNode->SubGraph);
	}
	if (RunAfter.UpdateNode->SubGraph)
	{
		MarkSubGraphDirty(*RunAfter.UpdateNode->SubGraph);
	}

	ConditionalValidate();
}

void FExecutionManager::RunBefore(FUpdateConnector& Node, FUpdateConnector& RunBefore)
{
	RunAfter(RunBefore, Node);
}

void FExecutionManager::Signal(FUpdateConnector& Connector)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Signal);

	UE_EXEC_CAPTURE(OnSignal(Connector));

	checkf(Connector.UpdateNode, TEXT("Expecting a registered connector"));

	// Newly added nodes, or nodes in staging subgraphs (not yet materialised), go into the
	// pending signal list and are processed after materialisation at Execute() time.
	if (!Connector.UpdateNode->SubGraph || Connector.UpdateNode->SubGraph->bStaging)
	{
		// A node registered mid-frame carries no resolved dependencies until its deferred
		// FinishRegisterNode runs, so its SignaledBy set cannot be inspected yet.
		checkf(Connector.UpdateNode->IsInherentlySignalable() || Connector.UpdateNode->bPendingFinishRegister, TEXT("Expecting an explicitly signalable or signal-gated connector"));
		// Stamp unconditionally - repeat signals must stay observable through the serial - then
		// coalesce through the back-index: one pending entry per node (repeat signals are
		// idempotent on delivery anyway).
		Connector.UpdateNode->SignalSerial = ++SignalEventCounter;
		if (Connector.UpdateNode->DeferredSignalIndex == INDEX_NONE)
		{
			Connector.UpdateNode->DeferredSignalIndex = SignaledConnectors.Add(Connector);
		}
		return;
	}

	Signal(Connector.UpdateNode);
}

// Removes a deferred-signal entry by slot, keeping the swapped-in tail entry's back-index valid.
void FExecutionManager::RemoveDeferredSignalAt(int32 Index)
{
	SignaledConnectors.RemoveAtSwap(Index, EAllowShrinking::No);
	if (SignaledConnectors.IsValidIndex(Index))
	{
		if (FUpdateNodeBase* MovedNode = SignaledConnectors[Index].UpdateNode)
		{
			MovedNode->DeferredSignalIndex = Index;
		}
	}
}

void FExecutionManager::Signal(TNotNull<FUpdateNodeBase*> UpdateNode)
{
#if CSV_PROFILER_STATS
	++RunCounters.SignalCalls;
#endif
	PropagateSignal(UpdateNode, ++SignalEventCounter);
}

void FExecutionManager::PropagateSignal(TNotNull<FUpdateNodeBase*> UpdateNode, uint64 EventSerial)
{
	checkf(UpdateNode->bIsSignalable, TEXT("Expecting a signalable connector"));

	if (!ensureMsgf(UpdateNode->SignalSerial != EventSerial, TEXT("There seems to be a problem in the propagation logic, this should not happen")))
	{
		return;
	}
	UpdateNode->SignalSerial = EventSerial;

	if (UpdateNode->SubGraph->bIsSignalable)
	{
		if (!UpdateNode->SubGraph->bIsSignaled)
		{
			check(UpdateNode->SubGraph->SignaledGraphIndex == INDEX_NONE);
			checkSlow(SignaledGraphs.Find(UpdateNode->SubGraph) == INDEX_NONE);
			AddToSignaledGraphs(*UpdateNode->SubGraph);
			UpdateNode->SubGraph->bIsSignaled = true;
		}
	}

	// Immediately signal all bIsSignalable subnodes so they can be queried later
	SetNodeSignaled(*UpdateNode->SubGraph, *UpdateNode);

	for (FUpdateNodeBase* SignalableNode : UpdateNode->Dependencies.RunBefore)
	{
		if (!SignalableNode->SubGraph || SignalableNode->SubGraph->bStaging)
		{
			// Ordering successor awaiting placement: bIsSignalable is only computed at placement, so
			// gate on the declared signalability and keep the signal in the deferred list; it is
			// delivered at the successor's placement or the next frame's drain
			if (!SignalableNode->bPendingRemove && SignalableNode->IsInherentlySignalable())
			{
				SignalableNode->SignalSerial = EventSerial;
				if (SignalableNode->DeferredSignalIndex == INDEX_NONE)
				{
					SignalableNode->DeferredSignalIndex = SignaledConnectors.Add(FUpdateConnectorWeak(*SignalableNode));
				}
			}
		}
		else if (SignalableNode->bIsSignalable && SignalableNode->SignalSerial != EventSerial)
		{
			PropagateSignal(SignalableNode, EventSerial);
		}
	}

	// Propagate to the signal propagation targets, which can live in separate graphs
	for (FUpdateNodeBase* SignalTarget : UpdateNode->Dependencies.Signaling)
	{
		if (!SignalTarget->SubGraph || SignalTarget->SubGraph->bStaging)
		{
			// Not placed yet: bIsSignalable is only computed at placement, so gate on the
			// declared signalability and keep the signal in the deferred list; it is
			// delivered at the target's placement or the next frame's drain
			if (!SignalTarget->bPendingRemove && SignalTarget->IsInherentlySignalable())
			{
				SignalTarget->SignalSerial = EventSerial;
				if (SignalTarget->DeferredSignalIndex == INDEX_NONE)
				{
					SignalTarget->DeferredSignalIndex = SignaledConnectors.Add(FUpdateConnectorWeak(*SignalTarget));
				}
			}
		}
		else if (SignalTarget->bIsSignalable &&
			SignalTarget->SignalSerial != EventSerial)
		{
			PropagateSignal(SignalTarget, EventSerial);
		}
	}
}

uint64 FExecutionManager::GetSignalSerial(const FUpdateConnector& Connector) const
{
	// The newest of the node's own stamp - which survives consumption - and any still-pending
	// upstream serial the walk surfaces for a node not yet placed
	TSet<FUpdateNodeBase*> VisitedNodes;
	return FMath::Max(Connector.UpdateNode ? Connector.UpdateNode->SignalSerial : 0, GetSignalSerial(Connector, VisitedNodes));
}

// Recursive walk: the serial still pending at a node - its own while its signal awaits delivery,
// else the newest inherited through its ordering and signal sources - or 0 when none is pending
uint64 FExecutionManager::GetSignalSerial(const FUpdateConnector& Connector, TSet<FUpdateNodeBase*>& VisitedNodes) const
{
	FUpdateNodeBase* UpdateNode = Connector.UpdateNode;

	if (UpdateNode)
	{
		if (UpdateNode->SubGraph && !UpdateNode->SubGraph->bStaging)
		{
			// Always the node's own bit, never the graph-level bIsSignaled: with several
			// signalable heads (or a signal kept past its consume point) the graph flag does not
			// imply this node was signaled. Signal() sets the bits transitively, so chain-gated
			// nodes that will run carry their own bit too.
			// Dirty graphs can transiently carry an unsized bitset; they rebuild before running.
			if (UpdateNode->SubGraph->SignaledNode.IsValidIndex(UpdateNode->SubGraphIndex) &&
				UpdateNode->SubGraph->SignaledNode[UpdateNode->SubGraphIndex])
			{
				return UpdateNode->SignalSerial;
			}
			return 0;
		}

		// avoid infinite recursion if the graph is not built correctly
		VisitedNodes.Add(UpdateNode);

		// Newest pending serial across the node's own deferred signal, every ordering dependency and
		// every signal source: with several pending sources a poller must see the newest, not the first found
		uint64 NewestPendingSerial = (UpdateNode->DeferredSignalIndex != INDEX_NONE) ? UpdateNode->SignalSerial : 0;

		for (FUpdateNodeBase* RunAfter : UpdateNode->Dependencies.RunAfter)
		{
			if (!VisitedNodes.Contains(RunAfter))
			{
				FUpdateConnectorWeak WeakConnector(*RunAfter);
				NewestPendingSerial = FMath::Max(NewestPendingSerial, GetSignalSerial(WeakConnector, VisitedNodes));
			}
		}

		for (FUpdateNodeBase* SignalSource : UpdateNode->Dependencies.SignaledBy)
		{
			if (!VisitedNodes.Contains(SignalSource))
			{
				FUpdateConnectorWeak WeakConnector(*SignalSource);
				NewestPendingSerial = FMath::Max(NewestPendingSerial, GetSignalSerial(WeakConnector, VisitedNodes));
			}
		}

		return NewestPendingSerial;
	}

	return 0;
}

bool FExecutionManager::NeedsUpdate(const FUpdateConnector& Connector, uint64 LastSignalSerial, uint64* OutSignalSerial) const
{
	FUpdateNodeBase* UpdateNode = Connector.UpdateNode;
	const uint64 SignalSerial = UpdateNode ? GetSignalSerial(Connector) : 0;
	if (OutSignalSerial)
	{
		*OutSignalSerial = SignalSerial;
	}

	// Disconnected: nothing can signal it (a poller's refresh resets its stored serial too)
	if (!UpdateNode)
	{
		return false;
	}

	// The node lost its signal gating (a dependency it was signaled by unregistered - no serial
	// moves for that): it free-runs at the next Execute and serial comparison alone cannot
	// dedupe, so the poller must refresh. A registration still pending has no wired dependencies
	// yet, which is not a loss: it is judged by its serial alone until the drain wires it
	if (!UpdateNode->bPendingFinishRegister && !UpdateNode->IsInherentlySignalable())
	{
		return true;
	}

	// Gated: an update is pending exactly when a signal event newer than the poller's last
	// processed one reached the node
	return SignalSerial != LastSignalSerial;
}

bool FExecutionManager::IsAwaitingPlacement(const FUpdateConnector& Connector) const
{
	// IsActive rejects a stale copy of a connector whose pool slot was recycled; a null check alone would read that slot as a fresh unplaced node
	if (!Connector.IsActive() || Connector.UpdateNode->bPendingRemove)
	{
		return false;
	}

	// The same reading of "awaiting placement" as the deferred signal validation in Continue
	const FUpdateNodeBase* UpdateNode = Connector.UpdateNode;
	return UpdateNode->bPendingFinishRegister || !UpdateNode->SubGraph || UpdateNode->SubGraph->bStaging;
}

void FExecutionManager::ObjectUpdateNodeModified(FUObjectUpdateNode& Node)
{
	const uint64 OldHash = Node.Hash;

	Node.UpdateHash();

	if (OldHash != Node.Hash)
	{
		if (GIsAllowObjectNodeSharing)
		{
			bNeedReorder = true;
		}		
		
		ObjectUpdateNodes.Remove(OldHash);

		//@todo-ec make this case work but it can only be handled upstream
		check(!ObjectUpdateNodes.Find(Node.Hash));

		ObjectUpdateNodes.Add(Node.Hash, &Node);
	}

}

template<typename T>
void FExecutionManager::ForAllNodes(T&& Functor)
{
	for(FUObjectUpdateNode& Node : UObjectUpdateNodes)
	{
		if (Node.IsValid())
			Functor(Node);
	}

	for (FUpdateNode& Node : UpdateNodes)
	{
		if (Node.IsValid())
			Functor(Node);
	}

	for (FUpdateSyncNode& Node : SyncNodes)
	{
		if (Node.IsValid())
			Functor(Node);
	}

	for (FContinuationNode& Node : ContinuationNodes)
	{
		if (Node.IsValid())
			Functor(Node);
	}

	for (FGraphLinkNode& Node : GraphLinkNodes)
	{
		if (Node.IsValid())
			Functor(Node);
	}
}


void FExecutionManager::LogNode(FUpdateNodeBase* Node, bool bLogDependencies /* = false*/, const TCHAR* Desc /*= nullptr*/, ELogVerbosity::Type Verbosity /*= ELogVerbosity::Log*/)
{
	static const TCHAR* TypeToName[] = {
		TEXT("Sync"),
		TEXT("Function"),
		TEXT("Object"),
		TEXT("Continuation"),
		TEXT("GraphLink"),
		TEXT("Invalid") };

	FString Dependencies;

	if (bLogDependencies)
	{
		for (FUpdateNodeBase* NodeDep : Node->Dependencies.RunAfter)
		{
			Dependencies.Appendf(TEXT("\n\tRunAfter %s Node: %s (%p)"), TypeToName[NodeDep->Type], *NodeDep->GetName(), NodeDep);
		}

		for (FUpdateNodeBase* NodeDep : Node->Dependencies.RunBefore)
		{
			Dependencies.Appendf(TEXT("\n\tRunBefore %s Node: %s (%p)"), TypeToName[NodeDep->Type], *NodeDep->GetName(), NodeDep);
		}

		for (FUpdateNodeBase* NodeDep : Node->Dependencies.Signaling)
		{
			Dependencies.Appendf(TEXT("\n\tSignaling %s Node: %s (%p)"), TypeToName[NodeDep->Type], *NodeDep->GetName(), NodeDep);
		}

		for (FUpdateNodeBase* NodeDep : Node->Dependencies.SignaledBy)
		{
			Dependencies.Appendf(TEXT("\n\tSignaledBy %s Node: %s (%p)"), TypeToName[NodeDep->Type], *NodeDep->GetName(), NodeDep);
		}
	}

	const TCHAR* DescStr = Desc ? Desc : TEXT("");

	switch (Verbosity)
	{
		case ELogVerbosity::Fatal:
			UE_LOGF(LogExecutionManager, Fatal, "%ls %ls Node %ls (%p)%ls", DescStr, TypeToName[Node->Type], *Node->GetName(), Node, *Dependencies);
			break;
		case ELogVerbosity::Error:
			UE_LOGF(LogExecutionManager, Error, "%ls %ls Node %ls (%p)%ls", DescStr, TypeToName[Node->Type], *Node->GetName(), Node, *Dependencies);
			break;
		case ELogVerbosity::Warning:
			UE_LOGF(LogExecutionManager, Warning, "%ls %ls Node %ls (%p)%ls", DescStr, TypeToName[Node->Type], *Node->GetName(), Node, *Dependencies);
			break;
		default:
			UE_LOGF(LogExecutionManager, Log, "%ls %ls Node %ls (%p)%ls", DescStr, TypeToName[Node->Type], *Node->GetName(), Node, *Dependencies);
			break;
	}
}

void FExecutionManager::ConditionalValidate()
{
	if (GValidateExecutionGraphsOnRegistration)
	{
		ValidateGraph();
		ValidateGraphStructures();
	}
}

// Structural coherency of every subgraph's parallel containers. Catches membership/order/bit
// desyncs at the operation that produced them rather than at the later Execute that trips on
// them. Staging graphs have no order/bits yet, and dirty graphs legitimately diverge until the
// rebuild, so only their membership is checked.
void FExecutionManager::ValidateGraphStructures()
{
#if DO_CHECK
	for (int32 SubGraphIdx = 0; SubGraphIdx < SubGraphs.Num(); ++SubGraphIdx)
	{
		const FExecutionSubGraph& Graph = *SubGraphs[SubGraphIdx];

		checkf(Graph.ArrayIndex == SubGraphIdx,
			TEXT("SubGraph %p: ArrayIndex %d != SubGraphs slot %d"), &Graph, Graph.ArrayIndex, SubGraphIdx);
		if (Graph.SignaledGraphIndex != INDEX_NONE)
		{
			checkf(SignaledGraphs.IsValidIndex(Graph.SignaledGraphIndex) && SignaledGraphs[Graph.SignaledGraphIndex] == &Graph,
				TEXT("SubGraph %p: stale SignaledGraphIndex %d (SignaledGraphs.Num()=%d)"), &Graph, Graph.SignaledGraphIndex, SignaledGraphs.Num());
		}
		if (Graph.NonSignalableGraphIndex != INDEX_NONE)
		{
			checkf(NonSignalableGraphs.IsValidIndex(Graph.NonSignalableGraphIndex) && NonSignalableGraphs[Graph.NonSignalableGraphIndex] == &Graph,
				TEXT("SubGraph %p: stale NonSignalableGraphIndex %d (NonSignalableGraphs.Num()=%d)"), &Graph, Graph.NonSignalableGraphIndex, NonSignalableGraphs.Num());
		}

		checkf(Graph.NumberOfNodes == static_cast<uint32>(Graph.Nodes.Num()),
			TEXT("SubGraph %p: NumberOfNodes %u != Nodes.Num() %d"), &Graph, Graph.NumberOfNodes, Graph.Nodes.Num());

		for (int32 i = 0; i < Graph.Nodes.Num(); ++i)
		{
			checkf(Graph.Nodes[i]->SubGraph == &Graph,
				TEXT("SubGraph %p: Nodes[%d] (%s) belongs to %p"), &Graph, i, *Graph.Nodes[i]->GetName(), Graph.Nodes[i]->SubGraph);
			// Dirty graphs keep pre-compaction SubGraphIndex values (paired with the old-sized
			// SignaledNode, which the rebuild's signal backup reads) until AssignSubGraphs
			// re-floods them; see the dirty branch in FlushPendingRemovalsIncremental.
			checkf(Graph.bNeedReorder || Graph.Nodes[i]->SubGraphIndex == static_cast<uint32>(i),
				TEXT("SubGraph %p: Nodes[%d] (%s) has SubGraphIndex %u"), &Graph, i, *Graph.Nodes[i]->GetName(), Graph.Nodes[i]->SubGraphIndex);
		}

		if (Graph.bStaging || Graph.bNeedReorder)
		{
			continue;
		}

		checkf(Graph.UpdateNodeList.Num() == Graph.Nodes.Num(),
			TEXT("SubGraph %p: UpdateNodeList.Num() %d != Nodes.Num() %d"), &Graph, Graph.UpdateNodeList.Num(), Graph.Nodes.Num());
		checkf(Graph.SignaledNode.Num() == 0 || Graph.SignaledNode.Num() == Graph.Nodes.Num(),
			TEXT("SubGraph %p: SignaledNode.Num() %d vs Nodes.Num() %d"), &Graph, Graph.SignaledNode.Num(), Graph.Nodes.Num());
		checkf(Graph.GatedNode.Num() == Graph.SignaledNode.Num(),
			TEXT("SubGraph %p: GatedNode.Num() %d vs SignaledNode.Num() %d"), &Graph, Graph.GatedNode.Num(), Graph.SignaledNode.Num());

		for (int32 i = 0; i < Graph.UpdateNodeList.Num(); ++i)
		{
			const FUpdateNodeBase* Node = Graph.UpdateNodeList[i];
			checkf(Node->SubGraph == &Graph,
				TEXT("SubGraph %p: UpdateNodeList[%d] (%s) belongs to %p"), &Graph, i, *Node->GetName(), Node->SubGraph);
			checkf(Node->TopologicalIndex == i,
				TEXT("SubGraph %p: UpdateNodeList[%d] (%s) has TopologicalIndex %d"), &Graph, i, *Node->GetName(), Node->TopologicalIndex);
			if (Graph.GatedNode.Num() > 0)
			{
				checkf(Graph.GatedNode[Node->SubGraphIndex] == IsSignalGatedNode(*Node),
					TEXT("SubGraph %p: %s %s its gated bit"), &Graph, *Node->GetName(), IsSignalGatedNode(*Node) ? TEXT("is missing") : TEXT("wrongly holds"));
			}
		}
	}
	for (int32 i = 0; i < SignaledGraphs.Num(); ++i)
	{
		if (bFlushingSignaledGraphs && SignaledGraphs[i] == nullptr)
		{
			continue;
		}
		checkf(SignaledGraphs[i] && SignaledGraphs[i]->SignaledGraphIndex == i,
			TEXT("SignaledGraphs[%d] (%p) has SignaledGraphIndex %d"), i, SignaledGraphs[i], SignaledGraphs[i] ? SignaledGraphs[i]->SignaledGraphIndex : INDEX_NONE);
	}
	for (int32 i = 0; i < NonSignalableGraphs.Num(); ++i)
	{
		checkf(NonSignalableGraphs[i] && NonSignalableGraphs[i]->NonSignalableGraphIndex == i,
			TEXT("NonSignalableGraphs[%d] (%p) has NonSignalableGraphIndex %d"), i, NonSignalableGraphs[i], NonSignalableGraphs[i] ? NonSignalableGraphs[i]->NonSignalableGraphIndex : INDEX_NONE);
	}
	for (int32 i = 0; i < UnassignedNodes.Num(); ++i)
	{
		checkf(UnassignedNodes[i] && UnassignedNodes[i]->IsValid() && UnassignedNodes[i]->SubGraph == nullptr && UnassignedNodes[i]->UnassignedIndex == i,
			TEXT("UnassignedNodes[%d] (%p) is invalid or has stale UnassignedIndex"), i, UnassignedNodes[i]);
	}
#endif // DO_CHECK
}

// Always use this instead of setting Graph.bNeedReorder directly to keep the two flags in sync.
void FExecutionManager::MarkSubGraphDirty(FExecutionSubGraph& Graph) 
{ 
	Graph.bNeedReorder = true; 
	bNeedReorder = true; 
}
	
void FExecutionManager::ValidateGraph()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::ValidateGraph);

	TArray<uint32>	LocalNodeToSubGraphId;
	LocalNodeToSubGraphId.SetNumZeroed(IndexPool.GetMaxIndex()+1);
	uint32 SubGraphId = 0;

	// Flood fill the graph
	ForAllNodes([this, &SubGraphId, &LocalNodeToSubGraphId](FUpdateNodeBase& Node)
	{		
		auto FillFrom = [this, &SubGraphId, &LocalNodeToSubGraphId](const auto& FillFromFn, FUpdateNodeBase& FromNode) -> void
			{
				LocalNodeToSubGraphId[FromNode.Index] = SubGraphId;
				
				FromNode.ForAll([this, &SubGraphId, &LocalNodeToSubGraphId, &FromNode, FillFromFn](FUpdateNodeBase& Node)
					{
						if (LocalNodeToSubGraphId[Node.Index] == 0)
						{
							FillFromFn(FillFromFn, Node);
						}
						else if (LocalNodeToSubGraphId[Node.Index] != SubGraphId)
						{
							UE_LOGF(LogExecutionManager, Error, "Invalid dependency links detected for the following nodes");
							// if 2 graphs intersects this way we have an invalid link construction
							LogNode(&FromNode, true, TEXT("From Node:"), ELogVerbosity::Error);
							LogNode(&Node, true, TEXT("To Node:"), ELogVerbosity::Error);
							checkf(LocalNodeToSubGraphId[Node.Index] == SubGraphId, TEXT("Node '%s' is reachable from two different execution graphs, the dependency links are invalid - see the LogExecutionManager errors above for both nodes and their dependencies"), *Node.GetName());
						}
					});
			};

		if (LocalNodeToSubGraphId[Node.Index] == 0)
		{
			SubGraphId++;
			FillFrom(FillFrom, Node);
		}
	});
}

void FExecutionManager::ReleaseNodeResources(FUpdateNodeBase* Node)
{
	RemoveUnassignedNode(*Node);
	IndexPool.ReleaseIndex(Node->Index);
	--NumLiveNodes;

	switch(Node->Type)
	{
		case FUpdateNodeBase::Sync:
			SyncNodes.Release(*(FUpdateSyncNode*)Node);
			break;
		case FUpdateNodeBase::Function:
			UpdateNodes.Release(*(FUpdateNode*)Node);
			break;
		case FUpdateNodeBase::Object:
		{
			// Hash == 0: unregistered while its registration op was still pending; the node
			// never ran UpdateHash() or entered the map.
			FUObjectUpdateNode* ObjectNode = (FUObjectUpdateNode*)Node;
			if (ObjectNode->Hash != 0)
			{
				ObjectUpdateNodes.Remove(ObjectNode->Hash);
			}
			UObjectUpdateNodes.Release(*ObjectNode);
			break;
		}
		case FUpdateNodeBase::Continuation:
			ContinuationNodes.Release(*(FContinuationNode*)Node);
			break;
		case FUpdateNodeBase::GraphLink:
			GraphLinkNodes.Release(*(FGraphLinkNode*)Node);
			break;
		default:
			check(false);
	}
}

void FExecutionManager::FlushPendingRemovals()
{	
	if (PendingRemovals.IsEmpty())
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::FlushPendingRemovals);

	if (bIncrementalRemove)
	{
		FlushPendingRemovalsIncremental();
		ConditionalValidate();
		return;
	}

	// Non-incremental path: subgraph bookkeeping was already done in Unregister; only release pool resources.
	for (FUpdateNodeBase* Node : PendingRemovals)
	{
		Node->bPendingRemove = false;
		Node->DeferredSignalIndex = INDEX_NONE;	// recycle hygiene; Unregister already removed any entry
		ReleaseNodeResources(Node);
	}

	PendingRemovals.Reset();
	ConditionalValidate();
}

void FExecutionManager::FlushPendingRemovalsIncremental()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::FlushPendingRemovalsIncremental);

	// Group pending removals by subgraph so each subgraph is compacted in one pass.
	TMap<FExecutionSubGraph*, TArray<FUpdateNodeBase*>> BySubGraph;
	for (FUpdateNodeBase* Node : PendingRemovals)
	{
		if (Node->SubGraph)
		{
			BySubGraph.FindOrAdd(Node->SubGraph).Add(Node);
		}
	}

	for (auto& [Graph, RemovedNodes] : BySubGraph)
	{
		const int32 OldSize = Graph->Nodes.Num();

		// Bitset indexed by old SubGraphIndex; avoids TSet hash overhead on the compaction and BFS paths.
		// Track index bounds so compaction passes only scan the range where removals can occur.
		TBitArray<> RemovedBits;
		RemovedBits.Init(false, OldSize);
		int32 MinRemovedTopIdx = Graph->UpdateNodeList.Num();
		int32 MaxRemovedTopIdx = 0;
		for (FUpdateNodeBase* Node : RemovedNodes)
		{
			RemovedBits[Node->SubGraphIndex] = true;
			MinRemovedTopIdx = FMath::Min(MinRemovedTopIdx, Node->TopologicalIndex);
			MaxRemovedTopIdx = FMath::Max(MaxRemovedTopIdx, Node->TopologicalIndex);
		}

		// Collect survivor nodes directly adjacent to any removed node. Only these can become
		// isolated after removal; non-adjacent survivors always retain a non-removed path.
		// Uses RemovedBits (old SubGraphIndex) and a second bitset to deduplicate in one pass.
		// Only needed for the BFS split check below; when disconnected subgraphs are allowed
		// (see CVarAllowDisconnectedSubGraphs) both scans are skipped entirely.
		TArray<FUpdateNodeBase*, TInlineAllocator<16>> SurvivorNeighbors;
		if (!GAllowDisconnectedSubGraphs)
		{
			TBitArray<> SeenNeighbor;
			SeenNeighbor.Init(false, OldSize);
			for (FUpdateNodeBase* Node : RemovedNodes)
			{
				for (FUpdateNodeBase* Neighbor : Node->Dependencies.RunBefore)
				{
					if (Neighbor->SubGraph == Graph && !RemovedBits[Neighbor->SubGraphIndex] && !SeenNeighbor[Neighbor->SubGraphIndex])
					{
						SeenNeighbor[Neighbor->SubGraphIndex] = true;
						SurvivorNeighbors.Add(Neighbor);
					}
				}
				for (FUpdateNodeBase* Neighbor : Node->Dependencies.RunAfter)
				{
					if (Neighbor->SubGraph == Graph && !RemovedBits[Neighbor->SubGraphIndex] && !SeenNeighbor[Neighbor->SubGraphIndex])
					{
						SeenNeighbor[Neighbor->SubGraphIndex] = true;
						SurvivorNeighbors.Add(Neighbor);
					}
				}
			}
		}

		if (Graph->bStaging || Graph->bNeedReorder)
		{
			// Staging or already-dirty subgraph: remove nodes from the list and let the
			// non-incremental rebuild handle the rest.
			Graph->Nodes.RemoveAll([&RemovedBits](FUpdateNodeBase* Node) { return RemovedBits[Node->SubGraphIndex]; });
			Graph->NumberOfNodes = Graph->Nodes.Num();

			if (Graph->Nodes.IsEmpty())
			{
				DestroySubGraph(Graph);
			}
			else if (Graph->bStaging)
			{
				for (int32 i = 0; i < Graph->Nodes.Num(); ++i)
				{
					Graph->Nodes[i]->SubGraphIndex = i;
				}
			}
			else
			{
				MarkSubGraphDirty(*Graph);
			}
			continue;
		}

		// Clean subgraph: batch compaction without a full Tarjan rebuild.

		// Compact UpdateNodeList: only [MinRemovedTopIdx, MaxRemovedTopIdx] needs checking;
		// the prefix is already in place and the tail is bulk-moved.
		{
			FUpdateNodeBase** ListData = Graph->UpdateNodeList.GetData();
			const int32 ListSize = Graph->UpdateNodeList.Num();
			int32 WritePos = MinRemovedTopIdx;
			for (int32 i = MinRemovedTopIdx; i <= MaxRemovedTopIdx; ++i)
			{
				if (!RemovedBits[ListData[i]->SubGraphIndex])
				{
					ListData[WritePos++] = ListData[i];
				}
			}
			const int32 TailCount = ListSize - (MaxRemovedTopIdx + 1);
			if (TailCount > 0)
			{
				FMemory::Memmove(ListData + WritePos, ListData + MaxRemovedTopIdx + 1, TailCount * sizeof(FUpdateNodeBase*));
				WritePos += TailCount;
			}
			Graph->UpdateNodeList.SetNum(WritePos, EAllowShrinking::No);
		}

		// Nodes is unordered: a removed slot takes the graph's last node, so one node is re-indexed per removal and both
		// bitsets follow with the same swaps.
		// Highest slot first, so the node moved in is never a removed one.
		// A bitset never sized for this graph starts all clear (see FExecutionSubGraph::SignaledNode).
		if (Graph->SignaledNode.Num() != OldSize)
		{
			Graph->SignaledNode.Init(false, OldSize);
		}
		if (Graph->GatedNode.Num() != OldSize)
		{
			Graph->GatedNode.Init(false, OldSize);
		}
		RemovedNodes.Sort([](const FUpdateNodeBase& A, const FUpdateNodeBase& B) { return A.SubGraphIndex > B.SubGraphIndex; });
		for (const FUpdateNodeBase* Removed : RemovedNodes)
		{
			const int32 Slot = static_cast<int32>(Removed->SubGraphIndex);
			Graph->Nodes.RemoveAtSwap(Slot, EAllowShrinking::No);
			Graph->SignaledNode.RemoveAtSwap(Slot);
			Graph->GatedNode.RemoveAtSwap(Slot);
			if (Slot < Graph->Nodes.Num())
			{
				Graph->Nodes[Slot]->SubGraphIndex = Slot;
			}
		}
		Graph->NumberOfNodes = Graph->Nodes.Num();

		if (Graph->Nodes.IsEmpty())
		{
			DestroySubGraph(Graph);
			continue;
		}

		// Rebuild TopologicalIndex for survivors: positions below the first removal are untouched by the compaction.
		for (int32 i = MinRemovedTopIdx; i < Graph->UpdateNodeList.Num(); i++)
		{
			Graph->UpdateNodeList[i]->TopologicalIndex = i;
		}

		// BFS connectivity check: verifies all survivor-neighbors are mutually reachable in the
		// post-compaction graph. Exits as soon as all are found, skipping the rest of the subgraph.
		// Skipped when disconnected subgraphs are allowed (SurvivorNeighbors stays empty above):
		// a disconnected subgraph is still self-contained, orders and executes correctly, and
		// gets re-partitioned by connectivity at the next flood-fill rebuild anyway.
		if (SurvivorNeighbors.Num() >= 2)
		{
			const int32 NumSurvivors = Graph->Nodes.Num();

			// Mark which positions are survivor-neighbors using post-compaction SubGraphIndex.
			TBitArray<> IsNeighbor;
			IsNeighbor.Init(false, NumSurvivors);
			for (FUpdateNodeBase* N : SurvivorNeighbors)
			{
				IsNeighbor[N->SubGraphIndex] = true;
			}

			TBitArray<> Visited;
			Visited.Init(false, NumSurvivors);
			Visited[SurvivorNeighbors[0]->SubGraphIndex] = true;

			TArray<FUpdateNodeBase*> Queue;
			Queue.Add(SurvivorNeighbors[0]);
			int32 NeighborsFound = 1;

			for (int32 QueueIdx = 0; QueueIdx < Queue.Num() && NeighborsFound < SurvivorNeighbors.Num(); ++QueueIdx)
			{
				FUpdateNodeBase* Current = Queue[QueueIdx];
				auto VisitNeighbor = [&](FUpdateNodeBase* Neighbor)
				{
					if (Neighbor->SubGraph == Graph
						&& (uint32)Neighbor->SubGraphIndex < (uint32)NumSurvivors
						&& Graph->Nodes[Neighbor->SubGraphIndex] == Neighbor
						&& !Visited[Neighbor->SubGraphIndex])
					{
						Visited[Neighbor->SubGraphIndex] = true;
						if (IsNeighbor[Neighbor->SubGraphIndex])
						{
							++NeighborsFound;
						}
						Queue.Add(Neighbor);
					}
				};
				for (FUpdateNodeBase* Neighbor : Current->Dependencies.RunBefore)
				{
					VisitNeighbor(Neighbor);
				}
				for (FUpdateNodeBase* Neighbor : Current->Dependencies.RunAfter)
				{
					VisitNeighbor(Neighbor);
				}
			}

			if (NeighborsFound < SurvivorNeighbors.Num())
			{
				// Removal split this subgraph; fall back to non-incremental rebuild for now.
				// @todo-ec: partition UpdateNodeList by component preserving order instead.
				MarkSubGraphDirty(*Graph);
				continue;
			}
		}

		// Signalability (node values, head counter, graph classification) was maintained in
		// lockstep at Unregister time (see the maintenance block in Unregister()). The
		// compaction above only moves entries, so there is nothing to recompute here.
	}

	// Validate before the pool release below wipes the removed nodes' fields, so an assert here
	// still shows their pre-release TopologicalIndex/SubGraphIndex in the debugger.
	ConditionalValidate();

	// Release all removed nodes from pools after subgraph structures are fully updated.
	for (FUpdateNodeBase* Node : PendingRemovals)
	{
		Node->SubGraph = nullptr;
		Node->bPendingRemove = false;
		Node->DeferredSignalIndex = INDEX_NONE;	// recycle hygiene; Unregister already removed any entry
		ReleaseNodeResources(Node);
	}

	PendingRemovals.Reset();
	ConditionalValidate();
}

void FExecutionManager::AssignSubGraphs()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::AssignSubGraphs);

	//@todo-ec: A flood-fill generation index on each node could replace the SubGraph pointer clears
	// below, avoiding per-node writes for dirty nodes. Worth doing once the incremental path matures.

	// Partition existing subgraphs into clean (preserve as-is) and dirty (rebuild).
	// Clean subgraphs are guaranteed self-contained: TryIncrementalInsert marks all touched
	// subgraphs dirty whenever deps span across them. ClearRootNodeConnection dirtifies all
	// staging subgraphs whenever it dirtifies a non-staging subgraph, so no staging subgraph
	// can have edges into the dirty set when AssignSubGraphs runs.
	TArray<FUpdateNodeBase*> SignaledNodes;
	TArray<FUpdateNodeBase*> NodesToAssign;
	TArray<TUniquePtr<FExecutionSubGraph>> CleanSubGraphs;
	CleanSubGraphs.Reserve(SubGraphs.Num());

	for (TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
	{
		FExecutionSubGraph* Graph = OwnedGraph.Get();
		if (!Graph->bNeedReorder)
		{
			Graph->ArrayIndex = INDEX_NONE;
			Graph->SignaledGraphIndex = INDEX_NONE;
			Graph->NonSignalableGraphIndex = INDEX_NONE;
			CleanSubGraphs.Add(MoveTemp(OwnedGraph));
		}
		else
		{
			// Back up signal state then clear SubGraph pointers so the flood-fill below can claim these nodes.
			// Staging subgraphs (and subgraphs freshly materialised from staging) never had
			// SignaledNode initialised; guard on the actual array size.
			const bool bHasSignals = Graph->SignaledNode.Num() > 0;
			for (FUpdateNodeBase* Node : Graph->Nodes)
			{
				if (bHasSignals && Graph->SignaledNode[Node->SubGraphIndex])
					SignaledNodes.Add(Node);
				Node->SubGraph = nullptr;
				NodesToAssign.Add(Node);
			}
			// The rebuild discards any suspension; settle it before the graph goes away.
			SetSuspendedNode(*Graph, nullptr);
			// OwnedGraph (and the FExecutionSubGraph it owns) is destroyed here.
		}
	}

	// SubGraphs owns the heap allocations via TUniquePtr, so Reset() destroys dirty subgraphs.
	// SignaledGraphs and NonSignalableGraphs are non-owning aliases; clear them first.
	SignaledGraphs.Reset();
	NonSignalableGraphs.Reset();
	SubGraphs.Reset();

	// Re-register clean subgraphs and rebuild their slots in the signaled/non-signalable lists.
	for (TUniquePtr<FExecutionSubGraph>& OwnedGraph : CleanSubGraphs)
	{
		FExecutionSubGraph* Graph = AddSubGraph(MoveTemp(OwnedGraph));
		if (Graph->bIsSignalable)
		{
			if (Graph->bIsSignaled)
				AddToSignaledGraphs(*Graph);
		}
		else
		{
			AddToNonSignalableGraphs(*Graph);
		}
	}

	// Include any newly registered nodes that fell back to unassigned during TryIncrementalInsert.
	if (!UnassignedNodes.IsEmpty())
	{
		NodesToAssign.Reserve(NodesToAssign.Num() + UnassignedNodes.Num());
		for (FUpdateNodeBase* Node : UnassignedNodes)
		{
			Node->UnassignedIndex = INDEX_NONE;
			NodesToAssign.Add(Node);
		}
		UnassignedNodes.Reset();
	}

	// Flood fill only from nodes cleared from dirty subgraphs and unassigned fallback nodes,
	// avoiding a full-world ForAllNodes scan across all pools.
	for (FUpdateNodeBase* SeedNode : NodesToAssign)
	{
		if (SeedNode->SubGraph != nullptr)
		{
			continue;
		}

		uint32 SubGraphIndex = 0;
		FExecutionSubGraph* Graph = nullptr;

		auto FillFrom =[&SubGraphIndex, &Graph, this](const auto& FillFromFn, FUpdateNodeBase& FromNode) -> void
		{
			FromNode.SubGraph = Graph;
			FromNode.SubGraphIndex = SubGraphIndex++;
			Graph->Nodes.Add(&FromNode);

			FromNode.ForAll([&SubGraphIndex, Graph, FillFromFn, this, &FromNode](FUpdateNodeBase& Node)
			{
				if (Node.SubGraph == nullptr)
				{
					FillFromFn(FillFromFn, Node);
				}
				else
				{
					// if 2 graphs intersects this way we have an invalid link construction
					if (Node.SubGraph != Graph)
					{
						UE_LOGF(LogExecutionManager, Warning, "FExecutionManager::AssignSubGraphs : Node %ls is improperly linked can't assign subgraphs.", *Node.GetName());

						LogNode(&FromNode, true, TEXT("From Node:"), ELogVerbosity::Warning);
						LogNode(&Node, true, TEXT("To Node:"), ELogVerbosity::Warning);
						
						ValidateGraph();
					}

					checkf(Node.SubGraph == Graph, TEXT("Node '%s' is reachable from two different execution graphs, the dependency links are invalid - see the LogExecutionManager warnings above for both nodes and their dependencies"), *Node.GetName());
				}
			});
		};

		TUniquePtr<FExecutionSubGraph> NewGraph = MakeUnique<FExecutionSubGraph>();
		// Graph aliases the heap-allocated FExecutionSubGraph that's about to be owned by SubGraphs.
		// TArray growth relocates the TUniquePtr handles, not the underlying FExecutionSubGraph,
		// so this raw pointer (and FromNode.SubGraph assignments below it) remain valid.
		Graph = AddSubGraph(MoveTemp(NewGraph));
		FillFrom(FillFrom, *SeedNode);

		Graph->SignaledNode.Init(false, SubGraphIndex);
		Graph->GatedNode.Init(false, SubGraphIndex);
		MarkSubGraphDirty(*Graph);
		Graph->NumberOfNodes = SubGraphIndex;
	}

	for (FUpdateNodeBase* Node : SignaledNodes)
	{
		Node->SubGraph->SignaledNode[Node->SubGraphIndex] = true;
		Node->SubGraph->bIsSignaled = true; // will be cleared by topological sort if graph is no longer signalable
	}

#if DO_CHECK
	if (GValidateExecutionGraphsOnRegistration)
	{
		checkf(UnassignedNodes.IsEmpty(), TEXT("UnassignedNodes should be empty after AssignSubGraphs"));
		ForAllNodes([](FUpdateNodeBase& LiveNode)
		{
			checkf(LiveNode.SubGraph != nullptr, TEXT("Live node '%s' was missed by AssignSubGraphs seed list"), *LiveNode.GetName());
			checkf(LiveNode.UnassignedIndex == INDEX_NONE, TEXT("Live node '%s' still has UnassignedIndex %d after AssignSubGraphs"), *LiveNode.GetName(), LiveNode.UnassignedIndex);
		});
	}
#endif
}

void FExecutionManager::AssignTopologicalIndices(FExecutionSubGraph& Graph)
{
	for (int32 i = 0; i < Graph.UpdateNodeList.Num(); i++)
	{
		Graph.UpdateNodeList[i]->TopologicalIndex = i;
	}
}

void FExecutionManager::TryIncrementalInsert(FUpdateNodeBase& Node)
{
	// Track any node left unassigned by a fallback path so AssignSubGraphs can seed from it
	// directly without scanning every pool via ForAllNodes.
	ON_SCOPE_EXIT
	{
		if (!Node.SubGraph)
		{
			AddUnassignedNode(Node);
		}
	};

	// Strategy dispatch for inserting a newly resolved node without a full Tarjan rebuild.
	//
	// A. No user deps: create a staging singleton. Root's subgraph is left untouched; staging
	//     subgraphs are materialised at Execute() time if never merged via D.
	// B. All deps in one non-staging subgraph: compute window [lo, hi) from topological indices
	//     and splice in; O(n) index shift.
	// C. All deps in one staging subgraph: append to Nodes, leave UpdateNodeList unmaterialised.
	// D. Deps span multiple subgraphs: Kahn-sort the touched graphs by the new node's cross-graph
	//     constraints, concatenate their lists in that order, insert at the resulting window.
	//     Materialises any staging graphs in the touched set. Falls back to E only if the
	//     cross-graph constraint DAG is cyclic or the merged window is contradictory.
	// E. Cycle detected or contradiction: set bNeedReorder on touched subgraphs only.
	//     AssignSubGraphs skips untouched graphs, so the rest of the execution graph is unchanged.

	if (!bIncrementalInsert)
	{
		// Dirty all existing subgraphs so that next execution does a full rebuild
		// Just setting the global bNeedReorder is not enough: AssignSubGraphs skips subgraphs
		// whose bNeedReorder is false, which would leave new nodes unmerged into existing ones.
		// @todo-ec: we could instead track which subgraphs a node's deps touch at registration time
		// and only dirty those, limiting the rebuild to affected subgraphs even in non-incremental mode.
		for (const TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
		{
			MarkSubGraphDirty(*OwnedGraph);
		}
		bNeedReorder = true;
		return;
	}

	// Bulk drain in progress: every subgraph was dirtied when the drain began, so per-op
	// incremental placement is wasted work; the single rebuild after the drain places this
	// node (it stays unassigned for the flood-fill, like the legacy full path).
	if (bBulkDrainActive)
	{
		return;
	}

	// Root itself is the bootstrap node; no incremental path exists until it's assigned to a subgraph.
	if (!Root.IsConnected())
	{
		bNeedReorder = true;
		return;
	}

	const FResolvedUpdateDependencies& Deps = Node.Dependencies;

	// Collect distinct subgraphs spanned by this node's deps (inline-allocated for the common case).
	TArray<FExecutionSubGraph*, TInlineAllocator<8>> TouchedSubGraphs;
	bool bHasUnassignedDep = false;
	for (FUpdateNodeBase* Dep : Deps.RunAfter)
	{
		// Registration-time wiring adds edges to nodes registered later in the same frame (e.g. a signal's
		// RunAfter gains the worker node registered right after it), so this node's dep list can
		// reference nodes whose own insert op is still queued behind this one. Those deps will
		// place themselves; treating them as unassigned would dirty the touched graphs and
		// cascade the whole drain into a full rebuild. A pending-remove dep is about to have this
		// edge stripped by its queued Unregister. Neither should anchor or dirty anything here.
		if (Dep->bPendingFinishRegister || Dep->bPendingRemove)
		{
			continue;
		}
		if (Dep->SubGraph)
		{
			if (Dep->SubGraph->TransientIndex == INDEX_NONE)
			{
				Dep->SubGraph->TransientIndex = TouchedSubGraphs.Add(Dep->SubGraph);
			}
		}
		else
		{
			bHasUnassignedDep = true;
		}
	}
	for (FUpdateNodeBase* Dep : Deps.RunBefore)
	{
		// Pending-insert and pending-remove deps are ignored; see the RunAfter loop above.
		if (Dep->bPendingFinishRegister || Dep->bPendingRemove)
		{
			continue;
		}
		if (Dep->SubGraph)
		{
			if (Dep->SubGraph->TransientIndex == INDEX_NONE)
			{
				Dep->SubGraph->TransientIndex = TouchedSubGraphs.Add(Dep->SubGraph);
			}
		}
		else
		{
			bHasUnassignedDep = true;
		}
	}

	// TransientIndex stamps are valid only within this call; restore them on every exit path.
	// Strategy D disarms this guard before destroying absorbed graphs (it resets TouchedSubGraphs).
	ON_SCOPE_EXIT
	{
		for (FExecutionSubGraph* Touched : TouchedSubGraphs)
		{
			Touched->TransientIndex = INDEX_NONE;
		}
	};

	// A dep with SubGraph == nullptr means a prior registration was deferred because it touched a
	// dirty graph. We can't know which subgraph it will ultimately land in, so placing this node
	// into any currently-clean subgraph risks a cross-graph conflict when AssignSubGraphs
	// flood-fills the dirty chain through the unassigned node. Dirty everything visible and defer.
	if (bHasUnassignedDep && !TouchedSubGraphs.IsEmpty())
	{
		for (FExecutionSubGraph* G : TouchedSubGraphs)
		{
			MarkSubGraphDirty(*G);
		}
		return;
	}

	// Strategy A: the node has no user deps (nothing at all, or only the Root auto-edge), so stage
	// it as a singleton instead of inserting into Root's subgraph. The Root auto-edge stays in the
	// dep graph so head detection (RunAfter.Num() == 0) works after materialisation; a singleton
	// still staged at Execute() time dirties Root's subgraph and the re-flood pulls it in.
	//
	// "Only the Root auto-edge" must be tested against the dependency NODE (is it Root itself?),
	// never the touched graph (is it Root's subgraph?). A real dependency merely sharing Root's
	// subgraph would otherwise qualify, detaching this node from its dependency's graph and
	// skipping the dirty-graph guard below; a later merge could then commit a clean subgraph
	// whose dep edge points into the dirty set, breaking AssignSubGraphs' self-containment
	// invariant (the Node.SubGraph == Graph assert).
	const bool bOnlyRootAutoEdge = Root.IsConnected() && Deps.RunBefore.IsEmpty() &&
		Deps.RunAfter.Num() == 1 && Deps.RunAfter.Contains(Root.UpdateNode);
	if (TouchedSubGraphs.IsEmpty() || bOnlyRootAutoEdge)
	{
		TUniquePtr<FExecutionSubGraph> NewGraph = MakeUnique<FExecutionSubGraph>();
		FExecutionSubGraph* Graph = AddSubGraph(MoveTemp(NewGraph));
		Graph->bStaging = true;
		bMayHaveStagingSubGraphs = true;
		Graph->Nodes.Add(&Node);
		Node.SubGraph = Graph;
		Node.SubGraphIndex = 0;
		Node.TopologicalIndex = INDEX_NONE;
		Graph->NumberOfNodes = 1;
		return;
	}

	// Strategy E guard: a touched subgraph is already queued for full rebuild, so don't insert
	// incrementally. Dirty ALL touched subgraphs - leaving some clean would strand this node
	// unassigned (SubGraph == nullptr) next to placed deps, a flood-fill conflict - and let
	// ReOrderNodesAndBreakCycles handle everything together.
	//
	// Dirty STAGING graphs are exempt, but only on the multi-graph path: Strategy D materialises
	// them in-place, resolving their bNeedReorder as part of the merge, so tripping the guard
	// would needlessly dirty the clean graphs they share deps with. On the single-graph path
	// Strategy D never runs, so a dirty staging graph must still trip the guard.
	const bool bMultipleGraphs = TouchedSubGraphs.Num() > 1;
	for (FExecutionSubGraph* Graph : TouchedSubGraphs)
	{
		const bool bStagingExempt = Graph->bStaging && bMultipleGraphs;
		if (Graph->bNeedReorder && !bStagingExempt)
		{
			for (FExecutionSubGraph* G : TouchedSubGraphs)
			{
				if (!G->bNeedReorder)
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::TryIncrementalInsert::FullReorderGraphAlreadyMarked);
					MarkSubGraphDirty(*G);
				}
			}
			return;
		}
	}

	// Strategy B / C: all deps in a single subgraph
	if (TouchedSubGraphs.Num() == 1)
	{
		FExecutionSubGraph* Graph = TouchedSubGraphs[0];

		if (Graph->bStaging)
		{
			// Strategy C (staging accumulation): the subgraph has not been materialised yet.
			// Just append; UpdateNodeList will be built when a non-staging dep forces a merge.
			Graph->Nodes.Add(&Node);
			Node.SubGraph = Graph;
			Node.SubGraphIndex = Graph->Nodes.Num() - 1;
			Node.TopologicalIndex = INDEX_NONE;
			Graph->NumberOfNodes++;
			return;
		}

		// Strategy B: window insertion into a non-staging subgraph.
		// WindowLo: latest topological position among RunAfter deps (node must come *after* this).
		// WindowHi: earliest topological position among RunBefore deps (node must come *before* this).
		// Valid insertion range is (WindowLo, WindowHi), i.e. position WindowLo+1 up to WindowHi-1 inclusive.
		int32 WindowLo = -1;
		int32 WindowHi = Graph->UpdateNodeList.Num();

		for (FUpdateNodeBase* Dep : Deps.RunAfter)
		{
			if (Dep->SubGraph == Graph && Dep->TopologicalIndex != INDEX_NONE)
			{
				WindowLo = FMath::Max(WindowLo, Dep->TopologicalIndex);
			}
		}
		for (FUpdateNodeBase* Dep : Deps.RunBefore)
		{
			if (Dep->SubGraph == Graph && Dep->TopologicalIndex != INDEX_NONE)
			{
				WindowHi = FMath::Min(WindowHi, Dep->TopologicalIndex);
			}
		}

		if (WindowLo >= WindowHi)
		{
			// Inserting here would violate the ordering constraint: cycle or contradiction.
			// Strategy E fallback: full rebuild of this subgraph.
			TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::TryIncrementalInsert::LikelyCycle);
			MarkSubGraphDirty(*Graph);
			return;
		}

		// Insert at WindowHi (the late end of the window) rather than WindowLo+1 (the early end).
		// This preserves the relative order of existing nodes already in the valid range,
		// since inserting early would displace them unnecessarily.
		const int32 InsertPos = WindowHi;
		Graph->UpdateNodeList.Insert(&Node, InsertPos);
		Node.TopologicalIndex = InsertPos;

		for (int32 i = InsertPos + 1; i < Graph->UpdateNodeList.Num(); i++)
		{
			Graph->UpdateNodeList[i]->TopologicalIndex = i;
		}

		Graph->Nodes.Add(&Node);
		Node.SubGraph = Graph;
		Node.SubGraphIndex = Graph->Nodes.Num() - 1;
		Graph->NumberOfNodes++;
		Graph->SignaledNode.Add(false);
		Graph->GatedNode.Add(false);

		// Targeted propagation: only the new node and the affected sub-DAG behind its RunBefore
		// edges can change value (displaced nodes changed index, not edges).
		PropagateSignalabilityFromInsert(*Graph, Node);

		// Incremental head accounting (see NumNonSignalableHeads). A window insert changes the
		// head set in exactly two bounded ways: the new node becomes a head iff it has no
		// in-graph ordered RunAfter (WindowLo == -1), and each in-graph RunBefore target that
		// WAS a head stops being one (it just gained us as a predecessor; registration wiring
		// already put us in its RunAfter, hence the != &Node exclusion). Signalable heads never
		// affect the counter, so only non-signalable targets are tested; the dedup list guards
		// against re-visiting a RunBefore target.
		if (WindowLo == -1 && !Node.IsInherentlySignalable())
		{
			++Graph->NumNonSignalableHeads;
		}
		TArray<FUpdateNodeBase*, TInlineAllocator<4>> DemotedHeads;
		for (FUpdateNodeBase* Dep : Deps.RunBefore)
		{
			if (Dep->SubGraph != Graph || Dep->TopologicalIndex == INDEX_NONE ||
				Dep->IsInherentlySignalable() || DemotedHeads.Contains(Dep))
			{
				continue;
			}
			bool bHadOtherInGraphPred = false;
			for (FUpdateNodeBase* DepPred : Dep->Dependencies.RunAfter)
			{
				if (DepPred != &Node && DepPred->SubGraph == Graph)
				{
					bHadOtherInGraphPred = true;
					break;
				}
			}
			if (!bHadOtherInGraphPred)
			{
				DemotedHeads.Add(Dep);
				--Graph->NumNonSignalableHeads;
			}
		}
		ApplyGraphSignalability(*Graph);
		return;
	}

	// Strategy D: merge multiple subgraphs
	//
	// The new node bridges N currently-independent subgraphs. Because no prior cross-graph
	// ordering constraints existed between them, any interleaving of their UpdateNodeLists is
	// topologically valid; we only need to respect the constraints the new node introduces.
	//
	// Steps:
	//   D1. Materialize any staging subgraphs (no UpdateNodeList yet).
	//   D2. Sort the N graphs: G_i must precede G_j if the new node has RunAfter in G_i AND
	//       RunBefore in G_j. Kahn's algorithm on this NxN DAG; if cyclic, fall back to E.
	//   D3. Compute merged [lo, hi) for the new node using per-graph base offsets (no mutation yet).
	//       If lo >= hi, fall back to E.
	//   D4. Commit: build merged UpdateNodeList + Nodes, re-index, absorb secondary graphs, update
	//       alias lists, re-run signalability propagation.
	//
	// Strategy E fallback (only for the touched subgraphs, never the whole graph):
	//   Marks just the touched graphs bNeedReorder. AssignSubGraphs skips untouched graphs, so
	//   the rest of the execution graph is unchanged.

	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::TryIncrementalInsert::MergeGraphs);

	const int32 NumGraphs = TouchedSubGraphs.Num();

	// D1: Materialize staging subgraphs
	// Staging graphs have no UpdateNodeList yet. Materialize in topological order using only
	// edges internal to the staging graph (both endpoints share the same SubGraph pointer).
	// Cross-graph edges are irrelevant here; handled by D2/D3/D4.
	// Cycle fallback: if Kahn stalls, append remaining nodes in registration order and let
	// the Tarjan pass in ReOrderNodesAndBreakCycles detect and report the cycle later.
	//
	// PropagateSignalability is run on each freshly materialized graph so that bIsSignalable
	// is valid for all nodes before D4. This preserves the invariant that lets D4 use InsertPos
	// as the start index: only the new node and its reachable successors need re-evaluation.
	for (FExecutionSubGraph* Graph : TouchedSubGraphs)
	{
		if (Graph->bStaging)
		{
			MaterializeStagingSubGraph(*Graph, &Node);
			PropagateSignalability(*Graph);
			// Migrate signals queued while this graph was staging. Must follow
			// PropagateSignalability so bIsSignalable is populated before Signal(Node).
			// Entries are found through the nodes' back-indices: O(staging nodes) instead of
			// scanning every deferred signal in flight once per materialisation.
			for (FUpdateNodeBase* StagedNode : Graph->Nodes)
			{
				if (StagedNode->DeferredSignalIndex != INDEX_NONE)
				{
					RemoveDeferredSignalAt(StagedNode->DeferredSignalIndex);
					StagedNode->DeferredSignalIndex = INDEX_NONE;
					Signal(StagedNode);
				}
			}
		}
	}

	// Post-D1 cycle check: materialization can detect a cycle and mark the graph dirty.
	// The pre-D1 guard exempted staging graphs under the assumption that D1 always produces
	// a clean result. Re-check here so a cyclic absorbed graph doesn't silently discard its
	// dirty flag when Strategy D destroys it at the end of D4.
	for (FExecutionSubGraph* Graph : TouchedSubGraphs)
	{
		if (Graph->bNeedReorder)
		{
			for (FExecutionSubGraph* G : TouchedSubGraphs)
			{
				MarkSubGraphDirty(*G);
			}
			return;
		}
	}

	// D2: Topological sort of touched subgraphs
	// Build a per-graph ordering DAG: edge G_i->G_j means G_i must precede G_j in the merged list.
	// Graph positions come from the TransientIndex stamps set during the touched-graph scan.
	TArray<TArray<int32>, TInlineAllocator<8>> GraphEdges;
	GraphEdges.SetNum(NumGraphs);
	TArray<int32, TInlineAllocator<8>> InDegree;
	InDegree.SetNumZeroed(NumGraphs);

	for (FUpdateNodeBase* BeforeDep : Deps.RunAfter)	// new node runs AFTER these
	{
		const int32 PredGraphIdx = BeforeDep->SubGraph ? BeforeDep->SubGraph->TransientIndex : INDEX_NONE;
		if (PredGraphIdx == INDEX_NONE)
		{
			continue;
		}
		for (FUpdateNodeBase* AfterDep : Deps.RunBefore)	// new node runs BEFORE these
		{
			const int32 SuccGraphIdx = AfterDep->SubGraph ? AfterDep->SubGraph->TransientIndex : INDEX_NONE;
			if (SuccGraphIdx == INDEX_NONE || SuccGraphIdx == PredGraphIdx)
			{
				continue;
			}
			if (!GraphEdges[PredGraphIdx].Contains(SuccGraphIdx))
			{
				GraphEdges[PredGraphIdx].Add(SuccGraphIdx);
				InDegree[SuccGraphIdx]++;
			}
		}
	}

	TArray<int32, TInlineAllocator<8>> Queue;
	for (int32 i = 0; i < NumGraphs; ++i)
	{
		if (InDegree[i] == 0)
		{
			Queue.Add(i);
		}
	}

	TArray<int32, TInlineAllocator<8>> SortedGraphIndices;
	SortedGraphIndices.Reserve(NumGraphs);
	while (Queue.Num() > 0)
	{
		// Among the currently-unconstrained graphs, take the largest first. Any topological
		// order is valid (constraints permitting); putting the largest graph first makes it the
		// surviving prefix of the D4 commit below, which then appends the small graphs instead
		// of rebuilding the big one. In the common chain shape the constraints force the big
		// graph first anyway (RunAfter deps in it, RunBefore deps in the staging chain); this
		// covers the unconstrained cases.
		int32 BestSlot = 0;
		for (int32 q = 1; q < Queue.Num(); ++q)
		{
			if (TouchedSubGraphs[Queue[q]]->UpdateNodeList.Num() > TouchedSubGraphs[Queue[BestSlot]]->UpdateNodeList.Num())
			{
				BestSlot = q;
			}
		}
		const int32 CurrentGraphIdx = Queue[BestSlot];
		Queue.RemoveAtSwap(BestSlot, EAllowShrinking::No);
		SortedGraphIndices.Add(CurrentGraphIdx);
		for (int32 NextGraphIdx : GraphEdges[CurrentGraphIdx])
		{
			if (--InDegree[NextGraphIdx] == 0)
			{
				Queue.Add(NextGraphIdx);
			}
		}
	}

	if (SortedGraphIndices.Num() != NumGraphs)
	{
		// Cross-graph ordering is cyclic; strategy E for just the touched subgraphs.
		TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::TryIncrementalInsert::MergeGraphs_CyclicFallback);
		for (FExecutionSubGraph* Graph : TouchedSubGraphs)
		{
			MarkSubGraphDirty(*Graph);
		}
		return;
	}

	// D3: Compute merged [WindowLo, WindowHi) without mutating anything yet
	// Each graph's nodes occupy a contiguous block in the merged sequence starting at GraphBaseOffset[i].
	TArray<int32, TInlineAllocator<8>> GraphBaseOffset;
	GraphBaseOffset.SetNum(NumGraphs);
	int32 TotalNodes = 0;
	for (int32 GraphIdx : SortedGraphIndices)
	{
		GraphBaseOffset[GraphIdx] = TotalNodes;
		TotalNodes += TouchedSubGraphs[GraphIdx]->UpdateNodeList.Num();
	}

	int32 WindowLo = -1;
	int32 WindowHi = TotalNodes;
	for (FUpdateNodeBase* Dep : Deps.RunAfter)
	{
		const int32 GraphIdx = Dep->SubGraph ? Dep->SubGraph->TransientIndex : INDEX_NONE;
		if (GraphIdx != INDEX_NONE)
		{
			WindowLo = FMath::Max(WindowLo, GraphBaseOffset[GraphIdx] + Dep->TopologicalIndex);
		}
	}
	for (FUpdateNodeBase* Dep : Deps.RunBefore)
	{
		const int32 GraphIdx = Dep->SubGraph ? Dep->SubGraph->TransientIndex : INDEX_NONE;
		if (GraphIdx != INDEX_NONE)
		{
			WindowHi = FMath::Min(WindowHi, GraphBaseOffset[GraphIdx] + Dep->TopologicalIndex);
		}
	}

	if (WindowLo >= WindowHi)
	{
		// Merged ordering constraint is contradictory; strategy E for just the touched subgraphs.
		TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::TryIncrementalInsert::MergeGraphs_ConflictFallback);
		for (FExecutionSubGraph* Graph : TouchedSubGraphs)
		{
			MarkSubGraphDirty(*Graph);
		}
		return;
	}

	// D4: Commit the merge

	// Check for conflicting suspended-node state; at most one source graph may have one.
	// Two suspended graphs cannot be safely merged; fall back to E.
	FUpdateNodeBase* InheritedSuspendedNode = nullptr;
	for (int32 GraphIdx : SortedGraphIndices)
	{
		FExecutionSubGraph* SrcGraph = TouchedSubGraphs[GraphIdx];
		if (SrcGraph->SuspendedNode)
		{
			if (InheritedSuspendedNode)
			{
				for (FExecutionSubGraph* Graph : TouchedSubGraphs)
				{
					MarkSubGraphDirty(*Graph);
				}
				return;
			}
			InheritedSuspendedNode = SrcGraph->SuspendedNode;
		}
	}

	// Merged head accounting (see NumNonSignalableHeads). Source graphs share no edges (the
	// merge premise), so the merged head set is the union of the source head sets, minus
	// in-graph RunBefore targets of the new node that were heads (they gain us as predecessor),
	// plus the new node itself iff it has no RunAfter in any touched graph (WindowLo == -1).
	// Computed before the commit rewrites SubGraph pointers; staging sources' counters were
	// seeded by MaterializeStagingSubGraph in D1.
	int32 MergedNonSignalableHeads = 0;
	for (FExecutionSubGraph* Src : TouchedSubGraphs)
	{
		MergedNonSignalableHeads += Src->NumNonSignalableHeads;
	}
	if (WindowLo == -1 && !Node.IsInherentlySignalable())
	{
		++MergedNonSignalableHeads;
	}
	{
		TArray<FUpdateNodeBase*, TInlineAllocator<4>> DemotedHeads;
		for (FUpdateNodeBase* Dep : Deps.RunBefore)
		{
			if (!Dep->SubGraph || Dep->SubGraph->TransientIndex == INDEX_NONE ||
				Dep->IsInherentlySignalable() || DemotedHeads.Contains(Dep))
			{
				continue;
			}
			// No cross-source edges exist, so "other in-graph predecessor" within the dep's own
			// source graph is equivalent to within the merged graph.
			bool bHadOtherInGraphPred = false;
			for (FUpdateNodeBase* DepPred : Dep->Dependencies.RunAfter)
			{
				if (DepPred != &Node && DepPred->SubGraph == Dep->SubGraph)
				{
					bHadOtherInGraphPred = true;
					break;
				}
			}
			if (!bHadOtherInGraphPred)
			{
				DemotedHeads.Add(Dep);
				--MergedNonSignalableHeads;
			}
		}
	}

	const int32 InsertPos = WindowHi;
	FExecutionSubGraph* MergedGraph = TouchedSubGraphs[SortedGraphIndices[0]];

	// In-place merge: MergedGraph's block is the prefix of the merged order (D2 prefers the
	// largest unconstrained graph first, so the prefix is normally the big one). Its list
	// positions below InsertPos, its Nodes slots and its SignaledNode bits are all left
	// untouched: SignaledNode is indexed by SubGraphIndex, which list insertion never shifts
	// (SubGraphIndex == TopologicalIndex is not an invariant; window inserts already break it).
	// Only the secondary graphs' nodes are transferred; list positions are re-indexed from the
	// first transferred position (or InsertPos, when the new node lands inside the prefix).
	MergedGraph->UpdateNodeList.Reserve(TotalNodes + 1);
	MergedGraph->Nodes.Reserve(TotalNodes + 1);

	const int32 FirstTransferredPos = MergedGraph->UpdateNodeList.Num();

	bool bTransferredSignal = false;
	for (int32 k = 1; k < NumGraphs; ++k)
	{
		FExecutionSubGraph* Src = TouchedSubGraphs[SortedGraphIndices[k]];
		for (FUpdateNodeBase* GraphNode : Src->UpdateNodeList)
		{
			const int32 OldSubGraphIndex = GraphNode->SubGraphIndex;
			const bool bWasSignaled = OldSubGraphIndex < Src->SignaledNode.Num() && Src->SignaledNode[OldSubGraphIndex];
			bTransferredSignal |= bWasSignaled;

			GraphNode->SubGraph = MergedGraph;
			GraphNode->SubGraphIndex = MergedGraph->Nodes.Num();
			MergedGraph->Nodes.Add(GraphNode);
			MergedGraph->SignaledNode.Add(bWasSignaled);
			MergedGraph->GatedNode.Add(IsSignalGatedNode(*GraphNode));
			MergedGraph->UpdateNodeList.Add(GraphNode);
		}
	}

	MergedGraph->UpdateNodeList.Insert(&Node, InsertPos);
	Node.SubGraph = MergedGraph;
	Node.SubGraphIndex = MergedGraph->Nodes.Num();
	MergedGraph->Nodes.Add(&Node);
	MergedGraph->SignaledNode.Add(false);
	MergedGraph->GatedNode.Add(false);

	// The survivor's prefix below InsertPos is untouched, but transferred nodes carry their
	// source graph's TopologicalIndex and must always be re-indexed, even below InsertPos.
	for (int32 i = FMath::Min(InsertPos, FirstTransferredPos); i < MergedGraph->UpdateNodeList.Num(); ++i)
	{
		MergedGraph->UpdateNodeList[i]->TopologicalIndex = i;
	}

	MergedGraph->NumberOfNodes = MergedGraph->Nodes.Num();
	// Transferred bits can only add pending-signal state; the survivor's own state is untouched.
	MergedGraph->bIsSignaled = MergedGraph->bIsSignaled || bTransferredSignal;
	SetSuspendedNode(*MergedGraph, InheritedSuspendedNode);

	// Restore the transient stamps BEFORE the absorbed graphs are destroyed, then disarm the
	// scope guard (it would dereference freed graphs otherwise).
	for (FExecutionSubGraph* Touched : TouchedSubGraphs)
	{
		Touched->TransientIndex = INDEX_NONE;
	}

	for (int32 k = 1; k < NumGraphs; ++k)
	{
		FExecutionSubGraph* Absorbed = TouchedSubGraphs[SortedGraphIndices[k]];
		DestroySubGraph(Absorbed);
	}
	TouchedSubGraphs.Reset();

	// Targeted propagation: the merge adds no edges between the source graphs (their values are
	// already correct after D1), so the new node is the only change source.
	PropagateSignalabilityFromInsert(*MergedGraph, Node);
	MergedGraph->NumNonSignalableHeads = MergedNonSignalableHeads;
	ApplyGraphSignalability(*MergedGraph);

}

void FExecutionManager::ReOrderNodesAndBreakCycles()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::ReOrderNodesAndBreakCycles);

	// Materialise staging subgraphs that were never merged into a larger graph.
	// The Root auto-edge is still intact on these nodes, so Root's subgraph must also be
	// dirtied: AssignSubGraphs will re-flood from Root and pull the staged nodes in.
	bool bHasUnmergedStagingGraphs = false;
	if (bMayHaveStagingSubGraphs)
	{
		bMayHaveStagingSubGraphs = false;
		for (const TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
		{
			if (OwnedGraph->bStaging)
			{
				OwnedGraph->bStaging = false;
				MarkSubGraphDirty(*OwnedGraph);
				bHasUnmergedStagingGraphs = true;
			}
		}
	}
	if (bHasUnmergedStagingGraphs)
	{
		if (Root.IsConnected() && Root.UpdateNode->SubGraph)
		{
			MarkSubGraphDirty(*Root.UpdateNode->SubGraph);
		}
	}

	//@todo-ec investigate if we can isolate sections of the graph as "connection peninsulas" and do partial updates (phases with no outgoing connections would be a good 1st test) and concurrent update	if (bNeedReorder)
	if (bNeedReorder)
	{
		bool bDumpGraphs = false;

		// @todo-ec : Since we're doing SCC detection now, it's probably possible to skip this traversal
		AssignSubGraphs();

		// Build execution list for each Graph
		for (const TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
		{
			FExecutionSubGraph* Graph = OwnedGraph.Get();
			//@todo-ec : Various optimizations still possible here to avoid allocations of temp buffers everytime we need it
			// need to consider tradeoffs before deciding, it's also possible to do index compaction on the nodes

			// skip unmodified graphs
			if (!Graph->bNeedReorder)
			{
				continue;
			}

			TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::ReOrderNodesAndBreakCycles::SubGraph);

			Graph->UpdateNodeList.Empty();
			uint32 GraphNumberOfNodes = Graph->NumberOfNodes;

			TArray<FUpdateNodeBase*>	Nodes;
			Nodes.Init(nullptr, GraphNumberOfNodes);

			// Build adjacency list
			TArray<uint32>					NodeEdgesIndex;
			NodeEdgesIndex.Init(~0, GraphNumberOfNodes + 1);

			TArray<uint32>					Edges;	//@todo-ec : maintain a count of the number of edges so we can do 1 reserve, keep the memory allocated in-between calls? need to compare alloc cost VS algo cost before deciding

			auto InsertDependencies = [&NodeEdgesIndex, &Edges, &Nodes](FUpdateNodeBase& Node)
			{
				NodeEdgesIndex[Node.SubGraphIndex] = Edges.Num();
				Nodes[Node.SubGraphIndex] = &Node;

				//@todo-ec : Use ForAllOutgoing if we don't need to differentiate between signalable or not
				// Signal propagation edges are not ordering edges - they must not contribute graph edges.
				for (FUpdateNodeBase* ToNode : Node.Dependencies.RunBefore)
				{
					Edges.Add(ToNode->SubGraphIndex);
				}
			};


			TArray<FUpdateNodeBase*> HeadNodes;

			for (FUpdateNodeBase* Node : Graph->Nodes)
			{
				InsertDependencies(*Node);
				if (Node->Dependencies.RunAfter.Num() == 0)
					HeadNodes.Add(Node);
			}

			// TarjanDFS emits ReverseTSort which is reversed into UpdateNodeList, so the last
			// visited head lands at UpdateNodeList[0]. Keep any stand-alone continuation head
			// last so it is always first in UpdateNodeList regardless of flood-fill seed order.
			for (int32 i = 0; i < HeadNodes.Num() - 1; ++i)
			{
				if (HeadNodes[i]->Type == FUpdateNodeBase::Continuation && static_cast<FContinuationNode*>(HeadNodes[i])->bStandAlone)
				{
					Swap(HeadNodes[i], HeadNodes.Last());
					break;
				}
			}

			// sentinel value to avoid boundary condition
			NodeEdgesIndex[GraphNumberOfNodes] = Edges.Num();


			// Try to find strongly connected components algorithm (Tarjan's algorithmm )
			TArray<uint32>		Discovery;
			TArray<uint32>		Lowest;
			TArray<uint32>		NodeStack;
			TBitArray			OnStack;

			Discovery.Init(UINT32_MAX, GraphNumberOfNodes);
			Lowest.Init(UINT32_MAX, GraphNumberOfNodes);
			OnStack.Init(false, GraphNumberOfNodes);
			NodeStack.Reserve(GraphNumberOfNodes);

			uint32	VisitOrder = 0;

			auto ForAllEdges = [&NodeEdgesIndex, &Edges](uint32 NodeIndex, const auto& Callback)
			{
				uint32 NbEdges = NodeEdgesIndex[NodeIndex + 1] - NodeEdgesIndex[NodeIndex];
				uint32 BaseEdgeIndex = NodeEdgesIndex[NodeIndex];

				// Go through edges backwards to maintain execution order similar to registration order
				for (int32 i = NbEdges-1; i >= 0 ; i--)
				{
					uint32 ToEdge = Edges[i + BaseEdgeIndex];
					Callback(ToEdge);
				}
			};

			TArray<uint32>	SCCs;
			TArray<uint32>	ReverseTSort;

			auto TarjanDFS = [&ForAllEdges, &Discovery, &Lowest, &OnStack, &NodeStack, &VisitOrder, &ReverseTSort, &SCCs](const auto& DFSFn, uint32 NodeIndex) -> void
			{
				Discovery[NodeIndex] = VisitOrder;
				Lowest[NodeIndex] = VisitOrder;
				VisitOrder++;

				OnStack[NodeIndex] = true;
				NodeStack.Push(NodeIndex);

				ForAllEdges(NodeIndex, [&DFSFn, &Discovery, &Lowest, &OnStack, NodeIndex](uint32 ToNodeIndex)
				{
					if (Discovery[ToNodeIndex] == UINT32_MAX)
					{
						DFSFn(DFSFn, ToNodeIndex);

						Lowest[NodeIndex] = FMath::Min(Lowest[NodeIndex], Lowest[ToNodeIndex]);
					}
					else if (OnStack[ToNodeIndex])
					{
						Lowest[NodeIndex]= FMath::Min(Lowest[NodeIndex], Discovery[ToNodeIndex]);
					}
				});

				if (Lowest[NodeIndex] == Discovery[NodeIndex])
				{
					ReverseTSort.Add(UINT32_MAX);
					uint32 Index = 0;

					if (NodeStack.Top() != NodeIndex)
					{
						SCCs.Add(ReverseTSort.Num());
					}

					while (NodeStack.Top() != NodeIndex)
					{
						Index = NodeStack.Pop();
						OnStack[Index] = false;
						ReverseTSort.Add(Index);
					}

					Index = NodeStack.Pop();
					check (Index == NodeIndex);
					OnStack[Index] = false;
					ReverseTSort.Add(Index);
				}
			};

			// Start from head nodes for a more intuitive update order (registration order),
			// then sweep anything the head-seeded pass could not reach (e.g. a cycle with no
			// upstream head): every node must be indexed and every cycle detected before the
			// graph is marked clean.
			for (FUpdateNodeBase* Node : HeadNodes)
			{
				uint32 NodeIndex = Node->SubGraphIndex;

				if (Discovery[NodeIndex] == UINT32_MAX)
				{
					TarjanDFS(TarjanDFS, NodeIndex);
				}
			}
			for (uint32 NodeIndex = 0; NodeIndex < GraphNumberOfNodes; NodeIndex++)
			{
				if (Discovery[NodeIndex] == UINT32_MAX)
				{
					TarjanDFS(TarjanDFS, NodeIndex);
				}
			}

			for (uint32 SCCNodeIndex : SCCs)
			{
				bDumpGraphs = true;

				UE_LOGF(LogExecutionManager, Error, "Cycle detected in Updates");

				//@todo-ec : Identify which mechanism we desire for this reporting which node in the graph causes the cycle
				// Callstack of registration? Human readable name for the invoke target? User supplied name?
				// Have to consisder we'll heavily interact with verse so the actual mechanism should play nice
				// with this
				//
				// Having an actual user suplied name per node would be greatly benificial for profiling/debugging
				uint32 CycleNodeIndex = SCCNodeIndex;

				while ((uint32)ReverseTSort.Num() > CycleNodeIndex && ReverseTSort[CycleNodeIndex] != UINT32_MAX)
				{
					// Identify the node causing the cycle
					FUpdateNodeBase* Node = Nodes[ReverseTSort[CycleNodeIndex]];

					UE_LOGF(LogExecutionManager, Log, "Node %ls (%p) is in a cycle", *Node->GetName(), Node);
					CycleNodeIndex++;
				}

			}

			// Reverse iterate through list to produce the topological sort.
			// UINT32_MAX is a Tarjan SCC group delimiter, never a real node index (valid indices
			// are 0..GraphNumberOfNodes-1). The two DFS passes above visit every node, so after
			// this loop no node in the rebuilt subgraph carries INDEX_NONE.
			for (int Index = ReverseTSort.Num()-1; Index >= 0; Index--)
			{
				if (ReverseTSort[Index] != UINT32_MAX)
				{
					int32 NodeListIndex = Graph->UpdateNodeList.Add(Nodes[ReverseTSort[Index]]);
					Graph->UpdateNodeList[NodeListIndex]->TopologicalIndex = NodeListIndex;
				}
			}

#if DO_CHECK
			// Validate stand alone continuations: their generated graph must start with them so that
			// Continue can enter the graph at any time in the frame
			for (FUpdateNodeBase* Node : Graph->UpdateNodeList)
			{
				if (Node->Type == FUpdateNodeBase::Continuation && ((FContinuationNode*)Node)->bStandAlone)
				{
					checkf(Graph->UpdateNodeList[0] == Node, TEXT("Stand alone continuation '%s' must be the first node of its graph, another node is linked ahead of it through an ordering dependency"), *((FContinuationNode*)Node)->Name.ToString());
				}
			}
#endif

			UpdateGraphSignalability(*Graph, &HeadNodes);
			PropagateSignalability(*Graph);

			Graph->bNeedReorder = false;

		}

		if ((bDumpGraphs && GDumpExecutionGraphsOnCycleDetection) || GDumpExecutionGraphs)
		{
			DumpGraphs();
		}
		if (GDumpExecutionState)
		{
			DumpState();
		}

	}

	bNeedReorder = false;
}

void FExecutionManager::ExecutePendingOperations()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Execute::ExecutePending);

	while (!PendingOperations.IsEmpty())
	{
		TArray<TFunction<void()>> CurrentlyPending = MoveTemp(PendingOperations);

		for (TFunction<void()>& Op : CurrentlyPending)
		{
			Op();
			ConditionalValidate();
		}
	}

	// Ops queued during the drain were consumed by the loop above; the bulk-drain heuristic only
	// cares about what is still pending for the NEXT drain.
	NumPendingInsertOps = 0;
	NumPendingUnregisterOps = 0;
}

void FExecutionManager::SetSuspendedNode(FExecutionSubGraph& Graph, FUpdateNodeBase* Node)
{
	if (Node && !Graph.SuspendedNode)
	{
		++NumSuspendedGraphs;
	}
	else if (!Node && Graph.SuspendedNode)
	{
		--NumSuspendedGraphs;
	}

	Graph.SuspendedNode = Node;
}

FExecutionSubGraph* FExecutionManager::AddSubGraph(TUniquePtr<FExecutionSubGraph> NewGraph)
{
	FExecutionSubGraph* Graph = NewGraph.Get();
	checkf(Graph && Graph->ArrayIndex == INDEX_NONE, TEXT("SubGraph %p is already registered at ArrayIndex %d"), Graph, Graph ? Graph->ArrayIndex : INDEX_NONE);
	Graph->ArrayIndex = SubGraphs.Add(MoveTemp(NewGraph));
	return Graph;
}

void FExecutionManager::AddToSignaledGraphs(FExecutionSubGraph& Graph)
{
	if (Graph.SignaledGraphIndex == INDEX_NONE)
	{
		checkSlow(SignaledGraphs.Find(&Graph) == INDEX_NONE);
		Graph.SignaledGraphIndex = SignaledGraphs.Add(&Graph);
	}
}

void FExecutionManager::RemoveFromSignaledGraphs(FExecutionSubGraph& Graph)
{
	const int32 Index = Graph.SignaledGraphIndex;
	if (Index != INDEX_NONE)
	{
		checkf(SignaledGraphs.IsValidIndex(Index) && SignaledGraphs[Index] == &Graph,
			TEXT("SubGraph %p has stale SignaledGraphIndex %d (SignaledGraphs.Num()=%d)"), &Graph, Index, SignaledGraphs.Num());
		SignaledGraphs.RemoveAtSwap(Index, EAllowShrinking::No);
		if (Index < SignaledGraphs.Num())
		{
			SignaledGraphs[Index]->SignaledGraphIndex = Index;
		}
		Graph.SignaledGraphIndex = INDEX_NONE;
	}
}

void FExecutionManager::AddToNonSignalableGraphs(FExecutionSubGraph& Graph)
{
	if (Graph.NonSignalableGraphIndex == INDEX_NONE)
	{
		checkSlow(NonSignalableGraphs.Find(&Graph) == INDEX_NONE);
		Graph.NonSignalableGraphIndex = NonSignalableGraphs.Add(&Graph);
	}
}

void FExecutionManager::RemoveFromNonSignalableGraphs(FExecutionSubGraph& Graph)
{
	const int32 Index = Graph.NonSignalableGraphIndex;
	if (Index != INDEX_NONE)
	{
		checkf(NonSignalableGraphs.IsValidIndex(Index) && NonSignalableGraphs[Index] == &Graph,
			TEXT("SubGraph %p has stale NonSignalableGraphIndex %d (NonSignalableGraphs.Num()=%d)"), &Graph, Index, NonSignalableGraphs.Num());
		NonSignalableGraphs.RemoveAtSwap(Index, EAllowShrinking::No);
		if (Index < NonSignalableGraphs.Num())
		{
			NonSignalableGraphs[Index]->NonSignalableGraphIndex = Index;
		}
		Graph.NonSignalableGraphIndex = INDEX_NONE;
	}
}

void FExecutionManager::AddUnassignedNode(FUpdateNodeBase& Node)
{
	if (Node.UnassignedIndex == INDEX_NONE)
	{
		checkSlow(UnassignedNodes.Find(&Node) == INDEX_NONE);
		Node.UnassignedIndex = UnassignedNodes.Add(&Node);
	}
}

void FExecutionManager::RemoveUnassignedNode(FUpdateNodeBase& Node)
{
	const int32 Index = Node.UnassignedIndex;
	if (Index != INDEX_NONE)
	{
		checkf(UnassignedNodes.IsValidIndex(Index) && UnassignedNodes[Index] == &Node,
			TEXT("Node %s has stale UnassignedIndex %d (UnassignedNodes.Num()=%d)"), *Node.GetName(), Index, UnassignedNodes.Num());
		UnassignedNodes.RemoveAtSwap(Index, EAllowShrinking::No);
		if (Index < UnassignedNodes.Num())
		{
			UnassignedNodes[Index]->UnassignedIndex = Index;
		}
		Node.UnassignedIndex = INDEX_NONE;
	}
}

void FExecutionManager::DestroySubGraph(FExecutionSubGraph* Graph)
{
	// Scrub run-list aliases and settle the suspension before the owning TUniquePtr releases.
	RemoveFromSignaledGraphs(*Graph);
	RemoveFromNonSignalableGraphs(*Graph);
	SetSuspendedNode(*Graph, nullptr);

	const int32 Index = Graph->ArrayIndex;
	checkf(SubGraphs.IsValidIndex(Index) && SubGraphs[Index].Get() == Graph,
		TEXT("SubGraph %p has stale ArrayIndex %d (SubGraphs.Num()=%d)"), Graph, Index, SubGraphs.Num());
	Graph->ArrayIndex = INDEX_NONE;
	SubGraphs.RemoveAtSwap(Index, EAllowShrinking::No);
	if (Index < SubGraphs.Num())
	{
		SubGraphs[Index]->ArrayIndex = Index;
	}
}

#if DO_CHECK
void FExecutionManager::ValidateSuspendedGraphCount() const
{
	int32 ActualCount = 0;
	for (const TUniquePtr<FExecutionSubGraph>& SubGraph : SubGraphs)
	{
		if (SubGraph->SuspendedNode)
		{
			++ActualCount;
		}
	}

	checkf(ActualCount == NumSuspendedGraphs, TEXT("NumSuspendedGraphs is %d but %d subgraphs are suspended"), NumSuspendedGraphs, ActualCount);
}
#endif

bool FExecutionManager::RunGraph(FExecutionSubGraph& Graph, FUpdateNodeBase* FromNode, float DT)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Execute::RunGraph);

	checkf(!FromNode || FromNode->Type == FUpdateNodeBase::Continuation, TEXT("Expected to continue from a continuation node"));
	checkf(Graph.SuspendedNode == FromNode, TEXT("There is a mismatch in the continuation logic"));
	TGuardValue<bool>	Executing(bIsExecuting, true);
	TGuardValue<bool>	Running(Graph.bIsRunning, true);

	// A run from the head of a graph that opens with a continuation stops there before any visit: no mask to build
	if (!FromNode && !Graph.UpdateNodeList.IsEmpty() && Graph.UpdateNodeList[0]->Type == FUpdateNodeBase::Continuation)
	{
		SetSuspendedNode(Graph, Graph.UpdateNodeList[0]);
		return false;
	}

	// One node of either walk below, continuations excepted (the walks suspend on those themselves):
	// a due node consumes its signal, runs, and signals its in-graph dependents.
	// While a scheduled-node mask is published (see below), a node that runs must be in it: a tautology for the
	// optimized walk, whose cursor only lands on set bits, and the comparison of OptimizedGraphRun 2, where the
	// full walk runs against the mask the optimized walk would have followed.
	auto VisitNode = [this, &Graph, DT](FUpdateNodeBase* Node)
	{
		// An unregistered node lingers in UpdateNodeList until the next rebuild or removal
		// compaction; its callback must not run anymore
		if (Node->bPendingRemove)
		{
			return;
		}

		if (!Node->bIsSignalable || Graph.SignaledNode[Node->SubGraphIndex])
		{
			checkf(!Graph.ScheduledNodeMask || (*Graph.ScheduledNodeMask)[Node->TopologicalIndex],
				TEXT("'%s' runs but the optimized walk would have skipped it: gated, not signaled and not scheduled mid-run"), *Node->GetName());

			// Consume the node's signal at its check: a signal raised later in the run (past this
			// consume point) stays on the node and is consumed at the next frame's run
			Graph.SignaledNode[Node->SubGraphIndex] = false;

			UE_EXEC_CAPTURE_SCOPED(OnNodeExeStart(Node->Index), OnNodeExeEnd(Node->Index));
			if (Node->Type == FUpdateNodeBase::GraphLink)
			{
				// Run the linked stand alone graph inline before proceeding with this graph
				RunLinkedGraph(*(FGraphLinkNode*)Node, DT);
			}
			else
			{
				Node->Run(DT);
#if CSV_PROFILER_STATS
				if (Node->Type == FUpdateNodeBase::Function || Node->Type == FUpdateNodeBase::Object)
				{
					++RunCounters.NodeRuns;
					if (!Node->bIsSignalable)
					{
						++RunCounters.UnconditionalNodeRuns;
					}
				}
#endif // CSV_PROFILER_STATS
			}

			if (Node->bIsSignalable)
			{
				// auto signal nodes staged to run after that were not initially signalable
				for (FUpdateNodeBase* DependantNode : Node->Dependencies.RunBefore)
				{
					// Dependents wired at registration can still be awaiting placement (not in
					// any graph yet); their SubGraphIndex is not valid for
					// this graph's bitset. They become runnable at the next Execute's drain instead.
					if (DependantNode->SubGraph != &Graph)
					{
						continue;
					}
					// A dependent that was not signalable, or not placed, when the signal was raised receives it here,
					// and only here: PropagateSignal's cascade skips both, and placement never copies a predecessor's pending bit.
					// The dependent runs after this node, so the optimized walk's cursor still finds the bit ahead of it,
					// as for a mid-run signal (see PropagateSignal).
					SetNodeSignaled(Graph, *DependantNode);
				}
			}
		}
	};

	// The full walk dereferences every node of the run order to find the ones that run.
	// The optimized walk visits only the signaled nodes and the nodes that are not gated: it maps their
	// SubGraphIndex-keyed bits into a run-ordered mask of scheduled nodes, one dereference per scheduled node on top
	// of its visit, and jumps between the set positions, so the idle gated nodes are never touched.
	// Signals raised during the run schedule their node ahead of the cursor (see SetNodeSignaled).
	// Behind the cursor they stay on the node for the next run, as in the full walk.
	// The compared walk of OptimizedGraphRun 2 builds and publishes the same mask, then runs the full walk, so every
	// node that runs or suspends the run is checked against it (see VisitNode and the full walk's continuation branch).
	enum class EGraphWalk : uint8
	{
		Full,
		Optimized,
		Compared
	};
	// Dirty graphs rebuild before their bitsets can be trusted: they take the full walk
	auto SelectGraphWalk = [&Graph, FromNode]() -> EGraphWalk
	{
		if (Graph.bNeedReorder || GOptimizedGraphRun == 0)
		{
			return EGraphWalk::Full;
		}
		// Bitsets that do not cover the run order, or a continuation off its position, cannot drive the run
		const int32 NumNodes = Graph.UpdateNodeList.Num();
		if (!ensureMsgf(Graph.SignaledNode.Num() == NumNodes && Graph.GatedNode.Num() == NumNodes && Graph.Nodes.Num() == NumNodes,
			TEXT("Bitsets of %d signaled and %d gated bits over %d nodes do not cover the %d nodes in run order"), Graph.SignaledNode.Num(), Graph.GatedNode.Num(), Graph.Nodes.Num(), NumNodes))
		{
			return EGraphWalk::Full;
		}
		if (!ensureMsgf(!FromNode || (Graph.UpdateNodeList.IsValidIndex(FromNode->TopologicalIndex) && Graph.UpdateNodeList[FromNode->TopologicalIndex] == FromNode),
			TEXT("Continuation '%s' is not at its position in the graph's run order"), *FromNode->GetName()))
		{
			return EGraphWalk::Full;
		}
		switch (GOptimizedGraphRun)
		{
		case 1:
			return EGraphWalk::Optimized;
		case 2:
			return DO_CHECK ? EGraphWalk::Compared : EGraphWalk::Full;
		default:
			return EGraphWalk::Full;
		}
	};

	const EGraphWalk Walk = SelectGraphWalk();
	TBitArray<TInlineAllocator<256>> ScheduledNodes;
	if (Walk != EGraphWalk::Full)
	{
		ScheduledNodes.Init(false, Graph.UpdateNodeList.Num());
		for (int32 Index = Graph.GatedNode.Find(false); Index != INDEX_NONE; Index = Graph.GatedNode.FindFrom(false, Index + 1))
		{
			ScheduledNodes[Graph.Nodes[Index]->TopologicalIndex] = true;
		}
		for (TConstSetBitIterator<> It(Graph.SignaledNode); It; ++It)
		{
			ScheduledNodes[Graph.Nodes[It.GetIndex()]->TopologicalIndex] = true;
		}
	}

	TGuardValue<TBitArray<TInlineAllocator<256>>*> PublishedScheduledNodes(Graph.ScheduledNodeMask, Walk != EGraphWalk::Full ? &ScheduledNodes : nullptr);

	if (Walk == EGraphWalk::Optimized)
	{
		int32 IndexToVisit = FromNode ? FromNode->TopologicalIndex : ScheduledNodes.Find(true);
		while (IndexToVisit != INDEX_NONE)
		{
			FUpdateNodeBase* Node = Graph.UpdateNodeList[IndexToVisit];
			if (FromNode)
			{
				FromNode = nullptr;
				SetSuspendedNode(Graph, nullptr);
			}
			else if (Node->Type == FUpdateNodeBase::Continuation)
			{
				SetSuspendedNode(Graph, Node);
				return false;
			}
			VisitNode(Node);
			// Looked up after the visit, so the bits it set ahead are found
			IndexToVisit = ScheduledNodes.FindFrom(true, IndexToVisit + 1);
		}
		return true;
	}

	for (FUpdateNodeBase* Node : Graph.UpdateNodeList)
	{
		// Restart execution at specified node if any
		if(FromNode)
		{
			if(FromNode != Node)
			{
				continue;
			}
			FromNode = nullptr;
			SetSuspendedNode(Graph, nullptr);
		}
		else if (Node->Type == FUpdateNodeBase::Continuation)
		{
			checkf(!Graph.ScheduledNodeMask || (*Graph.ScheduledNodeMask)[Node->TopologicalIndex],
				TEXT("'%s' suspends the run but the optimized walk would have skipped it: its gated bit is set"), *Node->GetName());
			SetSuspendedNode(Graph, Node);
			return false;
		}

		VisitNode(Node);
	}

	return true;
}

void FExecutionManager::RunLinkedGraph(FGraphLinkNode& LinkNode, float DT)
{
	// IsActive: a stale link whose target's pool slot was released (and possibly recycled) must
	// never run whatever node occupies the slot now
	if (!LinkNode.LinkedContinuation.IsActive() || !LinkNode.LinkedContinuation.UpdateNode)
	{
		// Only reachable when the linked continuation was unregistered while this link stayed
		// scheduled: a teardown-order bug
		UE_LOGF(LogExecutionManager, Warning, "Graph link '%ls' skipped: its linked continuation is gone", *LinkNode.Name.ToString());
		return;
	}

	RunStandAloneGraphInternal(*LinkNode.LinkedContinuation.UpdateNode, *LinkNode.Name.ToString(), DT);
}

void FExecutionManager::RunStandAloneGraph(const FUpdateConnector& StandAloneContinuation, float DT)
{
	checkf(StandAloneContinuation.UpdateNode, TEXT("Expecting a registered continuation connector"));
	RunStandAloneGraphInternal(*StandAloneContinuation.UpdateNode, *StandAloneContinuation.UpdateNode->GetName(), DT);
}

// Runs the stand alone graph behind the continuation inline, with no deferred signal delivery and no signaled graph
// flush: the graph run a link or an on-demand run performs must not touch the frame's pending signals (see Continue).
void FExecutionManager::RunStandAloneGraphInternal(FUpdateNodeBase& ContinuationNode, const TCHAR* CallerName, float DT)
{
	if (ContinuationNode.bPendingRemove || !ContinuationNode.SubGraph || ContinuationNode.SubGraph->bStaging)
	{
		// Graph not built/materialised yet (or its continuation is mid-unregister), nothing to run;
		// a staging graph has no UpdateNodeList and cannot take a suspension
		return;
	}

	checkf(ContinuationNode.Type == FUpdateNodeBase::Continuation && ((FContinuationNode&)ContinuationNode).bStandAlone, TEXT("'%s': only stand alone continuations can be run inline"), CallerName);

	FExecutionSubGraph* Graph = ContinuationNode.SubGraph;
	checkf(!Graph->bIsRunning, TEXT("'%s' would re-enter a graph that is already running (self or cyclic link)"), CallerName);
	checkf(!Graph->bIsSignalable, TEXT("Not expecting a stand alone graph to be signalable"));

	// Enter the stand alone graph like Continue would
	if (!Graph->SuspendedNode)
	{
		SetSuspendedNode(*Graph, &ContinuationNode);
	}

	if (Graph->SuspendedNode == &ContinuationNode)
	{
		if (!RunGraph(*Graph, &ContinuationNode, DT))
		{
			// Suspended mid-run on an inner continuation; the suspension survives for an explicit
			// Continue but the caller does not wait for it
			UE_LOGF(LogExecutionManager, Log, "'%ls': the stand alone graph suspended mid-run and awaits an explicit Continue", CallerName);
		}
	}
	else
	{
		// Suspended on another node (e.g. a second link into the same graph already fired this
		// frame): the graph does not run through this call
		UE_LOGF(LogExecutionManager, Log, "'%ls' skipped: the stand alone graph is suspended elsewhere", CallerName);
	}
}

#if CSV_PROFILER_STATS
void FExecutionManager::EmitRunCounters()
{
	CSV_CUSTOM_STAT(SceneGraphExecution, NodeRuns, RunCounters.NodeRuns, ECsvCustomStatOp::Accumulate);
	CSV_CUSTOM_STAT(SceneGraphExecution, UnconditionalNodeRuns, RunCounters.UnconditionalNodeRuns, ECsvCustomStatOp::Accumulate);
	CSV_CUSTOM_STAT(SceneGraphExecution, SignalCalls, RunCounters.SignalCalls, ECsvCustomStatOp::Accumulate);
	RunCounters = {};
}
#endif

bool FExecutionManager::Execute(float DT)
{
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(ExecutionManager);
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Execute);
	UE_EXEC_CAPTURE_SCOPED(OnExecuteStart(DT), OnExecuteEnd());
#if CSV_PROFILER_STATS
	ON_SCOPE_EXIT { EmitRunCounters(); };
#endif

	if (PendingOperations.Num())
	{
		// Bulk-drain fallback: past a threshold, N per-op incremental inserts (each touching
		// graph lists and paying merge costs) exceed the price of one full rebuild and produce a
		// bigger frame spike. Dirty everything up front so each drained insert short-circuits in
		// O(1) (see TryIncrementalInsert), and let the single ReOrderNodesAndBreakCycles below
		// rebuild once: the well-tested bIncrementalInsert=0 behavior, for one frame.
		const bool bBulkDrain = bIncrementalInsert && GBulkInsertThreshold > 0 &&
			NumPendingInsertOps > FMath::Max(GBulkInsertThreshold, (int32)(GBulkInsertFraction * (float)NumLiveNodes));
		if (bBulkDrain)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Execute::BulkDrainFallback);
			UE_LOGF(LogExecutionManager, Verbose, "Execute: bulk-drain fallback (%d pending inserts, %d pending unregisters, %d live nodes)",
				NumPendingInsertOps, NumPendingUnregisterOps, NumLiveNodes);
			for (TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
			{
				MarkSubGraphDirty(*OwnedGraph);
			}
			bNeedReorder = true;
		}

		TGuardValue<bool> Guard(bAllowContinuationReorders, true);
		TGuardValue<bool> BulkGuard(bBulkDrainActive, bBulkDrain);
		ExecutePendingOperations();
	}
	FlushPendingRemovals();

	ReOrderNodesAndBreakCycles();

	// Per-frame probe, not a fence: graphs are still destroyed after this point. Runs here because
	// SubGraphs is freshly rebuilt and null-free.
	checkCode(ValidateSuspendedGraphCount());

	// @todo-ec : add support for interval management
	// @todo-ec : add support for multithreaded execution

	// Delivers the signals deferred for nodes awaiting placement, at step 1 by default so no graph runs ahead of them.
	auto DeliverDeferredSignals = [this]()
	{
		if (!SignaledConnectors.IsEmpty())
		{
			TArray<FUpdateConnectorWeak> ConnectorsToSignal(MoveTemp(SignaledConnectors));
			// The container was moved out wholesale, so reset every back-index up front before re-signaling.
			// Still-unplaced nodes re-defer and receive fresh slots.
			for (FUpdateConnector& Connector : ConnectorsToSignal)
			{
				if (Connector.UpdateNode)
				{
					Connector.UpdateNode->DeferredSignalIndex = INDEX_NONE;
				}
			}
			for (FUpdateConnector& Connector : ConnectorsToSignal)
			{
				Signal(Connector);
			}
		}
	};
	const bool bDeliverDeferredSignalsBeforeGraphs = !!GDeliverDeferredSignalsBeforeGraphs;

	// 1. Deliver the deferred signals
	if (bDeliverDeferredSignalsBeforeGraphs)
	{
		DeliverDeferredSignals();
	}

	bool bAllGraphHaveFinishExecuting = true;

	// 2. Execute the non signalable graphs
	for (FExecutionSubGraph* Graph : NonSignalableGraphs)
	{
		checkf(Graph, TEXT("Expecting a valid graph"));
		checkf(!Graph->bIsSignalable, TEXT("Not expecting a signalable graph in the non signalable list"));

		// If graph was suspended, discard it as users did not resume it but the frame was restarted
		if (Graph->SuspendedNode)
		{
			UE_LOGF(LogExecutionManager, Verbose, "Execute: discarding unresumed suspension at '%ls' (graph restarted)", *Graph->SuspendedNode->GetName());
			SetSuspendedNode(*Graph, nullptr);
		}

		bAllGraphHaveFinishExecuting &= RunGraph(*Graph, nullptr, DT);
	}

	// Fallback delivery point (EntityFrameWork.Execution.DeliverDeferredSignalsBeforeGraphs=0)
	if (!bDeliverDeferredSignalsBeforeGraphs)
	{
		DeliverDeferredSignals();
	}

	// 3. Now execute any signaled graphs. Continue refuses re-entry while this drain is live
	// (see bFlushingSignaledGraphs). Compact survivors in place in O(N) instead of calling
	// RemoveCurrent() per element, while still visiting graphs newly appended by PropagateSignal.
	TGuardValue<bool> FlushGuard(bFlushingSignaledGraphs, true);
	TArray<FExecutionSubGraph*, TInlineAllocator<4>> KeptSignaledGraphs;
	int32 WriteIdx = 0;
	for (int32 ReadIdx = 0; ReadIdx < SignaledGraphs.Num(); ++ReadIdx)
	{
		FExecutionSubGraph* Graph = SignaledGraphs[ReadIdx];
		// Clear slot and back-index before running so a later graph re-signaling a completed
		// graph sees SignaledGraphIndex == INDEX_NONE and no stale entry in SignaledGraphs.
		SignaledGraphs[ReadIdx] = nullptr;
		checkf(Graph, TEXT("Expecting a valid graph"));
		Graph->SignaledGraphIndex = INDEX_NONE;
		checkf(Graph->bIsSignalable, TEXT("Not expecting a non signalable graph in the signaled list"));
		checkf(!Graph->SuspendedNode, TEXT("Not expecting any suspended graph at this stage of the execution"));

		if (RunGraph(*Graph, /*FromNode*/nullptr, DT))
		{
			SetSuspendedNode(*Graph, nullptr);
			if (Graph->SignaledNode.Find(true) != INDEX_NONE)
			{
				// Signals raised during the run past their node's consume point are kept: requeue
				// the graph after the drain so they are consumed at the next frame's run
				KeptSignaledGraphs.Add(Graph);
			}
			else
			{
				Graph->bIsSignaled = false;
			}
		}
		else
		{
			Graph->SignaledGraphIndex = WriteIdx;
			SignaledGraphs[WriteIdx++] = Graph;
			bAllGraphHaveFinishExecuting = false;
		}
	}
	SignaledGraphs.SetNum(WriteIdx, EAllowShrinking::No);

	if (bAllGraphHaveFinishExecuting)
	{
		checkf(SignaledGraphs.IsEmpty(), TEXT("Expecting all signaled graphs to be executed"));
	}

	// Requeued for the next frame: the next drain's subgraph destruction scrubs this list,
	// so kept graphs must already be back in it
	for (FExecutionSubGraph* KeptGraph : KeptSignaledGraphs)
	{
		AddToSignaledGraphs(*KeptGraph);
	}

	return bAllGraphHaveFinishExecuting;
}

bool FExecutionManager::CanBeContinued(const FUpdateConnector& FromConnector)
{
	FUpdateNodeBase* FromNode = FromConnector.UpdateNode;
	checkf(FromNode, TEXT("Expecting a update node to continue on"));
	checkf(FromNode->Type == FUpdateNodeBase::Continuation, TEXT("Expecting a continuation update node to continue on"));

	const FExecutionSubGraph* FromGraph = FromNode->SubGraph;

	if (FromGraph && !FromGraph->bIsSignalable && !FromGraph->bStaging && !FromGraph->bIsRunning)
	{
		if (FromGraph->SuspendedNode)
		{
			return FromGraph->SuspendedNode == FromNode;
		}

		// The graph is not suspended: only its first node can (re)enter it, at any time in the
		// frame. Declared stand alone continuations are validated to be that first node; an
		// undeclared continuation that happens to head its graph re-enters it the same way.
		return FromGraph->UpdateNodeList.Num() > 0 && FromGraph->UpdateNodeList[0] == FromNode;
	}

	return false;
}

bool FExecutionManager::ContinuationIsEmpty(const FUpdateConnector& FromConnector)
{
	FUpdateNodeBase* FromNode = FromConnector.UpdateNode;
	checkf(FromNode, TEXT("Expecting a update node to continue on"));

	const FExecutionSubGraph* FromGraph = FromNode->SubGraph;
	if (!FromGraph)
	{
		// Nothing to continue, not bounded to any subgraph yet
		return true;
	}

	if (!FromGraph->bIsSignalable)
	{
		bool bConnectorNodeFound = false;

		// find the continuation node in the execution list for FromGraph
		for (FUpdateNodeBase* Node : FromGraph->UpdateNodeList)
		{
			if (!bConnectorNodeFound && Node == FromNode)
			{
				bConnectorNodeFound = true;
			}
			else if (bConnectorNodeFound)
			{
				switch(Node->Type)
				{
					case FUpdateNodeBase::Continuation:
					{
						return true;
					}
					case FUpdateNodeBase::Sync:
					{
						// ok to skip those we can continue
						break;
					}
					case FUpdateNodeBase::GraphLink:
					{
						// runs another stand alone graph inline; not window-owned work
						break;
					}
					default:
					{
						return false;
					}
				}
			}
		}

		// reached end of graph, ok to skip continuation
		return true;
	}

	return false;
}

void FExecutionManager::DeclareDrawnAfter(const FUpdateConnector& Node, const FUpdateConnector& PrecedingNode)
{
	checkf(Node.UpdateNode && PrecedingNode.UpdateNode, TEXT("Expecting two registered connectors to declare a dump ordering"));

	DropLapsedDumpDeclarations();
	DrawnAfterEdges.Add(FDrawnAfterEdge{ Node, PrecedingNode });
}

void FExecutionManager::DeclareWindow(FName Name, const FUpdateConnector& Begin, const FUpdateConnector& End)
{
	checkf(Begin.UpdateNode && End.UpdateNode, TEXT("Expecting two registered connectors to declare a dump window"));

	DropLapsedDumpDeclarations();
	DeclaredWindows.Add(FDeclaredWindow{ Name, Begin, End });
}

void FExecutionManager::DeclareGroup(FName Name, const FString& Detail, TConstArrayView<FUpdateConnectorWeak> Nodes)
{
	checkf(!Nodes.IsEmpty(), TEXT("Expecting at least one connector to declare a dump group"));
	for (const FUpdateConnectorWeak& Node : Nodes)
	{
		checkf(Node.UpdateNode, TEXT("Expecting registered connectors to declare a dump group"));
	}

	DropLapsedDumpDeclarations();
	DeclaredGroups.Add(FDeclaredGroup{ Name, Detail, TArray<FUpdateConnectorWeak>(Nodes) });
}

void FExecutionManager::DropLapsedDumpDeclarations()
{
	// A released (and possibly recycled) node is no longer live for the connector that named it
	DrawnAfterEdges.RemoveAllSwap([](const FDrawnAfterEdge& Edge) { return !Edge.Node.IsActive() || !Edge.PrecedingNode.IsActive(); });
	DeclaredWindows.RemoveAllSwap([](const FDeclaredWindow& Window) { return !Window.Begin.IsActive() || !Window.End.IsActive(); });
	DeclaredGroups.RemoveAllSwap([](const FDeclaredGroup& Group) { return Group.Nodes.ContainsByPredicate([](const FUpdateConnectorWeak& Node) { return !Node.IsActive(); }); });
}

SIZE_T FExecutionManager::GetAllocatedSize() const
{
	SIZE_T AllocatedSize = sizeof(FExecutionManager) +
		SubGraphs.GetAllocatedSize() +
		SignaledGraphs.GetAllocatedSize() +
		NonSignalableGraphs.GetAllocatedSize() +
		UnassignedNodes.GetAllocatedSize() +
		SignaledConnectors.GetAllocatedSize() +
		PendingOperations.GetAllocatedSize() +
		PendingRemovals.GetAllocatedSize() +
		ObjectUpdateNodes.GetAllocatedSize() +
		IndexPool.GetAllocatedSize() +
		UObjectUpdateNodes.GetAllocatedSize() +
		UpdateNodes.GetAllocatedSize() +
		SyncNodes.GetAllocatedSize() +
		ContinuationNodes.GetAllocatedSize() +
		GraphLinkNodes.GetAllocatedSize() +
		DrawnAfterEdges.GetAllocatedSize() +
		DeclaredWindows.GetAllocatedSize() +
		DeclaredGroups.GetAllocatedSize();

	for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
	{
		AllocatedSize += (sizeof(FExecutionSubGraph) + Graph->Nodes.GetAllocatedSize() + Graph->UpdateNodeList.GetAllocatedSize() + Graph->SignaledNode.GetAllocatedSize() + Graph->GatedNode.GetAllocatedSize());
	}

	for (const FDeclaredGroup& Group : DeclaredGroups)
	{
		AllocatedSize += Group.Detail.GetAllocatedSize() + Group.Nodes.GetAllocatedSize();
	}

	FExecutionManager* MutableThis = const_cast<FExecutionManager*>(this);
	MutableThis->ForAllNodes([&AllocatedSize](FUpdateNodeBase& Node)
	{
		AllocatedSize += Node.GetAllocatedSize();
	});

	return AllocatedSize;
}

bool FExecutionManager::Continue(const FUpdateConnector& FromConnector, float DT)
{
	CSV_SCOPED_TIMING_STAT_EXCLUSIVE(ExecutionManager);
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::Continue);
	UE_EXEC_CAPTURE_SCOPED(OnContinueStart(FromConnector, DT), OnContinueEnd());
#if CSV_PROFILER_STATS
	ON_SCOPE_EXIT { EmitRunCounters(); };
#endif

	FUpdateNodeBase* FromNode = FromConnector.UpdateNode;
	checkf(FromNode, TEXT("Expecting a update node to continue on"));

	const FExecutionSubGraph* FromGraph = FromNode->SubGraph;
	if (!FromGraph)
	{
		// Nothing to continue, not bounded to any subgraph yet
		return false;
	}

	checkf(!FromGraph->bIsRunning, TEXT("Continue on '%s' would re-enter its graph, which is already running (Continue called from inside one of the graph's own nodes)"), *FromNode->GetName());
	checkf(!bFlushingSignaledGraphs, TEXT("Continue on '%s' while the signaled graphs are being flushed (Continue called from a signaled graph's node): the flush iteration cannot be mutated re-entrantly"), *FromNode->GetName());

	// No step 1 here (Execute delivers the deferred signals): a deferred signal targets a node awaiting placement,
	// and nothing is placed between two Executes (ExecutePendingOperations and the rebuild run in Execute only),
	// so the signal keeps waiting for the next Execute's step 1.
	// Re-signaling it here would restamp its serial at every Continue,
	// on top of the stamps at raise and at delivery (see NeedsUpdate).
	// A placement path added outside Execute must deliver the deferred signals of the nodes it places.
#if DO_CHECK
	if (GValidateDeferredSignalsInContinue && GDeliverDeferredSignalsBeforeGraphs)
	{
		for (const FUpdateConnectorWeak& DeferredSignal : SignaledConnectors)
		{
			ensureMsgf(!DeferredSignal.UpdateNode || !DeferredSignal.UpdateNode->SubGraph || DeferredSignal.UpdateNode->SubGraph->bStaging,
				TEXT("Continue found a deferred signal on placed node '%s', placed after the last step 1 delivery"), *DeferredSignal.UpdateNode->GetName());
		}
	}
#endif // DO_CHECK

	bool bAllGraphHaveFinishExecuting = true;

	// 2. check if this graph is a non signalable one
	if (!FromGraph->bIsSignalable)
	{
		for (FExecutionSubGraph* Graph : NonSignalableGraphs)
		{
			if (FromGraph != Graph)
			{
				continue;
			}

			// First-node re-entry of an idle graph (see CanBeContinued): covers declared stand
			// alone continuations and the implicit head-of-graph world phase form
			if (!Graph->SuspendedNode && Graph->UpdateNodeList.Num() > 0 && Graph->UpdateNodeList[0] == FromNode)
			{
				SetSuspendedNode(*Graph, FromNode);
			}

			checkf(!Graph->bIsSignalable, TEXT("Not expecting a signalable graph in the non signalable list"));
			bAllGraphHaveFinishExecuting &= RunGraph(*Graph, FromNode, DT);

			FromGraph = nullptr;
			FromNode = nullptr;

			// All non signalable graph should have been ran in the execute, just need to continue the specified one
			break;
		}
	}

	// 3. Continue on the signaled graphs. Continue refuses re-entry while this drain is live
	// (see bFlushingSignaledGraphs). Compact survivors in place in O(N) instead of calling
	// RemoveCurrent() per element, while still visiting graphs newly appended by PropagateSignal.
	TGuardValue<bool> FlushGuard(bFlushingSignaledGraphs, true);
	TArray<FExecutionSubGraph*, TInlineAllocator<4>> KeptSignaledGraphs;
	int32 WriteIdx = 0;
	for (int32 ReadIdx = 0; ReadIdx < SignaledGraphs.Num(); ++ReadIdx)
	{
		FExecutionSubGraph* Graph = SignaledGraphs[ReadIdx];
		// Clear slot and back-index before running so a later graph re-signaling a completed
		// graph sees SignaledGraphIndex == INDEX_NONE and no stale entry in SignaledGraphs.
		SignaledGraphs[ReadIdx] = nullptr;
		checkf(Graph, TEXT("Expecting a valid graph"));
		Graph->SignaledGraphIndex = INDEX_NONE;
		checkf(Graph->bIsSignalable, TEXT("Not expecting a non signalable graph in the signaled list"));

		// Do not continue any suspended graph if it is not the one we were told to continue
		if (Graph->SuspendedNode && Graph != FromGraph)
		{
			Graph->SignaledGraphIndex = WriteIdx;
			SignaledGraphs[WriteIdx++] = Graph;
			bAllGraphHaveFinishExecuting = false;
			continue;
		}

		// A graph that is running higher up the stack (this Continue was called from inside one
		// of its nodes) must not be re-entered; the running frame finishes its bookkeeping
		if (Graph->bIsRunning)
		{
			Graph->SignaledGraphIndex = WriteIdx;
			SignaledGraphs[WriteIdx++] = Graph;
			bAllGraphHaveFinishExecuting = false;
			continue;
		}

		checkf(FromGraph == nullptr || FromGraph == Graph, TEXT("The first graph we should resume should be the one passed in parameter, otherwise all the other one should be suspended"));

		if (RunGraph(*Graph, FromNode, DT))
		{
			if (Graph->SignaledNode.Find(true) != INDEX_NONE)
			{
				// Signals raised during the run past their node's consume point are kept: requeue
				// the graph after the drain so they are consumed at the next frame's run
				KeptSignaledGraphs.Add(Graph);
			}
			else
			{
				Graph->bIsSignaled = false;
			}
		}
		else
		{
			Graph->SignaledGraphIndex = WriteIdx;
			SignaledGraphs[WriteIdx++] = Graph;
			bAllGraphHaveFinishExecuting = false;
		}
		FromGraph = nullptr;
		FromNode = nullptr;
	}
	SignaledGraphs.SetNum(WriteIdx, EAllowShrinking::No);

	if (bAllGraphHaveFinishExecuting)
	{
		checkf(SignaledGraphs.IsEmpty(), TEXT("Expecting all signaled graphs to be executed"));
	}

	// Requeued for the next frame: the next drain's subgraph destruction scrubs this list,
	// so kept graphs must already be back in it
	for (FExecutionSubGraph* KeptGraph : KeptSignaledGraphs)
	{
		AddToSignaledGraphs(*KeptGraph);
	}

	checkf(!FromGraph, TEXT("Expecting to have found the node to continue by this time"));

	return bAllGraphHaveFinishExecuting;
}

void FExecutionManager::DumpGraphs()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::DumpGraphs);

	FArchive* GraphFile = IFileManager::Get().CreateFileWriter(TEXT("ExecutionGraph.dot"));
	if (!GraphFile)
	{
		UE_LOGF(LogExecutionManager, Warning, "DumpGraphs: failed to open ExecutionGraph.dot for writing");
		return;
	}

	GraphFile->Logf(TEXT("digraph ExecutionManager"));
	GraphFile->Logf(TEXT("{"));
	GraphFile->Logf(TEXT("    compound = true;"));
	GraphFile->Logf(TEXT("    newrank = true;"));

	DropLapsedDumpDeclarations();

	// A declared window (see DeclareWindow) with both ends placed in one graph: its nodes are the forward reach from Begin
	// meeting the backward reach from End, so a node is in the window when the window's ends order it. Windows nest by
	// containment and each node is written in its innermost window's cluster.
	struct FWindow
	{
		FString Name;
		FString Label;
		FUpdateNodeBase* Begin = nullptr;
		FUpdateNodeBase* End = nullptr;
		FExecutionSubGraph* Graph = nullptr;
		TSet<FUpdateNodeBase*> Nodes;
		int32 Parent = INDEX_NONE;
		TArray<int32> Children;
	};
	TArray<FWindow> Windows;
	TMap<FUpdateNodeBase*, int32> WindowOfNode;

	auto Reach = [](FUpdateNodeBase* From, FExecutionSubGraph* Graph, bool bForward) -> TSet<FUpdateNodeBase*>
	{
		TSet<FUpdateNodeBase*> Reached;
		TArray<FUpdateNodeBase*> Pending;
		Pending.Push(From);
		while (!Pending.IsEmpty())
		{
			FUpdateNodeBase* Node = Pending.Pop();
			if (Node->SubGraph != Graph || Reached.Contains(Node))
			{
				continue;
			}
			Reached.Add(Node);
			for (FUpdateNodeBase* Next : bForward ? Node->Dependencies.RunBefore : Node->Dependencies.RunAfter)
			{
				Pending.Push(Next);
			}
		}
		return Reached;
	};

	for (const FDeclaredWindow& Declared : DeclaredWindows)
	{
		FUpdateNodeBase* Begin = Declared.Begin.UpdateNode;
		FUpdateNodeBase* End = Declared.End.UpdateNode;
		if (!Begin->SubGraph || Begin->SubGraph->bStaging || Begin->SubGraph != End->SubGraph)
		{
			continue;
		}
		FWindow& Window = Windows.Emplace_GetRef();
		Window.Name = Declared.Name.ToString();
		Window.Label = Window.Name;
		Window.Begin = Begin;
		Window.End = End;
		Window.Graph = Begin->SubGraph;
		const TSet<FUpdateNodeBase*> AfterBegin = Reach(Begin, Window.Graph, /*bForward*/ true);
		Window.Nodes = Reach(End, Window.Graph, /*bForward*/ false).Intersect(AfterBegin);
	}

	// The enclosing window is the smallest one holding both ends; a composite holds its sub phases this way
	for (int32 Index = 0; Index < Windows.Num(); ++Index)
	{
		FWindow& Window = Windows[Index];
		for (int32 OuterIndex = 0; OuterIndex < Windows.Num(); ++OuterIndex)
		{
			const FWindow& Outer = Windows[OuterIndex];
			if (OuterIndex == Index || Outer.Graph != Window.Graph || Outer.Nodes.Num() <= Window.Nodes.Num()
				|| !Outer.Nodes.Contains(Window.Begin) || !Outer.Nodes.Contains(Window.End))
			{
				continue;
			}
			if (Window.Parent == INDEX_NONE || Outer.Nodes.Num() < Windows[Window.Parent].Nodes.Num())
			{
				Window.Parent = OuterIndex;
			}
		}
	}
	for (int32 Index = 0; Index < Windows.Num(); ++Index)
	{
		FWindow& Window = Windows[Index];
		if (Window.Parent != INDEX_NONE)
		{
			Windows[Window.Parent].Children.Add(Index);
			// A sub phase is labeled by what its name adds to the composite's; Pre carries the composite's name as is
			const FString& ParentName = Windows[Window.Parent].Name;
			if (Window.Name == ParentName)
			{
				Window.Label = TEXT("Pre");
			}
			else if (Window.Name.StartsWith(ParentName + TEXT("_")))
			{
				Window.Label = Window.Name.RightChop(ParentName.Len() + 1);
			}
		}
		for (FUpdateNodeBase* Node : Window.Nodes)
		{
			const int32* Innermost = WindowOfNode.Find(Node);
			if (!Innermost || Windows[*Innermost].Nodes.Num() > Window.Nodes.Num())
			{
				WindowOfNode.Add(Node, Index);
			}
		}
	}

	// Every live link embeds its own copy of the stand alone graph it runs, so a copy's node ids carry an embedding
	// suffix. Cross edges into or out of a linked graph, signals and declared orderings, are drawn once against its
	// first copy; a graph no link reaches is written at the top level with no suffix.
	TMap<FExecutionSubGraph*, FString> FirstSuffixOfGraph;
	TArray<TPair<FExecutionSubGraph*, FString>> Renderings;
	int32 NextEmbedding = 0;
	int32 NextClusterIndex = 0;

	auto NodeId = [](FUpdateNodeBase* Node, const FString& Suffix)
	{
		return FString::Printf(TEXT("node%p%s"), Node, *Suffix);
	};
	auto CanonicalId = [&NodeId, &FirstSuffixOfGraph](FUpdateNodeBase* Node)
	{
		const FString* Suffix = Node->SubGraph ? FirstSuffixOfGraph.Find(Node->SubGraph) : nullptr;
		return NodeId(Node, Suffix ? *Suffix : FString());
	};

	// Labels written inside a group box drop the group name as a suffix, with its separating underscore (see DeclareGroup)
	FString CurrentGroupName;
	auto StripGroupName = [&CurrentGroupName](FString& Label)
	{
		if (!CurrentGroupName.IsEmpty() && Label.Len() > CurrentGroupName.Len() && Label.EndsWith(CurrentGroupName))
		{
			Label.LeftChopInline(CurrentGroupName.Len());
			if (Label.EndsWith(TEXT("_")))
			{
				Label.LeftChopInline(1);
			}
		}
	};

	auto DumpNode = [&GraphFile, &Windows, &WindowOfNode, &NodeId, &StripGroupName](FUpdateNodeBase* Node, const FString& Suffix)
	{
		const TCHAR* Shape = TEXT("box");
		FString Name = Node->GetName();

		//@todo-ec : Change API to force providing a name? Or figure a way to extract an interesting one from the provided data.
		// Use ptr when there's no name...
		if (Name.IsEmpty())
		{
			Name = FString::Printf(TEXT("Node_%p"), Node);
		}

		switch (Node->Type)
		{
			case FUpdateNodeBase::Sync:
				if (Node->bSignalable)
					Shape = TEXT("diamond");
				else
					Shape = TEXT("ellipse");
				break;
			case FUpdateNodeBase::Function:
				Shape = TEXT("parallelogram");
				break;
			case FUpdateNodeBase::Object:
			{
				Shape = TEXT("box");
				FUObjectUpdateNode* ObjNode = (FUObjectUpdateNode*)Node;
				if (ObjNode->Objects.Num() && ObjNode->Objects[0].Object.IsValid())
				{
					Name += " " + ObjNode->Objects[0].Object->GetName();
				}
				break;
			}
			case FUpdateNodeBase::Continuation:
			{
				Shape = TEXT("octagon");
				// The node name already is the continuation name, unless node names are compiled out
				const FString ContinuationName = ((FContinuationNode*)Node)->Name.ToString();
				if (Name != ContinuationName)
				{
					Name += " " + ContinuationName;
				}
				break;
			}
			case FUpdateNodeBase::GraphLink:
			{
				Shape = TEXT("doubleoctagon");
				const FString LinkName = ((FGraphLinkNode*)Node)->Name.ToString();
				if (Name != LinkName)
				{
					Name += " " + LinkName;
				}
				break;
			}
		}

		// Inside a box the window name is the box label: a node drops it, and a continuation named after its window is its Begin
		if (const int32* WindowIndex = WindowOfNode.Find(Node))
		{
			const FString& WindowName = Windows[*WindowIndex].Name;
			if (Name == WindowName)
			{
				Name = TEXT("Begin");
			}
			else if (Name.StartsWith(WindowName + TEXT("_")))
			{
				Name.RightChopInline(WindowName.Len() + 1);
			}
		}

		StripGroupName(Name);
		GraphFile->Logf(TEXT("        %s [label=\"%s\", shape=%s]"), *NodeId(Node, Suffix), *Name, Shape);
	};

	// The stand alone continuation a live graph link runs; null for every other node, and for every
	// node when linked graphs are not embedded
	auto LinkedContinuationOf = [](FUpdateNodeBase* Node) -> FUpdateNodeBase*
	{
		if (!GDumpExecutionGraphsEmbedLinkedGraphs || Node->Type != FUpdateNodeBase::GraphLink)
		{
			return nullptr;
		}
		const FUpdateConnectorWeak& LinkedContinuation = static_cast<FGraphLinkNode*>(Node)->LinkedContinuation;
		return (LinkedContinuation.UpdateNode && LinkedContinuation.IsActive()) ? LinkedContinuation.UpdateNode : nullptr;
	};

	// Graphs a live link runs: written as copies inside their links rather than at the top level
	TSet<FExecutionSubGraph*> LinkedGraphs;
	for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
	{
		for (FUpdateNodeBase* Node : Graph->UpdateNodeList)
		{
			FUpdateNodeBase* Continuation = LinkedContinuationOf(Node);
			if (Continuation && Continuation->SubGraph && !Continuation->SubGraph->bStaging)
			{
				LinkedGraphs.Add(Continuation->SubGraph);
			}
		}
	}

	// Declared groups (see DeclareGroup), one box per declaration: the graphs holding its nodes, then, through the graphs
	// touching them by a link or a signal edge either way round, everything hanging off them, to a fixpoint
	// A group's name is dropped from the labels inside its box; its label adds the declared detail in parentheses
	struct FGroup
	{
		FString Name;
		FString Label;
	};
	TArray<FGroup> Groups;
	TMap<FExecutionSubGraph*, int32> GroupOfGraph;
	if (!DeclaredGroups.IsEmpty())
	{
		TMultiMap<FExecutionSubGraph*, FExecutionSubGraph*> Neighbours;
		auto Touch = [&Neighbours](FExecutionSubGraph* A, FExecutionSubGraph* B)
		{
			if (A && B && A != B && !A->bStaging && !B->bStaging)
			{
				Neighbours.AddUnique(A, B);
				Neighbours.AddUnique(B, A);
			}
		};
		for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
		{
			for (FUpdateNodeBase* Node : Graph->UpdateNodeList)
			{
				for (FUpdateNodeBase* SignalTarget : Node->Dependencies.Signaling)
				{
					Touch(Graph.Get(), SignalTarget->SubGraph);
				}
				if (FUpdateNodeBase* Continuation = LinkedContinuationOf(Node))
				{
					Touch(Graph.Get(), Continuation->SubGraph);
				}
			}
		}
		for (const FDeclaredGroup& Declared : DeclaredGroups)
		{
			const FString Name = Declared.Name.ToString();
			const int32 Group = Groups.Add(FGroup{ Name, Declared.Detail.IsEmpty() ? Name : FString::Printf(TEXT("%s (%s)"), *Name, *Declared.Detail) });
			TArray<FExecutionSubGraph*> Pending;
			for (const FUpdateConnectorWeak& Node : Declared.Nodes)
			{
				FExecutionSubGraph* Seed = Node.UpdateNode->SubGraph;
				if (Seed && !Seed->bStaging)
				{
					Pending.Push(Seed);
				}
			}
			while (!Pending.IsEmpty())
			{
				FExecutionSubGraph* Graph = Pending.Pop();
				if (GroupOfGraph.Contains(Graph))
				{
					continue;
				}
				GroupOfGraph.Add(Graph, Group);
				TArray<FExecutionSubGraph*> Touching;
				Neighbours.MultiFind(Graph, Touching);
				Pending.Append(Touching);
			}
		}
	}

	TFunction<void(FExecutionSubGraph&, const FString&)> DumpGraphBody;
	TFunction<void(int32, const FString&)> DumpWindow;
	TArray<FExecutionSubGraph*> EmbeddingStack;
	struct FFallbackLinkEdge
	{
		FUpdateNodeBase* Link;
		FString Suffix;
		FUpdateNodeBase* Continuation;
	};
	TArray<FFallbackLinkEdge> FallbackLinkEdges;
	// An embedded link's copy stands in for the link node: its box takes the node's place, and the node's ordering edges
	// leave from the copy's End and arrive at its Begin, clipped at the box. Keyed by the link node and its rendering's suffix.
	struct FEmbeddedLink
	{
		FString BeginId;
		FString EndId;
		int32 ClusterIndex = INDEX_NONE;
	};
	TMap<TPair<FUpdateNodeBase*, FString>, FEmbeddedLink> EmbeddedLinks;

	// Writes a node. A live link is replaced by its own copy of the graph it runs, standing in the node's place: the box of
	// the one window spanning the graph when it has one, a wrapper labeled after the continuation otherwise (see
	// EmbeddedLinks). A link back into a graph being embedded up this chain stays a node with a dashed edge to that
	// graph's first copy.
	auto DumpNodeAndLinkedGraph = [&](FUpdateNodeBase* Node, const FString& Suffix)
	{
		FUpdateNodeBase* Continuation = LinkedContinuationOf(Node);
		FExecutionSubGraph* Linked = Continuation ? Continuation->SubGraph : nullptr;
		if (!Linked || Linked->bStaging || EmbeddingStack.Contains(Linked))
		{
			DumpNode(Node, Suffix);
			if (Linked && !Linked->bStaging)
			{
				FallbackLinkEdges.Add(FFallbackLinkEdge{ Node, Suffix, Continuation });
			}
			return;
		}

		const FString CopySuffix = FString::Printf(TEXT("_%d"), ++NextEmbedding);
		if (!FirstSuffixOfGraph.Contains(Linked))
		{
			FirstSuffixOfGraph.Add(Linked, CopySuffix);
		}
		Renderings.Emplace(Linked, CopySuffix);
		EmbeddingStack.Push(Linked);

		int32 SpanningWindow = INDEX_NONE;
		for (int32 Index = 0; Index < Windows.Num() && SpanningWindow == INDEX_NONE; ++Index)
		{
			if (Windows[Index].Graph == Linked && Windows[Index].Parent == INDEX_NONE && Windows[Index].Nodes.Num() == Linked->UpdateNodeList.Num())
			{
				SpanningWindow = Index;
			}
		}

		// The box written next takes the next cluster index; the map entry is added after the recursion, which may grow the map
		FEmbeddedLink Embedded;
		Embedded.ClusterIndex = NextClusterIndex;
		if (SpanningWindow != INDEX_NONE)
		{
			Embedded.BeginId = NodeId(Windows[SpanningWindow].Begin, CopySuffix);
			Embedded.EndId = NodeId(Windows[SpanningWindow].End, CopySuffix);
			DumpWindow(SpanningWindow, CopySuffix);
		}
		else
		{
			Embedded.BeginId = NodeId(Continuation, CopySuffix);
			Embedded.EndId = NodeId(Linked->UpdateNodeList.Last(), CopySuffix);
			FString WrapperLabel = Continuation->GetName();
			StripGroupName(WrapperLabel);
			GraphFile->Logf(TEXT("    subgraph cluster_%d"), NextClusterIndex++);
			GraphFile->Logf(TEXT("    {"));
			GraphFile->Logf(TEXT("        label=\"%s\""), *WrapperLabel);
			DumpGraphBody(*Linked, CopySuffix);
			GraphFile->Logf(TEXT("    }"));
		}
		EmbeddedLinks.Add(TPair<FUpdateNodeBase*, FString>(Node, Suffix), Embedded);

		EmbeddingStack.Pop();
	};

	// Writes a window as a cluster: its own nodes, and its child windows where their Begin falls in the run order
	DumpWindow = [&](int32 WindowIndex, const FString& Suffix)
	{
		const FWindow& Window = Windows[WindowIndex];
		FString Label = Window.Label;
		StripGroupName(Label);
		GraphFile->Logf(TEXT("    subgraph cluster_%d"), NextClusterIndex++);
		GraphFile->Logf(TEXT("    {"));
		GraphFile->Logf(TEXT("        label=\"%s\""), *Label);
		for (FUpdateNodeBase* Node : Window.Graph->UpdateNodeList)
		{
			if (!Window.Nodes.Contains(Node))
			{
				continue;
			}
			if (WindowOfNode[Node] == WindowIndex)
			{
				DumpNodeAndLinkedGraph(Node, Suffix);
				continue;
			}
			for (int32 Child : Window.Children)
			{
				if (Windows[Child].Begin == Node)
				{
					DumpWindow(Child, Suffix);
				}
			}
		}
		GraphFile->Logf(TEXT("    }"));
	};

	// Writes a graph's nodes: free nodes as they are, top-level windows as clusters where their Begin falls in the run order
	DumpGraphBody = [&](FExecutionSubGraph& Graph, const FString& Suffix)
	{
		for (FUpdateNodeBase* Node : Graph.UpdateNodeList)
		{
			if (const int32* Innermost = WindowOfNode.Find(Node))
			{
				int32 Top = *Innermost;
				while (Windows[Top].Parent != INDEX_NONE)
				{
					Top = Windows[Top].Parent;
				}
				if (Windows[Top].Begin == Node)
				{
					DumpWindow(Top, Suffix);
				}
				continue;
			}
			DumpNodeAndLinkedGraph(Node, Suffix);
		}
	};

	auto DumpTopLevelGraph = [&](FExecutionSubGraph& Graph)
	{
		Renderings.Emplace(&Graph, FString());
		GraphFile->Logf(TEXT("    subgraph"));
		GraphFile->Logf(TEXT("    {"));
		DumpGraphBody(Graph, FString());
		GraphFile->Logf(TEXT("    }"));
	};

	// The ordering edges of one rendering of a graph; the signal edges, which cross graphs, only from its first rendering.
	// An embedded link's edges leave from its copy's End and arrive at its Begin, clipped at the copy's box.
	auto DumpGraphEdges = [&](FExecutionSubGraph& Graph, const FString& Suffix, bool bFirstRendering)
	{
		for (FUpdateNodeBase* Node : Graph.UpdateNodeList)
		{
			const FEmbeddedLink* Source = EmbeddedLinks.Find(TPair<FUpdateNodeBase*, FString>(Node, Suffix));
			const FString SourceId = Source ? Source->EndId : NodeId(Node, Suffix);
			for (FUpdateNodeBase* DependantNode : Node->Dependencies.RunBefore)
			{
				// A dependent awaiting placement is in no graph yet and was not written
				if (DependantNode->SubGraph != &Graph)
				{
					continue;
				}
				const FEmbeddedLink* Target = EmbeddedLinks.Find(TPair<FUpdateNodeBase*, FString>(DependantNode, Suffix));
				const FString TargetId = Target ? Target->BeginId : NodeId(DependantNode, Suffix);
				FString Attributes;
				if (Source)
				{
					Attributes = FString::Printf(TEXT("ltail=cluster_%d"), Source->ClusterIndex);
				}
				if (Target)
				{
					Attributes += FString::Printf(TEXT("%slhead=cluster_%d"), Attributes.IsEmpty() ? TEXT("") : TEXT(", "), Target->ClusterIndex);
				}
				if (Attributes.IsEmpty())
				{
					GraphFile->Logf(TEXT("    %s -> %s"), *SourceId, *TargetId);
				}
				else
				{
					GraphFile->Logf(TEXT("    %s -> %s [%s]"), *SourceId, *TargetId, *Attributes);
				}
			}
			if (bFirstRendering)
			{
				// Signal propagation is not an ordering edge: dotted, and kept out of the ranking
				for (FUpdateNodeBase* SignalTarget : Node->Dependencies.Signaling)
				{
					GraphFile->Logf(TEXT("    %s -> %s [style=dotted, arrowhead=open, constraint=false]"), *SourceId, *CanonicalId(SignalTarget));
				}
			}
		}
	};

	// Group boxes first, each holding its graphs with the group name dropped from the labels inside, then the rest
	for (int32 Group = 0; Group < Groups.Num(); ++Group)
	{
		TArray<FExecutionSubGraph*> Members;
		for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
		{
			const int32* GraphGroup = GroupOfGraph.Find(Graph.Get());
			if (GraphGroup && *GraphGroup == Group && !LinkedGraphs.Contains(Graph.Get()))
			{
				Members.Add(Graph.Get());
			}
		}
		if (Members.IsEmpty())
		{
			// Its graphs were taken by an earlier declaration, or are not placed yet
			continue;
		}
		CurrentGroupName = Groups[Group].Name;
		GraphFile->Logf(TEXT("    subgraph cluster_%d"), NextClusterIndex++);
		GraphFile->Logf(TEXT("    {"));
		GraphFile->Logf(TEXT("        label=\"%s\""), *Groups[Group].Label);
		for (FExecutionSubGraph* Graph : Members)
		{
			DumpTopLevelGraph(*Graph);
		}
		GraphFile->Logf(TEXT("    }"));
	}
	CurrentGroupName.Reset();

	for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
	{
		if (!LinkedGraphs.Contains(Graph.Get()) && !GroupOfGraph.Contains(Graph.Get()))
		{
			DumpTopLevelGraph(*Graph);
		}
	}

	// Linked graphs no top level graph reaches (linked only from each other) are still written
	for (const TUniquePtr<FExecutionSubGraph>& Graph : SubGraphs)
	{
		if (LinkedGraphs.Contains(Graph.Get()) && !FirstSuffixOfGraph.Contains(Graph.Get()))
		{
			DumpTopLevelGraph(*Graph);
		}
	}

	TSet<FExecutionSubGraph*> GraphsWithEdges;
	for (const TPair<FExecutionSubGraph*, FString>& Rendering : Renderings)
	{
		DumpGraphEdges(*Rendering.Key, Rendering.Value, /*bFirstRendering*/ !GraphsWithEdges.Contains(Rendering.Key));
		GraphsWithEdges.Add(Rendering.Key);
	}
	for (const FFallbackLinkEdge& Fallback : FallbackLinkEdges)
	{
		GraphFile->Logf(TEXT("    %s -> %s [style=dashed]"), *NodeId(Fallback.Link, Fallback.Suffix), *CanonicalId(Fallback.Continuation));
	}

	// Declared dump-only orderings (see DeclareDrawnAfter): dashed and gray, ranked like an ordering edge, across graphs.
	// Only placed nodes were written above, so a pair naming a staging node waits for the next dump.
	auto IsWritten = [](const FUpdateNodeBase* Node) { return Node->SubGraph && !Node->SubGraph->bStaging; };
	for (const FDrawnAfterEdge& Edge : DrawnAfterEdges)
	{
		if (IsWritten(Edge.Node.UpdateNode) && IsWritten(Edge.PrecedingNode.UpdateNode))
		{
			GraphFile->Logf(TEXT("    %s -> %s [style=dashed, color=gray50, arrowhead=onormal]"), *CanonicalId(Edge.PrecedingNode.UpdateNode), *CanonicalId(Edge.Node.UpdateNode));
		}
	}

	GraphFile->Logf(TEXT("}"));

	GraphFile->Close();
	delete GraphFile;
}

void FExecutionManager::DumpState()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FExecutionManager::DumpState);

	FArchive* StateFile = IFileManager::Get().CreateFileWriter(TEXT("ExecutionState.dot"));
	if (!StateFile)
	{
		UE_LOGF(LogExecutionManager, Warning, "DumpState: failed to open ExecutionState.dot for writing");
		return;
	}

	auto B = [](bool bVal) -> const TCHAR* { return bVal ? TEXT("T") : TEXT("F"); };

	auto HtmlEscape = [](FString In) -> FString
	{
		In.ReplaceInline(TEXT("&"),  TEXT("&amp;"));
		In.ReplaceInline(TEXT("<"),  TEXT("&lt;"));
		In.ReplaceInline(TEXT(">"),  TEXT("&gt;"));
		In.ReplaceInline(TEXT("\""), TEXT("&quot;"));
		return In;
	};

	auto GetDisplayName = [&HtmlEscape](FUpdateNodeBase* Node) -> FString
	{
		FString Name = Node->GetName();
		if (Name.IsEmpty())
		{
			Name = FString::Printf(TEXT("@%p"), Node);
		}
		if (Node->Type == FUpdateNodeBase::Object)
		{
			FUObjectUpdateNode* ObjNode = static_cast<FUObjectUpdateNode*>(Node);
			if (ObjNode->Objects.Num() && ObjNode->Objects[0].Object.IsValid())
			{
				Name += TEXT(" ") + ObjNode->Objects[0].Object->GetName();
			}
		}
		else if (Node->Type == FUpdateNodeBase::Continuation)
		{
			FContinuationNode* ContNode = static_cast<FContinuationNode*>(Node);
			Name += TEXT(" ") + ContNode->Name.ToString();
		}
		return HtmlEscape(Name);
	};

	auto NodeTypeName = [](FUpdateNodeBase::NodeType Type) -> const TCHAR*
	{
		switch (Type)
		{
			case FUpdateNodeBase::Sync:			return TEXT("Sync");
			case FUpdateNodeBase::Function:		return TEXT("Func");
			case FUpdateNodeBase::Object:		return TEXT("Obj");
			case FUpdateNodeBase::Continuation:	return TEXT("Cont");
			case FUpdateNodeBase::GraphLink:	return TEXT("Link");
			default:							return TEXT("?");
		}
	};

	StateFile->Logf(TEXT("digraph ExecutionState"));
	StateFile->Logf(TEXT("{"));
	StateFile->Logf(TEXT("    compound = true;"));
	StateFile->Logf(TEXT("    newrank = true;"));
	StateFile->Logf(TEXT("    node [shape=none, fontname=\"Courier\", fontsize=9];"));
	StateFile->Logf(TEXT("    graph [fontname=\"Courier\", fontsize=10];"));
	StateFile->Logf(TEXT(""));

	int32 ClusterIdx = 0;
	for (const TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
	{
		FExecutionSubGraph* Graph = OwnedGraph.Get();

		const bool bInNonSignalable = NonSignalableGraphs.Contains(Graph);
		const bool bInSignaled      = SignaledGraphs.Contains(Graph);

		const TCHAR* BorderColor;
		const TCHAR* FillColor;
		const TCHAR* ModeText;
		if (Graph->bStaging)
		{
			BorderColor = TEXT("#E65100"); FillColor = TEXT("#FFF8E7"); ModeText = TEXT("STAGING");
		}
		else if (bInNonSignalable)
		{
			BorderColor = TEXT("#1565C0"); FillColor = TEXT("#EEF4FF"); ModeText = TEXT("NON-SIGNALABLE");
		}
		else if (bInSignaled)
		{
			BorderColor = TEXT("#B71C1C"); FillColor = TEXT("#FFF0F0"); ModeText = TEXT("SIGNALABLE+SIGNALED");
		}
		else
		{
			BorderColor = TEXT("#2E7D32"); FillColor = TEXT("#F1F8F1"); ModeText = TEXT("SIGNALABLE");
		}

		const int32 NodeListCount = Graph->UpdateNodeList.Num();
		const int32 NodesCount    = Graph->Nodes.Num();

		FString ClusterLabel = FString::Printf(
			TEXT("SubGraph %d  [%s]\\nNodes: %d  TopoList: %d\\nNeedReorder: %s  Signaled: %s  Staging: %s"),
			ClusterIdx, ModeText,
			NodesCount, NodeListCount,
			B(Graph->bNeedReorder), B(Graph->bIsSignaled), B(Graph->bStaging));

		StateFile->Logf(TEXT("    subgraph cluster_%d"), ClusterIdx);
		StateFile->Logf(TEXT("    {"));
		StateFile->Logf(TEXT("        label=\"%s\";"), *ClusterLabel);
		StateFile->Logf(TEXT("        style=filled;"));
		StateFile->Logf(TEXT("        fillcolor=\"%s\";"), FillColor);
		StateFile->Logf(TEXT("        color=\"%s\";"), BorderColor);
		StateFile->Logf(TEXT("        penwidth=2.0;"));

		// Staging subgraphs have UpdateNodeList not yet materialised; fall back to Nodes (unordered).
		const TArray<FUpdateNodeBase*>& NodeList = NodeListCount > 0 ? Graph->UpdateNodeList : Graph->Nodes;

		for (FUpdateNodeBase* Node : NodeList)
		{
			const bool bNodeSignaled = Graph->SignaledNode.IsValidIndex(Node->SubGraphIndex)
				&& Graph->SignaledNode[Node->SubGraphIndex];
			const bool bNodeGated = Graph->GatedNode.IsValidIndex(Node->SubGraphIndex)
				&& Graph->GatedNode[Node->SubGraphIndex];

			const TCHAR* HeaderBg = Node->bPendingRemove ? TEXT("#BDBDBD")
			                      : bNodeSignaled        ? TEXT("#FF8A65")
			                      : Node->bIsSignalable  ? TEXT("#A5D6A7")
			                                             : TEXT("#EF9A9A");

			const FString TopoStr = Node->TopologicalIndex == INDEX_NONE
				? FString(TEXT("?"))
				: FString::Printf(TEXT("%d"), Node->TopologicalIndex);

			const FString DisplayName = GetDisplayName(Node);

			StateFile->Logf(
				TEXT("        node%p [label=<<TABLE BORDER=\"1\" CELLBORDER=\"0\" CELLSPACING=\"2\" CELLPADDING=\"3\">")
				TEXT("<TR><TD BGCOLOR=\"%s\"><B>%s</B></TD></TR>")
				TEXT("<TR><TD ALIGN=\"LEFT\">Topo:%s  SgIdx:%d  Type:%s</TD></TR>")
				TEXT("<TR><TD ALIGN=\"LEFT\">bSig:%s  bIsSig:%s  Pending:%s  NodeSig:%s  Gated:%s</TD></TR>")
				TEXT("</TABLE>>]"),
				Node,
				HeaderBg, *DisplayName,
				*TopoStr, Node->SubGraphIndex, NodeTypeName(Node->Type),
				B(Node->bSignalable), B(Node->bIsSignalable), B(Node->bPendingRemove), B(bNodeSignaled), B(bNodeGated)
			);
		}

		StateFile->Logf(TEXT("    }"));
		StateFile->Logf(TEXT(""));
		++ClusterIdx;
	}

	for (const TUniquePtr<FExecutionSubGraph>& OwnedGraph : SubGraphs)
	{
		const TArray<FUpdateNodeBase*>& NodeList = OwnedGraph->UpdateNodeList.Num() > 0
			? OwnedGraph->UpdateNodeList
			: OwnedGraph->Nodes;
		for (FUpdateNodeBase* Node : NodeList)
		{
			for (FUpdateNodeBase* Dep : Node->Dependencies.RunBefore)
			{
				StateFile->Logf(TEXT("    node%p -> node%p"), Node, Dep);
			}
		}
	}

	StateFile->Logf(TEXT("}"));
	StateFile->Close();
	delete StateFile;
}
