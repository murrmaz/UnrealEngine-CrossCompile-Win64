// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "KeyPickwalk/SequencerKeyPickwalk.h"

#include "Channels/MovieSceneChannelHandle.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Containers/Map.h"
#include "CurveDataAbstraction.h"
#include "CurveEditor.h"
#include "CurveEditorSelection.h"
#include "CurveModel.h"
#include "IKeyArea.h"
#include "ISequencer.h"
#include "Math/NumericLimits.h"
#include "Math/Range.h"
#include "Math/TransformCalculus2D.h"
#include "Math/Vector2D.h"
#include "Misc/FrameRate.h"
#include "MovieSceneSection.h"
#include "MVVM/CurveEditorExtension.h"
#include "MVVM/Selection/Selection.h"
#include "MVVM/ViewModels/ChannelModel.h"
#include "MVVM/ViewModels/SequencerEditorViewModel.h"
#include "Sections/MovieSceneKeyExemptionsSection.h"
#include "Sequencer.h"
#include "SequencerSelectedKey.h"
#include "SimpleView/SimpleViewTimeline.h"
#include "ToolableTimeline/ToolableTimelineKeySelection.h"

namespace UE::Sequencer
{

namespace KeyPickwalk::Private
{
	/** Whether two key selections hold exactly the same keys */
	bool IsSameSelection(const TSet<FKeyHandle>& InA, const TSet<FKeyHandle>& InB)
	{
		return InA.Num() == InB.Num() && InA.Includes(InB);
	}

	TSet<FKeyHandle> GetHandles(const TSet<FSequencerSelectedKey>& InKeys)
	{
		TSet<FKeyHandle> Handles;
		Handles.Reserve(InKeys.Num());
		for (const FSequencerSelectedKey& Key : InKeys)
		{
			Handles.Add(Key.KeyHandle);
		}
		return Handles;
	}

	/** InSequencer's simplified view while Sequencer is in it, else null. The simplified view keeps the track area's key selection empty. */
	TSharedPtr<SimpleView::FSimpleViewTimeline> GetSimpleViewTimeline(const FSequencer& InSequencer)
	{
		return InSequencer.IsSimpleView() ? InSequencer.GetSimpleViewTimeline() : nullptr;
	}

	/** InSequencer's selected keys. The track area's count in the simplified view too, as on the way into it they are the only copy. */
	TSet<FSequencerSelectedKey> GetSelectedKeys(const FSequencer& InSequencer)
	{
		TSet<FSequencerSelectedKey> SelectedKeys;
		if (const TSharedPtr<SimpleView::FSimpleViewTimeline> SimpleViewTimeline = GetSimpleViewTimeline(InSequencer))
		{
			SelectedKeys = SimpleViewTimeline->GetKeySelection().GetSelectedKeys();
		}
		FSequencerSelectedKey::AppendKeySelection(SelectedKeys, InSequencer.GetViewModel()->GetSelection()->KeySelection);
		return SelectedKeys;
	}

	/** Whether key navigation in InDirection skips InChannel's key at InTime, as Step to Next/Previous Key skip the companion keys of a space or constraint switch */
	bool IsExemptFromKeyNavigation(const UMovieSceneSection* InSection, const FMovieSceneChannel* InChannel, FFrameNumber InTime, EKeyPickwalkDirection InDirection)
	{
		const IMovieSceneKeyExemptionsSection* ExemptionsSection = Cast<const IMovieSceneKeyExemptionsSection>(InSection);
		const EMovieSceneKeyExemptionOperation Operation = InDirection == EKeyPickwalkDirection::Next
			? EMovieSceneKeyExemptionOperation::JumpToNext
			: EMovieSceneKeyExemptionOperation::JumpToPrevious;
		return ExemptionsSection && InChannel && ExemptionsSection->ShouldPrevent(Operation, InChannel, InTime);
	}

