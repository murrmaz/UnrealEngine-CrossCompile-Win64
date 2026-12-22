// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionMultiply.h"

#if WITH_EDITOR
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#endif // WITH_EDITOR

UMaterialExpressionConstant::UMaterialExpressionConstant(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
#endif
}

#if WITH_EDITOR
void UMaterialExpressionConstant::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf( TEXT("%.4g"), R ));
}

FString UMaterialExpressionConstant::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionConstant::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.ConstantFloat(R);
	Em.Output(0, Value);
}
#endif // WITH_EDITOR

UMaterialExpressionConstant3Vector::UMaterialExpressionConstant3Vector(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = false;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
#endif
}

#if WITH_EDITOR
void UMaterialExpressionConstant3Vector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf( TEXT("%.3g,%.3g,%.3g"), Constant.R, Constant.G, Constant.B ));
}

FString UMaterialExpressionConstant3Vector::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionConstant3Vector::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.ConstantFloat3({ Constant.R, Constant.G, Constant.B });
	Em.Output(0, Value);
	for (int i = 0; i < 3; ++i)
	{
		Em.Output(i + 1, Em.Subscript(Value, i));
	}
}

void UMaterialExpressionMultiply::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Multiply"));
}

void UMaterialExpressionMultiply::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::BuildBinaryOperatorWithDefaults(Em, MIR::BO_Multiply, &A, ConstA, &B, ConstB);
}
#endif // WITH_EDITOR
