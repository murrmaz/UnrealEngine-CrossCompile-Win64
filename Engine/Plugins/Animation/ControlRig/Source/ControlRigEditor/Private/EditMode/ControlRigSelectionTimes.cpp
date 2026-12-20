// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "EditMode/ControlRigSelectionTimes.h"

#include "ControlRig.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/RigHierarchyElementDefines.h"
#include "Rigs/RigHierarchyElements.h"

namespace UE::ControlRigEditor
{

FControlRigSelectionTimes& FControlRigSelectionTimes::Get()
{
	static FControlRigSelectionTimes Instance;
	return Instance;
}

void FControlRigSelectionTimes::SetTimes(const UControlRig* InControlRig, FName InControlName, TConstArrayView<FFrameNumber> InFrames)
{
	if (!InControlRig)
	{
		return;
	}

	// Drop rigs that no longer exist.
	for (auto It = TimesPerRig.CreateIterator(); It; ++It)
	{
		if (!It->Key.IsValid())
		{
			It.RemoveCurrent();
		}
	}

	TMap<FName, TArray<FFrameNumber>>* RigTimes = TimesPerRig.Find(InControlRig);
	const TArray<FFrameNumber>* OldFrames = RigTimes ? RigTimes->Find(InControlName) : nullptr;
	if (InFrames.IsEmpty())
	{
		if (!OldFrames)
		{
			return;
		}
		RigTimes->Remove(InControlName);
		if (RigTimes->IsEmpty())
		{
			TimesPerRig.Remove(InControlRig);
		}
	}
	else
	{
		TArray<FFrameNumber> NewFrames(InFrames);
		NewFrames.Sort();
		if (OldFrames && *OldFrames == NewFrames)
		{
			return;
		}
		TimesPerRig.FindOrAdd(InControlRig).Add(InControlName, MoveTemp(NewFrames));
	}

	OnChangedDelegate.Broadcast(InControlRig, InControlName);
}

TConstArrayView<FFrameNumber> FControlRigSelectionTimes::GetTimes(const UControlRig* InControlRig, FName InControlName) const
{
	const TMap<FName, TArray<FFrameNumber>>* RigTimes = InControlRig ? TimesPerRig.Find(InControlRig) : nullptr;
	const TArray<FFrameNumber>* Frames = RigTimes ? RigTimes->Find(InControlName) : nullptr;
	if (RigTimes && !Frames)
	{
		const URigHierarchy* Hierarchy = InControlRig->GetHierarchy();
		const FRigControlElement* ControlElement = InControlRig->FindControl(InControlName);
		const FControlSettingsTopology* ControlSettings = (Hierarchy && ControlElement) ? &Hierarchy->GetControlSettingsTopology(ControlElement) : nullptr;
		if (ControlSettings && ControlSettings->IsAnimatable() && !ControlSettings->SupportsShape())
		{
			if (const FRigControlElement* ParentControl = Cast<FRigControlElement>(Hierarchy->GetFirstParent(ControlElement)))
			{
				Frames = RigTimes->Find(ParentControl->GetFName());
			}
			// Controls that host the channel count as its parents.
			if (!Frames)
			{
				for (const FRigElementKeyWithLabel& Host : Hierarchy->GetControlAvailableSpaces(ControlElement))
				{
					Frames = Host.Key.Type == ERigElementType::Control ? RigTimes->Find(Host.Key.Name) : nullptr;
					if (Frames)
					{
						break;
					}
				}
			}
		}
	}
	return Frames ? TConstArrayView<FFrameNumber>(*Frames) : TConstArrayView<FFrameNumber>();
}

bool FControlRigSelectionTimes::HasTimes(const UControlRig* InControlRig, FName InControlName) const
{
	return !GetTimes(InControlRig, InControlName).IsEmpty();
}

bool FControlRigSelectionTimes::HasAnyTimes(const UControlRig* InControlRig) const
{
	return InControlRig && TimesPerRig.Contains(InControlRig);
}

} // namespace UE::ControlRigEditor
