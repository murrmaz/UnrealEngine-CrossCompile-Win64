// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The tile requests that callers make directly, as opposed to the requests that come from GPU feedback.
// Also the recording of feedback requests and their playback, which is used to prestream for cinematics.

#include "VirtualTextureSystem.h"

#include "AllocatedVirtualTexture.h"
#include "Materials/MaterialRenderProxy.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RenderGraphBuilder.h"
#include "VirtualTextureDefinitions.h"
#include "VirtualTexturing.h"
#include "VT/AdaptiveVirtualTexture.h"
#include "VT/UniquePageList.h"
#include "VT/UniqueRequestList.h"
#include "VT/VirtualTextureAllocator.h"
#include "VT/VirtualTextureUpdate.h"
#include "VT/VirtualTextureSpace.h"

static FORCEINLINE uint32 EncodePage(uint32 ID, uint32 vLevel, uint32 vTileX, uint32 vTileY)
{
	const uint32 vLevelOffset = vLevel + UE::HLSL::VirtualTextureFeedbackBias;

	// Mirrors VirtualTextureCommon.ush, see TextureLoadVirtualPageTableInternal and related
	uint32 Page;
	Page = vTileX << 0;
	Page |= vTileY << 12;
	Page |= vLevelOffset << 24;
	Page |= ID << 28;
	return Page;
}

static float ComputeMipLevel(const IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize)
{
	const uint32 TextureWidth = AllocatedVT->GetWidthInPixels();
	const uint32 TextureHeight = AllocatedVT->GetHeightInPixels();
	const FVector2D dfdx(TextureWidth / InScreenSpaceSize.X, 0.0f);
	const FVector2D dfdy(0.0f, TextureHeight / InScreenSpaceSize.Y);
	const float ppx = FVector2D::DotProduct(dfdx, dfdx);
	const float ppy = FVector2D::DotProduct(dfdy, dfdy);
	return 0.5f * FMath::Log2(FMath::Max(ppx, ppy));
}

void FVirtualTextureSystem::RequestTiles(const FVector2D& InScreenSpaceSize, int32 InMipLevel)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);

	for (const auto& Pair : AllocatedVTs)
{
		RequestTilesInternal(Pair.Value, InScreenSpaceSize, InMipLevel);
	}
}

void FVirtualTextureSystem::RequestTiles(const FMaterialRenderProxy* InMaterialRenderProxy, const FVector2D& InScreenSpaceSize, ERHIFeatureLevel::Type InFeatureLevel)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);

	for (IAllocatedVirtualTexture* AllocatedVT : InMaterialRenderProxy->UniformExpressionCache[InFeatureLevel].AllocatedVTs)
	{
		if (AllocatedVT != nullptr)
		{
			RequestTilesInternal(AllocatedVT, InScreenSpaceSize, INDEX_NONE);
		}
	}
}

void FVirtualTextureSystem::RequestTilesInternal(const IAllocatedVirtualTexture* InAllocatedVT, const FVector2D& InScreenSpaceSize, int32 InMipLevel)
{
	if (InMipLevel < 0)
	{
		const uint32 vMaxLevel = InAllocatedVT->GetMaxLevel();
		const float vLevel = ComputeMipLevel(InAllocatedVT, InScreenSpaceSize);
		const int32 vMipLevelDown = FMath::Clamp((int32)FMath::FloorToInt(vLevel), 0, (int32)vMaxLevel);

		RequestTilesInternal(InAllocatedVT, vMipLevelDown);
		if (vMipLevelDown + 1u <= vMaxLevel)
		{
			// Need to fetch 2 levels to support trilinear filtering
			RequestTilesInternal(InAllocatedVT, vMipLevelDown + 1u);
		}
	}
	else
	{
		RequestTilesInternal(InAllocatedVT, InMipLevel);
	}
}

