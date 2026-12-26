// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A subsurface profile without Engine: its types keep their /Script/Engine paths, profiles saved by older versions are upgraded on
// load, and the render-thread profile list gives each profile a slot until it is destroyed.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/SubsurfaceProfile.h"
#include "MaterialShared.h"
#include "Materials/MaterialProfileType.h"
#include "RenderingThread.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "TestHarness.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/GarbageCollection.h"
#include "UObject/GCObject.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests
{

namespace
{
	// The version id that saved profiles carry. It must never change, or every saved profile is upgraded again on load.
	const FGuid GSubsurfaceProfileVersion(0xDCC215F2, 0x6CB44CD0, 0x9693A2A0, 0xBE6A6D23);
	constexpr int32 GLatestSubsurfaceProfileVersion = 2;

	TStrongObjectPtr<USubsurfaceProfile> NewProfile()
	{
		return TStrongObjectPtr<USubsurfaceProfile>(NewObject<USubsurfaceProfile>(GetTransientPackage(), NAME_None, RF_Transient));
	}

	/** Saves Source and loads it into a new profile as data of the given versions. */
	TStrongObjectPtr<USubsurfaceProfile> LoadAsVersion(USubsurfaceProfile& Source, int32 ProfileVersion, int32 FortniteMainVersion)
	{
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes, /*bIsPersistent*/ true);
		FObjectAndNameAsStringProxyArchive WriterProxy(Writer, /*bInLoadIfFindFails*/ false);
		Source.Serialize(WriterProxy);

		TStrongObjectPtr<USubsurfaceProfile> Loaded = NewProfile();
		FMemoryReader Reader(Bytes, /*bIsPersistent*/ true);
		FObjectAndNameAsStringProxyArchive ReaderProxy(Reader, /*bInLoadIfFindFails*/ false);
		ReaderProxy.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, FortniteMainVersion, TEXT("FortniteMainBranchObjectVersion"));
		ReaderProxy.SetCustomVersion(GSubsurfaceProfileVersion, ProfileVersion, TEXT("SubsurfaceProfileVer"));
		Loaded->Serialize(ReaderProxy);
		return Loaded;
	}
}

TEST_CASE("RenderAssets::SubsurfaceProfile::Asset", "[RenderAssets][SubsurfaceProfile]")
{
	SECTION("The types keep their /Script/Engine paths, so saved assets and string references still resolve")
	{
		CHECK(USubsurfaceProfile::StaticClass()->GetPathName() == TEXT("/Script/Engine.SubsurfaceProfile"));
		CHECK(FSubsurfaceProfileStruct::StaticStruct()->GetPathName() == TEXT("/Script/Engine.SubsurfaceProfileStruct"));
		CHECK(StaticEnum<ESubsurfaceImplementationTechniqueHint>()->GetPathName() == TEXT("/Script/Engine.ESubsurfaceImplementationTechniqueHint"));
	}

	SECTION("A duplicated profile gets its own Guid, so the two have different material parameters")
	{
		TStrongObjectPtr<USubsurfaceProfile> Profile = NewProfile();
		Profile->Guid = FGuid::NewGuid();
		TStrongObjectPtr<USubsurfaceProfile> Copy(DuplicateObject(Profile.Get(), GetTransientPackage()));
		REQUIRE(Copy);
		CHECK(Copy->Guid.IsValid());
		CHECK(Copy->Guid != Profile->Guid);
		CHECK(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Copy.Get()) != SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Profile.Get()));
	}

	SECTION("The parameter name is the common name plus the Guid, and none without a profile")
	{
		TStrongObjectPtr<USubsurfaceProfile> Profile = NewProfile();
		Profile->Guid = FGuid::NewGuid();
		const FName Expected(UE::Materials::GetSubsurfaceProfileParameterName().ToString() + Profile->Guid.ToString());
		CHECK(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Profile.Get()) == Expected);
		CHECK(SubsurfaceProfile::CreateSubsurfaceProfileParameterName(nullptr).IsNone());
	}
}

