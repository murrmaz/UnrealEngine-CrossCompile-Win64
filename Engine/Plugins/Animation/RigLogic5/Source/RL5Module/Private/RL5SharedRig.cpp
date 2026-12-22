// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5SharedRig.h"

#include "AutoRTFM.h"
#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AssertionMacros.h"
#include "Misc/CoreDelegates.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RL5ImageExtension.h"
#include "RL5MeshMapping.h"
#include "RL5Configuration.h"
#include "RL5Module.h"
#include "RL5Residency.h"
#include "RL5Result.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5StepSeconds.h"
#include "Engine/World.h"
#include "Stats/Stats.h"
#include "Tasks/Task.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "RL5CompilingManager.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(RL5SharedRig)

DECLARE_CYCLE_STAT(TEXT("Residency Tick Time"), STAT_RigLogic5_ResidencyTickTime, STATGROUP_RigLogic5);
// As the last Advance of the residencies left them.
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Resident Rig Count"), STAT_RigLogic5_ResidentRigCount, STATGROUP_RigLogic5);
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Task In Flight Count"), STAT_RigLogic5_TaskInFlightCount, STATGROUP_RigLogic5);
DECLARE_MEMORY_STAT(TEXT("Resident Image Bytes"), STAT_RigLogic5_ResidentImageBytes, STATGROUP_RigLogic5);

namespace UE::RL5Module::Private
{
	// Each read where a residency is made: a residency keeps the policy it was made with.
	static TAutoConsoleVariable<FString> CVarResidencyPolicy(
		TEXT("a.RigLogic5.ResidencyPolicy"),
		TEXT(""),
		TEXT("The residency policy of every DNA3 asset's rig made from here on; empty: each asset's own.\n")
		TEXT("OnDemand: the LOD in use and every coarser LOD; a finer LOD arrives when a character's mesh LOD comes in use.\n")
		TEXT("Eager: every LOD at the first use, whatever LOD is in use; no LOD arrives later."),
		ECVF_Default);

	static TAutoConsoleVariable<FString> CVarEvictionPolicy(
		TEXT("a.RigLogic5.EvictionPolicy"),
		TEXT(""),
		TEXT("The eviction policy of every DNA3 asset's rig made from here on, none under Eager; empty: each asset's own.\n")
		TEXT("Never: a rig's LODs stay resident while it stands.\n")
		TEXT("WhenUnused: the LODs finer than every LOD in use are evicted a.RigLogic5.ResidencyEvictionDelay seconds behind the last frame they were in use."),
		ECVF_Default);

	static TAutoConsoleVariable<FString> CVarReadAheadPolicy(
		TEXT("a.RigLogic5.ReadAheadPolicy"),
		TEXT(""),
		TEXT("The read-ahead policy of every DNA3 asset's rig made from here on, none read under Eager; empty: each asset's own.\n")
		TEXT("Never: the finer rig LOD is asked by the first update at the finer mesh LOD.\n")
		TEXT("WhenMeshStreams: every frame end reads the streaming of the meshes holding a rig that lacks its finest LOD and asks the rig LOD of a finer mesh LOD streaming in."),
		ECVF_Default);

	static EDNA3ResidencyPolicy ResidencyPolicyOf(const UDNA3Asset& Asset)
	{
		const int64 Override = EnumeratorValueOf(*StaticEnum<EDNA3ResidencyPolicy>(), CVarResidencyPolicy.GetValueOnGameThread());
		return Override == INDEX_NONE ? Asset.GetResidencyPolicy() : static_cast<EDNA3ResidencyPolicy>(Override);
	}

	// The eviction the resolved pair runs under, Policy being ResidencyPolicyOf(Asset), each from the asset, the project or
	// a console variable: Eager beside WhenUnused is a setting, not a defect, and never reaches the residency's ensure.
	static EDNA3EvictionPolicy EvictionPolicyOf(const UDNA3Asset& Asset, EDNA3ResidencyPolicy Policy)
	{
		const int64 Override = EnumeratorValueOf(*StaticEnum<EDNA3EvictionPolicy>(), CVarEvictionPolicy.GetValueOnGameThread());
		return UE::DNA3Module::EvictionPolicyUnder(Policy, Override == INDEX_NONE ? Asset.GetEvictionPolicy() : static_cast<EDNA3EvictionPolicy>(Override));
	}

	static EDNA3ReadAheadPolicy ReadAheadPolicyOf(const UDNA3Asset& Asset)
	{
		const int64 Override = EnumeratorValueOf(*StaticEnum<EDNA3ReadAheadPolicy>(), CVarReadAheadPolicy.GetValueOnGameThread());
		return Override == INDEX_NONE ? Asset.GetReadAheadPolicy() : static_cast<EDNA3ReadAheadPolicy>(Override);
	}
}

