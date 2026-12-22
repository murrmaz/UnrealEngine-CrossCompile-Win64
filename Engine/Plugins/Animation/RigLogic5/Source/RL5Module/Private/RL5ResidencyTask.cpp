// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5ResidencyTask.h"

#include "DNA3ImageBulkData.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RL5Configuration.h"
#include "RL5MeshMapping.h"
#include "RL5MeshNames.h"
#include "RL5Module.h"
#include "RL5RigLogic.h"
#include "RL5StepSeconds.h"
#include "Stats/Stats.h"
#include "Templates/ValueOrError.h"

#include <dna3/DNA.h>
#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <n2io/Image.h>
#include <n2io/Streaming.h>
#include <riglogic5/riglogic/Filters.h>
#include <riglogic5/riglogic/RigLogic.h>

DECLARE_CYCLE_STAT(TEXT("Residency Task Time"), STAT_RigLogic5_ResidencyTaskTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Residency Unload Time"), STAT_RigLogic5_ResidencyUnloadTime, STATGROUP_RigLogic5);
DECLARE_CYCLE_STAT(TEXT("Residency Arrival Gate Time"), STAT_RigLogic5_ResidencyArrivalGateTime, STATGROUP_RigLogic5);

namespace UE::RL5Module::Private
{
	// Of what a window keeps, what an arrival into a rig holding the window Held keeps fetches: the Partitioned units Held
	// does not keep and the units the names are read from where bReadsNames, which FRL5ResidencyUpdate::CaptureRigNames reads anew over
	// every LOD; no Singleton. A reserve reads none, and a compile reads one only where no unit the rig published keeps
	// what it needs of it: the library keeps what a compile reads of the Singletons in the unit of the chunk stating every
	// declared LOD, which its create compiles at the first use whatever the window lists there, so a fragment stating no
	// such chunk answers NotResident here, as does one edited behind what the rig kept, and that arrival is refused
	// (FRL5Residency::GiveUpArrival). A range is answered "may be needed": what Held keeps is reported unit by unit.
	struct FArrivingUnits final : public n2io::ImageFilter
	{
		FArrivingUnits(TUniquePtr<const n2io::ImageFilter>&& InHeld, bool bInReadsNames)
			: Held(MoveTemp(InHeld))
			, RigNames(RigNamesUnitTypes, UE_ARRAY_COUNT(RigNamesUnitTypes))
			, bReadsNames(bInReadsNames)
		{
		}

		virtual bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override
		{
			const bool bPartitioned = (unit.flags & n2io::flags::Partitioned) != 0u;
			return (bReadsNames && RigNames.holdsType(unit.type)) || (bPartitioned && !Held->isUnitNeeded(unit, context));
		}

		virtual bool isUnitRangeNeeded(const n2io::UnitRangeQuery&, const n2io::FilterContext*) const override
		{
			return true;
		}

		const TUniquePtr<const n2io::ImageFilter> Held;
		const n2io::UnitTypeFilter RigNames;
		const bool bReadsNames;
	};

	// The units a rig and its names are made from at its LODs from RigLOD to the coarsest LODLimit evaluates: the
	// library's rig units filter over those LODs, which keeps each fragment at the own LODs the rig pairs with them, of the
	// units the rig is made from in Representation and, where bReadsNames, the one unit type FRL5RigNames::Read reads
	// beside them, the MeshChannels pairs'. The library's filter alone decides what a rig reads, an id table at a chunk
	// whose set holds no LOD among them. HeldLOD, set for an arrival into a rig whose first LOD it is: of those, the
	// FArrivingUnits of the same window from HeldLOD.
	// bReadsNames: the rig reads its names from the image (FRL5SharedRig::GetNames), or the task reads them.
	// The residency fetches and gates these and no other. One filter, so one fetch brings them. Made through a locked
	// image, on its Scratch. InExtension: the image extension whose unit types are a rig's, handed by the game thread.
	struct FRigUnits final : public n2io::ImageFilter
	{
		FRigUnits(const IDNA3ImageExtension* InExtension, const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, FRL5RigLOD RigLOD, const FDNA3LODLimit& LODLimit, rl5::UnitRepresentation Representation, TOptional<FRL5RigLOD> HeldLOD, bool bInReadsNames)
			: Arriving(HeldLOD.IsSet() ? MakeUnique<FArrivingUnits>(MakeUnique<FRigUnits>(InExtension, Locked, Configuration, HeldLOD.GetValue(), LODLimit, Representation, TOptional<FRL5RigLOD>(), bInReadsNames), bInReadsNames) : nullptr)
			, Window(FRL5RigLogic::MakeUnitsFilter(Locked, Configuration, dna3::LODRange{RigLOD.Value, LODLimit.Max}, Representation, Arriving.Get()))
			, RigTypes(InExtension)
			, bReadsNames(bInReadsNames)
		{
		}

		// The library's filter keeps every unit of a type no module reads - the geometry and a converter's units among them
		// - for its caller to narrow to the rig unit types, the cook's own rule: a type the cook left with no bytes is never
		// asked.
		virtual bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override
		{
			return IsAsked(unit.type) && Window.isUnitNeeded(unit, context);
		}

		virtual bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* context) const override
		{
			return IsAsked(range.type) && Window.isUnitRangeNeeded(range, context);
		}

	private:
		bool IsAsked(n2io::UnitType Type) const
		{
			return RigTypes.Holds(Type) && (bReadsNames || Type != UE::DNA3Module::MeshChannelsUnitType);
		}

		// Declared ahead of the window, which asks it: the window ends first.
		TUniquePtr<FArrivingUnits> Arriving;
		const rl5::RigUnitsFilter Window;
		const UE::DNA3Module::FRigUnitTypes RigTypes;
		const bool bReadsNames;
	};

	// Of the units a rig whose names are read asks (MakeRigUnits, the cook's filter of a Compiled layout), those the names
	// are read from: a fragment the rig evaluates at no LOD asks none, and a Compiled cook keeps no bytes of them.
	struct FRigNamesUnits final : public n2io::ImageFilter
	{
		explicit FRigNamesUnits(TUniquePtr<const n2io::ImageFilter>&& InRigUnits)
			: RigUnits(MoveTemp(InRigUnits))
			, RigNames(RigNamesUnitTypes, UE_ARRAY_COUNT(RigNamesUnitTypes))
		{
		}

		virtual bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override
		{
			return RigNames.holdsType(unit.type) && RigUnits->isUnitNeeded(unit, context);
		}

		virtual bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* context) const override
		{
			return RigNames.holdsType(range.type) && RigUnits->isUnitRangeNeeded(range, context);
		}

		const TUniquePtr<const n2io::ImageFilter> RigUnits;
		const n2io::UnitTypeFilter RigNames;
	};

	// What an unload drops: every unit but the ones a streaming load holds inline, the compiled-metadata unit among them.
	struct FUnloadedUnits final : public n2io::ImageFilter
	{
		virtual bool isUnitNeeded(const n2io::UnitQuery& unit, const n2io::FilterContext* context) const override
		{
			return !Inline.isUnitNeeded(unit, context);
		}

		virtual bool isUnitRangeNeeded(const n2io::UnitRangeQuery& range, const n2io::FilterContext* context) const override
		{
			return !Inline.isUnitRangeNeeded(range, context);
		}

		const rl5::InlineUnitsFilter Inline;
	};

	// Fetches what Filter keeps into Issued's locked image, the units and bytes its source was asked for recorded.
	void FetchCounted(FRL5ResidencyTask::FTaskResult& Issued, const n2io::ImageFilter& Filter, UE::Tasks::FTaskEvent&& OnFetched)
	{
		const FDNA3IssuedReads Reads = Issued.Locked.Fetch(&Filter, MoveTemp(OnFetched));
		Issued.ForTestRecord([Reads](FRL5ResidencyTask::FTaskRecord& Record)
		{
			Record.NumUnitsFetched = Reads.NumUnits;
			Record.NumBytesFetched = Reads.NumBytes;
		});
	}

	// Each claimed mesh's cooked record parsed under the image's key. Ahead of the first use's filter, which leaves the
	// pairs out where the names are not read (FFirstUse::ReadsNames). The key is taken here only where a claimed mesh
	// carries a record: the issue runs on the game thread outside a cooked game.
	void ReadRecords(FRL5ResidencyTask::FFirstUse& FirstUse, const FDNA3LockedImage& Locked, n2io::PersistentId Composition)
	{
		if (FirstUse.Meshes.ContainsByPredicate([](const FRL5ResidencyTask::FClaimedMesh& Each) { return Each.Capture->CookedNames.IsValid(); }))
		{
			FirstUse.RecordKey = RecordKeyOf(Locked, Composition);
		}
		FirstUse.Records.Reset(FirstUse.Meshes.Num());
		for (const FRL5ResidencyTask::FClaimedMesh& Each : FirstUse.Meshes)
		{
			FirstUse.Records.Add(RecordOf(*Each.Capture, FirstUse.RecordKey));
		}
	}
}

