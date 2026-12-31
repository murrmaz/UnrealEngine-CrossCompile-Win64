// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "LogTestUtils.h"
#include "Logging/StructuredLog.h"
#include "Math/NumericLimits.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"
#include "CountingMalloc.h"
#include "Misc/ScopeExit.h"

// Run with [B6]: the bytes fixed at boot, one total against the 2 MiB and 4 MiB budgets, printed, not timed. The
// installer's memory stat and LLM tag compile to nothing here, so they are not tested.

namespace UE::Online::Trace
{

namespace
{
	constexpr SIZE_T TwoMebibytes = 2 * 1024 * 1024;
	constexpr SIZE_T FourMebibytes = 4 * 1024 * 1024;

	/**
	 * Logs the bytes against both budgets, and the capped bytes against the installer's cap; returns the capped bytes.
	 */
	SIZE_T LogBootBytes(const TCHAR* const Label, TestUtils::FScopedTracingInstall& Install)
	{
		FTracingProvider& Provider = Install.GetInstalledProvider();
		const SIZE_T Pool = FTracingProviderTestAccess::GetPool(Provider).GetFixedBytes();
		const SIZE_T Registry = Install.Host.Registry.Get().GetAllocatedBytes();
		const SIZE_T Ring = Provider.GetRingBytes();
		const SIZE_T Exporter = Provider.GetLogExporterBytes();
		const SIZE_T Capped = Provider.GetFixedBytes() + Registry;
		// The process host's stack, which the module makes the drainer's thread with; the test host makes none.
		const uint32 DrainerStackBytes = FTracingProcessHost().GetDrainerStackBytes();
		const SIZE_T Beside = Provider.GetCounterBytes() + Provider.GetStatsBytes() + Provider.GetRedactorBytes() + DrainerStackBytes;
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b6_boot_bytes", "Case=[{case}], MaxLiveSpans=[{max_live_spans}], PoolAndDrainBytes=[{pool}], RegistryBytes=[{registry}], RingBytes=[{ring}], LogExporterBytes=[{exporter}], CappedBytes=[{capped}], CounterBytes=[{counters}], StatsBytes=[{stats}], RedactorBytes=[{redactor}], DrainerStackBytes=[{stack}], BesideBytes=[{beside}], ReportedBytes=[{reported}]",
			Label, Provider.GetBootConfig().MaxLiveSpans, static_cast<uint64>(Pool), static_cast<uint64>(Registry), static_cast<uint64>(Ring), static_cast<uint64>(Exporter),
			static_cast<uint64>(Capped), static_cast<uint64>(Provider.GetCounterBytes()), static_cast<uint64>(Provider.GetStatsBytes()), static_cast<uint64>(Provider.GetRedactorBytes()),
			DrainerStackBytes, static_cast<uint64>(Beside), static_cast<uint64>(Capped + Beside));
		// Its own line: the framing and these would pass the fields one line takes.
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b6_total_fit", "Case=[{case}], ReportedBytes=[{reported}], ReportedWithin2MiB=[{within_2mib}], ReportedWithin4MiB=[{within_4mib}]", Label,
			static_cast<uint64>(Capped + Beside), Capped + Beside <= TwoMebibytes, Capped + Beside <= FourMebibytes);
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b6_cap_check", "Case=[{case}], CappedBytes=[{capped}], CapBytes=[{cap}], WithinCap=[{within}]", Label, static_cast<uint64>(Capped),
			static_cast<uint64>(FTracingInstallerTestAccess::GetMaxFixedBootBytes()), Capped <= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
		return Capped;
	}
}