TValueOrError<TSharedRef<FRL5SharedRig>, rl5::Result> FRL5SharedRig::Create(const FDNA3LockedImage& Locked, const FRL5Configuration& Configuration, FRL5RigLOD FirstLOD, const FDNA3LODLimit* LODLimit, TFunction<void(double CreateSeconds, double NamesSeconds)> OnTimed, bool bReadsNames, TOptional<FRL5RecordKey> RecordKey, rl5::UnitRepresentation Representation)
{
	using namespace UE::RL5Module::Private;

	const uint64 CreateCycles = FPlatformTime::Cycles64();
	TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> Made = FRL5RigLogic::Create(Locked, Configuration, Representation);
	const double CreateSeconds = SecondsSince(CreateCycles);
	if (Made.HasError())
	{
		if (OnTimed)
		{
			OnTimed(CreateSeconds, 0.0);
		}
		return MakeError(Made.StealError());
	}
	const TSharedRef<FRL5RigLogic> Rig = Made.StealValue();
	// The library's verdict, within the window, as an arrival takes it: a LOD with no plan evaluates nothing. None of the
	// window resident: no rig, NotResident. The window ends at the limit's coarsest: no coarser LOD's own units are fetched.
	const uint32 NumLODs = static_cast<uint32>(Rig->GetLibraryRig().lods().length());
	const FDNA3LODLimit Limit = (LODLimit != nullptr ? *LODLimit : FDNA3LODLimit()).HeldTo(NumLODs);
	const uint32 EndLOD = FMath::Min(Limit.Max + 1u, NumLODs);
	const uint32 WindowFirstLOD = FMath::Min(FirstLOD.Value, Limit.Max);
	uint32 RigFirstLOD = EndLOD;
	while (RigFirstLOD > WindowFirstLOD && Rig->GetLibraryRig().resident(RigFirstLOD - 1u))
	{
		--RigFirstLOD;
	}
	if (RigFirstLOD == EndLOD)
	{
		if (OnTimed)
		{
			OnTimed(CreateSeconds, 0.0);
		}
		return MakeError(rl5::Result(rl5::Status::NotResident));
	}
	const uint64 NamesCycles = FPlatformTime::Cycles64();
	TOptional<FRL5RigNames> Names;
	if (bReadsNames)
	{
		Names.Emplace(FRL5RigNames::Read(Locked, NumLODs, Configuration.Composition));
	}
	if (OnTimed)
	{
		OnTimed(CreateSeconds, bReadsNames ? SecondsSince(NamesCycles) : 0.0);
	}
	return MakeValue(TSharedRef<FRL5SharedRig>(new FRL5SharedRig(Rig, MoveTemp(Names), RecordKey, RigFirstLOD, Limit)));
}

FRL5SharedRig::FRL5SharedRig(const TSharedRef<FRL5RigLogic>& InRig, TOptional<FRL5RigNames>&& InNames, TOptional<FRL5RecordKey> InRecordKey, uint32 InFirstLOD, const FDNA3LODLimit& InLODLimit)
	: Rig(InRig)
	, Names(MoveTemp(InNames))
	, RecordKey(InRecordKey)
	, FirstLOD(InFirstLOD)
	, LODLimit(InLODLimit)
{
}

FRL5SharedRig::~FRL5SharedRig()
{
	ForTestRecord([](const TSharedRef<FRL5ReleaseCounts>& Record) { Record->NumRigsDestroyedOnTheGameThread += IsInGameThread() ? 1u : 0u; });
}

const FRL5RigLogic& FRL5SharedRig::GetRigLogic() const
{
	return *Rig;
}

FRL5RigLOD FRL5SharedRig::GetFirstLOD() const
{
	return FRL5RigLOD{FirstLOD};
}

const FDNA3LODLimit& FRL5SharedRig::GetLODLimit() const
{
	return LODLimit;
}

FRL5PublishedMapping FRL5SharedRig::GetMapping(const USkeletalMesh& Mesh, ERL5NameCheck NameCheck)
{
	check(IsInGameThread());
	if (const FRL5PublishedMapping* Found = Holders.Find(TObjectKey<const USkeletalMesh>(&Mesh)); Found != nullptr && Found->Mesh->IsCurrent(Mesh, NameCheck)
		&& Found->Mesh->IsRecordCurrent(FRL5MeshCapture::UserDataOf(Mesh)))
	{
		return *Found;
	}
	return AddHolder(Mesh, FRL5MeshCapture::Read(Mesh), nullptr);
}

FRL5PublishedMapping& FRL5SharedRig::AddHolder(const USkeletalMesh& Mesh, const TSharedRef<const FRL5MeshCapture>& Capture, const TSharedPtr<const FRL5MeshMapping>& Mapping)
{
	check(IsInGameThread());
	FRL5PublishedMapping& Holder = Holders.FindOrAdd(TObjectKey<const USkeletalMesh>(&Mesh));
	FRL5Residency::ReleaseOnAWorker(*this, MoveTemp(Holder.Mesh), MoveTemp(Holder.Mapping));
	Holder.Mapping = Mapping;
	Holder.Mesh = Capture;
	Holder.SkeletonFrame.Reset();
	Holder.Record.Reset();
	Holder.bNoNames = false;
	if (!Mapping.IsValid())
	{
		bHolderAddedUnmapped = true;
	}
	return Holder;
}

