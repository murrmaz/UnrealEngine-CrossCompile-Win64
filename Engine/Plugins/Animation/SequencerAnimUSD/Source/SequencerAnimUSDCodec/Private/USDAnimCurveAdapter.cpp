// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimCurveAdapter.h"

#include "HAL/IConsoleManager.h"
#include "Math/NumericLimits.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/FrameNumber.h"
#include "USDCurvesConversion.h"

namespace UE::SequencerAnimUSD
{
	namespace CurveAdapterPrivate
	{
		double ToSeconds(int32 Tick, const UE::USDCurves::FTimeMapping& Mapping)
		{
			return UE::USDCurves::TickToSeconds(FFrameNumber(Tick), Mapping);
		}

		int32 ToTick(double Seconds, const UE::USDCurves::FTimeMapping& Mapping)
		{
			return UE::USDCurves::SecondsToTick(Seconds, Mapping).Value;
		}

		/** Rounds to the nearest int32, clamped to its range. */
		int32 RoundToClampedInt32(double Value)
		{
			const double Clamped = FMath::Clamp(Value, static_cast<double>(TNumericLimits<int32>::Lowest()), static_cast<double>(TNumericLimits<int32>::Max()));
			return static_cast<int32>(FMath::RoundToInt64(Clamped));
		}

		/** Empties the per-key arrays only curve channels have. */
		void ResetCurveArrays(FUSDAnimChannel& Channel)
		{
			Channel.InterpModes.Reset();
			Channel.TangentModes.Reset();
			Channel.TangentWeightModes.Reset();
			Channel.ArriveTangents.Reset();
			Channel.LeaveTangents.Reset();
			Channel.ArriveTangentWeights.Reset();
			Channel.LeaveTangentWeights.Reset();
		}
	}

	bool IsChannelConsistent(const FUSDAnimChannel& Channel)
	{
		const int32 NumKeys = Channel.Times.Num();
		if (Channel.Values.Num() != NumKeys)
		{
			return false;
		}
		if (!Channel.IsCurve())
		{
			return true;
		}
		return Channel.InterpModes.Num() == NumKeys
			&& Channel.TangentModes.Num() == NumKeys
			&& Channel.TangentWeightModes.Num() == NumKeys
			&& Channel.ArriveTangents.Num() == NumKeys
			&& Channel.LeaveTangents.Num() == NumKeys
			&& Channel.ArriveTangentWeights.Num() == NumKeys
			&& Channel.LeaveTangentWeights.Num() == NumKeys;
	}

	UE::USDCurves::FTimeMapping MakeTimeMapping(const FFrameRate& TickResolution, const FFrameRate& DisplayRate)
	{
		UE::USDCurves::FTimeMapping Mapping;
		Mapping.TimeCodesPerSecond = TickResolution.AsDecimal();
		Mapping.TimeCodeAtSecondZero = 0.0;
		Mapping.TickResolution = TickResolution;
		Mapping.DisplayRate = DisplayRate;
		return Mapping;
	}

	UE::USDCurves::FShapeRules SequencerShapeRules()
	{
		UE::USDCurves::FShapeRules Rules;
		Rules.bLinearToCubicIsCurve = true;
		Rules.bAvoidOverlappingWeightedTangents = true;
		Rules.bLinearExtrapolationFromEdgeKey = true;
		Rules.bNoneInterpolationIsHeld = true;
		if (const IConsoleVariable* LinearCubic = IConsoleManager::Get().FindConsoleVariable(TEXT("Sequencer.LinearCubicInterpolation")))
		{
			Rules.bLinearToCubicIsCurve = LinearCubic->GetInt() != 0;
		}
		if (const IConsoleVariable* AvoidOverlap = IConsoleManager::Get().FindConsoleVariable(TEXT("ControlRig.AvoidOverlappingWeightedTangents")))
		{
			Rules.bAvoidOverlappingWeightedTangents = AvoidOverlap->GetBool();
		}
		return Rules;
	}

	UE::USDCurves::FCurve ChannelToCurve(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Mapping,
		const TOptional<UE::USDCurves::FCurveTimecode>& Timecode)
	{
		UE::USDCurves::FCurve Curve;
		Curve.Name = Channel.Name;
		Curve.ValueType = Channel.Type == EUSDAnimChannelType::Double ? UE::USDCurves::ECurveValueType::Double : UE::USDCurves::ECurveValueType::Float;
		Curve.PreInfinity = Channel.PreInfinityExtrap;
		Curve.PostInfinity = Channel.PostInfinityExtrap;
		if (Channel.bHasDefaultValue)
		{
			Curve.DefaultValue = Channel.DefaultValue;
		}
		Curve.Timecode = Timecode;

		const double TicksPerSecond = Mapping.TickResolution.AsDecimal();
		Curve.Keys.Reserve(Channel.NumKeys());
		for (int32 Index = 0; Index < Channel.NumKeys(); ++Index)
		{
			UE::USDCurves::FCurveKey& Key = Curve.Keys.AddDefaulted_GetRef();
			Key.Time = CurveAdapterPrivate::ToSeconds(Channel.Times[Index], Mapping);
			Key.Value = Channel.Values[Index];
			Key.InterpMode = static_cast<ERichCurveInterpMode>(Channel.InterpModes[Index]);
			Key.TangentMode = static_cast<ERichCurveTangentMode>(Channel.TangentModes[Index]);
			Key.WeightMode = static_cast<ERichCurveTangentWeightMode>(Channel.TangentWeightModes[Index]);
			Key.ArriveTangent = static_cast<double>(Channel.ArriveTangents[Index]) * TicksPerSecond;
			Key.LeaveTangent = static_cast<double>(Channel.LeaveTangents[Index]) * TicksPerSecond;
			Key.ArriveWeight = Channel.ArriveTangentWeights[Index];
			Key.LeaveWeight = Channel.LeaveTangentWeights[Index];
		}
		return Curve;
	}

