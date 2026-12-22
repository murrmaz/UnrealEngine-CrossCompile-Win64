// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Curves/CurveTangentScale.h"
#include "Curves/RichCurve.h"
#include "Math/Vector2D.h"
#include "TestHarness.h"

#include <catch2/catch_approx.hpp>

namespace UE::Curves::Tests
{

namespace
{
	constexpr double GTangentTolerance = 1.e-9;
	constexpr float GEvalTolerance = 1.e-3f;

	FCurveKeyTangents MakeKey(double Arrive, double Leave, double ArriveWeight, double LeaveWeight, bool bArriveWeighted, bool bLeaveWeighted, bool bBroken)
	{
		FCurveKeyTangents Key;
		Key.ArriveTangent = Arrive;
		Key.LeaveTangent = Leave;
		Key.ArriveTangentWeight = ArriveWeight;
		Key.LeaveTangentWeight = LeaveWeight;
		Key.bArriveWeighted = bArriveWeighted;
		Key.bLeaveWeighted = bLeaveWeighted;
		Key.bBroken = bBroken;
		return Key;
	}

	FCurveKeyTangents ToTangents(const FRichCurveKey& Key)
	{
		const bool bArriveWeighted = Key.TangentWeightMode == RCTWM_WeightedArrive || Key.TangentWeightMode == RCTWM_WeightedBoth;
		const bool bLeaveWeighted = Key.TangentWeightMode == RCTWM_WeightedLeave || Key.TangentWeightMode == RCTWM_WeightedBoth;
		return MakeKey(Key.ArriveTangent, Key.LeaveTangent, Key.ArriveTangentWeight, Key.LeaveTangentWeight, bArriveWeighted, bLeaveWeighted, Key.TangentMode == RCTM_Break);
	}

	void FromTangents(const FCurveKeyTangents& Tangents, FRichCurveKey& OutKey)
	{
		OutKey.ArriveTangent = static_cast<float>(Tangents.ArriveTangent);
		OutKey.LeaveTangent = static_cast<float>(Tangents.LeaveTangent);
		OutKey.ArriveTangentWeight = static_cast<float>(Tangents.ArriveTangentWeight);
		OutKey.LeaveTangentWeight = static_cast<float>(Tangents.LeaveTangentWeight);
		OutKey.TangentWeightMode = Tangents.bArriveWeighted
			? (Tangents.bLeaveWeighted ? RCTWM_WeightedBoth : RCTWM_WeightedArrive)
			: (Tangents.bLeaveWeighted ? RCTWM_WeightedLeave : RCTWM_WeightedNone);
	}

	/** The curve with its key times scaled about 0 by TimeScale and values by ValueScale, tangents through ScaleKeyTangents. */
	FRichCurve ScaleCurve(const FRichCurve& Curve, double TimeScale, double ValueScale)
	{
		TArray<FRichCurveKey> Keys = Curve.Keys;
		for (FRichCurveKey& Key : Keys)
		{
			Key.Time = static_cast<float>(Key.Time * TimeScale);
			Key.Value = static_cast<float>(Key.Value * ValueScale);
			FCurveKeyTangents Tangents = ToTangents(Key);
			ScaleKeyTangents(Tangents, TimeScale, ValueScale);
			FromTangents(Tangents, Key);
		}
		Keys.Sort([](const FRichCurveKey& A, const FRichCurveKey& B) { return A.Time < B.Time; });
		FRichCurve Scaled;
		Scaled.SetKeys(Keys);
		return Scaled;
	}

