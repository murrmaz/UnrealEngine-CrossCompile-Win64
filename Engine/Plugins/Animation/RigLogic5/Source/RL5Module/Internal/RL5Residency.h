// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/UnrealString.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"

#include "DNA3Image.h"
#include "RL5ResidencyUpdate.h"
#include "RL5Configuration.h"
#include "RL5KeptAlive.h"
#include "RL5ResidencyStats.h"
#include "RL5ResidencyTask.h"
#include "RL5SharedRig.h"

#include <dna3/Types.h>
#include <n2io/PersistentId.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/types/Status.h>

class USkeletalMesh;
class USkeletalMeshComponent;
enum class EDNA3ResidencyPolicy : uint8;
enum class EDNA3EvictionPolicy : uint8;
enum class EDNA3ReadAheadPolicy : uint8;

// The rig of one DNA3 image and what of the image is resident for it, decided by the mesh LODs in use and the holders of
// the rig; its states and moves are stated in RL5Residency.cpp. Game thread.
class FRL5Residency : public TSharedFromThis<FRL5Residency>
{
public:
	// A mesh LOD past every rig's last: reported, it asks the rig's coarsest LOD.
	static constexpr int32 CoarsestLOD = MAX_int32;

	// Configuration: the one every rig of the residency is made with (FRL5Configuration::OfAsset), its composition the one
	// the image's asset names, none for fragments of one asset. Name leads the log lines. Policy, Eviction and ReadAhead
	// hold for the residency's life, for a streamed image alone; Representation until a window asked under Compiled does not all come
	// to stand, which makes it fall back to Source. LODLimit: the asset's (UDNA3Asset::GetLODLimit; null: every LOD), held to the
	// rig at the first use, which says once where it is held: no LOD outside it is evaluated or fetched for. FrameEndDue:
	// the subsystem's, set by each report, launch and rebind asked; null for a residency no frame end walks.
	static RL5MODULE_API TSharedRef<FRL5Residency> Create(const TSharedRef<FDNA3Image>& Image, const FRL5Configuration& Configuration, EDNA3ResidencyPolicy Policy, EDNA3EvictionPolicy Eviction, EDNA3ReadAheadPolicy ReadAhead, rl5::UnitRepresentation Representation, const FString& Name, const FDNA3LODLimit* LODLimit = nullptr,
		const TSharedPtr<FRL5FrameEndDue>& FrameEndDue = nullptr);
	// Waits for nothing. A task in flight is handed to a game thread task that ends its locked image there, never on a
	// thread a fetch's landing runs the task on; the rest, and the rig, end on the release's worker.
	~FRL5Residency();
	FRL5Residency(const FRL5Residency&) = delete;
	FRL5Residency& operator=(const FRL5Residency&) = delete;
	FRL5Residency(FRL5Residency&&) = delete;
	FRL5Residency& operator=(FRL5Residency&&) = delete;

