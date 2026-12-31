// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_SEQUENCERANIMUSDCODEC_TESTS

#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "Tests/USDAnimModelTestUtils.h"
#include "USDAnimChannelUtils.h"
#include "USDAnimCurveAdapter.h"
#include "USDAnimTypes.h"
#include "USDCurvesConversion.h"
#include "USDCurvesKeys.h"
#include "USDMemory.h"

#if USE_USD_SDK
#include "USDIncludesStart.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/ts/spline.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/path.h"
#include "pxr/usd/usd/attribute.h"
#include "pxr/usd/usd/prim.h"
#include "pxr/usd/usd/stage.h"
#include "USDIncludesEnd.h"

#include <string>
#endif // USE_USD_SDK

#if USE_USD_SDK
namespace UE::SequencerAnimUSD::Tests::SplineTestsPrivate
{
	struct FCurveCase
	{
		const TCHAR* Name = TEXT("");
		TArray<FTestKey> Keys;
		ERichCurveExtrapolation PreInfinity = RCCE_Constant;
		ERichCurveExtrapolation PostInfinity = RCCE_Constant;
		bool bHasDefault = false;
		double DefaultValue = 0.0;
	};

	const FFrameRate TickResolution(24000, 1);

	/** Curves covering every interpolation, tangent weight and extrapolation case Sequencer evaluates differently. */
	TArray<FCurveCase> MakeCurveCases()
	{
		TArray<FCurveCase> Cases;

		FCurveCase& Cubic = Cases.AddDefaulted_GetRef();
		Cubic.Name = TEXT("CubicTangents");
		Cubic.Keys = {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f },
			{ 8000, 10.0, RCIM_Cubic, RCTM_User, 0.0015f, 0.0015f },
			{ 16000, -5.0, RCIM_Cubic, RCTM_Break, -0.002f, 0.001f },
			{ 24000, 3.0, RCIM_Cubic, RCTM_Auto, 0.0f, 0.0f } };
		Cubic.bHasDefault = true;
		Cubic.DefaultValue = 2.5;

		FCurveCase& Mixed = Cases.AddDefaulted_GetRef();
		Mixed.Name = TEXT("MixedInterpolation");
		Mixed.Keys = {
			{ 0, 1.0, RCIM_Constant, RCTM_User },
			{ 4000, 4.0, RCIM_Linear, RCTM_User, 0.0004f, 0.0004f },
			{ 8000, 2.0, RCIM_Linear, RCTM_SmartAuto, -0.0002f, 0.0003f },
			{ 12000, 6.0, RCIM_Cubic, RCTM_User, 0.0008f, -0.0003f },
			{ 16000, 0.0, RCIM_Constant, RCTM_Auto },
			{ 20000, 5.0, RCIM_Cubic, RCTM_SmartAuto, 0.0002f, 0.0002f } };