bool FRL5SharedRig::Purge()
{
	bool bDropped = false;
	for (auto It = Holders.CreateIterator(); It; ++It)
	{
		if (It->Key.ResolveObjectPtr() == nullptr)
		{
			FRL5Residency::ReleaseOnAWorker(*this, MoveTemp(It->Value.Mesh), MoveTemp(It->Value.Mapping));
			It.RemoveCurrent();
			bDropped = true;
		}
	}
	return bDropped;
}

FRL5RigLogic& FRL5SharedRig::GetRigLogic(const FRL5FrameEnd&)
{
	check(IsInGameThread());
	return *Rig;
}

void URL5SharedRigs::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	PostGarbageCollect = FCoreUObjectDelegates::GetPostGarbageCollect().AddUObject(this, &URL5SharedRigs::OnPostGarbageCollect);
	EndFrame = FCoreDelegates::OnEndFrame.AddUObject(this, &URL5SharedRigs::OnEndFrame);
	WorldTickStart = FWorldDelegates::OnWorldTickStart.AddUObject(this, &URL5SharedRigs::OnWorldTickStart);
	WorldTickEnd = FWorldDelegates::OnWorldTickEnd.AddUObject(this, &URL5SharedRigs::OnWorldTickEnd);
	SampledEvictionDelaySeconds = FRL5Residency::GetEvictionDelaySeconds();
#if STATS
	MemoryResources = FDNA3Module::Get().GetMemoryResources();
	ImageAllocatedBytesStat = FDynamicStats::CreateMemoryStatId<FStatGroup_STATGROUP_RigLogic5>(FName(TEXT("Image Allocated Bytes")));
	RigAllocatedBytesStat = FDynamicStats::CreateMemoryStatId<FStatGroup_STATGROUP_RigLogic5>(FName(TEXT("Rig Allocated Bytes")));
	InstanceAllocatedBytesStat = FDynamicStats::CreateMemoryStatId<FStatGroup_STATGROUP_RigLogic5>(FName(TEXT("Instance Allocated Bytes")));
#endif
#if WITH_EDITOR
	TakeCompilingManager();
#endif
}

void URL5SharedRigs::Deinitialize()
{
#if WITH_EDITOR
	LetGoOfCompilingManager();
#endif
	FWorldDelegates::OnWorldTickEnd.Remove(WorldTickEnd);
	FWorldDelegates::OnWorldTickStart.Remove(WorldTickStart);
	FCoreDelegates::OnEndFrame.Remove(EndFrame);
	FCoreUObjectDelegates::GetPostGarbageCollect().Remove(PostGarbageCollect);
	// Every join ahead of the wait: a join's post-evaluation is game code, which may bind and launch a task.
	TArray<TSharedRef<FRL5Residency>> Ending;
	Residencies.GenerateValueArray(Ending);
	Ending.Append(PendingRelease);
	for (const TSharedRef<FRL5Residency>& Each : Ending)
	{
		Each->JoinEvaluations(nullptr);
	}
	// At exit the game thread waits for each task in flight, its reads included, and ends its result here: the game
	// thread runs no batch's callback at exit, and a task a residency's end hands it would run at no later frame. The
	// residencies ended are those standing behind the joins.
	WaitForTasks();
	Residencies.GenerateValueArray(Ending);
	Ending.Append(PendingRelease);
	// An arrival's reservations are discarded under it: no world ticks at exit.
	const TOptional<FRL5FrameEnd> FrameEnd = MakeFrameEnd();
	for (const TSharedRef<FRL5Residency>& Each : Ending)
	{
		// No evaluation is in flight behind the joins, so the join inside the release finds no task and the arrival's result
		// is released.
		Each->ReleaseCompletedTask(FrameEnd.GetPtrOrNull());
	}
	Ending.Empty();
	Residencies.Empty();
	PendingRelease.Empty();
	WaitingBoundNodes.Empty();
	while (FrameEndDue->BoundNodes.Dequeue().IsSet())
	{
	}
	FrameEndDue->Residencies.Empty();
	SampleDue.Empty();
	RetryDue.Empty();
	FRL5Residency::WaitForReleases();
#if STATS
	MemoryResources.Reset();
#endif
	Super::Deinitialize();
}

void URL5SharedRigs::WaitForTasks()
{
	check(IsInGameThread());
	for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Residencies)
	{
		Each.Value->WaitForTask();
	}
	for (const TSharedRef<FRL5Residency>& Each : PendingRelease)
	{
		Each->WaitForTask();
	}
}

