// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TraceSession.h"
#include "InsightsAnalyzer.h"
#include "CpuEditableProvider.h"
#include "CounterProvider.h"
#include "GpuEditableProvider.h"
#include "InsightsLogAnalyzer.h"
#include "RegionAnalyzer.h"
#include "SnapshotMetrics.h"
#include "Aggregation.h"
#include "McpProgress.h"
#include "UnrealInsightsMCP.h"

#include "Algo/BinarySearch.h"
#include "Algo/IsSorted.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "Tasks/Task.h"
#include "Templates/Function.h"
#include "Templates/UnrealTemplate.h"

#include "Trace/Analysis.h"
#include "Trace/Analyzer.h"
#include "Trace/DataStream.h"

#include "TraceServices/AnalyzerFactories.h"

#include "TraceServices/ITraceServicesModule.h"
#include "TraceServices/AnalysisService.h"
#include "TraceServices/ModuleService.h"
#include "Modules/ModuleManager.h"

#include "TraceServices/Model/AllocationsProvider.h"
#include "TraceServices/Model/Callstack.h"
#include "TraceServices/Model/MetadataProvider.h"
#include "TraceServices/Model/Modules.h"
#include "TraceServices/Model/Definitions.h"
#include "TraceServices/Model/Strings.h"

#include "TraceServices/Model/LoadTimeProfiler.h"
#include "TraceServices/Containers/Tables.h"

#include "TraceServices/Model/AnalysisSession.h"
#include "TraceServices/Model/NetProfiler.h"
#include "TraceServices/Model/TimingProfiler.h"
#include "TraceServices/Model/ObjectProvider.h"
#include "TraceServices/Model/Metrics.h"

#include <limits>

// HasAllocationEvents() asserts when called outside a read scope of the provider.
static bool HasAllocationEvents(const TraceServices::IAllocationsProvider& Provider)
{
	TraceServices::FProviderReadScopeLock ProviderReadScope(Provider);
	return Provider.HasAllocationEvents();
}

namespace
{
	// Pass-1 analyzer that tells whether the trace holds any event: it leaves the analysis at the first one, so it costs
	// nothing more. A trace cut short inside its first event has a header and no event. It reads the "$Trace" events
	// only, as every trace starts with one ($Trace.NewTrace): the engine keeps a retired analyzer's routes, so a route to
	// every event would make each later event of a kind no other analyzer reads go through them.
	struct FTraceEventProbe : public UE::Trace::IAnalyzer
	{
		bool bHasEvent = false;

		virtual void OnAnalysisBegin(const FOnAnalysisContext& Context) override
		{
			Context.InterfaceBuilder.RouteLoggerEvents(0, "$Trace");
		}

		virtual bool OnEvent(uint16 /*RouteId*/, EStyle /*Style*/, const FOnEventContext& /*Context*/) override
		{
			bHasEvent = true;
			return false;
		}
	};

	// Pass-1 analyzer that only counts VerseVM sampling events (both logger names the official
	// FVerseAnalyzer routes), so a trace opened without include_verse can still say it has Verse data.
	// Decoding is left to the official pass: counting costs one routed callback per sample.
	struct FVerseSampleCounter : public UE::Trace::IAnalyzer
	{
		uint64 SampleCount = 0;

		virtual void OnAnalysisBegin(const FOnAnalysisContext& Context) override
		{
			FInterfaceBuilder& Builder = Context.InterfaceBuilder;
			Builder.RouteEvent(0, "Verse", "BytecodeSample");
			Builder.RouteEvent(0, "Verse", "NativeSample");
			Builder.RouteEvent(0, "VerseVMSampler", "SampleEvent");
			Builder.RouteEvent(0, "VerseVMSampler", "NativeSampleEvent");
		}

		virtual bool OnEvent(uint16 /*RouteId*/, EStyle /*Style*/, const FOnEventContext& /*Context*/) override
		{
			++SampleCount;
			return true;
		}
	};

	// Pass-1 analyzer that keeps the names of the trace's threads, for the frame tools' thread argument. The analysis
	// engine passes thread info to every analyzer, but retires one that routes no event, so it routes
	// $Trace.ThreadInfo, a few important events.
	struct FThreadNameRecorder : public UE::Trace::IAnalyzer
	{
		explicit FThreadNameRecorder(TMap<uint32, FString>& InThreadNames)
			: ThreadNames(InThreadNames)
		{
		}

		virtual void OnAnalysisBegin(const FOnAnalysisContext& Context) override
		{
			Context.InterfaceBuilder.RouteEvent(0, "$Trace", "ThreadInfo");
		}

		virtual bool OnEvent(uint16 /*RouteId*/, EStyle /*Style*/, const FOnEventContext& /*Context*/) override
		{
			return true;
		}

		virtual void OnThreadInfo(const FThreadInfo& ThreadInfo) override
		{
			const ANSICHAR* Name = ThreadInfo.GetName();
			if (Name && *Name)
			{
				ThreadNames.Add(ThreadInfo.GetId(), FString(Name));
			}
		}

		TMap<uint32, FString>& ThreadNames;
	};

	/**
	 * The trace file, read for one of trace_open's analysis passes. Reports the bytes read to the request's progress
	 * (FMcpProgress) as the analysis thread reads them, as "Analysis pass 1 of 2: 412 MB of 1.0 GB read"; the passes make
	 * one total, so that the progress only grows.
	 */
	class FProgressFileStream final : public UE::Trace::IInDataStream
	{
	public:
		/** InFileBytes: the file's size when the load began, each pass's share of the total; Progress may be null. */
		FProgressFileStream(const TSharedPtr<FMcpProgress>& InProgress, int32 InPass, int32 InNumPasses, uint64 InFileBytes)
			: Progress(InFileBytes > 0 ? InProgress : TSharedPtr<FMcpProgress>())
			, Pass(InPass)
			, NumPasses(InNumPasses)
			, FileBytes(InFileBytes)
		{
		}

		bool Open(const TCHAR* Path, bool bAllowWrite)
		{
			if (!File.Open(Path, bAllowWrite))
			{
				return false;
			}
			// The pass reads the file up to the size it has now (FFileDataStream): a trace still being written may have
			// grown since the load began.
			PassBytes = static_cast<uint64>(FMath::Max<int64>(0, IFileManager::Get().FileSize(Path)));
			return true;
		}

		virtual int32 Read(void* Data, uint32 Size) override
		{
			const int32 BytesRead = File.Read(Data, Size);
			if (BytesRead > 0 && Progress.IsValid() && PassBytes > 0)
			{
				BytesReadInPass = FMath::Min(BytesReadInPass + static_cast<uint64>(BytesRead), PassBytes);
				// The pass's share of the total, FileBytes, however much the file grew.
				const uint64 PassProgress = PassBytes == FileBytes ? BytesReadInPass : static_cast<uint64>(
					static_cast<double>(BytesReadInPass) / static_cast<double>(PassBytes) * static_cast<double>(FileBytes));
				Progress->Report(static_cast<double>(static_cast<uint64>(Pass - 1) * FileBytes + PassProgress),
					static_cast<double>(static_cast<uint64>(NumPasses) * FileBytes), [this]()
					{
						return FString::Printf(TEXT("Analysis pass %d of %d: %s of %s read"), Pass, NumPasses,
							*FormatProgressBytes(BytesReadInPass), *FormatProgressBytes(PassBytes));
					});
			}
			return BytesRead;
		}

		virtual void Close() override
		{
			File.Close();
		}

	private:
		UE::Trace::FFileDataStream File;
		const TSharedPtr<FMcpProgress> Progress;
		const int32 Pass;
		const int32 NumPasses;
		const uint64 FileBytes;
		/** The file's size when the pass opened it. */
		uint64 PassBytes = 0;
		uint64 BytesReadInPass = 0;
	};

	/** Reports the allocations a memory query has scanned so far to the request's progress (FMcpProgress). */
	void ReportMemoryQueryProgress(uint64 ScannedCount)
	{
		FMcpProgressScope::Report(static_cast<double>(ScannedCount), 0.0, [ScannedCount]()
		{
			return ScannedCount >= 1000000
				? FString::Printf(TEXT("Memory query: %.1f million allocations scanned"), ScannedCount / 1e6)
				: FString::Printf(TEXT("Memory query: %llu allocations scanned"), static_cast<unsigned long long>(ScannedCount));
		});
	}
}

FString FInsightsTraceSession::LoadTrace(const FString& FilePath, bool bIncludeMemory, bool bIncludeAssetLoading, bool bIncludeNet, bool bIncludeCsvFrames, bool bIncludeObjects, bool bIncludeVerse, bool bIncludeGpu)
{
	bMemoryModeEnabled = bIncludeMemory;
	bAssetLoadingModeEnabled = bIncludeAssetLoading;
	bNetModeEnabled = bIncludeNet;
	bCsvFramesModeEnabled = bIncludeCsvFrames;
	bObjectsModeEnabled = bIncludeObjects;
	bVerseModeEnabled = bIncludeVerse;
	bGpuModeEnabled = bIncludeGpu;
	AnalysisMessages.Reset();

	// The time of the last timestamped event, from the analysis sessions of both passes.
	double SessionDurationSeconds = 0.0;

	const bool bOfficialPass = bIncludeMemory || bIncludeAssetLoading || bIncludeNet || bIncludeObjects || bIncludeVerse;
	const int32 NumPasses = bOfficialPass ? 2 : 1;
	const TSharedPtr<FMcpProgress> Progress = FMcpProgressScope::GetCurrent();
	const uint64 FileBytes = static_cast<uint64>(FMath::Max<int64>(0, IFileManager::Get().FileSize(*FilePath)));

	// Pass 1 (always): custom analyzers populate our own structures; every non-memory tool reads them.
	{
		FProgressFileStream DataStream(Progress, 1, NumPasses, FileBytes);
		if (!DataStream.Open(*FilePath, /*bAllowWrite*/ false))
		{
			return FString::Printf(TEXT("Failed to open trace file: %s"), *FilePath);
		}

		UE::Trace::FAnalysisContext AnalysisContext;

		// The Stats-channel counters (InsightsAnalyzer) and the Counters-channel ones (CounterProvider) share the counter
		// maps, so they take their ids from the provider.
		TraceAnalysisCore::FCounterProvider CounterProvider(TraceAnalysisCore::ERetentionPolicy::RetainInSession);
		CounterProvider.CounterInfoMap = &CounterInfoMap;
		CounterProvider.CounterSamples = &CounterSamples;
		FInsightsAnalyzer InsightsAnalyzer(SessionMetadata, FrameData, CounterInfoMap, CounterSamples, CounterProvider);
		AnalysisContext.AddAnalyzer(InsightsAnalyzer);

		TSharedPtr<TraceServices::IAnalysisSession> LocalAnalysisSession =
			TraceServices::CreateAnalysisSession(0, nullptr, TUniquePtr<UE::Trace::IInDataStream>(nullptr));

		TraceAnalysisCore::FCpuEditableProvider CpuProvider(TraceAnalysisCore::ERetentionPolicy::RetainInSession);
		CpuProvider.TimerInfoMap = &TimerInfoMap;
		CpuProvider.ScopeEvents = &ScopeEvents;

		// Not interned in LocalAnalysisSession, so the sequence outlives it with no copy step.
		if (bIncludeCsvFrames)
		{
			CpuProvider.CsvFrameNumbers = &CsvFrameNumbers;
		}
		TSharedPtr<UE::Trace::IAnalyzer> CpuAnalyzer =
			TraceServices::CreateCpuProfilerAnalyzer(*LocalAnalysisSession, CpuProvider, CpuProvider);
		AnalysisContext.AddAnalyzer(*CpuAnalyzer);

		TSharedPtr<UE::Trace::IAnalyzer> CsvAnalyzer =
			TraceServices::CreateCsvProfilerMinTraceAnalyzer(*LocalAnalysisSession, CpuProvider, CpuProvider);
		AnalysisContext.AddAnalyzer(*CsvAnalyzer);

		TSharedPtr<UE::Trace::IAnalyzer> CounterAnalyzer =
			TraceServices::CreateCountersAnalyzer(*LocalAnalysisSession, CounterProvider);
		AnalysisContext.AddAnalyzer(*CounterAnalyzer);

		// Opt-in: the GPU analyzer also writes the per-queue draw and primitive counters, so they exist only in this mode.
		TUniquePtr<TraceAnalysisCore::FGpuEditableProvider> GpuProvider;
		TSharedPtr<UE::Trace::IAnalyzer> GpuAnalyzer;
		if (bIncludeGpu)
		{
			GpuProvider = MakeUnique<TraceAnalysisCore::FGpuEditableProvider>(*LocalAnalysisSession, GpuData);
			GpuAnalyzer = TraceServices::CreateGpuProfilerAnalyzer(*LocalAnalysisSession, *GpuProvider, CounterProvider);
			AnalysisContext.AddAnalyzer(*GpuAnalyzer);
		}

		FInsightsLogAnalyzer LogAnalyzer(LogMessages);
		AnalysisContext.AddAnalyzer(LogAnalyzer);

		// Always on rather than opt-in: region routing is 4 Misc events, so the cost is negligible.
		TraceServices::FRegionProvider RegionProvider(*LocalAnalysisSession);
		FRegionAnalyzer RegionAnalyzer(*LocalAnalysisSession, RegionProvider);
		AnalysisContext.AddAnalyzer(RegionAnalyzer);

		// Always on: counts Verse samples so trace_open / trace_overview can flag them.
		FVerseSampleCounter VerseCounter;
		AnalysisContext.AddAnalyzer(VerseCounter);

		FTraceEventProbe EventProbe;
		AnalysisContext.AddAnalyzer(EventProbe);

		FThreadNameRecorder ThreadNameRecorder(ThreadNames);
		AnalysisContext.AddAnalyzer(ThreadNameRecorder);

		// The analysis engine reports a corrupt or unsupported stream only through this delegate, on the analysis thread;
		// the messages are read once Wait has returned. Warnings too, as Insights shows them: the engine stops at some
		// (an event of an unknown uid), and warns of data it could not read at the end of the analysis.
		AnalysisContext.SetMessageDelegate(UE::Trace::FMessageDelegate::CreateLambda(
			[this](UE::Trace::EAnalysisMessageSeverity Severity, FStringView Message)
			{
				// The first few, each once: a corrupt trace can report one per damaged event.
				if (Severity == UE::Trace::EAnalysisMessageSeverity::Info || AnalysisMessages.Num() >= 8)
				{
					return;
				}
				FString Text(Message);
				if (!AnalysisMessages.ContainsByPredicate(
						[&Text](const FAnalysisMessage& Known) { return Known.Text.Equals(Text, ESearchCase::CaseSensitive); }))
				{
					AnalysisMessages.Add({ MoveTemp(Text), Severity == UE::Trace::EAnalysisMessageSeverity::Error });
				}
			}));

		UE_LOGF(LogInsightsMCP, Log, "Processing trace file (timing/counters/logs/frames): %ls", *FilePath);
		AnalysisContext.Process(DataStream).Wait();
		VerseSamplesInTrace = VerseCounter.SampleCount;
		for (const FAnalysisMessage& AnalysisMessage : AnalysisMessages)
		{
			UE_LOGF(LogInsightsMCP, Warning, "Trace analysis %ls in %ls: %ls",
				AnalysisMessage.bIsError ? TEXT("error") : TEXT("warning"), *FilePath, *AnalysisMessage.Text);
		}
		if (!EventProbe.bHasEvent)
		{
			// The first error says most; a warning, if there is no error.
			const FAnalysisMessage* Reason = AnalysisMessages.FindByPredicate(
				[](const FAnalysisMessage& AnalysisMessage) { return AnalysisMessage.bIsError; });
			if (!Reason && !AnalysisMessages.IsEmpty())
			{
				Reason = &AnalysisMessages[0];
			}
			return FString::Printf(TEXT("The trace holds no event (%s): %s"),
				Reason ? *Reason->Text : TEXT("it ends before its first event is complete"), *FilePath);
		}

		// Scopes with metadata were retained under their raw ~MetadataId; resolve them now that every
		// metadata event has been analyzed.
		CpuProvider.ResolveRetainedMetadataTimerIds();
		CpuProvider.GetRetainedScopeCounts(ThreadScopeCounts);

		if (GpuProvider)
		{
			GpuProvider->Finalize();
		}

		{
			TraceServices::FAnalysisSessionReadScope SessionReadScope(*LocalAnalysisSession);
			SessionDurationSeconds = LocalAnalysisSession->GetDurationSeconds();
		}

		// Copy out before LocalAnalysisSession, which interns the region name strings, goes out of
		// scope. Enumeration order and the open-region -1.0 mapping must match the CLI's.
		{
			RegionProvider.BeginRead();
			const TraceServices::IRegionTimeline& Timeline = RegionProvider.GetDefaultTimeline();
			Timeline.EnumerateLanes(
				[this](const TraceServices::FRegionLane& Lane, const int32 /*Depth*/)
				{
					Lane.EnumerateRegions(0.0, std::numeric_limits<double>::max(),
						[this](const TraceServices::FTimeRegion& Region) -> bool
						{
							const TCHAR* Name = Region.Timer ? Region.Timer->Name : nullptr;
							if (!Name || !*Name)
							{
								return true;
							}

							const bool bOpen = !FMath::IsFinite(Region.EndTime) || Region.EndTime >= 1e29;

							FRegionRecord& Record = Regions.AddDefaulted_GetRef();
							Record.Name = Name;
							Record.BeginTime = Region.BeginTime;
							Record.EndTime = bOpen ? -1.0 : Region.EndTime;
							return true;
						});
				});
			RegionProvider.EndRead();
		}
	}

	// Pass 2 (memory and/or asset-loading mode): the official TraceServices analysis
	// service runs the requested analyzer modules. We keep the resulting session and the
	// memory/asset-loading tools query it directly via the public Read*Provider() helpers.
	// Public API only -- no private analyzer headers. A single Analyze() covers both
	// modules, so both providers read from one official session.
	//
	// Symbol resolution (FSymslibResolver: pdb + dwarf, cross-platform) needs GConfig and
	// the task graph, both initialized in main (see UnrealInsightsMCP.cpp).
	if (bOfficialPass)
	{
		ITraceServicesModule& TraceServicesModule =
			FModuleManager::LoadModuleChecked<ITraceServicesModule>("TraceServices");

		TSharedPtr<TraceServices::IModuleService> ModuleService = TraceServicesModule.GetModuleService();
		// SetModuleEnabled is additive per module. Enable exactly the modules requested:
		// MemoryModule registers Allocations/Callstacks/Module/Metadata; LoadTimeProfiler
		// registers the async-loading Requests/Packages/Exports providers; NetProfilerModule
		// registers the NetTrace analyzer + NetProfiler provider. Passing the flag directly
		// disables unrequested modules (memory analysis is expensive -- skip it for, e.g., a
		// net-only open). The TimingProfiler module, whose FVerseAnalyzer fills the Verse timeline
		// the trace-verse tools read, is enabled by default (IModule::ShouldBeEnabledByDefault) and
		// is left alone: it already runs in every official pass, and pass 1 covers CPU timing for
		// the modes that never reach this point.
		ModuleService->SetModuleEnabled(FName("TraceModule_Memory"), bIncludeMemory);
		ModuleService->SetModuleEnabled(FName("TraceModule_LoadTimeProfiler"), bIncludeAssetLoading);
		ModuleService->SetModuleEnabled(FName("TraceModule_NetProfiler"), bIncludeNet);
		ModuleService->SetModuleEnabled(FName("TraceModule_Object"), bIncludeObjects);

		TSharedPtr<TraceServices::IAnalysisService> AnalysisService = TraceServicesModule.GetAnalysisService();

		UE_LOGF(LogInsightsMCP, Log, "Processing trace file (official analysis pass; memory=%d asset_loading=%d net=%d verse=%d): %ls",
			bIncludeMemory ? 1 : 0, bIncludeAssetLoading ? 1 : 0, bIncludeNet ? 1 : 0, bIncludeVerse ? 1 : 0, *FilePath);
		// What AnalysisService->Analyze(*FilePath) does, opening the file as it does (other processes may write it), through
		// a stream that reports the progress. The session keeps the stream; it closes the file once the analysis ends.
		TSharedPtr<const TraceServices::IAnalysisSession> Session;
		TUniquePtr<FProgressFileStream> OfficialStream = MakeUnique<FProgressFileStream>(Progress, 2, NumPasses, FileBytes);
		if (OfficialStream->Open(*FilePath, /*bAllowWrite*/ true))
		{
			Session = AnalysisService->StartAnalysis(~0u, *FilePath, MoveTemp(OfficialStream));
			if (Session.IsValid())
			{
				Session->Wait();
			}
		}

		if (!Session.IsValid())
		{
			return FString::Printf(TEXT("Failed to run official analysis pass on trace file: %s"), *FilePath);
		}

		AnalysisSession = Session;

		// The official pass runs every default analyzer, so it can see events that pass 1 skips.
		{
			TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
			SessionDurationSeconds = FMath::Max(SessionDurationSeconds, AnalysisSession->GetDurationSeconds());
		}

		if (bIncludeMemory)
		{
			const TraceServices::IAllocationsProvider* AllocProvider =
				TraceServices::ReadAllocationsProvider(*AnalysisSession);
			bHasMemoryData = (AllocProvider != nullptr) && HasAllocationEvents(*AllocProvider);
		}

		if (bIncludeAssetLoading)
		{
			// The provider is non-null whenever the LoadTimeProfiler module ran, even for a
			// trace captured without the loadtime channel. GetTimelineCount() > 0 confirms the
			// trace actually carried asset-load events (mirrors the memory path's
			// HasAllocationEvents() check).
			const TraceServices::ILoadTimeProfilerProvider* LoadTimeProvider =
				TraceServices::ReadLoadTimeProfilerProvider(*AnalysisSession);
			bHasAssetLoadingData = (LoadTimeProvider != nullptr) && (LoadTimeProvider->GetTimelineCount() > 0);
		}

		if (bIncludeObjects)
		{
			TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
			if (const TraceServices::IObjectProvider* ObjectProvider =
					TraceServices::ReadObjectProvider(*AnalysisSession))
			{
				ObjectProvider->BeginRead();

				const TraceServices::IMetricsProvider* MetricsProvider = TraceServices::ReadMetricsProvider(*AnalysisSession);
				if (MetricsProvider)
				{
					MetricsProvider->BeginRead();
				}

				TMap<FString, FObjectClassAggregate> ClassAggregates;

				ObjectOverview.SnapshotCount = ObjectProvider->GetNumSnapshots();
				ObjectProvider->EnumerateSnapshots(
					[this, ObjectProvider, MetricsProvider, &ClassAggregates]
					(const TraceServices::IObjectSnapshot& Snapshot)
					{
						ObjectSnapshotMetrics.Add(UE::InsightsMCP::CaptureSnapshotMetrics(Snapshot, MetricsProvider));

						ObjectOverview.ObjectCount += Snapshot.GetObjectCount();
						ObjectOverview.ReferenceCount += Snapshot.GetNumReferences();
						ObjectOverview.TracedObjectArrayNum = Snapshot.GetTracedObjectArrayNum();
						ObjectOverview.bHasTotalMemorySizes |= Snapshot.HasTotalMemorySizes();
						ObjectOverview.bHasTracedTotalMemorySizes |= Snapshot.HasTracedTotalMemorySizes();
						ObjectOverview.OuterMissingObjectCount += Snapshot.GetOuterMissingObjectCount();
						ObjectOverview.OuterMissingSystemMemoryBytes += Snapshot.GetOuterMissingSystemMemoryBytes();
						ObjectOverview.OuterMissingVideoMemoryBytes += Snapshot.GetOuterMissingVideoMemoryBytes();
						ObjectOverview.SnapshotTime = Snapshot.GetStartTime();
						if (Snapshot.HasTracedTotalMemorySizes())
						{
							constexpr int32 MaxTotalsCheckClasses = 10;
							ObjectTotalsChecks.Add(UE::InsightsMCP::CheckObjectTotals(Snapshot, MaxTotalsCheckClasses));
						}

						TMap<uint32, FString> ClassNames;
						for (const TraceServices::FObjectInfo& Object : Snapshot.GetObjectsArray())
						{
							if (Object.Id == uint32(-1))
							{
								continue;
							}

							ObjectOverview.TotalSystemMemoryBytes += Object.SystemMemoryBytes;
							ObjectOverview.TotalVideoMemoryBytes += Object.VideoMemoryBytes;

							FString* ClassName = ClassNames.Find(Object.ClassId);
							if (!ClassName)
							{
								const TraceServices::FObjectInfo* ClassInfo = (Object.ClassId != uint32(-1))
									? ObjectProvider->GetObject(Snapshot.GetId(), Object.ClassId)
									: nullptr;

								if (ClassInfo && ClassInfo->Name)
								{
									ClassName = &ClassNames.Add(Object.ClassId, ClassInfo->Name);
								}
								else if (Object.ClassId == uint32(-1))
								{
									ClassName = &ClassNames.Add(Object.ClassId, TEXT("<no class recorded>"));
								}
								else
								{
									ClassName = &ClassNames.Add(Object.ClassId, TEXT("<class not in snapshot>"));
								}
							}

							FObjectClassAggregate& Aggregate = ClassAggregates.FindOrAdd(*ClassName);
							if (Aggregate.ClassName.IsEmpty())
							{
								Aggregate.ClassName = *ClassName;
							}
							++Aggregate.InstanceCount;
							Aggregate.SystemMemoryBytes += Object.SystemMemoryBytes;
							Aggregate.VideoMemoryBytes += Object.VideoMemoryBytes;

							if (Object.SystemMemoryBytes > 0 || Object.VideoMemoryBytes > 0)
							{
								FObjectInstance& Instance = ObjectInstances.AddDefaulted_GetRef();
								Instance.Name = Object.Name ? Object.Name : TEXT("");
								Instance.ClassName = Aggregate.ClassName;
								Instance.PackagePath = Object.PackagePath ? Object.PackagePath
									: (Object.SourcePackageName ? Object.SourcePackageName : TEXT(""));
								Instance.SystemMemoryBytes = Object.SystemMemoryBytes;
								Instance.VideoMemoryBytes = Object.VideoMemoryBytes;
								Instance.InclusiveSystemMemoryBytes = Object.TotalSystemMemoryBytes;
								Instance.InclusiveVideoMemoryBytes = Object.TotalVideoMemoryBytes;
							}
						}

						return true;
					});

				ClassAggregates.GenerateValueArray(ObjectClassAggregates);
				ObjectClassAggregates.Sort(
					[](const FObjectClassAggregate& A, const FObjectClassAggregate& B)
					{
						return A.InstanceCount > B.InstanceCount;
					});

				ObjectOverview.ClassCount = ObjectClassAggregates.Num();
				ObjectOverview.bHasObjectData = ObjectOverview.ObjectCount > 0;

				if (MetricsProvider)
				{
					MetricsProvider->EndRead();
				}
				ObjectProvider->EndRead();
			}
		}

		if (bIncludeNet)
		{
			// GetNetTraceVersion() returns 0 when the trace carries no net data.
			TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
			const TraceServices::INetProfilerProvider* NetProvider =
				TraceServices::ReadNetProfilerProvider(*AnalysisSession);
			bHasNetData = (NetProvider != nullptr) && (NetProvider->GetNetTraceVersion() != 0);
		}

		if (bIncludeVerse)
		{
			// The TimingProfiler provider exists for any trace; only a non-zero sample count
			// confirms the trace carried VerseVM sampling events (server, verse channel).
			TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
			const TraceServices::ITimingProfilerProvider* TimingProvider =
				TraceServices::ReadTimingProfilerProvider(*AnalysisSession);
			VerseSampleCount = (TimingProvider != nullptr && TimingProvider->HasVerseTiming())
				? TimingProvider->GetVerseSamplePointCount()
				: 0;
		}
	}

	UE_LOGF(LogInsightsMCP, Log, "Trace analysis complete");

	// Give the memory freed during analysis back to the OS.
	FMemory::Trim(/*bTrimThreadCaches*/ true);

	// Derive the frame range from the frame data populated by pass 1 (first and last frame start times,
	// across frame types).
	double MinTime = std::numeric_limits<double>::max();
	double MaxTime = 0.0;
	for (const TPair<uint8, TArray<double>>& Pair : FrameData.FrameStartTimes)
	{
		if (Pair.Value.Num() > 0)
		{
			MinTime = FMath::Min(MinTime, Pair.Value[0]);
			MaxTime = FMath::Max(MaxTime, Pair.Value.Last());
		}
	}
	SessionMetadata.bHasFrames = (MinTime <= MaxTime);
	SessionMetadata.FirstFrameSeconds = SessionMetadata.bHasFrames ? MinTime : 0.0;
	SessionMetadata.LastFrameSeconds = MaxTime;

	// Pass 1's frame analyzer (FInsightsAnalyzer) does not update the session duration, so the last
	// frame bounds it from below.
	SessionMetadata.TraceDurationSeconds = FMath::Max(SessionDurationSeconds, SessionMetadata.LastFrameSeconds);

	LoadedFilePath = FilePath;
	bIsLoaded = true;
	return FString();
}

