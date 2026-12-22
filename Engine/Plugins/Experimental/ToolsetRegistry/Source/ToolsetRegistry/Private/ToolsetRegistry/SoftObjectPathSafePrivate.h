// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "Templates/ValueOrError.h"
#include "ToolsetRegistry/SoftObjectPathSafe.h"
#include "UObject/ObjectMacros.h"
#include "UObject/SoftObjectPath.h"

class UObject;

namespace UE::ToolsetRegistry
{
	// Flags of an object that is still loading or post-loading, whose state is incomplete. StaticLoadObjectInternal tests
	// the same flags before it reuses an object found in memory, and loads it otherwise.
	inline constexpr EObjectFlags IncompleteLoadFlags = RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects | RF_WillBeLoaded;

	// FSoftObjectPath::ResolveObject that is safe during a package save. Fails while garbage collection holds the object
	// hash lock or when the object is in the saving package. Never write the result into the saving package.
	// Returns nullptr when nothing is found; an error means retry once the save or garbage collection finishes.
	[[nodiscard]] TValueOrError<UObject*, FString> ResolveObjectSafe(const FSoftObjectPath& Path);

	// TryLoadSafe for a path string, resolved as LoadObject resolves it: a short script package name such as
	// "Module.Name" names /Script/Module.Name, and any other path that does not start with "/" names nothing.
	[[nodiscard]] TValueOrError<UObject*, FString> TryLoadSafe(const FString& Path);

	// The MakeUnsafeReadError message for Path, which is not loaded and cannot be loaded while a package is saving.
	[[nodiscard]] FString MakeNotLoadedError(const FString& Path);
}