TEST_CASE("RenderAssets::SubsurfaceProfile::LegacyLoad", "[RenderAssets][SubsurfaceProfile]")
{
	TStrongObjectPtr<USubsurfaceProfile> Source = NewProfile();
	Source->Guid = FGuid::NewGuid();
	Source->Settings.ExtinctionScale = 2.0f;
	Source->Settings.DistanceScale = 3.0f;
	Source->Settings.SurfaceAlbedo = FLinearColor(0.5f, 0.25f, 0.125f);
	Source->Settings.TransmissionTintColor = FLinearColor(1.0f, 0.5f, 1.0f);

	SECTION("A current profile loads unchanged")
	{
		const TStrongObjectPtr<USubsurfaceProfile> Loaded = LoadAsVersion(*Source, GLatestSubsurfaceProfileVersion, FFortniteMainBranchObjectVersion::LatestVersion);
		CHECK(Loaded->Guid == Source->Guid);
		CHECK(Loaded->Settings.ExtinctionScale == 2.0f);
		CHECK(Loaded->Settings.DistanceScale == 3.0f);
		CHECK(Loaded->Settings.TransmissionTintColor.Equals(FLinearColor(1.0f, 0.5f, 1.0f)));
	}

	SECTION("A profile from before both fixes gets the shader factors and the surface albedo moved into its settings")
	{
		const TStrongObjectPtr<USubsurfaceProfile> Loaded = LoadAsVersion(*Source, 0, FFortniteMainBranchObjectVersion::LatestVersion);
		CHECK(FMath::IsNearlyEqual(Loaded->Settings.ExtinctionScale, 6.2f));
		CHECK(FMath::IsNearlyEqual(Loaded->Settings.DistanceScale, 30.0f));
		CHECK(Loaded->Settings.TransmissionTintColor.Equals(FLinearColor(0.5f, 0.125f, 0.125f)));
	}

	SECTION("A profile from between the fixes gets only the surface albedo")
	{
		const TStrongObjectPtr<USubsurfaceProfile> Loaded = LoadAsVersion(*Source, 1, FFortniteMainBranchObjectVersion::LatestVersion);
		CHECK(Loaded->Settings.ExtinctionScale == 2.0f);
		CHECK(Loaded->Settings.DistanceScale == 3.0f);
		CHECK(Loaded->Settings.TransmissionTintColor.Equals(FLinearColor(0.5f, 0.125f, 0.125f)));
	}

	SECTION("A profile from before profiles had a Guid gets one from its path, the same on every load")
	{
		const TStrongObjectPtr<USubsurfaceProfile> Loaded = LoadAsVersion(*Source, GLatestSubsurfaceProfileVersion, FFortniteMainBranchObjectVersion::SubsurfaceProfileGuid - 1);
		CHECK(Loaded->Guid == FGuid::NewDeterministicGuid(Loaded->GetPathName(), 123u));
	}

	SECTION("PostLoad converts a separable profile to Burley with mean free path, and leaves a converted one alone")
	{
		TStrongObjectPtr<USubsurfaceProfile> Profile = NewProfile();
		FSubsurfaceProfileStruct& Settings = Profile->Settings;
		Settings.bEnableBurley = false;
		Settings.bEnableMeanFreePath = false;
		Settings.SurfaceAlbedo = FLinearColor::Black;
		Settings.WorldUnitScale = 0.3f;

		Profile->PostLoad();
		CHECK(Settings.bEnableBurley);
		CHECK(Settings.bEnableMeanFreePath);
		CHECK(Settings.Tint == Settings.SubsurfaceColor);
		// The albedo that the default falloff color stands for.
		CHECK(Settings.SurfaceAlbedo.Equals(FLinearColor(0.91058f, 0.338275f, 0.2718f), 0.01f));
		// The upgrade folds the shaders' 10 / SUBSURFACE_KERNEL_SIZE factor into WorldUnitScale.
		CHECK(FMath::IsNearlyEqual(Settings.WorldUnitScale, 1.0f));

		const FSubsurfaceProfileStruct Converted = Settings;
		Profile->PostLoad();
		CHECK(FSubsurfaceProfileStruct::StaticStruct()->CompareScriptStruct(&Settings, &Converted, PPF_None));
	}

	SECTION("PostLoad of a Burley profile from before mean free path converts only the distances")
	{
		TStrongObjectPtr<USubsurfaceProfile> Profile = NewProfile();
		FSubsurfaceProfileStruct& Settings = Profile->Settings;
		Settings.bEnableBurley = true;
		Settings.bEnableMeanFreePath = false;
		Settings.SurfaceAlbedo = FLinearColor(0.5f, 0.25f, 0.125f);
		Settings.MeanFreePathColor = FLinearColor::White;
		Settings.MeanFreePathDistance = 10.0f;
		Settings.WorldUnitScale = 0.3f;

		Profile->PostLoad();
		CHECK(Settings.bEnableMeanFreePath);
		// The diffuse mean free path times 0.6 * perpendicular / search light scaling factor of the albedo, worked out by hand.
		// The largest channel becomes the distance.
		CHECK(FMath::IsNearlyEqual(Settings.MeanFreePathDistance, 6.3284f, 0.001f));
		CHECK(FMath::IsNearlyEqual(Settings.MeanFreePathColor.R, 0.4072f, 0.001f));
		CHECK(FMath::IsNearlyEqual(Settings.MeanFreePathColor.G, 0.7480f, 0.001f));
		CHECK(FMath::IsNearlyEqual(Settings.MeanFreePathColor.B, 1.0f, 0.001f));
		CHECK(Settings.SurfaceAlbedo == FLinearColor(0.5f, 0.25f, 0.125f));
		CHECK(Settings.Tint == FLinearColor(1.0f, 1.0f, 1.0f));
		CHECK(FMath::IsNearlyEqual(Settings.WorldUnitScale, 1.0f));
	}
}

