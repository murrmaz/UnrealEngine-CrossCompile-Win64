// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Curves/CurveLinearColorAtlas.h"

#include "CurveAtlasEditorData.generated.h"

#define UE_API RENDERCOOKER_API

class UCurveBase;

#if WITH_EDITORONLY_DATA

/** The texture color adjustments of an atlas, kept while bDisableAllAdjustments resets them. */
USTRUCT()
struct FCurveAtlasColorAdjustments
{
	GENERATED_BODY()

	FCurveAtlasColorAdjustments()
		: bChromaKeyTexture(false)
		, AdjustBrightness(1.0f)
		, AdjustBrightnessCurve(1.0f)
		, AdjustVibrance(0.0f)
		, AdjustSaturation(1.0f)
		, AdjustRGBCurve(1.0f)
		, AdjustHue(0.0f)
		, AdjustMinAlpha(0.0f)
		, AdjustMaxAlpha(1.0f)
	{}

	UPROPERTY()
	uint32 bChromaKeyTexture : 1;

	UPROPERTY()
	float AdjustBrightness;

	UPROPERTY()
	float AdjustBrightnessCurve;

	UPROPERTY()
	float AdjustVibrance;

	UPROPERTY()
	float AdjustSaturation;

	UPROPERTY()
	float AdjustRGBCurve;

	UPROPERTY()
	float AdjustHue;

	UPROPERTY()
	float AdjustMinAlpha;

	UPROPERTY()
	float AdjustMaxAlpha;
};

/**
 * Bakes the gradient curves of an atlas into its texture source, one row per curve, and bakes again when a curve or
 * the atlas is edited.
 */
UPARTIAL(UCurveLinearColorAtlas)
struct FCurveAtlasEditorData
{
	GENERATED_BODY()

	FCurveAtlasEditorData();

	/** Width of the baked texture; each curve is one row. */
	UPROPERTY(EditAnywhere, Category = "Curves", DisplayName = "Texture Width")
	uint32 TextureSize;

	/** Disable all color adjustments to preserve negative values in curves. Color adjustments clamp to 0 when enabled. */
	UPROPERTY(EditAnywhere, Category = "Curves")
	uint32 bDisableAllAdjustments : 1;

	UPROPERTY(Transient)
	uint32 bHasCachedColorAdjustments : 1;

	UPROPERTY(Transient)
	FCurveAtlasColorAdjustments CachedColorAdjustments;

#if WITH_EDITOR
	/** Renders every gradient curve into its row of the texture source. */
	UE_API void UpdateTextures();

	/** Bakes the texture source from the curves and follows their edits, unless the atlas is cooked. The texture build host calls it when the atlas loads, before the texture reads its source and caches its platform data. */
	UE_API void BindCurvesAndUpdateTextures();

	/**
	 * Called by the texture build host after the texture's own build data. While bDisableAllAdjustments is set, the color
	 * adjustments are locked and reset; edits to TextureSize, GradientCurves or bDisableAllAdjustments bake the source again.
	 */
	bool CanEditProperty(const FProperty& InProperty) const;
	void OnPropertyChanged(FPropertyChangedEvent& PropertyChangedEvent);

private:
	void BindCurve(UCurveLinearColor& Curve);
	void OnCurveUpdated(UCurveBase* Curve, EPropertyChangeType::Type ChangeType);
	void CacheAndResetColorAdjustments();
	void RestoreCachedColorAdjustments();
#endif
};

#endif // WITH_EDITORONLY_DATA

#undef UE_API