#if WITH_EDITOR
void URL5SharedRigs::TakeCompilingManager()
{
	CompilingManager = &FRL5Module::GetCompilingManager();
	CompilingManager->SetRigs(this);
}

void URL5SharedRigs::LetGoOfCompilingManager()
{
	CompilingManager->SetRigs(nullptr);
	CompilingManager = nullptr;
}
#endif

TSharedPtr<FRL5Residency> URL5SharedRigs::GetResidency(UDNA3Asset& Asset)
{
#if WITH_EDITOR
	// Looked up in the open: the target platform manager's lock in the closed, inside an AutoRTFM transaction, ends the
	// process.
	return GetResidency(Asset, AutoRTFM::Open([] { return GetTargetPlatformManagerRef().GetRunningTargetPlatform(); }));
#else
	return GetResidency(Asset, nullptr);
#endif
}

TSharedPtr<FRL5Residency> URL5SharedRigs::GetResidency(UDNA3Asset& Asset, const ITargetPlatform* Running)
{
	check(IsInGameThread());
	ForTestRecord([](FTestRecord& Record) { ++Record.NumResidencyLookups; });
	const TSharedPtr<FDNA3Image> Image = Asset.GetImage();
	const TObjectKey<const UDNA3Asset> Key(&Asset);
	if (const TSharedRef<FRL5Residency>* Found = Residencies.Find(Key))
	{
		if ((*Found)->GetImage() == Image && (*Found)->GetComposition() == Asset.GetComposition())
		{
			return *Found;
		}
		QueueForRelease(*Found);
		Residencies.Remove(Key);
	}
	// No residency stands for no image.
	if (!Image.IsValid())
	{
		return nullptr;
	}
	LLM_SCOPE_BYTAG(Animation_RigLogic5);
	const TOptional<FRL5Configuration> Configuration = FRL5Configuration::OfAsset(Asset, Running);
	if (!Configuration.IsSet())
	{
		UE_LOGF(LogRL5, Error, "%ls: no rig is made: the asset carries no configuration a cook resolved for its platform: cook it again", *Asset.GetPathName());
		return nullptr;
	}
	// Compiled units cooked under other DNA3 unit declarations are not restored: the designed path is the rig compiled
	// from the source units the package holds, so a Log line, not a warning.
	rl5::UnitRepresentation Representation = UE::RL5Module::Private::RepresentationPolicy();
	const TOptional<uint64> CookedDeclarations = Asset.GetSchemaFingerprint();
	const uint64 Declarations = FDNA3Module::Get().SchemaFingerprint();
	const bool bOtherDeclarations = CookedDeclarations.IsSet() && CookedDeclarations.GetValue() != Declarations;
	// An asset of compiled units only has no source to fall to: a policy or declarations that restore none refuse its rig,
	// and the residency stands refused, so a later bind finds the refusal and logs nothing.
	const bool bRefused = !Image->HoldsEveryRigUnit() && (Representation == rl5::UnitRepresentation::Source || bOtherDeclarations);
	if (!bRefused && Representation == rl5::UnitRepresentation::Compiled && bOtherDeclarations)
	{
		UE_LOGF(LogRL5, Log, "%ls: cooked under other DNA3 unit declarations (schema fingerprint %llu) than this build reads (%llu): no compiled unit is restored, the rig compiles from source",
			*Asset.GetPathName(), static_cast<unsigned long long>(CookedDeclarations.GetValue()), static_cast<unsigned long long>(Declarations));
		Representation = rl5::UnitRepresentation::Source;
	}
	const FDNA3LODLimit LODLimit = Asset.GetLODLimit();
	const EDNA3ResidencyPolicy Policy = UE::RL5Module::Private::ResidencyPolicyOf(Asset);
	const TSharedRef<FRL5Residency> Made = FRL5Residency::Create(Image.ToSharedRef(), Configuration.GetValue(), Policy, UE::RL5Module::Private::EvictionPolicyOf(Asset, Policy),
		UE::RL5Module::Private::ReadAheadPolicyOf(Asset), Representation, Asset.GetPathName(), &LODLimit, FrameEndDue);
	Made->MarkFrameEndDue();
	if (bRefused)
	{
		const rl5::CompilationStatus Refused = Representation == rl5::UnitRepresentation::Source ? rl5::CompilationStatus::Configuration : rl5::CompilationStatus::Build;
		Made->RefuseRig(rl5::Result(rl5::Status::CompiledUnitRefused, static_cast<std::size_t>(Refused)));
	}
	MarkWaitingRebindDue(Key);
	return Residencies.Add(Key, Made);
}

const FRL5Residency* URL5SharedRigs::FindResidency(const UDNA3Asset& Asset) const
{
	check(IsInGameThread());
	const TSharedRef<FRL5Residency>* Found = Residencies.Find(TObjectKey<const UDNA3Asset>(&Asset));
	return Found != nullptr ? &Found->Get() : nullptr;
}

