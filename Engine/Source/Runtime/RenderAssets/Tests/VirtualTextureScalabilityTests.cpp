// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The virtual texture settings the renderer reads each frame.

#if WITH_LOW_LEVEL_TESTS

#include "HAL/IConsoleManager.h"
#include "TestHarness.h"
#include "VT/VirtualTextureScalability.h"

namespace UE::RenderAssets::Tests::VirtualTextureScalability
{

// Sets a console variable for the test and gives it back its value.
struct FScopedConsoleVariable
{
	static inline const FName Tag{ TEXT("VirtualTextureScalabilityTests") };
	IConsoleVariable* Variable;

	explicit FScopedConsoleVariable(const TCHAR* Name)
		: Variable(IConsoleManager::Get().FindConsoleVariable(Name))
	{
		INFO(Name);
		REQUIRE(Variable);
		// Set does nothing if the value was set at a higher priority.
		REQUIRE((Variable->GetFlags() & ECVF_SetByMask) < ECVF_SetByCode);
	}

	~FScopedConsoleVariable()
	{
		Variable->Unset(ECVF_SetByCode, Tag);
	}

	void Set(const TCHAR* Value)
	{
		Variable->Set(Value, ECVF_SetByCode, Tag);
	}
};

} // namespace UE::RenderAssets::Tests::VirtualTextureScalability

TEST_CASE("RenderAssets::VirtualTextureScalability::SizeBias", "[RenderAssets][VirtualTexture]")
{
	using UE::RenderAssets::Tests::VirtualTextureScalability::FScopedConsoleVariable;

	FScopedConsoleVariable Group0(TEXT("r.VT.RVT.TileCountBias.Group0"));
	FScopedConsoleVariable Group1(TEXT("r.VT.RVT.TileCountBias.Group1"));
	FScopedConsoleVariable Group2(TEXT("r.VT.RVT.TileCountBias.Group2"));
	Group0.Set(TEXT("-1"));
	Group1.Set(TEXT("2"));
	Group2.Set(TEXT("-3"));

	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(0) == -1);
	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(1) == 2);
	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(2) == -3);
	// Components save their group, so it can be one that doesn't exist.
	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(3) == 0);

	// The variable without a group is another name for the one of the first group.
	FScopedConsoleVariable Old(TEXT("r.VT.RVT.TileCountBias"));
	Old.Set(TEXT("4"));
	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(0) == 4);
	CHECK(VirtualTextureScalability::GetRuntimeVirtualTextureSizeBias(1) == 2);
}

TEST_CASE("RenderAssets::VirtualTextureScalability::Limits", "[RenderAssets][VirtualTexture]")
{
	using UE::RenderAssets::Tests::VirtualTextureScalability::FScopedConsoleVariable;

	SECTION("Time limits are set in milliseconds and read in seconds")
	{
		FScopedConsoleVariable Window(TEXT("r.VT.UpdateWindowMs"));
		Window.Set(TEXT("4"));
		CHECK(FMath::IsNearlyEqual(VirtualTextureScalability::GetUpdateWindowTime(), 0.004f));
		// A negative window would make every update stop at once.
		Window.Set(TEXT("-4"));
		CHECK(VirtualTextureScalability::GetUpdateWindowTime() == 0.0f);

		FScopedConsoleVariable Gather(TEXT("r.VT.MaxGatherTimePerFrame"));
		Gather.Set(TEXT("3"));
		CHECK(FMath::IsNearlyEqual(VirtualTextureScalability::GetMaxGatherTimePerFrame(), 0.003f));
		FScopedConsoleVariable Submit(TEXT("r.VT.MaxSubmitTimePerFrame"));
		Submit.Set(TEXT("5"));
		CHECK(FMath::IsNearlyEqual(VirtualTextureScalability::GetMaxSubmitTimePerFrame(), 0.005f));
	}

	SECTION("The update window replaces the page counts, which only limit streaming and producing without one")
	{
		FScopedConsoleVariable Window(TEXT("r.VT.UpdateWindowMs"));
		FScopedConsoleVariable Streaming(TEXT("r.VT.MaxUploadsPerFrame.Streaming"));
		FScopedConsoleVariable Produced(TEXT("r.VT.MaxTilesProducedPerFrame"));
		Streaming.Set(TEXT("9"));
		Produced.Set(TEXT("11"));

		Window.Set(TEXT("2"));
		CHECK(VirtualTextureScalability::GetMaxUploadsPerFrameForStreamingVT() == MAX_int32);
		CHECK(VirtualTextureScalability::GetMaxPagesProducedPerFrame() == MAX_int32);

		Window.Set(TEXT("0"));
		CHECK(VirtualTextureScalability::GetMaxUploadsPerFrameForStreamingVT() == 9);
		CHECK(VirtualTextureScalability::GetMaxPagesProducedPerFrame() == 11);
		Streaming.Set(TEXT("-1"));
		CHECK(VirtualTextureScalability::GetMaxUploadsPerFrameForStreamingVT() == MAX_int32);
	}

	SECTION("A negative page age is zero, not the largest unsigned number, which would never free a page")
	{
		FScopedConsoleVariable Free(TEXT("r.VT.PageFreeThreshold"));
		Free.Set(TEXT("-1"));
		CHECK(VirtualTextureScalability::GetPageFreeThreshold() == 0u);
		FScopedConsoleVariable Mapped(TEXT("r.VT.RVT.DirtyPagesKeptMappedFrames"));
		Mapped.Set(TEXT("-1"));
		CHECK(VirtualTextureScalability::GetKeepDirtyPageMappedFrameThreshold() == 0u);
	}

	SECTION("The filtering and feedback settings of a project are found by name without Engine")
	{
		FScopedConsoleVariable Filtering(TEXT("r.VT.AnisotropicFiltering"));
		Filtering.Set(TEXT("1"));
		CHECK(VirtualTextureScalability::IsAnisotropicFilteringEnabled());
		Filtering.Set(TEXT("0"));
		CHECK_FALSE(VirtualTextureScalability::IsAnisotropicFilteringEnabled());
		FScopedConsoleVariable Anisotropy(TEXT("r.VT.MaxAnisotropy"));
		Anisotropy.Set(TEXT("3"));
		CHECK(VirtualTextureScalability::GetMaxAnisotropy() == 3);
		FScopedConsoleVariable Feedback(TEXT("r.vt.FeedbackFactor"));
		Feedback.Set(TEXT("32"));
		CHECK(VirtualTextureScalability::GetVirtualTextureFeedbackFactor() == 32u);
	}

	SECTION("A game uses the game's page budgets, not the editor's")
	{
		FScopedConsoleVariable Uploads(TEXT("r.VT.MaxUploadsPerFrame"));
		Uploads.Set(TEXT("7"));
		CHECK(VirtualTextureScalability::GetMaxUploadsPerFrame() == 7);
		FScopedConsoleVariable Updates(TEXT("r.VT.MaxContinuousUpdatesPerFrame"));
		Updates.Set(TEXT("13"));
		CHECK(VirtualTextureScalability::GetMaxContinuousUpdatesPerFrame() == 13);
		FScopedConsoleVariable Released(TEXT("r.VT.MaxReleasedPerFrame"));
		Released.Set(TEXT("15"));
		CHECK(VirtualTextureScalability::GetMaxAllocatedVTReleasedPerFrame() == 15);
	}
}

#endif // WITH_LOW_LEVEL_TESTS