TArray<FObjectClassAggregate> FInsightsTraceSession::GetObjectClassAggregates(
	int32 TopN,
	const FString& SortBy,
	const FString& NameFilter) const
{
	TArray<FObjectClassAggregate> Results;
	Results.Reserve(ObjectClassAggregates.Num());

	for (const FObjectClassAggregate& Aggregate : ObjectClassAggregates)
	{
		if (!NameFilter.IsEmpty() && !Aggregate.ClassName.Contains(NameFilter))
		{
			continue;
		}

		Results.Add(Aggregate);
	}

	if (SortBy == TEXT("system_bytes"))
	{
		Results.Sort(
			[](const FObjectClassAggregate& A, const FObjectClassAggregate& B)
			{
				return A.SystemMemoryBytes > B.SystemMemoryBytes;
			});
	}
	else if (SortBy == TEXT("video_bytes"))
	{
		Results.Sort(
			[](const FObjectClassAggregate& A, const FObjectClassAggregate& B)
			{
				return A.VideoMemoryBytes > B.VideoMemoryBytes;
			});
	}

	if (TopN > 0 && Results.Num() > TopN)
	{
		Results.SetNum(TopN);
	}

	return Results;
}

bool FInsightsTraceSession::GetObjectSnapshotMetrics(TOptional<uint32> SnapshotId, const FString& NameFilter, TArray<FObjectSnapshotMetrics>& OutSnapshots) const
{
	OutSnapshots.Reset();

	for (const FObjectSnapshotMetrics& Snapshot : ObjectSnapshotMetrics)
	{
		if (SnapshotId.IsSet() && Snapshot.SnapshotId != SnapshotId.GetValue())
		{
			continue;
		}

		FObjectSnapshotMetrics& Result = OutSnapshots.Add_GetRef(Snapshot);
		if (!NameFilter.IsEmpty())
		{
			Result.Metrics.RemoveAll(
				[&NameFilter](const FSnapshotMetric& Metric)
				{
					return !Metric.Name.Contains(NameFilter, ESearchCase::IgnoreCase);
				});
		}
	}

	return !SnapshotId.IsSet() || !OutSnapshots.IsEmpty();
}

TArray<uint32> FInsightsTraceSession::GetObjectSnapshotIds() const
{
	TArray<uint32> Ids;
	Ids.Reserve(ObjectSnapshotMetrics.Num());
	for (const FObjectSnapshotMetrics& Snapshot : ObjectSnapshotMetrics)
	{
		Ids.Add(Snapshot.SnapshotId);
	}
	return Ids;
}

TArray<FObjectInstance> FInsightsTraceSession::GetObjectInstances(
	int32 TopN,
	const FString& SortBy,
	const FString& ClassFilter,
	const FString& NameFilter) const
{
	TArray<FObjectInstance> Results;
	Results.Reserve(TopN > 0 && TopN < ObjectInstances.Num() / 4 ? TopN * 4 : ObjectInstances.Num());

	for (const FObjectInstance& Instance : ObjectInstances)
	{
		if (!ClassFilter.IsEmpty() && !Instance.ClassName.Contains(ClassFilter))
		{
			continue;
		}

		if (!NameFilter.IsEmpty() && !Instance.Name.Contains(NameFilter) && !Instance.PackagePath.Contains(NameFilter))
		{
			continue;
		}

		Results.Add(Instance);
	}

	if (SortBy == TEXT("video_bytes"))
	{
		Results.Sort(
			[](const FObjectInstance& A, const FObjectInstance& B)
			{
				return A.VideoMemoryBytes > B.VideoMemoryBytes;
			});
	}
	else
	{
		Results.Sort(
			[](const FObjectInstance& A, const FObjectInstance& B)
			{
				return A.SystemMemoryBytes > B.SystemMemoryBytes;
			});
	}

	if (TopN > 0 && Results.Num() > TopN)
	{
		Results.SetNum(TopN);
	}

	return Results;
}

bool FInsightsTraceSession::ReadLastObjectSnapshot(TFunctionRef<void(const TraceServices::IObjectSnapshot&)> Callback) const
{
	if (!bObjectsModeEnabled || !AnalysisSession.IsValid())
	{
		return false;
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	const TraceServices::IObjectProvider* ObjectProvider = TraceServices::ReadObjectProvider(*AnalysisSession);
	if (!ObjectProvider)
	{
		return false;
	}

	ObjectProvider->BeginRead();
	const TraceServices::IObjectSnapshot* LastSnapshot = nullptr;
	ObjectProvider->EnumerateSnapshots(
		[&LastSnapshot](const TraceServices::IObjectSnapshot& Snapshot)
		{
			LastSnapshot = &Snapshot;
			return true;
		});
	if (LastSnapshot)
	{
		Callback(*LastSnapshot);
	}
	ObjectProvider->EndRead();
	return LastSnapshot != nullptr;
}

TArray<FTimerAggregation> FInsightsTraceSession::GetTimerAggregations(
	int32 TopN,
	const FString& SortBy,
	const FString& NameFilter) const
{
	TArray<FTimerAggregation> Results;

	for (const TPair<uint32, TArray<FScopeEvent>>& Pair : ScopeEvents)
	{
		uint32 TimerId = Pair.Key;
		const TArray<FScopeEvent>& Events = Pair.Value;

		if (Events.Num() == 0)
		{
			continue;
		}

		const FTimerInfo* Info = TimerInfoMap.Find(TimerId);
		FString TimerName = Info ? Info->Name : FString::Printf(TEXT("Timer_%u"), TimerId);

		if (!NameFilter.IsEmpty() && !TimerName.Contains(NameFilter))
		{
			continue;
		}

		Results.Add(TraceAnalysisCore::AggregateTimer(TimerId, TimerName, Events));
	}

	if (SortBy == TEXT("total_exclusive"))
	{
		Results.Sort(
			[](const FTimerAggregation& A, const FTimerAggregation& B)
			{
				return A.TotalExclusiveTime > B.TotalExclusiveTime;
			});
	}
	else if (SortBy == TEXT("max_inclusive"))
	{
		Results.Sort(
			[](const FTimerAggregation& A, const FTimerAggregation& B)
			{
				return A.MaxInclusiveTime > B.MaxInclusiveTime;
			});
	}
	else if (SortBy == TEXT("avg_inclusive"))
	{
		Results.Sort(
			[](const FTimerAggregation& A, const FTimerAggregation& B)
			{
				return A.AvgInclusiveTime > B.AvgInclusiveTime;
			});
	}
	else if (SortBy == TEXT("count"))
	{
		Results.Sort(
			[](const FTimerAggregation& A, const FTimerAggregation& B)
			{
				return A.Count > B.Count;
			});
	}
	else // default: total_inclusive
	{
		Results.Sort(
			[](const FTimerAggregation& A, const FTimerAggregation& B)
			{
				return A.TotalInclusiveTime > B.TotalInclusiveTime;
			});
	}

	if (TopN > 0 && Results.Num() > TopN)
	{
		Results.SetNum(TopN);
	}

	return Results;
}

FFrameStats FInsightsTraceSession::GetFrameStats(uint8 FrameType, double HitchThresholdMs) const
{
	const TArray<double>* StartTimes = FrameData.FrameStartTimes.Find(FrameType);
	if (!StartTimes || StartTimes->Num() < 2)
	{
		return FFrameStats();
	}

	return TraceAnalysisCore::ComputeFrameStats(*StartTimes, HitchThresholdMs);
}

int32 FInsightsTraceSession::GetFrameCount(uint8 FrameType) const
{
	const TArray<double>* StartTimes = FrameData.FrameStartTimes.Find(FrameType);
	return StartTimes ? FMath::Max(StartTimes->Num() - 1, 0) : 0;
}

bool FInsightsTraceSession::GetFrameTimeWindow(
	uint8 FrameType, int32 StartFrame, int32 EndFrame,
	double& OutStartTime, double& OutEndTime) const
{
	const TArray<double>* StartTimes = FrameData.FrameStartTimes.Find(FrameType);
	if (!StartTimes || StartTimes->Num() < 2)
	{
		return false;
	}

	const int32 MaxFrameIndex = StartTimes->Num() - 2;
	if (StartFrame < 0 || EndFrame < StartFrame || EndFrame > MaxFrameIndex)
	{
		return false;
	}

	OutStartTime = (*StartTimes)[StartFrame];
	OutEndTime = (*StartTimes)[EndFrame + 1];
	return true;
}

TArray<FTimerAggregation> FInsightsTraceSession::GetTimerAggregationsInWindow(
	double WindowStart, double WindowEnd, int32 TopN, const TSet<uint32>* ThreadIds) const
{
	TArray<FTimerAggregation> Results;

	for (const TPair<uint32, TArray<FScopeEvent>>& Pair : ScopeEvents)
	{
		uint32 TimerId = Pair.Key;
		const TArray<FScopeEvent>& Events = Pair.Value;

		if (Events.Num() == 0)
		{
			continue;
		}

		const FTimerInfo* Info = TimerInfoMap.Find(TimerId);
		FString TimerName = Info ? Info->Name : FString::Printf(TEXT("Timer_%u"), TimerId);

		FTimerAggregation Agg = TraceAnalysisCore::AggregateTimerInWindow(TimerId, TimerName, Events, WindowStart, WindowEnd, ThreadIds);
		if (Agg.Count > 0)
		{
			Results.Add(MoveTemp(Agg));
		}
	}

	Results.Sort(
		[](const FTimerAggregation& A, const FTimerAggregation& B)
		{
			return A.TotalInclusiveTime > B.TotalInclusiveTime;
		});

	if (TopN > 0 && Results.Num() > TopN)
	{
		Results.SetNum(TopN);
	}

	return Results;
}

TArray<FString> FInsightsTraceSession::GetThreadNamesByScopeCount(int32 MaxNames, int32& OutTotal) const
{
	TArray<TPair<uint32, uint64>> Counts;
	for (const TPair<uint32, uint64>& Pair : ThreadScopeCounts)
	{
		Counts.Emplace(Pair.Key, Pair.Value);
	}
	Counts.Sort([](const TPair<uint32, uint64>& A, const TPair<uint32, uint64>& B)
	{
		return A.Value != B.Value ? A.Value > B.Value : A.Key < B.Key;
	});
	OutTotal = Counts.Num();

	TArray<FString> Names;
	for (const TPair<uint32, uint64>& Count : Counts)
	{
		if (Names.Num() >= MaxNames)
		{
			break;
		}
		const FString* Name = ThreadNames.Find(Count.Key);
		Names.Add(Name ? *Name : FString::Printf(TEXT("Thread_%u"), Count.Key));
	}
	return Names;
}

bool FInsightsTraceSession::SelectThreads(const FString& Thread, uint8 FrameType, FThreadSelection& Out, FString& OutError) const
{
	Out = FThreadSelection();
	if (Thread.Equals(TEXT("all"), ESearchCase::IgnoreCase))
	{
		Out.bAll = true;
		Out.Name = TEXT("all");
		return true;
	}

	// The selected names, each once, in thread id order, for the result.
	TArray<FString> Names;
	auto SelectWhere = [this, &Out, &Names](TFunctionRef<bool(const FString&)> Matches)
	{
		TArray<uint32> Ids;
		ThreadNames.GenerateKeyArray(Ids);
		Ids.Sort();
		for (const uint32 Id : Ids)
		{
			const FString& Name = ThreadNames[Id];
			if (Matches(Name))
			{
				Out.ThreadIds.Add(Id);
				Names.AddUnique(Name);
			}
		}
	};
	auto IsGameThread = [](const FString& Name) { return Name.Equals(TEXT("GameThread"), ESearchCase::IgnoreCase); };

	if (Thread.IsEmpty())
	{
		if (FrameType == 1)
		{
			SelectWhere([](const FString& Name) { return Name.StartsWith(TEXT("RenderThread"), ESearchCase::IgnoreCase); });
		}
		if (Out.ThreadIds.IsEmpty())
		{
			SelectWhere(IsGameThread);
		}
		if (Out.ThreadIds.IsEmpty())
		{
			Out.bAll = true;
			Out.Name = TEXT("all");
			return true;
		}
	}
	else
	{
		SelectWhere([&Thread](const FString& Name) { return Name.Equals(Thread, ESearchCase::IgnoreCase); });

		// Thread_<id>: a thread with CPU scopes that the trace does not name, as GetThreadNamesByScopeCount lists it.
		const TCHAR* const UnnamedPrefix = TEXT("Thread_");
		if (Out.ThreadIds.IsEmpty() && Thread.StartsWith(UnnamedPrefix, ESearchCase::IgnoreCase))
		{
			const FString IdText = Thread.RightChop(FCString::Strlen(UnnamedPrefix));
			bool bIsId = !IdText.IsEmpty() && IdText.Len() <= 10;
			for (const TCHAR Char : IdText)
			{
				bIsId = bIsId && FChar::IsDigit(Char);
			}
			const uint64 Id = bIsId ? FCString::Strtoui64(*IdText, nullptr, 10) : MAX_uint64;
			if (Id <= MAX_uint32 && ThreadScopeCounts.Contains(uint32(Id)) && !ThreadNames.Contains(uint32(Id)))
			{
				Out.ThreadIds.Add(uint32(Id));
				Names.Add(FString::Printf(TEXT("Thread_%u"), uint32(Id)));
			}
		}

		if (Out.ThreadIds.IsEmpty())
		{
			constexpr int32 MaxListed = 20;
			int32 NumThreads = 0;
			const TArray<FString> Listed = GetThreadNamesByScopeCount(MaxListed, NumThreads);
			OutError = FString::Printf(TEXT("No thread named '%s' in this trace. Its threads with CPU scopes, the most scopes first: %s%s. Pass one of them, or all for every thread."),
				*Thread, Listed.IsEmpty() ? TEXT("none") : *FString::Join(Listed, TEXT(", ")),
				NumThreads > Listed.Num() ? *FString::Printf(TEXT(" (and %d more)"), NumThreads - Listed.Num()) : TEXT(""));
			return false;
		}
	}
	Out.Name = FString::Join(Names, TEXT(", "));
	return true;
}

bool FInsightsTraceSession::FindTimerIdByName(const FString& TimerName, uint32& OutTimerId) const
{
	for (const TPair<uint32, FTimerInfo>& Pair : TimerInfoMap)
	{
		if (Pair.Value.Name == TimerName)
		{
			OutTimerId = Pair.Key;
			return true;
		}
	}
	return false;
}

FMemoryOverview FInsightsTraceSession::GetMemoryOverview() const
{
	FMemoryOverview Out;
	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		return Out;
	}

	const TraceServices::IAllocationsProvider* Provider =
		TraceServices::ReadAllocationsProvider(*AnalysisSession);
	if (!Provider || !HasAllocationEvents(*Provider))
	{
		return Out;
	}

	Out.bHasMemoryData = true;

	Provider->BeginRead();

	int32 StartIndex = 0, EndIndex = 0;
	Provider->GetTimelineIndexRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(), StartIndex, EndIndex);

	uint64 AllocSum = 0, FreeSum = 0, MaxBytes = 0;
	uint32 MaxLive = 0;
	double MaxBytesTime = 0.0;

	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::AllocEvents, StartIndex, EndIndex,
		[&](double, double, uint32 Value)
		{
			AllocSum += Value;
		});

	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::FreeEvents, StartIndex, EndIndex,
		[&](double, double, uint32 Value)
		{
			FreeSum += Value;
		});

	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU64::MaxTotalAllocatedMemory, StartIndex, EndIndex,
		[&](double Time, double, uint64 Value)
		{
			if (Value > MaxBytes)
			{
				MaxBytes = Value;
				MaxBytesTime = Time;
			}
		});

	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::MaxLiveAllocations, StartIndex, EndIndex,
		[&](double, double, uint32 Value)
		{
			if (Value > MaxLive)
			{
				MaxLive = Value;
			}
		});

	Out.AllocEventCount      = AllocSum;
	Out.FreeEventCount       = FreeSum;
	Out.PeakTotalBytes       = MaxBytes;
	Out.PeakTotalBytesTime   = MaxBytesTime;
	Out.PeakLiveAllocations  = MaxLive;

	// Tag count + the set of distinct tag full paths (stored verbatim).
	TSet<FString> TagPathSet;
	int32 TagCount = 0;
	Provider->EnumerateTags(
		[&](const TCHAR* /*ShortName*/, const TCHAR* FullPath, TraceServices::TagIdType /*Id*/, TraceServices::TagIdType /*ParentId*/)
		{
			++TagCount;
			FString FullPathString(FullPath ? FullPath : TEXT(""));
			TagPathSet.Add(MoveTemp(FullPathString));
		});
	Out.TagCount = TagCount;
	Out.TagPaths = TagPathSet.Array();
	Out.TagPaths.Sort();

	Provider->EnumerateRootHeaps(
		[&](HeapId /*Id*/, const TraceServices::IAllocationsProvider::FHeapSpec& Spec)
		{
			Out.RootHeaps.Add(Spec.Name ? FString(Spec.Name) : FString(TEXT("")));
		});

	Provider->EndRead();
	return Out;
}

bool FInsightsTraceSession::GetMemoryTimeline(EMemoryTimelineMetric Metric,
	TArray<double>& OutTimes, TArray<double>& OutValues) const
{
	OutTimes.Reset();
	OutValues.Reset();

	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		return false;
	}

	const TraceServices::IAllocationsProvider* Provider =
		TraceServices::ReadAllocationsProvider(*AnalysisSession);
	if (!Provider)
	{
		return false;
	}

	Provider->BeginRead();

	int32 StartIndex = 0;
	int32 EndIndex = 0;
	Provider->GetTimelineIndexRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(), StartIndex, EndIndex);

	if (Metric == EMemoryTimelineMetric::MaxTotalBytes)
	{
		Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU64::MaxTotalAllocatedMemory, StartIndex, EndIndex,
			[&](double Time, double, uint64 Value)
			{
				OutTimes.Add(Time);
				OutValues.Add(static_cast<double>(Value));
			});
	}
	else
	{
		Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::MaxLiveAllocations, StartIndex, EndIndex,
			[&](double Time, double, uint32 Value)
			{
				OutTimes.Add(Time);
				OutValues.Add(static_cast<double>(Value));
			});
	}

	Provider->EndRead();
	return OutTimes.Num() > 0;
}

/**
 * Waits before polling a memory query again, unless the last poll handed over a result. PollQuery hands over one
 * cell's allocations per call, and a sleep after each of a query's cells (about 1,500 on a 1 GB memory trace) cost
 * 23 s on Windows, where a 1 ms sleep lasts a 15.6 ms timer tick: this program never runs the engine's PreInit,
 * which raises the timer resolution.
 */
static void WaitForMoreResults(const TraceServices::IAllocationsProvider::FQueryStatus& Status)
{
	if (Status.Status != TraceServices::IAllocationsProvider::EQueryStatus::Available)
	{
		FPlatformProcess::SleepNoStats(0.001f);
	}
}

static bool MatchesAllocKinds(const TraceServices::IAllocationsProvider::FAllocation& Alloc, EMemoryAllocKinds Kinds)
{
	const EMemoryAllocKinds Kind = Alloc.IsHeap() ? EMemoryAllocKinds::Heaps
		: (Alloc.IsSwap() ? EMemoryAllocKinds::Swaps : EMemoryAllocKinds::Allocs);
	return EnumHasAnyFlags(Kinds, Kind);
}

static bool IsSymbolPending(const TraceServices::FStackFrame& Frame)
{
	return Frame.Symbol && Frame.Symbol->GetResult() == TraceServices::ESymbolQueryResult::Pending;
}

static bool IsSymbolResolved(const TraceServices::FStackFrame& Frame)
{
	return Frame.Symbol && Frame.Symbol->GetResult() == TraceServices::ESymbolQueryResult::OK;
}

// Appends the first MaxFrames frames of a callstack (stable for the session's lifetime) to OutFrames.
static void CollectStackFrames(const TraceServices::ICallstacksProvider& Provider, uint32 CallstackId, int32 MaxFrames,
	TArray<const TraceServices::FStackFrame*>& OutFrames)
{
	const TraceServices::FCallstack* Callstack = Provider.GetCallstack(CallstackId);
	if (!Callstack)
	{
		return;
	}
	// FCallstack stores its frame count as a uint8, so the depth always fits in one.
	const int32 NumFrames = FMath::Min(static_cast<int32>(Callstack->Num()), MaxFrames);
	for (int32 FrameIndex = 0; FrameIndex < NumFrames; ++FrameIndex)
	{
		if (const TraceServices::FStackFrame* Frame = Callstack->Frame(static_cast<uint8>(FrameIndex)))
		{
			OutFrames.Add(Frame);
		}
	}
}

/**
 * Waits up to WaitMs while any of Frames still has a pending symbol and the module provider has not finished
 * resolving (the resolver works on after analysis ends, see IModuleProvider::HasFinishedResolving). Stops early when
 * the MCP request is cancelled. Returns how many of Frames are still pending.
 */
static int32 WaitForPendingSymbols(const TraceServices::IAnalysisSession& Session,
	const TArray<const TraceServices::FStackFrame*>& Frames, int32 WaitMs)
{
	auto CountPending =
		[&Frames]()
		{
			int32 Pending = 0;
			for (const TraceServices::FStackFrame* Frame : Frames)
			{
				Pending += IsSymbolPending(*Frame) ? 1 : 0;
			}
			return Pending;
		};

	int32 Pending = CountPending();
	const TraceServices::IModuleProvider* ModuleProvider = TraceServices::ReadModuleProvider(Session);
	if (Pending == 0 || WaitMs <= 0 || !ModuleProvider)
	{
		return Pending;
	}

	constexpr double PollSeconds = 0.05;
	const double DeadlineSeconds = FPlatformTime::Seconds() + WaitMs * 0.001;
	while (Pending > 0 &&
		!ModuleProvider->HasFinishedResolving() &&
		!UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		// The last sleep is cut to the time left, so the wait does not outlast WaitMs.
		const double RemainingSeconds = DeadlineSeconds - FPlatformTime::Seconds();
		if (RemainingSeconds <= 0.0)
		{
			break;
		}
		FPlatformProcess::SleepNoStats(static_cast<float>(FMath::Min(PollSeconds, RemainingSeconds)));
		Pending = CountPending();
	}
	// The resolver can finish between a count and the loop's check of HasFinishedResolving: count again, so that the
	// result is no older than the end of the wait.
	return CountPending();
}

// Module/function/file/line of a frame; the function is "0x<addr>" while the symbol is unresolved.
static FMemoryStackFrame MakeMemoryStackFrame(const TraceServices::FStackFrame& Frame)
{
	FMemoryStackFrame Out;
	const TraceServices::FResolvedSymbol* Symbol = Frame.Symbol;
	const TraceServices::ESymbolQueryResult Result = Symbol ? Symbol->GetResult() : TraceServices::ESymbolQueryResult::Pending;
	// A pending symbol's strings may still be written by the resolver; read them only once it has a result.
	if (Result != TraceServices::ESymbolQueryResult::Pending && Symbol->Module)
	{
		Out.Module = Symbol->Module;
	}
	if (Result == TraceServices::ESymbolQueryResult::OK && Symbol->Name && *Symbol->Name)
	{
		Out.Function = Symbol->Name;
		Out.File = Symbol->File ? FString(Symbol->File) : FString();
		Out.Line = Symbol->Line;
	}
	else
	{
		Out.Function = FString::Printf(TEXT("0x%016llx"), static_cast<uint64>(Frame.Addr));
	}
	return Out;
}

// Reports frames left pending after the symbol wait (or with no wait asked for) as a warning.
static void AddSymbolsPendingWarning(FMemoryGrowthResult& Out, int32 TotalFrames, int32 WaitMs)
{
	if (Out.SymbolsPending <= 0)
	{
		return;
	}
	Out.Warnings.Add(WaitMs > 0
		? FString::Printf(TEXT("symbols_pending: %d of %d emitted callstack frames were still pending symbol resolution after waiting up to %d ms"),
			Out.SymbolsPending, TotalFrames, WaitMs)
		: FString::Printf(TEXT("symbols_pending: %d of %d emitted callstack frames are still pending symbol resolution; pass wait_for_symbols_ms to wait for the resolver"),
			Out.SymbolsPending, TotalFrames));
}

static void AddGroupLifetime(FMemoryGroupLifetime& Into, const FMemoryGroupLifetime& From)
{
	Into.FreedCount += From.FreedCount;
	Into.TotalLifetimeSeconds += From.TotalLifetimeSeconds;
	for (int32 Bucket = 0; Bucket < MemoryLifetimeFrameBucketCount; ++Bucket)
	{
		Into.FrameBucketCounts[Bucket] += From.FrameBucketCounts[Bucket];
	}
}

namespace
{
	/**
	 * The bucket owning a time, in sorted bucket start times: the last bucket starting at or before the time, clamped
	 * to the first and last bucket, exactly as a binary search over every bucket finds it. The timeline looks up two
	 * times for each of millions of allocations, and a search over tens of thousands of buckets is a chain of
	 * dependent cache loads (3.8 times as slow on Windows, where MSVC compiles it without branches, as on Linux), so a
	 * table over evenly spaced times narrows each search to the few buckets near the time.
	 */
	class FBucketLookup
	{
	public:
		explicit FBucketLookup(TConstArrayView<double> InBucketTimes)
			: BucketTimes(InBucketTimes)
		{
			const int32 Num = BucketTimes.Num();
			if (Num == 0)
			{
				return;
			}
			First = BucketTimes[0];
			Last = BucketTimes[Num - 1];
			const double Span = Last - First;
			if (Num < 2 || !(Span > 0.0) || !FMath::IsFinite(Span))
			{
				return; // No table: Find searches every bucket.
			}
			NumSlots = static_cast<int32>(FMath::Min<int64>(static_cast<int64>(Num) * 2, 1 << 22));
			SlotsPerSecond = NumSlots / Span;
			const double SlotSeconds = Span / NumSlots;
			CountAtSlot.SetNumUninitialized(NumSlots + 1);
			int32 Count = 0;
			for (int32 Slot = 0; Slot <= NumSlots; ++Slot)
			{
				const double SlotStart = First + Slot * SlotSeconds;
				while (Count < Num && !(SlotStart < BucketTimes[Count]))
				{
					++Count;
				}
				CountAtSlot[Slot] = Count;
			}
		}

		int32 Find(double Time) const
		{
			const int32 Num = BucketTimes.Num();
			if (!(Time < Last))
			{
				return Num - 1; // At or past the last bucket's start, or NaN, as the full search finds.
			}
			if (Time < First)
			{
				return 0;
			}
			if (NumSlots == 0)
			{
				return FMath::Clamp(Algo::UpperBound(BucketTimes, Time) - 1, 0, Num - 1);
			}
			// The buckets at or before Time number between the counts at the start of the slot before Time's slot
			// and at the end of the slot after it: one slot of margin on each side covers any rounding.
			const int32 Slot = FMath::Clamp(static_cast<int32>((Time - First) * SlotsPerSecond), 0, NumSlots - 1);
			const int32 Low = Slot > 0 ? CountAtSlot[Slot - 1] : 0;
			const int32 High = Slot + 2 <= NumSlots ? CountAtSlot[Slot + 2] : Num;
			const int32 Count = Low + Algo::UpperBound(BucketTimes.Slice(Low, High - Low), Time);
			return FMath::Clamp(Count - 1, 0, Num - 1);
		}

	private:
		TConstArrayView<double> BucketTimes;
		/** CountAtSlot[Slot]: the buckets starting at or before First + Slot * the slot width. */
		TArray<int32> CountAtSlot;
		double First = 0.0;
		double Last = 0.0;
		double SlotsPerSecond = 0.0;
		int32 NumSlots = 0;
	};
}