void URL5SharedRigs::OnImageReplaced(const UDNA3Asset& Asset)
{
	check(IsInGameThread());
	const TObjectKey<const UDNA3Asset> Key(&Asset);
	if (const TSharedRef<FRL5Residency>* Found = Residencies.Find(Key))
	{
		(*Found)->MarkRebindDue();
	}
	MarkWaitingRebindDue(Key);
}

void URL5SharedRigs::WaitForResidency(const UDNA3Asset& Asset, const TSharedRef<FRL5BoundNode>& BoundNode)
{
	check(IsInGameThread());
	TArray<TWeakPtr<FRL5BoundNode>>& Waiting = WaitingBoundNodes.FindOrAdd(TObjectKey<const UDNA3Asset>(&Asset));
	Waiting.RemoveAllSwap([](const TWeakPtr<FRL5BoundNode>& Each) { return !Each.IsValid(); }, EAllowShrinking::No);
	const FRL5BoundNode* const Listed = &BoundNode.Get();
	if (!Waiting.ContainsByPredicate([Listed](const TWeakPtr<FRL5BoundNode>& Each) { return Each.HasSameObject(Listed); }))
	{
		Waiting.Add(BoundNode);
	}
}

void URL5SharedRigs::MarkWaitingRebindDue(const TObjectKey<const UDNA3Asset>& Key)
{
	check(IsInGameThread());
	TArray<TWeakPtr<FRL5BoundNode>> Waiting;
	if (!WaitingBoundNodes.RemoveAndCopyValue(Key, Waiting))
	{
		return;
	}
	for (const TWeakPtr<FRL5BoundNode>& Each : Waiting)
	{
		if (const TSharedPtr<FRL5BoundNode> BoundNode = Each.Pin())
		{
			BoundNode->MarkRebindDue();
		}
	}
}

TArray<FRL5ResidencyStats> URL5SharedRigs::ListResidencies(FOutputDevice* Output) const
{
	check(IsInGameThread());
	TArray<FRL5ResidencyStats> Listed;
	Listed.Reserve(Residencies.Num() + PendingRelease.Num());
	const auto ListOne = [Output, &Listed](const FRL5Residency& Residency, bool bPendingRelease)
	{
		FRL5ResidencyStats& Stats = Listed.Add_GetRef(Residency.GetStats());
		Stats.bPendingRelease = bPendingRelease;
		if (Output == nullptr)
		{
			return;
		}
		const FString InUse = Stats.MinMeshLODInUse == INDEX_NONE ? FString(TEXT("none"))
			: Stats.MinMeshLODInUse == FRL5Residency::CoarsestLOD ? FString(TEXT("the coarsest")) : FString::FromInt(Stats.MinMeshLODInUse);
		const TSharedPtr<FRL5SharedRig> Rig = Residency.GetRig().Rig;
		FString Resident(TEXT("no rig"));
		if (Rig.IsValid())
		{
			const rl5::ActiveFeatures Active = Rig->GetRigLogic().GetLibraryRig().configuration().active();
			Resident = FString::Printf(TEXT("from LOD %d, instruction set %s, floating point type %s"), Stats.FirstResidentRigLOD,
				*StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(Active.instructionSet)),
				static_cast<int64>(Active.floatingPointType) == static_cast<int64>(ERL5FloatingPointType::Float) ? TEXT("Float") : TEXT("HalfFloat"));
		}
		Output->Logf(TEXT("%s%s: policy %s, eviction %s, representation %s, finest LOD in use %s, resident %s"), *Stats.AssetPath,
			Stats.bPendingRelease ? TEXT(" (pending release)") : TEXT(""),
			*StaticEnum<EDNA3ResidencyPolicy>()->GetNameStringByValue(static_cast<int64>(Stats.ResidencyPolicy)),
			*StaticEnum<EDNA3EvictionPolicy>()->GetNameStringByValue(static_cast<int64>(Stats.EvictionPolicy)),
			*StaticEnum<ERL5UnitRepresentation>()->GetNameStringByValue(static_cast<int64>(Stats.Representation)), *InUse, *Resident);
	};
	for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Residencies)
	{
		ListOne(*Each.Value, false);
	}
	for (const TSharedRef<FRL5Residency>& Each : PendingRelease)
	{
		ListOne(*Each, true);
	}
	return Listed;
}

