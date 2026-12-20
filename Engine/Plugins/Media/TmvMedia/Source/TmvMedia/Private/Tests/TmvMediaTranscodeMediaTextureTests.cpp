// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "CQTest.h"

#include "IMediaTextureSample.h"
#include "IMediaTimeSource.h"
#include "Math/IntPoint.h"
#include "Misc/Timespan.h"
#include "Transcoder/TmvMediaTranscodeMediaTexture.h"

namespace UE::TmvMedia::Tests::TranscodeMediaTexture
{
	/** A sample that counts the calls to GetTexture(), which some players only allow on the rendering thread. */
	class FFakeSample : public IMediaTextureSample
	{
	public:
		virtual const void* GetBuffer() override
		{
			return Buffer;
		}

		virtual FIntPoint GetDim() const override
		{
			return FIntPoint(16, 16);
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
			return GetDim();
		}

		virtual uint32 GetStride() const override
		{
			return GetDim().X * 4;
		}

		virtual FRHITexture* GetTexture() const override
		{
			++NumGetTextureCalls;
			return nullptr;
		}

		virtual FMediaTimeStamp GetTime() const override
		{
			return FMediaTimeStamp(FTimespan::Zero());
		}

		virtual bool IsCacheable() const override
		{
			return false;
		}

		virtual bool IsOutputSrgb() const override
		{
			return true;
		}

		virtual bool IsExternalImage() const override
		{
			return bExternalImage;
		}

		const void* Buffer = nullptr;
		bool bExternalImage = false;
		mutable int32 NumGetTextureCalls = 0;
	};
}

TEST_CLASS(FTmvMediaTranscodeMediaTextureTests, "System.Plugins.TmvMedia.TranscodeMediaTexture")
{
	TEST_METHOD(HasPixelsTestsTheBufferBeforeTheTexture)
	{
		using namespace UE::TmvMedia::Tests::TranscodeMediaTexture;

		const uint8 Pixels[16 * 16 * 4] = {};
		FFakeSample Sample;
		Sample.Buffer = Pixels;

		ASSERT_THAT(IsTrue(UE::TmvMedia::Private::HasPixels(Sample)));
		ASSERT_THAT(AreEqual(0, Sample.NumGetTextureCalls));
	}

	TEST_METHOD(HasPixelsFindsAnExternalImage)
	{
		using namespace UE::TmvMedia::Tests::TranscodeMediaTexture;

		FFakeSample Sample;
		Sample.bExternalImage = true;

		ASSERT_THAT(IsTrue(UE::TmvMedia::Private::HasPixels(Sample)));
	}

	TEST_METHOD(HasPixelsIsFalseForASampleWithNothingToRender)
	{
		using namespace UE::TmvMedia::Tests::TranscodeMediaTexture;

		FFakeSample Sample;

		ASSERT_THAT(IsFalse(UE::TmvMedia::Private::HasPixels(Sample)));
	}
};

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
