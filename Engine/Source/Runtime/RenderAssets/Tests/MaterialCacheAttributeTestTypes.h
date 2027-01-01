// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "MaterialCache/MaterialCacheAttribute.h"

#include "MaterialCacheAttributeTestTypes.generated.h"

#if WITH_TESTS

/** A tag with attribute types only, which older assets contain. MaterialCacheAttributeTests.cpp loads it as FMaterialCacheAttributeTestTag. */
USTRUCT()
struct FMaterialCacheAttributeLegacyTestTag
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<EMaterialCacheAttribute> Attributes;
};

/** A tag with attribute declarations, each with an optional name. */
USTRUCT()
struct FMaterialCacheAttributeTestTag
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FMaterialCacheAttributeDecl> Attributes;
};

#endif // WITH_TESTS
