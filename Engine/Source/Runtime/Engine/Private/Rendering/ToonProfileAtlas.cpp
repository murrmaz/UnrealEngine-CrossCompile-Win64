// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/ToonProfileAtlas.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/IToonProfileHost.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureCube.h"
#include "Engine/ToonProfile.h"
#include "EngineModule.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialProfileType.h"
#include "Math/Float16.h"
#include "PixelShaderUtils.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphResources.h"
#include "Rendering/Texture2DResource.h"
#include "Rendering/ToonProfileAtlasNotifications.h"
#include "RenderingThread.h"
#include "RenderTargetPool.h"
#include "ShaderCompilerCore.h"
#include "SubstrateDefinitions.h"
#include "ToonProfileDefinitions.h"

DEFINE_LOG_CATEGORY_STATIC(LogToonProfile, Log, All);

///////////////////////////////////////////////////////////////////////////////////////////////////


static TAutoConsoleVariable<int32> CVarToonProfileResolution(
	TEXT("r.Substrate.ToonProfile.Resolution"),
	64,
	TEXT("The resolution of the toon profile texture.\n"),
	ECVF_RenderThreadSafe
);

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
static TAutoConsoleVariable<int32> CVarToonProfileForceUpdate(
	TEXT("r.Substrate.ToonProfile.ForceUpdate"),
	0,
	TEXT("0: Only update the toon profile as needed.\n")
	TEXT("1: Force to update the toon profile every frame for debugging.\n"),
	ECVF_Cheat | ECVF_RenderThreadSafe);
#endif

static uint32 GetToonProfileResolution()
{
	return FMath::Max(64, CVarToonProfileResolution.GetValueOnRenderThread());
}

static bool ForceUpdateToonProfile()
{
	static int32 LastToonProfileResolution = 0;
	const int32 NewToonProfileResolution = GetToonProfileResolution();
	if (LastToonProfileResolution != NewToonProfileResolution)
	{
		LastToonProfileResolution = NewToonProfileResolution;
		return true;
	}

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	return (CVarToonProfileForceUpdate.GetValueOnAnyThread() == 1);
#else
	return false;
#endif
}

///////////////////////////////////////////////////////////////////////////////////////////////////

class FToonProfileUpdateAtlasTileCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FToonProfileUpdateAtlasTileCS);
	SHADER_USE_PARAMETER_STRUCT(FToonProfileUpdateAtlasTileCS, FGlobalShader);

	using FPermutationDomain = TShaderPermutationDomain<>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER(FIntPoint, ToonProfileTextureResolution)
		SHADER_PARAMETER(uint32, ToonProfileIndex)
		SHADER_PARAMETER(float, DiffuseRampOffsetStrength)
		SHADER_PARAMETER(float, DiffuseRampOffsetSize)
		SHADER_PARAMETER(float, SpecularRampOffsetStrength)
		SHADER_PARAMETER(float, SpecularRampOffsetSize)
		SHADER_PARAMETER(float, ShadowHatchingPatternSize)
		SHADER_PARAMETER(float, ShadowHatchingPatternStrength)
		SHADER_PARAMETER(FLinearColor, ShadowColor)
		SHADER_PARAMETER(float, DiffuseIndirectScale)
		SHADER_PARAMETER(float, SpecularIndirectScale)
		SHADER_PARAMETER(float, bDiffuseRampIncludeShadow)
		SHADER_PARAMETER(float, SpecularIndirectReflectionTextureAdditive)
		SHADER_PARAMETER(FLinearColor, SpecularIndirectReflectionTextureColor)
		SHADER_PARAMETER(uint32, SpecularIndirectReflectionMode)

		SHADER_PARAMETER(float, ToonProfileShadowExtinctionCoefficientInInvCentimeter)

		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray, ToonProfileTexture)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, DiffuseRampOffsetTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, DiffuseRampOffsetTextureSampler)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SpecularRampOffsetTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, SpecularRampOffsetTextureSampler)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, ShadowHatchingPatternTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, ShadowHatchingPatternTextureSampler)

		SHADER_PARAMETER_RDG_TEXTURE(TextureCube, SpecularIndirectReflectionCubemapTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, SpecularIndirectReflectionCubemapTextureSampler)

		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SpecularIndirectReflection2DTexture)
		SHADER_PARAMETER_SAMPLER(SamplerState, SpecularIndirectReflection2DTextureSampler)

		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, DiffuseRampBufferSRV)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, SpecularRampBufferSRV)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, ShadowRampBufferSRV)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, EnvDiffuseRampBufferSRV)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer, EnvSpecularRampBufferSRV)
	END_SHADER_PARAMETER_STRUCT()

	static int32 GetThreadGroupSize()
	{
		return 8;
	}

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return Substrate::IsToonProfileEnabled();
	}
	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.SetDefine(TEXT("THREAD_GROUP_COUNT"), GetThreadGroupSize());
	}
};

