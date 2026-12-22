// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The color, UV, rotation and transform expression classes the cooker of a game without Engine loads. Their legacy translation is
// in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionBlackBody.h"
#include "Materials/MaterialExpressionBumpOffset.h"
#include "Materials/MaterialExpressionDeriveNormalZ.h"
#include "Materials/MaterialExpressionDesaturation.h"
#include "Materials/MaterialExpressionFloatToUInt.h"
#include "Materials/MaterialExpressionHsvToRgb.h"
#include "Materials/MaterialExpressionRgbToHsv.h"
#include "Materials/MaterialExpressionRotateAboutAxis.h"
#include "Materials/MaterialExpressionRotator.h"
#include "Materials/MaterialExpressionSRGBColorToWorkingColorSpace.h"
#include "Materials/MaterialExpressionScalarBlueNoise.h"
#include "Materials/MaterialExpressionSphereMask.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"

#if WITH_EDITOR
#include "ColorManagement/ColorSpace.h"
#include "HAL/IConsoleManager.h"
#include "MaterialValueType.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

void UMaterialExpressionBlackBody::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("BlackBody"));
}

void UMaterialExpressionBlackBody::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.BlackBody(Em.InputDefaultFloat(&Temp, 0.f)));
}

void UMaterialExpressionDeriveNormalZ::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DeriveNormalZ"));
}

void UMaterialExpressionDeriveNormalZ::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	// z = sqrt(saturate(1 - ( x * x + y * y)));
	FValueRef InputVector = Em.Cast(Em.Input(&InXY), MIR::FType::MakeFloatVector(2));
	FValueRef DotResult = Em.Dot(InputVector, InputVector);
	FValueRef InnerResult = Em.Subtract(Em.ConstantFloat(1.0f), DotResult);
	FValueRef SaturatedInnerResult = Em.Saturate(InnerResult);
	FValueRef DerivedZ = Em.Sqrt(SaturatedInnerResult);

	Em.Output(0, Em.Vector3(Em.Subscript(InputVector, 0), Em.Subscript(InputVector, 1), DerivedZ));
}

void UMaterialExpressionDesaturation::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef ColorValue = Em.CastToFloat(Em.Input(&Input), 3);
	FValueRef GreyOrLerpValue = Em.Dot(ColorValue, Em.ConstantFloat3(FVector3f(LuminanceFactors))); // todo: check
	FValueRef FractionValue = Em.TryInput(&Fraction);

	// Compatibility mode: like legacy, a connected Fraction with no value gives no value.
	if (FractionValue || Em.IsValueMissing(&Fraction, FractionValue))
	{
		GreyOrLerpValue = Em.Lerp(ColorValue, GreyOrLerpValue, FractionValue);
	}
	Em.Output(0, GreyOrLerpValue);
}

void UMaterialExpressionFloatToUInt::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.CastToIntKind(Em.Input(&Input)));
}

void UMaterialExpressionUIntToFloat::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.CastToFloatKind(Em.Input(&Input)));
}

void UMaterialExpressionSRGBColorToWorkingColorSpace::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef ColorValue = Em.Input(&Input);
	UE_MIR_CHECK(Em, ColorValue);
	if (ColorValue)
	{
		Em.Output(0, Em.SRGBColorToWorkingColorSpace(ColorValue));
	}
}

void UMaterialExpressionHsvToRgb::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("HSVToRGB"));
}

void UMaterialExpressionHsvToRgb::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Convert an incoming color from HSV to RGB space."), 40, OutToolTip);
}

