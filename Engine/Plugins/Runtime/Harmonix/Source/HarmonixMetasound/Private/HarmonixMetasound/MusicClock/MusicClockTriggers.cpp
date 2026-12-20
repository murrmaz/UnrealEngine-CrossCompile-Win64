// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HarmonixMetasound/MusicClock/MusicClockTriggers.h"

#include "Logging/LogMacros.h"
#include "UObject/Class.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogMusicClockTriggers, Log, All)

namespace MusicClockTriggersPrivate
{
	uint64 MakeTriggerId()
	{
		// Shared by every clock, so a handle can be removed without knowing which clock holds it.
		static std::atomic<uint64> NextTriggerId = 0;
		return ++NextTriggerId;
	}
}

FMusicSubdivisionTriggerHandle::FMusicSubdivisionTriggerHandle(uint64 InId)
	: Id(InId)
{
}

bool FMusicSubdivisionTriggerHandle::IsValid() const
{
	return Id != 0;
}

void FMusicSubdivisionTriggerHandle::Invalidate()
{
	Id = 0;
}

uint64 FMusicSubdivisionTriggerHandle::GetId() const
{
	return Id;
}

bool FMusicSubdivisionTriggerHandle::operator==(const FMusicSubdivisionTriggerHandle& Other) const
{
	return Id == Other.Id;
}

uint32 GetTypeHash(const FMusicSubdivisionTriggerHandle& Handle)
{
	return GetTypeHash(Handle.Id);
}

FMusicTimestampTriggerHandle::FMusicTimestampTriggerHandle(uint64 InId)
	: Id(InId)
{
}

bool FMusicTimestampTriggerHandle::IsValid() const
{
	return Id != 0;
}

void FMusicTimestampTriggerHandle::Invalidate()
{
	Id = 0;
}

uint64 FMusicTimestampTriggerHandle::GetId() const
{
	return Id;
}

bool FMusicTimestampTriggerHandle::operator==(const FMusicTimestampTriggerHandle& Other) const
{
	return Id == Other.Id;
}

uint32 GetTypeHash(const FMusicTimestampTriggerHandle& Handle)
{
	return GetTypeHash(Handle.Id);
}

FMusicSubdivisionTriggerHandle FMusicClockTriggers::AddSubdivisionTrigger(const FMusicTimeInterval& Interval, bool bRepeating, FOnMusicTriggerNative Delegate)
{
	// Unlike a node's inputs, a registered interval can't change, so it is rejected rather than clamped.
	if (!Interval.IsValid())
	{
		UE_LOGF(LogMusicClockTriggers, Error, "Subdivision trigger not added: interval %ls x %d with offset %ls x %d isn't valid. The interval can't be None, its multiplier must be %d to %d and the offset multiplier %d to %d.",
			*UEnum::GetValueAsString(Interval.Interval), Interval.IntervalMultiplier, *UEnum::GetValueAsString(Interval.Offset), Interval.OffsetMultiplier,
			FMusicTimeInterval::MinIntervalMultiplier, FMusicTimeInterval::MaxIntervalMultiplier, FMusicTimeInterval::MinOffsetMultiplier, FMusicTimeInterval::MaxOffsetMultiplier);
		return FMusicSubdivisionTriggerHandle();
	}

	FSubdivisionTriggerBatch* Batch = SubdivisionBatches.FindByPredicate([&Interval](const FSubdivisionTriggerBatch& Candidate)
	{
		return Candidate.Interval == Interval;
	});
	if (!Batch)
	{
		Batch = &SubdivisionBatches.AddDefaulted_GetRef();
		Batch->Interval = Interval;
	}

	const FMusicSubdivisionTriggerHandle Handle = FMusicSubdivisionTriggerHandle(MusicClockTriggersPrivate::MakeTriggerId());
	Batch->Triggers.Add({ Handle, MoveTemp(Delegate), bRepeating });
	return Handle;
}

