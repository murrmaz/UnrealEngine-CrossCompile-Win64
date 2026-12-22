// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"

class UObject;

namespace UE::ToolsetRegistry
{
	// Message for a read refused during a package save or while garbage collection holds the object hash lock:
	// "<InSubject> cannot be <InAction> while ...; retry when ...".
	[[nodiscard]] TOOLSETREGISTRY_API FString MakeUnsafeReadError(FStringView InSubject, FStringView InAction);

	// True when InObject is an asset still compiling asynchronously while a package is saving or garbage collection holds the
	// object hash lock. Reading such an asset finishes its compilation, and PostCompilation broadcasts property changes to
	// listeners that find objects. Read tools refuse it with MakeUnsafeReadError.
	[[nodiscard]] TOOLSETREGISTRY_API bool IsCompilingWhileFindsAreUnsafe(const UObject* InObject);
}
