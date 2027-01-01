// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialInstance.h"

#include "MaterialInstanceLegacyCachedData.generated.h"

#if WITH_EDITORONLY_DATA
/**
 * Tells UMaterialInstance::Serialize that an old asset has cached data after its properties. Programs without the editor load
 * such assets too, so this is not in MaterialBuild with the other properties that only old assets have.
 */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceLegacyCachedData
{
	GENERATED_BODY()

	UPROPERTY()
	bool bSavedCachedData_DEPRECATED = false;
};
#endif // WITH_EDITORONLY_DATA
