// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "HarmonixMetasound/MusicClock/MusicClockTriggers.h"
#include "HarmonixMidi/MidiSongPos.h"
#include "HarmonixMidi/MusicTimeRange.h"
#include "HarmonixMidi/SongMaps.h"

namespace HarmonixMetasound::MusicClock::TriggersTests
{
	// Drives FMusicClockTriggers with positions in ticks, one update per call, as a clock does once a frame.
	class FTriggerTestClock
	{
	public:
		FTriggerTestClock()
			: Maps(120.0f, 4, 4)
		{
		}

		int32 GetBeatTicks() const
		{
			return Maps.GetTicksPerQuarterNote();
		}

		// A tick a fraction of the way into a zero-based beat, never on a beat line.
		int32 TickInBeat(int32 Beat, float Fraction = 0.5f) const
		{
			return Beat * GetBeatTicks() + FMath::RoundToInt32(Fraction * GetBeatTicks());
		}

		void MoveTo(int32 Tick, bool bSeeked = false, bool bLooped = false, EMusicClockState ClockState = EMusicClockState::Running)
		{
			// Half a tick in, as the trip through milliseconds can otherwise resolve a whole tick to the one before.
			FMidiSongPos SongPos;
			SongPos.SetByTick(static_cast<float>(Tick) + 0.5f, Maps);

			FMusicClockTriggerState State;
			State.Maps = &Maps;
			State.CurrentPos = SongPos;
			State.LoopRegion = LoopRegion;
			State.ClockState = ClockState;
			State.bSeeked = bSeeked;
			State.bLooped = bLooped;
			Triggers.Update(State);
		}

		void Stop()
		{
			FMusicClockTriggerState State;
			State.Maps = &Maps;
			Triggers.Update(State);
		}

		FOnMusicTriggerNative MakeCounter(int32& Count) const
		{
			return FOnMusicTriggerNative::CreateLambda([&Count](const FMidiSongPos&) { ++Count; });
		}

		FSongMaps Maps;
		FMusicClockTriggers Triggers;
		TOptional<Harmonix::FMusicTimeRange> LoopRegion;
	};

