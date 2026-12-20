// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "KeyPickwalk/KeyPickwalk.h"

#include "Algo/MaxElement.h"
#include "Algo/MinElement.h"
#include "Templates/UnrealTemplate.h"

namespace UE::Sequencer
{

TOptional<FFrameNumber> FindPickwalkTime(TConstArrayView<FFrameNumber> InTimes, FFrameNumber InFrom, EKeyPickwalkDirection InDirection, const TOptional<TRange<FFrameNumber>>& InLoopRange)
{
	const bool bForward = InDirection == EKeyPickwalkDirection::Next;
	const auto IsCloserToFrom = [bForward](FFrameNumber InTime, FFrameNumber InThan)
	{
		return bForward ? InTime < InThan : InTime > InThan;
	};

	TOptional<FFrameNumber> Nearest;
	// The range end a wrap lands on: its first time going forward, its last going backward
	TOptional<FFrameNumber> WrapTarget;
	for (const FFrameNumber Time : InTimes)
	{
		if (InLoopRange.IsSet() && !InLoopRange->Contains(Time))
		{
			continue;
		}

		const bool bIsBeyondFrom = bForward ? Time > InFrom : Time < InFrom;
		if (bIsBeyondFrom && (!Nearest.IsSet() || IsCloserToFrom(Time, Nearest.GetValue())))
		{
			Nearest = Time;
		}

		if (!WrapTarget.IsSet() || IsCloserToFrom(Time, WrapTarget.GetValue()))
		{
			WrapTarget = Time;
		}
	}

	if (Nearest.IsSet() || !InLoopRange.IsSet())
	{
		return Nearest;
	}
	return WrapTarget;
}

TOptional<FFrameNumber> FKeyPickwalk::Step(IKeyPickwalkSource& InCurveEditor, IKeyPickwalkSource& InSequencer, FFrameTime InPlayhead, EKeyPickwalkDirection InDirection)
{
	// The source a fresh walk would start from: the first available one with selected keys, else the first whose
	// selection is only keys that key navigation skips
	TArray<FFrameNumber> SelectedTimes;
	TArray<FFrameNumber> ExemptTimes;
	IKeyPickwalkSource* SelectedSource = nullptr;
	IKeyPickwalkSource* ExemptSource = nullptr;
	for (IKeyPickwalkSource* Source : { &InCurveEditor, &InSequencer })
	{
		if (Source->IsAvailable())
		{
			TArray<FFrameNumber> SourceExemptTimes;
			Source->GetSelectedKeyTimes(InDirection, SelectedTimes, SourceExemptTimes);
			if (SelectedTimes.Num() > 0)
			{
				SelectedSource = Source;
				ExemptSource = nullptr;
				break;
			}
			if (!ExemptSource && SourceExemptTimes.Num() > 0)
			{
				ExemptSource = Source;
				ExemptTimes = MoveTemp(SourceExemptTimes);
			}
		}
	}
	IKeyPickwalkSource* const PickedSource = SelectedSource ? SelectedSource : ExemptSource;

	// Keys picked in the other source start a fresh walk there whenever a fresh walk would pick it, including over a
	// walk whose last step selected nothing, as one landing only on read-only curves does. A drag keeps the selected
	// key handles, so a selection moved off the walk's time starts a fresh walk too.
	const bool bIsContinuing = (ActiveSource == &InCurveEditor || ActiveSource == &InSequencer)
		&& (!PickedSource || PickedSource == ActiveSource)
		&& ActiveSource->IsAvailable()
		&& ActiveSource->IsSelectionUnchanged()
		&& (SelectedTimes.IsEmpty() || SelectedTimes.Contains(CurrentTime));

	if (!bIsContinuing)
	{
		ActiveSource = nullptr;
		LoopRange.Reset();
		LandedPlayhead.Reset();

		if (ExemptSource)
		{
			ExemptSource->TrackSelectedCurves();
			const FFrameNumber From = (InDirection == EKeyPickwalkDirection::Next) ? *Algo::MaxElement(ExemptTimes) : *Algo::MinElement(ExemptTimes);
			return StepFrom(*ExemptSource, From, InDirection);
		}

		if (!SelectedSource)
		{
			if (!InCurveEditor.IsAvailable())
			{
				return TOptional<FFrameNumber>();
			}

			InCurveEditor.TrackShownCurves();
			return StepFrom(InCurveEditor, InPlayhead.RoundToFrame(), InDirection);
		}

		SelectedSource->TrackSelectedCurves();
		ActiveSource = SelectedSource;

		const FFrameNumber FirstTime = *Algo::MinElement(SelectedTimes);
		const FFrameNumber LastTime = *Algo::MaxElement(SelectedTimes);
		CurrentTime = FirstTime;
		if (FirstTime != LastTime)
		{
			LoopRange = TRange<FFrameNumber>::Inclusive(FirstTime, LastTime);
			ActiveSource->SelectTrackedKeysAt(FirstTime);
			return FirstTime;
		}
	}

	// Rounded so a playhead that came back a fraction of a tick off the key, as it can through a time-scaled
	// subsequence, still counts as on it, as does wherever it last landed for the key; otherwise every press
	// would only re-jump the playhead
	const bool bIsOnKey = InPlayhead.RoundToFrame() == CurrentTime
		|| (LandedPlayhead.IsSet() && InPlayhead == LandedPlayhead.GetValue());
	if (!bIsOnKey)
	{
		return CurrentTime;
	}

	return StepFrom(*ActiveSource, CurrentTime, InDirection);
}

void FKeyPickwalk::SetLandedPlayhead(FFrameTime InPlayhead)
{
	LandedPlayhead = InPlayhead;
}

TOptional<FFrameNumber> FKeyPickwalk::StepFrom(IKeyPickwalkSource& InSource, FFrameNumber InFrom, EKeyPickwalkDirection InDirection)
{
	TArray<FFrameNumber> TrackedTimes;
	InSource.GetTrackedKeyTimes(TrackedTimes);

	TOptional<FFrameNumber> Time = FindPickwalkTime(TrackedTimes, InFrom, InDirection, LoopRange);
	while (Time.IsSet() && InSource.IsExemptTime(Time.GetValue(), InDirection))
	{
		TrackedTimes.Remove(Time.GetValue());
		Time = FindPickwalkTime(TrackedTimes, InFrom, InDirection, LoopRange);
	}

	if (Time.IsSet())
	{
		InSource.SelectTrackedKeysAt(Time.GetValue());
		ActiveSource = &InSource;
		CurrentTime = Time.GetValue();
		LandedPlayhead.Reset();
	}
	return Time;
}

} // namespace UE::Sequencer