	RL5MODULE_API TSharedRef<const FDNA3Image> GetImage() const;
	RL5MODULE_API n2io::PersistentId GetComposition() const;
	RL5MODULE_API const FString& GetName() const;
	RL5MODULE_API EDNA3ResidencyPolicy GetPolicy() const;
	RL5MODULE_API EDNA3EvictionPolicy GetEviction() const;
	RL5MODULE_API rl5::UnitRepresentation GetRepresentation() const;
	// The last Advance's finest mesh LOD in use; unset where none is.
	RL5MODULE_API TOptional<FRL5MeshLOD> GetFinestMeshLODInUse() const;
	RL5MODULE_API FRL5ResidencyStats GetStats() const;
	// The rig, null until a task made it; Fetch is Resident once a task validated the units fetched or RefuseRig refused
	// the rig, Failed behind a fetch whose reads failed or were cancelled until a later one brings them, else Pending. No
	// rig, Resident and Ok: the unit layout gate refused the units, for the residency's life.
	RL5MODULE_API FRL5RigResult GetRig() const;
	// GetRig, the rig taken by its caller: no longer evicted for its askers' deaths alone.
	RL5MODULE_API FRL5RigResult TakeRig();
	// Whether anything but the residency holds the rig. The rig is handed out on the game thread alone, so a false answer
	// stands until its next GetRig.
	RL5MODULE_API bool IsRigHeld() const;
	// Mesh LOD MeshLOD in use this frame; unset while the node's mesh LOD is not real, which reports no LOD and launches
	// nothing. An ended first use the frame end has not taken is taken here, waiting for nothing: the Bind behind it finds
	// the rig; a steady node runs no bind, and the frame end's take asks its rebind, for the frame behind. A LOD reported
	// finer than the last Advance's finest launches its arrival here where one is due. Component, Mesh and BoundNode
	// (optional) are handed by a node's Bind alone, a LOD reported or not: the asker, whose evaluation a move of the
	// residency joins, its mesh, mapped by the task that makes the rig, and the node's FRL5BoundNode, ListBoundNode's,
	// which holds the LOD reported.
	RL5MODULE_API void KeepAlive(TOptional<FRL5MeshLOD> MeshLOD, USkeletalMeshComponent* Component = nullptr, const USkeletalMesh* Mesh = nullptr, FRL5BoundNode* BoundNode = nullptr);
	// A node's FRL5BoundNode, listed here from now on, its Residency this one; RemoveBoundNode of the one it was listed in first, by the
	// bind. Game thread.
	void ListBoundNode(const TSharedRef<FRL5BoundNode>& BoundNode);
	// The bound node listed here no more: FRL5KeptAlive::RemoveBoundNode, and the frame end behind samples the LOD it leaves. Game
	// thread.
	void RemoveBoundNode(FRL5BoundNode& BoundNode);
	// Every bound node listed is bound again at the frame end behind: the one way a change of what a node's Bind finds of
	// the residency reaches a node, whose steady frame reads none of it. Game thread.
	RL5MODULE_API void MarkRebindDue();
	// The finest LOD the streaming of a mesh the rig holds asks beyond its resident LODs, reported without a bound node where an
	// arrival can be due (IsStreamingRequestRead); a request withdrawn is reported no more and goes out of use behind the
	// eviction delay as any LOD. Game thread, at a frame's end ahead of the Advance.
	void ReportStreamingRequest();
	// Whether the residency makes no move until a LOD is reported, a rebind is asked, a task is launched,
	// GetNextSampleSeconds comes or GetNextRetrySeconds does at WallSeconds: no task or fetch in flight, no streaming
	// request to read, and IsSteady at the last Sample's finest LOD, or no rig and nothing fetched with no LOD in use or
	// a refusal standing, or a rig kept with no LOD in use, or a LOD in use whose one move left is a missed fetch's retry,
	// held off. A refusal changes only with a residency made anew - an image replaced, an asset collected or released -,
	// each of which asks the walk.
	bool IsQuiet(double WallSeconds) const;
	// The application time the residency is visited at with no report, launch or rebind: a LOD in use going out of use, or,
	// a rig kept with no LOD in use, one eviction delay behind NowSeconds, its visit's.
	double GetNextSampleSeconds(double NowSeconds) const;
	// The wall time a missed fetch is retried at; the largest double with no miss, with one HasRetryWork finds nothing to
	// fetch again for, or under a retry delay of 0 or less, which retries none.
	double GetNextRetrySeconds() const;
	// a.RigLogic5.ResidencyRetryDelay.
	static RL5MODULE_API float GetRetryDelaySeconds();
	// Lists the residency on FrameEndDue's list where it is on none and the subsystem walks it; game thread.
	void MarkFrameEndDue();
	// Taken out of the subsystem's residencies: no frame end visits it again, and it lists itself on none.
	void LeaveFrameEnds();
	bool IsOnFrameEnds() const;
	FRL5FrameEndListing FrameEndListing;
	// a.RigLogic5.ResidencyEvictionDelay.
	static RL5MODULE_API float GetEvictionDelaySeconds();
	// One move; whether it moved. NowSeconds is the eviction delay's clock, the application's time the bound nodes' stamps
	// are on; WallSeconds the retry delay's, FPlatformTime::Seconds, which a loop with no frames advances too. A move
	// that changes a standing rig or its mappings is made under a FrameEnd alone, with none it waits and its first wait
	// logs one line; a first use changes none. Gate: the walk's, null outside one; a take's next pass is launched with none.
	RL5MODULE_API bool Advance(double NowSeconds, double WallSeconds, const FRL5FrameEnd* FrameEnd = nullptr, TOptional<UE::Tasks::FTaskEvent>* Gate = nullptr);
	// The frame end's own step, behind every Advance of its walk.
	RL5MODULE_API void OnEndFrame(double NowSeconds);
	// Takes an ended task's result into the residency, or launches an arrival's next pass; whether it took one. An
	// arrival's waits for a FrameEnd and for a join that runs no game code. It reads the last Advance's sample alone. A null
	// FrameEnd is a take outside a frame's end. Gate: the walk's, null outside one.
	RL5MODULE_API bool TakeCompletedTask(double WallSeconds, const FRL5FrameEnd* FrameEnd, TOptional<UE::Tasks::FTaskEvent>* Gate);
	// Discards an ended task's result unseen; an arrival's under a FrameEnd alone, null outside a frame's end. Called only where no node evaluates the
	// rig and no arrival is out: a residency pending release, or its destruction.
	RL5MODULE_API void ReleaseCompletedTask(const FRL5FrameEnd* FrameEnd);
	// Advances until no move is made, waiting on the game thread for the task in flight and, with no rig and a LOD reported
	// or in use, for a fetch whose locked image ended. With no FrameEnd it waits for no part of an arrival.
	RL5MODULE_API void Finish(double NowSeconds, double WallSeconds, const FRL5FrameEnd* FrameEnd);
	RL5MODULE_API void WaitForTask();
	// FRL5KeptAlive::JoinEvaluations of its askers: at exit, ahead of ReleaseCompletedTask, so the release finds none.
	// Gate: the walk's, null outside one.
	bool JoinEvaluations(TOptional<UE::Tasks::FTaskEvent>* Gate);
	RL5MODULE_API bool HasTaskInFlight() const;
	// What the editor's compile count counts.
	RL5MODULE_API bool HasFirstUseInFlight() const;
	RL5MODULE_API bool IsTaskComplete() const;
	// The bytes of the image's resident units as last counted through a locked image.
	RL5MODULE_API uint64 GetResidentSize() const;
	// Counts them where a locked image is to be had, and hands the count to the image.
	RL5MODULE_API void RecordResidentSize();
	// Purges the rig's holders of collected meshes, and the meshes and components that asked of collected ones.
	RL5MODULE_API void Purge();
	// Refuses the rig of an image of compiled units only (FDNA3Image::HoldsEveryRigUnit false) as Refused, in one Error:
	// no rig, Refused and Resident stand for the residency's life, nothing is fetched or claimed, a rebind is asked. At
	// the residency's making, ahead of any claim.
	void RefuseRig(const rl5::Result& Refused);

