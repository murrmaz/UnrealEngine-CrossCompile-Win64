// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Curves/CurveAtlasEditorData.h"

#if WITH_EDITORONLY_DATA
#include "Curves/CurveLinearColor.h"
#include "RenderCooker/TextureBuildData.h"
#include "UObject/Package.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(CurveAtlasEditorData)

#if WITH_EDITORONLY_DATA

FCurveAtlasEditorData::FCurveAtlasEditorData()
	// 32 or 64 would be a better default, but changing it would change every saved atlas that relies on the default;
	// the atlas factory picks the width of new atlases instead
	: TextureSize(256)
	, bDisableAllAdjustments(false)
	, bHasCachedColorAdjustments(false)
{
	GetOwner().GetPartial<FTextureBuildData>().MipGenSettings = TMGS_NoMipmaps;
}

#if WITH_EDITOR
bool FCurveAtlasEditorData::CanEditProperty(const FProperty& InProperty) const
{
	if (bDisableAllAdjustments &&
		(InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustBrightness) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustBrightnessCurve) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustSaturation) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustVibrance) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustRGBCurve) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustHue) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustMinAlpha) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustMaxAlpha) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, bChromaKeyTexture) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, ChromaKeyThreshold) ||
		 InProperty.GetFName() == GET_MEMBER_NAME_CHECKED(FTextureBuildData, ChromaKeyColor)))
	{
		return false;
	}

	return true;
}

void FCurveAtlasEditorData::OnPropertyChanged(FPropertyChangedEvent& PropertyChangedEvent)
{
	UCurveLinearColorAtlas& Atlas = GetOwner();
	FTextureBuildData& BuildData = Atlas.GetPartial<FTextureBuildData>();

	// Determine whether any property that requires recompression of the texture, or notification to Materials has changed.
	bool bRequiresNotifyMaterials = false;

	if (PropertyChangedEvent.Property != nullptr)
	{
		const FName PropertyName(PropertyChangedEvent.Property->GetFName());
		// if Resizing
		if (PropertyName == GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, TextureSize))
		{
			TextureSize = FMath::Max<uint32>(TextureSize, 2);

			UpdateTextures();
			bRequiresNotifyMaterials = true;
		}
		// The editor-only data forwards edits of its curves here
		else if (PropertyName == GET_MEMBER_NAME_CHECKED(UCurveLinearColorAtlasEditorOnlyData, GradientCurves))
		{
			// note: any old curves that were removed do not get their OnUpdateCurve delegate removed! (it still will notify me)
			//	but when we get a notification from them, we will then remove their OnUpdateCurve delegate

			for (UCurveLinearColor* Curve : Atlas.GetGradientCurves())
			{
				if (Curve != nullptr)
				{
					// Adding keeps adding more copies of the same delegate to the callback list
					//	first remove all notifications to me, then add :
					Curve->OnUpdateCurve.RemoveAll(&Atlas);
					BindCurve(*Curve);
				}
			}
			UpdateTextures();
			bRequiresNotifyMaterials = true;
		}
		else if (PropertyName == GET_MEMBER_NAME_CHECKED(FCurveAtlasEditorData, bDisableAllAdjustments))
		{
			if (bDisableAllAdjustments)
			{
				CacheAndResetColorAdjustments();
			}
			else
			{
				RestoreCachedColorAdjustments();
			}

			UpdateTextures();
			bRequiresNotifyMaterials = true;
		}
		else if (bDisableAllAdjustments)
		{
			if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustBrightness))
			{
				BuildData.AdjustBrightness = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustBrightnessCurve))
			{
				BuildData.AdjustBrightnessCurve = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustSaturation))
			{
				BuildData.AdjustSaturation = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustVibrance))
			{
				BuildData.AdjustVibrance = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustRGBCurve))
			{
				BuildData.AdjustRGBCurve = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustHue))
			{
				BuildData.AdjustHue = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustMinAlpha))
			{
				BuildData.AdjustMinAlpha = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, AdjustMaxAlpha))
			{
				BuildData.AdjustMaxAlpha = 0.0f;
			}
			else if (PropertyName == GET_MEMBER_NAME_CHECKED(FTextureBuildData, bChromaKeyTexture))
			{
				BuildData.bChromaKeyTexture = false;
			}
		}
	}

	// Notify any loaded material instances if changed our compression format
	if (bRequiresNotifyMaterials)
	{
		Atlas.NotifyMaterials();
	}
}

