// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Curves/CurveLinearColor.h"
#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "GlobalRenderResources.h"
#include "GlobalShader.h"
#include "Materials/MaterialProfileType.h"
#include "RenderGraphBuilder.h"
#include "RenderingThread.h"
#include "RenderResource.h"
#include "RenderUtils.h"
#include "RHI.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace UE::MaterialProfileEditTests
{

template<typename ObjectType>
static TStrongObjectPtr<ObjectType> NewTransient()
{
	return TStrongObjectPtr<ObjectType>(NewObject<ObjectType>(GetTransientPackage(), NAME_None, RF_Transient));
}

/** Draws the specular profile atlas if it is out of date, as the renderer does each frame. Returns whether there is one now. */
static bool UpdateSpecularAtlas()
{
	bool bHasAtlas = false;
	ENQUEUE_RENDER_COMMAND(UpdateSpecularProfileAtlas)(
		[&bHasAtlas](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList);
			SpecularProfile::UpdateSpecularProfileTextureAtlas(GraphBuilder, GMaxRHIShaderPlatform);
			GraphBuilder.Execute();
			bHasAtlas = SpecularProfile::GetSpecularProfileTextureAtlas() != nullptr;
		});
	FlushRenderingCommands();
	return bHasAtlas;
}

static bool HasSpecularAtlas()
{
	bool bHasAtlas = false;
	ENQUEUE_RENDER_COMMAND(ReadSpecularProfileAtlas)(
		[&bHasAtlas](FRHICommandListImmediate&)
		{
			bHasAtlas = SpecularProfile::GetSpecularProfileTextureAtlas() != nullptr;
		});
	FlushRenderingCommands();
	return bHasAtlas;
}

/** Draws the subsurface profile atlas if it is out of date, as the renderer does each frame. Returns whether there is one now. */
static bool UpdateSubsurfaceAtlas()
{
	bool bHasAtlas = false;
	ENQUEUE_RENDER_COMMAND(UpdateSubsurfaceProfileAtlas)(
		[&bHasAtlas](FRHICommandListImmediate& RHICmdList)
		{
			FRDGBuilder GraphBuilder(RHICmdList);
			SubsurfaceProfile::UpdateSubsurfaceProfileTexture(GraphBuilder, GMaxRHIShaderPlatform);
			GraphBuilder.Execute();
			bHasAtlas = SubsurfaceProfile::GetSubsurfaceProfileTexture() != nullptr;
		});
	FlushRenderingCommands();
	return bHasAtlas;
}

static bool HasSubsurfaceAtlas()
{
	bool bHasAtlas = false;
	ENQUEUE_RENDER_COMMAND(ReadSubsurfaceProfileAtlas)(
		[&bHasAtlas](FRHICommandListImmediate&)
		{
			bHasAtlas = SubsurfaceProfile::GetSubsurfaceProfileTexture() != nullptr;
		});
	FlushRenderingCommands();
	return bHasAtlas;
}

/** Whether the scene passes bind the black fallback instead of the specular atlas. */
static bool BindsSpecularFallback()
{
	bool bFallback = false;
	ENQUEUE_RENDER_COMMAND(ReadSpecularProfileFallback)(
		[&bFallback](FRHICommandListImmediate&)
		{
			bFallback = SpecularProfile::GetSpecularProfileTextureAtlasWithFallback() == GBlackTexture->TextureRHI.GetReference();
		});
	FlushRenderingCommands();
	return bFallback;
}

/** Whether the scene passes bind the black fallback instead of the subsurface atlas. */
static bool BindsSubsurfaceFallback()
{
	bool bFallback = false;
	ENQUEUE_RENDER_COMMAND(ReadSubsurfaceProfileFallback)(
		[&bFallback](FRHICommandListImmediate&)
		{
			bFallback = SubsurfaceProfile::GetSubsurfaceProfileTextureWithFallback() == GBlackTexture->TextureRHI.GetReference();
		});
	FlushRenderingCommands();
	return bFallback;
}

/** Whether the scene passes bind the black fallback instead of the pre-integrated subsurface texture. */
static bool BindsPreIntegratedFallback()
{
	bool bFallback = false;
	ENQUEUE_RENDER_COMMAND(ReadPreIntegratedProfileFallback)(
		[&bFallback](FRHICommandListImmediate&)
		{
			bFallback = SubsurfaceProfile::GetSSProfilesPreIntegratedTextureWithFallback() == GBlackArrayTexture->TextureRHI.GetReference();
		});
	FlushRenderingCommands();
	return bFallback;
}

} // namespace UE::MaterialProfileEditTests

// An edit of a subsurface profile reaches the render-thread entry of a profile in use, and adds none for a profile no material uses.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSubsurfaceProfileEditTest, "System.Engine.Rendering.MaterialProfiles.SubsurfaceEditReachesTheProfileList",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSubsurfaceProfileEditTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialProfileEditTests;

	const TStrongObjectPtr<USubsurfaceProfile> Profile = NewTransient<USubsurfaceProfile>();
	const TStrongObjectPtr<USubsurfaceProfile> Unused = NewTransient<USubsurfaceProfile>();

	int32 Slot = INDEX_NONE;
	ENQUEUE_RENDER_COMMAND(AddSubsurfaceProfile)(
		[Profile = Profile.Get(), Settings = Profile->Settings, &Slot](FRHICommandListImmediate&)
		{
			Slot = GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Settings, Profile);
		});
	FlushRenderingCommands();
	if (!TestTrue(TEXT("The profile has a slot other than the default one"), Slot > 0))
	{
		return false;
	}

	Profile->Settings.MeanFreePathDistance = 42.0f;
	FPropertyChangedEvent ChangedEvent(nullptr);
	Profile->PostEditChangeProperty(ChangedEvent);
	Unused->PostEditChangeProperty(ChangedEvent);

	FString Entry;
	int32 UnusedSlot = 0;
	ENQUEUE_RENDER_COMMAND(ReadSubsurfaceProfile)(
		[Slot, Unused = Unused.Get(), &Entry, &UnusedSlot](FRHICommandListImmediate&)
		{
			GSubsurfaceProfileTextureObject.GetEntryString(Slot, Entry);
			UnusedSlot = GSubsurfaceProfileTextureObject.FindAllocationId(Unused);
		});
	FlushRenderingCommands();
	TestTrue(TEXT("The edited value is in the profile's entry"), Entry.Contains(TEXT("MeanFreePathDistance=42.0")));
	TestEqual(TEXT("A profile no material uses has no slot"), UnusedSlot, int32(INDEX_NONE));
	return true;
}