void FVirtualTextureSystem::RequestTiles(IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize, const FVector2D& InViewportPosition, const FVector2D& InViewportSize, const FVector2D& InUV0, const FVector2D& InUV1, int32 InMipLevel)
{
	UE::TScopeLock Lock(Mutex);
	if (InMipLevel >= 0)
	{
		if (FAdaptiveVirtualTexture* AdaptiveVT = GetAdaptiveVirtualTexture(AllocatedVT->GetSpaceID()))
		{
			// Adaptive virtual textures are a special case where the "root" AllocatedVT is one of many AllocatedVTs.
			// We get the full set of AllocatedVTs before requesting tiles.
			TArray<FAdaptiveVirtualTexture::FAllocatedInfo> Infos;
			TArray<uint32> AdaptiveAllocationRequests;
			AdaptiveVT->GetAllocatedVirtualTextures(FBox2D(InUV0, InUV1), InMipLevel, Infos, AdaptiveAllocationRequests);
			for (FAdaptiveVirtualTexture::FAllocatedInfo const& Info : Infos)
			{
				RequestTilesForRegionInternal(Info.AllocatedVirtualTexture, InScreenSpaceSize, InViewportPosition, InViewportSize, Info.RemappedUV.Min, Info.RemappedUV.Max, Info.RemappedLevel);
			}
			
			// If we found any adaptive AllocatedVTs that need reallocation to reach the requested mip level then queue those requests immediately.
			AdaptiveVT->QueuePackedAllocationRequests(AdaptiveAllocationRequests, Frame);
		}
		else
		{
			RequestTilesForRegionInternal(AllocatedVT, InScreenSpaceSize, InViewportPosition, InViewportSize, InUV0, InUV1, InMipLevel);
		}
	}
	else
	{
		const uint32 vMaxLevel = AllocatedVT->GetMaxLevel();
		const float vLevel = ComputeMipLevel(AllocatedVT, InScreenSpaceSize); // TODO: ComputeMipLevel() is incorrect if not using the whole UV range
		const int32 vMipLevelDown = FMath::Clamp((int32)FMath::FloorToInt(vLevel), 0, (int32)vMaxLevel);

		RequestTilesForRegionInternal(AllocatedVT, InScreenSpaceSize, InViewportPosition, InViewportSize, InUV0, InUV1, vMipLevelDown);
		if (vMipLevelDown + 1u <= vMaxLevel)
		{
			// Need to fetch 2 levels to support trilinear filtering
			RequestTilesForRegionInternal(AllocatedVT, InScreenSpaceSize, InViewportPosition, InViewportSize, InUV0, InUV1, vMipLevelDown + 1u);
		}
	}
}

void FVirtualTextureSystem::RequestTilesInternal(const IAllocatedVirtualTexture* AllocatedVT, int32 InMipLevel)
{
	// Don't generate tile requests for spaces that don't support it.
	if (AllocatedVT->GetSpaceID() >= VIRTUALTEXTURE_MAX_FEEDBACK_SPACES)
	{
		return;
	}

	const int32 MipWidthInTiles = FMath::Max<int32>(AllocatedVT->GetWidthInTiles() >> InMipLevel, 1);
	const int32 MipHeightInTiles = FMath::Max<int32>(AllocatedVT->GetHeightInTiles() >> InMipLevel, 1);
	const uint32 vBaseTileX = AllocatedVT->GetVirtualPageX() >> InMipLevel;
	const uint32 vBaseTileY = AllocatedVT->GetVirtualPageY() >> InMipLevel;

	for (int32 TilePositionY = 0; TilePositionY < MipHeightInTiles; TilePositionY++)
	{
		const uint32 vGlobalTileY = vBaseTileY + TilePositionY;
		for (int32 TilePositionX = 0; TilePositionX < MipWidthInTiles; TilePositionX++)
		{
			const uint32 vGlobalTileX = vBaseTileX + TilePositionX;
			const uint32 EncodedTile = EncodePage(AllocatedVT->GetSpaceID(), InMipLevel, vGlobalTileX, vGlobalTileY);
			RequestedPackedTiles.Add(EncodedTile);
		}
	}
}

static int32 WrapTilePosition(int32 Position, int32 Size)
{
	const int32 Result = Position % Size;
	return (Result >= 0) ? Result : Result + Size;
}

