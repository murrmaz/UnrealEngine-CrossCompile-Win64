// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Blueprint/ScriptExceptionCapture.h"
#include "Engine/TextureRenderTarget2D.h"
#include "FileMediaOutput.h"
#include "MediaCapture.h"
#include "MediaOutput.h"
#include "Misc/Paths.h"
#include "Profile/MediaProfile.h"
#include "Profile/MediaProfilePlaybackManager.h"
#include "Templates/Function.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::MediaProfile::OutputTests
{
	/** Runs InCall in a script frame, as a Python call does, and returns the errors it raised. */
	FString CaptureRaisedErrors(TFunction<void()>&& InCall)
	{
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext(MoveTemp(InCall));
		return Capture.GetCapturedMessage();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaProfileScriptOutputsTest, "Plugins.MediaProfile.ScriptOutputs", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMediaProfileScriptOutputsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaProfile::OutputTests;

	// A raised script error is also logged.
	AddExpectedErrorPlain(TEXT("is not a media output of media profile"), EAutomationExpectedErrorFlags::Contains, 14);
	AddExpectedErrorPlain(TEXT("No camera was given."), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("No render target was given."), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("No media texture was given."), EAutomationExpectedErrorFlags::Contains, 1);

	const TStrongObjectPtr<UMediaProfile> Profile(NewObject<UMediaProfile>(GetTransientPackage()));
	UFileMediaOutput* Output = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("Output"));
	Output->FilePath.Path = FPaths::AutomationTransientDir() / TEXT("MediaProfileScriptOutputs");
	Output->bOverridePixelFormat = true;
	Output->DesiredPixelFormat = EFileMediaOutputPixelFormat::B8G8R8A8;
	UFileMediaOutput* OtherOutput = NewObject<UFileMediaOutput>(GetTransientPackage(), TEXT("OtherOutput"));
	Profile->AddMediaOutput(Output);

	UMediaProfilePlaybackManager* Manager = Profile->GetPlaybackManager();
	if (Manager == nullptr)
	{
		AddError(TEXT("The profile has no playback manager."));
		return false;
	}

	const TStrongObjectPtr<UTextureRenderTarget2D> RenderTarget(NewObject<UTextureRenderTarget2D>(GetTransientPackage()));
	// The pixel format the output asks for: a capture that has to convert logs a warning.
	RenderTarget->InitCustomFormat(64, 64, PF_B8G8R8A8, false);
	const FMediaCaptureOptions Options;

	// An output of the profile that was never captured
	bool bIsCapturing = true;
	UMediaCapture* Capture = nullptr;
	FString RaisedErrors = CaptureRaisedErrors([Manager, Output, &bIsCapturing, &Capture]()
	{
		bIsCapturing = Manager->IsOutputCapturingForScript(Output);
		Capture = Manager->GetOutputCaptureForScript(Output);
		Manager->CloseOutputForScript(Output);
	});
	TestTrue(TEXT("Asking about an output that was never captured, and closing it, raise nothing"), RaisedErrors.IsEmpty());
	TestFalse(TEXT("An output that was never captured is not capturing"), bIsCapturing);
	TestTrue(TEXT("An output that was never captured has no media capture"), Capture == nullptr);

	// An output that is not in the profile, and no output
	for (UMediaOutput* NotInProfile : { static_cast<UMediaOutput*>(OtherOutput), static_cast<UMediaOutput*>(nullptr) })
	{
		const TFunction<void()> Calls[] =
		{
			[Manager, NotInProfile, &Options]() { Manager->OpenActiveViewportOutputForScript(NotInProfile, Options); },
			[Manager, NotInProfile, &Options]() { Manager->OpenCameraViewportOutputForScript(NotInProfile, nullptr, Options); },
			[Manager, NotInProfile, &Options, &RenderTarget]() { Manager->OpenRenderTargetOutputForScript(NotInProfile, RenderTarget.Get(), Options); },
			[Manager, NotInProfile, &Options]() { Manager->OpenMediaTextureOutputForScript(NotInProfile, nullptr, Options, FMediaCaptureTransform()); },
			[Manager, NotInProfile]() { Manager->CloseOutputForScript(NotInProfile); },
			[Manager, NotInProfile]() { Manager->IsOutputCapturingForScript(NotInProfile); },
			[Manager, NotInProfile]() { Manager->GetOutputCaptureForScript(NotInProfile); },
		};
		for (const TFunction<void()>& Call : Calls)
		{
			RaisedErrors = CaptureRaisedErrors(TFunction<void()>(Call));
			TestTrue(TEXT("A call for an output that is not in the profile raises"), RaisedErrors.Contains(TEXT("is not a media output of media profile")));
		}
	}

	// What is to be captured is missing
	RaisedErrors = CaptureRaisedErrors([Manager, Output, &Options]() { Manager->OpenCameraViewportOutputForScript(Output, nullptr, Options); });
	TestTrue(TEXT("A camera viewport capture with no camera raises"), RaisedErrors.Contains(TEXT("No camera was given.")));
	RaisedErrors = CaptureRaisedErrors([Manager, Output, &Options]() { Manager->OpenRenderTargetOutputForScript(Output, nullptr, Options); });
	TestTrue(TEXT("A render target capture with no render target raises"), RaisedErrors.Contains(TEXT("No render target was given.")));
	RaisedErrors = CaptureRaisedErrors([Manager, Output, &Options]() { Manager->OpenMediaTextureOutputForScript(Output, nullptr, Options, FMediaCaptureTransform()); });
	TestTrue(TEXT("A media texture capture with no media texture raises"), RaisedErrors.Contains(TEXT("No media texture was given.")));
	TestTrue(TEXT("A capture that was refused leaves the output with no media capture"), Manager->GetOutputCaptureForScript(Output) == nullptr);

	// A capture of a render target. Nothing is rendered while the test runs, so nothing is written.
	UMediaCapture* Started = nullptr;
	RaisedErrors = CaptureRaisedErrors([Manager, Output, &Options, &RenderTarget, &Started]() { Started = Manager->OpenRenderTargetOutputForScript(Output, RenderTarget.Get(), Options); });
	TestTrue(TEXT("Starting a render target capture raises nothing"), RaisedErrors.IsEmpty());
	TestTrue(TEXT("It returns the media capture"), Started != nullptr);
	TestTrue(TEXT("The output is capturing"), Manager->IsOutputCapturingForScript(Output));
	TestTrue(TEXT("The output has that media capture"), Started != nullptr && Manager->GetOutputCaptureForScript(Output) == Started);

	AddExpectedErrorPlain(TEXT("is already being captured"), EAutomationExpectedErrorFlags::Contains, 1);
	UMediaCapture* StartedAgain = Started;
	RaisedErrors = CaptureRaisedErrors([Manager, Output, &Options, &RenderTarget, &StartedAgain]() { StartedAgain = Manager->OpenRenderTargetOutputForScript(Output, RenderTarget.Get(), Options); });
	TestTrue(TEXT("Starting a capture of an output that is capturing raises"), RaisedErrors.Contains(TEXT("is already being captured")));
	TestTrue(TEXT("and returns no media capture"), StartedAgain == nullptr);

	// The capture stays with its output when the outputs of the profile are moved
	UFileMediaOutput* SecondOutput = NewObject<UFileMediaOutput>(Profile.Get(), TEXT("SecondOutput"));
	Profile->AddMediaOutput(SecondOutput);
	TestTrue(TEXT("The captured output moves after the other one"), Profile->MoveMediaOutput(0, 1));
	TestTrue(TEXT("The moved output is still capturing"), Manager->IsOutputCapturingForScript(Output));
	TestTrue(TEXT("and still has its media capture"), Started != nullptr && Manager->GetOutputCaptureForScript(Output) == Started);
	TestFalse(TEXT("The output now at its index is not capturing"), Manager->IsOutputCapturingForScript(SecondOutput));
	TestTrue(TEXT("and has no media capture"), Manager->GetOutputCaptureForScript(SecondOutput) == nullptr);
	RaisedErrors = CaptureRaisedErrors([Manager, SecondOutput]() { Manager->CloseOutputForScript(SecondOutput); });
	TestTrue(TEXT("Closing the output now at its index leaves the moved output capturing"), RaisedErrors.IsEmpty() && Manager->IsOutputCapturingForScript(Output));

	RaisedErrors = CaptureRaisedErrors([Manager, Output]() { Manager->CloseOutputForScript(Output); });
	TestTrue(TEXT("Closing the output raises nothing"), RaisedErrors.IsEmpty());
	TestFalse(TEXT("A closed output is not capturing"), Manager->IsOutputCapturingForScript(Output));
	TestTrue(TEXT("A closed output has no media capture"), Manager->GetOutputCaptureForScript(Output) == nullptr);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
