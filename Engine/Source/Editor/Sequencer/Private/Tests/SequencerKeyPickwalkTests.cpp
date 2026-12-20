// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Channels/MovieSceneFloatChannel.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Curves/KeyHandle.h"
#include "Editor.h"
#include "Framework/Commands/UICommandList.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "KeyPickwalk/KeyPickwalk.h"
#include "LevelSequence.h"
#include "Math/Range.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameRate.h"
#include "Misc/FrameTime.h"
#include "Misc/Optional.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "MovieSceneFwd.h"
#include "MVVM/Selection/Selection.h"
#include "MVVM/ViewModelPtr.h"
#include "MVVM/ViewModels/ChannelModel.h"
#include "MVVM/ViewModels/SequencerEditorViewModel.h"
#include "Sections/MovieSceneFloatSection.h"
#include "Sequencer.h"
#include "SequencerCommands.h"
#include "SequencerSelectedKey.h"
#include "SimpleView/SimpleViewTimeline.h"
#include "Templates/SharedPointer.h"
#include "ToolableTimeline/ToolableTimelineKeySelection.h"
#include "Templates/Tuple.h"
#include "Tracks/MovieSceneFloatTrack.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#include <initializer_list>

namespace UE::Sequencer::Tests
{

/** A key on a fake curve: the curve's index and the key's frame */
using FFakeKey = TPair<int32, int32>;

/** A pickwalk source over integer frames on numbered curves, with a selection tests can set by hand */
class FFakeKeyPickwalkSource final : public IKeyPickwalkSource
{
public:
	/** Whether the source can be walked, as a closed Curve Editor can't */
	bool bAvailable = true;

	/** Each curve's key frames, by curve index */
	TMap<int32, TArray<int32>> Curves;

	/** The curves the source shows */
	TArray<int32> Shown;

	/** The selected keys */
	TSet<FFakeKey> Selection;

	/** Curves whose keys can't be selected, as a locked section's can't */
	TSet<int32> ReadOnly;

	/** Frames whose keys key navigation skips, as it does a space switch's companion keys */
	TSet<int32> ExemptFrames;

	virtual bool IsAvailable() const override
	{
		return bAvailable;
	}

	virtual void GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const override
	{
		for (const FFakeKey& Key : Selection)
		{
			(ExemptFrames.Contains(Key.Value) ? OutExemptTimes : OutTimes).Add(FFrameNumber(Key.Value));
		}
	}

	virtual void TrackSelectedCurves() override
	{
		Tracked.Reset();
		for (const FFakeKey& Key : Selection)
		{
			Tracked.AddUnique(Key.Key);
		}
		Recorded = Selection;
	}

	virtual void TrackShownCurves() override
	{
		Tracked = Shown;
	}

	virtual void GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const override
	{
		for (const int32 Curve : Tracked)
		{
			if (const TArray<int32>* Frames = Curves.Find(Curve))
			{
				for (const int32 Frame : *Frames)
				{
					OutTimes.Add(FFrameNumber(Frame));
				}
			}
		}
	}

	virtual bool IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const override
	{
		return ExemptFrames.Contains(InTime.Value);
	}

	virtual void SelectTrackedKeysAt(FFrameNumber InTime) override
	{
		Selection.Reset();
		for (const int32 Curve : Tracked)
		{
			const TArray<int32>* Frames = Curves.Find(Curve);
			if (Frames && Frames->Contains(InTime.Value) && !ReadOnly.Contains(Curve))
			{
				Selection.Add(FFakeKey(Curve, InTime.Value));
			}
		}
		Recorded = Selection;
	}

	virtual bool IsSelectionUnchanged() const override
	{
		return Selection.Num() == Recorded.Num() && Selection.Includes(Recorded);
	}

