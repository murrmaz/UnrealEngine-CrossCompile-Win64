// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Misc/Optional.h"
#include "Tasks/Task.h"
#include "Templates/SharedPointer.h"
#include "UObject/WeakObjectPtr.h"

#include "DNA3Image.h"
#include "RL5ResidencyUpdate.h"
#include "RL5KeptAlive.h"
#include "RL5MeshMapping.h"
#include "RL5SharedRig.h"

#include <dna3/Types.h>
#include <n2io/PersistentId.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/types/Status.h>

class IDNA3ImageExtension;
class USkeletalMesh;

// What the residency's fetches left: the verdict GetRig hands out, and the misses.
struct FRL5FetchState
{
	ERL5ImageFetch Status = ERL5ImageFetch::Pending;
	// A fetch was issued since the units were last unloaded; a taken result that unloaded clears it.
	bool bFetched = false;
	// The last fetch did not bring every unit, at MissedSeconds.
	bool bMissed = false;
	bool bMissLogged = false;
	double MissedSeconds = 0.0;
	// The first rig LOD of the window last fetched for.
	FRL5RigLOD FirstLOD;
};

// The residency's one task in flight. Every task runs on a worker where the scheduler has one, inline on the launching
// thread where it has none; a task behind a fetch where its reads land inside the issue: the locked image it is handed is
// a token no task asks for again, so a task run inside its launch waits for nothing. Game thread.
class FRL5ResidencyTask
{
public:
	// A mesh a node's Bind named ahead of the rig: the task that makes the rig maps it too.
	struct FClaimedMesh
	{
		TWeakObjectPtr<const USkeletalMesh> Mesh;
		TSharedRef<const FRL5MeshCapture> Capture;
	};

	// The task that makes the rig: whole from FirstLOD to LODLimit's coarsest, each mesh reported ahead of it mapped there.
	struct FFirstUse
	{
		FRL5RigLOD FirstLOD;
		// The residency's, held to the rig.
		FDNA3LODLimit LODLimit;
		// The residency's at the launch.
		rl5::UnitRepresentation Representation = rl5::UnitRepresentation::Source;
		TArray<FClaimedMesh> Meshes;
		// Set first at the issue, which owns the locked image on its worker: the image holds bytes of every unit the names
		// are read from. False: the rig reads no names and maps a mesh by its record alone. A whole image's first use,
		// issued by none, leaves it true, HoldsBytesOf's own answer for a whole image. The residency takes it at the take.
		bool bImageHoldsNames = true;
		// Set at the issue ahead of the rig's units filter (for a whole image, on the task ahead of the rig): the image's
		// record key and each claimed mesh's record verdict (parallel to Meshes). The key, where no claimed mesh carries a
		// record or the issue's walk was refused, on the task ahead of the rig.
		TOptional<FRL5RecordKey> RecordKey;
		// Parsed whole at the issue, where an arrival's (FRL5ResidencyUpdate::Holders' Records) are parsed on its task as its pass needs
		// them: whether the rig reads its names, which shapes the first use's fetch, rests on them.
		TArray<FRL5RecordVerdict> Records;
		// Parallel to Meshes once the rig is made; null for a mesh neither a record nor the rig's names map.
		TArray<TSharedPtr<const FRL5MeshMapping>> Mappings;

		// Whether the rig reads its names from the image: it holds their units, and no mesh is claimed or some claimed
		// mesh's record is refused. Read once Records is set.
		bool ReadsNames() const
		{
			return bImageHoldsNames && (Records.IsEmpty() || Records.ContainsByPredicate([](const FRL5RecordVerdict& Each) { return Each.HasError(); }));
		}
	};