	/** A Break key then a User key, both Cubic, with one weighted side each when bWeighted. */
	FRichCurve MakeCurve(bool bWeighted)
	{
		FRichCurveKey First(0.f, 0.f, 0.f, 1.5f, RCIM_Cubic);
		First.TangentMode = RCTM_Break;
		FRichCurveKey Last(1.f, 1.f, -0.5f, -0.5f, RCIM_Cubic);
		Last.TangentMode = RCTM_User;
		if (bWeighted)
		{
			First.TangentWeightMode = RCTWM_WeightedLeave;
			First.LeaveTangentWeight = 0.8f;
			Last.TangentWeightMode = RCTWM_WeightedArrive;
			Last.ArriveTangentWeight = 0.5f;
		}
		FRichCurve Curve;
		Curve.SetKeys({ First, Last });
		return Curve;
	}
}

TEST_CASE("Curves::TangentScale::An unweighted User key gets one scaled slope and keeps its stored weights", "[Curves][TangentScale]")
{
	FCurveKeyTangents Key = MakeKey(2.0, 2.0, 0.7, 0.9, false, false, false);
	ScaleKeyTangents(Key, 2.0, 3.0);
	CHECK(Key.ArriveTangent == Catch::Approx(3.0).margin(GTangentTolerance));
	CHECK(Key.LeaveTangent == Catch::Approx(3.0).margin(GTangentTolerance));
	CHECK(Key.ArriveTangentWeight == Catch::Approx(0.7).margin(GTangentTolerance));
	CHECK(Key.LeaveTangentWeight == Catch::Approx(0.9).margin(GTangentTolerance));
}

TEST_CASE("Curves::TangentScale::A weighted key's handles scale per extent", "[Curves][TangentScale]")
{
	// The (1, 1) handle of length sqrt(2) becomes (2, 1).
	FCurveKeyTangents Key = MakeKey(1.0, 1.0, FMath::Sqrt(2.0), FMath::Sqrt(2.0), true, true, false);
	ScaleKeyTangents(Key, 2.0, 1.0);
	CHECK(Key.LeaveTangent == Catch::Approx(0.5).margin(GTangentTolerance));
	CHECK(Key.ArriveTangentWeight == Catch::Approx(FMath::Sqrt(5.0)).margin(GTangentTolerance));
	CHECK(Key.LeaveTangentWeight == Catch::Approx(FMath::Sqrt(5.0)).margin(GTangentTolerance));
}

TEST_CASE("Curves::TangentScale::A Break key's sides scale on their own", "[Curves][TangentScale]")
{
	FCurveKeyTangents Key = MakeKey(1.0, -2.0, 0.0, 0.0, false, false, true);
	ScaleKeyTangents(Key, 0.5, 1.0);
	CHECK(Key.ArriveTangent == Catch::Approx(2.0).margin(GTangentTolerance));
	CHECK(Key.LeaveTangent == Catch::Approx(-4.0).margin(GTangentTolerance));
}

TEST_CASE("Curves::TangentScale::A negative time scale swaps the sides with their weights", "[Curves][TangentScale]")
{
	FCurveKeyTangents Key = MakeKey(1.0, 3.0, 0.6, 0.2, true, false, true);
	ScaleKeyTangents(Key, -1.0, 1.0);
	CHECK(Key.ArriveTangent == Catch::Approx(-3.0).margin(GTangentTolerance));
	CHECK(Key.LeaveTangent == Catch::Approx(-1.0).margin(GTangentTolerance));
	CHECK(Key.LeaveTangentWeight == Catch::Approx(0.6).margin(GTangentTolerance));
	CHECK(Key.ArriveTangentWeight == Catch::Approx(0.2).margin(GTangentTolerance));
	CHECK(Key.bLeaveWeighted);
	CHECK(!Key.bArriveWeighted);
}

TEST_CASE("Curves::TangentScale::A value flip negates and a zero value scale flattens", "[Curves][TangentScale]")
{
	FCurveKeyTangents Key = MakeKey(2.0, 2.0, 1.0, 1.0, true, true, false);
	ScaleKeyTangents(Key, 1.0, -1.0);
	CHECK(Key.LeaveTangent == Catch::Approx(-2.0).margin(GTangentTolerance));
	CHECK(Key.LeaveTangentWeight == Catch::Approx(1.0).margin(GTangentTolerance));

	FCurveKeyTangents Flat = MakeKey(1.0, 1.0, FMath::Sqrt(2.0), FMath::Sqrt(2.0), true, true, false);
	ScaleKeyTangents(Flat, 1.0, 0.0);
	CHECK(Flat.LeaveTangent == Catch::Approx(0.0).margin(GTangentTolerance));
	CHECK(Flat.LeaveTangentWeight == Catch::Approx(1.0).margin(GTangentTolerance));
}

TEST_CASE("Curves::TangentScale::A zero time scale is clamped so the tangent stays finite", "[Curves][TangentScale]")
{
	FCurveKeyTangents Key = MakeKey(0.5, 0.5, 0.0, 0.0, false, false, false);
	ScaleKeyTangents(Key, 0.0, 1.0);
	CHECK(FMath::IsFinite(Key.LeaveTangent));
	CHECK(Key.LeaveTangent == Catch::Approx(0.5 / MinTangentTimeScale).margin(1.e-3));
}

TEST_CASE("Curves::TangentScale::A linear map shears the slope and its diagonal matches the scale", "[Curves][TangentScale]")
{
	FCurveKeyTangents Sheared = MakeKey(2.0, 2.0, 0.0, 0.0, false, false, false);
	FCurveTangentLinearMap Shear;
	Shear.ValueFromTime = 1.0;
	TransformKeyTangents(Sheared, Shear);
	CHECK(Sheared.LeaveTangent == Catch::Approx(3.0).margin(GTangentTolerance));

	FCurveKeyTangents Scaled = MakeKey(0.3, -1.2, 0.4, 0.5, true, true, true);
	FCurveKeyTangents Mapped = Scaled;
	ScaleKeyTangents(Scaled, -2.5, 0.75);
	FCurveTangentLinearMap Diagonal;
	Diagonal.TimeFromTime = -2.5;
	Diagonal.ValueFromValue = 0.75;
	TransformKeyTangents(Mapped, Diagonal);
	CHECK(Scaled.ArriveTangent == Catch::Approx(Mapped.ArriveTangent).margin(GTangentTolerance));
	CHECK(Scaled.LeaveTangent == Catch::Approx(Mapped.LeaveTangent).margin(GTangentTolerance));
	CHECK(Scaled.ArriveTangentWeight == Catch::Approx(Mapped.ArriveTangentWeight).margin(GTangentTolerance));
	CHECK(Scaled.LeaveTangentWeight == Catch::Approx(Mapped.LeaveTangentWeight).margin(GTangentTolerance));
}

TEST_CASE("Curves::TangentScale::A scaled curve keeps its shape, weighted or not, flipped or not", "[Curves][TangentScale]")
{
	for (const bool bWeighted : { false, true })
	{
		const FRichCurve Curve = MakeCurve(bWeighted);
		for (const FVector2D Scale : { FVector2D(2.0, 1.0), FVector2D(0.5, -1.5), FVector2D(-2.0, 1.0), FVector2D(-1.0, 3.0) })
		{
			const FRichCurve Scaled = ScaleCurve(Curve, Scale.X, Scale.Y);
			for (int32 Step = 0; Step <= 10; ++Step)
			{
				const float Time = Step / 10.f;
				const float Expected = static_cast<float>(Curve.Eval(Time) * Scale.Y);
				CHECK(Scaled.Eval(static_cast<float>(Time * Scale.X)) == Catch::Approx(Expected).margin(GEvalTolerance));
			}
		}
	}
}

} // namespace UE::Curves::Tests

#endif // WITH_LOW_LEVEL_TESTS
