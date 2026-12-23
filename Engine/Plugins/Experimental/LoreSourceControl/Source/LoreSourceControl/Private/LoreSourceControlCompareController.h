// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "ILoreSourceControlConflictResolutionController.h"

namespace LoreSourceControlCompare
{

/** Creates a controller comparing every file that differs between the given revision and the given other revision */
TSharedRef<ILoreSourceControlCompareController> Make(const FString& InRepositoryRoot, const FString& InRevisionId, const FString& InOtherRevisionId);

}
