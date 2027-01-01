// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SequencerPivotFrameItems.h"

#include "Algo/StableSort.h"
#include "Components/SceneComponent.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "ControlRig.h"
#include "ControlRigSequencerEditorLibrary.h"
#include "EditMode/ControlRigSelectionTimes.h"
#include "GameFramework/Actor.h"
#include "Ghosts/SequencerGhostManager.h"
#include "Ghosts/SequencerGhostTracker.h"
#include "ISequencer.h"
#include "LevelSequence.h"
#include "Misc/FrameNumber.h"
#include "Modules/ModuleManager.h"
#include "MotionTrailInteraction.h"
#include "MovieSceneTimeUnit.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigHierarchyElements.h"
#include "Sequencer/SequencerTrailHierarchy.h"
#include "SequencerAnimToolsModule.h"
#include "Templates/Tuple.h"

namespace UE
{
namespace SequencerAnimTools
{

namespace PivotFrameItemsPrivate
{

static bool IsSameTarget(const FPivotFrameItem& A, const FPivotFrameItem& B)
{
	return A.ControlRig == B.ControlRig && A.ControlName == B.ControlName && A.Actor == B.Actor && A.Frame == B.Frame;
}

// The rig, control, actor and frame of an item.
using FTargetKey = TTuple<const UControlRig*, FName, const AActor*, FFrameNumber>;

// Adds a control item (no actor) or an actor item (no control) unless the list already has it at the frame.
static void AddUniqueTarget(TArray<FPivotFrameItem>& Items, TSet<FTargetKey>& AddedTargets, UControlRig* ControlRig, const FName& ControlName, AActor* Actor, FFrameNumber Frame)
{
	bool bAlreadyAdded = false;
	AddedTargets.Add(FTargetKey(ControlRig, ControlName, Actor, Frame), &bAlreadyAdded);
	if (bAlreadyAdded)
	{
		return;
	}
	FPivotFrameItem& Item = Items.AddDefaulted_GetRef();
	Item.ControlRig = ControlRig;
	Item.ControlName = ControlName;
	Item.Actor = Actor;
	Item.Frame = Frame;
}

static bool IsTransformControl(UControlRig* ControlRig, const FName& ControlName)
{
	const FRigControlElement* Element = ControlRig ? ControlRig->FindControl(ControlName) : nullptr;
	const URigHierarchy* Hierarchy = ControlRig ? ControlRig->GetHierarchy() : nullptr;
	if (!Element || !Hierarchy || Element->IsAnimationChannel())
	{
		return false;
	}
	switch (Hierarchy->GetControlType(Element))
	{
	case ERigControlType::Position:
	case ERigControlType::Rotator:
	case ERigControlType::Scale:
	case ERigControlType::Transform:
	case ERigControlType::TransformNoScale:
	case ERigControlType::EulerTransform:
		return true;
	default:
		return false;
	}
}

// The actor a trail key target moves: the owner of a component that is its root component.
static AActor* GetTrailKeyActor(const FTrailKeyTarget& Target)
{
	const USceneComponent* Component = Target.Component.Get();
	AActor* Actor = Component ? Component->GetOwner() : nullptr;
	return (Actor && Actor->GetRootComponent() == Component) ? Actor : nullptr;
}

// True for the trail key of a transform control or of an actor's root component.
static bool IsPivotTrailKeyTarget(const FTrailKeyTarget& Target)
{
	if (UControlRig* ControlRig = Target.ControlRig.Get())
	{
		return IsTransformControl(ControlRig, Target.ControlName);
	}
	return GetTrailKeyActor(Target) != nullptr;
}

static void SetItemTransform(FPivotFrameItem& Item, const FTransform& World)
{
	Item.StartWorld = World;
	Item.CurrentWorld = World;
	Item.bHasTransform = true;
}

} // namespace PivotFrameItemsPrivate

void GatherPivotFrameTargets(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs, TArray<FPivotFrameItem>& OutItems)
{
	using namespace PivotFrameItemsPrivate;

	OutItems.Reset();
	TSet<FTargetKey> AddedTargets;

	// Controls selected at ghost frames.
	const UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
	for (const TWeakObjectPtr<UControlRig>& WeakControlRig : ControlRigs)
	{
		UControlRig* ControlRig = WeakControlRig.Get();
		if (!ControlRig)
		{
			continue;
		}
		for (const FName& ControlName : ControlRig->CurrentControlSelection())
		{
			if (!IsTransformControl(ControlRig, ControlName))
			{
				continue;
			}
			for (const FFrameNumber& Frame : SelectionTimes.GetTimes(ControlRig, ControlName))
			{
				AddUniqueTarget(OutItems, AddedTargets, ControlRig, ControlName, nullptr, Frame);
			}
		}
	}

	// Selected trail keys of controls, and of actors through their root component.
	const UMotionTrailInteraction* Trails = UMotionTrailInteraction::Get();
	FTrailHierarchy* Hierarchy = (Trails && Trails->IsRunning() && Sequencer) ? Trails->GetHierarchyForSequencer(Sequencer.Get()) : nullptr;
	if (Hierarchy && Trails->IsHierarchyActive(Hierarchy))
	{
		TArray<FTrailKeyTarget> Targets;
		static_cast<const FSequencerTrailHierarchy*>(Hierarchy)->GetSelectedKeyTargets(Targets);
		for (const FTrailKeyTarget& Target : Targets)
		{
			if (!IsPivotTrailKeyTarget(Target))
			{
				continue;
			}
			if (UControlRig* ControlRig = Target.ControlRig.Get())
			{
				AddUniqueTarget(OutItems, AddedTargets, ControlRig, Target.ControlName, nullptr, Target.Frame);
			}
			else
			{
				AddUniqueTarget(OutItems, AddedTargets, nullptr, NAME_None, GetTrailKeyActor(Target), Target.Frame);
			}
		}
	}

	Algo::StableSort(OutItems, [](const FPivotFrameItem& A, const FPivotFrameItem& B)
	{
		return A.Frame < B.Frame;
	});
}

void ReadPivotFrameTransforms(const TSharedPtr<ISequencer>& Sequencer, ULevelSequence* LevelSequence, TArrayView<FPivotFrameItem> Items,
	bool bEvaluateGhostItems, bool bEvaluateOtherItems)
{
	using namespace PivotFrameItemsPrivate;

	const FSequencerAnimToolsModule* Module = FModuleManager::GetModulePtr<FSequencerAnimToolsModule>(TEXT("SequencerAnimTools"));
	const FSequencerGhostManager* GhostManager = Module ? Module->GetGhostManager() : nullptr;

	// Indices of the items to evaluate, per control and per actor.
	TMap<TPair<UControlRig*, FName>, TArray<int32>> ControlItems;
	TMap<AActor*, TArray<int32>> ActorItems;
	for (int32 Index = 0; Index < Items.Num(); ++Index)
	{
		FPivotFrameItem& Item = Items[Index];
		UControlRig* ControlRig = Item.ControlRig.Get();

		Item.GhostItem.Invalidate();
		bool bRead = false;
		if (GhostManager && ControlRig)
		{
			const FGuid GhostItem = GhostManager->FindControlItem(ControlRig, Item.ControlName);
			const FSequencerGhostTracker* Tracker = GhostItem.IsValid() ? GhostManager->FindTrackerForItem(GhostItem) : nullptr;
			FTransform ControlWorld;
			if (Tracker && Tracker->GetGhostControlWorldTransform(FGhostKey{ GhostItem, Item.Frame }, ControlWorld))
			{
				Item.GhostItem = GhostItem;
				if (Tracker->IsFrameCacheCurrent())
				{
					SetItemTransform(Item, ControlWorld);
					bRead = true;
				}
			}
		}

		if (bRead || !(Item.GhostItem.IsValid() ? bEvaluateGhostItems : bEvaluateOtherItems))
		{
			continue;
		}
		if (ControlRig)
		{
			ControlItems.FindOrAdd(TPair<UControlRig*, FName>(ControlRig, Item.ControlName)).Add(Index);
		}
		else if (AActor* Actor = Item.Actor.Get())
		{
			ActorItems.FindOrAdd(Actor).Add(Index);
		}
	}

	if (!Sequencer || !LevelSequence)
	{
		return;
	}

	TArray<FFrameNumber> Frames;
	const auto SetFrames = [&Frames, &Items](const TArray<int32>& Indices)
	{
		Frames.Reset(Indices.Num());
		for (const int32 Index : Indices)
		{
			Frames.Add(Items[Index].Frame);
		}
	};
	const auto SetTransforms = [&Items](const TArray<int32>& Indices, const TArray<FTransform>& Transforms)
	{
		// A read that does not return every frame leaves its items without a transform.
		const bool bReadAll = Transforms.Num() == Indices.Num();
		for (int32 Index = 0; Index < Indices.Num(); ++Index)
		{
			if (bReadAll)
			{
				SetItemTransform(Items[Indices[Index]], Transforms[Index]);
			}
			else
			{
				Items[Indices[Index]].bHasTransform = false;
			}
		}
	};

	for (const TPair<TPair<UControlRig*, FName>, TArray<int32>>& Pair : ControlItems)
	{
		if (IsTransformControl(Pair.Key.Key, Pair.Key.Value))
		{
			SetFrames(Pair.Value);
			SetTransforms(Pair.Value, UControlRigSequencerEditorLibrary::GetControlRigWorldTransforms(LevelSequence, Pair.Key.Key, Pair.Key.Value, Frames, EMovieSceneTimeUnit::TickResolution));
		}
	}
	for (const TPair<AActor*, TArray<int32>>& Pair : ActorItems)
	{
		SetFrames(Pair.Value);
		SetTransforms(Pair.Value, UControlRigSequencerEditorLibrary::GetActorWorldTransforms(LevelSequence, Pair.Key, Frames, EMovieSceneTimeUnit::TickResolution));
	}
}

void GatherPivotFrameItems(const TSharedPtr<ISequencer>& Sequencer, ULevelSequence* LevelSequence, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs,
	TArray<FPivotFrameItem>& OutItems)
{
	GatherPivotFrameTargets(Sequencer, ControlRigs, OutItems);
	ReadPivotFrameTransforms(Sequencer, LevelSequence, OutItems, /*bEvaluateGhostItems*/ true, /*bEvaluateOtherItems*/ true);
}

bool HasPivotFrameSelection(const TSharedPtr<ISequencer>& Sequencer, TConstArrayView<TWeakObjectPtr<UControlRig>> ControlRigs)
{
	TArray<FPivotFrameItem> Items;
	GatherPivotFrameTargets(Sequencer, ControlRigs, Items);
	return Items.Num() > 0;
}

bool HasPivotTrailKeyTargets(const FSequencerTrailHierarchy& Hierarchy)
{
	TArray<FTrailKeyTarget> Targets;
	Hierarchy.GetSelectedKeyTargets(Targets);
	return Targets.ContainsByPredicate(&PivotFrameItemsPrivate::IsPivotTrailKeyTarget);
}

bool HaveSamePivotFrameTargets(TConstArrayView<FPivotFrameItem> A, TConstArrayView<FPivotFrameItem> B)
{
	if (A.Num() != B.Num())
	{
		return false;
	}
	for (int32 Index = 0; Index < A.Num(); ++Index)
	{
		if (!PivotFrameItemsPrivate::IsSameTarget(A[Index], B[Index]))
		{
			return false;
		}
	}
	return true;
}

} // namespace SequencerAnimTools
} // namespace UE
