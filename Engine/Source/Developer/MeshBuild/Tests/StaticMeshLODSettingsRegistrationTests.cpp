// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The static mesh LOD settings that target platforms get in a program without Engine. The platforms and the platform manager
// belong to each test, so no registration outlives it.

#if WITH_LOW_LEVEL_TESTS && !WITH_ENGINE

#include "Common/TargetPlatformBase.h"
#include "Common/TargetPlatformControlsBase.h"
#include "Common/TargetPlatformSettingsBase.h"
#include "HAL/PlatformProperties.h"
#include "Interfaces/ITargetDevice.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "PlatformInfo.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshLODSettingsRegistration.h"
#include "Templates/TypeCompatibleBytes.h"

#include "TestHarness.h"
#include "TestMacros/Assertions.h"

namespace UE::MeshBuild::Tests
{

/** A platform settings object. Its config can't be read, as in a program with ALLOW_OTHER_PLATFORM_CONFIG=0. */
class FTestPlatformSettings final : public TTargetPlatformSettingsBase<FPlatformProperties>
{
public:
	explicit FTestPlatformSettings(const TCHAR* IniPlatformName)
		: TTargetPlatformSettingsBase(nullptr, IniPlatformName)
	{
	}

	virtual FConfigCacheIni* GetConfigSystem() const override { return nullptr; }
	virtual void GetAllPossibleShaderFormats(TArray<FName>&) const override {}
	virtual void GetAllTargetedShaderFormats(TArray<FName>&) const override {}
};

/** Platform controls that have only a name. */
class FTestPlatformControls final : public TTargetPlatformControlsBase<FPlatformProperties>
{
public:
	/** Nothing in these tests reads the platform info, but it can't be null. */
	FTestPlatformControls(const TCHAR* InName, const PlatformInfo::FTargetPlatformInfo* UnreadPlatformInfo, ITargetPlatformSettings* PlatformSettings)
		: TTargetPlatformControlsBase(UnreadPlatformInfo, PlatformSettings)
		, Name(InName)
	{
	}

	virtual FString PlatformName() const override { return Name; }
	virtual void EnableDeviceCheck(bool) override {}
	virtual void GetAllDevices(TArray<ITargetDevicePtr>&) const override {}
	virtual bool GenerateStreamingInstallManifest(const TMultiMap<FString, int32>&, const TSet<int32>&) const override { return true; }
	virtual ITargetDevicePtr GetDefaultDevice() const override { return nullptr; }
	virtual ITargetDevicePtr GetDevice(const FTargetDeviceId&) override { return nullptr; }

private:
	FString Name;
};

/** A platform manager that has only the platforms and platform settings objects a test gives it. */
class FTestPlatformManager final : public ITargetPlatformManagerModule
{
public:
	TArray<ITargetPlatformSettings*> PlatformSettings;
	TArray<ITargetPlatform*> Platforms;
	FOnTargetPlatformsInvalidated OnInvalidated;

	virtual const TArray<ITargetPlatformSettings*>& GetTargetPlatformSettings() override { return PlatformSettings; }
	virtual const TArray<ITargetPlatform*>& GetTargetPlatforms() override { return Platforms; }
	virtual FOnTargetPlatformsInvalidated& GetOnTargetPlatformsInvalidatedDelegate() override { return OnInvalidated; }
	virtual void Invalidate() override { OnInvalidated.Broadcast(); }

