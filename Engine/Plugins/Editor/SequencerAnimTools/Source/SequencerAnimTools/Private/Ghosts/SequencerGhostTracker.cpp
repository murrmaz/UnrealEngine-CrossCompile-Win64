// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostTracker.h"

#include "Algo/BinarySearch.h"
#include "AnimationGhostingSettings.h"
#include "AnimationGhostingSubsystem.h"
#include "Channels/MovieSceneByteChannel.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneIntegerChannel.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "ControlRig.h"
#include "ControlRigGizmoActor.h"
#include "ControlRigGizmoLibrary.h"
#include "ControlRigObjectBinding.h"
#include "EditMode/ControlRigEditMode.h"
#include "EditMode/ControlRigSelectionTimes.h"
#include "Editor.h"
#include "EditorModeManager.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"
#include "GameFramework/Actor.h"
#include "GhostMeshProvider.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "ISequencer.h"
#include "LevelEditorViewport.h"
#include "Misc/Crc.h"
#include "MovieScene.h"
#include "MovieSceneSequence.h"
#include "MovieSceneToolHelpers.h"
#include "ReferenceSkeleton.h"
#include "Rigs/RigHierarchy.h"
#include "SceneView.h"
#include "Sequencer/ControlRigSequencerHelpers.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "HAL/IConsoleManager.h"
#include "TimePosing/TimePosingColor.h"
#include "TimePosing/TimePosingData.h"
#include "TimePosing/TimePosingOffFrameEdit.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieScenePropertyTrack.h"
#include "UnrealClient.h"

namespace UE
{
namespace SequencerAnimTools
{

namespace GhostTrackerPrivate
{

static int32 GTimePosingGhostOpacityMode = 1;
static FAutoConsoleVariableRef CVarTimePosingGhostOpacityMode(
	TEXT("TimePosing.GhostOpacityMode"),
	GTimePosingGhostOpacityMode,
	TEXT("How the Time Posing weight affects ghost opacity in the Time Posing color mode, inside the window. ")
	TEXT("0: no effect. 1: multiply the Starting/End Opacity fade by the weight (default). 2: replace the distance fade with the weight (weight 1 = Starting Opacity, 0 = End Opacity)."));

// The active level viewport's view, for turning screen pixels into world offsets.
struct FExpandView
{
	FMatrix WorldToClip = FMatrix::Identity;
	FVector Right = FVector::ZeroVector;

	// World units per screen pixel at a clip-space W of 1.
	double UnitsPerPixel = 0.0;

	// Hash of the view; never 0.
	uint32 Hash = 0;
};

static bool GetExpandView(FExpandView& OutView)
{
	FLevelEditorViewportClient* ViewportClient = GCurrentLevelEditingViewportClient;
	if (!ViewportClient || !ViewportClient->Viewport || ViewportClient->Viewport->GetSizeXY().X <= 0 || ViewportClient->Viewport->GetSizeXY().Y <= 0)
	{
		return false;
	}

	FSceneViewFamilyContext ViewFamily(FSceneViewFamily::ConstructionValues(ViewportClient->Viewport, ViewportClient->GetScene(), ViewportClient->EngineShowFlags)
		.SetRealtimeUpdate(ViewportClient->IsRealtime()));
	// The view is deleted with the view family.
	const FSceneView* View = ViewportClient->CalcSceneView(&ViewFamily);
	if (!View)
	{
		return false;
	}

	const int32 Width = View->UnscaledViewRect.Width();
	const double ProjectionScaleX = View->ViewMatrices.GetViewToClip().M[0][0];
	if (Width <= 0 || FMath::IsNearlyZero(ProjectionScaleX))
	{
		return false;
	}

	OutView.WorldToClip = View->ViewMatrices.GetWorldToClip();
	OutView.Right = View->GetViewRight();
	OutView.UnitsPerPixel = 2.0 / (ProjectionScaleX * Width);
	const uint32 Hash = HashCombine(FCrc::MemCrc32(&OutView.WorldToClip, sizeof(FMatrix)), GetTypeHash(Width));
	OutView.Hash = Hash == 0 ? 1 : Hash;
	return true;
}

// Center of the bone positions of a local-space pose, in component space. InOutScratch holds the component-space bone transforms.
static FVector GetPoseCenter(const FReferenceSkeleton& RefSkeleton, TConstArrayView<FTransform> BoneSpaceTransforms, TArray<FTransform>& InOutScratch)
{
	const int32 NumBones = FMath::Min(RefSkeleton.GetNum(), BoneSpaceTransforms.Num());
	InOutScratch.Reset(NumBones);
	FBox Bounds(ForceInit);
	for (int32 BoneIndex = 0; BoneIndex < NumBones; ++BoneIndex)
	{
		const int32 ParentIndex = RefSkeleton.GetParentIndex(BoneIndex);
		const FTransform ComponentSpaceTransform = InOutScratch.IsValidIndex(ParentIndex)
			? BoneSpaceTransforms[BoneIndex] * InOutScratch[ParentIndex]
			: BoneSpaceTransforms[BoneIndex];
		Bounds += ComponentSpaceTransform.GetLocation();
		InOutScratch.Add(ComponentSpaceTransform);
	}
	return Bounds.IsValid ? Bounds.GetCenter() : FVector::ZeroVector;
}

// Display frames between two ghost frames above which they are evaluated in separate runs.
constexpr int32 MaxFrameRunGap = 32;

// Outline bit (0..NumBits-1) of each sorted ghost frame: frames outside the Time Posing window before and after the
// current frame, in each falloff and in the center take separate bits, and each part splits into runs over the spare bits.
static TMap<FFrameNumber, int32> GetTimePosingOutlineBits(const UTimePosingData& TimePosingData, TConstArrayView<FFrameNumber> SortedFrames, const FFrameNumber& CurrentFrame, int32 NumBits)
{
	auto GetPart = [&TimePosingData, &CurrentFrame](const FFrameNumber& Frame)
	{
		if (!TimePosingData.ComputeWeight(Frame).IsSet())
		{
			const int32 Zone = Frame < TimePosingData.MiddleLeft ? 0 : 4;
			return Zone * 2 + (Frame > CurrentFrame ? 1 : 0);
		}
		const int32 Zone = Frame < TimePosingData.MiddleLeft ? 1 : (Frame > TimePosingData.MiddleRight ? 3 : 2);
		return Zone * 2;
	};

	// Runs of frames in the same part, in frame order.
	struct FPartRun
	{
		int32 Part = 0;
		int32 FirstFrame = 0;
		int32 NumFrames = 0;
		int32 NumBits = 1;
	};
	TArray<FPartRun, TInlineAllocator<8>> Runs;
	for (int32 Index = 0; Index < SortedFrames.Num(); ++Index)
	{
		const int32 Part = GetPart(SortedFrames[Index]);
		if (Runs.Num() == 0 || Runs.Last().Part != Part)
		{
			FPartRun& Run = Runs.AddDefaulted_GetRef();
			Run.Part = Part;
			Run.FirstFrame = Index;
		}
		++Runs.Last().NumFrames;
	}

	// Each run takes one bit; spare bits go one at a time to the run with the most frames per bit.
	for (int32 NumSpare = NumBits - Runs.Num(); NumSpare > 0; --NumSpare)
	{
		FPartRun* Best = nullptr;
		for (FPartRun& Run : Runs)
		{
			if (Run.NumFrames > Run.NumBits && (!Best || Run.NumFrames * Best->NumBits > Best->NumFrames * Run.NumBits))
			{
				Best = &Run;
			}
		}
		if (!Best)
		{
			break;
		}
		++Best->NumBits;
	}

	TMap<FFrameNumber, int32> FrameBits;
	FrameBits.Reserve(SortedFrames.Num());
	int32 FirstBit = 0;
	for (const FPartRun& Run : Runs)
	{
		for (int32 Index = 0; Index < Run.NumFrames; ++Index)
		{
			const int32 Bit = FirstBit + (Index * Run.NumBits) / Run.NumFrames;
			FrameBits.Add(SortedFrames[Run.FirstFrame + Index], Bit % FMath::Max(1, NumBits));
		}
		FirstBit += Run.NumBits;
	}
	return FrameBits;
}

static int32 GetTimePosingGhostOpacityMode()
{
	return FMath::Clamp(GTimePosingGhostOpacityMode, 0, 2);
}

// Snaps the sequencer's local time to the display-rate frame grid, in ticks.
static FFrameNumber GetSnappedCurrentFrame(ISequencer& Sequencer, FFrameNumber& OutTicksPerDisplayFrame)
{
	const FFrameRate DisplayRate = Sequencer.GetFocusedDisplayRate();
	const FFrameRate TickResolution = Sequencer.GetFocusedTickResolution();
	OutTicksPerDisplayFrame = FFrameRate::TransformTime(FFrameTime(FFrameNumber(1)), DisplayRate, TickResolution).RoundToFrame();

	const FFrameTime CurrentTime = Sequencer.GetLocalTime().Time;
	const FFrameNumber DisplayFrame = FFrameRate::TransformTime(CurrentTime, TickResolution, DisplayRate).RoundToFrame();
	return FFrameRate::TransformTime(FFrameTime(DisplayFrame), DisplayRate, TickResolution).RoundToFrame();
}

template<typename ChannelType>
static void GatherChannelKeyTimes(TArrayView<ChannelType*> Channels, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes)
{
	for (ChannelType* Channel : Channels)
	{
		if (!Channel)
		{
			continue;
		}
		for (const FFrameNumber& Time : Channel->GetTimes())
		{
			if (Time >= RangeStart && Time <= RangeEnd)
			{
				OutTimes.Add(Time);
			}
		}
	}
}

// The component's materials (overrides included), one per material slot.
static TArray<TWeakObjectPtr<UMaterialInterface>> GetComponentMaterials(const UMeshComponent* Component)
{
	TArray<TWeakObjectPtr<UMaterialInterface>> Materials;
	const int32 NumMaterials = Component->GetNumMaterials();
	Materials.Reserve(NumMaterials);
	for (int32 MaterialIndex = 0; MaterialIndex < NumMaterials; ++MaterialIndex)
	{
		Materials.Add(Component->GetMaterial(MaterialIndex));
	}
	return Materials;
}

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

// True if the control's shape is visible: the live shape actor's state, else the rig's visibility settings.
static bool IsControlVisible(UControlRig* ControlRig, const FName& ControlName)
{
	URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
	FRigControlElement* ControlElement = ControlRig ? ControlRig->FindControl(ControlName) : nullptr;
	if (!Hierarchy || !ControlElement)
	{
		return false;
	}

	if (const FControlRigEditMode* EditMode = static_cast<FControlRigEditMode*>(GLevelEditorModeTools().GetActiveMode(FControlRigEditMode::ModeName)))
	{
		if (const AControlRigShapeActor* ShapeActor = EditMode->GetControlShapeFromControlName(ControlRig, ControlName))
		{
			return !ShapeActor->IsTemporarilyHiddenInEditor();
		}
	}

	const FControlSettingsTopology& Topology = Hierarchy->GetControlSettingsTopology(ControlElement);
	return ControlRig->GetControlsVisible() && Hierarchy->GetControlSettingsShapeData(ControlElement).IsVisible(Topology);
}

} // namespace GhostTrackerPrivate

FSequencerGhostTracker::FSequencerGhostTracker(TWeakPtr<ISequencer> InWeakSequencer)
	: WeakSequencer(InWeakSequencer)
{
	if (GEditor)
	{
		if (UAnimationGhostingSubsystem* Subsystem = GEditor->GetEditorSubsystem<UAnimationGhostingSubsystem>())
		{
			ClientId = Subsystem->RegisterClient("SequencerGhosts");
		}
	}

	if (TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin())
	{
		OnMovieSceneDataChangedHandle = Sequencer->OnMovieSceneDataChanged().AddRaw(this, &FSequencerGhostTracker::OnMovieSceneDataChanged);
		OnSelectionChangedHandle = Sequencer->GetSelectionChangedObjectGuids().AddRaw(this, &FSequencerGhostTracker::OnSequencerSelectionChanged);
		OnActivateSequenceHandle = Sequencer->OnActivateSequence().AddRaw(this, &FSequencerGhostTracker::OnActivateSequence);
	}

	OnObjectsReplacedHandle = FCoreUObjectDelegates::OnObjectsReplaced.AddRaw(this, &FSequencerGhostTracker::OnObjectsReplaced);
	if (GEditor)
	{
		OnActorMovedHandle = GEditor->OnActorMoved().AddRaw(this, &FSequencerGhostTracker::OnActorMoved);
		OnActorsMovedHandle = GEditor->OnActorsMoved().AddRaw(this, &FSequencerGhostTracker::OnActorsMoved);
	}

	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	OnGhostOptionChangedHandle = Options->OnGhostPropertyChanged.AddRaw(this, &FSequencerGhostTracker::OnGhostOptionChanged);
	OnPinSelectionHandle = Options->OnPinSelection.AddRaw(this, &FSequencerGhostTracker::OnPinSelection);
	OnUnPinSelectionHandle = Options->OnUnPinSelection.AddRaw(this, &FSequencerGhostTracker::OnUnPinSelection);
	OnDeletePinnedHandle = Options->OnDeletePinned.AddRaw(this, &FSequencerGhostTracker::OnDeletePinned);
	OnDeleteAllPinnedHandle = Options->OnDeleteAllPinned.AddRaw(this, &FSequencerGhostTracker::OnDeleteAllPinned);
}

FSequencerGhostTracker::~FSequencerGhostTracker()
{
	UnbindAllDelegates();
	ClearGhosts();

	if (UObjectInitialized() && GEditor && ClientId.IsValid())
	{
		if (UAnimationGhostingSubsystem* Subsystem = GEditor->GetEditorSubsystem<UAnimationGhostingSubsystem>())
		{
			Subsystem->UnregisterClient(ClientId);
		}
	}
}

void FSequencerGhostTracker::UnbindAllDelegates()
{
	if (TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin())
	{
		Sequencer->OnMovieSceneDataChanged().Remove(OnMovieSceneDataChangedHandle);
		Sequencer->GetSelectionChangedObjectGuids().Remove(OnSelectionChangedHandle);
		Sequencer->OnActivateSequence().Remove(OnActivateSequenceHandle);
	}
	OnMovieSceneDataChangedHandle.Reset();
	OnSelectionChangedHandle.Reset();
	OnActivateSequenceHandle.Reset();

	FCoreUObjectDelegates::OnObjectsReplaced.Remove(OnObjectsReplacedHandle);
	OnObjectsReplacedHandle.Reset();

	if (GEditor)
	{
		GEditor->OnActorMoved().Remove(OnActorMovedHandle);
		GEditor->OnActorsMoved().Remove(OnActorsMovedHandle);
	}
	OnActorMovedHandle.Reset();
	OnActorsMovedHandle.Reset();

	if (USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions())
	{
		Options->OnGhostPropertyChanged.Remove(OnGhostOptionChangedHandle);
		Options->OnPinSelection.Remove(OnPinSelectionHandle);
		Options->OnUnPinSelection.Remove(OnUnPinSelectionHandle);
		Options->OnDeletePinned.Remove(OnDeletePinnedHandle);
		Options->OnDeleteAllPinned.Remove(OnDeleteAllPinnedHandle);
	}

	for (const TPair<TWeakObjectPtr<UControlRig>, FDelegateHandle>& Pair : ControlSelectedHandles)
	{
		if (UControlRig* ControlRig = Pair.Key.Get())
		{
			ControlRig->ControlSelected().Remove(Pair.Value);
		}
	}
	ControlSelectedHandles.Reset();
}

void FSequencerGhostTracker::UpdateIfDirty()
{
	TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		ClearGhosts();
		return;
	}

	FFrameNumber TicksPerDisplayFrame;
	const FFrameNumber CurrentFrame = GhostTrackerPrivate::GetSnappedCurrentFrame(*Sequencer, TicksPerDisplayFrame);
	if (CurrentFrame != LastEvaluatedFrame)
	{
		bFramesDirty = true;
	}

	// Invalidates the cache when the focused movie scene signature differs from the cached one.
	UMovieSceneSequence* FocusedSequence = Sequencer->GetFocusedMovieSceneSequence();
	UMovieScene* MovieScene = FocusedSequence ? FocusedSequence->GetMovieScene() : nullptr;
	if (MovieScene && MovieScene->GetSignature() != FrameCacheSignature)
	{
		InvalidateFrameCache();
	}

	// Time Posing color mode: re-composes the ghosts when the Time Posing window or colors change.
	const bool bTimePosingColors = AnySettings([](const FSequencerGhostSettings& Settings)
		{
			return Settings.ColorMode == EGhostColorMode::TimePosing;
		});
	const uint32 TimePosingColorHash = bTimePosingColors
		? HashCombine(UE::AIE::TimePosing::GetTimePosingColorHash(Sequencer), GetTypeHash(GhostTrackerPrivate::GetTimePosingGhostOpacityMode())) : 0;
	if (TimePosingColorHash != LastTimePosingColorHash)
	{
		LastTimePosingColorHash = TimePosingColorHash;
		bFramesDirty = true;
	}