IMPLEMENT_GLOBAL_SHADER(FToonProfileUpdateAtlasTileCS, "/Engine/Private/ToonProfile.usf", "ToonProfileUpdateAtlasTileCS", SF_Compute);

///////////////////////////////////////////////////////////////////////////////////////////////////
// FToonProfileTextureManager

struct FToonProfileIdQuery
{
	bool bFound = false;		// default to not found
	uint32 AllocationId = 0;	// default entry
};

// render thread
class FToonProfileTextureManager : public FRenderResource
{
public:
	// constructor
	FToonProfileTextureManager();

	// destructor
	~FToonProfileTextureManager();


	// convenience, can be optimized 
	// @param Profile must not be 0, game thread pointer, do not dereference, only for comparison
	int32 AddOrUpdateProfile(const UToonProfile* InProfile, const FGuid& InGuid, const FToonProfileStruct InSettings);

	// O(n) n is a small number
	// @param InProfile must not be 0, game thread pointer, do not dereference, only for comparison
	// @return AllocationId INDEX_NONE: no allocation, should be deallocated with DeallocateToonProfile()
	int32 AddProfile(const UToonProfile* InProfile, const FGuid& InGuid, const FToonProfileStruct Settings);

	// O(n) to find the element, n is the SSProfile count and usually quite small
	void RemoveProfile(const UToonProfile* InProfile);

	// @param InProfile must not be 0, game thread pointer, do not dereference, only for comparison
	void UpdateProfile(const UToonProfile* InProfile, const FToonProfileStruct InSettings);

	// @param InProfile must not be 0, game thread pointer, do not dereference, only for comparison
	void UpdateProfile(FToonProfileIdQuery ToonProfileIdQuery, const FToonProfileStruct Settings);

	// @param Data receives the visualisation data, useful for debugging and testing.
	void FillUpVisualizationData(ToonProfile::FToonProfileAtlasVisualizationData& Data);

	// @return can be nullptr if there is no ToonProfile
	IPooledRenderTarget* GetAtlasTexture(FRDGBuilder& GraphBuilder, EShaderPlatform ShaderPlatform);
	IPooledRenderTarget* GetAtlasTexture();

	//~ Begin FRenderResource Interface.
	/**
		* Release textures when device is lost/destroyed.
		*/
	virtual void ReleaseRHI() override;

	// @param InProfile must not be 0, game thread pointer, do not dereference, only for comparison
	// @return INDEX_NONE if not found
	FToonProfileIdQuery FindAllocationId(const UToonProfile* InProfile) const;

	uint32 GetToonProfileCountUpdateThisFrame() const { return ToonProfileCountUpdateThisFrame; }
private:

	// Indexed by the profile ID allocated by GToonProfileType; [0] is the default profile.
	struct FToonProfileEntry
	{
		FToonProfileStruct Settings;
	#if !UE_BUILD_SHIPPING
		FString DebugAssetName; // A copy of the asset name because Profile cannot be accessed from render thread later.
	#endif
		bool bRequestAtlasUpdateOnGPU = true;

		struct FTextureResolutions
		{
			FIntPoint DiffuseRampOffset = FIntPoint::ZeroValue;
			FIntPoint SpecularRampOffset = FIntPoint::ZeroValue;
			FIntPoint ShadowHatchingPattern = FIntPoint::ZeroValue;
			FIntPoint SpecularIndirectReflectionCubemap = FIntPoint::ZeroValue;
			FIntPoint SpecularIndirectReflection2D = FIntPoint::ZeroValue;

			bool operator==(const FTextureResolutions&) const = default;
		};

		/** The resolutions of the textures the slice is rendered from, which change as the textures stream in. */
		FTextureResolutions GetTextureResolutions() const
		{
			auto GetResolution = [](const UTexture* InTexture)
			{
				const FTextureResource* Resource = InTexture ? InTexture->GetResource() : nullptr;
				return Resource ? FIntPoint(Resource->GetSizeX(), Resource->GetSizeY()) : FIntPoint::ZeroValue;
			};

			return FTextureResolutions{
				.DiffuseRampOffset = GetResolution(Settings.DiffuseRampOffsetTexture),
				.SpecularRampOffset = GetResolution(Settings.SpecularRampOffsetTexture),
				.ShadowHatchingPattern = GetResolution(Settings.ShadowHatchingPatternTexture),
				.SpecularIndirectReflectionCubemap = GetResolution(Settings.SpecularIndirectReflectionCubemapTexture),
				.SpecularIndirectReflection2D = GetResolution(Settings.SpecularIndirectReflection2DTexture),
			};
		}

		/** GetTextureResolutions when the slice was last checked for an update. */
		FTextureResolutions CachedTextureResolutions;
	};
	TArray<FToonProfileEntry> ToonProfileEntries;
	const FTextureReference* Texture = nullptr;
	uint32 ToonProfileCountUpdateThisFrame = 0;
};

// Global resources - lives on the render thread
TGlobalResource<FToonProfileTextureManager> GToonProfileTextureManager;

