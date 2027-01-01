// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "AudioCompressionSettings.h"
#include "TestHarness.h"

namespace UE::AudioPlatformConfiguration::Tests
{

// The suffix is part of the derived data key of every cooked sound, so a change in its text rebuilds all of them
TEST_CASE("AudioPlatformConfiguration::CookOverrides::The hash suffix holds every setting in a fixed format", "[AudioPlatformConfiguration][CookOverrides]")
{
	FPlatformAudioCookOverrides Overrides;
	Overrides.bResampleForDevice = true;
	Overrides.CompressionQualityModifier = 0.5f;
	Overrides.SoundCueCookQualityIndex = 2;
	Overrides.AutoStreamingThreshold = 1.5f;
	Overrides.bInlineFirstAudioChunk = true;
	Overrides.LengthOfFirstAudioChunkInSecs = 0.25f;
	Overrides.StreamCachingSettings.CacheSizeKB = 2048;
	Overrides.StreamCachingSettings.bForceLegacyStreamChunking = true;
	Overrides.StreamCachingSettings.ZerothChunkSizeForLegacyStreamChunkingKB = 128;
	Overrides.StreamCachingSettings.MaxChunkSizeOverrideKB = 512;

	FString Suffix = TEXT("BINKA");
	FPlatformAudioCookOverrides::GetHashSuffix(&Overrides, Suffix);

	const FString Expected = FString::Printf(TEXT("BINKA_SCVER_%d_R4DV_true_")
		TEXT("SR0_48000.000000_SR1_32000.000000_SR2_24000.000000_SR3_12000.000000_SR4_8000.000000_")
		TEXT("QMOD_0.500000_CQLT_2_ASTH_1.500000_INLC_true_LCK1_0.250000_")
		TEXT("CSZE_2048_LCF_true_ZCS_128_MCSO_512_END"), FPlatformAudioCookOverrides::GetStreamCachingVersion());
	INFO("Suffix " << TCHAR_TO_UTF8(*Suffix) << ", expected " << TCHAR_TO_UTF8(*Expected));
	CHECK(Suffix.Equals(Expected, ESearchCase::CaseSensitive));
}

TEST_CASE("AudioPlatformConfiguration::CookOverrides::No overrides leave the format name as it is", "[AudioPlatformConfiguration][CookOverrides]")
{
	FString Suffix = TEXT("BINKA");
	FPlatformAudioCookOverrides::GetHashSuffix(nullptr, Suffix);
	CHECK(Suffix.Equals(TEXT("BINKA"), ESearchCase::CaseSensitive));
}

}

#endif // WITH_LOW_LEVEL_TESTS