	struct FTaskRecord
	{
		// On the task's worker.
		double TaskSeconds = 0.0;
		// Of TaskSeconds, the reading of the rig's names: an arrival's behind its compile, a first use's behind the
		// library's create.
		double NamesSeconds = 0.0;
		// The whole reads of the rig's names behind NamesSeconds: a first use's behind the rig it made, an arrival's behind
		// pass Compile's every compiled id.
		uint32 NumNamesReads = 0;
		// Of TaskSeconds: the commit of the fetch the task was launched behind; a first use's units filter and the unit
		// layout gate over it, its library's create, and its mappings of the meshes it was handed.
		double CommitSeconds = 0.0;
		double UnitLayoutSeconds = 0.0;
		double CreateSeconds = 0.0;
		double MappingsSeconds = 0.0;
		uint64 NumBytesUnloaded = 0;
		// Of the fetch the task was launched behind, as FDNA3ImageLock::Fetch hands them back: the units it asked its byte
		// source to read, and their payload bytes.
		uint32 NumUnitsFetched = 0;
		uint64 NumBytesFetched = 0;
		// On the task that issued the fetch the task was launched behind; of it, the units filter the fetch is asked through.
		double IssueSeconds = 0.0;
		double FilterSeconds = 0.0;
		bool bIssuedOffTheGameThread = false;
		// The issue of a first use walked the rig names' units.
		bool bNamesWalked = false;
	};

	struct FTaskResult
	{
		// Moved into the task at its launch and back here. Declared first: what the rest holds into the image's fragments
		// ends ahead of it.
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked;
		// The registered image extension at the launch, read on the game thread and never written behind it: what the
		// task's units filter asks the rig unit types of.
		const IDNA3ImageExtension* Extension = nullptr;
		// The task's Commit of the fetch it was launched behind, its first act; Done behind none. Not Done: nothing else ran.
		n2io::ReadResult::Status Fetched = n2io::ReadResult::Status::Done;
		dna3::Result ImageResult;
		TSharedPtr<FRL5SharedRig> Rig;
		rl5::Result RigResult;
		TOptional<FFirstUse> FirstUse;
		// Set for a task over a rig that stands: its result waits for a frame's end. Neither set: the task unloads alone.
		TOptional<FRL5ResidencyUpdate> Arrival;
		bool bUnloaded = false;
		// The task's start on its worker: the fetch wait stat's, and the record's.
		uint64 StartCycles = 0;
	#if WITH_DEV_AUTOMATION_TESTS
		FTaskRecord TestRecord;
	#endif

		template <typename FWrite>
		void ForTestRecord(FWrite&& Write)
		{
	#if WITH_DEV_AUTOMATION_TESTS
			Write(TestRecord);
	#endif
		}
	};

	struct FRecord
	{
		// The tests' hold on the next launch's first task, which that launch takes: the issue behind a fetch, the task
		// itself behind none; and the last issue task launched.
		TOptional<UE::Tasks::FTaskEvent> LaunchHeld;
		UE::Tasks::TTask<FTaskResult> LastIssue;
		// The waits for a task in flight made on the game thread.
		uint32 NumTaskWaitsOnTheGameThread = 0;
	};

	enum class ETask : uint8
	{
		FirstUse,
		Arrival,
		Unload,
	};

	// What a launch fetches ahead of the task: nothing, or the window of its first use or its arrival.
	enum class EFetch : uint8
	{
		None,
		Window,
	};

	// Where IssueFetch runs: inline at the launch, or on a worker where FDNA3ImageLock::Fetch may run off the game thread
	// (a cooked game).
	enum class EIssue : uint8
	{
		Inline,
		OnAWorker,
	};

	explicit FRL5ResidencyTask(EIssue InIssue);
	FRL5ResidencyTask(const FRL5ResidencyTask&) = delete;
	FRL5ResidencyTask& operator=(const FRL5ResidencyTask&) = delete;

