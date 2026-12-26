// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "CookTestAsset.h"
#include "CookTestProject.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/ScopeLock.h"
#include "TestHarness.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"

namespace UE::Cook::Tests
{

// Whether the cooked package has the name in its name table, as every exported object's name is.
static bool HasName(const FTestPackageStore::FPackage& Package, FAnsiStringView Name)
{
	const FAnsiStringView Data(static_cast<const ANSICHAR*>(Package.Data.GetData()), static_cast<int32>(Package.Data.GetSize()));
	for (int32 Offset = 0; Offset + Name.Len() <= Data.Len(); ++Offset)
	{
		if (FMemory::Memcmp(Data.GetData() + Offset, Name.GetData(), Name.Len()) == 0)
		{
			return true;
		}
	}
	return false;
}

TEST_CASE("Cooker::EditorOnly::CapabilitiesComeFromThePlatform", "[Cooker]")
{
	struct FExpected
	{
		const TCHAR* Platform;
		bool bAllowsEditorObjects;
		bool bClientOnly;
		bool bServerOnly;
	};
	for (const FExpected& Expected : {
		FExpected{ TEXT("Windows"), false, false, false },
		FExpected{ TEXT("WindowsClient"), false, true, false },
		FExpected{ TEXT("WindowsServer"), false, false, true },
		FExpected{ TEXT("WindowsEditor"), true, false, false } })
	{
		INFO(TCHAR_TO_UTF8(Expected.Platform));
		const ITargetPlatform* Platform = GetTargetPlatformManagerRef().FindTargetPlatform(Expected.Platform);
		REQUIRE(Platform);
		const FTargetPlatformCapabilities Capabilities(Platform);
		CHECK(Capabilities.bAllowsEditorObjects == Expected.bAllowsEditorObjects);
		CHECK(Capabilities.bClientOnly == Expected.bClientOnly);
		CHECK(Capabilities.bServerOnly == Expected.bServerOnly);
	}

	// Without a platform, as in an editor save, everything is allowed
	const FTargetPlatformCapabilities NoPlatform(nullptr);
	CHECK(NoPlatform.bAllowsEditorObjects);
	CHECK_FALSE(NoPlatform.bClientOnly);
	CHECK_FALSE(NoPlatform.bServerOnly);
}

TEST_CASE("Cooker::EditorOnly::LeavesOutEditorOnlyObjects", "[Cooker]")
{
	FCookTestProject Project;
	UPackage* Package = CreatePackage(TEXT("/CookerTests/WithEditorOnly"));
	UCookTestAsset* Asset = NewObject<UCookTestAsset>(Package, TEXT("WithEditorOnly"), RF_Public | RF_Standalone);
	UCookTestAsset* Kept = NewObject<UCookTestAsset>(Asset, TEXT("KeptSubobject"));
	Asset->Reference = Kept;
	Kept->Reference = NewObject<UCookTestEditorOnlyObject>(Asset, TEXT("EditorOnlySubobject"));
	Project.SaveAsset(Asset);

	REQUIRE(Project.Cook({ TEXT("WithEditorOnly") }).Num() == 1);
	FScopeLock Lock(&Project.Store.Lock);
	const FTestPackageStore::FPackage* Cooked = Project.Store.Packages.Find(TEXT("/CookerTests/WithEditorOnly"));
	REQUIRE(Cooked);
	CHECK(HasName(*Cooked, "KeptSubobject"));
	CHECK_FALSE(HasName(*Cooked, "EditorOnlySubobject"));
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS
