// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshLODCookDecisions.h"

#if WITH_EDITOR
#include "Interfaces/ITargetPlatform.h"
#include "Math/UnrealMathUtility.h"
#include "MeshLODSerializeParams.h"
#include "PerQualityLevelProperties.h"
#include "Templates/Function.h"
#include "UObject/PerPlatformProperties.h"

namespace UE::MeshBuild
{

void DecideLODSerializeParams(int32 LODIndex, const FMeshLODCookSettings& Settings, TFunctionRef<int32()> GetNumLODs, FMeshLODSerializeParams& OutParams)
{
	const bool bIsBelowMinLOD = Settings.bIsCooking && LODIndex < Settings.MinLODIdx;
	OutParams.bCookBelowMinLOD = bIsBelowMinLOD;
	OutParams.bIsLODCookedOut = Settings.bAlwaysCookOut || (bIsBelowMinLOD && !Settings.bKeepBelowMinLOD && !Settings.bEnableLODStreaming);
	OutParams.bInlined = OutParams.bIsLODCookedOut
		|| !Settings.bEnableLODStreaming
		|| (!bIsBelowMinLOD && LODIndex >= FMath::Min(Settings.MaxNumStreamedLODs, GetNumLODs() - 1));

	// Only the cooked bulk data path of a streamed LOD uses these.
	if (Settings.bIsCooking && !OutParams.bInlined)
	{
		OutParams.MaxNumOptionalLODs = Settings.MaxNumOptionalLODs;
		OutParams.OptionalLODIdx = Settings.MinLODIdx - LODIndex;
	}
}

int32 GetPlatformMinLODIdx(const ITargetPlatform& TargetPlatform, const FPerPlatformInt& PlatformMinLOD, const FPerQualityLevelInt& QualityLevelMinLOD, bool bUseQualityLevels)
{
	if (bUseQualityLevels)
	{
		// get all supported quality level from scalability + engine ini files
		return QualityLevelMinLOD.GetValueForPlatform(&TargetPlatform);
	}
	return PlatformMinLOD.GetValueForPlatform(*TargetPlatform.IniPlatformName());
}

bool ShouldCookMobileMinLOD(FName PlatformGroupName, bool bStripBelowMinLOD, bool bKeepMobileMinLODOnDesktop)
{
	return PlatformGroupName == TEXT("Desktop") && bStripBelowMinLOD && bKeepMobileMinLODOnDesktop;
}

int32 GetRelativeMobileMinLODIdx(int32 MobileMinLODIdx, int32 DesktopMinLODIdx)
{
	// The desktop min LOD can be higher than the mobile one
	return FMath::Clamp(MobileMinLODIdx - DesktopMinLODIdx, 0, 255);
}

} // namespace UE::MeshBuild

#endif // WITH_EDITOR