TEST_CASE("Bytes - B6: at the defaults the capped bytes, the ring included, fit the 4 MiB cap, and the total is printed against 2 MiB and 4 MiB", "[OnlineTracing][Bytes][B6]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig = FTracingBootConfig();
	Install.Host.BootConfig.bEnabled = true;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	const SIZE_T Capped = LogBootBytes(TEXT("defaults"), Install);
	CHECK(Provider.GetBootConfig().MaxLiveSpans == FTracingBootConfig().MaxLiveSpans);
	CHECK(Capped <= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
	CHECK(Provider.GetFixedBytes() == FTracingProviderTestAccess::GetPool(Provider).GetFixedBytes() + Provider.GetRingBytes() + Provider.GetLogExporterBytes());
	CHECK(Provider.GetFixedBytes() == FTracingProvider::GetFixedBytes(Provider.GetBootConfig(), Provider.GetLogExporterBytes() > 0));
	// The pool and its drain's buffers at the defaults; the ring and the exporter's buffer come on top. The figure is
	// the estimate, which counts the allocator's rounding: 1,133,568 where the allocator rounds no size.
	const SIZE_T PoolBytes = FTracingProviderTestAccess::GetPool(Provider).GetFixedBytes();
	CAPTURE(UE::Private::GMalloc->GetDescriptiveName());
	CHECK(PoolBytes == FSpanPool::GetFixedBytes(FTracingBootConfig()));
	if (!TestUtils::AllocatorRounds())
	{
		CHECK(PoolBytes == 1133568);
	}
}

TEST_CASE("Bytes - B6: at the top of every range the installer's cap lowers MaxLiveSpans until the capped bytes fit, or installs nothing", "[OnlineTracing][Bytes][B6]")
{
	{
		TestUtils::FScopedWarningCapture Warnings;
		TestUtils::FScopedTracingInstall Install;
		FTracingBootConfig& Boot = Install.Host.BootConfig;
		Boot.MaxLiveSpans = FTracingBootConfig::LiveSpansRange.Max;
		Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
		Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
		Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max;
		Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
		Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
		Boot.ReplayDepthPerScope = FTracingBootConfig::ReplayDepthPerScopeRange.Max;
		Install.StartupWithTestScope();
		const SIZE_T Capped = LogBootBytes(TEXT("top of the per-span and replay ranges"), Install);
		CHECK(Capped <= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
		CHECK(Install.GetInstalledProvider().GetBootConfig().MaxLiveSpans < FTracingBootConfig::LiveSpansRange.Max);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][boot_bytes_over_budget]")) == 1);
	}
	{
		// The registry's partitions at their tops alone pass the cap: nothing is installed.
		TestUtils::FScopedWarningCapture Warnings;
		TestUtils::FScopedTracingInstall Install;
		FTracingBootConfig& Boot = Install.Host.BootConfig;
		const FTraceNamePartitionCaps Top = { FTracingBootConfig::RegistryEntriesRange.Max, FTracingBootConfig::RegistryBytesRange.Max };
		Boot.Registry.SpanNames = Top;
		Boot.Registry.EventNames = Top;
		Boot.Registry.AttributeKeys = Top;
		Boot.Registry.ErrorCodes = Top;
		Boot.Registry.ScopeNames = Top;
		Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
		Install.StartupWithTestScope();
		CHECK(Install.Installer.GetProvider() == nullptr);
		// Refused before the registry is made, so the refusal holds none of its bytes.
		CHECK_FALSE(Install.Host.Registry.IsMade());
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][registry_over_budget] RegistryBytes=")) == 1);
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b6_boot_bytes", "Case=[top of every range, the registry's included], Installed=[{installed}], RegistryBytes=[{registry}]",
			Install.Installer.GetProvider() != nullptr, static_cast<uint64>(FTraceNameRegistry::GetAllocatedBytes(Boot.Registry)));
	}
}

