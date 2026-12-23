// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "HAL/IConsoleManager.h"
#include "MeshReductionModuleNames.h"
#include "Misc/ConfigCacheIni.h"

#include "TestHarness.h"

namespace UE::MeshReduction::ModuleNamesTests
{
	static const TCHAR* const Section = TEXT("/Script/Engine.MeshSimplificationSettings");
	static const TCHAR* const Key = TEXT("r.MeshReductionModule");

	// A console variable that stands for r.MeshReductionModule, registered for one test
	struct FTestCVar
	{
		IConsoleVariable* CVar = IConsoleManager::Get().RegisterConsoleVariable(TEXT("MeshReductionModuleNamesTests.Module"), TEXT("DefaultReduction"), TEXT("Test only"), ECVF_Default);

		FTestCVar()
		{
			// Registering a name again returns the variable with the value an earlier section set, so each section starts from the default
			if (CVar)
			{
				CVar->Set(TEXT("DefaultReduction"), ECVF_SetByCommandline);
			}
		}

		~FTestCVar()
		{
			IConsoleManager::Get().UnregisterConsoleObject(CVar);
		}
	};
}

TEST_CASE("MeshReductionInterface::ResolveReductionModuleName", "[MeshReductionInterface]")
{
	using namespace UE::MeshReduction;
	using namespace UE::MeshReduction::ModuleNamesTests;

	FTestCVar TestCVar;
	REQUIRE(TestCVar.CVar != nullptr);
	// A config cache that only lives in memory, so the test doesn't read or write ini files or GConfig
	FConfigCacheIni Config(EConfigCacheType::Temporary);
	const FString Filename = TEXT("MeshReductionModuleNamesTests.ini");
	Config.Add(Filename, FConfigFile());

	SECTION("The ini key Project Settings writes wins over the console variable")
	{
		Config.SetString(Section, Key, TEXT("IniReduction"), Filename);
		TestCVar.CVar->Set(TEXT("CommandLineReduction"), ECVF_SetByCommandline);

		bool bFromIni = false;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("IniReduction"));
		CHECK(bFromIni);
	}

	SECTION("An empty ini value counts, and asks for any module")
	{
		Config.SetString(Section, Key, TEXT(""), Filename);

		bool bFromIni = false;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni).IsEmpty());
		CHECK(bFromIni);
	}

	SECTION("Without an ini value, the console variable's default")
	{
		bool bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("DefaultReduction"));
		CHECK_FALSE(bFromIni);

		bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(nullptr, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("DefaultReduction"));
		CHECK_FALSE(bFromIni);
	}

	SECTION("Without an ini value, the console variable as ConsoleVariables.ini or the command line set it")
	{
		TestCVar.CVar->Set(TEXT("CommandLineReduction"), ECVF_SetByCommandline);

		bool bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("CommandLineReduction"));
		CHECK_FALSE(bFromIni);
	}

	SECTION("The property-style key is not read, as the editor's own config loading doesn't read it for this property")
	{
		Config.SetString(Section, TEXT("MeshReductionModuleName"), TEXT("PropertyKeyReduction"), Filename);

		bool bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("DefaultReduction"));
		CHECK_FALSE(bFromIni);
	}

	SECTION("Only the given section is read")
	{
		Config.SetString(TEXT("/Script/Engine.SkeletalMeshSimplificationSettings"), Key, TEXT("OtherSectionReduction"), Filename);

		bool bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("DefaultReduction"));
		CHECK_FALSE(bFromIni);
	}

	SECTION("Only the given file is read")
	{
		const FString OtherFilename = TEXT("MeshReductionModuleNamesTestsOther.ini");
		Config.Add(OtherFilename, FConfigFile());
		Config.SetString(Section, Key, TEXT("OtherFileReduction"), OtherFilename);

		bool bFromIni = true;
		CHECK(Private::ResolveReductionModuleName(&Config, Filename, Section, Key, *TestCVar.CVar, bFromIni) == TEXT("DefaultReduction"));
		CHECK_FALSE(bFromIni);
	}
}

#endif // WITH_LOW_LEVEL_TESTS
