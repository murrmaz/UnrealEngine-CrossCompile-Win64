// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// MeshBuild's mesh LOD cook decisions. The tests are here because MeshBuild's own tests build without editor code.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "MeshLODCookDecisions.h"
#include "MeshLODSerializeParams.h"
#include "Templates/Function.h"
#include "TestHarness.h"

namespace UE::MeshBuild::Tests
{

static FMeshLODSerializeParams Decide(int32 LODIndex, const FMeshLODCookSettings& Settings, int32 NumLODs)
{
	FMeshLODSerializeParams Params;
	DecideLODSerializeParams(LODIndex, Settings, [NumLODs] { return NumLODs; }, Params);
	return Params;
}

} // namespace UE::MeshBuild::Tests

// Catches: LODs below the min LOD that stay in the package of a mesh that doesn't stream, or that are lost instead of cooked as
// optional LODs when it does.
TEST_CASE("MeshBuild::MeshLODCookDecisions::LODs below the min LOD are cooked out unless the mesh streams", "[MeshBuild]")
{
	using namespace UE::MeshBuild;
	using namespace UE::MeshBuild::Tests;

	FMeshLODCookSettings Settings;
	Settings.bIsCooking = true;
	Settings.MinLODIdx = 2;
	Settings.MaxNumStreamedLODs = 3;
	Settings.MaxNumOptionalLODs = 1;

	SECTION("Without streaming")
	{
		CHECK(Decide(1, Settings, 4).bCookBelowMinLOD);
		CHECK(Decide(1, Settings, 4).bIsLODCookedOut);
		CHECK(Decide(1, Settings, 4).bInlined);
		CHECK_FALSE(Decide(2, Settings, 4).bCookBelowMinLOD);
		CHECK_FALSE(Decide(2, Settings, 4).bIsLODCookedOut);
		CHECK(Decide(2, Settings, 4).bInlined);
	}

	SECTION("With streaming")
	{
		Settings.bEnableLODStreaming = true;
		const FMeshLODSerializeParams Below = Decide(0, Settings, 4);
		CHECK(Below.bCookBelowMinLOD);
		CHECK_FALSE(Below.bIsLODCookedOut);
		CHECK_FALSE(Below.bInlined);
		CHECK(Below.MaxNumOptionalLODs == 1);
		CHECK(Below.OptionalLODIdx == 2);
		CHECK(Decide(2, Settings, 4).OptionalLODIdx == 0);
	}

	SECTION("Without cooking no LOD is below the min LOD")
	{
		Settings.bIsCooking = false;
		CHECK_FALSE(Decide(0, Settings, 4).bCookBelowMinLOD);
		CHECK_FALSE(Decide(0, Settings, 4).bIsLODCookedOut);
		CHECK(Decide(0, Settings, 4).bInlined);
	}
}

// Catches: a streamed mesh with no inlined LOD, which can't be drawn until a LOD is streamed in.
TEST_CASE("MeshBuild::MeshLODCookDecisions::The last LOD of a streamed mesh is always inlined", "[MeshBuild]")
{
	using namespace UE::MeshBuild;
	using namespace UE::MeshBuild::Tests;

	FMeshLODCookSettings Settings;
	Settings.bIsCooking = true;
	Settings.bEnableLODStreaming = true;

	Settings.MaxNumStreamedLODs = 1;
	CHECK_FALSE(Decide(0, Settings, 3).bInlined);
	CHECK(Decide(1, Settings, 3).bInlined);

	Settings.MaxNumStreamedLODs = 8;
	CHECK_FALSE(Decide(1, Settings, 3).bInlined);
	CHECK(Decide(2, Settings, 3).bInlined);
	CHECK(Decide(0, Settings, 1).bInlined);
}

// Catches: a Nanite static mesh that keeps the fallback LODs its platform strips, and a Nanite skeletal mesh that loses the LOD 0
// sections Nanite draws with.
TEST_CASE("MeshBuild::MeshLODCookDecisions::A mesh can force a LOD out or keep it", "[MeshBuild]")
{
	using namespace UE::MeshBuild;
	using namespace UE::MeshBuild::Tests;

	FMeshLODCookSettings Settings;
	Settings.bIsCooking = true;

	SECTION("Forced out, streamed or not and above the min LOD")
	{
		Settings.bAlwaysCookOut = true;
		Settings.MaxNumStreamedLODs = 2;
		for (bool bStreaming : { false, true })
		{
			Settings.bEnableLODStreaming = bStreaming;
			CHECK(Decide(0, Settings, 3).bIsLODCookedOut);
			CHECK(Decide(0, Settings, 3).bInlined);
		}
	}

	SECTION("Kept below the min LOD")
	{
		Settings.MinLODIdx = 1;
		Settings.bKeepBelowMinLOD = true;
		CHECK(Decide(0, Settings, 3).bCookBelowMinLOD);
		CHECK_FALSE(Decide(0, Settings, 3).bIsLODCookedOut);
		CHECK(Decide(0, Settings, 3).bInlined);
	}
}

// Catches: render data built for a platform only to save a LOD whose decision doesn't depend on the LOD count.
TEST_CASE("MeshBuild::MeshLODCookDecisions::The LODs are only counted for a LOD that may stream", "[MeshBuild]")
{
	using namespace UE::MeshBuild;

	int32 NumCalls = 0;
	const auto GetNumLODs = [&NumCalls] { ++NumCalls; return 3; };
	FMeshLODCookSettings Settings;
	Settings.bIsCooking = true;
	Settings.MinLODIdx = 1;
	Settings.MaxNumStreamedLODs = 2;
	FMeshLODSerializeParams Params;

	DecideLODSerializeParams(1, Settings, GetNumLODs, Params); // doesn't stream
	Settings.bEnableLODStreaming = true;
	DecideLODSerializeParams(0, Settings, GetNumLODs, Params); // below the min LOD
	Settings.bAlwaysCookOut = true;
	DecideLODSerializeParams(1, Settings, GetNumLODs, Params); // cooked out
	CHECK(NumCalls == 0);

	Settings.bAlwaysCookOut = false;
	DecideLODSerializeParams(1, Settings, GetNumLODs, Params);
	CHECK(NumCalls == 1);
}

// Catches: a mobile min LOD written into cooked data that its game doesn't read, or the other way around, so that everything after
// it is misread; and a negative value that wraps to a high LOD bias.
TEST_CASE("MeshBuild::MeshLODCookDecisions::Desktop data keeps the mobile min LOD relative to its own", "[MeshBuild]")
{
	using namespace UE::MeshBuild;

	const FName Desktop(TEXT("Desktop"));
	CHECK(ShouldCookMobileMinLOD(Desktop, true, true));
	CHECK_FALSE(ShouldCookMobileMinLOD(Desktop, false, true));
	CHECK_FALSE(ShouldCookMobileMinLOD(Desktop, true, false));
	CHECK_FALSE(ShouldCookMobileMinLOD(FName(TEXT("Mobile")), true, true));

	CHECK(GetRelativeMobileMinLODIdx(3, 1) == 2);
	CHECK(GetRelativeMobileMinLODIdx(1, 3) == 0);
	CHECK(GetRelativeMobileMinLODIdx(300, 0) == 255);
}

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
