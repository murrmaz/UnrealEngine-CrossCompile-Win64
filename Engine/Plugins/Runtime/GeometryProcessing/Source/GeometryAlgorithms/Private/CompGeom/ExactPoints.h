// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CompGeom/ExactExpansion.h"
#include "CompGeom/ExactPredicates.h"
#include "Containers/Array.h"
#include "HAL/Platform.h"
#include "HAL/UnrealMemory.h"
#include "Math/NumericLimits.h"
#include "Math/UnrealMathUtility.h"
#include "Templates/SharedPointer.h"
#include "ThirdParty/GTEngine/Mathematics/GteBSNumber.h"
#include "ThirdParty/GTEngine/Mathematics/GteUIntegerAP32.h"
#include "VectorTypes.h"

#include <cmath>


// This header provides an exact point representation and methods for exact point construction (e.g. from line/plane intersection)
// as well as exact orientation tests and rounding to nearest doubles.
// Intended to be relatively efficient for double-precision input, with a fallback to (slower) general multi-precision big numbers when doubles could overflow or underflow.

// Requirements: The arithmetic in this header requires each floating-point operation to be rounded separately, in the order written.
// Code that includes this header must be compiled with precise floating-point semantics (FPSemantics = FPSemanticsMode.Precise in the module's Build.cs),
// and must run with the default floating-point state: round to nearest, with no flush-to-zero or denormals-are-zero.
// Editor and program targets are precise by default (build settings V7 or later). Other targets need the Build.cs setting.

namespace UE::Geometry::ExactPoints
{

using FBigNumber = gte::BSNumber<gte::UIntegerAP32>;

/**
 * A number computed exactly from doubles.
 * Stored as a floating-point expansion, or as a big number if an operation that computed it could overflow or lose bits to underflow in doubles.
 * Values computed from a big number are big numbers too.
 */
class FExactValue
{
public:
	FExactValue() = default;
	explicit FExactValue(double Value)
	{
		if (Value != 0.0)
		{
			Components.Add(Value);
		}
	}

	// Each operation must return the same named local on every path, to allow NRVO.

	static FExactValue Difference(double A, double B)
	{
		FExactValue Result;
		if (FMath::Abs(A) < MaxSumMagnitude && FMath::Abs(B) < MaxSumMagnitude)
		{
			Result.Components.SetNumUninitialized(2);
			Result.Components.SetNum(ExactExpansion::FromDifference(A, B, Result.Components.GetData()), EAllowShrinking::No);
		}
		else
		{
			Result.SetBigNumberSum(FExactValue(A), FExactValue(-B));
		}
		return Result;
	}

	FExactValue operator+(const FExactValue& Other) const
	{
		FExactValue Result;
		if (!Big && !Other.Big && MaxMagnitude() < MaxSumMagnitude && Other.MaxMagnitude() < MaxSumMagnitude)
		{
			Result.Components.SetNumUninitialized(Components.Num() + Other.Components.Num());
			int32 Len = ExactExpansion::Sum(Components.Num(), Components.GetData(), Other.Components.Num(), Other.Components.GetData(), Result.Components.GetData());
			Len = ExactExpansion::Compress(Len, Result.Components.GetData());
			Result.Components.SetNum(Len, EAllowShrinking::No);
		}
		else
		{
			Result.SetBigNumberSum(*this, Other);
		}
		return Result;
	}

	FExactValue Negated() const
	{
		FExactValue Result;
		if (Big)
		{
			Result.Big = MakeShared<const FBigNumber>(-*Big);
		}
		else
		{
			Result.Components.SetNumUninitialized(Components.Num());
			for (int32 Idx = 0; Idx < Components.Num(); Idx++)
			{
				Result.Components[Idx] = -Components[Idx];
			}
		}
		return Result;
	}

	FExactValue operator-(const FExactValue& Other) const
	{
		return *this + Other.Negated();
	}

	FExactValue operator*(double B) const
	{
		FExactValue Result;
		if (Big)
		{
			Result.SetBigNumberProduct(*this, FExactValue(B));
		}
		else if (!Components.IsEmpty() && B != 0.0)
		{
			if (IsExpansionProductExact(Components[0], Components.Last(), B, B))
			{
				Result.SetScaledExpansion(*this, B);
			}
			else
			{
				Result.SetBigNumberProduct(*this, FExactValue(B));
			}
		}
		return Result;
	}