void UMaterialExpressionHsvToRgb::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef InputValue = Em.CastToFloatKind(Em.Input(&Input));

	// Legacy passes scalar and 2D inputs through unconverted
	if (Em.IsCompatibilityMode() && InputValue.IsNotPoison() && InputValue->Type.IsPrimitive() && InputValue->Type.GetPrimitive().NumComponents() < 3)
	{
		Em.Output(0, InputValue);
		return;
	}

	const bool bInputIsColumnVector = InputValue.IsNotPoison() && InputValue->Type.GetPrimitive().IsColumnVector();
	if (bInputIsColumnVector)
	{
		InputValue = Em.Transpose(InputValue);
	}

	InputValue = Em.CheckIsVector(InputValue, 3, 4);
	if (InputValue.IsNullOrPoison())
	{
		Em.Output(0, InputValue);
		return;
	}

	MIR::FPrimitive Primitive = *InputValue->Type.AsPrimitive();

	FValueRef H = Em.Subscript(InputValue, 0);
	FValueRef S = Em.Subscript(InputValue, 1);
	FValueRef V = Em.Subscript(InputValue, 2);

	FValueRef One   = Em.ConstantFloat(1.0f);
	FValueRef Two   = Em.ConstantFloat(2.0f);
	FValueRef Three = Em.ConstantFloat(3.0f);
	FValueRef Four  = Em.ConstantFloat(4.0f);
	FValueRef Six   = Em.ConstantFloat(6.0f);

	FValueRef HTimesSix = Em.Multiply(H, Six);

	// R = abs(H * 6 - 3) - 1;
	FValueRef R = Em.Subtract(Em.Abs(Em.Subtract(HTimesSix, Three)), One);

	// G = 2 - abs(H * 6 - 2);
	FValueRef G = Em.Subtract(Two, Em.Abs(Em.Subtract(HTimesSix, Two)));

	// B = 2 - abs(H * 6 - 4);
	FValueRef B = Em.Subtract(Two, Em.Abs(Em.Subtract(HTimesSix, Four)));

	// RGB = saturate(float3(R, G, B));
	FValueRef RGB = Em.Saturate(Em.Vector3(R, G, B));

	// RGB = ((RGB - 1) * S + 1) * V;
	RGB = Em.Multiply(
		Em.Add(Em.Multiply(Em.Subtract(RGB, One), S), One),
		V
	);

	if (Primitive.NumComponents() == 4)
	{
		RGB = Em.Vector4(RGB, Em.Subscript(InputValue, 3));
	}

	if (bInputIsColumnVector)
	{
		RGB = Em.Transpose(RGB);
	}

	Em.Output(0, RGB);
}

void UMaterialExpressionRgbToHsv::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RGBToHSV"));
}

void UMaterialExpressionRgbToHsv::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Convert an incoming color from RGB to HSV space."), 40, OutToolTip);
}

void UMaterialExpressionRgbToHsv::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef InputValue = Em.CastToFloatKind(Em.Input(&Input));

	// Legacy passes scalar and 2D inputs through unconverted
	if (Em.IsCompatibilityMode() && InputValue.IsNotPoison() && InputValue->Type.IsPrimitive() && InputValue->Type.GetPrimitive().NumComponents() < 3)
	{
		Em.Output(0, InputValue);
		return;
	}

	const bool bInputIsColumnVector = InputValue.IsNotPoison() && InputValue->Type.GetPrimitive().IsColumnVector();
	if (bInputIsColumnVector)
	{
		InputValue = Em.Transpose(InputValue);
	}

	InputValue = Em.CheckIsVector(InputValue, 3, 4);
	if (InputValue.IsNullOrPoison())
	{
		Em.Output(0, InputValue);
		return;
	}

	MIR::FPrimitive Primitive = InputValue->Type.GetPrimitive();

	FValueRef R = Em.Subscript(InputValue, 0);
	FValueRef G = Em.Subscript(InputValue, 1);
	FValueRef B = Em.Subscript(InputValue, 2);

	FValueRef NegOne      = Em.ConstantFloat(-1.0f);
	FValueRef TwoThirds   = Em.Divide(Em.ConstantFloat(2.0f), Em.ConstantFloat(3.0f));
	FValueRef Zero        = Em.ConstantFloat(0.0f);
	FValueRef NegOneThird = Em.Divide(Em.ConstantFloat(-1.0f), Em.ConstantFloat(3.0f));
	FValueRef Six         = Em.ConstantFloat(6.0f);
	FValueRef Epsilon     = Em.ConstantFloat(1e-10f);

	// P = (G < B) ? float4(B, G, -1.0, 2.0/3.0) : float4(G, B, 0.0, -1.0/3.0)
	FValueRef P = Em.Branch(Em.LessThan(G, B), Em.Vector4(B, G, NegOne, TwoThirds), Em.Vector4(G, B, Zero, NegOneThird));

	FValueRef Px = Em.Subscript(P, 0);
	FValueRef Py = Em.Subscript(P, 1);
	FValueRef Pz = Em.Subscript(P, 2);
	FValueRef Pw = Em.Subscript(P, 3);

	// Q = (R < P.x) ? float4(P.xyw, R) : float4(R, P.yzx)
	FValueRef Q = Em.Branch(Em.LessThan(R, Px), Em.Vector4(Px, Py, Pw, R), Em.Vector4(R, Py, Pz, Px));

	FValueRef Qx = Em.Subscript(Q, 0);
	FValueRef Qy = Em.Subscript(Q, 1);
	FValueRef Qz = Em.Subscript(Q, 2);
	FValueRef Qw = Em.Subscript(Q, 3);

	// Chroma = Q.x - min(Q.w, Q.y)
	FValueRef Chroma = Em.Subtract(Qx, Em.Min(Qw, Qy));

	// Hue = abs((Q.w - Q.y) / (6.0 * Chroma + 1e-10) + Q.z)
	FValueRef Hue = Em.Abs(Em.Add(Em.Divide(Em.Subtract(Qw, Qy), Em.Add(Em.Multiply(Six, Chroma), Epsilon)), Qz));

	// S = Chroma / (Q.x + 1e-10)
	FValueRef S = Em.Divide(Chroma, Em.Add(Qx, Epsilon));

	// Result = float3(Hue, S, Q.x) or float4(Hue, S, Q.x, input.w)
	FValueRef Result;
	if (Primitive.NumComponents() == 4)
	{
		Result = Em.Vector4(Hue, S, Qx, Em.Subscript(InputValue, 3));
	}
	else
	{
		Result = Em.Vector3(Hue, S, Qx);
	}

	if (bInputIsColumnVector)
	{
		Result = Em.Transpose(Result);
	}

	Em.Output(0, Result);
}

void UMaterialExpressionRotateAboutAxis::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef Angle = Em.Multiply(Em.Subscript(Em.Input(&RotationAngle), 0), Em.ConstantFloat(2.0f * (float)UE_PI / Period));
	FValueRef Axis = Em.Cast(Em.Input(&NormalizedRotationAxis), MIR::FType::MakeFloatVector(3));
	FValueRef PosOnAxis = Em.Input(&PivotPoint);
	FValueRef Pos = Em.Input(&Position);

	// Math adapted from RotateAboutAxis, but simplified and optimized slightly.  Note that the function returns an offset to
	// the rotated position, not an absolute position, and so the offset will be non-LWC.  This initial subtraction is LWC aware,
	// but we can then use float operations for the remainder (the LWC RotateAboutAxis HLSL function does the same).
	FValueRef PosOffset = Em.Cast(Em.Subtract(Pos, PosOnAxis), MIR::FType::MakeFloatVector(3));

	// Construct orthogonal axes in the plane of rotation.  The UAxis is computed by subtracting the projection of
	// PosOffset along the Axis vector.
	FValueRef UAxis = Em.Subtract(PosOffset, Em.Multiply(Axis, Em.Dot(Axis, PosOffset)));
	FValueRef VAxis = Em.Cross(Axis, UAxis);

	// Rotate the orthogonal axes
	FValueRef CosAngle = Em.Cos(Angle);
	FValueRef SinAngle = Em.Sin(Angle);
	FValueRef R = Em.Add(Em.Multiply(UAxis, CosAngle), Em.Multiply(VAxis, SinAngle));

	// Return the offset from the original position to the rotated position.  The original position in this context
	// is the pre-rotation axis vector.
	Em.Output(0, Em.Subtract(R, UAxis));
}

void UMaterialExpressionRotator::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	FValueRef TimeValue = Em.InputDefault(&Time, [&Em]
	{
		return Em.GameTime();
	});
	if (!TimeValue)
	{
		return;
	}
	TimeValue = Em.Multiply(TimeValue, Em.ConstantFloat(Speed));

	FValueRef BaseCoordinate = Em.InputDefault(&Coordinate, [&Em, this]
	{
		return Em.TexCoord(ConstCoordinate);
	});
	if (!BaseCoordinate)
	{
		return;
	}
	BaseCoordinate = Em.Subtract(BaseCoordinate, Em.ConstantFloat2({ CenterX, CenterY }));

	FValueRef CosValue = Em.Cos(TimeValue);
	FValueRef SinValue = Em.Sin(TimeValue);

	FValueRef Arg1;
	FValueRef Arg2;
	TOptional<MIR::FPrimitive> TimeType = TimeValue.IsNotPoison() ? TimeValue->Type.AsPrimitive() : TOptional<MIR::FPrimitive>{};
	if (Em.IsCompatibilityMode() && TimeType && TimeType->NumComponents() == 2)
	{
		// Compatibility mode: with a float2 time the legacy rows AppendVector(cos, -sin) and AppendVector(sin, cos) are float4,
		// and the dot product with the zero-extended float2 offset only picks up their cos/sin halves.
		FValueRef U = Em.Subscript(BaseCoordinate, 0);
		FValueRef V = Em.Subscript(BaseCoordinate, 1);
		Arg1 = Em.Add(Em.Add(Em.Multiply(Em.Subscript(CosValue, 0), U), Em.Multiply(Em.Subscript(CosValue, 1), V)), Em.ConstantFloat(CenterX));
		Arg2 = Em.Add(Em.Add(Em.Multiply(Em.Subscript(SinValue, 0), U), Em.Multiply(Em.Subscript(SinValue, 1), V)), Em.ConstantFloat(CenterY));
	}
	else
	{
		Arg1 = Em.Add(Em.Subtract(Em.Multiply(CosValue, Em.Subscript(BaseCoordinate, 0)), Em.Multiply(SinValue, Em.Subscript(BaseCoordinate, 1))), Em.ConstantFloat(CenterX));		// cos*U - sin*V + CenterX
		Arg2 = Em.Add(Em.Add(Em.Multiply(SinValue, Em.Subscript(BaseCoordinate, 0)), Em.Multiply(CosValue, Em.Subscript(BaseCoordinate, 1))), Em.ConstantFloat(CenterY));		// sin*U + cos*V + CenterY
	}

	TOptional<MIR::FPrimitive> BaseType = BaseCoordinate->Type.AsPrimitive();
	if (BaseType && BaseType->NumColumns >= 3)
	{
		Em.Output(0, Em.Vector3(Arg1, Arg2, Em.Subscript(BaseCoordinate, 2)));
	}
	else
	{
		Em.Output(0, Em.Vector2(Arg1, Arg2));
	}
}

void UMaterialExpressionSphereMask::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef Arg1 = Em.Input(&A);
	FValueRef Arg2 = Em.Input(&B);

	// 1.0f / max(0.00001f, Radius)
	FValueRef ArgInvRadius = Em.Divide(Em.ConstantFloat(1.0f), Em.Max(Em.ConstantFloat(0.00001f), Em.InputDefaultFloat(&Radius, AttenuationRadius)));

	// 1.0f / max(0.00001fp4, 1.0f - Hardness)
	FValueRef ArgInvHardness = Em.Divide(Em.ConstantFloat(1.0f), Em.Max(Em.ConstantFloat(0.00001f), Em.Subtract(Em.ConstantFloat(1.0f), Em.InputDefaultFloat(&Hardness, HardnessPercent * 0.01f))));

	FValueRef Distance = Em.Length(Em.Subtract(Arg1, Arg2));
	FValueRef NormalizeDistance = Em.Multiply(Distance, ArgInvRadius);
	FValueRef NegNormalizedDistance = Em.Subtract(Em.ConstantFloat(1.0f), NormalizeDistance);
	FValueRef MaskUnclamped = Em.Multiply(NegNormalizedDistance, ArgInvHardness);
	Em.Output(0, Em.Saturate(MaskUnclamped));
}

void UMaterialExpressionBumpOffset::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef HeightRatioArg = Em.Cast(Em.InputDefaultFloat(&HeightRatioInput, HeightRatio), MIR::FType::MakeFloatScalar());

	FValueRef TexCoordArg = Em.InputDefault(&Coordinate, [&Em, this]
	{
		return Em.TexCoord(ConstCoordinate);
	});

	Em.Output(0,
		Em.Add(
			Em.Multiply(
				Em.Swizzle(Em.TransformVector(Em.Builtin(MaterialBuiltins::CameraVector), MCB_World, MCB_Tangent, false, nullptr, nullptr), MIR::FSwizzleMask(MIR::EVectorComponent::X, MIR::EVectorComponent::Y)),
				Em.Add(
					Em.Multiply(
						HeightRatioArg,
						Em.Cast(Em.Input(&Height), MIR::FType::MakeFloatScalar())
					),
					Em.Multiply(Em.ConstantFloat(-ReferencePlane), HeightRatioArg)
				)
			),
			TexCoordArg
		)
	);
}

static void BuildTransformVector(
	FMaterialEmitter& Em, const FExpressionInput* Input, EMaterialCommonBasis TransformSourceBasis, EMaterialCommonBasis TransformDestBasis,
	bool bIsPositionTransform, MIR::FValueRef PeriodicWorldTileSizeValue, MIR::FValueRef FirstPersonInterpolationAlphaValue)
{
	MIR::FValueRef InputValue = Em.CheckIsPrimitive(Em.Input(Input));
	UE_MIR_CHECK(Em, InputValue);

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!InputValue)
	{
		return;
	}

	Em.Output(0, Em.TransformVector(InputValue, TransformSourceBasis, TransformDestBasis, bIsPositionTransform, PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue));
}

void UMaterialExpressionTransform::Build(FMaterialEmitter& Em)
{
	const EMaterialCommonBasis TransformSourceBasis = MaterialTranslation::GetMaterialCommonBasis(TransformSourceType);
	const EMaterialCommonBasis TransformDestBasis = MaterialTranslation::GetMaterialCommonBasis(TransformType);

	constexpr bool bIsPositionTransform = false;
	BuildTransformVector(Em, &Input, TransformSourceBasis, TransformDestBasis, bIsPositionTransform, {}, {});
}

void UMaterialExpressionTransformPosition::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue;
	if (TransformSourceType == TRANSFORMPOSSOURCE_PeriodicWorld || TransformType == TRANSFORMPOSSOURCE_PeriodicWorld)
	{
		PeriodicWorldTileSizeValue = Em.InputDefaultFloat(&PeriodicWorldTileSize, ConstPeriodicWorldTileSize);
	}
	if (TransformSourceType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld || TransformType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld)
	{
		FirstPersonInterpolationAlphaValue = Em.InputDefaultFloat(&FirstPersonInterpolationAlpha, ConstFirstPersonInterpolationAlpha);
	}

	const EMaterialCommonBasis TransformSourceBasis = MaterialTranslation::GetMaterialCommonBasis(TransformSourceType);
	const EMaterialCommonBasis TransformDestBasis = MaterialTranslation::GetMaterialCommonBasis(TransformType);

	constexpr bool bIsPositionTransform = true;
	BuildTransformVector(Em, &Input, TransformSourceBasis, TransformDestBasis, bIsPositionTransform, PeriodicWorldTileSizeValue, FirstPersonInterpolationAlphaValue);
}

UMaterialExpressionDesaturation::UMaterialExpressionDesaturation(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	static const auto CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LegacyLuminanceFactors"));
	if(CVar && CVar->GetInt() != 0)
	{
		LuminanceFactors = FLinearColor(0.3f, 0.59f, 0.11f, 0.0f);
	}
	else
	{
		LuminanceFactors = UE::Color::FColorSpace::GetWorking().GetLuminanceFactors();
	}
}

void UMaterialExpressionFloatToUInt::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("FloatToUInt"));
}

EMaterialValueType UMaterialExpressionFloatToUInt::GetInputValueType(int32 InputIndex)
{
	return MCT_Float;
}

EMaterialValueType UMaterialExpressionFloatToUInt::GetOutputValueType(int32 OutputIndex)
{
	return MCT_UInt;
}

void UMaterialExpressionUIntToFloat::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("UIntToFloat"));
}

EMaterialValueType UMaterialExpressionUIntToFloat::GetInputValueType(int32 InputIndex)
{
	return MCT_UInt;
}

EMaterialValueType UMaterialExpressionUIntToFloat::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Float;
}

void UMaterialExpressionSRGBColorToWorkingColorSpace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("sRGBColorToWorkingColorSpace"));
}

UMaterialExpressionRotator::UMaterialExpressionRotator(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = true;
}

void UMaterialExpressionRotator::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Rotator"));
}

void UMaterialExpressionRotateAboutAxis::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RotateAboutAxis"));
}

void UMaterialExpressionSphereMask::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SphereMask"));
}

UMaterialExpressionBumpOffset::UMaterialExpressionBumpOffset(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = false;
#endif
}

void UMaterialExpressionBumpOffset::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("BumpOffset"));
}

void UMaterialExpressionTransform::GetCaption(TArray<FString>& OutCaptions) const
{
	const UEnum* MVCTSEnum = StaticEnum<EMaterialVectorCoordTransformSource>();
	const UEnum* MVCTEnum = StaticEnum<EMaterialVectorCoordTransform>();
	check(MVCTSEnum);
	check(MVCTEnum);

	FString TransformDesc;
	TransformDesc += MVCTSEnum->GetDisplayNameTextByValue(TransformSourceType).ToString();
	TransformDesc += TEXT(" to ");
	TransformDesc += MVCTEnum->GetDisplayNameTextByValue(TransformType).ToString();
	OutCaptions.Add(TransformDesc);

	OutCaptions.Add(TEXT("TransformVector"));
}