void FCurveAtlasEditorData::CacheAndResetColorAdjustments()
{
	UCurveLinearColorAtlas& Atlas = GetOwner();
	FTextureBuildData& BuildData = Atlas.GetPartial<FTextureBuildData>();

	Atlas.Modify();

	bHasCachedColorAdjustments = true;

	CachedColorAdjustments.bChromaKeyTexture = BuildData.bChromaKeyTexture;
	CachedColorAdjustments.AdjustBrightness = BuildData.AdjustBrightness;
	CachedColorAdjustments.AdjustBrightnessCurve = BuildData.AdjustBrightnessCurve;
	CachedColorAdjustments.AdjustVibrance = BuildData.AdjustVibrance;
	CachedColorAdjustments.AdjustSaturation = BuildData.AdjustSaturation;
	CachedColorAdjustments.AdjustRGBCurve = BuildData.AdjustRGBCurve;
	CachedColorAdjustments.AdjustHue = BuildData.AdjustHue;
	CachedColorAdjustments.AdjustMinAlpha = BuildData.AdjustMinAlpha;
	CachedColorAdjustments.AdjustMaxAlpha = BuildData.AdjustMaxAlpha;

	BuildData.AdjustBrightness = 1.0f;
	BuildData.AdjustBrightnessCurve = 1.0f;
	BuildData.AdjustVibrance = 0.0f;
	BuildData.AdjustSaturation = 1.0f;
	BuildData.AdjustRGBCurve = 1.0f;
	BuildData.AdjustHue = 0.0f;
	BuildData.AdjustMinAlpha = 0.0f;
	BuildData.AdjustMaxAlpha = 1.0f;
	BuildData.bChromaKeyTexture = false;
}

void FCurveAtlasEditorData::RestoreCachedColorAdjustments()
{
	if (bHasCachedColorAdjustments)
	{
		UCurveLinearColorAtlas& Atlas = GetOwner();
		FTextureBuildData& BuildData = Atlas.GetPartial<FTextureBuildData>();

		Atlas.Modify();

		BuildData.AdjustBrightness = CachedColorAdjustments.AdjustBrightness;
		BuildData.AdjustBrightnessCurve = CachedColorAdjustments.AdjustBrightnessCurve;
		BuildData.AdjustVibrance = CachedColorAdjustments.AdjustVibrance;
		BuildData.AdjustSaturation = CachedColorAdjustments.AdjustSaturation;
		BuildData.AdjustRGBCurve = CachedColorAdjustments.AdjustRGBCurve;
		BuildData.AdjustHue = CachedColorAdjustments.AdjustHue;
		BuildData.AdjustMinAlpha = CachedColorAdjustments.AdjustMinAlpha;
		BuildData.AdjustMaxAlpha = CachedColorAdjustments.AdjustMaxAlpha;
		BuildData.bChromaKeyTexture = CachedColorAdjustments.bChromaKeyTexture;
	}
}

void FCurveAtlasEditorData::BindCurvesAndUpdateTextures()
{
	// A cooked atlas keeps its cooked rows: it has curves only if its optional segment loaded, and baking without them would replace the rows with one white row
	if (GetOwner().GetPackage()->HasAnyPackageFlags(PKG_Cooked))
	{
		return;
	}

	for (UCurveLinearColor* Curve : GetOwner().GetGradientCurves())
	{
		if (Curve != nullptr)
		{
			BindCurve(*Curve);
		}
	}

	// re-draw into the Texture Source on load
	//	when the code is stable this should be an unnecessary nop
	//	but it lets us refresh the data when the code changes
	UpdateTextures();
}

void FCurveAtlasEditorData::BindCurve(UCurveLinearColor& Curve)
{
	UCurveLinearColorAtlas* Atlas = &GetOwner();
	Curve.OnUpdateCurve.AddWeakLambda(Atlas, [Atlas](UCurveBase* UpdatedCurve, EPropertyChangeType::Type ChangeType)
		{
			Atlas->GetPartial<FCurveAtlasEditorData>().OnCurveUpdated(UpdatedCurve, ChangeType);
		});
}

