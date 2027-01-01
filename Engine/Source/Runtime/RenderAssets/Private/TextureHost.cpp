// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/ITextureHost.h"

#include "Async/Future.h"
#include "ColorManagement/ColorSpace.h"
#include "Engine/ITextureBuildHost.h"
#include "Engine/TexturePlatformData.h"
#include "TextureHostPrivate.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/ObjectSaveContext.h"

// The hosts of a process without the layers above RenderAssets: no streaming, no materials and no texture build.

static struct FDefaultTextureHost final : ITextureHost
{
	virtual const UTextureLODSettings* GetActiveLODSettings() override { return nullptr; }
	virtual bool IsStreamingEnabled() override { return false; }
	virtual void ForceUpdateStreaming() override {}
	virtual void OnLoaded(UTexture&) override {}
	virtual void OnDestroyed(UTexture&) override {}
	virtual FTextureResource* CreateVirtualTexture2DResource(const UTexture2D&) override { return nullptr; }
	virtual void GetVirtualTextureInfo(const FVirtualTexture2DResource&, uint32&, uint32&) override {}
	virtual void LockVirtualTextureTiles(FVirtualTexture2DResource&, int32) override {}

#if WITH_EDITORONLY_DATA
	virtual void GetAssetRegistryTags(const UTexture&, FAssetRegistryTagsContext) override {}
#endif

#if WITH_EDITOR
	virtual bool IsAsyncCompilationAllowed(UTexture&) override { return false; }
	virtual void AddToCompilation(UTexture&) override {}
	virtual void FinishCompilation(TArrayView<UTexture* const>) override {}
	virtual void ForceDeferredRebuildAnyThread(const TWeakObjectPtr<UTexture>&) override {}
	virtual void SaveStallStack(uint64) override {}
	virtual UTexture2D* GetDefaultTexture2D(const UTexture2D&) override { return nullptr; }
	virtual UVolumeTexture* GetDefaultVolumeTexture(const UVolumeTexture&) override { return nullptr; }
	virtual void MarkCompilationAsCanceled(UTexture&) override {}
	virtual TArray<UTexture*> GetTexturesAffectedByTexture(UTexture&) override { return {}; }
	virtual void NotifyCompositeTextureChanged(UTexture&) override {}
	virtual void UpdateDependentMaterials(UTexture&) override {}
	virtual void NotifyMaterials(UTexture&, bool) override {}
	virtual FVector2D GetWhiteChromaticityCoordinate() override { return UE::Color::GetWhitePoint(UE::Color::EWhitePoint::CIE1931_D65); }
	virtual bool IsAutosaving() override { return false; }
#endif
} GDefaultTextureHost;

ITextureHost* GTextureHost = &GDefaultTextureHost;

#if WITH_EDITORONLY_DATA

static struct FDefaultTextureBuildHost final : ITextureBuildHost
{
	virtual void NotifyIfCompositeTextureChanged(UTexture&) override {}
	virtual void Serialize(UTexture&, FArchive&, const FStripDataFlags&) override {}
	virtual void GetAssetRegistryTags(const UTexture&, FAssetRegistryTagsContext) override {}
	virtual bool IsPossibleToStream(const UTexture&) override { return true; }
	virtual bool UsesLegacyGamma(const UTexture&) override { return false; }
	virtual TextureMipGenSettings GetMipGenSettings(const UTexture&) override { return TMGS_FromTextureGroup; }
	virtual bool UsesNewMipFilter(const UTexture&) override { return false; }
	virtual FIntPoint GetSourceSize(const UTexture&) override { return FIntPoint::ZeroValue; }
	virtual FIntPoint GetSourceLogicalSize(const UTexture&) override { return FIntPoint::ZeroValue; }
	virtual bool LayOutCookedMips(UTexture&, const FTexturePlatformData&, FArchive&, bool, FTextureCookedMipLayout&) override { return false; }

#if WITH_EDITOR
	virtual void CachePlatformData(UTexture&, bool, bool, bool, ITextureCompressorModule*, bool) override {}
	virtual void BeginCachePlatformData(UTexture&) override {}
	virtual void BeginCacheForCookedPlatformData(UTexture&, const ITargetPlatform*) override {}
	virtual void ClearCachedCookedPlatformData(UTexture&, const ITargetPlatform*) override {}
	virtual void ClearAllCachedCookedPlatformData(UTexture&) override {}
	virtual bool IsCachedCookedPlatformDataLoaded(UTexture&, const ITargetPlatform*) override { return true; }
	virtual bool IsAsyncCacheComplete(const UTexture&) override { return true; }
	virtual bool TryCancelCachePlatformData(UTexture&) override { return true; }
	virtual void FinishCachePlatformData(UTexture&) override {}
	virtual void ForceRebuildPlatformData(UTexture&) override {}
	virtual void SerializeCookedPlatformData(UTexture&, FArchive& Ar, bool) override { FName PixelFormatName; Ar << PixelFormatName; }
	virtual bool DownsizeImageUsingTextureSettings(const UTexture&, const ITargetPlatform*, FImage&, int32, int32, bool&) override { return false; }
	virtual void GetTargetPlatformBuildSettings(const UTexture&, const ITargetPlatform*, TArray<TArray<FTextureBuildSettings>>&) override {}
	virtual FGuid BuildLightingGuidFromHash(UTexture&) override { return FGuid::NewGuid(); }