	FExactValue operator*(const FExactValue& Other) const
	{
		FExactValue Result;
		if (Big || Other.Big)
		{
			Result.SetBigNumberProduct(*this, Other);
		}
		else if (!Components.IsEmpty() && !Other.Components.IsEmpty())
		{
			if (IsExpansionProductExact(Components[0], Components.Last(), Other.Components[0], Other.Components.Last()))
			{
				const FExactValue& Short = Components.Num() <= Other.Components.Num() ? *this : Other;
				const FExactValue& Long = Components.Num() <= Other.Components.Num() ? Other : *this;
				Result.SetScaledExpansion(Long, Short.Components[0]);
				for (int32 Idx = 1; Idx < Short.Components.Num(); ++Idx)
				{
					FExactValue Scaled;
					Scaled.SetScaledExpansion(Long, Short.Components[Idx]);
					Result = Result + Scaled;
				}
			}
			else
			{
				Result.SetBigNumberProduct(*this, Other);
			}
		}
		return Result;
	}

	int32 Sign() const
	{
		return Big ? Big->GetSign() : ExactExpansion::Sign(Components.Num(), Components.GetData());
	}

	/** @return a double approximating the value, within about one ulp for an expansion and nearest for a big number. */
	double Estimate() const
	{
		return Big ? static_cast<double>(*Big) : ExactExpansion::Estimate(Components.Num(), Components.GetData());
	}

	bool IsBigNumber() const
	{
		return Big.IsValid();
	}

	/** @return the components of the expansion, in increasing magnitude. Empty for zero and for a big number. */
	TConstArrayView<double> GetExpansion() const
	{
		return Components;
	}

	FBigNumber ToBigNumber() const
	{
		if (Big)
		{
			return *Big;
		}
		FBigNumber Result(0.0);
		for (double Component : Components)
		{
			Result += FBigNumber(Component);
		}
		return Result;
	}

private:
	// Bound on the largest component of each operand of an expansion sum, 2^1000 (about 1.07e301).
	// The largest double is about 1.8e308, so intermediate values of the sum can't overflow. Sums of doubles never lose bits to underflow.
	static constexpr double MaxSumMagnitude = 0x1p1000;
	// Bound on the largest component of each operand of an expansion product, and on the product of the two largest components, 2^990 (about 1.05e298).
	// Leaves room for ExactExpansion::Scale to multiply a factor by 2^27 + 1 (about 1.3e8) without overflow.
	static constexpr double MaxProductMagnitude = 0x1p990;

	FORCENOINLINE void SetBigNumberSum(const FExactValue& A, const FExactValue& B)
	{
		Big = MakeShared<const FBigNumber>(A.ToBigNumber() + B.ToBigNumber());
	}

	FORCENOINLINE void SetBigNumberProduct(const FExactValue& A, const FExactValue& B)
	{
		Big = MakeShared<const FBigNumber>(A.ToBigNumber() * B.ToBigNumber());
	}

	double MaxMagnitude() const
	{
		return Components.IsEmpty() ? 0.0 : FMath::Abs(Components.Last());
	}

	// Value must be nonzero
	static int32 LowestBitExponent(double Value)
	{
		uint64 Bits = 0;
		FMemory::Memcpy(&Bits, &Value, sizeof(double));
		const int32 BiasedExponent = static_cast<int32>((Bits >> 52) & 0x7ff);
		const uint64 Mantissa = (Bits & ((1ull << 52) - 1)) | (BiasedExponent != 0 ? (1ull << 52) : 0);
		return FMath::Max(BiasedExponent, 1) - 1075 + static_cast<int32>(FMath::CountTrailingZeros64(Mantissa));
	}

