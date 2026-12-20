// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Math/Range.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameTime.h"
#include "Misc/Optional.h"

namespace UE::Sequencer
{

/** Which way a pickwalk press steps */
enum class EKeyPickwalkDirection : uint8
{
	Previous,
	Next
};

/**
 * The nearest time in InTimes strictly after (Next) or before (Previous) InFrom. InTimes may be unsorted and repeat.
 * With InLoopRange set, only times inside it (both ends inclusive) count, and the walk wraps from one end to the other;
 * without it, there is no wrap and the result is unset past the last or first time. Unset when no time qualifies.
 */
TOptional<FFrameNumber> FindPickwalkTime(TConstArrayView<FFrameNumber> InTimes, FFrameNumber InFrom, EKeyPickwalkDirection InDirection, const TOptional<TRange<FFrameNumber>>& InLoopRange);

/** One place keys can be selected and walked: the Curve Editor or Sequencer's track area. Times are ticks of the focused sequence. */
class IKeyPickwalkSource
{
public:
	virtual ~IKeyPickwalkSource() = default;

	/** True when this source can be read and walked now */
	virtual bool IsAvailable() const = 0;

	/** Appends the time of every selected key to OutTimes, or to OutExemptTimes for a key that key navigation in InDirection skips */
	virtual void GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const = 0;

	/** Tracks the curves of the current selection, and records the current selection as the walk's own */
	virtual void TrackSelectedCurves() = 0;

	/** Tracks every curve this source shows, for the walk that starts with nothing selected. A source that shows no curves tracks none. */
	virtual void TrackShownCurves() = 0;

	/** Appends every key time on the tracked curves, unsorted and possibly repeating */
	virtual void GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const = 0;

	/**
	 * True when every tracked key at InTime is one key navigation in InDirection skips, as Step to Next/Previous Key skip
	 * the companion keys of a space or constraint switch. False when no tracked key is at InTime.
	 */
	virtual bool IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const = 0;

	/** Replaces the selection with the key at InTime on each tracked curve that has one, and records it as the walk's own */
	virtual void SelectTrackedKeysAt(FFrameNumber InTime) = 0;

	/** True when the selection is exactly the one last recorded */
	virtual bool IsSelectionUnchanged() const = 0;
};

/**
 * The pickwalk rules, independent of where the keys live. A walk remembers the curves of the selection it started from,
 * so a curve without a key at one step is still walked at the next. It continues for as long as the selection stays the
 * one it made, at the time it made it; any other selection, or a selected key moved to another time, starts a fresh walk.
 */
class FKeyPickwalk
{
public:
	/**
	 * Runs one press. The Curve Editor's selection is walked before the Sequencer's; a selection of only keys that key
	 * navigation skips is walked from their time; with neither, the curves the Curve Editor shows are walked from the
	 * playhead. Returns the time to move the playhead to, or unset when the press does nothing.
	 */
	TOptional<FFrameNumber> Step(IKeyPickwalkSource& InCurveEditor, IKeyPickwalkSource& InSequencer, FFrameTime InPlayhead, EKeyPickwalkDirection InDirection);

	/**
	 * Call after moving the playhead to the time Step returned, with where it ended up. That can be off the key, as when a
	 * frame-locked sequence floors the playhead to a display frame; the next press still counts it as on the key.
	 */
	void SetLandedPlayhead(FFrameTime InPlayhead);

private:
	/** Steps InSource's tracked curves from InFrom and selects what is there. The walk moves to InSource only when a time is found. */
	TOptional<FFrameNumber> StepFrom(IKeyPickwalkSource& InSource, FFrameNumber InFrom, EKeyPickwalkDirection InDirection);

	/** The source the current walk runs on, or null when there is no walk */
	IKeyPickwalkSource* ActiveSource = nullptr;

	/** The loop range of the current walk, set when its starting selection spanned more than one time */
	TOptional<TRange<FFrameNumber>> LoopRange;

	/** The time the current walk is on */
	FFrameNumber CurrentTime;

	/** Where the playhead landed when it last moved to CurrentTime, unset until it has */
	TOptional<FFrameTime> LandedPlayhead;
};

} // namespace UE::Sequencer