void FMusicClockTriggers::RemoveSubdivisionTrigger(const FMusicSubdivisionTriggerHandle& Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}

	// Marked rather than removed, since this can run from a delegate while the triggers are being fired. The delegate is
	// released now, as the next update that prunes the trigger may be a long way off on a clock that isn't running.
	// FireTrigger runs a copy, so this is safe from the trigger's own delegate.
	for (FSubdivisionTriggerBatch& Batch : SubdivisionBatches)
	{
		for (FSubdivisionTrigger& Trigger : Batch.Triggers)
		{
			if (Trigger.Handle == Handle)
			{
				Trigger.Handle.Invalidate();
				Trigger.Delegate.Unbind();
				return;
			}
		}
	}
}

FMusicTimestampTriggerHandle FMusicClockTriggers::AddTimestampTrigger(
	const FMusicTimestamp& Timestamp,
	EMidiClockSubdivisionQuantization Quantization,
	bool bTriggerDuringSeek,
	bool bRepeating,
	FOnMusicTriggerNative Delegate)
{
	const FMusicTimestampTriggerHandle Handle = FMusicTimestampTriggerHandle(MusicClockTriggersPrivate::MakeTriggerId());
	TimestampTriggers.Add({ Handle, MoveTemp(Delegate), Timestamp, Quantization, bRepeating, bTriggerDuringSeek });
	return Handle;
}

void FMusicClockTriggers::RemoveTimestampTrigger(const FMusicTimestampTriggerHandle& Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}

	// Marked rather than removed, and the delegate released now, as for a subdivision trigger.
	for (FTimestampTrigger& Trigger : TimestampTriggers)
	{
		if (Trigger.Handle == Handle)
		{
			Trigger.Handle.Invalidate();
			Trigger.Delegate.Unbind();
			return;
		}
	}
}

void FMusicClockTriggers::Update(const FMusicClockTriggerState& State)
{
	// Clear any triggers that were marked for deletion since the last update, even while the clock has no position,
	// so their delegates are released.
	PruneTriggers();

	if (!State.CurrentPos || !State.Maps)
	{
		ResetPosition();
		return;
	}

	const ISongMapEvaluator& Maps = *State.Maps;
	const int32 CurrentTick = FMath::FloorToInt32(Maps.MsToTick(State.CurrentPos->SecondsIncludingCountIn * 1000.0f));
	const TOptional<int32> LastTickReached = LastUpdateTick;
	const TOptional<int32> PreviousTick = PendingSeekTick ? *PendingSeekTick - 1 : LastUpdateTick;

	// Always track the ticks even if there are no triggers, so we have proper previous frame data when a trigger is added.
	if (State.ClockState == EMusicClockState::Running)
	{
		// Held when the position moves back without a seek or a loop, so the ticks it moves back over don't fire again.
		const bool bReachedCurrentTick = !PreviousTick || State.bSeeked || State.bLooped || CurrentTick > *PreviousTick;
		LastUpdateTick = bReachedCurrentTick ? CurrentTick : PreviousTick;
		PendingSeekTick.Reset();
	}
	else if (!PreviousTick || State.bSeeked)
	{
		PendingSeekTick = CurrentTick;
	}

	if (SubdivisionBatches.IsEmpty() && TimestampTriggers.IsEmpty())
	{
		// The next trigger added starts from the meter it is first tested in, rather than a change from this one.
		LastTimeSignature.Reset();
		return;
	}

	// Breaks down the elapsed time into a set of events that affects triggers.
	FElapsedEvents Events;
	ResolveElapsedEvents(Maps, State, LastTickReached, PreviousTick, CurrentTick, LastTimeSignature, Events);
	if (Events.IsEmpty())
	{
		return;
	}

	// Resolve all triggers before firing any of them. Ensures consistent results even if callbacks invalidate clock state like SongMaps.
	struct FSubdivisionBatchToFire
	{
		int32 BatchIndex = 0;
		int32 NumTriggers = 0;
	};

	TArray<FSubdivisionBatchToFire, TInlineAllocator<8>> SubdivisionBatchesToFire;
	for (int32 BatchIndex = 0; BatchIndex < SubdivisionBatches.Num(); ++BatchIndex)
	{
		FSubdivisionTriggerBatch& Batch = SubdivisionBatches[BatchIndex];
		if (AdvanceSubdivisionGrid(Batch, Maps, Events))
		{
			SubdivisionBatchesToFire.Add({ BatchIndex, Batch.Triggers.Num() });
		}
	}

	TArray<int32, TInlineAllocator<8>> TimestampTriggersToFire;
	for (int32 TriggerIndex = 0; TriggerIndex < TimestampTriggers.Num(); ++TriggerIndex)
	{
		if (IsTimestampTriggerDue(TimestampTriggers[TriggerIndex], Maps, Events))
		{
			TimestampTriggersToFire.Add(TriggerIndex);
		}
	}

	// Fire all of the existing triggers.
	// Note that callbacks can add or remove triggers, FireTrigger will skip removed triggers and NumTriggers prevents firing new triggers.
	const FMidiSongPos SongPos = *State.CurrentPos;
	for (const FSubdivisionBatchToFire& BatchToFire : SubdivisionBatchesToFire)
	{
		for (int32 TriggerIndex = 0; TriggerIndex < BatchToFire.NumTriggers; ++TriggerIndex)
		{
			FireTrigger(SubdivisionBatches[BatchToFire.BatchIndex].Triggers[TriggerIndex], SongPos);
		}
	}

	for (int32 TriggerIndex : TimestampTriggersToFire)
	{
		FireTrigger(TimestampTriggers[TriggerIndex], SongPos);
	}
}

