// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Math/MathFwd.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameRate.h"
#include "Templates/Function.h"

struct FMovieSceneBoolChannel;
struct FMovieSceneByteChannel;
struct FMovieSceneChannel;
struct FMovieSceneConstraintChannel;
struct FMovieSceneDoubleChannel;
struct FMovieSceneFloatChannel;
struct FMovieSceneIntegerChannel;
struct FUSDAnimChannel;

#define UE_API SEQUENCERANIMUSDCODEC_API

/**
 * Copies keys, defaults and extrapolation between Sequencer channels and FUSDAnimChannel; channel names are left alone.
 * They touch no UObjects, so they can run in a ParallelFor once the owning sections have been modified on the game thread.
 */
namespace UE::SequencerAnimUSD
{
	UE_API void CopyFromChannel(const FMovieSceneFloatChannel& Channel, FUSDAnimChannel& OutChannel);
	UE_API void CopyFromChannel(const FMovieSceneDoubleChannel& Channel, FUSDAnimChannel& OutChannel);
	UE_API void CopyFromChannel(const FMovieSceneBoolChannel& Channel, FUSDAnimChannel& OutChannel);
	UE_API void CopyFromChannel(const FMovieSceneByteChannel& Channel, FUSDAnimChannel& OutChannel);
	UE_API void CopyFromChannel(const FMovieSceneIntegerChannel& Channel, FUSDAnimChannel& OutChannel);

