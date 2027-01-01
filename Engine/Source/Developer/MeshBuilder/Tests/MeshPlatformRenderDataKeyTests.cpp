// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// MeshBuild's platform render data key. The tests are here because MeshBuild's own tests build without editor code.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MeshPlatformRenderDataKey.h"
#include "TestHarness.h"

// Catches: two platforms with the same key that build twice, a platform that cooks another platform's render data, a key that
// changes during a cook without an error, and an editor that keeps old render data after the mesh changed.
TEST_CASE("MeshBuild::MeshPlatformRenderDataKey::A platform uses render data with its own key", "[MeshBuild]")
{
	using EMatch = FMeshPlatformRenderDataKey::EMatch;

	const ITargetPlatform* First = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("Windows"));
	const ITargetPlatform* Second = GetTargetPlatformManagerRef().FindTargetPlatform(TEXT("WindowsServer"));
	REQUIRE(First != nullptr);
	REQUIRE(Second != nullptr);
	REQUIRE(First != Second);

	FMeshPlatformRenderDataKey Key;
	Key.DerivedDataKey = TEXT("KeyA");
	Key.SupportedPlatforms.Add(First);

	SECTION("The same key adds the platform")
	{
		CHECK(Key.Match(*Second, TEXT("KeyA"), /*bKeepWhenKeyChanges*/ false) == EMatch::SameKey);
		CHECK(Key.SupportedPlatforms.Num() == 2);
		CHECK(Key.SupportedPlatforms.Contains(Second));
		CHECK(Key.Match(*Second, TEXT("KeyA"), /*bKeepWhenKeyChanges*/ true) == EMatch::SameKey);
	}

	SECTION("Another key doesn't match a platform that doesn't use the render data")
	{
		CHECK(Key.Match(*Second, TEXT("KeyB"), /*bKeepWhenKeyChanges*/ false) == EMatch::None);
		CHECK(Key.Match(*Second, TEXT("KeyB"), /*bKeepWhenKeyChanges*/ true) == EMatch::None);
		CHECK(Key.SupportedPlatforms.Num() == 1);
		CHECK_FALSE(Key.SupportedPlatforms.Contains(Second));
	}

	SECTION("A changed key is reported only when the render data is kept")
	{
		CHECK(Key.Match(*First, TEXT("KeyB"), /*bKeepWhenKeyChanges*/ false) == EMatch::None);
		CHECK(Key.Match(*First, TEXT("KeyB"), /*bKeepWhenKeyChanges*/ true) == EMatch::KeyChanged);
		CHECK(Key.DerivedDataKey == TEXT("KeyA"));
		CHECK(Key.SupportedPlatforms.Num() == 1);
	}
}

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
