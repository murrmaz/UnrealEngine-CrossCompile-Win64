// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Async/TransactionallySafeMutex.h"
#include "Containers/MpscQueue.h"
#include "Engine/EngineBaseTypes.h"
#include "Misc/Optional.h"
#include "Stats/Stats.h"
#include "Subsystems/EngineSubsystem.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/ValueOrError.h"
#include "UObject/ObjectKey.h"
#include "UObject/WeakObjectPtr.h"

#include "RL5Configuration.h"
#include "RL5KeptAlive.h"
#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"
#include "RL5Module.h"
#include "RL5ResidencyStats.h"
#include "RL5ScriptResult.h"

#include <atomic>
#include <dna3/Types.h>
#include <riglogic5/riglogic/Compilation.h>
#include <riglogic5/types/Status.h>

#include "RL5SharedRig.generated.h"

class FDNA3LockedImage;
class FDNA3MemoryResources;
class FRL5Residency;
class FRL5RigLogic;
class FRL5SharedRig;
class UAnimInstance;
class UDNA3Asset;
class USkeletalMesh;
class USkeletalMeshComponent;
class UWorld;

namespace UE::RL5Module::Private
{
	class FRigCompilingManager;
}

// What stands between a DNA3 image and its rig: nothing; the fetch of its units and the task behind it, or a whole
// image's first-use task; or a fetch that did not bring them.
enum class ERL5ImageFetch : uint8
{
	Resident,
	Pending,
	Failed,
};

// A residency's rig as it hands it out: null with Result its refusal, or Ok where none was asked for.
struct FRL5RigResult
{
	TSharedPtr<FRL5SharedRig> Rig;
	rl5::Result Result;
	ERL5ImageFetch Fetch = ERL5ImageFetch::Resident;
};

// The right to change a rig that stands and what nodes read of it: made only while no world is inside its tick.
// FRL5Residency::JoinEvaluations covers an evaluation a component's own task runs, never one a caller runs on a
// thread of its own.
class FRL5FrameEnd
{
private:
	friend class URL5SharedRigs;
	FRL5FrameEnd() = default;
};

// What the next frame end visits, shared by the subsystem, the residencies it makes and their bound nodes.
struct FRL5FrameEndDue
{
	// The residencies it visits, each once (FRL5Residency::MarkFrameEndDue): a report, a launch or a rebind asked of one, a
	// residency made, a bound node drained for a push that asks it, a rig a bind let go of, an expiry come, and a visit that
	// leaves one not quiet.
	// Emptied by the walk. Game thread.
	TArray<TWeakPtr<FRL5Residency>> Residencies;
	// The bound nodes pushed since the last frame end drained them, each once (FRL5BoundNode::Push): a rebind asked, a rig the
	// node let go of, the node destroyed, the look at a mesh LOD not latched its evaluation asked. Pushed from any thread,
	// drained on the game thread alone. A node of the queue holds its bound node, so a bound node whose node is destroyed stands
	// until the drain; one left at the end is dropped with the queue.
	TMpscQueue<TSharedRef<FRL5BoundNode>> BoundNodes;
};

// A residency's own of its frame end: whether it is on FRL5FrameEndDue's list, and the expiries the subsystem's heaps
// list it at, the largest double where none. Game thread.
struct FRL5FrameEndListing
{
	bool bListed = false;
	double SampleSeconds = TNumericLimits<double>::Max();
	double RetrySeconds = TNumericLimits<double>::Max();
};

// One mesh's holder in its rig's table: the capture its mappings are built from, the mapping the rig last published for
// it (null until the first publish, unless the rig's own task mapped the mesh) and the skeleton-frame gate's verdict on
// the pair. The table changes on the game thread alone, a mapping and a verdict under an FRL5FrameEnd; a node keeps a
// copy, taken at its bind.
struct FRL5PublishedMapping
{
	// The skeleton-frame gate's verdict on the pair: true while SkeletonFrame is unset.
	bool IsSkeletonInRigFrame() const
	{
		return !SkeletonFrame.IsSet() || SkeletonFrame->IsSkeletonInRigFrame();
	}

	TSharedPtr<const FRL5MeshMapping> Mapping;
	// Null only in a node bound to no rig.
	TSharedPtr<const FRL5MeshCapture> Mesh;
	// A mesh maps by its cooked record; without a usable one it maps by the image's names, where the image holds them.
	// Mesh's record as a residency's task parsed it, set where a mapping made behind the parse is taken: unset until then;
	// the record's names, over the whole image, good for the rig's life, or why none. Parsed once a holder.
	TOptional<FRL5RecordVerdict> Record;
	// No mapping can be made: the record is refused and the image does not hold every unit the names are read from (every
	// cook keeps them; an image made otherwise may not), or the rig fetches none again. The nodes on the mesh pass the pose
	// through; the residency logged the one error.
	bool bNoNames = false;
	// What the first mapping of the whole rig compared, set where that mapping is taken into the holder and never
	// changed: a mapping whole from a coarser LOD compares a few joints, and the gate's verdict on a pair of an asset and
	// a mesh does not turn with the LODs resident. Unset until then: the pair binds.
	TOptional<FRL5SkeletonFrame> SkeletonFrame;
};

