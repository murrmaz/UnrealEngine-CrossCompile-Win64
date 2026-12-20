// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HarmonixMetasound/MidiOps/PulseGenerator.h"

namespace Harmonix::Midi::Ops
{
	void FPulseGenerator::Enable(const bool bEnable)
	{
		Enabled = bEnable;
	}

	void FPulseGenerator::SetInterval(const FMusicTimeInterval& NewInterval)
	{
		FMusicTimeInterval ClampedNewInterval = NewInterval;
		ClampedNewInterval.IntervalMultiplier = FMath::Clamp(ClampedNewInterval.IntervalMultiplier, FMusicTimeInterval::MinIntervalMultiplier, FMusicTimeInterval::MaxIntervalMultiplier);
		ClampedNewInterval.OffsetMultiplier = FMath::Clamp(ClampedNewInterval.OffsetMultiplier, FMusicTimeInterval::MinOffsetMultiplier, FMusicTimeInterval::MaxOffsetMultiplier);

		if (ClampedNewInterval != Interval)
		{
			Interval = ClampedNewInterval;

			// The pending pulse is on the old grid. The next advance lines up the new one, rather than stepping on from the old.
			NextPulseOn.Reset();
		}
	}

	void FPulseGenerator::SetDutyCycle(float InDutyCycle)
	{
		DutyCycle = FMath::Clamp(InDutyCycle, 0.0f, 1.0f);
	}

	void FPulseGenerator::Reset()
	{
		NextPulseOn.Reset();
		NextPulseOff.Reset();
	}

	void FPulseGenerator::Process(
		const HarmonixMetasound::FMidiClock& MidiClock,
		const TFunctionRef<void(const FPulseInfo&)>& TriggerPulseOn,
		const TFunctionRef<void(const FPulseInfo&)>& TriggerPulseOff)
	{
		using namespace HarmonixMetasound;
		using namespace HarmonixMetasound::MidiClockMessageTypes;

		for (const FMidiClockEvent& ClockEvent : MidiClock.GetMidiClockEventsInBlock())
		{
			if (const FAdvance* AsAdvance = ClockEvent.TryGet<FAdvance>())
			{
				const ISongMapEvaluator& SongMaps = MidiClock.GetSongMapEvaluator();

				// Without a pending pulse on, as at the start or once the grid or interval changes, the grid lines up where the
				// clock first advances. A paused block has no advance, and the clock reports its start as tick 0. An interval
				// that isn't valid has no grid, so a sounding pulse still ends but no new one starts.
				if (!NextPulseOn)
				{
					NextPulseOn = MusicSubdivisionGrid::FirstGridPositionAtOrAfter(SongMaps, Interval, AsAdvance->FirstTickToProcess);
				}

				while (true)
				{
					// A pulse ends by the time the next one starts, which a change to the interval or the song maps can bring
					// earlier. With a full duty cycle it ends on the next one's tick, before that one starts.
					if (NextPulseOff)
					{
						int32 PulseOffTick = SongMaps.MusicTimestampToTick(*NextPulseOff);
						if (NextPulseOn)
						{
							PulseOffTick = FMath::Min(PulseOffTick, SongMaps.MusicTimestampToTick(*NextPulseOn));
						}

						if (PulseOffTick <= AsAdvance->LastTickToProcess())
						{
							TriggerPulseOff({ ClockEvent.BlockFrameIndex, PulseOffTick });
							NextPulseOff.Reset();
							continue;
						}
					}

					if (!NextPulseOn)
					{
						break;
					}

					const int32 PulseTick = SongMaps.MusicTimestampToTick(*NextPulseOn);
					if (PulseTick > AsAdvance->LastTickToProcess())
					{
						break;
					}

					const TOptional<FMusicTimestamp> FollowingPulseOn = MusicSubdivisionGrid::NextGridPositionAfter(SongMaps, Interval, *NextPulseOn);
					if (!FollowingPulseOn)
					{
						// The grid is gone, as without a bar map. The first pulse is placed again once there is one, rather
						// than catching up from here.
						NextPulseOn.Reset();
						break;
					}

					if (DutyCycle > 0.0f)
					{
						const float FollowingPulseOnTick = SongMaps.MusicTimestampToTick(*FollowingPulseOn);
						const FMusicTimestamp PulseOffTimestamp = SongMaps.TickToMusicTimestamp(FMath::Lerp(static_cast<float>(PulseTick), FollowingPulseOnTick, DutyCycle));

						// A duty cycle short enough to end on the tick it starts has no pulse.
						if (SongMaps.MusicTimestampToTick(PulseOffTimestamp) > PulseTick)
						{
							TriggerPulseOn({ ClockEvent.BlockFrameIndex, PulseTick });
							NextPulseOff = PulseOffTimestamp;
						}
					}

					NextPulseOn = FollowingPulseOn;
				}
			}
			else if (const FTimeSignatureChange* AsTimeSigChange = ClockEvent.TryGet<FTimeSignatureChange>())
			{
				AlignSubdivisionGrid(MidiClock.GetSongMapEvaluator(), AsTimeSigChange->Tick);
			}
			else if (const FLoop* AsLoop = ClockEvent.TryGet<FLoop>())
			{
				AlignSubdivisionGrid(MidiClock.GetSongMapEvaluator(), AsLoop->FirstTickInLoop);
			}
			else if (const FSeek* AsSeek = ClockEvent.TryGet<FSeek>())
			{
				AlignSubdivisionGrid(MidiClock.GetSongMapEvaluator(), AsSeek->NewNextTick);
			}
		}
	}

