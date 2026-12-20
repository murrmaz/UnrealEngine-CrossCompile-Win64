// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"

namespace UE
{
namespace Geometry
{
/**
 * Exact arithmetic on floating-point expansions, for building predicates that ExactPredicates doesn't provide.
 * A value is a sum of nonoverlapping doubles, stored in increasing magnitude with no zero components. A length of 0 is the value zero.
 * Inputs must be single nonzero doubles or expansions returned by these functions. Sum can return overlapping components for other nonoverlapping inputs.
 * Results are exact unless an intermediate overflows or underflows.
 */
namespace ExactExpansion
{
/** Writes A - B as an expansion of at most 2 components to H. @return the length */
GEOMETRYCORE_API int32 FromDifference(double A, double B, double* H);

/** Writes E + F to H. H must have room for ELen + FLen components and must not alias E or F. @return the length */
GEOMETRYCORE_API int32 Sum(int32 ELen, const double* E, int32 FLen, const double* F, double* H);

/** Writes E * B to H. H must have room for 2 * ELen components and must not alias E. @return the length */
GEOMETRYCORE_API int32 Scale(int32 ELen, const double* E, double B, double* H);

/** Rewrites E in place with the same value, in at most as many components. @return the new length */
GEOMETRYCORE_API int32 Compress(int32 ELen, double* E);

/** @return an estimate of E's value, within about one ulp */
GEOMETRYCORE_API double Estimate(int32 ELen, const double* E);

/** @return the sign of the value of E: -1, 0 or 1 */
inline int32 Sign(int32 ELen, const double* E)
{
	return ELen == 0 ? 0 : (E[ELen - 1] > 0.0 ? 1 : -1);
}
} // namespace ExactExpansion
} // namespace Geometry
} // namespace UE