void UMaterialExpressionTransformPosition::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	Super::GetConnectorToolTip(GetAbsoluteInputIndex(InputIndex), OutputIndex, OutToolTip);
}

void UMaterialExpressionTransformPosition::GetCaption(TArray<FString>& OutCaptions) const
{
	const UEnum* MPTSEnum = StaticEnum<EMaterialPositionTransformSource>();
	check(MPTSEnum);

	FString TransformDesc;
	TransformDesc += MPTSEnum->GetDisplayNameTextByValue(TransformSourceType).ToString();
	TransformDesc += TEXT(" to ");
	TransformDesc += MPTSEnum->GetDisplayNameTextByValue(TransformType).ToString();
	OutCaptions.Add(TransformDesc);

	OutCaptions.Add(TEXT("TransformPosition"));
}

TArrayView<FExpressionInput*> UMaterialExpressionTransformPosition::GetInputsView()
{
	CachedInputs.Empty();
	uint32 InputIndex = 0;
	while (FExpressionInput* Ptr = GetInput(InputIndex++))
	{
		CachedInputs.Add(Ptr);
	}
	return CachedInputs;
}

// this define is only used for the following function
#define IF_INPUT_RETURN(Item) if(!InputIndex) return &Item; --InputIndex
FExpressionInput* UMaterialExpressionTransformPosition::GetInput(int32 InputIndex)
{
	IF_INPUT_RETURN(Input);

	if (bUsesPeriodicWorldPosition)
	{
		IF_INPUT_RETURN(PeriodicWorldTileSize);
	}
	if (bUsesFirstPersonInterpolationAlpha)
	{
		IF_INPUT_RETURN(FirstPersonInterpolationAlpha);
	}

	return nullptr;
}
#undef IF_INPUT_RETURN

FName UMaterialExpressionTransformPosition::GetInputName(int32 InputIndex) const
{
	const FExpressionInput* FoundInput = static_cast<const UMaterialExpression*>(this)->GetInput(InputIndex);

	if (FoundInput == &PeriodicWorldTileSize)
	{
		return TEXT("Periodic World Tile Size");
	}
	else if (FoundInput == &FirstPersonInterpolationAlpha)
	{
		return TEXT("First Person Interpolation Alpha");
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionTransformPosition::PostEditChangeProperty(struct FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, TransformSourceType) ||
		PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, TransformType))
	{
		bUsesPeriodicWorldPosition = TransformSourceType == TRANSFORMPOSSOURCE_PeriodicWorld || TransformType == TRANSFORMPOSSOURCE_PeriodicWorld;
		bUsesFirstPersonInterpolationAlpha = TransformSourceType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld || TransformType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld;
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	// Need to update expression properties before super call (which triggers recompile)
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

#define IF_INPUT_RETURN(Value) if(!InputIndex) return (Value); --InputIndex
int32 UMaterialExpressionTransformPosition::GetAbsoluteInputIndex(int32 InputIndex)
{
	IF_INPUT_RETURN(0);
	if (bUsesPeriodicWorldPosition)
	{
		IF_INPUT_RETURN(1);
	}
	if (bUsesFirstPersonInterpolationAlpha)
	{
		IF_INPUT_RETURN(2);
	}
	return INDEX_NONE;
}
#undef IF_INPUT_RETURN

UMaterialExpressionScalarBlueNoise::UMaterialExpressionScalarBlueNoise(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Structure to hold one-time initialization
	struct FConstructorStatics
	{
		FText NAME_Utility;
		FConstructorStatics()
			: NAME_Utility(LOCTEXT("Noise", "Noise"))
		{
		}
	};
	static FConstructorStatics ConstructorStatics;

	MenuCategories.Add(ConstructorStatics.NAME_Utility);
}

EMaterialValueType UMaterialExpressionScalarBlueNoise::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Float1;
}

void UMaterialExpressionScalarBlueNoise::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Scalar Blue Noise"));
}

void UMaterialExpressionScalarBlueNoise::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	OutToolTip.Add(TEXT("Return a blue noise value in [0.1] for each pixel on screen."));
	OutToolTip.Add(TEXT("Be aware that this node might not play well when seen in ray traced reflections or path tracing,"));
	OutToolTip.Add(TEXT("when secondary rays cannot use pixel position."));
}

void UMaterialExpressionScalarBlueNoise::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	GetExpressionToolTip(OutToolTip); // Single ouptput so reuse the expression tooltip.
}

#undef LOCTEXT_NAMESPACE
#endif // WITH_EDITOR