	FMusicTimeInterval MakeBeatInterval()
	{
		return FMusicTimeInterval(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 1, 0);
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSubdivisionRepeatingTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.Repeating", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSubdivisionRepeatingTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		UTEST_EQUAL("Starting mid-beat fires nothing", Count, 0);

		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("Crossing a beat fires", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("Crossing two beats in one frame fires once", Count, 2);

		Clock.MoveTo(Clock.TickInBeat(3, 0.75f));
		UTEST_EQUAL("Moving within a beat fires nothing", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSubdivisionOneShotTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.OneShot", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSubdivisionOneShotTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = false;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(2));
		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("A one-shot fires once", Count, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSubdivisionBatchTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.Batch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSubdivisionBatchTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 CountA = 0;
		int32 CountB = 0;
		const bool bRepeating = true;
		const FMusicSubdivisionTriggerHandle HandleA = Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(CountA));
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(CountB));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("The first trigger fires", CountA, 1);
		UTEST_EQUAL("The second trigger fires", CountB, 1);

		Clock.Triggers.RemoveSubdivisionTrigger(HandleA);
		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("A removed trigger stops", CountA, 1);
		UTEST_EQUAL("The rest of its batch keeps going", CountB, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersRemoveInCallbackTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.RemoveInCallback", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersRemoveInCallbackTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		FMusicSubdivisionTriggerHandle Handle;
		const bool bRepeating = true;
		Handle = Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, FOnMusicTriggerNative::CreateLambda([&Clock, &Count, &Handle](const FMidiSongPos&)
		{
			++Count;
			Clock.Triggers.RemoveSubdivisionTrigger(Handle);
		}));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("A trigger that removes itself fires once", Count, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersCapturedStateTest, "Harmonix.Metasound.MusicClock.Triggers.CapturedState", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersCapturedStateTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, FOnMusicTriggerNative::CreateLambda([&Clock](const FMidiSongPos&)
		{
			// As a delegate that stops the clock's music would.
			Clock.Maps.EmptyAllMaps();
		}));

		int32 BarCount = 0;
		int32 TimestampCount = 0;
		const FMusicTimeInterval BarInterval(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, 0);
		Clock.Triggers.AddSubdivisionTrigger(BarInterval, bRepeating, Clock.MakeCounter(BarCount));
		const bool bTriggerDuringSeek = false;
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(2, 1.0f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(TimestampCount));

		Clock.MoveTo(Clock.TickInBeat(3));
		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("A later batch still fires after a delegate empties the song maps", BarCount, 1);
		UTEST_EQUAL("A timestamp still fires after a delegate empties the song maps", TimestampCount, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersTimeSignatureChangeTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.TimeSignatureChange", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersTimeSignatureChangeTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		// Bar 2 is 3/4, so bar 3 starts 7 beats in rather than 8.
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(1, 3, 4);

		int32 Count = 0;
		const bool bRepeating = true;
		const FMusicTimeInterval BarInterval(EMidiClockSubdivisionQuantization::Bar, EMidiClockSubdivisionQuantization::Beat, 1, 0);
		Clock.Triggers.AddSubdivisionTrigger(BarInterval, bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("Bar 2 fires", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(6));
		UTEST_EQUAL("Nothing before bar 3", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(7));
		UTEST_EQUAL("Bar 3 fires on the 3/4 grid", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersTimestampTest, "Harmonix.Metasound.MusicClock.Triggers.Timestamp.Crossing", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersTimestampTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bTriggerDuringSeek = false;
		const bool bRepeating = false;
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 3.0f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("Nothing before the timestamp", Count, 0);

		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("Crossing the timestamp fires", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("Nothing after it", Count, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersLoopTest, "Harmonix.Metasound.MusicClock.Triggers.Loop", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersLoopTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		Clock.LoopRegion = Harmonix::FMusicTimeRange::FromBars(1, 1);

		int32 BeatCount = 0;
		int32 BeforeLoopEndCount = 0;
		int32 RepeatingCount = 0;
		const bool bRepeating = true;
		const bool bTriggerDuringSeek = false;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(BeatCount));
		// Late in beat 4, between where the clock is before the loop and the loop end.
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 4.9f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(BeforeLoopEndCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 2.0f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(RepeatingCount));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("Two more beats in one frame fire once", BeatCount, 2);
		UTEST_EQUAL("The beat 2 timestamp fires", RepeatingCount, 1);

		const bool bSeeked = false;
		const bool bLooped = true;
		Clock.MoveTo(Clock.TickInBeat(0, 0.25f), bSeeked, bLooped);
		UTEST_EQUAL("The loop start's beat fires", BeatCount, 3);
		UTEST_EQUAL("A timestamp before the loop end fires", BeforeLoopEndCount, 1);

		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("A repeating timestamp fires again on the next pass", RepeatingCount, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersLoopWithoutRegionTest, "Harmonix.Metasound.MusicClock.Triggers.LoopWithoutRegion", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersLoopWithoutRegionTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 BeatCount = 0;
		int32 TimestampCount = 0;
		const bool bRepeating = true;
		const bool bTriggerDuringSeek = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(BeatCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 4.9f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(TimestampCount));

		Clock.MoveTo(Clock.TickInBeat(3));

		// The legacy clocks report every loop as a seek.
		const bool bSeeked = true;
		Clock.MoveTo(Clock.TickInBeat(0, 0.25f), bSeeked);
		UTEST_EQUAL("A seek back fires no beat", BeatCount, 0);
		UTEST_EQUAL("A seek back fires no timestamp", TimestampCount, 0);

		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("The grid lines up with the bar after the seek", BeatCount, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSeekTest, "Harmonix.Metasound.MusicClock.Triggers.Timestamp.Seek", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSeekTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 DuringSeekCount = 0;
		int32 NotDuringSeekCount = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 3.0f), EMidiClockSubdivisionQuantization::None, true, bRepeating, Clock.MakeCounter(DuringSeekCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 3.0f), EMidiClockSubdivisionQuantization::None, false, bRepeating, Clock.MakeCounter(NotDuringSeekCount));

		const bool bSeeked = true;
		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(6), bSeeked);
		UTEST_EQUAL("A forward seek over the timestamp fires it with Trigger During Seek", DuringSeekCount, 1);
		UTEST_EQUAL("A forward seek over the timestamp does not fire it without", NotDuringSeekCount, 0);

		Clock.MoveTo(Clock.TickInBeat(0), bSeeked);
		UTEST_EQUAL("A backward seek over the timestamp never fires it", DuringSeekCount, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersStartTest, "Harmonix.Metasound.MusicClock.Triggers.Timestamp.Start", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersStartTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 DuringSeekCount = 0;
		int32 NotDuringSeekCount = 0;
		const bool bRepeating = false;
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 1.0f), EMidiClockSubdivisionQuantization::None, true, bRepeating, Clock.MakeCounter(DuringSeekCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 1.0f), EMidiClockSubdivisionQuantization::None, false, bRepeating, Clock.MakeCounter(NotDuringSeekCount));

		// The first position is already past the timestamp.
		Clock.MoveTo(Clock.TickInBeat(0, 0.1f));
		UTEST_EQUAL("Starting past the timestamp fires it with Trigger During Seek", DuringSeekCount, 1);
		UTEST_EQUAL("Starting past the timestamp does not fire it without", NotDuringSeekCount, 0);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersHeldPositionTest, "Harmonix.Metasound.MusicClock.Triggers.HeldPosition", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersHeldPositionTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("A paused clock fires nothing more", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(0, 0.75f));
		Clock.MoveTo(Clock.TickInBeat(1, 0.75f));
		UTEST_EQUAL("Moving back without a seek, then forward again, does not fire the same beat twice", Count, 1);

		Clock.Stop();
		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("Starting again mid-beat fires nothing", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("The grid keeps going after a restart", Count, 2);
		return true;
	}

	// Four beats, which lands on a different beat of the bar in 3/4 than in 4/4.
	FMusicTimeInterval MakeFourBeatInterval()
	{
		return FMusicTimeInterval(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 4, 0);
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersTimeSignatureChangeOnFirstTickTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.TimeSignatureChangeOnFirstTick", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersTimeSignatureChangeOnFirstTickTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		// Bar 2 is 3/4, so four beats on from its downbeat is beat 2 of bar 3, 8 beats in.
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(1, 3, 4);

		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeFourBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		// The frame ends on the tick before the change, so the next one starts on it.
		Clock.MoveTo(4 * Clock.GetBeatTicks() - 1);
		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("Bar 2 fires", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(7));
		UTEST_EQUAL("Nothing four 4/4 beats on", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(8));
		UTEST_EQUAL("The grid steps in 3/4 from a change on the first tick of a frame", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersLoopTimeSignatureTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.LoopTimeSignature", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersLoopTimeSignatureTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		// Bar 1 is 4/4 and bar 2 is 3/4, and the loop holds both.
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(1, 3, 4);
		Clock.LoopRegion = Harmonix::FMusicTimeRange::FromBars(1, 2);

		// Three beats on from the loop start is beat 4 of bar 1 in 4/4, but the downbeat of bar 2 in 3/4.
		int32 Count = 0;
		const bool bRepeating = true;
		const FMusicTimeInterval ThreeBeatInterval(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 3, 0);
		Clock.Triggers.AddSubdivisionTrigger(ThreeBeatInterval, bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(4));
		Clock.MoveTo(Clock.TickInBeat(6));
		UTEST_EQUAL("Beat 4 and bar 2 fire in one frame", Count, 1);

		const bool bSeeked = false;
		const bool bLooped = true;
		Clock.MoveTo(Clock.TickInBeat(0), bSeeked, bLooped);
		UTEST_EQUAL("The loop start fires", Count, 2);

		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("After the loop the grid steps in the loop start's 4/4", Count, 3);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersReplacedTimeSignatureTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.ReplacedTimeSignature", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersReplacedTimeSignatureTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeFourBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("Bar 2 fires", Count, 1);

		// As URuntimeMusicSource::SetTimeSignature replaces the meter.
		Clock.Maps.EmptyBarMap();
		Clock.Maps.EmptyBeatMap();
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(0, 3, 4);

		Clock.MoveTo(Clock.TickInBeat(5));
		Clock.MoveTo(Clock.TickInBeat(6));
		UTEST_EQUAL("A replaced meter doesn't fire on beat 6, where the old meter's bar 3 now falls", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(8));
		UTEST_EQUAL("A replaced meter moves the grid onto the new song's beats, which reach beat 8", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersResetPositionTest, "Harmonix.Metasound.MusicClock.Triggers.ResetPosition", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersResetPositionTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(8));

		// As a clock bound to another source, which is further back with no seek reported.
		Clock.Triggers.ResetPosition();
		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("The new source's first position counts as a start", Count, 0);

		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("The grid follows the new source", Count, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersPruneWhileStoppedTest, "Harmonix.Metasound.MusicClock.Triggers.PruneWhileStopped", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersPruneWhileStoppedTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		TSharedRef<int32> Captured = MakeShared<int32>(0);
		const bool bTriggerDuringSeek = false;
		const bool bRepeating = true;
		const FMusicTimestampTriggerHandle Handle = Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(2, 1.0f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating,
			FOnMusicTriggerNative::CreateLambda([Captured](const FMidiSongPos&) { ++*Captured; }));

		Clock.Triggers.RemoveTimestampTrigger(Handle);
		Clock.Stop();
		UTEST_TRUE("A removed trigger's delegate is released while the clock has no position", Captured.IsUnique());
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersRestartTest, "Harmonix.Metasound.MusicClock.Triggers.Restart", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersRestartTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 BeatCount = 0;
		int32 TimestampCount = 0;
		const bool bTriggerDuringSeek = false;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(BeatCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 2.0f), EMidiClockSubdivisionQuantization::None, bTriggerDuringSeek, bRepeating, Clock.MakeCounter(TimestampCount));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("The first run fires the beats it passes", BeatCount, 2);
		UTEST_EQUAL("And the timestamp", TimestampCount, 1);

		Clock.Stop();
		UTEST_EQUAL("Stopping fires nothing", BeatCount + TimestampCount, 3);

		// Further back with no seek reported, as a source that stopped and started again.
		Clock.MoveTo(0);
		UTEST_EQUAL("A restart on a beat fires it, as a start does", BeatCount, 3);

		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("The grid follows the restart", BeatCount, 4);
		UTEST_EQUAL("The timestamp fires again on the second pass", TimestampCount, 2);
		return true;
	}

	// Matches the MIDI clock, which seeks while paused but only reaches ticks once it advances again.
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSeekWhilePausedTest, "Harmonix.Metasound.MusicClock.Triggers.SeekWhilePaused", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSeekWhilePausedTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 BeatCount = 0;
		int32 LandingCount = 0;
		int32 CrossedCount = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(BeatCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(2, 1.0f), EMidiClockSubdivisionQuantization::None, false, bRepeating, Clock.MakeCounter(LandingCount));
		Clock.Triggers.AddTimestampTrigger(FMusicTimestamp(1, 3.0f), EMidiClockSubdivisionQuantization::None, true, bRepeating, Clock.MakeCounter(CrossedCount));

		const bool bSeeked = true;
		const bool bLooped = false;
		const int32 BarTwoTick = 4 * Clock.GetBeatTicks();
		Clock.MoveTo(Clock.TickInBeat(0));

		Clock.MoveTo(Clock.TickInBeat(3), bSeeked, bLooped, EMusicClockState::Paused);
		UTEST_EQUAL("A paused seek over a timestamp fires it with Trigger During Seek", CrossedCount, 1);

		// Paused, the clock never reached the first seek's landing, so the next seek also starts from mid beat 0.
		Clock.MoveTo(BarTwoTick, bSeeked, bLooped, EMusicClockState::Paused);
		UTEST_EQUAL("A further paused seek starts from the last tick reached", CrossedCount, 2);
		UTEST_EQUAL("A paused seek onto a beat doesn't fire it", BeatCount, 0);
		UTEST_EQUAL("A paused seek onto a timestamp doesn't fire it", LandingCount, 0);

		Clock.MoveTo(BarTwoTick, !bSeeked, bLooped, EMusicClockState::Paused);
		UTEST_EQUAL("Staying paused fires nothing", BeatCount + LandingCount, 0);

		Clock.MoveTo(BarTwoTick);
		UTEST_EQUAL("Continuing fires the beat the seek landed on", BeatCount, 1);
		UTEST_EQUAL("Continuing fires the timestamp the seek landed on", LandingCount, 1);

		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("Advancing on doesn't fire the landing beat again", BeatCount, 1);
		UTEST_EQUAL("Advancing on doesn't fire the crossed timestamp again", CrossedCount, 2);
		return true;
	}

	// Matches the node, which realigns its grid where the MIDI clock reports a change of meter, as it does for song maps
	// replaced while paused.
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersTimeSignatureChangeAfterPausedSeekTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.TimeSignatureChangeAfterPausedSeek", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersTimeSignatureChangeAfterPausedSeekTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		const bool bSeeked = true;
		const bool bLooped = false;
		const int32 LandingTick = Clock.TickInBeat(8, 0.25f);
		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(LandingTick, bSeeked, bLooped, EMusicClockState::Paused);

		// As URuntimeMusicSource::SetTimeSignature replaces the meter.
		Clock.Maps.EmptyBarMap();
		Clock.Maps.EmptyBeatMap();
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(0, 3, 4);

		Clock.MoveTo(LandingTick);
		UTEST_EQUAL("Continuing in a new meter doesn't fire on the landing tick, between beats", Count, 0);

		Clock.MoveTo(Clock.TickInBeat(9, 0.1f));
		UTEST_EQUAL("The grid fires on beat 9 of the new song", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(9, 0.5f));
		UTEST_EQUAL("Not again until beat 10", Count, 1);
		return true;
	}

	// As the beat events do, the grid fires on the song's beats after a loop that starts mid-beat.
	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersMidBeatLoopTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.MidBeatLoop", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersMidBeatLoopTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		// From halfway through beat 2 to the end of bar 1.
		Clock.LoopRegion = Harmonix::FMusicTimeRange(FMusicTimestamp(1, 2.5f), FMusicTimestamp(2, 1.0f));

		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(1, 0.75f));
		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("Fires before the loop", Count, 1);

		const bool bSeeked = false;
		const bool bLooped = true;
		Clock.MoveTo(Clock.TickInBeat(1, 0.75f), bSeeked, bLooped);
		UTEST_EQUAL("Doesn't fire on the mid-beat loop start", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(2, 0.25f));
		UTEST_EQUAL("Fires on the beat", Count, 2);

		Clock.MoveTo(Clock.TickInBeat(2, 0.75f));
		UTEST_EQUAL("Doesn't fire halfway through the beat", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersSeekAcrossMetersTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.SeekAcrossMeters", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersSeekAcrossMetersTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		// Bar 1 is 4/4, bar 2 is 3/4, and bar 3 on beat 7 is 4/4 again, so bar 4 starts on beat 11. A three beat grid
		// played through restarts at bar 3 and falls on beats 7, 10, 13 and 16.
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(1, 3, 4);
		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(2, 4, 4);

		int32 Count = 0;
		const bool bRepeating = true;
		const FMusicTimeInterval ThreeBeatInterval(EMidiClockSubdivisionQuantization::Beat, EMidiClockSubdivisionQuantization::Beat, 3, 0);
		Clock.Triggers.AddSubdivisionTrigger(ThreeBeatInterval, bRepeating, Clock.MakeCounter(Count));

		const bool bSeeked = true;
		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(11), bSeeked);
		UTEST_EQUAL("Doesn't fire on a seek that lands off the grid, though it lands on bar 4", Count, 0);

		Clock.MoveTo(Clock.TickInBeat(13));
		UTEST_EQUAL("Fires on beat 13, three beats on from bar 3", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(15));
		UTEST_EQUAL("Doesn't fire again until beat 16", Count, 1);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersNoBarMapTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.NoBarMap", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersNoBarMapTest::RunTest(const FString&)
	{
		FTriggerTestClock Clock;
		int32 Count = 0;
		const bool bRepeating = true;
		Clock.Triggers.AddSubdivisionTrigger(MakeBeatInterval(), bRepeating, Clock.MakeCounter(Count));

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(1));
		UTEST_EQUAL("Beat 1 fires", Count, 1);

		Clock.Maps.EmptyBarMap();
		Clock.MoveTo(Clock.TickInBeat(2));
		Clock.MoveTo(Clock.TickInBeat(3));
		UTEST_EQUAL("No beat fires without a bar map", Count, 1);

		Clock.Maps.AddTimeSignatureAtBarIncludingCountIn(0, 4, 4);
		Clock.MoveTo(Clock.TickInBeat(3, 0.75f));
		UTEST_EQUAL("Getting the bar map back fires nothing for the beats missed without it", Count, 1);

		Clock.MoveTo(Clock.TickInBeat(4));
		UTEST_EQUAL("The grid fires again on the next beat", Count, 2);
		return true;
	}

	IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMusicClockTriggersRejectsInvalidIntervalTest, "Harmonix.Metasound.MusicClock.Triggers.Subdivision.RejectsInvalidInterval", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	bool FMusicClockTriggersRejectsInvalidIntervalTest::RunTest(const FString&)
	{
		using EUnit = EMidiClockSubdivisionQuantization;
		AddExpectedMessage(TEXT("Subdivision trigger not added"), ELogVerbosity::Error, EAutomationExpectedMessageFlags::Contains, 5);
		FTriggerTestClock Clock;
		int32 Count = 0;
		int32 LongestCount = 0;
		const bool bRepeating = true;
		UTEST_FALSE("An interval of None is rejected", Clock.Triggers.AddSubdivisionTrigger({ EUnit::None, EUnit::Beat, 1, 0 }, bRepeating, Clock.MakeCounter(Count)).IsValid());
		UTEST_FALSE("An interval multiplier below 1 is rejected", Clock.Triggers.AddSubdivisionTrigger({ EUnit::Beat, EUnit::Beat, 0, 0 }, bRepeating, Clock.MakeCounter(Count)).IsValid());
		UTEST_FALSE("An interval multiplier above 255 is rejected", Clock.Triggers.AddSubdivisionTrigger({ EUnit::Beat, EUnit::Beat, 256, 0 }, bRepeating, Clock.MakeCounter(Count)).IsValid());
		UTEST_FALSE("An offset multiplier above 127 is rejected", Clock.Triggers.AddSubdivisionTrigger({ EUnit::Beat, EUnit::Beat, 1, 128 }, bRepeating, Clock.MakeCounter(Count)).IsValid());
		UTEST_FALSE("An offset multiplier below -128 is rejected", Clock.Triggers.AddSubdivisionTrigger({ EUnit::Beat, EUnit::Beat, 1, -129 }, bRepeating, Clock.MakeCounter(Count)).IsValid());
		UTEST_TRUE("The ends of both ranges are accepted", Clock.Triggers.AddSubdivisionTrigger({ EUnit::Beat, EUnit::Beat, 255, -128 }, bRepeating, Clock.MakeCounter(LongestCount)).IsValid());

		Clock.MoveTo(Clock.TickInBeat(0));
		Clock.MoveTo(Clock.TickInBeat(2));
		UTEST_EQUAL("A rejected trigger never fires", Count, 0);
		return true;
	}
}

#endif // WITH_DEV_AUTOMATION_TESTS
