// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Widgets/SWidget.h"

class ILoreSourceControlCompareController;
class ILoreSourceControlConflictResolutionController;

/** 
 * @param Controller	An input/output interface for the widget.
 * @return a new LoreSlate Conflict Resolution widget
 */
TSharedRef<SWidget> MakeLoreSourceControlConflictResolution(const TSharedPtr<ILoreSourceControlConflictResolutionController>& Controller);

/** 
 * @param Controller	An input/output interface for the widget.
 * @return a new LoreSlate widget comparing the revisions of a set of files
 */
TSharedRef<SWidget> MakeLoreSourceControlCompare(const TSharedPtr<ILoreSourceControlCompareController>& Controller);
