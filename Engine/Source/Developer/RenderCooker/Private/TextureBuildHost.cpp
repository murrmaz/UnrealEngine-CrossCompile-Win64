// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/ITextureBuildHost.h"

#if WITH_EDITORONLY_DATA

#include "Curves/CurveAtlasEditorData.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Texture.h"
#include "RenderCooker/TextureBuildData.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/ObjectSaveContext.h"

#if WITH_EDITOR
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/TexturePlatformData.h"
#include "Math/GuardedInt.h"
#include "RenderAssetsLogs.h"
#include "RenderCooker/TextureBuildTask.h"
#include "RenderCooker/TextureEncodingSettings.h"
#include "Streaming/Texture2DMipDataProvider_DDC.h"
#include "TextureCook.h"
#include "TextureDerivedData.h"
#include "TextureDerivedDataBuildUtils.h"
#endif

static struct FTextureBuildHost final : ITextureBuildHost
{
	FTextureBuildHost()
	{
		UTexture::SetBuildHost(this);
	}

	virtual void NotifyIfCompositeTextureChanged(UTexture& Texture) override
	{
		Texture.GetPartial<FTextureBuildData>().NotifyIfCompositeTextureChanged();
	}

	virtual void Serialize(UTexture& Texture, FArchive& Ar, const FStripDataFlags& StripFlags) override
	{
		Texture.GetPartial<FTextureBuildData>().SerializeBuildData(Ar, StripFlags);
	}

	virtual void GetAssetRegistryTags(const UTexture& Texture, FAssetRegistryTagsContext Context) override
	{
		Texture.GetPartial<FTextureBuildData>().GetAssetRegistryTags(Context);
	}

	virtual bool IsPossibleToStream(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().IsPossibleToStream();
	}

	virtual bool UsesLegacyGamma(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().bUseLegacyGamma;
	}

	virtual TextureMipGenSettings GetMipGenSettings(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().MipGenSettings;
	}

	virtual bool UsesNewMipFilter(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().bUseNewMipFilter;
	}

	virtual FIntPoint GetSourceSize(const UTexture& Texture) override
	{
		const FTextureSource& Source = Texture.GetPartial<FTextureBuildData>().Source;
		return FIntPoint((int32)Source.GetSizeX(), (int32)Source.GetSizeY());
	}

	virtual FIntPoint GetSourceLogicalSize(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.GetLogicalSize();
	}

	virtual bool LayOutCookedMips(UTexture& Texture, const FTexturePlatformData& PlatformData, FArchive& Ar, bool bStreamable, FTextureCookedMipLayout& OutLayout) override
	{
#if WITH_EDITOR
		return UE::TextureCook::LayOutCookedMips(Texture, PlatformData, Ar, bStreamable, OutLayout);
#else
		return false;
#endif
	}

#if WITH_EDITOR
	virtual void CachePlatformData(UTexture& Texture, bool bAsyncCache, bool bAllowAsyncBuild, bool bAllowAsyncLoading, ITextureCompressorModule* Compressor, bool bForceRebuild) override
	{
		UE::TextureDerivedData::CachePlatformData(Texture, bAsyncCache, bAllowAsyncBuild, bAllowAsyncLoading, Compressor, bForceRebuild);
	}

	virtual void BeginCachePlatformData(UTexture& Texture) override
	{
		UE::TextureDerivedData::BeginCachePlatformData(Texture);
	}

	virtual void BeginCacheForCookedPlatformData(UTexture& Texture, const ITargetPlatform* TargetPlatform) override
	{
		UE::TextureDerivedData::BeginCacheForCookedPlatformData(Texture, TargetPlatform);
	}

	virtual void ClearCachedCookedPlatformData(UTexture& Texture, const ITargetPlatform* TargetPlatform) override
	{
		UE::TextureDerivedData::ClearCachedCookedPlatformData(Texture, TargetPlatform);
	}

	virtual void ClearAllCachedCookedPlatformData(UTexture& Texture) override
	{
		UE::TextureDerivedData::ClearAllCachedCookedPlatformData(Texture);
	}

	virtual bool IsCachedCookedPlatformDataLoaded(UTexture& Texture, const ITargetPlatform* TargetPlatform) override
	{
		return UE::TextureDerivedData::IsCachedCookedPlatformDataLoaded(Texture, TargetPlatform);
	}