TEST_CASE("Bytes - a registry under the cap that leaves no room for one live span beside the largest ring disables tracing and is never made", "[OnlineTracing][Bytes][B6]")
{
	// Four partitions grown together, the scope names left at their default so the ring's size does not move, to the
	// largest step whose registry still fits the cap beside one live span and no ring.
	const FTracingBootConfig Defaults;
	const auto MakeBoot = [&Defaults](const int32 Step, const int32 ReplayBufferBytes)
	{
		FTracingBootConfig Boot;
		Boot.bEnabled = true;
		const auto Lerp = [Step](const int32 From, const int32 To)
		{
			return From + static_cast<int32>((static_cast<int64>(To - From) * Step) / 1024);
		};
		for (FTraceNamePartitionCaps* const Caps : { &Boot.Registry.SpanNames, &Boot.Registry.EventNames, &Boot.Registry.AttributeKeys, &Boot.Registry.ErrorCodes })
		{
			Caps->MaxEntries = Lerp(Caps->MaxEntries, FTracingBootConfig::RegistryEntriesRange.Max);
			Caps->MaxBytes = Lerp(Caps->MaxBytes, FTracingBootConfig::RegistryBytesRange.Max);
		}
		Boot.ReplayBufferBytes = ReplayBufferBytes;
		return Boot;
	};
	const SIZE_T MaxBytes = FTracingInstallerTestAccess::GetMaxFixedBootBytes();
	int32 Low = 0;
	int32 High = 1024;
	while (Low < High)
	{
		const int32 Middle = Low + (High - Low + 1) / 2;
		FTracingBootConfig NoRing = MakeBoot(Middle, 0);
		NoRing.MaxLiveSpans = 1;
		if (FTraceNameRegistry::GetAllocatedBytes(NoRing.Registry) + FTracingProvider::GetFixedBytes(NoRing, FTracingProviderConfig().bLogExport) <= MaxBytes)
		{
			Low = Middle;
		}
		else
		{
			High = Middle - 1;
		}
	}
	FTracingBootConfig OneSlot = MakeBoot(Low, FTracingBootConfig::ReplayBufferBytesRange.Max);
	OneSlot.MaxLiveSpans = 1;
	ApplyTracingReplayRingFloor(OneSlot);
	const SIZE_T RegistryBytes = FTraceNameRegistry::GetAllocatedBytes(OneSlot.Registry);
	CAPTURE(Low, RegistryBytes);
	REQUIRE(RegistryBytes < MaxBytes);
	REQUIRE(RegistryBytes + FTracingProvider::GetFixedBytes(OneSlot, FTracingProviderConfig().bLogExport) > MaxBytes);
	{
		TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
		TestUtils::FScopedWarningCapture Warnings;
		TestUtils::FScopedLogLines NotInstalled(TEXT("[Installer][not_installed]"));
		TestUtils::FScopedTracingInstall Install;
		Install.Host.BootConfig = MakeBoot(Low, FTracingBootConfig::ReplayBufferBytesRange.Max);
		Install.StartupWithTestScope();
		CHECK(Install.Installer.GetProvider() == nullptr);
		CHECK_FALSE(Install.Host.Registry.IsMade());
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][registry_over_budget]")) == 0);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][boot_bytes_over_budget]")) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("DisablesTracing=[true]")) == 1);
		const TArray<FString> Lines = NotInstalled.CopyLines();
		REQUIRE(Lines.Num() == 1);
		CHECK(Lines[0].Contains(TEXT("Reason=[FixedBootBytes]")));
	}
	{
		// Without the ring the same registry leaves room for live spans, fewer than asked for.
		TestUtils::FScopedWarningCapture Warnings;
		TestUtils::FScopedTracingInstall Install;
		Install.Host.BootConfig = MakeBoot(Low, 0);
		Install.StartupWithTestScope();
		REQUIRE(Install.Installer.GetProvider() != nullptr);
		CHECK(Install.GetInstalledProvider().GetBootConfig().MaxLiveSpans > 0);
	}
}