// Why a node is bound to no rig. None while it is bound to one.
enum class ERL5PassThrough : uint8
{
	None,
	NoMesh,
	NoUserData,
	NoAsset,
	NoSharedRigs,
	// The asset hands out no image, or the residency's gate refused the units its fetch brought.
	ImageRefused,
	// MeshLOD was past the node's threshold for longer than the eviction delay.
	PastLODThreshold,
	// The units of a streamed image are fetched, or the residency's task makes the rig.
	ImagePending,
	// The mesh's mapping is made on the residency's task.
	MappingPending,
	ImageNotFetched,
	// RigResult is the refusal.
	RigRefused,
	// FRL5PublishedMapping::IsSkeletonInRigFrame says no.
	SkeletonRefused,
	// FRL5PublishedMapping::bNoNames: no names map the mesh.
	NoNames,
};

// What a node's bind makes and its evaluation reads: the rig, the mesh's holder, the outcome and the mesh it was found
// on. The record's is the bind's, the node's own the copy its evaluation reads alone. The record's holds Rig and Holder
// from the bind to the next, so the rig stays held while the copy the node evaluates is an older one.
struct FRL5BindOutcome
{
	TSharedPtr<FRL5SharedRig> Rig;
	// The mesh's holder as the bind took it from Rig: its mapping is the one an evaluation reads.
	FRL5PublishedMapping Holder;
	ERL5PassThrough PassThrough = ERL5PassThrough::None;
	rl5::Result RigResult;
	FRL5MeshLOD MeshLOD;
	FName MeshName;

	// A node's release past its threshold at InMeshLOD: no rig, the mesh's name kept.
	static FRL5BindOutcome MakeReleased(FRL5MeshLOD InMeshLOD, FName InMeshName)
	{
		FRL5BindOutcome Released;
		Released.PassThrough = ERL5PassThrough::PastLODThreshold;
		Released.MeshLOD = InMeshLOD;
		Released.MeshName = InMeshName;
		return Released;
	}

	bool IsBound() const
	{
		return PassThrough == ERL5PassThrough::None && Rig.IsValid();
	}

	// Whether Other names the same rig, mesh and outcome, the holder's mapping aside.
	bool IsSameOutcome(const FRL5BindOutcome& Other) const
	{
		return Rig == Other.Rig && Holder.Mesh == Other.Holder.Mesh && PassThrough == Other.PassThrough && RigResult == Other.RigResult && MeshName == Other.MeshName;
	}

	// Hands the holder's capture and mapping, where they are not Keep's, to the release, which ends the last references off
	// the thread that lets them go: the frame end's, an evaluation's, an update's past the threshold, or the one that
	// destroys the node, which the engine picks.
	void LetGo(const FRL5PublishedMapping& Keep);
};

// What a node reports to the residency it is bound under and what that residency asks of it, held by the node's binding for its life, by the
// KeptAlive of the residency it is bound under and by the frame end's lists: the node's LOD in use and its clock, the
// residency's ask to bind again, what the bind reads of the node, and what the bind made. One node's: no binding shares
// it. The frame end binds it, on the game thread, and writes the FRL5BoundNode alone, never the node.
struct FRL5BoundNode : public TSharedFromThis<FRL5BoundNode>
{
	// Set on the game thread by each change of what the node's bind finds of the residency, and by the node's CacheBones and
	// update on the threads the engine runs them on, which a game thread's set may run beside; taken and cleared in one
	// exchange by BindAtFrameEnd behind the drain, and cleared by the initialization's bind, the node idle.
	std::atomic<bool> bRebindDue{true};
	// Set by the node's destruction, on the thread the engine destroys it on, ahead of its push: the frame end drops
	// ForNode.Outcome and binds the bound node no more.
	std::atomic<bool> bNodeDestroyed{false};
	// The LOD the node's last bind reported, unset before one and behind MarkOutOfUse. Game thread alone: the bind's ReportLOD and
	// Sample write it, ReportLOD, Sample and IsEmpty read it.
	TOptional<FRL5MeshLOD> ReportedLOD;
	// FApp::GetCurrentTime at the node's last update within its threshold (on the updating thread
	// FAppTime::GetApproximateCurrentTime, the game thread's value of the frame the update runs in), or at its
	// initialization, which stands for the first update behind it; below 0 behind MarkOutOfUse until the next update.
	// Written by the updating thread, and on the game thread by the initialization's bind and Sample; read by the update, the bind, ReportLOD
	// and Sample at a frame's end, which the frame's update tasks complete ahead of. The plugin's one clock.
	std::atomic<double> LastUpdatedSeconds{0.0};
	// Stepped by each bind, under BindLock with the outcome it publishes; the node's update or evaluation takes ForNode.Outcome
	// where a relaxed load finds another than the one it applied, reading it again under BindLock with the copy, so the copy
	// and the generation it records are one publish's.
	std::atomic<uint32> Generation{0};
	// Held by the game thread while it publishes ForNode.Outcome, a swap, and by the node while it copies it: never across
	// other work, so either side waits a copy at most; taken inside a transaction (an initialization a Verse call runs), it
	// is held to the transaction's end. A steady frame takes it nowhere.
	UE::FTransactionallySafeMutex BindLock;
	// What the game thread writes and the node's update and evaluation read. Outcome is written by PublishOutcome alone and
	// read off the game thread by ApplyBindOutcome's copy alone. The two flags are relaxed atomics, each read
	// alone: neither selects anything of the outcome, so a load that pairs one with an older or newer outcome costs one look
	// asked more or one deferred to the evaluation behind. No join orders them: an evaluation may run beside the frame end -
	// one a caller runs on a thread of its own, outside the engine's tick - and reads one publish's outcome whole.
	struct FForNode
	{
		// The last bind's, applied by the node behind Generation and read by the game thread's readouts.
		FRL5BindOutcome Outcome;
		// Whether a frame end found the node's mesh LOD real, latched once found so (LatchMeshLOD).
		std::atomic<bool> bMeshLODIsReal{false};
		// The component's bUseScreenRenderStateForUpdate, the render time its tick reads for bRecentlyRendered, as the
		// initialization and the last look read it.
		std::atomic<bool> bUsesRenderTimeOnScreen{false};
	};
	FForNode ForNode;
	// What the node writes and the bind reads: written by the node's update, on the thread the engine runs it on, and by
	// its initialization; read by the bind at any time. A relaxed atomic, read alone.
	struct FForBind
	{
		// The node's LODThreshold as its initialization or its last update read it.
		std::atomic<int32> Threshold{INDEX_NONE};
	};
	FForBind ForBind;
	// The node's release past its threshold: the generation of the outcome it released and its mesh LOD then, stored by the
	// updating thread ahead of the push its release makes, one store, so the frame end that drains the push reads both of
	// one release. The game thread publishes it (PublishPendingRelease) at the generation the node holds: the node applies
	// nothing. A bind that steps the generation past it supersedes it.
	struct FReleasedAt
	{
		uint32 Generation = MAX_uint32;
		int32 MeshLOD = 0;
	};
	static_assert(std::atomic<FReleasedAt>::is_always_lock_free, "a release is one lock-free store");
	std::atomic<FReleasedAt> ReleasedAt{FReleasedAt()};
	// What the bind reads of the node, set by its initialization on the game thread: its anim instance, resolved with its
	// component and mesh by the bind alone.
	TWeakObjectPtr<const UAnimInstance> AnimInstance;
	// a.RigLogic5.ResidencyEvictionDelay as the last bind read it, read by the node's update past its threshold: a change
	// asks every node for a rebind at the frame's end that reads it. A relaxed atomic: the bind writes it at any time.
	std::atomic<float> EvictionDelaySeconds{0.0f};

	// What the pushes since the last drain asked, set by each push and taken whole by the drain's exchange ahead of what it
	// does: QueuedBit while the bound node is on FrameEndDue's list; VisitBit where a push asked the visit of the residency it
	// is listed in, as every push but MarkLookDue's does.
	static constexpr uint8 QueuedBit = 1u;
	static constexpr uint8 VisitBit = 2u;
	std::atomic<uint8> Pushed{0u};
	// The subsystem's frame end, set once by the node's first initialization on the game thread, ahead of any push: empty
	// where no subsystem stands, and no frame end binds the bound node.
	TWeakPtr<FRL5FrameEndDue> FrameEndDue;
	// The residency the bound node is listed in (FRL5Residency::ListBoundNode), set and reset by the bind. Game thread.
	TWeakPtr<FRL5Residency> Residency;
	// The number of the frame end (URL5SharedRigs::FrameEndNumber) whose look first found the mesh LOD measured by a render
	// beside a LOD Sync's forced LOD, 0 before one. Game thread: the initialization and LatchMeshLOD.
	uint64 MeasuredAtFrameEnd = 0;
#if WITH_DEV_AUTOMATION_TESTS
	uint32 NumBinds = 0;
	uint32 NumLatchLooks = 0;
#endif

	// Game thread: follows the mesh of AnimInstance's component, its asset, the asset's residency and its rig, and reports to the
	// residency the mesh LOD in use once a frame end finds it real, none while IsOutOfUse; a Compare bind is the anim
	// instance's initialization's, which reports none. Compare also compares the mesh's names and reference rotations with the
	// mapping's. It publishes its outcome and steps Generation; the node applies it. A bind runs at the initialization
	// and at a frame end where the bound node is due (BindAtFrameEnd); a steady frame runs none, so it reads no component, mesh,
	// asset or residency. A mesh changed in place with no initialization and no LOD change is found by the bind behind the
	// node's next CacheBones or initialization, where the legacy node reads its mesh. The engine's SetMorphTargetNames and
	// SetMorphTargetsForLOD make neither: a morph target set on a live mesh is found when one runs for another reason.
	void Bind(ERL5NameCheck NameCheck);
	// The frame end's, for a bound node drained: a destroyed node's outcome dropped; else the node's release published, and
	// where a rebind is asked or the mesh LOD is not latched, the one look of an unlatched LOD and the FRL5BoundNode bound
	// where a rebind is asked or the look found the LOD real. FrameEndNumber: the binding frame end's. Whether it bound.
	// Game thread. It joins no evaluation of the node's component: the look and the bind read the component's game-thread
	// state alone - its LOD is its predicted LOD (UAnimInstance::GetLODLevel) -, what they read of the node is atomic, and
	// what they write the node reads goes through PublishOutcome or an atomic.
	bool BindAtFrameEnd(uint64 FrameEndNumber);
	// Whether the component's mesh LOD is real, latched once found so; one FindMeshLOD where it is not latched. A measured
	// LOD is real only where the look of an earlier frame end than FrameEndNumber's found it measured: a bound node drained
	// twice in one frame end looks twice in it, and the LOD Sync's forced LOD that frame may be the placeholder. Game
	// thread.
	bool LatchMeshLOD(const USkeletalMeshComponent* Component, uint64 FrameEndNumber);
	// Outcome swapped into ForNode, Generation stepped with it where bStepsGeneration; what it replaced is let go outside
	// BindLock, as the node's own copy goes. Game thread.
	void PublishOutcome(FRL5BindOutcome Outcome, bool bStepsGeneration);
	// The mesh LOD of the node's release no frame end has published yet; unset where none stands. Game thread.
	TOptional<FRL5MeshLOD> FindPendingRelease() const
	{
		const FReleasedAt Released = ReleasedAt.load(std::memory_order_relaxed);
		return Released.Generation == Generation.load(std::memory_order_relaxed) && ForNode.Outcome.Rig.IsValid() ? TOptional<FRL5MeshLOD>(FRL5MeshLOD{Released.MeshLOD}) : TOptional<FRL5MeshLOD>();
	}
	// The release FindPendingRelease finds, published without a step of Generation: the node holds it. From the frame end
	// ahead of its latched test and from the initialization ahead of its bind, so every bind compares with the outcome the
	// node holds. Game thread.
	void PublishPendingRelease();

	// Whether the node's last update within its threshold is older than the eviction delay at NowSeconds.
	bool HasOutlivedEvictionDelay(double NowSeconds) const
	{
		return NowSeconds - LastUpdatedSeconds.load(std::memory_order_relaxed) >= EvictionDelaySeconds.load(std::memory_order_relaxed);
	}

	// Sets bRebindDue ahead of MarkFrameEndDue.
	void MarkRebindDue()
	{
		bRebindDue.store(true, std::memory_order_relaxed);
		MarkFrameEndDue();
	}

	// Puts the bound node on FrameEndDue's list where it is on none, so the frame end behind visits its residency: from any
	// thread, one read-modify-write where it is already on it.
	void MarkFrameEndDue()
	{
		Push(QueuedBit | VisitBit);
	}

	// The node's evaluation's ask of the look at a mesh LOD not latched: on FrameEndDue's list as MarkFrameEndDue puts it,
	// its residency asked no visit, so a look that finds the LOD still not real costs the frame end no walk.
	void MarkLookDue()
	{
		Push(QueuedBit);
	}

	void Push(uint8 Bits)
	{
		if (UE::RL5Module::Private::DeferredToCommit([this, Bits] { return [Self = AsShared(), Bits] { Self->Push(Bits); }; }))
		{
			return;
		}
		if ((Pushed.fetch_or(Bits, std::memory_order_acq_rel) & QueuedBit) == 0)
		{
			if (const TSharedPtr<FRL5FrameEndDue> Due = FrameEndDue.Pin())
			{
				Due->BoundNodes.Enqueue(AsShared());
			}
		}
	}

	// The update within the threshold: the one stamp. The first behind MarkOutOfUse asks the rebind that reports the LOD again.
	void StampUpdate(double NowSeconds)
	{
		if (IsOutOfUse())
		{
			MarkRebindDue();
		}
		LastUpdatedSeconds.store(NowSeconds, std::memory_order_relaxed);
	}

	// Whether the node's LOD went out of use with no update since: no bind reports it until its next update.
	bool IsOutOfUse() const
	{
		return LastUpdatedSeconds.load(std::memory_order_relaxed) < 0.0;
	}

	// Sample's, game thread, for a node holding its bound node not updated within the eviction delay: dropped once and asked
	// nothing, so a node that is not updated - in an inactive branch of its graph - reports and fetches nothing more.
	void MarkOutOfUse()
	{
		ReportedLOD.Reset();
		LastUpdatedSeconds.store(-1.0, std::memory_order_relaxed);
	}