	virtual const IAudioFormat* FindAudioFormat(FName) override { return nullptr; }
	virtual const IPhysXCooking* FindPhysXCooking(FName) override { return nullptr; }
	virtual const IShaderFormat* FindShaderFormat(FName) override { return nullptr; }
	virtual const ITextureFormat* FindTextureFormat(FName) override { return nullptr; }
	virtual ITargetDevicePtr FindTargetDevice(const FTargetDeviceId&) override { return nullptr; }
	virtual ITargetPlatform* FindTargetPlatform(FStringView) override { return nullptr; }
	virtual ITargetPlatform* FindTargetPlatform(FName) override { return nullptr; }
	virtual ITargetPlatform* FindTargetPlatform(const TCHAR*) override { return nullptr; }
	virtual ITargetPlatform* FindTargetPlatformWithSupport(FName, FName) override { return nullptr; }
	virtual const TArray<ITargetPlatform*>& GetCookingTargetPlatforms() override { return NoPlatforms; }
	virtual const TArray<ITargetPlatform*>& GetActiveTargetPlatforms() override { return NoPlatforms; }
	virtual const TArray<const IAudioFormat*>& GetAudioFormats() override { return NoAudioFormats; }
	virtual const TArray<const IPhysXCooking*>& GetPhysXCooking() override { return NoPhysXCooking; }
	virtual ITargetPlatform* GetRunningTargetPlatform() override { return nullptr; }
	virtual const TArray<const IShaderFormat*>& GetShaderFormats() override { return NoShaderFormats; }
	virtual const TArray<ITargetPlatformControls*>& GetTargetPlatformControls() override { return NoControls; }
	virtual bool HasInitErrors(FString*) const override { return false; }
	virtual bool RestrictFormatsToRuntimeOnly() override { return false; }
	virtual uint32 ShaderFormatVersion(FName) override { return 0; }
	virtual void SetupEnvironmentVariables(TArray<FString>&, const TArray<FString>&) override {}
	virtual bool UpdateAfterSDKInstall(FName) override { return false; }
	virtual FOnUpdatedAfterSDKInstall& GetOnUpdatedAfterSDKInstallDelegate() override { return OnUpdatedAfterSDKInstall; }

private:
	virtual void Initialize() override {}

	FOnUpdatedAfterSDKInstall OnUpdatedAfterSDKInstall;
	TArray<ITargetPlatform*> NoPlatforms;
	TArray<ITargetPlatformControls*> NoControls;
	TArray<const IAudioFormat*> NoAudioFormats;
	TArray<const IPhysXCooking*> NoPhysXCooking;
	TArray<const IShaderFormat*> NoShaderFormats;
};

/** LOD settings with one group, GroupName, that has NumLODs LODs. */
static FStaticMeshLODSettings MakeLODSettings(const TCHAR* GroupName, int32 NumLODs)
{
	TArray<TPair<FName, FString>> Entries;
	Entries.Emplace(FName(GroupName), FString::Printf(TEXT("(NumLODs=%d)"), NumLODs));
	FStaticMeshLODSettings LODSettings;
	LODSettings.Initialize(Entries);
	return LODSettings;
}

} // namespace UE::MeshBuild::Tests

// Catches: a crash when the platform's config can't be read. There is then only the default LOD group.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::A config that can't be read gives the default LOD group", "[MeshBuild][LODGroup]")
{
	UE::MeshBuild::Tests::FTestPlatformSettings Platform(TEXT("TestPlatform"));
	FStaticMeshLODSettings LODSettings;
	LODSettings.Initialize(&Platform);

	TArray<FName> GroupNames;
	LODSettings.GetLODGroupNames(GroupNames);
	REQUIRE(GroupNames.Num() == 1);
	CHECK(GroupNames[0] == NAME_None);
	CHECK(LODSettings.GetLODGroup(FName(TEXT("UnknownGroup"))).GetDefaultNumLODs() == 1);
}

// Catches: a platform that doesn't return the settings registered for it, and a merged platform, which is what callers hold,
// that doesn't pass the calls on to its settings object.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::A merged platform returns the registered settings", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings PlatformSettings(TEXT("TestPlatform"));
	FTargetPlatformMerged Platform(&PlatformSettings, nullptr);

	const FStaticMeshLODSettingsRegistration Registration(Platform, MakeLODSettings(TEXT("TestGroup"), 3));
	CHECK(Platform.GetStaticMeshLODSettings().GetLODGroup(TEXT("TestGroup")).GetDefaultNumLODs() == 3);
	CHECK(&Platform.GetStaticMeshLODSettings() == &PlatformSettings.GetStaticMeshLODSettings());
}