	/** IsExemptFromKeyNavigation for the key at InTime on InCurve's channel */
	bool IsExemptFromKeyNavigation(const FCurveModel& InCurve, FFrameNumber InTime, EKeyPickwalkDirection InDirection)
	{
		const FChannelOwnerIdentity Identity = FChannelOwnerIdentity::FromCurve(InCurve);
		const UMovieSceneSection* Section = Cast<UMovieSceneSection>(Identity.WeakOwner.Get());

		// Finding the channel by name searches all of the section's channels, so only sections that can exempt keys pay for it
		if (!Section || !Cast<const IMovieSceneKeyExemptionsSection>(Section))
		{
			return false;
		}
		return IsExemptFromKeyNavigation(Section, Section->GetChannelProxy().GetChannelByName(Identity.ChannelName).Get(), InTime, InDirection);
	}
}

FSequencerKeyPickwalkSource::FSequencerKeyPickwalkSource(TWeakPtr<FSequencer> InWeakSequencer)
	: WeakSequencer(MoveTemp(InWeakSequencer))
{
}

bool FSequencerKeyPickwalkSource::IsAvailable() const
{
	return WeakSequencer.IsValid();
}

void FSequencerKeyPickwalkSource::GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const
{
	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return;
	}

	const FFrameNumber InvalidTime(TNumericLimits<int32>::Lowest());
	for (const FSequencerSelectedKey& Key : KeyPickwalk::Private::GetSelectedKeys(*Sequencer))
	{
		const TSharedPtr<FChannelModel> Channel = Key.WeakChannel.Pin();
		const TSharedPtr<IKeyArea> KeyArea = Channel ? Channel->GetKeyArea() : nullptr;
		if (!KeyArea)
		{
			continue;
		}

		const FFrameNumber Time = KeyArea->GetKeyTime(Key.KeyHandle);
		if (Time != InvalidTime)
		{
			const bool bIsExempt = KeyPickwalk::Private::IsExemptFromKeyNavigation(KeyArea->GetOwningSection(), KeyArea->ResolveChannel(), Time, InDirection);
			(bIsExempt ? OutExemptTimes : OutTimes).Add(Time);
		}
	}
}

void FSequencerKeyPickwalkSource::TrackSelectedCurves()
{
	TrackedChannels.Reset();
	RecordedSelection.Reset();

	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return;
	}

	const TSet<FSequencerSelectedKey> SelectedKeys = KeyPickwalk::Private::GetSelectedKeys(*Sequencer);
	for (const FSequencerSelectedKey& Key : SelectedKeys)
	{
		if (const TSharedPtr<FChannelModel> Channel = Key.WeakChannel.Pin())
		{
			TrackedChannels.Add(FChannelOwnerIdentity::FromChannel(*Channel));
		}
	}
	RecordedSelection = KeyPickwalk::Private::GetHandles(SelectedKeys);
}

void FSequencerKeyPickwalkSource::TrackShownCurves()
{
	// The walk with nothing selected only runs over the Curve Editor's curves
	TrackedChannels.Reset();
	RecordedSelection.Reset();
}

void FSequencerKeyPickwalkSource::GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const
{
	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return;
	}

	TArray<FFrameNumber> ChannelTimes;
	for (const TViewModelPtr<FChannelModel>& Channel : GetTrackedChannels(*Sequencer))
	{
		if (const TSharedPtr<IKeyArea> KeyArea = Channel->GetKeyArea())
		{
			// An offset channel's GetKeyTimes offsets every time already in its output, so each channel gets its own array
			ChannelTimes.Reset();
			KeyArea->GetKeyTimes(ChannelTimes);
			OutTimes.Append(ChannelTimes);
		}
	}
}

bool FSequencerKeyPickwalkSource::IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const
{
	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return false;
	}

	bool bHasKeyAtTime = false;
	TArray<FKeyHandle> KeysAtTime;
	for (const TViewModelPtr<FChannelModel>& Channel : GetTrackedChannels(*Sequencer))
	{
		const TSharedPtr<IKeyArea> KeyArea = Channel->GetKeyArea();
		if (!KeyArea)
		{
			continue;
		}

		KeysAtTime.Reset();
		KeyArea->GetKeyHandles(KeysAtTime, TRange<FFrameNumber>::Inclusive(InTime, InTime));
		if (KeysAtTime.IsEmpty())
		{
			continue;
		}

		// As for Step to Next/Previous Key, one key that isn't skipped stops the walk at the time
		if (!KeyPickwalk::Private::IsExemptFromKeyNavigation(KeyArea->GetOwningSection(), KeyArea->ResolveChannel(), InTime, InDirection))
		{
			return false;
		}
		bHasKeyAtTime = true;
	}
	return bHasKeyAtTime;
}

