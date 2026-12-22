// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Misc/Optional.h"

#include "RL5ScriptResult.h"

#include <pma/MemoryResource.h>

class FRL5Residency;
class FRL5SharedRig;
struct FRL5RigResult;

namespace UE::RL5Module::Private
{
	// One evaluation of Rig, which evaluates LOD, on an instance of its own with one lane, as URL5SharedRigs::EvaluateOnce
	// states it; every output space the rig holds slots in, by the objects of FRL5RigNames that hold a slot there.
	// InvalidArgument for a name or a LOD the rig refuses, ahead of the instance. Scratch holds the bindings. Game thread.
	RL5MODULE_API FRL5EvaluationValue EvaluateOnce(const FRL5SharedRig& Rig, pma::MemoryResource* Scratch, TConstArrayView<FName> ControlNames, TConstArrayView<float> ControlValues, uint32 LOD);

	// EvaluateOnce of the residency's rig where it answers at LOD: it stands there, or LOD is one it does not evaluate;
	// else LOD reported kept alive and, where the rig is refused or (bJudgeShort) stands short of LOD with nothing in flight
	// to bring it, RigRefused; unset while the rig is being made. Game thread.
	TOptional<FRL5EvaluationValue> TryEvaluateOnce(FRL5Residency& Residency, TConstArrayView<FName> ControlNames, TConstArrayView<float> ControlValues, uint32 LOD, bool bJudgeShort);

	// RigPending or RigRefused, in the anim node's words, for a residency that hands out no rig.
	FDNA3ScriptResult DescribeNoRig(const FRL5RigResult& Got);
}