void FMusicClockTriggers::ResetPosition()
{
	LastUpdateTick.Reset();
	PendingSeekTick.Reset();
	LastTimeSignature.Reset();
}

void FMusicClockTriggers::PruneTriggers()
{
	for (TArray<FSubdivisionTriggerBatch>::TIterator It = SubdivisionBatches.CreateIterator(); It; ++It)
	{
		It->Triggers.RemoveAll([](const FSubdivisionTrigger& Trigger) { return !Trigger.Handle.IsValid(); });

		// So a batch added later with this interval starts a new grid.
		if (It->Triggers.IsEmpty())
		{
			It.RemoveCurrent();
		}
	}

	TimestampTriggers.RemoveAll([](const FTimestampTrigger& Trigger) { return !Trigger.Handle.IsValid(); });
}

void FMusicClockTriggers::ResolveElapsedEvents(
	const ISongMapEvaluator& Maps,
	const FMusicClockTriggerState& State,
	TOptional<int32> LastTickReached,
	TOptional<int32> PreviousTick,
	int32 CurrentTick,
	TOptional<FTimeSignature>& InOutTimeSignature,
	FElapsedEvents& OutEvents)
{
	// Like the MIDI clock, which only advances while playing, but seeks in any state.
	const bool bAdvancing = State.ClockState == EMusicClockState::Running;

	if (PreviousTick && !State.bSeeked)
	{
		if (!bAdvancing)
		{
			return;
		}

		const int32 LastTick = *PreviousTick;
		if (!State.bLooped)
		{
			// A position that moved back without a seek or a loop has nothing new to test.
			AppendAdvance(Maps, LastTick + 1, CurrentTick, InOutTimeSignature, OutEvents);
			return;
		}

		if (State.LoopRegion)
		{
			// Rounded, since the region's ticks went through float timestamps and can land just short of a whole tick.
			const int32 LoopStartTick = FMath::RoundToInt32(Maps.MusicTimestampToTick(State.LoopRegion->GetStart()));
			const int32 LoopEndTick = FMath::RoundToInt32(Maps.MusicTimestampToTick(State.LoopRegion->GetEnd()));
			if (LoopStartTick < LoopEndTick && LastTick < LoopEndTick && LoopStartTick <= CurrentTick && CurrentTick < LoopEndTick)
			{
				AppendAdvance(Maps, LastTick + 1, LoopEndTick - 1, InOutTimeSignature, OutEvents);
				OutEvents.Emplace(TInPlaceType<FLoop>(), FLoop{ LoopStartTick });
				AppendAdvance(Maps, LoopStartTick, CurrentTick, InOutTimeSignature, OutEvents);
				return;
			}
		}
	}

	// Starting counts as a seek from before the song's first tick. So does a loop without a region that holds both
	// positions, since the ticks either side of the wrap are unknown.
	OutEvents.Emplace(TInPlaceType<FSeek>(), FSeek{ LastTickReached.Get(-1), CurrentTick });

	// The MIDI clock would report the meter it lands in as a change, which moves the grid to the seek tick. A game clock
	// can start anywhere in a song, so the grid lines up to the bar instead.
	InOutTimeSignature.Reset();

	// A clock that isn't advancing reaches the tick it landed on with its first advance.
	if (bAdvancing)
	{
		AppendAdvance(Maps, CurrentTick, CurrentTick, InOutTimeSignature, OutEvents);
	}
	else if (!Maps.BarMapIsEmpty())
	{
		// Taken now, so a meter that changes before the clock continues is still a change, as the MIDI clock reports
		// a change of song maps while paused.
		InOutTimeSignature = *Maps.GetTimeSignatureAtTick(CurrentTick);
	}
}

