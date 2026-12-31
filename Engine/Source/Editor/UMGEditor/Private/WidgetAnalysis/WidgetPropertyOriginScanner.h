// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Templates/Tuple.h"
#include "UObject/NameTypes.h"

class UWidgetBlueprint;
struct FWidgetPropertyOverrideEntry;

/**
 * Finds static/declarative property origins: class defaults, archetype overrides, variant resolver
 * defaults and legacy bindings, then the analysis extensions' origins. Skips pairs already covered by a
 * graph write (except extension origins). With no property name filter, only archetype values differing
 * from the class default are reported. The widget name filter narrows only the class default, archetype
 * and variant origins. Order is left unset.
 */
class FWidgetPropertyOriginScanner
{
public:
	static TArray<FWidgetPropertyOverrideEntry> ScanOrigins(const UWidgetBlueprint* WidgetBlueprint,
		const TSet<TPair<FName, FName>>& GraphCoveredWidgetProperties, const FString& PropertyNameFilter, const FString& WidgetNameFilter);
};
