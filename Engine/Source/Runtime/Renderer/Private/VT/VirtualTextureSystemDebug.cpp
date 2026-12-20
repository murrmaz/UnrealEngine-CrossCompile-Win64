// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureSystem.h"

#include "AllocatedVirtualTexture.h"
#include "HAL/IConsoleManager.h"
#include "Internationalization/Text.h"
#include "Misc/CoreDelegates.h"
#include "PixelFormat.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "SceneView.h"
#include "ScreenDebugCanvas.h"
#include "VirtualTexturing.h"
#include "VirtualTextureDefinitions.h"
#include "VT/TexturePagePool.h"
#include "VT/UniquePageList.h"
#include "VT/VirtualTextureAllocator.h"
#include "VT/VirtualTexturePhysicalSpace.h"
#include "VT/VirtualTextureProducer.h"
#include "VT/VirtualTextureSpace.h"
#include "VT/VirtualTextureUpdate.h"

#define LOCTEXT_NAMESPACE "VirtualTexture"

#define VIRTUAL_TEXTURE_SHOW_FLAGS(Flag, FixedFlag) \
	FixedFlag(0, Residency, NSLOCTEXT("UnrealEd", "VirtualTextureResidency", "Virtual Texture Residency"))

UE_DEFINE_MODULAR_SHOW_FLAGS(FVirtualTextureShowFlags, VirtualTexture, SFG_Hidden, VIRTUAL_TEXTURE_SHOW_FLAGS)
#undef VIRTUAL_TEXTURE_SHOW_FLAGS

CSV_DEFINE_CATEGORY(VirtualTexturing, (!UE_BUILD_SHIPPING));