	// The node's end: its outcome let go of and the bound node dropped from the residency it is listed in (FRL5Residency::RemoveBoundNode,
	// which lists that residency for the frame end behind), rig or none. On the game thread alone, where no bind runs
	// beside it.
	void DropOutcome();
};

// The test record of one rig: what the release's tasks, which run one at a time, ended of it, and its own end; read on the
// game thread behind FRL5Residency::WaitForReleases. Shared by the rig and what is handed: it outlives every writer.
struct FRL5ReleaseCounts
{
	uint32 NumMappingsDestroyed = 0;
	uint32 NumRigNamesDestroyed = 0;
	// A node's or a holder's let-go that ended its capture or its mapping on the release's worker.
	uint32 NumNodeReleases = 0;
	uint32 NumRigsDestroyedOnTheGameThread = 0;
};

// The compiled rig of one DNA3 image and its mapping onto each skeletal mesh it drives, shared by every instance of the
// asset; arriving LODs join it. The rig, its names and a mapping are read from any thread and change only under an
// FRL5FrameEnd; holders live on the game thread, mappings are made on the residency's task. It holds none of the image.
class FRL5SharedRig
{
public:
	// The refusal, not logged, for an image the rig refuses. FirstLOD: the finest LOD the locked image holds every unit of,
	// and of each coarser LOD the limit evaluates, that the rig reads. LODLimit: the asset's (null: every LOD), held here to the rig. OnTimed (optional) is handed,
	// once, the seconds of the library's create and of the names' read, 0 for one not reached. bReadsNames: the rig reads
	// its names from the image, behind the library's create, and anew at each arrival; else none until a holder needs
	// them. RecordKey: the image's, what a holder's cooked record is parsed under; unset where its walk was refused, so
	// no record is accepted. Representation: FRL5RigLogic::Create's.
	static RL5MODULE_API TValueOrError<TSharedRef<FRL5SharedRig>, rl5::Result> Create(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, FRL5RigLOD FirstLOD, const FDNA3LODLimit* LODLimit = nullptr, TFunction<void(double CreateSeconds, double NamesSeconds)> OnTimed = nullptr, bool bReadsNames = true, TOptional<FRL5RecordKey> RecordKey = TOptional<FRL5RecordKey>(), rl5::UnitRepresentation Representation = rl5::UnitRepresentation::Compiled);
	FRL5SharedRig(const FRL5SharedRig&) = delete;
	FRL5SharedRig& operator=(const FRL5SharedRig&) = delete;
	FRL5SharedRig(FRL5SharedRig&&) = delete;
	FRL5SharedRig& operator=(FRL5SharedRig&&) = delete;
	RL5MODULE_API ~FRL5SharedRig();

	RL5MODULE_API const FRL5RigLogic& GetRigLogic() const;
	// The finest LOD the rig and its mappings are whole from: Create's until a publish moves it.
	RL5MODULE_API FRL5RigLOD GetFirstLOD() const;
	// The LODs the rig evaluates, held to it; never changes.
	RL5MODULE_API const FDNA3LODLimit& GetLODLimit() const;
	// Null while the rig has read no names: every holder maps by its cooked record.
	const FRL5RigNames* GetNames() const
	{
		return Names.GetPtrOrNull();
	}
	const TOptional<FRL5RecordKey>& GetRecordKey() const
	{
		return RecordKey;
	}
	// A copy of the mesh's holder: the rig's task made it where KeepAlive named the mesh ahead of the rig; else made here,
	// unmapped, on first use and again, in place of the one that stood, once FRL5MeshCapture::IsCurrent or
	// IsRecordCurrent fails. Game thread.
	RL5MODULE_API FRL5PublishedMapping GetMapping(const USkeletalMesh& Mesh, ERL5NameCheck NameCheck);
	// Drops the holders of the meshes that were collected; whether one was dropped. Game thread.
	RL5MODULE_API bool Purge();

private:
	friend class FRL5Residency;
#if WITH_DEV_AUTOMATION_TESTS
	friend struct FRL5SharedRigsTestSeam;
#endif

	FRL5SharedRig(const TSharedRef<FRL5RigLogic>& InRig, TOptional<FRL5RigNames>&& InNames, TOptional<FRL5RecordKey> InRecordKey, uint32 InFirstLOD, const FDNA3LODLimit& InLODLimit);

	// The rig's non-const face, the residency's under a frame end.
	FRL5RigLogic& GetRigLogic(const FRL5FrameEnd& FrameEnd);
	// The mesh's holder from here on, over Mapping made from Capture, or none yet; what the holder it replaces held is let
	// go as a node lets go. The reference stands until the table's next change. Game thread.
	FRL5PublishedMapping& AddHolder(const USkeletalMesh& Mesh, const TSharedRef<const FRL5MeshCapture>& Capture, const TSharedPtr<const FRL5MeshMapping>& Mapping);

#if WITH_DEV_AUTOMATION_TESTS
	template <typename FWrite>
	void ForTestRecord(FWrite&& Write) const
	{
		Write(TestRecord);
	}
#else
	template <typename FWrite>
	void ForTestRecord(FWrite&&) const
	{
	}
#endif

