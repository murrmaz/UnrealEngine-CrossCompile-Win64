// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "Templates/ValueOrError.h"
#include "UObject/SoftObjectPath.h"

class UObject;

namespace UE::ToolsetRegistry
{
	// FSoftObjectPath::TryLoad that is safe during a package save. Fails while garbage collection holds the object hash
	// lock, for an object in the saving package, or when a load is needed, including an object that is still loading. Never write the result into the saving package.
	// Returns nullptr when nothing is found; an error means retry once the save or garbage collection finishes.
	[[nodiscard]] TOOLSETREGISTRY_API TValueOrError<UObject*, FString> TryLoadSafe(const FSoftObjectPath& Path);
}