	virtual bool IsAsyncCacheComplete(const UTexture& Texture) override
	{
		return UE::TextureDerivedData::IsAsyncCacheComplete(Texture);
	}

	virtual bool TryCancelCachePlatformData(UTexture& Texture) override
	{
		return UE::TextureDerivedData::TryCancelCachePlatformData(Texture);
	}

	virtual void FinishCachePlatformData(UTexture& Texture) override
	{
		UE::TextureDerivedData::FinishCachePlatformData(Texture);
	}

	virtual void ForceRebuildPlatformData(UTexture& Texture) override
	{
		UE::TextureDerivedData::ForceRebuildPlatformData(Texture);
	}

	virtual void SerializeCookedPlatformData(UTexture& Texture, FArchive& Ar, bool bSerializeMipData) override
	{
		UE::TextureDerivedData::SerializeCookedPlatformData(Texture, Ar, bSerializeMipData);
	}

	virtual bool DownsizeImageUsingTextureSettings(const UTexture& Texture, const ITargetPlatform* TargetPlatform, FImage& InOutImage, int32 TargetSize, int32 LayerIndex, bool& OutMadeChanges) override
	{
		return UE::TextureDerivedData::DownsizeImageUsingTextureSettings(Texture, TargetPlatform, InOutImage, TargetSize, LayerIndex, OutMadeChanges);
	}

	virtual void GetTargetPlatformBuildSettings(const UTexture& Texture, const ITargetPlatform* TargetPlatform, TArray<TArray<FTextureBuildSettings>>& OutSettingsPerFormatPerLayer) override
	{
		UE::TextureDerivedData::GetTargetPlatformBuildSettings(Texture, TargetPlatform, OutSettingsPerFormatPerLayer);
	}

	virtual FGuid BuildLightingGuidFromHash(UTexture& Texture) override
	{
		return UE::TextureDerivedData::BuildLightingGuidFromHash(Texture);
	}

	virtual bool IsAsyncWorkComplete(const FTexturePlatformData& PlatformData) override
	{
		return UE::TextureDerivedData::IsAsyncWorkComplete(PlatformData);
	}

	virtual void FinishCache(FTexturePlatformData& PlatformData) override
	{
		UE::TextureDerivedData::FinishCache(PlatformData);
	}

	virtual void DestroyAsyncTask(FTexturePlatformData& PlatformData) override
	{
		if (!PlatformData.AsyncTask->Cancel())
		{
			PlatformData.AsyncTask->Wait();
		}
		delete PlatformData.AsyncTask;
		PlatformData.AsyncTask = nullptr;
	}

	virtual bool TryInlineMipData(FTexturePlatformData& PlatformData, int32 FirstMipToLoad, FStringView DebugContext) override
	{
		return UE::TextureDerivedData::TryInlineMipData(PlatformData, FirstMipToLoad, DebugContext);
	}

	virtual bool LoadDerivedStreamingMips(FTexturePlatformData& PlatformData, int32 FirstMipToLoad, void** OutMipData, int64* OutMipSize, FStringView DebugContext, int32& NumMipsCached) override
	{
		return UE::TextureDerivedData::LoadDerivedStreamingMips(PlatformData, FirstMipToLoad, OutMipData, OutMipSize, DebugContext, NumMipsCached);
	}

	virtual TFuture<TTuple<uint64, uint64>> LaunchEstimateOnDiskSizeTask(FTexturePlatformData& PlatformData, FOodleDataCompression::ECompressor OodleCompressor, FOodleDataCompression::ECompressionLevel OodleCompressionLevel, uint32 CompressionBlockSize, FStringView DebugContext) override
	{
		return UE::TextureDerivedData::LaunchEstimateOnDiskSizeTask(PlatformData, OodleCompressor, OodleCompressionLevel, CompressionBlockSize, DebugContext);
	}

	virtual void SetModernSettingsForNewOrChangedTexture(UTexture& Texture) override
	{
		Texture.GetPartial<FTextureBuildData>().SetModernSettingsForNewOrChangedTexture();
	}

	virtual void ExportCustomProperties(UTexture& Texture, FOutputDevice& Out, uint32 Indent) override
	{
		Texture.GetPartial<FTextureBuildData>().ExportCustomProperties(Out, Indent);
	}

