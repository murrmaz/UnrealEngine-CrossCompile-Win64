// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Async/TaskGraphInterfaces.h"
#include "Blueprint/ScriptExceptionCapture.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "IMediaTextureSample.h"
#include "Math/Color.h"
#include "Math/IntPoint.h"
#include "Math/NumericLimits.h"
#include "MediaTexture.h"
#include "MediaTextureFrameResult.h"
#include "Misc/App.h"
#include "Misc/MediaTextureResource.h"
#include "Misc/Optional.h"
#include "Misc/Timecode.h"
#include "Misc/Timespan.h"
#include "RHICommandList.h"
#include "RenderingThread.h"
#include "Templates/SharedPointer.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"


namespace UE::MediaAssets::Tests::ReadFrame
{
	const FIntPoint Dim(8, 4);

	/** A frame in a CPU buffer, as a player without GPU output delivers it. */
	class FFakeVideoSample : public IMediaTextureSample
	{
	public:

		FFakeVideoSample(const TArray<FColor>& InPixels, const FTimespan& InTime, const TOptional<FTimecode>& InTimecode, bool bInOutputSrgb)
			: Pixels(InPixels)
			, Time(InTime)
			, Timecode(InTimecode)
			, bOutputSrgb(bInOutputSrgb)
		{
		}

		virtual const void* GetBuffer() override
		{
			return Pixels.GetData();
		}

		virtual FIntPoint GetDim() const override
		{
			return Dim;
		}

		virtual FTimespan GetDuration() const override
		{
			return FTimespan::FromSeconds(1.0 / 30.0);
		}

		virtual EMediaTextureSampleFormat GetFormat() const override
		{
			return EMediaTextureSampleFormat::CharBGRA;
		}

		virtual FIntPoint GetOutputDim() const override
		{
			return Dim;
		}

		virtual uint32 GetStride() const override
		{
			return Dim.X * sizeof(FColor);
		}

		virtual FRHITexture* GetTexture() const override
		{
			return nullptr;
		}

		virtual FMediaTimeStamp GetTime() const override
		{
			return FMediaTimeStamp(Time);
		}

		virtual TOptional<FTimecode> GetTimecode() const override
		{
			return Timecode;
		}

		virtual bool IsCacheable() const override
		{
			return false;
		}

		virtual bool IsOutputSrgb() const override
		{
			return bOutputSrgb;
		}

	private:

		TArray<FColor> Pixels;
		FTimespan Time;
		TOptional<FTimecode> Timecode;
		bool bOutputSrgb;
	};

	/** Distinct values in every pixel and channel. */
	TArray<FColor> MakePattern()
	{
		TArray<FColor> Pixels;
		for (int32 Y = 0; Y < Dim.Y; ++Y)
		{
			for (int32 X = 0; X < Dim.X; ++X)
			{
				Pixels.Add(FColor(uint8(X * 32 + 16), uint8(Y * 64 + 32), uint8((X + Y) * 20 + 8), uint8(255 - X * 16)));
			}
		}
		return Pixels;
	}

	/** Has the texture show the sample, or clears it if there is none. */
	void Show(FMediaTextureResource* InResource, const TSharedPtr<IMediaTextureSample, ESPMode::ThreadSafe>& InSample)
	{
		ENQUEUE_RENDER_COMMAND(MediaTextureReadFrameTest_Show)(
			[InResource, InSample](FRHICommandListImmediate&)
			{
				FMediaTextureResource::FRenderParams Params;
				Params.TextureSample = InSample;
				Params.CanClear = true;
				Params.ClearColor = FLinearColor::Black;
				Params.Rate = 0.0f;
				InResource->Render(Params);
			});
	}

	/** Reads the frame the texture shows and waits for the read to complete. */
	TStrongObjectPtr<UMediaTextureFrameResult> Read(UMediaTexture& InTexture)
	{
		TStrongObjectPtr<UMediaTextureFrameResult> Result(InTexture.ReadFrameAsync());
		FlushRenderingCommands();
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		return Result;
	}

	/** Largest difference between the frame read and the expected colors, over every pixel and channel; infinite for a NaN. */
	float MaxDifference(const TArray<FLinearColor>& InRead, const TArray<FLinearColor>& InExpected)
	{
		float Max = 0.0f;
		for (int32 Index = 0; Index < InExpected.Num(); ++Index)
		{
			const FLinearColor Difference = InRead[Index] - InExpected[Index];
			for (const float Channel : { Difference.R, Difference.G, Difference.B, Difference.A })
			{
				if (FMath::IsNaN(Channel))
				{
					return TNumericLimits<float>::Max();
				}
				Max = FMath::Max(Max, FMath::Abs(Channel));
			}
		}
		return Max;
	}
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaTextureReadFrameTest, "System.Media.Assets.MediaTexture.ReadFrame",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)


bool FMediaTextureReadFrameTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::ReadFrame;

	{
		FScopedScriptExceptionCapture Capture;
		UMediaTextureFrameResult* DefaultResult = nullptr;
		FScopedScriptExceptionCapture::CallWithinScriptContext([&DefaultResult]() { DefaultResult = GetMutableDefault<UMediaTexture>()->ReadFrameAsync(); });
		TestNull(TEXT("Reading the class default object returns no result"), DefaultResult);
		TestTrue(TEXT("Reading the class default object raises that it has no render resource"), Capture.GetCapturedMessage().Contains(TEXT("has no render resource")));
	}

	if (!FApp::CanEverRender())
	{
		AddInfo(TEXT("Rendering is off: a media texture shows no frames to read."));
		return true;
	}

	TStrongObjectPtr<UMediaTexture> Texture(NewObject<UMediaTexture>());
	Texture->UpdateResource();
	FlushRenderingCommands();
	FMediaTextureResource* Resource = static_cast<FMediaTextureResource*>(Texture->GetResource());
	if (Resource == nullptr)
	{
		AddError(TEXT("The media texture has no resource."));
		return false;
	}

	TStrongObjectPtr<UMediaTextureFrameResult> Result = Read(*Texture);
	if (!TestTrue(TEXT("Reading a texture with a resource returns a result"), Result.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("Reading a texture that shows no sample completes"), Result->bIsComplete);
	TestTrue(TEXT("Reading a texture that shows no sample fails"), Result->Error.Contains(TEXT("shows no media sample")));

	const TArray<FColor> Pattern = MakePattern();
	const FTimecode Timecode(1, 2, 3, 4, false);
	Show(Resource, MakeShared<FFakeVideoSample, ESPMode::ThreadSafe>(Pattern, FTimespan::FromSeconds(1.5), Timecode, /*bInOutputSrgb*/ true));
	Result = Read(*Texture);
	if (!TestTrue(TEXT("Reading an sRGB frame returns a result"), Result.IsValid()))
	{
		return false;
	}
	if (TestTrue(TEXT("Reading an sRGB frame completes"), Result->bIsComplete) && TestTrue(TEXT("Reading an sRGB frame succeeds"), Result->Error.IsEmpty()))
	{
		const FMediaTextureFrame& Frame = Result->Value;
		TestEqual(TEXT("The frame read has the sample's size"), Frame.Size, Dim);
		TestEqual(TEXT("The frame read has the sample's time"), Frame.Time, FTimespan::FromSeconds(1.5));
		TestTrue(TEXT("The frame read has the sample's timecode"), Frame.bHasTimecode && Frame.Timecode == Timecode);
		if (TestEqual(TEXT("The frame read has one color per pixel"), Frame.Pixels.Num(), Pattern.Num()))
		{
			TArray<FLinearColor> Expected;
			for (const FColor& Color : Pattern)
			{
				Expected.Add(FLinearColor(Color));
			}
			TestTrue(TEXT("An sRGB frame reads back decoded to linear"), MaxDifference(Frame.Pixels, Expected) < 0.002f);
		}
	}

	Show(Resource, MakeShared<FFakeVideoSample, ESPMode::ThreadSafe>(Pattern, FTimespan::FromSeconds(2.0), TOptional<FTimecode>(), /*bInOutputSrgb*/ false));
	Result = Read(*Texture);
	if (!TestTrue(TEXT("Reading a linear frame returns a result"), Result.IsValid()))
	{
		return false;
	}
	if (TestTrue(TEXT("Reading a linear frame succeeds"), Result->bIsComplete && Result->Error.IsEmpty()))
	{
		const FMediaTextureFrame& Frame = Result->Value;
		TestEqual(TEXT("The frame read has the new sample's time"), Frame.Time, FTimespan::FromSeconds(2.0));
		TestFalse(TEXT("A sample without timecode reads back without timecode"), Frame.bHasTimecode);
		if (TestEqual(TEXT("The linear frame read has one color per pixel"), Frame.Pixels.Num(), Pattern.Num()))
		{
			TArray<FLinearColor> Expected;
			for (const FColor& Color : Pattern)
			{
				Expected.Add(Color.ReinterpretAsLinear());
			}
			TestTrue(TEXT("A frame not stored as sRGB reads back as stored"), MaxDifference(Frame.Pixels, Expected) < 0.002f);
		}
	}

	Show(Resource, nullptr);
	Result = Read(*Texture);
	if (TestTrue(TEXT("Reading a cleared texture returns a result"), Result.IsValid()))
	{
		TestTrue(TEXT("Reading a cleared texture fails"), Result->bIsComplete && Result->Error.Contains(TEXT("shows no media sample")));
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