	// Re-composes the ghosts when any control item's visibility changed.
	TArray<bool> ControlVisibility;
	ControlVisibility.Reserve(GhostedControls.Num());
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		ControlVisibility.Add(GhostTrackerPrivate::IsControlVisible(Pair.Value.ControlRig.Get(), Pair.Value.ControlName));
	}
	if (ControlVisibility != LastControlVisibility)
	{
		LastControlVisibility = MoveTemp(ControlVisibility);
		bFramesDirty = true;
	}

	// Re-composes the ghosts when marks are added, removed or moved in the mark timing mode.
	uint32 MarkedFramesHash = 0;
	const bool bUsesMarks = AnySettings([](const FSequencerGhostSettings& Settings)
		{
			return Settings.GhostTiming == EGhostTiming::OnMarks;
		});
	if (bUsesMarks)
	{
		const TArray<FMovieSceneMarkedFrame> MarkedFrames = Sequencer->GetMarkedFrames();
		MarkedFramesHash = GetTypeHash(MarkedFrames.Num());
		for (const FMovieSceneMarkedFrame& Mark : MarkedFrames)
		{
			MarkedFramesHash = HashCombine(MarkedFramesHash, HashCombine(GetTypeHash(Mark.GetStartFrame()), GetTypeHash(Mark.GetEndFrame())));
		}
	}
	if (MarkedFramesHash != LastMarkedFramesHash)
	{
		LastMarkedFramesHash = MarkedFramesHash;
		bFramesDirty = true;
	}

	if (!bFramesDirty && !bItemsDirty)
	{
		// Screen Space Expand: moves the ghosts again when the viewport's view changes.
		GhostTrackerPrivate::FExpandView ExpandView;
		if (bHasExpandedGhosts && GhostTrackerPrivate::GetExpandView(ExpandView) && ExpandView.Hash != LastExpandViewHash)
		{
			// The viewport draws again with the moved ghosts.
			ResubmitCachedGhosts();
			if (GCurrentLevelEditingViewportClient)
			{
				GCurrentLevelEditingViewportClient->Invalidate();
			}
		}
		return;
	}

	if (bItemsDirty)
	{
		RefreshTrackedItems();
	}

	Evaluate();

	// Signature read after Evaluate, excluding changes made by the ghost evaluation.
	FrameCacheSignature = MovieScene ? MovieScene->GetSignature() : FGuid();

	bFramesDirty = false;
	bItemsDirty = false;
}

void FSequencerGhostTracker::ResubmitCachedGhosts()
{
	if (CachedGhosts.Num() > 0)
	{
		SubmitGhosts();
	}
}

void FSequencerGhostTracker::SavePinnedItems(TArray<FSavedGhostPin>& OutPins) const
{
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		if (Pair.Value.bPinned)
		{
			FSavedGhostPin& Pin = OutPins.AddDefaulted_GetRef();
			Pin.Type = FSavedGhostPin::EType::Control;
			Pin.ControlRig = Pair.Value.ControlRig;
			Pin.ControlName = Pair.Value.ControlName;
			Pin.ControlTrack = Pair.Value.Track;
			Pin.Settings = Pair.Value.PinnedSettings;
		}
	}
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		if (Pair.Value.bPinned)
		{
			FSavedGhostPin& Pin = OutPins.AddDefaulted_GetRef();
			Pin.Type = FSavedGhostPin::EType::Object;
			Pin.Actor = Pair.Value.Actor;
			Pin.ObjectTrack = Pair.Value.Track;
			Pin.Settings = Pair.Value.PinnedSettings;
		}
	}
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		if (Pair.Value.bPinned)
		{
			FSavedGhostPin& Pin = OutPins.AddDefaulted_GetRef();
			Pin.Type = FSavedGhostPin::EType::Skeletal;
			Pin.Actor = Pair.Value.Actor;
			Pin.BindingGuid = Pair.Value.BindingGuid;
			Pin.Settings = Pair.Value.PinnedSettings;
			Pin.Poses = Pair.Value.KeptPoses;
		}
	}
}

int32 FSequencerGhostTracker::RestorePinnedItems(TArray<FSavedGhostPin>& InOutPins, TArray<FGuid>* OutItems)
{
	TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	UMovieSceneSequence* Sequence = Sequencer ? Sequencer->GetFocusedMovieSceneSequence() : nullptr;
	UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
	if (!MovieScene)
	{
		return 0;
	}

	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	int32 NumRestored = 0;
	for (int32 Index = InOutPins.Num() - 1; Index >= 0; --Index)
	{
		const FSavedGhostPin& Pin = InOutPins[Index];
		FGuid Guid;
		FText DisplayName;
		TSharedPtr<const FSequencerGhostPoses> KeptPoses;
		bool bAlreadyPinned = false;
		switch (Pin.Type)
		{
		case FSavedGhostPin::EType::Control:
		{
			UControlRig* ControlRig = Pin.ControlRig.Get();
			UMovieSceneControlRigParameterTrack* Track = Pin.ControlTrack.Get();
			if (!ControlRig || !Track || Track->GetTypedOuter<UMovieScene>() != MovieScene || !ControlRig->FindControl(Pin.ControlName))
			{
				continue;
			}
			// A pin that keeps settings is always a new item.
			Guid = Pin.Settings.IsValid() ? FGuid() : FindControlItem(ControlRig, Pin.ControlName);
			if (!Guid.IsValid())
			{
				Guid = FGuid::NewGuid();
				FGhostedControl NewItem;
				NewItem.ControlRig = ControlRig;
				NewItem.ControlName = Pin.ControlName;
				NewItem.Track = Track;
				NewItem.PinnedSettings = Pin.Settings;
				NewItem.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				NewItem.DisplayName = FText::FromName(Pin.ControlName);
				GhostedControls.Add(Guid, MoveTemp(NewItem));
				BindControlRigDelegates(ControlRig);
			}
			FGhostedControl& Item = GhostedControls.FindChecked(Guid);
			bAlreadyPinned = Item.bPinned;
			Item.bPinned = true;
			DisplayName = Item.DisplayName;
			break;
		}
		case FSavedGhostPin::EType::Object:
		{
			UStaticMeshComponent* Component = Cast<UStaticMeshComponent>(Pin.Actor.Component.Get());
			UMovieSceneTrack* Track = Pin.ObjectTrack.Get();
			if (!Component || !Component->GetStaticMesh() || !Track || Track->GetTypedOuter<UMovieScene>() != MovieScene)
			{
				continue;
			}
			Guid = Pin.Settings.IsValid() ? FGuid() : FindObjectItem(Pin.Actor);
			if (!Guid.IsValid())
			{
				Guid = FGuid::NewGuid();
				FGhostedObject NewItem;
				NewItem.Actor = Pin.Actor;
				NewItem.Track = Track;
				NewItem.PinnedSettings = Pin.Settings;
				NewItem.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				NewItem.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				NewItem.DisplayName = Component->GetOwner()
					? FText::FromString(Component->GetOwner()->GetActorLabel())
					: FText::FromName(Component->GetFName());
				GhostedObjects.Add(Guid, MoveTemp(NewItem));
			}
			FGhostedObject& Item = GhostedObjects.FindChecked(Guid);
			bAlreadyPinned = Item.bPinned;
			Item.bPinned = true;
			DisplayName = Item.DisplayName;
			break;
		}
		case FSavedGhostPin::EType::Skeletal:
		{
			USkeletalMeshComponent* Component = Cast<USkeletalMeshComponent>(Pin.Actor.Component.Get());
			if (!Component || !Component->GetSkeletalMeshAsset())
			{
				continue;
			}
			// The binding must resolve to the component or its owner in this sequence.
			const TArrayView<TWeakObjectPtr<>> BoundObjects = Sequencer->FindObjectsInCurrentSequence(Pin.BindingGuid);
			if (!BoundObjects.Contains(Component) && !BoundObjects.Contains(Component->GetOwner()))
			{
				continue;
			}
			Guid = Pin.Settings.IsValid() ? FGuid() : FindSkeletalItem(Component);
			if (!Guid.IsValid())
			{
				Guid = FGuid::NewGuid();
				FGhostedSkeletal NewItem;
				NewItem.Actor = Pin.Actor;
				NewItem.BindingGuid = Pin.BindingGuid;
				NewItem.PinnedSettings = Pin.Settings;
				NewItem.KeptPoses = Pin.Settings.IsValid() ? Pin.Poses : nullptr;
				NewItem.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				NewItem.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				NewItem.DisplayName = Component->GetOwner()
					? FText::FromString(FString::Printf(TEXT("%s.%s"), *Component->GetOwner()->GetActorLabel(), *Component->GetName()))
					: FText::FromName(Component->GetFName());
				GhostedSkeletals.Add(Guid, MoveTemp(NewItem));
			}
			FGhostedSkeletal& Item = GhostedSkeletals.FindChecked(Guid);
			bAlreadyPinned = Item.bPinned;
			Item.bPinned = true;
			DisplayName = Item.DisplayName;
			KeptPoses = Item.KeptPoses;
			break;
		}
		}

		if (!bAlreadyPinned)
		{
			Options->AddPinned({ DisplayName, Guid, Pin.Settings, KeptPoses });
		}
		if (OutItems)
		{
			OutItems->Add(Guid);
		}
		InOutPins.RemoveAt(Index);
		++NumRestored;
	}

	if (NumRestored > 0)
	{
		InvalidateFrameCache();
		MarkItemsDirty();
	}
	return NumRestored;
}

FGuid FSequencerGhostTracker::PinControl(UControlRig* InControlRig, const FName& InControlName, UMovieSceneControlRigParameterTrack* InTrack,
	const TSharedPtr<const FSequencerGhostSettings>& InSettings)
{
	// Hidden controls are not pinned.
	if (!GhostTrackerPrivate::IsControlVisible(InControlRig, InControlName))
	{
		return FGuid();
	}

	TArray<FSavedGhostPin> Pins;
	FSavedGhostPin& Pin = Pins.AddDefaulted_GetRef();
	Pin.Type = FSavedGhostPin::EType::Control;
	Pin.ControlRig = InControlRig;
	Pin.ControlName = InControlName;
	Pin.ControlTrack = InTrack;
	Pin.Settings = InSettings;

	TArray<FGuid> Items;
	RestorePinnedItems(Pins, &Items);
	return Items.Num() > 0 ? Items[0] : FGuid();
}

TArray<FGuid> FSequencerGhostTracker::PinActor(AActor* InActor, UMovieSceneTrack* InTransformTrack, const FGuid& InBindingGuid,
	const TSharedPtr<const FSequencerGhostSettings>& InSettings)
{
	TArray<FGuid> Result;
	if (!InActor)
	{
		return Result;
	}

	// Static mesh components first, each pinned with the actor's transform track.
	TInlineComponentArray<UStaticMeshComponent*> StaticComponents(InActor);
	for (UStaticMeshComponent* Component : StaticComponents)
	{
		TArray<FSavedGhostPin> Pins;
		FSavedGhostPin& Pin = Pins.AddDefaulted_GetRef();
		Pin.Type = FSavedGhostPin::EType::Object;
		Pin.Actor.Actor = InActor;
		Pin.Actor.Component = Component;
		Pin.ObjectTrack = InTransformTrack;
		Pin.Settings = InSettings;
		RestorePinnedItems(Pins, &Result);
	}
	if (Result.Num() > 0)
	{
		return Result;
	}

	// Otherwise the actor's visible skeletal mesh components.
	TInlineComponentArray<USkeletalMeshComponent*> SkeletalComponents(InActor);
	for (USkeletalMeshComponent* Component : SkeletalComponents)
	{
		if (Component->IsVisible())
		{
			const FGuid Guid = PinSkeletalMesh(Component, InBindingGuid, InSettings);
			if (Guid.IsValid())
			{
				Result.Add(Guid);
			}
		}
	}
	return Result;
}

FGuid FSequencerGhostTracker::PinSkeletalMesh(USkeletalMeshComponent* InComponent, const FGuid& InBindingGuid,
	const TSharedPtr<const FSequencerGhostSettings>& InSettings, const TSharedPtr<const FSequencerGhostPoses>& InPoses)
{
	if (!InComponent)
	{
		return FGuid();
	}

	TArray<FSavedGhostPin> Pins;
	FSavedGhostPin& Pin = Pins.AddDefaulted_GetRef();
	Pin.Type = FSavedGhostPin::EType::Skeletal;
	Pin.Actor.Actor = InComponent->GetOwner();
	Pin.Actor.Component = InComponent;
	Pin.BindingGuid = InBindingGuid;
	Pin.Settings = InSettings;
	Pin.Poses = InPoses;

	TArray<FGuid> Items;
	RestorePinnedItems(Pins, &Items);
	return Items.Num() > 0 ? Items[0] : FGuid();
}

int32 FSequencerGhostTracker::KeepCurrentPoses(TConstArrayView<FGuid> InItems)
{
	// Evaluates the new items' ghost frames into the frame cache.
	UpdateIfDirty();

	int32 NumWithoutPoses = 0;
	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	for (const FGuid& ItemGuid : InItems)
	{
		FGhostedSkeletal* Item = GhostedSkeletals.Find(ItemGuid);
		if (!Item || !Item->PinnedSettings.IsValid() || Item->KeptPoses.IsValid())
		{
			continue;
		}

		TSharedRef<FSequencerGhostPoses> Poses = MakeShared<FSequencerGhostPoses>();
		if (const FGhostFrameSet* Set = FindFrameSet(Item->PinnedSettings))
		{
			for (const FFrameNumber& Frame : Set->Frames)
			{
				const FGhostFrameData* Data = FrameCache.Find(Frame);
				const FTransform* ComponentTransform = Data ? Data->Transforms.Find(ItemGuid) : nullptr;
				const TSharedRef<const TArray<FTransform>>* Pose = Data ? Data->Poses.Find(ItemGuid) : nullptr;
				if (ComponentTransform && Pose)
				{
					FSequencerGhostPose& KeptPose = Poses->Poses.Add(Frame);
					KeptPose.BoneSpaceTransforms = *Pose;
					KeptPose.ComponentTransform = *ComponentTransform;
				}
			}
		}

		// An item with no evaluated ghost frame keeps no poses and goes on following its kept settings.
		if (Poses->Poses.Num() == 0)
		{
			++NumWithoutPoses;
			continue;
		}

		Item->KeptPoses = Poses;
		if (USequencerGhostToolOptions::FPinnedGhost* PinnedGhost = Options->GetPinnedGhost(Options->GetIndexFromGuid(ItemGuid)))
		{
			PinnedGhost->KeptPoses = Poses;
		}
	}
	MarkFramesDirty();
	return NumWithoutPoses;
}

TArray<FFrameNumber> FSequencerGhostTracker::GetGhostFrames() const
{
	TSet<FFrameNumber> Frames;
	for (const UE::AnimationGhosting::FGhostInstanceDesc& Desc : CachedGhosts)
	{
		Frames.Add(Desc.Frame);
	}
	TArray<FFrameNumber> Result = Frames.Array();
	Result.Sort();
	return Result;
}

bool FSequencerGhostTracker::HasItem(const FGuid& ItemGuid) const
{
	return GhostedControls.Contains(ItemGuid) || GhostedObjects.Contains(ItemGuid) || GhostedSkeletals.Contains(ItemGuid);
}

UControlRig* FSequencerGhostTracker::GetControlItemRig(const FGuid& ItemGuid) const
{
	const FGhostedControl* Item = GhostedControls.Find(ItemGuid);
	return Item ? Item->ControlRig.Get() : nullptr;
}

FName FSequencerGhostTracker::GetControlItemName(const FGuid& ItemGuid) const
{
	const FGhostedControl* Item = GhostedControls.Find(ItemGuid);
	return Item ? Item->ControlName : FName();
}

bool FSequencerGhostTracker::IsGhostSelectable(const FGhostKey& Ghost) const
{
	return CachedGhosts.ContainsByPredicate([&Ghost](const UE::AnimationGhosting::FGhostInstanceDesc& Desc)
	{
		return Desc.OwnerId == Ghost.ItemGuid && Desc.Frame == Ghost.Frame && Desc.bSelectable;
	});
}

void FSequencerGhostTracker::SetSelectedGhosts(const TSet<FGhostKey>& InSelectedGhosts)
{
	// Only this tracker's ghosts are kept; the selection may span trackers.
	SelectedGhosts.Reset();
	HeldItems.Reset();
	for (const FGhostKey& Ghost : InSelectedGhosts)
	{
		if (HasItem(Ghost.ItemGuid))
		{
			SelectedGhosts.Add(Ghost);
			HeldItems.Add(Ghost.ItemGuid);
		}
	}
	// Re-compose (from the frame cache) to update the selection highlight.
	MarkFramesDirty();
}