bool FInsightsTraceSession::GetMemoryTimelineForTag(EMemoryTimelineMetric Metric, const FString& TagFilter, EMemoryAllocKinds Kinds,
	TArray<double>& OutTimes, TArray<double>& OutValues, FString& OutError) const
{
	OutTimes.Reset();
	OutValues.Reset();
	OutError.Reset();

	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		return false;
	}

	const TraceServices::IAllocationsProvider* Provider =
		TraceServices::ReadAllocationsProvider(*AnalysisSession);
	if (!Provider)
	{
		return false;
	}

	Provider->BeginRead();

	// Sample times: the same bucket grid the unfiltered read enumerates. Only the times
	// are kept; the aggregate values are heap-wide and cannot be tag-scoped.
	int32 StartIndex = 0;
	int32 EndIndex = 0;
	Provider->GetTimelineIndexRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(), StartIndex, EndIndex);

	TArray<double> BucketTimes;
	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU64::MaxTotalAllocatedMemory, StartIndex, EndIndex,
		[&BucketTimes](double Time, double, uint64)
		{
			BucketTimes.Add(Time);
		});

	if (BucketTimes.Num() == 0)
	{
		Provider->EndRead();
		return false;
	}

	// Per-bucket signed deltas: +value in the bucket where a matching allocation starts,
	// -value in the bucket where it is freed. Never-freed allocations carry
	// EndTime = +infinity (AllocationsProvider.cpp) and simply stay resident. A prefix
	// sum then yields the tagged running total at each bucket boundary with O(buckets)
	// memory, instead of materialising and sorting two events per allocation.
	TArray<double> Deltas;
	Deltas.AddZeroed(BucketTimes.Num());

	// The bucket owning a given time is the last one starting at or before it; the final bucket
	// is open-ended, so times past it clamp there.
	const FBucketLookup Buckets(BucketTimes);

	// Rule Aaf with A=0 selects every allocation in the trace (allocated at or after the
	// trace start, freed any time after -- including never).
	TraceServices::IAllocationsProvider::FQueryParams Params;
	Params.Rule = TraceServices::IAllocationsProvider::EQueryRule::Aaf;
	Params.TimeA = 0.0;
	Params.TimeB = 0.0;
	Params.TimeC = 0.0;
	Params.TimeD = 0.0;

	TraceServices::IAllocationsProvider::FQueryHandle Handle = Provider->StartQuery(Params);

	// Same ceiling as RunMemoryGrowthQuery's default; the tool schema exposes no timeout_ms.
	constexpr int32 TimeoutMs = UE::InsightsMCP::MemoryDefaults::QueryTimeoutMs;
	const double StartSeconds = FPlatformTime::Seconds();
	const double TimeoutSeconds = TimeoutMs * 0.001;
	bool bTimedOut = false;
	bool bCancelled = false;
	uint64 ScannedCount = 0;

	// Tag ids repeat heavily across allocations; resolve each full path and its filter
	// decision once. Matching semantics are shared with RunMemoryGrowthQuery and the CLI
	// -memtag: case-insensitive substring on the tag full path.
	TMap<TraceServices::TagIdType, bool> TagMatchCache;

	while (true)
	{
		const auto Status = Provider->PollQuery(Handle);

		while (TraceServices::IAllocationsProvider::FQueryResult Result = Status.NextResult())
		{
			const uint32 N = Result->Num();
			ScannedCount += N;
			for (uint32 i = 0; i < N; ++i)
			{
				const TraceServices::IAllocationsProvider::FAllocation* Alloc = Result->Get(i);
				if (!Alloc || !MatchesAllocKinds(*Alloc, Kinds))
				{
					continue;
				}

				const TraceServices::TagIdType TagId = Alloc->GetTag();
				bool* CachedMatch = TagMatchCache.Find(TagId);
				if (!CachedMatch)
				{
					const TCHAR* TagPath = Provider->GetTagFullPath(TagId);
					const FString TagPathStr = TagPath ? FString(TagPath) : FString();
					CachedMatch = &TagMatchCache.Add(TagId, TagFilter.IsEmpty() || TagPathStr.Contains(TagFilter));
				}
				if (!*CachedMatch)
				{
					continue;
				}

				const double Value = (Metric == EMemoryTimelineMetric::MaxTotalBytes)
					? static_cast<double>(Alloc->GetSize()) : 1.0;
				Deltas[Buckets.Find(Alloc->GetStartTime())] += Value;
				const double EndTime = Alloc->GetEndTime();
				if (FMath::IsFinite(EndTime))
				{
					Deltas[Buckets.Find(EndTime)] -= Value;
				}
			}
		}

		ReportMemoryQueryProgress(ScannedCount);

		if (Status.Status == TraceServices::IAllocationsProvider::EQueryStatus::Done)
		{
			break;
		}
		if (FPlatformTime::Seconds() - StartSeconds > TimeoutSeconds)
		{
			bTimedOut = true;
			break;
		}
		// True once the client cancels the MCP request (FMcpServer).
		if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
		{
			bCancelled = true;
			break;
		}

		WaitForMoreResults(Status);
	}

	if (bTimedOut || bCancelled)
	{
		Provider->CancelQuery(Handle);
		Provider->EndRead();
		OutError = bCancelled
			? FString(TEXT("memory query cancelled"))
			: FString::Printf(TEXT("memory query timed out after %dms"), TimeoutMs);
		return false;
	}

	Provider->EndRead();

	OutTimes = MoveTemp(BucketTimes);
	OutValues.Reserve(Deltas.Num());
	double Running = 0.0;
	for (double Delta : Deltas)
	{
		Running += Delta;
		OutValues.Add(Running);
	}
	return true;
}

TArray<FString> FInsightsTraceSession::ResolveCallstack(uint32 CallstackId) const
{
	TArray<FString> Out;
	if (!AnalysisSession.IsValid())
	{
		return Out;
	}

	const TraceServices::ICallstacksProvider* Provider =
		TraceServices::ReadCallstacksProvider(*AnalysisSession);
	if (!Provider)
	{
		return Out;
	}

	const TraceServices::FCallstack* Callstack = Provider->GetCallstack(CallstackId);
	if (!Callstack || Callstack->Num() == 0)
	{
		return Out;
	}

	// FCallstack stores its frame count as a uint8 (see FCallstack::Init), so Num() is
	// always <= 255 and depth fits in a uint8 -- which is exactly what Frame() takes.
	const uint8 N = static_cast<uint8>(Callstack->Num());
	Out.Reserve(N);
	for (uint8 FrameIndex = 0; FrameIndex < N; ++FrameIndex)
	{
		const TraceServices::FStackFrame* Frame = Callstack->Frame(FrameIndex);
		if (!Frame)
		{
			continue;
		}
		// The symbol resolvers name a symbol they could not resolve "Unknown", and a pending symbol's name may still be
		// being written: only a resolved symbol's name is used, as in MakeMemoryStackFrame.
		const TCHAR* Name = IsSymbolResolved(*Frame) ? Frame->Symbol->Name : nullptr;
		if (Name && *Name)
		{
			Out.Add(FString(Name));
		}
		else
		{
			Out.Add(FString::Printf(TEXT("0x%016llx"), static_cast<uint64>(Frame->Addr)));
		}
	}
	return Out;
}

// Map a rule name to the enum by case-sensitive comparison against each rule's
// LexToString form. A TMap<FString,...> cannot be used here: FString's default key
// funcs compare case-insensitively, so case-only variants (e.g. "aAf"/"afA"/"Aaf",
// "AaBf"/"aAfB") would collide. Matching against LexToString also keeps the accepted
// names in lockstep with the enum's own string form. Returns false if unrecognized.
static bool ParseQueryRule(const FString& Name, TraceServices::IAllocationsProvider::EQueryRule& OutRule)
{
	using EAllocQueryRule = TraceServices::IAllocationsProvider::EQueryRule;
	static const EAllocQueryRule AllRules[] = {
		EAllocQueryRule::aAf,    EAllocQueryRule::afA,    EAllocQueryRule::Aaf,    EAllocQueryRule::aAfB,
		EAllocQueryRule::AaBf,   EAllocQueryRule::aAfaBf, EAllocQueryRule::AfB,    EAllocQueryRule::AaB,
		EAllocQueryRule::AafB,   EAllocQueryRule::aABf,   EAllocQueryRule::AaBCf,  EAllocQueryRule::AaBfC,
		EAllocQueryRule::aABfC,  EAllocQueryRule::AaBCfD, EAllocQueryRule::AoB,    EAllocQueryRule::AiB,
	};
	for (EAllocQueryRule Rule : AllRules)
	{
		if (Name.Equals(LexToString(Rule), ESearchCase::CaseSensitive))
		{
			OutRule = Rule;
			return true;
		}
	}
	return false;
}

FMemoryGrowthResult FInsightsTraceSession::RunMemoryGrowthQuery(const FString& Rule,
	double TimeA, double TimeB, double TimeC, double TimeD,
	const FString& TagFilter, EMemoryAllocKinds Kinds,
	int32 TopTagsN, int32 TopCallstacksPerTagN, int32 TimeoutMs,
	const FMemoryGrowthOptions& Options) const
{
	FMemoryGrowthResult Out;
	Out.GroupBy = Options.GroupBy;
	Out.TimeA = TimeA;
	Out.TimeB = TimeB;
	Out.TimeC = TimeC;
	Out.TimeD = TimeD;

	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	const TraceServices::IAllocationsProvider* Provider =
		TraceServices::ReadAllocationsProvider(*AnalysisSession);
	if (!Provider || !HasAllocationEvents(*Provider))
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	// Resolve the query rule. Empty defaults to AaBf (growth); an unrecognized
	// non-empty value is an error so typos surface instead of silently running growth.
	TraceServices::IAllocationsProvider::EQueryRule QueryRule =
		TraceServices::IAllocationsProvider::EQueryRule::AaBf;
	if (!Rule.IsEmpty() && !ParseQueryRule(Rule, QueryRule))
	{
		Out.ErrorMessage = FString::Printf(TEXT("unknown rule '%s'; valid: aAf, afA, Aaf, aAfB, AaBf, aAfaBf, AfB, AaB, AafB, aABf, AaBCf, AaBfC, aABfC, AaBCfD, AoB, AiB"), *Rule);
		return Out;
	}
	Out.Rule = LexToString(QueryRule);

	if (TimeA >= TimeB)
	{
		Out.ErrorMessage = TEXT("time_a must be strictly less than time_b");
		return Out;
	}
	const double Duration = SessionMetadata.TraceDurationSeconds;
	bool bClamped = false;
	auto ClampToBounds =
		[&](double& InOutTime)
		{
			if (InOutTime < 0.0)
			{
				InOutTime = 0.0;
				bClamped = true;
			}
			if (Duration > 0.0 && InOutTime > Duration)
			{
				InOutTime = Duration;
				bClamped = true;
			}
		};
	ClampToBounds(TimeA);
	ClampToBounds(TimeB);
	ClampToBounds(TimeC);
	ClampToBounds(TimeD);
	if (bClamped)
	{
		Out.Warnings.Add(TEXT("window clamped to trace bounds"));
	}
	if (TimeA >= TimeB)
	{
		Out.ErrorMessage = TEXT("time_a must be strictly less than time_b");
		return Out;
	}
	Out.TimeA = TimeA;
	Out.TimeB = TimeB;
	Out.TimeC = TimeC;
	Out.TimeD = TimeD;

	if (TopTagsN <= 0)
	{
		TopTagsN = UE::InsightsMCP::MemoryDefaults::TopTags;
	}
	if (TopCallstacksPerTagN <= 0)
	{
		TopCallstacksPerTagN = UE::InsightsMCP::MemoryDefaults::TopCallstacksPerTag;
	}
	if (TimeoutMs <= 0)
	{
		TimeoutMs = UE::InsightsMCP::MemoryDefaults::QueryTimeoutMs;
	}
	const bool bGroupByTag = (Options.GroupBy == EMemoryGrowthGroupBy::Tag);
	const int32 TopGroupsN = Options.TopGroupsN > 0 ? Options.TopGroupsN : UE::InsightsMCP::MemoryDefaults::TopGroups;
	const int32 MaxFrames = Options.MaxFrames > 0 ? Options.MaxFrames : UE::InsightsMCP::MemoryDefaults::MaxGroupFrames;

	struct FInternalTagAgg
	{
		FString TagPath;
		uint64 Bytes = 0;
		uint64 Count = 0;
		TArray<FAllocationDetail> TopAllocs;
		FMemoryGroupLifetime Lifetime;
	};

	// Root heap / callstack aggregate. Callstack groups are keyed on (callstack id << 32 | tag id) during the query,
	// so each allocation costs one lookup, and folded per callstack (with its top tag) afterwards.
	struct FInternalGroupAgg
	{
		uint64 Bytes = 0;
		uint64 Count = 0;
		FMemoryGroupLifetime Lifetime;
	};

	TMap<TraceServices::TagIdType, FInternalTagAgg> TagAggregates;
	TMap<uint64, FInternalGroupAgg> GroupAggregates;
	// Tag filter decisions, resolved once per tag id: all of them for the root heap and callstack groupings, the
	// rejected tags for the tag grouping (whose accepted tags are in TagAggregates).
	TMap<TraceServices::TagIdType, bool> TagMatchCache;

	// Game frames for the lifetime histogram: the frame a time falls in is the last one starting at or before it. The
	// binary searches need the starts in time order, so a trace that has them otherwise is sorted, as
	// FInsightsAnalyzer::OnAnalysisEnd does for the Stats samples.
	TConstArrayView<double> GameFrameStartTimes;
	TArray<double> SortedGameFrameStarts;
	if (Options.bIncludeLifetime)
	{
		if (const TArray<double>* FoundGameFrames = FrameData.FrameStartTimes.Find(0))
		{
			GameFrameStartTimes = *FoundGameFrames;
			if (!Algo::IsSorted(GameFrameStartTimes))
			{
				SortedGameFrameStarts = *FoundGameFrames;
				SortedGameFrameStarts.Sort();
				GameFrameStartTimes = SortedGameFrameStarts;
			}
		}
	}
	auto GameFrameIndexAt =
		[&GameFrameStartTimes](double Time) -> int64
		{
			return static_cast<int64>(Algo::UpperBound(GameFrameStartTimes, Time)) - 1;
		};

	Provider->BeginRead();

	TMap<HeapId, FString> RootHeapNames;
	if (Options.GroupBy == EMemoryGrowthGroupBy::RootHeap)
	{
		Provider->EnumerateRootHeaps(
			[&RootHeapNames](HeapId Id, const TraceServices::IAllocationsProvider::FHeapSpec& Spec)
			{
				RootHeapNames.Add(Id, Spec.Name ? FString(Spec.Name) : FString());
			});
	}

	TraceServices::IAllocationsProvider::FQueryParams Params;
	Params.Rule = QueryRule;
	Params.TimeA = TimeA;
	Params.TimeB = TimeB;
	Params.TimeC = TimeC;
	Params.TimeD = TimeD;

	TraceServices::IAllocationsProvider::FQueryHandle Handle = Provider->StartQuery(Params);

	const double StartSeconds = FPlatformTime::Seconds();
	const double TimeoutSeconds = TimeoutMs * 0.001;
	bool bTimedOut = false;
	bool bCancelled = false;
	uint64 ScannedCount = 0;

	while (true)
	{
		const auto Status = Provider->PollQuery(Handle);

		while (TraceServices::IAllocationsProvider::FQueryResult Result = Status.NextResult())
		{
			const uint32 N = Result->Num();
			ScannedCount += N;
			for (uint32 i = 0; i < N; ++i)
			{
				const TraceServices::IAllocationsProvider::FAllocation* Alloc = Result->Get(i);
				if (!Alloc || !MatchesAllocKinds(*Alloc, Kinds))
				{
					continue;
				}

				const TraceServices::TagIdType TagId = Alloc->GetTag();
				const uint64 Size = Alloc->GetSize();
				FMemoryGroupLifetime* GroupLifetime = nullptr;

				if (bGroupByTag)
				{
					// Look up the tag path only for a tag not seen yet: a tag the filter accepted has its
					// entry, with its path, and one it rejected is in TagMatchCache.
					FInternalTagAgg* Existing = TagAggregates.Find(TagId);
					if (!Existing)
					{
						if (TagMatchCache.Contains(TagId))
						{
							continue;
						}
						const TCHAR* TagPath = Provider->GetTagFullPath(TagId);
						FString TagPathStr = TagPath ? FString(TagPath) : FString();
						if (!TagFilter.IsEmpty() && !TagPathStr.Contains(TagFilter))
						{
							TagMatchCache.Add(TagId, false);
							continue;
						}
						FInternalTagAgg NewAgg;
						NewAgg.TagPath = MoveTemp(TagPathStr);
						Existing = &TagAggregates.Add(TagId, MoveTemp(NewAgg));
					}
					FInternalTagAgg& Agg = *Existing;
					Agg.Bytes += Size;
					Agg.Count += 1;
					Out.TotalGrowthBytes += Size;
					Out.AllocCountGrown += 1;
					GroupLifetime = &Agg.Lifetime;

					// Maintain the top-N largest allocations per tag (small linear scan).
					if (Agg.TopAllocs.Num() < TopCallstacksPerTagN)
					{
						FAllocationDetail Detail;
						Detail.Size = Size;
						Detail.Address = Alloc->GetAddress();
						Detail.StartTime = Alloc->GetStartTime();
						Detail.CallstackId = Alloc->GetAllocCallstackId();
						Agg.TopAllocs.Add(MoveTemp(Detail));
					}
					else
					{
						int32 MinIndex = 0;
						for (int32 k = 1; k < Agg.TopAllocs.Num(); ++k)
						{
							if (Agg.TopAllocs[k].Size < Agg.TopAllocs[MinIndex].Size)
							{
								MinIndex = k;
							}
						}
						if (Size > Agg.TopAllocs[MinIndex].Size)
						{
							FAllocationDetail Detail;
							Detail.Size = Size;
							Detail.Address = Alloc->GetAddress();
							Detail.StartTime = Alloc->GetStartTime();
							Detail.CallstackId = Alloc->GetAllocCallstackId();
							Agg.TopAllocs[MinIndex] = MoveTemp(Detail);
						}
					}
				}
				else
				{
					if (!TagFilter.IsEmpty())
					{
						bool* CachedMatch = TagMatchCache.Find(TagId);
						if (!CachedMatch)
						{
							const TCHAR* TagPath = Provider->GetTagFullPath(TagId);
							const FString TagPathStr = TagPath ? FString(TagPath) : FString();
							CachedMatch = &TagMatchCache.Add(TagId, TagPathStr.Contains(TagFilter));
						}
						if (!*CachedMatch)
						{
							continue;
						}
					}

					const uint64 GroupKey = (Options.GroupBy == EMemoryGrowthGroupBy::RootHeap)
						? static_cast<uint64>(Alloc->GetRootHeap())
						: ((static_cast<uint64>(Alloc->GetAllocCallstackId()) << 32) | static_cast<uint64>(TagId));
					FInternalGroupAgg& Agg = GroupAggregates.FindOrAdd(GroupKey);
					Agg.Bytes += Size;
					Agg.Count += 1;
					Out.TotalGrowthBytes += Size;
					Out.AllocCountGrown += 1;
					GroupLifetime = &Agg.Lifetime;
				}

				if (Options.bIncludeLifetime)
				{
					const double EndTime = Alloc->GetEndTime();
					if (FMath::IsFinite(EndTime))
					{
						const double StartTime = Alloc->GetStartTime();
						const double LifetimeSeconds = FMath::Max(EndTime - StartTime, 0.0);
						const int64 LifetimeFrames = GameFrameIndexAt(EndTime) - GameFrameIndexAt(StartTime);
						const int32 FrameBucket = LifetimeFrames <= 0 ? 0 : (LifetimeFrames <= 10 ? 1 : 2);
						const int32 TimeBucket =
							LifetimeSeconds < 0.001 ? 0 :
							LifetimeSeconds < 0.01  ? 1 :
							LifetimeSeconds < 0.1   ? 2 :
							LifetimeSeconds < 1.0   ? 3 : 4;

						FMemoryLifetimeHistogram& Histogram = Out.Lifetime;
						Histogram.FreedCount += 1;
						Histogram.FreedBytes += Size;
						Histogram.TotalLifetimeSeconds += LifetimeSeconds;
						Histogram.FrameBucketCounts[FrameBucket] += 1;
						Histogram.FrameBucketBytes[FrameBucket] += Size;
						Histogram.TimeBucketCounts[TimeBucket] += 1;
						Histogram.TimeBucketBytes[TimeBucket] += Size;

						GroupLifetime->FreedCount += 1;
						GroupLifetime->TotalLifetimeSeconds += LifetimeSeconds;
						GroupLifetime->FrameBucketCounts[FrameBucket] += 1;
					}
					else
					{
						Out.Lifetime.NeverFreedCount += 1;
						Out.Lifetime.NeverFreedBytes += Size;
					}
				}
			}
		}

		ReportMemoryQueryProgress(ScannedCount);

		if (Status.Status == TraceServices::IAllocationsProvider::EQueryStatus::Done)
		{
			break;
		}
		if (FPlatformTime::Seconds() - StartSeconds > TimeoutSeconds)
		{
			bTimedOut = true;
			break;
		}
		// True once the client cancels the MCP request (FMcpServer).
		if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
		{
			bCancelled = true;
			break;
		}

		WaitForMoreResults(Status);
	}

	if (bTimedOut || bCancelled)
	{
		Provider->CancelQuery(Handle);
		Provider->EndRead();
		Out.ErrorMessage = bCancelled
			? FString(TEXT("memory query cancelled"))
			: FString::Printf(TEXT("memory query timed out after %dms; reduce window size or increase timeout_ms"), TimeoutMs);
		return Out;
	}

	if (Options.bIncludeLifetime)
	{
		Out.bHasLifetime = true;
		Out.WindowFrames = static_cast<int64>(Algo::LowerBound(GameFrameStartTimes, TimeB)) -
			static_cast<int64>(Algo::LowerBound(GameFrameStartTimes, TimeA));
		if (GameFrameStartTimes.Num() == 0)
		{
			Out.Warnings.Add(TEXT("trace has no game frames; lifetime frame buckets count every freed allocation as same_frame"));
		}
	}

	if (!bGroupByTag)
	{
		// Descending by the sort metric, then by bytes; ids break the remaining ties so the order is stable.
		auto GroupOrder =
			[SortBy = Options.SortBy](const FMemoryGroupGrowth& A, const FMemoryGroupGrowth& B)
			{
				const uint64 AValue = (SortBy == EMemoryGrowthSortBy::Count) ? A.AllocCount : A.Bytes;
				const uint64 BValue = (SortBy == EMemoryGrowthSortBy::Count) ? B.AllocCount : B.Bytes;
				if (AValue != BValue)
				{
					return AValue > BValue;
				}
				if (A.Bytes != B.Bytes)
				{
					return A.Bytes > B.Bytes;
				}
				if (A.CallstackId != B.CallstackId)
				{
					return A.CallstackId < B.CallstackId;
				}
				return A.Key < B.Key;
			};

		TArray<FMemoryGroupGrowth> Groups;
		if (Options.GroupBy == EMemoryGrowthGroupBy::RootHeap)
		{
			Groups.Reserve(GroupAggregates.Num());
			for (const TPair<uint64, FInternalGroupAgg>& Entry : GroupAggregates)
			{
				const HeapId RootHeap = static_cast<HeapId>(Entry.Key);
				const FString* HeapName = RootHeapNames.Find(RootHeap);
				FMemoryGroupGrowth& Group = Groups.AddDefaulted_GetRef();
				Group.Key = FString::Printf(TEXT("%u"), RootHeap);
				Group.Name = (HeapName && !HeapName->IsEmpty()) ? *HeapName : FString::Printf(TEXT("(heap %u)"), RootHeap);
				Group.Bytes = Entry.Value.Bytes;
				Group.AllocCount = Entry.Value.Count;
				Group.Lifetime = Entry.Value.Lifetime;
			}
			Out.GroupCount = Groups.Num();
			Groups.Sort(GroupOrder);
			if (Groups.Num() > TopGroupsN)
			{
				Groups.SetNum(TopGroupsN);
			}
		}
		else
		{
			// Fold the (callstack, tag) aggregates per callstack, keeping the tag with the most bytes.
			struct FCallstackFold
			{
				FMemoryGroupGrowth Group;
				TraceServices::TagIdType TopTagId = 0;
				uint64 TopTagBytes = 0;
			};
			TMap<uint32, FCallstackFold> Folds;
			for (const TPair<uint64, FInternalGroupAgg>& Entry : GroupAggregates)
			{
				const uint32 CallstackId = static_cast<uint32>(Entry.Key >> 32);
				const TraceServices::TagIdType TagId = static_cast<TraceServices::TagIdType>(Entry.Key & 0xffffffffull);
				FCallstackFold& Fold = Folds.FindOrAdd(CallstackId);
				const bool bFirstTag = (Fold.Group.AllocCount == 0);
				Fold.Group.CallstackId = CallstackId;
				Fold.Group.Bytes += Entry.Value.Bytes;
				Fold.Group.AllocCount += Entry.Value.Count;
				AddGroupLifetime(Fold.Group.Lifetime, Entry.Value.Lifetime);
				if (bFirstTag || Entry.Value.Bytes > Fold.TopTagBytes ||
					(Entry.Value.Bytes == Fold.TopTagBytes && TagId < Fold.TopTagId))
				{
					Fold.TopTagId = TagId;
					Fold.TopTagBytes = Entry.Value.Bytes;
				}
			}

			TArray<FCallstackFold> SortedFolds;
			Folds.GenerateValueArray(SortedFolds);
			Folds.Empty();
			Out.GroupCount = SortedFolds.Num();
			SortedFolds.Sort(
				[&GroupOrder](const FCallstackFold& A, const FCallstackFold& B)
				{
					return GroupOrder(A.Group, B.Group);
				});
			if (SortedFolds.Num() > TopGroupsN)
			{
				SortedFolds.SetNum(TopGroupsN);
			}

			Groups.Reserve(SortedFolds.Num());
			for (FCallstackFold& Fold : SortedFolds)
			{
				const TCHAR* TagPath = Provider->GetTagFullPath(Fold.TopTagId);
				Fold.Group.Key = FString::Printf(TEXT("%u"), Fold.Group.CallstackId);
				Fold.Group.TopTag = TagPath ? FString(TagPath) : FString();
				Groups.Add(MoveTemp(Fold.Group));
			}
		}
		Provider->EndRead();

		if (Options.GroupBy == EMemoryGrowthGroupBy::Callstack)
		{
			// Frames only for the groups kept. Waiting (if asked) happens before any frame is formatted.
			TArray<const TraceServices::FStackFrame*> EmittedFrames;
			TArray<int32> FirstFrameIndex;
			FirstFrameIndex.Reserve(Groups.Num() + 1);
			const TraceServices::ICallstacksProvider* CallstacksProvider = TraceServices::ReadCallstacksProvider(*AnalysisSession);
			for (const FMemoryGroupGrowth& Group : Groups)
			{
				FirstFrameIndex.Add(EmittedFrames.Num());
				if (CallstacksProvider && Group.CallstackId != 0)
				{
					CollectStackFrames(*CallstacksProvider, Group.CallstackId, MaxFrames, EmittedFrames);
				}
			}
			FirstFrameIndex.Add(EmittedFrames.Num());

			Out.SymbolsPending = WaitForPendingSymbols(*AnalysisSession, EmittedFrames, Options.WaitForSymbolsMs);

			int32 ResolvedFrameCount = 0;
			for (int32 GroupIndex = 0; GroupIndex < Groups.Num(); ++GroupIndex)
			{
				FMemoryGroupGrowth& Group = Groups[GroupIndex];
				for (int32 FrameIndex = FirstFrameIndex[GroupIndex]; FrameIndex < FirstFrameIndex[GroupIndex + 1]; ++FrameIndex)
				{
					const TraceServices::FStackFrame& Frame = *EmittedFrames[FrameIndex];
					ResolvedFrameCount += IsSymbolResolved(Frame) ? 1 : 0;
					Group.Frames.Add(MakeMemoryStackFrame(Frame));
				}
				Group.Name = Group.Frames.Num() > 0
					? Group.Frames[0].Function
					: FString(Group.CallstackId == 0 ? TEXT("(no callstack)") : TEXT("(empty callstack)"));
			}

			AddSymbolsPendingWarning(Out, EmittedFrames.Num(), Options.WaitForSymbolsMs);
			if (ResolvedFrameCount == 0 && Out.SymbolsPending == 0 && EmittedFrames.Num() > 0)
			{
				Out.Warnings.Add(TEXT("no callstack frames resolved to symbols; set UE_INSIGHTS_SYMBOL_PATH or _NT_SYMBOL_PATH to PDB search paths"));
			}
		}

		Out.Groups = MoveTemp(Groups);
		Out.bSuccess = true;
		return Out;
	}

	// Materialise tags: copy to output array with full path strings, sort by bytes (or count)
	// desc, truncate, then sort each tag's TopAllocs by size desc.
	TArray<FTagGrowth> TagOut;
	TagOut.Reserve(TagAggregates.Num());
	for (TPair<TraceServices::TagIdType, FInternalTagAgg>& TagEntry : TagAggregates)
	{
		FTagGrowth Growth;
		Growth.TagPath = MoveTemp(TagEntry.Value.TagPath);
		Growth.Bytes = TagEntry.Value.Bytes;
		Growth.AllocCount = TagEntry.Value.Count;
		Growth.Lifetime = TagEntry.Value.Lifetime;

		TagEntry.Value.TopAllocs.Sort(
			[](const FAllocationDetail& A, const FAllocationDetail& B)
			{
				return A.Size > B.Size;
			});
		Growth.TopAllocations = MoveTemp(TagEntry.Value.TopAllocs);

		TagOut.Add(MoveTemp(Growth));
	}
	Provider->EndRead();

	if (Options.SortBy == EMemoryGrowthSortBy::Count)
	{
		TagOut.Sort(
			[](const FTagGrowth& A, const FTagGrowth& B)
			{
				return A.AllocCount != B.AllocCount ? A.AllocCount > B.AllocCount : A.Bytes > B.Bytes;
			});
	}
	else
	{
		TagOut.Sort([](const FTagGrowth& A, const FTagGrowth& B) { return A.Bytes > B.Bytes; });
	}

	if (TopTagsN > 0 && TagOut.Num() > TopTagsN)
	{
		TagOut.SetNum(TopTagsN);
	}

	if (Options.WaitForSymbolsMs > 0)
	{
		TArray<const TraceServices::FStackFrame*> EmittedFrames;
		if (const TraceServices::ICallstacksProvider* CallstacksProvider = TraceServices::ReadCallstacksProvider(*AnalysisSession))
		{
			for (const FTagGrowth& Tag : TagOut)
			{
				for (const FAllocationDetail& A : Tag.TopAllocations)
				{
					if (A.CallstackId != 0)
					{
						CollectStackFrames(*CallstacksProvider, A.CallstackId, MAX_uint8, EmittedFrames);
					}
				}
			}
		}
		Out.SymbolsPending = WaitForPendingSymbols(*AnalysisSession, EmittedFrames, Options.WaitForSymbolsMs);
		AddSymbolsPendingWarning(Out, EmittedFrames.Num(), Options.WaitForSymbolsMs);
	}

	// Resolve callstacks for surviving top allocations of surviving tags. Frames whose symbol
	// was resolved come back as function names; the others (still pending, PDB missing or not
	// matching the binary, or no symbol found for the address) are emitted as raw "0x..."
	// addresses. Set UE_INSIGHTS_SYMBOL_PATH or _NT_SYMBOL_PATH to add PDB search paths for
	// modules the symbol cache cannot find by default.
	int32 NameFrameCount = 0;
	int32 AddrFrameCount = 0;
	for (FTagGrowth& Tag : TagOut)
	{
		for (FAllocationDetail& A : Tag.TopAllocations)
		{
			if (A.CallstackId != 0)
			{
				A.Callstack = ResolveCallstack(A.CallstackId);
				for (const FString& Frame : A.Callstack)
				{
					if (Frame.StartsWith(TEXT("0x")))
					{
						++AddrFrameCount;
					}
					else
					{
						++NameFrameCount;
					}
				}
			}
		}
	}
	// Frames still pending after a wait are raw addresses too, but not for want of PDBs: the symbols_pending warning
	// reports them, so the PDB advice is left out while there are any.
	const bool bFramesPending = Out.SymbolsPending > 0;
	if (NameFrameCount == 0 && AddrFrameCount > 0)
	{
		if (!bFramesPending)
		{
			Out.Warnings.Add(TEXT("no callstack frames resolved to symbols; set UE_INSIGHTS_SYMBOL_PATH or _NT_SYMBOL_PATH to PDB search paths"));
		}
	}
	else if (AddrFrameCount > 0 && NameFrameCount > 0)
	{
		Out.Warnings.Add(bFramesPending
			? FString::Printf(TEXT("partial symbol resolution: %d frames named, %d frames remain as raw addresses (pending symbol resolution, missing or mismatched PDBs, or no symbol found for the address)"),
				NameFrameCount, AddrFrameCount)
			: FString::Printf(TEXT("partial symbol resolution: %d frames named, %d frames remain as raw addresses (missing or mismatched PDBs, or no symbol found for the address)"),
				NameFrameCount, AddrFrameCount));
	}

	Out.Tags = MoveTemp(TagOut);
	Out.bSuccess = true;
	return Out;
}