// Catches: settings kept in one place for all platforms, or by ini name. The first two platforms share an ini name, as Windows
// and WindowsClient do.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::Platforms keep separate settings", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings Game(TEXT("TestPlatformA"));
	FTestPlatformSettings Client(TEXT("TestPlatformA"));
	FTestPlatformSettings Other(TEXT("TestPlatformB"));

	const FStaticMeshLODSettingsRegistration GameRegistration(Game, MakeLODSettings(TEXT("TestGroup"), 2));
	const FStaticMeshLODSettingsRegistration ClientRegistration(Client, MakeLODSettings(TEXT("TestGroup"), 3));
	const FStaticMeshLODSettingsRegistration OtherRegistration(Other, MakeLODSettings(TEXT("TestGroup"), 4));
	CHECK(Game.GetStaticMeshLODSettings().GetLODGroup(TEXT("TestGroup")).GetDefaultNumLODs() == 2);
	CHECK(Client.GetStaticMeshLODSettings().GetLODGroup(TEXT("TestGroup")).GetDefaultNumLODs() == 3);
	CHECK(Other.GetStaticMeshLODSettings().GetLODGroup(TEXT("TestGroup")).GetDefaultNumLODs() == 4);
}

// Catches: a program that never registered settings, or no longer has them, and reads a null or destroyed object instead of
// stopping with an error. A merged platform's error has its full name, to tell a client platform from the game platform.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::A platform without settings fails by name", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings PlatformSettings(TEXT("TestPlatform"));
	TTypeCompatibleBytes<PlatformInfo::FTargetPlatformInfo> UnreadPlatformInfo;
	FTestPlatformControls Controls(TEXT("TestPlatformClient"), UnreadPlatformInfo.GetTypedPtr(), &PlatformSettings);
	FTargetPlatformMerged Platform(&PlatformSettings, &Controls);

	REQUIRE_CHECK_MSG("The TestPlatform target platform has no static mesh LOD settings", PlatformSettings.GetStaticMeshLODSettings());
	REQUIRE_CHECK_MSG("The TestPlatformClient target platform has no static mesh LOD settings", Platform.GetStaticMeshLODSettings());
	{
		const FStaticMeshLODSettingsRegistration Registration(PlatformSettings, MakeLODSettings(TEXT("TestGroup"), 3));
		REQUIRE(Platform.GetRegisteredStaticMeshLODSettings() != nullptr);
	}
	REQUIRE_CHECK_MSG("The TestPlatform target platform has no static mesh LOD settings", PlatformSettings.GetStaticMeshLODSettings());
	REQUIRE_CHECK_MSG("The TestPlatformClient target platform has no static mesh LOD settings", Platform.GetStaticMeshLODSettings());
}

// Catches: a second registration that silently replaces the first, and then leaves the platform without settings when it ends.
// That is what registering each target platform does when a game and a client platform share one settings object.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::Registering twice fails", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings PlatformSettings(TEXT("TestPlatform"));
	FTargetPlatformMerged Game(&PlatformSettings, nullptr);
	FTargetPlatformMerged Client(&PlatformSettings, nullptr);

	const FStaticMeshLODSettingsRegistration Registration(Game, MakeLODSettings(TEXT("TestGroup"), 3));
	CHECK(&Client.GetStaticMeshLODSettings() == &Game.GetStaticMeshLODSettings());

	const FStaticMeshLODSettings Second = MakeLODSettings(TEXT("TestGroup"), 4);
	REQUIRE_CHECK_MSG("The TestPlatform target platform already has static mesh LOD settings", Client.RegisterStaticMeshLODSettings(&Second));
}

// Catches: a manager's platform that gets no settings, platforms with different ini names that share them, and platforms with the
// same ini name that each read the config again.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::Every platform of the manager is registered", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings Game(TEXT("TestPlatformA"));
	FTestPlatformSettings Client(TEXT("TestPlatformA"));
	FTestPlatformSettings Other(TEXT("TestPlatformB"));
	FTestPlatformManager Manager;
	Manager.PlatformSettings = { &Game, &Client, &Other };

	const FStaticMeshLODSettingsRegistration Registration(Manager);
	CHECK(&Game.GetStaticMeshLODSettings() == &Client.GetStaticMeshLODSettings());
	CHECK(&Game.GetStaticMeshLODSettings() != &Other.GetStaticMeshLODSettings());
	CHECK(Other.GetStaticMeshLODSettings().GetLODGroup(NAME_None).GetDefaultNumLODs() == 1);
}