void FSequencerGhostTracker::SetHoveredGhost(const FGhostKey* InGhost)
{
	TOptional<FGhostKey> NewHoveredGhost;
	TOptional<FFrameNumber> NewSkeletalFrame = HoveredSkeletalFrame;
	TWeakObjectPtr<USkeletalMeshComponent> NewSkeletalComponent = HoveredSkeletalComponent;
	if (InGhost)
	{
		if (const FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(InGhost->ItemGuid))
		{
			NewSkeletalFrame = InGhost->Frame;
			NewSkeletalComponent = Cast<USkeletalMeshComponent>(Skeletal->Actor.Component.Get());
		}
		else if (GhostedControls.Contains(InGhost->ItemGuid))
		{
			NewHoveredGhost = *InGhost;
		}
	}

	if (NewHoveredGhost != HoveredGhost || NewSkeletalFrame != HoveredSkeletalFrame || NewSkeletalComponent != HoveredSkeletalComponent)
	{
		HoveredGhost = NewHoveredGhost;
		HoveredSkeletalFrame = NewSkeletalFrame;
		HoveredSkeletalComponent = NewSkeletalComponent;
		MarkFramesDirty();
	}
}

bool FSequencerGhostTracker::GetGhostControlWorldTransform(const FGhostKey& Ghost, FTransform& OutControlWorld) const
{
	if (!GhostedControls.Contains(Ghost.ItemGuid))
	{
		return false;
	}
	const FGhostFrameData* Data = FrameCache.Find(Ghost.Frame);
	const FTransform* Transform = Data ? Data->Transforms.Find(Ghost.ItemGuid) : nullptr;
	if (!Transform)
	{
		return false;
	}
	OutControlWorld = *Transform;
	return true;
}

FVector FSequencerGhostTracker::GetGhostExpandOffset(const FGhostKey& Ghost) const
{
	const FVector* Offset = GhostExpandOffsets.Find(Ghost);
	return Offset ? *Offset : FVector::ZeroVector;
}

void FSequencerGhostTracker::PreviewGhostControlTransform(const FGhostKey& Ghost, const FTransform& NewControlWorld)
{
	const FGhostedControl* Item = GhostedControls.Find(Ghost.ItemGuid);
	UStaticMesh* ShapeStaticMesh = nullptr;
	USkeletalMesh* ShapeSkeletalMesh = nullptr;
	USkeletalMeshComponent* ShapePoseSource = nullptr;
	FTransform LocalShapeTransform;
	if (!Item || !GetControlShape(*Item, ShapeStaticMesh, ShapeSkeletalMesh, LocalShapeTransform, ShapePoseSource))
	{
		return;
	}

	FTransform GhostWorld = LocalShapeTransform * NewControlWorld;
	if (ShapePoseSource)
	{
		// A shape posed by a component moves rigidly with the control from its captured transform.
		const FGhostFrameData* Data = FrameCache.Find(Ghost.Frame);
		const FTransform* ControlWorld = Data ? Data->Transforms.Find(Ghost.ItemGuid) : nullptr;
		const FTransform* SourceWorld = Data ? Data->SourceTransforms.Find(TObjectKey<USkeletalMeshComponent>(ShapePoseSource)) : nullptr;
		if (!ControlWorld || !SourceWorld)
		{
			return;
		}
		GhostWorld = (*SourceWorld) * ControlWorld->Inverse() * NewControlWorld;
	}

	for (UE::AnimationGhosting::FGhostInstanceDesc& Desc : CachedGhosts)
	{
		if (Desc.OwnerId == Ghost.ItemGuid && Desc.Frame == Ghost.Frame)
		{
			Desc.WorldTransform = GhostWorld;
		}
	}
	SubmitGhosts();
}

void FSequencerGhostTracker::KeyGhostControls(TArrayView<const FGhostControlEdit> Edits)
{
	TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer || Edits.Num() == 0)
	{
		return;
	}

	// Parent depth of an edit's control, so parents are keyed before children at the same frame.
	auto GetControlDepth = [this](const FGhostControlEdit& Edit) -> int32
	{
		const FGhostedControl* Item = GhostedControls.Find(Edit.Ghost.ItemGuid);
		const UControlRig* ControlRig = Item ? Item->ControlRig.Get() : nullptr;
		const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
		return Hierarchy ? Hierarchy->GetParents(FRigElementKey(Item->ControlName, ERigElementType::Control), true).Num() : 0;
	};

	TArray<FGhostControlEdit> SortedEdits(Edits.GetData(), Edits.Num());
	SortedEdits.Sort([&GetControlDepth](const FGhostControlEdit& A, const FGhostControlEdit& B)
		{
			if (A.Ghost.Frame != B.Ghost.Frame)
			{
				return A.Ghost.Frame < B.Ghost.Frame;
			}
			return GetControlDepth(A) < GetControlDepth(B);
		});

	const FFrameRate TickResolution = Sequencer->GetFocusedTickResolution();
	{
		// Time Posing opt-in: spreads a single-frame ghost edit when this block closes, before ForceEvaluate.
		TArray<FFrameNumber> EditFrames;
		for (const FGhostControlEdit& Edit : SortedEdits)
		{
			EditFrames.Add(Edit.Ghost.Frame);
		}
		const UE::AIE::TimePosing::FTimePosingOffFrameEditScope TimePosingScope(Sequencer, EditFrames);

		const FControlRigEditMode::FTurnOffPosePoseUpdate TurnOff;
		const FAllSpawnableRestoreState SpawnableRestoreState(Sequencer->GetSharedPlaybackState().ToSharedPtr());

		// Rigs already evaluated at the frame being keyed; later edits re-run the rig so parent changes apply.
		TSet<UControlRig*> RigsAtFrame;
		bool bHasEditFrame = false;
		FFrameNumber CurrentEditFrame;

		for (const FGhostControlEdit& Edit : SortedEdits)
		{
			const FGhostedControl* Item = GhostedControls.Find(Edit.Ghost.ItemGuid);
			UControlRig* ControlRig = Item ? Item->ControlRig.Get() : nullptr;
			FRigControlElement* ControlElement = ControlRig ? ControlRig->FindControl(Item->ControlName) : nullptr;
			URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
			if (!ControlElement || !Hierarchy)
			{
				continue;
			}

			// Pose the rig (and the world) at the ghost's frame.
			if (!bHasEditFrame || CurrentEditFrame != Edit.Ghost.Frame)
			{
				bHasEditFrame = true;
				CurrentEditFrame = Edit.Ghost.Frame;
				RigsAtFrame.Reset();
			}
			if (!RigsAtFrame.Contains(ControlRig))
			{
				UE::AIE::FEvalHelpers::EvaluateControlRigAtFrame(Sequencer.Get(), ControlRig, Edit.Ghost.Frame, /*bDoubleEvaluate*/ true);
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
			const FEulerTransform OldLocal(ControlRig->GetControlValue(Item->ControlName).GetAsTransform(ControlSettings.ControlType, ControlSettings.PrimaryAxis));
			const FEulerTransform NewLocal(ControlRig->GetControlValueFromGlobalTransform(Item->ControlName, NewGlobal, ERigTransformType::CurrentGlobal)
				.GetAsTransform(ControlSettings.ControlType, ControlSettings.PrimaryAxis));
			const uint32 KeyMask = GhostTrackerPrivate::GetChangedChannels(OldLocal, NewLocal);
			if (KeyMask == 0)
			{
				continue;
			}

			if (UMovieSceneControlRigParameterTrack* Track = Item->Track.Get())
			{
				if (UMovieSceneSection* Section = Track->GetSectionToKey(Item->ControlName))
				{
					Section->Modify();
				}
			}
			ControlRig->Modify();

			FRigControlModifiedContext Context;
			Context.SetKey = EControlRigSetKey::Always;
			Context.LocalTime = TickResolution.AsSeconds(FFrameTime(Edit.Ghost.Frame));
			Context.KeyMask = KeyMask;
			UE::AIE::FSetTransformHelpers::SetControlGlobalTransform(NewGlobal, ControlRig, ControlElement, Context);
		}
	}

	// Back to the current time; the key edits invalidate the frame cache and refresh the ghosts.
	Sequencer->ForceEvaluate();

	// The ghosts are composed again, which puts back a previewed ghost that got no key.
	MarkFramesDirty();
}

bool FSequencerGhostTracker::GetControlShape(const FGhostedControl& Item, UStaticMesh*& OutStaticMesh, USkeletalMesh*& OutSkeletalMesh, FTransform& OutLocalShapeTransform,
	USkeletalMeshComponent*& OutPoseSource, bool bRequireVisible) const
{
	OutStaticMesh = nullptr;
	OutSkeletalMesh = nullptr;
	OutPoseSource = nullptr;

	UControlRig* ControlRig = Item.ControlRig.Get();
	URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
	FRigControlElement* ControlElement = ControlRig ? ControlRig->FindControl(Item.ControlName) : nullptr;
	if (!Hierarchy || !ControlElement)
	{
		return false;
	}

	const FRigControlShapeData& ShapeData = Hierarchy->GetControlSettingsShapeData(ControlElement);
	if (bRequireVisible && !GhostTrackerPrivate::IsControlVisible(ControlRig, Item.ControlName))
	{
		return false;
	}
	const FControlRigShapeDefinition* ShapeDef = UControlRigShapeLibrary::GetShapeByName(
		ShapeData.ShapeName, ControlRig->GetShapeLibraries(), ControlRig->GetShapeLibraryNameMap());
	if (!ShapeDef)
	{
		return false;
	}

	// Shape proxies can be static or skeletal meshes.
	OutStaticMesh = ShapeDef->GetShapeProxy<UStaticMesh>();
	if (!OutStaticMesh)
	{
		OutSkeletalMesh = ShapeDef->GetShapeProxy<USkeletalMesh>();
	}
	if (!OutStaticMesh && !OutSkeletalMesh)
	{
		// Other proxies (Direct Mesh Controls) draw a registered skinned mesh posed by a component of the rig's actor.
		const TSharedPtr<IControlRigObjectBinding> ObjectBinding = ControlRig->GetObjectBinding();
		USkeletalMeshComponent* BoundComponent = ObjectBinding.IsValid() ? Cast<USkeletalMeshComponent>(ObjectBinding->GetBoundObject()) : nullptr;
		UE::AnimationGhosting::FGhostMeshSource MeshSource;
		if (!UE::AnimationGhosting::FGhostMeshProviderRegistry::Get().FindGhostMesh(ShapeDef->GetShapeProxy<UObject>(), BoundComponent, MeshSource)
			|| !MeshSource.SkeletalMesh || !MeshSource.SourceComponent)
		{
			return false;
		}
		OutSkeletalMesh = MeshSource.SkeletalMesh;
		OutPoseSource = MeshSource.SourceComponent;
	}

	// Matches the live shape actor: proxy component relative = MeshTransform * ShapeTransform,
	// actor world = ControlGlobal * ComponentTransform (already what the evaluated array holds).
	OutLocalShapeTransform = ShapeDef->Transform * Hierarchy->GetControlShapeTransform(ControlElement, ERigTransformType::CurrentLocal);
	return true;
}

bool FSequencerGhostTracker::GetControlShapeOriginalMaterial(const FGhostedControl& Item, UMaterialInterface*& OutMaterial, FName& OutColorParameter, FLinearColor& OutColor) const
{
	UControlRig* ControlRig = Item.ControlRig.Get();
	URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
	FRigControlElement* ControlElement = ControlRig ? ControlRig->FindControl(Item.ControlName) : nullptr;
	if (!Hierarchy || !ControlElement)
	{
		return false;
	}

	// Same material and color parameter the edit mode gives the live shape actor.
	const FRigControlShapeData& ShapeData = Hierarchy->GetControlSettingsShapeData(ControlElement);
	const FControlRigShapeDefinition* ShapeDef = UControlRigShapeLibrary::GetShapeByName(
		ShapeData.ShapeName, ControlRig->GetShapeLibraries(), ControlRig->GetShapeLibraryNameMap());
	const UControlRigShapeLibrary* Library = ShapeDef ? ShapeDef->Library.Get() : nullptr;
	if (!Library)
	{
		return false;
	}
	OutMaterial = Library->DefaultMaterial.LoadSynchronous();
	OutColorParameter = Library->MaterialColorParameter;
	OutColor = ShapeData.ShapeColor;
	return OutMaterial != nullptr;
}

TSharedRef<const TArray<FTransform>> FSequencerGhostTracker::GetShapeRefPose(USkeletalMesh* Mesh)
{
	// The cached pose is reused while it has the mesh's bone count.
	const TArray<FTransform>& MeshRefPose = Mesh->GetRefSkeleton().GetRefBonePose();
	if (const TSharedRef<const TArray<FTransform>>* Existing = ShapeRefPoses.Find(Mesh))
	{
		if ((*Existing)->Num() == MeshRefPose.Num())
		{
			return *Existing;
		}
	}
	TSharedRef<const TArray<FTransform>> RefPose = MakeShared<TArray<FTransform>>(MeshRefPose);
	ShapeRefPoses.Add(Mesh, RefPose);
	return RefPose;
}

void FSequencerGhostTracker::ApplyColorMode()
{
	const FSequencerGhostSettings CurrentSettings = USequencerGhostToolOptions::GetCurrentSettings();
	const bool bAnyTimePosing = AnySettings([](const FSequencerGhostSettings& Settings)
		{
			return Settings.ColorMode == EGhostColorMode::TimePosing;
		});
	const UTimePosingData* ActiveTimePosingData = bAnyTimePosing ? UE::AIE::TimePosing::FindActiveTimePosingData(WeakSequencer.Pin()) : nullptr;

	const int32 OpacityMode = GhostTrackerPrivate::GetTimePosingGhostOpacityMode();

	for (UE::AnimationGhosting::FGhostInstanceDesc& Desc : CachedGhosts)
	{
		// Ghosts of pins that keep their settings use those settings.
		const FSequencerGhostSettings* PinnedSettings = FindItemPinnedSettings(Desc.OwnerId);
		const FSequencerGhostSettings& Settings = PinnedSettings ? *PinnedSettings : CurrentSettings;
		const UTimePosingData* TimePosingData = Settings.ColorMode == EGhostColorMode::TimePosing ? ActiveTimePosingData : nullptr;

		// Time Posing weight drives opacity inside the window: multiply the distance fade, or replace it.
		Desc.FadeAlphaOverride.Reset();
		Desc.OpacityScale = 1.0f;
		const TOptional<double> Weight = TimePosingData ? TimePosingData->ComputeWeight(Desc.Frame) : TOptional<double>();
		if (Weight.IsSet())
		{
			if (OpacityMode == 1)
			{
				Desc.OpacityScale = static_cast<float>(*Weight);
			}
			else if (OpacityMode == 2)
			{
				Desc.FadeAlphaOverride = static_cast<float>(1.0 - *Weight);
			}
		}

		// Selected and highlighted ghosts keep their color.
		if (SelectedGhosts.Contains(FGhostKey{ Desc.OwnerId, Desc.Frame }) || Desc.Overlay == UE::AnimationGhosting::EGhostOverlay::Highlight)
		{
			continue;
		}
		if (!TimePosingData)
		{
			Desc.ColorOverride.Reset();
			continue;
		}

		const FLinearColor NormalColor = Settings.bUseOriginalMaterials
			? Desc.OriginalColor
			: (Desc.Side == UE::AnimationGhosting::EGhostSide::Pre ? Settings.PreColor : Settings.PostColor);
		Desc.ColorOverride = UE::AIE::TimePosing::GetTimePosingColor(*TimePosingData, Desc.Frame, NormalColor);
	}
}

