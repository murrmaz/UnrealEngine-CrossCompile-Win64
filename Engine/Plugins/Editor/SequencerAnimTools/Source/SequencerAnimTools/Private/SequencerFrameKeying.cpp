// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SequencerFrameKeying.h"

#include "Components/SceneComponent.h"
#include "Constraints/ControlRigTransformableHandle.h"
#include "ConstraintsManager.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "ControlRig.h"
#include "ControlRigObjectBinding.h"
#include "EditMode/ControlRigEditMode.h"
#include "ISequencer.h"
#include "Math/Rotator.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/FrameRate.h"
#include "Misc/FrameTime.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneSection.h"
#include "MovieSceneSequence.h"
#include "MovieSceneToolHelpers.h"
#include "Rigs/RigHierarchy.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Templates/Tuple.h"
#include "TimePosing/TimePosingOffFrameEdit.h"
#include "Tools/EvaluateSequencerTools.h"
#include "Transform/TransformConstraintUtil.h"

namespace UE
{
namespace SequencerAnimTools
{

namespace FrameKeyingPrivate
{

// EControlRigContextChannelToKey bits for the translation/rotation/scale axes that differ between two local values.
static uint32 GetChangedChannels(const FEulerTransform& OldLocal, const FEulerTransform& NewLocal)
{
	constexpr double LocationTolerance = 1.e-3;
	constexpr double RotationTolerance = 1.e-2;
	constexpr double ScaleTolerance = 1.e-4;

	uint32 Mask = 0;
	auto AddIfChanged = [&Mask](double Difference, double Tolerance, EControlRigContextChannelToKey Channel)
	{
		if (FMath::Abs(Difference) > Tolerance)
		{
			Mask |= static_cast<uint32>(Channel);
		}
	};

	AddIfChanged(NewLocal.Location.X - OldLocal.Location.X, LocationTolerance, EControlRigContextChannelToKey::TranslationX);
	AddIfChanged(NewLocal.Location.Y - OldLocal.Location.Y, LocationTolerance, EControlRigContextChannelToKey::TranslationY);
	AddIfChanged(NewLocal.Location.Z - OldLocal.Location.Z, LocationTolerance, EControlRigContextChannelToKey::TranslationZ);

	// Rotation channels X/Y/Z are roll/pitch/yaw; compare the shortest angular difference.
	AddIfChanged(FRotator::NormalizeAxis(NewLocal.Rotation.Roll - OldLocal.Rotation.Roll), RotationTolerance, EControlRigContextChannelToKey::RotationX);
	AddIfChanged(FRotator::NormalizeAxis(NewLocal.Rotation.Pitch - OldLocal.Rotation.Pitch), RotationTolerance, EControlRigContextChannelToKey::RotationY);
	AddIfChanged(FRotator::NormalizeAxis(NewLocal.Rotation.Yaw - OldLocal.Rotation.Yaw), RotationTolerance, EControlRigContextChannelToKey::RotationZ);

	AddIfChanged(NewLocal.Scale.X - OldLocal.Scale.X, ScaleTolerance, EControlRigContextChannelToKey::ScaleX);
	AddIfChanged(NewLocal.Scale.Y - OldLocal.Scale.Y, ScaleTolerance, EControlRigContextChannelToKey::ScaleY);
	AddIfChanged(NewLocal.Scale.Z - OldLocal.Scale.Z, ScaleTolerance, EControlRigContextChannelToKey::ScaleZ);
	return Mask;
}

// The Control Rig track of the rig in the movie scene, or null.
static UMovieSceneControlRigParameterTrack* FindControlRigTrack(const UMovieScene* MovieScene, const UControlRig* ControlRig)
{
	if (!MovieScene || !ControlRig)
	{
		return nullptr;
	}
	auto FindIn = [ControlRig](const TArray<UMovieSceneTrack*>& Tracks) -> UMovieSceneControlRigParameterTrack*
	{
		for (UMovieSceneTrack* Track : Tracks)
		{
			UMovieSceneControlRigParameterTrack* ControlRigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
			if (ControlRigTrack && ControlRigTrack->GetControlRig() == ControlRig)
			{
				return ControlRigTrack;
			}
		}
		return nullptr;
	};
	for (const FMovieSceneBinding& Binding : MovieScene->GetBindings())
	{
		if (UMovieSceneControlRigParameterTrack* Track = FindIn(Binding.GetTracks()))
		{
			return Track;
		}
	}
	return FindIn(MovieScene->GetTracks());
}

// Parent depth of the edit's control, so parents are keyed before children at the same frame.
static int32 GetControlDepth(const FControlFrameEdit& Edit)
{
	const UControlRig* ControlRig = Edit.ControlRig.Get();
	const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
	return Hierarchy ? Hierarchy->GetParents(FRigElementKey(Edit.ControlName, ERigElementType::Control), true).Num() : 0;
}

// True when the control has an active parent constraint.
static bool HasActiveParentConstraint(UControlRig* ControlRig, const FName& ControlName)
{
	const FConstraintsManagerController& Controller = FConstraintsManagerController::Get(ControlRig->GetWorld());
	const uint32 ControlHash = UTransformableControlHandle::ComputeHash(ControlRig, ControlName);
	const TArray<TWeakObjectPtr<UTickableConstraint>> Constraints = Controller.GetParentConstraints(ControlHash, true);
	return Constraints.IsValidIndex(UE::TransformConstraintUtil::GetLastActiveConstraintIndex(Constraints));
}

} // namespace FrameKeyingPrivate

FTransform TransformAboutPivot(const FTransform& StartWorld, const FTransform& PivotStart, const FTransform& PivotNow, bool bKeepOrientation)
{
	FTransform Result = StartWorld * PivotStart.Inverse() * PivotNow;
	if (bKeepOrientation)
	{
		Result.SetRotation(StartWorld.GetRotation());
	}
	Result.SetScale3D(StartWorld.GetScale3D());
	return Result;
}

void KeyControlsAtFrames(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<FControlFrameEdit> Edits)
{
	if (!Sequencer.IsValid() || Edits.Num() == 0)
	{
		return;
	}

	TArray<FControlFrameEdit> SortedEdits(Edits.GetData(), Edits.Num());
	SortedEdits.Sort([](const FControlFrameEdit& A, const FControlFrameEdit& B)
		{
			if (A.Frame != B.Frame)
			{
				return A.Frame < B.Frame;
			}
			return FrameKeyingPrivate::GetControlDepth(A) < FrameKeyingPrivate::GetControlDepth(B);
		});

	const UMovieSceneSequence* FocusedSequence = Sequencer->GetFocusedMovieSceneSequence();
	const UMovieScene* MovieScene = FocusedSequence ? FocusedSequence->GetMovieScene() : nullptr;
	const FFrameRate TickResolution = Sequencer->GetFocusedTickResolution();
	{
		// Time Posing opt-in: spreads a single-frame edit when this block closes, before ForceEvaluate.
		TArray<FFrameNumber> EditFrames;
		for (const FControlFrameEdit& Edit : SortedEdits)
		{
			EditFrames.Add(Edit.Frame);
		}
		const UE::AIE::TimePosing::FTimePosingOffFrameEditScope TimePosingScope(Sequencer, EditFrames);

		const FControlRigEditMode::FTurnOffPosePoseUpdate TurnOff;
		const FAllSpawnableRestoreState SpawnableRestoreState(Sequencer->GetSharedPlaybackState().ToSharedPtr());

		// Rigs already evaluated at the frame being keyed; later edits re-run the rig so parent changes apply.
		TSet<UControlRig*> RigsAtFrame;
		// Channels keyed so far on each control, at earlier frames.
		TMap<TPair<UControlRig*, FName>, uint32> KeyedChannels;
		bool bHasEditFrame = false;
		FFrameNumber CurrentEditFrame;

		for (const FControlFrameEdit& Edit : SortedEdits)
		{
			UControlRig* ControlRig = Edit.ControlRig.Get();
			FRigControlElement* ControlElement = ControlRig ? ControlRig->FindControl(Edit.ControlName) : nullptr;
			URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
			if (!ControlElement || !Hierarchy)
			{
				continue;
			}

			// Pose the rig (and the world) at the edit's frame.
			if (!bHasEditFrame || CurrentEditFrame != Edit.Frame)
			{
				bHasEditFrame = true;
				CurrentEditFrame = Edit.Frame;
				RigsAtFrame.Reset();
			}
			if (!RigsAtFrame.Contains(ControlRig))
			{
				UE::AIE::FEvalHelpers::EvaluateControlRigAtFrame(Sequencer.Get(), ControlRig, Edit.Frame, /*bDoubleEvaluate*/ true);
				RigsAtFrame.Add(ControlRig);
			}
			else
			{
				ControlRig->Evaluate_AnyThread();
			}

			// World -> rig global, relative to the bound component at this frame.
			const TSharedPtr<IControlRigObjectBinding> ObjectBinding = ControlRig->GetObjectBinding();
			const USceneComponent* BoundComponent = ObjectBinding.IsValid() ? Cast<USceneComponent>(ObjectBinding->GetBoundObject()) : nullptr;
			const FTransform ComponentWorld = BoundComponent ? BoundComponent->GetComponentTransform() : FTransform::Identity;
			const FTransform NewGlobal = Edit.NewControlWorld.GetRelativeTransform(ComponentWorld);

			// Key only the channels whose local value changes.
			const FControlSettingsTopology& ControlSettings = Hierarchy->GetControlSettingsTopology(ControlElement);
			const FEulerTransform OldLocal(ControlRig->GetControlValue(Edit.ControlName).GetAsTransform(ControlSettings.ControlType, ControlSettings.PrimaryAxis));
			const FEulerTransform NewLocal(ControlRig->GetControlValueFromGlobalTransform(Edit.ControlName, NewGlobal, ERigTransformType::CurrentGlobal)
				.GetAsTransform(ControlSettings.ControlType, ControlSettings.PrimaryAxis));
			uint32 KeyMask = FrameKeyingPrivate::GetChangedChannels(OldLocal, NewLocal);

			// A control keyed at an earlier frame is keyed on those channels at this frame too.
			uint32& ControlKeyedChannels = KeyedChannels.FindOrAdd(TPair<UControlRig*, FName>(ControlRig, Edit.ControlName), 0);
			KeyMask |= ControlKeyedChannels;
			if (KeyMask == 0)
			{
				continue;
			}
			ControlKeyedChannels = KeyMask;

			// The value in constraint space is keyed on all transform channels.
			if (FrameKeyingPrivate::HasActiveParentConstraint(ControlRig, Edit.ControlName))
			{
				KeyMask = static_cast<uint32>(EControlRigContextChannelToKey::AllTransform);
			}

			UMovieSceneControlRigParameterTrack* Track = Edit.Track.Get();
			if (!Track)
			{
				Track = FrameKeyingPrivate::FindControlRigTrack(MovieScene, ControlRig);
			}
			if (Track)
			{
				if (UMovieSceneSection* Section = Track->GetSectionToKey(Edit.ControlName))
				{
					Section->Modify();
				}
			}

			FRigControlModifiedContext Context;
			Context.SetKey = EControlRigSetKey::Always;
			Context.LocalTime = TickResolution.AsSeconds(FFrameTime(Edit.Frame));
			Context.KeyMask = KeyMask;
			UE::AIE::FSetTransformHelpers::SetControlGlobalTransform(NewGlobal, ControlRig, ControlElement, Context);
		}
	}

	// Back to the current time.
	Sequencer->ForceEvaluate();
}

} // namespace SequencerAnimTools
} // namespace UE