	virtual void ImportCustomProperties(UTexture& Texture, const TCHAR* SourceText, FFeedbackContext* Warn) override
	{
		Texture.GetPartial<FTextureBuildData>().ImportCustomProperties(SourceText, Warn);
	}

	virtual void PostEditImport(UTexture& Texture) override
	{
		Texture.GetPartial<FTextureBuildData>().PostEditImport();
	}

	virtual bool CanEditChange(const UTexture& Texture, const FProperty* InProperty) override
	{
		if (!Texture.GetPartial<FTextureBuildData>().CanEditChange(InProperty))
		{
			return false;
		}
		const UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(&Texture);
		return !Atlas || Atlas->GetPartial<FCurveAtlasEditorData>().CanEditProperty(*InProperty);
	}

	virtual void UpdateOodleTextureSdkVersionToLatest(UTexture& Texture, bool bDoPrePostEditChangeIfChanging) override
	{
		Texture.GetPartial<FTextureBuildData>().UpdateOodleTextureSdkVersionToLatest(bDoPrePostEditChangeIfChanging);
	}

	virtual void ValidateSettingsAfterImportOrEdit(UTexture& Texture, bool* pRequiresNotifyMaterials) override
	{
		Texture.GetPartial<FTextureBuildData>().ValidateSettingsAfterImportOrEdit(pRequiresNotifyMaterials);
	}

	virtual void PostEditChangeProperty(UTexture& Texture, FPropertyChangedEvent& PropertyChangedEvent) override
	{
		Texture.GetPartial<FTextureBuildData>().PostEditChangeProperty(PropertyChangedEvent);
		if (UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(&Texture))
		{
			Atlas->GetPartial<FCurveAtlasEditorData>().OnPropertyChanged(PropertyChangedEvent);
		}
	}

	virtual void PostInitProperties(UTexture& Texture) override
	{
		Texture.GetPartial<FTextureBuildData>().PostInitTextureProperties();
	}

	virtual void PreparePostLoad(UTexture2D& Texture) override
	{
		// An atlas's source is generated from its curves, which may have changed while the atlas wasn't loaded
		if (UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(&Texture))
		{
			Atlas->GetPartial<FCurveAtlasEditorData>().BindCurvesAndUpdateTextures();
		}
	}

	virtual void PreSave(UTexture& Texture, FObjectPreSaveContext ObjectSaveContext) override
	{
		Texture.GetPartial<FTextureBuildData>().PreSave(ObjectSaveContext);
	}

	virtual bool IsPossibleToStreamWhileSaving(const UTexture& Texture, const UPackage* SavingPackage) override
	{
		return Texture.GetPartial<FTextureBuildData>().IsPossibleToStreamWhileSaving(SavingPackage);
	}

	virtual void GetDefaultFormatSettings(const UTexture& Texture, FTextureFormatSettings& OutSettings) override
	{
		Texture.GetPartial<FTextureBuildData>().GetDefaultFormatSettings(OutSettings);
	}

	virtual void GetLayerFormatSettings(const UTexture& Texture, int32 LayerIndex, FTextureFormatSettings& OutSettings) override
	{
		Texture.GetPartial<FTextureBuildData>().GetLayerFormatSettings(LayerIndex, OutSettings);
	}

	virtual void SetLayerFormatSettings(UTexture& Texture, int32 LayerIndex, const FTextureFormatSettings& InSettings) override
	{
		Texture.GetPartial<FTextureBuildData>().SetLayerFormatSettings(LayerIndex, InSettings);
	}

	virtual void GetBuiltTextureSize(const UTexture& Texture, const ITargetPlatformSettings* TargetPlatformSettings, int32& SizeX, int32& SizeY, int32& SizeZ) override
	{
		Texture.GetPartial<FTextureBuildData>().GetBuiltTextureSize(TargetPlatformSettings, SizeX, SizeY, SizeZ);
	}

	virtual void GetPlatformTextureFormatNamesWithPrefix(const UTexture& Texture, const ITargetPlatform* TargetPlatform, TArray<TArray<FName>>& OutFormats) override
	{
		Texture.GetPartial<FTextureBuildData>().GetPlatformTextureFormatNamesWithPrefix(TargetPlatform, OutFormats);
	}

