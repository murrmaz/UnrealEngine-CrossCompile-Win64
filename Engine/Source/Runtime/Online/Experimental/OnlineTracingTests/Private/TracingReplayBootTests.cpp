// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/IConsoleManager.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingVisibility.h"
#include "SpanTestUtils.h"
#include "TestHarness.h"

// Failure replay's boot keys: the ring's bytes and its depth per scope.

namespace UE::Online::Trace
{

TEST_CASE("Boot config - the replay keys' console variables hold their defaults while nothing has set them", "[OnlineTracing][BootConfig][Replay]")
{
	for (const TCHAR* const Name : { TEXT("OnlineTracing.ReplayBufferBytes"), TEXT("OnlineTracing.ReplayDepthPerScope") })
	{
		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		REQUIRE(Variable != nullptr);
		if ((Variable->GetFlags() & ECVF_SetByMask) != ECVF_SetByConstructor)
		{
			SKIP("A config or the command line set a replay key.");
		}
	}
	const FTracingBootConfig Defaults;
	const FTracingBootConfig Read = ReadTracingBootConfig();
	CHECK(Read.ReplayBufferBytes == Defaults.ReplayBufferBytes);
	CHECK(Read.ReplayDepthPerScope == Defaults.ReplayDepthPerScope);
}

TEST_CASE("Boot config - the replay ring's bytes default to 256 KiB in 0 to 1 MiB and its depth per scope to 64 in 1 to 4096, clamped with one line each", "[OnlineTracing][BootConfig][Replay]")
{
	const FTracingBootConfig Defaults;
	CHECK(Defaults.ReplayBufferBytes == 256 * 1024);
	CHECK(Defaults.ReplayDepthPerScope == 64);
	CHECK(FTracingBootConfig::ReplayBufferBytesRange.Min == 0);
	CHECK(FTracingBootConfig::ReplayBufferBytesRange.Max == 1024 * 1024);
	CHECK(FTracingBootConfig::ReplayDepthPerScopeRange.Min == 1);
	CHECK(FTracingBootConfig::ReplayDepthPerScopeRange.Max == 4096);
	CHECK(IsTracingBootKey(TEXT("OnlineTracing.ReplayBufferBytes")));
	CHECK(IsTracingBootKey(TEXT("onlinetracing.replaydepthperscope")));

	FTracingBootConfig Given;
	Given.ReplayBufferBytes = 2 * 1024 * 1024;
	Given.ReplayDepthPerScope = 0;
	TestUtils::FScopedWarningCapture Warnings;
	const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
	CHECK(Used.ReplayBufferBytes == 1024 * 1024);
	CHECK(Used.ReplayDepthPerScope == 1);
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.ReplayBufferBytes], Given=[2097152], Used=[1048576]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.ReplayDepthPerScope], Given=[0], Used=[1]")) == 1);

	FTracingBootConfig NoRing;
	NoRing.ReplayBufferBytes = 0;
	TestUtils::FScopedWarningCapture NoWarnings;
	CHECK(SanitizeTracingBootConfig(NoRing).ReplayBufferBytes == 0);
	CHECK(NoWarnings.GetLines().IsEmpty());

	// Both are effective boot settings, so the fingerprint's text names them.
	TStringBuilder<1024> Text;
	AppendTracingBootSettings(Text, Defaults);
	CHECK(Text.ToView().Contains(TEXT("ReplayBufferBytes=[262144]")));
	CHECK(Text.ToView().Contains(TEXT("ReplayDepthPerScope=[64]")));
}

} // UE::Online::Trace
