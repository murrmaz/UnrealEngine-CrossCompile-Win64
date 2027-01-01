// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkinBoneInfluences.h"

#include "GPUSkinPublicDefs.h"
#include "Rendering/SkinBoneInfluencesConsoleVariables.h"

static int32 GCVarUnlimitedBoneInfluences = 0;
static int32 GCVarUnlimitedBoneInfluencesThreshold = EXTRA_BONE_INFLUENCES;

namespace UE::SkinBoneInfluences::Private
{

FAutoConsoleVariableRef CVarUnlimitedBoneInfluences(
	TEXT("r.GPUSkin.UnlimitedBoneInfluences"),
	GCVarUnlimitedBoneInfluences,
	TEXT("Whether to use unlimited bone influences instead of default 4/8 for GPU skinning. Cannot be changed at runtime."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

FAutoConsoleVariableRef CVarUnlimitedBoneInfluencesThreshold(
	TEXT("r.GPUSkin.UnlimitedBoneInfluencesThreshold"),
	GCVarUnlimitedBoneInfluencesThreshold,
	TEXT("Unlimited Bone Influences Threshold to use unlimited bone influences buffer if r.GPUSkin.UnlimitedBoneInfluences is enabled. Should be unsigned int. Cannot be changed at runtime."),
	ECVF_ReadOnly);

} // namespace UE::SkinBoneInfluences::Private

FUnlimitedBoneInfluencesSettings FUnlimitedBoneInfluencesSettings::GetForRunningProcess()
{
	FUnlimitedBoneInfluencesSettings Settings;
	Settings.bEnabled = GCVarUnlimitedBoneInfluences != 0;
	Settings.Threshold = (uint32)GCVarUnlimitedBoneInfluencesThreshold;
	return Settings;
}