void URL5SharedRigs::AdvanceFrameEnd(double NowSeconds, double WallSeconds)
{
	SCOPE_CYCLE_COUNTER(STAT_RigLogic5_ResidencyTickTime);
	// One a frame end, a walk or none; RL5Tick_Copy is the walk's.
	TRACE_CPUPROFILER_EVENT_SCOPE(RL5Tick);
	const float EvictionDelaySeconds = FRL5Residency::GetEvictionDelaySeconds();
	if (EvictionDelaySeconds != SampledEvictionDelaySeconds)
	{
		SampledEvictionDelaySeconds = EvictionDelaySeconds;
		for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Residencies)
		{
			Each.Value->MarkRebindDue();
		}
	}
	// Read while a retry waits alone: a residency missing later reads the delay at its visit.
	if (!RetryDue.IsEmpty())
	{
		const float RetryDelaySeconds = FRL5Residency::GetRetryDelaySeconds();
		if (RetryDelaySeconds != SampledRetryDelaySeconds)
		{
			SampledRetryDelaySeconds = RetryDelaySeconds;
			for (const FExpiry& Each : RetryDue)
			{
				if (const TSharedPtr<FRL5Residency> Residency = Each.Residency.Pin())
				{
					Residency->MarkFrameEndDue();
				}
			}
		}
	}
	// Inclusive as Sample: a LOD is in use at its eviction delay's end. A retry waits while less than its delay has passed.
	// Taken once for both tests: an expiry of a residency pending release lists nothing, so this answer alone carries it.
	const bool bExpired = ListExpired(&SampleDue, &FRL5FrameEndListing::SampleSeconds, NowSeconds, false)
		|| ListExpired(&RetryDue, &FRL5FrameEndListing::RetrySeconds, WallSeconds, true);
	if (FrameEndDue->Residencies.IsEmpty() && FrameEndDue->BoundNodes.IsEmpty() && (PendingRelease.IsEmpty() || bPendingReleaseRests) && !bExpired)
	{
		return;
	}
	++FrameEndNumber;
	DrainBoundNodes();
	// Bound ahead of the test: the report of a LOD a look finds real lists its residency for this frame end's walk, which
	// launches the first use it asks; a look that finds the LOD still not real lists nothing.
	BindDrained();
	if (FrameEndDue->Residencies.IsEmpty() && (PendingRelease.IsEmpty() || bPendingReleaseRests) && !bExpired)
	{
		EndFrameListed(NowSeconds);
		return;
	}
	ForTestRecord([](FTestRecord& Record) { ++Record.NumWalks; });
	const TOptional<FRL5FrameEnd> FrameEnd = MakeFrameEnd();
	AdvanceResidencies(NowSeconds, WallSeconds, FrameEnd.GetPtrOrNull(), NowSeconds);
#if WITH_EDITOR
	if (CompilingManager != nullptr)
	{
		CompilingManager->RecordNumRemainingAssets();
	}
#endif
}

TOptional<FRL5FrameEnd> URL5SharedRigs::MakeFrameEnd() const
{
	check(IsInGameThread());
	return WorldsInTick == 0 ? TOptional<FRL5FrameEnd>(FRL5FrameEnd()) : TOptional<FRL5FrameEnd>();
}

void URL5SharedRigs::OnWorldTickStart(UWorld*, ELevelTick, float)
{
	++WorldsInTick;
}

void URL5SharedRigs::OnWorldTickEnd(UWorld*, ELevelTick, float)
{
	// A tick that started before the subsystem listened ends with nothing counted.
	WorldsInTick = FMath::Max(WorldsInTick - 1, 0);
}