TUniquePtr<const n2io::ImageFilter> FRL5ResidencyTask::MakeRigUnits(const IDNA3ImageExtension* Extension, const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, rl5::UnitRepresentation Representation, bool bReadsNames)
{
	return MakeUnique<UE::RL5Module::Private::FRigUnits>(Extension, Locked, Configuration, FRL5RigLOD{0}, FDNA3LODLimit(), Representation, TOptional<FRL5RigLOD>(), bReadsNames);
}

FRL5ResidencyTask::FRL5ResidencyTask(EIssue InIssue)
	: Issue(InIssue)
{
}

uint64 FRL5ResidencyTask::ResidentSizeOf(const FDNA3LockedImage& Locked)
{
	uint64 Size = 0;
	for (const dna3::Fragment* Fragment : Locked.GetDNA().fragments())
	{
		Size += Fragment->residentSize();
	}
	return Size;
}

void FRL5ResidencyTask::Launch(FDNA3ImageLock<UE::DNA3Module::FMutableResidency>&& Locked, EFetch Fetched, TOptional<FFirstUse>&& FirstUse, TOptional<FRL5ResidencyUpdate>&& Arrival, const FRL5Configuration& Configuration, TOptional<UE::Tasks::FTaskEvent>* Gate)
{
	check(IsInGameThread() && !IsInFlight());
	TaskInFlight = Arrival.IsSet() ? ETask::Arrival : FirstUse.IsSet() ? ETask::FirstUse : ETask::Unload;
	FTaskResult Handed;
	Handed.Locked = MoveTemp(Locked);
	Handed.Extension = FDNA3Module::Get().GetImageExtension();
	Handed.FirstUse = MoveTemp(FirstUse);
	Handed.Arrival = MoveTemp(Arrival);
	bBehindAFetch = Fetched != EFetch::None;
	LaunchCycles = FPlatformTime::Cycles64();
	// What the launch's first task waits for: the issue behind a fetch, the task itself behind none.
	TArray<UE::Tasks::FTaskEvent, TInlineAllocator<2>> Ahead;
	ForTestRecord([&Ahead](FRecord& Record)
	{
		if (Record.LaunchHeld.IsSet())
		{
			Ahead.Add(MoveTemp(Record.LaunchHeld.GetValue()));
			Record.LaunchHeld.Reset();
		}
	});
	if (Gate != nullptr && Issue == EIssue::OnAWorker)
	{
		if (!Gate->IsSet())
		{
			Gate->Emplace(UE_SOURCE_LOCATION);
		}
		Ahead.Add(Gate->GetValue());
	}
	if (Fetched == EFetch::None)
	{
		// Background: the frame's parallel animation runs on the foreground workers.
		Task = UE::Tasks::Launch(UE_SOURCE_LOCATION, [TaskHanded = MoveTemp(Handed), Configuration]() mutable
		{
			return Run(MoveTemp(TaskHanded), Configuration);
		}, Ahead, UE::Tasks::ETaskPriority::BackgroundNormal);
		return;
	}
	// Triggered by the fetch's landing: on the dispatcher's thread, or inside the issue.
	UE::Tasks::FTaskEvent OnFetched(UE_SOURCE_LOCATION);
	Handed.Locked.ExpectFetch(OnFetched);
	auto IssueBody = [TaskHanded = MoveTemp(Handed), Configuration, OnFetched]() mutable
	{
		return IssueFetch(MoveTemp(TaskHanded), Configuration, MoveTemp(OnFetched));
	};
	const UE::Tasks::EExtendedTaskPriority IssuedOn = Issue == EIssue::OnAWorker ? UE::Tasks::EExtendedTaskPriority::None : UE::Tasks::EExtendedTaskPriority::Inline;
	UE::Tasks::TTask<FTaskResult> Issued = UE::Tasks::Launch(UE_SOURCE_LOCATION, MoveTemp(IssueBody), Ahead, UE::Tasks::ETaskPriority::Normal, IssuedOn);
	ForTestRecord([&Issued](FRecord& Record) { Record.LastIssue = Issued; });
	Task = UE::Tasks::Launch(UE_SOURCE_LOCATION, [TaskIssued = Issued, Configuration]() mutable
	{
		// A prerequisite, so its result is read with no wait: a task waiting here would hold a worker, or, with none, wait
		// on the thread that is to run the issue.
		if (!ensureMsgf(TaskIssued.IsCompleted(), TEXT("a residency's task ran ahead of the issue of its fetch")))
		{
			TaskIssued.Wait();
		}
		return Run(MoveTemp(TaskIssued.GetResult()), Configuration);
	}, UE::Tasks::Prerequisites(OnFetched, Issued), UE::Tasks::ETaskPriority::BackgroundNormal);
}

