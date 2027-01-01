// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A material instance written to a package and read back, in the cooker process without Engine: the parent it points
// to and the parameter values and property overrides it carries. Also the load of data that only old instances have.

#if WITH_LOW_LEVEL_TESTS && WITH_EDITOR

#include "MaterialCachedData.h"
#include "MaterialCookFixture.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceEditorEvents.h"
#include "Materials/MaterialInstanceLegacyCachedData.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "StaticParameterSet.h"
#include "TestHarness.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/UE5ReleaseStreamObjectVersion.h"
#include "UObject/UnrealType.h"

namespace UE::Cook::Tests
{

TEST_CASE("RenderCooker::MaterialInstanceSaveLoad::An instance keeps its parent, parameters and overrides through a save and a load", "[RenderCooker][Materials]")
{
	FMaterialCookFixture Fixture;

	// The parent is saved and loaded first, so the instance below points to the material of the file.
	UPackage* ParentPackage = Fixture.NewPackage(TEXT("M_InstanceParent"));
	REQUIRE(Fixture.NewAsset<UMaterial>(*ParentPackage, TEXT("M_InstanceParent")));
	UMaterial* Parent = Fixture.SaveAndReload<UMaterial>(*ParentPackage, TEXT("M_InstanceParent"));
	REQUIRE(Parent);

	UPackage* InstancePackage = Fixture.NewPackage(TEXT("MI_Saved"));
	UMaterialInstanceConstant* Instance = Fixture.NewAsset<UMaterialInstanceConstant>(*InstancePackage, TEXT("MI_Saved"));
	REQUIRE(Instance);
	Instance->Parent = Parent;

	FScalarParameterValue Scalar;
	Scalar.ParameterInfo.Name = TEXT("Brightness");
	Scalar.ParameterValue = 2.5f;
	Instance->ScalarParameterValues.Add(Scalar);
	FScalarParameterValue OtherScalar;
	OtherScalar.ParameterInfo.Name = TEXT("Roughness");
	OtherScalar.ParameterValue = -0.25f;
	Instance->ScalarParameterValues.Add(OtherScalar);

	FVectorParameterValue Vector;
	Vector.ParameterInfo.Name = TEXT("Tint");
	Vector.ParameterValue = FLinearColor(0.25f, 0.5f, 0.75f, 1.f);
	Instance->VectorParameterValues.Add(Vector);

	Instance->BasePropertyOverrides.bOverride_OpacityMaskClipValue = true;
	Instance->BasePropertyOverrides.OpacityMaskClipValue = 0.125f;

	UMaterialInstanceConstant* Loaded = Fixture.SaveAndReload<UMaterialInstanceConstant>(*InstancePackage, TEXT("MI_Saved"));
	REQUIRE(Loaded);

	REQUIRE(Loaded->Parent != nullptr);
	CHECK(Loaded->Parent->GetPathName() == TEXT("/MaterialCookTests/M_InstanceParent.M_InstanceParent"));

	REQUIRE(Loaded->ScalarParameterValues.Num() == 2);
	CHECK(Loaded->ScalarParameterValues[0].ParameterInfo == Scalar.ParameterInfo);
	CHECK(Loaded->ScalarParameterValues[0].ParameterInfo.Name == TEXT("Brightness"));
	CHECK(Loaded->ScalarParameterValues[0].ParameterValue == 2.5f);
	CHECK(Loaded->ScalarParameterValues[1].ParameterInfo == OtherScalar.ParameterInfo);
	CHECK(Loaded->ScalarParameterValues[1].ParameterInfo.Name == TEXT("Roughness"));
	CHECK(Loaded->ScalarParameterValues[1].ParameterValue == -0.25f);

	REQUIRE(Loaded->VectorParameterValues.Num() == 1);
	CHECK(Loaded->VectorParameterValues[0].ParameterInfo == Vector.ParameterInfo);
	CHECK(Loaded->VectorParameterValues[0].ParameterInfo.Name == TEXT("Tint"));
	CHECK(Loaded->VectorParameterValues[0].ParameterValue == FLinearColor(0.25f, 0.5f, 0.75f, 1.f));

	CHECK(Loaded->BasePropertyOverrides.bOverride_OpacityMaskClipValue);
	CHECK(Loaded->BasePropertyOverrides.OpacityMaskClipValue == 0.125f);
	// A property the instance does not override stays off
	CHECK(!Loaded->BasePropertyOverrides.bOverride_BlendMode);
	CHECK(!Loaded->BasePropertyOverrides.bOverride_TwoSided);
}

// Regression: an instance saved before its static parameters moved loads without them, so its shaders use the parent's values.
TEST_CASE("RenderCooker::MaterialInstanceSaveLoad::The data of old instances loads", "[RenderCooker][Materials]")
{
	FMaterialCookFixture Fixture;
	UMaterialInstanceConstant* Source = Fixture.NewAsset<UMaterialInstanceConstant>(*Fixture.NewPackage(TEXT("MI_Old")), TEXT("MI_Old"));
	REQUIRE(Source);
	UMaterialInstanceConstant* Loaded = Fixture.NewAsset<UMaterialInstanceConstant>(*Fixture.NewPackage(TEXT("MI_OldLoaded")), TEXT("MI_OldLoaded"));
	REQUIRE(Loaded);
	FMaterialInstanceLegacyBuildData& LoadedLegacyData = Loaded->GetPartial<FMaterialInstanceLegacyBuildData>();

	const FStaticSwitchParameter Switch(FMaterialParameterInfo(TEXT("UseDetail")), true, true, FGuid(1, 2, 3, 4));
	const FStaticComponentMaskParameter Mask(FMaterialParameterInfo(TEXT("Channels")), true, false, true, false, true, FGuid(5, 6, 7, 8));

	SECTION("The legacy properties keep their saved names and aren't cooked")
	{
		for (const TCHAR* Name : { TEXT("StaticParameters"), TEXT("bSavedCachedData") })
		{
			INFO(Name);
			const FProperty* Property = UMaterialInstance::StaticClass()->FindPropertyByName(Name);
			REQUIRE(Property);
			CHECK(Property->HasAllPropertyFlags(CPF_EditorOnly | CPF_Deprecated));
		}
	}

	SECTION("Static parameters saved with the instance move to where they are now")
	{
		FStaticParameterSet& SourceParameters = Source->GetPartial<FMaterialInstanceLegacyBuildData>().StaticParameters_DEPRECATED;
		SourceParameters.StaticSwitchParameters.Add(Switch);
		SourceParameters.EditorOnly.StaticComponentMaskParameters.Add(Mask);

		// Deprecated properties save only in an archive that asks for them.
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		FObjectAndNameAsStringProxyArchive SaveArchive(Writer, false);
		SaveArchive.SetPortFlags(PPF_UseDeprecatedProperties);
		Source->Serialize(SaveArchive);

		FMemoryReader Reader(Bytes);
		FObjectAndNameAsStringProxyArchive LoadArchive(Reader, false);
		Loaded->Serialize(LoadArchive);
		REQUIRE(!LoadArchive.IsError());

		const FStaticParameterSet Parameters = Loaded->GetStaticParameters();
		REQUIRE(Parameters.StaticSwitchParameters.Num() == 1);
		CHECK(Parameters.StaticSwitchParameters[0] == Switch);
		REQUIRE(Parameters.EditorOnly.StaticComponentMaskParameters.Num() == 1);
		CHECK(Parameters.EditorOnly.StaticComponentMaskParameters[0] == Mask);
		CHECK(LoadedLegacyData.StaticParameters_DEPRECATED.IsEmpty());
	}

	FMaterialInterfaceEditorEvents& Events = Loaded->GetPartial<FMaterialInterfaceEditorEvents>();

	SECTION("An old archive turns the overridden terrain layer parameters into layers and drops the others")
	{
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		FStaticTerrainLayerWeightParameter Overridden;
		Overridden.ParameterInfo_DEPRECATED.Name = TEXT("Grass");
		Overridden.bOverride_DEPRECATED = true;
		Overridden.WeightmapIndex = 2;
		FStaticTerrainLayerWeightParameter NotOverridden;
		NotOverridden.ParameterInfo_DEPRECATED.Name = TEXT("Rock");
		NotOverridden.bOverride_DEPRECATED = false;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		LoadedLegacyData.StaticParameters_DEPRECATED.EditorOnly.TerrainLayerWeightParameters = { NotOverridden, Overridden };

		const TArray<uint8> Empty;
		FMemoryReader Reader(Empty);
		Reader.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, FFortniteMainBranchObjectVersion::TerrainLayerWeightsAreNotParameters - 1, TEXT("FortniteMain"));
		Events.SerializeEditor(Reader);

		const FStaticParameterSet Parameters = Loaded->GetStaticParameters();
		REQUIRE(Parameters.EditorOnly.TerrainLayerWeightParameters.Num() == 1);
		CHECK(Parameters.EditorOnly.TerrainLayerWeightParameters[0].LayerName == TEXT("Grass"));
		CHECK(Parameters.EditorOnly.TerrainLayerWeightParameters[0].WeightmapIndex == 2);
		CHECK(LoadedLegacyData.StaticParameters_DEPRECATED.IsEmpty());
	}