	virtual void GetDefaultTextureFormatNamePerLayer(const UTexture& Texture, TArray<FName>& OutFormatNames, const ITargetPlatformSettings* TargetPlatformSettings, const ITargetPlatformControls* TargetPlatformControls, bool bSupportCompressedVolumeTexture, bool bSupportFilteredFloat32Textures) override
	{
		const int32 NumLayers = Texture.GetPartial<FTextureBuildData>().Source.GetNumLayers();
		OutFormatNames.Reserve(NumLayers);
		for (int32 LayerIndex = 0; LayerIndex < NumLayers; ++LayerIndex)
		{
			OutFormatNames.Add(Texture.GetPartial<FTextureBuildData>().GetDefaultTextureFormatName(TargetPlatformSettings, TargetPlatformControls, LayerIndex, bSupportCompressedVolumeTexture, bSupportFilteredFloat32Textures));
		}
	}

	virtual void GetSourceDiskAndMemorySize(const UTexture& Texture, int64& OutDiskSize, int64& OutMemorySize) override
	{
		const FTextureSource& Source = Texture.GetPartial<FTextureBuildData>().Source;
		OutMemorySize = Source.CalcMipSize(0);
		OutDiskSize = Source.GetSizeOnDisk();
	}

	virtual FString GetSourceIdString(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.GetIdString();
	}

	virtual FGuid GetSourceId(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.GetId();
	}

	virtual bool ComputeTextureSourceChannelMinMax(const UTexture& Texture, FLinearColor& OutColorMin, FLinearColor& OutColorMax) override
	{
		return Texture.GetPartial<FTextureBuildData>().ComputeTextureSourceChannelMinMax(OutColorMin, OutColorMax);
	}

	virtual bool RequiresVirtualTexturing(const UTexture& Texture) override
	{
		const FTextureSource& Source = Texture.GetPartial<FTextureBuildData>().Source;
		return Source.IsValid() && Source.GetNumLayers() > 1;
	}

	virtual ETextureEncodeSpeed GetDesiredEncodeSpeed(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().CompressFinal ? ETextureEncodeSpeed::Final : FResolvedTextureEncodingSettings::Get().EncodeSpeed;
	}

	virtual bool IsSourceValid(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.IsValid();
	}

	virtual int32 GetMaxTextureSize(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().MaxTextureSize;
	}

	virtual bool HasHDRSource(const UTexture& Texture, int32 LayerIndex) override
	{
		return FTextureSource::IsHDR(Texture.GetPartial<FTextureBuildData>().Source.GetFormat(LayerIndex));
	}

	virtual bool IsUDIM(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.GetNumBlocks() > 1;
	}

	virtual float GetAverageBrightness(UTexture2D& Texture, bool bIgnoreTrueBlack, bool bUseGrayscale) override
	{
		float AvgBrightness = -1.0f;

		// @todo Oodle : GetAverageColor is done in a few places ; factor out to an FImage helper?

		TArray64<uint8> RawData;
		// use the source art if it exists
		if (Texture.GetPartial<FTextureBuildData>().Source.IsValid() && Texture.GetPartial<FTextureBuildData>().Source.GetFormat() == TSF_BGRA8)
		{
			Texture.GetPartial<FTextureBuildData>().Source.GetMipData(RawData, 0);
		}
		else
		{
			UE_LOGF(LogTexture, Log, "No SourceArt available for %ls", *Texture.GetPathName());
		}

		if (RawData.Num() > 0)
		{
			int32 SizeX = Texture.GetPartial<FTextureBuildData>().Source.GetSizeX();
			int32 SizeY = Texture.GetPartial<FTextureBuildData>().Source.GetSizeY();
			double PixelSum = 0.0f;
			int32 Divisor = SizeX * SizeY;
			const FColor* ColorData = (const FColor*)RawData.GetData();
			for (int32 Y = 0; Y < SizeY; Y++)
			{
				for (int32 X = 0; X < SizeX; X++)
				{
					if ((ColorData->R == 0) && (ColorData->G == 0) && (ColorData->B == 0) && bIgnoreTrueBlack)
					{
						ColorData++;
						Divisor--;
						continue;
					}

					FLinearColor CurrentColor;
					if (Texture.SRGB == true)
					{
						CurrentColor = Texture.GetPartial<FTextureBuildData>().bUseLegacyGamma ? FLinearColor::FromPow22Color(*ColorData) : FLinearColor(*ColorData);
					}
					else
					{
						CurrentColor.R = float(ColorData->R) / 255.0f;
						CurrentColor.G = float(ColorData->G) / 255.0f;
						CurrentColor.B = float(ColorData->B) / 255.0f;
					}

					if (bUseGrayscale == true)
					{
						PixelSum += CurrentColor.R * 0.30f + CurrentColor.G * 0.59f + CurrentColor.B * 0.11f;
					}
					else
					{
						PixelSum += FMath::Max<float>(CurrentColor.R, FMath::Max<float>(CurrentColor.G, CurrentColor.B));
					}

					ColorData++;
				}
			}
			if (Divisor > 0)
			{
				AvgBrightness = PixelSum / Divisor;
			}
		}
		return AvgBrightness;
	}

