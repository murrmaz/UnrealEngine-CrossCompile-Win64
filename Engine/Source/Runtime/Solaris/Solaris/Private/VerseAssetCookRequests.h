// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR && WITH_VERSE_COMPILER

#include "Containers/Set.h"
#include "UObject/NameTypes.h"

namespace Verse::AssetReflection
{
	/** Whether this process is the commandlet cook of a DLC plugin with -DlcPluginOnly. See also FVerseBuildCookScope and RequestCookPackage. */
	bool IsCookingDLCPlugin();

	/** Records a package for a DLC plugin cook to cook. Callable from any thread; does nothing in any other process. */
	void RequestCookPackage(FName PackageName);

	/** Returns the packages recorded by RequestCookPackage since the last call, and forgets them. */
	TSet<FName> TakeRequestedCookPackages();
}

#endif // WITH_EDITOR && WITH_VERSE_COMPILER
