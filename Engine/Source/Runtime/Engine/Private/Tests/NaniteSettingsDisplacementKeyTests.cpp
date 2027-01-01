// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS

#include "Engine/MeshNaniteSettings.h"
#include "Engine/Texture2D.h"
#include "Misc/AutomationTest.h"
#include "RenderCooker/TextureBuildData.h"
#include "RenderCooker/TextureSource.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshBuildDDCKey.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNaniteSettingsDisplacementKeyTest, "Editor.Meshes.StaticMesh.NaniteSettingsDisplacementKey",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNaniteSettingsDisplacementKeyTest::RunTest(const FString& Parameters)
{
	auto MakeTexture = [](uint8 Blue)
	{
		UTexture2D* Texture = NewObject<UTexture2D>(GetTransientPackage());
		const uint8 Pixel[] = { Blue, 0, 0, 255 };
		Texture->GetPartial<FTextureBuildData>().Source.Init(1, 1, 1, 1, TSF_BGRA8, Pixel);
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Mirror;
		return Texture;
	};

	UTexture2D* Texture = MakeTexture(1);
	FTextureSource& Source = Texture->GetPartial<FTextureBuildData>().Source;
	const FGuid Id(1, 2, 3, 4);
	Source.SetId(Id, false);
	UTexture2D* HashedTexture = MakeTexture(2);
	const FGuid HashedId = HashedTexture->GetPartial<FTextureBuildData>().Source.GetId();
	TestTrue(TEXT("The second texture has a hash-derived ID"), HashedTexture->GetPartial<FTextureBuildData>().Source.GetIdString().EndsWith(TEXT("X")));

	FMeshNaniteSettings Settings;
	auto Key = [&Settings](bool bForceEnabled = false)
	{
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		UE::MeshBuild::SerializeNaniteSettingsForDDC(Writer, Settings, bForceEnabled);
		return Bytes;
	};

	// Keep unrelated settings out of the expectation. Each map appends its fields without an array count.
	const TArray<uint8> Prefix = Key();
	FMeshDisplacementMap& Map = Settings.DisplacementMaps.AddDefaulted_GetRef();
	Map.Texture = Texture;
	Map.Magnitude = 3.5f;
	Map.Center = 0.25f;
	const TArray<uint8> Original = Key();

	Source.SetId(FGuid(1, 2, 3, 5), false);
	TestTrue(TEXT("Source GUID changes the key"), Key() != Original);
	Source.SetId(Id, false);
	Texture->AddressX = TA_Wrap;
	TestTrue(TEXT("X addressing changes the key"), Key() != Original);
	Texture->AddressX = TA_Clamp;
	Texture->AddressY = TA_Wrap;
	TestTrue(TEXT("Y addressing changes the key"), Key() != Original);
	Texture->AddressY = TA_Mirror;
	Map.Magnitude = 2.5f;
	TestTrue(TEXT("Magnitude changes the key"), Key() != Original);
	Map.Magnitude = 3.5f;
	Map.Center = 0.5f;
	TestTrue(TEXT("Center changes the key"), Key() != Original);
	Map.Center = 0.25f;
	TestTrue(TEXT("Restoring the inputs restores the key"), Key() == Original);

	// A null texture contributes just its two floats, even between two valid textures.
	FMeshDisplacementMap& Empty = Settings.DisplacementMaps.AddDefaulted_GetRef();
	Empty.Magnitude = -2.0f;
	Empty.Center = 0.75f;
	FMeshDisplacementMap& Hashed = Settings.DisplacementMaps.AddDefaulted_GetRef();
	Hashed.Texture = HashedTexture;
	Hashed.Magnitude = 1.0f;
	Hashed.Center = 0.5f;
	Settings.DisplacementMaps.Add(FMeshDisplacementMap(Settings.DisplacementMaps[0]));

	TArray<uint8> Suffix;
	FMemoryWriter Expected(Suffix, /*bIsPersistent=*/ true);
	auto WriteTexture = [&Expected](FGuid TextureId, float Magnitude, float Center)
	{
		uint8 X = TA_Clamp;
		uint8 Y = TA_Mirror;
		Expected << TextureId << X << Y << Magnitude << Center;
	};
		WriteTexture(Id, 3.5f, 0.25f);
	float EmptyMagnitude = -2.0f;
	float EmptyCenter = 0.75f;
	Expected << EmptyMagnitude << EmptyCenter;
	WriteTexture(HashedId, 1.0f, 0.5f);
	WriteTexture(Id, 3.5f, 0.25f);

	TArray<uint8> Reference = Prefix;
	Reference.Append(Suffix);
	TestTrue(TEXT("Displacement fields match the persistent key bytes in map order"), Key() == Reference);
	Settings.DisplacementMaps.Swap(0, 1);
	TestTrue(TEXT("Changing map order changes the key"), Key() != Reference);
	Settings.DisplacementMaps.Swap(0, 1);
	Settings.DisplacementMaps[2].Texture = MakeTexture(2);
	TestTrue(TEXT("An equivalent source on a different object preserves the key"), Key() == Reference);
	Settings.DisplacementMaps[2].Texture = MakeTexture(3);
	TestTrue(TEXT("Changing only source pixels changes the key"), Key() != Reference);
	Settings.DisplacementMaps[2].Texture = HashedTexture;

	Settings.ShapePreservation = ENaniteShapePreservation::Voxelize;
	const TArray<uint8> VoxelKey = Key(true);
	Settings.DisplacementMaps.Reset();
	TArray<uint8> VoxelReference = Key(true);
	VoxelReference.Append(Suffix);
	TestTrue(TEXT("Forced voxel settings precede the same displacement fields"), VoxelKey == VoxelReference);
	return true;
}

#endif // WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
