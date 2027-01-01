// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The attributes a material cache stores, and the virtual texture layers they are packed to.

#if WITH_LOW_LEVEL_TESTS

#include "MaterialCache/MaterialCacheAttribute.h"
#include "MaterialCacheAttributeTestTypes.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "TestHarness.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests::MaterialCacheAttribute
{

static TArray<FMaterialCacheLayer> Pack(TArray<FMaterialCacheAttributeDecl> Attributes, const FMaterialCachePackInfo& Info = {})
{
	TArray<FMaterialCacheLayer> Layers;
	PackMaterialCacheAttributeLayers(Attributes, Info, Layers);
	return Layers;
}

static const FMaterialCacheLayer* FindLayer(const TArray<FMaterialCacheLayer>& Layers, EMaterialCacheAttribute Attribute)
{
	return Layers.FindByPredicate([Attribute](const FMaterialCacheLayer& Layer)
	{
		return Layer.Attributes.ContainsByPredicate([Attribute](const FMaterialCacheAttributeDecl& Declaration) { return Declaration.Attribute == Attribute; });
	});
}

template <typename SourceType, typename TargetType>
static void SaveAndLoad(const SourceType& Source, TargetType& Target)
{
	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	FObjectAndNameAsStringProxyArchive SaveArchive(Writer, /*bInLoadIfFindFails*/ false);
	SourceType::StaticStruct()->SerializeItem(SaveArchive, const_cast<SourceType*>(&Source), nullptr);

	FMemoryReader Reader(Bytes);
	FObjectAndNameAsStringProxyArchive LoadArchive(Reader, /*bInLoadIfFindFails*/ false);
	LoadArchive.SetCustomVersions(SaveArchive.GetCustomVersions());
	TargetType::StaticStruct()->SerializeItem(LoadArchive, &Target, nullptr);
}

} // namespace UE::RenderAssets::Tests::MaterialCacheAttribute

// Saved tags and the Blueprints that read them name these types by their Engine path
TEST_CASE("RenderAssets::MaterialCacheAttribute::TypesKeepEnginePath", "[RenderAssets][MaterialCache][ScriptPackage]")
{
	const auto CheckEnginePath = [](const UField* Type, const TCHAR* Name)
	{
		REQUIRE(Type);
		INFO(Name);
		CHECK(Type->GetPathName() == FString::Printf(TEXT("/Script/Engine.%s"), Name));
		CHECK(FindObject<UField>(nullptr, *FString::Printf(TEXT("/Script/RenderAssets.%s"), Name)) == nullptr);
	};

	CheckEnginePath(StaticEnum<EMaterialCacheAttribute>(), TEXT("EMaterialCacheAttribute"));
	CheckEnginePath(StaticEnum<EMaterialCacheAttributeIdentity>(), TEXT("EMaterialCacheAttributeIdentity"));
	CheckEnginePath(FMaterialCacheAttributeDecl::StaticStruct(), TEXT("MaterialCacheAttributeDecl"));
	CheckEnginePath(FMaterialCacheLayer::StaticStruct(), TEXT("MaterialCacheLayer"));
}

TEST_CASE("RenderAssets::MaterialCacheAttribute::Load", "[RenderAssets][MaterialCache]")
{
	using namespace UE::RenderAssets::Tests::MaterialCacheAttribute;

	SECTION("A tag saved with only attribute types loads them in order, without names")
	{
		FMaterialCacheAttributeLegacyTestTag Legacy;
		Legacy.Attributes = { EMaterialCacheAttribute::Normal, EMaterialCacheAttribute::Float, EMaterialCacheAttribute::BaseColor };

		FMaterialCacheAttributeTestTag Loaded;
		SaveAndLoad(Legacy, Loaded);

		REQUIRE(Loaded.Attributes.Num() == 3);
		for (int32 Index = 0; Index < 3; ++Index)
		{
			INFO(Index);
			CHECK(Loaded.Attributes[Index].Attribute == Legacy.Attributes[Index]);
			CHECK(Loaded.Attributes[Index].Name.IsNone());
		}
	}

	SECTION("A tag saved with names keeps them")
	{
		FMaterialCacheAttributeTestTag Saved;
		Saved.Attributes = { { EMaterialCacheAttribute::Mask, TEXT("Moss") }, { EMaterialCacheAttribute::Mask } };

		FMaterialCacheAttributeTestTag Loaded;
		SaveAndLoad(Saved, Loaded);

		REQUIRE(Loaded.Attributes.Num() == 2);
		CHECK(Loaded.Attributes[0].Attribute == EMaterialCacheAttribute::Mask);
		CHECK(Loaded.Attributes[0].Name == FName(TEXT("Moss")));
		CHECK(Loaded.Attributes[1].Name.IsNone());
	}
}