// ToonProfile atlas storing several texture profiles or 0 if there is no user
static TRefCountPtr<IPooledRenderTarget> GToonProfileTextureAtlas;

struct FToonProfileOps final : UE::Materials::IMaterialProfileOps
{
	virtual float EncodeProfileId(int32 Slot) const override
	{
		return Slot == INDEX_NONE ? 0.0f : float(Slot);
	}
};
static const FToonProfileOps GToonProfileOps;
static UE::Materials::FMaterialProfileType GToonProfileType(&GToonProfileOps, true);

FToonProfileTextureManager::FToonProfileTextureManager()
{
	check(IsInGameThread());

	// add element 0, it is used as default profile
	FToonProfileEntry& Entry = ToonProfileEntries.AddDefaulted_GetRef();
	Entry.Settings = FToonProfileStruct();
#if !UE_BUILD_SHIPPING
	Entry.DebugAssetName = TEXT("DefaultProfile");
#endif
}

FToonProfileTextureManager::~FToonProfileTextureManager()
{
}

int32 FToonProfileTextureManager::AddOrUpdateProfile(const UToonProfile* InProfile, const FGuid& Guid, const FToonProfileStruct InSettings)
{
	check(InProfile);

	FToonProfileIdQuery ToonProfileIdQuery = FindAllocationId(InProfile);
		
	if (ToonProfileIdQuery.bFound)
	{
		UpdateProfile(ToonProfileIdQuery, InSettings);
		return ToonProfileIdQuery.AllocationId;
	}

	return AddProfile(InProfile, Guid, InSettings);
}

int32 FToonProfileTextureManager::AddProfile(const UToonProfile* InProfile, const FGuid& Guid, const FToonProfileStruct InSettings)
{
	check(InProfile);
	check(!FindAllocationId(InProfile).bFound);

	// Hazard: DebugAssetName is read with InProfile->GetName() here on the render thread, dereferencing the game thread pointer. It
	// races with a rename on the game thread, and reads freed memory if the profile was purged before this command ran.
	FToonProfileIdQuery ToonProfileIdQuery;
	ToonProfileIdQuery.bFound = true;
	ToonProfileIdQuery.AllocationId = GToonProfileType.AllocateSlot(InProfile);
	if (ToonProfileIdQuery.AllocationId == ToonProfileEntries.Num())
	{
		ToonProfileEntries.AddDefaulted();
	}
#if !UE_BUILD_SHIPPING
	ToonProfileEntries[ToonProfileIdQuery.AllocationId].DebugAssetName = InProfile->GetName();
#endif

	UpdateProfile(ToonProfileIdQuery, InSettings);

	return ToonProfileIdQuery.AllocationId;
}

void FToonProfileTextureManager::RemoveProfile(const UToonProfile* InProfile)
{
	FToonProfileIdQuery ToonProfileIdQuery = FindAllocationId(InProfile);

	if (ToonProfileIdQuery.bFound)
	{
		// >0 as 0 is used as default profile which should never be removed
		check(ToonProfileIdQuery.AllocationId > 0);

		// make it available for reuse
		GToonProfileType.ReleaseSlot(InProfile);
		ToonProfileEntries[ToonProfileIdQuery.AllocationId].Settings.Invalidate();

		// Re-render the freed slice so it reflects the default (invalidated) settings.
		ToonProfileEntries[ToonProfileIdQuery.AllocationId].bRequestAtlasUpdateOnGPU = true;

	#if !UE_BUILD_SHIPPING
		ToonProfileEntries[ToonProfileIdQuery.AllocationId].DebugAssetName = TEXT("Deleted");
	#endif
	}
}

void FToonProfileTextureManager::UpdateProfile(const UToonProfile* InProfile, const FToonProfileStruct InSettings) 
{ 
	UpdateProfile(FindAllocationId(InProfile), InSettings); 
}

void FToonProfileTextureManager::UpdateProfile(FToonProfileIdQuery ToonProfileIdQuery, const FToonProfileStruct Settings)
{
	check(IsInRenderingThread());

	if (ToonProfileIdQuery.bFound)
	{
		check(ToonProfileIdQuery.AllocationId < uint32(ToonProfileEntries.Num()));
		ToonProfileEntries[ToonProfileIdQuery.AllocationId].Settings = Settings;
		// Only this profile's slice needs to be re-rendered; the atlas itself is kept so the other slices are preserved.
		ToonProfileEntries[ToonProfileIdQuery.AllocationId].bRequestAtlasUpdateOnGPU = true;
	}
}

