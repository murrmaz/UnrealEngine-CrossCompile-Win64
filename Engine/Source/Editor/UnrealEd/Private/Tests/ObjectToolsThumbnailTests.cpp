// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/TextureRenderTarget2D.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/ObjectThumbnail.h"
#include "ObjectTools.h"
#include "RenderingThread.h"
#include "TextureResource.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace ObjectToolsThumbnailTests
{

// A thumbnail that cannot be read back must be empty, not sized with uninitialized pixels.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRenderThumbnailTargetTooSmallTest, "System.Editor.ObjectTools.RenderThumbnail.TargetTooSmall", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRenderThumbnailTargetTooSmallTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Thumbnail readback requires a real RHI; skipped with rendering disabled."));
		return true;
	}

	// The renderer throttles this warning, so it may not appear.
	AddExpectedMessagePlain(TEXT("Skipping pixel read"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);

	UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient);
	RenderTarget->InitCustomFormat(8, 8, PF_B8G8R8A8, false);
	FTextureRenderTargetResource* Resource = RenderTarget->GameThread_GetRenderTargetResource();

	FObjectThumbnail FittingThumbnail;
	ThumbnailTools::RenderThumbnail(GetTransientPackage(), 8, 8, ThumbnailTools::EThumbnailTextureFlushMode::NeverFlush, Resource, &FittingThumbnail);
	TestEqual(TEXT("A thumbnail that fits its render target has pixels"), FittingThumbnail.AccessImageData().Num(), static_cast<int32>(8 * 8 * sizeof(FColor)));

	FObjectThumbnail OversizedThumbnail;
	ThumbnailTools::RenderThumbnail(GetTransientPackage(), 16, 16, ThumbnailTools::EThumbnailTextureFlushMode::NeverFlush, Resource, &OversizedThumbnail);
	TestTrue(TEXT("A thumbnail larger than its render target is empty"), OversizedThumbnail.IsEmpty());
	TestEqual(TEXT("An empty thumbnail has no pixels"), OversizedThumbnail.AccessImageData().Num(), 0);

	RenderTarget->ReleaseResource();
	FlushRenderingCommands();
	RenderTarget->MarkAsGarbage();
	return true;
}

}

#endif