void FMusicClockTriggers::AppendAdvance(
	const ISongMapEvaluator& Maps,
	int32 FirstTick,
	int32 LastTick,
	TOptional<FTimeSignature>& InOutTimeSignature,
	FElapsedEvents& OutEvents)
{
	if (LastTick < FirstTick)
	{
		return;
	}

	// Split at each time signature change, which the MIDI clock reports before the tick it lands on.
	if (!Maps.BarMapIsEmpty())
	{
		// Also a change of meter at the first tick: a point there, the meter at a loop's start, or replaced song maps.
		AppendTimeSignatureChange(FirstTick, *Maps.GetTimeSignatureAtTick(FirstTick), InOutTimeSignature, OutEvents);

		const int32 NumPoints = Maps.GetNumTimeSignatureChanges();
		for (int32 PointIndex = FMath::Max(Maps.GetTimeSignaturePointIndexAtTick(FirstTick) + 1, 0); PointIndex < NumPoints; ++PointIndex)
		{
			const FTimeSignaturePoint& Point = Maps.GetTimeSignaturePoint(PointIndex);
			if (Point.StartTick > LastTick)
			{
				break;
			}

			if (Point.StartTick <= FirstTick)
			{
				continue;
			}

			OutEvents.Emplace(TInPlaceType<FAdvance>(), FAdvance{ FirstTick, Point.StartTick - 1 });
			AppendTimeSignatureChange(Point.StartTick, Point.TimeSignature, InOutTimeSignature, OutEvents);
			FirstTick = Point.StartTick;
		}
	}

	OutEvents.Emplace(TInPlaceType<FAdvance>(), FAdvance{ FirstTick, LastTick });
}

void FMusicClockTriggers::AppendTimeSignatureChange(int32 Tick, const FTimeSignature& TimeSignature, TOptional<FTimeSignature>& InOutTimeSignature, FElapsedEvents& OutEvents)
{
	// As the MIDI clock does, only a different meter is a change. An unset one is taken without reporting a change.
	if (InOutTimeSignature && *InOutTimeSignature != TimeSignature)
	{
		OutEvents.Emplace(TInPlaceType<FTimeSignatureChange>(), FTimeSignatureChange{ Tick });
	}
	InOutTimeSignature = TimeSignature;
}

template <typename TTrigger>
void FMusicClockTriggers::FireTrigger(TTrigger& Trigger, const FMidiSongPos& SongPos)
{
	// Removed by a delegate that ran earlier in this update.
	if (!Trigger.Handle.IsValid())
	{
		return;
	}

	// Taken out of the trigger, since the delegate can add triggers, which may move this one while it runs.
	// A one-shot is done with its delegate, so it's moved rather than copied.
	const FOnMusicTriggerNative Delegate = Trigger.bRepeating ? Trigger.Delegate : MoveTemp(Trigger.Delegate);
	if (!Trigger.bRepeating)
	{
		Trigger.Handle.Invalidate();
	}

	Delegate.ExecuteIfBound(SongPos);
}