TEST_CASE("Bytes - the pool's, the ring's and the exporter's fixed-byte estimates equal what they allocate, at the defaults and at the top of every range", "[OnlineTracing][Bytes][B6]")
{
	struct FCase
	{
		const TCHAR* Label;
		void (*Edit)(FTracingBootConfig&);
	};
	const FCase Cases[] =
	{
		{ TEXT("defaults"), [](FTracingBootConfig&) {} },
		{ TEXT("MaxLiveSpans"), [](FTracingBootConfig& Boot) { Boot.MaxLiveSpans = FTracingBootConfig::LiveSpansRange.Max; } },
		{ TEXT("MaxAttributesPerSpan"), [](FTracingBootConfig& Boot) { Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max; } },
		{ TEXT("MaxEventsPerSpan"), [](FTracingBootConfig& Boot) { Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max; } },
		{ TEXT("MaxAttributesPerEvent"), [](FTracingBootConfig& Boot) { Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max; } },
		{ TEXT("MaxValueBytesPerSpan"), [](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max; } },
		{ TEXT("ReplayBufferBytes"), [](FTracingBootConfig& Boot) { Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max; } },
		{ TEXT("ReplayDepthPerScope"), [](FTracingBootConfig& Boot) { Boot.ReplayDepthPerScope = FTracingBootConfig::ReplayDepthPerScopeRange.Max; } },
		{ TEXT("MaxScopeNames"), [](FTracingBootConfig& Boot)
			{
				Boot.Registry.ScopeNames = { FTracingBootConfig::RegistryEntriesRange.Max, FTracingBootConfig::RegistryBytesRange.Max };
				Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
			} },
		{ TEXT("per-span tops"), [](FTracingBootConfig& Boot)
			{
				Boot.MaxLiveSpans = 16;
				Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
				Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
				Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max;
				Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
				Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
			} },
	};
	// As this host's allocator sizes arrays, and as one that rounds every size up to 256 bytes, as binned allocators
	// do.
	for (const SIZE_T Quantum : { SIZE_T(0), SIZE_T(256) })
	for (const FCase& Case : Cases)
	{
		CAPTURE(Quantum, Case.Label);
#if !PLATFORM_USES_FIXED_GMalloc_CLASS
		TestUtils::FCountingMalloc::SetQuantum(Quantum);
		ON_SCOPE_EXIT
		{
			TestUtils::FCountingMalloc::SetQuantum(0);
		};
#else
		if (Quantum > 0)
		{
			continue;
		}
#endif
		FTracingBootConfig Boot;
		Case.Edit(Boot);
		FTraceNameRegistryHolder Registry;
		REQUIRE(Registry.Configure(Boot.Registry));
		const FTracingRedactor Redactor(Registry.Get(), /*bInDropPiiFromLog*/ false);
		const FSpanPool Pool(Boot, Registry.Get(), Redactor);
		FTracingCounters Counters(Boot.Registry.ScopeNames.MaxEntries + 1);
		const int32 NumRingEntries = FTracingReplayRing::GetNumEntries(Boot);
		const SIZE_T RingAllocated = NumRingEntries > 0 ? FTracingReplayRing(Boot, Counters, [](FTracingNetModeTable&) {}).GetBytes() : 0;
		const FTracingLogExporter Exporter(Boot, Registry.Get(), Counters, {}, nullptr, nullptr);
		const SIZE_T PoolEstimate = FSpanPool::GetFixedBytes(Boot);
		const SIZE_T RingEstimate = FTracingReplayRing::GetBytes(Boot);
		const SIZE_T ExporterEstimate = FTracingLogExporter::GetBytes(Boot, Counters.GetNumScopeIds());
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "fixed_bytes_against_allocated", "Quantum=[{quantum}], Case=[{case}], MaxLiveSpans=[{max_live_spans}], PoolEstimate=[{pool_estimate}], PoolAllocated=[{pool_allocated}], RingEntries=[{ring_entries}], RingEstimate=[{ring_estimate}], RingAllocated=[{ring_allocated}], ExporterEstimate=[{exporter_estimate}], ExporterAllocated=[{exporter_allocated}]",
			static_cast<uint64>(Quantum), Case.Label, Boot.MaxLiveSpans, static_cast<uint64>(PoolEstimate), static_cast<uint64>(Pool.GetFixedBytes()), NumRingEntries, static_cast<uint64>(RingEstimate),
			static_cast<uint64>(RingAllocated), static_cast<uint64>(ExporterEstimate), static_cast<uint64>(Exporter.GetBytes()));
		CHECK(Pool.GetFixedBytes() == PoolEstimate);
		CHECK(RingAllocated == RingEstimate);
		CHECK(Exporter.GetBytes() == ExporterEstimate);
	}
}

