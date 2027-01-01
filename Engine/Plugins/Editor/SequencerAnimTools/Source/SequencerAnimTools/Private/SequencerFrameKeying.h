// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Math/Transform.h"
#include "Misc/FrameNumber.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class ISequencer;
class UControlRig;
class UMovieSceneControlRigParameterTrack;

namespace UE
{
namespace SequencerAnimTools
{

/** A control keyed at a frame to a world transform. */
struct FControlFrameEdit
{
	TWeakObjectPtr<UControlRig> ControlRig;
	FName ControlName;

	/** The frame to key, in the tick resolution of the focused sequence. */
	FFrameNumber Frame;
	FTransform NewControlWorld;

	/** The rig's track; found from the rig when null. */
	TWeakObjectPtr<UMovieSceneControlRigParameterTrack> Track;
};

/** Where StartWorld ends up when the pivot moves from PivotStart to PivotNow; rotation is kept when bKeepOrientation. */
FTransform TransformAboutPivot(const FTransform& StartWorld, const FTransform& PivotStart, const FTransform& PivotNow, bool bKeepOrientation);

/** Keys each control at its frame to the world transform, keying only the channels that change. */
void KeyControlsAtFrames(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<FControlFrameEdit> Edits);

} // namespace SequencerAnimTools
} // namespace UE