void FVirtualTextureSystem::RequestTilesForRegionInternal(const IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize, const FVector2D& InViewportPosition, const FVector2D& InViewportSize, const FVector2D& InUV0, const FVector2D& InUV1, int32 InMipLevel)
{
	// Don't generate tile requests for spaces that don't support it.
	if (AllocatedVT->GetSpaceID() >= VIRTUALTEXTURE_MAX_FEEDBACK_SPACES)
	{
		return;
	}

	// Screen size must be a least a pixel
	FVector2D ScreenSize = FVector2D::Max(InScreenSpaceSize, FVector2D::One());

	// TopLeft vs BottomRight - In viewport space
	FVector2D TextureTopLeftViewportSpace = InViewportPosition;
	FVector2D TextureBottomRightViewportSpace = InViewportPosition + ScreenSize;

	// TopLeft vs BottomRight - Clamped to viewport
	FVector2D TextureTopLeftViewportSpaceClamped = FVector2D::Clamp(TextureTopLeftViewportSpace, FVector2D::Zero(), InViewportSize);
	FVector2D TextureBottomRightViewportSpaceClamped = FVector2D::Clamp(TextureBottomRightViewportSpace, FVector2D::Zero(), InViewportSize);

	// Range of initial screen size for TopLeft & BottomRight
	// For example, if 10% of the image is outside each side of the viewport, LerpTopLeft & LerpBottomRight would be (0.1, 0.1) & (0.9, 0.9), respectively
	FVector2D LerpTopLeft = FVector2D::Clamp((TextureTopLeftViewportSpaceClamped - TextureTopLeftViewportSpace) / ScreenSize, FVector2D::Zero(), FVector2D::One());
	FVector2D LerpBottomRight = FVector2D::Clamp((TextureBottomRightViewportSpaceClamped - TextureTopLeftViewportSpace) / ScreenSize, FVector2D::Zero(), FVector2D::One());
	
	const int32 WidthInBlocks = AllocatedVT->GetWidthInBlocks();
	const int32 HeightInBlocks = AllocatedVT->GetHeightInBlocks();

	// Map coordinates to UV space
	const float PositionU0 = FMath::Lerp(InUV0.X, InUV1.X, LerpTopLeft.X) / WidthInBlocks;
	const float PositionV0 = FMath::Lerp(InUV0.Y, InUV1.Y, LerpTopLeft.Y) / HeightInBlocks;
	const float PositionU1 = FMath::Lerp(InUV0.X, InUV1.X, LerpBottomRight.X) / WidthInBlocks;
	const float PositionV1 = FMath::Lerp(InUV0.Y, InUV1.Y, LerpBottomRight.Y) / HeightInBlocks;

	// Map UVs to tile coordinates
	const int32 MipWidthInTiles = FMath::Max<int32>(AllocatedVT->GetWidthInTiles() >> InMipLevel, 1);
	const int32 MipHeightInTiles = FMath::Max<int32>(AllocatedVT->GetHeightInTiles() >> InMipLevel, 1);
	const int32 TilePositionX0 = FMath::FloorToInt(FMath::Min(PositionU0, PositionU1) * MipWidthInTiles);
	const int32 TilePositionY0 = FMath::FloorToInt(FMath::Min(PositionV0, PositionV1) * MipHeightInTiles);
	const int32 TilePositionX1 = FMath::CeilToInt(FMath::Max(PositionU0, PositionU1) * MipWidthInTiles);
	const int32 TilePositionY1 = FMath::CeilToInt(FMath::Max(PositionV0, PositionV1) * MipHeightInTiles);

	// RequestedPackedTiles stores packed tiles with vPosition shifted relative to current mip level
	const uint32 vBaseTileX = AllocatedVT->GetVirtualPageX() >> InMipLevel;
	const uint32 vBaseTileY = AllocatedVT->GetVirtualPageY() >> InMipLevel;

	for (int32 TilePositionY = TilePositionY0; TilePositionY < TilePositionY1; TilePositionY++)
	{
		const uint32 vGlobalTileY = vBaseTileY + WrapTilePosition(TilePositionY, MipHeightInTiles);
		for (int32 TilePositionX = TilePositionX0; TilePositionX < TilePositionX1; TilePositionX++)
		{
			const uint32 vGlobalTileX = vBaseTileX + WrapTilePosition(TilePositionX, MipWidthInTiles);
			const uint32 EncodedTile = EncodePage(AllocatedVT->GetSpaceID(), InMipLevel, vGlobalTileX, vGlobalTileY);
			RequestedPackedTiles.Add(EncodedTile);
		}
	}
}