	// Ends Released on the release's worker: freeing a rig, a plan, a mapping or names is a hitch on the game thread and on
	// an evaluating thread. Ended in launch order. Any thread.
	template <typename FReleased>
	static void ReleaseOnAWorker(FReleased Released);
	// A node's let-go of what it held of Rig's, and a holder's that Rig's table replaced or dropped: one launch a let-go
	// that holds anything, whatever else holds it, so the last reference always ends on the release's worker. Any thread.
	static RL5MODULE_API void ReleaseOnAWorker(const FRL5SharedRig& Rig, TSharedPtr<const FRL5MeshCapture>&& Mesh, TSharedPtr<const FRL5MeshMapping>&& Mapping);
	// Returns once everything handed to the release's worker has ended there; it waits, so never in a frame.
	static RL5MODULE_API void WaitForReleases();

	// Durations in FPlatformTime seconds and numbers, each summed since the residency was made; a result its release
	// discards is not counted.
	struct FStepRecord
	{
		double PublishTakenSeconds = 0.0;
		double FirstUseTakenSeconds = 0.0;
		double FirstUseSeconds = 0.0;
		// Of FirstUseSeconds, the parts of the first uses' tasks: the commit of the fetch's answers, the units filter
		// and the unit layout gate over it, the library's create (each module's restore or compile and
		// the plan's link), and the mappings of the meshes the task was handed; the names' read is NamesSeconds.
		double CommitSeconds = 0.0;
		double UnitLayoutSeconds = 0.0;
		double CreateSeconds = 0.0;
		double MappingsSeconds = 0.0;
		double GateSeconds = 0.0;
		double CompileSeconds = 0.0;
		// The reading of the rig's names: of CompileSeconds an arrival's behind its compile, of FirstUseSeconds a first
		// use's behind the library's create.
		double NamesSeconds = 0.0;
		// The whole reads of the rig's names behind NamesSeconds.
		uint32 NumNamesReads = 0;
		double LinkSeconds = 0.0;
		double MapSeconds = 0.0;
		double UnloadSeconds = 0.0;
		// From each task's launch to its start on its worker; of one behind a fetch, apart, with the fetch's reads.
		double TaskStartSeconds = 0.0;
		double LongestTaskStartSeconds = 0.0;
		double FetchSeconds = 0.0;
		double AdvanceSeconds = 0.0;
		double LongestAdvanceSeconds = 0.0;
		double ReserveSeconds = 0.0;
		double ScheduleSeconds = 0.0;
		double PublishSeconds = 0.0;
		double IssueSeconds = 0.0;
		// Of IssueSeconds, the units filter each fetch is asked through.
		double FilterSeconds = 0.0;
		uint32 NumIssuesOffTheGameThread = 0;
		// The first uses' walks of the rig names' units, each on its issue.
		uint32 NumNamesWalks = 0;
		uint64 NumBytesUnloaded = 0;
		// The units and payload bytes the fetches of the tasks taken read, a fetch that did not land apart.
		uint32 NumUnitsFetched = 0;
		uint64 NumBytesFetched = 0;
		// Every window handed to an issue; the tasks taken, but a first use's whose fetch did not bring its units.
		uint32 NumFetches = 0;
		uint32 NumFirstUses = 0;
		uint32 NumPublishes = 0;
		uint32 NumUnloads = 0;
		uint32 NumListings = 0;
		uint32 NumReservations = 0;
		uint32 NumReservationsEnded = 0;
		uint32 NumSourceFallbacks = 0;
		uint32 NumComponentsJoined = 0;
		// The Advances with no task in flight that IsSteady did not return from: those that read the image.
		uint32 NumUnsteadyAdvances = 0;
		// The KeepAlives a node's bound node was handed to with a LOD: its binds that reported one.
		uint32 NumBoundNodeReports = 0;
		// The MarkRebindDue calls.
		uint32 NumRebindsAsked = 0;
		// Of the units the rig holds behind the last task taken, as the library's stats count them: those restored from
		// their compiled unit, those compiled from source behind a refused restore, and of the restored those the library
		// adapted to the run-time configuration.
		uint32 NumRestoredUnits = 0;
		uint32 NumRefusedUnits = 0;
		uint32 NumAdaptedUnits = 0;
	};

private:
	friend struct FRL5SharedRigsTestSeam;