bool FRL5ResidencyTask::TriggerGate(TOptional<UE::Tasks::FTaskEvent>* Gate)
{
	check(IsInGameThread());
	if (Gate == nullptr || !Gate->IsSet())
	{
		return false;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(RL5Tick_Gate);
	UE::Tasks::Launch(UE_SOURCE_LOCATION, [Opened = MoveTemp(Gate->GetValue())]() mutable
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(RL5Gate_Trigger);
		Opened.Trigger();
	});
	Gate->Reset();
	return true;
}

bool FRL5ResidencyTask::IsInFlight() const
{
	return Task.IsValid();
}

bool FRL5ResidencyTask::IsComplete() const
{
	return Task.IsValid() && Task.IsCompleted();
}

FRL5ResidencyTask::ETask FRL5ResidencyTask::GetTaskInFlight() const
{
	return TaskInFlight;
}

const FRL5ResidencyTask::FTaskResult& FRL5ResidencyTask::GetResult()
{
	check(IsComplete());
	return Task.GetResult();
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::Take()
{
	check(IsComplete());
	FTaskResult Taken = MoveTemp(Task.GetResult());
	Task = UE::Tasks::TTask<FTaskResult>();
	return Taken;
}

UE::Tasks::TTask<FRL5ResidencyTask::FTaskResult> FRL5ResidencyTask::HandOff()
{
	UE::Tasks::TTask<FTaskResult> InFlight = MoveTemp(Task);
	Task = UE::Tasks::TTask<FTaskResult>();
	return InFlight;
}

void FRL5ResidencyTask::Wait()
{
	if (IsInFlight())
	{
		const bool bOnTheGameThread = IsInGameThread();
		ForTestRecord([bOnTheGameThread](FRecord& Record) { Record.NumTaskWaitsOnTheGameThread += bOnTheGameThread ? 1u : 0u; });
		Task.Wait();
	}
}

uint64 FRL5ResidencyTask::GetLaunchCycles() const
{
	return LaunchCycles;
}

bool FRL5ResidencyTask::IsBehindAFetch() const
{
	return bBehindAFetch;
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::IssueFetch(FTaskResult&& Handed, const FRL5Configuration& Configuration, UE::Tasks::FTaskEvent OnFetched)
{
	using namespace UE::RL5Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5ResidencyTask::IssueFetch);
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	FTaskResult Issued = MoveTemp(Handed);
	// Timed to the return by hand: a scope's end would land behind the move of the result out.
	const uint64 StartCycles = FPlatformTime::Cycles64();
	double FilterSeconds = 0.0;
	if (Issued.Arrival.IsSet())
	{
		// What the rig holds from its first LOD on is not fetched again.
		const uint64 FilterCycles = FPlatformTime::Cycles64();
		const FRigUnits RigUnits(Issued.Extension, Issued.Locked, Configuration, Issued.Arrival->FirstLOD, Issued.Arrival->Rig->GetLODLimit(), Issued.Arrival->Representation, Issued.Arrival->EndLOD, Issued.Arrival->bReadsNames);
		FilterSeconds = SecondsSince(FilterCycles);
		FetchCounted(Issued, RigUnits, MoveTemp(OnFetched));
	}
	else
	{
		FFirstUse& FirstUse = Issued.FirstUse.GetValue();
		// The one rule a holder's fallback follows: an image that holds the names' units of the fragments the rig evaluates
		// reads them for a mesh no record maps. Read from the inline units and the manifest alone, ahead of every read here
		// that weighs it.
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(RL5Issue_Names);
			FirstUse.bImageHoldsNames = Issued.Locked->HoldsBytesOf(MakeUnique<FRigNamesUnits>(MakeRigUnits(Issued.Extension, Issued.Locked, Configuration, FirstUse.Representation, true)).Get());
			Issued.ForTestRecord([](FTaskRecord& Record) { Record.bNamesWalked = true; });
		}
		// Over an image of compiled units only, a module the units filter leaves to source - a refused compiled-metadata
		// unit (a GUI mapping moved since the cook), Float units under a rig of half floats, a block layout
		// the module does not lay again - makes it keep source units the layout holds no bytes of: a read that fails, a
		// miss, retried for ever. Every such reason is one fact, the filter keeping a unit with no bytes, read from the
		// inline units and the manifest alone over every LOD any window asks: asked here, ahead of the fetch, its refusal is
		// the task's RigResult, Run makes no rig and nothing is fetched.
		if (!Issued.Locked->HoldsEveryRigUnit() && !Issued.Locked->HoldsBytesOf(MakeRigUnits(Issued.Extension, Issued.Locked, Configuration, FirstUse.Representation, FirstUse.bImageHoldsNames).Get()))
		{
			Issued.RigResult = CompiledOnlyRefusal(&*Issued.Locked, Configuration);
			OnFetched.Trigger();
		}
		else
		{
			const uint64 FilterCycles = FPlatformTime::Cycles64();
			ReadRecords(FirstUse, Issued.Locked, Configuration.Composition);
			const FRigUnits RigUnits(Issued.Extension, Issued.Locked, Configuration, FirstUse.FirstLOD, FirstUse.LODLimit, FirstUse.Representation, TOptional<FRL5RigLOD>(), FirstUse.ReadsNames());
			FilterSeconds = SecondsSince(FilterCycles);
			FetchCounted(Issued, RigUnits, MoveTemp(OnFetched));
		}
	}
	const bool bOffTheGameThread = !IsInGameThread();
	Issued.ForTestRecord([StartCycles, FilterSeconds, bOffTheGameThread](FTaskRecord& Record)
	{
		Record.IssueSeconds = SecondsSince(StartCycles);
		Record.FilterSeconds = FilterSeconds;
		Record.bIssuedOffTheGameThread = bOffTheGameThread;
	});
	return Issued;
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::Run(FTaskResult&& Handed, const FRL5Configuration& Configuration)
{
	using namespace UE::RL5Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5ResidencyTask::Run);
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ResidencyTaskTime);
	FTaskResult Result = MoveTemp(Handed);
	// Timed to the return by hand: a scope's end would land behind the move of the result out.
	Result.StartCycles = FPlatformTime::Cycles64();
	TOptional<FFirstUse> FirstUse = MoveTemp(Result.FirstUse);
	TOptional<FRL5ResidencyUpdate> Arrival = MoveTemp(Result.Arrival);
	Result.FirstUse.Reset();
	Result.Arrival.Reset();
	// The fetch this task was launched behind has landed: its answers come here, on the thread owning the image now.
	{
		TOptional<FStepSeconds> Timed;
		Result.ForTestRecord([&Timed](FTaskRecord& Record) { Timed.Emplace(Record.CommitSeconds); });
		Result.Fetched = Result.Locked.Commit();
	}
	// A first use its issue refused makes nothing.
	if (Result.Fetched != n2io::ReadResult::Status::Done || !Result.RigResult)
	{
		Result.FirstUse = MoveTemp(FirstUse);
		Result.Arrival = MoveTemp(Arrival);
	}
	else if (Arrival.IsSet())
	{
		Result = RunArrival(MoveTemp(Result), MoveTemp(Arrival.GetValue()), Configuration);
	}
	else if (FirstUse.IsSet())
	{
		Result = RunFirstUse(MoveTemp(Result), MoveTemp(FirstUse.GetValue()), Configuration);
	}
	else
	{
		Result = RunUnload(MoveTemp(Result));
	}
	const uint64 StartCycles = Result.StartCycles;
	Result.ForTestRecord([StartCycles](FTaskRecord& Record) { Record.TaskSeconds = SecondsSince(StartCycles); });
	return Result;
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::RunArrival(FTaskResult&& Result, FRL5ResidencyUpdate&& Arrival, const FRL5Configuration& Configuration)
{
	using namespace UE::RL5Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5ResidencyTask::RunArrival);
	FTaskResult Ran = MoveTemp(Result);
	switch (Arrival.Pass)
	{
	case FRL5ResidencyUpdate::EPass::Gate:
	{
		SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ResidencyArrivalGateTime);
		const FRigUnits RigUnits(Ran.Extension, Ran.Locked, Configuration, Arrival.FirstLOD, Arrival.Rig->GetLODLimit(), Arrival.Representation, Arrival.EndLOD, Arrival.bReadsNames);
		Ran.ImageResult = Ran.Locked->GetDNA().validate(dna3::ValidationTier::UnitLayout, &RigUnits);
		if (Ran.ImageResult)
		{
			Arrival.ListUnitIds(Ran.Locked, Configuration.Composition);
		}
		break;
	}
	case FRL5ResidencyUpdate::EPass::Compile:
		Arrival.Compile(Ran.Locked);
		ReadArrivalNames(Ran, Arrival, Configuration);
		Arrival.Link();
		Arrival.Map();
		break;
	case FRL5ResidencyUpdate::EPass::Link:
		Arrival.Link();
		Arrival.Map();
		break;
	case FRL5ResidencyUpdate::EPass::Map:
		// Where bReadsNames (FRL5Residency::LaunchMapPass), behind a fetch of a streamed image's names' units of the rig's
		// window, gated as pass Gate gates an arrival's: the names read ahead of the map.
		if (Arrival.bReadsNames && Ran.Locked->IsStreamed())
		{
			const FRigUnits RigUnits(Ran.Extension, Ran.Locked, Configuration, Arrival.FirstLOD, Arrival.Rig->GetLODLimit(), Arrival.Representation, Arrival.EndLOD, true);
			Ran.ImageResult = Ran.Locked->GetDNA().validate(dna3::ValidationTier::UnitLayout, &RigUnits);
		}
		if (!Ran.ImageResult)
		{
			break;
		}
		ReadArrivalNames(Ran, Arrival, Configuration);
		Arrival.Map();
		break;
	}
	Ran.Arrival = MoveTemp(Arrival);
	return Ran;
}