void URL5SharedRigs::AdvanceResidencies(double NowSeconds, double WallSeconds, const FRL5FrameEnd* FrameEnd, TOptional<double> EndFrameSeconds)
{
	check(IsInGameThread());
	// A residency pending release hands its locked image back at the first frame's end behind its task, ahead of the
	// moves of a residency waiting for it, and with no frame end where nothing else holds its rig. Both walks are over
	// copies, as the post-evaluation a move's join runs may bind a component, and a Bind may add a residency.
	const TArray<TSharedRef<FRL5Residency>, TInlineAllocator<32>> Pending(PendingRelease);
	for (const TSharedRef<FRL5Residency>& Each : Pending)
	{
		if (FrameEnd != nullptr || !Each->IsRigHeld())
		{
			Each->ReleaseCompletedTask(FrameEnd);
		}
	}
	DrainBoundNodes();
	ListExpired(&SampleDue, &FRL5FrameEndListing::SampleSeconds, NowSeconds, false);
	ListExpired(&RetryDue, &FRL5FrameEndListing::RetrySeconds, WallSeconds, true);
	// The list taken whole: a residency the walk lists - a report, launch or rebind of the walk, one it adds, one it leaves
	// not quiet - is visited at the next frame end. Both arrays are kept, so a walk allocates nothing once grown, and are
	// moved out, as the post-evaluation a move's join runs may bind a component, and a Bind may add a residency.
	TArray<TWeakPtr<FRL5Residency>> Listed = MoveTemp(ListedResidencies);
	Listed.Reset();
	Swap(Listed, FrameEndDue->Residencies);
	TArray<TSharedRef<FRL5Residency>> Standing = MoveTemp(StandingResidencies);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(RL5Tick_Copy);
		Standing.Reset(Listed.Num());
		for (const TWeakPtr<FRL5Residency>& Each : Listed)
		{
			const TSharedPtr<FRL5Residency> Residency = Each.Pin();
			if (Residency.IsValid() && Residency->IsOnFrameEnds())
			{
				Residency->FrameEndListing.bListed = false;
				Standing.Add(Residency.ToSharedRef());
			}
		}
		Listed.Reset();
	}
	ListedResidencies = MoveTemp(Listed);
	// Set by a gated launch of the walk; one set at its end is triggered here.
	TOptional<UE::Tasks::FTaskEvent> Gate;
	for (const TSharedRef<FRL5Residency>& Each : Standing)
	{
		ForTestRecord([](FTestRecord& Record) { ++Record.NumVisits; });
		Each->ReportStreamingRequest();
		Each->Advance(NowSeconds, WallSeconds, FrameEnd, &Gate);
		if (!Each->IsQuiet(WallSeconds))
		{
			Each->MarkFrameEndDue();
		}
		ListExpiry(&SampleDue, &Each->FrameEndListing.SampleSeconds, Each->GetNextSampleSeconds(NowSeconds), Each);
		ListExpiry(&RetryDue, &Each->FrameEndListing.RetrySeconds, Each->GetNextRetrySeconds(), Each);
	}
	if (FRL5ResidencyTask::TriggerGate(&Gate))
	{
		ForTestRecord([](FTestRecord& Record) { ++Record.NumGatesTriggered; });
	}
	DrainBoundNodes();
	BindDrained();
	// Behind every Advance and bind: each residency visited, and each the walk or a bind listed - one added by them
	// included -, whose report listed it. No game code runs from here to the return.
	if (EndFrameSeconds.IsSet())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(RL5Tick_EndFrame);
		for (const TSharedRef<FRL5Residency>& Each : Standing)
		{
			Each->OnEndFrame(EndFrameSeconds.GetValue());
		}
		EndFrameListed(EndFrameSeconds.GetValue());
	}
	Standing.Reset();
	StandingResidencies = MoveTemp(Standing);
	PendingRelease.RemoveAll([](const TSharedRef<FRL5Residency>& Residency)
	{
		// A rig a task made and nothing took is the task's alone.
		return (!Residency->HasTaskInFlight() || Residency->IsTaskComplete()) && !Residency->GetImage()->HasFetchInFlight() && !Residency->IsRigHeld();
	});
	// One left with nothing in flight waits for its holders alone and rests: a node's copy letting go of the rig pushes its
	// bound node, which walks; any other holder's let-go is found at the eviction delay's expiry.
	bPendingReleaseRests = true;
	for (const TSharedRef<FRL5Residency>& Each : PendingRelease)
	{
		if (Each->HasTaskInFlight() || Each->GetImage()->HasFetchInFlight())
		{
			bPendingReleaseRests = false;
		}
		else
		{
			ListExpiry(&SampleDue, &Each->FrameEndListing.SampleSeconds, NowSeconds + static_cast<double>(FMath::Max(SampledEvictionDelaySeconds, 0.0f)), Each);
		}
	}
#if STATS
	// Set at a walk alone: behind a frame end that walks none each reads as the last walk left it.
	int32 NumRigs = 0;
	int32 NumTasks = 0;
	uint64 NumBytes = 0;
	for (const TPair<TObjectKey<const UDNA3Asset>, TSharedRef<FRL5Residency>>& Each : Residencies)
	{
		NumRigs += Each.Value->GetRig().Rig.IsValid() ? 1 : 0;
		NumTasks += Each.Value->HasTaskInFlight() ? 1 : 0;
		NumBytes += Each.Value->GetResidentSize();
	}
	// A residency pending release whose image is locked adds the count it last took.
	for (const TSharedRef<FRL5Residency>& Each : PendingRelease)
	{
		Each->RecordResidentSize();
		NumBytes += Each->GetResidentSize();
	}
	SET_DWORD_STAT(STAT_RigLogic5_ResidentRigCount, NumRigs);
	SET_DWORD_STAT(STAT_RigLogic5_TaskInFlightCount, NumTasks);
	SET_MEMORY_STAT(STAT_RigLogic5_ResidentImageBytes, NumBytes);
	SET_MEMORY_STAT_FName(ImageAllocatedBytesStat.GetName(), MemoryResources->Get(EDNA3MemoryCategory::Image)->GetCount().LiveBytes);
	SET_MEMORY_STAT_FName(RigAllocatedBytesStat.GetName(), MemoryResources->Get(EDNA3MemoryCategory::Rig)->GetCount().LiveBytes);
	SET_MEMORY_STAT_FName(InstanceAllocatedBytesStat.GetName(), MemoryResources->Get(EDNA3MemoryCategory::Instance)->GetCount().LiveBytes);
#endif
}

void URL5SharedRigs::EndFrameListed(double EndFrameSeconds)
{
	for (const TWeakPtr<FRL5Residency>& Each : FrameEndDue->Residencies)
	{
		if (const TSharedPtr<FRL5Residency> Residency = Each.Pin())
		{
			Residency->OnEndFrame(EndFrameSeconds);
		}
	}
}