TEST_CASE("Bytes - the pool's, the ring's, the exporter's and the registry's fixed bytes equal what FMemory::QuantizeSize reserves for them", "[OnlineTracing][Bytes][B6]")
{
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	SKIP("The counting proxy cannot be installed in front of a fixed allocator.");
#else
	struct FCase
	{
		const TCHAR* Label;
		void (*Edit)(FTracingBootConfig&);
	};
	const FCase Cases[] =
	{
		{ TEXT("defaults"), [](FTracingBootConfig&) {} },
		// A slot block that is no multiple of the quantum, so its rounding shows.
		{ TEXT("3 slots"), [](FTracingBootConfig& Boot) { Boot.MaxLiveSpans = 3; } },
		{ TEXT("MaxAttributesPerSpan"), [](FTracingBootConfig& Boot) { Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max; } },
		{ TEXT("MaxValueBytesPerSpan"), [](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max; } },
		{ TEXT("ReplayBufferBytes"), [](FTracingBootConfig& Boot) { Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max; } },
		{ TEXT("per-span tops, 16 slots"), [](FTracingBootConfig& Boot)
			{
				Boot.MaxLiveSpans = 16;
				Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
				Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
				Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max;
				Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
				Boot.ReplayBufferBytes = FTracingBootConfig::ReplayBufferBytesRange.Max;
			} },
	};
	// The allocator's own rounding, then bins of 16 and of 256 bytes, as binned allocators round small sizes, and pages
	// of 4 KiB, as they round large ones.
	for (const SIZE_T Quantum : { SIZE_T(0), SIZE_T(16), SIZE_T(256), SIZE_T(4096) })
	for (const FCase& Case : Cases)
	{
		CAPTURE(Quantum, Case.Label);
		TestUtils::FCountingMalloc::SetQuantum(Quantum);
		ON_SCOPE_EXIT
		{
			TestUtils::FCountingMalloc::SetQuantum(0);
		};
		FTracingBootConfig Boot;
		Case.Edit(Boot);
		int32 NumReleased = 0;
		TestUtils::FCountingMalloc::ArmReserved();
		FTraceNameRegistry Registry(Boot.Registry);
		const SIZE_T RegistryReserved = TestUtils::FCountingMalloc::DisarmReserved(NumReleased);
		CHECK(NumReleased == 0);
		const FTracingRedactor Redactor(Registry, /*bInDropPiiFromLog*/ false);
		// The pool makes its counters too, which are outside its fixed bytes: what the same counters reserve comes off.
		const int32 NumScopeIds = Registry.GetMaxEntries(ETraceNamePartition::ScopeName) + 1;
		TestUtils::FCountingMalloc::ArmReserved();
		const FTracingCounters CountersAlone(NumScopeIds);
		const SIZE_T CountersReserved = TestUtils::FCountingMalloc::DisarmReserved(NumReleased);
		CHECK(NumReleased == 0);
		TestUtils::FCountingMalloc::ArmReserved();
		const FSpanPool Pool(Boot, Registry, Redactor);
		const SIZE_T PoolReserved = TestUtils::FCountingMalloc::DisarmReserved(NumReleased) - CountersReserved;
		CHECK(NumReleased == 0);
		FTracingCounters Counters(NumScopeIds);
		TFunction<void(FTracingNetModeTable&)> CopyNetModes = [](FTracingNetModeTable&) {};
		TestUtils::FCountingMalloc::ArmReserved();
		TOptional<FTracingReplayRing> Ring;
		if (FTracingReplayRing::GetNumEntries(Boot) > 0)
		{
			Ring.Emplace(Boot, Counters, MoveTemp(CopyNetModes));
		}
		const SIZE_T RingReserved = TestUtils::FCountingMalloc::DisarmReserved(NumReleased);
		CHECK(NumReleased == 0);
		TestUtils::FCountingMalloc::ArmReserved();
		const FTracingLogExporter Exporter(Boot, Registry, Counters, {}, nullptr, nullptr);
		const SIZE_T ExporterReserved = TestUtils::FCountingMalloc::DisarmReserved(NumReleased);
		CHECK(NumReleased == 0);
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "fixed_bytes_against_reserved", "Quantum=[{quantum}], Case=[{case}], PoolEstimate=[{pool_estimate}], PoolReserved=[{pool_reserved}], RingEstimate=[{ring_estimate}], RingReserved=[{ring_reserved}], ExporterEstimate=[{exporter_estimate}], ExporterReserved=[{exporter_reserved}], RegistryBytes=[{registry_bytes}], RegistryReserved=[{registry_reserved}]",
			static_cast<uint64>(Quantum), Case.Label, static_cast<uint64>(FSpanPool::GetFixedBytes(Boot)), static_cast<uint64>(PoolReserved), static_cast<uint64>(FTracingReplayRing::GetBytes(Boot)),
			static_cast<uint64>(RingReserved), static_cast<uint64>(FTracingLogExporter::GetBytes(Boot, Counters.GetNumScopeIds())), static_cast<uint64>(ExporterReserved),
			static_cast<uint64>(Registry.GetAllocatedBytes()), static_cast<uint64>(RegistryReserved));
		CHECK(FSpanPool::GetFixedBytes(Boot) == PoolReserved);
		CHECK(Pool.GetFixedBytes() == PoolReserved);
		CHECK(FTracingReplayRing::GetBytes(Boot) == RingReserved);
		CHECK(FTracingLogExporter::GetBytes(Boot, Counters.GetNumScopeIds()) == ExporterReserved);
		CHECK(Exporter.GetBytes() == ExporterReserved);
		CHECK(Registry.GetAllocatedBytes() == RegistryReserved);
	}