	virtual bool GetSourceArtCRC(UTexture2D& Texture, uint32& OutSourceCRC) override
	{
		bool bResult = false;
		TArray64<uint8> RawData;
		// use the source art if it exists
		if (Texture.GetPartial<FTextureBuildData>().Source.IsValid())
		{
			// Decompress source art.
			Texture.GetPartial<FTextureBuildData>().Source.GetMipData(RawData, 0);
		}
		else
		{
			UE_LOGF(LogTexture, Log, "No SourceArt available for %ls", *Texture.GetPathName());
		}

		if (RawData.Num() > 0)
		{
			OutSourceCRC = FCrc::MemCrc_DEPRECATED((void*)(RawData.GetData()), RawData.Num());
			bResult = true;
		}
		return bResult;
	}

	virtual bool HasSameSourceArt(UTexture2D& A, UTexture2D& B) override
	{
		bool bResult = false;

		if ( ! A.GetPartial<FTextureBuildData>().Source.IsValid() || ! B.GetPartial<FTextureBuildData>().Source.IsValid() )
		{
			return false;
		}

		TArray64<uint8> RawData1;
		TArray64<uint8> RawData2;
		int32 SizeX = 0;
		int32 SizeY = 0;

		// Need to handle UDIM here?
		if ((A.GetPartial<FTextureBuildData>().Source.GetSizeX() == B.GetPartial<FTextureBuildData>().Source.GetSizeX()) && 
			(A.GetPartial<FTextureBuildData>().Source.GetSizeY() == B.GetPartial<FTextureBuildData>().Source.GetSizeY()) &&
			(A.GetPartial<FTextureBuildData>().Source.GetNumMips() == B.GetPartial<FTextureBuildData>().Source.GetNumMips()) &&
			(A.GetPartial<FTextureBuildData>().Source.GetNumMips() == 1) &&
			(A.GetPartial<FTextureBuildData>().Source.GetFormat() == B.GetPartial<FTextureBuildData>().Source.GetFormat()) &&
			(A.SRGB == B.SRGB))
		{
			A.GetPartial<FTextureBuildData>().Source.GetMipData(RawData1, 0);
			B.GetPartial<FTextureBuildData>().Source.GetMipData(RawData2, 0);
		}

		if ((RawData1.Num() > 0) && (RawData1.Num() == RawData2.Num()))
		{
			if (RawData1 == RawData2)
			{
				bResult = true;
			}
		}
		return bResult;
	}

	virtual int32 GetSourceNumSlices(const UTexture& Texture) override
	{
		return Texture.GetPartial<FTextureBuildData>().Source.GetNumSlices();
	}

	virtual void InitSource(UTexture& Texture, int32 SizeX, int32 SizeY, int32 NumSlices, int32 NumMips, ETextureSourceFormat Format, const uint8* Data) override
	{
		Texture.GetPartial<FTextureBuildData>().Source.Init(SizeX, SizeY, NumSlices, NumMips, Format, Data);
	}

	virtual void ResetSource(UTexture& Texture) override
	{
		FTextureSource& Source = Texture.GetPartial<FTextureBuildData>().Source;
		Source = FTextureSource();
		Source.SetOwner(&Texture);
	}

