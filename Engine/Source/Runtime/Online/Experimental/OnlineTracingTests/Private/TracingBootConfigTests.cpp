// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "HAL/IConsoleManager.h"
#include "LogTestUtils.h"
#include "Logging/LogVerbosity.h"
#include "Math/NumericLimits.h"
#include "Misc/CString.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "SpanTestUtils.h"
#include "Templates/UniquePtr.h"
#include "Templates/UnrealTemplate.h"
#include "TestHarness.h"

// The boot settings: their console variables, their defaults, and the clamp that keeps each cap in its range.

namespace UE::Online::Trace
{

namespace
{
	/** One cap, its console variable and its range. */
	struct FBootCap
	{
		const TCHAR* Key;
		int32& (*Field)(FTracingBootConfig&);
		FTracingCapRange Range;
		int32 Default;
	};

	const FBootCap BootCaps[] =
	{
		{ TEXT("OnlineTracing.MaxLiveSpans"), [](FTracingBootConfig& C) -> int32& { return C.MaxLiveSpans; }, FTracingBootConfig::LiveSpansRange, 2048 },
		{ TEXT("OnlineTracing.MaxSpanNames"), [](FTracingBootConfig& C) -> int32& { return C.Registry.SpanNames.MaxEntries; }, FTracingBootConfig::RegistryEntriesRange, 1024 },
		{ TEXT("OnlineTracing.MaxSpanNameBytes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.SpanNames.MaxBytes; }, FTracingBootConfig::RegistryBytesRange, 32 * 1024 },
		{ TEXT("OnlineTracing.MaxEventNames"), [](FTracingBootConfig& C) -> int32& { return C.Registry.EventNames.MaxEntries; }, FTracingBootConfig::RegistryEntriesRange, 512 },
		{ TEXT("OnlineTracing.MaxEventNameBytes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.EventNames.MaxBytes; }, FTracingBootConfig::RegistryBytesRange, 12 * 1024 },
		{ TEXT("OnlineTracing.MaxAttributeKeys"), [](FTracingBootConfig& C) -> int32& { return C.Registry.AttributeKeys.MaxEntries; }, FTracingBootConfig::RegistryEntriesRange, 1024 },
		{ TEXT("OnlineTracing.MaxAttributeKeyBytes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.AttributeKeys.MaxBytes; }, FTracingBootConfig::RegistryBytesRange, 32 * 1024 },
		{ TEXT("OnlineTracing.MaxErrorCodes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.ErrorCodes.MaxEntries; }, FTracingBootConfig::RegistryEntriesRange, 512 },
		{ TEXT("OnlineTracing.MaxErrorCodeBytes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.ErrorCodes.MaxBytes; }, FTracingBootConfig::RegistryBytesRange, 12 * 1024 },
		{ TEXT("OnlineTracing.MaxScopeNames"), [](FTracingBootConfig& C) -> int32& { return C.Registry.ScopeNames.MaxEntries; }, FTracingBootConfig::RegistryEntriesRange, 256 },
		{ TEXT("OnlineTracing.MaxScopeNameBytes"), [](FTracingBootConfig& C) -> int32& { return C.Registry.ScopeNames.MaxBytes; }, FTracingBootConfig::RegistryBytesRange, 4 * 1024 },
	};

	/** The boot switches and their defaults. */
	struct FBootSwitch
	{
		const TCHAR* Key;
		bool FTracingBootConfig::* Field;
		bool bDefault;
	};

	const FBootSwitch BootSwitches[] =
	{
		// Shipping boots with tracing off.
		{ TEXT("OnlineTracing.Enabled"), &FTracingBootConfig::bEnabled, UE_BUILD_SHIPPING == 0 },
		{ TEXT("OnlineTracing.InstallInEditor"), &FTracingBootConfig::bInstallInEditor, false },
		{ TEXT("OnlineTracing.InstallInCommandlets"), &FTracingBootConfig::bInstallInCommandlets, false },
	};

	int32 ReadCap(const FTracingBootConfig& Config, const FBootCap& Cap)
	{
		FTracingBootConfig Copy = Config;
		return Cap.Field(Copy);
	}

	/** True when every field of A equals B's. */
	bool IsSameBootConfig(const FTracingBootConfig& A, const FTracingBootConfig& B)
	{
		for (const FBootSwitch& BootSwitch : BootSwitches)
		{
			if (A.*BootSwitch.Field != B.*BootSwitch.Field)
			{
				return false;
			}
		}
		for (const FBootCap& Cap : BootCaps)
		{
			if (ReadCap(A, Cap) != ReadCap(B, Cap))
			{
				return false;
			}
		}
		// And every field sanitize clamps beside them, so a step that disturbs one is caught.
		return A.MaxAttributesPerSpan == B.MaxAttributesPerSpan && A.MaxEventsPerSpan == B.MaxEventsPerSpan && A.MaxAttributesPerEvent == B.MaxAttributesPerEvent
			&& A.MaxValueBytesPerSpan == B.MaxValueBytesPerSpan && A.SampleRate == B.SampleRate && A.ErrorKeepRate == B.ErrorKeepRate
			&& A.MaxKeptRootsPerSecond == B.MaxKeptRootsPerSecond && A.MaxSampledRootsPerSecond == B.MaxSampledRootsPerSecond
			&& A.MaxRemoteSampledSpansPerSecond == B.MaxRemoteSampledSpansPerSecond && A.ReplayBufferBytes == B.ReplayBufferBytes && A.ReplayDepthPerScope == B.ReplayDepthPerScope;
	}

	FString MakeClampFields(const TCHAR* const Key, const int32 Given, const int32 Used)
	{
		return FString(WriteToString<256>(TEXT("Key=["), Key, TEXT("], Given=["), Given, TEXT("], Used=["), Used, TEXT("]")));
	}
}

// No range is wider than what counts it: a 16-bit count of live spans, and the registry's own limits.
static_assert(FTracingBootConfig::RegistryEntriesRange.Max <= FTraceNameRegistry::MaxPartitionEntries);
static_assert(FTracingBootConfig::RegistryBytesRange.Max <= FTraceNameRegistry::MaxPartitionBytes);

TEST_CASE("Boot config - enabled, not in the editor or commandlets, 2048 live spans and the registry's default caps by default", "[OnlineTracing][BootConfig]")
{
	const FTracingBootConfig Config;
	for (const FBootSwitch& BootSwitch : BootSwitches)
	{
		CAPTURE(BootSwitch.Key);
		CHECK(Config.*BootSwitch.Field == BootSwitch.bDefault);
	}
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		CHECK(ReadCap(Config, Cap) == Cap.Default);
	}
	const FTraceNameRegistryConfig RegistryDefaults;
	CHECK(Config.Registry.SpanNames.MaxEntries == RegistryDefaults.SpanNames.MaxEntries);
	CHECK(Config.Registry.ScopeNames.MaxBytes == RegistryDefaults.ScopeNames.MaxBytes);
}

namespace
{
	/** True when nothing but the variable's own constructor set it: no ini, command line or console. */
	bool IsSetOnlyByConstructor(const IConsoleVariable& Variable)
	{
		return (Variable.GetFlags() & ECVF_SetByMask) == ECVF_SetByConstructor;
	}

	/** Every boot key that something other than its constructor set, such as a machine's ini or the command line. */
	TArray<FString> GetKeysSetOutside()
	{
		TArray<FString> Keys;
		IConsoleManager::Get().ForEachConsoleObjectThatStartsWith(FConsoleObjectVisitor::CreateLambda([&Keys](const TCHAR* const Name, IConsoleObject* const Object)
		{
			const IConsoleVariable* const Variable = Object->AsVariable();
			if (Variable && IsTracingBootKey(Name) && !IsSetOnlyByConstructor(*Variable))
			{
				Keys.Add(Name);
			}
		}), TEXT("OnlineTracing."));
		return Keys;
	}
}

TEST_CASE("Boot config - every key is a console variable saved for the next boot, holding its default", "[OnlineTracing][BootConfig]")
{
	// A key set from outside, such as by the machine's ini, holds that value instead of its default.
	for (const FBootSwitch& BootSwitch : BootSwitches)
	{
		CAPTURE(BootSwitch.Key);
		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(BootSwitch.Key);
		REQUIRE(Variable != nullptr);
		CHECK((Variable->GetFlags() & ECVF_SaveForNextBoot) != 0);
		if (IsSetOnlyByConstructor(*Variable))
		{
			CHECK(Variable->GetBool() == BootSwitch.bDefault);
		}
	}
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Cap.Key);
		REQUIRE(Variable != nullptr);
		CHECK((Variable->GetFlags() & ECVF_SaveForNextBoot) != 0);
		if (IsSetOnlyByConstructor(*Variable))
		{
			CHECK(Variable->GetInt() == Cap.Default);
		}
	}
	// QA command lines set every key named bEnabled to true, so a variable OnlineTracing.bEnabled would turn tracing on
	// against the boot setting; the main enable is OnlineTracing.Enabled instead.
	CHECK(IConsoleManager::Get().FindConsoleVariable(TEXT("OnlineTracing.bEnabled")) == nullptr);
}

TEST_CASE("Boot config - every key's help ends by saying it is read once at boot, and a cap's names its range", "[OnlineTracing][BootConfig]")
{
	int32 NumKeys = 0;
	IConsoleManager::Get().ForEachConsoleObjectThatStartsWith(FConsoleObjectVisitor::CreateLambda([&NumKeys](const TCHAR* const Name, IConsoleObject* const Object)
	{
		if (IsTracingBootKey(Name))
		{
			++NumKeys;
			CAPTURE(Name);
			CHECK(FString(Object->GetHelp()).EndsWith(TEXT(". Read once at boot."), ESearchCase::CaseSensitive));
		}
	}), TEXT("OnlineTracing."));
	CHECK(NumKeys == 25);
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Cap.Key);
		REQUIRE(Variable != nullptr);
		CHECK(FString(Variable->GetHelp()).Contains(FString(WriteToString<64>(TEXT(", from "), Cap.Range.Min, TEXT(" to "), Cap.Range.Max))));
	}
}

TEST_CASE("Boot config - reads each console variable, which hold their defaults while nothing sets them", "[OnlineTracing][BootConfig]")
{
	if (!GetKeysSetOutside().IsEmpty())
	{
		SKIP("Something other than the defaults set a key, such as the machine's ini or the command line.");
	}
	CHECK(IsSameBootConfig(ReadTracingBootConfig(), FTracingBootConfig()));
}

TEST_CASE("Boot config - a cap at either end of its range is kept and logs nothing", "[OnlineTracing][BootConfig]")
{
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		for (const int32 Value : { Cap.Range.Min, Cap.Range.Max, Cap.Default })
		{
			CAPTURE(Value);
			// With the default ring: the ring's floor is applied apart, with the registry caps in effect, and has its
			// own tests, so no cap here warns for it.
			FTracingBootConfig Given;
			Cap.Field(Given) = Value;
			TestUtils::FScopedWarningCapture Warnings;
			const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
			CHECK(ReadCap(Used, Cap) == Value);
			CHECK(IsSameBootConfig(Used, Given));
			CHECK(Warnings.GetLines().Num() == 0);
		}
	}
}

TEST_CASE("Boot config - a cap outside its range is clamped with one Warning naming the key, the value given and the value used", "[OnlineTracing][BootConfig]")
{
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		const struct
		{
			int32 Given;
			int32 Used;
		} Cases[] =
		{
			{ Cap.Range.Min - 1, Cap.Range.Min },
			{ TNumericLimits<int32>::Min(), Cap.Range.Min },
			{ Cap.Range.Max + 1, Cap.Range.Max },
			{ TNumericLimits<int32>::Max(), Cap.Range.Max },
		};
		for (const auto& Case : Cases)
		{
			CAPTURE(Case.Given);
			FTracingBootConfig Given;
			Cap.Field(Given) = Case.Given;
			TestUtils::FScopedWarningCapture Warnings;
			const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
			CHECK(ReadCap(Used, Cap) == Case.Used);
			REQUIRE(Warnings.GetLines().Num() == 1);
			CHECK(Warnings.CountLinesWith(MakeClampFields(Cap.Key, Case.Given, Case.Used)) == 1);
			CHECK(Warnings.GetCategories()[0] == LogOnlineTracing.GetCategoryName());

			// Every other setting is left as given.
			FTracingBootConfig Expected = Given;
			Cap.Field(Expected) = Case.Used;
			CHECK(IsSameBootConfig(Used, Expected));
		}
	}
}

TEST_CASE("Boot config - a per-span cap clamped to 0 says in its Warning that it does not disable tracing", "[OnlineTracing][BootConfig]")
{
	FTracingBootConfig Given;
	Given.MaxEventsPerSpan = -1;
	TestUtils::FScopedWarningCapture Warnings;
	const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
	CHECK(Used.MaxEventsPerSpan == 0);
	REQUIRE(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Key=[OnlineTracing.MaxEventsPerSpan], Given=[-1], Used=[0]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("DisablesTracing=[false]")) == 1);
}

TEST_CASE("Boot config - a clamp's Warning is captured while the module's log is below Warning, and the capture puts that level back", "[OnlineTracing][BootConfig]")
{
	TestUtils::FScopedLogVerbosity Lowered(LogOnlineTracing, ELogVerbosity::Error);
	{
		FTracingBootConfig Given;
		Given.MaxLiveSpans = -1;
		TestUtils::FScopedWarningCapture Warnings;
		CHECK(SanitizeTracingBootConfig(Given).MaxLiveSpans == 0);
		CHECK(Warnings.CountLinesWith(TEXT("Key=[OnlineTracing.MaxLiveSpans]")) == 1);
	}
	CHECK(LogOnlineTracing.GetVerbosity() == ELogVerbosity::Error);
}

TEST_CASE("Boot config - only the module's own boot keys are taken from [ConsoleVariables], ignoring case as console variable names do", "[OnlineTracing][BootConfig]")
{
	for (const FBootSwitch& BootSwitch : BootSwitches)
	{
		CAPTURE(BootSwitch.Key);
		CHECK(IsTracingBootKey(BootSwitch.Key));
		CHECK(IsTracingBootKey(FString(BootSwitch.Key).ToLower()));
	}
	for (const FBootCap& Cap : BootCaps)
	{
		CAPTURE(Cap.Key);
		CHECK(IsTracingBootKey(Cap.Key));
		CHECK(IsTracingBootKey(FString(Cap.Key).ToUpper()));
	}
	for (const TCHAR* const Other : { TEXT(""), TEXT("OnlineTracing."), TEXT("OnlineTracing.bTracingEnabled"), TEXT("OnlineTracing.Other"), TEXT("OnlineTracing.MaxLiveSpansX"), TEXT("MaxLiveSpans"), TEXT("r.VSync") })
	{
		CAPTURE(Other);
		CHECK_FALSE(IsTracingBootKey(Other));
	}
}

TEST_CASE("Boot config - a boot setting that changes after startup read it is reported once, with its key and new value", "[OnlineTracing][BootConfig]")
{
	const FTracingBootConfig Read;
	FTracingBootConfig Now;
	Now.bEnabled = false;
	Now.MaxLiveSpans = 512;
	Now.Registry.ScopeNames.MaxBytes = 100;
	TArray<FString> Reported;
	const auto Report = [&Reported](const TCHAR* const Key, const int32 Value)
	{
		Reported.Add(FString(WriteToString<128>(Key, TEXT("="), Value)));
	};
	uint32 ReportedKeys = 0;
	ReportChangedTracingBootSettings(Read, Read, ReportedKeys, Report);
	CHECK(Reported.Num() == 0);
	CHECK(ReportedKeys == 0);

	ReportChangedTracingBootSettings(Read, Now, ReportedKeys, Report);
	CHECK(Reported == TArray<FString>({ TEXT("OnlineTracing.Enabled=0"), TEXT("OnlineTracing.MaxLiveSpans=512"), TEXT("OnlineTracing.MaxScopeNameBytes=100") }));

	// A key already reported is not reported again, whatever its value; another key still is.
	Reported.Reset();
	Now.MaxLiveSpans = 1024;
	Now.bInstallInEditor = true;
	ReportChangedTracingBootSettings(Read, Now, ReportedKeys, Report);
	CHECK(Reported == TArray<FString>({ TEXT("OnlineTracing.InstallInEditor=1") }));
}

TEST_CASE("Boot config - a rate change below one part per million reports, and a rate out of range or not a number reports as clamped", "[OnlineTracing][BootConfig]")
{
	FTracingBootConfig Read;
	Read.SampleRate = 0.5f;
	Read.ErrorKeepRate = 0.25f;
	TArray<FString> Reported;
	const auto Report = [&Reported](const TCHAR* const Key, const int32 Value)
	{
		Reported.Add(FString(WriteToString<128>(Key, TEXT("="), Value)));
	};
	FTracingBootConfig Now = Read;
	Now.SampleRate = 0.5f + 1e-7f;
	Now.ErrorKeepRate = 5000.0f;
	uint32 ReportedKeys = 0;
	ReportChangedTracingBootSettings(Read, Now, ReportedKeys, Report);
	CHECK(Reported == TArray<FString>({ TEXT("OnlineTracing.SampleRate=500000"), TEXT("OnlineTracing.ErrorKeepRate=1000000") }));

	Reported.Reset();
	ReportedKeys = 0;
	Now = Read;
	Now.SampleRate = FMath::Sqrt(-1.0f);
	Now.ErrorKeepRate = -3.0f;
	ReportChangedTracingBootSettings(Read, Now, ReportedKeys, Report);
	CHECK(Reported == TArray<FString>({ TEXT("OnlineTracing.SampleRate=0"), TEXT("OnlineTracing.ErrorKeepRate=0") }));
}

TEST_CASE("Boot config - a MaxLiveSpans clamped to 0 says in its Warning that it disables tracing", "[OnlineTracing][BootConfig]")
{
	for (const int32 Given : { -1, TNumericLimits<int32>::Min(), 70000 })
	{
		CAPTURE(Given);
		FTracingBootConfig Config;
		Config.MaxLiveSpans = Given;
		TestUtils::FScopedWarningCapture Warnings;
		const FTracingBootConfig Used = SanitizeTracingBootConfig(Config);
		REQUIRE(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(TEXT("DisablesTracing=[true]")) == (Used.MaxLiveSpans == 0 ? 1 : 0));
	}
}
TEST_CASE("Boot config - each clamped cap logs a Warning of its own", "[OnlineTracing][BootConfig]")
{
	FTracingBootConfig Given;
	Given.MaxLiveSpans = -5;
	Given.Registry.EventNames.MaxEntries = 0;
	Given.Registry.ErrorCodes.MaxBytes = FTraceNameRegistry::MaxPartitionBytes;
	Given.bEnabled = false;
	TestUtils::FScopedWarningCapture Warnings;
	const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
	CHECK(Warnings.GetLines().Num() == 3);
	CHECK(Warnings.CountLinesWith(MakeClampFields(TEXT("OnlineTracing.MaxLiveSpans"), -5, 0)) == 1);
	CHECK(Warnings.CountLinesWith(MakeClampFields(TEXT("OnlineTracing.MaxEventNames"), 0, 1)) == 1);
	CHECK(Warnings.CountLinesWith(MakeClampFields(TEXT("OnlineTracing.MaxErrorCodeBytes"), FTraceNameRegistry::MaxPartitionBytes, 1024 * 1024)) == 1);
	CHECK(Used.MaxLiveSpans == 0);
	CHECK(Used.Registry.EventNames.MaxEntries == 1);
	CHECK(Used.Registry.ErrorCodes.MaxBytes == 1024 * 1024);
	CHECK_FALSE(Used.bEnabled);
}

TEST_CASE("Boot config - the per-span storage caps are boot keys with their defaults, clamped to ranges their help texts state", "[OnlineTracing][BootConfig]")
{
	const FBootCap SpanCaps[] =
	{
		{ TEXT("OnlineTracing.MaxAttributesPerSpan"), [](FTracingBootConfig& C) -> int32& { return C.MaxAttributesPerSpan; }, FTracingBootConfig::AttributesPerSpanRange, 8 },
		{ TEXT("OnlineTracing.MaxEventsPerSpan"), [](FTracingBootConfig& C) -> int32& { return C.MaxEventsPerSpan; }, FTracingBootConfig::EventsPerSpanRange, 8 },
		{ TEXT("OnlineTracing.MaxAttributesPerEvent"), [](FTracingBootConfig& C) -> int32& { return C.MaxAttributesPerEvent; }, FTracingBootConfig::AttributesPerEventRange, 4 },
		{ TEXT("OnlineTracing.MaxValueBytesPerSpan"), [](FTracingBootConfig& C) -> int32& { return C.MaxValueBytesPerSpan; }, FTracingBootConfig::ValueBytesPerSpanRange, 128 },
	};
	// No range is wider than the field that counts it: 8 bits for attributes and events, 16 for value bytes.
	static_assert(FTracingBootConfig::AttributesPerSpanRange.Max == 64 && FTracingBootConfig::EventsPerSpanRange.Max == 64);
	static_assert(FTracingBootConfig::AttributesPerEventRange.Max == 16 && FTracingBootConfig::ValueBytesPerSpanRange.Max == 4096);

	// Each cap alone is clamped from a config whose event share fits any span cap in range, so the share's own check,
	// tested below, stays out of the way.
	const auto MakeGiven = []()
	{
		FTracingBootConfig Given;
		Given.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
		Given.MaxAttributesPerEvent = 0;
		return Given;
	};
	for (const FBootCap& Cap : SpanCaps)
	{
		CAPTURE(Cap.Key);
		CHECK(Cap.Range.Min == 0);
		CHECK(ReadCap(FTracingBootConfig(), Cap) == Cap.Default);
		CHECK(ReadCap(ReadTracingBootConfig(), Cap) == Cap.Default);
		CHECK(IsTracingBootKey(Cap.Key));

		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Cap.Key);
		REQUIRE(Variable != nullptr);
		CHECK((Variable->GetFlags() & ECVF_SaveForNextBoot) != 0);
		CHECK(Variable->GetInt() == Cap.Default);
		CHECK(FString(Variable->GetHelp()).Contains(WriteToString<64>(TEXT("from "), Cap.Range.Min, TEXT(" to "), Cap.Range.Max), ESearchCase::CaseSensitive));

		for (const int32 Kept : { Cap.Range.Min, Cap.Range.Max })
		{
			FTracingBootConfig Given = MakeGiven();
			Cap.Field(Given) = Kept;
			TestUtils::FScopedWarningCapture Warnings;
			CHECK(ReadCap(SanitizeTracingBootConfig(Given), Cap) == Kept);
			CHECK(Warnings.GetLines().Num() == 0);
		}
		const struct
		{
			int32 Given;
			int32 Used;
		} Clamped[] = { { Cap.Range.Min - 1, Cap.Range.Min }, { Cap.Range.Max + 1, Cap.Range.Max } };
		for (const auto& Case : Clamped)
		{
			CAPTURE(Case.Given);
			FTracingBootConfig Given = MakeGiven();
			Cap.Field(Given) = Case.Given;
			TestUtils::FScopedWarningCapture Warnings;
			const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
			CHECK(ReadCap(Used, Cap) == Case.Used);
			REQUIRE(Warnings.GetLines().Num() == 1);
			CHECK(Warnings.CountLinesWith(MakeClampFields(Cap.Key, Case.Given, Case.Used)) == 1);
		}
	}
}

TEST_CASE("Boot config - MaxAttributesPerEvent above MaxAttributesPerSpan is lowered to it and logged once, since events share the span's attributes", "[OnlineTracing][BootConfig]")
{
	FTracingBootConfig Given;
	Given.MaxAttributesPerSpan = 2;
	Given.MaxAttributesPerEvent = 4;
	{
		TestUtils::FScopedWarningCapture Warnings;
		const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
		CHECK(Used.MaxAttributesPerEvent == 2);
		CHECK(Used.MaxAttributesPerSpan == 2);
		CHECK(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_above_span_cap] Key=[OnlineTracing.MaxAttributesPerEvent], Given=[4], Used=[2]")) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("OnlineTracing.MaxAttributesPerSpan")) == 1);
	}
	// Events with no attribute storage are events without attributes, which is valid.
	Given.MaxAttributesPerSpan = 0;
	Given.MaxAttributesPerEvent = 0;
	Given.MaxEventsPerSpan = 8;
	{
		TestUtils::FScopedWarningCapture Warnings;
		const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
		CHECK(Used.MaxEventsPerSpan == 8);
		CHECK(Used.MaxAttributesPerEvent == 0);
		CHECK(Warnings.GetLines().IsEmpty());
	}
}

namespace
{
	/** One boot key, a value inside its range that no other key is given, the field it reads into and its default. */
	struct FBootKey
	{
		const TCHAR* Key;
		const TCHAR* Value;
		double (*Read)(const FTracingBootConfig&);
		double Default;
	};