FPackageMemoryResult FInsightsTraceSession::RunPackageMemoryQuery(double TimeA, const FString& PackageFilter, int32 TopN, int32 TimeoutMs) const
{
	FPackageMemoryResult Out;
	Out.TimeA = TimeA;
	Out.PackageFilter = PackageFilter;

	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	const TraceServices::IAllocationsProvider* Provider = TraceServices::ReadAllocationsProvider(*AnalysisSession);
	const TraceServices::IMetadataProvider* MetaProvider = TraceServices::ReadMetadataProvider(*AnalysisSession);
	const TraceServices::IDefinitionProvider* DefProvider = TraceServices::ReadDefinitionProvider(*AnalysisSession);
	if (!Provider || !MetaProvider || !DefProvider)
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	// Resolve the Asset metadata schema (registered once; pointer stable afterwards).
	uint16 AssetMetadataType;
	const TraceServices::FMetadataSchema* Schema = nullptr;
	{
		TraceServices::FProviderReadScopeLock MetaSchemaLock(*MetaProvider);
		AssetMetadataType = MetaProvider->GetRegisteredMetadataType(TEXT("Asset"));
		if (AssetMetadataType == TraceServices::IMetadataProvider::InvalidMetadataType)
		{
			Out.ErrorMessage = TEXT("trace has no Asset metadata (capture with the assetmetadata channel)");
			return Out;
		}
		Schema = MetaProvider->GetRegisteredMetadataSchema(AssetMetadataType);
		if (!Schema)
		{
			Out.ErrorMessage = TEXT("Asset metadata schema unavailable");
			return Out;
		}
	}

	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::MemoryDefaults::TopPackages;
	}
	if (TimeoutMs <= 0)
	{
		TimeoutMs = UE::InsightsMCP::MemoryDefaults::PackageQueryTimeoutMs;
	}

	TMap<FString, FPackageMemory> PackageAgg;

	Provider->BeginRead();

	TraceServices::IAllocationsProvider::FQueryParams Params;
	Params.Rule = TraceServices::IAllocationsProvider::EQueryRule::aAf; // active allocs at A
	Params.TimeA = TimeA;
	Params.TimeB = TimeA; // aAf uses only TimeA
	Params.TimeC = 0.0;
	Params.TimeD = 0.0;

	TraceServices::IAllocationsProvider::FQueryHandle Handle = Provider->StartQuery(Params);

	const double StartSeconds = FPlatformTime::Seconds();
	const double TimeoutSeconds = TimeoutMs * 0.001;
	bool bTimedOut = false;
	bool bCancelled = false;
	uint64 ScannedCount = 0;

	while (true)
	{
		const TraceServices::IAllocationsProvider::FQueryStatus Status = Provider->PollQuery(Handle);

		// Hold the metadata read lock across the batch; the string resolution below
		// additionally locks the definition provider.
		{
			TraceServices::FProviderReadScopeLock MetaBatchLock(*MetaProvider);

			while (TraceServices::IAllocationsProvider::FQueryResult Result = Status.NextResult())
			{
				const uint32 N = Result->Num();
				ScannedCount += N;
				for (uint32 i = 0; i < N; ++i)
				{
					const TraceServices::IAllocationsProvider::FAllocation* Alloc = Result->Get(i);
					if (!Alloc)
					{
						continue;
					}

					// Match Insights' Asset (Package) view defaults.
					if (Alloc->IsHeap() || Alloc->IsSwap())
					{
						continue;
					}

					const uint32 MetadataId = Alloc->GetMetadataId();
					if (MetadataId == TraceServices::IMetadataProvider::InvalidMetadataId)
					{
						continue;
					}

					FString Package;
					MetaProvider->EnumerateMetadata(Alloc->GetAllocThreadId(), MetadataId,
						[AssetMetadataType, Schema, DefProvider, &Package]
						(uint32 StackDepth, uint16 Type, const void* Data, uint32 Size) -> bool
						{
							if (Type == AssetMetadataType)
							{
								TraceServices::FProviderReadScopeLock DefReadLock(*DefProvider);
								const TraceServices::FMetadataSchema::FReader Reader = Schema->Reader();
								// Field 2 = Package (AssetMetadataTrace.h schema).
								const UE::Trace::FEventRef32* PackageNameRef = Reader.GetValueAs<UE::Trace::FEventRef32>(static_cast<const uint8*>(Data), 2);
								if (PackageNameRef)
								{
									const TraceServices::FStringDefinition* PackageDef = DefProvider->Get<TraceServices::FStringDefinition>(*PackageNameRef);
									if (PackageDef && PackageDef->Display && *PackageDef->Display != TEXT('\0'))
									{
										Package = FString(PackageDef->Display);
									}
								}
								return false; // innermost Asset scope wins; stop walking
							}
							return true;
						});

					if (Package.IsEmpty())
					{
						continue;
					}
					if (!PackageFilter.IsEmpty() && !Package.Contains(PackageFilter, ESearchCase::CaseSensitive))
					{
						continue;
					}

					const uint64 AllocSize = Alloc->GetSize();
					FPackageMemory& Agg = PackageAgg.FindOrAdd(Package);
					if (Agg.Package.IsEmpty())
					{
						Agg.Package = Package;
					}
					Agg.Bytes += AllocSize;
					Agg.AllocCount += 1;
					Out.TotalBytes += AllocSize;
					Out.MatchAllocCount += 1;
				}
			}
		}

		ReportMemoryQueryProgress(ScannedCount);

		if (Status.Status == TraceServices::IAllocationsProvider::EQueryStatus::Done)
		{
			break;
		}
		if (FPlatformTime::Seconds() - StartSeconds > TimeoutSeconds)
		{
			bTimedOut = true;
			break;
		}
		// True once the client cancels the MCP request (FMcpServer).
		if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
		{
			bCancelled = true;
			break;
		}
		WaitForMoreResults(Status);
	}

	Provider->CancelQuery(Handle);
	Provider->EndRead();

	if (bTimedOut || bCancelled)
	{
		Out.ErrorMessage = bCancelled
			? FString(TEXT("memory query cancelled"))
			: FString::Printf(TEXT("memory query timed out after %dms; increase timeout_ms"), TimeoutMs);
		return Out;
	}

	PackageAgg.GenerateValueArray(Out.Packages);
	Out.Packages.Sort([](const FPackageMemory& A, const FPackageMemory& B) { return A.Bytes > B.Bytes; });
	if (Out.Packages.Num() > TopN)
	{
		Out.Packages.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}

namespace
{
	// Resolves an allocation's innermost Asset-metadata Package to an interned group index,
	// applying the package filter and the package/mount grouping on the way. INDEX_NONE means
	// "no package, or filtered out".
	//
	// Keyed by (AllocThreadId, MetadataId) because metadata ids are scoped per thread. The cache
	// hit rate is very high -- one metadata scope covers every allocation made while loading an
	// asset -- and what it skips (the EnumerateMetadata walk, the definition read lock, the
	// FString construction) is the dominant per-allocation cost.
	class FPackageGroupResolver
	{
	public:
		/** Bucket for packages that are not under a mount; see MountOf. */
		static constexpr const TCHAR* NoMountGroupName = TEXT("(no mount)");

		FPackageGroupResolver(
			const TraceServices::IMetadataProvider& InMetaProvider,
			const TraceServices::IDefinitionProvider& InDefProvider,
			uint16 InAssetMetadataType,
			const TraceServices::FMetadataSchema& InSchema,
			const FString& InPackageFilter,
			EPackageGrouping InGrouping)
			: MetaProvider(InMetaProvider)
			, DefProvider(InDefProvider)
			, Schema(InSchema)
			, PackageFilter(InPackageFilter)
			, AssetMetadataType(InAssetMetadataType)
			, Grouping(InGrouping)
		{
		}

		int32 Resolve(uint32 AllocThreadId, uint32 MetadataId)
		{
			const uint64 Key = (static_cast<uint64>(AllocThreadId) << 32) | static_cast<uint64>(MetadataId);
			if (const int32* Cached = MetaCache.Find(Key))
			{
				return *Cached;
			}

			const FString Package = ReadPackage(AllocThreadId, MetadataId);

			int32 GroupIndex = INDEX_NONE;
			if (!Package.IsEmpty() &&
				(PackageFilter.IsEmpty() || Package.Contains(PackageFilter, ESearchCase::CaseSensitive)))
			{
				const FString GroupName = (Grouping == EPackageGrouping::Mount) ? MountOf(Package) : Package;
				if (const int32* Existing = NameToIndex.Find(GroupName))
				{
					GroupIndex = *Existing;
				}
				else
				{
					GroupIndex = Names.Add(GroupName);
					NameToIndex.Add(GroupName, GroupIndex);
				}
			}

			MetaCache.Add(Key, GroupIndex);
			return GroupIndex;
		}

		const TArray<FString>& GetGroupNames() const
		{
			return Names;
		}

	private:
		// "/MyPlugin/Sub/Asset" -> "MyPlugin". Not every Asset-metadata package path is a mounted
		// content path -- some are relative file paths ("../../../MyProject/Plugins/.../Foo.ini")
		// -- and returning those verbatim would let a config file masquerade as a plugin. They
		// share one visible bucket so the group totals still add up to total_bytes.
		static FString MountOf(const FString& Package)
		{
			if (Package.Len() < 2 || Package[0] != TEXT('/'))
			{
				return NoMountGroupName;
			}
			int32 End = Package.Len();
			for (int32 Index = 1; Index < Package.Len(); ++Index)
			{
				if (Package[Index] == TEXT('/'))
				{
					End = Index;
					break;
				}
			}
			return End > 1 ? Package.Mid(1, End - 1) : FString(NoMountGroupName);
		}

		FString ReadPackage(uint32 AllocThreadId, uint32 MetadataId) const
		{
			FString Package;
			MetaProvider.EnumerateMetadata(AllocThreadId, MetadataId,
				[this, &Package]
				(uint32 /*StackDepth*/, uint16 Type, const void* Data, uint32 /*Size*/) -> bool
				{
					if (Type != AssetMetadataType)
					{
						return true;
					}

					TraceServices::FProviderReadScopeLock DefReadLock(DefProvider);
					const TraceServices::FMetadataSchema::FReader Reader = Schema.Reader();
					// Field 2 = Package (AssetMetadataTrace.h schema).
					const UE::Trace::FEventRef32* PackageNameRef =
						Reader.GetValueAs<UE::Trace::FEventRef32>(static_cast<const uint8*>(Data), 2);
					if (PackageNameRef)
					{
						const TraceServices::FStringDefinition* PackageDef =
							DefProvider.Get<TraceServices::FStringDefinition>(*PackageNameRef);
						if (PackageDef && PackageDef->Display && *PackageDef->Display != TEXT('\0'))
						{
							Package = FString(PackageDef->Display);
						}
					}
					return false; // innermost Asset scope wins; stop walking
				});
			return Package;
		}

		const TraceServices::IMetadataProvider& MetaProvider;
		const TraceServices::IDefinitionProvider& DefProvider;
		const TraceServices::FMetadataSchema& Schema;
		const FString PackageFilter;
		const uint16 AssetMetadataType;
		const EPackageGrouping Grouping;

		TMap<uint64, int32> MetaCache;
		TMap<FString, int32> NameToIndex;
		TArray<FString> Names;
	};

	// One change in a group's curve; a prefix sum rebuilds the curve from them. Storage scales
	// with change points rather than groups x samples, which a package-grouped sweep needs --
	// tens of thousands of groups over a dense grid would be gigabytes as a dense matrix.
	struct FGroupDelta
	{
		int64 Bytes = 0;
		int32 SampleIndex = 0;
		int32 AllocCount = 0;
	};

	// A group's peak over the sample grid, indexed by resolver group index while ranking.
	struct FGroupPeak
	{
		uint64 Bytes = 0;
		uint64 AllocCount = 0; // alloc count at the peak-bytes sample
		double Time = 0.0;
	};

	// A group's bytes/count at one sample, used while building a Sampled-mode sample.
	struct FSampleAggregate
	{
		uint64 Bytes = 0;
		uint64 AllocCount = 0;
	};

	// Runs one allocation query to completion, calling Visit for each non-heap, non-swap
	// allocation. Visit runs under the metadata read lock, matching RunPackageMemoryQuery.
	// Returns false if the deadline passed, or the client cancelled the MCP request, before the
	// query finished.
	template <typename VisitFn>
	bool VisitQueryAllocations(
		const TraceServices::IAllocationsProvider& Provider,
		const TraceServices::IMetadataProvider& MetaProvider,
		const TraceServices::IAllocationsProvider::FQueryParams& Params,
		double DeadlineSeconds,
		uint64& InOutScannedCount,
		VisitFn&& Visit)
	{
		TraceServices::IAllocationsProvider::FQueryHandle Handle = Provider.StartQuery(Params);

		bool bCompleted = true;
		while (true)
		{
			const TraceServices::IAllocationsProvider::FQueryStatus Status = Provider.PollQuery(Handle);

			{
				TraceServices::FProviderReadScopeLock MetaBatchLock(MetaProvider);

				while (TraceServices::IAllocationsProvider::FQueryResult Result = Status.NextResult())
				{
					const uint32 ResultCount = Result->Num();
					InOutScannedCount += ResultCount;
					for (uint32 Index = 0; Index < ResultCount; ++Index)
					{
						const TraceServices::IAllocationsProvider::FAllocation* Alloc = Result->Get(Index);
						if (!Alloc)
						{
							continue;
						}
						// Match Insights' Asset (Package) view defaults.
						if (Alloc->IsHeap() || Alloc->IsSwap())
						{
							continue;
						}
						Visit(*Alloc);
					}
				}
			}

			ReportMemoryQueryProgress(InOutScannedCount);

			if (Status.Status == TraceServices::IAllocationsProvider::EQueryStatus::Done)
			{
				break;
			}
			// Stops at the deadline, or once the client cancels the MCP request (FMcpServer).
			if (FPlatformTime::Seconds() > DeadlineSeconds ||
				UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
			{
				bCompleted = false;
				break;
			}
			WaitForMoreResults(Status);
		}

		Provider.CancelQuery(Handle);
		return bCompleted;
	}
}

bool FInsightsTraceSession::GetMemoryTimeRange(double& OutStart, double& OutEnd) const
{
	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		return false;
	}

	const TraceServices::IAllocationsProvider* Provider = TraceServices::ReadAllocationsProvider(*AnalysisSession);
	if (!Provider)
	{
		return false;
	}

	Provider->BeginRead();

	int32 StartIndex = 0;
	int32 EndIndex = 0;
	Provider->GetTimelineIndexRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(), StartIndex, EndIndex);

	bool bAny = false;
	double First = 0.0;
	double Last = 0.0;
	Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU64::MaxTotalAllocatedMemory, StartIndex, EndIndex,
		[&bAny, &First, &Last]
		(double Time, double, uint64)
		{
			if (!bAny)
			{
				First = Time;
				bAny = true;
			}
			Last = Time;
		});

	Provider->EndRead();

	if (!bAny)
	{
		return false;
	}
	OutStart = First;
	OutEnd = Last;
	return true;
}

FPackageMemorySeriesResult FInsightsTraceSession::RunPackageMemorySeriesQuery(const FPackageMemorySeriesParams& Params) const
{
	FPackageMemorySeriesResult Out;
	Out.PackageFilter = Params.PackageFilter;
	Out.Grouping = Params.Grouping;
	Out.Mode = Params.Mode;
	Out.Times = Params.Times;

	const double StartSeconds = FPlatformTime::Seconds();

	const int32 NumSamples = Params.Times.Num();
	if (NumSamples == 0)
	{
		Out.ErrorMessage = TEXT("no sample times");
		return Out;
	}
	if (!bHasMemoryData || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	const TraceServices::IAllocationsProvider* Provider = TraceServices::ReadAllocationsProvider(*AnalysisSession);
	const TraceServices::IMetadataProvider* MetaProvider = TraceServices::ReadMetadataProvider(*AnalysisSession);
	const TraceServices::IDefinitionProvider* DefProvider = TraceServices::ReadDefinitionProvider(*AnalysisSession);
	if (!Provider || !MetaProvider || !DefProvider)
	{
		Out.ErrorMessage = TEXT("no memory data");
		return Out;
	}

	// Resolve the Asset metadata schema (registered once; pointer stable afterwards).
	uint16 AssetMetadataType;
	const TraceServices::FMetadataSchema* Schema = nullptr;
	{
		TraceServices::FProviderReadScopeLock MetaSchemaLock(*MetaProvider);
		AssetMetadataType = MetaProvider->GetRegisteredMetadataType(TEXT("Asset"));
		if (AssetMetadataType == TraceServices::IMetadataProvider::InvalidMetadataType)
		{
			Out.ErrorMessage = TEXT("trace has no Asset metadata (capture with the assetmetadata channel)");
			return Out;
		}
		Schema = MetaProvider->GetRegisteredMetadataSchema(AssetMetadataType);
		if (!Schema)
		{
			Out.ErrorMessage = TEXT("Asset metadata schema unavailable");
			return Out;
		}
	}

	const int32 TopN = Params.TopN > 0 ? Params.TopN : UE::InsightsMCP::MemoryDefaults::TopPackages;
	const int32 SeriesTopN = Params.SeriesTopN > 0 ? Params.SeriesTopN : UE::InsightsMCP::MemoryDefaults::SeriesTopPackages;
	const int32 TimeoutMs = Params.TimeoutMs > 0 ? Params.TimeoutMs : UE::InsightsMCP::MemoryDefaults::SeriesQueryTimeoutMs;
	const double DeadlineSeconds = StartSeconds + TimeoutMs * 0.001;

	FPackageGroupResolver Resolver(*MetaProvider, *DefProvider, AssetMetadataType, *Schema,
		Params.PackageFilter, Params.Grouping);

	// Deltas are indexed 0..NumSamples; index NumSamples is the "stopped covering" sentinel
	// so an allocation live at the last sample needs no special case.
	TArray<TArray<FGroupDelta>> GroupDeltas;
	TArray<int64> TotalByteDeltas;
	TArray<int64> TotalCountDeltas;
	TotalByteDeltas.AddZeroed(NumSamples + 1);
	TotalCountDeltas.AddZeroed(NumSamples + 1);

	// Deltas at one sample index sum, so folding into a recent entry at that index is exact. An
	// interval appends a +size then a -size, so the match is usually the entry before last; the
	// two-deep look-back is what keeps a group's array sized by change points, not allocations.
	auto AddGroupDelta =
		[&GroupDeltas](int32 GroupIndex, int32 SampleIndex, int64 Bytes, int32 AllocCount)
		{
			if (GroupIndex >= GroupDeltas.Num())
			{
				GroupDeltas.SetNum(GroupIndex + 1);
			}
			TArray<FGroupDelta>& Deltas = GroupDeltas[GroupIndex];
			const int32 LookBackStart = FMath::Max(0, Deltas.Num() - 2);
			for (int32 Index = Deltas.Num() - 1; Index >= LookBackStart; --Index)
			{
				if (Deltas[Index].SampleIndex == SampleIndex)
				{
					Deltas[Index].Bytes += Bytes;
					Deltas[Index].AllocCount += AllocCount;
					return;
				}
			}
			Deltas.Add(FGroupDelta{ Bytes, SampleIndex, AllocCount });
		};

	auto AddInterval =
		[&TotalByteDeltas, &TotalCountDeltas, &AddGroupDelta]
		(int32 GroupIndex, int32 FirstIndex, int32 LastIndex, uint64 Size)
		{
			const int64 SignedSize = static_cast<int64>(Size);
			AddGroupDelta(GroupIndex, FirstIndex, SignedSize, 1);
			AddGroupDelta(GroupIndex, LastIndex + 1, -SignedSize, -1);
			TotalByteDeltas[FirstIndex] += SignedSize;
			TotalByteDeltas[LastIndex + 1] -= SignedSize;
			TotalCountDeltas[FirstIndex] += 1;
			TotalCountDeltas[LastIndex + 1] -= 1;
		};

	const double FirstTime = Params.Times[0];
	const double LastTime = Params.Times.Last();

	Provider->BeginRead();

	// Lifetime reads every allocation event in the range once, sampled reads the live set once
	// per sample; the trace's own timeline counters give both magnitudes without measuring.
	if (Params.Mode == EPackageSeriesMode::Auto)
	{
		int32 RangeStartIndex = 0;
		int32 RangeEndIndex = 0;
		Provider->GetTimelineIndexRange(FirstTime, LastTime, RangeStartIndex, RangeEndIndex);

		uint64 AllocEvents = 0;
		uint32 PeakLiveAllocs = 0;
		Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::AllocEvents,
			RangeStartIndex, RangeEndIndex,
			[&AllocEvents](double, double, uint32 Value)
			{
				AllocEvents += Value;
			});
		Provider->EnumerateTimeline(TraceServices::IAllocationsProvider::ETimelineU32::MaxLiveAllocations,
			RangeStartIndex, RangeEndIndex,
			[&PeakLiveAllocs](double, double, uint32 Value)
			{
				PeakLiveAllocs = FMath::Max(PeakLiveAllocs, Value);
			});

		const uint64 LifetimeWork = AllocEvents * UE::InsightsMCP::MemoryDefaults::SeriesHistoricalScanWeight + PeakLiveAllocs;
		const uint64 SampledWork = static_cast<uint64>(NumSamples) * PeakLiveAllocs;

		Out.Mode = (PeakLiveAllocs > 0 && SampledWork < LifetimeWork)
			? EPackageSeriesMode::Sampled
			: EPackageSeriesMode::Lifetime;
		Out.Warnings.Add(FString::Printf(
			TEXT("mode=auto chose '%s' for %d samples (lifetime ~%llu weighted allocs to scan, sampled ~%llu); pass mode explicitly to override"),
			Out.Mode == EPackageSeriesMode::Sampled ? TEXT("sampled") : TEXT("lifetime"),
			NumSamples, LifetimeWork, SampledWork));
	}

	bool bCompleted = true;

	if (Out.Mode == EPackageSeriesMode::Lifetime)
	{
		// Every allocation resident at any sample is either live at Times[0] (rule aAf) or born
		// after it (rule AaB, bounded by the last sample). The rules overlap on allocations
		// starting exactly at Times[0], which the AaB pass drops to keep the sets disjoint.
		// Intervals map onto the grid with the comparison aAf uses, so every sample matches
		// RunPackageMemoryQuery at that time.
		auto Bucket =
			[&Resolver, &Params, NumSamples, &Out, &AddInterval]
			(const TraceServices::IAllocationsProvider::FAllocation& Alloc)
			{
				const uint32 MetadataId = Alloc.GetMetadataId();
				if (MetadataId == TraceServices::IMetadataProvider::InvalidMetadataId)
				{
					return;
				}
				const int32 GroupIndex = Resolver.Resolve(Alloc.GetAllocThreadId(), MetadataId);
				if (GroupIndex == INDEX_NONE)
				{
					return;
				}

				// First sample at or after the allocation, last sample at or before the free.
				// A never-freed allocation carries EndTime = +infinity and runs to the end.
				const int32 FirstIndex = Algo::LowerBound(Params.Times, Alloc.GetStartTime());
				if (FirstIndex >= NumSamples)
				{
					return;
				}
				const int32 LastIndex = Algo::UpperBound(Params.Times, Alloc.GetEndTime()) - 1;
				if (LastIndex < FirstIndex)
				{
					return;
				}

				Out.MatchedAllocCount += 1;
				AddInterval(GroupIndex, FirstIndex, LastIndex, Alloc.GetSize());
			};

		TraceServices::IAllocationsProvider::FQueryParams ResidentParams;
		ResidentParams.Rule = TraceServices::IAllocationsProvider::EQueryRule::aAf;
		ResidentParams.TimeA = FirstTime;
		ResidentParams.TimeB = FirstTime;
		ResidentParams.TimeC = 0.0;
		ResidentParams.TimeD = 0.0;
		bCompleted = VisitQueryAllocations(*Provider, *MetaProvider, ResidentParams, DeadlineSeconds,
			Out.ScannedAllocCount, Bucket);

		if (bCompleted && LastTime > FirstTime)
		{
			// The sweep's dominant cost: every allocation event in the range, but independent
			// of the sample count.
			TraceServices::IAllocationsProvider::FQueryParams BornParams;
			BornParams.Rule = TraceServices::IAllocationsProvider::EQueryRule::AaB;
			BornParams.TimeA = FirstTime;
			BornParams.TimeB = LastTime;
			BornParams.TimeC = 0.0;
			BornParams.TimeD = 0.0;
			bCompleted = VisitQueryAllocations(*Provider, *MetaProvider, BornParams, DeadlineSeconds,
				Out.ScannedAllocCount,
				[&Bucket, FirstTime]
				(const TraceServices::IAllocationsProvider::FAllocation& Alloc)
				{
					if (Alloc.GetStartTime() <= FirstTime)
					{
						return; // already counted by the aAf pass
					}
					Bucket(Alloc);
				});
		}
	}
	else
	{
		// Reference path: the residency scan RunPackageMemoryQuery does, once per sample,
		// differenced into the same delta form so both modes finalise identically.
		TMap<int32, FSampleAggregate> Previous;
		TMap<int32, FSampleAggregate> Current;

		for (int32 SampleIndex = 0; SampleIndex < NumSamples && bCompleted; ++SampleIndex)
		{
			Current.Reset();

			TraceServices::IAllocationsProvider::FQueryParams SampleParams;
			SampleParams.Rule = TraceServices::IAllocationsProvider::EQueryRule::aAf;
			SampleParams.TimeA = Params.Times[SampleIndex];
			SampleParams.TimeB = Params.Times[SampleIndex];
			SampleParams.TimeC = 0.0;
			SampleParams.TimeD = 0.0;

			bCompleted = VisitQueryAllocations(*Provider, *MetaProvider, SampleParams, DeadlineSeconds,
				Out.ScannedAllocCount,
				[&Resolver, &Current, &Out]
				(const TraceServices::IAllocationsProvider::FAllocation& Alloc)
				{
					const uint32 MetadataId = Alloc.GetMetadataId();
					if (MetadataId == TraceServices::IMetadataProvider::InvalidMetadataId)
					{
						return;
					}
					const int32 GroupIndex = Resolver.Resolve(Alloc.GetAllocThreadId(), MetadataId);
					if (GroupIndex == INDEX_NONE)
					{
						return;
					}
					FSampleAggregate& Aggregate = Current.FindOrAdd(GroupIndex);
					Aggregate.Bytes += Alloc.GetSize();
					Aggregate.AllocCount += 1;
					Out.MatchedAllocCount += 1;
				});

			if (!bCompleted)
			{
				break;
			}

			for (const TPair<int32, FSampleAggregate>& Pair : Current)
			{
				const FSampleAggregate* Before = Previous.Find(Pair.Key);
				const int64 ByteDelta = static_cast<int64>(Pair.Value.Bytes) - (Before ? static_cast<int64>(Before->Bytes) : 0);
				const int64 CountDelta = static_cast<int64>(Pair.Value.AllocCount) - (Before ? static_cast<int64>(Before->AllocCount) : 0);
				if (ByteDelta == 0 && CountDelta == 0)
				{
					continue;
				}
				AddGroupDelta(Pair.Key, SampleIndex, ByteDelta, static_cast<int32>(CountDelta));
				TotalByteDeltas[SampleIndex] += ByteDelta;
				TotalCountDeltas[SampleIndex] += CountDelta;
			}
			// Groups that were resident at the previous sample and are gone at this one.
			for (const TPair<int32, FSampleAggregate>& Pair : Previous)
			{
				if (Current.Contains(Pair.Key))
				{
					continue;
				}
				AddGroupDelta(Pair.Key, SampleIndex, -static_cast<int64>(Pair.Value.Bytes),
					-static_cast<int32>(Pair.Value.AllocCount));
				TotalByteDeltas[SampleIndex] -= static_cast<int64>(Pair.Value.Bytes);
				TotalCountDeltas[SampleIndex] -= static_cast<int64>(Pair.Value.AllocCount);
			}

			Swap(Previous, Current);
		}
	}

	Provider->EndRead();

	if (!bCompleted)
	{
		Out.ErrorMessage = UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled()
			? FString(TEXT("memory query cancelled"))
			: FString::Printf(TEXT("memory query timed out after %dms; increase timeout_ms"), TimeoutMs);
		return Out;
	}

	// Totals: prefix-sum the whole-range deltas. The sentinel slot is not a sample.
	Out.TotalBytes.Reserve(NumSamples);
	Out.TotalAllocCounts.Reserve(NumSamples);
	int64 RunningBytes = 0;
	int64 RunningCount = 0;
	for (int32 SampleIndex = 0; SampleIndex < NumSamples; ++SampleIndex)
	{
		RunningBytes += TotalByteDeltas[SampleIndex];
		RunningCount += TotalCountDeltas[SampleIndex];
		const uint64 SampleBytes = static_cast<uint64>(FMath::Max<int64>(RunningBytes, 0));
		Out.TotalBytes.Add(SampleBytes);
		Out.TotalAllocCounts.Add(static_cast<uint64>(FMath::Max<int64>(RunningCount, 0)));
		if (SampleBytes > Out.PeakTotalBytes)
		{
			Out.PeakTotalBytes = SampleBytes;
			Out.PeakTotalTime = Params.Times[SampleIndex];
		}
	}

	// Peaks are taken for every group before any cut, so the ranking and the reported peaks are
	// exact however few curves get materialised. Ranking by group index keeps the deltas, which
	// are indexed the same way, reachable after the sort reorders the groups.
	const TArray<FString>& GroupNames = Resolver.GetGroupNames();
	TArray<FGroupPeak> Peaks;
	Peaks.AddDefaulted(GroupDeltas.Num());
	TArray<int32> Ranked;
	Ranked.Reserve(GroupDeltas.Num());

	for (int32 GroupIndex = 0; GroupIndex < GroupDeltas.Num(); ++GroupIndex)
	{
		TArray<FGroupDelta>& Deltas = GroupDeltas[GroupIndex];
		if (Deltas.Num() == 0)
		{
			continue;
		}

		// Lifetime mode appends out of order (one allocation touches two sample indices);
		// Sampled mode is already ascending.
		Deltas.Sort([](const FGroupDelta& A, const FGroupDelta& B) { return A.SampleIndex < B.SampleIndex; });

		// The curve only changes at a delta, so evaluating it right after each change point
		// visits every distinct value it takes.
		FGroupPeak& Peak = Peaks[GroupIndex];
		int64 Running = 0;
		int64 RunningAllocs = 0;
		for (int32 Cursor = 0; Cursor < Deltas.Num(); )
		{
			const int32 SampleIndex = Deltas[Cursor].SampleIndex;
			while (Cursor < Deltas.Num() && Deltas[Cursor].SampleIndex == SampleIndex)
			{
				Running += Deltas[Cursor].Bytes;
				RunningAllocs += Deltas[Cursor].AllocCount;
				++Cursor;
			}
			if (SampleIndex < NumSamples && Running > static_cast<int64>(Peak.Bytes))
			{
				Peak.Bytes = static_cast<uint64>(Running);
				Peak.AllocCount = static_cast<uint64>(FMath::Max<int64>(RunningAllocs, 0));
				Peak.Time = Params.Times[SampleIndex];
			}
		}

		if (Peak.Bytes > 0) // a zero peak means never resident at a sample (freed between two)
		{
			Ranked.Add(GroupIndex);
		}
	}

	Ranked.Sort([&Peaks](int32 A, int32 B) { return Peaks[A].Bytes > Peaks[B].Bytes; });

	Out.GroupCount = Ranked.Num();
	if (Ranked.Num() > TopN)
	{
		Ranked.SetNum(TopN);
	}

	const int32 CellBudget = static_cast<int32>(FMath::Max<int64>(1, UE::InsightsMCP::MemoryDefaults::MaxSeriesCells / NumSamples)); // Only the groups that survive the SeriesTopN cut pay for a materialised curve.
	const int32 NumWithSeries = FMath::Min3(SeriesTopN, Ranked.Num(), CellBudget);

	Out.Groups.Reserve(Ranked.Num());
	for (int32 Rank = 0; Rank < Ranked.Num(); ++Rank)
	{
		const int32 GroupIndex = Ranked[Rank];
		FPackageMemoryGroupSeries& Series = Out.Groups.AddDefaulted_GetRef();
		Series.Name = GroupNames.IsValidIndex(GroupIndex) ? GroupNames[GroupIndex] : FString();
		Series.PeakBytes = Peaks[GroupIndex].Bytes;
		Series.PeakAllocCount = Peaks[GroupIndex].AllocCount;
		Series.PeakTime = Peaks[GroupIndex].Time;
		if (Rank >= NumWithSeries)
		{
			continue;
		}

		const TArray<FGroupDelta>& Deltas = GroupDeltas[GroupIndex];
		Series.Bytes.AddZeroed(NumSamples);
		Series.AllocCounts.AddZeroed(NumSamples);
		int64 Running = 0;
		int64 RunningAllocs = 0;
		int32 Cursor = 0;
		for (int32 SampleIndex = 0; SampleIndex < NumSamples; ++SampleIndex)
		{
			while (Cursor < Deltas.Num() && Deltas[Cursor].SampleIndex <= SampleIndex)
			{
				Running += Deltas[Cursor].Bytes;
				RunningAllocs += Deltas[Cursor].AllocCount;
				++Cursor;
			}
			Series.Bytes[SampleIndex] = static_cast<uint64>(FMath::Max<int64>(Running, 0));
			Series.AllocCounts[SampleIndex] = static_cast<uint64>(FMath::Max<int64>(RunningAllocs, 0));
		}
		Series.bHasSeries = true;
	}

	if (Out.Groups.Num() > NumWithSeries)
	{
		const bool bCapped = NumWithSeries == CellBudget && CellBudget < SeriesTopN;
		Out.Warnings.Add(FString::Printf(
			TEXT("%d of %d groups are summary-only (peak bytes/time exact, no per-sample series); %s"),
			Out.Groups.Num() - NumWithSeries, Out.Groups.Num(),
			bCapped
				? TEXT("series_top_n was clamped to the emitted-point budget at this sample count -- use a coarser sample_step to expand more")
				: TEXT("raise series_top_n to expand them")));
	}

	Out.ElapsedSeconds = FPlatformTime::Seconds() - StartSeconds;
	Out.bSuccess = true;
	return Out;
}

