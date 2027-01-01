// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "HAL/IConsoleManager.h"
#include "IndexBufferOptimization.h"
#include "Misc/StringBuilder.h"
#include "StaticMeshBuildVersion.h"

#include "TestHarness.h"

namespace UE::MeshBuild::Tests
{

/** Sets r.TriangleOrderOptimization for one scope, then puts the previous value back. */
struct FScopedTriangleOrderOptimization
{
	IConsoleVariable* CVar;
	int32 PreviousValue;

	explicit FScopedTriangleOrderOptimization(int32 Value)
		: CVar(IConsoleManager::Get().FindConsoleVariable(TEXT("r.TriangleOrderOptimization")))
		, PreviousValue(CVar ? CVar->GetInt() : 1)
	{
		if (CVar)
		{
			CVar->SetWithCurrentPriority(Value);
		}
	}

	~FScopedTriangleOrderOptimization()
	{
		if (CVar)
		{
			CVar->SetWithCurrentPriority(PreviousValue);
		}
	}
};

template <typename IndexType>
static FString IndicesToString(const TArray<IndexType>& Indices)
{
	TStringBuilder<256> Builder;
	for (const IndexType Index : Indices)
	{
		Builder.Appendf(TEXT("%u,"), uint32(Index));
	}
	return FString(Builder);
}

/** A 3x3 vertex grid of 8 triangles, listed in an order that is poor for a vertex cache. */
static const uint32 GridIndices[] = { 0,1,3, 7,5,4, 1,4,3, 8,7,5, 4,7,6, 1,2,4, 3,4,6, 2,5,4 };

} // namespace UE::MeshBuild::Tests

// Catches: any change to the static mesh build version string, which is in every static mesh derived data key: the
// GUID, the order of its parts, or the NvTriStrip suffix's condition. Not covered here: the reduction version, which
// MeshUtilities passes in from the reduction module; Editor.Meshes.StaticMesh.DerivedDataKeyIsStable pins the whole key.
TEST_CASE("MeshBuild::StaticMeshVersion::The build version string is stable", "[MeshBuild][DDCKey]")
{
	using namespace UE::MeshBuild;
	using Tests::FScopedTriangleOrderOptimization;

	REQUIRE(IConsoleManager::Get().FindConsoleVariable(TEXT("r.TriangleOrderOptimization")) != nullptr);

	SECTION("Forsyth (default), no reduction")
	{
		FScopedTriangleOrderOptimization Scope(1);
		CHECK(GetBuildVersionString(FString()) == TEXT("228332BAE0224DD294E232B87D83948F"));
	}
	SECTION("Forsyth, with a reduction version")
	{
		FScopedTriangleOrderOptimization Scope(1);
		CHECK(GetBuildVersionString(TEXT("Reduction_V1")) == TEXT("228332BAE0224DD294E232B87D83948FReduction_V1"));
	}
	SECTION("NvTriStrip adds its suffix")
	{
		FScopedTriangleOrderOptimization Scope(0);
		CHECK(GetBuildVersionString(TEXT("Reduction_V1")) == TEXT("228332BAE0224DD294E232B87D83948FReduction_V1_NvTriStrip"));
	}
	SECTION("No optimization adds no suffix")
	{
		FScopedTriangleOrderOptimization Scope(2);
		CHECK(GetBuildVersionString(FString()) == TEXT("228332BAE0224DD294E232B87D83948F"));
	}
}

// Catches: a change to the triangle order CacheOptimizeIndexBuffer gives for each r.TriangleOrderOptimization value.
// The order is in every built static and skeletal mesh, so a change rebuilds them all with no key change unless the
// version GUID is bumped.
TEST_CASE("MeshBuild::IndexBufferOptimization::The optimized triangle order is stable", "[MeshBuild][DDCKey]")
{
	using namespace UE::MeshBuild::Tests;

	const TArray<uint32> Input(GridIndices, UE_ARRAY_COUNT(GridIndices));

	SECTION("Forsyth (default)")
	{
		FScopedTriangleOrderOptimization Scope(1);
		TArray<uint32> Indices32 = Input;
		BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(Indices32);
		CHECK(IndicesToString(Indices32) == TEXT("0,1,3,1,4,3,1,2,4,3,4,6,2,5,4,4,7,6,7,5,4,8,7,5,"));

		TArray<uint16> Indices16;
		for (const uint32 Index : Input)
		{
			Indices16.Add(uint16(Index));
		}
		BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(Indices16);
		CHECK(IndicesToString(Indices16) == IndicesToString(Indices32));
	}
	SECTION("NvTriStrip")
	{
		FScopedTriangleOrderOptimization Scope(0);
		TArray<uint32> Indices32 = Input;
		BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(Indices32);
		CHECK(IndicesToString(Indices32) == TEXT("0,1,3,1,4,3,3,4,6,4,7,6,7,5,4,8,7,5,1,2,4,2,5,4,"));

		TArray<uint16> Indices16;
		for (const uint32 Index : Input)
		{
			Indices16.Add(uint16(Index));
		}
		BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(Indices16);
		CHECK(IndicesToString(Indices16) == IndicesToString(Indices32));
	}
	SECTION("No optimization keeps the order")
	{
		FScopedTriangleOrderOptimization Scope(2);
		TArray<uint32> Indices32 = Input;
		BuildOptimizationThirdParty::CacheOptimizeIndexBuffer(Indices32);
		CHECK(Indices32 == Input);
	}
}

#endif // WITH_LOW_LEVEL_TESTS