void FToonProfileTextureManager::FillUpVisualizationData(ToonProfile::FToonProfileAtlasVisualizationData& Data)
{
	Data.ToonProfileEntries.Reserve(ToonProfileEntries.Num());

	const bool bResolutionChanged = GToonProfileTextureAtlas && GToonProfileTextureAtlas->GetDesc().Extent.X != int32(GetToonProfileResolution());

	uint32 SliceIndex = 0;
	for (const FToonProfileEntry& Entry : ToonProfileEntries)
	{
		ToonProfile::FToonProfileAtlasVisualizationData::FToonProfileAtlasEntry& NewEntry = Data.ToonProfileEntries.AddDefaulted_GetRef();

	#if !UE_BUILD_SHIPPING
		NewEntry.AssetName = Entry.DebugAssetName;
	#endif
		NewEntry.SliceIndex = SliceIndex;
		// GetAtlasTexture detects streamed in textures and resolution changes only when the atlas updates.
		NewEntry.bStale = Entry.bRequestAtlasUpdateOnGPU || bResolutionChanged || Entry.GetTextureResolutions() != Entry.CachedTextureResolutions;

		SliceIndex++;
	}
}

IPooledRenderTarget* FToonProfileTextureManager::GetAtlasTexture()
{
	return GToonProfileTextureAtlas;
}