	// Returns whether the product of two expansions is exact in doubles. Takes the smallest and largest component of each expansion.
	static bool IsExpansionProductExact(double MinA, double MaxA, double MinB, double MaxB)
	{
		const double AbsMaxA = FMath::Abs(MaxA), AbsMaxB = FMath::Abs(MaxB);
		if (!(AbsMaxA < MaxProductMagnitude && AbsMaxB < MaxProductMagnitude && AbsMaxA * AbsMaxB < MaxProductMagnitude))
		{
			return false;
		}
		// The product of two components is exact if the product of their lowest bits is at least the smallest double, 2^-1074.
		// A double's lowest bit is greater than 2^-53 times its magnitude, so |MinA * MinB| >= 2^-968 (about 4.0e-292) is enough. The first comparison uses 2^-960 (about 1.0e-289) for margin.
		return FMath::Abs(MinA) * FMath::Abs(MinB) >= 0x1p-960 || LowestBitExponent(MinA) + LowestBitExponent(MinB) >= -1074;
	}

	// B must be nonzero, and the product must be exact in doubles
	void SetScaledExpansion(const FExactValue& A, double B)
	{
		Components.SetNumUninitialized(2 * A.Components.Num());
		int32 Len = ExactExpansion::Scale(A.Components.Num(), A.Components.GetData(), B, Components.GetData());
		Len = ExactExpansion::Compress(Len, Components.GetData());
		Components.SetNum(Len, EAllowShrinking::No);
	}

	TArray<double, TInlineAllocator<8>> Components;
	TSharedPtr<const FBigNumber> Big;
};

/** @return the exact determinant of (A - D, B - D, C - D). Its sign matches ExactPredicates::Orient3. */
inline FExactValue Orient3Exact(const FVector3d& A, const FVector3d& B, const FVector3d& C, const FVector3d& D)
{
	const FExactValue ADX = FExactValue::Difference(A.X, D.X), ADY = FExactValue::Difference(A.Y, D.Y), ADZ = FExactValue::Difference(A.Z, D.Z);
	const FExactValue BDX = FExactValue::Difference(B.X, D.X), BDY = FExactValue::Difference(B.Y, D.Y), BDZ = FExactValue::Difference(B.Z, D.Z);
	const FExactValue CDX = FExactValue::Difference(C.X, D.X), CDY = FExactValue::Difference(C.Y, D.Y), CDZ = FExactValue::Difference(C.Z, D.Z);
	return ADX * (BDY * CDZ - BDZ * CDY) + BDX * (CDY * ADZ - CDZ * ADY) + CDX * (ADY * BDZ - ADZ * BDY);
}

/** An exact point in homogeneous coordinates. Coordinate i is X[i] / W, and W > 0. */
struct FExactPoint
{
	FExactValue X[3];
	FExactValue W;

	static FExactPoint FromVertex(const FVector3d& P)
	{
		FExactPoint Result;
		for (int32 Axis = 0; Axis < 3; Axis++)
		{
			Result.X[Axis] = FExactValue(P[Axis]);
		}
		Result.W = FExactValue(1.0);
		return Result;
	}

	void NormalizeSign()
	{
		if (W.Sign() < 0)
		{
			W = W.Negated();
			for (int32 Axis = 0; Axis < 3; Axis++)
			{
				X[Axis] = X[Axis].Negated();
			}
		}
	}

	/** @return the sign of X[Axis] / W - Other.X[Axis] / Other.W. W and Other.W must be positive. */
	int32 CompareCoordinate(const FExactPoint& Other, int32 Axis) const
	{
		return (X[Axis] * Other.W - Other.X[Axis] * W).Sign();
	}

