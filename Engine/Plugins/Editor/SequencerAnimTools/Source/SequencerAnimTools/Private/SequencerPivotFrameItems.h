// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "SequencerAnimEditPivotTool.h"
#include "Templates/SharedPointer.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class ISequencer;
class UControlRig;
class ULevelSequence;

namespace UE
{
namespace SequencerAnimTools
{

class FSequencerTrailHierarchy;

/**
 * The controls selected at ghost frames and the controls and actors of the selected trail keys, one item per frame,
 * sorted by frame. Transforms are not read.
 */
void GatherPivotFrameTargets(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs, TArray<FPivotFrameItem>& OutItems);

/**
 * Reads the items' world transforms at their frames. An item with a ghost reads the ghost cache when the cache is current.
 * The sequence is evaluated for the remaining ghost items with bEvaluateGhostItems, and for the other items with bEvaluateOtherItems.
 */
void ReadPivotFrameTransforms(const TSharedPtr<ISequencer>& Sequencer, ULevelSequence* LevelSequence, TArrayView<FPivotFrameItem> Items,
	bool bEvaluateGhostItems, bool bEvaluateOtherItems);

/** GatherPivotFrameTargets, then every item's world transform at its frame. */
void GatherPivotFrameItems(const TSharedPtr<ISequencer>& Sequencer, ULevelSequence* LevelSequence, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs,
	TArray<FPivotFrameItem>& OutItems);

/** True when a control is selected at a ghost frame or a trail key of a control or actor is selected. */
bool HasPivotFrameSelection(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs);

/** True when the pivot moves a selected trail key of the hierarchy: a key of a transform control or of an actor's root component. */
bool HasPivotTrailKeyTargets(const FSequencerTrailHierarchy& Hierarchy);

/** True when both lists hold the same controls and actors at the same frames, in the same order. */
bool HaveSamePivotFrameTargets(TConstArrayView<FPivotFrameItem> A, TConstArrayView<FPivotFrameItem> B);

} // namespace SequencerAnimTools
} // namespace UE