// The subsurface atlas is drawn again after an edit of a profile in use, and stays after an edit of a profile no material uses.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSubsurfaceProfileAtlasTest, "System.Engine.Rendering.MaterialProfiles.SubsurfaceEditInvalidatesTheAtlas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FSubsurfaceProfileAtlasTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialProfileEditTests;

	const TStrongObjectPtr<USubsurfaceProfile> Profile = NewTransient<USubsurfaceProfile>();
	const TStrongObjectPtr<USubsurfaceProfile> Unused = NewTransient<USubsurfaceProfile>();
	TestTrue(TEXT("There is an atlas before the profile is added"), UpdateSubsurfaceAtlas());
	ENQUEUE_RENDER_COMMAND(AddSubsurfaceProfile)(
		[Profile = Profile.Get(), Settings = Profile->Settings](FRHICommandListImmediate&)
		{
			GSubsurfaceProfileTextureObject.AddOrUpdateProfile(Settings, Profile);
		});
	TestFalse(TEXT("A new profile drops the atlas"), HasSubsurfaceAtlas());
	if (!TestTrue(TEXT("The atlas is drawn"), UpdateSubsurfaceAtlas()))
	{
		return false;
	}

	FPropertyChangedEvent ChangedEvent(nullptr);
	Unused->PostEditChangeProperty(ChangedEvent);
	TestTrue(TEXT("An edit of a profile no material uses keeps the atlas"), HasSubsurfaceAtlas());

	Profile->Settings.MeanFreePathDistance = 42.0f;
	Profile->PostEditChangeProperty(ChangedEvent);
	TestFalse(TEXT("An edit of the profile drops the atlas"), HasSubsurfaceAtlas());
	TestTrue(TEXT("A black texture stands in for the dropped atlas"), BindsSubsurfaceFallback());
	TestTrue(TEXT("A black texture stands in for the dropped pre-integrated texture"), BindsPreIntegratedFallback());
	TestTrue(TEXT("The atlas is drawn after the edit"), UpdateSubsurfaceAtlas());
	TestFalse(TEXT("The drawn atlas is bound"), BindsSubsurfaceFallback());
	return true;
}

// The specular atlas is drawn again after an edit of a profile in use or of a curve asset it takes its colors from.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSpecularProfileEditTest, "System.Engine.Rendering.MaterialProfiles.SpecularEditInvalidatesTheAtlas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
bool FSpecularProfileEditTest::RunTest(const FString& Parameters)
{
	using namespace UE::MaterialProfileEditTests;

	if (!Substrate::IsSpecularProfileEnabled(GMaxRHIShaderPlatform))
	{
		AddInfo(TEXT("Specular profiles are off in this project, so there is no atlas to check."));
		return true;
	}

	const TStrongObjectPtr<USpecularProfile> Profile = NewTransient<USpecularProfile>();
	const TStrongObjectPtr<UCurveLinearColor> Curve = NewTransient<UCurveLinearColor>();
	Profile->Guid = FGuid::NewGuid();
	ENQUEUE_RENDER_COMMAND(AddSpecularProfile)(
		[Profile = Profile.Get(), Guid = Profile->Guid, Settings = Profile->Settings](FRHICommandListImmediate&)
		{
			SpecularProfile::AddOrUpdateProfile(Profile, Guid, Settings, nullptr);
		});
	if (!TestTrue(TEXT("The atlas is drawn"), UpdateSpecularAtlas()))
	{
		return false;
	}
	TestTrue(TEXT("The atlas stays while nothing changes"), HasSpecularAtlas());

	Profile->Settings.ViewColor.ExternalCurve = Curve.Get();
	FPropertyChangedEvent CurveChosenEvent(FRuntimeCurveLinearColor::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FRuntimeCurveLinearColor, ExternalCurve)));
	Profile->PostEditChangeProperty(CurveChosenEvent);
	TestFalse(TEXT("An edit of the profile drops the atlas"), HasSpecularAtlas());
	TestTrue(TEXT("A black texture stands in for the dropped atlas"), BindsSpecularFallback());

	TestTrue(TEXT("The atlas is drawn after the edit"), UpdateSpecularAtlas());
	TestFalse(TEXT("The drawn atlas is bound"), BindsSpecularFallback());
	Curve->OnUpdateCurve.Broadcast(Curve.Get(), EPropertyChangeType::ValueSet);
	TestFalse(TEXT("An edit of the curve asset drops the atlas"), HasSpecularAtlas());

	Profile->Settings.ViewColor.ExternalCurve = nullptr;
	Profile->PostEditChangeProperty(CurveChosenEvent);
	TestTrue(TEXT("The atlas is drawn after the curve is removed"), UpdateSpecularAtlas());
	Curve->OnUpdateCurve.Broadcast(Curve.Get(), EPropertyChangeType::ValueSet);
	TestTrue(TEXT("The removed curve no longer reaches the profile"), HasSpecularAtlas());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