	/** @return whether the two points are at the same position */
	bool operator==(const FExactPoint& Other) const
	{
		for (int32 Axis = 0; Axis < 3; Axis++)
		{
			if (CompareCoordinate(Other, Axis) != 0)
			{
				return false;
			}
		}
		return true;
	}
};

/** @return the point where line P Q meets the plane of A, B, C. The line must not be parallel to the plane. */
inline FExactPoint LinePlanePoint(const FVector3d& P, const FVector3d& Q, const FVector3d& A, const FVector3d& B, const FVector3d& C)
{
	const FExactValue OP = Orient3Exact(A, B, C, P);
	const FExactValue OQ = Orient3Exact(A, B, C, Q);
	FExactPoint Result;
	for (int32 Axis = 0; Axis < 3; Axis++)
	{
		Result.X[Axis] = OQ * P[Axis] - OP * Q[Axis];
	}
	Result.W = OQ - OP;
	Result.NormalizeSign();
	return Result;
}

/** @return the exact determinant of (A - C, B - C) in coordinates (U, V). Its sign matches ExactPredicates::Orient2. */
inline FExactValue Orient2ExactInput(const FVector3d& A, const FVector3d& B, const FVector3d& C, int32 U, int32 V)
{
	const FExactValue ACU = FExactValue::Difference(A[U], C[U]), ACV = FExactValue::Difference(A[V], C[V]);
	const FExactValue BCU = FExactValue::Difference(B[U], C[U]), BCV = FExactValue::Difference(B[V], C[V]);
	return ACU * BCV - ACV * BCU;
}

/**
 * @return the point where line P Q meets line R S.
 * P, Q, R, S must lie exactly in one plane that is not parallel to DropAxis, and the lines must not be parallel.
 * Every DropAxis that meets the requirement gives the same point.
 */
inline FExactPoint LineLinePoint(const FVector3d& P, const FVector3d& Q, const FVector3d& R, const FVector3d& S, int32 DropAxis)
{
	const int32 U = (DropAxis + 1) % 3, V = (DropAxis + 2) % 3;
	const FExactValue OP = Orient2ExactInput(R, S, P, U, V);
	const FExactValue OQ = Orient2ExactInput(R, S, Q, U, V);
	FExactPoint Result;
	for (int32 Axis = 0; Axis < 3; Axis++)
	{
		Result.X[Axis] = OQ * P[Axis] - OP * Q[Axis];
	}
	Result.W = OQ - OP;
	Result.NormalizeSign();
	return Result;
}

/** @return the point where the planes of three triangles meet. P holds the three corners of each triangle in turn. The plane normals must be linearly independent. */
inline FExactPoint ThreePlanesPoint(const FVector3d P[9])
{
	// Writes the plane of A, B, C as N . X = D
	auto PlaneEquation = [](const FVector3d& A, const FVector3d& B, const FVector3d& C, FExactValue N[3], FExactValue& D)
	{
		const FExactValue BA[3] = { FExactValue::Difference(B.X, A.X), FExactValue::Difference(B.Y, A.Y), FExactValue::Difference(B.Z, A.Z) };
		const FExactValue CA[3] = { FExactValue::Difference(C.X, A.X), FExactValue::Difference(C.Y, A.Y), FExactValue::Difference(C.Z, A.Z) };
		N[0] = BA[1] * CA[2] - BA[2] * CA[1];
		N[1] = BA[2] * CA[0] - BA[0] * CA[2];
		N[2] = BA[0] * CA[1] - BA[1] * CA[0];
		D = N[0] * A.X + N[1] * A.Y + N[2] * A.Z;
	};
	auto Cross = [](const FExactValue U[3], const FExactValue V[3], FExactValue Out[3])
	{
		Out[0] = U[1] * V[2] - U[2] * V[1];
		Out[1] = U[2] * V[0] - U[0] * V[2];
		Out[2] = U[0] * V[1] - U[1] * V[0];
	};

	FExactValue N[3][3], D[3];
	for (int32 Plane = 0; Plane < 3; Plane++)
	{
		PlaneEquation(P[3 * Plane], P[3 * Plane + 1], P[3 * Plane + 2], N[Plane], D[Plane]);
	}
	FExactValue N23[3], N31[3], N12[3];
	Cross(N[1], N[2], N23);
	Cross(N[2], N[0], N31);
	Cross(N[0], N[1], N12);
	FExactPoint Result;
	for (int32 Axis = 0; Axis < 3; Axis++)
	{
		Result.X[Axis] = D[0] * N23[Axis] + D[1] * N31[Axis] + D[2] * N12[Axis];
	}
	Result.W = N[0][0] * N23[0] + N[0][1] * N23[1] + N[0][2] * N23[2];
	Result.NormalizeSign();
	return Result;
}

// Bound on the relative rounding error of one floating-point operation, 2^-53 (about 1.11e-16)
constexpr double Eps = 0x1p-53;

/** Value an orientation filter returns when it can't determine the sign */
constexpr int32 UndecidedSign = 2;

/**
 * @return the sign of the 2D orientation of three exact points, or UndecidedSign.
 * A, B, C must be the exact points with each coordinate rounded to the nearest double.
 */
inline int32 Orient2RoundedFilter(const FVector2d& A, const FVector2d& B, const FVector2d& C)
{
	const double DetLeft = (B.X - A.X) * (C.Y - A.Y);
	const double DetRight = (B.Y - A.Y) * (C.X - A.X);
	const double Det = DetLeft - DetRight;
	// Bounds on the rounding error of each point's coordinates. The error of a subnormal coordinate can exceed Eps times its magnitude, and is at most Eps * MinNormal.
	constexpr double MinNormal = TNumericLimits<double>::Min();
	const double ErrA = Eps * FMath::Max3(FMath::Abs(A.X), FMath::Abs(A.Y), MinNormal);
	const double ErrB = Eps * FMath::Max3(FMath::Abs(B.X), FMath::Abs(B.Y), MinNormal);
	const double ErrC = Eps * FMath::Max3(FMath::Abs(C.X), FMath::Abs(C.Y), MinNormal);
	const double MaxErr = FMath::Max3(ErrA, ErrB, ErrC);
	const double Linear = (FMath::Abs(B.Y - C.Y) + FMath::Abs(C.X - B.X)) * ErrA + (FMath::Abs(C.Y - A.Y) + FMath::Abs(A.X - C.X)) * ErrB
		+ (FMath::Abs(A.Y - B.Y) + FMath::Abs(B.X - A.X)) * ErrC;
	// Error bound on Det. Sums four terms, with 1% added for rounding in the bound's own evaluation.
	// 1. Floating-point evaluation of Det.
	// 2. First-order effect of the rounding errors (Linear), each point's error times the L1 norm of Det's gradient with respect to that point.
	// 3. Second-order effect of the rounding errors.
	// 4. Underflow in any of the products.
	const double Bound = 1.01 * ((3.0 * Eps + 16.0 * Eps * Eps) * (FMath::Abs(DetLeft) + FMath::Abs(DetRight)) + Linear + 8.0 * MaxErr * MaxErr) + MinNormal;
	if (Det > Bound)
	{
		return 1;
	}
	if (Det < -Bound)
	{
		return -1;
	}
	return UndecidedSign;
}

/**
 * @return the sign of the 2D orientation of A, B and an exact point in coordinates (U, V), or UndecidedSign.
 * A and B are input points. C is an approximate position of the exact point, and ErrC must bound the error of each coordinate of C.
 */
inline int32 Orient2FilterWithError(const FVector3d& A, const FVector3d& B, const FVector3d& C, double ErrC, int32 U, int32 V)
{
	const double DetLeft = (B[U] - A[U]) * (C[V] - A[V]);
	const double DetRight = (B[V] - A[V]) * (C[U] - A[U]);
	const double Det = DetLeft - DetRight;
	// Error bound on Det. Sums the floating-point evaluation error of Det, ErrC times the L1 length of B - A, and the smallest normal double for underflow in any of the products.
	// Adds 1% for rounding in the bound's own evaluation.
	const double Bound = 1.01 * ((3.0 * Eps + 16.0 * Eps * Eps) * (FMath::Abs(DetLeft) + FMath::Abs(DetRight))
		+ (FMath::Abs(B[U] - A[U]) + FMath::Abs(B[V] - A[V])) * ErrC) + TNumericLimits<double>::Min();
	if (Det > Bound)
	{
		return 1;
	}
	if (Det < -Bound)
	{
		return -1;
	}
	return UndecidedSign;
}

/** @return the sign of the 2D orientation of A, B, C in coordinates (U, V). A.W, B.W and C.W must be positive. */
inline int32 Orient2Exact(const FExactPoint& A, const FExactPoint& B, const FExactPoint& C, int32 U, int32 V)
{
	const FExactValue Det = A.X[U] * (B.X[V] * C.W - C.X[V] * B.W)
		- A.X[V] * (B.X[U] * C.W - C.X[U] * B.W)
		+ A.W * (B.X[U] * C.X[V] - C.X[U] * B.X[V]);
	return Det.Sign();
}

/** @return the sign of Value - X / W. W must be positive. */
inline int32 CompareToRatio(double Value, const FExactValue& X, const FExactValue& W)
{
	return (W * Value - X).Sign();
}

/** @return an estimate of X / W, within a few ulps. Not finite if X / W overflows, or if W is zero and X is nonzero. */
inline double EstimateRatio(const FExactValue& X, const FExactValue& W)
{
	if (!X.IsBigNumber() && !W.IsBigNumber())
	{
		return X.Estimate() / W.Estimate();
	}
	if (W.Sign() == 0)
	{
		return X.Sign() * TNumericLimits<double>::Max() * 2.0;
	}
	if (X.Sign() == 0)
	{
		return 0.0;
	}
	// Returns Value scaled by a power of two to a magnitude in [1, 2)
	auto ScaleToUnitRange = [](FBigNumber Value) -> double
	{
		for (int32 Exponent = Value.GetExponent(); Exponent != 0; Exponent = Value.GetExponent())
		{
			Value *= FBigNumber(std::ldexp(1.0, -FMath::Clamp(Exponent, -1000, 1000)));
		}
		return static_cast<double>(Value);
	};
	// A big number can be outside the range of doubles. Divide the scaled values, then restore the exponents.
	const FBigNumber BigX = X.ToBigNumber(), BigW = W.ToBigNumber();
	return std::ldexp(ScaleToUnitRange(BigX) / ScaleToUnitRange(BigW), BigX.GetExponent() - BigW.GetExponent());
}

/**
 * @param W  Must not be negative.
 * @param bOutFailed  True if W is zero, X / W is too large for a double, or the nearest double is not found.
 * @return the double nearest to X / W, with ties rounded to even.
 */
inline double RoundRatio(const FExactValue& X, const FExactValue& W, bool& bOutFailed)
{
	bOutFailed = false;
	if (X.Sign() == 0)
	{
		// Zero over zero has no value
		bOutFailed = W.Sign() == 0;
		return 0.0;
	}
	double Value = EstimateRatio(X, W);
	if (!FMath::IsFinite(Value))
	{
		if (W.Sign() == 0)
		{
			bOutFailed = true;
			return Value;
		}
		// The estimate overflows when X / W is near or past the largest double. Search from the largest double.
		Value = Value > 0.0 ? TNumericLimits<double>::Max() : -TNumericLimits<double>::Max();
	}
	for (int32 Step = 0; Step < 64; Step++)
	{
		const int32 Side = CompareToRatio(Value, X, W);
		if (Side == 0)
		{
			return Value;
		}
		const double Next = Side > 0 ? std::nextafter(Value, -TNumericLimits<double>::Max()) : std::nextafter(Value, TNumericLimits<double>::Max());
		if (Next == Value)
		{
			// X / W is past the largest double. Return the largest double if X / W is less than half a step past it.
			// Half the step from the largest double to the next power of two, 2^970 (about 9.98e291)
			constexpr double HalfUlpOfMax = 0x1p970;
			const double HalfStep = Value > 0.0 ? HalfUlpOfMax : -HalfUlpOfMax;
			if ((W * Value + W * HalfStep - X).Sign() == (Value > 0.0 ? 1 : -1))
			{
				return Value;
			}
			break;
		}
		const int32 NextSide = CompareToRatio(Next, X, W);
		if (NextSide == 0)
		{
			return Next;
		}
		if (NextSide != Side)
		{
			// X / W lies strictly between adjacent doubles Value and Next. Return the nearer one, or on a tie the one with the even mantissa.
			const int32 Mid = ((W * Value - X) + (W * Next - X)).Sign();
			const double Lo = FMath::Min(Value, Next), Hi = FMath::Max(Value, Next);
			if (Mid != 0)
			{
				return Mid < 0 ? Hi : Lo;
			}
			uint64 LoBits = 0;
			FMemory::Memcpy(&LoBits, &Lo, sizeof(double));
			return (LoBits & 1) == 0 ? Lo : Hi;
		}
		Value = Next;
	}
	bOutFailed = true;
	return Value;
}

} // namespace UE::Geometry::ExactPoints
