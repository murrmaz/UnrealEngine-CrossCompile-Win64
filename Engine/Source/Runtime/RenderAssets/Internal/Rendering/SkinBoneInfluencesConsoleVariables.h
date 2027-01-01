// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/IConsoleManager.h"

#define UE_API RENDERASSETS_API

namespace UE::SkinBoneInfluences::Private
{

/**
 * r.GPUSkin.UnlimitedBoneInfluences and r.GPUSkin.UnlimitedBoneInfluencesThreshold, for code that needs the values of another
 * platform. The values of this process are in FUnlimitedBoneInfluencesSettings.
 */
extern UE_API FAutoConsoleVariableRef CVarUnlimitedBoneInfluences;
extern UE_API FAutoConsoleVariableRef CVarUnlimitedBoneInfluencesThreshold;

} // namespace UE::SkinBoneInfluences::Private

#undef UE_API
