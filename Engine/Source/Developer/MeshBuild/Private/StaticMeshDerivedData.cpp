// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshDerivedData.h"

#if WITH_EDITOR
#include "DerivedDataCacheKeyProxy.h"
#include "IO/IoHash.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshRenderData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshDerivedData)

#if WITH_EDITOR
FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData()
	: NaniteBuildData(MakeUnique<FStaticMeshNaniteBuildData>())
{
}

FStaticMeshRenderDataBuildData::~FStaticMeshRenderDataBuildData() = default;
FStaticMeshRenderDataBuildData::FStaticMeshRenderDataBuildData(FStaticMeshRenderDataBuildData&&) = default;
FStaticMeshRenderDataBuildData& FStaticMeshRenderDataBuildData::operator=(FStaticMeshRenderDataBuildData&&) = default;

bool FStaticMeshRenderDataBuildData::EmulatesNaniteFallbackMesh(bool bDerivedDataHasFallbackMesh) const
{
	return DerivedDataKey.IsEmpty() ? bDerivedDataHasFallbackMesh : NaniteBuildData->bForceGenerateNaniteFallbackMesh;
}

void FStaticMeshRenderDataBuildData::CopyCacheRetryData(const FStaticMeshRenderDataBuildData& Other)
{
	DerivedDataKey = Other.DerivedDataKey;
	SupportedPlatforms = Other.SupportedPlatforms;
	NumCacheAttempts = Other.NumCacheAttempts;
}

const FStaticMeshRenderDataBuildData* FStaticMeshDerivedData::FindBuildData(const FStaticMeshRenderData& RenderData) const
{
	if (&RenderData == GetOwner().GetRenderData())
	{
		return &RunningBuildData;
	}
	for (const FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		if (Cached.RenderData.Get() == &RenderData)
		{
			return &Cached.BuildData;
		}
	}
	return nullptr;
}

const FString& FStaticMeshDerivedData::GetRenderDataDerivedDataKey() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	static const FString NoKey;
	return GetOwner().GetRenderData() ? RunningBuildData.DerivedDataKey : NoKey;
}

uint64 FStaticMeshDerivedData::GetEstimatedCompressedSize() const
{
	// GetRenderData waits for an async build that may replace the running render data and reset its build data.
	return GetOwner().GetRenderData() ? RunningBuildData.EstimatedCompressedSize : 0;
}

uint64 FStaticMeshDerivedData::GetEstimatedNaniteCompressedSize() const
{
	return GetOwner().GetRenderData() ? RunningBuildData.NaniteBuildData->EstimatedNaniteTotalCompressedSize : 0;
}

void FStaticMeshDerivedData::ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor)
{
	for (FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Visitor(*Cached.RenderData);
	}
}

bool FStaticMeshDerivedData::GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const
{
	if (const FStaticMeshRenderDataBuildData* BuildData = FindBuildData(RenderData))
	{
		OutKey = BuildData->NaniteBuildData->EditorData.DDCKey;
		OutRawHash = BuildData->NaniteBuildData->EditorData.DDCRawHash;
		return true;
	}
	return false;
}

void FStaticMeshDerivedData::GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const
{
	for (const FStaticMeshPlatformRenderData& Cached : CachedPlatformRenderData)
	{
		Cached.RenderData->GetResourceSizeEx(CumulativeResourceSize);
	}
}

void FStaticMeshDerivedData::ResetRunningRenderDataBuildData()
{
	// Caching sets the key first, so build data without a key and without platform render data is still in its initial state;
	// skipping it saves an allocation on every SetRenderData and on each IsReadyForFinishDestroy poll.
	if (RunningBuildData.DerivedDataKey.IsEmpty() && CachedPlatformRenderData.IsEmpty())
	{
		return;
	}
	RunningBuildData = FStaticMeshRenderDataBuildData();
	CachedPlatformRenderData.Empty();
}
#endif // WITH_EDITOR