		FCurveCase& Weighted = Cases.AddDefaulted_GetRef();
		Weighted.Name = TEXT("WeightedTangents");
		Weighted.Keys = {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.001f, RCTWM_WeightedLeave, 0.0f, 2.0f },
			{ 9600, 8.0, RCIM_Cubic, RCTM_Break, 0.0005f, -0.0005f, RCTWM_WeightedBoth, 1.5f, 3.0f },
			{ 19200, -2.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedArrive, 0.5f, 0.0f },
			{ 28800, 1.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f } };

		FCurveCase& Overlapping = Cases.AddDefaulted_GetRef();
		Overlapping.Name = TEXT("OverlappingWeightedTangents");
		Overlapping.Keys = {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedLeave, 0.0f, 1.0f },
			{ 4800, 5.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedArrive, 1.0f, 0.0f },
			{ 9600, 0.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedBoth, 0.05f, 0.05f },
			{ 14400, 2.0, RCIM_Linear, RCTM_User } };

		FCurveCase& LinearCubicEdges = Cases.AddDefaulted_GetRef();
		LinearCubicEdges.Name = TEXT("LinearExtrapolationCubicFirst");
		LinearCubicEdges.Keys = {
			{ 2400, 1.0, RCIM_Cubic, RCTM_User, 0.0007f, 0.0007f },
			{ 7200, 3.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f },
			{ 12000, 2.0, RCIM_Linear, RCTM_User } };
		LinearCubicEdges.PreInfinity = RCCE_Linear;
		LinearCubicEdges.PostInfinity = RCCE_Linear;

		FCurveCase& LinearLinearEdges = Cases.AddDefaulted_GetRef();
		LinearLinearEdges.Name = TEXT("LinearExtrapolationLinearFirst");
		LinearLinearEdges.Keys = {
			{ 0, 0.0, RCIM_Linear, RCTM_User },
			{ 4800, 4.0, RCIM_Cubic, RCTM_Break, 0.001f, -0.0005f },
			{ 9600, 1.0, RCIM_Cubic, RCTM_User, 0.0003f, 0.0003f } };
		LinearLinearEdges.PreInfinity = RCCE_Linear;
		LinearLinearEdges.PostInfinity = RCCE_Linear;

		const TArray<FTestKey> LoopKeys = {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.001f, 0.001f },
			{ 4800, 5.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f },
			{ 9600, 1.0, RCIM_Cubic, RCTM_User, -0.001f, -0.001f } };

		FCurveCase& Cycle = Cases.AddDefaulted_GetRef();
		Cycle.Name = TEXT("CycleExtrapolation");
		Cycle.Keys = LoopKeys;
		Cycle.PreInfinity = RCCE_Cycle;
		Cycle.PostInfinity = RCCE_CycleWithOffset;

		FCurveCase& Oscillate = Cases.AddDefaulted_GetRef();
		Oscillate.Name = TEXT("OscillateExtrapolation");
		Oscillate.Keys = LoopKeys;
		Oscillate.PreInfinity = RCCE_Oscillate;
		Oscillate.PostInfinity = RCCE_Oscillate;

		FCurveCase& Single = Cases.AddDefaulted_GetRef();
		Single.Name = TEXT("SingleKey");
		Single.Keys = { { 4000, 7.0, RCIM_Cubic, RCTM_User, 0.001f, 0.001f } };
		Single.PreInfinity = RCCE_Linear;
		Single.PostInfinity = RCCE_Linear;

		FCurveCase& StoredWeights = Cases.AddDefaulted_GetRef();
		StoredWeights.Name = TEXT("WeightsOnUnweightedSides");
		StoredWeights.Keys = {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.0002f, 0.0002f, RCTWM_WeightedNone, 0.7f, 0.9f },
			{ 6000, 2.0, RCIM_Cubic, RCTM_User, 0.0f, 0.0f, RCTWM_WeightedNone, 0.3f, 0.0f } };
		StoredWeights.PostInfinity = RCCE_None;

		FCurveCase& DefaultOnly = Cases.AddDefaulted_GetRef();
		DefaultOnly.Name = TEXT("DefaultOnly");
		DefaultOnly.bHasDefault = true;
		DefaultOnly.DefaultValue = 3.5;
		DefaultOnly.PreInfinity = RCCE_Cycle;

		return Cases;
	}

	template<typename ValueStructType, typename ChannelType>
	void FillChannel(const FCurveCase& Case, ChannelType& OutChannel)
	{
		TArray<FFrameNumber> Times;
		TArray<ValueStructType> Values;
		for (const FTestKey& Key : Case.Keys)
		{
			Times.Add(FFrameNumber(Key.Time));
			ValueStructType& Value = Values.AddDefaulted_GetRef();
			Value.Value = static_cast<decltype(Value.Value)>(Key.Value);
			Value.InterpMode = Key.InterpMode;
			Value.TangentMode = Key.TangentMode;
			Value.Tangent.ArriveTangent = Key.ArriveTangent;
			Value.Tangent.LeaveTangent = Key.LeaveTangent;
			Value.Tangent.TangentWeightMode = Key.WeightMode;
			Value.Tangent.ArriveTangentWeight = Key.ArriveWeight;
			Value.Tangent.LeaveTangentWeight = Key.LeaveWeight;
		}
		OutChannel.SetTickResolution(TickResolution);
		OutChannel.Set(MoveTemp(Times), MoveTemp(Values));
		OutChannel.PreInfinityExtrap = Case.PreInfinity;
		OutChannel.PostInfinityExtrap = Case.PostInfinity;
		if (Case.bHasDefault)
		{
			OutChannel.SetDefault(static_cast<decltype(Values[0].Value)>(Case.DefaultValue));
		}
	}

	/** SequencerAnimUSD's time base at a tick resolution. */
	UE::USDCurves::FTimeMapping MakeMapping(const FFrameRate& InTickResolution = TickResolution)
	{
		return MakeTimeMapping(InTickResolution, FFrameRate(30, 1));
	}

	/** The data written to an attribute, exported to a .usda or .usdc file, opened again and read back. Call inside an FScopedUsdAllocs scope. */
	UE::USDCurves::FCurveAttributeData ThroughFile(const UE::USDCurves::FCurveAttributeData& Data, const TCHAR* Extension)
	{
		const FString Path = FPaths::CreateTempFilename(*FPaths::ProjectIntermediateDir(), TEXT("SequencerAnimUSD-"), Extension);
		const std::string FilePath(TCHAR_TO_UTF8(*Path));
		{
			const pxr::UsdStageRefPtr Stage = pxr::UsdStage::CreateInMemory();
			const pxr::UsdAttribute Attribute = Stage->DefinePrim(pxr::SdfPath("/Curve"), pxr::TfToken("Scope")).CreateAttribute(pxr::TfToken("value"), Data.ValueType);
			UE::USDCurves::WriteCurveAttribute(Attribute, Data);
			Stage->GetRootLayer()->Export(FilePath);
		}
		UE::USDCurves::FCurveAttributeData Read;
		{
			const pxr::SdfLayerRefPtr Layer = pxr::SdfLayer::OpenAsAnonymous(FilePath);
			if (Layer)
			{
				const pxr::UsdStageRefPtr Stage = pxr::UsdStage::Open(Layer);
				Read = UE::USDCurves::ReadCurveAttribute(Stage->GetPrimAtPath(pxr::SdfPath("/Curve")).GetAttribute(pxr::TfToken("value")));
			}
		}
		IFileManager::Get().Delete(*Path);
		return Read;
	}

	/** A curve channel through the adapter and USD, in "memory", ".usda" or ".usdc"; false with an error when it doesn't read back. */
	bool CurveRoundTrip(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Mapping, const UE::USDCurves::FShapeRules& Rules, const TCHAR* Through,
		FUSDAnimChannel& OutChannel, FString& OutError, int32* OutNumSkippedKeys = nullptr)
	{
		FScopedUsdAllocs UsdAllocs;
		const UE::USDCurves::FCurveAttributeData Written = UE::USDCurves::CurveToUsd(ChannelToCurve(Channel, Mapping, {}), Mapping, Rules, OutNumSkippedKeys);
		const bool bMemory = FCString::Strcmp(Through, TEXT("memory")) == 0;
		UE::USDCurves::FCurve Curve;
		if (!UE::USDCurves::UsdToCurve(bMemory ? Written : ThroughFile(Written, Through), Mapping, Curve, OutError))
		{
			return false;
		}
		CurveToChannel(Curve, Mapping, OutChannel);
		return true;
	}

	/** A discrete channel through the adapter and USD; also gives the enum path read back and whether curve:enum was written. */
	bool DiscreteRoundTrip(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Mapping, const FString& EnumPath, const TCHAR* Through,
		FUSDAnimChannel& OutChannel, FString& OutEnumPath, bool& bOutEnumWritten, FString& OutError)
	{
		FScopedUsdAllocs UsdAllocs;
		const UE::USDCurves::FCurveAttributeData Written = UE::USDCurves::DiscreteCurveToUsd(ChannelToDiscreteCurve(Channel, Mapping, EnumPath, {}), Mapping);
		bOutEnumWritten = Written.CustomData.GetValueAtPath(UE::USDCurves::Keys::Enum) != nullptr;
		const bool bMemory = FCString::Strcmp(Through, TEXT("memory")) == 0;
		UE::USDCurves::FDiscreteCurve Curve;
		if (!UE::USDCurves::UsdToDiscreteCurve(bMemory ? Written : ThroughFile(Written, Through), Mapping, Curve, OutError))
		{
			return false;
		}
		DiscreteCurveToChannel(Curve, Mapping, OutChannel);
		OutEnumPath = Curve.EnumPath;
		return true;
	}

	/** Evaluates the Sequencer channel and its spline every 97 ticks, before, inside and after the keys. */
	template<typename ValueType, typename ChannelType>
	void TestEvaluation(FAutomationTestBase& Test, const FString& What, const ChannelType& Channel, const UE::USDCurves::FShapeRules& Rules)
	{
		FUSDAnimChannel Model;
		CopyFromChannel(Channel, Model);
		if (Model.NumKeys() == 0)
		{
			return;
		}

		FScopedUsdAllocs UsdAllocs;
		const UE::USDCurves::FTimeMapping Mapping = MakeMapping();
		const pxr::TsSpline Spline = UE::USDCurves::CurveToUsd(ChannelToCurve(Model, Mapping, {}), Mapping, Rules).Spline;

		int32 NumMismatches = 0;
		for (int32 Tick = Model.Times[0] - 6000; Tick <= Model.Times.Last() + 6000; Tick += 97)
		{
			ValueType Expected = 0;
			if (!Channel.Evaluate(FFrameTime(FFrameNumber(Tick)), Expected))
			{
				continue;
			}
			ValueType Actual = 0;
			if (!Spline.Eval(static_cast<double>(Tick), &Actual))
			{
				Test.AddError(FString::Printf(TEXT("%s: the spline has no value at tick %d"), *What, Tick));
				continue;
			}

			const double Tolerance = 1e-3 * FMath::Max(1.0, FMath::Abs(static_cast<double>(Expected)));
			if (FMath::Abs(static_cast<double>(Expected) - static_cast<double>(Actual)) > Tolerance && ++NumMismatches <= 5)
			{
				Test.AddError(FString::Printf(TEXT("%s: tick %d is %f in Sequencer and %f in the spline"), *What, Tick, static_cast<double>(Expected), static_cast<double>(Actual)));
			}
		}
		if (NumMismatches > 5)
		{
			Test.AddError(FString::Printf(TEXT("%s: %d ticks differ in total"), *What, NumMismatches));
		}
	}

	/**
	 * Sequencer -> model -> curve -> USD -> curve -> model gives back the exact model, in memory and through .usda and .usdc, and the model
	 * gives back the exact channel.
	 */
	template<typename ValueStructType, typename ChannelType>
	void TestRoundTrip(FAutomationTestBase& Test, const FString& What, const ChannelType& Channel, const UE::USDCurves::FShapeRules& Rules)
	{
		FUSDAnimChannel Exported;
		Exported.Name = What;
		CopyFromChannel(Channel, Exported);
		for (const TCHAR* Through : { TEXT("memory"), TEXT(".usda"), TEXT(".usdc") })
		{
			FUSDAnimChannel Imported;
			FString Error;
			if (!Test.TestTrue(FString::Printf(TEXT("%s reads back through %s"), *What, Through), CurveRoundTrip(Exported, MakeMapping(), Rules, Through, Imported, Error)))
			{
				Test.AddInfo(Error);
				continue;
			}
			TestStructsEqual(Test, *FString::Printf(TEXT("%s through %s"), *What, Through), Exported, Imported);
			if (FCString::Strcmp(Through, TEXT("memory")) == 0)
			{
				ChannelType Restored;
				CopyToChannel(Imported, Restored);
				FUSDAnimChannel Again;
				Again.Name = Exported.Name;
				CopyFromChannel(Restored, Again);
				TestStructsEqual(Test, *(What + TEXT(" back in a Sequencer channel")), Exported, Again);
			}
		}
	}
}
#endif // USE_USD_SDK

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDSplineEvaluationTest,
	"Plugins.SequencerAnimUSD.Splines.EvaluateLikeSequencer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDSplineEvaluationTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests::SplineTestsPrivate;

	const UE::USDCurves::FShapeRules Rules = SequencerShapeRules();
	for (const FCurveCase& Case : MakeCurveCases())
	{
		FMovieSceneFloatChannel FloatChannel;
		FillChannel<FMovieSceneFloatValue>(Case, FloatChannel);
		TestEvaluation<float>(*this, FString(Case.Name) + TEXT(" (float)"), FloatChannel, Rules);

		FMovieSceneDoubleChannel DoubleChannel;
		FillChannel<FMovieSceneDoubleValue>(Case, DoubleChannel);
		TestEvaluation<double>(*this, FString(Case.Name) + TEXT(" (double)"), DoubleChannel, Rules);
	}
