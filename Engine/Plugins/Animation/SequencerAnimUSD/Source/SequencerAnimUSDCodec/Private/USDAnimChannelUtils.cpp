// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimChannelUtils.h"

#include "Algo/BinarySearch.h"
#include "Containers/ArrayView.h"
#include "Algo/Unique.h"
#include "Channels/MovieSceneBoolChannel.h"
#include "Channels/MovieSceneByteChannel.h"
#include "Channels/MovieSceneChannelData.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneIntegerChannel.h"
#include "Channels/MovieSceneInterpolation.h"
#include "ConstraintChannel.h"
#include "Math/Matrix.h"
#include "Math/Quat.h"
#include "Math/Range.h"
#include "Math/Transform.h"
#include "Math/Vector.h"
#include "Misc/FrameTime.h"
#include "Misc/Optional.h"
#include "USDAnimTypes.h"

namespace UE::SequencerAnimUSD
{
	namespace ChannelUtilsPrivate
	{
		static_assert(sizeof(FFrameNumber) == sizeof(int32), "Key times are copied as int32 arrays.");

		void CopyTimes(TArrayView<const FFrameNumber> Times, TArray<int32>& OutTimes)
		{
			OutTimes.SetNumUninitialized(Times.Num());
			FMemory::Memcpy(OutTimes.GetData(), Times.GetData(), Times.Num() * sizeof(int32));
		}

		TArray<FFrameNumber> OffsetTimes(const TArray<int32>& Times, int32 TickOffset)
		{
			TArray<FFrameNumber> Result;
			Result.SetNumUninitialized(Times.Num());
			for (int32 Index = 0; Index < Times.Num(); ++Index)
			{
				Result[Index] = FFrameNumber(Times[Index] + TickOffset);
			}
			return Result;
		}

		template<typename ValueStructType, typename ChannelType>
		void CopyFromCurve(const ChannelType& Channel, FUSDAnimChannel& OutChannel)
		{
			const TArrayView<const FFrameNumber> Times = Channel.GetTimes();
			const TArrayView<const ValueStructType> Values = Channel.GetValues();
			const int32 NumKeys = Times.Num();

			CopyTimes(Times, OutChannel.Times);
			OutChannel.Values.SetNumUninitialized(NumKeys);
			OutChannel.InterpModes.SetNumUninitialized(NumKeys);
			OutChannel.TangentModes.SetNumUninitialized(NumKeys);
			OutChannel.TangentWeightModes.SetNumUninitialized(NumKeys);
			OutChannel.ArriveTangents.SetNumUninitialized(NumKeys);
			OutChannel.LeaveTangents.SetNumUninitialized(NumKeys);
			OutChannel.ArriveTangentWeights.SetNumUninitialized(NumKeys);
			OutChannel.LeaveTangentWeights.SetNumUninitialized(NumKeys);
			for (int32 Index = 0; Index < NumKeys; ++Index)
			{
				const ValueStructType& Value = Values[Index];
				OutChannel.Values[Index] = Value.Value;
				OutChannel.InterpModes[Index] = static_cast<uint8>(Value.InterpMode.GetValue());
				OutChannel.TangentModes[Index] = static_cast<uint8>(Value.TangentMode.GetValue());
				OutChannel.TangentWeightModes[Index] = static_cast<uint8>(Value.Tangent.TangentWeightMode.GetValue());
				OutChannel.ArriveTangents[Index] = Value.Tangent.ArriveTangent;
				OutChannel.LeaveTangents[Index] = Value.Tangent.LeaveTangent;
				OutChannel.ArriveTangentWeights[Index] = Value.Tangent.ArriveTangentWeight;
				OutChannel.LeaveTangentWeights[Index] = Value.Tangent.LeaveTangentWeight;
			}

			OutChannel.PreInfinityExtrap = Channel.PreInfinityExtrap;
			OutChannel.PostInfinityExtrap = Channel.PostInfinityExtrap;
			const TOptional<decltype(ValueStructType::Value)> Default = Channel.GetDefault();
			OutChannel.bHasDefaultValue = Default.IsSet();
			OutChannel.DefaultValue = Default.IsSet() ? static_cast<double>(Default.GetValue()) : 0.0;
		}

		template<typename ValueType, typename ChannelType>
		void CopyFromDiscrete(const ChannelType& Channel, FUSDAnimChannel& OutChannel)
		{
			const TArrayView<const FFrameNumber> Times = Channel.GetTimes();
			const TArrayView<const ValueType> Values = Channel.GetValues();

			CopyTimes(Times, OutChannel.Times);
			OutChannel.Values.SetNumUninitialized(Values.Num());
			for (int32 Index = 0; Index < Values.Num(); ++Index)
			{
				OutChannel.Values[Index] = static_cast<double>(Values[Index]);
			}
			OutChannel.InterpModes.Reset();
			OutChannel.TangentModes.Reset();
			OutChannel.TangentWeightModes.Reset();
			OutChannel.ArriveTangents.Reset();
			OutChannel.LeaveTangents.Reset();
			OutChannel.ArriveTangentWeights.Reset();
			OutChannel.LeaveTangentWeights.Reset();

			OutChannel.PreInfinityExtrap = Channel.PreInfinityExtrap;
			OutChannel.PostInfinityExtrap = Channel.PostInfinityExtrap;
			const TOptional<ValueType> Default = Channel.GetDefault();
			OutChannel.bHasDefaultValue = Default.IsSet();
			OutChannel.DefaultValue = Default.IsSet() ? static_cast<double>(Default.GetValue()) : 0.0;
		}

		template<typename ValueStructType, typename ChannelType>
		void CopyToCurve(const FUSDAnimChannel& Channel, ChannelType& OutChannel, int32 TickOffset)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			TArray<FFrameNumber> Times = OffsetTimes(Channel.Times, TickOffset);
			TArray<ValueStructType> Values;
			Values.SetNum(Channel.Times.Num());
			const bool bHasTangents = Channel.InterpModes.Num() == Values.Num();
			for (int32 Index = 0; Index < Values.Num(); ++Index)
			{
				ValueStructType& Value = Values[Index];
				Value.Value = static_cast<CurveValueType>(Channel.Values[Index]);
				if (bHasTangents)
				{
					Value.InterpMode = static_cast<ERichCurveInterpMode>(Channel.InterpModes[Index]);
					Value.TangentMode = static_cast<ERichCurveTangentMode>(Channel.TangentModes[Index]);
					Value.Tangent.TangentWeightMode = static_cast<ERichCurveTangentWeightMode>(Channel.TangentWeightModes[Index]);
					Value.Tangent.ArriveTangent = Channel.ArriveTangents[Index];
					Value.Tangent.LeaveTangent = Channel.LeaveTangents[Index];
					Value.Tangent.ArriveTangentWeight = Channel.ArriveTangentWeights[Index];
					Value.Tangent.LeaveTangentWeight = Channel.LeaveTangentWeights[Index];
				}
			}
			OutChannel.Set(MoveTemp(Times), MoveTemp(Values));

			OutChannel.PreInfinityExtrap = Channel.PreInfinityExtrap;
			OutChannel.PostInfinityExtrap = Channel.PostInfinityExtrap;
			if (Channel.bHasDefaultValue)
			{
				OutChannel.SetDefault(static_cast<CurveValueType>(Channel.DefaultValue));
			}
			else
			{
				OutChannel.ClearDefault();
			}
		}

		template<typename ValueType, typename ChannelType>
		void CopyToDiscrete(const FUSDAnimChannel& Channel, ChannelType& OutChannel, int32 TickOffset)
		{
			const TArray<FFrameNumber> Times = OffsetTimes(Channel.Times, TickOffset);
			TMovieSceneChannelData<ValueType> Data = OutChannel.GetData();
			Data.Reset();
			for (int32 Index = 0; Index < Times.Num(); ++Index)
			{
				Data.AddKey(Times[Index], static_cast<ValueType>(Channel.Values[Index]));
			}

			OutChannel.PreInfinityExtrap = Channel.PreInfinityExtrap;
			OutChannel.PostInfinityExtrap = Channel.PostInfinityExtrap;
			if (Channel.bHasDefaultValue)
			{
				OutChannel.SetDefault(static_cast<ValueType>(Channel.DefaultValue));
			}
			else
			{
				OutChannel.ClearDefault();
			}
		}

		template<typename ValueType, typename ChannelType>
		void CopyExtrapolationAndDefault(const FUSDAnimChannel& Channel, ChannelType& OutChannel)
		{
			OutChannel.PreInfinityExtrap = Channel.PreInfinityExtrap;
			OutChannel.PostInfinityExtrap = Channel.PostInfinityExtrap;
			if (Channel.bHasDefaultValue)
			{
				OutChannel.SetDefault(static_cast<ValueType>(Channel.DefaultValue));
			}
			else
			{
				OutChannel.ClearDefault();
			}
		}

