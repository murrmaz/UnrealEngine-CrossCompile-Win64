// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "MaterialCache/MaterialCacheCodeGen.h"
#include "TestHarness.h"

// A material that writes several tags gets one function per tag, each on that tag's own buffer type
TEST_CASE("MaterialBuild::MaterialCache::DerivedAttributeResolve", "[MaterialBuild][MaterialCache]")
{
	const FString First = GenerateMaterialCacheDerivedAttributeResolveHLSL({}, TEXT("First"));
	const FString Second = GenerateMaterialCacheDerivedAttributeResolveHLSL({}, TEXT("Second"));

	CHECK(First.Contains(TEXT("void ResolveMaterialCacheDerivedAttributes_First(inout FMaterialCacheABuffer_First ABuffer"), ESearchCase::CaseSensitive));
	CHECK(Second.Contains(TEXT("void ResolveMaterialCacheDerivedAttributes_Second(inout FMaterialCacheABuffer_Second ABuffer"), ESearchCase::CaseSensitive));
	CHECK_FALSE(Second.Contains(TEXT("First")));

	// The cache passes read the geometric normal back from the buffer.
	CHECK(First.Contains(TEXT("ABuffer.GeometricNormal = "), ESearchCase::CaseSensitive));
}

static TArray<FMaterialCacheLayer> PackMaterialCacheTestLayers(TArray<FMaterialCacheAttributeDecl> Attributes, bool bWorldSpaceNormals)
{
	FMaterialCachePackInfo Info;
	Info.bWorldSpaceNormals = bWorldSpaceNormals;
	TArray<FMaterialCacheLayer> Layers;
	PackMaterialCacheAttributeLayers(Attributes, Info, Layers);
	return Layers;
}

// Surface distance is rebuilt from the plane of the cached normal
TEST_CASE("MaterialBuild::MaterialCache::SurfaceDistance", "[MaterialBuild][MaterialCache]")
{
	const auto Error = [](TArray<FMaterialCacheAttributeDecl> Attributes, bool bWorldSpaceNormals)
	{
		return GetMaterialCacheSurfaceDistanceError(PackMaterialCacheTestLayers(MoveTemp(Attributes), bWorldSpaceNormals));
	};
	CHECK(Error({ EMaterialCacheAttribute::BaseColor }, false).IsEmpty());
	CHECK(Error({ EMaterialCacheAttribute::SurfaceDistance }, true).Contains(TEXT("must also declare a Normal")));
	CHECK(Error({ EMaterialCacheAttribute::SurfaceDistance, EMaterialCacheAttribute::Normal }, false).Contains(TEXT("must be in world space")));
	CHECK(Error({ EMaterialCacheAttribute::SurfaceDistance, EMaterialCacheAttribute::Normal }, true).IsEmpty());
}

TEST_CASE("MaterialBuild::MaterialCache::Normal", "[MaterialBuild][MaterialCache]")
{
	for (const bool bWorldSpace : { false, true })
	{
		INFO(bWorldSpace);
		FMaterialCacheTagLayout Layout;
		Layout.Layers = PackMaterialCacheTestLayers({ { EMaterialCacheAttribute::Normal, TEXT("Bump") }, { EMaterialCacheAttribute::Mask, TEXT("Moss") } }, bWorldSpace);

		// The pin of a normal says which space it is in. Other pins have no space.
		CHECK(GetMaterialCacheAttributePinSpaceSuffix(Layout, TEXT("Bump")) == (bWorldSpace ? TEXT(" (WS)") : TEXT(" (TS)")));
		CHECK(GetMaterialCacheAttributePinSpaceSuffix(Layout, TEXT("Moss")).IsEmpty());
		CHECK(HasMaterialCacheGeometricNormal(Layout) == bWorldSpace);
	}

	FMaterialCacheTagLayout NoNormal;
	NoNormal.Layers = PackMaterialCacheTestLayers({ EMaterialCacheAttribute::Mask }, true);
	CHECK_FALSE(HasMaterialCacheGeometricNormal(NoNormal));
	CHECK(FindMaterialCacheLayersPackedAttribute(NoNormal.Layers, EMaterialCacheAttribute::Normal) == INDEX_NONE);
}

// The type of an attribute's pin has to hold as many components as the cache gives back
TEST_CASE("MaterialBuild::MaterialCache::ValueType", "[MaterialBuild][MaterialCache]")
{
	const UEnum* Enum = StaticEnum<EMaterialCacheAttribute>();
	for (int32 Index = 0; Index < Enum->NumEnums() - 1; ++Index)
	{
		INFO(Index);
		const EMaterialCacheAttribute Attribute = static_cast<EMaterialCacheAttribute>(Enum->GetValueByIndex(Index));
		CHECK(GetMaterialCacheAttributeValueType(Attribute) == (GetMaterialCacheAttributeComponentCount(Attribute, /*bIsStore*/ false) == 3 ? MCT_Float3 : MCT_Float1));
	}
}

#endif // WITH_LOW_LEVEL_TESTS