	/** Replaces the channel's keys with Set(), so tangents are kept as they are; TickOffset is added to every key time. */
	UE_API void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, int32 TickOffset = 0);
	UE_API void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, int32 TickOffset = 0);
	UE_API void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, int32 TickOffset = 0);
	UE_API void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, int32 TickOffset = 0);
	UE_API void CopyToChannel(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, int32 TickOffset = 0);

	/** Where an import puts file times: the file's export start goes to Start, and its export range lasts Length target ticks. */
	struct FImportTimes
	{
		FFrameRate FileTickResolution;
		FFrameRate TargetTickResolution;

		/** Export start, in file ticks. */
		int32 FileStart = 0;

		/** Last exported frame, in file ticks. */
		int32 FileEnd = 0;

		/** Export range in file ticks: from the first exported frame to the end of the last one. */
		int32 FileLength = 0;

		/** Target tick of the file's export start. */
		FFrameNumber Start;

		/** The export range in target ticks; Insert moves keys at or after Start later by this much. */
		FFrameNumber Length;

		/** Ticks between the samples that give a boundary key its tangent, in file and target ticks. */
		int32 FileSlopeTicks = 1;
		int32 TargetSlopeTicks = 1;

		/** Fit's time scale, target seconds per file second; 1 without Fit. */
		double Scale = 1.0;

		/** Set by MakeFitted when it scales, including a Scale of exactly 1 with a fitted Length. */
		bool bFitted = false;

		/** Created sections take only the range's keys, with boundary keys at its ends. */
		bool bClipToRange = false;

		/** ExportStart and ExportEnd are the first and last frames that import, in file ticks: the export range or a source range. */
		[[nodiscard]] UE_API static FImportTimes Make(FFrameRate FileTickResolution, FFrameRate FileDisplayRate, int32 ExportStart, int32 ExportEnd,
			FFrameRate TargetTickResolution, FFrameRate TargetDisplayRate, FFrameNumber Start);

		/** As Make, scaled so SourceStart lands on Start and SourceEnd on FitEnd; Length runs to the end of FitEnd's frame. Unscaled when either range is empty. */
		[[nodiscard]] UE_API static FImportTimes MakeFitted(FFrameRate FileTickResolution, FFrameRate FileDisplayRate, int32 SourceStart, int32 SourceEnd,
			FFrameRate TargetTickResolution, FFrameRate TargetDisplayRate, FFrameNumber Start, FFrameNumber FitEnd);

		/** The target time of a file time, in ticks. */
		UE_API FFrameNumber ToTarget(int32 FileTicks) const;

		/** The target time of a file time, in fractional ticks. */
		UE_API double ToTargetTicks(double FileTicks) const;

		/** A file duration in target ticks. */
		UE_API FFrameNumber ToTargetDuration(int32 FileTicks) const;

		/** Scale that turns a tangent in value per file tick into value per target tick. */
		UE_API double GetTangentScale() const;

		/** A tangent weight under Scale; Tangent is the side's slope in value per file tick. */
		UE_API float ScaleWeight(float Weight, float Tangent) const;

		/** True for file times in the export range. */
		UE_API bool IsInRange(int32 FileTicks) const;

		/** False for a target time that Fit puts outside [Start, Start + Length); always true without Fit. */
		UE_API bool IsKeptByFit(FFrameNumber Time) const;
	};

	/**
	 * Replaces the channel with every key of the file channel at its target time, and its default and extrapolation; keys
	 * keep their tangents and modes. Returns the number of keys left out because an earlier key has the same target time.
	 */
	UE_API int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times);

	/**
	 * Inserts the file channel's export range at Times.Start. The channel's keys at or after Start move later by Length,
	 * keeping their tangents, and the file's keys in its export range go into the gap. Boundary keys keep the value the file
	 * has at its export start, at Start, and the value the channel had at Start, at Start + Length, unless keys are already
	 * there; curves also keep the file's value at its last exported frame. The channel keeps its default and extrapolation.
	 * Returns the number of file keys left out because another key has the same target time.
	 */
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times);

	/** As above, for a constraint's active channel: a time without a value is inactive. */
	UE_API int32 InsertChannelKeys(const FUSDAnimChannel& Channel, FMovieSceneConstraintChannel& OutChannel, const FImportTimes& Times);

	/**
	 * Writes the file channel's export range and Insert's boundary keys over [Times.Start, Times.Start + Times.Length) without moving anything, and
	 * keys the channel's prior value (curves: and slope) at the range end where it has one. Returns the file keys left out as same-time duplicates.
	 * bOutWritten, when given, says whether it wrote anything. A file channel with only a default that matches the channel's value at the range
	 * start writes nothing, unless the channel has keys in the range: those are replaced by the default.
	 */
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneFloatChannel& OutChannel, const FImportTimes& Times, bool* bOutWritten = nullptr);
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneDoubleChannel& OutChannel, const FImportTimes& Times, bool* bOutWritten = nullptr);
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times);
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times);

	/** As above, for a constraint's active channel: a time without a value is inactive. */
	UE_API int32 ReplaceRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneConstraintChannel& OutChannel, const FImportTimes& Times);

	/** How a blending merge combines the target's curve (Current) with what the import wrote over the range (Incoming). */
	struct FBlendSettings
	{
		/** Current + Incoming's change from the range start * Weight; otherwise Current + (Incoming - Current) * Weight. */
		bool bAdditive = false;
		double Weight = 1.0;

		/** A rotation in degrees: Replace first moves Incoming by whole turns to within 180 degrees of Current at the range start. */
		bool bRotation = false;

		/** Sequencer.LinearCubicInterpolation: a Linear key followed by a Cubic key evaluates as cubic. */
		bool bLinearCubicInterpolation = true;
	};

	/**
	 * Blends the channel over [Times.Start, Times.Start + Times.Length): Current is its keys from before the import, Incoming the channel as the
	 * import wrote it, held at its value at the last exported frame after it. Keys outside the range stay; a Current with no keys and no default
	 * leaves the channel as it is.
	 */
	UE_API void BlendRangeKeys(const FUSDAnimChannel& Current, FMovieSceneFloatChannel& InOutChannel, const FImportTimes& Times, const FBlendSettings& Settings);
	UE_API void BlendRangeKeys(const FUSDAnimChannel& Current, FMovieSceneDoubleChannel& InOutChannel, const FImportTimes& Times, const FBlendSettings& Settings);

	/**
	 * A blending merge on a bool, byte or integer channel: Replace above weight 0 writes the range as ReplaceRangeKeys does; Additive, and
	 * weights at or below 0, leave the channel. Returns the file keys left out as same-time duplicates.
	 */
	UE_API int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneBoolChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings);
	UE_API int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneByteChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings);
	UE_API int32 BlendDiscreteRangeKeys(const FUSDAnimChannel& Channel, FMovieSceneIntegerChannel& OutChannel, const FImportTimes& Times, const FBlendSettings& Settings);

	/**
	 * Writes the three location channels of a control (X, Y, Z) moved by a rigid transform: Out[i] = sum over j of Rotation(i, j) * In[j], plus
	 * Translation[i]. Keys at times IsKept returns true for keep In[i]'s own value and slopes there. TickResolution is the channels' (file) resolution.
	 */
	UE_API void MoveLocationChannels(TConstArrayView<const FUSDAnimChannel*> In, const FQuat& Rotation, const FVector& Translation, FFrameRate TickResolution,
		bool bLinearCubicInterpolation, TFunctionRef<bool(int32)> IsKept, TArrayView<FUSDAnimChannel> Out);

	/** Adds Offset to every key value and to the default of a curve channel, except at key times IsKept returns true for. */
	UE_API void OffsetChannel(FUSDAnimChannel& Channel, double Offset, TFunctionRef<bool(int32)> IsKept);

	/**
	 * Keys the channel's value and slope at Times.Start + Times.Length there, unless it has no value or already has a key there, then removes
	 * its keys in [Times.Start, Times.Start + Times.Length): the range Replace writes keys made another way into.
	 */
	UE_API void PrepareReplaceRange(FMovieSceneFloatChannel& Channel, const FImportTimes& Times);
	UE_API void PrepareReplaceRange(FMovieSceneDoubleChannel& Channel, const FImportTimes& Times);

	/**
	 * Keys the channel's value and slope at Times.Start there, unless it has no value or already has a key there. Call it before the
	 * channel's keys move, so the key moves to Start + Length with them: the end key InsertChannelKeys adds, for keys written another way.
	 */
	UE_API void AddInsertEndKey(FMovieSceneFloatChannel& Channel, const FImportTimes& Times);
	UE_API void AddInsertEndKey(FMovieSceneDoubleChannel& Channel, const FImportTimes& Times);

	/**
	 * Moves the channel's keys at or after Time later by Delta; float and double keys keep their tangents. The typed overloads move the times in the
	 * channel's data, so no key event fires; the FMovieSceneChannel one goes through SetKeyTimes, which broadcasts the channel's key-moved event.
	 */
	UE_API void ShiftChannelKeys(FMovieSceneChannel& Channel, FFrameNumber Time, FFrameNumber Delta);
	UE_API void ShiftChannelKeys(FMovieSceneFloatChannel& Channel, FFrameNumber Time, FFrameNumber Delta);
	UE_API void ShiftChannelKeys(FMovieSceneDoubleChannel& Channel, FFrameNumber Time, FFrameNumber Delta);
	UE_API void ShiftChannelKeys(FMovieSceneBoolChannel& Channel, FFrameNumber Time, FFrameNumber Delta);
	UE_API void ShiftChannelKeys(FMovieSceneByteChannel& Channel, FFrameNumber Time, FFrameNumber Delta);
	UE_API void ShiftChannelKeys(FMovieSceneIntegerChannel& Channel, FFrameNumber Time, FFrameNumber Delta);

	/**
	 * The transform of a matrix with the scale sign pattern of Signs; X's sign flips when the matrix's mirror doesn't match it. A matrix with a
	 * zero axis gives FTransform(Matrix).
	 */
	UE_API FTransform SplitWithScaleSigns(const FMatrix& Matrix, const FVector& Signs);
}

#undef UE_API
