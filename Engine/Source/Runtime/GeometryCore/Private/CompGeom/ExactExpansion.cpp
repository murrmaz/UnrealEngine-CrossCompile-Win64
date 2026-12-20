// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CompGeom/ExactExpansion.h"

#include "Misc/AssertionMacros.h"
#include "ThirdParty/ShewchukPredicatesInterface.h"

namespace UE
{
namespace Geometry
{
namespace ExactExpansion
{

// Drops the single zero component that Shewchuk's routines return for the value zero
static int32 WithoutZero(int32 Len, const double* H)
{
	return Len == 1 && H[0] == 0.0 ? 0 : Len;
}

int32 FromDifference(double A, double B, double* H)
{
	double Diff, Err;
	ShewchukExactPredicates::two_diff(A, B, &Diff, &Err);
	int32 Len = 0;
	if (Err != 0.0)
	{
		H[Len++] = Err;
	}
	if (Diff != 0.0)
	{
		H[Len++] = Diff;
	}
	return Len;
}

int32 Sum(int32 ELen, const double* E, int32 FLen, const double* F, double* H)
{
	if (ELen == 0 || FLen == 0)
	{
		const int32 Len = ELen == 0 ? FLen : ELen;
		const double* Src = ELen == 0 ? F : E;
		for (int32 Idx = 0; Idx < Len; Idx++)
		{
			H[Idx] = Src[Idx];
		}
		return Len;
	}
	return WithoutZero(ShewchukExactPredicates::fast_expansion_sum_zeroelim(ELen, E, FLen, F, H), H);
}

int32 Scale(int32 ELen, const double* E, double B, double* H)
{
	if (ELen == 0 || B == 0.0)
	{
		return 0;
	}
	checkSlow(ShewchukExactPredicates::IsExactPredicateDataInitialized());
	return WithoutZero(ShewchukExactPredicates::scale_expansion_zeroelim(ELen, E, B, H), H);
}

int32 Compress(int32 ELen, double* E)
{
	if (ELen == 0)
	{
		return 0;
	}
	return WithoutZero(ShewchukExactPredicates::compress(ELen, E, E), E);
}

double Estimate(int32 ELen, const double* E)
{
	return ELen == 0 ? 0.0 : ShewchukExactPredicates::estimate(ELen, E);
}

} // namespace ExactExpansion
} // namespace Geometry
} // namespace UE
