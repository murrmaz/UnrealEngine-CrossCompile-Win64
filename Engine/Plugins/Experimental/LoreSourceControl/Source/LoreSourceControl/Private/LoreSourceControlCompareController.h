// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "ILoreSourceControlConflictResolutionController.h"

namespace LoreSourceControlCompare
{

/** Creates a controller comparing the files changed by the given revision against the given other revision */
TSharedRef<ILoreSourceControlCompareController> Make(const FString& InRepositoryRoot, const FString& InRevisionId, const FString& InOtherRevisionId);

}