// Catches: a registration of each target platform when some share one settings object, as a console's game and client platforms
// do, which registers that object twice. Also catches a platform from a custom module, whose settings object the manager doesn't
// list, that gets no settings or keeps them after the registration ends.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::Shared and unlisted settings objects are registered once", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings Listed(TEXT("TestPlatformA"));
	FTargetPlatformMerged ListedGame(&Listed, nullptr);
	FTargetPlatformMerged ListedClient(&Listed, nullptr);
	FTestPlatformSettings Unlisted(TEXT("TestPlatformB"));
	FTargetPlatformMerged UnlistedGame(&Unlisted, nullptr);
	FTargetPlatformMerged UnlistedClient(&Unlisted, nullptr);
	FTestPlatformManager Manager;
	Manager.PlatformSettings = { &Listed };
	Manager.Platforms = { &ListedGame, &ListedClient, &UnlistedGame, &UnlistedClient };

	{
		const FStaticMeshLODSettingsRegistration Registration(Manager);
		Manager.Invalidate();
		CHECK(&ListedGame.GetStaticMeshLODSettings() == &ListedClient.GetStaticMeshLODSettings());
		CHECK(&UnlistedGame.GetStaticMeshLODSettings() == &UnlistedClient.GetStaticMeshLODSettings());
		CHECK(&ListedGame.GetStaticMeshLODSettings() != &UnlistedGame.GetStaticMeshLODSettings());
	}
	CHECK(Listed.GetRegisteredStaticMeshLODSettings() == nullptr);
	CHECK(Unlisted.GetRegisteredStaticMeshLODSettings() == nullptr);
}

// Catches: a platform that the manager finds only after the registration was created, and that then has no settings, and
// platforms that lose or change theirs when the manager is invalidated.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::A platform that appears later is registered", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings First(TEXT("TestPlatformA"));
	FTestPlatformSettings Later(TEXT("TestPlatformB"));
	FTestPlatformManager Manager;
	Manager.PlatformSettings = { &First };

	const FStaticMeshLODSettingsRegistration Registration(Manager);
	const FStaticMeshLODSettings* FirstLODSettings = &First.GetStaticMeshLODSettings();
	REQUIRE(Later.GetRegisteredStaticMeshLODSettings() == nullptr);

	Manager.PlatformSettings.Add(&Later);
	Manager.Invalidate();
	CHECK(Later.GetRegisteredStaticMeshLODSettings() != nullptr);
	CHECK(First.GetRegisteredStaticMeshLODSettings() == FirstLODSettings);
}

// Catches: settings or a delegate left behind when the registration ends, so that the next test or cook in the process starts
// with destroyed settings, can't register, or crashes when the manager is invalidated.
TEST_CASE("MeshBuild::StaticMeshLODSettingsRegistration::Nothing is left after the registration ends", "[MeshBuild][LODGroup]")
{
	using namespace UE::MeshBuild::Tests;

	FTestPlatformSettings Platform(TEXT("TestPlatform"));
	FTestPlatformManager Manager;
	Manager.PlatformSettings = { &Platform };

	for (int32 Run = 0; Run < 2; ++Run)
	{
		REQUIRE(Platform.GetRegisteredStaticMeshLODSettings() == nullptr);
		REQUIRE_FALSE(Manager.OnInvalidated.IsBound());

		const FStaticMeshLODSettingsRegistration Registration(Manager);
		REQUIRE(Platform.GetRegisteredStaticMeshLODSettings() != nullptr);
		REQUIRE(Manager.OnInvalidated.IsBound());
	}

	Manager.Invalidate();
	CHECK(Platform.GetRegisteredStaticMeshLODSettings() == nullptr);
}

#endif // WITH_LOW_LEVEL_TESTS && !WITH_ENGINE