bool FSequencerGhostTracker::ExpandGhostsInScreenSpace(TArray<UE::AnimationGhosting::FGhostInstanceDesc>& OutGhosts)
{
	GhostExpandOffsets.Reset();
	LastExpandViewHash = 0;

	GhostTrackerPrivate::FExpandView View;
	if (!bHasExpandedGhosts || CachedGhostExpands.Num() != CachedGhosts.Num() || !GhostTrackerPrivate::GetExpandView(View))
	{
		return false;
	}
	LastExpandViewHash = View.Hash;

	// The ghosts of one actor, frame and pixel count share a world offset, measured at the middle of their pivots.
	using FExpandGroupKey = TTuple<FObjectKey, FFrameNumber, int32>;
	struct FExpandGroup
	{
		FVector PivotSum = FVector::ZeroVector;
		int32 NumPivots = 0;
		FVector Offset = FVector::ZeroVector;
	};
	TMap<FExpandGroupKey, FExpandGroup> Groups;
	for (int32 Index = 0; Index < CachedGhosts.Num(); ++Index)
	{
		const FGhostExpand& Expand = CachedGhostExpands[Index];
		if (Expand.Pixels != 0)
		{
			FExpandGroup& Group = Groups.FindOrAdd(FExpandGroupKey(Expand.Owner, CachedGhosts[Index].Frame, Expand.Pixels));
			Group.PivotSum += CachedGhosts[Index].WorldTransform.TransformPosition(Expand.LocalPivot);
			++Group.NumPivots;
		}
	}
	for (TPair<FExpandGroupKey, FExpandGroup>& Pair : Groups)
	{
		// Clip-space W is the view depth in a perspective view and 1 in an orthographic view; a group behind the camera stays in place.
		const FVector Pivot = Pair.Value.PivotSum / static_cast<double>(FMath::Max(1, Pair.Value.NumPivots));
		const double ClipW = View.WorldToClip.TransformFVector4(FVector4(Pivot, 1.0)).W;
		if (ClipW > 0.0)
		{
			Pair.Value.Offset = View.Right * (Pair.Key.Get<2>() * ClipW * View.UnitsPerPixel);
		}
	}

	OutGhosts = CachedGhosts;
	for (int32 Index = 0; Index < OutGhosts.Num(); ++Index)
	{
		const FGhostExpand& Expand = CachedGhostExpands[Index];
		if (Expand.Pixels == 0)
		{
			continue;
		}
		UE::AnimationGhosting::FGhostInstanceDesc& Desc = OutGhosts[Index];
		const FVector Offset = Groups.FindChecked(FExpandGroupKey(Expand.Owner, Desc.Frame, Expand.Pixels)).Offset;
		Desc.WorldTransform.AddToTranslation(Offset);
		GhostExpandOffsets.Add(FGhostKey{ Desc.OwnerId, Desc.Frame }, Offset);
	}
	return true;
}

void FSequencerGhostTracker::SubmitGhosts()
{
	ApplyColorMode();

	TArray<UE::AnimationGhosting::FGhostInstanceDesc> ExpandedGhosts;
	const bool bExpanded = ExpandGhostsInScreenSpace(ExpandedGhosts);

	UWorld* World = GCurrentLevelEditingViewportClient ? GCurrentLevelEditingViewportClient->GetWorld() : nullptr;
	if (GEditor && World)
	{
		if (UAnimationGhostingSubsystem* Subsystem = GEditor->GetEditorSubsystem<UAnimationGhostingSubsystem>())
		{
			Subsystem->SetGhosts(ClientId, World, bExpanded ? ExpandedGhosts : CachedGhosts);
		}
	}

	// Has the level viewports render their hit proxy maps again for the submitted ghosts.
	if (GEditor)
	{
		for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
		{
			if (ViewportClient && ViewportClient->Viewport)
			{
				ViewportClient->Viewport->InvalidateHitProxy();
			}
		}
	}
}

void FSequencerGhostTracker::ClearGhosts()
{
	CachedGhosts.Reset();
	CachedGhostExpands.Reset();
	bHasExpandedGhosts = false;
	GhostExpandOffsets.Reset();
	if (GEditor)
	{
		if (UAnimationGhostingSubsystem* Subsystem = GEditor->GetEditorSubsystem<UAnimationGhostingSubsystem>())
		{
			Subsystem->ClearGhosts(ClientId);
		}
	}
}

FGuid FSequencerGhostTracker::FindControlItem(const UControlRig* InControlRig, const FName& InControlName) const
{
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		if (!Pair.Value.PinnedSettings.IsValid() && Pair.Value.ControlRig.Get() == InControlRig && Pair.Value.ControlName == InControlName)
		{
			return Pair.Key;
		}
	}
	return FGuid();
}

FGuid FSequencerGhostTracker::FindObjectItem(const FActorForWorldTransforms& InActor) const
{
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		if (!Pair.Value.PinnedSettings.IsValid() && Pair.Value.Actor == InActor)
		{
			return Pair.Key;
		}
	}
	return FGuid();
}

FGuid FSequencerGhostTracker::FindSkeletalItem(const USkeletalMeshComponent* InComponent) const
{
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		if (!Pair.Value.PinnedSettings.IsValid() && Pair.Value.Actor.Component.Get() == InComponent)
		{
			return Pair.Key;
		}
	}
	return FGuid();
}

void FSequencerGhostTracker::ResolveSkeletalSelection(ISequencer& Sequencer, const TSet<const UObject*>& ExcludedComponents, bool bAddMissing, TArray<FGuid>& OutItems)
{
	for (const FGuid& BindingGuid : UE::AIE::FSequencerSelected::GetSelectedOutlinerGuids(&Sequencer))
	{
		for (const TWeakObjectPtr<>& WeakObject : Sequencer.FindObjectsInCurrentSequence(BindingGuid))
		{
			// Collect the bound actor's skeletal mesh components, or the bound component itself.
			TArray<USkeletalMeshComponent*> SkeletalComponents;
			if (AActor* Actor = Cast<AActor>(WeakObject.Get()))
			{
				Actor->GetComponents(SkeletalComponents);
			}
			else if (USkeletalMeshComponent* Component = Cast<USkeletalMeshComponent>(WeakObject.Get()))
			{
				SkeletalComponents.Add(Component);
			}

			for (USkeletalMeshComponent* Component : SkeletalComponents)
			{
				if (!Component->GetSkeletalMeshAsset() || !Component->IsVisible() || ExcludedComponents.Contains(Component))
				{
					continue;
				}

				FGuid Guid = FindSkeletalItem(Component);
				if (!Guid.IsValid() && bAddMissing)
				{
					Guid = FGuid::NewGuid();
					FGhostedSkeletal Item;
					Item.Actor.Actor = Component->GetOwner();
					Item.Actor.Component = Component;
					Item.BindingGuid = BindingGuid;
					Item.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
					Item.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
					Item.DisplayName = Component->GetOwner()
						? FText::FromString(FString::Printf(TEXT("%s.%s"), *Component->GetOwner()->GetActorLabel(), *Component->GetName()))
						: FText::FromName(Component->GetFName());
					GhostedSkeletals.Add(Guid, MoveTemp(Item));
					InvalidateFrameCache();
				}
				if (Guid.IsValid())
				{
					OutItems.AddUnique(Guid);
				}
			}
		}
	}
}

TArray<FGuid> FSequencerGhostTracker::ResolveSelectionToItems(bool bAddMissing, bool bIncludeControlledSkeletals)
{
	TArray<FGuid> Result;
	TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	if (!Sequencer)
	{
		return Result;
	}

	TArray<UE::AIE::FControlRigAndControlsAndTrack> SelectedControlRigs;
	TArray<UE::AIE::FObjectAndTrack> BoundObjects;
	UE::AIE::FSequencerSelected::GetSelectedControlRigsAndBoundObjects(Sequencer.Get(), SelectedControlRigs, BoundObjects);

	// Skeletal meshes driven by rigs with selected controls are covered by control shape ghosts.
	TSet<const UObject*> ControlledComponents;
	for (const UE::AIE::FControlRigAndControlsAndTrack& ControlRigAndControls : SelectedControlRigs)
	{
		const TSharedPtr<IControlRigObjectBinding> ObjectBinding = ControlRigAndControls.ControlRig ? ControlRigAndControls.ControlRig->GetObjectBinding() : nullptr;
		if (ObjectBinding.IsValid() && !bIncludeControlledSkeletals)
		{
			ControlledComponents.Add(ObjectBinding->GetBoundObject());
		}

		for (const FName& ControlName : ControlRigAndControls.Controls)
		{
			FGuid Guid = FindControlItem(ControlRigAndControls.ControlRig, ControlName);
			if (!Guid.IsValid() && bAddMissing)
			{
				Guid = FGuid::NewGuid();
				FGhostedControl Item;
				Item.ControlRig = ControlRigAndControls.ControlRig;
				Item.ControlName = ControlName;
				Item.Track = ControlRigAndControls.Track;
				Item.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				Item.DisplayName = FText::FromName(ControlName);
				GhostedControls.Add(Guid, MoveTemp(Item));
				BindControlRigDelegates(ControlRigAndControls.ControlRig);
				InvalidateFrameCache();
			}
			if (Guid.IsValid())
			{
				Result.Add(Guid);
			}
		}
	}

	for (const UE::AIE::FObjectAndTrack& ObjectAndTrack : BoundObjects)
	{
		TArray<UStaticMeshComponent*> MeshComponents;
		if (AActor* Actor = Cast<AActor>(ObjectAndTrack.BoundObject))
		{
			Actor->GetComponents(MeshComponents);
		}
		else if (UStaticMeshComponent* Component = Cast<UStaticMeshComponent>(ObjectAndTrack.BoundObject))
		{
			MeshComponents.Add(Component);
		}

		for (UStaticMeshComponent* Component : MeshComponents)
		{
			if (!Component->GetStaticMesh())
			{
				continue;
			}

			FActorForWorldTransforms ActorForTransforms;
			ActorForTransforms.Actor = Component->GetOwner();
			ActorForTransforms.Component = Component;

			FGuid Guid = FindObjectItem(ActorForTransforms);
			if (!Guid.IsValid() && bAddMissing)
			{
				Guid = FGuid::NewGuid();
				FGhostedObject Item;
				Item.Actor = ActorForTransforms;
				Item.Track = ObjectAndTrack.Track;
				Item.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				Item.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
				Item.DisplayName = Component->GetOwner()
					? FText::FromString(Component->GetOwner()->GetActorLabel())
					: FText::FromName(Component->GetFName());
				GhostedObjects.Add(Guid, MoveTemp(Item));
				InvalidateFrameCache();
			}
			if (Guid.IsValid())
			{
				// An item whose track is another property takes the object's transform track.
				FGhostedObject* TrackedItem = GhostedObjects.Find(Guid);
				if (TrackedItem && Cast<UMovieScene3DTransformTrack>(ObjectAndTrack.Track) && !Cast<UMovieScene3DTransformTrack>(TrackedItem->Track.Get()))
				{
					TrackedItem->Track = ObjectAndTrack.Track;
					MarkFramesDirty();
				}
				Result.Add(Guid);
			}
		}
	}

	ResolveSkeletalSelection(*Sequencer, ControlledComponents, bAddMissing, Result);

	return Result;
}

void FSequencerGhostTracker::RefreshTrackedItems()
{
	const USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();

	for (TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		Pair.Value.bSelected = false;
	}
	for (TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		Pair.Value.bSelected = false;
	}
	for (TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		Pair.Value.bSelected = false;
	}

	const TArray<FGuid> SelectedItems = ResolveSelectionToItems(/*bAddMissing*/ Options->bShowGhostsOnSelection);
	for (const FGuid& Guid : SelectedItems)
	{
		if (FGhostedControl* Control = GhostedControls.Find(Guid))
		{
			// A control selected at ghost frames is held by its selected ghosts instead.
			Control->bSelected = !UE::ControlRigEditor::FControlRigSelectionTimes::Get().HasTimes(Control->ControlRig.Get(), Control->ControlName);
		}
		else if (FGhostedObject* Object = GhostedObjects.Find(Guid))
		{
			Object->bSelected = true;
		}
		else if (FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(Guid))
		{
			Skeletal->bSelected = true;
		}
	}

	auto ShouldKeep = [Options, this](const FGuid& ItemGuid, bool bPinned, bool bSelected)
	{
		return bPinned || HeldItems.Contains(ItemGuid) || (bSelected && Options->bShowGhostsOnSelection);
	};

	for (auto It = GhostedObjects.CreateIterator(); It; ++It)
	{
		if (!ShouldKeep(It->Key, It->Value.bPinned, It->Value.bSelected) || !It->Value.Actor.Component.IsValid())
		{
			It.RemoveCurrent();
		}
	}
	for (auto It = GhostedSkeletals.CreateIterator(); It; ++It)
	{
		if (!ShouldKeep(It->Key, It->Value.bPinned, It->Value.bSelected) || !It->Value.Actor.Component.IsValid())
		{
			It.RemoveCurrent();
		}
	}

	// Implicit controls follow the skeletal items that are left.
	RefreshImplicitControls();
	for (auto It = GhostedControls.CreateIterator(); It; ++It)
	{
		const bool bKeep = It->Value.bImplicit || ShouldKeep(It->Key, It->Value.bPinned, It->Value.bSelected);
		if (!bKeep || !It->Value.ControlRig.IsValid())
		{
			It.RemoveCurrent();
		}
	}
}

void FSequencerGhostTracker::RefreshImplicitControls()
{
	for (TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		Pair.Value.bImplicit = false;
		Pair.Value.ImplicitSource.Reset();
	}

	const USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	const TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	const UMovieSceneSequence* Sequence = Sequencer ? Sequencer->GetFocusedMovieSceneSequence() : nullptr;
	UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
	if (!MovieScene)
	{
		return;
	}

	for (const TPair<FGuid, FGhostedSkeletal>& SkeletalPair : GhostedSkeletals)
	{
		USkeletalMeshComponent* Component = Cast<USkeletalMeshComponent>(SkeletalPair.Value.Actor.Component.Get());
		const bool bAllowGhostPosing = SkeletalPair.Value.PinnedSettings.IsValid() ? SkeletalPair.Value.PinnedSettings->bAllowGhostPosing : Options->bAllowGhostPosing;
		if (!Component || !bAllowGhostPosing || SkeletalPair.Value.KeptPoses.IsValid())
		{
			continue;
		}

		// Control Rig tracks of the item's binding, its parent binding and its child bindings.
		const FGuid& ItemGuid = SkeletalPair.Value.BindingGuid;
		const FMovieScenePossessable* ItemPossessable = MovieScene->FindPossessable(ItemGuid);
		const FGuid ItemParentGuid = ItemPossessable ? ItemPossessable->GetParent() : FGuid();
		for (const FMovieSceneBinding& Binding : static_cast<const UMovieScene*>(MovieScene)->GetBindings())
		{
			const FGuid& Guid = Binding.GetObjectGuid();
			const FMovieScenePossessable* Possessable = MovieScene->FindPossessable(Guid);
			const bool bIsChild = Possessable && Possessable->GetParent() == ItemGuid;
			const bool bIsParent = ItemParentGuid.IsValid() && Guid == ItemParentGuid;
			if (Guid != ItemGuid && !bIsChild && !bIsParent)
			{
				continue;
			}

			for (UMovieSceneTrack* Track : Binding.GetTracks())
			{
				UMovieSceneControlRigParameterTrack* ControlRigTrack = Cast<UMovieSceneControlRigParameterTrack>(Track);
				UControlRig* ControlRig = ControlRigTrack ? ControlRigTrack->GetControlRig() : nullptr;
				if (!ControlRig)
				{
					continue;
				}

				for (const FRigControlElement* ControlElement : ControlRig->GetAvailableControls())
				{
					FGhostedControl Candidate;
					Candidate.ControlRig = ControlRig;
					Candidate.ControlName = ControlElement->GetFName();
					Candidate.Track = ControlRigTrack;

					UStaticMesh* ShapeStaticMesh = nullptr;
					USkeletalMesh* ShapeSkeletalMesh = nullptr;
					USkeletalMeshComponent* ShapePoseSource = nullptr;
					FTransform LocalShapeTransform;
					if (!GetControlShape(Candidate, ShapeStaticMesh, ShapeSkeletalMesh, LocalShapeTransform, ShapePoseSource, /*bRequireVisible*/ false)
						|| ShapePoseSource != Component)
					{
						continue;
					}

					FGuid ControlGuid = FindControlItem(ControlRig, Candidate.ControlName);
					if (!ControlGuid.IsValid())
					{
						ControlGuid = FGuid::NewGuid();
						Candidate.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
						Candidate.DisplayName = FText::FromName(Candidate.ControlName);
						GhostedControls.Add(ControlGuid, MoveTemp(Candidate));
						BindControlRigDelegates(ControlRig);
						InvalidateFrameCache();
					}
					FGhostedControl& Item = GhostedControls.FindChecked(ControlGuid);
					Item.bImplicit = true;
					Item.ImplicitSource = Component;
				}
			}
		}
	}
}