void FSequencerKeyPickwalkSource::SelectTrackedKeysAt(FFrameNumber InTime)
{
	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return;
	}

	TSet<FSequencerSelectedKey> KeysAtTime;
	TArray<FKeyHandle> ChannelKeys;
	for (const TViewModelPtr<FChannelModel>& Channel : GetTrackedChannels(*Sequencer))
	{
		const TSharedPtr<IKeyArea> KeyArea = Channel->GetKeyArea();
		UMovieSceneSection* const Section = Channel->GetSection();
		if (!KeyArea || !Section)
		{
			continue;
		}

		ChannelKeys.Reset();
		KeyArea->GetKeyHandles(ChannelKeys, TRange<FFrameNumber>::Inclusive(InTime, InTime));
		for (const FKeyHandle Key : ChannelKeys)
		{
			KeysAtTime.Add(FSequencerSelectedKey(*Section, Channel, Key));
		}
	}

	if (const TSharedPtr<SimpleView::FSimpleViewTimeline> SimpleViewTimeline = KeyPickwalk::Private::GetSimpleViewTimeline(*Sequencer))
	{
		SimpleViewTimeline->GetKeySelection().SetSelectedKeys(KeysAtTime);
	}
	else
	{
		const TSharedPtr<FSequencerSelection> Selection = Sequencer->GetViewModel()->GetSelection();
		FSelectionEventSuppressor EventSuppressor = Selection->SuppressEvents();

		Selection->KeySelection.Empty();
		for (const FSequencerSelectedKey& Key : KeysAtTime)
		{
			Selection->KeySelection.Select(Key.WeakChannel.Pin(), Key.KeyHandle);
		}
	}

	RecordedSelection = KeyPickwalk::Private::GetHandles(KeyPickwalk::Private::GetSelectedKeys(*Sequencer));
}

bool FSequencerKeyPickwalkSource::IsSelectionUnchanged() const
{
	const TSharedPtr<FSequencer> Sequencer = WeakSequencer.Pin();
	return Sequencer && KeyPickwalk::Private::IsSameSelection(KeyPickwalk::Private::GetHandles(KeyPickwalk::Private::GetSelectedKeys(*Sequencer)), RecordedSelection);
}

TArray<TViewModelPtr<FChannelModel>> FSequencerKeyPickwalkSource::GetTrackedChannels(const FSequencer& InSequencer) const
{
	TArray<TViewModelPtr<FChannelModel>> Channels;
	for (const TViewModelPtr<FChannelModel>& Channel : InSequencer.GetViewModel()->GetRootModel()->GetDescendantsOfType<FChannelModel>())
	{
		if (TrackedChannels.Contains(FChannelOwnerIdentity::FromChannel(*Channel)))
		{
			Channels.Add(Channel);
		}
	}
	return Channels;
}

FCurveEditorKeyPickwalkSource::FCurveEditorKeyPickwalkSource(TWeakPtr<ISequencer> InWeakSequencer)
	: WeakSequencer(MoveTemp(InWeakSequencer))
{
}

bool FCurveEditorKeyPickwalkSource::IsAvailable() const
{
	return GetOpenCurveEditor().IsValid();
}

void FCurveEditorKeyPickwalkSource::GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const
{
	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return;
	}

	TArray<FKeyHandle> CurveKeys;
	TArray<FFrameNumber> CurveTimes;
	for (const TPair<FCurveModelID, FKeyHandleSet>& CurveSelection : CurveEditor->GetSelection().GetAll())
	{
		// Only curves the walk can track count, which leaves out those without an owner to find them again by
		const FCurveModel* Curve = CurveEditor->FindCurve(CurveSelection.Key);
		if (!Curve || !FChannelOwnerIdentity::FromCurve(*Curve).WeakOwner.IsValid())
		{
			continue;
		}

		// Read from the curve's own keys so a stale selected handle can't contribute a time
		const TSet<FKeyHandle> SelectedKeys(CurveSelection.Value.AsArray());
		GetCurveKeys(*Curve, CurveKeys, CurveTimes);
		for (int32 Index = 0; Index < CurveKeys.Num(); ++Index)
		{
			if (SelectedKeys.Contains(CurveKeys[Index]))
			{
				const bool bIsExempt = KeyPickwalk::Private::IsExemptFromKeyNavigation(*Curve, CurveTimes[Index], InDirection);
				(bIsExempt ? OutExemptTimes : OutTimes).Add(CurveTimes[Index]);
			}
		}
	}
}