	TSharedRef<FRL5RigLogic> Rig;
	// Set once read: by the first use, or by the first pass that maps a holder with no record; never unset again.
	TOptional<FRL5RigNames> Names;
	// Never changes.
	TOptional<FRL5RecordKey> RecordKey;
	uint32 FirstLOD = 0;
	FDNA3LODLimit LODLimit;
	// An entry while its mesh stands. Nothing outside a game-thread function body holds a pointer or reference into it.
	TMap<TObjectKey<const USkeletalMesh>, FRL5PublishedMapping> Holders;
	// AddHolder made one with no mapping since the residency's last listing of those, which clears it where it finds none
	// or launches their pass Map. Game thread.
	bool bHolderAddedUnmapped = false;
#if WITH_DEV_AUTOMATION_TESTS
	const TSharedRef<FRL5ReleaseCounts> TestRecord = MakeShared<FRL5ReleaseCounts>();
#endif
};

// The residency of every DNA3 asset a node keeps a LOD alive of or a caller asks the rig of, released once the asset is
// collected, replaces its image or hands out none. Every engine frame's end advances them; in the editor the asset
// compiling manager also takes each ended task that changes no standing rig. Game thread only.
UCLASS(MinimalAPI)
class URL5SharedRigs : public UEngineSubsystem
{
	GENERATED_BODY()

public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	// The asset's residency, made on first use and again once the asset hands out another image or names
	// another composition; null for an asset that hands out none, or carries no floating point type in a build without
	// the editor (one error line naming it). The residency fetches into the asset's image.
	RL5MODULE_API TSharedPtr<FRL5Residency> GetResidency(UDNA3Asset& Asset);
	// The asset's residency where one stands; makes none. Game thread.
	const FRL5Residency* FindResidency(const UDNA3Asset& Asset) const;
	// FRL5Residency::MarkRebindDue of the asset's residency where one stands, so each node bound to it looks it up again
	// at its next bind, and a rebind asked of each bound node waiting for one: the way an image or composition replaced reaches
	// a node. Game thread.
	void OnImageReplaced(const UDNA3Asset& Asset);
	// BoundNode, bound under no residency of Asset, waits for one: the residency's making and the asset's image or
	// composition replaced ask it a rebind, and nothing else does, so a steady frame binds none. Game thread.
	void WaitForResidency(const UDNA3Asset& Asset, const TSharedRef<FRL5BoundNode>& BoundNode);
	// The frame end the subsystem binds its bound nodes at. Game thread.
	const TSharedRef<FRL5FrameEndDue>& GetFrameEndDue() const
	{
		return FrameEndDue;
	}

	// The stats of every residency, those pending release last; where Output is given, one line a residency printed from
	// its stats: its name (the asset's path), policy, eviction, representation, the finest LOD in use as the last Advance
	// found it, the finest LOD its rig is whole from, and the instruction set and floating point type its kernels run.
	// Game thread.
	RL5MODULE_API TArray<FRL5ResidencyStats> ListResidencies(FOutputDevice* Output = nullptr) const;