void FSequencerGhostTracker::Evaluate()
{
	TSharedPtr<ISequencer> Sequencer = WeakSequencer.Pin();
	const USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();

	FFrameNumber TicksPerDisplayFrame(0);
	const FFrameNumber CurrentFrame = Sequencer ? GhostTrackerPrivate::GetSnappedCurrentFrame(*Sequencer, TicksPerDisplayFrame) : FFrameNumber(0);
	LastEvaluatedFrame = CurrentFrame;

	FrameSets.Reset();

	const bool bNoItems = GhostedControls.Num() == 0 && GhostedObjects.Num() == 0 && GhostedSkeletals.Num() == 0;
	if (!Sequencer || TicksPerDisplayFrame.Value <= 0 || !Options->bShowGhosts || bNoItems)
	{
		ClearGhosts();
		return;
	}

	// Cached frames are only valid for the sequence and display rate they were evaluated with.
	UMovieSceneSequence* FocusedSequence = Sequencer->GetFocusedMovieSceneSequence();
	if (FrameCacheSequence.Get() != FocusedSequence || FrameCacheTicksPerDisplayFrame != TicksPerDisplayFrame)
	{
		InvalidateFrameCache();
		FrameCacheSequence = FocusedSequence;
		FrameCacheTicksPerDisplayFrame = TicksPerDisplayFrame;
	}

	// One frame set for the items that follow the current settings, and one per group of settings kept by pins.
	auto AddFrameSet = [this](const TSharedPtr<const FSequencerGhostSettings>& PinnedSettings)
	{
		if (!FindFrameSet(PinnedSettings))
		{
			FGhostFrameSet& Set = FrameSets.AddDefaulted_GetRef();
			Set.PinnedSettings = PinnedSettings;
			Set.Settings = PinnedSettings.IsValid() ? *PinnedSettings : USequencerGhostToolOptions::GetCurrentSettings();
		}
	};
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		AddFrameSet(Pair.Value.PinnedSettings);
	}
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		AddFrameSet(Pair.Value.PinnedSettings);
	}
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		AddFrameSet(Pair.Value.PinnedSettings);
	}

	// Sets of items that keep poses draw at the kept poses' frames.
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		if (Pair.Value.KeptPoses.IsValid() && Pair.Value.PinnedSettings.IsValid())
		{
			FGhostFrameSet* Set = FrameSets.FindByPredicate([&Pair](const FGhostFrameSet& FrameSet)
				{
					return FrameSet.PinnedSettings == Pair.Value.PinnedSettings;
				});
			if (Set)
			{
				Set->bKeptPoses = true;
				for (const TPair<FFrameNumber, FSequencerGhostPose>& KeptPose : Pair.Value.KeptPoses->Poses)
				{
					Set->KeptPoseFrames.AddUnique(KeptPose.Key);
				}
			}
		}
	}

	for (FGhostFrameSet& Set : FrameSets)
	{
		if (!Set.Settings.IsDrawingDisabled())
		{
			BuildDesiredFrames(*Sequencer, CurrentFrame, TicksPerDisplayFrame, Set);
		}
	}

	// Time Posing colors: only the frames inside the Time Posing window get ghosts while Time Posing is active.
	const UTimePosingData* ActiveTimePosingData = UE::AIE::TimePosing::FindActiveTimePosingData(Sequencer);
	if (ActiveTimePosingData)
	{
		for (FGhostFrameSet& Set : FrameSets)
		{
			if (Set.Settings.ColorMode == EGhostColorMode::TimePosing)
			{
				Set.Frames.RemoveAll([ActiveTimePosingData](const FFrameNumber& Frame)
					{
						return !ActiveTimePosingData->ComputeWeight(Frame).IsSet();
					});
			}
		}
	}

	// At most MaxNumGhosts ghost frames are drawn in total: custom frames first, then marks, keys and frame steps,
	// and within a set the frames nearest the current frame.
	auto GetTimingOrder = [](EGhostTiming Timing)
	{
		switch (Timing)
		{
		case EGhostTiming::CustomFrames:
			return 0;
		case EGhostTiming::OnMarks:
			return 1;
		case EGhostTiming::OnKeys:
			return 2;
		default:
			return 3;
		}
	};
	// Kept poses are drawn first, like custom frames.
	FrameSets.StableSort([&GetTimingOrder](const FGhostFrameSet& A, const FGhostFrameSet& B)
		{
			const int32 OrderA = A.bKeptPoses ? 0 : GetTimingOrder(A.Settings.GhostTiming);
			const int32 OrderB = B.bKeptPoses ? 0 : GetTimingOrder(B.Settings.GhostTiming);
			return OrderA < OrderB;
		});
	int32 NumGhostsLeft = FMath::Max(0, Options->MaxNumGhosts);
	for (FGhostFrameSet& Set : FrameSets)
	{
		if (Set.Frames.Num() > NumGhostsLeft)
		{
			Set.Frames.Sort([&CurrentFrame](const FFrameNumber& A, const FFrameNumber& B)
				{
					return FMath::Abs(A.Value - CurrentFrame.Value) < FMath::Abs(B.Value - CurrentFrame.Value);
				});
			Set.Frames.SetNum(NumGhostsLeft);
			Set.Frames.Sort();
		}
		NumGhostsLeft -= Set.Frames.Num();
	}

	// Sets that draw nothing or have no frames are dropped.
	FrameSets.RemoveAll([](const FGhostFrameSet& Set)
		{
			return Set.Frames.Num() == 0;
		});
	if (FrameSets.Num() == 0)
	{
		ClearGhosts();
		return;
	}

	// Sets that differ in drawing the flat fill or the outline, or in their colors, take separate runs of outline bits.
	struct FStencilLook
	{
		bool bFlatFill = false;
		bool bOutline = false;
		EGhostColorMode ColorMode = EGhostColorMode::Default;
		FLinearColor PreColor = FLinearColor::White;
		FLinearColor PostColor = FLinearColor::White;

		bool operator==(const FStencilLook& Other) const
		{
			return bFlatFill == Other.bFlatFill && bOutline == Other.bOutline && ColorMode == Other.ColorMode
				&& PreColor == Other.PreColor && PostColor == Other.PostColor;
		}
	};
	auto GetStencilLook = [](const FSequencerGhostSettings& Settings)
	{
		FStencilLook Look;
		Look.bFlatFill = Settings.bShowGhostedObject && !Settings.bUseOriginalMaterials;
		Look.bOutline = Settings.bShowOutline;
		Look.ColorMode = Settings.ColorMode;
		Look.PreColor = Settings.PreColor;
		Look.PostColor = Settings.PostColor;
		return Look;
	};
	TArray<FStencilLook, TInlineAllocator<4>> StencilLooks;
	for (const FGhostFrameSet& Set : FrameSets)
	{
		if (const FStencilLook StencilLook = GetStencilLook(Set.Settings); StencilLook.bFlatFill || StencilLook.bOutline)
		{
			StencilLooks.AddUnique(StencilLook);
		}
	}
	const int32 NumBits = UE::AnimationGhosting::NumGhostOutlineBits;
	const int32 BitsPerLook = FMath::Max(1, NumBits / FMath::Max(1, StencilLooks.Num()));
	TArray<int32, TInlineAllocator<4>> SetLooks;
	for (FGhostFrameSet& Set : FrameSets)
	{
		const int32 SetLook = StencilLooks.IndexOfByKey(GetStencilLook(Set.Settings));
		SetLooks.Add(SetLook);
		const int32 LookIndex = FMath::Max(0, SetLook);
		Set.FirstOutlineBit = (LookIndex * BitsPerLook) % NumBits;
		Set.NumOutlineBits = LookIndex == StencilLooks.Num() - 1 ? NumBits - Set.FirstOutlineBit : BitsPerLook;
	}

	// Sets sharing a run of bits number their frames together, so a bit never holds frames of both sides of the current frame.
	// With Time Posing colors, a bit also never holds frames of two parts of the Time Posing window.
	for (int32 LookIndex = 0; LookIndex < StencilLooks.Num(); ++LookIndex)
	{
		int32 NumSets = 0;
		TSet<FFrameNumber> SharedFrameSet;
		for (int32 SetIndex = 0; SetIndex < FrameSets.Num(); ++SetIndex)
		{
			if (SetLooks[SetIndex] == LookIndex)
			{
				++NumSets;
				SharedFrameSet.Append(FrameSets[SetIndex].Frames);
			}
		}
		TArray<FFrameNumber> SharedFrames = SharedFrameSet.Array();
		SharedFrames.Sort();

		if (ActiveTimePosingData && StencilLooks[LookIndex].ColorMode == EGhostColorMode::TimePosing)
		{
			const int32 NumLookBits = LookIndex == StencilLooks.Num() - 1 ? NumBits - (LookIndex * BitsPerLook) % NumBits : BitsPerLook;
			const TMap<FFrameNumber, int32> FrameBits = GhostTrackerPrivate::GetTimePosingOutlineBits(*ActiveTimePosingData, SharedFrames, CurrentFrame, NumLookBits);
			for (int32 SetIndex = 0; SetIndex < FrameSets.Num(); ++SetIndex)
			{
				if (SetLooks[SetIndex] == LookIndex)
				{
					FrameSets[SetIndex].TimePosingOutlineBits = FrameBits;
				}
			}
			continue;
		}

		if (NumSets < 2)
		{
			continue;
		}

		for (int32 SetIndex = 0; SetIndex < FrameSets.Num(); ++SetIndex)
		{
			if (SetLooks[SetIndex] != LookIndex)
			{
				continue;
			}
			FGhostFrameSet& Set = FrameSets[SetIndex];
			Set.NumSharedFrames = SharedFrames.Num();
			Set.OutlineGroups.Reset();
			for (const FFrameNumber& Frame : Set.Frames)
			{
				Set.OutlineGroups.Add(Frame, Algo::BinarySearch(SharedFrames, Frame));
			}
		}
	}

	// Only frames not already in the cache are evaluated; kept poses are never evaluated.
	TSet<FFrameNumber> MissingFrameSet;
	for (const FGhostFrameSet& Set : FrameSets)
	{
		if (Set.bKeptPoses)
		{
			continue;
		}
		for (const FFrameNumber& Frame : Set.Frames)
		{
			if (!FrameCache.Contains(Frame))
			{
				MissingFrameSet.Add(Frame);
			}
		}
	}
	TArray<FFrameNumber> MissingFrames = MissingFrameSet.Array();
	MissingFrames.Sort();
	if (MissingFrames.Num() > 0 && !EvaluateFrames(*Sequencer, MissingFrames, TicksPerDisplayFrame))
	{
		return;
	}

	TrimFrameCache();
	ComposeAndSubmit(CurrentFrame);
}

const FSequencerGhostTracker::FGhostFrameSet* FSequencerGhostTracker::FindFrameSet(const TSharedPtr<const FSequencerGhostSettings>& PinnedSettings) const
{
	return FrameSets.FindByPredicate([&PinnedSettings](const FGhostFrameSet& Set)
		{
			return Set.PinnedSettings == PinnedSettings;
		});
}

const FSequencerGhostSettings* FSequencerGhostTracker::FindItemPinnedSettings(const FGuid& ItemGuid) const
{
	if (const FGhostedControl* Control = GhostedControls.Find(ItemGuid))
	{
		return Control->PinnedSettings.Get();
	}
	if (const FGhostedObject* Object = GhostedObjects.Find(ItemGuid))
	{
		return Object->PinnedSettings.Get();
	}
	if (const FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(ItemGuid))
	{
		return Skeletal->PinnedSettings.Get();
	}
	return nullptr;
}

bool FSequencerGhostTracker::AnySettings(TFunctionRef<bool(const FSequencerGhostSettings&)> Predicate) const
{
	if (Predicate(USequencerGhostToolOptions::GetCurrentSettings()))
	{
		return true;
	}
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		if (Pair.Value.PinnedSettings.IsValid() && Predicate(*Pair.Value.PinnedSettings))
		{
			return true;
		}
	}
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		if (Pair.Value.PinnedSettings.IsValid() && Predicate(*Pair.Value.PinnedSettings))
		{
			return true;
		}
	}
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		if (Pair.Value.PinnedSettings.IsValid() && Predicate(*Pair.Value.PinnedSettings))
		{
			return true;
		}
	}
	return false;
}

bool FSequencerGhostTracker::AllowsGhostPosing() const
{
	return AnySettings([](const FSequencerGhostSettings& Settings)
		{
			return Settings.bAllowGhostPosing;
		});
}

void FSequencerGhostTracker::BuildDesiredFrames(ISequencer& Sequencer, const FFrameNumber& CurrentFrame, const FFrameNumber& TicksPerDisplayFrame, FGhostFrameSet& InOutSet) const
{
	const FSequencerGhostSettings& Settings = InOutSet.Settings;
	UMovieSceneSequence* Sequence = Sequencer.GetFocusedMovieSceneSequence();
	UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;

	InOutSet.OutlineGroups.Reset();
	InOutSet.StepTicks = FMath::Max(1, TicksPerDisplayFrame.Value * Settings.GetEffectiveFrameStep());
	InOutSet.RangeStart = CurrentFrame;
	InOutSet.RangeEnd = CurrentFrame;

	TSet<FFrameNumber> Frames;
	if (InOutSet.bKeptPoses)
	{
		Frames.Append(InOutSet.KeptPoseFrames);
		TArray<FFrameNumber> SortedFrames = InOutSet.KeptPoseFrames;
		SortedFrames.Sort();
		for (int32 Index = 0; Index < SortedFrames.Num(); ++Index)
		{
			InOutSet.OutlineGroups.Add(SortedFrames[Index], Index);
		}
	}
	else if (Settings.GhostTiming == EGhostTiming::FrameStep)
	{
		const int32 Step = Settings.GetEffectiveFrameStep();
		const int32 StepTicks = TicksPerDisplayFrame.Value * Step;
		int32 NumBefore = Settings.FramesBefore / Step;
		int32 NumAfter = Settings.FramesAfter / Step;
		if (StepTicks <= 0)
		{
			NumBefore = 0;
			NumAfter = 0;
		}
		else if (MovieScene)
		{
			// Steps beyond the playback range are left out.
			const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
			if (PlaybackRange.HasLowerBound())
			{
				NumBefore = FMath::Min(NumBefore, FMath::Max(0, (CurrentFrame - PlaybackRange.GetLowerBoundValue()).Value / StepTicks));
			}
			if (PlaybackRange.HasUpperBound())
			{
				NumAfter = FMath::Min(NumAfter, FMath::Max(0, (PlaybackRange.GetUpperBoundValue() - CurrentFrame).Value / StepTicks));
			}
		}
		InOutSet.RangeStart = CurrentFrame - FFrameNumber(StepTicks * NumBefore);
		InOutSet.RangeEnd = CurrentFrame + FFrameNumber(StepTicks * NumAfter);

		for (int32 Offset = 1; Offset <= NumBefore; ++Offset)
		{
			Frames.Add(CurrentFrame - FFrameNumber(StepTicks * Offset));
		}
		for (int32 Offset = 1; Offset <= NumAfter; ++Offset)
		{
			Frames.Add(CurrentFrame + FFrameNumber(StepTicks * Offset));
		}
	}
	else
	{
		if (Settings.GhostTiming == EGhostTiming::CustomFrames)
		{
			// Custom frames are display rate frames.
			const FFrameRate DisplayRate = Sequencer.GetFocusedDisplayRate();
			const FFrameRate TickResolution = Sequencer.GetFocusedTickResolution();
			for (const int32 CustomFrame : Settings.CustomFrames)
			{
				Frames.Add(FFrameRate::TransformTime(FFrameTime(FFrameNumber(CustomFrame)), DisplayRate, TickResolution).RoundToFrame());
			}
		}
		else
		{
			// Every key or mark time of the sequence, snapped down to the display-frame grid of the current frame.
			TSet<FFrameNumber> KeyTimes;
			GatherTimingTimes(Sequencer, InOutSet, FFrameNumber(TNumericLimits<int32>::Lowest()), FFrameNumber(TNumericLimits<int32>::Max()), KeyTimes);
			const double Ticks = static_cast<double>(TicksPerDisplayFrame.Value);
			for (const FFrameNumber& KeyTime : KeyTimes)
			{
				const int32 DisplayFrameOffset = FMath::FloorToInt32((static_cast<double>(KeyTime.Value) - static_cast<double>(CurrentFrame.Value)) / Ticks);
				Frames.Add(CurrentFrame + FFrameNumber(TicksPerDisplayFrame.Value * DisplayFrameOffset));
			}
		}

		// The frames are numbered in order for their outline groups.
		TArray<FFrameNumber> SortedFrames = Frames.Array();
		SortedFrames.Sort();
		for (int32 Index = 0; Index < SortedFrames.Num(); ++Index)
		{
			InOutSet.OutlineGroups.Add(SortedFrames[Index], Index);
		}
	}

	Frames.Remove(CurrentFrame);
	InOutSet.Frames = Frames.Array();

	// Drop frames outside the playback range.
	if (MovieScene)
	{
		const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
		InOutSet.Frames.RemoveAll([&PlaybackRange](const FFrameNumber& Frame)
			{
				return !PlaybackRange.Contains(Frame);
			});
	}
	InOutSet.Frames.Sort();
}

