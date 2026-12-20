// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "CoreTypes.h"
#include "CurveEditorTypes.h"
#include "Curves/KeyHandle.h"
#include "KeyPickwalk/KeyPickwalk.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameTime.h"
#include "Misc/Optional.h"
#include "MVVM/Selection/ChannelOwnerIdentity.h"
#include "MVVM/ViewModelPtr.h"
#include "Templates/SharedPointer.h"

class FCurveEditor;
class FCurveModel;
class FSequencer;
class ISequencer;

namespace UE::Sequencer
{

class FChannelModel;

/*
 * Both sources remember curves by FChannelOwnerIdentity rather than by channel model or curve model id, because Sequencer
 * recreates those whenever its tree or curve tree is rebuilt. Each press resolves the identities to the current models.
 */

/** Walks Sequencer's key selection: the track area's, or the simplified view's while Sequencer is in it */
class FSequencerKeyPickwalkSource final : public IKeyPickwalkSource
{
public:
	explicit FSequencerKeyPickwalkSource(TWeakPtr<FSequencer> InWeakSequencer);

	//~ Begin IKeyPickwalkSource interface
	virtual bool IsAvailable() const override;
	virtual void GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const override;
	virtual void TrackSelectedCurves() override;
	virtual void TrackShownCurves() override;
	virtual void GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const override;
	virtual bool IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const override;
	virtual void SelectTrackedKeysAt(FFrameNumber InTime) override;
	virtual bool IsSelectionUnchanged() const override;
	//~ End IKeyPickwalkSource interface

private:
	/** The current channel models of the tracked channels, found in one pass over the tree. Channels that are gone are left out. */
	TArray<TViewModelPtr<FChannelModel>> GetTrackedChannels(const FSequencer& InSequencer) const;

	TWeakPtr<FSequencer> WeakSequencer;

	/** The channels the walk steps along */
	TSet<FChannelOwnerIdentity> TrackedChannels;

	/** The key selection the walk last made or started from */
	TSet<FKeyHandle> RecordedSelection;
};

/** Walks the selection of Sequencer's Curve Editor, which can only be walked while it is open */
class FCurveEditorKeyPickwalkSource final : public IKeyPickwalkSource
{
public:
	explicit FCurveEditorKeyPickwalkSource(TWeakPtr<ISequencer> InWeakSequencer);

	//~ Begin IKeyPickwalkSource interface
	virtual bool IsAvailable() const override;
	virtual void GetSelectedKeyTimes(EKeyPickwalkDirection InDirection, TArray<FFrameNumber>& OutTimes, TArray<FFrameNumber>& OutExemptTimes) const override;
	virtual void TrackSelectedCurves() override;
	virtual void TrackShownCurves() override;
	virtual void GetTrackedKeyTimes(TArray<FFrameNumber>& OutTimes) const override;
	virtual bool IsExemptTime(FFrameNumber InTime, EKeyPickwalkDirection InDirection) const override;
	virtual void SelectTrackedKeysAt(FFrameNumber InTime) override;
	virtual bool IsSelectionUnchanged() const override;
	//~ End IKeyPickwalkSource interface

private:
	/** The Sequencer's Curve Editor when it exists and is open, else null */
	TSharedPtr<FCurveEditor> GetOpenCurveEditor() const;

	/** The ids of the tracked curves the Curve Editor still has, found in one pass over its curves */
	TArray<FCurveModelID> GetTrackedCurveIDs(const FCurveEditor& InCurveEditor) const;

	/**
	 * Fills OutHandles with every key of InCurve and OutTimes with their times in ticks of the focused sequence, as Sequencer
	 * shows them: an offset channel's curve holds its keys without the offset
	 */
	void GetCurveKeys(const FCurveModel& InCurve, TArray<FKeyHandle>& OutHandles, TArray<FFrameNumber>& OutTimes) const;

	/** Every key handle selected in InCurveEditor */
	static TSet<FKeyHandle> GetSelectedHandles(const FCurveEditor& InCurveEditor);

	TWeakPtr<ISequencer> WeakSequencer;

	/** The curves the walk steps along */
	TSet<FChannelOwnerIdentity> TrackedCurves;

	/** The key selection the walk last made or started from */
	TSet<FKeyHandle> RecordedSelection;
};

/** One Sequencer's key pickwalk: the rules and its two sources, kept across presses */
class FSequencerKeyPickwalk
{
public:
	explicit FSequencerKeyPickwalk(TWeakPtr<FSequencer> InWeakSequencer);

	/** Runs one press. Returns the time to move the playhead to, or unset when the press does nothing. */
	TOptional<FFrameNumber> Step(FFrameTime InPlayhead, EKeyPickwalkDirection InDirection);

	/** Call after moving the playhead to the time Step returned, with where it ended up; see FKeyPickwalk::SetLandedPlayhead */
	void SetLandedPlayhead(FFrameTime InPlayhead);

private:
	FCurveEditorKeyPickwalkSource CurveEditorSource;
	FSequencerKeyPickwalkSource SequencerSource;
	FKeyPickwalk Walk;
};

} // namespace UE::Sequencer
