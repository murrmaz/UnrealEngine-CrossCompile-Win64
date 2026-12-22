// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The arithmetic, vector, clamp, trigonometric, time and shading-vector expression classes the cooker of a game without Engine loads. Their legacy translation is
// in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionCosine.h"
#include "Materials/MaterialExpressionDivide.h"
#include "Materials/MaterialExpressionDotProduct.h"
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionFresnel.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionNormalize.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionPanner.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPower.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionSine.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionStep.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTime.h"

#if WITH_EDITOR
#include "MaterialValueType.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Serialization/StructuredArchive.h"
#include "UObject/ObjectVersion.h"

void UMaterialExpressionAbs::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Abs"));
}

void UMaterialExpressionAbs::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Abs(Em.Input(&Input)));
}

void UMaterialExpressionAdd::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Add"));
}

void UMaterialExpressionAdd::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Add, &A, ConstA, &B, ConstB);
}

void UMaterialExpressionAppendVector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Append"));
}

void UMaterialExpressionAppendVector::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef AVal = Em.CheckIsScalarOrVector(Em.Input(&A));
	MIR::FValueRef BVal = Em.CheckIsScalarOrVector(Em.TryInput(&B));

	// Compatibility mode: like legacy, a connected input with no value gives no value.
	if (!AVal || Em.IsValueMissing(&B, BVal))
	{
		return;
	}

	// AppendVector promotes all non-LWC inputs to float.
	MIR::EScalarKind ResultKind = (AVal->Type.IsDouble() || (BVal && BVal->Type.IsDouble())) ? MIR::EScalarKind::Double : MIR::EScalarKind::Float;
	AVal = Em.CastToScalarKind(AVal, ResultKind);
	BVal = Em.CastToScalarKind(BVal, ResultKind);
	Em.Output(0, BVal ? Em.Vector(AVal, BVal) : AVal);
}

void UMaterialExpressionClamp::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();

	if (UnderlyingArchive.IsLoading() && UnderlyingArchive.UEVer() < VER_UE4_RETROFIT_CLAMP_EXPRESSIONS_SWAP)
	{
		if (ClampMode == CMODE_ClampMin)
		{
			ClampMode = CMODE_ClampMax;
		}
		else if (ClampMode == CMODE_ClampMax)
		{
			ClampMode = CMODE_ClampMin;
		}
	}
}

void UMaterialExpressionClamp::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Clamp"));
}

void UMaterialExpressionClamp::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef InputValue = Em.Input(&Input);
	MIR::FValueRef MinValue = Em.InputDefaultFloat(&Min, MinDefault);
	MIR::FValueRef MaxValue = Em.InputDefaultFloat(&Max, MaxDefault);

	MIR::FValueRef OutputValue = nullptr;
	if (ClampMode == CMODE_Clamp)
	{
		OutputValue = Em.Clamp(InputValue, MinValue, MaxValue);
	}
	else if (ClampMode == CMODE_ClampMin)
	{
		OutputValue = Em.Max(InputValue, MinValue);
	}
	else if (ClampMode == CMODE_ClampMax)
	{
		OutputValue = Em.Min(InputValue, MaxValue);
	}

	Em.Output(0, OutputValue);
}

FString UMaterialExpressionComponentMask::GetMaskText(const bool bR, const bool bG, const bool bB, const bool bA)
{
	FString Str("( ");
	if (bR) Str += TEXT("R ");
	if (bG) Str += TEXT("G ");
	if (bB) Str += TEXT("B ");
	if (bA) Str += TEXT("A ");
	Str += TEXT(")");

	return Str;
}

void UMaterialExpressionComponentMask::GetCaption(TArray<FString>& OutCaptions) const
{
	const FString Caption = FString("Mask ") + GetMaskText(R, G, B, A);
	OutCaptions.Add(Caption);
}

void UMaterialExpressionComponentMask::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.Input(&Input);

	MIR::FSwizzleMask Mask;
	if (R)
	{
		Mask.Append(MIR::EVectorComponent::X);
	}
	if (G)
	{
		Mask.Append(MIR::EVectorComponent::Y);
	}
	if (B)
	{
		Mask.Append(MIR::EVectorComponent::Z);
	}
	if (A)
	{
		Mask.Append(MIR::EVectorComponent::W);
	}

	// Treat scalar input with multi-component mask as a splat.
	if (Value.IsValid() && Value->Type.IsScalar())
	{
		for (int32 Index = 0; Index < Mask.NumComponents; ++Index)
		{
			Mask.Components[Index] = MIR::EVectorComponent::X;
		}
	}

	Em.Output(0, Em.Swizzle(Value, Mask));
}

void UMaterialExpressionDivide::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Divide"));
}

void UMaterialExpressionDivide::Build(FMaterialEmitter& Em)
{
	// Fast divide is the default behavior of the legacy translator, for all divides
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_DivideFast, &A, ConstA, &B, ConstB);
}

void UMaterialExpressionDotProduct::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Dot"));
}

void UMaterialExpressionDotProduct::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Dot(Em.Input(&A), Em.Input(&B)));
}

EMaterialValueType UMaterialExpressionFloor::GetOutputValueType(int32 OutputIndex)
{
	return static_cast<EMaterialValueType>(MCT_Float | MCT_UInt);
}

void UMaterialExpressionFloor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Floor"));
}

void UMaterialExpressionFloor::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Floor(Em.Input(&Input)));
}

void UMaterialExpressionFrac::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Frac"));
}

void UMaterialExpressionFrac::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Frac(Em.Input(&Input)));
}

void UMaterialExpressionLinearInterpolate::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Lerp"));
}

void UMaterialExpressionLinearInterpolate::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildTernaryOperatorWithDefaults(Em, MIR::TO_Lerp, &A, ConstA, &B, ConstB, &Alpha, ConstAlpha);
}

void UMaterialExpressionOneMinus::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("1-x"));
}

void UMaterialExpressionOneMinus::Build(FMaterialEmitter& Em)
{
	// Default input to zero if not connected, then get it as a primitive.
	MIR::FValueRef Value = Em.CheckIsPrimitive(Em.InputDefaultFloat(&Input, 0.0f));

	// Make a "One" value of the same type and dimension as input's.
	MIR::FValueRef One = Em.ConstantOneLike(Value);

	// And flow the subtraction out of the expression's only output.
	Em.Output(0, Em.Subtract(One, Value));
}

void UMaterialExpressionPower::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Power"));
}

void UMaterialExpressionPower::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns the Base value raised to the power of Exponent. Base value must be positive, values less than 0 will be clamped."), 40, OutToolTip);
}

void UMaterialExpressionPower::Build(FMaterialEmitter& Em)
{
	// The legacy translator's PositiveClampedPow: a base at or below 2.980233e-8 gives zero instead of an undefined pow.
	// The inputs are read exponent first, then base, and the base is checked after both, the order the previous call
	// evaluated them in on MSVC, so the emitted values and errors keep their order.
	MIR::FValueRef ExponentValue = Em.InputDefaultFloat(&Exponent, ConstExponent);
	MIR::FValueRef BaseValue = Em.Input(&Base);
	MIR::FValueRef PrimitiveBase = Em.CheckIsPrimitive(BaseValue);
	Em.Output(0, Em.Select(
		Em.LessThanOrEquals(PrimitiveBase, Em.ConstantFloat(2.980233e-8f)),
		Em.ConstantZeroLike(PrimitiveBase),
		Em.Pow(PrimitiveBase, ExponentValue)));
}

void UMaterialExpressionSaturate::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Saturate"));
}

void UMaterialExpressionSaturate::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Clamps the value between 0 and 1. Saturate is free on most modern graphics hardware."), 40, OutToolTip);
}

void UMaterialExpressionSaturate::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Saturate(Em.Input(&Input)));
}

void UMaterialExpressionSubtract::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Subtract"));
}

void UMaterialExpressionSubtract::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Subtract, &A, ConstA, &B, ConstB);
}

void UMaterialExpressionCosine::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Cosine"));
}

void UMaterialExpressionCosine::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Cos(MaterialTranslation::GetTrigonometricInputWithPeriod(Em, &Input, Period)));
}

void UMaterialExpressionSine::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Sine"));
}

void UMaterialExpressionSine::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Sin(MaterialTranslation::GetTrigonometricInputWithPeriod(Em, &Input, Period)));
}

void UMaterialExpressionMax::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Max"));
}

void UMaterialExpressionMax::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Max, &A, ConstA, &B, ConstB);
}

void UMaterialExpressionMin::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Min"));
}

void UMaterialExpressionMin::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Min, &A, ConstA, &B, ConstB);
}

void UMaterialExpressionStep::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Step"));
}

void UMaterialExpressionStep::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Step, &Y, ConstY, &X, ConstX);
}

void UMaterialExpressionSmoothStep::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SmoothStep"));
}

void UMaterialExpressionSmoothStep::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildTernaryOperatorWithDefaults(Em, MIR::TO_Smoothstep, &Min, ConstMin, &Max, ConstMax, &Value, ConstValue);
}

void UMaterialExpressionTime::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bOverride_Period)
	{
		if (Period == 0.0f)
		{
			OutCaptions.Add(TEXT("Time (Stopped)"));
		}
		else
		{
			OutCaptions.Add(FString::Printf(TEXT("Time (Period of %.2f)"), Period));
		}
	}
	else
	{
		OutCaptions.Add(TEXT("Time"));
	}
}

void UMaterialExpressionTime::Build(FMaterialEmitter& Em)
{
	// When pausing the game is ignored for this time expression, use real-time instead of game-time.
	if (!bOverride_Period)
	{
		// Note the time externs are emitted with EPrecisionFlags::Unbounded set (see EmitGameTime/EmitRealTime), which
		// keeps any downstream subexpression that depends on them at full precision until a bounded-output op is reached.
		Em.Output(0, bIgnorePause ? Em.RealTime() : Em.GameTime());
	}
	else if (Period == 0.0f)
	{
		Em.Output(0, Em.ConstantFloat(0.0f));
	}
	else
	{
		// The "Unbounded" flag demotes the output to MaterialFloat (half when half precision is enabled) everywhere in the
		// graph automatically, so a standard Fmod is enough here.
		MIR::FValueRef TimeValue = bIgnorePause ? Em.RealTime() : Em.GameTime();
		MIR::FValueRef PeriodValue = Em.ConstantFloat(Period);
		Em.Output(0, Em.Fmod(TimeValue, PeriodValue));
	}
}

UMaterialExpressionPanner::UMaterialExpressionPanner(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = true;
}

void UMaterialExpressionPanner::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Panner"));
}

void UMaterialExpressionPanner::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef TimeArg = Em.TryInput(&Time);
	if (TimeArg)
	{
		TimeArg = Em.Cast(TimeArg, MIR::FType::MakeFloatScalar());
	}
	else if (!Em.IsCompatibilityMode() || !Em.IsInputConnected(&Time))
	{
		// In the compatibility mode a connected time input with no value gives no value, matching the legacy translation.
		TimeArg = Em.GameTime();
	}

	MIR::FValueRef SpeedVectorArg = Em.InputDefaultFloat2(&Speed, FVector2f(SpeedX, SpeedY));

	// TODO:  When preshaders get implemented, the legacy translation generates a unique "PeriodicHint" preshader op for this expression,
	//        which attempts to do math at higher precision to avoid accuracy issues as GameTime increases.  We'll want to add that logic here,
	//        or consider making preshader math involving game time automatically run at high precision across the board (naturally solving
	//        precision issues even outside this specific expression).

	SpeedVectorArg = Em.Multiply(TimeArg, SpeedVectorArg);
	if (bFractionalPart)
	{
		SpeedVectorArg = Em.Frac(SpeedVectorArg);
	}

	MIR::FValueRef TexCoordArg = Em.InputDefault(&Coordinate, [&Em, this]
	{
		return Em.TexCoord((int32)ConstCoordinate);
	});

	Em.Output(0, Em.Add(SpeedVectorArg, TexCoordArg));
}

void UMaterialExpressionCameraVectorWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Camera Vector"));
}

void UMaterialExpressionPixelNormalWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PixelNormalWS"));
}

void UMaterialExpressionPixelNormalWS::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.PixelNormalWS());
}

void UMaterialExpressionNormalize::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef InputValue = Em.Input(&VectorInput);
	if (!InputValue)
	{
		return;
	}
	if (InputValue->Type.IsScalar())
	{
		Em.Output(0, Em.ConstantOne(MIR::EScalarKind::Float));
	}
	else
	{
		Em.Output(0, Em.Normalize(InputValue));
	}
}

void UMaterialExpressionFresnel::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef NormalValue = Em.TryInput(&Normal);	// null when unconnected -> pixel normal

	// In the compatibility mode a connected normal with no value gives no value, matching the legacy translation.
	if (Em.IsValueMissing(&Normal, NormalValue))
	{
		return;
	}

	Em.Output(0, Em.Fresnel(NormalValue,
		Em.InputDefaultFloat(&ExponentIn, Exponent),
		Em.InputDefaultFloat(&BaseReflectFractionIn, BaseReflectFraction)));
}
#endif // WITH_EDITOR