bool FMusicClockTriggers::AdvanceSubdivisionGrid(FSubdivisionTriggerBatch& Batch, const ISongMapEvaluator& Maps, TConstArrayView<FElapsedEvent> Events)
{
	// The same grid as Harmonix::Midi::Ops::FPulseGenerator::Process, with each pulse in an advance a hit.
	// A new batch lines up with the first tick the events cover, as the node lines up with the clock before its events.
	if (!Batch.NextPulse)
	{
		int32 FirstTick = 0;
		if (const FAdvance* AsAdvance = Events[0].TryGet<FAdvance>())
		{
			FirstTick = AsAdvance->FirstTick;
		}
		else if (const FLoop* AsLoop = Events[0].TryGet<FLoop>())
		{
			FirstTick = AsLoop->FirstTickInLoop;
		}
		else if (const FSeek* AsSeek = Events[0].TryGet<FSeek>())
		{
			FirstTick = AsSeek->NewTick;
		}
		else if (const FTimeSignatureChange* AsTimeSignatureChange = Events[0].TryGet<FTimeSignatureChange>())
		{
			FirstTick = AsTimeSignatureChange->Tick;
		}
		AlignSubdivisionGrid(Batch, Maps, FirstTick);
	}

	bool bHit = false;
	for (const FElapsedEvent& Event : Events)
	{
		if (const FAdvance* AsAdvance = Event.TryGet<FAdvance>())
		{
			if (!Batch.NextPulse)
			{
				continue;
			}

			int32 PulseTick = FMath::TruncToInt32(Maps.MusicTimestampToTick(*Batch.NextPulse));
			while (AsAdvance->LastTick >= PulseTick)
			{
				const TOptional<FMusicTimestamp> NextPulse = MusicSubdivisionGrid::NextGridPositionAfter(Maps, Batch.Interval, *Batch.NextPulse);
				if (!NextPulse)
				{
					// The grid is gone, as without a bar map. A later update lines up again once there is one, rather than
					// catching up from here.
					Batch.NextPulse.Reset();
					break;
				}
				bHit = true;
				Batch.NextPulse = NextPulse;
				PulseTick = FMath::TruncToInt32(Maps.MusicTimestampToTick(*NextPulse));
			}
		}
		else if (!Batch.NextPulse)
		{
			// Like the node, which only moves a pulse it has. There is none without a bar map.
			continue;
		}
		else if (const FTimeSignatureChange* AsTimeSignatureChange = Event.TryGet<FTimeSignatureChange>())
		{
			AlignSubdivisionGrid(Batch, Maps, AsTimeSignatureChange->Tick);
		}
		else if (const FLoop* AsLoop = Event.TryGet<FLoop>())
		{
			AlignSubdivisionGrid(Batch, Maps, AsLoop->FirstTickInLoop);
		}
		else if (const FSeek* AsSeek = Event.TryGet<FSeek>())
		{
			AlignSubdivisionGrid(Batch, Maps, AsSeek->NewTick);
		}
	}

	return bHit;
}

void FMusicClockTriggers::AlignSubdivisionGrid(FSubdivisionTriggerBatch& Batch, const ISongMapEvaluator& Maps, int32 Tick)
{
	Batch.NextPulse = MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, Batch.Interval, Tick);
}

bool FMusicClockTriggers::IsTimestampTriggerDue(const FTimestampTrigger& Trigger, const ISongMapEvaluator& Maps, TConstArrayView<FElapsedEvent> Events)
{
	// Every update, since the song maps can change under the same timestamp.
	const int32 TriggerTick = Maps.MusicTimestampToQuantizedTick(Trigger.Timestamp, Trigger.Quantization);
	return Events.ContainsByPredicate([&Trigger, TriggerTick](const FElapsedEvent& Event)
	{
		// The same test as the MIDI Clock Timestamp Trigger node.
		if (const FAdvance* AsAdvance = Event.TryGet<FAdvance>())
		{
			return AsAdvance->FirstTick <= TriggerTick && TriggerTick <= AsAdvance->LastTick;
		}

		if (const FSeek* AsSeek = Event.TryGet<FSeek>())
		{
			return Trigger.bTriggerDuringSeek && AsSeek->LastTickBeforeSeek < TriggerTick && TriggerTick < AsSeek->NewTick;
		}

		return false;
	});
}
