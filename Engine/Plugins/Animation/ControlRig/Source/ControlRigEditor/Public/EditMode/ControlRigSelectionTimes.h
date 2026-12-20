// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Delegates/Delegate.h"
#include "Misc/FrameNumber.h"
#include "UObject/NameTypes.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class UControlRig;

namespace UE::ControlRigEditor
{

/**
 * The frames selected controls are selected at. A selected control with no frames here is selected at the
 * current time. Frames are in the tick resolution of the sequence that animates the control.
 */
class FControlRigSelectionTimes
{
public:
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnChanged, const UControlRig* /*ControlRig*/, FName /*ControlName*/);

	CONTROLRIGEDITOR_API static FControlRigSelectionTimes& Get();

	/** Sets the frames a control is selected at; no frames selects it at the current time. */
	CONTROLRIGEDITOR_API void SetTimes(const UControlRig* InControlRig, FName InControlName, TConstArrayView<FFrameNumber> InFrames);

	/**
	 * The frames a control is selected at; empty when it is selected at the current time.
	 * An animatable control without a shape (an animation channel or a bool control) that has no frames of its own
	 * has the frames of its parent control, or of a control that hosts it.
	 */
	CONTROLRIGEDITOR_API TConstArrayView<FFrameNumber> GetTimes(const UControlRig* InControlRig, FName InControlName) const;

	/** Whether a control is selected at frames other than the current time. */
	CONTROLRIGEDITOR_API bool HasTimes(const UControlRig* InControlRig, FName InControlName) const;

	/** Whether any control of a rig is selected at frames other than the current time. */
	CONTROLRIGEDITOR_API bool HasAnyTimes(const UControlRig* InControlRig) const;

	/** Broadcast when the frames of a control change. */
	FOnChanged& OnChanged() { return OnChangedDelegate; }

private:
	TMap<TWeakObjectPtr<const UControlRig>, TMap<FName, TArray<FFrameNumber>>> TimesPerRig;
	FOnChanged OnChangedDelegate;
};

} // namespace UE::ControlRigEditor