	SECTION("An old archive turns the material layers parameter into the layers of the instance")
	{
		// The parameter is private: only old assets fill it, by its saved name.
		const FProperty* LayersProperty = FStaticParameterSet::StaticStruct()->FindPropertyByName(TEXT("MaterialLayersParameters"));
		REQUIRE(LayersProperty);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		FStaticMaterialLayersParameter& LayersParameter = LayersProperty->ContainerPtrToValuePtr<TArray<FStaticMaterialLayersParameter>>(&LoadedLegacyData.StaticParameters_DEPRECATED)->AddDefaulted_GetRef();
		LayersParameter.Value.AddDefaultBackgroundLayer();
		LayersParameter.Value.AppendBlendedLayer();
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

		const TArray<uint8> Empty;
		FMemoryReader Reader(Empty);
		Reader.SetCustomVersion(FUE5ReleaseStreamObjectVersion::GUID, FUE5ReleaseStreamObjectVersion::MaterialLayerStacksAreNotParameters - 1, TEXT("UE5Release"));
		Events.SerializeEditor(Reader);

		FMaterialLayersFunctions Layers;
		REQUIRE(Loaded->GetStaticParameters().GetMaterialLayers(Layers));
		CHECK(Layers.Layers.Num() == 2);
		CHECK(Layers.EditorOnly.LayerStates.Num() == 2);
		CHECK(LoadedLegacyData.StaticParameters_DEPRECATED.IsEmpty());
	}

