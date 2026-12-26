// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Curves/ColorRampPresets.h"

#include "Curves/CurveOwnerInterface.h"
#include "Curves/RealCurve.h"
#include "Curves/RichCurve.h"

#define LOCTEXT_NAMESPACE "ColorRampPresets"

namespace UE::ColorRampPresets
{
	namespace Private
	{
		/** Stops spread evenly from 0 to 1. The time math matches the code these presets replaced, so its defaults load unchanged. */
		static TArray<FColorRampPresetStop> MakeEvenStops(std::initializer_list<FLinearColor> Colors)
		{
			TArray<FColorRampPresetStop> Stops;
			const int32 NumColors = (int32)Colors.size();
			int32 Index = 0;
			for (const FLinearColor& Color : Colors)
			{
				const float Time = NumColors > 1 ? (float)Index * 1.0f / ((float)NumColors - 1.0f) : 0.0f;
				Stops.Add({ Time, Color });
				++Index;
			}
			return Stops;
		}

		/** Hue from 0 to 360 degrees at full saturation and half lightness, the same math as the Dataflow sampler display's ramp */
		static FLinearColor MakeHueColor(const double Hue)
		{
			constexpr double Chroma = 1.0;
			const double HMod = Hue / 60.0;
			const double X = Chroma * (1.0 - FMath::Abs(FMath::Fmod(HMod, 2.0) - 1.0));
			constexpr double M = 0.5 - 0.5 * Chroma;

			FVector RGB;
			if (HMod >= 0.0 && HMod < 1.0) { RGB = FVector(Chroma, X, 0.0); }
			else if (HMod >= 1.0 && HMod < 2.0) { RGB = FVector(X, Chroma, 0.0); }
			else if (HMod >= 2.0 && HMod < 3.0) { RGB = FVector(0.0, Chroma, X); }
			else if (HMod >= 3.0 && HMod < 4.0) { RGB = FVector(0.0, X, Chroma); }
			else if (HMod >= 4.0 && HMod < 5.0) { RGB = FVector(X, 0.0, Chroma); }
			else { RGB = FVector(Chroma, 0.0, X); }
			RGB += FVector(M);

			return FLinearColor(float(RGB.X), float(RGB.Y), float(RGB.Z), 1.0f);
		}

		static TArray<FColorRampPresetStop> MakeHueSpectrumStops(const int32 NumColors)
		{
			TArray<FColorRampPresetStop> Stops;
			const float DeltaHue = 360.0f / float(NumColors - 1);
			const float DeltaTime = 1.0f / float(NumColors - 1);
			for (int32 Index = 0; Index < NumColors; ++Index)
			{
				Stops.Add({ float(Index) * DeltaTime, MakeHueColor(float(Index) * DeltaHue) });
			}
			return Stops;
		}