TEST_CASE("RenderAssets::SubsurfaceProfile::Slots", "[RenderAssets][SubsurfaceProfile]")
{
	// Create the global referencer before garbage collection locks the object tables.
	FGCObject::StaticInit();

	const UE::Materials::FMaterialProfileType* Type = SubsurfaceProfile::GetMaterialProfileType();
	REQUIRE(Type);

	USubsurfaceProfile* Profile = NewObject<USubsurfaceProfile>(GetTransientPackage(), NAME_None, RF_Transient);
	const USubsurfaceProfile* const ProfileAddress = Profile;
	const FSubsurfaceProfileStruct Settings = Profile->Settings;

	int32 AddedSlot = INDEX_NONE;
	int32 UpdatedSlot = INDEX_NONE;
	int32 FoundSlot = INDEX_NONE;
	float ProfileId = -1.0f;
	float DefaultId = -1.0f;
	ENQUEUE_RENDER_COMMAND(AddSubsurfaceProfile)(
		[&, ProfileAddress](FRHICommandListImmediate&)
		{
			AddedSlot = GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Settings, ProfileAddress);
			UpdatedSlot = GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Settings, ProfileAddress);
			FoundSlot = Type->FindSlot(ProfileAddress);
			ProfileId = SubsurfaceProfile::GetSubsurfaceProfileId(ProfileAddress);
			DefaultId = SubsurfaceProfile::GetSubsurfaceProfileId(nullptr);
		});
	FlushRenderingCommands();

	// Slot 0 is the default skin that materials without a profile use.
	CHECK(AddedSlot > 0);
	CHECK(UpdatedSlot == AddedSlot);
	CHECK(FoundSlot == AddedSlot);
	CHECK(DefaultId == 0.0f);

	// Shaders turn the id back into the row of the atlas.
	CHECK(ProfileId == AddedSlot / 255.0f);

	Profile->MarkAsGarbage();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, /*bPerformFullPurge*/ true);
	ENQUEUE_RENDER_COMMAND(FindSubsurfaceProfile)(
		[&, ProfileAddress](FRHICommandListImmediate&)
		{
			FoundSlot = Type->FindSlot(ProfileAddress);
		});
	FlushRenderingCommands();
	CHECK(FoundSlot == INDEX_NONE);
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