	SECTION("Static parameters that the oldest instances wrote without tags load")
	{
		FStaticParameterSet Written;
		Written.EditorOnly.StaticComponentMaskParameters.Add(Mask);
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		FObjectAndNameAsStringProxyArchive SaveArchive(Writer, false);
		Written.SerializeLegacy(SaveArchive);

		FMemoryReader Reader(Bytes);
		FObjectAndNameAsStringProxyArchive LoadArchive(Reader, false);
		Events.SerializeLegacyStaticParameters(LoadArchive);

		const FStaticParameterSet Parameters = Loaded->GetStaticParameters();
		REQUIRE(Parameters.EditorOnly.StaticComponentMaskParameters.Num() == 1);
		CHECK(Parameters.EditorOnly.StaticComponentMaskParameters[0] == Mask);
	}

	SECTION("Cached data that only the legacy flag tells about is read")
	{
		Source->GetPartial<FMaterialInstanceLegacyCachedData>().bSavedCachedData_DEPRECATED = true;
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		FObjectAndNameAsStringProxyArchive SaveArchive(Writer, false);
		SaveArchive.SetPortFlags(PPF_UseDeprecatedProperties);
		Source->Serialize(SaveArchive);
		// The instance wrote no cached data of its own. Append it where an old asset has it.
		UScriptStruct* CachedDataStruct = FMaterialInstanceCachedData::StaticStruct();
		FMaterialInstanceCachedData CachedData;
		CachedDataStruct->SerializeTaggedProperties(SaveArchive, reinterpret_cast<uint8*>(&CachedData), CachedDataStruct, nullptr);

		FMemoryReader Reader(Bytes);
		FObjectAndNameAsStringProxyArchive LoadArchive(Reader, false);
		Loaded->Serialize(LoadArchive);
		CHECK(!LoadArchive.IsError());
		CHECK(Reader.AtEnd());
		CHECK(!Loaded->GetPartial<FMaterialInstanceLegacyCachedData>().bSavedCachedData_DEPRECATED);
	}
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && WITH_EDITOR