IPooledRenderTarget* FToonProfileTextureManager::GetAtlasTexture(FRDGBuilder& GraphBuilder, EShaderPlatform ShaderPlatform)
{
	if (!Substrate::IsToonProfileEnabled())
	{
		return nullptr;
	}
	ToonProfileCountUpdateThisFrame = 0;

	const uint32 ToonProfileCount = ToonProfileEntries.Num();
	check(ToonProfileCount);

	// Force update if cvars have changed.
	bool bForceUpdate = ForceUpdateToonProfile();

	// A cvar/resolution-format change forces a full rebuild.
	if (bForceUpdate)
	{
		GToonProfileTextureAtlas.SafeRelease();
	}

	// Reallocate the atlas only when it does not have enough slices for all profiles.
	const uint32 CurrentAtlasSliceCount = GToonProfileTextureAtlas ? GToonProfileTextureAtlas->GetDesc().ArraySize : 0u;
	const bool bNeedsAllocation = (GToonProfileTextureAtlas == nullptr) || (CurrentAtlasSliceCount < ToonProfileCount);

	// Parse all profiles: mark a slice for re-render if one of its textures has streamed in (tracked via resolution change), and accumulate whether any slice needs rendering this frame.
	bool bAnyProfileRequestAtlasUpdateOnGPU = bNeedsAllocation;
	for (uint32 LayerIt = 0; LayerIt < ToonProfileCount; ++LayerIt)
	{
		FToonProfileEntry& Entry = ToonProfileEntries[LayerIt];

		const FToonProfileEntry::FTextureResolutions TextureResolutions = Entry.GetTextureResolutions();
		if (TextureResolutions != Entry.CachedTextureResolutions)
		{
			Entry.CachedTextureResolutions = TextureResolutions;
			Entry.bRequestAtlasUpdateOnGPU = true; // only this profile's slice is affected
		}

		bAnyProfileRequestAtlasUpdateOnGPU |= Entry.bRequestAtlasUpdateOnGPU;
	}

	if (bAnyProfileRequestAtlasUpdateOnGPU)
	{
		FRHICommandListImmediate& RHICmdList = GraphBuilder.RHICmdList;

		const uint32 ToonProfileResolution = GetToonProfileResolution();

		RDG_EVENT_SCOPE(GraphBuilder, "ToonProfile");

		// See ToonProfileCommon.ush
		const uint32 ResolutionX = ToonProfileResolution;
		const uint32 ResolutionY = TOON_PROFILE_TEXTURES_Y + TOON_PROFILE_TEXTURE_COUNT * ToonProfileResolution; // row for ramps, parameters and textures.

		// 1. Create atlas texture (only when it needs (re)allocation; otherwise keep the existing one so non-dirty slices are preserved)
		const FIntPoint ToonProfileResolution2D = FIntPoint(ToonProfileResolution, ResolutionY);
		const EPixelFormat Format = PF_FloatRGBA;
		if (bNeedsAllocation)
		{
			// FindFreeElement replaces the old (too-small) target because the desc's ArraySize differs, so no explicit SafeRelease is needed.
			FPooledRenderTargetDesc Desc(FPooledRenderTargetDesc::Create2DArrayDesc(ToonProfileResolution2D, Format, FClearValueBinding::None, TexCreate_None, TexCreate_UAV | TexCreate_ShaderResource, false, ToonProfileCount));
			GRenderTargetPool.FindFreeElement(RHICmdList, Desc, GToonProfileTextureAtlas, TEXT("ToonProfileTexture"));
		}
		const auto GlobalShaderMap = GetGlobalShaderMap(ShaderPlatform);
		FRDGTextureRef ToonProfileTexture = GraphBuilder.RegisterExternalTexture(GToonProfileTextureAtlas, TEXT("ToonProfileTexture"));
		
		// 2. Optionally clear profiles texture
		if (bForceUpdate)
		{
			AddClearUAVPass(GraphBuilder, GraphBuilder.CreateUAV(ToonProfileTexture), 0.f);
		}

		// 3. Fill in profiles
		FRDGTextureUAVRef ToonProfileUAVSkipBarrier = GraphBuilder.CreateUAV(ToonProfileTexture, ERDGUnorderedAccessViewFlags::SkipBarrier);
		for (uint32 LayerIt = 0; LayerIt < ToonProfileCount; ++LayerIt)
		{
			FToonProfileEntry& Entry = ToonProfileEntries[LayerIt];

			// On a partial update, only re-render slices that are pending; leave the others' data untouched.
			const bool bRenderThisProfile = bNeedsAllocation || Entry.bRequestAtlasUpdateOnGPU;
			if (!bRenderThisProfile)
			{
				continue;
			}

			const FToonProfileStruct& Data = Entry.Settings;

			FTextureResource* DiffuseRampOffsetTextureResource = Data.DiffuseRampOffsetTexture ? Data.DiffuseRampOffsetTexture->GetResource() : nullptr;
			FRHITexture* DiffuseRampOffsetTexture2DRHI = nullptr;
			if (DiffuseRampOffsetTextureResource)
			{
				DiffuseRampOffsetTexture2DRHI = DiffuseRampOffsetTextureResource->GetTexture2DRHI();
			}
			bool bHasDiffuseRampOffsetTexture = DiffuseRampOffsetTexture2DRHI != nullptr;
			DiffuseRampOffsetTexture2DRHI = DiffuseRampOffsetTexture2DRHI ? DiffuseRampOffsetTexture2DRHI : GBlackTexture->TextureRHI->GetTexture2D();

			FTextureResource* SpecularRampOffsetTextureResource = Data.SpecularRampOffsetTexture ? Data.SpecularRampOffsetTexture->GetResource() : nullptr;
			FRHITexture* SpecularRampOffsetTexture2DRHI = nullptr;
			if (SpecularRampOffsetTextureResource)
			{
				SpecularRampOffsetTexture2DRHI = SpecularRampOffsetTextureResource->GetTexture2DRHI();
			}
			bool bHasSpecularRampOffsetTexture = SpecularRampOffsetTexture2DRHI != nullptr;
			SpecularRampOffsetTexture2DRHI = SpecularRampOffsetTexture2DRHI ? SpecularRampOffsetTexture2DRHI : GBlackTexture->TextureRHI->GetTexture2D();

			FTextureResource* ShadowHatchingPatternTextureResource = Data.ShadowHatchingPatternTexture ? Data.ShadowHatchingPatternTexture->GetResource() : nullptr;
			FRHITexture* ShadowHatchingPatternTexture2DRHI = nullptr;
			if (ShadowHatchingPatternTextureResource)
			{
				ShadowHatchingPatternTexture2DRHI = ShadowHatchingPatternTextureResource->GetTexture2DRHI();
			}
			bool bHasShadowHatchingPatternTexture = ShadowHatchingPatternTexture2DRHI != nullptr;
			ShadowHatchingPatternTexture2DRHI = ShadowHatchingPatternTexture2DRHI ? ShadowHatchingPatternTexture2DRHI : GBlackTexture->TextureRHI->GetTexture2D();

			FTextureResource* SpecularIndirectReflectionCubemapTextureResource = Data.SpecularIndirectReflectionCubemapTexture ? Data.SpecularIndirectReflectionCubemapTexture->GetResource() : nullptr;
			FRHITexture* SpecularIndirectReflectionCubemapTextureRHI = nullptr;
			if (SpecularIndirectReflectionCubemapTextureResource)
			{
				SpecularIndirectReflectionCubemapTextureRHI = SpecularIndirectReflectionCubemapTextureResource->GetTextureRHI();
			}
			bool bHasSpecularIndirectReflectionCubemapTexture = SpecularIndirectReflectionCubemapTextureRHI != nullptr;
			SpecularIndirectReflectionCubemapTextureRHI = SpecularIndirectReflectionCubemapTextureRHI ? SpecularIndirectReflectionCubemapTextureRHI : GWhiteTextureCube->TextureRHI->GetTextureCube();

			// Cube texture is prioritised over 2D.
			FTextureResource* SpecularIndirectReflection2DTextureResource = !bHasSpecularIndirectReflectionCubemapTexture && Data.SpecularIndirectReflection2DTexture ? Data.SpecularIndirectReflection2DTexture->GetResource() : nullptr;
			FRHITexture* SpecularIndirectReflection2DTextureRHI = nullptr;
			if (SpecularIndirectReflection2DTextureResource)
			{
				SpecularIndirectReflection2DTextureRHI = SpecularIndirectReflection2DTextureResource->GetTexture2DRHI();
			}
			bool bHasSpecularIndirectReflection2DTexture = SpecularIndirectReflection2DTextureRHI != nullptr;
			SpecularIndirectReflection2DTextureRHI = SpecularIndirectReflection2DTextureRHI ? SpecularIndirectReflection2DTextureRHI : GWhiteTexture->TextureRHI->GetTexture2D();
			
			FToonProfileUpdateAtlasTileCS::FParameters* PassParameters = GraphBuilder.AllocParameters<FToonProfileUpdateAtlasTileCS::FParameters>();
			PassParameters->ToonProfileTexture = ToonProfileUAVSkipBarrier;
			PassParameters->ToonProfileTextureResolution = ToonProfileTexture->Desc.Extent;
			PassParameters->ToonProfileIndex = LayerIt;
			PassParameters->DiffuseRampOffsetStrength = bHasDiffuseRampOffsetTexture ? Data.DiffuseRampOffsetStrength : 0.0f;
			PassParameters->DiffuseRampOffsetSize = Data.DiffuseRampOffsetSize;
			PassParameters->SpecularRampOffsetStrength = bHasSpecularRampOffsetTexture ? Data.SpecularRampOffsetStrength : 0.0f;
			PassParameters->SpecularRampOffsetSize = Data.SpecularRampOffsetSize;
			PassParameters->ToonProfileShadowExtinctionCoefficientInInvCentimeter = Data.GetShadowExtinctionCoefficientInInvCentimeter();
			PassParameters->ShadowHatchingPatternSize = Data.ShadowHatchingPatternSize;
			PassParameters->ShadowHatchingPatternStrength = bHasShadowHatchingPatternTexture ? Data.ShadowHatchingPatternStrength : 0.0f;
			PassParameters->ShadowColor = Data.IsShadowColorSupported() ? Data.ShadowColor : FLinearColor::Black;

			PassParameters->DiffuseIndirectScale = Data.DiffuseIndirectScale;
			PassParameters->SpecularIndirectScale = Data.SpecularIndirectScale;
			PassParameters->bDiffuseRampIncludeShadow = Data.bDiffuseRampIncludeShadow ? 1.0f : 0.0f;

			PassParameters->SpecularIndirectReflectionTextureAdditive = Data.SpecularIndirectReflectionTextureAdditive;
			PassParameters->SpecularIndirectReflectionTextureColor = Data.SpecularIndirectReflectionTextureColor;
			PassParameters->SpecularIndirectReflectionMode = TOON_PROFILE_INDREFLECTION_MODE_DISABLED;
			if(bHasSpecularIndirectReflectionCubemapTexture || bHasSpecularIndirectReflection2DTexture)
			{
				if (bHasSpecularIndirectReflectionCubemapTexture)
				{
					if(Data.SpecularIndirectReflectionCubemapTextureMode == EToonProfileSpecularIndirectReflectionCubemapTextureMode::World)
					{
						PassParameters->SpecularIndirectReflectionMode = TOON_PROFILE_INDREFLECTION_MODE_OCTWORLD;
					}
					else
					{
						PassParameters->SpecularIndirectReflectionMode = TOON_PROFILE_INDREFLECTION_MODE_OCTVIEW;
					}
				}
				else
				{
					PassParameters->SpecularIndirectReflectionMode = TOON_PROFILE_INDREFLECTION_MODE_2DVIEW;
				}
			}

			auto CreateBufferFromColorCurve = [&](const FRuntimeCurveLinearColor& ColorCurve)
			{
					const uint32 ComponentsPerElement = 4;
				const uint32 BytesPerComponent = sizeof(FFloat16);
				const uint32 BytesPerElement = ComponentsPerElement * BytesPerComponent;

				TArray<FFloat16> ColorCurveData;
				ColorCurveData.SetNum(ToonProfileResolution * ComponentsPerElement);
				for (uint32 It = 0; It < ToonProfileResolution; ++It)
				{
					FLinearColor CurveColorSample = ColorCurve.GetLinearColorValue(float(It + 0.5f) / ToonProfileResolution);
					ColorCurveData[It * 4 + 0] = CurveColorSample.R;
					ColorCurveData[It * 4 + 1] = CurveColorSample.G;
					ColorCurveData[It * 4 + 2] = CurveColorSample.B;
					ColorCurveData[It * 4 + 3] = CurveColorSample.A;
				}

				FRDGBufferRef ColorCurveBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(BytesPerElement, ToonProfileResolution), TEXT("ColorCurveBuffer"), ERDGBufferFlags::MultiFrame);
				GraphBuilder.QueueBufferUpload(ColorCurveBuffer, ColorCurveData.GetData(), BytesPerComponent * ColorCurveData.Num(), ERDGInitialDataFlags::None);

				return ColorCurveBuffer;
			};
			auto CreateBufferFromFloatCurve = [&](const FRuntimeFloatCurve& FloatCurve)
				{
					const uint32 ComponentsPerElement = 4;
					const uint32 BytesPerComponent = sizeof(FFloat16);
					const uint32 BytesPerElement = ComponentsPerElement * BytesPerComponent;

					TArray<FFloat16> ColorCurveData;
					ColorCurveData.SetNum(ToonProfileResolution * ComponentsPerElement);
					for (uint32 It = 0; It < ToonProfileResolution; ++It)
					{
						float CurveSample = FloatCurve.GetRichCurveConst()->Eval(float(It + 0.5f) / ToonProfileResolution);
						ColorCurveData[It * 4 + 0] = CurveSample;
						ColorCurveData[It * 4 + 1] = CurveSample;
						ColorCurveData[It * 4 + 2] = CurveSample;
						ColorCurveData[It * 4 + 3] = CurveSample;
					}

					FRDGBufferRef ColorCurveBuffer = GraphBuilder.CreateBuffer(FRDGBufferDesc::CreateBufferDesc(BytesPerElement, ToonProfileResolution), TEXT("ColorCurveBuffer"), ERDGBufferFlags::MultiFrame);
					GraphBuilder.QueueBufferUpload(ColorCurveBuffer, ColorCurveData.GetData(), BytesPerComponent * ColorCurveData.Num(), ERDGInitialDataFlags::None);

					return ColorCurveBuffer;
				};

			FRDGBufferRef DiffuseRampBuffer = CreateBufferFromColorCurve(Data.DiffuseRamp);
			PassParameters->DiffuseRampBufferSRV = GraphBuilder.CreateSRV(DiffuseRampBuffer, Format);

			FRDGBufferRef SpecularRampBuffer = CreateBufferFromColorCurve(Data.SpecularRamp);
			PassParameters->SpecularRampBufferSRV = GraphBuilder.CreateSRV(SpecularRampBuffer, Format);

			FRDGBufferRef ShadowRampBuffer = CreateBufferFromFloatCurve(Data.ShadowHatchingPatternDistributionRamp);
			PassParameters->ShadowRampBufferSRV = GraphBuilder.CreateSRV(ShadowRampBuffer, Format);

			FRDGBufferRef EnvDiffuseRampBuffer = CreateBufferFromColorCurve(Data.EnvDiffuseRamp);
			PassParameters->EnvDiffuseRampBufferSRV = GraphBuilder.CreateSRV(EnvDiffuseRampBuffer, Format);

			FRDGBufferRef EnvSpecularRampBuffer = CreateBufferFromColorCurve(Data.EnvSpecularRamp);
			PassParameters->EnvSpecularRampBufferSRV = GraphBuilder.CreateSRV(EnvSpecularRampBuffer, Format);

			// Helper to select SkipTracking or not based on if it's a immutable global render resource. We don't want to let RegisterExternalTexture transition the resource.
			const auto SelectTextureFlag = [](bool bUserTexture)
			{
				return bUserTexture ? ERDGTextureFlags::None : ERDGTextureFlags::SkipTracking;
			};

			PassParameters->DiffuseRampOffsetTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(DiffuseRampOffsetTexture2DRHI, TEXT("DiffuseRampOffsetTexture")), SelectTextureFlag(bHasDiffuseRampOffsetTexture));
			PassParameters->DiffuseRampOffsetTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap>::GetRHI();

			PassParameters->SpecularRampOffsetTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(SpecularRampOffsetTexture2DRHI, TEXT("SpecularRampOffsetTexture")), SelectTextureFlag(bHasSpecularRampOffsetTexture));
			PassParameters->SpecularRampOffsetTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap>::GetRHI();

			PassParameters->ShadowHatchingPatternTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(ShadowHatchingPatternTexture2DRHI, TEXT("ShadowHatchingPattern")), SelectTextureFlag(bHasShadowHatchingPatternTexture));
			PassParameters->ShadowHatchingPatternTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap>::GetRHI();

			PassParameters->SpecularIndirectReflectionCubemapTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(SpecularIndirectReflectionCubemapTextureRHI, TEXT("SpecularIndirectReflectionCubemap")), SelectTextureFlag(bHasSpecularIndirectReflectionCubemapTexture));
			PassParameters->SpecularIndirectReflectionCubemapTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Wrap, AM_Wrap>::GetRHI();

			PassParameters->SpecularIndirectReflection2DTexture = GraphBuilder.RegisterExternalTexture(CreateRenderTarget(SpecularIndirectReflection2DTextureRHI, TEXT("SpecularIndirectReflection2DTexture")), SelectTextureFlag(bHasSpecularIndirectReflection2DTexture));
			PassParameters->SpecularIndirectReflection2DTextureSampler = TStaticSamplerState<SF_Trilinear, AM_Clamp, AM_Clamp>::GetRHI();

			FToonProfileUpdateAtlasTileCS::FPermutationDomain PermutationVector;
			TShaderMapRef<FToonProfileUpdateAtlasTileCS> Shader(GlobalShaderMap, PermutationVector);
			FComputeShaderUtils::AddPass(GraphBuilder, 
				RDG_EVENT_NAME("ToonProfile::UpdateAtlasTileCS"), 
				Shader, 
				PassParameters, 
				FIntVector(
					FMath::DivideAndRoundUp(PassParameters->ToonProfileTextureResolution.X, FToonProfileUpdateAtlasTileCS::GetThreadGroupSize()), 
					FMath::DivideAndRoundUp(PassParameters->ToonProfileTextureResolution.Y, FToonProfileUpdateAtlasTileCS::GetThreadGroupSize()), 
					1)
			);

			// This profile update request has been processed.
			Entry.bRequestAtlasUpdateOnGPU = false;

			// Account for this frame update count for debug.
			ToonProfileCountUpdateThisFrame++;
		}

		// Transit texture to SRV for letting the non-RDG resource to be bound later by the various passes
		FRDGExternalAccessQueue ExternalAccessQueue;
		ExternalAccessQueue.Add(ToonProfileTexture);
		ExternalAccessQueue.Submit(GraphBuilder);
	}
	return GToonProfileTextureAtlas;
}