	void CurveToChannel(const UE::USDCurves::FCurve& Curve, const UE::USDCurves::FTimeMapping& Mapping, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Name = Curve.Name;
		OutChannel.Type = Curve.ValueType == UE::USDCurves::ECurveValueType::Double ? EUSDAnimChannelType::Double : EUSDAnimChannelType::Float;
		OutChannel.bHasDefaultValue = Curve.DefaultValue.IsSet();
		OutChannel.DefaultValue = Curve.DefaultValue.Get(0.0);
		OutChannel.PreInfinityExtrap = Curve.PreInfinity;
		OutChannel.PostInfinityExtrap = Curve.PostInfinity;

		OutChannel.Times.Reset();
		OutChannel.Values.Reset();
		CurveAdapterPrivate::ResetCurveArrays(OutChannel);
		const double TicksPerSecond = Mapping.TickResolution.AsDecimal();
		for (const UE::USDCurves::FCurveKey& Key : Curve.Keys)
		{
			OutChannel.Times.Add(CurveAdapterPrivate::ToTick(Key.Time, Mapping));
			OutChannel.Values.Add(Key.Value);
			OutChannel.InterpModes.Add(static_cast<uint8>(Key.InterpMode));
			OutChannel.TangentModes.Add(static_cast<uint8>(Key.TangentMode));
			OutChannel.TangentWeightModes.Add(static_cast<uint8>(Key.WeightMode));
			OutChannel.ArriveTangents.Add(static_cast<float>(Key.ArriveTangent / TicksPerSecond));
			OutChannel.LeaveTangents.Add(static_cast<float>(Key.LeaveTangent / TicksPerSecond));
			OutChannel.ArriveTangentWeights.Add(static_cast<float>(Key.ArriveWeight));
			OutChannel.LeaveTangentWeights.Add(static_cast<float>(Key.LeaveWeight));
		}
	}

	UE::USDCurves::FDiscreteCurve ChannelToDiscreteCurve(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Mapping, const FString& EnumPath,
		const TOptional<UE::USDCurves::FCurveTimecode>& Timecode)
	{
		UE::USDCurves::FDiscreteCurve Curve;
		Curve.Name = Channel.Name;
		switch (Channel.Type)
		{
		case EUSDAnimChannelType::Bool:
			Curve.ValueType = UE::USDCurves::EDiscreteValueType::Bool;
			break;
		case EUSDAnimChannelType::Byte:
			Curve.ValueType = UE::USDCurves::EDiscreteValueType::Enum;
			Curve.EnumPath = EnumPath;
			break;
		default:
			Curve.ValueType = UE::USDCurves::EDiscreteValueType::Int;
			break;
		}
		Curve.PreInfinity = Channel.PreInfinityExtrap;
		Curve.PostInfinity = Channel.PostInfinityExtrap;
		Curve.Timecode = Timecode;

		const bool bBool = Curve.ValueType == UE::USDCurves::EDiscreteValueType::Bool;
		for (int32 Index = 0; Index < Channel.NumKeys(); ++Index)
		{
			Curve.Times.Add(CurveAdapterPrivate::ToSeconds(Channel.Times[Index], Mapping));
			if (bBool)
			{
				Curve.BoolValues.Add(Channel.Values[Index] != 0.0);
			}
			else
			{
				Curve.IntValues.Add(CurveAdapterPrivate::RoundToClampedInt32(Channel.Values[Index]));
			}
		}
		Curve.bHasDefaultValue = Channel.bHasDefaultValue;
		Curve.BoolDefault = bBool && Channel.DefaultValue != 0.0;
		Curve.IntDefault = bBool ? 0 : CurveAdapterPrivate::RoundToClampedInt32(Channel.DefaultValue);
		return Curve;
	}

	void DiscreteCurveToChannel(const UE::USDCurves::FDiscreteCurve& Curve, const UE::USDCurves::FTimeMapping& Mapping, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Name = Curve.Name;
		switch (Curve.ValueType)
		{
		case UE::USDCurves::EDiscreteValueType::Bool:
			OutChannel.Type = EUSDAnimChannelType::Bool;
			break;
		case UE::USDCurves::EDiscreteValueType::Enum:
			OutChannel.Type = EUSDAnimChannelType::Byte;
			break;
		default:
			OutChannel.Type = EUSDAnimChannelType::Integer;
			break;
		}
		OutChannel.PreInfinityExtrap = Curve.PreInfinity;
		OutChannel.PostInfinityExtrap = Curve.PostInfinity;

		const bool bBool = OutChannel.Type == EUSDAnimChannelType::Bool;
		OutChannel.bHasDefaultValue = Curve.bHasDefaultValue;
		OutChannel.DefaultValue = !Curve.bHasDefaultValue ? 0.0 : (bBool ? (Curve.BoolDefault ? 1.0 : 0.0) : static_cast<double>(Curve.IntDefault));

		OutChannel.Times.Reset();
		OutChannel.Values.Reset();
		CurveAdapterPrivate::ResetCurveArrays(OutChannel);
		const int32 NumValues = bBool ? Curve.BoolValues.Num() : Curve.IntValues.Num();
		for (int32 Index = 0; Index < Curve.Times.Num() && Index < NumValues; ++Index)
		{
			OutChannel.Times.Add(CurveAdapterPrivate::ToTick(Curve.Times[Index], Mapping));
			OutChannel.Values.Add(bBool ? (Curve.BoolValues[Index] ? 1.0 : 0.0) : static_cast<double>(Curve.IntValues[Index]));
		}
	}
}