	using FTaskResult = FRL5ResidencyTask::FTaskResult;
	using FFirstUse = FRL5ResidencyTask::FFirstUse;
	using FClaimedMesh = FRL5ResidencyTask::FClaimedMesh;
	using EFetch = FRL5ResidencyTask::EFetch;
	using ETask = FRL5ResidencyTask::ETask;

	// What a node or a holder lets go: a capture and a mapping, each the last reference.
	struct FNodeRelease
	{
		TSharedPtr<const FRL5MeshCapture> Mesh;
		TSharedPtr<const FRL5MeshMapping> Mapping;

		template <typename FWrite>
		void ForTestRecord([[maybe_unused]] FWrite&& Write)
		{
#if WITH_DEV_AUTOMATION_TESTS
			Write(Counts);
#endif
		}

#if WITH_DEV_AUTOMATION_TESTS
		// The rig's test record.
		TSharedPtr<FRL5ReleaseCounts> Counts;
#endif
	};

	FRL5Residency(const TSharedRef<FDNA3Image>& InImage, const FRL5Configuration& InConfiguration, EDNA3ResidencyPolicy InPolicy, EDNA3EvictionPolicy InEviction, EDNA3ReadAheadPolicy InReadAhead, rl5::UnitRepresentation InRepresentation, const FString& InName, const FDNA3LODLimit& InLODLimit);