		static TArray<FColorRampPreset> MakeBuiltInPresets()
		{
			// Colors made from FColor go through the same sRGB conversion as the code these presets replaced
			const FLinearColor Violet = FLinearColor(FColor(128, 0, 128));
			const FLinearColor Indigo = FLinearColor(FColor(64, 0, 128));
			const FLinearColor Orange = FLinearColor(FColor(255, 128, 0));

			TArray<FColorRampPreset> Presets;

			Presets.Add({ Names::WeightMap, LOCTEXT("WeightMap", "Weight Map"), {
				{ 0.0f, FLinearColor::Black },
				{ 0.00001f, FLinearColor::Blue },
				{ 0.99999f, FLinearColor::Yellow },
				{ 1.0f, FLinearColor::White } } });

			Presets.Add({ Names::HeatMap, LOCTEXT("HeatMap", "Heat Map"), MakeEvenStops({
				FLinearColor(0.8f, 0.4f, 0.8f),		// Purple
				FLinearColor(0.0f, 0.0f, 0.5f),		// Dark blue
				FLinearColor(0.2f, 0.2f, 1.0f),		// Light blue
				FLinearColor(0.0f, 1.0f, 0.0f),		// Green
				FLinearColor(1.0f, 1.0f, 0.0f),		// Yellow
				FLinearColor(1.0f, 0.65f, 0.0f),	// Orange
				FLinearColor(1.0f, 0.0f, 0.0f) }) });	// Red

			Presets.Add({ Names::BlackToWhite, LOCTEXT("BlackToWhite", "Black to White"), MakeEvenStops({ FLinearColor::Black, FLinearColor::White }) });
			Presets.Add({ Names::WhiteToBlack, LOCTEXT("WhiteToBlack", "White to Black"), MakeEvenStops({ FLinearColor::White, FLinearColor::Black }) });
			Presets.Add({ Names::White, LOCTEXT("White", "White"), MakeEvenStops({ FLinearColor::White, FLinearColor::White }) });
			Presets.Add({ Names::BlueToRed, LOCTEXT("BlueToRed", "Blue to Red"), MakeEvenStops({ FLinearColor::Blue, FLinearColor::Red }) });
			Presets.Add({ Names::RedToBlue, LOCTEXT("RedToBlue", "Red to Blue"), MakeEvenStops({ FLinearColor::Red, FLinearColor::Blue }) });
			Presets.Add({ Names::GreenToRed, LOCTEXT("GreenToRed", "Green to Red"), MakeEvenStops({ FLinearColor::Green, FLinearColor::Red }) });
			Presets.Add({ Names::WhiteToRed, LOCTEXT("WhiteToRed", "White to Red"), MakeEvenStops({ FLinearColor::White, FLinearColor::Red }) });
			Presets.Add({ Names::PurpleToYellow, LOCTEXT("PurpleToYellow", "Purple to Yellow"), MakeEvenStops({ FLinearColor(FColor::Purple), FLinearColor::Yellow }) });

			Presets.Add({ Names::BlueYellowRed, LOCTEXT("BlueYellowRed", "Blue, Yellow, Red"), {
				{ 0.0f, FLinearColor::Blue },
				{ 0.5f, FLinearColor::Yellow },
				{ 1.0f, FLinearColor::Red } } });

			Presets.Add({ Names::RedYellowGreenPurpleBlue, LOCTEXT("RedYellowGreenPurpleBlue", "Red, Yellow, Green, Purple, Blue"), {
				{ 0.0f, FLinearColor::Red },
				{ 0.25f, FLinearColor::Yellow },
				{ 0.5f, FLinearColor::Green },
				{ 0.75f, FLinearColor(FColor::Purple) },
				{ 1.0f, FLinearColor::Blue } } });

			Presets.Add({ Names::Blackbody, LOCTEXT("Blackbody", "Blackbody"), MakeEvenStops({ FLinearColor::White, FLinearColor::Yellow, FLinearColor::Red, FLinearColor::Black }) });
			Presets.Add({ Names::InfraRed, LOCTEXT("InfraRed", "Infra-Red"), MakeEvenStops({ Violet, Indigo, FLinearColor::Blue, FLinearColor::Green, FLinearColor::Yellow, Orange, FLinearColor::Red }) });
			Presets.Add({ Names::HueSpectrum, LOCTEXT("HueSpectrum", "Hue Spectrum"), MakeHueSpectrumStops(11) });

			return Presets;
		}
	}

	const TArray<FColorRampPreset>& GetBuiltInPresets()
	{
		static const TArray<FColorRampPreset> Presets = Private::MakeBuiltInPresets();
		return Presets;
	}

	const FColorRampPreset* FindBuiltInPreset(FName Id)
	{
		return GetBuiltInPresets().FindByPredicate([Id](const FColorRampPreset& Preset) { return Preset.Id == Id; });
	}

	void ApplyBuiltInPreset(FName Id, FRealCurve& RedCurve, FRealCurve& GreenCurve, FRealCurve& BlueCurve)
	{
		const FColorRampPreset* Preset = FindBuiltInPreset(Id);
		checkf(Preset, TEXT("No built-in color ramp preset named %s"), *Id.ToString());

		RedCurve.Reset();
		GreenCurve.Reset();
		BlueCurve.Reset();
		for (const FColorRampPresetStop& Stop : Preset->Stops)
		{
			RedCurve.AddKey(Stop.Time, Stop.Color.R);
			GreenCurve.AddKey(Stop.Time, Stop.Color.G);
			BlueCurve.AddKey(Stop.Time, Stop.Color.B);
		}
	}

	void ApplyBuiltInPreset(FName Id, FCurveOwnerInterface& Ramp)
	{
		TArray<FRichCurveEditInfo> Curves = Ramp.GetCurves();
		ApplyBuiltInPreset(Id, *Curves[0].CurveToEdit, *Curves[1].CurveToEdit, *Curves[2].CurveToEdit);
	}
}

#undef LOCTEXT_NAMESPACE