bool FSequencerGhostTracker::EvaluateFrames(ISequencer& Sequencer, const TArray<FFrameNumber>& Frames, const FFrameNumber& TicksPerDisplayFrame)
{
	UWorld* World = GCurrentLevelEditingViewportClient ? GCurrentLevelEditingViewportClient->GetWorld() : nullptr;
	if (!World || Frames.Num() == 0)
	{
		return false;
	}

	// The frames are evaluated in runs that lie on one display-frame grid and have no long gaps.
	TSet<const UMovieSceneTrack*> DependentTracks;
	TSet<AActor*> EvaluatedActors;
	int32 RunStart = 0;
	for (int32 Index = 1; Index <= Frames.Num(); ++Index)
	{
		const bool bEndsRun = Index == Frames.Num()
			|| (Frames[Index] - Frames[RunStart]).Value % TicksPerDisplayFrame.Value != 0
			|| (Frames[Index] - Frames[Index - 1]).Value > TicksPerDisplayFrame.Value * GhostTrackerPrivate::MaxFrameRunGap;
		if (!bEndsRun)
		{
			continue;
		}
		const TConstArrayView<FFrameNumber> Run(&Frames[RunStart], Index - RunStart);
		if (!EvaluateFrameRun(World, Sequencer, Run, TicksPerDisplayFrame, DependentTracks, EvaluatedActors))
		{
			return false;
		}
		RunStart = Index;
	}

	// Put the world back at the current time; the evaluation leaves it at the last ghost frame.
	UE::AIE::FEvalHelpers::EvaluateSequencer(World, &Sequencer, DependentTracks);
	RefreshSkeletalMeshesAtCurrentTime(EvaluatedActors);

	// Cache frames the evaluator skipped (outside the sequence range) as empty so they aren't requested again.
	for (const FFrameNumber& Frame : Frames)
	{
		FrameCache.FindOrAdd(Frame);
	}
	return true;
}

bool FSequencerGhostTracker::EvaluateFrameRun(UWorld* World, ISequencer& Sequencer, TConstArrayView<FFrameNumber> Frames, const FFrameNumber& TicksPerDisplayFrame,
	TSet<const UMovieSceneTrack*>& InOutDependentTracks, TSet<AActor*>& InOutEvaluatedActors)
{
	// One index per display frame across the span of the requested frames; only the requested indices are evaluated.
	const FFrameNumber FirstFrame = Frames[0];
	const int32 NumFrames = (Frames.Last() - FirstFrame).Value / TicksPerDisplayFrame.Value + 1;
	const UE::AIE::FFrameTimeByIndex FrameTimes(FirstFrame, TicksPerDisplayFrame, NumFrames);
	TArray<int32> Indices;
	Indices.Reserve(Frames.Num());
	for (const FFrameNumber& Frame : Frames)
	{
		Indices.Add((Frame - FirstFrame).Value / TicksPerDisplayFrame.Value);
	}

	// Assemble the evaluation lists; controls of the same rig share one entry and one
	// component-space parent array (mirrors FSequencerTrailHierarchy::EvaluateControlRig).
	TArray<UE::AIE::FActorAndWorldTransforms> EvaluatingActors;
	TSet<const UMovieSceneTrack*>& DependentTracks = InOutDependentTracks;
	TSet<AActor*>& EvaluatedActors = InOutEvaluatedActors;

	// Items of the same component share its transform arrays and are evaluated once.
	using FSharedTransforms = TPair<TSharedPtr<UE::AIE::FArrayOfTransforms>, TSharedPtr<UE::AIE::FArrayOfTransforms>>;
	TMap<const USceneComponent*, FSharedTransforms> ComponentTransforms;
	auto AddEvaluatingActor = [&ComponentTransforms, &EvaluatingActors, &EvaluatedActors, NumFrames](const FActorForWorldTransforms& Actor,
		TSharedPtr<UE::AIE::FArrayOfTransforms>& InOutWorldTransforms, TSharedPtr<UE::AIE::FArrayOfTransforms>& InOutParentTransforms)
	{
		USceneComponent* Component = Actor.Component.Get();
		if (!Component)
		{
			return;
		}
		if (const FSharedTransforms* Shared = ComponentTransforms.Find(Component))
		{
			InOutWorldTransforms = Shared->Key;
			InOutParentTransforms = Shared->Value;
			return;
		}
		ComponentTransforms.Add(Component, FSharedTransforms(InOutWorldTransforms, InOutParentTransforms));

		// The component alone is evaluated, which gives its own world transform and not the actor root's.
		UE::AIE::FActorAndWorldTransforms ActorAndTransforms(InOutWorldTransforms, InOutParentTransforms);
		ActorAndTransforms.Actor = Actor;
		ActorAndTransforms.Actor.Actor = nullptr;
		ActorAndTransforms.SetNumOfTransforms(NumFrames);
		EvaluatingActors.Add(MoveTemp(ActorAndTransforms));
		EvaluatedActors.Add(Component->GetOwner());
	};

	for (TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		FGhostedObject& Item = Pair.Value;
		AddEvaluatingActor(Item.Actor, Item.WorldTransforms, Item.ParentTransforms);

		if (const UMovieSceneTrack* Track = Item.Track.Get())
		{
			DependentTracks.Add(Track);
		}
	}

	// Skeletal items are evaluated as actors, which also forces their animation to the frame's pose. Items that keep poses are not.
	for (TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		FGhostedSkeletal& Item = Pair.Value;
		if (!Item.KeptPoses.IsValid())
		{
			AddEvaluatingActor(Item.Actor, Item.WorldTransforms, Item.ParentTransforms);
		}
	}

	// Components that pose control shapes are evaluated as actors, for their pose and world transform at each frame.
	PoseSources.Reset();
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		UStaticMesh* ShapeStaticMesh = nullptr;
		USkeletalMesh* ShapeSkeletalMesh = nullptr;
		USkeletalMeshComponent* ShapePoseSource = nullptr;
		FTransform LocalShapeTransform;
		if (!GetControlShape(Pair.Value, ShapeStaticMesh, ShapeSkeletalMesh, LocalShapeTransform, ShapePoseSource, /*bRequireVisible*/ false)
			|| !ShapePoseSource || PoseSources.Contains(ShapePoseSource))
		{
			continue;
		}
		FGhostPoseSource& PoseSource = PoseSources.Add(ShapePoseSource);
		PoseSource.WorldTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
		PoseSource.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();

		UE::AIE::FActorAndWorldTransforms ActorAndTransforms(PoseSource.WorldTransforms, PoseSource.ParentTransforms);
		ActorAndTransforms.Actor.Component = ShapePoseSource;
		ActorAndTransforms.SetNumOfTransforms(NumFrames);
		EvaluatingActors.Add(MoveTemp(ActorAndTransforms));
		EvaluatedActors.Add(ShapePoseSource->GetOwner());
	}

	TMap<UControlRig*, UE::AIE::FControlRigAndWorldTransforms> EvaluatingControlRigs;
	for (TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		FGhostedControl& Item = Pair.Value;
		UControlRig* ControlRig = Item.ControlRig.Get();
		if (!ControlRig)
		{
			continue;
		}

		UE::AIE::FControlRigAndWorldTransforms& Entry = EvaluatingControlRigs.FindOrAdd(ControlRig);
		if (!Entry.ControlRig.IsValid())
		{
			Entry.ControlRig = ControlRig;
			Entry.ParentTransforms = MakeShared<UE::AIE::FArrayOfTransforms>();
		}
		// Items of the same control share its transform array.
		if (const TSharedPtr<UE::AIE::FArrayOfTransforms>* Shared = Entry.ControlAndWorldTransforms.Find(Item.ControlName))
		{
			Item.WorldTransforms = *Shared;
		}
		else
		{
			Item.WorldTransforms->SetNum(NumFrames);
			Entry.ControlAndWorldTransforms.Add(Item.ControlName, Item.WorldTransforms);
		}
		Entry.SetNumOfTransforms(NumFrames);

		if (const UMovieSceneTrack* Track = Item.Track.Get())
		{
			DependentTracks.Add(Track);
		}
	}

	if (EvaluatingActors.Num() == 0 && EvaluatingControlRigs.Num() == 0)
	{
		ClearGhosts();
		return false;
	}

	TGuardValue<bool> EvaluatingGuard(bIsEvaluatingFrames, true);
	UE::AIE::FEvalHelpers::CalculateWorldTransforms(World, &Sequencer, FrameTimes, Indices, EvaluatingActors, EvaluatingControlRigs,
		[this, &FrameTimes](int32 Index)
		{
			CaptureFrame(Index, FrameTimes.CalculateFrame(Index));
		});
	return true;
}

void FSequencerGhostTracker::CaptureFrame(int32 Index, const FFrameNumber& Frame)
{
	FGhostFrameData& Data = FrameCache.FindOrAdd(Frame);

	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		const TSharedPtr<UE::AIE::FArrayOfTransforms>& WorldTransforms = Pair.Value.WorldTransforms;
		if (WorldTransforms.IsValid() && WorldTransforms->Transforms.IsValidIndex(Index))
		{
			Data.Transforms.Add(Pair.Key, WorldTransforms->Transforms[Index]);
		}
	}
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		const TSharedPtr<UE::AIE::FArrayOfTransforms>& WorldTransforms = Pair.Value.WorldTransforms;
		if (WorldTransforms.IsValid() && WorldTransforms->Transforms.IsValidIndex(Index))
		{
			Data.Transforms.Add(Pair.Key, WorldTransforms->Transforms[Index]);
		}
	}

	// Leader component-space poses read at this frame, shared by their followers.
	TMap<const USkinnedMeshComponent*, TArray<FTransform>> LeaderPoses;
	auto ReadPose = [&LeaderPoses](USkeletalMeshComponent* Component, const USkeletalMesh* Mesh)
	{
		TSharedRef<TArray<FTransform>> Pose = MakeShared<TArray<FTransform>>();
		USkeletalMeshComponent* Leader = Cast<USkeletalMeshComponent>(Component->LeaderPoseComponent.Get());
		if (Leader && Leader != Component)
		{
			const TArray<FTransform>* LeaderPose = LeaderPoses.Find(Leader);
			if (!LeaderPose)
			{
				LeaderPose = &LeaderPoses.Add(Leader, Leader->GetComponentSpaceTransforms());
			}

			// Follower bones take the leader's mapped bone in component space; unmapped bones keep their ref pose under their parent.
			const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
			const TArray<FTransform>& RefPose = RefSkeleton.GetRefBonePose();
			const TArray<int32>& LeaderBoneMap = Component->GetLeaderBoneMap();
			TArray<FTransform> ComponentSpacePose;
			ComponentSpacePose.SetNum(RefPose.Num());
			Pose->SetNum(RefPose.Num());
			for (int32 BoneIndex = 0; BoneIndex < RefPose.Num(); ++BoneIndex)
			{
				const int32 ParentIndex = RefSkeleton.GetParentIndex(BoneIndex);
				const FTransform ParentTransform = ComponentSpacePose.IsValidIndex(ParentIndex) ? ComponentSpacePose[ParentIndex] : FTransform::Identity;
				const int32 LeaderIndex = LeaderBoneMap.IsValidIndex(BoneIndex) ? LeaderBoneMap[BoneIndex] : INDEX_NONE;
				ComponentSpacePose[BoneIndex] = LeaderPose->IsValidIndex(LeaderIndex) ? (*LeaderPose)[LeaderIndex] : RefPose[BoneIndex] * ParentTransform;
				(*Pose)[BoneIndex] = ComponentSpacePose[BoneIndex].GetRelativeTransform(ParentTransform);
			}
		}
		else
		{
			*Pose = Component->GetBoneSpaceTransforms();
		}

		return Pose;
	};

	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		const FGhostedSkeletal& Item = Pair.Value;
		USkeletalMeshComponent* Component = Cast<USkeletalMeshComponent>(Item.Actor.Component.Get());
		const USkeletalMesh* Mesh = Component ? Component->GetSkeletalMeshAsset() : nullptr;
		if (!Mesh || Item.KeptPoses.IsValid() || !Item.WorldTransforms.IsValid() || !Item.WorldTransforms->Transforms.IsValidIndex(Index))
		{
			continue;
		}

		const TSharedRef<TArray<FTransform>> Pose = ReadPose(Component, Mesh);
		if (Pose->Num() == Mesh->GetRefSkeleton().GetNum())
		{
			Data.Poses.Add(Pair.Key, Pose);
			Data.Transforms.Add(Pair.Key, Item.WorldTransforms->Transforms[Index]);
		}
	}

	for (const TPair<TWeakObjectPtr<USkeletalMeshComponent>, FGhostPoseSource>& Pair : PoseSources)
	{
		USkeletalMeshComponent* Component = Pair.Key.Get();
		const USkeletalMesh* Mesh = Component ? Component->GetSkeletalMeshAsset() : nullptr;
		const TSharedPtr<UE::AIE::FArrayOfTransforms>& WorldTransforms = Pair.Value.WorldTransforms;
		if (!Mesh || !WorldTransforms.IsValid() || !WorldTransforms->Transforms.IsValidIndex(Index))
		{
			continue;
		}

		const TSharedRef<TArray<FTransform>> Pose = ReadPose(Component, Mesh);
		if (Pose->Num() == Mesh->GetRefSkeleton().GetNum())
		{
			const TObjectKey<USkeletalMeshComponent> SourceKey(Component);
			Data.SourcePoses.Add(SourceKey, Pose);
			Data.SourceTransforms.Add(SourceKey, WorldTransforms->Transforms[Index]);
		}
	}
}

void FSequencerGhostTracker::RefreshSkeletalMeshesAtCurrentTime(const TSet<AActor*>& Actors)
{
	TSet<AActor*> Visited;
	for (AActor* Actor : Actors)
	{
		// Walk the actor and its attach parents, refreshing each skeletal mesh once.
		for (AActor* Current = Actor; Current && !Visited.Contains(Current); Current = Current->GetAttachParentActor())
		{
			Visited.Add(Current);
			TInlineComponentArray<USkeletalMeshComponent*> SkeletalComponents(Current);
			for (USkeletalMeshComponent* Component : SkeletalComponents)
			{
				Component->TickAnimation(0.0f, false);
				Component->RefreshBoneTransforms();
				Component->RefreshFollowerComponents();
				Component->UpdateComponentToWorld();
				Component->FinalizeBoneTransform();
				Component->MarkRenderTransformDirty();
				Component->MarkRenderDynamicDataDirty();
			}
		}
	}
}

void FSequencerGhostTracker::InvalidateFrameCache()
{
	FrameCache.Reset();
	MarkFramesDirty();
}

void FSequencerGhostTracker::TrimFrameCache()
{
	// Keep the drawn frames, and frames within one ghost range on either side of each set's range around the current frame.
	auto ShouldKeep = [this](const FFrameNumber& Frame)
	{
		for (const FGhostFrameSet& Set : FrameSets)
		{
			if (Set.Frames.Contains(Frame))
			{
				return true;
			}
			if (Set.Settings.GhostTiming == EGhostTiming::FrameStep)
			{
				const FFrameNumber Window(FMath::Max((Set.RangeEnd - Set.RangeStart).Value, FrameCacheTicksPerDisplayFrame.Value));
				if (Frame >= Set.RangeStart - Window && Frame <= Set.RangeEnd + Window)
				{
					return true;
				}
			}
		}
		return false;
	};

	for (auto It = FrameCache.CreateIterator(); It; ++It)
	{
		if (!ShouldKeep(It->Key))
		{
			It.RemoveCurrent();
		}
	}
}