// Sum a single package's serialized size the same way the GUI's per-package size does:
// header size plus each export's serial size.
static uint64 PackageSerializedSize(const TraceServices::FPackageInfo* Package)
{
	if (!Package)
	{
		return 0;
	}
	uint64 Size = Package->Summary.TotalHeaderSize;
	for (const TraceServices::FPackageExportInfo* Export : Package->Exports)
	{
		if (Export)
		{
			Size += Export->SerialSize;
		}
	}
	return Size;
}

FAssetLoadRequestResult FInsightsTraceSession::GetAssetLoadRequests(
	double StartTime, double EndTime, int32 TopN, const FString& SortBy,
	const FString& PackageNameFilter, int32 MaxPackagesPerRequest) const
{
	FAssetLoadRequestResult Out;

	if (!bAssetLoadingModeEnabled || !AnalysisSession.IsValid())
	{
		return Out;
	}

	const TraceServices::ILoadTimeProfilerProvider* Provider =
		TraceServices::ReadLoadTimeProfilerProvider(*AnalysisSession);
	if (!Provider)
	{
		return Out;
	}

	// Resolve the window. Negative bounds mean "open" (trace start / end). The provider's
	// CreateRequestsTable takes an inclusive [IntervalStart, IntervalEnd] range.
	const double Duration = SessionMetadata.TraceDurationSeconds;
	double Start = (StartTime < 0.0) ? 0.0 : StartTime;
	double End = (EndTime < 0.0) ? (Duration > 0.0 ? Duration : std::numeric_limits<double>::max()) : EndTime;
	if (End < Start)
	{
		Swap(Start, End);
	}

	// Reading the analysis session's tables requires holding the session read lock.
	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	const double TraceEnd = AnalysisSession->GetDurationSeconds();

	TUniquePtr<TraceServices::ITable<TraceServices::FRequestsTableRow>> Table(
		Provider->CreateRequestsTable(Start, End));
	if (!Table.IsValid())
	{
		return Out;
	}

	TUniquePtr<TraceServices::ITableReader<TraceServices::FRequestsTableRow>> Reader(
		Table->CreateReader());
	if (!Reader.IsValid())
	{
		return Out;
	}

	const bool bFilterPackages = !PackageNameFilter.IsEmpty();

	for (; Reader->IsValid(); Reader->NextRow())
	{
		const TraceServices::FRequestsTableRow* Row = Reader->GetCurrentRow();
		if (!Row)
		{
			continue;
		}

		// When a package-name filter is set, keep the request only if at least one of its
		// packages matches; we also remember the matching packages for the detail list.
		// PackageCount/SerializedSize always reflect the full (unfiltered) request so the
		// caller can see "20 packages requested, 3 matched the filter".
		bool bAnyMatch = false;
		uint64 SizeSum = 0;       // over ALL packages
		FString FirstPackageName;
		TArray<FAssetLoadPackage> DetailPackages;

		const int32 NumPackages = Row->Packages.Num();
		for (int32 i = 0; i < NumPackages; ++i)
		{
			const TraceServices::FPackageInfo* Package = Row->Packages[i];
			if (!Package)
			{
				continue;
			}
			const uint64 PkgSize = PackageSerializedSize(Package);
			SizeSum += PkgSize;

			const FString PkgName = Package->Name ? FString(Package->Name) : FString();
			if (i == 0)
			{
				FirstPackageName = PkgName;
			}

			const bool bMatches = !bFilterPackages || PkgName.Contains(PackageNameFilter);
			if (bMatches)
			{
				bAnyMatch = true;
				if (MaxPackagesPerRequest > 0 && DetailPackages.Num() < MaxPackagesPerRequest)
				{
					FAssetLoadPackage LoadedPackage;
					LoadedPackage.Name = PkgName;
					LoadedPackage.SerializedSize = PkgSize;
					DetailPackages.Add(MoveTemp(LoadedPackage));
				}
			}
		}

		if (bFilterPackages && !bAnyMatch)
		{
			continue;
		}

		FAssetLoadRequest Req;
		Req.Id = Row->Id;
		Req.Name = Row->Name ? FString(Row->Name) : FString();
		Req.StartTime = Row->StartTime;
		// A request that never finished in the trace has no end time: the analyzer leaves it at infinity, or at the
		// largest double once another request began in the same group (LoadTimeTraceAnalysis.cpp), so the table's
		// duration is infinite, or finite but reaching far past the trace. The test is therefore that the end lies
		// within the trace, whose duration the analyzer extends to every request end it sees. An unterminated request
		// is reported as such, never with a number (inf is not JSON), and sorts after every finished request under
		// the duration sort.
		const double RequestEnd = Row->RequestInfo ? Row->RequestInfo->EndTime : Row->StartTime + Row->Duration;
		Req.bUnterminated = !FMath::IsFinite(RequestEnd) || RequestEnd < Row->StartTime || RequestEnd > TraceEnd;
		Req.Duration = Req.bUnterminated ? 0.0 : Row->Duration;
		Req.PackageCount = static_cast<uint32>(NumPackages);
		Req.SerializedSize = SizeSum;
		Req.FirstPackage = MoveTemp(FirstPackageName);
		Req.Packages = MoveTemp(DetailPackages);

		Out.Requests.Add(MoveTemp(Req));
	}

	Out.TotalMatched = Out.Requests.Num();

	// Sort: start_time ascending (chronological, default); others descending so a TopN cap
	// keeps the largest/longest rows.
	if (SortBy == TEXT("serialized_size"))
	{
		Out.Requests.Sort(
			[](const FAssetLoadRequest& A, const FAssetLoadRequest& B)
			{
				return A.SerializedSize > B.SerializedSize;
			});
	}
	else if (SortBy == TEXT("duration"))
	{
		Out.Requests.Sort(
			[](const FAssetLoadRequest& A, const FAssetLoadRequest& B)
			{
				if (A.bUnterminated != B.bUnterminated)
				{
					return !A.bUnterminated;
				}
				return A.Duration > B.Duration;
			});
	}
	else if (SortBy == TEXT("package_count"))
	{
		Out.Requests.Sort(
			[](const FAssetLoadRequest& A, const FAssetLoadRequest& B)
			{
				return A.PackageCount > B.PackageCount;
			});
	}
	else // default: start_time ascending
	{
		Out.Requests.Sort(
			[](const FAssetLoadRequest& A, const FAssetLoadRequest& B)
			{
				return A.StartTime < B.StartTime;
			});
	}

	if (TopN > 0 && Out.Requests.Num() > TopN)
	{
		Out.Requests.SetNum(TopN);
	}

	return Out;
}

FNetStatsResult FInsightsTraceSession::GetNetStats(int32 ConnectionIndex, const FString& Mode, int32 TopN) const
{
	FNetStatsResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}

	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::NetDefaults::TopResults;
	}

	// Default to outgoing: on a server that's the send-to-clients stream, usually the
	// bandwidth of interest. Only "incoming" flips it.
	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode =
		bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.SelectedMode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	// All provider reads must happen under the session read scope.
	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// Build EventTypeIndex -> resolved display name so aggregation rows can be labeled.
	TArray<FString> EventTypeNames;
	Provider->ReadEventTypes(
		[&EventTypeNames, Provider]
		(const TraceServices::FNetProfilerEventType* Types, uint64 Count)
		{
			EventTypeNames.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				const TraceServices::FNetProfilerEventType& EventType = Types[Index];
				FString Name;
				Provider->ReadName(EventType.NameIndex,
					[&Name](const TraceServices::FNetProfilerName& InName)
					{
						Name = InName.Name ? FString(InName.Name) : FString();
					});
				const int32 EventTypeIndex = static_cast<int32>(EventType.EventTypeIndex);
				if (EventTypeNames.IsValidIndex(EventTypeIndex))
				{
					EventTypeNames[EventTypeIndex] = MoveTemp(Name);
				}
			}
		});

	auto ResolveEventName =
		[&EventTypeNames](uint32 EventTypeIndex) -> FString
		{
			const int32 Index = static_cast<int32>(EventTypeIndex);
			if (EventTypeNames.IsValidIndex(Index) && !EventTypeNames[Index].IsEmpty())
			{
				return EventTypeNames[Index];
			}
			return FString::Printf(TEXT("EventType_%u"), EventTypeIndex);
		};

	Provider->ReadGameInstances(
		[&Out](const TraceServices::FNetProfilerGameInstance& GameInstance)
		{
			FNetGameInstanceInfo Info;
			Info.Index = GameInstance.GameInstanceIndex;
			Info.Name = GameInstance.InstanceName ? FString(GameInstance.InstanceName) : FString();
			Info.bIsServer = GameInstance.bIsServer;
			Info.bIsIrisReplication = GameInstance.bIsUsingIrisReplication;
			Out.GameInstances.Add(MoveTemp(Info));
		});

	// Connections are enumerated per game instance. Track the busiest connection in the
	// requested mode so a negative ConnectionIndex can auto-select it.
	int32 BestConnection = INDEX_NONE;
	uint32 BestConnectionPackets = 0;
	for (const FNetGameInstanceInfo& GameInstance : Out.GameInstances)
	{
		Provider->ReadConnections(GameInstance.Index,
			[&](const TraceServices::FNetProfilerConnection& Connection)
			{
				FNetConnectionInfo Info;
				Info.Index = Connection.ConnectionIndex;
				Info.GameInstanceIndex = Connection.GameInstanceIndex;
				Info.Name = Connection.Name ? FString(Connection.Name) : FString();
				Info.Address = Connection.AddressString ? FString(Connection.AddressString) : FString();
				Info.bHasIncoming = Connection.bHasIncomingData != 0;
				Info.bHasOutgoing = Connection.bHasOutgoingData != 0;
				Info.IncomingPacketCount = Provider->GetPacketCount(Connection.ConnectionIndex, TraceServices::Incoming);
				Info.OutgoingPacketCount = Provider->GetPacketCount(Connection.ConnectionIndex, TraceServices::Outgoing);

				const uint32 PacketsForMode = bIncoming ? Info.IncomingPacketCount : Info.OutgoingPacketCount;
				if (PacketsForMode > BestConnectionPackets)
				{
					BestConnectionPackets = PacketsForMode;
					BestConnection = static_cast<int32>(Connection.ConnectionIndex);
				}

				Out.Connections.Add(MoveTemp(Info));
			});
	}

	int32 TargetConnection = (ConnectionIndex < 0) ? BestConnection : ConnectionIndex;
	if (TargetConnection < 0)
	{
		// No packets on any connection in this mode -- still return topology.
		Out.bSuccess = true;
		return Out;
	}

	const uint32 TargetConnectionU = static_cast<uint32>(TargetConnection);
	const uint32 PacketCount = Provider->GetPacketCount(TargetConnectionU, ConnMode);
	Out.SelectedConnectionIndex = TargetConnectionU;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	Out.bHasSelection = true;
	Out.SelectedPacketCount = PacketCount;

	// Actual bytes on the wire: sum of per-packet socket sizes across the whole interval.
	Provider->EnumeratePackets(TargetConnectionU, ConnMode, 0, PacketCount - 1,
		[&Out](const TraceServices::FNetProfilerPacket& Packet)
		{
			Out.SelectedWireBytes += Packet.TotalPacketSizeInBytes;
		});

	// Per-event-type content aggregation over all packets. The [StartPos, EndPos) bit range
	// (0,0) is only consulted for a single-packet interval, so it is ignored here.
	TUniquePtr<TraceServices::ITable<TraceServices::FNetProfilerAggregatedStats>> Table(
		Provider->CreateAggregation(TargetConnectionU, ConnMode, 0, PacketCount - 1, 0, 0));

	if (Table.IsValid())
	{
		TUniquePtr<TraceServices::ITableReader<TraceServices::FNetProfilerAggregatedStats>> Reader(Table->CreateReader());
		for (; Reader->IsValid(); Reader->NextRow())
		{
			const TraceServices::FNetProfilerAggregatedStats* Row = Reader->GetCurrentRow();
			if (!Row)
			{
				continue;
			}
			FNetEventTypeStat Stat;
			Stat.Name = ResolveEventName(Row->EventTypeIndex);
			Stat.InstanceCount = Row->InstanceCount;
			Stat.TotalBits = Row->TotalInclusive;
			Stat.MaxBits = Row->MaxInclusive;
			Out.SelectedContentBits += Row->TotalInclusive;
			Out.TopEventTypes.Add(MoveTemp(Stat));
		}
	}

	Out.TopEventTypes.Sort(
		[](const FNetEventTypeStat& A, const FNetEventTypeStat& B)
		{
			return A.TotalBits > B.TotalBits;
		});

	if (Out.TopEventTypes.Num() > TopN)
	{
		Out.TopEventTypes.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}

static const TCHAR* NetDeliveryToString(TraceServices::ENetProfilerDeliveryStatus Status)
{
	switch (Status)
	{
	case TraceServices::ENetProfilerDeliveryStatus::Delivered: return TEXT("delivered");
	case TraceServices::ENetProfilerDeliveryStatus::Dropped:   return TEXT("dropped");
	default:                                                   return TEXT("unknown");
	}
}

FNetHitchesResult FInsightsTraceSession::GetNetHitches(const FString& Mode, double BinMs, int32 TopPacketsN, int32 TopWriteEventsN) const
{
	FNetHitchesResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}

	if (TopPacketsN <= 0)
	{
		TopPacketsN = UE::InsightsMCP::NetDefaults::TopSpikePackets;
	}
	if (TopWriteEventsN <= 0)
	{
		TopWriteEventsN = UE::InsightsMCP::NetDefaults::TopWriteEvents;
	}
	if (BinMs <= 0.0)
	{
		BinMs = UE::InsightsMCP::NetDefaults::HitchBinMs;
	}
	const double BinSeconds = BinMs / 1000.0;
	Out.BinMs = BinMs;

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// EventTypeIndex -> name, for labeling the biggest-write events.
	TArray<FString> EventTypeNames;
	Provider->ReadEventTypes(
		[&EventTypeNames, Provider]
		(const TraceServices::FNetProfilerEventType* Types, uint64 Count)
		{
			EventTypeNames.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				const TraceServices::FNetProfilerEventType& EventType = Types[Index];
				FString Name;
				Provider->ReadName(EventType.NameIndex,
					[&Name](const TraceServices::FNetProfilerName& InName)
					{
						Name = InName.Name ? FString(InName.Name) : FString();
					});
				const int32 EventTypeIndex = static_cast<int32>(EventType.EventTypeIndex);
				if (EventTypeNames.IsValidIndex(EventTypeIndex))
				{
					EventTypeNames[EventTypeIndex] = MoveTemp(Name);
				}
			}
		});

	auto ResolveEventName =
		[&EventTypeNames](uint32 EventTypeIndex) -> FString
		{
			const int32 Index = static_cast<int32>(EventTypeIndex);
			if (EventTypeNames.IsValidIndex(Index) && !EventTypeNames[Index].IsEmpty())
			{
				return EventTypeNames[Index];
			}
			return FString::Printf(TEXT("EventType_%u"), EventTypeIndex);
		};

	struct FConnectionRef
	{
		uint32 Index = 0;
		uint32 GameInstance = 0;
		FString Name;
		FString Address;
	};
	TArray<FConnectionRef> ConnRefs;
	TArray<uint32> GameInstanceIndices;
	Provider->ReadGameInstances(
		[&GameInstanceIndices]
		(const TraceServices::FNetProfilerGameInstance& GameInstance)
		{
			GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
		});
	for (uint32 GameInstanceIndex : GameInstanceIndices)
	{
		Provider->ReadConnections(GameInstanceIndex,
			[&ConnRefs](const TraceServices::FNetProfilerConnection& Connection)
			{
				FConnectionRef Ref;
				Ref.Index = Connection.ConnectionIndex;
				Ref.GameInstance = Connection.GameInstanceIndex;
				Ref.Name = Connection.Name ? FString(Connection.Name) : FString();
				Ref.Address = Connection.AddressString ? FString(Connection.AddressString) : FString();
				ConnRefs.Add(MoveTemp(Ref));
			});
	}

	for (const FConnectionRef& ConnRef : ConnRefs)
	{
		const uint32 PacketCount = Provider->GetPacketCount(ConnRef.Index, ConnMode);
		if (PacketCount == 0)
		{
			continue;
		}

		FNetConnectionHitches ConnectionHitches;
		ConnectionHitches.ConnectionIndex = ConnRef.Index;
		ConnectionHitches.GameInstanceIndex = ConnRef.GameInstance;
		ConnectionHitches.Name = ConnRef.Name;
		ConnectionHitches.Address = ConnRef.Address;
		ConnectionHitches.PacketCount = PacketCount;

		// Enumerate packets once, capturing what we need for distribution, spikes, windows, drops.
		struct FPacketSample
		{
			double Time = 0.0;
			uint32 Sequence = 0;
			uint32 Bytes = 0;
			uint32 Bits = 0;
			TraceServices::ENetProfilerDeliveryStatus Delivery = TraceServices::ENetProfilerDeliveryStatus::Unknown;
		};
		TArray<FPacketSample> Packets;
		Packets.Reserve(PacketCount);
		uint64 WireSum = 0;
		uint32 Dropped = 0;
		uint32 Unknown = 0;
		double MinTime = std::numeric_limits<double>::max();

		Provider->EnumeratePackets(ConnRef.Index, ConnMode, 0, PacketCount - 1,
			[&](const TraceServices::FNetProfilerPacket& Packet)
			{
				FPacketSample PacketSample;
				PacketSample.Time = Packet.TimeStamp;
				PacketSample.Sequence = Packet.SequenceNumber;
				PacketSample.Bytes = Packet.TotalPacketSizeInBytes;
				PacketSample.Bits = Packet.ContentSizeInBits;
				PacketSample.Delivery = Packet.DeliveryStatus;
				WireSum += Packet.TotalPacketSizeInBytes;
				if (Packet.DeliveryStatus == TraceServices::ENetProfilerDeliveryStatus::Dropped)
				{
					++Dropped;
				}
				else if (Packet.DeliveryStatus == TraceServices::ENetProfilerDeliveryStatus::Unknown)
				{
					++Unknown;
				}
				MinTime = FMath::Min(MinTime, Packet.TimeStamp);
				Packets.Add(PacketSample);
			});

		ConnectionHitches.WireBytes = WireSum;
		ConnectionHitches.DroppedCount = Dropped;
		ConnectionHitches.UnknownCount = Unknown;
		ConnectionHitches.AvgBytes = Packets.Num() > 0 ? static_cast<double>(WireSum) / Packets.Num() : 0.0;

		TArray<uint32> Sizes;
		Sizes.Reserve(Packets.Num());
		for (const FPacketSample& PacketSample : Packets)
		{
			Sizes.Add(PacketSample.Bytes);
		}
		Sizes.Sort();
		auto Percentile =
			[&Sizes](double Percent) -> uint32
			{
				if (Sizes.Num() == 0)
				{
					return 0;
				}
				const int32 Idx = FMath::Clamp(static_cast<int32>(FMath::FloorToInt(Percent / 100.0 * (Sizes.Num() - 1))), 0, Sizes.Num() - 1);
				return Sizes[Idx];
			};
		ConnectionHitches.P50Bytes = Percentile(50.0);
		ConnectionHitches.P95Bytes = Percentile(95.0);
		ConnectionHitches.P99Bytes = Percentile(99.0);
		ConnectionHitches.MaxBytes = Sizes.Num() > 0 ? Sizes.Last() : 0;

		TArray<FPacketSample> ByBytes = Packets;
		ByBytes.Sort([](const FPacketSample& A, const FPacketSample& B) { return A.Bytes > B.Bytes; });
		const int32 NumSpikes = FMath::Min(TopPacketsN, ByBytes.Num());
		for (int32 i = 0; i < NumSpikes; ++i)
		{
			const FPacketSample& PacketSample = ByBytes[i];
			FNetPacketSpike Spike;
			Spike.Time = PacketSample.Time;
			Spike.Sequence = PacketSample.Sequence;
			Spike.WireBytes = PacketSample.Bytes;
			Spike.ContentBits = PacketSample.Bits;
			Spike.Delivery = NetDeliveryToString(PacketSample.Delivery);
			ConnectionHitches.TopPackets.Add(MoveTemp(Spike));
		}

		if (Packets.Num() > 0 && MinTime < std::numeric_limits<double>::max())
		{
			TMap<int64, FNetBandwidthWindow> Bins;
			for (const FPacketSample& PacketSample : Packets)
			{
				const int64 BinIndex = static_cast<int64>(FMath::FloorToDouble((PacketSample.Time - MinTime) / BinSeconds));
				FNetBandwidthWindow& Window = Bins.FindOrAdd(BinIndex);
				Window.StartTime = MinTime + BinIndex * BinSeconds;
				Window.EndTime = Window.StartTime + BinSeconds;
				Window.Bytes += PacketSample.Bytes;
				++Window.PacketCount;
			}
			TArray<FNetBandwidthWindow> Windows;
			Bins.GenerateValueArray(Windows);
			for (FNetBandwidthWindow& Window : Windows)
			{
				Window.BytesPerSec = Window.Bytes / BinSeconds;
			}
			Windows.Sort([](const FNetBandwidthWindow& A, const FNetBandwidthWindow& B) { return A.Bytes > B.Bytes; });
			const int32 NumWindows = FMath::Min(UE::InsightsMCP::NetDefaults::TopPeakWindows, Windows.Num());
			for (int32 i = 0; i < NumWindows; ++i)
			{
				ConnectionHitches.PeakWindows.Add(Windows[i]);
			}
		}

		// Event types responsible for the biggest single writes (peak max_bits).
		TUniquePtr<TraceServices::ITable<TraceServices::FNetProfilerAggregatedStats>> Table(
			Provider->CreateAggregation(ConnRef.Index, ConnMode, 0, PacketCount - 1, 0, 0));
		if (Table.IsValid())
		{
			TArray<FNetEventTypeStat> WriteEvents;
			TUniquePtr<TraceServices::ITableReader<TraceServices::FNetProfilerAggregatedStats>> Reader(Table->CreateReader());
			for (; Reader->IsValid(); Reader->NextRow())
			{
				const TraceServices::FNetProfilerAggregatedStats* Row = Reader->GetCurrentRow();
				if (!Row)
				{
					continue;
				}
				FNetEventTypeStat Stat;
				Stat.Name = ResolveEventName(Row->EventTypeIndex);
				Stat.InstanceCount = Row->InstanceCount;
				Stat.TotalBits = Row->TotalInclusive;
				Stat.MaxBits = Row->MaxInclusive;
				WriteEvents.Add(MoveTemp(Stat));
			}
			WriteEvents.Sort([](const FNetEventTypeStat& A, const FNetEventTypeStat& B) { return A.MaxBits > B.MaxBits; });
			if (WriteEvents.Num() > TopWriteEventsN)
			{
				WriteEvents.SetNum(TopWriteEventsN);
			}
			ConnectionHitches.TopWriteEvents = MoveTemp(WriteEvents);
		}

		Out.Connections.Add(MoveTemp(ConnectionHitches));
	}

	// Rank connections by peak packet size (biggest spike first).
	Out.Connections.Sort([](const FNetConnectionHitches& A, const FNetConnectionHitches& B) { return A.MaxBytes > B.MaxBytes; });

	Out.bSuccess = true;
	return Out;
}