void FVirtualTextureSystem::LoadPendingTiles(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);

	TArray<uint32> PackedTiles;
	if (RequestedPackedTiles.Num() > 0)
	{
		PackedTiles = MoveTemp(RequestedPackedTiles);
		RequestedPackedTiles.Reset();
	}

	if (PackedTiles.Num() > 0)
	{
		FVirtualTextureUpdateSettings Settings;
		Settings.EnableThrottling(false);
		
		FConcurrentLinearBulkObjectAllocator Allocator;

		FUniqueRequestList* RequestList = Allocator.Create<FUniqueRequestList>(Allocator);
		RequestList->Initialize();

		UE::VirtualTextureUpdate::GatherTileRequests(MakeUpdateContext(), Allocator, Settings, PackedTiles, RequestList);
		// No need to sort requests, since we're submitting all of them here (no throttling)
		AllocateResources(GraphBuilder);
		UE::VirtualTextureUpdate::SubmitRequests(MakeUpdateContext(), GraphBuilder.RHICmdList, FeatureLevel, Allocator, Settings, *RequestList, UE::VirtualTextureUpdate::FSubmitDeadline());
		FinalizeRequests(GraphBuilder, nullptr);

		// Swap any failed tile locks to be picked up by the next update
		TilesToLock = MoveTemp(TilesToLockForNextFrame);
	}
}

#if WITH_EDITOR

void FVirtualTextureSystem::SetRequestRecordBuffer(uint64 Handle)
{
	UE::TScopeLock Lock(Mutex);
	check(PageRequestRecordHandle == ~0ull && PageRequestRecordBuffer.Num() == 0);
	
	PageRequestRecordHandle = Handle;
	PageRequestRecordBuffer.Reset();
}

void FVirtualTextureSystem::RecordPageRequests(FUniquePageList const* UniquePageList, TMap<uint64, uint32>& OutPages)
{
	const uint32 PageCount = UniquePageList->GetNum();

	OutPages.Reset();
	OutPages.Reserve(PageCount);

	for (uint32 PageIndex = 0; PageIndex < PageCount; ++PageIndex)
	{
		const uint32 PageId = UniquePageList->GetPage(PageIndex);
		const uint32 Count = UniquePageList->GetCount(PageIndex);

		const UE::VirtualTextureUpdate::FFeedbackPage Page = UE::VirtualTextureUpdate::DecodeFeedbackPage(PageId);
		const FVirtualTextureSpace* RESTRICT Space = GetSpace(Page.SpaceID);
		if (Space == nullptr)
		{
			continue;
		}

		const uint32 vLevelPlusFixedOffset = Page.vLevelPlusFixedOffset;
		const uint32 vAddress = Page.vAddress;
		const FAllocatedVirtualTexture* RESTRICT AllocatedVT = Space->GetAllocator().Find(vAddress);
		if (AllocatedVT == nullptr)
		{
			continue;
		}

		// PersistentHash is used to find associated AllocatedVT at playback.
		const uint32 PersistentHash = AllocatedVT->GetPersistentHash();
		// MaxLevel is used to detect and adjust for any TextureLODGroup bias that has been applied at playback.
		const uint32 MaxLevel = AllocatedVT->GetMaxLevel() & 0x0f;
		const uint32 LocalAddress = (vAddress - AllocatedVT->GetVirtualAddress()) & 0xffffff;
		const uint64 ExportPageId = ((uint64)PersistentHash << 32) | ((uint64)MaxLevel << 28) | ((uint64)vLevelPlusFixedOffset << 24) | (uint64)LocalAddress;

		// Store the PageId and associated count which we use for request priority.
		OutPages.FindOrAdd(ExportPageId) += Count;
	}
}

uint64 FVirtualTextureSystem::GetRequestRecordBuffer(TMap<uint64, uint32>& OutRequestData)
{
	UE::TScopeLock Lock(Mutex);

	if (PageRequestRecordHandle == ~0ull)
	{
		return ~0ull;
	}

	uint64 Ret = PageRequestRecordHandle;
	OutRequestData = MoveTemp(PageRequestRecordBuffer);
	PageRequestRecordBuffer.Reset();
	PageRequestRecordHandle = ~0ull;
	return Ret;
}