void FCurveEditorKeyPickwalkSource::TrackSelectedCurves()
{
	TrackedCurves.Reset();
	RecordedSelection.Reset();

	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return;
	}

	for (const TPair<FCurveModelID, FKeyHandleSet>& CurveSelection : CurveEditor->GetSelection().GetAll())
	{
		// Deselecting a curve's last key leaves its entry in the selection, empty
		if (CurveSelection.Value.Num() == 0)
		{
			continue;
		}

		if (const FCurveModel* Curve = CurveEditor->FindCurve(CurveSelection.Key))
		{
			const FChannelOwnerIdentity Identity = FChannelOwnerIdentity::FromCurve(*Curve);
			if (Identity.WeakOwner.IsValid())
			{
				TrackedCurves.Add(Identity);
			}
		}
	}
	RecordedSelection = GetSelectedHandles(*CurveEditor);
}

void FCurveEditorKeyPickwalkSource::TrackShownCurves()
{
	TrackedCurves.Reset();
	RecordedSelection.Reset();

	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return;
	}

	for (const TPair<FCurveModelID, TUniquePtr<FCurveModel>>& CurvePair : CurveEditor->GetCurves())
	{
		if (CurvePair.Value)
		{
			const FChannelOwnerIdentity Identity = FChannelOwnerIdentity::FromCurve(*CurvePair.Value);
			if (Identity.WeakOwner.IsValid())
			{
				TrackedCurves.Add(Identity);
			}
		}
	}
}

void FCurveEditorKeyPickwalkSource::GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const
{
	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return;
	}

	TArray<FKeyHandle> CurveKeys;
	TArray<FFrameNumber> CurveTimes;
	for (const FCurveModelID CurveID : GetTrackedCurveIDs(*CurveEditor))
	{
		if (const FCurveModel* Curve = CurveEditor->FindCurve(CurveID))
		{
			GetCurveKeys(*Curve, CurveKeys, CurveTimes);
			OutTimes.Append(CurveTimes);
		}
	}
}

bool FCurveEditorKeyPickwalkSource::IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const
{
	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return false;
	}

	bool bHasKeyAtTime = false;
	TArray<FKeyHandle> CurveKeys;
	TArray<FFrameNumber> CurveTimes;
	for (const FCurveModelID CurveID : GetTrackedCurveIDs(*CurveEditor))
	{
		const FCurveModel* Curve = CurveEditor->FindCurve(CurveID);
		if (!Curve)
		{
			continue;
		}

		GetCurveKeys(*Curve, CurveKeys, CurveTimes);
		if (!CurveTimes.Contains(InTime))
		{
			continue;
		}

		// As for Step to Next/Previous Key, one key that isn't skipped stops the walk at the time
		if (!KeyPickwalk::Private::IsExemptFromKeyNavigation(*Curve, InTime, InDirection))
		{
			return false;
		}
		bHasKeyAtTime = true;
	}
	return bHasKeyAtTime;
}

void FCurveEditorKeyPickwalkSource::SelectTrackedKeysAt(FFrameNumber InTime)
{
	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	if (!CurveEditor)
	{
		return;
	}

	TMap<FCurveModelID, TArray<FKeyHandle>> KeysAtTime;
	TArray<FKeyHandle> CurveKeys;
	TArray<FFrameNumber> CurveTimes;
	for (const FCurveModelID CurveID : GetTrackedCurveIDs(*CurveEditor))
	{
		const FCurveModel* Curve = CurveEditor->FindCurve(CurveID);
		if (!Curve)
		{
			continue;
		}

		GetCurveKeys(*Curve, CurveKeys, CurveTimes);
		for (int32 Index = 0; Index < CurveKeys.Num(); ++Index)
		{
			if (CurveTimes[Index] == InTime)
			{
				KeysAtTime.FindOrAdd(CurveID).Add(CurveKeys[Index]);
			}
		}
	}

	// One replace rather than a clear and an add per curve, so the selection changes, and is broadcast, once
	CurveEditor->Selection.Replace(KeysAtTime, ECurvePointType::Key);

	RecordedSelection = GetSelectedHandles(*CurveEditor);
}

