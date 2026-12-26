// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

class FCurveOwnerInterface;
struct FRealCurve;

/**
 * Built-in color ramp presets, shared by every color ramp in the editor.
 *
 * Code that sets up a ramp's default names one of these instead of adding its own keys, and the ramp editor
 * widget offers all of them in its presets menu, so any ramp can be set back to any editor's default.
 * A preset only sets the color (R, G and B); opacity is left to the caller.
 *
 * Changing an existing preset's stops changes the default of every ramp that uses it, including what assets
 * saved with that default load as. Add a new preset instead.
 */
namespace UE::ColorRampPresets
{
	/** Ids of the built-in presets, for code and for the ColorRampDefaultPreset property metadata */
	namespace Names
	{
		/** Black at 0, blue just after 0, yellow just before 1, white at 1. The default for painted weight maps. */
		inline constexpr const TCHAR* WeightMap = TEXT("WeightMap");
		/** Purple, dark blue, light blue, green, yellow, orange, red. The weight paint tools' default before WeightMap. */
		inline constexpr const TCHAR* HeatMap = TEXT("HeatMap");
		inline constexpr const TCHAR* BlackToWhite = TEXT("BlackToWhite");
		inline constexpr const TCHAR* WhiteToBlack = TEXT("WhiteToBlack");
		inline constexpr const TCHAR* White = TEXT("White");
		inline constexpr const TCHAR* BlueToRed = TEXT("BlueToRed");
		inline constexpr const TCHAR* GreenToRed = TEXT("GreenToRed");
		inline constexpr const TCHAR* RedToBlue = TEXT("RedToBlue");
		inline constexpr const TCHAR* WhiteToRed = TEXT("WhiteToRed");
		inline constexpr const TCHAR* PurpleToYellow = TEXT("PurpleToYellow");
		inline constexpr const TCHAR* BlueYellowRed = TEXT("BlueYellowRed");
		inline constexpr const TCHAR* RedYellowGreenPurpleBlue = TEXT("RedYellowGreenPurpleBlue");
		inline constexpr const TCHAR* Blackbody = TEXT("Blackbody");
		inline constexpr const TCHAR* InfraRed = TEXT("InfraRed");
		inline constexpr const TCHAR* HueSpectrum = TEXT("HueSpectrum");
	}

	struct FColorRampPresetStop
	{
		float Time = 0.0f;
		/** Only R, G and B are used */
		FLinearColor Color = FLinearColor::White;
	};

	struct FColorRampPreset
	{
		FName Id;
		FText DisplayName;
		/** In time order. Keys are added with linear interpolation. */
		TArray<FColorRampPresetStop> Stops;
	};

	/** Every built-in preset, in the order the presets menu shows them */
	CURVES_API const TArray<FColorRampPreset>& GetBuiltInPresets();

	/** The built-in preset with this id, or null if there isn't one */
	CURVES_API const FColorRampPreset* FindBuiltInPreset(FName Id);

	/** Replaces the keys of the red, green and blue curves with the preset's stops. Opacity is not touched. Id must name a built-in preset. */
	CURVES_API void ApplyBuiltInPreset(FName Id, FRealCurve& RedCurve, FRealCurve& GreenCurve, FRealCurve& BlueCurve);

	/** Same as above, for a ramp whose first three curves are R, G and B, such as FLinearColorRamp. Doesn't broadcast the ramp's change delegate. */
	CURVES_API void ApplyBuiltInPreset(FName Id, FCurveOwnerInterface& Ramp);
}
