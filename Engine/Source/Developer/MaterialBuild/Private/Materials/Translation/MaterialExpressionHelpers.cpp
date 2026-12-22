// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialExpressionHelpers.h"

#if WITH_EDITOR

#include "AssetRegistry/IAssetRegistry.h"
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRValues.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"

namespace MaterialTranslation
{

void EmitExternalCodeConditionalReplace(FMaterialEmitter& Em, FName ExternalCodeIdentifier, FExpressionInput& Default, FExpressionInput& Replace, EConditionalReplaceNullInput NullInput)
{
	MIR::FValueRef DefaultValue = Em.Input(&Default);
	MIR::FValueRef ReplaceValue = Em.Input(&Replace);
	UE_MIR_CHECK(Em, DefaultValue, ReplaceValue);

	if (!DefaultValue || !ReplaceValue)
	{
		const bool bUseDefault = DefaultValue && NullInput != EConditionalReplaceNullInput::NoValue;
		const bool bUseReplace = ReplaceValue && NullInput == EConditionalReplaceNullInput::UseOther;
		if (bUseDefault || bUseReplace)
		{
			Em.Output(0, bUseDefault ? DefaultValue : ReplaceValue);
		}
		return;
	}

	MIR::FType CommonType;
	UE_MIR_CHECK(Em, Em.GetCommonType(DefaultValue->Type, ReplaceValue->Type, CommonType));

	DefaultValue = Em.Cast(DefaultValue, CommonType);
	ReplaceValue = Em.Cast(ReplaceValue, CommonType);

	Em.Output(0, Em.Branch(Em.Builtin(ExternalCodeIdentifier), ReplaceValue, DefaultValue));
}

void EmitFalseConditionalReplace(FMaterialEmitter& Em, FExpressionInput& Default, FExpressionInput& Replace)
{
	// Still process both inputs (even though only the false Default input is emitted), so the common type is consistent.
	MIR::FValueRef DefaultValue = Em.Input(&Default);
	MIR::FValueRef ReplaceValue = Em.Input(&Replace);
	UE_MIR_CHECK(Em, DefaultValue, ReplaceValue);

	// Compatibility mode: legacy only compiles Default here, so Replace having no value does not matter.
	if (!DefaultValue || !ReplaceValue)
	{
		if (DefaultValue)
		{
			Em.Output(0, DefaultValue);
		}
		return;
	}

	MIR::FType CommonType;
	UE_MIR_CHECK(Em, Em.GetCommonType(DefaultValue->Type, ReplaceValue->Type, CommonType));

	DefaultValue = Em.Cast(DefaultValue, CommonType);

	Em.Output(0, DefaultValue);
}

MIR::FValueRef BuildParameterValue(FMaterialEmitter& Em, UMaterialExpression* Expr, const FMaterialEmitter::FParameterParams& Options)
{
	FMaterialParameterMetadata Metadata;
	if (!Expr->GetParameterValue(Metadata))
	{
		return Em.Errorf(TEXT("Could not get parameter value from expression '%s'."), *Expr->GetName());
	}

	FMaterialEmitter::FParameterParams ExpressionOptions = Options;
	ExpressionOptions.SourceExpression = Expr;
	return Em.Parameter(Expr->GetParameterName(), Metadata, ExpressionOptions);
}

MIR::FValueRef GetMaterialExpressionParameterMetadata(FMaterialEmitter& Em, UMaterialExpression* Expr, FMaterialParameterMetadata& OutMetadata)
{
	if (!Expr->GetParameterValue(OutMetadata))
	{
		return Em.Errorf(TEXT("Could not get parameter value from expression '%s'."), *Expr->GetName());
	}

	Em.ApplyParameterOverrides(Expr->GetParameterName(), OutMetadata);
	return {};
}

void BuildParticleSubUV(FMaterialEmitter& Em, UMaterialExpressionTextureSample* Expr, MIR::FValueRef TextureValue, EMaterialSamplerType SamplerType, bool bBlend, MIR::FValueRef DummyDependency)
{
	// Although the parent UMaterialExpressionTextureSample class includes an automatic view mip bias flag, it is specifically ignored by ParticleSubUV.
	const bool bAutomaticViewMipBias = false;

	MIR::FValueRef TexCoords0 = DummyDependency
		? Em.Builtin(MaterialBuiltins::ParticleSubUVCoords0, { DummyDependency })
		: Em.Builtin(MaterialBuiltins::ParticleSubUVCoords0);

	MIR::FValueRef Sample0 = Expr->BuildTextureSample(Em, TextureValue, SamplerType, TexCoords0, bAutomaticViewMipBias);

	if (bBlend)
	{
		MIR::FValueRef TexCoords1 = Em.Builtin(MaterialBuiltins::ParticleSubUVCoords1);
		MIR::FValueRef Sample1 = Expr->BuildTextureSample(Em, TextureValue, SamplerType, TexCoords1, bAutomaticViewMipBias);

		MIR::FValueRef SubImageLerp = Em.Builtin(MaterialBuiltins::ParticleSubUVLerp);

		Sample0 = Em.Lerp(Sample0, Sample1, SubImageLerp);
	}

	// Same outputs as UMaterialExpressionTextureSample
	Em.Output(0, Em.Swizzle(Sample0, MIR::FSwizzleMask::XYZ()));
	Em.Output(1, Em.Subscript(Sample0, 0));
	Em.Output(2, Em.Subscript(Sample0, 1));
	Em.Output(3, Em.Subscript(Sample0, 2));
	Em.Output(4, Em.Subscript(Sample0, 3));
	Em.Output(5, Sample0);
}

void BuildBinaryOperatorWithDefaults(FMaterialEmitter& Em, MIR::EOperator Op, const FExpressionInput* A, float ConstA, const FExpressionInput* B, float ConstB)
{
	MIR::FValueRef AVal = Em.InputDefaultFloat(A, ConstA);
	MIR::FValueRef BVal = Em.InputDefaultFloat(B, ConstB);
	Em.Output(0, Em.Operator(Op, AVal, BVal));
}

void BuildTernaryOperatorWithDefaults(FMaterialEmitter& Em, MIR::EOperator Op, const FExpressionInput* A, float ConstA, const FExpressionInput* B, float ConstB, const FExpressionInput* C, float ConstC)
{
	MIR::FValueRef AVal = Em.InputDefaultFloat(A, ConstA);
	MIR::FValueRef BVal = Em.InputDefaultFloat(B, ConstB);
	MIR::FValueRef CVal = Em.InputDefaultFloat(C, ConstC);
	Em.Output(0, Em.Operator(Op, AVal, BVal, CVal));
}

MIR::FValueRef GetTrigonometricInputWithPeriod(FMaterialEmitter& Em, const FExpressionInput* Input, float Period)
{
	// Get input after checking it has primitive type.
	MIR::FValueRef Value = Em.CheckIsArithmetic(Em.Input(Input));
	if (Period > 0.0f)
	{
		Value = Em.Multiply(Value, Em.ConstantFloat(2.0f * (float)UE_PI / Period));
	}
	return Value;
}

void AppendMissingPackageDependencies(const UObject* Object, FString& InOutMessage)
{
	IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
	if (!Object || !AssetRegistry)
	{
		return;
	}

	// The asset registry keeps the import table's dependencies even when the import failed to load.
	const FName PackageName = Object->GetPackage()->GetFName();
	TArray<FName> Dependencies;
	AssetRegistry->GetDependencies(PackageName, Dependencies, UE::AssetRegistry::EDependencyCategory::Package);

	TArray<FString> Missing;
	for (FName Dependency : Dependencies)
	{
		FString DependencyName = Dependency.ToString();
		if (!FPackageName::IsScriptPackage(DependencyName) && !FPackageName::IsVersePackage(DependencyName) && !FPackageName::DoesPackageExist(DependencyName))
		{
			Missing.Add(MoveTemp(DependencyName));
		}
	}

	if (!Missing.IsEmpty())
	{
		// The registry's dependency order differs from one process to the next.
		Missing.Sort();
		InOutMessage += FString::Printf(TEXT("\nMissing package dependencies are: %s"), *FString::Join(Missing, TEXT(", ")));
	}
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
