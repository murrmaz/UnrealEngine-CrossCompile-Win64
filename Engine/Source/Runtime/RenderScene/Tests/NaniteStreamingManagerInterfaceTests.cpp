// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Registering Nanite resources: resources the streaming manager can't stream are skipped before anything reaches it.

#if WITH_LOW_LEVEL_TESTS

#include "Misc/ScopeExit.h"
#include "NaniteStreamingManagerInterface.h"
#include "Rendering/NaniteResourceData.h"
#include "RenderingThread.h"
#include "TestHarness.h"

namespace UE::RenderScene::Tests
{

class FRecordingStreamingManager final : public Nanite::IResourceStreamingManager
{
public:
	virtual void Add(Nanite::FResources* Resources) override { ++NumAdds; }
#if WITH_EDITOR
	virtual void Add(Nanite::FResources* Resources, Nanite::FResourceEditorInfo&& EditorInfo) override { ++NumAdds; }
#endif
	virtual void Remove(Nanite::FResources* Resources) override { ++NumRemoves; }

	int32 NumAdds = 0;
	int32 NumRemoves = 0;
};

TEST_CASE("RenderScene::Nanite::StreamingManagerSkipsResourcesWithoutPages", "[RenderScene][Nanite]")
{
	// Without a rendering thread, an enqueued command would run right away on this one, and nothing else reads the pointer
	REQUIRE_FALSE(GIsThreadedRendering);

	// The page check comes before the shader platform query, so this test reaches it on every platform. This process does
	// not load the shader platform data, so a query here would assert.
	FRecordingStreamingManager Recorder;
	Nanite::IResourceStreamingManager* const Previous = Nanite::GResourceStreamingManager;
	Nanite::GResourceStreamingManager = &Recorder;
	ON_SCOPE_EXIT { Nanite::GResourceStreamingManager = Previous; };

	// Render data that was stripped has no streaming pages. The owner is only read for resources that are registered
	Nanite::FResources Resources;
	REQUIRE(Resources.PageStreamingStates.Num() == 0);

	Nanite::InitResources(Resources, nullptr);
	CHECK_FALSE(Nanite::ReleaseResources(Resources));

	CHECK(Recorder.NumAdds == 0);
	CHECK(Recorder.NumRemoves == 0);
}

TEST_CASE("RenderScene::Nanite::NoStreamingManagerSkipsResources", "[RenderScene][Nanite]")
{
	REQUIRE_FALSE(GIsThreadedRendering);

	// A program without Engine has no streaming manager, and a mesh it loads can have streaming pages. The check comes before the
	// shader platform query and the root page check, so neither runs here.
	Nanite::IResourceStreamingManager* const Previous = Nanite::GResourceStreamingManager;
	Nanite::GResourceStreamingManager = nullptr;
	ON_SCOPE_EXIT { Nanite::GResourceStreamingManager = Previous; };

	Nanite::FResources Resources;
	Resources.PageStreamingStates.AddDefaulted();

	Nanite::InitResources(Resources, nullptr);
	CHECK_FALSE(Nanite::ReleaseResources(Resources));
	CHECK(Resources.PersistentHash == Nanite::FResources().PersistentHash);
}

} // namespace UE::RenderScene::Tests

#endif // WITH_LOW_LEVEL_TESTS