void FVirtualTextureSystem::PackRequestsToStream(TMap<uint64, uint32> const& InPageIdAndPriorities, TArray<uint32>& OutRequestStream)
{
	// Extract and sort requests
	struct FPackedRequest
	{
		uint64 PageId;
		uint16 Priority;

		bool operator<(const FPackedRequest& Other) const
		{
			return PageId != Other.PageId ? PageId < Other.PageId : Priority > Other.Priority;
		}
	};

	TArray<FPackedRequest> Requests;
	Requests.Reserve(InPageIdAndPriorities.Num());
	for (const TPair<uint64, uint32>& Entry : InPageIdAndPriorities)
	{
		uint16 Priority = (uint16)FMath::Min(Entry.Value, 0xffffu);
		Requests.Add(FPackedRequest{ Entry.Key, Priority });
	}
	Requests.Sort();

	// Count space required to store packed data.
	uint32 NumUniqueVirtualTextures = 0;
	{
		uint32 PreviousVirtualTextureId = ~0u;
		for (const FPackedRequest& Request : Requests)
		{
			const uint32 VirtualTextureId = (uint32)(Request.PageId >> 32);
			if (VirtualTextureId != PreviousVirtualTextureId)
			{
				NumUniqueVirtualTextures++;
			}
			PreviousVirtualTextureId = VirtualTextureId;
		}
	}

	// Write packed requests.
	// A request consists of three DWORDs. An allocated virtual texture DWORD and a two PageId/Priority/Repeat DWORDs.
	// The repeat bit indicates if the next request is to the same allocated virtual texture, so the allocated virtual texture DWORD can be omitted.
	// The final 2 DWORD packing itself is quite wasteful. We only actually need 24+16+1 bits. (The MaxLevel 4 bits could live with the allocated virtual texture).
	// Quantizing the priority is tempting, but using less than 10 bits can degrade final render quality because textures that cover more screen space don't update first.
	// If memory is an issue we could look at using FBitStream or similar to pack what we have more tightly. (Note that we would need to support appending two request streams without alignment issues.)
	{
		const uint32 NumOutputDwords = NumUniqueVirtualTextures + Requests.Num() * 2;
		OutRequestStream.SetNum(NumOutputDwords);

		uint32 WriteIndex = 0;
		uint32 PreviousVirtualTextureId = ~0u;
		for (const FPackedRequest& Request : Requests)
		{
			uint32 VirtualTextureId = (uint32)(Request.PageId >> 32);
			if (WriteIndex == 0 || VirtualTextureId != PreviousVirtualTextureId)
			{
				OutRequestStream[WriteIndex++] = VirtualTextureId;
			}
			else
			{
				// Mark repeat flag in previous packed dword.
				OutRequestStream[WriteIndex - 1] |= 1;
			}
			PreviousVirtualTextureId = VirtualTextureId;

			OutRequestStream[WriteIndex++] = (uint32)(Request.PageId & 0xffffffff);
			// Write priority in top 16 bits of second dword. 
			// Lowest bit is reserved for repeat flag. It defaults off and may be set in next loop iteration.
			OutRequestStream[WriteIndex++] = (uint32)(Request.Priority) << 16;
		}

		check(WriteIndex == NumOutputDwords);
	}
}

#endif // WITH_EDITOR

void FVirtualTextureSystem::RequestRecordedTiles(TArray<uint32>&& InRequestStream, FIntPoint const& InCaptureResolution)
{
	UE::TScopeLock Lock(Mutex);

	if (PageRequestPlaybackBuffer.Num() == 0)
	{
		PageRequestPlaybackBuffer = MoveTemp(InRequestStream);
	}
	else
	{
		PageRequestPlaybackBuffer.Append(InRequestStream);
	}

	// We expect all recorded requests to have been captured at the same resolution.
	// If that turns out not to be the case we will need to store an array of recorded requests per resolution.
	ensure(PageRequestCaptureResolution == FIntPoint::ZeroValue || PageRequestCaptureResolution == InCaptureResolution);
	PageRequestCaptureResolution = InCaptureResolution;
}