	const FBootKey BootKeys[] =
	{
		{ TEXT("OnlineTracing.MaxLiveSpans"), TEXT("1500"), [](const FTracingBootConfig& C) -> double { return C.MaxLiveSpans; }, 2048 },
		{ TEXT("OnlineTracing.MaxAttributesPerSpan"), TEXT("40"), [](const FTracingBootConfig& C) -> double { return C.MaxAttributesPerSpan; }, 8 },
		{ TEXT("OnlineTracing.MaxEventsPerSpan"), TEXT("41"), [](const FTracingBootConfig& C) -> double { return C.MaxEventsPerSpan; }, 8 },
		{ TEXT("OnlineTracing.MaxAttributesPerEvent"), TEXT("13"), [](const FTracingBootConfig& C) -> double { return C.MaxAttributesPerEvent; }, 4 },
		{ TEXT("OnlineTracing.MaxValueBytesPerSpan"), TEXT("3001"), [](const FTracingBootConfig& C) -> double { return C.MaxValueBytesPerSpan; }, 128 },
		{ TEXT("OnlineTracing.MaxSpanNames"), TEXT("1001"), [](const FTracingBootConfig& C) -> double { return C.Registry.SpanNames.MaxEntries; }, 1024 },
		{ TEXT("OnlineTracing.MaxSpanNameBytes"), TEXT("30001"), [](const FTracingBootConfig& C) -> double { return C.Registry.SpanNames.MaxBytes; }, 32 * 1024 },
		{ TEXT("OnlineTracing.MaxEventNames"), TEXT("501"), [](const FTracingBootConfig& C) -> double { return C.Registry.EventNames.MaxEntries; }, 512 },
		{ TEXT("OnlineTracing.MaxEventNameBytes"), TEXT("12001"), [](const FTracingBootConfig& C) -> double { return C.Registry.EventNames.MaxBytes; }, 12 * 1024 },
		{ TEXT("OnlineTracing.MaxAttributeKeys"), TEXT("1002"), [](const FTracingBootConfig& C) -> double { return C.Registry.AttributeKeys.MaxEntries; }, 1024 },
		{ TEXT("OnlineTracing.MaxAttributeKeyBytes"), TEXT("30002"), [](const FTracingBootConfig& C) -> double { return C.Registry.AttributeKeys.MaxBytes; }, 32 * 1024 },
		{ TEXT("OnlineTracing.MaxErrorCodes"), TEXT("502"), [](const FTracingBootConfig& C) -> double { return C.Registry.ErrorCodes.MaxEntries; }, 512 },
		{ TEXT("OnlineTracing.MaxErrorCodeBytes"), TEXT("12002"), [](const FTracingBootConfig& C) -> double { return C.Registry.ErrorCodes.MaxBytes; }, 12 * 1024 },
		{ TEXT("OnlineTracing.MaxScopeNames"), TEXT("257"), [](const FTracingBootConfig& C) -> double { return C.Registry.ScopeNames.MaxEntries; }, 256 },
		{ TEXT("OnlineTracing.MaxScopeNameBytes"), TEXT("4097"), [](const FTracingBootConfig& C) -> double { return C.Registry.ScopeNames.MaxBytes; }, 4 * 1024 },
		{ TEXT("OnlineTracing.SampleRate"), TEXT("0.25"), [](const FTracingBootConfig& C) -> double { return C.SampleRate; }, 1.0 },
		{ TEXT("OnlineTracing.ErrorKeepRate"), TEXT("0.75"), [](const FTracingBootConfig& C) -> double { return C.ErrorKeepRate; }, 1.0 },
		{ TEXT("OnlineTracing.MaxKeptRootsPerSecond"), TEXT("101"), [](const FTracingBootConfig& C) -> double { return C.MaxKeptRootsPerSecond; }, 10 },
		{ TEXT("OnlineTracing.MaxSampledRootsPerSecond"), TEXT("2002"), [](const FTracingBootConfig& C) -> double { return C.MaxSampledRootsPerSecond; }, 100 },
		{ TEXT("OnlineTracing.MaxRemoteSampledSpansPerSecond"), TEXT("3003"), [](const FTracingBootConfig& C) -> double { return C.MaxRemoteSampledSpansPerSecond; }, 1000 },
		{ TEXT("OnlineTracing.ReplayBufferBytes"), TEXT("500000"), [](const FTracingBootConfig& C) -> double { return C.ReplayBufferBytes; }, 256 * 1024 },
		{ TEXT("OnlineTracing.ReplayDepthPerScope"), TEXT("77"), [](const FTracingBootConfig& C) -> double { return C.ReplayDepthPerScope; }, 64 },
	};