	// Waits for the task in flight of every residency, those pending release included: past it no task reads what its
	// launch handed it. Game thread.
	void WaitForTasks();

private:
	// GetResidency with the platform FRL5Configuration::OfAsset takes for Running: the editor's own, none in a build
	// without the editor.
	TSharedPtr<FRL5Residency> GetResidency(UDNA3Asset& Asset, const ITargetPlatform* Running);
	// Where a bound node is queued, a residency listed, one pending release not at rest (bPendingReleaseRests) or an expiry
	// come: FrameEndNumber stepped, the bound nodes drained and BindDrained; then AdvanceResidencies under MakeFrameEnd's frame
	// end where a residency is listed due - a bound node drained for a push that asks a visit lists the one it is listed in, a
	// bind's report lists the one it reports to -, one pending release is not at rest or an expiry has come; else EndFrameListed.
	// A steady frame's end visits no residency and binds no bound node. Not quiet, and so visited each frame: a residency with
	// a task or fetch in flight, a move due or a streaming request to read. A change of the eviction delay's console
	// variable asks every residency for a rebind first: a node reads the delay at its bind; one of the retry delay lists
	// every residency waiting on a retry.
	void AdvanceFrameEnd(double NowSeconds, double WallSeconds);
	// The ends due of the residencies pending release; the bound nodes drained and the expiries come listed; then each
	// residency listed, standing in Residencies: its streaming request reported and its Advance, listed again behind it where
	// it is not quiet, its expiries pushed; then the bound nodes the walk pushed drained, and BindDrained; then, at
	// EndFrameSeconds where set, OnEndFrame of each visited and each listed by the walk and the binds.
	void AdvanceResidencies(double NowSeconds, double WallSeconds, const FRL5FrameEnd* FrameEnd, TOptional<double> EndFrameSeconds);
	// Each bound node on FrameEndDue's queue taken into DrainedBoundNodes, its Pushed taken and cleared ahead, so a push behind the
	// clear is drained again rather than lost, and the residency it is listed in listed where a push asked its visit.
	// Game thread.
	void DrainBoundNodes();
	// OnEndFrame of each residency listed on FrameEndDue at EndFrameSeconds: those a bind's report or the walk listed. Game
	// thread.
	void EndFrameListed(double EndFrameSeconds);
	// FRL5BoundNode::BindAtFrameEnd of each bound node drained, under FrameEndNumber; DrainedBoundNodes emptied. A frame end runs it
	// ahead of its walk's test, the residencies pending release still unvisited, and again behind the walk, so a rebind the
	// walk asked - a take, a publish, an eviction - is bound at the frame end that asked it. A push from the binds ahead is
	// bound behind the walk where one runs; one from the binds behind it is drained at the next frame end. Game thread.
	void BindDrained();
	// A residency and a time it expires at: its GetNextSampleSeconds or its GetNextRetrySeconds as its last visit found.
	struct FExpiry
	{
		double Seconds = 0.0;
		TWeakPtr<FRL5Residency> Residency;
	};
	struct FIsEarlier
	{
		bool operator()(const FExpiry& A, const FExpiry& B) const
		{
			return A.Seconds < B.Seconds;
		}
	};
	// Lists each residency of Heap whose expiry ListedSeconds names is before Seconds, or at it where bInclusive: the
	// eviction delay's expiry before NowSeconds, the retry delay's at WallSeconds or before. An entry for a time its
	// residency no longer expires at is dropped. Whether one was listed; one compare where the earliest is not due.
	static bool ListExpired(TArray<FExpiry>* Heap, double FRL5FrameEndListing::*ListedSeconds, double Seconds, bool bInclusive);
	// Pushes Seconds where it is earlier than ListedSeconds, which takes it.
	static void ListExpiry(TArray<FExpiry>* Heap, double* ListedSeconds, double Seconds, const TSharedRef<FRL5Residency>& Residency);
	// Set only where WorldsInTick is 0. Engine end-frame broadcasters other than the engine loop and a
	// compiling manager's flush reach the frame end too: the count, not the caller, carries the premise.
	TOptional<FRL5FrameEnd> MakeFrameEnd() const;
	// AdvanceFrameEnd at FApp::GetCurrentTime, the frame's time the nodes' updates stamp on, and FPlatformTime::Seconds.
	// Game thread.
	void OnEndFrame();
	// WorldsInTick's counters, on the game thread as UWorld::Tick.
	void OnWorldTickStart(UWorld* World, ELevelTick TickType, float DeltaSeconds);
	void OnWorldTickEnd(UWorld* World, ELevelTick TickType, float DeltaSeconds);
	// After a garbage collection: drops what the collected assets and meshes held.
	void OnPostGarbageCollect();
	// Keeps a residency taken out of Residencies in PendingRelease: nothing needs the units its fetch in flight brings,
	// which no read cancels - its task ends behind them.
	void QueueForRelease(const TSharedRef<FRL5Residency>& Residency);
	// FRL5BoundNode::MarkRebindDue of each bound node waiting for the residency of Key, whose entry goes. Game thread.
	void MarkWaitingRebindDue(const TObjectKey<const UDNA3Asset>& Key);