	virtual bool IsAsyncWorkComplete(const FTexturePlatformData&) override { return true; }
	virtual void FinishCache(FTexturePlatformData&) override {}
	virtual void DestroyAsyncTask(FTexturePlatformData&) override {}
	virtual bool TryInlineMipData(FTexturePlatformData&, int32, FStringView) override { return false; }
	virtual bool LoadDerivedStreamingMips(FTexturePlatformData&, int32, void**, int64*, FStringView, int32&) override { return true; }
	virtual TFuture<TTuple<uint64, uint64>> LaunchEstimateOnDiskSizeTask(FTexturePlatformData&, FOodleDataCompression::ECompressor, FOodleDataCompression::ECompressionLevel, uint32, FStringView) override { return MakeFulfilledPromise<TTuple<uint64, uint64>>(0, 0).GetFuture(); }

	virtual void SetModernSettingsForNewOrChangedTexture(UTexture&) override {}
	virtual void ExportCustomProperties(UTexture&, FOutputDevice&, uint32) override {}
	virtual void ImportCustomProperties(UTexture&, const TCHAR*, FFeedbackContext*) override {}
	virtual void PostEditImport(UTexture&) override {}
	virtual bool CanEditChange(const UTexture&, const FProperty*) override { return true; }
	virtual void UpdateOodleTextureSdkVersionToLatest(UTexture&, bool) override {}
	virtual void ValidateSettingsAfterImportOrEdit(UTexture&, bool*) override {}
	virtual void PostEditChangeProperty(UTexture& Texture, FPropertyChangedEvent& PropertyChangedEvent) override { Texture.UStreamableRenderAsset::PostEditChangeProperty(PropertyChangedEvent); }
	virtual void PostInitProperties(UTexture&) override {}
	virtual void PreparePostLoad(UTexture2D&) override {}
	virtual void PreSave(UTexture&, FObjectPreSaveContext) override {}
	virtual bool IsPossibleToStreamWhileSaving(const UTexture& Texture, const UPackage*) override { return Texture.IsPossibleToStream(); }
	virtual void GetDefaultFormatSettings(const UTexture&, FTextureFormatSettings&) override {}
	virtual void GetLayerFormatSettings(const UTexture&, int32, FTextureFormatSettings&) override {}
	virtual void SetLayerFormatSettings(UTexture&, int32, const FTextureFormatSettings&) override {}
	virtual void GetBuiltTextureSize(const UTexture&, const ITargetPlatformSettings*, int32&, int32&, int32&) override {}
	virtual void GetPlatformTextureFormatNamesWithPrefix(const UTexture&, const ITargetPlatform*, TArray<TArray<FName>>&) override {}
	virtual void GetDefaultTextureFormatNamePerLayer(const UTexture&, TArray<FName>&, const ITargetPlatformSettings*, const ITargetPlatformControls*, bool, bool) override {}
	virtual void GetSourceDiskAndMemorySize(const UTexture&, int64&, int64&) override {}
	virtual FString GetSourceIdString(const UTexture&) override { return {}; }
	virtual FGuid GetSourceId(const UTexture&) override { return {}; }
	virtual bool ComputeTextureSourceChannelMinMax(const UTexture&, FLinearColor&, FLinearColor&) override { return false; }
	virtual bool RequiresVirtualTexturing(const UTexture&) override { return false; }
	virtual ETextureEncodeSpeed GetDesiredEncodeSpeed(const UTexture&) override { return ETextureEncodeSpeed::Final; }
	virtual bool IsSourceValid(const UTexture&) override { return false; }
	virtual int32 GetMaxTextureSize(const UTexture&) override { return 0; }
	virtual bool HasHDRSource(const UTexture&, int32) override { return false; }
	virtual bool IsUDIM(const UTexture&) override { return false; }
	virtual float GetAverageBrightness(UTexture2D&, bool, bool) override { return -1.0f; }
	virtual bool GetSourceArtCRC(UTexture2D&, uint32&) override { return false; }
	virtual bool HasSameSourceArt(UTexture2D&, UTexture2D&) override { return false; }
	virtual int32 GetSourceNumSlices(const UTexture&) override { return 0; }
	virtual void InitSource(UTexture&, int32, int32, int32, int32, ETextureSourceFormat, const uint8*) override {}
	virtual void ResetSource(UTexture&) override {}
	virtual bool InitVolumeSourceFromTiles(UTexture&, UTexture&, int32, int32, int32) override { return false; }
	virtual FTextureMipDataProvider* CreateDerivedDataCacheMipDataProvider(UTexture&) override { return nullptr; }
	virtual void Texture2D_OnCookEvent(UTexture2D&, UE::Cook::ECookEvent, UE::Cook::FCookEventContext&) override {}
	virtual bool TextureCube_OnCookEvent(UTextureCube&, UE::Cook::ECookEvent, UE::Cook::FCookEventContext&) override { return false; }
	virtual bool TextureCube_NeedsLoadForTargetPlatform(const UTextureCube&, const ITargetPlatform&) override { return true; }
	virtual int32 GetMipQualityLevel(const ITargetPlatform&, TextureGroup, int32, int32) override { return INDEX_NONE; }
#endif
} GDefaultTextureBuildHost;

ITextureBuildHost* GTextureBuildHost = &GDefaultTextureBuildHost;

#endif