void FToonProfileTextureManager::ReleaseRHI()
{
	GToonProfileTextureAtlas.SafeRelease();
}

FToonProfileIdQuery FToonProfileTextureManager::FindAllocationId(const UToonProfile* InProfile) const
{
	FToonProfileIdQuery ToonProfileIdQuery;
	const int32 Slot = GToonProfileType.FindSlot(InProfile);
	if (Slot != INDEX_NONE)
	{
		ToonProfileIdQuery.bFound = true;
		ToonProfileIdQuery.AllocationId = Slot;
	}
	return ToonProfileIdQuery;
}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Public API

namespace ToonProfile
{
	void OnProfileChanged(const UToonProfile& Profile)
	{
		const FToonProfileStruct Settings = Profile.Settings;
		const UToonProfile* ProfilePtr = &Profile;
		GetRendererModule().InvalidatePathTracedOutput();
		ENQUEUE_RENDER_COMMAND(UpdateToonProfile)(
		[Settings, ProfilePtr](FRHICommandListImmediate& RHICmdList)
		{
			// Any change to the settings requires an update of the texture.
			GToonProfileTextureManager.UpdateProfile(ProfilePtr, Settings);
		});
	}

	void OnProfileDestroyed(const UToonProfile& Profile)
	{
		const UToonProfile* ProfilePtr = &Profile;
		ENQUEUE_RENDER_COMMAND(RemoveToonProfile)(
		[ProfilePtr](FRHICommandList& RHICmdList)
		{
			GToonProfileTextureManager.RemoveProfile(ProfilePtr);
		});
	}

	float GetToonProfileId(const UToonProfile* In)
	{
		return GToonProfileType.GetProfileId(In);
	}
	
	int32 AddOrUpdateProfile(const UToonProfile* InProfile, const FGuid& InGuid, const FToonProfileStruct InSettings)
	{
		return GToonProfileTextureManager.AddOrUpdateProfile(InProfile, InGuid, InSettings);
	}

	FRHITexture* GetToonProfileTextureAtlas()
	{
		return GToonProfileTextureAtlas ? GToonProfileTextureAtlas->GetRHI() : nullptr;
	}

	FRHITexture* GetToonProfileTextureAtlasWithFallback()
	{
		return GToonProfileTextureAtlas ? GToonProfileTextureAtlas->GetRHI() : static_cast<FRHITexture*>(GWhiteTexture->TextureRHI);
	}

	void UpdateToonProfileTextureAtlas(FRDGBuilder& GraphBuilder, EShaderPlatform ShaderPlatform)
	{
		GToonProfileTextureManager.GetAtlasTexture(GraphBuilder, ShaderPlatform);
	}

	FToonProfileAtlasVisualizationData GetToonProfileAtlasVisualizationData()
	{
		FToonProfileAtlasVisualizationData Data;

		Data.ToonProfileAtlasTexture = GToonProfileTextureAtlas;
		Data.ToonProfileCountUpdateThisFrame = GToonProfileTextureManager.GetToonProfileCountUpdateThisFrame();

		GToonProfileTextureManager.FillUpVisualizationData(Data);

		return Data;
	}

	const UE::Materials::FMaterialProfileType* GetMaterialProfileType()
	{
		return &GToonProfileType;
	}

} // namespace ToonProfile

namespace UE::Engine::Private
{

/** Gives UToonProfile in RenderAssets the atlas, so that profile edits (editor only) and destruction update their slices. */
static class FEngineToonProfileHost final : public UE::RenderAssets::IToonProfileHost
{
public:
	FEngineToonProfileHost()
	{
		UE::RenderAssets::SetToonProfileHost(this);
	}

	// RenderAssets can outlive Engine, so it falls back to its default host when Engine unloads
	~FEngineToonProfileHost()
	{
		UE::RenderAssets::SetToonProfileHost(nullptr);
	}

#if WITH_EDITOR
	virtual void OnProfileChanged(const UToonProfile& Profile) override
	{
		ToonProfile::OnProfileChanged(Profile);
	}
#endif

	virtual void OnProfileDestroyed(const UToonProfile& Profile) override
	{
		ToonProfile::OnProfileDestroyed(Profile);
	}
} GEngineToonProfileHost;

} // namespace UE::Engine::Private