#endif
}

TEST_CASE("Bytes - the counting proxy's quantum rounds a size once, whatever the allocator rounds, and allocates the rounded size", "[OnlineTracing][Bytes]")
{
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	SKIP("The counting proxy cannot be installed in front of a fixed allocator.");
#else
	TestUtils::FCountingMalloc::SetQuantum(4096);
	ON_SCOPE_EXIT
	{
		TestUtils::FCountingMalloc::SetQuantum(0);
	};
	for (const SIZE_T Size : { SIZE_T(1), SIZE_T(496), SIZE_T(4096), SIZE_T(4097), SIZE_T(135588) })
	{
		CAPTURE(Size);
		const SIZE_T Quantized = FMemory::QuantizeSize(Size, 0);
		CHECK(Quantized == Align(Size, 4096));
		// What TArray asks for next, once it has grown to the quantized size, rounds to the same size again.
		CHECK(FMemory::QuantizeSize(Quantized, 0) == Quantized);
		void* const Block = FMemory::Malloc(Size);
		SIZE_T Allocated = 0;
		if (UE::Private::GMalloc->GetAllocationSize(Block, Allocated))
		{
			CHECK(Allocated >= Quantized);
		}
		FMemory::Free(Block);
	}
#endif
}

TEST_CASE("Bytes - the freed-block scan sees the block a growing reallocation frees, and one a reallocation to zero frees", "[OnlineTracing][Bytes][Privacy]")
{
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	SKIP("The counting proxy cannot be installed in front of a fixed allocator.");
#else
	if (!TestUtils::FCountingMalloc::CanSizeBlocks())
	{
		SKIP("This allocator gives no block's size, so a freed block cannot be scanned.");
	}
	static constexpr ANSICHAR Needle[] = "NeedleRealloc3";
	constexpr int32 NeedleLen = UE_ARRAY_COUNT(Needle) - 1;
	for (const bool bTry : { false, true })
	{
		CAPTURE(bTry);
		// Each arm stays on one interface, allocation included: FMemory for Realloc, the allocator for TryRealloc.
		void* const Block = bTry ? UE::Private::GMalloc->Malloc(32, 0) : FMemory::Malloc(32);
		FMemory::Memcpy(Block, Needle, NeedleLen);
		// No assertion runs while the scan is armed: a reporter that reports passing assertions allocates and frees for
		// each one, and the scan would count those blocks. Every figure is taken first and checked after the disarm.
		TestUtils::FCountingMalloc::ArmFreedScan(Needle, NeedleLen);
		ON_SCOPE_EXIT
		{
			TestUtils::FCountingMalloc::DisarmFreedScan();
		};
		// Far past any small bin, so the block cannot grow in place.
		void* const Grown = bTry ? UE::Private::GMalloc->TryRealloc(Block, 256 * 1024, 0) : FMemory::Realloc(Block, 256 * 1024);
		const int32 NumHitsAfterGrowth = TestUtils::FCountingMalloc::GetNumNeedleHits();
		const int32 NumScannedAfterGrowth = TestUtils::FCountingMalloc::GetNumFreedScanned();
		void* Freed = nullptr;
		if (Grown)
		{
			FMemory::Memzero(Grown, 256 * 1024);
			Freed = bTry ? UE::Private::GMalloc->TryRealloc(Grown, 0, 0) : FMemory::Realloc(Grown, 0);
		}
		TestUtils::FCountingMalloc::DisarmFreedScan();
		const int32 NumScanned = TestUtils::FCountingMalloc::GetNumFreedScanned();
		const int32 NumHits = TestUtils::FCountingMalloc::GetNumNeedleHits();
		const int32 NumUnscanned = TestUtils::FCountingMalloc::GetNumFreedUnscanned();
		if (!Grown)
		{
			// A failed reallocation keeps the original block: scrub and free it through the interface it came from.
			FMemory::Memzero(Block, 32);
			if (bTry)
			{
				UE::Private::GMalloc->Free(Block);
			}
			else
			{
				FMemory::Free(Block);
			}
		}
		REQUIRE(Grown != nullptr);
		CHECK(Freed == nullptr);
		CHECK(NumScannedAfterGrowth == 1);
		CHECK(NumHitsAfterGrowth == 1);
		CHECK(NumScanned == 2);
		CHECK(NumHits == 1);
		CHECK(NumUnscanned == 0);
	}
#endif
}