	template <typename FWrite>
	void ForTestRecord(FWrite&& Write)
	{
#if WITH_DEV_AUTOMATION_TESTS
		Write(TestRecord);
#endif
	}

	bool AdvanceIdle(double WallSeconds, const FRL5FrameEnd* FrameEnd, TOptional<UE::Tasks::FTaskEvent>* Gate);
	// Whether an Idle residency has no move due at Finest, the last Sample's: its rig stands, a LOD in use, with neither an
	// arrival nor a retire due; every unit fetched was unloaded, no fetch missed, the layout gate passed and no holder was
	// added unmapped. AdvanceIdle returns at once on it, reading nothing of the image: a steady residency costs the tick
	// this one test.
	bool IsSteady(TOptional<FRL5MeshLOD> Finest) const;
	// The LOD limit held to the rig of Locked's image, the first call's from then on; that call logs one warning where
	// the limit is held.
	const FDNA3LODLimit& HoldLODLimit(const FDNA3LockedImage& Locked);
	bool LaunchFirstUse(TOptional<UE::Tasks::FTaskEvent>* Gate);
	void LaunchWholeImagesTask(TOptional<UE::Tasks::FTaskEvent>* Gate);
	void LaunchTask(FDNA3ImageLock<UE::DNA3Module::FMutableResidency>&& Locked, EFetch Fetched, TOptional<FFirstUse>&& FirstUse, TOptional<FRL5ResidencyUpdate>&& Arrival, TOptional<UE::Tasks::FTaskEvent>* Gate);
	bool LaunchArrival(FRL5RigLOD WindowFirstLOD, TOptional<UE::Tasks::FTaskEvent>* Gate);
	void LaunchArrivalAt(FRL5MeshLOD MeshLOD);
	// KeepAlive's take of a first use whose task ended, with no frame end; inside a transaction, at its commit: the take
	// hands results to the release's worker and may launch a task.
	void TakeCompletedFirstUse();
	// Whether the standing rig has an arrival due at FinestLOD: finer than its first LOD, the image streamed, no arrival refused.
	bool IsArrivalDue(TOptional<FRL5MeshLOD> FinestLOD) const;
	// Whether the standing rig has a retire due at FinestLOD (EvictUnusedLODs): coarser than its first LOD under WhenUnused,
	// the image streamed, no arrival refused.
	bool IsRetireDue(TOptional<FRL5MeshLOD> FinestLOD) const;
	// Whether ListLiveHolders(Unmapped) lists Holder: no mapping, and names that may map it.
	bool IsHolderUnmapped(const FRL5PublishedMapping& Holder) const;
	// Whether a holder added unmapped has its pass Map to launch at Finest: none waits where the pass reads the rig's names
	// (ReadsNames of an unmapped holder's record) while bRetryHeldOff or no LOD is in use, as every fetch waits. A LOD reported,
	// the retry's expiry or a sample lists the residency again.
	bool IsMapPassDue(TOptional<FRL5MeshLOD> Finest, bool bRetryHeldOff) const;
	// Whether a pass Map over a holder of Record reads the rig's names behind a fetch of their units: the record refused, the
	// rig has read none, the image holds them and no arrival was refused.
	bool ReadsNames(const TOptional<FRL5RecordVerdict>& Record) const;
	// Whether a held mesh's streaming request can make an arrival due: ReadAhead WhenMeshStreams, the rig streamed and
	// standing past the limit's finest LOD, a bound node's LOD in use, no arrival refused. A request reported keeps no LOD in use
	// of itself. Under Never false at its first term: the residency is never left not quiet, so never listed, for it.
	bool IsStreamingRequestRead() const;
	// Mesh's streaming state, unset where the engine holds none valid; TestStreamingState where a test set it.
	TOptional<FRL5MeshStreamingState> GetStreamingState(const USkeletalMesh& Mesh) const;
	// Whether a missed fetch's retry is held off at WallSeconds: while the retry delay is 0 or less, else until the delay
	// behind the miss ends.
	bool IsRetryHeldOff(double WallSeconds) const;
	// Whether a missed fetch has a fetch to issue again with Finest in use: none with no LOD in use; behind no rig the
	// first use's; beside the rig an arrival due or a holder unmapped, a names fetch's. A miss with none stands, and lists
	// no retry and keeps no visit until a report, a holder or a rebind gives it one.
	bool HasRetryWork(TOptional<FRL5MeshLOD> Finest) const;
	// Whether no LOD is in use at Finest under a rig IsRigKept keeps, nothing fetched and no pass Map due.
	bool IsRigKeptWithNoLODInUse(TOptional<FRL5MeshLOD> Finest) const;
	// Whether the standing rig outlives every LOD's use: something holds it, or nobody took it and a node that asked it
	// lives: one past its threshold or never updated keeps it for its life.
	bool IsRigKept() const;
	bool IsUnloadDue() const;
	bool EvictUnusedLODs(const FRL5FrameEnd& FrameEnd, TOptional<UE::Tasks::FTaskEvent>* Gate);
	// The rig itself dropped behind the eviction delay where IsRigKept is false; whether it was. Its callers find no LOD
	// in use.
	bool EvictUnusedRig();
	// Pass Map of Holders, whole from FirstLOD. Behind a fetch of the names' units of the rig's window, which the pass
	// gates and reads the names from, where ReadsNames of a listed holder's record. AdvanceIdle launches it where
	// IsMapPassDue. Locked is left as it was where nothing is launched.
	bool LaunchMapPass(FDNA3ImageLock<UE::DNA3Module::FMutableResidency>&& Locked, FRL5RigLOD FirstLOD, FRL5HolderListing&& Holders, TOptional<UE::Tasks::FTaskEvent>* Gate);
	// The handlers of a task TakeCompletedTask took: a first use's, or an arrival's, which OnArrivalTaskCompleted hands to
	// its pass's. WallSeconds is the take's caller's one read of the wall clock: no handler or action reads it again.
	void OnFirstUseCompleted(double WallSeconds, FTaskResult& Result);
	void OnArrivalTaskCompleted(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	void OnGatePassCompleted(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	void OnCompilePassCompleted(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	void OnLinkPassCompleted(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	// Pass Map's end: Publish, but behind a names fetch that failed or a names gate that refused.
	void OnMapPassCompleted(double WallSeconds, FTaskResult& Result);
	// The actions the handlers take. RecordTake runs at every take, ahead of its handler.
	void RecordTake(double WallSeconds, FTaskResult& Result);
	// The rig a first use made, or its refusal, and the holders it mapped made the residency's.
	void PublishFirstUse(FTaskResult& Result);
	// Whether every fragment of the arrival was reserved.
	bool ReserveArrival(const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	void LaunchNextPass(FRL5ResidencyUpdate::EPass Pass, FTaskResult& Result);
	// Behind a pass Compile or Link whose result stands: the plan scheduled and, by its answer, the arrival linked again,
	// refused, published whole, or, short of its window, a refusal, a fallback to Source or a miss recorded and pass Map launched.
	void ScheduleArrival(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result);
	void GiveUpArrival(double WallSeconds, const FRL5FrameEnd& FrameEnd, FTaskResult& Result, const TCHAR* NotResidentWhy);
	void EndReservations(const FRL5FrameEnd& FrameEnd, FRL5ResidencyUpdate& Arrival);
	void RefuseArrival(const FDNA3LockedImage& Locked, const FString& Why);
	void Publish(double WallSeconds, FTaskResult& Result);
	// The retry delay runs from WallSeconds; one Warning until a later fetch lands.
	void RecordMissedFetch(double WallSeconds, ERL5ImageFetch InFetchState, const FDNA3LockedImage& Locked, const TCHAR* Why);
	// Whether the residency fell back to Source on the refusal: false where it was not asked under Compiled, and for an image of
	// compiled units only (FDNA3Image::HoldsEveryRigUnit false), whose callers refuse the work. Game thread.
	bool FallBackToSource(rl5::UnitRepresentation AskedIn, const TCHAR* Why);
	// Sets the holder's SkeletonFrame from its mapping where that mapping is the whole rig's and none is set; a refusal is
	// one warning and one editor load errors message, naming the mesh MeshKey resolves to and the asset, none where it
	// resolves to none. Game thread, where a mapping is taken into its holder.
	void TakeSkeletonFrame(TObjectKey<const USkeletalMesh> MeshKey, FRL5PublishedMapping& Holder) const;
	// Sets the holder's Record from the pass that parsed it, where it is unset, with one Log line for a record its capture
	// carries that was refused; then judges a holder left unmapped behind a refused record under a rig that read no names:
	// mapped by the next pass Map, which reads them, where the image holds them and no arrival is refused; else not
	// driven, bNoNames, with one error naming the mesh and why. Game thread, where a mapping is taken into its holder.
	void TakeRecord(TObjectKey<const USkeletalMesh> MeshKey, FRL5PublishedMapping& Holder, const TOptional<FRL5RecordVerdict>& Record);
	// The rig's non-const face; null unless Idle with a rig standing.
	FRL5RigLogic* GetRigLogic(const FRL5FrameEnd& FrameEnd);
	// The rig's holders Filter takes.
	FRL5HolderListing ListLiveHolders(ERL5HolderFilter Filter);
	static void CountTheDestroyed(FRL5ResidencyUpdate& Released);
	static void CountTheDestroyed(FNodeRelease& Released);
	template <typename FReleased>
	static void CountTheDestroyed(FReleased&)
	{
	}
	// The one Error of a compiled unit refused, Why naming what was refused, Then what the residency does about it. A
	// mismatch the cooked metadata states never reaches it: the units filter keeps that module's source in the same window.
	void LogCompiledUnitRefused(const TCHAR* Why, const TCHAR* Then) const;
	// Its line over an image of compiled units only, where a rig made or an arrival published NumFromSource units its
	// restores refused, NumDamaged of them the library counts damaged, compiled from the source the asset holds, of the
	// rig's NumUnits: the rig kept.
	void LogCompiledFromSource(uint32 NumFromSource, uint32 NumDamaged, uint32 NumUnits) const;
	// An empty Locked leaves the last count standing.
	void CountResidentSize(const FDNA3LockedImage& Locked);

	TSharedRef<FDNA3Image> Image;
	FRL5Configuration Configuration;
	EDNA3ResidencyPolicy Policy;
	EDNA3EvictionPolicy Eviction;
	EDNA3ReadAheadPolicy ReadAhead;
	rl5::UnitRepresentation Representation;
	FString Name;
	// Create's, until HoldLODLimit holds it to the rig.
	FDNA3LODLimit LODLimit;
	bool bLODLimitHeld = false;
	FRL5KeptAlive KeptAlive;
	// A Bind or a caller took the rig since the first use that made it; until then the rig is not evicted while a node
	// that asked it lives, so one asker's fetch is never made twice.
	bool bRigTaken = false;
	FRL5ResidencyTask Task;
	FRL5FetchState Fetch;
	// An Arrival's result waited for a frame's end since its task ended.
	bool bPublishWaitLogged = false;
	// Nothing finer than the rig's first LOD is fetched again.
	bool bArrivalRefused = false;
	// The image holds bytes of every unit the rig's names are read from, as the issue of the last first use taken found:
	// every cook keeps them. False: a holder with no record it accepts is not driven.
	bool bImageHoldsNames = true;
	// The first rig made under Compiled reported the units it compiles from source, once.
	bool bCompiledUnitsChecked = false;
	dna3::Result ImageResult;
	TSharedPtr<FRL5SharedRig> Rig;
	rl5::Result RigResult;
	// The meshes KeepAlive named ahead of the rig, read for its task.
	TArray<FClaimedMesh> ClaimedMeshes;
	TSharedPtr<FRL5FrameEndDue> FrameEndDue;
#if WITH_DEV_AUTOMATION_TESTS
	FStepRecord TestRecord;
	// Read in place of every held mesh's streaming state where set.
	TOptional<FRL5MeshStreamingState> TestStreamingState;
#endif
};