FNetObjectCostsResult FInsightsTraceSession::GetNetObjectCosts(int32 ConnectionIndex, const FString& Mode, int32 TopN) const
{
	FNetObjectCostsResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::NetDefaults::TopResults;
	}

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// Resolve the target connection (busiest in mode when negative).
	int32 TargetConnection = ConnectionIndex;
	if (TargetConnection < 0)
	{
		int32 BestConnection = INDEX_NONE;
		uint32 BestPackets = 0;
		TArray<uint32> GameInstanceIndices;
		Provider->ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider->ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					const uint32 Packets = Provider->GetPacketCount(Connection.ConnectionIndex, ConnMode);
					if (Packets > BestPackets)
					{
						BestPackets = Packets;
						BestConnection = static_cast<int32>(Connection.ConnectionIndex);
					}
				});
		}
		TargetConnection = BestConnection;
	}
	if (TargetConnection < 0)
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}

	const uint32 TargetConnectionU = static_cast<uint32>(TargetConnection);
	const uint32 PacketCount = Provider->GetPacketCount(TargetConnectionU, ConnMode);
	Out.ConnectionIndex = TargetConnectionU;
	Out.PacketCount = PacketCount;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	// Per-class replication counters over all packets. WriteBits here includes bytes the class
	// sent via the HugeObjectState path, so it is the "counter" a reassembled huge object matches.
	TUniquePtr<TraceServices::ITable<TraceServices::FNetProfilerAggregatedTypeStats>> Table(
		Provider->CreateTypeStatsAggregation(TargetConnectionU, ConnMode, 0, PacketCount - 1));
	if (Table.IsValid())
	{
		TUniquePtr<TraceServices::ITableReader<TraceServices::FNetProfilerAggregatedTypeStats>> Reader(Table->CreateReader());
		for (; Reader->IsValid(); Reader->NextRow())
		{
			const TraceServices::FNetProfilerAggregatedTypeStats* Row = Reader->GetCurrentRow();
			if (!Row)
			{
				continue;
			}
			FNetTypeStat Stat;
			Provider->ReadName(Row->TypeNameIndex,
				[&Stat](const TraceServices::FNetProfilerName& InName)
				{
					Stat.Name = InName.Name ? FString(InName.Name) : FString();
				});
			Stat.PollCount = Row->PollCount;
			Stat.WriteCount = Row->WriteCount;
			Stat.WriteBits = Row->WriteBits;
			Stat.WriteWasteBits = Row->WriteWasteBits;
			Out.Types.Add(MoveTemp(Stat));
		}
	}

	Out.Types.Sort([](const FNetTypeStat& A, const FNetTypeStat& B) { return A.WriteBits > B.WriteBits; });
	if (Out.Types.Num() > TopN)
	{
		Out.Types.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}

FNetHugeObjectsResult FInsightsTraceSession::GetNetHugeObjects(int32 ConnectionIndex, const FString& Mode, int32 TopN) const
{
	FNetHugeObjectsResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::NetDefaults::TopResults;
	}

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// EventTypeIndex -> name, and the set of event-type indices named "HugeObjectState".
	TArray<FString> EventTypeNames;
	TSet<uint32> HugeTypeIndices;
	Provider->ReadEventTypes(
		[&EventTypeNames, &HugeTypeIndices, Provider]
		(const TraceServices::FNetProfilerEventType* Types, uint64 Count)
		{
			EventTypeNames.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				const TraceServices::FNetProfilerEventType& EventType = Types[Index];
				FString Name;
				Provider->ReadName(EventType.NameIndex,
					[&Name](const TraceServices::FNetProfilerName& InName)
					{
						Name = InName.Name ? FString(InName.Name) : FString();
					});
				const int32 EventTypeIndex = static_cast<int32>(EventType.EventTypeIndex);
				if (EventTypeNames.IsValidIndex(EventTypeIndex))
				{
					if (Name == TEXT("HugeObjectState"))
					{
						HugeTypeIndices.Add(EventType.EventTypeIndex);
					}
					EventTypeNames[EventTypeIndex] = MoveTemp(Name);
				}
			}
		});

	// Resolve the target connection and its game instance (busiest in mode when negative).
	int32 TargetConnection = ConnectionIndex;
	uint32 TargetGameInstance = 0;
	bool bFoundConnection = false;
	{
		int32 BestConnection = INDEX_NONE;
		uint32 BestPackets = 0;
		TArray<uint32> GameInstanceIndices;
		Provider->ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider->ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					if (ConnectionIndex >= 0)
					{
						if (static_cast<int32>(Connection.ConnectionIndex) == ConnectionIndex)
						{
							TargetGameInstance = Connection.GameInstanceIndex;
							bFoundConnection = true;
						}
					}
					else
					{
						const uint32 Packets = Provider->GetPacketCount(Connection.ConnectionIndex, ConnMode);
						if (Packets > BestPackets)
						{
							BestPackets = Packets;
							BestConnection = static_cast<int32>(Connection.ConnectionIndex);
							TargetGameInstance = Connection.GameInstanceIndex;
							bFoundConnection = true;
						}
					}
				});
		}
		if (ConnectionIndex < 0)
		{
			TargetConnection = BestConnection;
		}
	}
	if (TargetConnection < 0 || !bFoundConnection)
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}

	const uint32 TargetConnectionU = static_cast<uint32>(TargetConnection);
	const uint32 PacketCount = Provider->GetPacketCount(TargetConnectionU, ConnMode);
	Out.ConnectionIndex = TargetConnectionU;
	Out.PacketCount = PacketCount;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	// Cache: ObjectInstanceIndex -> resolved {name, NetObjectId}.
	struct FObjectInfo
	{
		FString Name;
		uint64 NetId = 0;
	};
	TMap<uint32, FObjectInfo> ObjectCache;
	auto ResolveObject =
		[&](uint32 ObjectInstanceIndex) -> const FObjectInfo&
		{
			if (const FObjectInfo* Cached = ObjectCache.Find(ObjectInstanceIndex))
			{
				return *Cached;
			}
			FObjectInfo Info;
			Provider->ReadObject(TargetGameInstance, ObjectInstanceIndex,
				[&Info, Provider]
				(const TraceServices::FNetProfilerObjectInstance& Object)
				{
					Info.NetId = Object.NetObjectId;
					Provider->ReadName(Object.NameIndex,
						[&Info](const TraceServices::FNetProfilerName& InName)
						{
							Info.Name = InName.Name ? FString(InName.Name) : FString();
						});
				});
			if (Info.Name.IsEmpty())
			{
				Info.Name = FString::Printf(TEXT("Object_%u"), ObjectInstanceIndex);
			}
			return ObjectCache.Add(ObjectInstanceIndex, MoveTemp(Info));
		};

	// Aggregation keyed by object class name.
	struct FObjectAggregate
	{
		uint64 Count = 0;
		uint64 Bits = 0;
		uint32 MaxBits = 0;
		TSet<uint64> NetIds;
	};
	TMap<FString, FObjectAggregate> ByObject;

	struct FContentEvent
	{
		uint32 StartPos = 0;
		uint32 EndPos = 0;
		uint32 TypeIndex = 0;
		uint32 ObjectIndex = 0;
	};
	TArray<FContentEvent> Events;

	for (uint32 PacketIndex = 0; PacketIndex < PacketCount; ++PacketIndex)
	{
		Events.Reset();
		Provider->EnumeratePacketContentEventsByPosition(TargetConnectionU, ConnMode, PacketIndex, 0, MAX_uint32,
			[&Events](const TraceServices::FNetProfilerContentEvent& Event)
			{
				FContentEvent ContentEvent;
				ContentEvent.StartPos = static_cast<uint32>(Event.StartPos);
				ContentEvent.EndPos = static_cast<uint32>(Event.EndPos);
				ContentEvent.TypeIndex = Event.EventTypeIndex;
				ContentEvent.ObjectIndex = Event.ObjectInstanceIndex;
				Events.Add(ContentEvent);
			});

		for (const FContentEvent& HugeEvent : Events)
		{
			if (!HugeTypeIndices.Contains(HugeEvent.TypeIndex))
			{
				continue;
			}
			const uint32 HugeBits = (HugeEvent.EndPos > HugeEvent.StartPos) ? (HugeEvent.EndPos - HugeEvent.StartPos) : 0;
			Out.TotalHugeEvents++;
			Out.TotalHugeBits += HugeBits;

			// Find the innermost enclosing event that carries an object instance.
			const FContentEvent* BestOwner = nullptr;
			uint32 BestSpan = MAX_uint32;
			for (const FContentEvent& ContentEvent : Events)
			{
				if (ContentEvent.ObjectIndex == 0)
				{
					continue;
				}
				if (ContentEvent.StartPos <= HugeEvent.StartPos && ContentEvent.EndPos >= HugeEvent.EndPos)
				{
					const uint32 Span = ContentEvent.EndPos - ContentEvent.StartPos;
					if (Span < BestSpan)
					{
						BestSpan = Span;
						BestOwner = &ContentEvent;
					}
				}
			}

			if (!BestOwner)
			{
				Out.UnattributedHugeEvents++;
				continue;
			}

			const FObjectInfo& Info = ResolveObject(BestOwner->ObjectIndex);
			FObjectAggregate& Agg = ByObject.FindOrAdd(Info.Name);
			Agg.Count++;
			Agg.Bits += HugeBits;
			Agg.MaxBits = FMath::Max(Agg.MaxBits, HugeBits);
			Agg.NetIds.Add(Info.NetId);
		}
	}

	Out.Objects.Reserve(ByObject.Num());
	for (TPair<FString, FObjectAggregate>& ObjectEntry : ByObject)
	{
		FNetHugeObjectStat Stat;
		Stat.Name = ObjectEntry.Key;
		Stat.HugeEventCount = ObjectEntry.Value.Count;
		Stat.HugeBits = ObjectEntry.Value.Bits;
		Stat.MaxBits = ObjectEntry.Value.MaxBits;
		Stat.DistinctNetIds = ObjectEntry.Value.NetIds.Num();
		int32 SampleCount = 0;
		for (uint64 NetId : ObjectEntry.Value.NetIds)
		{
			if (SampleCount++ >= UE::InsightsMCP::NetDefaults::SampleNetIds)
			{
				break;
			}
			Stat.SampleNetIds.Add(NetId);
		}
		Out.Objects.Add(MoveTemp(Stat));
	}
	Out.Objects.Sort([](const FNetHugeObjectStat& A, const FNetHugeObjectStat& B) { return A.HugeBits > B.HugeBits; });
	if (Out.Objects.Num() > TopN)
	{
		Out.Objects.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}

FNetHugeBreakdownResult FInsightsTraceSession::GetNetHugeObjectBreakdown(int32 ConnectionIndex, const FString& Mode, int32 TopTypesN, int32 TopComponentsN, int32 Depth) const
{
	FNetHugeBreakdownResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (TopTypesN <= 0)
	{
		TopTypesN = UE::InsightsMCP::NetDefaults::TopResults;
	}
	if (TopComponentsN <= 0)
	{
		TopComponentsN = UE::InsightsMCP::NetDefaults::TopComponents;
	}
	if (Depth < 1)
	{
		Depth = 1;
	}
	if (Depth > UE::InsightsMCP::NetDefaults::MadDepth)
	{
		Depth = UE::InsightsMCP::NetDefaults::MadDepth;
	}

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// EventTypeIndex -> name, plus the set of "HugeObjectState" type indices.
	TArray<FString> EventTypeNames;
	TSet<uint32> HugeTypeIndices;
	Provider->ReadEventTypes(
		[&EventTypeNames, &HugeTypeIndices, Provider]
		(const TraceServices::FNetProfilerEventType* Types, uint64 Count)
		{
			EventTypeNames.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				const TraceServices::FNetProfilerEventType& EventType = Types[Index];
				FString Name;
				Provider->ReadName(EventType.NameIndex,
					[&Name](const TraceServices::FNetProfilerName& InName)
					{
						Name = InName.Name ? FString(InName.Name) : FString();
					});
				const int32 EventTypeIndex = static_cast<int32>(EventType.EventTypeIndex);
				if (EventTypeNames.IsValidIndex(EventTypeIndex))
				{
					if (Name == TEXT("HugeObjectState"))
					{
						HugeTypeIndices.Add(EventType.EventTypeIndex);
					}
					EventTypeNames[EventTypeIndex] = MoveTemp(Name);
				}
			}
		});

	auto ResolveTypeName =
		[&EventTypeNames](uint32 TypeIndex) -> FString
		{
			const int32 Index = static_cast<int32>(TypeIndex);
			if (EventTypeNames.IsValidIndex(Index) && !EventTypeNames[Index].IsEmpty())
			{
				return EventTypeNames[Index];
			}
			return FString::Printf(TEXT("EventType_%u"), TypeIndex);
		};

	int32 TargetConnection = ConnectionIndex;
	uint32 TargetGameInstance = 0;
	bool bFoundConnection = false;
	{
		int32 BestConnection = INDEX_NONE;
		uint32 BestPackets = 0;
		TArray<uint32> GameInstanceIndices;
		Provider->ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider->ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					if (ConnectionIndex >= 0)
					{
						if (static_cast<int32>(Connection.ConnectionIndex) == ConnectionIndex)
						{
							TargetGameInstance = Connection.GameInstanceIndex;
							bFoundConnection = true;
						}
					}
					else
					{
						const uint32 Packets = Provider->GetPacketCount(Connection.ConnectionIndex, ConnMode);
						if (Packets > BestPackets)
						{
							BestPackets = Packets;
							BestConnection = static_cast<int32>(Connection.ConnectionIndex);
							TargetGameInstance = Connection.GameInstanceIndex;
							bFoundConnection = true;
						}
					}
				});
		}
		if (ConnectionIndex < 0)
		{
			TargetConnection = BestConnection;
		}
	}
	if (TargetConnection < 0 || !bFoundConnection)
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}

	const uint32 TargetConnectionU = static_cast<uint32>(TargetConnection);
	const uint32 PacketCount = Provider->GetPacketCount(TargetConnectionU, ConnMode);
	Out.ConnectionIndex = TargetConnectionU;
	Out.PacketCount = PacketCount;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	// ObjectInstanceIndex -> object class name.
	TMap<uint32, FString> ObjectNameCache;
	auto ResolveObjectName =
		[&](uint32 ObjectInstanceIndex) -> const FString&
		{
			if (const FString* Cached = ObjectNameCache.Find(ObjectInstanceIndex))
			{
				return *Cached;
			}
			FString Name;
			Provider->ReadObject(TargetGameInstance, ObjectInstanceIndex,
				[&Name, Provider]
				(const TraceServices::FNetProfilerObjectInstance& Object)
				{
					Provider->ReadName(Object.NameIndex,
						[&Name](const TraceServices::FNetProfilerName& InName)
						{
							Name = InName.Name ? FString(InName.Name) : FString();
						});
				});
			if (Name.IsEmpty())
			{
				Name = FString::Printf(TEXT("Object_%u"), ObjectInstanceIndex);
			}
			return ObjectNameCache.Add(ObjectInstanceIndex, MoveTemp(Name));
		};

	struct FComponentAggregate
	{
		uint64 Bits = 0;
		uint64 Count = 0;
	};
	struct FTypeAggregate
	{
		uint64 InstanceCount = 0;
		uint64 TotalBits = 0;
		TMap<FString, FComponentAggregate> Components;
	};
	TMap<FString, FTypeAggregate> ByType;

	struct FContentEvent
	{
		uint32 Start = 0;
		uint32 End = 0;
		uint32 TypeIndex = 0;
		uint32 ObjectIndex = 0;
		int32 Level = 0;
	};
	TArray<FContentEvent> Events;

	for (uint32 PacketIndex = 0; PacketIndex < PacketCount; ++PacketIndex)
	{
		Events.Reset();
		Provider->EnumeratePacketContentEventsByPosition(TargetConnectionU, ConnMode, PacketIndex, 0, MAX_uint32,
			[&Events](const TraceServices::FNetProfilerContentEvent& Event)
			{
				FContentEvent ContentEvent;
				ContentEvent.Start = static_cast<uint32>(Event.StartPos);
				ContentEvent.End = static_cast<uint32>(Event.EndPos);
				ContentEvent.TypeIndex = Event.EventTypeIndex;
				ContentEvent.ObjectIndex = Event.ObjectInstanceIndex;
				ContentEvent.Level = static_cast<uint8>(Event.Level);
				Events.Add(ContentEvent);
			});

		for (const FContentEvent& HugeEvent : Events)
		{
			if (!HugeTypeIndices.Contains(HugeEvent.TypeIndex))
			{
				continue;
			}

			// Inner object = the ObjectInstance-carrying event nested in HugeEvent at the shallowest level
			// (the reassembled huge object wraps its object; fragment huges have no such child).
			const FContentEvent* Object = nullptr;
			for (const FContentEvent& ContentEvent : Events)
			{
				if (ContentEvent.ObjectIndex == 0)
				{
					continue;
				}
				if (ContentEvent.Start >= HugeEvent.Start &&
					ContentEvent.End <= HugeEvent.End &&
					&ContentEvent != &HugeEvent)
				{
					if (!Object || ContentEvent.Level < Object->Level)
					{
						Object = &ContentEvent;
					}
				}
			}
			if (!Object)
			{
				continue; // fragment huge; no inner structure to break down
			}

			Out.LogicalHugeObjects++;
			const FString& TypeName = ResolveObjectName(Object->ObjectIndex);
			FTypeAggregate& TypeAgg = ByType.FindOrAdd(TypeName);
			TypeAgg.InstanceCount++;
			TypeAgg.TotalBits += (Object->End > Object->Start) ? (Object->End - Object->Start) : 0;

			// Aggregate descendants at object.Level + Depth (Depth 1 = components, 2 = properties).
			const int32 ChildLevel = Object->Level + Depth;
			for (const FContentEvent& ChildEvent : Events)
			{
				if (ChildEvent.Level != ChildLevel)
				{
					continue;
				}
				if (ChildEvent.Start >= Object->Start &&
					ChildEvent.End <= Object->End &&
					&ChildEvent != Object)
				{
					FComponentAggregate& Comp = TypeAgg.Components.FindOrAdd(ResolveTypeName(ChildEvent.TypeIndex));
					Comp.Bits += (ChildEvent.End > ChildEvent.Start) ? (ChildEvent.End - ChildEvent.Start) : 0;
					Comp.Count++;
				}
			}
		}
	}

	Out.Types.Reserve(ByType.Num());
	for (TPair<FString, FTypeAggregate>& TypeEntry : ByType)
	{
		FNetHugeTypeBreakdown TypeBreakdown;
		TypeBreakdown.ObjectName = TypeEntry.Key;
		TypeBreakdown.HugeInstanceCount = TypeEntry.Value.InstanceCount;
		TypeBreakdown.TotalBits = TypeEntry.Value.TotalBits;
		for (TPair<FString, FComponentAggregate>& ComponentEntry : TypeEntry.Value.Components)
		{
			FNetHugeComponentStat ComponentStat;
			ComponentStat.Name = ComponentEntry.Key;
			ComponentStat.Bits = ComponentEntry.Value.Bits;
			ComponentStat.Count = ComponentEntry.Value.Count;
			TypeBreakdown.Components.Add(MoveTemp(ComponentStat));
		}
		TypeBreakdown.Components.Sort([](const FNetHugeComponentStat& A, const FNetHugeComponentStat& B) { return A.Bits > B.Bits; });
		if (TypeBreakdown.Components.Num() > TopComponentsN)
		{
			TypeBreakdown.Components.SetNum(TopComponentsN);
		}
		Out.Types.Add(MoveTemp(TypeBreakdown));
	}
	Out.Types.Sort([](const FNetHugeTypeBreakdown& A, const FNetHugeTypeBreakdown& B) { return A.TotalBits > B.TotalBits; });
	if (Out.Types.Num() > TopTypesN)
	{
		Out.Types.SetNum(TopTypesN);
	}

	Out.bSuccess = true;
	return Out;
}

FNetEventTimelineResult FInsightsTraceSession::GetNetEventTimeline(int32 ConnectionIndex, const FString& Mode, const FString& Filter, double BinSeconds, int32 TopTypesN) const
{
	FNetEventTimelineResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (BinSeconds <= 0.0)
	{
		BinSeconds = UE::InsightsMCP::NetDefaults::TimelineBinSeconds;
	}
	if (TopTypesN <= 0)
	{
		TopTypesN = UE::InsightsMCP::NetDefaults::TopResults;
	}
	Out.Filter = Filter;
	Out.BinSeconds = BinSeconds;

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// Event-type names, and the set of type indices whose name matches Filter (case-insensitive
	// substring; empty Filter matches every type). Track per-matching-type aggregates.
	TArray<FString> EventTypeNames;
	TSet<uint32> MatchTypes;
	TMap<uint32, FNetEventTypeStat> TypeStats;
	Provider->ReadEventTypes(
		[&](const TraceServices::FNetProfilerEventType* Types, uint64 Count)
		{
			EventTypeNames.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				const TraceServices::FNetProfilerEventType& EventType = Types[Index];
				FString Name;
				Provider->ReadName(EventType.NameIndex,
					[&Name](const TraceServices::FNetProfilerName& InName)
					{
						Name = InName.Name ? FString(InName.Name) : FString();
					});
				const int32 EventTypeIndex = static_cast<int32>(EventType.EventTypeIndex);
				if (EventTypeNames.IsValidIndex(EventTypeIndex))
				{
					if (Filter.IsEmpty() || Name.Contains(Filter))
					{
						MatchTypes.Add(EventType.EventTypeIndex);
					}
					EventTypeNames[EventTypeIndex] = MoveTemp(Name);
				}
			}
		});

	// Resolve the target connection (busiest in mode when negative).
	int32 TargetConnection = ConnectionIndex;
	if (TargetConnection < 0)
	{
		int32 BestConnection = INDEX_NONE;
		uint32 BestPackets = 0;
		TArray<uint32> GameInstanceIndices;
		Provider->ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider->ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					const uint32 Packets = Provider->GetPacketCount(Connection.ConnectionIndex, ConnMode);
					if (Packets > BestPackets)
					{
						BestPackets = Packets;
						BestConnection = static_cast<int32>(Connection.ConnectionIndex);
					}
				});
		}
		TargetConnection = BestConnection;
	}
	if (TargetConnection < 0)
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}

	const uint32 TargetConnectionU = static_cast<uint32>(TargetConnection);
	const uint32 PacketCount = Provider->GetPacketCount(TargetConnectionU, ConnMode);
	Out.ConnectionIndex = TargetConnectionU;
	Out.PacketCount = PacketCount;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	// Pass 1: packet timestamps (content-event enumeration doesn't carry time, so we bin by
	// the containing packet's timestamp).
	TArray<double> PacketTimes;
	PacketTimes.Reserve(PacketCount);
	double MinTime = std::numeric_limits<double>::max();
	double MaxTime = std::numeric_limits<double>::lowest();
	Provider->EnumeratePackets(TargetConnectionU, ConnMode, 0, PacketCount - 1,
		[&PacketTimes, &MinTime, &MaxTime]
		(const TraceServices::FNetProfilerPacket& Packet)
		{
			PacketTimes.Add(Packet.TimeStamp);
			MinTime = FMath::Min(MinTime, Packet.TimeStamp);
			MaxTime = FMath::Max(MaxTime, Packet.TimeStamp);
		});
	Out.StartTime = (MinTime == std::numeric_limits<double>::max()) ? 0.0 : MinTime;
	Out.EndTime = (MaxTime == std::numeric_limits<double>::lowest()) ? 0.0 : MaxTime;

	// Pass 2: per packet, sum matching content events into the packet's time bin + per-type totals.
	TMap<int64, FNetEventTimelineBin> Bins;
	for (uint32 PacketIndex = 0; PacketIndex < PacketCount; ++PacketIndex)
	{
		const double PacketTime = PacketTimes.IsValidIndex(static_cast<int32>(PacketIndex)) ? PacketTimes[PacketIndex] : Out.StartTime;
		const int64 BinIndex = static_cast<int64>(FMath::FloorToDouble((PacketTime - Out.StartTime) / BinSeconds));

		Provider->EnumeratePacketContentEventsByPosition(TargetConnectionU, ConnMode, PacketIndex, 0, MAX_uint32,
			[&](const TraceServices::FNetProfilerContentEvent& Event)
			{
				if (!MatchTypes.Contains(Event.EventTypeIndex))
				{
					return;
				}
				const uint64 EventBits = (Event.EndPos > Event.StartPos) ? (Event.EndPos - Event.StartPos) : 0;

				Out.TotalCount++;
				Out.TotalBits += EventBits;

				FNetEventTimelineBin& Bin = Bins.FindOrAdd(BinIndex);
				Bin.StartTime = Out.StartTime + BinIndex * BinSeconds;
				Bin.Count++;
				Bin.Bits += EventBits;

				FNetEventTypeStat& TypeStat = TypeStats.FindOrAdd(Event.EventTypeIndex);
				if (TypeStat.Name.IsEmpty())
				{
					TypeStat.Name = EventTypeNames.IsValidIndex(static_cast<int32>(Event.EventTypeIndex)) ? EventTypeNames[Event.EventTypeIndex] : FString::Printf(TEXT("EventType_%u"), Event.EventTypeIndex);
				}
				TypeStat.InstanceCount++;
				TypeStat.TotalBits += EventBits;
				TypeStat.MaxBits = FMath::Max<uint32>(TypeStat.MaxBits, static_cast<uint32>(EventBits));
			});
	}

	TypeStats.GenerateValueArray(Out.Types);
	Out.Types.Sort([](const FNetEventTypeStat& A, const FNetEventTypeStat& B) { return A.TotalBits > B.TotalBits; });
	if (Out.Types.Num() > TopTypesN)
	{
		Out.Types.SetNum(TopTypesN);
	}

	Bins.GenerateValueArray(Out.Bins);
	Out.Bins.Sort([](const FNetEventTimelineBin& A, const FNetEventTimelineBin& B) { return A.StartTime < B.StartTime; });

	Out.bSuccess = true;
	return Out;
}