#endif // USE_USD_SDK
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSequencerAnimUSDSplineRoundTripTest,
	"Plugins.SequencerAnimUSD.Splines.RoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSequencerAnimUSDSplineRoundTripTest::RunTest(const FString& Parameters)
{
#if USE_USD_SDK
	using namespace UE::SequencerAnimUSD;
	using namespace UE::SequencerAnimUSD::Tests;
	using namespace UE::SequencerAnimUSD::Tests::SplineTestsPrivate;

	// Every case with the overlapping handle clamp on and off
	for (const bool bAvoidOverlap : { true, false })
	{
		UE::USDCurves::FShapeRules Rules = SequencerShapeRules();
		Rules.bAvoidOverlappingWeightedTangents = bAvoidOverlap;
		for (const FCurveCase& Case : MakeCurveCases())
		{
			const FString Suffix = bAvoidOverlap ? TEXT(", clamped") : TEXT(", unclamped");

			FMovieSceneFloatChannel FloatChannel;
			FillChannel<FMovieSceneFloatValue>(Case, FloatChannel);
			TestRoundTrip<FMovieSceneFloatValue>(*this, FString(Case.Name) + TEXT(" (float") + Suffix + TEXT(")"), FloatChannel, Rules);

			FMovieSceneDoubleChannel DoubleChannel;
			FillChannel<FMovieSceneDoubleValue>(Case, DoubleChannel);
			TestRoundTrip<FMovieSceneDoubleValue>(*this, FString(Case.Name) + TEXT(" (double") + Suffix + TEXT(")"), DoubleChannel, Rules);
		}
	}

	// Of two keys at one time, the spline keeps the last, which Sequencer evaluates from that time on
	{
		const FUSDAnimChannel KeysAtOneTime = MakeCurveChannel(TEXT("Keys at one time"), EUSDAnimChannelType::Float, {
			{ 0, 0.0 }, { 24000, 10.0 }, { 24000, 20.0 }, { 48000, 20.0 } });
		FUSDAnimChannel Imported;
		FString Error;
		int32 NumSkippedKeys = 0;
		const bool bRead = CurveRoundTrip(KeysAtOneTime, MakeMapping(), SequencerShapeRules(), TEXT("memory"), Imported, Error, &NumSkippedKeys);
		TestTrue(FString::Printf(TEXT("Keys at one time read back (%s)"), *Error), bRead);
		TestEqual(TEXT("Keys at one time: the earlier key is counted as skipped"), NumSkippedKeys, 1);
		TestTrue(TEXT("Keys at one time: one key per time"), Imported.Times == TArray<int32>({ 0, 24000, 48000 }));
		TestTrue(TEXT("Keys at one time: the last key's value"), Imported.Values == TArray<double>({ 0.0, 20.0, 20.0 }));
	}

	// At 60000 ticks per second, key times and tangents per tick come back exactly
	{
		const FUSDAnimChannel Fine = MakeCurveChannel(TEXT("TickResolution60000"), EUSDAnimChannelType::Float, {
			{ 0, 0.0, RCIM_Cubic, RCTM_User, 0.1f, 0.1f },
			{ 7, 1.0, RCIM_Linear, RCTM_Break, -0.37f, 1.3f },
			{ 60001, 0.5, RCIM_Cubic, RCTM_User, 0.0007f, 0.0007f } });
		for (const TCHAR* Through : { TEXT("memory"), TEXT(".usda"), TEXT(".usdc") })
		{
			FUSDAnimChannel Imported;
			FString Error;
			if (TestTrue(FString::Printf(TEXT("A channel at 60000 ticks per second reads back through %s"), Through),
				CurveRoundTrip(Fine, MakeMapping(FFrameRate(60000, 1)), SequencerShapeRules(), Through, Imported, Error)))
			{
				TestStructsEqual(*this, *FString::Printf(TEXT("A channel at 60000 ticks per second through %s"), Through), Fine, Imported);
			}
			else
			{
				AddInfo(Error);
			}
		}
	}

	// Bool, Integer and Byte channels, the Byte one with and without an enum path
	const auto CheckDiscrete = [this](const FUSDAnimChannel& Channel, const FString& EnumPath)
	{
		for (const TCHAR* Through : { TEXT("memory"), TEXT(".usda"), TEXT(".usdc") })
		{
			const FString What = FString::Printf(TEXT("%s%s through %s"), *Channel.Name, EnumPath.IsEmpty() ? TEXT("") : TEXT(" with an enum"), Through);
			FUSDAnimChannel Imported;
			FString ReadEnumPath;
			bool bEnumWritten = false;
			FString Error;
			if (!TestTrue(What + TEXT(" reads back"), DiscreteRoundTrip(Channel, MakeMapping(), EnumPath, Through, Imported, ReadEnumPath, bEnumWritten, Error)))
			{
				AddInfo(Error);
				continue;
			}
			TestStructsEqual(*this, *(What + TEXT(" comes back identically")), Channel, Imported);
			TestEqual(What + TEXT(" keeps its enum path"), ReadEnumPath, EnumPath);
			TestEqual(What + TEXT(" writes curve:enum only with an enum path"), bEnumWritten, !EnumPath.IsEmpty());
		}
	};
	FUSDAnimChannel Visible = MakeDiscreteChannel(TEXT("Visible"), EUSDAnimChannelType::Bool, { 0, 12000 }, { 1.0, 0.0 });
	Visible.bHasDefaultValue = true;
	Visible.DefaultValue = 1.0;
	Visible.PostInfinityExtrap = RCCE_Cycle;
	CheckDiscrete(Visible, FString());
	CheckDiscrete(MakeDiscreteChannel(TEXT("Count"), EUSDAnimChannelType::Integer, { 0, 6000, 6001 }, { 3.0, -7.0, 12.0 }), FString());
	const FUSDAnimChannel Mode = MakeDiscreteChannel(TEXT("Mode"), EUSDAnimChannelType::Byte, { 0, 6000 }, { 2.0, 5.0 });
	CheckDiscrete(Mode, TEXT("/Script/TestModule.ETestMode"));
	CheckDiscrete(Mode, FString());
#endif // USE_USD_SDK
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_SEQUENCERANIMUSDCODEC_TESTS