void FRL5ResidencyTask::ReadArrivalNames(FTaskResult& Ran, FRL5ResidencyUpdate& Arrival, const FRL5Configuration& Configuration)
{
	if (!Arrival.bReadsNames)
	{
		return;
	}
	TOptional<UE::RL5Module::Private::FStepSeconds> Timed;
	Ran.ForTestRecord([&Timed](FTaskRecord& Record) { Timed.Emplace(Record.NamesSeconds); });
	const bool bNamesRead = Arrival.CaptureRigNames(Ran.Locked, Configuration.Composition);
	Ran.ForTestRecord([bNamesRead](FTaskRecord& Record) { Record.NumNamesReads += bNamesRead ? 1u : 0u; });
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::RunFirstUse(FTaskResult&& Result, FFirstUse&& FirstUse, const FRL5Configuration& Configuration)
{
	using namespace UE::RL5Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5ResidencyTask::RunFirstUse);
	FTaskResult Ran = MoveTemp(Result);
	// A whole image passed the gate where its asset handed it out.
	if (Ran.Locked->IsStreamed())
	{
		TOptional<FStepSeconds> Timed;
		Ran.ForTestRecord([&Timed](FTaskRecord& Record) { Timed.Emplace(Record.UnitLayoutSeconds); });
		const FRigUnits RigUnits(Ran.Extension, Ran.Locked, Configuration, FirstUse.FirstLOD, FirstUse.LODLimit, FirstUse.Representation, TOptional<FRL5RigLOD>(), FirstUse.ReadsNames());
		Ran.ImageResult = Ran.Locked->GetDNA().validate(dna3::ValidationTier::UnitLayout, &RigUnits);
	}
	else
	{
		// A whole image is fetched by none: its records are read here.
		ReadRecords(FirstUse, Ran.Locked, Configuration.Composition);
	}
	if (Ran.ImageResult)
	{
		// The key a holder added later is parsed under, on the task.
		if (!FirstUse.RecordKey.IsSet())
		{
			FirstUse.RecordKey = RecordKeyOf(Ran.Locked, Configuration.Composition);
		}
		TFunction<void(double, double)> OnTimed;
		Ran.ForTestRecord([&OnTimed](FTaskRecord& Record)
		{
			OnTimed = [&Record](double CreateSeconds, double NamesSeconds)
			{
				Record.CreateSeconds += CreateSeconds;
				Record.NamesSeconds += NamesSeconds;
			};
		});
		TValueOrError<TSharedRef<FRL5SharedRig>, rl5::Result> Made = FRL5SharedRig::Create(Ran.Locked, Configuration, FirstUse.FirstLOD, &FirstUse.LODLimit, MoveTemp(OnTimed), FirstUse.ReadsNames(), FirstUse.RecordKey, FirstUse.Representation);
		Ran.ForTestRecord([&Made](FTaskRecord& Record) { Record.NumNamesReads += Made.HasValue() && Made.GetValue()->GetNames() != nullptr ? 1u : 0u; });
		if (Made.HasValue())
		{
			Ran.Rig = Made.StealValue();
		}
		else
		{
			Ran.RigResult = Made.StealError();
		}
	}
	if (Ran.Rig.IsValid())
	{
		TOptional<FStepSeconds> Timed;
		Ran.ForTestRecord([&Timed](FTaskRecord& Record) { Timed.Emplace(Record.MappingsSeconds); });
		const FRL5RigLogic& RigLogic = Ran.Rig->GetRigLogic();
		for (int32 Index = 0; Index < FirstUse.Meshes.Num(); ++Index)
		{
			FirstUse.Mappings.Add(MappingOf(FirstUse.Records[Index], Ran.Rig->GetNames(), *FirstUse.Meshes[Index].Capture, RigLogic, *RigLogic.GetLibraryRig().plan(), Ran.Rig->GetFirstLOD()));
		}
	}
	Ran.FirstUse = MoveTemp(FirstUse);
	return Ran;
}

FRL5ResidencyTask::FTaskResult FRL5ResidencyTask::RunUnload(FTaskResult&& Result)
{
	using namespace UE::RL5Module::Private;

	TRACE_CPUPROFILER_EVENT_SCOPE(FRL5ResidencyTask::RunUnload);
	// The locked image moved into this task, so the thread it runs on is the one owner of the streaming fragments DNA3
	// lets evict.
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ResidencyUnloadTime);
	FTaskResult Ran = MoveTemp(Result);
	const FUnloadedUnits UnloadedUnits{};
	uint64 ResidentAhead = 0;
	Ran.ForTestRecord([&Ran, &ResidentAhead](FTaskRecord&) { ResidentAhead = ResidentSizeOf(Ran.Locked); });
	Ran.Locked.Unload(&UnloadedUnits);
	Ran.bUnloaded = true;
	// The locked image is held from the first count to the second, so the unload alone changes the resident bytes.
	Ran.ForTestRecord([&Ran, ResidentAhead](FTaskRecord& Record) { Record.NumBytesUnloaded = ResidentAhead - ResidentSizeOf(Ran.Locked); });
	return Ran;
}