	void FPulseGenerator::AlignSubdivisionGrid(const ISongMapEvaluator& SongMaps, const int32 Tick)
	{
		// A sounding pulse ends where the clock lands rather than on the grid, which a loop might never reach and which may be gone.
		if (NextPulseOff)
		{
			NextPulseOff = SongMaps.TickToMusicTimestamp(static_cast<float>(Tick));
		}

		NextPulseOn = MusicSubdivisionGrid::FirstGridPositionAtOrAfter(SongMaps, Interval, Tick);
	}

	void FMidiPulseGenerator::Reset()
	{
		FPulseGenerator::Reset();

		LastNoteOn.Reset();
	}

	void FMidiPulseGenerator::Process(const HarmonixMetasound::FMidiClock& MidiClock, HarmonixMetasound::FMidiStream& OutStream)
	{
		OutStream.PrepareBlock();

		// kill any notes if the interval becomes invalid
		if (GetInterval().Interval == EMidiClockSubdivisionQuantization::None && LastNoteOn.IsSet())
		{
			check(LastNoteOn->MidiMessage.IsNoteOn());
			const int32 NoteOffSample = 0;

			// Trigger the note off one tick before the note on
			const int32 NoteOffTick = MidiClock.GetNextTickToProcessAtBlockFrame(0);

			FMidiMsg Msg{ FMidiMsg::CreateAllNotesOff() };
			HarmonixMetasound::FMidiStreamEvent Event{ &VoiceGenerator, Msg };
			Event.BlockSampleFrameIndex = NoteOffSample;
			Event.AuthoredMidiTick = NoteOffTick;
			Event.CurrentMidiTick = NoteOffTick;
			Event.TrackIndex = 1;
			OutStream.InsertMidiEvent(Event);

			LastNoteOn.Reset();	
		}

		FPulseGenerator::Process(MidiClock,
			[this, &OutStream](const FPulseInfo& Pulse)
			{
				PulseNoteOn(Pulse.BlockFrameIndex, Pulse.Tick, OutStream);
			},
			[this, &OutStream](const FPulseInfo& Pulse)
			{
				PulseNoteOff(Pulse.BlockFrameIndex, Pulse.Tick, OutStream);
			});
	}

	void FMidiPulseGenerator::PulseNoteOn(const int32 BlockFrameIndex, const int32 PulseTick, HarmonixMetasound::FMidiStream& OutStream)
	{
		if (Enabled)
		{
			FMidiMsg Msg{ FMidiMsg::CreateNoteOn(Channel - 1, NoteNumber, Velocity) };
			HarmonixMetasound::FMidiStreamEvent Event{ &VoiceGenerator, Msg };
			Event.BlockSampleFrameIndex = BlockFrameIndex;
			Event.AuthoredMidiTick = PulseTick;
			Event.CurrentMidiTick = PulseTick;
			Event.TrackIndex = Track;
			OutStream.InsertMidiEvent(Event);

			LastNoteOn.Emplace(MoveTemp(Event));
		}
	}

	void FMidiPulseGenerator::PulseNoteOff(const int32 BlockFrameIndex, const int32 PulseTick, HarmonixMetasound::FMidiStream& OutStream)
	{
		// Note off if there was a previous note on
		if (LastNoteOn.IsSet())
		{
			check(LastNoteOn->MidiMessage.IsNoteOn());
			// Trigger the note off one tick before the note on
			const int32 NoteOffTick = PulseTick;

			FMidiMsg Msg{ FMidiMsg::CreateNoteOff(LastNoteOn->MidiMessage.GetStdChannel(), LastNoteOn->MidiMessage.GetStdData1()) };
			HarmonixMetasound::FMidiStreamEvent Event{ &VoiceGenerator, Msg };
			Event.BlockSampleFrameIndex = BlockFrameIndex;
			Event.AuthoredMidiTick = PulseTick;
			Event.CurrentMidiTick = PulseTick;
			Event.TrackIndex = LastNoteOn->TrackIndex;
			OutStream.InsertMidiEvent(Event);

			LastNoteOn.Reset();
		}
	}

}
