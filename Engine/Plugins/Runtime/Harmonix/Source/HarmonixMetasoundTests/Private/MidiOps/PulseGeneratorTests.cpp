// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HarmonixMetasound/MidiOps/PulseGenerator.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace Harmonix::Midi::Ops::Tests
{
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FMidiPulseGeneratorBasicTest,
		"Harmonix.Midi.Ops.PulseGenerator.Basic",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMidiPulseGeneratorBasicTest::RunTest(const FString&)
	{
		FMidiPulseGenerator PulseGenerator;
		
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };

		constexpr float Tempo = 123;
		constexpr uint8 TimeSigNumerator = 4;
		constexpr uint8 TimeSigDenominator = 4;
		const auto Clock = MakeShared<HarmonixMetasound::FMidiClock>(OperatorSettings);
		Clock->AttachToSongMapEvaluator(MakeShared<FSongMaps>(Tempo, TimeSigNumerator, TimeSigDenominator));
		
		HarmonixMetasound::FMidiStream OutputStream;

		// Default: a pulse every beat
		{
			constexpr int32 NotesUntilWeAreSatisfiedThisWorks = 23;
			int32 NumNotesReceived = 0;

			Clock->SeekTo(0,0,0);
			Clock->SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

			FMusicTimeInterval Interval = PulseGenerator.GetInterval();
			FMusicTimestamp NextPulse{ 1, 1 };
			NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByOffset(NextPulse, Interval);

			int32 EndTick = 0;
			{
				FMusicTimestamp EndTimestamp{ NextPulse };
				for (int i = 0; i < NotesUntilWeAreSatisfiedThisWorks; ++i)
				{
					EndTimestamp = Clock->GetSongMapEvaluator().IncrementTimestampByInterval(EndTimestamp, Interval);
				}
				EndTick = Clock->GetSongMapEvaluator().MusicTimestampToTick(EndTimestamp);
			}
			
			while (Clock->GetLastProcessedMidiTick() < EndTick)
			{
				// Advance the clock, which will advance the play cursor in the pulse generator
				Clock->Advance(0, OperatorSettings.GetNumFramesPerBlock());

				// Process, which will pop the next notes
				OutputStream.PrepareBlock();
				PulseGenerator.Process(*Clock, OutputStream);
				
				// If this is a block where we should get a pulse, check that we got it
				if (Clock->GetLastProcessedMidiTick() >= Clock->GetSongMapEvaluator().MusicTimestampToTick(NextPulse))
				{
					const bool ShouldGetNoteOff = NumNotesReceived > 0;

					bool GotNoteOn = false;
					bool GotNoteOff = false;

					const TArray<HarmonixMetasound::FMidiStreamEvent> Events = OutputStream.GetEventsInBlock();

					if (Events.Num() != (ShouldGetNoteOff ? 2 : 1))
					{
						return false;
					}

					UTEST_EQUAL("Got the right number of events", Events.Num(), ShouldGetNoteOff ? 2 : 1);

					for (const HarmonixMetasound::FMidiStreamEvent& Event : Events)
					{
						if (Event.MidiMessage.IsNoteOn())
						{
							GotNoteOn = true;

							UTEST_EQUAL("Right track", Event.TrackIndex, PulseGenerator.Track);
							UTEST_EQUAL("Right channel", Event.MidiMessage.GetStdChannel(), PulseGenerator.Channel - 1);
							UTEST_EQUAL("Right note number", Event.MidiMessage.GetStdData1(), PulseGenerator.NoteNumber);
							UTEST_EQUAL("Right velocity", Event.MidiMessage.GetStdData2(), PulseGenerator.Velocity);

							++NumNotesReceived;
						}
						else if (Event.MidiMessage.IsNoteOff())
						{
							GotNoteOff = true;

							UTEST_EQUAL("Right track", Event.TrackIndex, PulseGenerator.Track);
							UTEST_EQUAL("Right channel", Event.MidiMessage.GetStdChannel(), PulseGenerator.Channel - 1);
							UTEST_EQUAL("Right note number", Event.MidiMessage.GetStdData1(), PulseGenerator.NoteNumber);
						}
						else
						{
							UTEST_TRUE("Unexpected event", false);
						}
					}

					UTEST_TRUE("Got note on", GotNoteOn);

					if (ShouldGetNoteOff)
					{
						UTEST_TRUE("Got note off", GotNoteOff);
					}
					else
					{
						UTEST_FALSE("Did not get note off", GotNoteOff);
					}

					NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByInterval(NextPulse, Interval);
				}

				// we can prepare the clock for the next block...
				Clock->PrepareBlock();
			}
			
			UTEST_TRUE("Got all the notes at the right time", NumNotesReceived >= NotesUntilWeAreSatisfiedThisWorks);
		}

		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMidiPulseGeneratorSeekTest,
	"Harmonix.Midi.Ops.PulseGenerator.Seek",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMidiPulseGeneratorSeekTest::RunTest(const FString&)
	{
		FPulseGenerator PulseGenerator;
		
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };

		constexpr float Tempo = 123;
		const FTimeSignature TimeSignature(4, 4);
		const auto Clock = MakeShared<HarmonixMetasound::FMidiClock>(OperatorSettings);
		Clock->AttachToSongMapEvaluator(MakeShared<FSongMaps>(Tempo, TimeSignature.Numerator, TimeSignature.Denominator));

		// Advance forward a few pulses, then seek back and ensure we keep getting notes
		{
			constexpr int32 PulsesToDo = 10;
			int32 NumPulsesReceived = 0;
			int32 NumPulseOffReceived = 0;

			Clock->SeekTo(0,0,0);
			Clock->SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);
			const FMusicTimeInterval Interval = PulseGenerator.GetInterval();
			FMusicTimestamp NextPulse{ 1, 1 };
			NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByOffset(NextPulse, Interval);

			FMusicTimestamp EndTimestamp{ NextPulse };
			for (int i = 0; i < PulsesToDo; ++i)
			{
				EndTimestamp = Clock->GetSongMapEvaluator().IncrementTimestampByInterval(EndTimestamp, Interval);
			}
			
			while (Clock->GetMusicTimestampAtBlockEnd() < EndTimestamp)
			{
				// Advance the clock, which will advance the play cursor in the pulse generator
				Clock->Advance(0, OperatorSettings.GetNumFramesPerBlock());

				// Process
				TArray<FPulseGenerator::FPulseInfo> PulsesThisBlock;
				TArray<FPulseGenerator::FPulseInfo> PulseOffThisBlock;
				PulseGenerator.Process(*Clock,
					[&PulsesThisBlock](const FPulseGenerator::FPulseInfo& Pulse)
					{
						PulsesThisBlock.Add(Pulse);
					},
					[&PulseOffThisBlock](const FPulseGenerator::FPulseInfo& Pulse)
					{
						PulseOffThisBlock.Add(Pulse);
					});
				NumPulsesReceived += PulsesThisBlock.Num();
				NumPulseOffReceived += PulseOffThisBlock.Num();
				
				// If this is a block where we should get a pulse, check that we got it
				if (Clock->GetLastProcessedMidiTick() >= Clock->GetSongMapEvaluator().MusicTimestampToTick(NextPulse))
				{
					UTEST_EQUAL("Got the right number of pulses", PulsesThisBlock.Num(), 1);

					NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByInterval(NextPulse, Interval);
				}

				// we can prepare the clock for the next block...
				Clock->PrepareBlock();
			}
			
			UTEST_TRUE("Before seek: Got all the pulses at the right time", NumPulsesReceived >= PulsesToDo);
			UTEST_TRUE("Before seek: Got all the \"pulse-off\" at the right time", NumPulseOffReceived >= PulsesToDo);

			// Seek and reset the next pulse
			Clock->SeekTo(0, 0, 0);
			NumPulsesReceived = 0;
			NextPulse = { 1, 1 };
			NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByOffset(NextPulse, Interval);

			while (Clock->GetMusicTimestampAtBlockEnd() < EndTimestamp)
			{
				// Advance the clock, which will advance the play cursor in the pulse generator
				Clock->Advance(0, OperatorSettings.GetNumFramesPerBlock());

				// Process
				TArray<FPulseGenerator::FPulseInfo> PulsesThisBlock;
				TArray<FPulseGenerator::FPulseInfo> PulseOffThisBlock;
				PulseGenerator.Process(*Clock,
					[&PulsesThisBlock](const FPulseGenerator::FPulseInfo& Pulse)
					{
						PulsesThisBlock.Add(Pulse);
					},
					[&PulseOffThisBlock](const FPulseGenerator::FPulseInfo& Pulse)
					{
						PulseOffThisBlock.Add(Pulse);
					});
				
				NumPulsesReceived += PulsesThisBlock.Num();
				NumPulseOffReceived += PulseOffThisBlock.Num();
				
				// If this is a block where we should get a pulse, check that we got it
				if (Clock->GetLastProcessedMidiTick() >= Clock->GetSongMapEvaluator().MusicTimestampToTick(NextPulse))
				{
					UTEST_EQUAL("Got the right number of pulses", PulsesThisBlock.Num(), 1);

					NextPulse = Clock->GetSongMapEvaluator().IncrementTimestampByInterval(NextPulse, Interval);
				}

				// we can prepare the clock for the next block...
				Clock->PrepareBlock();
			}
			
			UTEST_TRUE("After seek: Got all the notes at the right time", NumPulsesReceived >= PulsesToDo);
			UTEST_TRUE("After seek: Gott all the \"pulse off\" at the right time", NumPulseOffReceived >= PulsesToDo);
		}

		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorSongPositionGridTest,
		"Harmonix.Midi.Ops.PulseGenerator.SongPositionGrid",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorSongPositionGridTest::RunTest(const FString&)
	{
		// Bar 1 is 4/4, bar 2 is 3/4, and bar 3 on beat 7 is 4/4 again, so bar 4 starts on beat 11.
		FSongMaps Maps(120.0f, 4, 4);
		Maps.AddTimeSignatureAtBarIncludingCountIn(1, 3, 4);
		Maps.AddTimeSignatureAtBarIncludingCountIn(2, 4, 4);
		const float BeatTicks = static_cast<float>(Maps.GetTicksPerQuarterNote());
		const FMusicTimeInterval ThreeBeats(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 3, 0);
		const FMusicTimeInterval OffsetBeats(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::EighthNote, 1, 1);
		constexpr float Tolerance = 0.01f;

		auto AtOrAfter = [&Maps, BeatTicks](const FMusicTimeInterval& Interval, float Beat)
		{
			return Maps.MusicTimestampToTick(MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, Interval, FMath::RoundToInt32(Beat * BeatTicks)).GetValue()) / BeatTicks;
		};

		UTEST_EQUAL_TOLERANCE("Counts from the last time signature change, not the bar it lands in", AtOrAfter(ThreeBeats, 11.5f), 13.0f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Keeps a position on the grid", AtOrAfter(ThreeBeats, 10.0f), 10.0f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Keeps the offset", AtOrAfter(OffsetBeats, 8.6f), 9.5f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Keeps the grid through a mid-bar position", AtOrAfter(ThreeBeats, 8.5f), 10.0f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Starts the grid at a time signature change", AtOrAfter(ThreeBeats, 7.0f), 7.0f, Tolerance);

		// One beat before each bar line, so beat 6 before the bar at beat 7, not 4 beats on from beat 3 in the 4/4 bar.
		const FMusicTimeInterval BeatBeforeBar(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, -1);
		UTEST_EQUAL_TOLERANCE("A negative offset keeps the interval of the meter it is in", AtOrAfter(BeatBeforeBar, 5.0f), 6.0f, Tolerance);

		const FMusicTimeInterval NoInterval(EMidiClockSubdivisionQuantization::None, EMidiClockSubdivisionQuantization::Beat, 1, 0);
		UTEST_FALSE("No grid for an interval with no length", MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, NoInterval, 0).IsSet());

		// Long enough that a tolerance scaled by the interval would reach back over a whole tick.
		const FSongMaps FourFourMaps(120.0f, 4, 4);
		const FMusicTimeInterval FourBars(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 4, 0);
		UTEST_EQUAL_TOLERANCE("A long interval doesn't return a pulse before the tick",
			FourFourMaps.MusicTimestampToTick(MusicSubdivisionGrid::FirstGridPositionAtOrAfter(FourFourMaps, FourBars, 1).GetValue()) / BeatTicks, 16.0f, Tolerance);

		// The longest interval and offset the multipliers allow, in the longest bar the editor allows.
		const FSongMaps LongestBarMaps(120.0f, 99, 1);
		const FMusicTimeInterval LongestBars(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Bar, 255, -128);
		const float LongestBarTicks = static_cast<float>(LongestBarMaps.SubdivisionToMidiTicks(EMidiClockSubdivisionQuantization::Bar, 0));
		UTEST_EQUAL_TOLERANCE("The longest interval and offset don't overflow, landing 255 bars on from 128 bars before the song",
			LongestBarMaps.MusicTimestampToTick(MusicSubdivisionGrid::FirstGridPositionAtOrAfter(LongestBarMaps, LongestBars, 1).GetValue()) / LongestBarTicks, 127.0f, Tolerance);

		Maps.EmptyBarMap();
		UTEST_FALSE("No grid without a bar map", MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, ThreeBeats, 0).IsSet());
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorNegativeOffsetAcrossDenominatorsTest,
		"Harmonix.Midi.Ops.PulseGenerator.NegativeOffsetAcrossDenominators",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorNegativeOffsetAcrossDenominatorsTest::RunTest(const FString&)
	{
		// Bar 1 is 4/4, bar 2 on beat 4 is 6/8, three beats long, and bar 3 on beat 7 is 4/4 again. Beats are quarter notes.
		FSongMaps Maps(120.0f, 4, 4);
		Maps.AddTimeSignatureAtBarIncludingCountIn(1, 6, 8);
		Maps.AddTimeSignatureAtBarIncludingCountIn(2, 4, 4);
		const float BeatTicks = static_cast<float>(Maps.GetTicksPerQuarterNote());
		const FMusicTimeInterval BeatBeforeBar(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, -1);
		constexpr float Tolerance = 0.01f;

		auto AtOrAfter = [&Maps, &BeatBeforeBar, BeatTicks](float Beat)
		{
			return Maps.MusicTimestampToTick(MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, BeatBeforeBar, FMath::RoundToInt32(Beat * BeatTicks)).GetValue()) / BeatTicks;
		};

		UTEST_EQUAL_TOLERANCE("Shifts back by an eighth in 6/8, not a quarter from the 4/4 before it", AtOrAfter(5.0f), 6.5f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Shifts back by a quarter in 4/4, not an eighth from the 6/8 before it", AtOrAfter(8.0f), 10.0f, Tolerance);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorRepeatedMeterTest,
		"Harmonix.Midi.Ops.PulseGenerator.RepeatedMeter",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorRepeatedMeterTest::RunTest(const FString&)
	{
		// 4/4 restated at bar 2, which starts on beat 4, off the 3-beat grid that playing from bar 1 puts on beats 0, 3, 6 and 9.
		FSongMaps Maps(120.0f, 4, 4);
		Maps.AddTimeSignatureAtBarIncludingCountIn(1, 4, 4);
		const int32 BeatTicks = Maps.GetTicksPerQuarterNote();
		UTEST_EQUAL("The restated 4/4 is kept as a point", Maps.GetTimeSignaturePointIndexAtTick(BeatTicks * 4), 1);

		const FMusicTimeInterval ThreeBeats(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 3, 0);
		auto AtOrAfter = [&Maps, &ThreeBeats, BeatTicks](int32 Tick)
		{
			return Maps.MusicTimestampToTick(MusicSubdivisionGrid::FirstGridPositionAtOrAfter(Maps, ThreeBeats, Tick).GetValue()) / static_cast<float>(BeatTicks);
		};
		constexpr float Tolerance = 0.01f;

		UTEST_EQUAL_TOLERANCE("Keeps a position on the bar 1 grid", AtOrAfter(BeatTicks * 9), 9.0f, Tolerance);
		UTEST_EQUAL_TOLERANCE("Moves a mid-bar position to the bar 1 grid", AtOrAfter(BeatTicks * 17 / 2), 9.0f, Tolerance);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorMidBeatLoopTest,
		"Harmonix.Midi.Ops.PulseGenerator.MidBeatLoop",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorMidBeatLoopTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));

		// From halfway through beat 2 to the end of bar 1.
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		const int32 LoopStartTick = BeatTicks * 3 / 2;
		Clock.SetupPersistentLoop(LoopStartTick, BeatTicks * 5 / 2);
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseTicks;

		// Twelve seconds at 100 blocks a second, which loops the two and a half beat loop many times at 120 bpm.
		constexpr int32 NumBlocks = 1200;
		for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
		{
			Clock.PrepareBlock();
			Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
			PulseGenerator.Process(Clock,
				[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
				[](const FPulseGenerator::FPulseInfo&) {});
		}

		// Within a tick, as a pulse's tick is truncated from a musical time.
		auto IsNear = [](int32 Tick, int32 Target) { return FMath::Abs(Tick - Target) <= 1; };
		auto IsOffBeat = [BeatTicks, &IsNear](int32 Tick) { return !IsNear(Tick, FMath::RoundToInt32(static_cast<float>(Tick) / BeatTicks) * BeatTicks); };

		UTEST_TRUE("The grid pulses after the loop", PulseTicks.Num() > 4);
		UTEST_FALSE("Every pulse is on a beat, not on the mid-beat loop start", PulseTicks.ContainsByPredicate(IsOffBeat));
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorLoopEndsPulseTest,
		"Harmonix.Midi.Ops.PulseGenerator.LoopEndsPulse",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorLoopEndsPulseTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));

		// A half beat loop between beat lines, entered while the pulse from the beat before it is on.
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		Clock.SetupPersistentLoop(BeatTicks * 5 / 4, BeatTicks / 2);
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		int32 NumPulsesOn = 0;
		int32 NumPulsesOff = 0;

		constexpr int32 NumBlocks = 1200;
		for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
		{
			Clock.PrepareBlock();
			Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
			PulseGenerator.Process(Clock,
				[&NumPulsesOn](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOn; },
				[&NumPulsesOff](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOff; });
		}

		UTEST_TRUE("The grid pulses before the loop", NumPulsesOn > 0);
		UTEST_EQUAL("Every pulse on ends, though the loop never reaches the grid", NumPulsesOff, NumPulsesOn);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorSeekWithoutIntervalTest,
		"Harmonix.Midi.Ops.PulseGenerator.SeekWithoutInterval",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorSeekWithoutIntervalTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::None, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		TArray<int32> PulseTicks;
		bool bPlaying = true;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseTicks, &OperatorSettings, &bPlaying](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				if (bPlaying)
				{
					Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				}
				PulseGenerator.Process(Clock,
					[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
					[](const FPulseGenerator::FPulseInfo&) {});
				Clock.PrepareBlock();
			}
		};
		ProcessBlocks(10);

		// Pause and seek halfway into the first beat of bar 5 while there's no grid, then give it one before playing on.
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		const int32 SeekTick = BeatTicks * 33 / 2;
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Paused);
		Clock.SeekTo(0, SeekTick, SeekTick);
		bPlaying = false;
		ProcessBlocks(10);
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(10);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);
		bPlaying = true;

		// Half a second at 100 blocks a second, a beat at 120 bpm.
		ProcessBlocks(50);

		UTEST_TRUE("The grid pulses after playing on", PulseTicks.Num() > 0);
		UTEST_TRUE("The first pulse is the next beat after the seek, not every beat from the song start", FMath::Abs(PulseTicks[0] - BeatTicks * 17) <= 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorLostGridEndsPulseTest,
		"Harmonix.Midi.Ops.PulseGenerator.LostGridEndsPulse",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorLostGridEndsPulseTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		int32 NumPulsesOn = 0;
		int32 NumPulsesOff = 0;
		int32 LastPulseOffTick = INDEX_NONE;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &NumPulsesOn, &NumPulsesOff, &LastPulseOffTick, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&NumPulsesOn](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOn; },
					[&NumPulsesOff, &LastPulseOffTick](const FPulseGenerator::FPulseInfo& Pulse)
					{
						++NumPulsesOff;
						LastPulseOffTick = Pulse.Tick;
					});
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first pulse, which sounds until the next beat at half a second.
		ProcessBlocks(20);
		UTEST_TRUE("A pulse is sounding", NumPulsesOn > NumPulsesOff);

		// Seeking realigns to a grid that is gone without a bar map.
		const TSharedPtr<FSongMaps> MapsWithoutBars = MakeShared<FSongMaps>(120.0f, 4, 4);
		MapsWithoutBars->EmptyBarMap();
		Clock.AttachToSongMapEvaluator(MapsWithoutBars, false);
		const int32 SeekTick = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote() * 2;
		Clock.SeekTo(0, SeekTick, SeekTick);
		const int32 NumPulsesOnBeforeSeek = NumPulsesOn;
		ProcessBlocks(100);

		UTEST_EQUAL("The sounding pulse ends, though there's no grid to pulse on", NumPulsesOff, NumPulsesOn);
		UTEST_EQUAL("The sounding pulse ends where the clock seeks to", LastPulseOffTick, SeekTick);
		UTEST_EQUAL("No pulse starts without a grid", NumPulsesOn, NumPulsesOnBeforeSeek);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorNoBarMapTest,
		"Harmonix.Midi.Ops.PulseGenerator.NoBarMap",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorNoBarMapTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseTicks;
		int32 NumPulsesOff = 0;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseTicks, &NumPulsesOff, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
					[&NumPulsesOff](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOff; });
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first pulse.
		ProcessBlocks(20);
		UTEST_EQUAL("The first beat pulses", PulseTicks.Num(), 1);

		// The same meter without a bar map, which changes no time signature and so realigns nothing. A second takes the clock past two beats.
		const TSharedPtr<FSongMaps> MapsWithoutBars = MakeShared<FSongMaps>(120.0f, 4, 4);
		MapsWithoutBars->EmptyBarMap();
		Clock.AttachToSongMapEvaluator(MapsWithoutBars, false);
		ProcessBlocks(100);
		UTEST_EQUAL("No beat pulses without a bar map", PulseTicks.Num(), 1);
		UTEST_EQUAL("The sounding pulse ends", NumPulsesOff, 1);

		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4), false);
		ProcessBlocks(100);
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		UTEST_TRUE("The grid pulses again with a bar map", PulseTicks.Num() > 1);
		UTEST_TRUE("The first pulse back is the next beat, not the beats missed without a bar map", FMath::Abs(PulseTicks[1] - BeatTicks * 3) <= 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorNoIntervalAcrossLoopTest,
		"Harmonix.Midi.Ops.PulseGenerator.NoIntervalAcrossLoop",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorNoIntervalAcrossLoopTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		Clock.SetupPersistentLoop(0, BeatTicks * 2);
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseTicks;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseTicks, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
					[](const FPulseGenerator::FPulseInfo&) {});
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first pulse.
		ProcessBlocks(20);
		UTEST_EQUAL("The first beat pulses", PulseTicks.Num(), 1);

		// The two beat loop wraps after a second, while there's no grid to line up.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::None, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(100);

		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		Clock.SeekTo(0, 0, 0);
		ProcessBlocks(1);
		UTEST_EQUAL("The beat the clock seeks to pulses", PulseTicks.Num(), 2);
		UTEST_EQUAL("The pulse is on the beat sought to", PulseTicks.Last(), 0);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorNoIntervalForAWhileTest,
		"Harmonix.Midi.Ops.PulseGenerator.NoIntervalForAWhile",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorNoIntervalForAWhileTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseTicks;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseTicks, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
					[](const FPulseGenerator::FPulseInfo&) {});
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first pulse.
		ProcessBlocks(20);
		UTEST_EQUAL("The first beat pulses", PulseTicks.Num(), 1);

		// Three seconds, six beats, without a grid and without a seek or loop, ending at 3.2 seconds.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::None, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(300);
		UTEST_EQUAL("No beat pulses without an interval", PulseTicks.Num(), 1);

		// To 3.8 seconds, past the beat at 3.5.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(60);
		const int32 BeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote();
		UTEST_EQUAL("Only the next beat pulses, not the beats missed without an interval", PulseTicks.Num(), 2);
		UTEST_TRUE("The pulse is on the next beat", FMath::Abs(PulseTicks.Last() - BeatTicks * 7) <= 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorIntervalChangeTest,
		"Harmonix.Midi.Ops.PulseGenerator.IntervalChange",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorIntervalChangeTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseTicks;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseTicks, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&PulseTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseTicks.Add(Pulse.Tick); },
					[](const FPulseGenerator::FPulseInfo&) {});
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first beat, with the next pulse waiting on beat 2.
		ProcessBlocks(20);
		UTEST_EQUAL("The first beat pulses", PulseTicks.Num(), 1);

		// To 2.7 seconds, past bar 2 at 2 seconds.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(250);
		const int32 BarTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote() * 4;
		UTEST_EQUAL("Only bar 2 pulses", PulseTicks.Num(), 2);
		UTEST_TRUE("The pulse is on bar 2, on the song's bar grid rather than a bar on from beat 2", FMath::Abs(PulseTicks.Last() - BarTicks) <= 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorIntervalChangeKeepsPulseTest,
		"Harmonix.Midi.Ops.PulseGenerator.IntervalChangeKeepsPulse",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorIntervalChangeKeepsPulseTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		TArray<int32> PulseOnTicks;
		TArray<int32> PulseOffTicks;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &PulseOnTicks, &PulseOffTicks, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&PulseOnTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseOnTicks.Add(Pulse.Tick); },
					[&PulseOffTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseOffTicks.Add(Pulse.Tick); });
				Clock.PrepareBlock();
			}
		};

		// A fifth of a second at 100 blocks a second, into the first beat's pulse, which would sound until beat 2.
		ProcessBlocks(20);
		UTEST_EQUAL("The first beat pulses", PulseOnTicks.Num(), 1);
		UTEST_EQUAL("The first beat's pulse is sounding", PulseOffTicks.Num(), 0);

		// To 0.3 seconds, past the first eighth note on the new grid at a quarter of a second.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::EighthNote, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(10);
		const int32 EighthNoteTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote() / 2;
		UTEST_EQUAL("The sounding pulse ends", PulseOffTicks.Num(), 1);
		UTEST_EQUAL("The sounding pulse ends where the new grid's first pulse starts, not where the interval changed", PulseOffTicks[0], EighthNoteTicks);
		UTEST_EQUAL("The new grid pulses", PulseOnTicks.Num(), 2);
		UTEST_EQUAL("The new grid's first pulse is on the eighth note", PulseOnTicks[1], EighthNoteTicks);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorMapChangeEndsPulseTest,
		"Harmonix.Midi.Ops.PulseGenerator.MapChangeEndsPulse",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorMapChangeEndsPulseTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		PulseGenerator.SetDutyCycle(0.95f);
		int32 NumPulsesOn = 0;
		int32 NumPulsesOff = 0;
		bool bPulseStartedWhileSounding = false;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &NumPulsesOn, &NumPulsesOff, &bPulseStartedWhileSounding, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&NumPulsesOn, &NumPulsesOff, &bPulseStartedWhileSounding](const FPulseGenerator::FPulseInfo&)
					{
						bPulseStartedWhileSounding |= NumPulsesOn > NumPulsesOff;
						++NumPulsesOn;
					},
					[&NumPulsesOff](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOff; });
				Clock.PrepareBlock();
			}
		};

		// To beat 3.1, at 1.55 seconds, into the first bar's pulse, which would sound until beat 3.8.
		ProcessBlocks(155);
		UTEST_EQUAL("The first bar pulses", NumPulsesOn, 1);
		UTEST_EQUAL("The first bar's pulse is sounding", NumPulsesOff, 0);

		// Bar 1 becomes 3/4, so bar 2 moves back to beat 3. The clock stays in 4/4, so there's no meter change to line up on.
		const TSharedPtr<FSongMaps> ShorterFirstBar = MakeShared<FSongMaps>(120.0f, 3, 4);
		ShorterFirstBar->AddTimeSignatureAtBarIncludingCountIn(1, 4, 4);
		Clock.AttachToSongMapEvaluator(ShorterFirstBar, false);
		ProcessBlocks(100);

		UTEST_TRUE("Bar 2 pulses", NumPulsesOn > 1);
		UTEST_FALSE("No pulse starts while another is sounding", bPulseStartedWhileSounding);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorNoIntervalEndsPulseTest,
		"Harmonix.Midi.Ops.PulseGenerator.NoIntervalEndsPulse",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorNoIntervalEndsPulseTest::RunTest(const FString&)
	{
		Metasound::FOperatorSettings OperatorSettings{ 48000, 100 };
		HarmonixMetasound::FMidiClock Clock{ OperatorSettings };
		Clock.AttachToSongMapEvaluator(MakeShared<FSongMaps>(120.0f, 4, 4));
		Clock.SeekTo(0, 0, 0);
		Clock.SetTransportState(0, HarmonixMetasound::EMusicPlayerTransportState::Playing);

		FPulseGenerator PulseGenerator;
		PulseGenerator.SetDutyCycle(0.5f);
		int32 NumPulsesOn = 0;
		TArray<int32> PulseOffTicks;
		auto ProcessBlocks = [&Clock, &PulseGenerator, &NumPulsesOn, &PulseOffTicks, &OperatorSettings](const int32 NumBlocks)
		{
			for (int32 BlockIndex = 0; BlockIndex < NumBlocks; ++BlockIndex)
			{
				Clock.Advance(0, OperatorSettings.GetNumFramesPerBlock());
				PulseGenerator.Process(Clock,
					[&NumPulsesOn](const FPulseGenerator::FPulseInfo&) { ++NumPulsesOn; },
					[&PulseOffTicks](const FPulseGenerator::FPulseInfo& Pulse) { PulseOffTicks.Add(Pulse.Tick); });
				Clock.PrepareBlock();
			}
		};

		// A tenth of a second at 100 blocks a second, into the first beat's pulse, which sounds for half the beat.
		ProcessBlocks(10);
		UTEST_EQUAL("The first beat pulses", NumPulsesOn, 1);
		UTEST_EQUAL("The first beat's pulse is sounding", PulseOffTicks.Num(), 0);

		// To 0.4 seconds, past the pulse's end at a quarter of a second.
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::None, EMidiClockSubdivisionQuantization::Beat, 1, 0 });
		ProcessBlocks(30);
		const int32 HalfBeatTicks = Clock.GetSongMapEvaluator().GetTicksPerQuarterNote() / 2;
		UTEST_EQUAL("The sounding pulse ends without an interval", PulseOffTicks.Num(), 1);
		UTEST_EQUAL("The sounding pulse ends on time", PulseOffTicks[0], HalfBeatTicks);
		UTEST_EQUAL("No pulse starts without an interval", NumPulsesOn, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(
		FPulseGeneratorClampsMultipliersTest,
		"Harmonix.Midi.Ops.PulseGenerator.ClampsMultipliers",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FPulseGeneratorClampsMultipliersTest::RunTest(const FString&)
	{
		FPulseGenerator PulseGenerator;
		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, -2, -1 });
		UTEST_EQUAL("A negative interval multiplier is raised to 1", PulseGenerator.GetInterval().IntervalMultiplier, 1);
		UTEST_EQUAL("A negative offset multiplier in range is kept", PulseGenerator.GetInterval().OffsetMultiplier, -1);

		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1000, 1000 });
		UTEST_EQUAL("A large interval multiplier is lowered to 255", PulseGenerator.GetInterval().IntervalMultiplier, 255);
		UTEST_EQUAL("A large offset multiplier is lowered to 127", PulseGenerator.GetInterval().OffsetMultiplier, 127);

		PulseGenerator.SetInterval({ EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1, -1000 });
		UTEST_EQUAL("A large negative offset multiplier is raised to -128", PulseGenerator.GetInterval().OffsetMultiplier, -128);
		return true;
	}
}

#endif