void URL5SharedRigs::DrainBoundNodes()
{
	check(IsInGameThread());
	while (TOptional<TSharedRef<FRL5BoundNode>> Drained = FrameEndDue->BoundNodes.Dequeue())
	{
		// An exchange, not a store: a push whose own read-modify-write found the bound node still queued, and so queued nothing,
		// is ordered ahead of this one, so the bind behind reads the flag it set and this reads its bits; a push ordered
		// behind it queues the bound node again.
		const uint8 Asked = Drained.GetValue()->Pushed.exchange(0u, std::memory_order_acq_rel);
		ForTestRecord([](FTestRecord& Record) { ++Record.NumBoundNodesDrained; });
		if ((Asked & FRL5BoundNode::VisitBit) != 0)
		{
			// The push may be a node's copy letting go of the rig a residency pending release waits on, which its bound node is
			// listed in no more.
			bPendingReleaseRests = false;
			if (const TSharedPtr<FRL5Residency> Residency = Drained.GetValue()->Residency.Pin())
			{
				Residency->MarkFrameEndDue();
			}
		}
		DrainedBoundNodes.Add(MoveTemp(Drained.GetValue()));
	}
}

void URL5SharedRigs::BindDrained()
{
	check(IsInGameThread());
	// Moved out: the loop walks a list no call inside a bind adds to; its allocation is kept where none did.
	TArray<TSharedRef<FRL5BoundNode>> Drained = MoveTemp(DrainedBoundNodes);
	for (const TSharedRef<FRL5BoundNode>& Each : Drained)
	{
		if (Each->BindAtFrameEnd(FrameEndNumber))
		{
			ForTestRecord([](FTestRecord& Record) { ++Record.NumFrameEndBinds; });
		}
	}
	Drained.Reset();
	if (DrainedBoundNodes.IsEmpty())
	{
		DrainedBoundNodes = MoveTemp(Drained);
	}
}

void URL5SharedRigs::OnEndFrame()
{
	check(IsInGameThread());
	AdvanceFrameEnd(FApp::GetCurrentTime(), FPlatformTime::Seconds());
}

void URL5SharedRigs::OnPostGarbageCollect()
{
	for (auto It = Residencies.CreateIterator(); It; ++It)
	{
		if (It->Key.ResolveObjectPtr() == nullptr)
		{
			QueueForRelease(It->Value);
			It.RemoveCurrent();
		}
		else
		{
			It->Value->Purge();
		}
	}
	// A collected asset's bound nodes rebind, as those of a residency released do: the mesh names another asset or none.
	for (auto It = WaitingBoundNodes.CreateIterator(); It; ++It)
	{
		if (It->Key.ResolveObjectPtr() == nullptr)
		{
			for (const TWeakPtr<FRL5BoundNode>& Each : It->Value)
			{
				if (const TSharedPtr<FRL5BoundNode> BoundNode = Each.Pin())
				{
					BoundNode->MarkRebindDue();
				}
			}
			It.RemoveCurrent();
		}
	}
}

void URL5SharedRigs::QueueForRelease(const TSharedRef<FRL5Residency>& Residency)
{
	Residency->MarkRebindDue();
	Residency->LeaveFrameEnds();
	PendingRelease.Add(Residency);
	bPendingReleaseRests = false;
}

bool URL5SharedRigs::ListExpired(TArray<FExpiry>* Heap, double FRL5FrameEndListing::*ListedSeconds, double Seconds, bool bInclusive)
{
	bool bListed = false;
	while (!Heap->IsEmpty() && (bInclusive ? Seconds >= Heap->HeapTop().Seconds : Seconds > Heap->HeapTop().Seconds))
	{
		FExpiry Top;
		Heap->HeapPop(Top, FIsEarlier(), EAllowShrinking::No);
		const TSharedPtr<FRL5Residency> Residency = Top.Residency.Pin();
		// An entry for a time its residency no longer expires at is dropped.
		if (Residency.IsValid() && (*Residency).FrameEndListing.*ListedSeconds == Top.Seconds)
		{
			(*Residency).FrameEndListing.*ListedSeconds = TNumericLimits<double>::Max();
			Residency->MarkFrameEndDue();
			bListed = true;
		}
	}
	return bListed;
}

void URL5SharedRigs::ListExpiry(TArray<FExpiry>* Heap, double* ListedSeconds, double Seconds, const TSharedRef<FRL5Residency>& Residency)
{
	// A later time is not pushed while an earlier one stands: the earlier visits the residency, which pushes its time
	// then, so a residency stands in a heap once and a frame's visits push nothing where nothing moved earlier.
	if (Seconds >= *ListedSeconds)
	{
		return;
	}
	*ListedSeconds = Seconds;
	Heap->HeapPush(FExpiry{Seconds, Residency}, FIsEarlier());
}