TEST_CASE("Bytes - the counting proxy's quantum rounds a size only where rounding cannot overflow", "[OnlineTracing][Bytes]")
{
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	SKIP("The counting proxy cannot be installed in front of a fixed allocator.");
#else
	TestUtils::FCountingMalloc::Get();
	FMalloc* const Proxy = UE::Private::GMalloc;
	TestUtils::FCountingMalloc::SetQuantum(4096);
	ON_SCOPE_EXIT
	{
		TestUtils::FCountingMalloc::SetQuantum(0);
	};
	CHECK(Proxy->QuantizeSize(100, 0) == 4096);
	CHECK(Proxy->QuantizeSize(TNumericLimits<SIZE_T>::Max() - 4095, 0) == TNumericLimits<SIZE_T>::Max() - 4095);
	// Rounded up, these sizes would wrap to a small one, which an allocation would then be given: the proxy gives each
	// back as itself, without asking the wrapped allocator, whose own rounding can wrap it too. None is allocated: an
	// allocator may fail a size it cannot give as out of memory, a try included.
	for (const SIZE_T Huge : { TNumericLimits<SIZE_T>::Max() - 4094, TNumericLimits<SIZE_T>::Max() - 8, TNumericLimits<SIZE_T>::Max() })
	{
		CAPTURE(Huge);
		CHECK(Proxy->QuantizeSize(Huge, 0) == Huge);
	}
#endif
}

} // UE::Online::Trace
