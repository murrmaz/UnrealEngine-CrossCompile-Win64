// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The inverse trigonometric, tangent, cross product, derivative, distance and length expression classes the cooker of a game
// without Engine loads. Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionArccosine.h"
#include "Materials/MaterialExpressionArccosineFast.h"
#include "Materials/MaterialExpressionArcsine.h"
#include "Materials/MaterialExpressionArcsineFast.h"
#include "Materials/MaterialExpressionArctangent.h"
#include "Materials/MaterialExpressionArctangent2.h"
#include "Materials/MaterialExpressionArctangent2Fast.h"
#include "Materials/MaterialExpressionArctangentFast.h"
#include "Materials/MaterialExpressionCrossProduct.h"
#include "Materials/MaterialExpressionDDX.h"
#include "Materials/MaterialExpressionDDY.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionLength.h"
#include "Materials/MaterialExpressionTangent.h"

#if WITH_EDITOR
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"

void UMaterialExpressionArccosine::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Arccosine"));
}

void UMaterialExpressionArccosine::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Inverse cosine function. This is an expensive operation not reflected by instruction count."), 40, OutToolTip);
}

void UMaterialExpressionArccosine::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ACos(Em.Input(&Input)));
}

void UMaterialExpressionArccosineFast::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ArccosineFast"));
}

void UMaterialExpressionArccosineFast::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Approximate inverse cosine function. Input must be between -1 and 1."), 40, OutToolTip);
}

void UMaterialExpressionArccosineFast::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Operator(MIR::UO_ACosFast, Em.Input(&Input)));
}

void UMaterialExpressionArcsine::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Arcsine"));
}

void UMaterialExpressionArcsine::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Inverse sine function. This is an expensive operation not reflected by instruction count."), 40, OutToolTip);
}

void UMaterialExpressionArcsine::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ASin(Em.Input(&Input)));
}

void UMaterialExpressionArcsineFast::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ArcsineFast"));
}

void UMaterialExpressionArcsineFast::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Approximate inverse sine function. Input must be between -1 and 1."), 40, OutToolTip);
}

void UMaterialExpressionArcsineFast::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Operator(MIR::UO_ASinFast, Em.Input(&Input)));
}

void UMaterialExpressionArctangent::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Arctangent"));
}

void UMaterialExpressionArctangent::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Inverse tangent function. This is an expensive operation not reflected by instruction count."), 40, OutToolTip);
}

void UMaterialExpressionArctangent::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ATan(Em.Input(&Input)));
}

void UMaterialExpressionArctangentFast::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ArctangentFast"));
}

void UMaterialExpressionArctangentFast::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Approximate inverse tangent function."), 40, OutToolTip);
}

void UMaterialExpressionArctangentFast::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Operator(MIR::UO_ATanFast, Em.Input(&Input)));
}

void UMaterialExpressionArctangent2::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Arctangent2"));
}

void UMaterialExpressionArctangent2::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Inverse tangent of X / Y where input signs are used to determine quadrant. This is an expensive operation not reflected by instruction count."), 40, OutToolTip);
}

void UMaterialExpressionArctangent2::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Atan2(Em.Input(&Y), Em.Input(&X)));
}

void UMaterialExpressionArctangent2Fast::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Arctangent2Fast"));
}

void UMaterialExpressionArctangent2Fast::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Approximate inverse tangent of X / Y where input signs are used to determine quadrant."), 40, OutToolTip);
}

void UMaterialExpressionArctangent2Fast::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Operator(MIR::BO_ATan2Fast, Em.Input(&Y), Em.Input(&X)));
}

void UMaterialExpressionTangent::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Tangent"));
}

void UMaterialExpressionTangent::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Tan(MaterialTranslation::GetTrigonometricInputWithPeriod(Em, &Input, Period)));
}

void UMaterialExpressionCrossProduct::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Cross"));
}

void UMaterialExpressionCrossProduct::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Cross(Em.Input(&A), Em.Input(&B)));
}

UMaterialExpressionDDX::UMaterialExpressionDDX(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
#endif
}

void UMaterialExpressionDDX::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("DDX"));
}

// Compatibility mode: the legacy translator silently passes through a disconnected input.
// Strict mode reports it as an authoring error.
void UMaterialExpressionDDX::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef Input = Em.IsCompatibilityMode() ? Em.TryInput(&Value) : Em.Input(&Value);
	Em.Output(0, Em.PartialDerivative(Input, MIR::EDerivativeAxis::X));
}

UMaterialExpressionDDY::UMaterialExpressionDDY(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
#endif
}

void UMaterialExpressionDDY::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("DDY"));
}

void UMaterialExpressionDDY::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef Input = Em.IsCompatibilityMode() ? Em.TryInput(&Value) : Em.Input(&Value);
	Em.Output(0, Em.PartialDerivative(Input, MIR::EDerivativeAxis::Y));
}

void UMaterialExpressionDistance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Distance"));
}

void UMaterialExpressionDistance::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Length(Em.Subtract(Em.Input(&A), Em.Input(&B))));
}

void UMaterialExpressionLength::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Length"));
}

void UMaterialExpressionLength::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns the length of input."), 40, OutToolTip);
}

void UMaterialExpressionLength::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Length(Em.Input(&Input)));
}
#endif // WITH_EDITOR