	virtual bool InitVolumeSourceFromTiles(UTexture& Texture, UTexture& TiledTexture, int32 TileSizeX, int32 TileSizeY, int32 MaxNumSlices) override
	{
		// Returns 0 if the product of A and B would overflow
		auto CheckedNonNegativeProduct = [](int32 A, int32 B)
		{
			FGuardedInt32 Product = FGuardedInt32(A) * FGuardedInt32(B);
			return Product.Get(0);
		};

		FTextureSource& InitialSource = TiledTexture.GetPartial<FTextureBuildData>().Source;
		if (TileSizeX <= 0 || TileSizeY <= 0 || !InitialSource.IsValid())
		{
			return false;
		}

		const int32 Num2DTileX = InitialSource.GetSizeX() / TileSizeX;
		const int32 Num2DTileY = InitialSource.GetSizeY() / TileSizeY;
		const int32 TileSizeZ = FMath::Min<int32>(Num2DTileX * Num2DTileY, MaxNumSlices);
		if (TileSizeZ <= 0)
		{
			return false;
		}

		const int32 FormatDataSize = InitialSource.GetBytesPerPixel();

		// Do an overflow checked product to avoid AllocationSize being smaller than the actual required memory which would cause
		// the following loops to write past the allocation. We also force allocations to be <2GB with this by using int32.
		const int32 AllocationSize = CheckedNonNegativeProduct(
			CheckedNonNegativeProduct(TileSizeX, TileSizeY),
			CheckedNonNegativeProduct(TileSizeZ, FormatDataSize));
		if (AllocationSize <= 0)
		{
			return false;
		}

		TArray64<uint8> Ref2DData;
		if (!InitialSource.GetMipData(Ref2DData, 0))
		{
			return false;
		}

		uint8* NewData = (uint8*)FMemory::Malloc(AllocationSize);
		uint8* CurPos = NewData;

		for (int32 PosZ = 0; PosZ < TileSizeZ; ++PosZ)
		{
			const int32 RefTile2DPosX = (PosZ % Num2DTileX) * TileSizeX;
			const int32 RefTile2DPosY = ((PosZ / Num2DTileX) % Num2DTileY) * TileSizeY;

			for (int32 PosY = 0; PosY < TileSizeY; ++PosY)
			{
				const int32 Ref2DPosY = RefTile2DPosY + PosY;

				for (int32 PosX = 0; PosX < TileSizeX; ++PosX)
				{
					const int32 Ref2DPosX = RefTile2DPosX + PosX;
					const int32 RefPos = Ref2DPosX + Ref2DPosY * InitialSource.GetSizeX();
					FMemory::Memcpy(CurPos, Ref2DData.GetData() + RefPos * FormatDataSize, FormatDataSize);
					CurPos += FormatDataSize;
				}
			}
		}

		Texture.GetPartial<FTextureBuildData>().Source.Init(TileSizeX, TileSizeY, TileSizeZ, 1, InitialSource.GetFormat(), NewData);

		FMemory::Free(NewData);
		return true;
	}

	virtual FTextureMipDataProvider* CreateDerivedDataCacheMipDataProvider(UTexture& Texture) override
	{
		return new FTexture2DMipDataProvider_DDC(&Texture);
	}

	virtual void Texture2D_OnCookEvent(UTexture2D& Texture, UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override
	{
		UE::TextureCook::Texture2DOnCookEvent(Texture, CookEvent, CookContext);
	}

	virtual bool TextureCube_OnCookEvent(UTextureCube& Texture, UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override
	{
		return UE::TextureCook::TextureCubeOnCookEvent(Texture, CookEvent, CookContext);
	}

	virtual bool TextureCube_NeedsLoadForTargetPlatform(const UTextureCube& Texture, const ITargetPlatform& TargetPlatform) override
	{
		return UE::TextureCook::TextureCubeNeedsLoadForTargetPlatform(Texture, TargetPlatform);
	}

	virtual int32 GetMipQualityLevel(const ITargetPlatform& TargetPlatform, TextureGroup LODGroup, int32 MipSizeX, int32 MipSizeY) override
	{
		return UE::TextureCook::GetMipQualityLevel(TargetPlatform, LODGroup, MipSizeX, MipSizeY);
	}
#endif
} GTextureBuildHostInstance;

#endif // WITH_EDITORONLY_DATA
