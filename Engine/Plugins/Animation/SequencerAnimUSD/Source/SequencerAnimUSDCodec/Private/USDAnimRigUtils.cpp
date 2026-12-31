// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimRigUtils.h"

#include "Containers/StringConv.h"
#include "Hash/xxhash.h"
#include "Rigs/RigHierarchy.h"
#include "UObject/Class.h"

namespace UE::SequencerAnimUSD
{
	bool IsTransformControl(ERigControlType ControlType)
	{
		switch (ControlType)
		{
		case ERigControlType::Position:
		case ERigControlType::Scale:
		case ERigControlType::Rotator:
		case ERigControlType::Transform:
		case ERigControlType::TransformNoScale:
		case ERigControlType::EulerTransform:
			return true;
		default:
			return false;
		}
	}

	FString ComputeControlsHash(const URigHierarchy& Hierarchy, int32& OutControlCount)
	{
		const UEnum* ControlTypeEnum = StaticEnum<ERigControlType>();
		TArray<FString> Lines;
		for (const FRigControlElement* Control : Hierarchy.GetControlElements())
		{
			const ERigControlType ControlType = Hierarchy.GetControlSettingsTopology(Control).ControlType;
			Lines.Add(Control->GetName() + TEXT("|") + ControlTypeEnum->GetNameStringByValue(static_cast<int64>(ControlType)));
		}
		OutControlCount = Lines.Num();
		return ComputeControlsHash(MoveTemp(Lines));
	}

	FString ComputeControlsHash(TArray<FString> ControlLines)
	{
		// Case-sensitive order, the same as Python's sorted() in schema.controls_hash
		ControlLines.Sort([](const FString& A, const FString& B) { return A.Compare(B, ESearchCase::CaseSensitive) < 0; });
		const FTCHARToUTF8 Utf8(*FString::Join(ControlLines, TEXT("\n")));
		return FString::Printf(TEXT("%016llx"), FXxHash64::HashBuffer(Utf8.Get(), Utf8.Length()).Hash);
	}
}