	/** Moves a key on InCurve from InFrom to InTo as a drag does, keeping its selected and recorded state */
	void MoveKey(const int32 InCurve, const int32 InFrom, const int32 InTo)
	{
		if (TArray<int32>* Frames = Curves.Find(InCurve))
		{
			Frames->Remove(InFrom);
			Frames->Add(InTo);
		}
		for (TSet<FFakeKey>* Keys : { &Selection, &Recorded })
		{
			if (Keys->Remove(FFakeKey(InCurve, InFrom)) > 0)
			{
				Keys->Add(FFakeKey(InCurve, InTo));
			}
		}
	}

private:
	TArray<int32> Tracked;
	TSet<FFakeKey> Recorded;
};

/** The frame of a pickwalk result, or INDEX_NONE when the press did nothing */
static int32 FrameOf(const TOptional<FFrameNumber>& InTime)
{
	return InTime.IsSet() ? InTime->Value : INDEX_NONE;
}

/** The playhead sitting exactly on InFrame */
static FFrameTime PlayheadAt(const int32 InFrame)
{
	return FFrameTime(FFrameNumber(InFrame));
}

/** Whether InSource's selection is exactly InKeys */
static bool IsSelection(const FFakeKeyPickwalkSource& InSource, std::initializer_list<FFakeKey> InKeys)
{
	const TSet<FFakeKey> Expected(InKeys);
	return InSource.Selection.Num() == Expected.Num() && InSource.Selection.Includes(Expected);
}

/** FindPickwalkTime over a list of plain frames */
static int32 FindFrame(std::initializer_list<int32> InFrames, const int32 InFrom, const EKeyPickwalkDirection InDirection, const TOptional<TRange<FFrameNumber>>& InLoopRange = {})
{
	TArray<FFrameNumber> Times;
	for (const int32 Frame : InFrames)
	{
		Times.Add(FFrameNumber(Frame));
	}
	return FrameOf(FindPickwalkTime(Times, FFrameNumber(InFrom), InDirection, InLoopRange));
}

/** An inclusive loop range over plain frames */
static TRange<FFrameNumber> LoopOver(const int32 InFirst, const int32 InLast)
{
	return TRange<FFrameNumber>::Inclusive(FFrameNumber(InFirst), FFrameNumber(InLast));
}

/**
 * A Sequencer with no editor host, and so no Curve Editor, on a transient level sequence displayed at 30 fps with two
 * float tracks: A keyed at 0, 1 and 2 seconds and B keyed at 0, 1.5 and 2 seconds. Closed again on destruction.
 */
struct FKeyPickwalkTestSequencer
{
	/** InEvaluationType is set before the Sequencer is created, since the Sequencer only picks it up when it updates */
	explicit FKeyPickwalkTestSequencer(const EMovieSceneEvaluationType InEvaluationType = EMovieSceneEvaluationType::WithSubFrames)
	{
		Sequence.Reset(NewObject<ULevelSequence>(GetTransientPackage(), NAME_None, RF_Transient | RF_Transactional));
		Sequence->Initialize();

		UMovieScene* const MovieScene = Sequence->GetMovieScene();
		// A fixed tick resolution, independent of LevelSequence.DefaultTickResolution
		MovieScene->SetTickResolutionDirectly(FFrameRate(24000, 1));
		TickResolution = MovieScene->GetTickResolution();
		MovieScene->SetDisplayRate(FFrameRate(30, 1));
		MovieScene->SetEvaluationType(InEvaluationType);
		MovieScene->SetPlaybackRange(TRange<FFrameNumber>(FFrameNumber(0), Ticks(3.0)));

		// A project's track class filter must not make track creation fail underneath the tests
		const UMovieScene::FIsTrackClassAllowedEvent PreviousTrackClassFilter = UMovieScene::IsTrackClassAllowedEvent;
		UMovieScene::IsTrackClassAllowedEvent.BindLambda([](UClass*)
		{
			return true;
		});
		AddFloatTrack(*MovieScene, { 0.0, 1.0, 2.0 }, TrackA, SectionA);
		AddFloatTrack(*MovieScene, { 0.0, 1.5, 2.0 }, TrackB, SectionB);
		UMovieScene::IsTrackClassAllowedEvent = PreviousTrackClassFilter;

		FSequencerInitParams InitParams;
		InitParams.RootSequence = Sequence.Get();
		InitParams.PlaybackContext = GEditor->GetEditorWorldContext().World();
		InitParams.ViewParams.UniqueName = TEXT("SequencerKeyPickwalkTest");
		Sequencer = StaticCastSharedRef<FSequencer>(FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer")).CreateSequencer(InitParams));
		Sequencer->RefreshTree();
	}

	~FKeyPickwalkTestSequencer()
	{
		// The simplified view is a saved setting shared by every Sequencer of this name, so it is left off for the next test
		Sequencer->EnableSimpleView(false);
		Sequencer->Close();
	}

	/** Whether the fixture can be created: a Sequencer binds FSequencerCommands on creation, which are only registered when the editor can render */
	static bool CanCreate(FAutomationTestBase& InTest)
	{
		if (FSequencerCommands::IsRegistered())
		{
			return true;
		}
		InTest.AddWarning(TEXT("Requires Sequencer commands, which are not registered without rendering"));
		return false;
	}

	/** InSeconds in ticks of the sequence */
	FFrameNumber Ticks(const double InSeconds) const
	{
		return TickResolution.AsFrameNumber(InSeconds);
	}

	/** InSeconds as a plain tick count, to compare against GetPlayhead */
	int32 TickValue(const double InSeconds) const
	{
		return Ticks(InSeconds).Value;
	}

	/** The handle of the key at InIndex on InSection */
	FKeyHandle KeyOf(const TStrongObjectPtr<UMovieSceneFloatSection>& InSection, const int32 InIndex) const
	{
		return InSection->GetChannel().GetData().GetHandle(InIndex);
	}

	/** Adds the key at InIndex on InSection to the Sequencer's key selection, as a click in its track area does. False when its channel row is missing. */
	bool SelectKey(const TStrongObjectPtr<UMovieSceneFloatSection>& InSection, const int32 InIndex) const
	{
		const TViewModelPtr<FChannelModel> Channel = FindChannel(InSection.Get());
		if (!Channel.IsValid())
		{
			return false;
		}

		Sequencer->GetViewModel()->GetSelection()->KeySelection.Select(Channel, KeyOf(InSection, InIndex));
		return true;
	}

	/** Adds the key at InIndex on InSection to the simplified view's key selection, as a click in its timeline does. False when its channel row or the simplified view is missing. */
	bool SelectSimpleViewKey(const TStrongObjectPtr<UMovieSceneFloatSection>& InSection, const int32 InIndex) const
	{
		const TViewModelPtr<FChannelModel> Channel = FindChannel(InSection.Get());
		const TSharedPtr<SimpleView::FSimpleViewTimeline> SimpleViewTimeline = Sequencer->GetSimpleViewTimeline();
		if (!Channel.IsValid() || !SimpleViewTimeline.IsValid())
		{
			return false;
		}

		SimpleViewTimeline->GetKeySelection().AddSelectedKeys({ FSequencerSelectedKey(*InSection, Channel, KeyOf(InSection, InIndex)) });
		return true;
	}

	/** Whether the simplified view's key selection is exactly InKeys */
	bool IsSimpleViewSelection(std::initializer_list<FKeyHandle> InKeys) const
	{
		const TSharedPtr<SimpleView::FSimpleViewTimeline> SimpleViewTimeline = Sequencer->GetSimpleViewTimeline();
		if (!SimpleViewTimeline.IsValid())
		{
			return false;
		}

		TSet<FKeyHandle> Selected;
		for (const FSequencerSelectedKey& Key : SimpleViewTimeline->GetKeySelection().GetSelectedKeys())
		{
			Selected.Add(Key.KeyHandle);
		}
		const TSet<FKeyHandle> Expected(InKeys);
		return Selected.Num() == Expected.Num() && Selected.Includes(Expected);
	}

	/** The Sequencer's key selection */
	const TSet<FKeyHandle>& GetSelectedKeys() const
	{
		return Sequencer->GetViewModel()->GetSelection()->KeySelection.GetSelected();
	}

	/** Whether the Sequencer's key selection is exactly InKeys */
	bool IsSelection(std::initializer_list<FKeyHandle> InKeys) const
	{
		const TSet<FKeyHandle> Expected(InKeys);
		return GetSelectedKeys().Num() == Expected.Num() && GetSelectedKeys().Includes(Expected);
	}

	/** The playhead in ticks, rounded to the nearest one */
	int32 GetPlayhead() const
	{
		return Sequencer->GetLocalTime().Time.RoundToFrame().Value;
	}

	TStrongObjectPtr<ULevelSequence> Sequence;
	TStrongObjectPtr<UMovieSceneFloatTrack> TrackA;
	TStrongObjectPtr<UMovieSceneFloatTrack> TrackB;
	TStrongObjectPtr<UMovieSceneFloatSection> SectionA;
	TStrongObjectPtr<UMovieSceneFloatSection> SectionB;
	TSharedPtr<FSequencer> Sequencer;
	FFrameRate TickResolution;

private:
	/** Adds a float track whose one section is keyed at InSeconds */
	void AddFloatTrack(UMovieScene& InMovieScene, std::initializer_list<double> InSeconds, TStrongObjectPtr<UMovieSceneFloatTrack>& OutTrack, TStrongObjectPtr<UMovieSceneFloatSection>& OutSection) const
	{
		OutTrack.Reset(InMovieScene.AddTrack<UMovieSceneFloatTrack>());
		OutSection.Reset(CastChecked<UMovieSceneFloatSection>(OutTrack->CreateNewSection()));
		OutSection->SetRange(TRange<FFrameNumber>::All());
		OutTrack->AddSection(*OutSection);

		for (const double Seconds : InSeconds)
		{
			OutSection->GetChannel().AddCubicKey(Ticks(Seconds), 0.f);
		}
	}

	/** The Sequencer's channel row for InSection, or null while its tree has none */
	TViewModelPtr<FChannelModel> FindChannel(const UMovieSceneSection* const InSection) const
	{
		for (const TViewModelPtr<FChannelModel>& Channel : Sequencer->GetViewModel()->GetRootModel()->GetDescendantsOfType<FChannelModel>())
		{
			if (Channel->GetSection() == InSection)
			{
				return Channel;
			}
		}
		return nullptr;
	}
};

} // namespace UE::Sequencer::Tests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkFindTimeTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.FindPickwalkTime"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkFindTimeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	TestEqual(TEXT("Next takes the nearest later time from unsorted, repeating times"), FindFrame({ 0, 10, 20, 30, 10, 25 }, 10, EKeyPickwalkDirection::Next), 20);
	TestEqual(TEXT("Previous takes the nearest earlier time"), FindFrame({ 0, 10, 20, 30, 10, 25 }, 10, EKeyPickwalkDirection::Previous), 0);
	TestEqual(TEXT("Without a range, Next past the last time finds nothing"), FindFrame({ 0, 10, 20, 30 }, 30, EKeyPickwalkDirection::Next), INDEX_NONE);
	TestEqual(TEXT("Without a range, Previous past the first time finds nothing"), FindFrame({ 0, 10, 20, 30 }, 0, EKeyPickwalkDirection::Previous), INDEX_NONE);
	TestEqual(TEXT("Inside a range, Next reaches the range's inclusive end"), FindFrame({ 0, 10, 20, 25, 30 }, 20, EKeyPickwalkDirection::Next, LoopOver(10, 25)), 25);
	TestEqual(TEXT("Next wraps from the range's end to its start"), FindFrame({ 0, 10, 20, 25, 30 }, 25, EKeyPickwalkDirection::Next, LoopOver(10, 25)), 10);
	TestEqual(TEXT("Previous wraps from the range's start to its end"), FindFrame({ 0, 10, 20, 25, 30 }, 10, EKeyPickwalkDirection::Previous, LoopOver(10, 25)), 25);
	TestEqual(TEXT("No times find nothing"), FindFrame({}, 0, EKeyPickwalkDirection::Next), INDEX_NONE);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkFirstPressMovesPlayheadOnlyTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.FirstPressMovesPlayheadOnly"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkFirstPressMovesPlayheadOnlyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20 });
	Sequencer.Selection = { FFakeKey(0, 10) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("With the playhead off the selected key, the first press moves the playhead to it"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
	TestTrue(TEXT("The first press leaves the selection alone"), IsSelection(Sequencer, { FFakeKey(0, 10) }));
	TestEqual(TEXT("The second press walks to the next key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 20);
	TestTrue(TEXT("The second press selects the key it walked to"), IsSelection(Sequencer, { FFakeKey(0, 20) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkCurvesWithoutKeyStayTrackedTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.CurvesWithoutKeyStayTracked"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkCurvesWithoutKeyStayTrackedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20 });
	Sequencer.Curves.Add(1, { 0, 15, 20 });
	Sequencer.Selection = { FFakeKey(0, 0), FFakeKey(1, 0) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("Steps to the nearest key on either curve"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
	TestTrue(TEXT("Only the curve keyed there is selected"), IsSelection(Sequencer, { FFakeKey(0, 10) }));
	TestEqual(TEXT("The curve without a key at 10 is still walked"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 15);
	TestTrue(TEXT("Its key is selected"), IsSelection(Sequencer, { FFakeKey(1, 15) }));
	TestEqual(TEXT("Steps on to the shared key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(15), EKeyPickwalkDirection::Next)), 20);
	TestTrue(TEXT("Both curves are selected where both are keyed"), IsSelection(Sequencer, { FFakeKey(0, 20), FFakeKey(1, 20) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkRangeLoopsTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.RangeLoops"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkRangeLoopsTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20, 30 });
	Sequencer.Selection = { FFakeKey(0, 10), FFakeKey(0, 20) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("The first press goes to the range's first key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
	TestTrue(TEXT("Only the key at the range's start stays selected"), IsSelection(Sequencer, { FFakeKey(0, 10) }));
	TestEqual(TEXT("Walks inside the range"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 20);
	TestEqual(TEXT("Wraps forward to the range's start"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(20), EKeyPickwalkDirection::Next)), 10);
	TestEqual(TEXT("Wraps backward to the range's end"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Previous)), 20);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkNoWrapWithoutRangeTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.NoWrapWithoutRange"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkNoWrapWithoutRangeTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10 });
	Sequencer.Selection = { FFakeKey(0, 10) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("Past the last key the press does nothing"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), INDEX_NONE);
	TestTrue(TEXT("The selection is left alone"), IsSelection(Sequencer, { FFakeKey(0, 10) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkHandChangeStartsFreshWalkTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.HandChangeStartsFreshWalk"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkHandChangeStartsFreshWalkTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20 });
	Sequencer.Curves.Add(1, { 0, 15 });
	Sequencer.Selection = { FFakeKey(0, 0), FFakeKey(1, 0) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("Walks both curves"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);

	Sequencer.Selection = { FFakeKey(1, 15) };
	TestEqual(TEXT("A hand-picked key starts a fresh walk, whose first press moves the playhead to it"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 15);
	TestTrue(TEXT("The hand-picked selection is left alone"), IsSelection(Sequencer, { FFakeKey(1, 15) }));
	TestEqual(TEXT("The fresh walk tracks only the hand-picked curve, which has no later key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(15), EKeyPickwalkDirection::Next)), INDEX_NONE);

	FKeyPickwalk DragWalk;
	Sequencer.Selection = { FFakeKey(0, 0) };
	TestEqual(TEXT("Walks curve 0"), FrameOf(DragWalk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
	Sequencer.MoveKey(0, 10, 5);
	TestEqual(TEXT("A selected key dragged to another time starts a fresh walk, whose first press moves the playhead to it"), FrameOf(DragWalk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 5);
	TestEqual(TEXT("The fresh walk steps on from the key's new time"), FrameOf(DragWalk.Step(CurveEditor, Sequencer, PlayheadAt(5), EKeyPickwalkDirection::Previous)), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkNoSelectionWalksShownCurvesTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.NoSelectionWalksShownCurves"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkNoSelectionWalksShownCurvesTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.Curves.Add(0, { 5, 10 });
	CurveEditor.Curves.Add(1, { 10, 20 });
	CurveEditor.Shown = { 0, 1 };
	FFakeKeyPickwalkSource Sequencer;

	FKeyPickwalk Walk;
	TestEqual(TEXT("With nothing selected, steps from the playhead over the shown curves"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 5);
	TestTrue(TEXT("Selects the key there"), IsSelection(CurveEditor, { FFakeKey(0, 5) }));
	TestEqual(TEXT("Keeps walking the shown curves"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(5), EKeyPickwalkDirection::Next)), 10);
	TestTrue(TEXT("Selects every key on that frame"), IsSelection(CurveEditor, { FFakeKey(0, 10), FFakeKey(1, 10) }));
	TestEqual(TEXT("Reaches the last key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 20);
	TestTrue(TEXT("Selects the last key"), IsSelection(CurveEditor, { FFakeKey(1, 20) }));
	TestEqual(TEXT("Does not wrap"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(20), EKeyPickwalkDirection::Next)), INDEX_NONE);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkSourceOrderTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.SourceOrder"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkSourceOrderTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.Curves.Add(0, { 0, 10, 20 });
		CurveEditor.Selection = { FFakeKey(0, 10) };
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 30, 40 });
		Sequencer.Selection = { FFakeKey(0, 30) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("A Curve Editor selection is walked before a Sequencer one"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 20);
		TestTrue(TEXT("The Curve Editor selection moves"), IsSelection(CurveEditor, { FFakeKey(0, 20) }));
		TestTrue(TEXT("The Sequencer selection is left alone"), IsSelection(Sequencer, { FFakeKey(0, 30) }));
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.Curves.Add(0, { 0, 10, 20 });
		CurveEditor.Shown = { 0 };
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 30, 40 });
		Sequencer.Selection = { FFakeKey(0, 30) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("An open Curve Editor with nothing selected yields to the Sequencer selection"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(30), EKeyPickwalkDirection::Next)), 40);
		TestTrue(TEXT("The Sequencer selection moves"), IsSelection(Sequencer, { FFakeKey(0, 40) }));
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.bAvailable = false;
		CurveEditor.Curves.Add(0, { 0, 10, 20 });
		CurveEditor.Selection = { FFakeKey(0, 10) };
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 30, 40 });
		Sequencer.Selection = { FFakeKey(0, 30) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("A closed Curve Editor's selection is ignored"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(30), EKeyPickwalkDirection::Next)), 40);
		TestTrue(TEXT("The closed Curve Editor's selection is left alone"), IsSelection(CurveEditor, { FFakeKey(0, 10) }));
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.Curves.Add(0, { 0, 10, 20 });
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 30, 40, 50 });
		Sequencer.Selection = { FFakeKey(0, 30) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("The Sequencer selection is walked while the Curve Editor has none"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(30), EKeyPickwalkDirection::Next)), 40);

		CurveEditor.Selection = { FFakeKey(0, 10) };
		TestEqual(TEXT("Keys picked in the Curve Editor mid-walk start a fresh walk there"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(40), EKeyPickwalkDirection::Next)), 10);
		TestTrue(TEXT("The picked Curve Editor keys stay selected"), IsSelection(CurveEditor, { FFakeKey(0, 10) }));
		TestTrue(TEXT("The Sequencer selection is left where its walk put it"), IsSelection(Sequencer, { FFakeKey(0, 40) }));
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.Curves.Add(0, { 10 });
		CurveEditor.Curves.Add(1, { 20 });
		CurveEditor.Shown = { 0, 1 };
		CurveEditor.ReadOnly = { 0 };
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 50, 60 });

		FKeyPickwalk Walk;
		TestEqual(TEXT("The walk over shown curves stops on a read-only curve's key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
		TestTrue(TEXT("The read-only key can't be selected"), CurveEditor.Selection.IsEmpty());

		Sequencer.Selection = { FFakeKey(0, 50) };
		TestEqual(TEXT("Keys then picked in Sequencer start a fresh walk there rather than the empty Curve Editor walk carrying on"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 50);
		TestTrue(TEXT("The picked Sequencer key stays selected"), IsSelection(Sequencer, { FFakeKey(0, 50) }));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkRulesNothingSelectedTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.NothingSelectedNoCurveEditor"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkRulesNothingSelectedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	CurveEditor.Curves.Add(0, { 0, 10 });
	CurveEditor.Shown = { 0 };
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10 });

	FKeyPickwalk Walk;
	TestEqual(TEXT("Nothing selected and no Curve Editor: the press does nothing"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), INDEX_NONE);
	TestEqual(TEXT("Nothing gets selected in the Sequencer"), Sequencer.Selection.Num(), 0);
	TestEqual(TEXT("Nothing gets selected in the closed Curve Editor"), CurveEditor.Selection.Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkScrubbedAwayTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.ScrubbedAwayReturnsToCurrentKey"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkScrubbedAwayTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20 });
	Sequencer.Selection = { FFakeKey(0, 0) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("Walks to the next key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
	TestEqual(TEXT("After a scrub away, the press only returns the playhead to the current key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(3), EKeyPickwalkDirection::Next)), 10);
	TestTrue(TEXT("The selection is left alone"), IsSelection(Sequencer, { FFakeKey(0, 10) }));
	TestEqual(TEXT("The next press walks on"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), 20);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkSubTickPlayheadTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.SubTickPlayheadCountsAsAtKey"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkSubTickPlayheadTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20 });
	Sequencer.Selection = { FFakeKey(0, 10) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("A playhead within half a tick of the key counts as on it, so the press walks"), FrameOf(Walk.Step(CurveEditor, Sequencer, FFrameTime(FFrameNumber(10), 0.4f), EKeyPickwalkDirection::Next)), 20);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkLandedPlayheadTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.LandedPlayheadCountsAsAtKey"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkLandedPlayheadTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	FFakeKeyPickwalkSource CurveEditor;
	CurveEditor.bAvailable = false;
	FFakeKeyPickwalkSource Sequencer;
	Sequencer.Curves.Add(0, { 0, 10, 20, 30 });
	Sequencer.Selection = { FFakeKey(0, 10) };

	FKeyPickwalk Walk;
	TestEqual(TEXT("The first press moves the playhead to the selected key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);

	// As a frame-locked sequence floors the playhead to the display frame before the key
	Walk.SetLandedPlayhead(PlayheadAt(8));
	TestEqual(TEXT("Where the playhead landed counts as on the key, so the press walks"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(8), EKeyPickwalkDirection::Next)), 20);
	TestTrue(TEXT("The walk selects the next key"), IsSelection(Sequencer, { FFakeKey(0, 20) }));

	Walk.SetLandedPlayhead(PlayheadAt(18));
	TestEqual(TEXT("After a scrub away from the landing, the press only returns the playhead to the key"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(15), EKeyPickwalkDirection::Next)), 20);
	TestTrue(TEXT("The selection is left alone"), IsSelection(Sequencer, { FFakeKey(0, 20) }));

	Walk.SetLandedPlayhead(PlayheadAt(18));
	Sequencer.Selection = { FFakeKey(0, 30) };
	TestEqual(TEXT("A fresh walk doesn't count the last walk's landing, so the press only moves the playhead"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(18), EKeyPickwalkDirection::Next)), 30);
	TestTrue(TEXT("The picked key stays selected"), IsSelection(Sequencer, { FFakeKey(0, 30) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkSkipsExemptKeysTest
	, "System.Engine.Sequencer.KeyPickwalk.Rules.SkipsExemptKeys"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkSkipsExemptKeysTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.bAvailable = false;
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 0, 9, 10, 19 });
		Sequencer.ExemptFrames = { 9, 19 };
		Sequencer.Selection = { FFakeKey(0, 0) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("Next skips a key that key navigation skips"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(0), EKeyPickwalkDirection::Next)), 10);
		TestTrue(TEXT("The key walked to is selected"), IsSelection(Sequencer, { FFakeKey(0, 10) }));
		TestEqual(TEXT("With only skipped keys ahead, the press does nothing"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Next)), INDEX_NONE);
		TestEqual(TEXT("Previous skips it too"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(10), EKeyPickwalkDirection::Previous)), 0);
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.bAvailable = false;
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 5, 9, 10 });
		Sequencer.ExemptFrames = { 9 };
		Sequencer.Selection = { FFakeKey(0, 5), FFakeKey(0, 9) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("A selected key that key navigation skips doesn't make a loop range, so the walk leaves the selection"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(5), EKeyPickwalkDirection::Next)), 10);
	}

	{
		FFakeKeyPickwalkSource CurveEditor;
		CurveEditor.Shown = { 1 };
		CurveEditor.Curves.Add(1, { 2 });
		FFakeKeyPickwalkSource Sequencer;
		Sequencer.Curves.Add(0, { 0, 9, 10 });
		Sequencer.ExemptFrames = { 9 };
		Sequencer.Selection = { FFakeKey(0, 9) };

		FKeyPickwalk Walk;
		TestEqual(TEXT("A selection of only skipped keys walks its curves from their time, not the shown curves"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(9), EKeyPickwalkDirection::Next)), 10);
		TestTrue(TEXT("The key walked to is selected"), IsSelection(Sequencer, { FFakeKey(0, 10) }));

		Sequencer.Selection = { FFakeKey(0, 9) };
		TestEqual(TEXT("Previous walks from the skipped key too"), FrameOf(Walk.Step(CurveEditor, Sequencer, PlayheadAt(9), EKeyPickwalkDirection::Previous)), 0);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkWalksSequencerSelectionTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.WalksSequencerSelection"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkWalksSequencerSelectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	if (!Fixture.SelectKey(Fixture.SectionA, 0) || !Fixture.SelectKey(Fixture.SectionB, 0))
	{
		AddError(TEXT("The test tracks have no channel rows in the Sequencer"));
		return false;
	}
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("Steps to A's key at 1s"), Fixture.GetPlayhead(), Fixture.TickValue(1.0));
	TestTrue(TEXT("Only A's key at 1s is selected"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionA, 1) }));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("B, without a key at 1s, is still walked"), Fixture.GetPlayhead(), Fixture.TickValue(1.5));
	TestTrue(TEXT("Only B's key at 1.5s is selected"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionB, 1) }));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("Steps to the shared key at 2s"), Fixture.GetPlayhead(), Fixture.TickValue(2.0));
	TestTrue(TEXT("Both keys at 2s are selected"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionA, 2), Fixture.KeyOf(Fixture.SectionB, 2) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkWalksSimpleViewSelectionTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.WalksSimpleViewSelection"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkWalksSimpleViewSelectionTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	Fixture.Sequencer->EnableSimpleView(true);
	if (!Fixture.Sequencer->IsSimpleView())
	{
		AddError(TEXT("The Sequencer can't enter the simplified view"));
		return false;
	}

	if (!Fixture.SelectSimpleViewKey(Fixture.SectionA, 0) || !Fixture.SelectSimpleViewKey(Fixture.SectionB, 0))
	{
		AddError(TEXT("The test tracks have no channel rows in the Sequencer"));
		return false;
	}
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("Steps to A's key at 1s"), Fixture.GetPlayhead(), Fixture.TickValue(1.0));
	TestTrue(TEXT("Only A's key at 1s is selected in the simplified view"), Fixture.IsSimpleViewSelection({ Fixture.KeyOf(Fixture.SectionA, 1) }));
	TestEqual(TEXT("The track area's key selection stays empty, as the simplified view keeps it"), Fixture.GetSelectedKeys().Num(), 0);

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("The walk continues over B, without a key at 1s"), Fixture.GetPlayhead(), Fixture.TickValue(1.5));
	TestTrue(TEXT("Only B's key at 1.5s is selected in the simplified view"), Fixture.IsSimpleViewSelection({ Fixture.KeyOf(Fixture.SectionB, 1) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkPlayheadJumpsFirstTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.PlayheadJumpsFirst"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkPlayheadJumpsFirstTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	if (!Fixture.SelectKey(Fixture.SectionA, 1))
	{
		AddError(TEXT("The test track has no channel row in the Sequencer"));
		return false;
	}
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Previous);
	TestEqual(TEXT("The first press moves the playhead to the selected key, whichever the direction"), Fixture.GetPlayhead(), Fixture.TickValue(1.0));
	TestTrue(TEXT("The selection is left alone"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionA, 1) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkFrameLockedTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.FrameLockedOffFrameKey"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkFrameLockedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture(EMovieSceneEvaluationType::FrameLocked);

	// Half a display frame after A's key at 1s, so the frame-locked playhead can't land on it
	const int32 OffFrameIndex = Fixture.SectionA->GetChannel().AddCubicKey(Fixture.Ticks(1.0 + 1.0 / 60.0), 0.f);
	if (!Fixture.SelectKey(Fixture.SectionA, OffFrameIndex))
	{
		AddError(TEXT("The test track has no channel row in the Sequencer"));
		return false;
	}
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("The playhead lands on the display frame before the off-frame key"), Fixture.GetPlayhead(), Fixture.TickValue(1.0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("The next press walks on rather than re-jumping to the same frame"), Fixture.GetPlayhead(), Fixture.TickValue(2.0));
	TestTrue(TEXT("A's key at 2s is selected"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionA, OffFrameIndex + 1) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkDeletedTrackMidWalkTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.DeletedTrackMidWalk"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkDeletedTrackMidWalkTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	if (!Fixture.SelectKey(Fixture.SectionA, 0) || !Fixture.SelectKey(Fixture.SectionB, 0))
	{
		AddError(TEXT("The test tracks have no channel rows in the Sequencer"));
		return false;
	}
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));
	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);

	// The tree refresh can also recreate A's channel row, which the walk must find again by its section and name
	Fixture.Sequence->GetMovieScene()->RemoveTrack(*Fixture.TrackB);
	Fixture.Sequencer->RefreshTree();

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("The walk carries on over the remaining track"), Fixture.GetPlayhead(), Fixture.TickValue(2.0));
	TestTrue(TEXT("Only the remaining track's key is selected"), Fixture.IsSelection({ Fixture.KeyOf(Fixture.SectionA, 2) }));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkSequencerNothingSelectedTest
	, "System.Engine.Sequencer.KeyPickwalk.Sequencer.NothingSelectedNoCurveEditor"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkSequencerNothingSelectedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer;
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	Fixture.Sequencer->SetLocalTimeDirectly(FFrameTime(0));

	Fixture.Sequencer->PickwalkToKey(EKeyPickwalkDirection::Next);
	TestEqual(TEXT("With nothing selected and no Curve Editor, the playhead stays"), Fixture.GetPlayhead(), 0);
	TestEqual(TEXT("Nothing gets selected"), Fixture.GetSelectedKeys().Num(), 0);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerKeyPickwalkCommandsMappedTest
	, "System.Engine.Sequencer.KeyPickwalk.Commands.CommandsMappedInSharedBindings"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSequencerKeyPickwalkCommandsMappedTest::RunTest(const FString& Parameters)
{
	using namespace UE::Sequencer::Tests;

	if (!FKeyPickwalkTestSequencer::CanCreate(*this))
	{
		return true;
	}

	FKeyPickwalkTestSequencer Fixture;
	const FSequencerCommands& Commands = FSequencerCommands::Get();

	// The shared list is what the level viewport and the marking menus run commands from
	const TSharedPtr<FUICommandList> SequencerBindings = Fixture.Sequencer->GetCommandBindings(ESequencerCommandBindings::Sequencer);
	const TSharedPtr<FUICommandList> SharedBindings = Fixture.Sequencer->GetCommandBindings(ESequencerCommandBindings::Shared);
	if (!SequencerBindings.IsValid() || !SharedBindings.IsValid())
	{
		AddError(TEXT("The Sequencer has no command bindings"));
		return false;
	}

	TestTrue(TEXT("Pickwalk to Next Key is mapped for Sequencer"), SequencerBindings->IsActionMapped(Commands.PickwalkToNextKey));
	TestTrue(TEXT("Pickwalk to Previous Key is mapped for Sequencer"), SequencerBindings->IsActionMapped(Commands.PickwalkToPreviousKey));
	TestTrue(TEXT("Pickwalk to Next Key is shared"), SharedBindings->IsActionMapped(Commands.PickwalkToNextKey));
	TestTrue(TEXT("Pickwalk to Previous Key is shared"), SharedBindings->IsActionMapped(Commands.PickwalkToPreviousKey));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
