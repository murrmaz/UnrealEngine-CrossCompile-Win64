// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreGlobals.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Interfaces/ITargetPlatformSettings.h"
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ScopeExit.h"
#include "StaticMeshLODGroup.h"

#if WITH_DEV_AUTOMATION_TESTS

/**
 * Adds a LOD group entry to a target platform's [StaticMeshLODSettings] and checks what FStaticMeshLODSettings::Initialize
 * reads from it through both platform overloads: the group's index and names, the per-group defaults, the per-LOD reduction
 * settings derived from the base and per-LOD percentages, and the multipliers and biases FStaticMeshLODGroup::GetSettings
 * applies. It also covers TerminationCriterion, which MeshBuild's low-level test can't parse without Engine's enum package.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshLODGroupSettingsTest, "Editor.Meshes.StaticMesh.LODGroupSettings", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshLODGroupSettingsTest::RunTest(const FString& Parameters)
{
	// Use a platform whose config is not GConfig: platform config caches are never written to disk, so the entry added
	// here cannot reach a saved ini.
	const ITargetPlatform* TargetPlatform = nullptr;
	for (const ITargetPlatform* Candidate : GetTargetPlatformManagerRef().GetTargetPlatforms())
	{
		if (Candidate->GetTargetPlatformSettings()->GetConfigSystem() != GConfig)
		{
			TargetPlatform = Candidate;
			break;
		}
	}
	if (!TargetPlatform)
	{
		AddError(TEXT("Found no target platform with its own config cache."));
		return false;
	}

	FConfigCacheIni* ConfigSystem = TargetPlatform->GetTargetPlatformSettings()->GetConfigSystem();
	const TCHAR* Section = TEXT("StaticMeshLODSettings");
	const FName GroupName(TEXT("LODGroupSettingsTest"));
	ConfigSystem->SetString(Section, *GroupName.ToString(),
		TEXT("(NumLODs=3,MaxNumStreamedLODs=2,MaxNumOptionalLODs=1,bSupportLODStreaming=1,LightMapResolution=33,")
		TEXT("TerminationCriterion=Vertices,BasePercentTriangles=50,LODPercentTriangles=25,BasePercentTrianglesMult=50,LODPercentTrianglesMult=80,")
		TEXT("PixelError=12,PixelErrorBias=2,Name=LOCTEXT(\"LODGroupSettingsTestLOD\",\"LOD Group Settings Test\"))"),
		GEngineIni);
	ON_SCOPE_EXIT
	{
		ConfigSystem->RemoveKey(Section, *GroupName.ToString(), GEngineIni);
	};

	FStaticMeshLODSettings FromPlatform;
	FromPlatform.Initialize(TargetPlatform);
	FStaticMeshLODSettings FromSettings;
	FromSettings.Initialize(TargetPlatform->GetTargetPlatformSettings());

	for (const FStaticMeshLODSettings* LODSettings : { &FromPlatform, &FromSettings })
	{
		const TCHAR* Overload = (LODSettings == &FromPlatform) ? TEXT("Initialize(ITargetPlatform)") : TEXT("Initialize(ITargetPlatformSettings)");

		TArray<FName> Names;
		LODSettings->GetLODGroupNames(Names);
		TArray<FText> DisplayNames;
		LODSettings->GetLODGroupDisplayNames(DisplayNames);
		TestEqual(FString::Printf(TEXT("%s: one display name per group"), Overload), DisplayNames.Num(), Names.Num());
		TestTrue(FString::Printf(TEXT("%s: the default group exists"), Overload), Names.Contains(NAME_None));

		const int32 GroupIndex = Names.IndexOfByKey(GroupName);
		if (!TestNotEqual(FString::Printf(TEXT("%s: the test group is listed"), Overload), GroupIndex, int32(INDEX_NONE)))
		{
			continue;
		}
		TestEqual(FString::Printf(TEXT("%s: group index matches its place in the names"), Overload), LODSettings->GetLODGroupIdx(GroupName), GroupIndex);
		TestEqual(FString::Printf(TEXT("%s: unknown group has no index"), Overload), LODSettings->GetLODGroupIdx(FName(TEXT("LODGroupSettingsTestUnknown"))), int32(INDEX_NONE));
		if (DisplayNames.IsValidIndex(GroupIndex))
		{
			TestEqual(FString::Printf(TEXT("%s: display name"), Overload), DisplayNames[GroupIndex].ToString(), FString(TEXT("LOD Group Settings Test")));
		}

		const FStaticMeshLODGroup& Group = LODSettings->GetLODGroup(GroupName);
		TestEqual(FString::Printf(TEXT("%s: NumLODs"), Overload), Group.GetDefaultNumLODs(), 3);
		TestEqual(FString::Printf(TEXT("%s: MaxNumStreamedLODs"), Overload), Group.GetDefaultMaxNumStreamedLODs(), 2);
		TestEqual(FString::Printf(TEXT("%s: MaxNumOptionalLODs"), Overload), Group.GetDefaultMaxNumOptionalLODs(), 1);
		TestTrue(FString::Printf(TEXT("%s: LOD streaming"), Overload), Group.IsLODStreamingSupported());
		TestEqual(FString::Printf(TEXT("%s: LightMapResolution rounds up to a multiple of 4"), Overload), Group.GetDefaultLightMapResolution(), 36);

		// LOD0 keeps BasePercentTriangles, and each later LOD is the previous one times LODPercentTriangles.
		TestEqual(FString::Printf(TEXT("%s: LOD0 PercentTriangles"), Overload), Group.GetDefaultSettings(0).PercentTriangles, 0.5f, KINDA_SMALL_NUMBER);
		TestEqual(FString::Printf(TEXT("%s: LOD1 PercentTriangles"), Overload), Group.GetDefaultSettings(1).PercentTriangles, 0.125f, KINDA_SMALL_NUMBER);
		TestEqual(FString::Printf(TEXT("%s: LOD2 PercentTriangles"), Overload), Group.GetDefaultSettings(2).PercentTriangles, 0.03125f, KINDA_SMALL_NUMBER);
		TestEqual(FString::Printf(TEXT("%s: later LODs copy PixelError"), Overload), Group.GetDefaultSettings(2).PixelError, 12.0f, KINDA_SMALL_NUMBER);
		TestTrue(FString::Printf(TEXT("%s: later LODs copy TerminationCriterion"), Overload),
			Group.GetDefaultSettings(2).TerminationCriterion == EStaticMeshReductionTerimationCriterion::Vertices);

		// GetSettings multiplies LOD0 by BasePercentTrianglesMult and later LODs by LODPercentTrianglesMult, and adds the biases.
		const FMeshReductionSettings LOD0 = Group.GetSettings(Group.GetDefaultSettings(0), 0);
		const FMeshReductionSettings LOD1 = Group.GetSettings(Group.GetDefaultSettings(1), 1);
		TestEqual(FString::Printf(TEXT("%s: GetSettings LOD0 PercentTriangles"), Overload), LOD0.PercentTriangles, 0.25f, KINDA_SMALL_NUMBER);
		TestEqual(FString::Printf(TEXT("%s: GetSettings LOD1 PercentTriangles"), Overload), LOD1.PercentTriangles, 0.1f, KINDA_SMALL_NUMBER);
		TestEqual(FString::Printf(TEXT("%s: GetSettings PixelError bias"), Overload), LOD1.PixelError, 14.0f, KINDA_SMALL_NUMBER);

		TestTrue(FString::Printf(TEXT("%s: unknown group falls back to the default group"), Overload),
			&LODSettings->GetLODGroup(FName(TEXT("LODGroupSettingsTestUnknown"))) == &LODSettings->GetLODGroup(NAME_None));
	}

	return !HasAnyErrors();
}

/**
 * Catches: a target platform that, with Engine, doesn't hold its own LOD settings read from its config. Each platform settings
 * object must have its own, and a platform must return those of its settings object, with the groups of its config. Target
 * platforms that share a settings object, such as a console's game and client platforms, share the LOD settings.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStaticMeshPlatformLODSettingsTest, "Editor.Meshes.StaticMesh.PlatformLODSettings", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FStaticMeshPlatformLODSettingsTest::RunTest(const FString& Parameters)
{
	// ITargetPlatform::GetTargetPlatformSettings returns the platform itself, so the settings objects come from the manager
	TMap<const FStaticMeshLODSettings*, const ITargetPlatformSettings*> SettingsByLODSettings;
	for (const ITargetPlatformSettings* Settings : GetTargetPlatformManagerRef().GetTargetPlatformSettings())
	{
		const ITargetPlatformSettings* Other = SettingsByLODSettings.FindOrAdd(&Settings->GetStaticMeshLODSettings(), Settings);
		if (Other != Settings)
		{
			AddError(FString::Printf(TEXT("Two platform settings objects, of %s and %s, return the same LOD settings object"), *Settings->IniPlatformName(), *Other->IniPlatformName()));
		}
	}
	TestTrue(TEXT("There are platform settings objects"), SettingsByLODSettings.Num() > 0);

	int32 NumPlatformsWithListedSettings = 0;
	for (const ITargetPlatform* Platform : GetTargetPlatformManagerRef().GetTargetPlatforms())
	{
		const FString PlatformName = Platform->PlatformName();
		const FStaticMeshLODSettings& LODSettings = Platform->GetStaticMeshLODSettings();
		// The manager doesn't list the settings objects of custom platform modules
		if (const ITargetPlatformSettings* const* Settings = SettingsByLODSettings.Find(&LODSettings))
		{
			++NumPlatformsWithListedSettings;
			TestEqual(FString::Printf(TEXT("%s: the LOD settings are from the platform's own settings object"), *PlatformName),
				(*Settings)->IniPlatformName(), Platform->IniPlatformName());
		}

		FStaticMeshLODSettings FromConfig;
		FromConfig.Initialize(Platform);
		TArray<FName> ExpectedNames;
		FromConfig.GetLODGroupNames(ExpectedNames);
		TArray<FName> Names;
		LODSettings.GetLODGroupNames(Names);
		TestTrue(FString::Printf(TEXT("%s: the LOD groups are those of the platform's config"), *PlatformName), Names == ExpectedNames);
		TestTrue(FString::Printf(TEXT("%s: the config has LOD groups besides the default one"), *PlatformName), Names.Num() > 1);
		for (const FName Name : ExpectedNames)
		{
			TestEqual(FString::Printf(TEXT("%s: NumLODs of %s"), *PlatformName, *Name.ToString()),
				LODSettings.GetLODGroup(Name).GetDefaultNumLODs(), FromConfig.GetLODGroup(Name).GetDefaultNumLODs());
		}
	}
	TestTrue(TEXT("There are platforms that return the LOD settings of a listed settings object"), NumPlatformsWithListedSettings > 0);
	return !HasAnyErrors();
}

#endif // WITH_DEV_AUTOMATION_TESTS