void FSequencerGhostTracker::ComposeAndSubmit(const FFrameNumber& CurrentFrame)
{
	using namespace UE::AnimationGhosting;

	CachedGhosts.Reset();
	CachedGhostExpands.Reset();
	bHasExpandedGhosts = false;

	const USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();

	for (FGhostFrameSet& Set : FrameSets)
	{
		// Nearest and farthest drawn ghost frame on each side of the current frame, as distances in ticks.
		Set.PreNear = MAX_int32;
		Set.PreFar = 0;
		Set.PostNear = MAX_int32;
		Set.PostFar = 0;
		for (const FFrameNumber& Frame : Set.Frames)
		{
			const int32 Distance = FMath::Abs(Frame.Value - CurrentFrame.Value);
			int32& Near = Frame < CurrentFrame ? Set.PreNear : Set.PostNear;
			int32& Far = Frame < CurrentFrame ? Set.PreFar : Set.PostFar;
			Near = FMath::Min(Near, Distance);
			Far = FMath::Max(Far, Distance);
		}

		// With more ghost frames than outline bits, runs of neighbouring frames share a group, so every bit holds frames of similar fade.
		const int32 NumGhostFrames = (Set.NumSharedFrames > 0 ? Set.NumSharedFrames : Set.Frames.Num()) + 1;
		Set.FramesPerGroup = NumGhostFrames <= Set.NumOutlineBits
			? 1
			: FMath::DivideAndRoundUp(NumGhostFrames, FMath::Max(1, Set.NumOutlineBits - 2));

		// Ghosts of pins that keep their settings draw with those settings' render choices.
		Set.RenderOverride.Reset();
		if (Set.PinnedSettings.IsValid())
		{
			FGhostRenderOverride& RenderOverride = Set.RenderOverride.Emplace();
			RenderOverride.bShowGhostedObject = Set.Settings.bShowGhostedObject;
			RenderOverride.bUseOriginalMaterials = Set.Settings.bUseOriginalMaterials;
			RenderOverride.bShowOutline = Set.Settings.bShowOutline;
			RenderOverride.PreColor = Set.Settings.PreColor;
			RenderOverride.PostColor = Set.Settings.PostColor;
		}
	}

	// The fade runs from 0 at the nearest drawn ghost to 1 at the farthest drawn ghost of its side.
	auto SetSideAndFade = [&CurrentFrame](const FGhostFrameSet& Set, const FFrameNumber& Frame, FGhostInstanceDesc& Desc)
	{
		const bool bPre = Frame < CurrentFrame;
		Desc.Side = bPre ? EGhostSide::Pre : EGhostSide::Post;
		const int32 Near = bPre ? Set.PreNear : Set.PostNear;
		const int32 Far = bPre ? Set.PreFar : Set.PostFar;
		const int32 Distance = FMath::Abs(Frame.Value - CurrentFrame.Value);
		Desc.FadeAlpha = Far > Near ? FMath::Clamp(static_cast<float>(Distance - Near) / static_cast<float>(Far - Near), 0.0f, 1.0f) : 0.0f;
	};

	// Consecutive ghost frames get consecutive outline groups (distinct outline bits) within the set's run of bits; a frame keeps its group while scrubbing.
	// Key, mark and custom frame timing number their frames; stepping mode divides by the step.
	// Frames after the current frame are offset by one group when frames share groups, so a run never mixes pre and post frames.
	auto GetOutlineGroup = [&CurrentFrame](const FGhostFrameSet& Set, const FFrameNumber& Frame)
	{
		if (const int32* TimePosingBit = Set.TimePosingOutlineBits.Find(Frame))
		{
			return Set.FirstOutlineBit + *TimePosingBit;
		}
		const int32* KeyGroup = Set.OutlineGroups.Find(Frame);
		const int32 FrameIndex = KeyGroup ? *KeyGroup : FMath::FloorToInt32(static_cast<double>(Frame.Value) / Set.StepTicks);
		const int32 PostOffset = (Set.FramesPerGroup > 1 && Frame > CurrentFrame) ? 1 : 0;
		const int32 Group = FMath::FloorToInt32(static_cast<double>(FrameIndex) / Set.FramesPerGroup) + PostOffset;
		return Set.FirstOutlineBit + ((Group % Set.NumOutlineBits) + Set.NumOutlineBits) % Set.NumOutlineBits;
	};

	auto FindTransform = [this](const FFrameNumber& Frame, const FGuid& ItemGuid) -> const FTransform*
	{
		const FGhostFrameData* Data = FrameCache.Find(Frame);
		return Data ? Data->Transforms.Find(ItemGuid) : nullptr;
	};

	// Screen Space Expand: the pixels a ghost moves sideways, one step per drawn frame of its set counted out from the current frame.
	auto GetExpandPixels = [&CurrentFrame](const FGhostFrameSet& Set, const FFrameNumber& Frame)
	{
		if (!Set.Settings.bScreenSpaceExpand || Frame == CurrentFrame)
		{
			return 0;
		}
		const int32 FirstPostIndex = Algo::UpperBound(Set.Frames, CurrentFrame);
		const int32 Steps = Frame > CurrentFrame
			? FMath::Max(1, Algo::UpperBound(Set.Frames, Frame) - FirstPostIndex)
			: -FMath::Max(1, FirstPostIndex - Algo::LowerBound(Set.Frames, Frame));
		return Steps * FMath::Max(0, Set.Settings.ScreenSpaceExpandPixels);
	};

	// An implicit control moves with the skeletal ghost it lies inside.
	auto GetImplicitExpandPixels = [this, &GetExpandPixels](const USkeletalMeshComponent* Source, const FFrameNumber& Frame, int32 DefaultPixels)
	{
		for (const TPair<FGuid, FGhostedSkeletal>& SkeletalPair : GhostedSkeletals)
		{
			const FGhostFrameSet* SkeletalSet = SkeletalPair.Value.Actor.Component.Get() == Source ? FindFrameSet(SkeletalPair.Value.PinnedSettings) : nullptr;
			if (SkeletalSet && Algo::BinarySearch(SkeletalSet->Frames, Frame) != INDEX_NONE)
			{
				return GetExpandPixels(*SkeletalSet, Frame);
			}
		}
		return DefaultPixels;
	};

	// Adds a cached ghost with its Screen Space Expand pixels, world pivot and owning actor.
	auto AddGhost = [this](FGhostInstanceDesc&& Desc, int32 ExpandPixels, const FVector& ExpandPivot, const AActor* ExpandOwner)
	{
		FGhostExpand& Expand = CachedGhostExpands.AddDefaulted_GetRef();
		Expand.Pixels = ExpandPixels;
		Expand.LocalPivot = Desc.WorldTransform.InverseTransformPosition(ExpandPivot);
		Expand.Owner = FObjectKey(ExpandOwner);
		bHasExpandedGhosts |= ExpandPixels != 0;
		CachedGhosts.Add(MoveTemp(Desc));
	};

	// Selected control ghosts draw in this color, and a hovered overlay ghost in the other.
	const FLinearColor SelectedGhostColor(1.0f, 0.85f, 0.0f);
	const FLinearColor HoveredGhostColor(1.0f, 1.0f, 1.0f);

	// Skeletal components whose ghosts take clicks for the controls they pose.
	TSet<const USkeletalMeshComponent*> ImplicitSources;
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		if (Pair.Value.bImplicit && Pair.Value.ImplicitSource.IsValid())
		{
			ImplicitSources.Add(Pair.Value.ImplicitSource.Get());
		}
	}
	const USkeletalMeshComponent* HoveredComponent = HoveredSkeletalComponent.Get();

	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		// An implicit control whose own set is not drawn uses the first set for its fade and outline group.
		const FGhostFrameSet* Set = FindFrameSet(Pair.Value.PinnedSettings);
		if (!Set && Pair.Value.bImplicit)
		{
			Set = &FrameSets[0];
		}
		if (!Set)
		{
			continue;
		}

		UStaticMesh* ShapeStaticMesh = nullptr;
		USkeletalMesh* ShapeSkeletalMesh = nullptr;
		USkeletalMeshComponent* ShapePoseSource = nullptr;
		FTransform LocalShapeTransform;
		if (!GetControlShape(Pair.Value, ShapeStaticMesh, ShapeSkeletalMesh, LocalShapeTransform, ShapePoseSource))
		{
			continue;
		}
		const TObjectKey<USkeletalMeshComponent> ShapePoseSourceKey(ShapePoseSource);
		TSharedPtr<const TArray<FTransform>> ShapeRefPose;
		if (ShapeSkeletalMesh && !ShapePoseSource)
		{
			ShapeRefPose = GetShapeRefPose(ShapeSkeletalMesh);
		}

		// The live shape actor's material and color, for the original-materials option.
		TArray<TWeakObjectPtr<UMaterialInterface>> ShapeMaterials;
		UMaterialInterface* ShapeMaterial = nullptr;
		FName ShapeColorParameter;
		FLinearColor ShapeColor = FLinearColor::White;
		if (!ShapePoseSource && GetControlShapeOriginalMaterial(Pair.Value, ShapeMaterial, ShapeColorParameter, ShapeColor))
		{
			ShapeMaterials.Add(ShapeMaterial);
		}

		// An implicit control draws only where it is selected, and at the hovered frame of the skeletal ghost that poses it.
		const FGhostedControl& Item = Pair.Value;

		// The actor the control's rig is bound to.
		const UControlRig* ControlRig = Item.ControlRig.Get();
		const TSharedPtr<IControlRigObjectBinding> ObjectBinding = ControlRig ? ControlRig->GetObjectBinding() : nullptr;
		const USceneComponent* BoundComponent = ObjectBinding.IsValid() ? Cast<USceneComponent>(ObjectBinding->GetBoundObject()) : nullptr;
		const AActor* ControlOwner = BoundComponent ? BoundComponent->GetOwner() : nullptr;
		const bool bAllFrames = !Item.bImplicit || Item.bPinned || (Item.bSelected && Options->bShowGhostsOnSelection);
		const bool bAtHoveredFrame = Item.bImplicit && HoveredSkeletalFrame.IsSet() && HoveredComponent && Item.ImplicitSource.Get() == HoveredComponent;

		// The set's frames, and for an implicit control the hovered skeletal frame and the frames of its selected ghosts.
		TArray<FFrameNumber> ItemFrames = Set->Frames;
		if (Item.bImplicit)
		{
			if (bAtHoveredFrame)
			{
				ItemFrames.AddUnique(HoveredSkeletalFrame.GetValue());
			}
			for (const FGhostKey& SelectedGhost : SelectedGhosts)
			{
				if (SelectedGhost.ItemGuid == Pair.Key)
				{
					ItemFrames.AddUnique(SelectedGhost.Frame);
				}
			}
		}

		for (const FFrameNumber& Frame : ItemFrames)
		{
			const FGhostKey GhostKey{ Pair.Key, Frame };
			const bool bGhostSelected = SelectedGhosts.Contains(GhostKey);
			if (!bAllFrames && !bGhostSelected && !(bAtHoveredFrame && HoveredSkeletalFrame.GetValue() == Frame))
			{
				continue;
			}
			const FTransform* ControlTransform = FindTransform(Frame, Pair.Key);
			if (!ControlTransform)
			{
				continue;
			}
			FGhostInstanceDesc Desc;
			Desc.WorldTransform = LocalShapeTransform * (*ControlTransform);
			if (ShapeStaticMesh)
			{
				Desc.StaticMesh = ShapeStaticMesh;
			}
			else if (ShapePoseSource)
			{
				// Posed by its source component at this frame and drawn at that component's transform.
				const FGhostFrameData* Data = FrameCache.Find(Frame);
				const TSharedRef<const TArray<FTransform>>* SourcePose = Data ? Data->SourcePoses.Find(ShapePoseSourceKey) : nullptr;
				const FTransform* SourceTransform = Data ? Data->SourceTransforms.Find(ShapePoseSourceKey) : nullptr;
				if (!SourcePose || !SourceTransform)
				{
					continue;
				}
				Desc.MeshType = EGhostMeshType::SkeletalPose;
				Desc.SkeletalMesh = ShapeSkeletalMesh;
				Desc.BoneSpaceTransforms = *SourcePose;
				Desc.WorldTransform = *SourceTransform;
			}
			else
			{
				Desc.MeshType = EGhostMeshType::SkeletalPose;
				Desc.SkeletalMesh = ShapeSkeletalMesh;
				Desc.BoneSpaceTransforms = ShapeRefPose;
			}
			Desc.OwnerId = Pair.Key;
			Desc.Frame = Frame;
			Desc.OutlineGroup = GetOutlineGroup(*Set, Frame);
			Desc.bSelectable = Item.bImplicit || Set->Settings.bAllowGhostPosing;
			Desc.OriginalMaterials = ShapeMaterials;
			Desc.OriginalColorParameter = ShapeColorParameter;
			Desc.OriginalColor = ShapeColor;
			const bool bGhostHovered = HoveredGhost.IsSet() && HoveredGhost.GetValue() == GhostKey;
			if (bGhostSelected)
			{
				Desc.ColorOverride = SelectedGhostColor;
			}
			else if (bGhostHovered && Item.bImplicit)
			{
				Desc.ColorOverride = HoveredGhostColor;
			}
			if (Item.bImplicit)
			{
				// It lies inside the skeletal ghost of its frame.
				Desc.Overlay = (bGhostSelected || bGhostHovered) ? EGhostOverlay::Highlight : EGhostOverlay::PickOnly;
			}
			else if (bGhostSelected)
			{
				// A selected ghost is drawn in the selection color on its own, leaving its frame's other ghosts their color.
				Desc.Overlay = EGhostOverlay::Highlight;
			}
			SetSideAndFade(*Set, Frame, Desc);
			Desc.RenderOverride = Set->RenderOverride;
			int32 ExpandPixels = GetExpandPixels(*Set, Frame);
			if (Item.bImplicit)
			{
				ExpandPixels = GetImplicitExpandPixels(Item.ImplicitSource.Get(), Frame, ExpandPixels);
			}
			AddGhost(MoveTemp(Desc), ExpandPixels, ControlTransform->GetLocation(), ControlOwner);
		}
	}

	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		const FGhostedObject& Item = Pair.Value;
		const FGhostFrameSet* Set = FindFrameSet(Item.PinnedSettings);
		const UStaticMeshComponent* Component = Cast<UStaticMeshComponent>(Item.Actor.Component.Get());
		UStaticMesh* Mesh = Component ? Component->GetStaticMesh().Get() : nullptr;
		if (!Mesh || !Set)
		{
			continue;
		}
		const TArray<TWeakObjectPtr<UMaterialInterface>> Materials = GhostTrackerPrivate::GetComponentMaterials(Component);

		for (const FFrameNumber& Frame : Set->Frames)
		{
			const FTransform* WorldTransform = FindTransform(Frame, Pair.Key);
			if (!WorldTransform)
			{
				continue;
			}
			FGhostInstanceDesc Desc;
			Desc.StaticMesh = Mesh;
			Desc.OriginalMaterials = Materials;
			Desc.WorldTransform = *WorldTransform;
			Desc.OwnerId = Pair.Key;
			Desc.Frame = Frame;
			Desc.OutlineGroup = GetOutlineGroup(*Set, Frame);
			SetSideAndFade(*Set, Frame, Desc);
			Desc.RenderOverride = Set->RenderOverride;
			AddGhost(MoveTemp(Desc), GetExpandPixels(*Set, Frame), WorldTransform->TransformPosition(Mesh->GetBounds().Origin), Component->GetOwner());
		}
	}

	// Component-space bone transforms of the pose whose center is being found.
	TArray<FTransform> PoseScratch;

	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		const FGhostFrameSet* Set = FindFrameSet(Pair.Value.PinnedSettings);
		const USkeletalMeshComponent* Component = Cast<USkeletalMeshComponent>(Pair.Value.Actor.Component.Get());
		USkeletalMesh* Mesh = Component ? Component->GetSkeletalMeshAsset() : nullptr;
		if (!Mesh || !Set)
		{
			continue;
		}
		const TArray<TWeakObjectPtr<UMaterialInterface>> Materials = GhostTrackerPrivate::GetComponentMaterials(Component);

		const FSequencerGhostPoses* KeptPoses = Pair.Value.KeptPoses.Get();
		const int32 NumBones = Mesh->GetRefSkeleton().GetNum();

		for (const FFrameNumber& Frame : Set->Frames)
		{
			TSharedPtr<const TArray<FTransform>> Pose;
			FTransform WorldTransform;
			if (KeptPoses)
			{
				const FSequencerGhostPose* KeptPose = KeptPoses->Poses.Find(Frame);
				if (!KeptPose || !KeptPose->BoneSpaceTransforms.IsValid() || KeptPose->BoneSpaceTransforms->Num() != NumBones)
				{
					continue;
				}
				Pose = KeptPose->BoneSpaceTransforms;
				WorldTransform = KeptPose->ComponentTransform;
			}
			else
			{
				const FGhostFrameData* Data = FrameCache.Find(Frame);
				const FTransform* CachedTransform = Data ? Data->Transforms.Find(Pair.Key) : nullptr;
				const TSharedRef<const TArray<FTransform>>* CachedPose = Data ? Data->Poses.Find(Pair.Key) : nullptr;
				if (!CachedTransform || !CachedPose)
				{
					continue;
				}
				Pose = *CachedPose;
				WorldTransform = *CachedTransform;
			}
			FGhostInstanceDesc Desc;
			Desc.MeshType = EGhostMeshType::SkeletalPose;
			Desc.SkeletalMesh = Mesh;
			Desc.BoneSpaceTransforms = Pose;
			Desc.OriginalMaterials = Materials;
			Desc.WorldTransform = WorldTransform;
			Desc.OwnerId = Pair.Key;
			Desc.Frame = Frame;
			Desc.OutlineGroup = GetOutlineGroup(*Set, Frame);
			// Hovering it shows the controls it poses at its frame; those then take the clicks instead.
			const bool bShowsControls = HoveredComponent == Component && HoveredSkeletalFrame.IsSet() && HoveredSkeletalFrame.GetValue() == Frame;
			Desc.bSelectable = !KeptPoses && Set->Settings.bAllowGhostPosing && ImplicitSources.Contains(Component) && !bShowsControls;
			SetSideAndFade(*Set, Frame, Desc);
			Desc.RenderOverride = Set->RenderOverride;
			const int32 ExpandPixels = GetExpandPixels(*Set, Frame);
			const FVector ExpandPivot = ExpandPixels != 0
				? WorldTransform.TransformPosition(GhostTrackerPrivate::GetPoseCenter(Mesh->GetRefSkeleton(), *Pose, PoseScratch))
				: WorldTransform.GetLocation();
			AddGhost(MoveTemp(Desc), ExpandPixels, ExpandPivot, Component->GetOwner());
		}
	}

	SubmitGhosts();
}