namespace
{
	// The connection a net query reads, and its game instance: ConnectionIndex when it is not negative, else the
	// connection with the most packets in Mode. Returns false when there is no such connection.
	bool ResolveNetConnection(const TraceServices::INetProfilerProvider& Provider, int32 ConnectionIndex, TraceServices::ENetProfilerConnectionMode Mode, uint32& OutConnection, uint32& OutGameInstance)
	{
		bool bFound = false;
		uint32 BestPackets = 0;
		TArray<uint32> GameInstanceIndices;
		Provider.ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider.ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					const uint32 Packets = Provider.GetPacketCount(Connection.ConnectionIndex, Mode);
					const bool bMatch = ConnectionIndex >= 0 ? static_cast<int32>(Connection.ConnectionIndex) == ConnectionIndex : Packets > BestPackets;
					if (bMatch)
					{
						BestPackets = Packets;
						OutConnection = Connection.ConnectionIndex;
						OutGameInstance = Connection.GameInstanceIndex;
						bFound = true;
					}
				});
		}
		return bFound;
	}

	FString ReadNetName(const TraceServices::INetProfilerProvider& Provider, TraceServices::FNetProfilerNameIndexType NameIndex)
	{
		FString Name;
		Provider.ReadName(NameIndex,
			[&Name](const TraceServices::FNetProfilerName& InName)
			{
				Name = InName.Name ? FString(InName.Name) : FString();
			});
		return Name;
	}
}

FNetWasteResult FInsightsTraceSession::GetNetWaste(int32 ConnectionIndex, const FString& Mode, const FString& SortBy, int32 TopN, const FString& PropertyType) const
{
	FNetWasteResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::NetDefaults::TopResults;
	}

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");

	uint64 FNetWasteTypeStat::* SortKey = &FNetWasteTypeStat::WriteWasteBits;
	Out.SortBy = TEXT("waste_bytes");
	if (SortBy.Equals(TEXT("poll_waste"), ESearchCase::IgnoreCase))
	{
		SortKey = &FNetWasteTypeStat::PollWasteCount;
		Out.SortBy = TEXT("poll_waste");
	}
	else if (SortBy.Equals(TEXT("write_waste"), ESearchCase::IgnoreCase))
	{
		SortKey = &FNetWasteTypeStat::WriteWasteCount;
		Out.SortBy = TEXT("write_waste");
	}
	else if (SortBy.Equals(TEXT("write_bytes"), ESearchCase::IgnoreCase))
	{
		SortKey = &FNetWasteTypeStat::WriteBits;
		Out.SortBy = TEXT("write_bytes");
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	// The packets select engine frames; the provider merges the frames of all ranges, so each frame counts once.
	TArray<TraceServices::FNetProfilerPacketRange> Ranges;
	if (ConnectionIndex >= 0)
	{
		uint32 Connection = 0;
		uint32 GameInstance = 0;
		if (ResolveNetConnection(*Provider, ConnectionIndex, ConnMode, Connection, GameInstance))
		{
			Out.ConnectionIndex = static_cast<int32>(Connection);
			const uint32 PacketCount = Provider->GetPacketCount(Connection, ConnMode);
			if (PacketCount > 0)
			{
				Ranges.Add({ Connection, 0, PacketCount - 1 });
			}
		}
	}
	else
	{
		TArray<uint32> GameInstanceIndices;
		Provider->ReadGameInstances(
			[&GameInstanceIndices]
			(const TraceServices::FNetProfilerGameInstance& GameInstance)
			{
				GameInstanceIndices.Add(GameInstance.GameInstanceIndex);
			});
		for (uint32 GameInstanceIndex : GameInstanceIndices)
		{
			Provider->ReadConnections(GameInstanceIndex,
				[&](const TraceServices::FNetProfilerConnection& Connection)
				{
					const uint32 PacketCount = Provider->GetPacketCount(Connection.ConnectionIndex, ConnMode);
					if (PacketCount > 0)
					{
						Ranges.Add({ Connection.ConnectionIndex, 0, PacketCount - 1 });
					}
				});
		}
	}
	if (Ranges.IsEmpty())
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}
	Out.ConnectionCount = static_cast<uint32>(Ranges.Num());
	for (const TraceServices::FNetProfilerPacketRange& Range : Ranges)
	{
		Out.PacketCount += Range.PacketEndIndex + 1;
	}

	Out.Totals.Name = TEXT("All types");
	TOptional<TraceServices::FNetProfilerNameIndexType> PropertyTypeIndex;
	TUniquePtr<TraceServices::ITable<TraceServices::FNetProfilerAggregatedTypeStats>> Table(Provider->CreateTypeStatsAggregation(Ranges, ConnMode));
	if (Table.IsValid())
	{
		TUniquePtr<TraceServices::ITableReader<TraceServices::FNetProfilerAggregatedTypeStats>> Reader(Table->CreateReader());
		for (; Reader->IsValid(); Reader->NextRow())
		{
			const TraceServices::FNetProfilerAggregatedTypeStats* Row = Reader->GetCurrentRow();
			if (!Row)
			{
				continue;
			}
			FNetWasteTypeStat& Stat = Out.Types.AddDefaulted_GetRef();
			Stat.Name = ReadNetName(*Provider, Row->TypeNameIndex);
			Stat.PollCount = Row->PollCount;
			Stat.PollWasteCount = Row->PollWasteCount;
			Stat.WriteCount = Row->WriteCount;
			Stat.WriteWasteCount = Row->WriteWasteCount;
			Stat.WriteBits = Row->WriteBits;
			Stat.WriteWasteBits = Row->WriteWasteBits;

			Out.Totals.PollCount += Stat.PollCount;
			Out.Totals.PollWasteCount += Stat.PollWasteCount;
			Out.Totals.WriteCount += Stat.WriteCount;
			Out.Totals.WriteWasteCount += Stat.WriteWasteCount;
			Out.Totals.WriteBits += Stat.WriteBits;
			Out.Totals.WriteWasteBits += Stat.WriteWasteBits;

			if (!PropertyType.IsEmpty() && Stat.Name.Equals(PropertyType, ESearchCase::IgnoreCase))
			{
				PropertyTypeIndex = Row->TypeNameIndex;
			}
		}
	}

	Out.Types.Sort(
		[SortKey](const FNetWasteTypeStat& A, const FNetWasteTypeStat& B)
		{
			return A.*SortKey != B.*SortKey ? A.*SortKey > B.*SortKey : A.Name < B.Name;
		});
	if (Out.Types.Num() > TopN)
	{
		Out.Types.SetNum(TopN);
	}

	Out.PropertyType = PropertyType;
	if (PropertyTypeIndex.IsSet())
	{
		Out.bPropertyTypeFound = true;
		TUniquePtr<TraceServices::ITable<TraceServices::FNetProfilerAggregatedPropertyStats>> PropertyTable(Provider->CreatePropertyStatsAggregation(Ranges, ConnMode, PropertyTypeIndex.GetValue()));
		if (PropertyTable.IsValid())
		{
			TUniquePtr<TraceServices::ITableReader<TraceServices::FNetProfilerAggregatedPropertyStats>> Reader(PropertyTable->CreateReader());
			for (; Reader->IsValid(); Reader->NextRow())
			{
				const TraceServices::FNetProfilerAggregatedPropertyStats* Row = Reader->GetCurrentRow();
				if (!Row)
				{
					continue;
				}
				FNetWastePropertyStat& Stat = Out.Properties.AddDefaulted_GetRef();
				Stat.State = ReadNetName(*Provider, Row->StateNameIndex);
				Stat.Property = ReadNetName(*Provider, Row->PropertyNameIndex);
				Stat.PollCount = Row->PollCount;
			}
		}
		Out.Properties.Sort([](const FNetWastePropertyStat& A, const FNetWastePropertyStat& B) { return A.PollCount > B.PollCount; });
		if (Out.Properties.Num() > TopN)
		{
			Out.Properties.SetNum(TopN);
		}
	}

	Out.bSuccess = true;
	return Out;
}

namespace
{
namespace NetReplicationBreakdown
{
	// Scope names the NetTrace reporters write, matched as the Replication Hotspots view in TraceInsights matches them.
	const TCHAR* const RPCSizeName = TEXT("RPCSize");
	const TCHAR* const FunctionLocatorName = TEXT("FunctionLocator");
	const TCHAR* const FunctionParamsName = TEXT("FunctionParams");
	const TCHAR* const LegacyRPCName = TEXT("LegacyRPC");
	const TCHAR* const FieldHeaderName = TEXT("FieldHeader");
	const TCHAR* const NetObjectReferenceName = TEXT("NetObjectReference");
	const TCHAR* const FullNetObjectReferenceName = TEXT("FullNetObjectReference");
	const TCHAR* const TargetObjectName = TEXT("TargetObject");
	const TCHAR* const StateSuffix = TEXT("_State");
	const TCHAR* const InitOnlySuffix = TEXT("_InitOnly");
	const TCHAR* const LifetimeConditionalsSuffix = TEXT("_LifetimeConditionals");

	const TCHAR* const LifetimeConditions[] =
	{
		TEXT("None"), TEXT("InitialOnly"), TEXT("OwnerOnly"), TEXT("SkipOwner"), TEXT("SimulatedOnly"), TEXT("AutonomousOnly"),
		TEXT("SimulatedOrPhysics"), TEXT("InitialOrOwner"), TEXT("Custom"), TEXT("ReplayOrOwner"), TEXT("ReplayOnly"),
		TEXT("SimulatedOnlyNoReplay"), TEXT("SimulatedOrPhysicsNoReplay"), TEXT("SkipReplay"), TEXT("Dynamic"), TEXT("Never"), TEXT("NetGroup")
	};

	enum ERPCField : uint8
	{
		RPCSize = 1 << 0,
		RPCLocator = 1 << 1,
		RPCParams = 1 << 2,
		RPCAll = RPCSize | RPCLocator | RPCParams,
	};

	/** Whether Name is Prefix followed by Suffix, ignoring case, without building the concatenated string. */
	bool IsConcatenation(FStringView Name, FStringView Prefix, FStringView Suffix)
	{
		return Name.Len() == Prefix.Len() + Suffix.Len() && Name.StartsWith(Prefix, ESearchCase::IgnoreCase) && Name.EndsWith(Suffix, ESearchCase::IgnoreCase);
	}

	struct FReplicationEvent
	{
		TraceServices::FNetProfilerContentEvent Content{};
		FStringView Name;
		FStringView ObjectName;
		uint64 TypeId = 0;
	};

	struct FOwnerAggregate
	{
		FNetReplicationOwnerStat Stat;
		TMap<FString, FNetReplicationMemberStat> Members;
	};

	enum EGroup { Properties = 0, RPCs = 1 };

	/**
	 * Adds the properties and RPCs of one packet's content events to Owners. Mirrors the classification of
	 * FNetReplicationStats::AddPacket in TraceInsights: a property is a child of an object's _State, _InitOnly or
	 * _LifetimeConditionals scope (also under a lifetime-condition scope), and an RPC is a scope with RPCSize,
	 * FunctionLocator and FunctionParams children, or a legacy RPC with LegacyRPC and FieldHeader children. An RPC
	 * counts under its target object when it names one. Each member counts its inclusive bits.
	 * ponytail: a copy of those rules without the payload tree; change both together, or move the rules into
	 * TraceServices when a second copy would be needed.
	 */
	void AddPacket(TConstArrayView<FReplicationEvent> Events, TMap<TPair<FString, uint64>, FOwnerAggregate> (&Owners)[2])
	{
		struct FScope
		{
			int32 Parent = INDEX_NONE;
			int32 Object = INDEX_NONE;
			int32 TargetObject = INDEX_NONE;
			uint8 RPCFields = 0;
			bool bHasLegacyRPCMarker = false;
			bool bHasLegacyFieldHeader = false;
			bool bInsideRPC = false;
			bool bInsideProperty = false;
			bool bIsProperty = false;
		};
		TArray<FScope, TInlineAllocator<64>> Scopes;
		Scopes.SetNum(Events.Num());
		TArray<int32, TInlineAllocator<32>> Stack;

		// Pass 1: the parent and owning object of each scope, and the RPC markers among its children.
		for (int32 Index = 0; Index < Events.Num(); ++Index)
		{
			const FReplicationEvent& Event = Events[Index];
			while (!Stack.IsEmpty() && Events[Stack.Last()].Content.Level >= Event.Content.Level)
			{
				Stack.Pop(EAllowShrinking::No);
			}

			FScope& Scope = Scopes[Index];
			Scope.Parent = Stack.IsEmpty() ? INDEX_NONE : Stack.Last();
			Scope.Object = Scope.Parent != INDEX_NONE ? Scopes[Scope.Parent].Object : INDEX_NONE;
			if (Event.Content.ObjectInstanceIndex != 0)
			{
				if (Scope.Object == INDEX_NONE || Events[Scope.Object].Content.ObjectInstanceIndex != Event.Content.ObjectInstanceIndex)
				{
					Scope.Object = Index;
				}

				// An object under TargetObject > FullNetObjectReference [> NetObjectReference] is the target of the RPC above.
				int32 Reference = Scope.Parent;
				if (Reference != INDEX_NONE && Events[Reference].Name == NetObjectReferenceName)
				{
					Reference = Scopes[Reference].Parent;
				}
				if (Reference != INDEX_NONE && Events[Reference].Name == FullNetObjectReferenceName)
				{
					const int32 Target = Scopes[Reference].Parent;
					if (Target != INDEX_NONE && Events[Target].Name == TargetObjectName && Scopes[Target].Parent != INDEX_NONE)
					{
						Scopes[Scopes[Target].Parent].TargetObject = Index;
					}
				}
			}
			if (Scope.Parent != INDEX_NONE)
			{
				FScope& Parent = Scopes[Scope.Parent];
				if (Event.Name == RPCSizeName)
				{
					Parent.RPCFields |= RPCSize;
				}
				else if (Event.Name == FunctionLocatorName)
				{
					Parent.RPCFields |= RPCLocator;
				}
				else if (Event.Name == FunctionParamsName)
				{
					Parent.RPCFields |= RPCParams;
				}
				else if (Event.Name == LegacyRPCName)
				{
					Parent.bHasLegacyRPCMarker = true;
				}
				else if (Event.Name == FieldHeaderName)
				{
					Parent.bHasLegacyFieldHeader = true;
				}
			}

			if (!Event.Content.bIsCommitSummary)
			{
				Stack.Add(Index);
			}
		}

		const auto AddMember =
			[&Owners](EGroup Group, const FReplicationEvent& Object, FStringView MemberName, uint64 Bits)
			{
				const FStringView OwnerName = Object.ObjectName.IsEmpty() ? Object.Name : Object.ObjectName;
				FOwnerAggregate& Owner = Owners[Group].FindOrAdd(TPair<FString, uint64>(FString(OwnerName), Object.TypeId));
				Owner.Stat.Name = FString(OwnerName);
				Owner.Stat.TypeId = Object.TypeId;
				++Owner.Stat.Count;
				Owner.Stat.TotalBits += Bits;
				FNetReplicationMemberStat& Member = Owner.Members.FindOrAdd(FString(MemberName));
				Member.Name = FString(MemberName);
				++Member.Count;
				Member.TotalBits += Bits;
				Member.MaxBits = FMath::Max(Member.MaxBits, Bits);
			};

		// Pass 2: classify each scope as a property, an RPC, or neither, top down.
		for (int32 Index = 0; Index < Events.Num(); ++Index)
		{
			const FReplicationEvent& Event = Events[Index];
			FScope& Scope = Scopes[Index];
			const FScope* Parent = Scope.Parent != INDEX_NONE ? &Scopes[Scope.Parent] : nullptr;
			const bool bIsLegacyRPC = Scope.bHasLegacyRPCMarker && Scope.bHasLegacyFieldHeader;
			const bool bIsRPC = Scope.RPCFields == RPCAll || bIsLegacyRPC;
			Scope.bInsideRPC = bIsRPC || (Parent && Parent->bInsideRPC);
			Scope.bInsideProperty = Parent && (Parent->bIsProperty || Parent->bInsideProperty);
			const uint32 Start = Event.Content.StartPos;
			const uint32 End = Event.Content.EndPos;
			if (Event.Content.bIsCommitSummary || End < Start)
			{
				continue;
			}

			if (!Scope.bInsideRPC && !Scope.bInsideProperty && Scope.Object != INDEX_NONE && Scope.Object != Index && Parent && Event.Content.ObjectInstanceIndex == 0)
			{
				const FReplicationEvent& Object = Events[Scope.Object];
				const FStringView OwnerName = Object.ObjectName.IsEmpty() ? Object.Name : Object.ObjectName;
				int32 StateIndex = Scope.Parent;
				bool bConditionScope = false;
				for (const TCHAR* Condition : LifetimeConditions)
				{
					bConditionScope |= Event.Name == Condition;
					if (Events[Scope.Parent].Name == Condition)
					{
						StateIndex = Parent->Parent;
					}
				}
				if (StateIndex != INDEX_NONE)
				{
					const FStringView StateName = Events[StateIndex].Name;
					const bool bIsLifetimeConditionalsState = IsConcatenation(StateName, OwnerName, LifetimeConditionalsSuffix);
					const bool bIsConditionWrapper = bConditionScope && StateIndex == Scope.Parent && bIsLifetimeConditionalsState;
					Scope.bIsProperty = !bIsConditionWrapper && (IsConcatenation(StateName, OwnerName, StateSuffix) || IsConcatenation(StateName, OwnerName, InitOnlySuffix) ||
						bIsLifetimeConditionalsState || IsConcatenation(StateName, OwnerName, Event.Name));
					if (Scope.bIsProperty)
					{
						AddMember(Properties, Object, Event.Name, End - Start);
					}
				}
			}

			if (bIsRPC)
			{
				const int32 RPCObject = Scope.TargetObject != INDEX_NONE ? Scope.TargetObject : Scope.Object;
				FReplicationEvent Unknown;
				Unknown.Name = TEXT("Unknown object type");
				AddMember(RPCs, RPCObject != INDEX_NONE ? Events[RPCObject] : Unknown, Event.Name, End - Start);
			}
		}
	}
}
}

FNetReplicationBreakdownResult FInsightsTraceSession::GetNetReplicationBreakdown(int32 ConnectionIndex, const FString& Mode, const FString& Filter, int32 TopOwnersN, int32 TopMembersN) const
{
	using namespace NetReplicationBreakdown;

	FNetReplicationBreakdownResult Out;

	if (!bNetModeEnabled || !AnalysisSession.IsValid())
	{
		Out.ErrorMessage = TEXT("net data not analyzed");
		return Out;
	}
	if (TopOwnersN <= 0)
	{
		TopOwnersN = UE::InsightsMCP::NetDefaults::TopResults;
	}
	if (TopMembersN <= 0)
	{
		TopMembersN = UE::InsightsMCP::NetDefaults::TopComponents;
	}

	const bool bIncoming = Mode.Equals(TEXT("incoming"), ESearchCase::IgnoreCase);
	const TraceServices::ENetProfilerConnectionMode ConnMode = bIncoming ? TraceServices::Incoming : TraceServices::Outgoing;
	Out.Mode = bIncoming ? TEXT("incoming") : TEXT("outgoing");
	Out.Filter = Filter;

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);

	const TraceServices::INetProfilerProvider* Provider = TraceServices::ReadNetProfilerProvider(*AnalysisSession);
	if (!Provider || Provider->GetNetTraceVersion() == 0)
	{
		Out.ErrorMessage = TEXT("no net data");
		return Out;
	}
	Out.NetTraceVersion = Provider->GetNetTraceVersion();

	uint32 Connection = 0;
	uint32 GameInstance = 0;
	if (!ResolveNetConnection(*Provider, ConnectionIndex, ConnMode, Connection, GameInstance))
	{
		Out.ErrorMessage = TEXT("no connection with packets in this mode");
		return Out;
	}
	const uint32 PacketCount = Provider->GetPacketCount(Connection, ConnMode);
	Out.ConnectionIndex = Connection;
	Out.PacketCount = PacketCount;
	if (PacketCount == 0)
	{
		Out.bSuccess = true;
		return Out;
	}

	// Filled once, so the name views in FReplicationEvent stay valid for the whole query.
	TArray<FString> Names;
	Provider->ReadNames(
		[&Names](const TraceServices::FNetProfilerName* InNames, uint64 Count)
		{
			Names.SetNum(static_cast<int32>(Count));
			for (uint64 Index = 0; Index < Count; ++Index)
			{
				Names[static_cast<int32>(Index)] = InNames[Index].Name ? InNames[Index].Name : TEXT("");
			}
		});

	const uint32 ObjectCount = Provider->GetObjectCount(GameInstance);
	TMap<uint32, TraceServices::FNetProfilerObjectInstance> Objects;
	TMap<TPair<FString, uint64>, FOwnerAggregate> Owners[2];
	TArray<FReplicationEvent> Events;
	Provider->EnumeratePackets(Connection, ConnMode, 0, PacketCount - 1,
		[&](const TraceServices::FNetProfilerPacket& Packet)
		{
			Events.Reset();
			if (Packet.EventCount > 0 && Packet.EventCount - 1 <= MAX_uint32 - Packet.StartEventIndex)
			{
				Provider->EnumeratePacketContentEventsByIndex(Connection, ConnMode, Packet.StartEventIndex, Packet.StartEventIndex + Packet.EventCount - 1,
					[&](const TraceServices::FNetProfilerContentEvent& Content)
					{
						FReplicationEvent& Event = Events.AddDefaulted_GetRef();
						Event.Content = Content;
						Event.Name = Names.IsValidIndex(Content.NameIndex) ? FStringView(Names[Content.NameIndex]) : FStringView(TEXT("Unknown scope"));
						if (Content.ObjectInstanceIndex > 0 && Content.ObjectInstanceIndex < ObjectCount)
						{
							const TraceServices::FNetProfilerObjectInstance* Object = Objects.Find(Content.ObjectInstanceIndex);
							if (!Object)
							{
								Provider->ReadObject(GameInstance, Content.ObjectInstanceIndex,
									[&Objects](const TraceServices::FNetProfilerObjectInstance& InObject)
									{
										Objects.Add(InObject.ObjectIndex, InObject);
									});
								Object = Objects.Find(Content.ObjectInstanceIndex);
							}
							if (Object)
							{
								Event.ObjectName = Names.IsValidIndex(Object->NameIndex) ? FStringView(Names[Object->NameIndex]) : Event.Name;
								Event.TypeId = Object->TypeId;
							}
						}
					});
			}
			AddPacket(Events, Owners);
		});

	for (int32 Group = 0; Group < 2; ++Group)
	{
		TArray<FNetReplicationOwnerStat>& OutOwners = Group == Properties ? Out.ObjectTypes : Out.RPCs;
		uint64& GroupBits = Group == Properties ? Out.PropertyBits : Out.RPCBits;
		for (TPair<TPair<FString, uint64>, FOwnerAggregate>& Pair : Owners[Group])
		{
			FOwnerAggregate& Owner = Pair.Value;
			GroupBits += Owner.Stat.TotalBits;
			if (!Filter.IsEmpty() && !Owner.Stat.Name.Contains(Filter, ESearchCase::IgnoreCase))
			{
				continue;
			}
			Owner.Members.GenerateValueArray(Owner.Stat.Members);
			Owner.Stat.Members.Sort([](const FNetReplicationMemberStat& A, const FNetReplicationMemberStat& B) { return A.TotalBits > B.TotalBits; });
			if (Owner.Stat.Members.Num() > TopMembersN)
			{
				Owner.Stat.Members.SetNum(TopMembersN);
			}
			OutOwners.Add(MoveTemp(Owner.Stat));
		}
		OutOwners.Sort([](const FNetReplicationOwnerStat& A, const FNetReplicationOwnerStat& B) { return A.TotalBits > B.TotalBits; });
		if (OutOwners.Num() > TopOwnersN)
		{
			OutOwners.SetNum(TopOwnersN);
		}
	}

	Out.bSuccess = true;
	return Out;
}

namespace
{
	// Resolves a [StartTime, EndTime] window for the Verse tools: negative bounds mean the session's
	// start / end, and an inverted window is swapped.
	void ResolveVerseWindow(const TraceServices::IAnalysisSession& Session, double& InOutStart, double& InOutEnd)
	{
		const double Duration = Session.GetDurationSeconds();
		if (InOutStart < 0.0)
		{
			InOutStart = 0.0;
		}
		if (InOutEnd < 0.0)
		{
			InOutEnd = Duration;
		}
		if (InOutEnd < InOutStart)
		{
			Swap(InOutStart, InOutEnd);
		}
	}

	// Must be called under the session read scope. Fills OutError and returns null when the official
	// pass produced no Verse timeline.
	const TraceServices::ITimingProfilerProvider* ReadVerseTimingProvider(const TraceServices::IAnalysisSession& Session, uint32& OutTimelineIndex, FString& OutError)
	{
		const TraceServices::ITimingProfilerProvider* Provider = TraceServices::ReadTimingProfilerProvider(Session);
		if (Provider == nullptr || !Provider->HasVerseTiming() || !Provider->GetVerseTimelineIndex(OutTimelineIndex))
		{
			OutError = TEXT("The Verse timeline is unavailable in this analysis session.");
			return nullptr;
		}
		return Provider;
	}

	bool IsVerseTimer(const TraceServices::FTimingProfilerTimer* Timer)
	{
		return Timer != nullptr && Timer->Type == TraceServices::ETimingProfilerTimerType::VerseSampling && Timer->Name != nullptr;
	}

	// FVerseAnalyzer appends one of two marker timers as the innermost event of every sampled stack:
	// ">bytecode" (whose metadata carries the source line) or ">native" (whose metadata carries the line
	// of the Verse call when the sample has one). They hold the sample's self
	// time, so the tools fold them into the enclosing function instead of listing them as functions.
	bool IsVerseBytecodeMarker(const TraceServices::FTimingProfilerTimer& Timer)
	{
		return FCString::Strcmp(Timer.Name, TEXT(">bytecode")) == 0;
	}

	bool IsVerseNativeMarker(const TraceServices::FTimingProfilerTimer& Timer)
	{
		return FCString::Strcmp(Timer.Name, TEXT(">native")) == 0;
	}

	bool IsVerseMarkerTimer(const TraceServices::FTimingProfilerTimer* Timer)
	{
		return IsVerseTimer(Timer) && (IsVerseBytecodeMarker(*Timer) || IsVerseNativeMarker(*Timer));
	}

	bool IsVerseFunctionTimer(const TraceServices::FTimingProfilerTimer* Timer)
	{
		return IsVerseTimer(Timer) && !IsVerseBytecodeMarker(*Timer) && !IsVerseNativeMarker(*Timer);
	}

	// Ids of the Verse function timers named FunctionName exactly or, when there are none, of those whose name contains it
	// (case-insensitive).
	TArray<uint32> FindVerseFunctionsByName(const TraceServices::ITimingProfilerTimerReader& TimerReader, const FString& FunctionName)
	{
		TArray<uint32> ExactMatches;
		TArray<uint32> SubstringMatches;
		const uint32 TimerCount = TimerReader.GetTimerCount();
		for (uint32 Id = 0; Id < TimerCount; ++Id)
		{
			const TraceServices::FTimingProfilerTimer* Timer = TimerReader.GetTimer(Id);
			if (!IsVerseFunctionTimer(Timer))
			{
				continue;
			}
			if (FunctionName.Equals(Timer->Name, ESearchCase::CaseSensitive))
			{
				ExactMatches.Add(Id);
			}
			else if (FCString::Stristr(Timer->Name, *FunctionName) != nullptr)
			{
				SubstringMatches.Add(Id);
			}
		}
		if (!ExactMatches.IsEmpty())
		{
			return ExactMatches;
		}
		return SubstringMatches;
	}

	// Time a function spends in its own code, read from its direct marker children. The aggregation's
	// exclusive time is near zero for every Verse function because a marker is always the innermost event.
	struct FVerseSelfTime
	{
		double Seconds = 0.0;
		uint64 BytecodeSampleCount = 0;
		uint64 NativeSampleCount = 0;
	};

	void AddVerseMarkerSamples(FVerseSelfTime& SelfTime, const TraceServices::FTimingProfilerTimer& Marker, double Seconds, uint64 Count)
	{
		SelfTime.Seconds += Seconds;
		if (IsVerseBytecodeMarker(Marker))
		{
			SelfTime.BytecodeSampleCount += Count;
		}
		else
		{
			SelfTime.NativeSampleCount += Count;
		}
	}