static TAutoConsoleVariable<int32> CVarVTResidencyShow(
	TEXT("r.VT.Residency.Show"),
	0,
	TEXT("Show on screen HUD for virtual texture physical pool residency"),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTResidencyNotify(
	TEXT("r.VT.Residency.Notify"),
	0,
	TEXT("Show on screen notifications for virtual texture physical pool residency"),
	ECVF_Default
);
static TAutoConsoleVariable<int32> CVarVTCsvStats(
	TEXT("r.VT.CsvStats"),
	1,
	TEXT("Send virtual texturing stats to CSV profiler\n")
	TEXT("0=off, 1=on, 2=verbose"),
	ECVF_Default
);

void FVirtualTextureSystem::FlushCachesFromConsole()
{
	FlushCache();
}

void FVirtualTextureSystem::DumpFromConsole()
{
	bool verbose = false;
	for (int ID = 0; ID < Spaces.Num(); ID++)
	{
		FVirtualTextureSpace* Space = Spaces[ID].Get();
		if (Space)
		{
			Space->DumpToConsole(verbose);
		}
	}
}

void FVirtualTextureSystem::ListPhysicalPoolsFromConsole()
{
	uint64 TotalPhysicalMemory = 0u;
	uint64 TotalLockedMemory = 0u;
	for(int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		if (PhysicalSpaces[i] && PhysicalSpaces[i]->IsInitialized())
		{
			const FVirtualTexturePhysicalSpace& PhysicalSpace = *PhysicalSpaces[i];
			const FVTPhysicalSpaceDescription& Desc = PhysicalSpace.GetDescription();
			const FTexturePagePool& PagePool = PhysicalSpace.GetPagePool();
			const uint32 TotalSizeInBytes = PhysicalSpace.GetSizeInBytes();
			const uint32 NumTiles = PhysicalSpace.GetNumTiles();

			UE_LOGF(LogVirtualTexturing, Display, "PhysicalPool: [%i] %ls (%ix%i):", i, *PhysicalSpace.GetFormatString(), Desc.TileSize, Desc.TileSize);
			
			const uint32 AllocatedTiles = PagePool.GetNumAllocatedPages();
			const uint32 AllocatedMemoryInBytes = AllocatedTiles * (TotalSizeInBytes / NumTiles);
			const float AllocatedMemory = (float)AllocatedMemoryInBytes / 1024.0f / 1024.0f;

			const uint32 LockedTiles = PagePool.GetNumLockedPages();
			const uint32 LockedMemoryInBytes = LockedTiles * (TotalSizeInBytes / NumTiles);
			const float LockedMemory = (float)LockedMemoryInBytes / 1024.0f / 1024.0f;

			UE_LOGF(LogVirtualTexturing, Display, "  SizeInMegabyte= %f", (float)TotalSizeInBytes / 1024.0f / 1024.0f);
			UE_LOGF(LogVirtualTexturing, Display, "  Dimensions= %ix%i", PhysicalSpace.GetTextureSize(), PhysicalSpace.GetTextureSize());
			UE_LOGF(LogVirtualTexturing, Display, "  Tiles= %i", NumTiles);
			UE_LOGF(LogVirtualTexturing, Display, "  Tiles Allocated= %i (%fMB)", AllocatedTiles, AllocatedMemory);
			UE_LOGF(LogVirtualTexturing, Display, "  Tiles Locked= %i (%fMB)", LockedTiles, LockedMemory);
			UE_LOGF(LogVirtualTexturing, Display, "  Tiles Mapped= %i", PagePool.GetNumMappedPages());

			TotalPhysicalMemory += TotalSizeInBytes;
			TotalLockedMemory += LockedMemoryInBytes;
		}
	}

	uint64 TotalPageTableMemory = 0u;
	for (int32 ID = 0; ID < Spaces.Num(); ID++)
	{
		const FVirtualTextureSpace* Space = Spaces[ID].Get();
		if (Space == nullptr)
		{
			continue;
		}

		const FVTSpaceDescription& Desc = Space->GetDescription();
		const FVirtualTextureAllocator& Allocator = Space->GetAllocator();
		const uint32 PageTableWidth = Space->GetPageTableWidth();
		const uint32 PageTableHeight = Space->GetPageTableHeight();
		const uint32 TotalSizeInBytes = Space->GetSizeInBytes();
		const uint32 NumAllocatedPages = Allocator.GetNumAllocatedPages();
		const uint32 NumTotalPages = PageTableWidth * PageTableHeight;
		const double AllocatedRatio = (double)NumAllocatedPages / NumTotalPages;

		const uint32 PhysicalTileSize = Desc.TileSize + Desc.TileBorderSize * 2u;
		const TCHAR* FormatName = nullptr;
		switch (Desc.PageTableFormat)
		{
		case EVTPageTableFormat::UInt16: FormatName = TEXT("UInt16"); break;
		case EVTPageTableFormat::UInt32: FormatName = TEXT("UInt32"); break;
		default: checkNoEntry(); break;
		}

		UE_LOGF(LogVirtualTexturing, Display, "Pool: [%i] %ls (%ix%i) x %i:", ID, FormatName, PhysicalTileSize, PhysicalTileSize, Desc.NumPageTableLayers);
		UE_LOGF(LogVirtualTexturing, Display, "  PageTableSize= %ix%i", PageTableWidth, PageTableHeight);
		UE_LOGF(LogVirtualTexturing, Display, "  Allocations= %i, %i%% (%fMB)",
			Allocator.GetNumAllocations(),
			(int)(AllocatedRatio * 100.0),
			(float)(AllocatedRatio * TotalSizeInBytes / 1024.0 / 1024.0));

		TotalPageTableMemory += TotalSizeInBytes;
	}

	UE_LOGF(LogVirtualTexturing, Display, "TotalPageTableMemory: %fMB", (double)TotalPageTableMemory / 1024.0 / 1024.0);
	UE_LOGF(LogVirtualTexturing, Display, "TotalPhysicalMemory: %fMB", (double)TotalPhysicalMemory / 1024.0 / 1024.0);
	UE_LOGF(LogVirtualTexturing, Display, "TotalLockedMemory: %fMB", (double)TotalLockedMemory / 1024.0 / 1024.0);
}

void FVirtualTextureSystem::DumpPoolUsageFromConsole()
{
	for (int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		if (PhysicalSpaces[i])
		{
			const FVirtualTexturePhysicalSpace& PhysicalSpace = *PhysicalSpaces[i];
			const FVTPhysicalSpaceDescription& Desc = PhysicalSpace.GetDescription();
			const FTexturePagePool& PagePool = PhysicalSpace.GetPagePool();

			UE_LOGF(LogVirtualTexturing, Display, "PhysicalPool: [%i] %ls (%ix%i):", i, *PhysicalSpace.GetFormatString(), Desc.TileSize, Desc.TileSize);

			TMap<uint32, FUintVector2> ProducerCountMap;
			PagePool.CollectProducerCounts(ProducerCountMap);

			TSet<TPair<uint32, FUintVector2>> SortedProducerCounts;
			for (TPair<uint32, FUintVector2> ProducerCount : ProducerCountMap)
			{
				// Filter out producers that only have locked pages mapped.
				// Keep all producers for non compressed formats (assuming that we want to avoid these as much as possible).
				// In future we can add other filters here (count, age etc), or we can dump more info and process off line.
				if (ProducerCount.Value.X > 1 || GPixelFormats[PhysicalSpace.GetFormat(0)].BlockSizeX == 1)
				{
					SortedProducerCounts.Add(ProducerCount);
				}
			}
			SortedProducerCounts.Sort([](TPair<uint32, FUintVector2> const& LHS, TPair<uint32, FUintVector2> const& RHS) { return LHS.Value.X > RHS.Value.X; });

			for (TPair<uint32, FUintVector2> ProducerCount : SortedProducerCounts)
			{
				const uint32 PackedProducerHandle = ProducerCount.Key;
				const uint32 Count = ProducerCount.Value.X;
				const uint32 LockedCount = ProducerCount.Value.Y;

				FVirtualTextureProducer* Producer = Producers.FindProducer(FVirtualTextureProducerHandle(PackedProducerHandle));
				if (Producer != nullptr)
				{
					UE_LOGF(LogVirtualTexturing, Display, "   %ls %d (%d)", *Producer->GetName().ToString(), Count, LockedCount);
				}
			}
		}
	}
}

#if WITH_EDITOR
void FVirtualTextureSystem::SaveAllocatorImagesFromConsole()
{
	for (int32 ID = 0; ID < Spaces.Num(); ID++)
	{
		const FVirtualTextureSpace* Space = Spaces[ID].Get();
		if (Space)
		{
			Space->SaveAllocatorDebugImage();
		}
	}
}
#endif // WITH_EDITOR

#if !UE_BUILD_SHIPPING

void FVirtualTextureSystem::GetOnScreenMessages(FCoreDelegates::FSeverityMessageMap& OutMessages)
{
	if (NumAllocatedSpaces > VIRTUALTEXTURE_MAX_FEEDBACK_SPACES)
	{
		// To reduce the number of spaces created, try using r.VT.PageTableMode=0 or modifying RVTs to not use private spaces.
		OutMessages.Add(
			FCoreDelegates::EOnScreenMessageSeverity::Warning,
			FText::Format(LOCTEXT("VTSpacesOversubscribed", "Using {0} virtual texture spaces. Feedback is disabled for some virtual textures. Consider using r.VT.PageTableMode=0."), FText::AsNumber(NumAllocatedSpaces)));
	}

	if (CVarVTResidencyNotify.GetValueOnRenderThread() == 0)
	{
		return;
	}

	for (int32 SpaceIndex = 0; SpaceIndex < PhysicalSpaces.Num(); ++SpaceIndex)
	{
		const FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[SpaceIndex];
		if (PhysicalSpace != nullptr && Frame <= PhysicalSpace->GetLastFrameOversubscribed() + 60u)
		{
			FString const& FormatString = PhysicalSpace->GetFormatString();
			const float MipBias = PhysicalSpace->GetResidencyMipMapBias();
			const int32 GroupIndex = PhysicalSpace->GetDescriptionExt().ResidencyMipMapBiasGroup;

			OutMessages.Add(
				FCoreDelegates::EOnScreenMessageSeverity::Warning,
				FText::Format(LOCTEXT("VTOversubscribed", "VT Pool [{0}] is oversubscribed. Setting MipBias {1} on Group {2}"), FText::FromString(FormatString), FText::AsNumber(MipBias), FText::AsNumber(GroupIndex)));
		}
	}
}

void FVirtualTextureSystem::UpdateCsvStats()
{
#if CSV_PROFILER_STATS
	if (CVarVTCsvStats.GetValueOnRenderThread() == 0)
	{
		return;
	}

	float MaxResidencyMipMapBias = 0.f;
	for (int32 SpaceIndex = 0; SpaceIndex < PhysicalSpaces.Num(); ++SpaceIndex)
	{
		const FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[SpaceIndex];
		if (PhysicalSpace != nullptr)
		{
			const float ResidencyMipMapBias = PhysicalSpace->GetResidencyMipMapBias();
			MaxResidencyMipMapBias = FMath::Max(MaxResidencyMipMapBias, ResidencyMipMapBias);

			if (CVarVTCsvStats.GetValueOnRenderThread() == 2)
			{
				PhysicalSpace->UpdateCsvStats();
			}
		}
	}

	CSV_CUSTOM_STAT(VirtualTexturing, ResidencyMipBias, MaxResidencyMipMapBias, ECsvCustomStatOp::Set);
#endif
}

void FVirtualTextureSystem::AddResidencyHudPass(FRDGBuilder& GraphBuilder, const FSceneView& View, const FScreenPassRenderTarget& Output)
{
	if (CVarVTResidencyShow.GetValueOnRenderThread() == 0 || !View.Family->EngineShowFlags.As<FVirtualTextureShowFlags>().Residency)
	{
		return;
	}

	AddDrawScreenDebugPass(GraphBuilder, RDG_EVENT_NAME("VirtualTextureResidency"), View, Output, [this](FScreenDebugCanvas& Canvas)
	{
		DrawResidencyHud(Canvas);
	});
}

void FVirtualTextureSystem::DrawResidencyHud(FScreenDebugCanvas& Canvas)
{
	int32 NumGraphs = 0;
	for (int32 SpaceIndex = 0; SpaceIndex < PhysicalSpaces.Num(); ++SpaceIndex)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[SpaceIndex];
		if (PhysicalSpace)
		{
			NumGraphs++;
		}
	}

	if (NumGraphs == 0)
	{
		return;
	}

	const FIntPoint GraphSize(250, 125);
	const FIntPoint BorderSize(25, 25);
	const FIntPoint GraphWithBorderSize = GraphSize + BorderSize * 2;

	const FIntPoint CanvasSize = (FVector2f(Canvas.GetViewRect().Size()) / Canvas.GetDPIScale()).IntPoint();
	const int32 NumGraphsInRow = FMath::Max(CanvasSize.X / GraphWithBorderSize.X, 1);
	const int32 CanvasOffsetY = 90;

	int32 GraphIndex = 0;
	for (int32 SpaceIndex = 0; SpaceIndex < PhysicalSpaces.Num(); ++SpaceIndex)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[SpaceIndex];
		if (PhysicalSpace && PhysicalSpace->IsInitialized())
		{
			int32 GraphX = GraphIndex % NumGraphsInRow;
			int32 GraphY = GraphIndex / NumGraphsInRow;

			FBox2D CanvasPosition;
			CanvasPosition.Min.X = GraphX * GraphWithBorderSize.X + BorderSize.X;
			CanvasPosition.Min.Y = GraphY * GraphWithBorderSize.Y + BorderSize.Y + CanvasOffsetY;
			CanvasPosition.Max = CanvasPosition.Min + GraphSize;

			if (CanvasPosition.Min.Y > CanvasSize.Y)
			{
				// Off screen so early out.
				break;
			}

			const bool bDrawKey = GraphIndex == 0;
			PhysicalSpace->DrawResidencyGraph(Canvas, CanvasPosition, bDrawKey);

			GraphIndex++;
		}
	}
}

#endif // !UE_BUILD_SHIPPING

#undef LOCTEXT_NAMESPACE