void FSequencerGhostTracker::GatherControlKeyTimes(const FGhostedControl& Item, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const
{
	const UControlRig* ControlRig = Item.ControlRig.Get();
	if (const UMovieSceneControlRigParameterTrack* Track = Item.Track.Get(); Track && ControlRig)
	{
		for (const UMovieSceneSection* Section : Track->GetAllSections())
		{
			GhostTrackerPrivate::GatherChannelKeyTimes(
				FControlRigSequencerHelpers::GetFloatChannels(ControlRig, Item.ControlName, Section), RangeStart, RangeEnd, OutTimes);
			GhostTrackerPrivate::GatherChannelKeyTimes(
				FControlRigSequencerHelpers::GetIntegerChannels(ControlRig, Item.ControlName, Section), RangeStart, RangeEnd, OutTimes);
			GhostTrackerPrivate::GatherChannelKeyTimes(
				FControlRigSequencerHelpers::GetByteChannels(ControlRig, Item.ControlName, Section), RangeStart, RangeEnd, OutTimes);
		}
	}
}

void FSequencerGhostTracker::GatherObjectKeyTimes(const FGhostedObject& Item, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const
{
	if (const UMovieSceneTrack* Track = Item.Track.Get())
	{
		for (UMovieSceneSection* Section : Track->GetAllSections())
		{
			if (!Section)
			{
				continue;
			}
			FMovieSceneChannelProxy& ChannelProxy = Section->GetChannelProxy();
			GhostTrackerPrivate::GatherChannelKeyTimes(ChannelProxy.GetChannels<FMovieSceneDoubleChannel>(), RangeStart, RangeEnd, OutTimes);
			GhostTrackerPrivate::GatherChannelKeyTimes(ChannelProxy.GetChannels<FMovieSceneFloatChannel>(), RangeStart, RangeEnd, OutTimes);
		}
	}
}

bool FSequencerGhostTracker::GatherBindingKeyTimes(UMovieScene* MovieScene, const FGuid& BindingGuid, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes,
	bool bControlRigTracksOnly)
{
	if (!MovieScene)
	{
		return false;
	}

	bool bFoundTrack = false;
	for (const FMovieSceneBinding& Binding : static_cast<const UMovieScene*>(MovieScene)->GetBindings())
	{
		// The binding itself plus any child bindings (e.g. its components).
		const FGuid& Guid = Binding.GetObjectGuid();
		const FMovieScenePossessable* Possessable = MovieScene->FindPossessable(Guid);
		if (Guid != BindingGuid && !(Possessable && Possessable->GetParent() == BindingGuid))
		{
			continue;
		}

		for (const UMovieSceneTrack* Track : Binding.GetTracks())
		{
			if (!Track || (bControlRigTracksOnly && !Track->IsA<UMovieSceneControlRigParameterTrack>()))
			{
				continue;
			}
			bFoundTrack = true;
			for (UMovieSceneSection* Section : Track->GetAllSections())
			{
				if (!Section)
				{
					continue;
				}
				FMovieSceneChannelProxy& ChannelProxy = Section->GetChannelProxy();
				GhostTrackerPrivate::GatherChannelKeyTimes(ChannelProxy.GetChannels<FMovieSceneDoubleChannel>(), RangeStart, RangeEnd, OutTimes);
				GhostTrackerPrivate::GatherChannelKeyTimes(ChannelProxy.GetChannels<FMovieSceneFloatChannel>(), RangeStart, RangeEnd, OutTimes);
			}
		}
	}
	return bFoundTrack;
}

void FSequencerGhostTracker::GatherTimingTimes(ISequencer& Sequencer, const FGhostFrameSet& Set, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const
{
	const EGhostTiming Timing = Set.Settings.GhostTiming;
	auto AddIfInRange = [&RangeStart, &RangeEnd, &OutTimes](const FFrameNumber& Time)
	{
		if (Time >= RangeStart && Time <= RangeEnd)
		{
			OutTimes.Add(Time);
		}
	};

	if (Timing == EGhostTiming::OnMarks)
	{
		// Single marks add their frame; ranged marks add their start and end.
		for (const FMovieSceneMarkedFrame& Mark : Sequencer.GetMarkedFrames())
		{
			AddIfInRange(Mark.GetStartFrame());
			AddIfInRange(Mark.GetEndFrame());
		}
		return;
	}

	if (Timing != EGhostTiming::OnKeys)
	{
		return;
	}

	// Union of the keys of every visible ghosted control.
	bool bHasControls = false;
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		// Controls tracked only for a skeletal ghost add no key times.
		const bool bImplicitOnly = Pair.Value.bImplicit && !Pair.Value.bPinned && !Pair.Value.bSelected;
		if (Pair.Value.PinnedSettings == Set.PinnedSettings && !bImplicitOnly
			&& GhostTrackerPrivate::IsControlVisible(Pair.Value.ControlRig.Get(), Pair.Value.ControlName))
		{
			GatherControlKeyTimes(Pair.Value, RangeStart, RangeEnd, OutTimes);
			bHasControls = true;
		}
	}
	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		if (Pair.Value.PinnedSettings == Set.PinnedSettings)
		{
			GatherObjectKeyTimes(Pair.Value, RangeStart, RangeEnd, OutTimes);
		}
	}

	// Skeletal meshes share the control keys; without ghosted controls they use every control key on their Control Rig tracks,
	// or all of the binding's keys when it has no Control Rig track.
	if (!bHasControls)
	{
		UMovieSceneSequence* Sequence = Sequencer.GetFocusedMovieSceneSequence();
		UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
		for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
		{
			if (Pair.Value.PinnedSettings != Set.PinnedSettings)
			{
				continue;
			}
			if (!GatherBindingKeyTimes(MovieScene, Pair.Value.BindingGuid, RangeStart, RangeEnd, OutTimes, /*bControlRigTracksOnly*/ true))
			{
				GatherBindingKeyTimes(MovieScene, Pair.Value.BindingGuid, RangeStart, RangeEnd, OutTimes);
			}
		}
	}
}

void FSequencerGhostTracker::BindControlRigDelegates(UControlRig* InControlRig)
{
	if (InControlRig && !ControlSelectedHandles.Contains(InControlRig))
	{
		const FDelegateHandle Handle = InControlRig->ControlSelected().AddRaw(this, &FSequencerGhostTracker::OnControlSelected);
		ControlSelectedHandles.Add(InControlRig, Handle);
	}
}

void FSequencerGhostTracker::OnMovieSceneDataChanged(EMovieSceneDataChangeType DataChangeType)
{
	// Any data edit invalidates every cached frame.
	InvalidateFrameCache();
}

void FSequencerGhostTracker::OnSequencerSelectionChanged(TArray<FGuid> ObjectGuids)
{
	MarkItemsDirty();
}

void FSequencerGhostTracker::OnActivateSequence(FMovieSceneSequenceIDRef ActiveInstanceId)
{
	bSequenceActivated = true;
}

bool FSequencerGhostTracker::ConsumeSequenceActivated()
{
	const bool bWasActivated = bSequenceActivated;
	bSequenceActivated = false;
	return bWasActivated;
}

void FSequencerGhostTracker::OnControlSelected(UControlRig* InControlRig, FRigControlElement* InControlElement, bool bSelected)
{
	MarkItemsDirty();
}

void FSequencerGhostTracker::OnObjectsReplaced(const TMap<UObject*, UObject*>& ReplacementMap)
{
	bool bChanged = false;
	for (TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		UControlRig* OldControlRig = Pair.Value.ControlRig.GetEvenIfUnreachable();
		if (UObject* const* Replacement = ReplacementMap.Find(OldControlRig))
		{
			UControlRig* NewControlRig = Cast<UControlRig>(*Replacement);
			Pair.Value.ControlRig = NewControlRig;

			// The selection delegate moves from the replaced rig to the new one.
			FDelegateHandle OldHandle;
			if (OldControlRig && ControlSelectedHandles.RemoveAndCopyValue(OldControlRig, OldHandle))
			{
				OldControlRig->ControlSelected().Remove(OldHandle);
			}
			BindControlRigDelegates(NewControlRig);
			bChanged = true;
		}
	}
	for (TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		if (UObject* const* Replacement = ReplacementMap.Find(Pair.Value.Actor.Component.GetEvenIfUnreachable()))
		{
			Pair.Value.Actor.Component = Cast<USceneComponent>(*Replacement);
			Pair.Value.Actor.Actor = Pair.Value.Actor.Component.IsValid() ? Pair.Value.Actor.Component->GetOwner() : nullptr;
			bChanged = true;
		}
	}
	for (TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		if (UObject* const* Replacement = ReplacementMap.Find(Pair.Value.Actor.Component.GetEvenIfUnreachable()))
		{
			Pair.Value.Actor.Component = Cast<USkeletalMeshComponent>(*Replacement);
			Pair.Value.Actor.Actor = Pair.Value.Actor.Component.IsValid() ? Pair.Value.Actor.Component->GetOwner() : nullptr;
			bChanged = true;
		}
	}

	if (bChanged)
	{
		MarkItemsDirty();
		InvalidateFrameCache();
	}
}

bool FSequencerGhostTracker::IsActorRelevant(const AActor* InActor) const
{
	if (!InActor || bIsEvaluatingFrames)
	{
		return false;
	}

	// Checks the actor against each tracked actor and that actor's attach parents.
	auto IsInAttachChain = [InActor](const AActor* TrackedActor)
	{
		for (const AActor* Current = TrackedActor; Current; Current = Current->GetAttachParentActor())
		{
			if (Current == InActor)
			{
				return true;
			}
		}
		return false;
	};

	for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		const USceneComponent* Component = Pair.Value.Actor.Component.Get();
		if (Component && IsInAttachChain(Component->GetOwner()))
		{
			return true;
		}
	}
	for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		const USceneComponent* Component = Pair.Value.Actor.Component.Get();
		if (Component && IsInAttachChain(Component->GetOwner()))
		{
			return true;
		}
	}
	for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		const UControlRig* ControlRig = Pair.Value.ControlRig.Get();
		const TSharedPtr<IControlRigObjectBinding> ObjectBinding = ControlRig ? ControlRig->GetObjectBinding() : nullptr;
		const USceneComponent* Component = ObjectBinding.IsValid() ? Cast<USceneComponent>(ObjectBinding->GetBoundObject()) : nullptr;
		if (Component && IsInAttachChain(Component->GetOwner()))
		{
			return true;
		}
	}
	return false;
}

void FSequencerGhostTracker::OnActorMoved(AActor* InActor)
{
	if (IsActorRelevant(InActor))
	{
		InvalidateFrameCache();
	}
}

void FSequencerGhostTracker::OnActorsMoved(TArray<AActor*>& InActors)
{
	for (AActor* Actor : InActors)
	{
		if (IsActorRelevant(Actor))
		{
			InvalidateFrameCache();
			return;
		}
	}
}

void FSequencerGhostTracker::OnGhostOptionChanged(FName PropertyName)
{
	static const FName ShowSelectionName = GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhostsOnSelection);
	static const FName ShowGhostsName = GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bShowGhosts);

	if (PropertyName == ShowGhostsName)
	{
		// Activation/deactivation is the manager's job.
		return;
	}


	if (PropertyName == ShowSelectionName || PropertyName == GET_MEMBER_NAME_CHECKED(USequencerGhostToolOptions, bAllowGhostPosing))
	{
		MarkItemsDirty();
	}
	MarkFramesDirty();
}

void FSequencerGhostTracker::OnPinSelection(TSharedPtr<const FSequencerGhostSettings> InSettings, bool bKeepPoses)
{
	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	const TArray<FGuid> SelectedItems = ResolveSelectionToItems(/*bAddMissing*/ true, /*bIncludeControlledSkeletals*/ true);

	if (InSettings.IsValid())
	{
		// Items that can't keep poses keep a copy of the settings, so they stay out of the kept poses' frame set.
		const TSharedPtr<const FSequencerGhostSettings> UnposedSettings = bKeepPoses ? MakeShared<const FSequencerGhostSettings>(*InSettings) : InSettings;

		// Each selected item is pinned again as a new item that keeps the settings.
		TArray<FSavedGhostPin> Pins;
		for (const FGuid& Guid : SelectedItems)
		{
			FSavedGhostPin Pin;
			Pin.Settings = GhostedSkeletals.Contains(Guid) ? InSettings : UnposedSettings;
			if (const FGhostedControl* Control = GhostedControls.Find(Guid))
			{
				// Hidden controls are not pinned.
				if (!GhostTrackerPrivate::IsControlVisible(Control->ControlRig.Get(), Control->ControlName))
				{
					continue;
				}
				Pin.Type = FSavedGhostPin::EType::Control;
				Pin.ControlRig = Control->ControlRig;
				Pin.ControlName = Control->ControlName;
				Pin.ControlTrack = Control->Track;
			}
			else if (const FGhostedObject* Object = GhostedObjects.Find(Guid))
			{
				Pin.Type = FSavedGhostPin::EType::Object;
				Pin.Actor = Object->Actor;
				Pin.ObjectTrack = Object->Track;
			}
			else if (const FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(Guid))
			{
				Pin.Type = FSavedGhostPin::EType::Skeletal;
				Pin.Actor = Skeletal->Actor;
				Pin.BindingGuid = Skeletal->BindingGuid;
			}
			else
			{
				continue;
			}
			Pins.Add(MoveTemp(Pin));
		}
		TArray<FGuid> PinnedItems;
		RestorePinnedItems(Pins, &PinnedItems);
		MarkItemsDirty();
		if (bKeepPoses)
		{
			KeepCurrentPoses(PinnedItems);
		}
		return;
	}

	for (const FGuid& Guid : SelectedItems)
	{
		FText DisplayName;
		if (FGhostedControl* Control = GhostedControls.Find(Guid))
		{
			// Hidden controls are not pinned.
			if (!GhostTrackerPrivate::IsControlVisible(Control->ControlRig.Get(), Control->ControlName))
			{
				continue;
			}
			Control->bPinned = true;
			DisplayName = Control->DisplayName;
		}
		else if (FGhostedObject* Object = GhostedObjects.Find(Guid))
		{
			Object->bPinned = true;
			DisplayName = Object->DisplayName;
		}
		else if (FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(Guid))
		{
			Skeletal->bPinned = true;
			DisplayName = Skeletal->DisplayName;
		}
		Options->AddPinned({ DisplayName, Guid });
	}
	MarkItemsDirty();
}

void FSequencerGhostTracker::OnUnPinSelection()
{
	USequencerGhostToolOptions* Options = USequencerGhostToolOptions::GetGhostOptions();
	const TArray<FGuid> SelectedItems = ResolveSelectionToItems(/*bAddMissing*/ true, /*bIncludeControlledSkeletals*/ true);

	// The selected items, and the items of the same controls and components that keep settings.
	TArray<FGuid> ItemsToUnpin = SelectedItems;
	for (const FGuid& Guid : SelectedItems)
	{
		if (const FGhostedControl* Control = GhostedControls.Find(Guid))
		{
			for (const TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
			{
				if (Pair.Value.ControlRig == Control->ControlRig && Pair.Value.ControlName == Control->ControlName)
				{
					ItemsToUnpin.AddUnique(Pair.Key);
				}
			}
		}
		else if (const FGhostedObject* Object = GhostedObjects.Find(Guid))
		{
			for (const TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
			{
				if (Pair.Value.Actor == Object->Actor)
				{
					ItemsToUnpin.AddUnique(Pair.Key);
				}
			}
		}
		else if (const FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(Guid))
		{
			for (const TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
			{
				if (Pair.Value.Actor.Component == Skeletal->Actor.Component)
				{
					ItemsToUnpin.AddUnique(Pair.Key);
				}
			}
		}
	}

	for (const FGuid& Guid : ItemsToUnpin)
	{
		// Broadcasts OnDeletePinned, which performs the actual unpin in every tracker.
		Options->DeletePinnedByGuid(Guid);
	}
	MarkItemsDirty();
}

void FSequencerGhostTracker::OnDeletePinned(FGuid InGuid)
{
	if (FGhostedControl* Control = GhostedControls.Find(InGuid))
	{
		Control->bPinned = false;
		MarkItemsDirty();
	}
	else if (FGhostedObject* Object = GhostedObjects.Find(InGuid))
	{
		Object->bPinned = false;
		MarkItemsDirty();
	}
	else if (FGhostedSkeletal* Skeletal = GhostedSkeletals.Find(InGuid))
	{
		Skeletal->bPinned = false;
		MarkItemsDirty();
	}
}

void FSequencerGhostTracker::OnDeleteAllPinned()
{
	for (TPair<FGuid, FGhostedControl>& Pair : GhostedControls)
	{
		Pair.Value.bPinned = false;
	}
	for (TPair<FGuid, FGhostedObject>& Pair : GhostedObjects)
	{
		Pair.Value.bPinned = false;
	}
	for (TPair<FGuid, FGhostedSkeletal>& Pair : GhostedSkeletals)
	{
		Pair.Value.bPinned = false;
	}
	MarkItemsDirty();
}

} // namespace SequencerAnimTools
} // namespace UE