	// Walks the Verse timeline over [StartTime, EndTime] once and attributes each marker leaf to the
	// function directly enclosing it, keyed by that function's timer id.
	void CollectVerseSelfTimes(const TraceServices::ITimingProfilerProvider& Provider, uint32 TimelineIndex, double StartTime, double EndTime, TMap<uint32, FVerseSelfTime>& OutSelfTimes)
	{
		const TraceServices::ITimingProfilerTimerReader& TimerReader = Provider.GetTimerReader();
		TArray<uint32> Stack; // timer index per depth of the event being enumerated
		Provider.ReadTimeline(TimelineIndex,
			[&Provider, &TimerReader, &Stack, &OutSelfTimes, StartTime, EndTime]
			(const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
			{
				Timeline.EnumerateEvents(StartTime, EndTime,
					[&Provider, &TimerReader, &Stack, &OutSelfTimes, StartTime, EndTime]
					(double EventStart, double EventEnd, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
					{
						Stack.SetNum(static_cast<int32>(Depth), EAllowShrinking::No);
						Stack.Add(Event.TimerIndex);
						if (Depth == 0)
						{
							return TraceServices::EEventEnumerate::Continue;
						}
						// Markers carrying a line are metadata timers (bit-inverted ids). Resolve them through the provider:
						// the timer reader's metadata accessors are no-op defaults.
						const TraceServices::FTimingProfilerTimer* Marker = TimerReader.GetTimer(Provider.GetOriginalTimerIdFromMetadata(Event.TimerIndex));
						if (!IsVerseMarkerTimer(Marker))
						{
							return TraceServices::EEventEnumerate::Continue;
						}
						const uint32 FunctionId = Stack[static_cast<int32>(Depth) - 1];
						if (!IsVerseFunctionTimer(TimerReader.GetTimer(FunctionId)))
						{
							return TraceServices::EEventEnumerate::Continue;
						}
						const double Seconds = FMath::Max(0.0, FMath::Min(EventEnd, EndTime) - FMath::Max(EventStart, StartTime));
						AddVerseMarkerSamples(OutSelfTimes.FindOrAdd(FunctionId), *Marker, Seconds, 1);
						return TraceServices::EEventEnumerate::Continue;
					});
			});
	}

	// The lines of the native calls sampled in (StartTime, EndTime], keyed by native and caller timer ids, most sampled first.
	using FVerseCallLinesMap = TMap<TPair<uint32, uint32>, TArray<FVerseCallLine>>;

	FVerseCallLinesMap CollectVerseCallLines(const TraceServices::ITimingProfilerProvider& Provider, double StartTime, double EndTime)
	{
		TArray<uint32> Counts;
		Provider.CountVerseNativeCallSamples(StartTime, EndTime, Counts);

		FVerseCallLinesMap CallLines;
		for (int32 CallSiteId = 0; CallSiteId < Counts.Num(); ++CallSiteId)
		{
			const TraceServices::FVerseNativeCallSite* CallSite = Counts[CallSiteId] > 0 ? Provider.GetVerseNativeCallSite(static_cast<uint32>(CallSiteId)) : nullptr;
			if (CallSite != nullptr && CallSite->CallerTimerId != TraceServices::FVerseNativeCallSite::NoCaller)
			{
				CallLines.FindOrAdd(TPair<uint32, uint32>(CallSite->NativeTimerId, CallSite->CallerTimerId)).Add(FVerseCallLine{ .Line = CallSite->Line, .SampleCount = Counts[CallSiteId] });
			}
		}
		for (TPair<TPair<uint32, uint32>, TArray<FVerseCallLine>>& Pair : CallLines)
		{
			Pair.Value.Sort([](const FVerseCallLine& A, const FVerseCallLine& B)
			{
				return A.SampleCount != B.SampleCount ? A.SampleCount > B.SampleCount : A.Line < B.Line;
			});
		}
		return CallLines;
	}

	enum class EVerseCallTreeDirection : uint8
	{
		Callers,
		Callees,
	};

	// Emits Root's children as call-tree entries, top TopN by inclusive time, each with up to TopN call lines between it and Root.
	// Marker children are folded into OutSelfTime when it is given and dropped otherwise (a callers tree never has any).
	void FillVerseCallTreeEntries(const TraceServices::FTimingProfilerButterflyNode& Root, EVerseCallTreeDirection Direction, int32 TopN, TArray<FVerseCallTreeEntry>& OutEntries,
		FVerseSelfTime* OutSelfTime, const FVerseCallLinesMap& CallLines)
	{
		for (const TraceServices::FTimingProfilerButterflyNode* Child : Root.Children)
		{
			if (Child == nullptr || !IsVerseTimer(Child->Timer))
			{
				continue;
			}
			if (IsVerseMarkerTimer(Child->Timer))
			{
				if (OutSelfTime != nullptr)
				{
					AddVerseMarkerSamples(*OutSelfTime, *Child->Timer, Child->InclusiveTime, Child->Count);
				}
				continue;
			}
			FVerseCallTreeEntry& Entry = OutEntries.AddDefaulted_GetRef();
			Entry.Name = Child->Timer->Name;
			Entry.File = Child->Timer->File != nullptr ? Child->Timer->File : TEXT("");
			Entry.DefinitionLine = Child->Timer->Line;
			Entry.Count = Child->Count;
			Entry.InclusiveMs = Child->InclusiveTime * 1000.0;
			if (Root.Timer != nullptr)
			{
				const TPair<uint32, uint32> NativeAndCaller = (Direction == EVerseCallTreeDirection::Callers)
					? TPair<uint32, uint32>(Root.Timer->Id, Child->Timer->Id)
					: TPair<uint32, uint32>(Child->Timer->Id, Root.Timer->Id);
				if (const TArray<FVerseCallLine>* Lines = CallLines.Find(NativeAndCaller))
				{
					Entry.CallLines.Append(Lines->GetData(), FMath::Min(Lines->Num(), TopN));
				}
			}
		}
		OutEntries.Sort([](const FVerseCallTreeEntry& A, const FVerseCallTreeEntry& B) { return A.InclusiveMs > B.InclusiveMs; });
		if (OutEntries.Num() > TopN)
		{
			OutEntries.SetNum(TopN);
		}
	}

	// Reads the Line field of a Verse sample marker's metadata: a CBOR map {"Offset": int, "Line": int}
	// written by FVerseAnalyzer, whose FCborWriter encodes the char keys as short byte strings. Returns
	// false when the payload has another shape.
	bool DecodeVerseSampleLine(TArrayView<const uint8> Cbor, int32& OutLine)
	{
		const uint8* Data = Cbor.GetData();
		const int32 Len = Cbor.Num();
		if (Len < 1 || (Data[0] >> 5) != 5 || (Data[0] & 0x1F) >= 24)
		{
			return false;
		}
		const int32 EntryCount = Data[0] & 0x1F;
		int32 Offset = 1;
		for (int32 Entry = 0; Entry < EntryCount; ++Entry)
		{
			if (Offset >= Len)
			{
				return false;
			}
			const uint8 KeyMajor = Data[Offset] >> 5;
			const int32 KeyLen = Data[Offset] & 0x1F;
			if ((KeyMajor != 2 && KeyMajor != 3) || KeyLen >= 24 || Offset + 1 + KeyLen > Len)
			{
				return false;
			}
			++Offset;
			const bool bIsLine = KeyLen == 4 && FMemory::Memcmp(Data + Offset, "Line", 4) == 0;
			Offset += KeyLen;
			if (bIsLine)
			{
				uint64 Value = 0;
				if (!TraceAnalysisCore::DecodeCborUint(Data, Len, Offset, Value))
				{
					return false;
				}
				OutLine = static_cast<int32>(Value);
				return true;
			}
			if (!TraceAnalysisCore::SkipCborPrimitive(Data, Len, Offset))
			{
				return false;
			}
		}
		return false;
	}
}

bool FInsightsTraceSession::IsVerseAnalysisAvailable(FString& OutError) const
{
	if (!bVerseModeEnabled || !AnalysisSession.IsValid())
	{
		OutError = UE::InsightsMCP::VerseErrors::NotEnabled;
		return false;
	}
	if (VerseSampleCount == 0)
	{
		OutError = UE::InsightsMCP::VerseErrors::NoSamples;
		return false;
	}
	return true;
}

FVerseSummaryResult FInsightsTraceSession::GetVerseSummary(double StartTime, double EndTime, int32 TopN, const FString& SortBy, const FString& Filter) const
{
	FVerseSummaryResult Out;
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::VerseDefaults::TopResults;
	}
	if (!IsVerseAnalysisAvailable(Out.ErrorMessage))
	{
		return Out;
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	uint32 TimelineIndex = 0;
	const TraceServices::ITimingProfilerProvider* Provider = ReadVerseTimingProvider(*AnalysisSession, TimelineIndex, Out.ErrorMessage);
	if (Provider == nullptr)
	{
		return Out;
	}

	ResolveVerseWindow(*AnalysisSession, StartTime, EndTime);
	Out.StartTime = StartTime;
	Out.EndTime = EndTime;

	Provider->EnumerateVerseSamplePoints(StartTime, EndTime,
		[&Out](const TraceServices::FVerseSamplePoint& Sample)
		{
			++Out.SampleCount;
			if (Sample.Type == TraceServices::EVerseSampleType::Bytecode)
			{
				++Out.BytecodeSampleCount;
			}
			else
			{
				++Out.NativeSampleCount;
			}
			return TraceServices::EEnumerateResult::Continue;
		});

	TMap<uint32, FVerseSelfTime> SelfTimes;
	CollectVerseSelfTimes(*Provider, TimelineIndex, StartTime, EndTime, SelfTimes);

	// Leaving CpuThreadFilter / GpuQueueFilter unset excludes every CPU thread and GPU queue, so
	// the aggregation covers the Verse sampling timeline alone.
	TraceServices::FCreateAggregationParams Params;
	Params.IntervalStart = StartTime;
	Params.IntervalEnd = EndTime;
	Params.bIncludeVerseSampling = true;
	TUniquePtr<TraceServices::ITimingProfilerAggregation> Aggregation = Provider->CreateTimerAggregation(Params);
	if (!Aggregation.IsValid())
	{
		Out.ErrorMessage = TEXT("Verse aggregation failed.");
		return Out;
	}

	TUniquePtr<TraceServices::ITableReader<TraceServices::FTimingProfilerAggregatedStats>> Reader(Aggregation->GetTable().CreateReader());
	while (Reader.IsValid() && Reader->IsValid())
	{
		const TraceServices::FTimingProfilerAggregatedStats* Row = Reader->GetCurrentRow();
		Reader->NextRow();
		if (Row == nullptr || !IsVerseFunctionTimer(Row->Timer) || Row->InstanceCount == 0)
		{
			continue;
		}
		const FString Name(Row->Timer->Name);
		if (!Filter.IsEmpty() && !Name.Contains(Filter, ESearchCase::IgnoreCase))
		{
			continue;
		}
		const FVerseSelfTime* SelfTime = SelfTimes.Find(Row->Timer->Id);
		FVerseFunctionStat& Stat = Out.Functions.AddDefaulted_GetRef();
		Stat.Name = Name;
		Stat.File = Row->Timer->File != nullptr ? Row->Timer->File : TEXT("");
		Stat.DefinitionLine = Row->Timer->Line;
		Stat.InstanceCount = Row->InstanceCount;
		Stat.TotalInclusiveMs = Row->TotalInclusiveTime * 1000.0;
		// The aggregation's exclusive time only covers gaps between samples; the function's own time
		// sits in its marker children.
		Stat.TotalExclusiveMs = (Row->TotalExclusiveTime + (SelfTime != nullptr ? SelfTime->Seconds : 0.0)) * 1000.0;
		Stat.MaxInclusiveMs = Row->MaxInclusiveTime > 0.0 ? Row->MaxInclusiveTime * 1000.0 : 0.0;
		Stat.AvgInclusiveMs = Row->AverageInclusiveTime * 1000.0;
		if (SelfTime != nullptr)
		{
			Stat.BytecodeSampleCount = SelfTime->BytecodeSampleCount;
			Stat.NativeSampleCount = SelfTime->NativeSampleCount;
		}
	}

	Out.FunctionCount = Out.Functions.Num();
	if (SortBy.Equals(TEXT("total_exclusive"), ESearchCase::IgnoreCase))
	{
		Out.Functions.Sort([](const FVerseFunctionStat& A, const FVerseFunctionStat& B) { return A.TotalExclusiveMs > B.TotalExclusiveMs; });
	}
	else if (SortBy.Equals(TEXT("max_inclusive"), ESearchCase::IgnoreCase))
	{
		Out.Functions.Sort([](const FVerseFunctionStat& A, const FVerseFunctionStat& B) { return A.MaxInclusiveMs > B.MaxInclusiveMs; });
	}
	else if (SortBy.Equals(TEXT("count"), ESearchCase::IgnoreCase))
	{
		Out.Functions.Sort([](const FVerseFunctionStat& A, const FVerseFunctionStat& B) { return A.InstanceCount > B.InstanceCount; });
	}
	else
	{
		Out.Functions.Sort([](const FVerseFunctionStat& A, const FVerseFunctionStat& B) { return A.TotalInclusiveMs > B.TotalInclusiveMs; });
	}
	if (Out.Functions.Num() > TopN)
	{
		Out.Functions.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}

FVerseCallTreeResult FInsightsTraceSession::GetVerseCallTree(const FString& FunctionName, const FString& File, int32 DefinitionLine, double StartTime, double EndTime, int32 TopN) const
{
	FVerseCallTreeResult Out;
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::VerseDefaults::TopCallTreeEntries;
	}
	if (FunctionName.TrimStartAndEnd().IsEmpty())
	{
		Out.ErrorMessage = TEXT("function_name must not be empty. Use trace_verse_summary to list Verse functions.");
		return Out;
	}
	if (!IsVerseAnalysisAvailable(Out.ErrorMessage))
	{
		return Out;
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	uint32 TimelineIndex = 0;
	const TraceServices::ITimingProfilerProvider* Provider = ReadVerseTimingProvider(*AnalysisSession, TimelineIndex, Out.ErrorMessage);
	if (Provider == nullptr)
	{
		return Out;
	}

	// Verse functions have a timer per name, file and definition line, so several can share a name; File and DefinitionLine
	// narrow them down.
	const TraceServices::ITimingProfilerTimerReader& TimerReader = Provider->GetTimerReader();
	TArray<uint32> Candidates = FindVerseFunctionsByName(TimerReader, FunctionName);
	const int32 MatchCount = Candidates.Num();
	// An exact file wins over files that only contain it, so foo.verse can be picked apart from Sub/foo.verse. Like the exact
	// name, that's decided before DefinitionLine filters.
	if (!File.IsEmpty())
	{
		auto IsExactFile = [&TimerReader, &File](uint32 Id)
		{
			const TCHAR* TimerFile = TimerReader.GetTimer(Id)->File;
			return TimerFile != nullptr && File.Equals(TimerFile, ESearchCase::IgnoreCase);
		};
		if (Candidates.ContainsByPredicate(IsExactFile))
		{
			Candidates.RemoveAll([&IsExactFile](uint32 Id) { return !IsExactFile(Id); });
		}
		else
		{
			Candidates.RemoveAll([&TimerReader, &File](uint32 Id)
			{
				const TCHAR* TimerFile = TimerReader.GetTimer(Id)->File;
				return TimerFile == nullptr || FCString::Stristr(TimerFile, *File) == nullptr;
			});
		}
	}
	if (DefinitionLine > 0)
	{
		Candidates.RemoveAll([&TimerReader, DefinitionLine](uint32 Id) { return TimerReader.GetTimer(Id)->Line != static_cast<uint32>(DefinitionLine); });
	}
	if (Candidates.IsEmpty())
	{
		if (MatchCount == 0)
		{
			Out.ErrorMessage = FString::Printf(TEXT("No Verse function matches '%s'. Use trace_verse_summary to list them."), *FunctionName);
		}
		else
		{
			TArray<FString> Filters;
			if (!File.IsEmpty())
			{
				Filters.Add(FString::Printf(TEXT("file '%s'"), *File));
			}
			if (DefinitionLine > 0)
			{
				Filters.Add(FString::Printf(TEXT("definition line %d"), DefinitionLine));
			}
			Out.ErrorMessage = FString::Printf(TEXT("%d Verse functions match '%s', none with %s. Use trace_verse_summary to list them."), MatchCount, *FunctionName, *FString::Join(Filters, TEXT(" and ")));
		}
		return Out;
	}
	if (Candidates.Num() > UE::InsightsMCP::VerseDefaults::MaxCallTreeCandidates)
	{
		Out.ErrorMessage = FString::Printf(TEXT("%d Verse functions match '%s', more than the %d a call tree compares. Pass the exact name, a file or a definition_line; use trace_verse_summary to list them."),
			Candidates.Num(), *FunctionName, UE::InsightsMCP::VerseDefaults::MaxCallTreeCandidates);
		return Out;
	}

	ResolveVerseWindow(*AnalysisSession, StartTime, EndTime);
	Out.StartTime = StartTime;
	Out.EndTime = EndTime;

	TraceServices::FCreateButterflyParams Params;
	Params.IntervalStart = StartTime;
	Params.IntervalEnd = EndTime;
	Params.bIncludeVerseSampling = true;
	TUniquePtr<TraceServices::ITimingProfilerButterfly> Butterfly(Provider->CreateButterfly(Params));
	if (!Butterfly.IsValid())
	{
		Out.ErrorMessage = TEXT("Verse call-tree aggregation failed.");
		return Out;
	}

	// The candidate with the most sampled time in the window is reported. A tie goes to the lowest definition line, so with
	// nothing sampled a function comes before its closures. The butterfly caches each callers tree.
	struct FRankedCandidate
	{
		uint32 TimerId = 0;
		FVerseCallTreeEntry Entry;
	};
	TArray<FRankedCandidate> Ranked;
	Ranked.Reserve(Candidates.Num());
	for (uint32 Id : Candidates)
	{
		const TraceServices::FTimingProfilerTimer* Timer = TimerReader.GetTimer(Id);
		const TraceServices::FTimingProfilerButterflyNode& Root = Butterfly->GenerateCallersTree(Id);
		FRankedCandidate& Candidate = Ranked.AddDefaulted_GetRef();
		Candidate.TimerId = Id;
		Candidate.Entry.Name = Timer->Name;
		Candidate.Entry.File = Timer->File != nullptr ? Timer->File : TEXT("");
		Candidate.Entry.DefinitionLine = Timer->Line;
		Candidate.Entry.Count = Root.Count;
		Candidate.Entry.InclusiveMs = Root.InclusiveTime * 1000.0;
	}
	Ranked.StableSort([](const FRankedCandidate& A, const FRankedCandidate& B)
	{
		if (A.Entry.InclusiveMs != B.Entry.InclusiveMs)
		{
			return A.Entry.InclusiveMs > B.Entry.InclusiveMs;
		}
		return A.Entry.DefinitionLine < B.Entry.DefinitionLine;
	});

	const uint32 FoundId = Ranked[0].TimerId;
	Out.Function = Ranked[0].Entry.Name;
	Out.File = Ranked[0].Entry.File;
	Out.DefinitionLine = Ranked[0].Entry.DefinitionLine;
	Out.CandidateCount = Ranked.Num();
	for (int32 Index = 0; Index < FMath::Min(Ranked.Num(), TopN); ++Index)
	{
		Out.Candidates.Add(MoveTemp(Ranked[Index].Entry));
	}

	const FVerseCallLinesMap CallLines = CollectVerseCallLines(*Provider, StartTime, EndTime);

	const TraceServices::FTimingProfilerButterflyNode& CallersRoot = Butterfly->GenerateCallersTree(FoundId);
	Out.Count = CallersRoot.Count;
	Out.InclusiveMs = CallersRoot.InclusiveTime * 1000.0;
	FillVerseCallTreeEntries(CallersRoot, EVerseCallTreeDirection::Callers, TopN, Out.Callers, nullptr, CallLines);

	// The function's own time is in its marker callees; the root's exclusive time only covers gaps.
	FVerseSelfTime SelfTime;
	const TraceServices::FTimingProfilerButterflyNode& CalleesRoot = Butterfly->GenerateCalleesTree(FoundId);
	FillVerseCallTreeEntries(CalleesRoot, EVerseCallTreeDirection::Callees, TopN, Out.Callees, &SelfTime, CallLines);
	Out.ExclusiveMs = (CallersRoot.ExclusiveTime + SelfTime.Seconds) * 1000.0;
	Out.BytecodeSampleCount = SelfTime.BytecodeSampleCount;
	Out.NativeSampleCount = SelfTime.NativeSampleCount;

	Out.bSuccess = true;
	return Out;
}

FVerseTimelineResult FInsightsTraceSession::GetVerseTimeline(double StartTime, double EndTime, double BinSeconds) const
{
	FVerseTimelineResult Out;
	if (BinSeconds <= 0.0)
	{
		BinSeconds = UE::InsightsMCP::VerseDefaults::TimelineBinSeconds;
	}
	if (!IsVerseAnalysisAvailable(Out.ErrorMessage))
	{
		return Out;
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	uint32 TimelineIndex = 0;
	const TraceServices::ITimingProfilerProvider* Provider = ReadVerseTimingProvider(*AnalysisSession, TimelineIndex, Out.ErrorMessage);
	if (Provider == nullptr)
	{
		return Out;
	}

	// Explicit bounds are swapped when inverted, like the other Verse tools. Omitted bounds default
	// to the sampled span rather than the session, whose time counts from process launch.
	if (StartTime >= 0.0 && EndTime >= 0.0 && EndTime < StartTime)
	{
		Swap(StartTime, EndTime);
	}
	TArray<TraceServices::FVerseSamplePoint> Samples;
	Provider->EnumerateVerseSamplePoints(StartTime < 0.0 ? 0.0 : StartTime, EndTime < 0.0 ? std::numeric_limits<double>::max() : EndTime,
		[&Samples](const TraceServices::FVerseSamplePoint& Sample)
		{
			Samples.Add(Sample);
			return TraceServices::EEnumerateResult::Continue;
		});
	if (Samples.Num() == 0)
	{
		Out.ErrorMessage = TEXT("No Verse samples in the requested window.");
		return Out;
	}

	Out.StartTime = StartTime < 0.0 ? Samples[0].Time : StartTime;
	Out.EndTime = EndTime < 0.0 ? Samples.Last().Time : EndTime;
	const double Span = FMath::Max(Out.EndTime - Out.StartTime, 0.0);
	const int32 MaxBins = UE::InsightsMCP::VerseDefaults::MaxTimelineBins;
	if (Span / BinSeconds > MaxBins)
	{
		BinSeconds = Span / MaxBins;
	}
	Out.BinSeconds = BinSeconds;

	const int32 BinCount = FMath::Max(1, FMath::CeilToInt32(Span / BinSeconds + 1e-9));
	Out.Bins.SetNum(BinCount);
	for (int32 Index = 0; Index < BinCount; ++Index)
	{
		Out.Bins[Index].StartTime = Out.StartTime + Index * BinSeconds;
	}
	for (const TraceServices::FVerseSamplePoint& Sample : Samples)
	{
		const int32 Index = FMath::Clamp(FMath::FloorToInt32((Sample.Time - Out.StartTime) / BinSeconds), 0, BinCount - 1);
		FVerseTimelineBin& Bin = Out.Bins[Index];
		++Bin.SampleCount;
		if (Sample.Type == TraceServices::EVerseSampleType::Bytecode)
		{
			++Bin.BytecodeSampleCount;
		}
		else
		{
			++Bin.NativeSampleCount;
		}
		++Out.SampleCount;
	}

	Out.bSuccess = true;
	return Out;
}

FVerseLinesResult FInsightsTraceSession::GetVerseLines(double StartTime, double EndTime, int32 TopN, const FString& FunctionName) const
{
	FVerseLinesResult Out;
	if (TopN <= 0)
	{
		TopN = UE::InsightsMCP::VerseDefaults::TopResults;
	}
	if (!IsVerseAnalysisAvailable(Out.ErrorMessage))
	{
		return Out;
	}

	TraceServices::FAnalysisSessionReadScope SessionReadScope(*AnalysisSession);
	uint32 TimelineIndex = 0;
	const TraceServices::ITimingProfilerProvider* Provider = ReadVerseTimingProvider(*AnalysisSession, TimelineIndex, Out.ErrorMessage);
	if (Provider == nullptr)
	{
		return Out;
	}

	ResolveVerseWindow(*AnalysisSession, StartTime, EndTime);
	Out.StartTime = StartTime;
	Out.EndTime = EndTime;

	const TraceServices::ITimingProfilerTimerReader& TimerReader = Provider->GetTimerReader();

	struct FLineAccum
	{
		uint64 SampleCount = 0;
		double Seconds = 0.0;
		TMap<uint32, uint64> NativeCallCounts;
	};
	TMap<TPair<uint32, int32>, FLineAccum> Accum;
	TArray<uint32> Stack; // timer index per depth of the event being enumerated

	Provider->ReadTimeline(TimelineIndex,
		[Provider, &TimerReader, &Stack, &Accum, &Out, &FunctionName, StartTime, EndTime]
		(const TraceServices::ITimingProfilerProvider::Timeline& Timeline)
		{
			Timeline.EnumerateEvents(StartTime, EndTime,
				[Provider, &TimerReader, &Stack, &Accum, &Out, &FunctionName, StartTime, EndTime]
				(double EventStart, double EventEnd, uint32 Depth, const TraceServices::FTimingProfilerEvent& Event)
				{
					Stack.SetNum(static_cast<int32>(Depth), EAllowShrinking::No);
					Stack.Add(Event.TimerIndex);
					if (Depth == 0)
					{
						return TraceServices::EEventEnumerate::Continue;
					}
					// Markers carrying a line are metadata timers (bit-inverted ids). Resolve them through the provider:
					// the timer reader's metadata accessors are no-op defaults.
					const TraceServices::FTimingProfilerTimer* Marker = TimerReader.GetTimer(Provider->GetOriginalTimerIdFromMetadata(Event.TimerIndex));
					if (!IsVerseMarkerTimer(Marker))
					{
						return TraceServices::EEventEnumerate::Continue;
					}
					int32 Line = 0;
					if (!DecodeVerseSampleLine(Provider->GetMetadata(Event.TimerIndex), Line))
					{
						return TraceServices::EEventEnumerate::Continue;
					}

					// A native marker's line is the call into the native function, so it goes to the caller: the native function timer's parent.
					const bool bIsNativeMarker = IsVerseNativeMarker(*Marker);
					const int32 FunctionDepth = static_cast<int32>(Depth) - (bIsNativeMarker ? 2 : 1);
					if (FunctionDepth < 0)
					{
						return TraceServices::EEventEnumerate::Continue;
					}
					const uint32 FunctionId = Stack[FunctionDepth];
					const TraceServices::FTimingProfilerTimer* FunctionTimer = TimerReader.GetTimer(FunctionId);
					if (!IsVerseFunctionTimer(FunctionTimer))
					{
						return TraceServices::EEventEnumerate::Continue;
					}
					if (!FunctionName.IsEmpty() && !FString(FunctionTimer->Name).Contains(FunctionName, ESearchCase::IgnoreCase))
					{
						return TraceServices::EEventEnumerate::Continue;
					}

					FLineAccum& LineStats = Accum.FindOrAdd(TPair<uint32, int32>(FunctionId, Line));
					++LineStats.SampleCount;
					LineStats.Seconds += FMath::Max(0.0, FMath::Min(EventEnd, EndTime) - FMath::Max(EventStart, StartTime));
					if (bIsNativeMarker)
					{
						++LineStats.NativeCallCounts.FindOrAdd(Stack[static_cast<int32>(Depth) - 1]);
						++Out.NativeSampleCount;
					}
					else
					{
						++Out.BytecodeSampleCount;
					}
					return TraceServices::EEventEnumerate::Continue;
				});
		});

	for (const TPair<TPair<uint32, int32>, FLineAccum>& Pair : Accum)
	{
		const TraceServices::FTimingProfilerTimer* FunctionTimer = TimerReader.GetTimer(Pair.Key.Key);
		FVerseLineStat& Stat = Out.Lines.AddDefaulted_GetRef();
		Stat.Function = (FunctionTimer != nullptr && FunctionTimer->Name != nullptr) ? FunctionTimer->Name : TEXT("");
		Stat.File = (FunctionTimer != nullptr && FunctionTimer->File != nullptr) ? FunctionTimer->File : TEXT("");
		Stat.DefinitionLine = FunctionTimer != nullptr ? FunctionTimer->Line : 0;
		Stat.Line = Pair.Key.Value;
		Stat.SampleCount = Pair.Value.SampleCount;
		Stat.TimeMs = Pair.Value.Seconds * 1000.0;
		for (const TPair<uint32, uint64>& NativeCall : Pair.Value.NativeCallCounts)
		{
			const TraceServices::FTimingProfilerTimer* NativeTimer = TimerReader.GetTimer(NativeCall.Key);
			Stat.NativeCalls.Add(FVerseNativeCallStat{ .Function = (NativeTimer != nullptr && NativeTimer->Name != nullptr) ? NativeTimer->Name : TEXT(""), .SampleCount = NativeCall.Value });
		}
		Stat.NativeCalls.Sort([](const FVerseNativeCallStat& A, const FVerseNativeCallStat& B) { return A.SampleCount > B.SampleCount; });
		if (Stat.NativeCalls.Num() > TopN)
		{
			Stat.NativeCalls.SetNum(TopN);
		}
	}
	Out.LineCount = Out.Lines.Num();
	Out.Lines.Sort([](const FVerseLineStat& A, const FVerseLineStat& B) { return A.TimeMs > B.TimeMs; });
	if (Out.Lines.Num() > TopN)
	{
		Out.Lines.SetNum(TopN);
	}

	Out.bSuccess = true;
	return Out;
}