	// Moves Locked into the task. Behind Window, OnFetched is made the image's ExpectFetch and Locked moves first into
	// IssueFetch's task, issued as EIssue says; the task runs behind OnFetched and that task's end, no frame's end between
	// the reads and it, and none polling them. Configuration: the residency's, copied into the task. Gate: the frame end's,
	// null for none: where the task issues on a worker, its first task waits for it, the event made here at the first
	// launch that asks for it; the game thread still makes every handle, and the thread that triggers it schedules and
	// wakes for what waits on it. An inline task a prerequisite unlocks runs on the unlocking thread: one issued inline
	// takes no gate.
	void Launch(FDNA3ImageLock<UE::DNA3Module::FMutableResidency>&& Locked, EFetch Fetched, TOptional<FFirstUse>&& FirstUse, TOptional<FRL5ResidencyUpdate>&& Arrival, const FRL5Configuration& Configuration, TOptional<UE::Tasks::FTaskEvent>* Gate);
	// Game thread: launches one task that triggers Gate's event and leaves Gate unset, so a launch behind makes a new one;
	// with Gate null or unset, nothing. Whether it launched. Called behind the walk and ahead of every join inside it: no
	// code that can wait for a residency's task, or for the collection of an asset whose task is out - a join's
	// post-evaluation is game code - runs while a task of the walk waits for an untriggered gate.
	static bool TriggerGate(TOptional<UE::Tasks::FTaskEvent>* Gate);
	// From the launch to the take, or the hand-off, that ends what it made.
	bool IsInFlight() const;
	// From the task's end on its worker to its take; a true answer stands until then.
	RL5MODULE_API bool IsComplete() const;
	ETask GetTaskInFlight() const;
	// The ended task's result, ahead of its take.
	RL5MODULE_API const FTaskResult& GetResult();
	// The ended task's result; none is in flight behind it.
	FTaskResult Take();
	// The task in flight, none left here.
	UE::Tasks::TTask<FTaskResult> HandOff();
	// Returns once the task in flight, if one is, has ended - one behind a fetch once its issue has ended and its reads
	// have landed; a task not yet started may run here, on the calling thread.
	void Wait();
	// At the last launch: its clock, and whether it was behind a fetch.
	uint64 GetLaunchCycles() const;
	bool IsBehindAFetch() const;
	static uint64 ResidentSizeOf(const FDNA3LockedImage& Locked);
	// The units every window of a fetch of Locked's rig under Configuration in Representation can ask, at every LOD of
	// the rig, each fragment at the own LODs those pair, the pairs' where bReadsNames: what the game fetches and the cook
	// keeps, one filter. It ends before Locked.
	RL5MODULE_API static TUniquePtr<const n2io::ImageFilter> MakeRigUnits(const IDNA3ImageExtension* Extension, const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation, bool bReadsNames);

private:
	friend struct FRL5SharedRigsTestSeam;

	template <typename FWrite>
	void ForTestRecord(FWrite&& Write)
	{
#if WITH_DEV_AUTOMATION_TESTS
		Write(TestRecord);
#endif
	}

	static FTaskResult Run(FTaskResult&& Handed, const FRL5Configuration& Configuration);
	static FTaskResult RunFirstUse(FTaskResult&& Result, FFirstUse&& FirstUse, const FRL5Configuration& Configuration);
	static FTaskResult RunArrival(FTaskResult&& Result, FRL5ResidencyUpdate&& Arrival, const FRL5Configuration& Configuration);
	static FTaskResult RunUnload(FTaskResult&& Result);
	// Arrival's CaptureRigNames, timed and counted in Ran's record; nothing where it reads no names.
	static void ReadArrivalNames(FTaskResult& Ran, FRL5ResidencyUpdate& Arrival, const FRL5Configuration& Configuration);
	// The locked image's holder: what the window of Handed's arrival adds to its rig's, from the rig's fragment LODs, or the
	// window of its first use from the image under Configuration's composition; then the Fetch of it. A first use over an
	// image whose layout holds no bytes of a unit its rig reads is refused in RigResult instead, OnFetched triggered and
	// nothing read.
	static FTaskResult IssueFetch(FTaskResult&& Handed, const FRL5Configuration& Configuration, UE::Tasks::FTaskEvent OnFetched);

	UE::Tasks::TTask<FTaskResult> Task;
	ETask TaskInFlight = ETask::FirstUse;
	EIssue Issue = EIssue::Inline;
	uint64 LaunchCycles = 0;
	bool bBehindAFetch = false;
#if WITH_DEV_AUTOMATION_TESTS
	FRecord TestRecord;
#endif
};