bool FCurveEditorKeyPickwalkSource::IsSelectionUnchanged() const
{
	const TSharedPtr<FCurveEditor> CurveEditor = GetOpenCurveEditor();
	return CurveEditor && KeyPickwalk::Private::IsSameSelection(GetSelectedHandles(*CurveEditor), RecordedSelection);
}

TSharedPtr<FCurveEditor> FCurveEditorKeyPickwalkSource::GetOpenCurveEditor() const
{
	const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	const TSharedPtr<FSequencerEditorViewModel> ViewModel = Sequencer ? Sequencer->GetViewModel() : nullptr;
	const FCurveEditorExtension* CurveEditorExtension = ViewModel ? ViewModel->CastDynamic<FCurveEditorExtension>() : nullptr;
	if (CurveEditorExtension && CurveEditorExtension->IsCurveEditorOpen())
	{
		return CurveEditorExtension->GetCurveEditor();
	}
	return nullptr;
}

TArray<FCurveModelID> FCurveEditorKeyPickwalkSource::GetTrackedCurveIDs(const FCurveEditor& InCurveEditor) const
{
	TArray<FCurveModelID> CurveIDs;
	for (const TPair<FCurveModelID, TUniquePtr<FCurveModel>>& CurvePair : InCurveEditor.GetCurves())
	{
		if (CurvePair.Value && TrackedCurves.Contains(FChannelOwnerIdentity::FromCurve(*CurvePair.Value)))
		{
			CurveIDs.Add(CurvePair.Key);
		}
	}
	return CurveIDs;
}

void FCurveEditorKeyPickwalkSource::GetCurveKeys(const FCurveModel& InCurve, TArray<FKeyHandle>& OutHandles, TArray<FFrameNumber>& OutTimes) const
{
	OutHandles.Reset();
	OutTimes.Reset();

	const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return;
	}

	InCurve.GetAllKeys(OutHandles);

	TArray<FKeyPosition> Positions;
	Positions.SetNum(OutHandles.Num());
	InCurve.GetKeyPositions(OutHandles, Positions);

	// Sequencer's curve models report key times in seconds of the focused sequence, which the curve transform maps from
	// where Sequencer shows them; ticks are what the walk compares
	const FTransform2d CurveToView = InCurve.GetCurveTransform().Inverse();
	const FFrameRate TickResolution = Sequencer->GetFocusedTickResolution();
	OutTimes.Reserve(Positions.Num());
	for (const FKeyPosition& Position : Positions)
	{
		const double ViewSeconds = CurveToView.TransformPoint(FVector2d(Position.InputValue, Position.OutputValue)).X;
		OutTimes.Add(TickResolution.AsFrameTime(ViewSeconds).RoundToFrame());
	}
}

TSet<FKeyHandle> FCurveEditorKeyPickwalkSource::GetSelectedHandles(const FCurveEditor& InCurveEditor)
{
	TSet<FKeyHandle> Handles;
	for (const TPair<FCurveModelID, FKeyHandleSet>& CurveSelection : InCurveEditor.GetSelection().GetAll())
	{
		Handles.Append(CurveSelection.Value.AsArray());
	}
	return Handles;
}

FSequencerKeyPickwalk::FSequencerKeyPickwalk(TWeakPtr<FSequencer> InWeakSequencer)
	: CurveEditorSource(InWeakSequencer)
	, SequencerSource(InWeakSequencer)
{
}

TOptional<FFrameNumber> FSequencerKeyPickwalk::Step(FFrameTime InPlayhead, EKeyPickwalkDirection InDirection)
{
	return Walk.Step(CurveEditorSource, SequencerSource, InPlayhead, InDirection);
}

void FSequencerKeyPickwalk::SetLandedPlayhead(FFrameTime InPlayhead)
{
	Walk.SetLandedPlayhead(InPlayhead);
}

} // namespace UE::Sequencer
