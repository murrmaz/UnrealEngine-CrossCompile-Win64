// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR && WITH_VERSE_COMPILER

#include "UObject/ICookInfo.h"

/**
 * Keeps a DLC plugin cook from cooking packages because the Verse build loaded them. Does nothing in any other process.
 * Packages those loads import still cook when they belong to the plugin.
 * See also Verse::AssetReflection::RequestCookPackage.
 *
 * Game thread only. Scopes can nest. Must end before the cook starts.
 * Soft references collected during the scope with no referencing package are dropped whoever collected them,
 * so nothing else may load while it is active.
 */
class FVerseBuildCookScope
{
public:
	/** Starts the scope; it ends when this object is destroyed. */
	SOLARIS_API FVerseBuildCookScope();
	SOLARIS_API ~FVerseBuildCookScope();

	FVerseBuildCookScope(const FVerseBuildCookScope&) = delete;
	FVerseBuildCookScope& operator=(const FVerseBuildCookScope&) = delete;

private:
	/** Makes game-thread loads during the scope editor-only loads, so they are not startup packages, in a DLC plugin cook; otherwise keeps the current load type. */
	const FCookLoadScope CookLoadScope;
};

#endif // WITH_EDITOR && WITH_VERSE_COMPILER
