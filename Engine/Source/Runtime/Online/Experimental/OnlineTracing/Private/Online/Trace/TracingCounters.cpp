// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingCounters.h"

#include "HAL/PlatformTLS.h"
#include "Math/UnrealMathUtility.h"
#include "Online/Trace/TracingStats.h"

#include <atomic>

namespace UE::Online::Trace
{

namespace
{
	/** This thread's block for the provider whose serial it holds; Serial 0 matches no provider. */
	struct FThreadCounterBlock
	{
		uint64 Serial = 0;
		FTracingCounterBlock* Block = nullptr;
	};

	FThreadCounterBlock& GetThreadCounterBlock()
	{
		// Module-safe, as thread-local state outside the interface module must be.
		UE_MODULE_SAFE_THREAD_LOCAL(FThreadCounterBlock, Slot);
		return Slot;
	}

	/** 0 is no serial. */
	std::atomic<uint64> NextCountersSerial = 1;
}

FTracingScopeRow& FTracingCounterBlock::FindScopeRow(const FScopeNameId Scope)
{
	if (!Scope.IsValid())
	{
		return OtherRow;
	}
	for (int32 Index = 0; Index < NumScopeRows; ++Index)
	{
		std::atomic<FScopeNameId>& RowId = RowIds[Index];
		FScopeNameId Held = RowId.load(std::memory_order_relaxed);
		if (Held == Scope)
		{
			return ScopeRows[Index];
		}
		if (Held.IsValid())
		{
			continue;
		}
		// Threads sharing the overflow block race for a row, so they exchange.
		if (!bShared)
		{
			RowId.store(Scope, std::memory_order_relaxed);
			return ScopeRows[Index];
		}
		UE_ONLINE_TRACING_NOTE_SHARED_WRITE(OverflowRowClaim);
		if (RowId.compare_exchange_strong(Held, Scope, std::memory_order_relaxed) || Held == Scope)
		{
			return ScopeRows[Index];
		}
	}
	return OtherRow;
}

FTracingCounters::FTracingCounters(const int32 InNumScopeIds)
	: Serial(NextCountersSerial.fetch_add(1, std::memory_order_relaxed))
	, NumScopeIds(FMath::Max(InNumScopeIds, 1))
	, Blocks(MakeUnique<FTracingCounterBlock[]>(NumBlocks + 1))
	, ScopeDrainCounts(MakeUnique<FScopeDrainCount[]>(NumScopeIds))
{
	Blocks[NumBlocks].bShared = true;
}

FTracingCounters::~FTracingCounters() = default;

FTracingCounterBlock& FTracingCounters::GetThreadBlock()
{
	FThreadCounterBlock& Local = GetThreadCounterBlock();
	if (Local.Serial != Serial)
	{
		// A serial is never reused, so a pair left from a freed provider never matches.
		Local.Block = &ClaimBlock();
		Local.Serial = Serial;
	}
	return *Local.Block;
}

FTracingCounterBlock& FTracingCounters::ClaimBlock()
{
	UE_ONLINE_TRACING_NOTE_SHARED_WRITE(CounterBlockClaim);
	// Stops at NumBlocks, so however many claims follow it never wraps to a block a live thread owns.
	uint32 Index = NextBlock.load(std::memory_order_relaxed);
	while (Index < static_cast<uint32>(NumBlocks))
	{
		if (NextBlock.compare_exchange_weak(Index, Index + 1, std::memory_order_relaxed))
		{
			return Blocks[Index];
		}
	}
	UE_ONLINE_TRACING_NOTE_SHARED_WRITE(OverflowThreadCount);
	NumOverflowThreads.fetch_add(1, std::memory_order_relaxed);
	return Blocks[NumBlocks];
}

void FTracingCounters::NoteDrainedScope(const FScopeNameId Scope, const bool bSampled, const bool bKept)
{
	const int32 Index = Scope.GetValue() < NumScopeIds ? Scope.GetValue() : 0;
	FScopeDrainCount& Count = ScopeDrainCounts[Index];
	if (Count.Id.load(std::memory_order_relaxed) != Scope)
	{
		Count.Id.store(Scope, std::memory_order_relaxed);
	}
	if (bSampled)
	{
		Count.Sampled.store(Count.Sampled.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	}
	if (bKept)
	{
		Count.Kept.store(Count.Kept.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	}
}

FTracingCounterTotals FTracingCounters::Sum() const
{
	FTracingCounterTotals Totals;
	for (int32 BlockIndex = 0; BlockIndex <= NumBlocks; ++BlockIndex)
	{
		const FTracingCounterBlock& Block = Blocks[BlockIndex];
		for (int32 Index = 0; Index < NumTracingCounters; ++Index)
		{
			Totals.Counts[Index] += Block.Counts[Index].load(std::memory_order_relaxed);
		}
	}
	for (int32 Index = 0; Index < NumTracingDrainCounters; ++Index)
	{
		Totals.DrainCounts[Index] = DrainCounts[Index].load(std::memory_order_relaxed);
	}
	Totals.NumOverflowThreads = NumOverflowThreads.load(std::memory_order_relaxed);
	return Totals;
}

void FTracingCounters::SumScopes(const TArrayView<FTracingScopeCounts> ById, const TArrayView<FScopeNameId> IdsById) const
{
	if (!ensure(ById.Num() >= NumScopeIds && IdsById.Num() >= NumScopeIds))
	{
		return;
	}
	const auto AddRow = [ById, IdsById, this](const FScopeNameId Id, const FTracingScopeRow& Row)
	{
		const int32 Index = Id.GetValue() < NumScopeIds ? Id.GetValue() : 0;
		IdsById[Index] = Index == 0 ? FScopeNameId() : Id;
		FTracingScopeCounts& Into = ById[Index];
		Into.Started += Row.Started.load(std::memory_order_relaxed);
		Into.Recorded += Row.Recorded.load(std::memory_order_relaxed);
	};
	for (int32 BlockIndex = 0; BlockIndex <= NumBlocks; ++BlockIndex)
	{
		const FTracingCounterBlock& Block = Blocks[BlockIndex];
		for (int32 Index = 0; Index < FTracingCounterBlock::NumScopeRows; ++Index)
		{
			// A row whose id is not set yet is skipped: its first counts belong to the scope the next read sees.
			const FScopeNameId RowId = Block.RowIds[Index].load(std::memory_order_relaxed);
			if (RowId.IsValid())
			{
				AddRow(RowId, Block.ScopeRows[Index]);
			}
		}
		AddRow(FScopeNameId(), Block.OtherRow);
	}
	for (int32 Index = 0; Index < NumScopeIds; ++Index)
	{
		const FScopeNameId Id = ScopeDrainCounts[Index].Id.load(std::memory_order_relaxed);
		if (Index != 0 && !Id.IsValid())
		{
			continue;
		}
		if (Index != 0)
		{
			IdsById[Index] = Id;
		}
		ById[Index].Sampled += ScopeDrainCounts[Index].Sampled.load(std::memory_order_relaxed);
		ById[Index].Kept += ScopeDrainCounts[Index].Kept.load(std::memory_order_relaxed);
	}
}

int32 FTracingCounters::GatherScopeCounts(const TArrayView<FTracingScopeCounts> ById, const TArrayView<FScopeNameId> IdsById, const FTraceNameRegistry& Registry) const
{
	for (FTracingScopeCounts& Each : ById)
	{
		Each = FTracingScopeCounts();
	}
	for (FScopeNameId& Id : IdsById)
	{
		Id = FScopeNameId();
	}
	SumScopes(ById, IdsById);
	// In place: an entry moves only to an index already read.
	int32 NumKept = 0;
	const int32 Num = FMath::Min3(ById.Num(), IdsById.Num(), NumScopeIds);
	for (int32 Index = 0; Index < Num; ++Index)
	{
		FTracingScopeCounts Each = ById[Index];
		if (Each.Started == 0 && Each.Recorded == 0 && Each.Sampled == 0 && Each.Kept == 0)
		{
			continue;
		}
		Each.Scope = Index == 0 ? ANSITEXTVIEW("(other)") : Registry.Resolve(IdsById[Index]);
		ById[NumKept++] = Each;
	}
	return NumKept;
}

SIZE_T FTracingCounters::GetBytes() const
{
	return sizeof(FTracingCounterBlock) * (NumBlocks + 1) + sizeof(FScopeDrainCount) * NumScopeIds;
}

const TCHAR* LexToString(const ETracingCounter Counter)
{
	switch (Counter)
	{
	case ETracingCounter::Started:
		return TEXT("Started");
	case ETracingCounter::Recorded:
		return TEXT("Recorded");
	case ETracingCounter::Sampled:
		return TEXT("Sampled");
	case ETracingCounter::Kept:
		return TEXT("Kept");
	case ETracingCounter::PoolFull:
		return TEXT("PoolFull");
	case ETracingCounter::NotSampled:
		return TEXT("NotSampled");
	case ETracingCounter::ParentNotRecording:
		return TEXT("ParentNotRecording");
	case ETracingCounter::SampledRootsCap:
		return TEXT("SampledRootsCap");
	case ETracingCounter::RemoteSampledCap:
		return TEXT("RemoteSampledCap");
	case ETracingCounter::Quota:
		return TEXT("Quota");
	case ETracingCounter::Reserve:
		return TEXT("Reserve");
	case ETracingCounter::Suppressed:
		return TEXT("Suppressed");
	case ETracingCounter::KeepRefused:
		return TEXT("KeepRefused");
	case ETracingCounter::SpanRoomCut:
		return TEXT("SpanRoomCut");
	case ETracingCounter::ByteCapCut:
		return TEXT("ByteCapCut");
	case ETracingCounter::Count:
	default:
		return TEXT("Unknown");
	}
}

const TCHAR* LexToString(const ETracingPeakBucket Bucket)
{
	switch (Bucket)
	{
	case ETracingPeakBucket::Under25Percent:
		return TEXT("Under25Percent");
	case ETracingPeakBucket::Under50Percent:
		return TEXT("Under50Percent");
	case ETracingPeakBucket::Under75Percent:
		return TEXT("Under75Percent");
	case ETracingPeakBucket::UpTo100Percent:
		return TEXT("UpTo100Percent");
	case ETracingPeakBucket::Full:
		return TEXT("Full");
	case ETracingPeakBucket::Count:
	default:
		return TEXT("Unknown");
	}
}

const TCHAR* LexToString(const ETracingStatsReason Reason)
{
	switch (Reason)
	{
	case ETracingStatsReason::Window:
		return TEXT("Window");
	case ETracingStatsReason::ConfigChange:
		return TEXT("ConfigChange");
	case ETracingStatsReason::Deactivate:
		return TEXT("Deactivate");
	case ETracingStatsReason::Shutdown:
		return TEXT("Shutdown");
	default:
		return TEXT("Unknown");
	}
}

const TCHAR* LexToString(const ETracingDrainCounter Counter)
{
	switch (Counter)
	{
	case ETracingDrainCounter::Drained:
		return TEXT("Drained");
	case ETracingDrainCounter::FreedNoSink:
		return TEXT("FreedNoSink");
	case ETracingDrainCounter::BacklogFreed:
		return TEXT("BacklogFreed");
	case ETracingDrainCounter::ForkDiscarded:
		return TEXT("ForkDiscarded");
	case ETracingDrainCounter::SensitiveValuesRemoved:
		return TEXT("SensitiveValuesRemoved");
	case ETracingDrainCounter::UnresolvedValuesRemoved:
		return TEXT("UnresolvedValuesRemoved");
	case ETracingDrainCounter::DroppedAttributes:
		return TEXT("DroppedAttributes");
	case ETracingDrainCounter::DroppedEvents:
		return TEXT("DroppedEvents");
	case ETracingDrainCounter::LogDroppedClass:
		return TEXT("LogDroppedClass");
	case ETracingDrainCounter::LogDroppedUnresolved:
		return TEXT("LogDroppedUnresolved");
	case ETracingDrainCounter::LogDroppedDenyAll:
		return TEXT("LogDroppedDenyAll");
	case ETracingDrainCounter::LogDroppedShape:
		return TEXT("LogDroppedShape");
	case ETracingDrainCounter::LogDroppedSchema:
		return TEXT("LogDroppedSchema");
	case ETracingDrainCounter::OtlpDroppedClass:
		return TEXT("OtlpDroppedClass");
	case ETracingDrainCounter::OtlpDroppedUnresolved:
		return TEXT("OtlpDroppedUnresolved");
	case ETracingDrainCounter::OtlpDroppedDenyAll:
		return TEXT("OtlpDroppedDenyAll");
	case ETracingDrainCounter::OtlpDroppedShape:
		return TEXT("OtlpDroppedShape");
	case ETracingDrainCounter::OtlpDroppedSchema:
		return TEXT("OtlpDroppedSchema");
	case ETracingDrainCounter::RingInserted:
		return TEXT("RingInserted");
	case ETracingDrainCounter::RingEvicted:
		return TEXT("RingEvicted");
	case ETracingDrainCounter::RingEvictedProtected:
		return TEXT("RingEvictedProtected");
	case ETracingDrainCounter::LogRecords:
		return TEXT("LogRecords");
	case ETracingDrainCounter::LogRecordBytes:
		return TEXT("LogRecordBytes");
	case ETracingDrainCounter::LogRecordsCut:
		return TEXT("LogRecordsCut");
	case ETracingDrainCounter::LogResourceRecords:
		return TEXT("LogResourceRecords");
	case ETracingDrainCounter::ReplayCalls:
		return TEXT("ReplayCalls");
	case ETracingDrainCounter::ReplaySpans:
		return TEXT("ReplaySpans");
	case ETracingDrainCounter::ReplayOpenSpans:
		return TEXT("ReplayOpenSpans");
	case ETracingDrainCounter::ReplayBytes:
		return TEXT("ReplayBytes");
	case ETracingDrainCounter::ReplayLeftOut:
		return TEXT("ReplayLeftOut");
	case ETracingDrainCounter::ReplayRefusedBusy:
		return TEXT("ReplayRefusedBusy");
	case ETracingDrainCounter::ReplayRecordsCut:
		return TEXT("ReplayRecordsCut");
	case ETracingDrainCounter::ReplayDrainSkipped:
		return TEXT("ReplayDrainSkipped");
	case ETracingDrainCounter::ReplayBeforeSchema:
		return TEXT("ReplayBeforeSchema");
	case ETracingDrainCounter::Count:
	default:
		return TEXT("Unknown");
	}
}

} // UE::Online::Trace