TEST_CASE("RenderAssets::MaterialCacheAttribute::Pack", "[RenderAssets][MaterialCache]")
{
	using namespace UE::RenderAssets::Tests::MaterialCacheAttribute;

	SECTION("The default attributes share a layer where a packing for them exists, and every attribute is stored once")
	{
		const TArray<FMaterialCacheLayer> Layers = Pack(TArray<FMaterialCacheAttributeDecl>(DefaultMaterialCacheAttributes, UE_ARRAY_COUNT(DefaultMaterialCacheAttributes)));
		REQUIRE(Layers.Num() == 3);

		// The order inside the layer is the order the shaders swizzle.
		const FMaterialCacheLayer* Shared = FindLayer(Layers, EMaterialCacheAttribute::Roughness);
		REQUIRE(Shared);
		CHECK(Shared->Identity == EMaterialCacheAttributeIdentity::SpecularRoughnessMetallicOpacity);
		REQUIRE(Shared->Attributes.Num() == 4);
		CHECK(Shared->Attributes[0].Attribute == EMaterialCacheAttribute::Specular);
		CHECK(Shared->Attributes[1].Attribute == EMaterialCacheAttribute::Roughness);
		CHECK(Shared->Attributes[2].Attribute == EMaterialCacheAttribute::Metallic);
		CHECK(Shared->Attributes[3].Attribute == EMaterialCacheAttribute::Opacity);
		CHECK(GetMaterialCacheLayerAttributeSwizzleOffset(*Shared, 2, /*bIsStore*/ true) == 2);

		const FMaterialCacheLayer* Color = FindLayer(Layers, EMaterialCacheAttribute::BaseColor);
		REQUIRE(Color);
		CHECK(Color->Attributes.Num() == 1);
		CHECK(Color->bYCoCg);
		CHECK_FALSE(Color->bIsSRGB);
	}

	SECTION("World space normals get a four component layer, tangent space normals two")
	{
		FMaterialCachePackInfo Info;
		const TArray<FMaterialCacheLayer> Tangent = Pack({ EMaterialCacheAttribute::Normal }, Info);
		REQUIRE(Tangent.Num() == 1);
		CHECK(Tangent[0].ComponentCount == 2);
		CHECK(Tangent[0].StorageFormat == PF_BC5);

		Info.bWorldSpaceNormals = true;
		const TArray<FMaterialCacheLayer> World = Pack({ EMaterialCacheAttribute::Normal }, Info);
		REQUIRE(World.Num() == 1);
		CHECK(World[0].bWorldSpaceNormals);
		CHECK(World[0].ComponentCount == 4);
		CHECK(World[0].RenderFormat == PF_FloatRGBA);

		// The packing of a tangent space normal with specular and opacity has no room for the third component.
		Info.bEnableNormalHQ = false;
		CHECK(Pack({ EMaterialCacheAttribute::Normal, EMaterialCacheAttribute::Specular, EMaterialCacheAttribute::Opacity }, Info).Num() == 3);
		Info.bWorldSpaceNormals = false;
		CHECK(Pack({ EMaterialCacheAttribute::Normal, EMaterialCacheAttribute::Specular, EMaterialCacheAttribute::Opacity }, Info).Num() == 1);
	}

	SECTION("Without compression a layer is stored as it is rendered, with no color transform to undo")
	{
		FMaterialCachePackInfo Info;
		Info.bEnableCompression = false;
		for (const FMaterialCacheLayer& Layer : Pack({ EMaterialCacheAttribute::BaseColor, EMaterialCacheAttribute::Mask, EMaterialCacheAttribute::Displacement }, Info))
		{
			CHECK(Layer.StorageFormat == Layer.RenderFormat);
			CHECK_FALSE(Layer.bYCoCg);
			CHECK_FALSE(Layer.bIsSRGB);
		}
	}

	SECTION("Attributes that share a name get different ones, since pins and shader fields are found by name")
	{
		const TArray<FMaterialCacheLayer> Layers = Pack({ EMaterialCacheAttribute::Mask, EMaterialCacheAttribute::Mask, { EMaterialCacheAttribute::Float, TEXT("Mask") } });
		TSet<FName> Names;
		for (const FMaterialCacheLayer& Layer : Layers)
		{
			for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
			{
				Names.Add(Declaration.Name);
			}
		}
		CHECK(Names.Num() == 3);
		CHECK(Names.Contains(TEXT("Mask")));
	}
}

#endif // WITH_LOW_LEVEL_TESTS
