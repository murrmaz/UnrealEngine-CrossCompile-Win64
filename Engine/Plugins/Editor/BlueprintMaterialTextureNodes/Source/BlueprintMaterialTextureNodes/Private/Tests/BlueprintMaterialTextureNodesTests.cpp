// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "BlueprintMaterialTextureNodesBPLibrary.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "RenderingThread.h"
#include "UObject/Package.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace BlueprintMaterialTextureNodesTests
{

// The sampling nodes must return black, not index an empty array, when the sampled texel is outside the render target's resource.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSampleStaleRenderTargetTest, "System.Plugins.BlueprintMaterialTextureNodes.SampleStaleRenderTarget", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSampleStaleRenderTargetTest::RunTest(const FString& Parameters)
{
	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Render target readback requires a real RHI; skipped with rendering disabled."));
		return true;
	}

	AddExpectedMessagePlain(TEXT("Reading the render target failed"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 4);
	// The renderer throttles this warning, so it may not appear for every read.
	AddExpectedMessagePlain(TEXT("Skipping pixel read"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);

	auto TestFormat = [this](ETextureRenderTargetFormat Format, EPixelFormat PixelFormat)
	{
		UTextureRenderTarget2D* RenderTarget = NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient);
		RenderTarget->RenderTargetFormat = Format;
		RenderTarget->InitCustomFormat(8, 8, PixelFormat, false);
		FlushRenderingCommands();

		// Resize the surface without rebuilding the resource, so the far corner is outside the 8x8 texture.
		RenderTarget->SizeX = 16;
		RenderTarget->SizeY = 16;

		TestEqual(TEXT("Sample UV"), UBlueprintMaterialTextureNodesBPLibrary::RenderTarget_SampleUV_EditorOnly(RenderTarget, FVector2D(1.0, 1.0)), FLinearColor(0, 0, 0, 0));
		const TArray<FLinearColor> RectangleSamples = UBlueprintMaterialTextureNodesBPLibrary::RenderTarget_SampleRectangle_EditorOnly(RenderTarget, FLinearColor(0, 0, 16, 16));
		if (TestEqual(TEXT("Sample rectangle count"), RectangleSamples.Num(), 1))
		{
			TestEqual(TEXT("Sample rectangle"), RectangleSamples[0], FLinearColor(0, 0, 0, 0));
		}

		RenderTarget->ReleaseResource();
		FlushRenderingCommands();
		RenderTarget->MarkAsGarbage();
	};
	TestFormat(RTF_RGBA8, PF_B8G8R8A8);
	TestFormat(RTF_RGBA16f, PF_FloatRGBA);
	return true;
}

}

#endif
