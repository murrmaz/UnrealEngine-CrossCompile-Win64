// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "Rigs/RigHierarchyDefines.h"

class URigHierarchy;

#define UE_API SEQUENCERANIMUSDCODEC_API

namespace UE::SequencerAnimUSD
{
	/** Position, Scale, Rotator, Transform, TransformNoScale and EulerTransform controls: the ones baked as world transforms. */
	UE_API bool IsTransformControl(ERigControlType ControlType);

	/** xxHash64, in hex, of the case-sensitively sorted Name|ControlType lines of every control; rigs with equal hashes have the same controls. */
	UE_API FString ComputeControlsHash(const URigHierarchy& Hierarchy, int32& OutControlCount);

	/** As above, from the Name|ControlType lines of the controls, in any order. */
	UE_API FString ComputeControlsHash(TArray<FString> ControlLines);
}

#undef UE_API