	/** Puts a console variable's value and flags back as it ends, whoever set it in between. */
	class FScopedBootVariable
	{
	public:
		explicit FScopedBootVariable(IConsoleVariable& InVariable)
			: Variable(InVariable)
			, OldValue(InVariable.GetString())
			, OldFlags(InVariable.GetFlags())
		{
		}

		~FScopedBootVariable()
		{
			// A set at a higher priority stays in the variable's history beneath any set and flags put over it.
			const EConsoleVariableFlags SetBy = static_cast<EConsoleVariableFlags>(Variable.GetFlags() & ECVF_SetByMask);
			if (SetBy != static_cast<EConsoleVariableFlags>(OldFlags & ECVF_SetByMask))
			{
				Variable.Unset(SetBy);
			}
			// At the priority it now has, so the set is never refused, then with the flags it had.
			Variable.Set(*OldValue, static_cast<EConsoleVariableFlags>(Variable.GetFlags() & ECVF_SetByMask));
			Variable.SetFlags(OldFlags);
		}

	private:
		IConsoleVariable& Variable;
		const FString OldValue;
		const EConsoleVariableFlags OldFlags;
	};

	/** Whether the console manager holds Name at all, an ini's placeholder included, which FindConsoleVariable hides. */
	bool HoldsConsoleObject(const TCHAR* const Name)
	{
		bool bHolds = false;
		IConsoleManager::Get().ForEachConsoleObjectThatStartsWith(FConsoleObjectVisitor::CreateLambda([&bHolds, Name](const TCHAR* const Held, IConsoleObject* const Object)
		{
			if (FCString::Stricmp(Held, Name) == 0)
			{
				bHolds = true;
			}
		}), Name);
		return bHolds;
	}
}

TEST_CASE("Boot config - every key a boot setting reads is a boot key saved for the next boot, holding its default", "[OnlineTracing][BootConfig]")
{
	CHECK(UE_ARRAY_COUNT(BootKeys) + UE_ARRAY_COUNT(BootSwitches) == 25);
	for (const FBootKey& BootKey : BootKeys)
	{
		CAPTURE(BootKey.Key);
		const IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(BootKey.Key);
		REQUIRE(Variable != nullptr);
		CHECK((Variable->GetFlags() & ECVF_SaveForNextBoot) != 0);
		CHECK(IsTracingBootKey(BootKey.Key));
		CHECK(IsTracingBootKey(FString(BootKey.Key).ToLower()));
		CHECK(BootKey.Read(FTracingBootConfig()) == BootKey.Default);
		if (IsSetOnlyByConstructor(*Variable))
		{
			CHECK(Variable->GetFloat() == static_cast<float>(BootKey.Default));
		}
	}
	for (const FBootSwitch& BootSwitch : BootSwitches)
	{
		CAPTURE(BootSwitch.Key);
		CHECK(IsTracingBootKey(BootSwitch.Key));
	}
	CHECK_FALSE(IsTracingBootKey(TEXT("OnlineTracing.Other")));
}

TEST_CASE("Boot config - reads each console variable into its own field", "[OnlineTracing][BootConfig]")
{
	if (!GetKeysSetOutside().IsEmpty())
	{
		SKIP("Something other than the defaults set a key, such as the machine's ini or the command line.");
	}
	TArray<TUniquePtr<FScopedBootVariable>> Restores;
	const auto SetKey = [&Restores](const TCHAR* const Key, const TCHAR* const Value)
	{
		IConsoleVariable* const Variable = IConsoleManager::Get().FindConsoleVariable(Key);
		REQUIRE(Variable != nullptr);
		Restores.Add(MakeUnique<FScopedBootVariable>(*Variable));
		Variable->Set(Value, ECVF_SetByConstructor);
	};
	for (const FBootKey& BootKey : BootKeys)
	{
		SetKey(BootKey.Key, BootKey.Value);
	}
	// Each pair of switches differs in one of the two passes.
	for (const bool bInEditor : { true, false })
	{
		CAPTURE(bInEditor);
		SetKey(TEXT("OnlineTracing.Enabled"), FTracingBootConfig().bEnabled ? TEXT("0") : TEXT("1"));
		SetKey(TEXT("OnlineTracing.InstallInEditor"), bInEditor ? TEXT("1") : TEXT("0"));
		SetKey(TEXT("OnlineTracing.InstallInCommandlets"), bInEditor ? TEXT("0") : TEXT("1"));
		TestUtils::FScopedWarningCapture Warnings;
		const FTracingBootConfig Read = ReadTracingBootConfig();
		CHECK(Warnings.GetLines().IsEmpty());
		CHECK(Read.bEnabled != FTracingBootConfig().bEnabled);
		CHECK(Read.bInstallInEditor == bInEditor);
		CHECK(Read.bInstallInCommandlets == !bInEditor);
		for (const FBootKey& BootKey : BootKeys)
		{
			CAPTURE(BootKey.Key);
			CHECK(BootKey.Read(Read) == FCString::Atod(BootKey.Value));
		}
	}
	// Last set, first restored.
	while (!Restores.IsEmpty())
	{
		Restores.Pop();
	}
	CHECK(IsSameBootConfig(ReadTracingBootConfig(), FTracingBootConfig()));
}

TEST_CASE("Boot config - an ini's [ConsoleVariables] applies its boot keys and no other key", "[OnlineTracing][BootConfig]")
{
	if (!GetKeysSetOutside().IsEmpty())
	{
		SKIP("Something other than the defaults set a key, such as the machine's ini or the command line.");
	}
	IConsoleVariable* const MaxLiveSpans = IConsoleManager::Get().FindConsoleVariable(TEXT("OnlineTracing.MaxLiveSpans"));
	REQUIRE(MaxLiveSpans != nullptr);
	const TCHAR* const OtherKey = TEXT("OnlineTracingTest.NotABootKey");
	REQUIRE_FALSE(HoldsConsoleObject(OtherKey));
	{
		// A config of the test's own; this program loads none.
		FConfigCacheIni TestConfig(EConfigCacheType::Temporary);
		const FString Ini = TEXT("OnlineTracingTestBoot.ini");
		TestConfig.Add(Ini, FConfigFile());
		TestConfig.SetString(TEXT("ConsoleVariables"), TEXT("onlinetracing.maxlivespans"), TEXT("512"), Ini);
		TestConfig.SetString(TEXT("ConsoleVariables"), OtherKey, TEXT("1"), Ini);
		TGuardValue<FConfigCacheIni*> ConfigGuard(GConfig, &TestConfig);
		FScopedBootVariable Restore(*MaxLiveSpans);
		ApplyTracingBootSettingsFromIni(Ini);
		CHECK(MaxLiveSpans->GetInt() == 512);
		CHECK((MaxLiveSpans->GetFlags() & ECVF_SetByMask) == ECVF_SetBySystemSettingsIni);
		CHECK(ReadTracingBootConfig().MaxLiveSpans == 512);
		CHECK_FALSE(HoldsConsoleObject(OtherKey));
	}
	CHECK(MaxLiveSpans->GetInt() == 2048);
	CHECK(IsSetOnlyByConstructor(*MaxLiveSpans));
}
} // UE::Online::Trace