		bool HasTangents(const FUSDAnimChannel& Channel)
		{
			const int32 NumKeys = Channel.Times.Num();
			return Channel.InterpModes.Num() == NumKeys && Channel.TangentModes.Num() == NumKeys && Channel.TangentWeightModes.Num() == NumKeys
				&& Channel.ArriveTangents.Num() == NumKeys && Channel.LeaveTangents.Num() == NumKeys
				&& Channel.ArriveTangentWeights.Num() == NumKeys && Channel.LeaveTangentWeights.Num() == NumKeys;
		}

		bool HasValue(const FUSDAnimChannel& Channel)
		{
			return Channel.NumKeys() > 0 || Channel.bHasDefaultValue;
		}

		template<typename ValueStructType>
		ValueStructType MakeCurveValue(const FUSDAnimChannel& Channel, int32 Index, bool bHasTangents, const FImportTimes& Times)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			ValueStructType Value;
			Value.Value = static_cast<CurveValueType>(Channel.Values[Index]);
			if (bHasTangents)
			{
				const double TangentScale = Times.GetTangentScale();
				Value.InterpMode = static_cast<ERichCurveInterpMode>(Channel.InterpModes[Index]);
				Value.TangentMode = static_cast<ERichCurveTangentMode>(Channel.TangentModes[Index]);
				Value.Tangent.TangentWeightMode = static_cast<ERichCurveTangentWeightMode>(Channel.TangentWeightModes[Index]);
				Value.Tangent.ArriveTangent = static_cast<float>(Channel.ArriveTangents[Index] * TangentScale);
				Value.Tangent.LeaveTangent = static_cast<float>(Channel.LeaveTangents[Index] * TangentScale);
				Value.Tangent.ArriveTangentWeight = Times.ScaleWeight(Channel.ArriveTangentWeights[Index], Channel.ArriveTangents[Index]);
				Value.Tangent.LeaveTangentWeight = Times.ScaleWeight(Channel.LeaveTangentWeights[Index], Channel.LeaveTangents[Index]);
			}
			return Value;
		}

		/**
		 * The keys of the file channel at their target times, all or only those in the export range (which also leaves out a key that Fit puts at or
		 * after the range end); returns the keys dropped as duplicates.
		 */
		template<typename ValueStructType>
		int32 BuildCurveKeys(const FUSDAnimChannel& Channel, const FImportTimes& Times, bool bOnlyInRange, TArray<FFrameNumber>& OutTimes, TArray<ValueStructType>& OutValues)
		{
			const bool bHasTangents = HasTangents(Channel);
			const int32 NumKeys = FMath::Min(Channel.Times.Num(), Channel.Values.Num());
			int32 NumDropped = 0;
			OutTimes.Reserve(NumKeys);
			OutValues.Reserve(NumKeys);
			for (int32 Index = 0; Index < NumKeys; ++Index)
			{
				if (bOnlyInRange && !Times.IsInRange(Channel.Times[Index]))
				{
					continue;
				}
				const FFrameNumber Time = Times.ToTarget(Channel.Times[Index]);
				if (bOnlyInRange && !Times.IsKeptByFit(Time))
				{
					continue;
				}
				if (!OutTimes.IsEmpty() && OutTimes.Last() >= Time)
				{
					++NumDropped;
					continue;
				}
				OutTimes.Add(Time);
				OutValues.Add(MakeCurveValue<ValueStructType>(Channel, Index, bHasTangents, Times));
			}
			return NumDropped;
		}

		template<typename ValueType>
		int32 BuildDiscreteKeys(const FUSDAnimChannel& Channel, const FImportTimes& Times, bool bOnlyInRange, TArray<FFrameNumber>& OutTimes, TArray<ValueType>& OutValues)
		{
			const int32 NumKeys = FMath::Min(Channel.Times.Num(), Channel.Values.Num());
			int32 NumDropped = 0;
			for (int32 Index = 0; Index < NumKeys; ++Index)
			{
				if (bOnlyInRange && !Times.IsInRange(Channel.Times[Index]))
				{
					continue;
				}
				const FFrameNumber Time = Times.ToTarget(Channel.Times[Index]);
				if (bOnlyInRange && !Times.IsKeptByFit(Time))
				{
					continue;
				}
				if (!OutTimes.IsEmpty() && OutTimes.Last() >= Time)
				{
					++NumDropped;
					continue;
				}
				OutTimes.Add(Time);
				OutValues.Add(static_cast<ValueType>(Channel.Values[Index]));
			}
			return NumDropped;
		}

		/** Moves the keys at or after Time; their order doesn't change, so the times are moved in place. */
		template<typename ValueType>
		void ShiftKeyTimes(TMovieSceneChannelData<ValueType>& Data, FFrameNumber Time, FFrameNumber Delta)
		{
			for (FFrameNumber& KeyTime : Data.GetTimes())
			{
				if (KeyTime >= Time)
				{
					KeyTime += Delta;
				}
			}
		}

		/** The interpolation of the segment a new key at Time splits; a curve without keys is constant. */
		template<typename ChannelType>
		ERichCurveInterpMode GetInterpModeAt(const ChannelType& Curve, FFrameNumber Time)
		{
			const TArrayView<const FFrameNumber> KeyTimes = Curve.GetTimes();
			if (KeyTimes.IsEmpty())
			{
				return RCIM_Constant;
			}
			const int32 Previous = Algo::LowerBound(KeyTimes, Time) - 1;
			if (Previous >= 0)
			{
				return Curve.GetValues()[Previous].InterpMode;
			}
			return Curve.PreInfinityExtrap == RCCE_Linear ? RCIM_Linear : RCIM_Constant;
		}

		/** A key with the curve's value at Time and, as its tangent, the curve's slope there scaled by TangentScale. */
		template<typename ValueStructType, typename ChannelType>
		ValueStructType MakeBoundaryKey(const ChannelType& Curve, FFrameNumber Time, int32 SlopeTicks, double TangentScale)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			CurveValueType Value = 0;
			CurveValueType Before = 0;
			CurveValueType After = 0;
			Curve.Evaluate(FFrameTime(Time), Value);
			Curve.Evaluate(FFrameTime(Time - SlopeTicks), Before);
			Curve.Evaluate(FFrameTime(Time + SlopeTicks), After);

			ValueStructType Key;
			Key.Value = Value;
			Key.InterpMode = GetInterpModeAt(Curve, Time);
			Key.TangentMode = RCTM_User;
			Key.Tangent.TangentWeightMode = RCTWM_WeightedNone;
			const double Slope = (static_cast<double>(After) - static_cast<double>(Before)) / (2.0 * SlopeTicks) * TangentScale;
			Key.Tangent.ArriveTangent = static_cast<float>(Slope);
			Key.Tangent.LeaveTangent = static_cast<float>(Slope);
			return Key;
		}

		/** Adds the keys in order, skipping times that already have a key; returns the number skipped. */
		template<typename ValueType>
		int32 AddKeys(TMovieSceneChannelData<ValueType>& Data, const TArray<FFrameNumber>& Times, const TArray<ValueType>& Values)
		{
			int32 NumDropped = 0;
			for (int32 Index = 0; Index < Times.Num(); ++Index)
			{
				if (Data.FindKey(Times[Index]) != INDEX_NONE)
				{
					++NumDropped;
					continue;
				}
				Data.AddKey(Times[Index], Values[Index]);
			}
			return NumDropped;
		}

		/** Removes the channel's keys in [Start, End) with its key-deleted listeners detached. */
		template<typename ValueType>
		void RemoveKeysInRange(FMovieSceneChannel& Channel, TMovieSceneChannelData<ValueType>& Data, FFrameNumber Start, FFrameNumber End)
		{
			FMovieSceneChannelDataKeyDeletedEvent SavedKeyDeletedEvent = MoveTemp(Channel.OnKeyDeletedEvent());
			for (int32 Index = Data.GetTimes().Num() - 1; Index >= 0; --Index)
			{
				const FFrameNumber KeyTime = Data.GetTimes()[Index];
				if (KeyTime >= Start && KeyTime < End)
				{
					Data.RemoveKey(Index);
				}
			}
			Channel.OnKeyDeletedEvent() = MoveTemp(SavedKeyDeletedEvent);
		}

		/** Whether a key time is in [Start, End); the times are sorted. */
		bool HasKeyInRange(TConstArrayView<FFrameNumber> KeyTimes, FFrameNumber Start, FFrameNumber End)
		{
			const int32 First = Algo::LowerBound(KeyTimes, Start);
			return First < KeyTimes.Num() && KeyTimes[First] < End;
		}

		/**
		 * The file curve's keys in its export range at their target times, plus its value and slope at Start and at the last exported frame where it
		 * has no keys. A file channel with only a default keys nothing when it matches ValueAtStart, and always keys when ValueAtStart is unset.
		 * Returns the keys dropped as duplicates.
		 */
		template<typename ValueStructType, typename ChannelType>
		int32 BuildMergedCurveKeys(const FUSDAnimChannel& Channel, const FImportTimes& Times, TOptional<double> ValueAtStart, TArray<FFrameNumber>& OutTimes, TArray<ValueStructType>& OutValues)
		{
			const int32 NumDropped = BuildCurveKeys<ValueStructType>(Channel, Times, true, OutTimes, OutValues);
			// A file channel with only a default keys its value when it differs from the channel's
			const bool bFileDiffers = Channel.NumKeys() > 0
				|| (Channel.bHasDefaultValue && (!ValueAtStart.IsSet() || !FMath::IsNearlyEqual(ValueAtStart.GetValue(), Channel.DefaultValue, UE_KINDA_SMALL_NUMBER)));
			if (!HasValue(Channel) || !bFileDiffers)
			{
				return NumDropped;
			}
			// The file's values at the first and last exported frames, where it has no keys
			ChannelType FileCurve;
			// Weighted segments evaluate with the channel's tick resolution
			FileCurve.SetTickResolution(Times.FileTickResolution);
			CopyToChannel(Channel, FileCurve);
			if (OutTimes.IsEmpty() || OutTimes[0] != Times.Start)
			{
				OutTimes.Insert(Times.Start, 0);
				OutValues.Insert(MakeBoundaryKey<ValueStructType>(FileCurve, FFrameNumber(Times.FileStart), Times.FileSlopeTicks, Times.GetTangentScale()), 0);
			}
			const FFrameNumber EndTime = Times.ToTarget(Times.FileEnd);
			if (Channel.NumKeys() > 0 && OutTimes.Last() < EndTime)
			{
				// Past its last key the file holds a Constant post-extrapolation, so the segment up to the boundary key holds too instead of bending
				if (Channel.PostInfinityExtrap == RCCE_Constant && Channel.Times.Last() < Times.FileEnd)
				{
					OutValues.Last().InterpMode = RCIM_Constant;
				}
				OutTimes.Add(EndTime);
				OutValues.Add(MakeBoundaryKey<ValueStructType>(FileCurve, FFrameNumber(Times.FileEnd), Times.FileSlopeTicks, Times.GetTangentScale()));
			}
			return NumDropped;
		}

		/**
		 * The file channel's keys in its export range at their target times, plus its value at its export start keyed at Start where it has no key.
		 * A file channel with only a default keys it only when it differs from ValueAtStart, the target's value there (bHasTargetValue).
		 */
		template<typename ValueType, typename ChannelType>
		int32 BuildMergedDiscreteKeys(const FUSDAnimChannel& Channel, const FImportTimes& Times, bool bInactiveWithoutValue, bool bHasTargetValue, const ValueType& ValueAtStart,
			TArray<FFrameNumber>& OutTimes, TArray<ValueType>& OutValues)
		{
			const int32 NumDropped = BuildDiscreteKeys<ValueType>(Channel, Times, true, OutTimes, OutValues);
			if (OutTimes.IsEmpty() || OutTimes[0] != Times.Start)
			{
				ChannelType FileChannel;
				CopyToChannel(Channel, FileChannel);
				ValueType Value{};
				const bool bFileHasValue = FileChannel.Evaluate(FFrameTime(Times.FileStart), Value) || bInactiveWithoutValue;
				if (bFileHasValue && (Channel.NumKeys() > 0 || !bHasTargetValue || Value != ValueAtStart))
				{
					OutTimes.Insert(Times.Start, 0);
					OutValues.Insert(Value, 0);
				}
			}
			return NumDropped;
		}

		/** Every key of the file channel, or with Times.bClipToRange its range's keys and boundary keys; its default and extrapolation too. */
		template<typename ValueStructType, typename ChannelType>
		int32 ReplaceCurveKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times)
		{
			TArray<FFrameNumber> KeyTimes;
			TArray<ValueStructType> Values;
			// The created channel's value at Start is the file's default
			const int32 NumDropped = Times.bClipToRange
				? BuildMergedCurveKeys<ValueStructType, ChannelType>(Channel, Times, Channel.DefaultValue, KeyTimes, Values)
				: BuildCurveKeys<ValueStructType>(Channel, Times, false, KeyTimes, Values);
			OutChannel.Set(MoveTemp(KeyTimes), MoveTemp(Values));
			CopyExtrapolationAndDefault<decltype(ValueStructType::Value)>(Channel, OutChannel);
			return NumDropped;
		}

		template<typename ValueType, typename ChannelType>
		int32 ReplaceDiscreteKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times)
		{
			TArray<FFrameNumber> KeyTimes;
			TArray<ValueType> Values;
			const int32 NumDropped = Times.bClipToRange && Channel.NumKeys() > 0
				? BuildMergedDiscreteKeys<ValueType, ChannelType>(Channel, Times, false, false, ValueType{}, KeyTimes, Values)
				: BuildDiscreteKeys<ValueType>(Channel, Times, false, KeyTimes, Values);
			TMovieSceneChannelData<ValueType> Data = OutChannel.GetData();
			Data.Reset();
			for (int32 Index = 0; Index < KeyTimes.Num(); ++Index)
			{
				Data.AddKey(KeyTimes[Index], Values[Index]);
			}
			CopyExtrapolationAndDefault<ValueType>(Channel, OutChannel);
			return NumDropped;
		}

		template<typename ValueStructType, typename ChannelType>
		int32 InsertCurveKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times)
		{
			using CurveValueType = decltype(ValueStructType::Value);
			TMovieSceneChannelData<ValueStructType> Data = OutChannel.GetData();

			// The value the channel has where the inserted range starts, which it keeps where the range ends
			const bool bHasValue = OutChannel.GetNumKeys() > 0 || OutChannel.GetDefault().IsSet();
			CurveValueType ValueAtStart = 0;
			OutChannel.Evaluate(FFrameTime(Times.Start), ValueAtStart);
			TOptional<ValueStructType> EndKey;
			if (bHasValue && Data.FindKey(Times.Start) == INDEX_NONE)
			{
				EndKey = MakeBoundaryKey<ValueStructType>(OutChannel, Times.Start, Times.TargetSlopeTicks, 1.0);
			}
			// Keys at or after Start move, so the file always keys Start to hold the gap they leave
			const bool bMovesKeys = Algo::LowerBound(Data.GetTimes(), Times.Start) < Data.GetTimes().Num();
			ShiftKeyTimes(Data, Times.Start, Times.Length);

			TArray<FFrameNumber> KeyTimes;
			TArray<ValueStructType> Values;
			const TOptional<double> CompareAtStart = (bHasValue && !bMovesKeys) ? TOptional<double>(static_cast<double>(ValueAtStart)) : TOptional<double>();
			const int32 NumDropped = BuildMergedCurveKeys<ValueStructType, ChannelType>(Channel, Times, CompareAtStart, KeyTimes, Values);
			if (KeyTimes.IsEmpty())
			{
				return NumDropped;
			}
			if (EndKey.IsSet())
			{
				KeyTimes.Add(Times.Start + Times.Length);
				Values.Add(EndKey.GetValue());
			}
			return NumDropped + AddKeys(Data, KeyTimes, Values);
		}

		template<typename ValueStructType, typename ChannelType>
		int32 ReplaceRangeCurveKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times, bool* bOutWritten)
		{
			using CurveValueType = decltype(ValueStructType::Value);
			TMovieSceneChannelData<ValueStructType> Data = OutChannel.GetData();
			const FFrameNumber End = Times.Start + Times.Length;
			if (bOutWritten)
			{
				*bOutWritten = false;
			}

			// The channel's own value where the range ends, which it keeps there
			const bool bHasValue = OutChannel.GetNumKeys() > 0 || OutChannel.GetDefault().IsSet();
			CurveValueType ValueAtStart = 0;
			OutChannel.Evaluate(FFrameTime(Times.Start), ValueAtStart);
			TOptional<ValueStructType> EndKey;
			if (bHasValue && Data.FindKey(End) == INDEX_NONE)
			{
				EndKey = MakeBoundaryKey<ValueStructType>(OutChannel, End, Times.TargetSlopeTicks, 1.0);
			}

			TArray<FFrameNumber> KeyTimes;
			TArray<ValueStructType> Values;
			// A file channel with only a default that matches the target at Start still replaces the target's keys in the range
			const TOptional<double> CompareAtStart = (!bHasValue || HasKeyInRange(Data.GetTimes(), Times.Start, End)) ? TOptional<double>() : TOptional<double>(static_cast<double>(ValueAtStart));
			const int32 NumDropped = BuildMergedCurveKeys<ValueStructType, ChannelType>(Channel, Times, CompareAtStart, KeyTimes, Values);
			if (KeyTimes.IsEmpty())
			{
				return NumDropped;
			}
			if (bOutWritten)
			{
				*bOutWritten = true;
			}
			RemoveKeysInRange(OutChannel, Data, Times.Start, End);
			if (EndKey.IsSet())
			{
				KeyTimes.Add(End);
				Values.Add(EndKey.GetValue());
			}
			return NumDropped + AddKeys(Data, KeyTimes, Values);
		}

		template<typename ValueType, typename ChannelType>
		int32 InsertDiscreteKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times, bool bInactiveWithoutValue)
		{
			TMovieSceneChannelData<ValueType> Data = OutChannel.GetData();

			// The value the channel has where the inserted range starts, which it keeps where the range ends
			ValueType ValueAtStart{};
			const bool bHasValue = OutChannel.Evaluate(FFrameTime(Times.Start), ValueAtStart) || bInactiveWithoutValue;
			TOptional<ValueType> EndValue;
			if (bHasValue && Data.FindKey(Times.Start) == INDEX_NONE)
			{
				EndValue = ValueAtStart;
			}
			// Keys at or after Start move, so the file always keys Start to hold the gap they leave
			const bool bMovesKeys = Algo::LowerBound(Data.GetTimes(), Times.Start) < Data.GetTimes().Num();
			ShiftKeyTimes(Data, Times.Start, Times.Length);

			TArray<FFrameNumber> KeyTimes;
			TArray<ValueType> Values;
			const int32 NumDropped = BuildMergedDiscreteKeys<ValueType, ChannelType>(Channel, Times, bInactiveWithoutValue, bHasValue && !bMovesKeys, ValueAtStart, KeyTimes, Values);
			if (KeyTimes.IsEmpty())
			{
				return NumDropped;
			}
			if (EndValue.IsSet())
			{
				KeyTimes.Add(Times.Start + Times.Length);
				Values.Add(EndValue.GetValue());
			}
			return NumDropped + AddKeys(Data, KeyTimes, Values);
		}

		template<typename ValueType, typename ChannelType>
		int32 ReplaceRangeDiscreteKeys(const FUSDAnimChannel& Channel, ChannelType& OutChannel, const FImportTimes& Times, bool bInactiveWithoutValue)
		{
			TMovieSceneChannelData<ValueType> Data = OutChannel.GetData();
			const FFrameNumber End = Times.Start + Times.Length;

			// The channel's own value where the range ends, which it keeps there
			ValueType ValueAtStart{};
			const bool bHasValue = OutChannel.Evaluate(FFrameTime(Times.Start), ValueAtStart) || bInactiveWithoutValue;
			ValueType ValueAtEnd{};
			const bool bHasEndValue = OutChannel.Evaluate(FFrameTime(End), ValueAtEnd) || bInactiveWithoutValue;
			TOptional<ValueType> EndValue;
			if (bHasEndValue && Data.FindKey(End) == INDEX_NONE)
			{
				EndValue = ValueAtEnd;
			}

			TArray<FFrameNumber> KeyTimes;
			TArray<ValueType> Values;
			// A file channel with only a default that matches the target at Start still replaces the target's keys in the range
			const bool bCompareAtStart = bHasValue && !HasKeyInRange(Data.GetTimes(), Times.Start, End);
			const int32 NumDropped = BuildMergedDiscreteKeys<ValueType, ChannelType>(Channel, Times, bInactiveWithoutValue, bCompareAtStart, ValueAtStart, KeyTimes, Values);
			if (KeyTimes.IsEmpty())
			{
				return NumDropped;
			}
			RemoveKeysInRange(OutChannel, Data, Times.Start, End);
			if (EndValue.IsSet())
			{
				KeyTimes.Add(End);
				Values.Add(EndValue.GetValue());
			}
			return NumDropped + AddKeys(Data, KeyTimes, Values);
		}

		/** Keys the curve's own value and slope at the range end, then empties the range. */
		template<typename ValueStructType, typename ChannelType>
		void PrepareRange(ChannelType& Channel, const FImportTimes& Times)
		{
			TMovieSceneChannelData<ValueStructType> Data = Channel.GetData();
			const FFrameNumber End = Times.Start + Times.Length;
			const bool bHasValue = Channel.GetNumKeys() > 0 || Channel.GetDefault().IsSet();
			TOptional<ValueStructType> EndKey;
			if (bHasValue && Data.FindKey(End) == INDEX_NONE)
			{
				EndKey = MakeBoundaryKey<ValueStructType>(Channel, End, Times.TargetSlopeTicks, 1.0);
			}
			RemoveKeysInRange(Channel, Data, Times.Start, End);
			if (EndKey.IsSet())
			{
				Data.AddKey(End, EndKey.GetValue());
			}
		}

		/** InsertCurveKeys' end key, keyed at Start so that moving the channel's keys takes it to Start + Length. */
		template<typename ValueStructType, typename ChannelType>
		void AddEndKeyBeforeShift(ChannelType& Channel, const FImportTimes& Times)
		{
			TMovieSceneChannelData<ValueStructType> Data = Channel.GetData();
			const bool bHasValue = Channel.GetNumKeys() > 0 || Channel.GetDefault().IsSet();
			if (bHasValue && Data.FindKey(Times.Start) == INDEX_NONE)
			{
				const ValueStructType EndKey = MakeBoundaryKey<ValueStructType>(Channel, Times.Start, Times.TargetSlopeTicks, 1.0);
				Data.AddKey(Times.Start, EndKey);
			}
		}

		/** A curve's value at a time, its slope (value per tick) on each side, and the value the segment before the time ends on. */
		struct FCurveSample
		{
			double Value = 0.0;
			double ArriveSlope = 0.0;
			double LeaveSlope = 0.0;
			double LeftValue = 0.0;
		};

		/** What the blend of a curve's segment can be keyed as. */
		enum class ESegmentShape : uint8
		{
			Constant,
			Linear,
			Cubic
		};

		/**
		 * The slope at Time of the segment that holds SegmentTime; for a weighted segment, the key's own tangent where Time is a key, else a
		 * central difference over SlopeTicks.
		 */
		template<typename ValueStructType, typename ChannelType>
		double GetSegmentSlope(const ChannelType& Curve, FFrameTime SegmentTime, FFrameNumber Time, bool bArrive, int32 SlopeTicks)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			const TOptional<UE::MovieScene::Interpolation::FCachedInterpolation> Derivative = Curve.GetInterpolationForTime(SegmentTime).ComputeDerivative();
			double Slope = 0.0;
			if (Derivative.IsSet() && Derivative->Evaluate(FFrameTime(Time), Slope))
			{
				return Slope;
			}
			const TArrayView<const FFrameNumber> KeyTimes = Curve.GetTimes();
			const int32 KeyIndex = static_cast<int32>(Algo::BinarySearch(KeyTimes, Time));
			if (KeyIndex != INDEX_NONE)
			{
				const ValueStructType& Key = Curve.GetValues()[KeyIndex];
				return bArrive ? Key.Tangent.ArriveTangent : Key.Tangent.LeaveTangent;
			}
			CurveValueType Before = 0;
			CurveValueType After = 0;
			Curve.Evaluate(FFrameTime(Time - SlopeTicks), Before);
			Curve.Evaluate(FFrameTime(Time + SlopeTicks), After);
			return (static_cast<double>(After) - static_cast<double>(Before)) / (2.0 * SlopeTicks);
		}

		/** A curve at a time, with the slopes of the segments before and after it as Sequencer evaluates them. */
		template<typename ValueStructType, typename ChannelType>
		FCurveSample SampleCurve(const ChannelType& Curve, FFrameNumber Time, int32 SlopeTicks)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			FCurveSample Sample;
			CurveValueType Value = 0;
			Curve.Evaluate(FFrameTime(Time), Value);
			Sample.Value = Value;
			// Times half a tick before and after Time, in the segments on each side of it
			const FFrameTime Before(Time - 1, 0.5f);
			const FFrameTime After(Time, 0.5f);
			Sample.ArriveSlope = GetSegmentSlope<ValueStructType>(Curve, Before, Time, true, SlopeTicks);
			Sample.LeaveSlope = GetSegmentSlope<ValueStructType>(Curve, After, Time, false, SlopeTicks);
			double LeftValue = 0.0;
			Sample.LeftValue = Curve.GetInterpolationForTime(Before).Evaluate(FFrameTime(Time), LeftValue) ? LeftValue : Sample.Value;
			return Sample;
		}

		/** The shape of the curve's segment that holds Time. */
		template<typename ChannelType>
		ESegmentShape GetSegmentShape(const ChannelType& Curve, FFrameNumber Time, bool bLinearCubicInterpolation)
		{
			const auto ExtrapolationShape = [](ERichCurveExtrapolation Extrapolation) -> ESegmentShape
			{
				switch (Extrapolation)
				{
				case RCCE_Linear:
					return ESegmentShape::Linear;
				case RCCE_None:
				case RCCE_Cycle:
				case RCCE_CycleWithOffset:
				case RCCE_Oscillate:
					return ESegmentShape::Cubic;
				default:
					return ESegmentShape::Constant;
				}
			};
			const TArrayView<const FFrameNumber> KeyTimes = Curve.GetTimes();
			if (KeyTimes.Num() < 2)
			{
				return ESegmentShape::Constant;
			}
			if (Time < KeyTimes[0])
			{
				return ExtrapolationShape(Curve.PreInfinityExtrap);
			}
			if (Time >= KeyTimes.Last())
			{
				return ExtrapolationShape(Curve.PostInfinityExtrap);
			}
			const int32 Index = static_cast<int32>(Algo::UpperBound(KeyTimes, Time)) - 1;
			switch (Curve.GetValues()[Index].InterpMode)
			{
			case RCIM_Constant:
				return ESegmentShape::Constant;
			case RCIM_Linear:
				return bLinearCubicInterpolation && Curve.GetValues()[Index + 1].InterpMode == RCIM_Cubic ? ESegmentShape::Cubic : ESegmentShape::Linear;
			default:
				return ESegmentShape::Cubic;
			}
		}

		/** The times a curve has keys at in [Start, End): its own, and where its extrapolation cycles past them, the times they repeat at. */
		template<typename ChannelType>
		void GatherKeyTimes(const ChannelType& Curve, FFrameNumber Start, FFrameNumber End, TArray<FFrameNumber>& OutTimes)
		{
			const TArrayView<const FFrameNumber> KeyTimes = Curve.GetTimes();
			const auto AddInRange = [Start, End, &OutTimes](int64 Time)
			{
				if (Time >= Start.Value && Time < End.Value)
				{
					OutTimes.Add(FFrameNumber(static_cast<int32>(Time)));
				}
			};
			for (const FFrameNumber& Time : KeyTimes)
			{
				AddInRange(Time.Value);
			}
			if (KeyTimes.Num() < 2)
			{
				return;
			}
			const int64 First = KeyTimes[0].Value;
			const int64 Last = KeyTimes.Last().Value;
			const int64 Period = Last - First;
			if (Period <= 0)
			{
				return;
			}
			const auto IsCycling = [](ERichCurveExtrapolation Extrapolation)
			{
				return Extrapolation == RCCE_None || Extrapolation == RCCE_Cycle || Extrapolation == RCCE_CycleWithOffset || Extrapolation == RCCE_Oscillate;
			};
			// Each cycle repeats the keys; odd cycles of Oscillate mirror them
			const auto AddCycle = [&KeyTimes, &AddInRange, First, Last, Period](int64 Cycle, bool bMirrored)
			{
				for (const FFrameNumber& KeyTime : KeyTimes)
				{
					AddInRange(First + Cycle * Period + (bMirrored ? Last - KeyTime.Value : KeyTime.Value - First));
				}
			};
			if (IsCycling(Curve.PostInfinityExtrap) && Last < End.Value)
			{
				for (int64 Cycle = FMath::Max<int64>(1, (Start.Value - First) / Period); First + Cycle * Period < End.Value; ++Cycle)
				{
					AddCycle(Cycle, Curve.PostInfinityExtrap == RCCE_Oscillate && Cycle % 2 != 0);
				}
			}
			if (IsCycling(Curve.PreInfinityExtrap) && First > Start.Value)
			{
				for (int64 Cycle = FMath::Max<int64>(1, (First - End.Value) / Period); Last - Cycle * Period >= Start.Value; ++Cycle)
				{
					AddCycle(-Cycle, Curve.PreInfinityExtrap == RCCE_Oscillate && Cycle % 2 != 0);
				}
			}
		}

		/** BlendRangeKeys for one curve type. */
		template<typename ValueStructType, typename ChannelType>
		void BlendCurveKeys(const FUSDAnimChannel& CurrentKeys, ChannelType& InOutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
		{
			using CurveValueType = decltype(ValueStructType::Value);

			if (!HasValue(CurrentKeys))
			{
				return;
			}
			// Replace at no weight keeps the channel's own keys
			if (!Settings.bAdditive && FMath::IsNearlyZero(Settings.Weight))
			{
				CopyToChannel(CurrentKeys, InOutChannel);
				return;
			}
			ChannelType Current;
			// Weighted segments evaluate with the channel's tick resolution
			Current.SetTickResolution(Times.TargetTickResolution);
			CopyToChannel(CurrentKeys, Current);

			const FFrameNumber Start = Times.Start;
			const FFrameNumber End = Times.Start + Times.Length;
			const FFrameNumber Last = FMath::Clamp(Times.ToTarget(Times.FileEnd), Start, End - 1);
			const int32 SlopeTicks = Times.TargetSlopeTicks;

			TArray<FFrameNumber> KeyTimes = { Start, Last };
			GatherKeyTimes(Current, Start, End, KeyTimes);
			GatherKeyTimes(InOutChannel, Start, End, KeyTimes);
			KeyTimes.Sort();
			KeyTimes.SetNum(Algo::Unique(KeyTimes));

			const auto SampleCurrent = [&Current, SlopeTicks](FFrameNumber Time)
			{
				return SampleCurve<ValueStructType>(Current, Time, SlopeTicks);
			};
			// Incoming holds its value at the last exported frame after it
			const FCurveSample IncomingAtLast = SampleCurve<ValueStructType>(InOutChannel, Last, SlopeTicks);
			const auto SampleIncoming = [&InOutChannel, &IncomingAtLast, &Settings, Start, Last, SlopeTicks](FFrameNumber Time)
			{
				if (Time > Last)
				{
					FCurveSample Held;
					Held.Value = IncomingAtLast.Value;
					Held.LeftValue = IncomingAtLast.Value;
					return Held;
				}
				FCurveSample Sample = SampleCurve<ValueStructType>(InOutChannel, Time, SlopeTicks);
				if (Time == Last)
				{
					Sample.LeaveSlope = 0.0;
				}
				// With Additive, Incoming adds no slope on the arrive side of the range start
				if (Settings.bAdditive && Time == Start)
				{
					Sample.ArriveSlope = 0.0;
				}
				return Sample;
			};

			const double IncomingAtStart = SampleIncoming(Start).Value;
			const double Turns = !Settings.bAdditive && Settings.bRotation ? 360.0 * FMath::RoundToDouble((SampleCurrent(Start).Value - IncomingAtStart) / 360.0) : 0.0;
			const auto Blend = [&Settings, IncomingAtStart, Turns](const FCurveSample& CurrentSample, const FCurveSample& IncomingSample)
			{
				const double Weight = Settings.Weight;
				FCurveSample Blended;
				if (Settings.bAdditive)
				{
					Blended.Value = CurrentSample.Value + Weight * (IncomingSample.Value - IncomingAtStart);
					Blended.ArriveSlope = CurrentSample.ArriveSlope + Weight * IncomingSample.ArriveSlope;
					Blended.LeaveSlope = CurrentSample.LeaveSlope + Weight * IncomingSample.LeaveSlope;
				}
				else
				{
					Blended.Value = CurrentSample.Value + (IncomingSample.Value + Turns - CurrentSample.Value) * Weight;
					Blended.ArriveSlope = CurrentSample.ArriveSlope + (IncomingSample.ArriveSlope - CurrentSample.ArriveSlope) * Weight;
					Blended.LeaveSlope = CurrentSample.LeaveSlope + (IncomingSample.LeaveSlope - CurrentSample.LeaveSlope) * Weight;
				}
				return Blended;
			};
			const auto GetInterpMode = [&Current, &InOutChannel, &Settings, Last](FFrameNumber Time) -> ERichCurveInterpMode
			{
				const ESegmentShape CurrentShape = GetSegmentShape(Current, Time, Settings.bLinearCubicInterpolation);
				const ESegmentShape IncomingShape = Time >= Last ? ESegmentShape::Constant : GetSegmentShape(InOutChannel, Time, Settings.bLinearCubicInterpolation);
				if (CurrentShape == ESegmentShape::Constant && IncomingShape == ESegmentShape::Constant)
				{
					return RCIM_Constant;
				}
				return CurrentShape != ESegmentShape::Cubic && IncomingShape != ESegmentShape::Cubic ? RCIM_Linear : RCIM_Cubic;
			};
			const auto MakeKey = [](const FCurveSample& Sample, ERichCurveInterpMode InterpMode)
			{
				ValueStructType Key;
				Key.Value = static_cast<CurveValueType>(Sample.Value);
				Key.InterpMode = InterpMode;
				Key.TangentMode = FMath::IsNearlyEqual(Sample.ArriveSlope, Sample.LeaveSlope) ? RCTM_User : RCTM_Break;
				Key.Tangent.TangentWeightMode = RCTWM_WeightedNone;
				Key.Tangent.ArriveTangent = static_cast<float>(Sample.ArriveSlope);
				Key.Tangent.LeaveTangent = static_cast<float>(Sample.LeaveSlope);
				return Key;
			};

			TArray<FFrameNumber> NewTimes;
			TArray<ValueStructType> NewValues;
			for (int32 Index = 0; Index < KeyTimes.Num(); ++Index)
			{
				const FFrameNumber Time = KeyTimes[Index];
				const FFrameNumber Next = KeyTimes.IsValidIndex(Index + 1) ? KeyTimes[Index + 1] : End;
				const ERichCurveInterpMode InterpMode = GetInterpMode(Time);
				NewTimes.Add(Time);
				NewValues.Add(MakeKey(Blend(SampleCurrent(Time), SampleIncoming(Time)), InterpMode));
				if (InterpMode == RCIM_Constant)
				{
					continue;
				}
				// Where either curve steps at Next, a Constant key one tick before it holds the blend
				const FCurveSample CurrentAtNext = SampleCurrent(Next);
				bool bSteps = !FMath::IsNearlyEqual(CurrentAtNext.LeftValue, CurrentAtNext.Value, static_cast<double>(UE_KINDA_SMALL_NUMBER));
				if (!bSteps && Next <= Last)
				{
					const FCurveSample IncomingAtNext = SampleIncoming(Next);
					bSteps = !FMath::IsNearlyEqual(IncomingAtNext.LeftValue, IncomingAtNext.Value, static_cast<double>(UE_KINDA_SMALL_NUMBER));
				}
				if (!bSteps)
				{
					continue;
				}
				if (Next - 1 > Time)
				{
					FCurveSample Held = Blend(SampleCurrent(Next - 1), SampleIncoming(Next - 1));
					Held.LeaveSlope = Held.ArriveSlope;
					NewTimes.Add(Next - 1);
					NewValues.Add(MakeKey(Held, RCIM_Constant));
				}
				else
				{
					NewValues.Last().InterpMode = RCIM_Constant;
				}
			}

			TMovieSceneChannelData<ValueStructType> Data = InOutChannel.GetData();
			RemoveKeysInRange(InOutChannel, Data, Start, End);
			AddKeys(Data, NewTimes, NewValues);
		}

		/** True for extrapolations that repeat a curve's keys. */
		bool IsCyclingExtrapolation(ERichCurveExtrapolation Extrapolation)
		{
			return Extrapolation == RCCE_None || Extrapolation == RCCE_Cycle || Extrapolation == RCCE_CycleWithOffset || Extrapolation == RCCE_Oscillate;
		}

		/** The extrapolation of a sum of channels on one side: the one they share (for cycles, over the same first and last key times), else Constant. */
		ERichCurveExtrapolation GetSumExtrapolation(TConstArrayView<const FUSDAnimChannel*> Channels, bool bPre)
		{
			// Keyless terms are constant and don't change the sum's extrapolation
			const FUSDAnimChannel* const* FirstKeyed = Channels.FindByPredicate([](const FUSDAnimChannel* Channel) { return Channel->NumKeys() > 0; });
			const FUSDAnimChannel& First = FirstKeyed ? **FirstKeyed : *Channels[0];
			const ERichCurveExtrapolation Extrapolation = bPre ? First.PreInfinityExtrap : First.PostInfinityExtrap;
			for (const FUSDAnimChannel* Channel : Channels)
			{
				if (Channel->NumKeys() == 0)
				{
					continue;
				}
				if ((bPre ? Channel->PreInfinityExtrap : Channel->PostInfinityExtrap) != Extrapolation)
				{
					return RCCE_Constant;
				}
				const bool bSameKeyRange = !Channel->Times.IsEmpty() && !First.Times.IsEmpty() && Channel->Times[0] == First.Times[0] && Channel->Times.Last() == First.Times.Last();
				if (IsCyclingExtrapolation(Extrapolation) && !bSameKeyRange)
				{
					return RCCE_Constant;
				}
			}
			return Extrapolation;
		}

		/** Multiplies a channel's values and tangents by Scale and adds Offset to its values and default, except at kept key times. */
		void ScaleChannel(FUSDAnimChannel& Channel, double Scale, double Offset, TFunctionRef<bool(int32)> IsKept)
		{
			const bool bHasTangents = HasTangents(Channel);
			for (int32 Index = 0; Index < Channel.NumKeys(); ++Index)
			{
				if (IsKept(Channel.Times[Index]))
				{
					continue;
				}
				Channel.Values[Index] = Channel.Values[Index] * Scale + Offset;
				if (bHasTangents)
				{
					Channel.ArriveTangents[Index] = static_cast<float>(Channel.ArriveTangents[Index] * Scale);
					Channel.LeaveTangents[Index] = static_cast<float>(Channel.LeaveTangents[Index] * Scale);
				}
			}
			if (Channel.bHasDefaultValue)
			{
				Channel.DefaultValue = Channel.DefaultValue * Scale + Offset;
			}
		}

		/**
		 * Writes Out as the sum of Coefficients[j] * Terms[j] plus Offset, keyed at the terms' key times with each side's slope. Own is the channel Out
		 * replaces: a kept key time takes its sample, and its key times that are kept are key times too.
		 */
		void SumChannels(TConstArrayView<const FUSDAnimChannel*> Terms, TConstArrayView<double> Coefficients, double Offset, const FUSDAnimChannel& Own,
			FFrameRate TickResolution, bool bLinearCubicInterpolation, TFunctionRef<bool(int32)> IsKept, FUSDAnimChannel& Out)
		{
			// Weighted segments evaluate with the channels' tick resolution
			TArray<FMovieSceneDoubleChannel> Curves;
			Curves.SetNum(Terms.Num());
			for (int32 Index = 0; Index < Terms.Num(); ++Index)
			{
				Curves[Index].SetTickResolution(TickResolution);
				CopyToChannel(*Terms[Index], Curves[Index]);
			}
			FMovieSceneDoubleChannel OwnCurve;
			OwnCurve.SetTickResolution(TickResolution);
			CopyToChannel(Own, OwnCurve);
			const int32 SlopeTicks = FMath::Max(1, TickResolution.AsFrameNumber(0.001).Value);

			int32 FirstKey = TNumericLimits<int32>::Max();
			int32 LastKey = TNumericLimits<int32>::Lowest();
			for (const FUSDAnimChannel* Term : Terms)
			{
				if (Term->NumKeys() > 0)
				{
					FirstKey = FMath::Min(FirstKey, Term->Times[0]);
					LastKey = FMath::Max(LastKey, Term->Times.Last());
				}
			}
			TArray<FFrameNumber> KeyTimes;
			if (FirstKey <= LastKey)
			{
				for (const FMovieSceneDoubleChannel& Curve : Curves)
				{
					GatherKeyTimes(Curve, FFrameNumber(FirstKey), FFrameNumber(LastKey) + 1, KeyTimes);
				}
			}
			for (const int32 Time : Own.Times)
			{
				if (IsKept(Time))
				{
					KeyTimes.Add(FFrameNumber(Time));
				}
			}
			KeyTimes.Sort();
			KeyTimes.SetNum(Algo::Unique(KeyTimes));

			const auto SampleSum = [&Curves, Coefficients, Offset, SlopeTicks](FFrameNumber Time)
			{
				FCurveSample Sum;
				Sum.Value = Offset;
				Sum.LeftValue = Offset;
				for (int32 Index = 0; Index < Curves.Num(); ++Index)
				{
					const FCurveSample Sample = SampleCurve<FMovieSceneDoubleValue>(Curves[Index], Time, SlopeTicks);
					Sum.Value += Coefficients[Index] * Sample.Value;
					Sum.LeftValue += Coefficients[Index] * Sample.LeftValue;
					Sum.ArriveSlope += Coefficients[Index] * Sample.ArriveSlope;
					Sum.LeaveSlope += Coefficients[Index] * Sample.LeaveSlope;
				}
				return Sum;
			};
			const auto SampleAt = [&SampleSum, &OwnCurve, &IsKept, SlopeTicks](FFrameNumber Time)
			{
				return IsKept(Time.Value) ? SampleCurve<FMovieSceneDoubleValue>(OwnCurve, Time, SlopeTicks) : SampleSum(Time);
			};
			const auto GetInterpMode = [&Curves, &OwnCurve, &IsKept, bLinearCubicInterpolation](FFrameNumber Time) -> ERichCurveInterpMode
			{
				bool bAllConstant = true;
				bool bAnyCubic = false;
				const auto AddShape = [&bAllConstant, &bAnyCubic](ESegmentShape Shape)
				{
					bAllConstant &= Shape == ESegmentShape::Constant;
					bAnyCubic |= Shape == ESegmentShape::Cubic;
				};
				if (IsKept(Time.Value))
				{
					AddShape(GetSegmentShape(OwnCurve, Time, bLinearCubicInterpolation));
				}
				else
				{
					for (const FMovieSceneDoubleChannel& Curve : Curves)
					{
						AddShape(GetSegmentShape(Curve, Time, bLinearCubicInterpolation));
					}
				}
				return bAllConstant ? RCIM_Constant : (bAnyCubic ? RCIM_Cubic : RCIM_Linear);
			};
			const auto StepsAt = [&Curves, &OwnCurve, &IsKept, SlopeTicks](FFrameNumber Time)
			{
				const auto Steps = [Time, SlopeTicks](const FMovieSceneDoubleChannel& Curve)
				{
					const FCurveSample Sample = SampleCurve<FMovieSceneDoubleValue>(Curve, Time, SlopeTicks);
					return !FMath::IsNearlyEqual(Sample.LeftValue, Sample.Value, static_cast<double>(UE_KINDA_SMALL_NUMBER));
				};
				return IsKept(Time.Value) ? Steps(OwnCurve) : Curves.ContainsByPredicate(Steps);
			};

			Out.Name = Own.Name;
			Out.Type = Own.Type;
			Out.Times.Reset();
			Out.Values.Reset();
			Out.InterpModes.Reset();
			Out.TangentModes.Reset();
			Out.TangentWeightModes.Reset();
			Out.ArriveTangents.Reset();
			Out.LeaveTangents.Reset();
			Out.ArriveTangentWeights.Reset();
			Out.LeaveTangentWeights.Reset();
			const auto AddKey = [&Out](FFrameNumber Time, const FCurveSample& Sample, ERichCurveInterpMode InterpMode)
			{
				Out.Times.Add(Time.Value);
				Out.Values.Add(Sample.Value);
				Out.InterpModes.Add(static_cast<uint8>(InterpMode));
				Out.TangentModes.Add(static_cast<uint8>(FMath::IsNearlyEqual(Sample.ArriveSlope, Sample.LeaveSlope) ? RCTM_User : RCTM_Break));
				Out.TangentWeightModes.Add(static_cast<uint8>(RCTWM_WeightedNone));
				Out.ArriveTangents.Add(static_cast<float>(Sample.ArriveSlope));
				Out.LeaveTangents.Add(static_cast<float>(Sample.LeaveSlope));
				Out.ArriveTangentWeights.Add(0.0f);
				Out.LeaveTangentWeights.Add(0.0f);
			};
			for (int32 Index = 0; Index < KeyTimes.Num(); ++Index)
			{
				const FFrameNumber Time = KeyTimes[Index];
				const ERichCurveInterpMode InterpMode = GetInterpMode(Time);
				AddKey(Time, SampleAt(Time), InterpMode);
				if (InterpMode == RCIM_Constant || !KeyTimes.IsValidIndex(Index + 1))
				{
					continue;
				}
				// Where a curve steps at the next key, a Constant key one tick before it holds the sum
				const FFrameNumber Next = KeyTimes[Index + 1];
				if (!StepsAt(Next))
				{
					continue;
				}
				if (Next - 1 > Time)
				{
					FCurveSample Held = SampleAt(Next - 1);
					Held.LeaveSlope = Held.ArriveSlope;
					AddKey(Next - 1, Held, RCIM_Constant);
				}
				else
				{
					Out.InterpModes.Last() = static_cast<uint8>(RCIM_Constant);
				}
			}

			bool bAnyDefault = false;
			double Default = Offset;
			for (int32 Index = 0; Index < Terms.Num(); ++Index)
			{
				bAnyDefault |= Terms[Index]->bHasDefaultValue;
				Default += Terms[Index]->bHasDefaultValue ? Coefficients[Index] * Terms[Index]->DefaultValue : 0.0;
			}
			Out.bHasDefaultValue = bAnyDefault;
			Out.DefaultValue = bAnyDefault ? Default : 0.0;
			Out.PreInfinityExtrap = GetSumExtrapolation(Terms, true);
			Out.PostInfinityExtrap = GetSumExtrapolation(Terms, false);
		}
	}

	void CopyFromChannel(const FMovieSceneFloatChannel& Channel, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Type = EUSDAnimChannelType::Float;
		ChannelUtilsPrivate::CopyFromCurve<FMovieSceneFloatValue>(Channel, OutChannel);
	}

	void CopyFromChannel(const FMovieSceneDoubleChannel& Channel, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Type = EUSDAnimChannelType::Double;
		ChannelUtilsPrivate::CopyFromCurve<FMovieSceneDoubleValue>(Channel, OutChannel);
	}

	void CopyFromChannel(const FMovieSceneBoolChannel& Channel, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Type = EUSDAnimChannelType::Bool;
		ChannelUtilsPrivate::CopyFromDiscrete<bool>(Channel, OutChannel);
	}

	void CopyFromChannel(const FMovieSceneByteChannel& Channel, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Type = EUSDAnimChannelType::Byte;
		ChannelUtilsPrivate::CopyFromDiscrete<uint8>(Channel, OutChannel);
	}

	void CopyFromChannel(const FMovieSceneIntegerChannel& Channel, FUSDAnimChannel& OutChannel)
	{
		OutChannel.Type = EUSDAnimChannelType::Integer;
		ChannelUtilsPrivate::CopyFromDiscrete<int32>(Channel, OutChannel);
	}

	void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, int32 TickOffset)
	{
		ChannelUtilsPrivate::CopyToCurve<FMovieSceneFloatValue>(Channel, OutChannel, TickOffset);
	}

	void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, int32 TickOffset)
	{
		ChannelUtilsPrivate::CopyToCurve<FMovieSceneDoubleValue>(Channel, OutChannel, TickOffset);
	}

	void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, int32 TickOffset)
	{
		ChannelUtilsPrivate::CopyToDiscrete<bool>(Channel, OutChannel, TickOffset);
	}

	void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, int32 TickOffset)
	{
		ChannelUtilsPrivate::CopyToDiscrete<uint8>(Channel, OutChannel, TickOffset);
	}

	void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, int32 TickOffset)
	{
		ChannelUtilsPrivate::CopyToDiscrete<int32>(Channel, OutChannel, TickOffset);
	}

	FImportTimes FImportTimes::Make(FFrameRate FileTickResolution, FFrameRate FileDisplayRate, int32 ExportStart, int32 ExportEnd,
		FFrameRate TargetTickResolution, FFrameRate TargetDisplayRate, FFrameNumber Start)
	{
		FImportTimes Times;
		Times.FileTickResolution = FileTickResolution;
		Times.TargetTickResolution = TargetTickResolution;
		Times.FileStart = ExportStart;
		Times.FileEnd = FMath::Max(ExportStart, ExportEnd);
		const int32 FileFrameTicks = FMath::Max(1, FFrameRate::TransformTime(FFrameTime(1), FileDisplayRate, FileTickResolution).RoundToFrame().Value);
		const int32 TargetFrameTicks = FMath::Max(1, FFrameRate::TransformTime(FFrameTime(1), TargetDisplayRate, TargetTickResolution).RoundToFrame().Value);
		Times.FileLength = FMath::Max(0, ExportEnd - ExportStart) + FileFrameTicks;
		Times.Start = Start;
		Times.Length = FFrameRate::TransformTime(FFrameTime(Times.FileLength), FileTickResolution, TargetTickResolution).RoundToFrame();
		Times.FileSlopeTicks = FMath::Max(1, FileFrameTicks / 4);
		Times.TargetSlopeTicks = FMath::Max(1, TargetFrameTicks / 4);
		return Times;
	}

	FImportTimes FImportTimes::MakeFitted(FFrameRate FileTickResolution, FFrameRate FileDisplayRate, int32 SourceStart, int32 SourceEnd,
		FFrameRate TargetTickResolution, FFrameRate TargetDisplayRate, FFrameNumber Start, FFrameNumber FitEnd)
	{
		FImportTimes Times = Make(FileTickResolution, FileDisplayRate, SourceStart, SourceEnd, TargetTickResolution, TargetDisplayRate, Start);
		if (SourceEnd <= SourceStart || FitEnd <= Start)
		{
			return Times;
		}
		const double FileSeconds = (SourceEnd - SourceStart) / FileTickResolution.AsDecimal();
		const double TargetSeconds = (FitEnd - Start).Value / TargetTickResolution.AsDecimal();
		Times.Scale = TargetSeconds / FileSeconds;
		Times.bFitted = true;
		const int32 TargetFrameTicks = FMath::Max(1, FFrameRate::TransformTime(FFrameTime(1), TargetDisplayRate, TargetTickResolution).RoundToFrame().Value);
		Times.Length = FitEnd + TargetFrameTicks - Start;
		return Times;
	}

	FFrameNumber FImportTimes::ToTarget(int32 FileTicks) const
	{
		if (Scale == 1.0)
		{
			return Start + FFrameRate::TransformTime(FFrameTime(FileTicks - FileStart), FileTickResolution, TargetTickResolution).RoundToFrame();
		}
		return Start + FFrameTime::FromDecimal((FileTicks - FileStart) * Scale * TargetTickResolution.AsDecimal() / FileTickResolution.AsDecimal()).RoundToFrame();
	}

	double FImportTimes::ToTargetTicks(double FileTicks) const
	{
		return static_cast<double>(Start.Value) + (FileTicks - FileStart) * Scale * TargetTickResolution.AsDecimal() / FileTickResolution.AsDecimal();
	}

	FFrameNumber FImportTimes::ToTargetDuration(int32 FileTicks) const
	{
		if (Scale == 1.0)
		{
			return FFrameRate::TransformTime(FFrameTime(FileTicks), FileTickResolution, TargetTickResolution).RoundToFrame();
		}
		return FFrameTime::FromDecimal(FileTicks * Scale * TargetTickResolution.AsDecimal() / FileTickResolution.AsDecimal()).RoundToFrame();
	}

	double FImportTimes::GetTangentScale() const
	{
		return FileTickResolution.AsDecimal() / (TargetTickResolution.AsDecimal() * Scale);
	}

	float FImportTimes::ScaleWeight(float Weight, float Tangent) const
	{
		if (Scale == 1.0)
		{
			return Weight;
		}
		// The handle's time part, in seconds, scales and its value part doesn't
		const double Angle = FMath::Atan(static_cast<double>(Tangent) * FileTickResolution.AsDecimal());
		const double Cos = FMath::Cos(Angle);
		const double Sin = FMath::Sin(Angle);
		return static_cast<float>(Weight * FMath::Sqrt(Scale * Scale * Cos * Cos + Sin * Sin));
	}

	bool FImportTimes::IsInRange(int32 FileTicks) const
	{
		return FileTicks >= FileStart && FileTicks < FileStart + FileLength;
	}

	bool FImportTimes::IsKeptByFit(FFrameNumber Time) const
	{
		return !bFitted || (Time >= Start && Time < Start + Length);
	}

	int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceCurveKeys<FMovieSceneFloatValue>(Channel, OutChannel, Times);
	}

	int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceCurveKeys<FMovieSceneDoubleValue>(Channel, OutChannel, Times);
	}

	int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceDiscreteKeys<bool>(Channel, OutChannel, Times);
	}

	int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceDiscreteKeys<uint8>(Channel, OutChannel, Times);
	}

	int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceDiscreteKeys<int32>(Channel, OutChannel, Times);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertCurveKeys<FMovieSceneFloatValue>(Channel, OutChannel, Times);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertCurveKeys<FMovieSceneDoubleValue>(Channel, OutChannel, Times);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertDiscreteKeys<bool>(Channel, OutChannel, Times, false);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertDiscreteKeys<uint8>(Channel, OutChannel, Times, false);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertDiscreteKeys<int32>(Channel, OutChannel, Times, false);
	}

	int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneConstraintChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::InsertDiscreteKeys<bool>(Channel, OutChannel, Times, true);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times, bool* bOutWritten)
	{
		return ChannelUtilsPrivate::ReplaceRangeCurveKeys<FMovieSceneFloatValue>(Channel, OutChannel, Times, bOutWritten);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times, bool* bOutWritten)
	{
		return ChannelUtilsPrivate::ReplaceRangeCurveKeys<FMovieSceneDoubleValue>(Channel, OutChannel, Times, bOutWritten);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceRangeDiscreteKeys<bool>(Channel, OutChannel, Times, false);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceRangeDiscreteKeys<uint8>(Channel, OutChannel, Times, false);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceRangeDiscreteKeys<int32>(Channel, OutChannel, Times, false);
	}

	int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneConstraintChannel& OutChannel, const FImportTimes& Times)
	{
		return ChannelUtilsPrivate::ReplaceRangeDiscreteKeys<bool>(Channel, OutChannel, Times, true);
	}

	void PrepareReplaceRange(FMovieSceneFloatChannel& Channel, const FImportTimes& Times)
	{
		ChannelUtilsPrivate::PrepareRange<FMovieSceneFloatValue>(Channel, Times);
	}

	void PrepareReplaceRange(FMovieSceneDoubleChannel& Channel, const FImportTimes& Times)
	{
		ChannelUtilsPrivate::PrepareRange<FMovieSceneDoubleValue>(Channel, Times);
	}

	void AddInsertEndKey(FMovieSceneFloatChannel& Channel, const FImportTimes& Times)
	{
		ChannelUtilsPrivate::AddEndKeyBeforeShift<FMovieSceneFloatValue>(Channel, Times);
	}

	void AddInsertEndKey(FMovieSceneDoubleChannel& Channel, const FImportTimes& Times)
	{
		ChannelUtilsPrivate::AddEndKeyBeforeShift<FMovieSceneDoubleValue>(Channel, Times);
	}

	void BlendRangeKeys(const FUSDAnimChannel& Current, FMovieSceneFloatChannel& InOutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
	{
		ChannelUtilsPrivate::BlendCurveKeys<FMovieSceneFloatValue>(Current, InOutChannel, Times, Settings);
	}

	void BlendRangeKeys(const FUSDAnimChannel& Current, FMovieSceneDoubleChannel& InOutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
	{
		ChannelUtilsPrivate::BlendCurveKeys<FMovieSceneDoubleValue>(Current, InOutChannel, Times, Settings);
	}

	int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
	{
		return !Settings.bAdditive && Settings.Weight > 0.0 ? ReplaceRangeKeys(Channel, OutChannel, Times) : 0;
	}

	int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
	{
		return !Settings.bAdditive && Settings.Weight > 0.0 ? ReplaceRangeKeys(Channel, OutChannel, Times) : 0;
	}

	int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings)
	{
		return !Settings.bAdditive && Settings.Weight > 0.0 ? ReplaceRangeKeys(Channel, OutChannel, Times) : 0;
	}

	void MoveLocationChannels(TConstArrayView<const FUSDAnimChannel*> In, const FQuat& Rotation, const FVector& Translation, FFrameRate TickResolution,
		bool bLinearCubicInterpolation, TFunctionRef<bool(int32)> IsKept, TArrayView<FUSDAnimChannel> Out)
	{
		if (!ensure(In.Num() == 3 && Out.Num() == 3))
		{
			return;
		}
		// Where the rotation takes each axis: Out[Axis] has In[Term] times Columns[Term][Axis]
		const FVector Columns[3] = { Rotation.RotateVector(FVector::XAxisVector), Rotation.RotateVector(FVector::YAxisVector), Rotation.RotateVector(FVector::ZAxisVector) };
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			TArray<const FUSDAnimChannel*, TInlineAllocator<3>> Terms;
			TArray<double, TInlineAllocator<3>> Coefficients;
			for (int32 Term = 0; Term < 3; ++Term)
			{
				const double Coefficient = Columns[Term][Axis];
				if (FMath::Abs(Coefficient) > 1.e-9)
				{
					Terms.Add(In[Term]);
					Coefficients.Add(Coefficient);
				}
			}
			if (Terms.Num() == 1 && Terms[0] == In[Axis])
			{
				Out[Axis] = *In[Axis];
				ChannelUtilsPrivate::ScaleChannel(Out[Axis], Coefficients[0], Translation[Axis], IsKept);
			}
			else
			{
				ChannelUtilsPrivate::SumChannels(Terms, Coefficients, Translation[Axis], *In[Axis], TickResolution, bLinearCubicInterpolation, IsKept, Out[Axis]);
			}
		}
	}

	void OffsetChannel(FUSDAnimChannel& Channel, double Offset, TFunctionRef<bool(int32)> IsKept)
	{
		ChannelUtilsPrivate::ScaleChannel(Channel, 1.0, Offset, IsKept);
	}

	void ShiftChannelKeys(FMovieSceneChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		if (Delta == 0)
		{
			return;
		}
		TArray<FFrameNumber> KeyTimes;
		TArray<FKeyHandle> KeyHandles;
		Channel.GetKeys(TRange<FFrameNumber>::AtLeast(Time), &KeyTimes, &KeyHandles);
		for (FFrameNumber& KeyTime : KeyTimes)
		{
			KeyTime += Delta;
		}
		Channel.SetKeyTimes(KeyHandles, KeyTimes);
	}

	void ShiftChannelKeys(FMovieSceneFloatChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		TMovieSceneChannelData<FMovieSceneFloatValue> Data = Channel.GetData();
		ChannelUtilsPrivate::ShiftKeyTimes(Data, Time, Delta);
	}

	void ShiftChannelKeys(FMovieSceneDoubleChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		TMovieSceneChannelData<FMovieSceneDoubleValue> Data = Channel.GetData();
		ChannelUtilsPrivate::ShiftKeyTimes(Data, Time, Delta);
	}

	void ShiftChannelKeys(FMovieSceneBoolChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		TMovieSceneChannelData<bool> Data = Channel.GetData();
		ChannelUtilsPrivate::ShiftKeyTimes(Data, Time, Delta);
	}

	void ShiftChannelKeys(FMovieSceneByteChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		TMovieSceneChannelData<uint8> Data = Channel.GetData();
		ChannelUtilsPrivate::ShiftKeyTimes(Data, Time, Delta);
	}

	void ShiftChannelKeys(FMovieSceneIntegerChannel& Channel, FFrameNumber Time, FFrameNumber Delta)
	{
		TMovieSceneChannelData<int32> Data = Channel.GetData();
		ChannelUtilsPrivate::ShiftKeyTimes(Data, Time, Delta);
	}

	FTransform SplitWithScaleSigns(const FMatrix& Matrix, const FVector& Signs)
	{
		FMatrix Rotation = Matrix;
		const FVector Scale = Rotation.ExtractScaling(UE_SMALL_NUMBER);
		if (Scale.GetMin() <= UE_SMALL_NUMBER)
		{
			return FTransform(Matrix);
		}
		FVector SignPattern = Signs.GetSignVector();
		if (Matrix.Determinant() * SignPattern.X * SignPattern.Y * SignPattern.Z < 0.0)
		{
			SignPattern.X = -SignPattern.X;
		}
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			if (SignPattern[Axis] < 0.0)
			{
				Rotation.SetAxis(Axis, -Rotation.GetScaledAxis(static_cast<EAxis::Type>(Axis + 1)));
			}
		}
		return FTransform(FQuat(Rotation).GetNormalized(), Matrix.GetOrigin(), Scale * SignPattern);
	}
}
