// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Templates/Function.h"

class UObject;

namespace UE::MeshSimplificationSettings::Private
{
	/**
	 * Calls Callback once the mesh reduction manager (MeshReductionInterface) has picked the reduction modules, right away when it already has.
	 * The manager registers the r.*ReductionModule console variables and sets them to the modules it picked, so the settings classes import
	 * those values from Callback. Loads the manager when it isn't loaded yet. Owner bounds the lifetime of the callback.
	 */
	void CallWhenReductionModulesPicked(UObject& Owner, TFunction<void()> Callback);
}

#endif // WITH_EDITOR
