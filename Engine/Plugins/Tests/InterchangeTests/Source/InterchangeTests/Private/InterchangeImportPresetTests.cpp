// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "Engine/MeshBuildSettings.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "InterchangeImportPresetAsset.h"
#include "InterchangeTranslatorBase.h"
#include "Misc/AutomationTest.h"
#include "StructUtils/InstancedStruct.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * A new preset for a mesh translator has default static and skeletal mesh build settings. Older presets hold the engine's build settings
 * structs, and loading them puts the values in the Interchange structs.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInterchangeImportPresetBuildSettingsTest, "System.Interchange.ImportPreset.BuildSettings", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FInterchangeImportPresetBuildSettingsTest::RunTest(const FString& Parameters)
{
	UClass* TranslatorClass = LoadClass<UInterchangeTranslatorBase>(nullptr, TEXT("/Script/InterchangeImport.InterchangeFbxTranslator"));
	if (!TestNotNull(TEXT("FBX translator class"), TranslatorClass))
	{
		return false;
	}

	UInterchangeImportPresetAsset* Preset = NewObject<UInterchangeImportPresetAsset>(GetTransientPackage());
	if (!TestTrue(TEXT("Translator class is set"), Preset->SetTranslatorClass(TranslatorClass)))
	{
		return false;
	}

	FInstancedStruct Settings;
	TestTrue(TEXT("New preset has static mesh settings"), Preset->GetBuildSettings(UStaticMesh::StaticClass(), Settings));
	TestTrue(TEXT("New static mesh settings use the Interchange struct"), Settings.GetScriptStruct() == FInterchangeStaticMeshBuildSettings::StaticStruct());
	TestTrue(TEXT("New preset has skeletal mesh settings"), Preset->GetBuildSettings(USkeletalMesh::StaticClass(), Settings));
	TestTrue(TEXT("New skeletal mesh settings use the Interchange struct"), Settings.GetScriptStruct() == FInterchangeSkeletalMeshBuildSettings::StaticStruct());

	FMeshBuildSettings StaticSettings;
	StaticSettings.MinLightmapResolution = 77;
	FSkeletalMeshBuildSettings SkeletalSettings;
	SkeletalSettings.ThresholdPosition = 0.5f;
	if (!TestTrue(TEXT("Engine static mesh settings are stored"), Preset->SetBuildSettings(UStaticMesh::StaticClass(), FInstancedStruct::Make(StaticSettings)))
		|| !TestTrue(TEXT("Engine skeletal mesh settings are stored"), Preset->SetBuildSettings(USkeletalMesh::StaticClass(), FInstancedStruct::Make(SkeletalSettings))))
	{
		return false;
	}

	// Duplicating runs PostLoad on the copy
	const UInterchangeImportPresetAsset* Loaded = DuplicateObject(Preset, GetTransientPackage());
	if (!TestNotNull(TEXT("Loaded preset"), Loaded))
	{
		return false;
	}

	Settings.Reset();
	Loaded->GetBuildSettings(UStaticMesh::StaticClass(), Settings);
	const FInterchangeStaticMeshBuildSettings* LoadedStatic = Settings.GetPtr<FInterchangeStaticMeshBuildSettings>();
	if (TestNotNull(TEXT("Loaded static mesh settings use the Interchange struct"), LoadedStatic))
	{
		TestTrue(TEXT("Loaded static mesh settings keep their values"), LoadedStatic->BuildSettings == StaticSettings);
	}

	FInstancedStruct LoadedSkeletalSettings;
	Loaded->GetBuildSettings(USkeletalMesh::StaticClass(), LoadedSkeletalSettings);
	const FInterchangeSkeletalMeshBuildSettings* LoadedSkeletal = LoadedSkeletalSettings.GetPtr<FInterchangeSkeletalMeshBuildSettings>();
	if (TestNotNull(TEXT("Loaded skeletal mesh settings use the Interchange struct"), LoadedSkeletal))
	{
		TestEqual(TEXT("Loaded skeletal mesh settings keep their values"), LoadedSkeletal->BuildSettings.ThresholdPosition, SkeletalSettings.ThresholdPosition);
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