static void RenderGradient(TArrayView<FFloat16Color>& InSrcData, UObject* Gradient, int32 Start, int32 Width, bool bUseUnadjustedColor)
{
	UCurveLinearColor* GradientCurve = Cast<UCurveLinearColor>(Gradient);
	if ( GradientCurve )
	{
		// Samples the curve over [0,1], first and last texel included
		check(Width > 1);
		const float TexelToTime = 1.f / (Width - 1);
		for (int32 x = 0; x < Width; x++)
		{
			const float Time = x * TexelToTime;
			InSrcData[Start + x] = bUseUnadjustedColor ? GradientCurve->GetUnadjustedLinearColorValue(Time) : GradientCurve->GetLinearColorValue(Time);
		}
	}
	else
	{
		FFloat16Color White16 = FLinearColor::White;

		for (int32 x = 0; x < Width; x++)
		{
			InSrcData[Start + x] = White16;
		}
	}
}

void FCurveAtlasEditorData::OnCurveUpdated(UCurveBase* Curve, EPropertyChangeType::Type ChangeType)
{
	// @@ todo : this ("Interactive" branch) is broken (for dragging the handles at the top, it works for dragging points in the curve graph)
	//	in theory we should see "Interactive" ChangeType during curve drags
	//	but in fact UCurveBase::OnCurveChanged just always passes "ValueSet" even during mouse drags
	//	so we never see Interactive, and are always re-rendering the Atlas
	if (ChangeType == EPropertyChangeType::Interactive)
	{
		return;
	}

	UCurveLinearColorAtlas& Atlas = GetOwner();
	UCurveLinearColor* Gradient = CastChecked<UCurveLinearColor>(Curve);

	int32 SlotIndex = Atlas.GetGradientCurves().Find(Gradient);

	if ( SlotIndex == INDEX_NONE )
	{
		// this Curve is no longer in my list
		//	eg. it was removed from my array
		//	do not notify me any more:
		Gradient->OnUpdateCurve.RemoveAll(&Atlas);
		return;
	}

	// @todo : for efficiency, could update just the one gradient instead of all?

	UpdateTextures();
}

void FCurveAtlasEditorData::UpdateTextures()
{
	LLM_SCOPE(ELLMTag::Textures);

	UCurveLinearColorAtlas& Atlas = GetOwner();
	FTextureSource& Source = Atlas.GetPartial<FTextureBuildData>().Source;

	TextureSize = FMath::Max<uint32>(TextureSize, 2);
	check( TextureSize > 1 );

	// TextureHeight set automatically from NumCurves
	uint32 NumCurves = Atlas.GetGradientCurves().Num();
	uint32 TextureHeight = FMath::Max<uint32>(NumCurves,1);

	Atlas.PreEditChange(nullptr);

	if (Source.GetSizeX() != TextureSize ||
		Source.GetSizeY() != TextureHeight ||
		Source.GetFormat() != TSF_RGBA16F )
	{
		Source.Init(TextureSize, TextureHeight, 1, 1, TSF_RGBA16F);
	}

	const int32 TextureNumPixels = TextureSize * TextureHeight;
	FFloat16Color * SrcData = (FFloat16Color *) Source.LockMip(0);

	TArrayView<FFloat16Color> SrcDataArrayView(SrcData,TextureNumPixels);
	check( Source.CalcMipSize(0) == SrcDataArrayView.NumBytes() );

	for (uint32 i = 0; i < NumCurves; ++i)
	{
		RenderGradient(SrcDataArrayView, Atlas.GetGradientCurves()[i], i*TextureSize, TextureSize, bDisableAllAdjustments);
	}

	FFloat16Color White16 = FLinearColor::White;

	for (uint32 y = NumCurves; y < TextureHeight; y++)
	{
		// this is only used when NumCurves == 1 , then TextureHeight == 1
		for (uint32 x = 0; x < TextureSize; x++)
		{
			SrcData[y*TextureSize + x] = White16;
		}
	}

	Source.UnlockMip(0);
	Atlas.PostEditChange();
}
#endif // WITH_EDITOR

#endif // WITH_EDITORONLY_DATA