	TMap<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>> Residencies;
	// WaitForResidency's bound nodes, by the asset whose residency they wait for: an asset stands in one map or the other, its
	// bound nodes in Residencies' KeptAlive once one is made. Held weakly: a node's end leaves its bound node here dead, dropped at
	// the asset's next wait, its push, its collection - which asks the live ones a rebind - or Deinitialize.
	TMap<TObjectKey<const UDNA3Asset>, TArray<TWeakPtr<FRL5BoundNode>>> WaitingBoundNodes;
	// Taken out of Residencies: each makes one move, the Advance behind its task's end taking what the task made, unseen.
	// Destroyed at the first Advance with no task or fetch in flight and its rig held by nothing else - never inside a
	// node's Bind, never ahead of a node holding the rig; Deinitialize destroys them as they stand.
	TArray<TSharedRef<FRL5Residency>> PendingRelease;
	// Whether every residency of PendingRelease the last walk left has no task or fetch in flight, so only its holders keep
	// it: listed in SampleDue at the eviction delay, it forces no walk. Cleared by QueueForRelease and by a bound node drained
	// for a push that asks a visit. Game thread.
	bool bPendingReleaseRests = false;
	// AdvanceResidencies' residencies it visits, kept so a frame's walk allocates nothing once grown; empty outside the
	// walk, so it holds no residency alive. Game thread.
	TArray<TSharedRef<FRL5Residency>> StandingResidencies;
	TArray<TWeakPtr<FRL5Residency>> ListedResidencies;
	// DrainBoundNodes' bound nodes, kept so a frame end allocates nothing once grown; empty outside a frame end. Game thread.
	TArray<TSharedRef<FRL5BoundNode>> DrainedBoundNodes;
	// The number of the frame end binding now, stepped once a frame end that binds, ahead of its first drain: both of its
	// BindDrained bind under one number. Game thread.
	uint64 FrameEndNumber = 0;
	TSharedRef<FRL5FrameEndDue> FrameEndDue = MakeShared<FRL5FrameEndDue>();
	// Heaps, the earliest on top, on the application's time and the wall time.
	TArray<FExpiry> SampleDue;
	TArray<FExpiry> RetryDue;
	// a.RigLogic5.ResidencyEvictionDelay as the last frame end read it.
	float SampledEvictionDelaySeconds = 0.0f;
	// a.RigLogic5.ResidencyRetryDelay as the last frame end with a retry waiting read it.
	float SampledRetryDelaySeconds = 0.0f;
	FDelegateHandle PostGarbageCollect;
	FDelegateHandle EndFrame;
	FDelegateHandle WorldTickStart;
	FDelegateHandle WorldTickEnd;
	// The worlds between their tick's start and end broadcasts, the only span a worker evaluates a node in.
	int32 WorldsInTick = 0;
#if STATS
	// The DNA3 module's, from Initialize to Deinitialize - behind a hot reload's abandon of that module, the abandoned
	// one's: the live bytes of its Image, Rig and Instance categories, set as the three stats of these ids at each Advance.
	TSharedPtr<FDNA3MemoryResources> MemoryResources;
	TStatId ImageAllocatedBytesStat;
	TStatId RigAllocatedBytesStat;
	TStatId InstanceAllocatedBytesStat;
#endif
	// The test record: the calls of GetResidency so far, the tasks launched behind a walk to trigger its gate, the frame
	// ends that walked, the residencies their walks visited, the bound nodes they drained, and the binds of the frame ends.
	struct FTestRecord
	{
		uint32 NumResidencyLookups = 0;
		uint32 NumGatesTriggered = 0;
		uint32 NumWalks = 0;
		uint32 NumVisits = 0;
		uint32 NumBoundNodesDrained = 0;
		uint32 NumFrameEndBinds = 0;
	};
#if WITH_DEV_AUTOMATION_TESTS
	template <typename FWrite>
	void ForTestRecord(FWrite&& Write)
	{
		Write(TestRecord);
	}

	FTestRecord TestRecord;
	friend struct FRL5SharedRigsTestSeam;
#else
	template <typename FWrite>
	void ForTestRecord(FWrite&&)
	{
	}
#endif
#if WITH_EDITOR
	// The module's compiling manager walks these rigs from TakeCompilingManager, in Initialize, to
	// LetGoOfCompilingManager, in Deinitialize. Game thread.
	void TakeCompilingManager();
	void LetGoOfCompilingManager();

	// Not owned: FRL5Module's, held between those two calls for the frame's end, with no lookup of the module a frame.
	UE::RL5Module::Private::FRigCompilingManager* CompilingManager = nullptr;
	friend class UE::RL5Module::Private::FRigCompilingManager;
#endif

#if WITH_EDITOR
public:
	// The script-facing evaluation: a one-off on the game thread, never per frame; it reads or writes no node's instance.
	// A refusal is the returned status, an evaluation's also its result's error; the stats calls raise a null asset as a
	// script error besides. Off the game thread an evaluation is null, as every awaitable call of the plugin is.

	// One evaluation of the asset's rig on an instance of its own with one lane at rig LOD LOD, the named raw controls, by
	// the curves an anim graph drives them by, set to ControlValues clamped to [0, 1] as a node reads them, the rest at
	// their defaults. Complete inside the call where the rig stands at LOD; else it keeps LOD alive and completes from
	// the core ticker once the rig stands there or is refused (RigRefused). InvalidArgument: a null asset, a negative LOD,
	// unequal lengths, a value not finite, a name the rig holds no raw control of, a LOD the rig does not evaluate.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	RL5MODULE_API URL5EvaluationResult* EvaluateOnce(UDNA3Asset* Asset, const TArray<FName>& ControlNames, const TArray<float>& ControlValues, int32 LOD);

	// The standing rig's rl5::Stats; NoResidency where none stands (none is made), RigPending, RigRefused.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	RL5MODULE_API FRL5RigStats GetRigStats(UDNA3Asset* Asset);

	// What the standing rig's units are made from, from its rl5::Stats; NoResidency, RigPending, RigRefused as GetRigStats.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	RL5MODULE_API FRL5CompiledUnitsStatus GetCompiledUnitsStatus(UDNA3Asset* Asset);
#endif
};
