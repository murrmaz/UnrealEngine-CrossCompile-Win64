// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// A specular profile without Engine: its types keep their /Script/Engine paths, a material build and the render-thread profile list
// name its parameter alike, and it holds a slot in that list until it is destroyed.

#if WITH_LOW_LEVEL_TESTS

#include "Engine/SpecularProfile.h"
#include "Materials/MaterialProfileType.h"
#include "RenderingThread.h"
#include "TestHarness.h"
#include "UObject/GarbageCollection.h"
#include "UObject/GCObject.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

namespace UE::RenderAssets::Tests
{

TEST_CASE("RenderAssets::SpecularProfile::Asset", "[RenderAssets][SpecularProfile]")
{
	SECTION("The types keep their /Script/Engine paths, so saved assets and string references still resolve")
	{
		CHECK(USpecularProfile::StaticClass()->GetPathName() == TEXT("/Script/Engine.SpecularProfile"));
		CHECK(FSpecularProfileStruct::StaticStruct()->GetPathName() == TEXT("/Script/Engine.SpecularProfileStruct"));
		CHECK(StaticEnum<ESpecularProfileFormat>()->GetPathName() == TEXT("/Script/Engine.ESpecularProfileFormat"));
	}

	SECTION("A duplicated profile gets its own Guid, so the two have different material parameters")
	{
		TStrongObjectPtr<USpecularProfile> Profile(NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient));
		Profile->Guid = FGuid::NewGuid();
		TStrongObjectPtr<USpecularProfile> Copy(DuplicateObject(Profile.Get(), GetTransientPackage()));
		REQUIRE(Copy);
		CHECK(Copy->Guid.IsValid());
		CHECK(Copy->Guid != Profile->Guid);
		CHECK(SpecularProfile::CreateSpecularProfileParameterName(Copy.Get()) != SpecularProfile::CreateSpecularProfileParameterName(Profile.Get()));
	}

	SECTION("There is no parameter name without a profile")
	{
		CHECK(SpecularProfile::CreateSpecularProfileParameterName(nullptr).IsNone());
	}
}

TEST_CASE("RenderAssets::SpecularProfile::Slots", "[RenderAssets][SpecularProfile]")
{
	// Create the global referencer before garbage collection locks the object tables.
	FGCObject::StaticInit();

	const UE::Materials::FMaterialProfileType* Type = SpecularProfile::GetMaterialProfileType();
	REQUIRE(Type);

	USpecularProfile* Profile = NewObject<USpecularProfile>(GetTransientPackage(), NAME_None, RF_Transient);
	Profile->Guid = FGuid::NewGuid();
	Profile->Settings.Format = ESpecularProfileFormat::HalfVector;
	const USpecularProfile* const ProfileAddress = Profile;
	const FGuid Guid = Profile->Guid;
	const FSpecularProfileStruct Settings = Profile->Settings;

	int32 AddedSlot = INDEX_NONE;
	int32 UpdatedSlot = INDEX_NONE;
	float HalfVectorId = 0.0f;
	float ViewLightId = 0.0f;
	float DefaultId = -1.0f;
	FName ParameterName;
	ENQUEUE_RENDER_COMMAND(AddSpecularProfile)(
		[&, ProfileAddress](FRHICommandListImmediate&)
		{
			DefaultId = SpecularProfile::GetSpecularProfileId(nullptr);
			AddedSlot = SpecularProfile::AddOrUpdateProfile(ProfileAddress, Guid, Settings, nullptr);
			HalfVectorId = SpecularProfile::GetSpecularProfileId(ProfileAddress);
			ParameterName = SpecularProfile::GetSpecularProfileParameterName(ProfileAddress);

			FSpecularProfileStruct ViewLightSettings = Settings;
			ViewLightSettings.Format = ESpecularProfileFormat::ViewLightVector;
			UpdatedSlot = SpecularProfile::AddOrUpdateProfile(ProfileAddress, Guid, ViewLightSettings, nullptr);
			ViewLightId = SpecularProfile::GetSpecularProfileId(ProfileAddress);
		});
	FlushRenderingCommands();

	// Slot 0 is the constant profile that materials without a profile use.
	CHECK(DefaultId == 0.0f);
	CHECK(AddedSlot > 0);
	CHECK(UpdatedSlot == AddedSlot);

	// The material build creates the parameter by one name and the render proxy looks it up by the other.
	CHECK(ParameterName == SpecularProfile::CreateSpecularProfileParameterName(Profile));

	// Shaders read the LUT format from the sign of the id.
	CHECK(HalfVectorId == -AddedSlot / 255.0f);
	CHECK(ViewLightId == AddedSlot / 255.0f);

	Profile->MarkAsGarbage();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, /*bPerformFullPurge*/ true);
	int32 FoundSlot = AddedSlot;
	ENQUEUE_RENDER_COMMAND(FindSpecularProfile)(
		[&, ProfileAddress](FRHICommandListImmediate&)
		{
			FoundSlot = Type->FindSlot(ProfileAddress);
		});
	FlushRenderingCommands();
	CHECK(FoundSlot == INDEX_NONE);
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
